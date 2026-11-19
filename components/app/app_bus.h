/**
 * @file    app_bus.h
 * @brief   应用总线：业务状态机 + 各任务之间的 FreeRTOS 队列（消息定义与投递接口）
 *
 * 分层：app 层。所有跨任务通信都走这里，模块之间不直接持有对方的队列句柄。
 *
 * 队列一览（对应设计文档“双核任务划分”）：
 *   key_event_queue   按键事件        app_key(esp_timer)     -> app_key_task
 *   audio_ctrl_queue  录音启停命令    app_key_task           -> app_audio_task
 *   pcm_queue         录音 PCM 数据   app_audio_task         -> app_net_task
 *   asr_result_queue  ASR 识别结果    app_net_task           -> app_key_task
 *   llm_result_queue  LLM 回复结果    app_net_task           -> app_key_task
 *   chat_msg_queue    聊天/状态消息   任意任务               -> app_chat_ui(LVGL 定时器)
 *   ui_event_queue    界面回报事件     app_chat_ui            -> app_key_task
 *   tts_msg_queue     语音播报消息     app_net(生产者)        -> app_tts_task(消费者)
 *
 * 线程安全：本模块所有投递接口都可以在任意任务/定时器回调里调用。
 *
 * 关于栈：数组型消息（app_text_msg_t / chat_msg_t）都有 1KB 以上，
 *         投递接口内部用静态暂存区 + 互斥锁拼包，**调用方不要把它们放局部变量**。
 */

#ifndef __APP_BUS_H
#define __APP_BUS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#include "app_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================ 业务状态机 ============================ */

/** 业务状态：IDLE -> RECORDING -> UPLOADING -> LLM_REQUEST -> AI_TYPING -> IDLE */
typedef enum {
    APP_STATE_IDLE = 0,         /*!< 待机：按住按键说话 */
    APP_STATE_RECORDING,        /*!< 录音中：采集 PCM */
    APP_STATE_UPLOADING,        /*!< 识别中：PCM 已投递给网络任务，正在调 ASR */
    APP_STATE_LLM_REQUEST,      /*!< AI 正在回复：正在调 DeepSeek */
    APP_STATE_AI_TYPING,        /*!< 界面还在逐字显示上一条回复：不接受新的录音 */
} app_state_t;

/* ============================ 消息类型 ============================ */

/** 按键事件 */
typedef enum {
    APP_KEY_EVENT_PRESS = 0,    /*!< 已按下（消抖后） */
    APP_KEY_EVENT_RELEASE,      /*!< 已松开（消抖后） */
    APP_KEY_EVENT_TIMEOUT,      /*!< 录音超时（15 秒）自动结束 */
} app_key_event_t;

/** 录音控制命令 ID */
typedef enum {
    APP_AUDIO_CMD_START = 0,    /*!< 开始录音 */
    APP_AUDIO_CMD_STOP,         /*!< 停止录音 */
} app_audio_cmd_id_t;

/** 录音控制命令 */
typedef struct {
    app_audio_cmd_id_t id;      /*!< 命令 */
    bool               discard; /*!< STOP 时是否丢弃数据（录音太短时用） */
} app_audio_cmd_t;

/* ============================ 语音播报消息 ============================ */

/**
 * 语音播报消息（生产者 app_net -> 消费者 app_tts_task）
 *
 * 为什么要过队列、要“翻译”成消息：
 *   大模型的回复是**任意文本**，而本机只有一份**按字**录好的语音素材库
 *   （1150 个常用字 + 0-9 + A-Z，见 tools/voice/）。所以播放前必须先做筛选：
 *
 *     常用汉字  -> APP_TTS_MSG_CHAR （放这个字的素材）
 *     标点符号  -> APP_TTS_MSG_PAUSE（一段静音，充当句读停顿）
 *     生僻字    -> APP_TTS_MSG_PAUSE（素材库里没有，用短停顿占位，别让句子断掉）
 *     Markdown  -> 直接丢弃（星号/反引号念出来毫无意义）
 *
 * 生产者负责上述判断，消费者只按消息放音/停顿 ——
 * 规则集中在一处，播报任务本身简单、可预测、好调试。
 *
 * 结构固定 8 字节：队列 64 条只占 512 字节内部 RAM。
 */
typedef enum {
    APP_TTS_MSG_CHAR = 0,       /*!< 播一个字的素材（cp 是 Unicode 码点） */
    APP_TTS_MSG_PAUSE,          /*!< 停顿 ms 毫秒 */
    APP_TTS_MSG_END,            /*!< 本轮结束：播完前面的就收尾（关功放） */
} app_tts_msg_type_t;

/** 语音播报消息体（8 字节） */
typedef struct {
    uint8_t  type;              /*!< app_tts_msg_type_t */
    uint8_t  reserved;          /*!< 对齐用 */
    uint16_t ms;                /*!< PAUSE 的时长（毫秒） */
    uint32_t cp;                /*!< CHAR 的 Unicode 码点 */
} app_tts_msg_t;

/** 录音数据（音频任务 -> 网络任务） */
typedef struct {
    int16_t *pcm;               /*!< PCM 首地址（PSRAM，由网络任务用完即止） */
    size_t   bytes;             /*!< 字节数（16bit 单声道） */
    uint32_t duration_ms;       /*!< 录音时长 */
} app_pcm_msg_t;

/** 文本结果（ASR / LLM） */
typedef struct {
    bool ok;                            /*!< true 成功，false 失败 */
    char text[APP_TEXT_MAX_LEN];        /*!< 文本；失败时是错误说明 */
} app_text_msg_t;

/** 聊天消息类型（决定界面上显示在哪儿、什么样式） */
typedef enum {
    CHAT_MSG_USER = 0,          /*!< 用户消息气泡（右对齐，浅蓝，立即显示） */
    CHAT_MSG_AI_DELTA,          /*!< AI 回复的流式增量（追加到打字机目标文本） */
    CHAT_MSG_AI_END,            /*!< AI 回复流结束（打字机把剩余字打完就收尾） */
    CHAT_MSG_STATUS,            /*!< 底部状态行 */
    CHAT_MSG_ERROR,             /*!< 底部状态行（红色，显示几秒） */
    CHAT_MSG_WIFI,              /*!< 顶部 WiFi 状态 */
    CHAT_MSG_WIFI_ALERT,        /*!< WiFi 未连接提示：界面弹出“WiFi未连接”提示框
                                 *   （WiFi 未连接时按下录音键由 app_key_task 投递；
                                 *    界面收到后弹窗，WiFi 一连上就自动收起） */
} chat_msg_type_t;

/** 聊天消息 */
typedef struct {
    chat_msg_type_t type;                       /*!< 消息类型 */
    char            text[APP_CHAT_TEXT_MAX];    /*!< 文本（UTF-8，AI_END 时可为空） */
} chat_msg_t;

/** 界面回报事件（app_chat_ui -> app_key_task） */
typedef enum {
    APP_UI_EVENT_TYPING_DONE = 0,   /*!< 打字机把本条回复显示完了 */
} app_ui_event_t;

/* ============================ 初始化 ============================ */

/**
 * @brief  创建全部队列（在 app_start() 最开始调用，只需一次）
 * @return ESP_OK 成功；ESP_ERR_NO_MEM 内存不足；ESP_ERR_INVALID_STATE 重复调用
 */
esp_err_t app_bus_init(void);

/* ============================ 队列句柄 ============================ */

QueueHandle_t app_bus_key_queue(void);      /*!< 按键事件 */
QueueHandle_t app_bus_audio_queue(void);    /*!< 录音启停命令 */
QueueHandle_t app_bus_pcm_queue(void);      /*!< 录音数据 */
QueueHandle_t app_bus_asr_queue(void);      /*!< ASR 结果 */
QueueHandle_t app_bus_llm_queue(void);      /*!< LLM 结果 */
QueueHandle_t app_bus_chat_queue(void);     /*!< 聊天消息 */
QueueHandle_t app_bus_ui_queue(void);       /*!< 界面回报事件（app_key_task 收） */
QueueHandle_t app_bus_tts_queue(void);      /*!< 语音播报消息（app_tts_task 收） */

/* ============================ 状态机 ============================ */

/** 设置当前业务状态（32 位对齐写，天然原子，任意任务可调用） */
void app_bus_set_state(app_state_t state);

/** 读取当前业务状态 */
app_state_t app_bus_get_state(void);

/** 状态对应的界面提示文字（如 "按住按键说话"） */
const char *app_bus_state_text(app_state_t state);

/* ============================ 打字机握手 ============================ */

/**
 * @brief  设置“界面是否正在逐字显示 AI 回复”标记
 * @note  只有 LVGL 定时器回调（app_chat_ui）会写它，状态机读它来决定能否开始录音
 */
void app_bus_set_ui_typing(bool typing);

/** 读取“界面是否正在打字” */
bool app_bus_is_ui_typing(void);

/* ============================ 界面模态（弹窗） ============================ */

/**
 * @brief  设置“界面上有模态弹窗”（背光设置 / WiFi 列表 / 密码键盘）
 *
 * @note   写者只有 LVGL 任务（弹窗开关时各写一次），读者是 app_key_task。
 *         弹窗开着的时候按住录音键不该开始录音 —— 用户正在输密码，
 *         屏幕上却冒出一句“录音中...”，那是纯粹的误触。
 */
void app_bus_set_ui_modal(bool open);

/** 界面上是否有模态弹窗 */
bool app_bus_is_ui_modal(void);

/* ============================ 二级页（设置页） ============================ */

/**
 * @brief  设置“界面上停着一个二级页（设置页）”
 *
 * @note   和模态弹窗分开：二级页只是“用户正在设置页里点”，
 *         所以它只屏蔽录音键（app_key_task 查它），
 *         但不阻止自动省电 —— 用户停在设置页走开，屏幕一样应该暗下来。
 *         弹窗（背光/WiFi 列表/密码键盘）仍然用 ui_modal，那条才阻止省电。
 */
void app_bus_set_ui_page(bool open);

/** 界面上是否停在二级页（设置页） */
bool app_bus_is_ui_page(void);

/* ============================ 投递接口 ============================ */

/** 投递按键事件（app_key 的定时器回调调用） */
esp_err_t app_bus_post_key(app_key_event_t event);

/** 投递录音控制命令 */
esp_err_t app_bus_post_audio_cmd(app_audio_cmd_id_t id, bool discard);

/** 投递录音数据（非阻塞，队列满返回 ESP_ERR_TIMEOUT） */
esp_err_t app_bus_post_pcm(const app_pcm_msg_t *msg);

/** 投递 ASR 结果 */
esp_err_t app_bus_post_asr(bool ok, const char *text);

/** 投递 LLM 结果 */
esp_err_t app_bus_post_llm(bool ok, const char *text);

/**
 * @brief  投递一条聊天消息
 * @note   CHAT_MSG_AI_DELTA 是**不丢**的（等队列空位，否则流式回复会缺字）；
 *         其余类型队列满时直接丢弃并记日志，界面少一条提示不影响业务。
 */
esp_err_t app_bus_post_chat(chat_msg_type_t type, const char *text);

/** 投递一条聊天消息（printf 风格） */
esp_err_t app_bus_post_chatf(chat_msg_type_t type, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/** 通知状态机：界面已经把上一条 AI 回复显示完（app_chat_ui 内部调用） */
esp_err_t app_bus_post_typing_done(void);

/**
 * @brief  投递一条语音播报消息
 *
 * @param  msg         消息（8 字节，调用方可以放栈上）
 * @param  timeout_ms  队列满时最多等多久（0 = 不等，直接失败）
 * @return ESP_OK 已入队；ESP_ERR_TIMEOUT 队列满；ESP_ERR_INVALID_STATE 队列没建
 *
 * @note   只有网络任务（生产者）会调它。默认给 0：宁可丢一条停顿，
 *         也不要把 LLM 的 SSE 收包卡住 —— 语音播报是“锦上添花”，
 *         不能反噬主流程。
 */
esp_err_t app_bus_post_tts(const app_tts_msg_t *msg, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* __APP_BUS_H */
