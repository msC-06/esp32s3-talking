/**
 * @file    app_cam_ui.c
 * @brief   拍照预览页实现（见 app_cam_ui.h 的流程说明）
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_cam_ui.h"
#include "app_config.h"
#include "app_bus.h"
#include "app_chat_ui.h"        /* 关页后回到对话页 */
#include "app_mem.h"            /* 关键路径内存打点 */
#include "app_power.h"          /* 预览期间刷新“用户还在操作”，别自动暗屏 */
#include "app_vision.h"         /* 图像缓存 + 识图上传请求 */

#include "my_drivers/camera/camera.h"
#include "my_drivers/lcd.h"

#include "img_converters.h"     /* fmt2jpg_cb：RGB565 -> JPEG（软件编码） */

#include "esp_log.h"
#include "esp_attr.h"           /* EXT_RAM_BSS_ATTR：提示文本放 PSRAM */
#include "esp_heap_caps.h"
#include "esp_lvgl_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"     /* xTaskCreatePinnedToCoreWithCaps（栈放 PSRAM） */
#include "freertos/task.h"

static const char *TAG = "APP_CAM";

/* ============================ 内部常量 ============================ */

/** 取 LVGL 锁的超时（毫秒）：正常 <1ms，给 500ms 只是兜底 */
#define CAM_LOCK_MS             500
/** 等预览任务退出的最长时间（毫秒）：每帧最多阻塞一帧周期 */
#define CAM_TASK_EXIT_MS        2000
/** 预览分辨率（与 camera_init_photo() 一致；这里只是画布尺寸） */
#define CAM_W                   APP_CAM_PREVIEW_W
#define CAM_H                   APP_CAM_PREVIEW_H

/* ============================ 内部状态（全部 static） ============================ */

static const lv_font_t *s_font = NULL;

/** 预览页 screen（NULL = 没打开） */
static lv_obj_t *s_scr    = NULL;
/** 画面画布（它直接以 s_prev_buf 为像素缓冲，每帧只改内容 + invalidate） */
static lv_obj_t *s_canvas = NULL;
/** 底部提示文字（“按 IO0 拍照” / “已缓存 1 张”） */
static lv_obj_t *s_hint   = NULL;
/** 当前弹窗（遮罩对象；NULL = 没有弹窗） */
static lv_obj_t *s_dlg    = NULL;

/**
 * 预览画布缓冲【PSRAM】
 *
 * 为什么必须有一块：GC0308 的帧缓冲（camera_fb_t）在归还后会被驱动复用，
 * 而 LVGL 是在**它自己的任务**里按需渲染的，两者节奏不同步。
 * 所以先把这一帧拷进自己的缓冲，再让 LVGL 慢慢画，互不干扰。
 * 只有这一块（150KB），单缓冲复用，页面退出立刻 free。
 */
static uint8_t *s_prev_buf = NULL;

static volatile bool s_active      = false;     /*!< 拍照页在前台 */
static volatile bool s_task_run    = false;     /*!< 预览任务运行标志 */
static volatile bool s_capture_req = false;     /*!< IO0 按下 -> 请求抓拍 */
static volatile bool s_frozen      = false;     /*!< 画面冻结（抓拍后定格，弹窗期间不刷） */
static volatile bool s_overwrite_ok = false;    /*!< 用户在“覆盖确认”里点了覆盖 */
static TaskHandle_t  s_task        = NULL;

/** 弹窗类型 */
typedef enum {
    DLG_NONE = 0,
    DLG_CHOICE,         /*!< 抓拍成功：【直接上传】/【暂存待录音】 */
    DLG_OVERWRITE,      /*!< 已有缓存：【覆盖】/【取消】 */
    DLG_ERR_MEM,        /*!< 内存不足：【返回】 */
    DLG_ERR_CAM,        /*!< 相机启动失败：【返回】 */
    DLG_ERR_CAP,        /*!< 抓图/编码失败：【重试】/【返回】 */
} cam_dlg_t;

static cam_dlg_t s_dlg_kind = DLG_NONE;

/** 暂存提示气泡的文字缓冲（PSRAM，别压在 LVGL 任务那 7KB 栈上） */
EXT_RAM_BSS_ATTR static char s_hold_hint[APP_VISION_BUBBLE_MAX];

/* ============================ 前向声明 ============================ */

static void cam_close_page(void);
static void cam_dlg_open(cam_dlg_t kind);
static void cam_dlg_close(void);

/* ============================ 小工具 ============================ */

/**
 * @brief  内部 SRAM 闸门：低于 APP_CAM_MEM_MIN_INTERNAL 就不许继续
 *
 * @param  where 触发位置（只用于日志）
 * @return true 可以继续；false 内存不足
 *
 * @note   为什么用内部 SRAM 而不是总量：内部 SRAM 才是 TLS/WiFi 的命门，
 *         它见底时的表现是“上传卡 20 秒后报错”，比当场拒绝难查得多。
 */
static bool cam_mem_ok(const char *where)
{
    const size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    /* 相机的 DMA 缓冲只能用**内部 RAM 的连续块**（MALLOC_CAP_DMA），
     * 所以除了总量，还要看最大可分配块 —— 历史上第二次进拍照页就是因为
     * “总量 64KB 够、最大块只有 28KB”而初始化失败的。 */
    const size_t dma_blk = heap_caps_get_largest_free_block(MALLOC_CAP_DMA);

    if (free_int < APP_CAM_MEM_MIN_INTERNAL) {
        ESP_LOGE(TAG, "%s：内部 SRAM 仅剩 %u 字节（下限 %d KB），停止拍照",
                 where, (unsigned)free_int, APP_CAM_MEM_MIN_INTERNAL / 1024);
        return false;
    }
    ESP_LOGI(TAG, "%s：内部 SRAM %u 字节（最大块 %u）/ PSRAM %u 字节，可以继续",
             where, (unsigned)free_int, (unsigned)dma_blk,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return true;
}

/**
 * @brief  把一帧 RGB565 拷进预览画布缓冲，并让 LVGL 重画
 *
 * @note   GC0308 输出的是**大端** RGB565，LVGL9 的画布缓冲要**本机小端**，
 *         所以默认逐像素交换高低字节（APP_CAM_PREVIEW_BYTE_SWAP）。
 */
static void cam_blit_frame(const camera_fb_t *fb)
{
    if (s_prev_buf == NULL || fb == NULL || fb->buf == NULL) {
        return;
    }
    if (fb->format != PIXFORMAT_RGB565) {
        return;                             /* 只认 RGB565（camera_init_photo 已固定） */
    }

    size_t px = (size_t)fb->width * fb->height;
    if (px * 2U > APP_CAM_PREVIEW_BUF_SIZE) {
        px = APP_CAM_PREVIEW_BUF_SIZE / 2U; /* 理论上不会发生（都是 320x240） */
    }

    if (APP_CAM_PREVIEW_BYTE_SWAP) {
        const uint16_t *src = (const uint16_t *)fb->buf;
        uint16_t       *dst = (uint16_t *)s_prev_buf;
        for (size_t i = 0; i < px; i++) {
            dst[i] = (uint16_t)((src[i] >> 8) | (src[i] << 8));
        }
    } else {
        memcpy(s_prev_buf, fb->buf, px * 2U);
    }

    /* 只改内容 + 标脏，真正的渲染由 LVGL 任务在自己那边做 */
    if (lvgl_port_lock(CAM_LOCK_MS)) {
        if (s_canvas != NULL) {
            lv_obj_invalidate(s_canvas);
        }
        lvgl_port_unlock();
    }
}

/* ============================ 弹窗 ============================ */

/**
 * @brief  关闭当前弹窗（子控件随遮罩一起删掉）
 * @note   调用者需持有 LVGL 锁（递归锁，重复加锁安全）
 */
static void cam_dlg_close(void)
{
    if (s_dlg != NULL) {
        lv_obj_delete(s_dlg);
        s_dlg = NULL;
    }
    s_dlg_kind = DLG_NONE;
}

/**
 * @brief  关弹窗并把画面解冻（“覆盖 / 重试”这类路径要恢复预览）
 */
static void cam_dlg_close_and_resume(void)
{
    cam_dlg_close();
    s_frozen = false;
}

/* --- 弹窗按钮回调（都在 LVGL 任务上下文里跑，已持锁） --- */

/** 【A 直接上传】：投递识图请求 -> 回对话页 */
static void cam_dlg_upload_cb(lv_event_t *e)
{
    (void)e;
    cam_dlg_close();

    /* 复用 app_vision：它只投递请求，真正发 HTTPS 的是网络任务 */
    esp_err_t err = app_vision_request_upload(APP_VISION_PROMPT_DEFAULT);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "识图请求投递失败: %s", esp_err_to_name(err));
        app_bus_post_chat(CHAT_MSG_ERROR, "图片发送失败（网络任务忙）");
        app_vision_clear();                 /* 失败也要释放，绝不留悬空缓存 */
    } else {
        /* 上传期间先把状态推进到“等 AI 回复”，
         * 免得用户在这几秒里按录音键又开一轮录音（串行约束，需求 8） */
        app_bus_set_state(APP_STATE_LLM_REQUEST);
        app_bus_post_chat(CHAT_MSG_STATUS, "图片发送中...");
    }

    ESP_LOGI(TAG, "分支A：直接上传图片");
    cam_close_page();
}

/** 【B 暂存待录音】：图片留在 PSRAM，回对话页等录音 */
static void cam_dlg_hold_cb(lv_event_t *e)
{
    (void)e;
    cam_dlg_close();

    ESP_LOGI(TAG, "分支B：暂存图片（%u 字节），等待录音搭配",
             (unsigned)app_vision_pending_len());

    cam_close_page();

    /* 给用户一句可见的提示（走界面的 AI 气泡通道，不会被状态行定时器冲掉）。
     * 缓冲放静态区：LVGL 任务栈只有 7KB，这类文本没必要压在栈上。 */
    snprintf(s_hold_hint, sizeof(s_hold_hint), "%s",
             "已暂存一张图片，按住按键说话，我会把图片和你说的话一起发给 AI。");
    app_chat_ui_add_message(false, s_hold_hint);
}

/** 【覆盖】：允许覆盖旧缓存并重新抓一张 */
static void cam_dlg_overwrite_cb(lv_event_t *e)
{
    (void)e;
    s_overwrite_ok = true;
    s_capture_req  = true;                  /* 让预览任务再抓一张 */
    cam_dlg_close_and_resume();
    ESP_LOGI(TAG, "确认覆盖旧缓存图片");
}

/** 【重试】（抓图失败）：重新抓一张 */
static void cam_dlg_retry_cb(lv_event_t *e)
{
    (void)e;
    s_capture_req = true;
    cam_dlg_close_and_resume();
    ESP_LOGI(TAG, "重试抓拍");
}

/** 【返回】：关弹窗；拍照页开着就一起关掉 */
static void cam_dlg_back_cb(lv_event_t *e)
{
    (void)e;
    cam_dlg_close();
    if (s_active) {
        cam_close_page();
    }
}

/** 【返回】（选择弹窗）：不要这张图了——丢掉刚缓存的那一帧，回到预览画面 */
static void cam_dlg_discard_cb(lv_event_t *e)
{
    (void)e;
    cam_dlg_close();

    /* 缓存里的 JPEG 已经没人要了，立刻释放（不做的话这张图会一直占着
     * PSRAM，直到下次抓拍覆盖或上传；用户点“返回”就是要它消失） */
    app_vision_clear();

    /* 解冻画面：预览任务下一帧就会重新刷预览（抓拍时被 s_frozen 冻结了） */
    s_frozen = false;

    app_power_notify_activity();
    ESP_LOGI(TAG, "用户点【返回】：已丢弃本次抓拍，回到预览画面");
}

/**
 * @brief  裁一段说明文字（供弹窗用）
 *
 * @param  btn_m/cb_m 第三个按钮（只有 DLG_CHOICE 用，其余留 NULL）
 */
static const char *cam_dlg_text(cam_dlg_t kind, const char **title,
                                const char **btn_l, lv_event_cb_t *cb_l,
                                const char **btn_r, lv_event_cb_t *cb_r,
                                const char **btn_m, lv_event_cb_t *cb_m)
{
    switch (kind) {
    case DLG_CHOICE:
        *title = "拍到了";
        *btn_l = "直接上传";  *cb_l = cam_dlg_upload_cb;
        *btn_r = "暂存待录音"; *cb_r = cam_dlg_hold_cb;
        /* 第三个按钮：不发送，丢掉这张图回预览继续取景 */
        *btn_m = "返回";      *cb_m = cam_dlg_discard_cb;
        return "要把这张图发给 AI，还是先存着，等你说话时一起发？";

    case DLG_OVERWRITE:
        *title = "已有暂存图片";
        *btn_l = "覆盖";      *cb_l = cam_dlg_overwrite_cb;
        *btn_r = "取消";      *cb_r = cam_dlg_back_cb;
        return "已经存着一张图片，重新拍会覆盖它。要继续吗？";

    case DLG_ERR_MEM:
        *title = "内存不足";
        *btn_r = "返回";      *cb_r = cam_dlg_back_cb;
        return "内部内存不足，已停止拍照并释放相机资源。";

    case DLG_ERR_CAM:
        *title = "相机启动失败";
        *btn_r = "返回";      *cb_r = cam_dlg_back_cb;
        return "请检查排线/供电；若反复失败，多为内部内存不足（DMA 要连续块）。";

    case DLG_ERR_CAP:
        *title = "抓图失败";
        *btn_l = "重试";      *cb_l = cam_dlg_retry_cb;
        *btn_r = "返回";      *cb_r = cam_dlg_back_cb;
        return "没有拿到有效图像（编码失败或缓冲区不足）。";

    default:
        return NULL;
    }
}

/**
 * @brief  打开弹窗（样式与聊天页的「WiFi未连接」提示保持一致）
 *
 * @note   调用者需持有 LVGL 锁；本函数内部再加一次（递归锁）以保证入口安全。
 */
static void cam_dlg_open(cam_dlg_t kind)
{
    if (s_dlg != NULL || kind == DLG_NONE) {
        return;                             /* 只允许一个弹窗 */
    }
    if (!lvgl_port_lock(CAM_LOCK_MS)) {
        return;
    }

    const char   *title = NULL;
    const char   *btn_l = NULL;
    lv_event_cb_t cb_l  = NULL;
    const char   *btn_r = NULL;
    lv_event_cb_t cb_r  = NULL;
    const char   *btn_m = NULL;
    lv_event_cb_t cb_m  = NULL;
    const char   *desc  = cam_dlg_text(kind, &title, &btn_l, &cb_l,
                                       &btn_r, &cb_r, &btn_m, &cb_m);
    if (desc == NULL) {
        lvgl_port_unlock();
        return;
    }

    /* 有拍照页就挂在拍照页上，否则挂当前 screen（进页失败时用） */
    lv_obj_t *parent = (s_scr != NULL) ? s_scr : lv_screen_active();

    /* 1. 遮罩：吃掉下层点击 */
    lv_obj_t *mask = lv_obj_create(parent);
    lv_obj_set_size(mask, LV_PCT(100), LV_PCT(100));
    lv_obj_center(mask);
    lv_obj_set_style_bg_color(mask, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(mask, LV_OPA_60, LV_PART_MAIN);
    lv_obj_set_style_border_width(mask, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(mask, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(mask, 0, LV_PART_MAIN);
    lv_obj_set_scrollable(mask, false);

    /* 有第三个按钮（返回）时面板加高一行，其余弹窗尺寸不变 */
    const bool       has_back = (btn_m != NULL && cb_m != NULL);
    const lv_coord_t btn_row_y = has_back ? -40 : 0;    /* 左右两个按钮上移一行 */

    /* 2. 面板 */
    lv_obj_t *panel = lv_obj_create(mask);
    lv_obj_set_size(panel, 280, has_back ? 200 : 160);
    lv_obj_center(panel);
    lv_obj_set_style_radius(panel, 10, LV_PART_MAIN);
    lv_obj_set_style_bg_color(panel, lv_color_hex(APP_COLOR_PANEL), LV_PART_MAIN);
    lv_obj_set_style_border_width(panel, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(panel, lv_color_hex(APP_COLOR_WARN), LV_PART_MAIN);
    lv_obj_set_style_pad_all(panel, 10, LV_PART_MAIN);
    lv_obj_set_scrollable(panel, false);

    /* 3. 标题 */
    lv_obj_t *t = lv_label_create(panel);
    lv_label_set_text(t, title);
    if (s_font != NULL) {
        lv_obj_set_style_text_font(t, s_font, LV_PART_MAIN);
    }
    lv_obj_set_style_text_color(t, lv_color_hex(APP_COLOR_WARN), LV_PART_MAIN);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 0);

    /* 4. 说明（定宽 + 自动换行） */
    lv_obj_t *d = lv_label_create(panel);
    lv_label_set_text(d, desc);
    if (s_font != NULL) {
        lv_obj_set_style_text_font(d, s_font, LV_PART_MAIN);
    }
    lv_obj_set_style_text_color(d, lv_color_hex(APP_COLOR_TEXT), LV_PART_MAIN);
    lv_obj_set_style_text_align(d, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_width(d, 250);
    lv_label_set_long_mode(d, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_align(d, LV_ALIGN_TOP_MID, 0, 30);

    /* 5. 按钮（左主操作、右次操作；有第三个按钮时单独占最下面一行） */
    if (btn_l != NULL && cb_l != NULL) {
        lv_obj_t *b = lv_button_create(panel);
        lv_obj_set_size(b, 116, 32);
        lv_obj_align(b, LV_ALIGN_BOTTOM_LEFT, 4, btn_row_y);
        lv_obj_set_style_radius(b, 6, LV_PART_MAIN);
        lv_obj_set_style_bg_color(b, lv_color_hex(APP_COLOR_USER_BUBBLE), LV_PART_MAIN);
        lv_obj_add_event_cb(b, cb_l, LV_EVENT_CLICKED, NULL);

        lv_obj_t *bl = lv_label_create(b);
        lv_label_set_text(bl, btn_l);
        if (s_font != NULL) {
            lv_obj_set_style_text_font(bl, s_font, LV_PART_MAIN);
        }
        lv_obj_set_style_text_color(bl, lv_color_hex(APP_COLOR_TEXT), LV_PART_MAIN);
        lv_obj_center(bl);
    }

    if (btn_r != NULL && cb_r != NULL) {
        lv_obj_t *b = lv_button_create(panel);
        lv_obj_set_size(b, 116, 32);
        lv_obj_align(b, LV_ALIGN_BOTTOM_RIGHT, -4, btn_row_y);
        lv_obj_set_style_radius(b, 6, LV_PART_MAIN);
        lv_obj_set_style_bg_color(b, lv_color_hex(APP_COLOR_AI_BUBBLE), LV_PART_MAIN);
        lv_obj_add_event_cb(b, cb_r, LV_EVENT_CLICKED, NULL);

        lv_obj_t *bl = lv_label_create(b);
        lv_label_set_text(bl, btn_r);
        if (s_font != NULL) {
            lv_obj_set_style_text_font(bl, s_font, LV_PART_MAIN);
        }
        lv_obj_set_style_text_color(bl, lv_color_hex(APP_COLOR_TEXT), LV_PART_MAIN);
        lv_obj_center(bl);
    }

    /* 第三个按钮：整行宽的【返回】（不发送，回预览） */
    if (has_back) {
        lv_obj_t *b = lv_button_create(panel);
        lv_obj_set_size(b, 260, 32);
        lv_obj_align(b, LV_ALIGN_BOTTOM_MID, 0, 0);
        lv_obj_set_style_radius(b, 6, LV_PART_MAIN);
        lv_obj_set_style_bg_color(b, lv_color_hex(APP_COLOR_TOPBAR), LV_PART_MAIN);
        lv_obj_add_event_cb(b, cb_m, LV_EVENT_CLICKED, NULL);

        lv_obj_t *bl = lv_label_create(b);
        lv_label_set_text(bl, btn_m);
        if (s_font != NULL) {
            lv_obj_set_style_text_font(bl, s_font, LV_PART_MAIN);
        }
        lv_obj_set_style_text_color(bl, lv_color_hex(APP_COLOR_TEXT), LV_PART_MAIN);
        lv_obj_center(bl);
    }

    s_dlg      = mask;
    s_dlg_kind = kind;

    lvgl_port_unlock();
    ESP_LOGI(TAG, "弹窗：%s", title);
}

/* ============================ 抓拍（JPEG 编码） ============================ */

/** JPEG 输出汇聚：把 fmt2jpg_cb 吐出来的分片拼进我们自己的 PSRAM 缓冲 */
typedef struct {
    uint8_t *buf;       /*!< 目标缓冲【PSRAM】 */
    size_t   cap;       /*!< 容量 */
    size_t   len;       /*!< 已写入字节数 */
    bool     overflow;  /*!< 超出容量（本次抓拍作废） */
} cam_jpg_sink_t;

/**
 * @brief  fmt2jpg_cb 的输出回调
 * @return 实际接收的字节数（< len 表示装不下，编码器会就此收尾）
 */
static size_t cam_jpg_sink_cb(void *arg, size_t index, const void *data, size_t len)
{
    cam_jpg_sink_t *s = (cam_jpg_sink_t *)arg;
    if (s == NULL || data == NULL || len == 0) {
        return 0;
    }
    if (index >= s->cap) {
        s->overflow = true;
        return 0;
    }
    size_t n = len;
    if (index + n > s->cap) {
        n = s->cap - index;
        s->overflow = true;
    }
    memcpy(s->buf + index, data, n);
    s->len = index + n;
    return n;
}

/**
 * @brief  内存不足时立刻停掉取景：冻结画面 + 让预览任务自行退出
 *
 * @note   只是“撤掉源头”，不去 join——本函数就跑在预览任务里，
 *         不能等自己退出。用户点【返回】时 cam_close_page() 会正常收尾
 *         （此时任务已经退出，只需 camera_deinit + free 画布缓冲）。
 *         这样“停止拍照、释放资源”是真的停下来了，而不是继续空转取帧。
 */
static void cam_stop_for_oom(void)
{
    s_frozen   = true;
    s_task_run = false;
    ESP_LOGW(TAG, "内存不足：已停止取景（等待用户返回以释放相机资源）");
}

/**
 * @brief  把当前帧编码成 JPEG 并存进 app_vision 的缓存（接管所有权）
 *
 * @param  fb 当前帧（在预览任务上下文里，帧还没归还）
 */
static void cam_encode_and_cache(const camera_fb_t *fb)
{
    /* ---- 1. 内存闸门（编码器自己还要一点临时堆，先看余量） ---- */
    if (!cam_mem_ok("抓拍前")) {
        cam_stop_for_oom();
        cam_dlg_open(DLG_ERR_MEM);
        return;
    }

    /* ---- 2. JPEG 目标缓冲【PSRAM】 ---- */
    uint8_t *jpg = (uint8_t *)heap_caps_malloc(APP_CAM_JPEG_MAX,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (jpg == NULL) {
        ESP_LOGE(TAG, "JPEG 缓冲分配失败（%d 字节 PSRAM）", APP_CAM_JPEG_MAX);
        cam_stop_for_oom();
        cam_dlg_open(DLG_ERR_MEM);
        return;
    }

    /* ---- 3. 软件编码：RGB565 -> JPEG（GC0308 无 JPEG 输出，见 camera_init_photo 注释） ---- */
    cam_jpg_sink_t sink = { .buf = jpg, .cap = APP_CAM_JPEG_MAX, .len = 0, .overflow = false };
    app_mem_peak_begin();
    const bool ok = fmt2jpg_cb(fb->buf, fb->len, fb->width, fb->height, fb->format,
                              APP_CAM_JPEG_QUALITY, cam_jpg_sink_cb, &sink);
    app_mem_peak_end("JPEG 编码");

    if (!ok || sink.len == 0 || sink.overflow) {
        ESP_LOGE(TAG, "JPEG 编码失败（ok=%d，%u 字节，溢出=%d）",
                 (int)ok, (unsigned)sink.len, (int)sink.overflow);
        free(jpg);                          /* 【PSRAM】失败立刻释放 */
        cam_dlg_open(DLG_ERR_CAP);
        return;
    }

    /* ---- 4. 画面定格在“抓到的这一帧”上 ---- */
    cam_blit_frame(fb);
    s_frozen = true;

    /* ---- 5. 交给缓存模块（拍照页不再持有这个指针） ---- */
    esp_err_t err = app_vision_set_jpeg(jpg, sink.len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "缓存图片失败: %s", esp_err_to_name(err));
        free(jpg);                          /* set 失败时所有权还在我们手里 */
        cam_dlg_open(DLG_ERR_CAP);
        return;
    }

    ESP_LOGI(TAG, "抓拍完成：JPEG %u 字节（%dx%d，quality %d）【PSRAM】",
             (unsigned)sink.len, (int)fb->width, (int)fb->height, APP_CAM_JPEG_QUALITY);

    /* ---- 6. 询问怎么用这张图 ---- */
    cam_dlg_open(DLG_CHOICE);
}

/* ============================ 预览任务 ============================ */

/**
 * @brief  预览 + 抓拍任务（栈在 PSRAM）
 *
 * @note   预览、抓拍**串行**在同一个任务里完成：
 *         取帧 ->（这次有抓拍请求就编码，否则刷预览）-> 归还帧 -> 睡到下一帧。
 *         这样永远不会出现“一边预览一边抓拍”把内存峰值叠起来的情况（需求 8）。
 */
static void cam_task(void *arg)
{
    (void)arg;
    const TickType_t period = pdMS_TO_TICKS(1000 / APP_CAM_PREVIEW_FPS);

    ESP_LOGI(TAG, "预览任务启动（%dfps，栈在 PSRAM）", APP_CAM_PREVIEW_FPS);

    uint32_t ticks = 0;
    while (s_task_run) {
        TickType_t start = xTaskGetTickCount();

        /* 取景期间别让自动省电把屏幕暗掉：每 ~2 秒刷新一次“用户还在操作”。
         * 只是写一个时间戳，没有内存分配，也不会抢 LVGL。 */
        if (++ticks % (APP_CAM_PREVIEW_FPS * 2U) == 0U) {
            app_power_notify_activity();
        }

        camera_fb_t *fb = camera_get_frame();
        if (fb == NULL) {
            ESP_LOGW(TAG, "取帧失败");
            vTaskDelay(pdMS_TO_TICKS(30));
            continue;
        }

        if (s_capture_req && !s_frozen) {
            s_capture_req = false;

            /* 已有缓存图片且用户还没确认覆盖：先问一句，不做编码 */
            if (app_vision_has_pending() && !s_overwrite_ok) {
                cam_dlg_open(DLG_OVERWRITE);
            } else {
                s_overwrite_ok = false;
                cam_encode_and_cache(fb);
            }
        } else if (!s_frozen) {
            cam_blit_frame(fb);
        } else {
            s_capture_req = false;          /* 已定格：忽略残留的抓拍请求 */
        }

        camera_return_frame(fb);            /* 帧缓冲还给驱动（PSRAM） */

        TickType_t used = xTaskGetTickCount() - start;
        if (used < period) {
            vTaskDelay(period - used);
        } else {
            vTaskDelay(1);
        }
    }

    ESP_LOGI(TAG, "预览任务退出");
    s_task = NULL;
    vTaskDelete(NULL);
}

/* ============================ 页面开关 ============================ */

/**
 * @brief  关闭拍照页：停任务 -> 关相机 -> 释放画布缓冲 -> 回对话页
 *
 * @note   调用者需持有 LVGL 锁；重复调用安全。
 *         顺序很重要：先让预览任务退出（它会 camera_get_frame），
 *         再 camera_deinit()，否则会把正在使用的帧缓冲释放掉。
 */
static void cam_close_page(void)
{
    if (!lvgl_port_lock(CAM_LOCK_MS)) {
        ESP_LOGE(TAG, "关页取锁失败");
        return;
    }

    cam_dlg_close();

    /* 1. 停预览任务 */
    s_task_run = false;
    for (int i = 0; i < (CAM_TASK_EXIT_MS / 10) && s_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (s_task != NULL) {
        ESP_LOGE(TAG, "预览任务未在 %d ms 内退出，强制删除", CAM_TASK_EXIT_MS);
        vTaskDelete(s_task);
        s_task = NULL;
    }

    /* 2. 关摄像头：两块 150KB 帧缓冲还给 PSRAM，30KB(改后 15KB) DMA 缓冲还给内部堆，
     *    同时给 DVP 掉电。这里打一行“归还后”的内部堆状态 —— 它就是
     *    “上一帧资源到底有没有释放”最直接的证据（正常应回到进页前的水平）。 */
    camera_deinit();
    ESP_LOGI(TAG, "相机已关闭：内部 SRAM %u 字节（最大块 %u）/ PSRAM %u 字节",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    /* 3. 界面：先切回对话页，再删掉预览页
     *    （画布还在引用 s_prev_buf，所以删完界面才允许 free 它） */
    if (s_scr != NULL) {
        app_chat_ui_show();
        s_canvas = NULL;
        s_hint   = NULL;
        lv_obj_delete(s_scr);
        s_scr = NULL;
    }

    /* 4. 释放预览画布缓冲【PSRAM】 */
    if (s_prev_buf != NULL) {
        free(s_prev_buf);
        s_prev_buf = NULL;
    }

    s_active       = false;
    s_frozen       = false;
    s_capture_req  = false;
    s_overwrite_ok = false;

    /* 5. 录音键恢复（图片缓存**不**在这里清：分支 B 要留到录音那一步） */
    app_bus_set_ui_page(false);

    lvgl_port_unlock();

    app_mem_log_brief("拍照页退出");
    ESP_LOGI(TAG, "已退出拍照页（图片缓存：%s）",
             app_vision_has_pending() ? "保留" : "无");
}

/** 【返回】按钮：取消本次抓拍（清缓存），退出预览 */
static void cam_back_cb(lv_event_t *e)
{
    (void)e;
    ESP_LOGI(TAG, "用户点【返回】，退出拍照页");
    cam_close_page();
}

/** 顶栏文字按钮样式（与对话页的【设置】按钮一致的手感） */
static lv_obj_t *cam_make_text_button(lv_obj_t *parent, const char *text, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(btn, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(btn, 4, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(btn, 6, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(btn, 2, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(btn, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_color(btn, lv_color_hex(APP_COLOR_WARN), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_30, LV_STATE_PRESSED);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    if (s_font != NULL) {
        lv_obj_set_style_text_font(lbl, s_font, LV_PART_MAIN);
    }
    lv_obj_set_style_text_color(lbl, lv_color_hex(APP_COLOR_TEXT), LV_PART_MAIN);
    lv_obj_center(lbl);
    return btn;
}

/**
 * @brief  建预览页界面（画面 + 顶栏 + 底部提示）
 * @return ESP_OK；ESP_ERR_NO_MEM 画布缓冲分配失败
 */
static esp_err_t cam_build_page(void)
{
    /* 预览画布缓冲【PSRAM】——本模块唯一的大块内存 */
    s_prev_buf = (uint8_t *)heap_caps_malloc(APP_CAM_PREVIEW_BUF_SIZE,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_prev_buf == NULL) {
        ESP_LOGE(TAG, "预览缓冲分配失败（%d 字节 PSRAM）", APP_CAM_PREVIEW_BUF_SIZE);
        return ESP_ERR_NO_MEM;
    }
    memset(s_prev_buf, 0, APP_CAM_PREVIEW_BUF_SIZE);   /* 先黑屏，别闪花屏 */

    s_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_scr, 0, LV_PART_MAIN);
    lv_obj_set_scrollable(s_scr, false);
    lv_screen_load(s_scr);

    /* 画面：画布直接以 s_prev_buf 为像素缓冲（RGB565，320x240，正好铺满屏幕） */
    s_canvas = lv_canvas_create(s_scr);
    lv_canvas_set_buffer(s_canvas, s_prev_buf, CAM_W, CAM_H, LV_COLOR_FORMAT_RGB565);
    lv_obj_set_pos(s_canvas, 0, 0);
    lv_obj_set_size(s_canvas, CAM_W, CAM_H);
    lv_obj_set_style_pad_all(s_canvas, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_canvas, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(s_canvas, 0, LV_PART_MAIN);
    lv_obj_set_scrollable(s_canvas, false);

    /* 顶栏（半透明，别挡住太多画面） */
    lv_obj_t *top = lv_obj_create(s_scr);
    lv_obj_set_size(top, LV_PCT(100), APP_CHAT_TOPBAR_H);
    lv_obj_align(top, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(top, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(top, LV_OPA_50, LV_PART_MAIN);
    lv_obj_set_style_border_width(top, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(top, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(top, 0, LV_PART_MAIN);
    lv_obj_set_scrollable(top, false);

    cam_make_text_button(top, "返回", cam_back_cb);

    lv_obj_t *title = lv_label_create(top);
    lv_label_set_text(title, "拍照");
    if (s_font != NULL) {
        lv_obj_set_style_text_font(title, s_font, LV_PART_MAIN);
    }
    lv_obj_set_style_text_color(title, lv_color_hex(APP_COLOR_TEXT), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_CENTER, 0, 0);

    /* 底部提示条 */
    s_hint = lv_label_create(s_scr);
    lv_label_set_text(s_hint, "按 IO0 拍照");
    if (s_font != NULL) {
        lv_obj_set_style_text_font(s_hint, s_font, LV_PART_MAIN);
    }
    lv_obj_set_style_text_color(s_hint, lv_color_hex(APP_COLOR_WARN), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_hint, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_hint, LV_OPA_50, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_hint, 3, LV_PART_MAIN);
    lv_obj_align(s_hint, LV_ALIGN_BOTTOM_MID, 0, -4);

    return ESP_OK;
}

/* ============================ 对外接口 ============================ */

esp_err_t app_cam_ui_init(const lv_font_t *cn_font)
{
    s_font = cn_font;
    ESP_LOGI(TAG, "拍照预览模块就绪（%dx%d，%dfps，画布缓冲 %d KB PSRAM）",
             CAM_W, CAM_H, APP_CAM_PREVIEW_FPS, APP_CAM_PREVIEW_BUF_SIZE / 1024);
    return ESP_OK;
}

bool app_cam_ui_is_active(void)
{
    return s_active;
}

void app_cam_ui_open(void)
{
    if (s_active) {
        ESP_LOGW(TAG, "拍照页已经打开了");
        return;
    }

    /* 0. 内存闸门：内部 SRAM 不足就直接拒绝（需求 9） */
    if (!cam_mem_ok("进拍照页")) {
        app_bus_post_chat(CHAT_MSG_ERROR, "内存不足，无法打开相机");
        cam_dlg_open(DLG_ERR_MEM);
        return;
    }

    if (!lvgl_port_lock(CAM_LOCK_MS)) {
        ESP_LOGE(TAG, "进页取锁失败");
        return;
    }

    /* 1. 相机（320x240 RGB565，帧缓冲在 PSRAM） */
    esp_err_t err = camera_init_photo();
    if (err != ESP_OK) {
        lvgl_port_unlock();
        ESP_LOGE(TAG, "相机初始化失败: %s", esp_err_to_name(err));
        app_bus_post_chat(CHAT_MSG_ERROR, "相机启动失败");
        cam_dlg_open(DLG_ERR_CAM);
        return;
    }

    /* 2. 界面 */
    err = cam_build_page();
    if (err != ESP_OK) {
        lvgl_port_unlock();
        camera_deinit();                    /* 界面没建成也要把相机退掉 */
        app_bus_post_chat(CHAT_MSG_ERROR, "内存不足，无法打开相机");
        cam_dlg_open(DLG_ERR_MEM);
        return;
    }

    /* 3. 预览任务（栈放 PSRAM，Core 1，优先级低于按键/音频） */
    s_task_run    = true;
    s_capture_req = false;
    s_frozen      = false;
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(cam_task, "app_cam",
                                                    APP_CAM_TASK_STACK, NULL,
                                                    APP_CAM_TASK_PRIO, &s_task,
                                                    APP_CAM_TASK_CORE,
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        s_task_run = false;
        s_task     = NULL;
        lvgl_port_unlock();
        ESP_LOGE(TAG, "预览任务创建失败");
        camera_deinit();
        if (s_scr != NULL) {
            lv_obj_delete(s_scr);
            s_scr = NULL;
        }
        if (s_prev_buf != NULL) {
            free(s_prev_buf);
            s_prev_buf = NULL;
        }
        app_chat_ui_show();
        cam_dlg_open(DLG_ERR_MEM);
        return;
    }

    s_active = true;

    /* 4. 预览期间录音键改为“抓拍键”：置二级页标记，原录音逻辑自然不会启动；
     *    同时刷新一次活动时间，别让自动省电在取景时把屏幕暗掉。 */
    app_bus_set_ui_page(true);
    app_power_notify_activity();

    lvgl_port_unlock();

    app_mem_log_brief("拍照页打开");
    ESP_LOGI(TAG, "已进入拍照预览页（按键：IO0 抓拍 / 【返回】退出）");
}

esp_err_t app_cam_ui_capture(void)
{
    if (!s_active) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_dlg_kind != DLG_NONE) {
        return ESP_ERR_INVALID_STATE;       /* 弹窗没关：先让用户做选择 */
    }
    if (s_frozen) {
        return ESP_ERR_INVALID_STATE;       /* 已经定格在上一张 */
    }
    s_capture_req = true;
    app_power_notify_activity();
    ESP_LOGI(TAG, "IO0 按下：已请求抓拍");
    return ESP_OK;
}
