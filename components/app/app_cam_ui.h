/**
 * @file    app_cam_ui.h
 * @brief   拍照预览页（LVGL）：GC0308 实时预览 + IO0 抓拍 + 上传/暂存确认弹窗
 *
 * 分层：app 层，图像采集调 my_drivers 的 camera（camera_init_photo / camera_get_frame），
 *       画面上屏走 LVGL 的 canvas，缓存与上传请求交给 app_vision。
 *
 * 流程（与需求一一对应）：
 *   【拍照】按钮（对话页顶栏，设置右边）
 *     -> app_cam_ui_open()：内存闸门 -> camera_init_photo() -> 建预览页 -> 起预览任务
 *     -> 预览任务循环取帧，把 RGB565 拷进 PSRAM 画布缓冲（单块，复用）
 *     -> 按下 IO0（硬件按键，不新增引脚初始化，复用 bsp_gpio 的 GPIO0 扫描）
 *          app_key_task 在最前面拦一笔 -> app_cam_ui_capture()
 *     -> 预览任务在**同一线程里**做 JPEG 编码（fmt2jpg_cb），天然与预览串行
 *     -> 弹窗：【A 直接上传】/【B 暂存待录音】
 *     -> A：app_vision_request_upload()，回对话页，网络任务发识图请求
 *        B：图片留在 PSRAM，回对话页；下一次录音走原有 ASR 链路，
 *           网络任务在调大模型那一步自动带上这张图
 *
 * 线程模型：
 *   · 预览任务（app_cam，栈在 PSRAM）只做三件事：取帧、拷画面、编码；
 *   · 所有控件操作都在**持有 LVGL 锁**的前提下进行（锁是可重入的递归锁），
 *     因此本模块可以从任意任务安全地建/删弹窗；
 *   · 关页时会先让预览任务退出并 camera_deinit()，把 300KB 帧缓冲还给 PSRAM。
 *
 * 内存：本模块自己的大缓冲只有一块预览画布缓冲（320*240*2 = 150KB，PSRAM），
 *       页面退出立刻 free；JPEG 缓冲由 app_vision 持有并在发送/取消后 free。
 */

#ifndef __APP_CAM_UI_H
#define __APP_CAM_UI_H

#include <stdbool.h>

#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief  初始化模块（只记字体，不建界面、不开摄像头）
 *
 * @param  cn_font 中文字体（hzk16_get_lv_font()），可为 NULL
 * @return ESP_OK
 * @note   由 app_start() 在 app_chat_ui_init() 之后调用
 */
esp_err_t app_cam_ui_init(const lv_font_t *cn_font);

/**
 * @brief  打开拍照预览页（从对话页【拍照】按钮的回调里调用）
 *
 * @note   会依次做：内部 SRAM 闸门（< APP_CAM_MEM_MIN_INTERNAL 就弹「内存不足」）
 *         -> camera_init_photo() -> 建界面 -> 起预览任务。
 *         任何一步失败都会弹窗提示并把已经占用的资源退回去。
 */
void app_cam_ui_open(void);

/**
 * @brief  拍照页是否正在前台（录音键要据此改判为“抓拍键”）
 */
bool app_cam_ui_is_active(void);

/**
 * @brief  请求抓拍当前帧（IO0 按下时由 app_key_task 调用）
 *
 * @return ESP_OK 已受理（真正的取帧/编码在预览任务里做，不阻塞调用者）；
 *         ESP_ERR_INVALID_STATE 拍照页没打开 / 弹窗没关 / 正在抓拍
 *
 * @note   本函数**立即返回**：按键任务不能被 JPEG 编码（几十~几百毫秒）拖住。
 */
esp_err_t app_cam_ui_capture(void);

#ifdef __cplusplus
}
#endif

#endif /* __APP_CAM_UI_H */
