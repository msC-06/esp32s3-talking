/**
 * @file    app_vision.c
 * @brief   图像缓存状态机实现（见 app_vision.h 的设计说明）
 */

#include <stdlib.h>
#include <string.h>

#include "app_vision.h"
#include "app_config.h"

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "mbedtls/base64.h"

static const char *TAG = "APP_VISION";

/** 取锁超时（毫秒）：临界区只有指针交换/base64 编码，200ms 极其宽裕 */
#define VISION_LOCK_MS      200
/** 识图请求队列长度：界面上一次只会发一个，2 条足够 */
#define VISION_REQ_QUEUE_LEN 2

/* ============================ 内部状态 ============================ */

/** 保护下面两个变量的锁（读者：网络任务；写者：拍照页任务 / 网络任务） */
static SemaphoreHandle_t s_lock = NULL;
/** 识图请求队列（界面 -> 网络任务） */
static QueueHandle_t     s_req_q = NULL;

/** 已缓存的 JPEG【PSRAM】：所有权在本模块，永远由 set/clear 成对管理 */
static uint8_t          *s_jpeg = NULL;
/** 已缓存 JPEG 的字节数 */
static size_t            s_len  = 0;

/* ============================ 初始化 ============================ */

esp_err_t app_vision_init(void)
{
    if (s_lock != NULL) {
        return ESP_OK;                      /* 重复调用安全 */
    }

    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        ESP_LOGE(TAG, "创建互斥锁失败");
        return ESP_ERR_NO_MEM;
    }

    /* 请求里只有一个 kind + 128 字节文本，队列放 PSRAM 也行；
     * 但这点体积（<300B）留在内部堆更省事，也避免 PSRAM 上的原子性顾虑。 */
    s_req_q = xQueueCreate(VISION_REQ_QUEUE_LEN, sizeof(app_vision_req_t));
    if (s_req_q == NULL) {
        ESP_LOGE(TAG, "创建识图请求队列失败");
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "图像缓存模块就绪（JPEG 缓存上限 %d KB，PSRAM）",
             APP_CAM_JPEG_MAX / 1024);
    return ESP_OK;
}

QueueHandle_t app_vision_queue(void)
{
    return s_req_q;
}

/* ============================ 缓存管理 ============================ */

esp_err_t app_vision_set_jpeg(uint8_t *jpeg, size_t len)
{
    if (jpeg == NULL || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_lock == NULL) {
        ESP_LOGE(TAG, "模块未初始化");
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t *old = NULL;
    size_t   old_len = 0;

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(VISION_LOCK_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "取锁超时，放弃缓存");
        return ESP_ERR_TIMEOUT;
    }
    old     = s_jpeg;
    old_len = s_len;
    s_jpeg  = jpeg;                          /* 接管所有权 */
    s_len   = len;
    xSemaphoreGive(s_lock);

    if (old != NULL) {
        ESP_LOGW(TAG, "覆盖旧缓存图片（%u 字节 -> %u 字节）",
                 (unsigned)old_len, (unsigned)len);
        free(old);                           /* 【PSRAM】旧缓冲立刻释放 */
    }

    ESP_LOGI(TAG, "已缓存图像 %u 字节【PSRAM】，标记：等待上传/等待录音", (unsigned)len);
    return ESP_OK;
}

bool app_vision_has_pending(void)
{
    if (s_lock == NULL) {
        return false;
    }
    bool has = false;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(VISION_LOCK_MS)) == pdTRUE) {
        has = (s_jpeg != NULL && s_len > 0);
        xSemaphoreGive(s_lock);
    }
    return has;
}

size_t app_vision_pending_len(void)
{
    if (s_lock == NULL) {
        return 0;
    }
    size_t len = 0;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(VISION_LOCK_MS)) == pdTRUE) {
        len = s_len;
        xSemaphoreGive(s_lock);
    }
    return len;
}

void app_vision_clear(void)
{
    if (s_lock == NULL) {
        return;
    }

    uint8_t *old = NULL;
    size_t   len = 0;

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(VISION_LOCK_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "取锁超时，缓存指针残留（下次 set 会覆盖）");
        return;
    }
    old    = s_jpeg;
    len    = s_len;
    s_jpeg = NULL;
    s_len  = 0;
    xSemaphoreGive(s_lock);

    if (old != NULL) {
        free(old);                           /* 【PSRAM】 */
        ESP_LOGI(TAG, "已释放图像缓存 %u 字节，清除「已缓存图像」标记", (unsigned)len);
    }
}

/* ============================ base64 / 上传请求 ============================ */

char *app_vision_build_data_url(size_t *out_len)
{
    if (out_len != NULL) {
        *out_len = 0;
    }
    if (s_lock == NULL) {
        return NULL;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(VISION_LOCK_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "取锁超时，无法编码图片");
        return NULL;
    }

    if (s_jpeg == NULL || s_len == 0) {
        xSemaphoreGive(s_lock);
        ESP_LOGW(TAG, "没有缓存图片，跳过编码");
        return NULL;
    }

    const size_t prefix_len = sizeof(APP_VISION_DATA_URL_PREFIX) - 1;
    /* base64 长度 = 4 * ceil(n/3)，再留 1 字节给 '\0' */
    const size_t b64_cap = 4 * ((s_len + 2) / 3) + 1;
    const size_t cap     = prefix_len + b64_cap;

    /* 【PSRAM】临时缓冲：发完请求立刻 free（app_net 负责） */
    char *url = (char *)heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (url == NULL) {
        xSemaphoreGive(s_lock);
        ESP_LOGE(TAG, "data URL 缓冲分配失败（需要 %u 字节 PSRAM）", (unsigned)cap);
        return NULL;
    }

    memcpy(url, APP_VISION_DATA_URL_PREFIX, prefix_len);

    size_t    olen = 0;
    const int rc   = mbedtls_base64_encode((unsigned char *)url + prefix_len,
                                           b64_cap, &olen, s_jpeg, s_len);
    /* 编码期间必须持锁：否则别的任务 clear 掉 s_jpeg 就会踩到已释放的内存 */
    xSemaphoreGive(s_lock);

    if (rc != 0) {
        ESP_LOGE(TAG, "base64 编码失败（rc=%d，源 %u 字节）", rc, (unsigned)s_len);
        free(url);
        return NULL;
    }

    url[prefix_len + olen] = '\0';
    if (out_len != NULL) {
        *out_len = prefix_len + olen;
    }
    ESP_LOGI(TAG, "识图 data URL 就绪：JPEG %u 字节 -> %u 字符【PSRAM】",
             (unsigned)s_len, (unsigned)(prefix_len + olen));
    return url;
}

esp_err_t app_vision_request_upload(const char *text)
{
    if (s_req_q == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!app_vision_has_pending()) {
        ESP_LOGW(TAG, "没有缓存图片，忽略上传请求");
        return ESP_ERR_INVALID_STATE;
    }

    app_vision_req_t req;
    memset(&req, 0, sizeof(req));
    req.kind = APP_VISION_REQ_UPLOAD_NOW;
    if (text != NULL && text[0] != '\0') {
        strncpy(req.text, text, sizeof(req.text) - 1);
    } else {
        strncpy(req.text, APP_VISION_PROMPT_DEFAULT, sizeof(req.text) - 1);
    }

    if (xQueueSend(s_req_q, &req, 0) != pdTRUE) {
        ESP_LOGW(TAG, "识图请求队列已满（网络任务正忙）");
        return ESP_ERR_TIMEOUT;
    }

    ESP_LOGI(TAG, "已投递识图请求：\"%s\"", req.text);
    return ESP_OK;
}
