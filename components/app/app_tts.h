/**
 * @file    app_tts.h
 * @brief   语音播报：本地语音素材库 + 队列驱动（把 AI 回复念出来）
 *
 * ---------------------------------------------------------------------------
 * 架构（三层，职责单一）
 *
 *   生产者 app_net（LLM 流式回调）
 *      │  app_tts_feed(增量文本)
 *      │  筛选：常用汉字 -> CHAR；标点 -> PAUSE；生僻字 -> PAUSE；Markdown -> 丢
 *      ▼
 *   app_bus 的 tts 队列（512 条 × 8 字节 = 4KB，放 PSRAM）
 *      ▲ 为什么要这么大：生产者（网络流式吐字）比消费者（3 字/秒的语速）
 *        快一个数量级，队列就是蓄水池，装不下就会丢字。
 *      ▼
 *   消费者 app_tts_task
 *      │  CHAR  ：从 Flash 素材分区取这个字的 ADPCM，解码后写 I2S
 *      │  PAUSE ：停顿 ms 毫秒（这就是“标点”的落地方式）
 *      └  END   ：本轮结束，关功放
 *
 * 素材（tools/voice/gen_voice.py 生成，烧在 Flash 的 voice 分区）：
 *   约 2500 个常用汉字 + 0-9 + A-Z，在线合成“度小鹿-甜美女声”逐字录制，
 *   8kHz/16bit -> IMA ADPCM 4bit，约 1.4KB/字，整包填满 3584KB 分区。
 *   （也可以生成 16kHz 版本，音质更好但字数减半；两种包固件都认，
 *     低采样率的由 app_tts.c 整数倍上采样到 16kHz 再送 I2S。）
 *
 * 为什么标点要用“停顿消息”而不是素材：
 *   标点在语音里就是停顿，不需要录音；用 PAUSE 消息实现，既省 Flash，
 *   又让停顿长度可以按语境调（句末 200ms / 句内 60ms）。
 * 为什么生僻字也用停顿代替：
 *   素材库覆盖 GB2312 一级字表里的 2500 个高频字（实测覆盖常见文本 ~95%）。
 *   生僻字没有音频可放，直接跳过会让句子“粘”在一起，所以插一个短停顿（80ms），
 *   听起来更接近“这里有个字没念出来”，而不是漏读。
 * ---------------------------------------------------------------------------
 *
 * 内存（R8N16：8MB PSRAM / 512KB 内部 SRAM）：
 *   PSRAM：索引表   2500 × 12 = 29.3KB（一次性读入，之后查字不再碰 Flash 索引）
 *   内部：ADPCM 读块 512B + 解码 PCM 2KB + 立体声输出 4KB = 6.5KB（静态）
 *         播报任务栈 4KB
 *   运行时不分配大块内存；播放时每次只从 Flash 读 512 字节。
 */

#ifndef __APP_TTS_H
#define __APP_TTS_H

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief  初始化语音播报：打开素材分区、把索引读进 PSRAM、读用户开关
 *
 * @return ESP_OK 成功（素材分区不存在也返回 OK，只是播报会静默跳过）；
 *         ESP_ERR_NO_MEM 索引分配失败
 * @note   必须在 app_bus_init() 之后（要用 tts 队列）、audio_init() 之后调用。
 */
esp_err_t app_tts_init(void);

/**
 * @brief  播报任务（Core 1，优先级 3）：从队列取消息，放音/停顿
 * @param  arg 未使用
 */
void app_tts_task(void *arg);

/* ============================ 开关 ============================ */

/** 运行期开关（关掉会立刻停声并清空队列）；持久化用 app_settings_set_tts_enabled() */
void app_tts_set_enabled(bool on);

/** 当前是否开启语音播报 */
bool app_tts_is_enabled(void);

/** 素材包是否可用（分区存在且格式正确） */
bool app_tts_pack_ready(void);

/* ============================ 生产者接口（网络任务调用） ============================ */

/**
 * @brief  喂一段回复文本（UTF-8，可以是流式增量）
 *
 * @note   内部做筛选并投递 CHAR / PAUSE 消息。只做字符分类 + 入队，
 *         不联网、不解码、不阻塞（队列满时丢消息并计数），
 *         所以可以放心在 LLM 的 SSE 回调里调用。
 * @note   未开启播报、或素材包不可用时是空操作。
 */
void app_tts_feed(const char *text);

/**
 * @brief  本轮文本已给完：投递 END，让播报任务把队列里的念完就收尾
 */
void app_tts_end(void);

/**
 * @brief  取消本轮播报（回复失败 / 新一轮开始）：清空队列并立刻停声
 */
void app_tts_cancel(void);

/**
 * @brief  立刻停止播报（按键开始录音前必须调，否则麦克风会录到喇叭声音）
 */
void app_tts_stop(void);

/** 当前是否正在播报（业务/界面可据此显示“播报中”） */
bool app_tts_is_speaking(void);

#ifdef __cplusplus
}
#endif

#endif /* __APP_TTS_H */
