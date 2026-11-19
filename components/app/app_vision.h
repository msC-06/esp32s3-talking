/**
 * @file    app_vision.h
 * @brief   图像缓存状态机：JPEG 缓存（PSRAM）+ base64 data URL + 识图上传请求
 *
 * 分层：app 层。本模块**只做三件事**，不联网、不碰 LVGL：
 *   1. 持有「已缓存图片」这份状态（谁抓的图、多大、还在不在）；
 *   2. 把 JPEG 转成识图接口要的 `data:image/jpeg;base64,...`（PSRAM）；
 *   3. 把「请把这张图发给大模型」这个请求投递给网络任务。
 *
 * 为什么单独一个模块：
 *   图片缓存的生命周期跨越了**两个任务**——
 *     写者：拍照页任务（抓拍到 JPEG，缓存起来）
 *     读者/释放者：网络任务（发完识图请求后 free）
 *   中间还要被「用户是否还要用它」这类查询访问（拍照页弹窗判断是否覆盖）。
 *   如果让两个任务各自持有指针，必然出现“一边 free 一边在用”。
 *   所以所有权统一收在这里，用一把互斥锁 + 明确的 take/clear 语义。
 *
 * 内存铁律：
 *   · JPEG 缓冲、base64/data URL 缓冲一律 MALLOC_CAP_SPIRAM【PSRAM】；
 *   · 任何一条路径失败（内存不足 / 上传失败 / 用户取消）都必须 clear，
 *     绝不允许把指针留在 s_jpeg 里（那是最典型的内存泄漏）。
 *
 * 线程：set/clear/has_pending/build_data_url 都可以在多任务里调用（内部加锁）。
 */

#ifndef __APP_VISION_H
#define __APP_VISION_H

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

/** 识图请求类型 */
typedef enum {
    APP_VISION_REQ_UPLOAD_NOW = 0,  /*!< 分支 A：图片已缓存，立刻发给大模型 */
} app_vision_req_kind_t;

/** 识图请求（界面 -> 网络任务） */
typedef struct {
    uint8_t kind;                               /*!< app_vision_req_kind_t */
    char    text[APP_VISION_REQ_TEXT_MAX];      /*!< 附带的提问文本（UTF-8） */
} app_vision_req_t;

/**
 * @brief  初始化（建锁 + 建请求队列）
 * @return ESP_OK；ESP_ERR_NO_MEM 内存不足
 * @note   由 app_start() 在创建任务之前调用
 */
esp_err_t app_vision_init(void);

/**
 * @brief  识图请求队列（供 app_net_task 轮询）
 * @return 队列句柄；未初始化返回 NULL
 */
QueueHandle_t app_vision_queue(void);

/**
 * @brief  缓存一张 JPEG（**接管所有权**：内部会负责 free）
 *
 * @param  jpeg  指向 PSRAM 里的 JPEG 数据【PSRAM】
 * @param  len   字节数
 * @return ESP_OK；ESP_ERR_INVALID_ARG 参数非法；ESP_ERR_INVALID_STATE 未初始化
 *
 * @note   已有缓存时**直接覆盖**（旧缓冲立刻 free），覆盖前的“是否确认”
 *         由界面层（app_cam_ui）负责询问，这里不弹窗。
 * @note   失败时**不会**接管 jpeg，调用者自己 free。
 */
esp_err_t app_vision_set_jpeg(uint8_t *jpeg, size_t len);

/** 是否有一张已缓存的图片（等待上传 / 等待配录音） */
bool app_vision_has_pending(void);

/** 已缓存图片的字节数（没有缓存返回 0） */
size_t app_vision_pending_len(void);

/**
 * @brief  释放缓存并清空「已缓存图像」标记
 *
 * @note  发送完成、用户取消、内存分配失败都必须调用它。
 *        重复调用安全（第二次是空操作）。
 */
void app_vision_clear(void);

/**
 * @brief  生成识图用的 data URL（`data:image/jpeg;base64,...`）
 *
 * @param  out_len 输出：字符串长度（可为 NULL）
 * @return PSRAM 上的字符串【PSRAM】，调用者用 free() 释放；
 *         没有缓存 / 内存不足 / 编码失败返回 NULL
 *
 * @note   本函数**不改动**缓存（可以多次调用），缓存本身要等 app_vision_clear()
 *         才释放 —— 这样“先编码再发请求”的过程中图片一直有效。
 */
char *app_vision_build_data_url(size_t *out_len);

/**
 * @brief  请求网络任务：把已缓存的图片 + text 发给大模型（分支 A）
 *
 * @param  text 附带的提问文本（NULL / 空串时用 APP_VISION_PROMPT_DEFAULT）
 * @return ESP_OK 已入队；ESP_ERR_INVALID_STATE 没有缓存 / 未初始化；
 *         ESP_ERR_TIMEOUT 队列满（网络任务正忙）
 *
 * @note   真正发请求的是 app_net_task（唯一的网络任务）——
 *         这里只投递，**不在界面线程里做 HTTPS**。
 */
esp_err_t app_vision_request_upload(const char *text);

#ifdef __cplusplus
}
#endif

#endif /* __APP_VISION_H */
