/**
 * @file    app_tts.c
 * @brief   语音播报实现：本地语音素材库 + 队列驱动
 *
 * ===========================================================================
 * 一、数据流（生产者 -> 队列 -> 消费者）
 * ---------------------------------------------------------------------------
 *   LLM 流式增量（网络任务）
 *        │  app_tts_feed("今天天气不错。")
 *        │     逐字筛选 / 分类
 *        ▼
 *   ┌──────────────────────────────────────────────┐
 *   │ tts 队列（512 × 8B = 4KB，放 PSRAM）：       │
 *   │   CHAR(今) CHAR(天) CHAR(天) CHAR(气)        │
 *   │   CHAR(不) CHAR(错) PAUSE(320)               │
 *   └──────────────────────────────────────────────┘
 *        ▼
 *   播报任务：CHAR -> 查索引 -> 读 Flash 一块 ADPCM -> 解码 -> 扩立体声 -> I2S
 *             PAUSE -> vTaskDelay
 *             END   -> 等 DMA 放完 -> 关功放 -> 空闲
 *
 *   两条规则写死在这里（改行为只需要改这两个函数）：
 *     tts_classify() —— 一个字符变成什么消息（汉字/标点/生僻字/Markdown）
 *     app_tts_feed() —— 遍历文本、按上面的规则投递消息
 *
 * ===========================================================================
 * 二、素材包格式（tools/voice/gen_voice.py 生成，烧在 voice 分区）
 * ---------------------------------------------------------------------------
 *   偏移 0  header 32 字节（little-endian）
 *     0  : "VCPK"
 *     4  : u16 version        = 1
 *     6  : u16 header_size    = 32
 *     8  : u16 count          字数
 *     10 : u8  codec          1 = IMA ADPCM 4bit
 *     11 : u8  flags
 *     12 : u32 sample_rate    8000 或 16000（低于 16k 由本文件上采样）
 *     16 : u32 data_offset    音频数据区起点（相对包首）
 *     20 : u32 data_size      音频数据区大小
 *     24 : 保留 8 字节
 *
 *   header_size 起：索引表，count × 12 字节
 *     u32 cp        Unicode 码点（升序，可直接二分查找）
 *     u32 off       该字 ADPCM 相对 data_offset 的偏移
 *     u16 bytes     ADPCM 字节数（含 4 字节头）
 *     u16 frames    解码后的采样点数
 *
 *   data_offset 起：每个字的 ADPCM 数据
 *     前 4 字节：int16 初始预测值 + u8 步长索引 + u8 保留
 *     之后    ：4bit nibble（低半字节在前），逐块连续解码（状态跨块延续）
 *
 * ===========================================================================
 * 三、内存账（实测口径，8kHz 素材 / 约 2500 字）
 * ---------------------------------------------------------------------------
 *   PSRAM  索引表  2500 × 12 = 29.3KB（一次性读入，运行期查字不碰 Flash）
 *          播报队列 512 × 8 = 4KB（xQueueCreateWithCaps，见 app_bus.c）
 *   内部   s_adpcm  512B   从 Flash 读出来的压缩块（8k 下 = 128ms 音频）
 *          s_pcm   2048B   解码后的单声道 PCM（1024 采样）
 *          s_stereo 4096B  扩声道/上采样后直接喂 I2S（必须内部 RAM，参与 DMA）
 *          任务栈   4096B
 *   ────────────────────────────────────
 *   合计 ≈ 10.7KB 内部 RAM / 33KB PSRAM，**Flash 里的 3.5MB 素材不占 RAM**。
 *   对比“整句缓存”的做法：一句 10 秒的 16k PCM 就是 320KB，这里完全没有这笔开销。
 * ===========================================================================
 */

#include <string.h>
#include <stdint.h>
#include <stdlib.h>

#include "app_tts.h"
#include "app_bus.h"
#include "app_config.h"
#include "app_power.h"              /* 播报期间算“用户活动”，别让屏幕暗下去 */
#include "app_settings.h"           /* 开关的持久化值 */

#include "my_drivers/audio/audio.h"

#include "esp_log.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "APP_TTS";

/* ============================ 素材包结构 ============================ */

#define VPK_MAGIC           "VCPK"
#define VPK_VERSION         1
#define VPK_CODEC_IMA       1

typedef struct __attribute__((packed)) {
    char     magic[4];
    uint16_t version;
    uint16_t header_size;
    uint16_t count;
    uint8_t  codec;
    uint8_t  flags;
    uint32_t sample_rate;
    uint32_t data_offset;
    uint32_t data_size;
    uint8_t  reserved[8];   /*!< 补齐到 32 字节：和 gen_voice.py 的 HEADER_SIZE 必须一致 */
} vpk_header_t;

typedef struct __attribute__((packed)) {
    uint32_t cp;        /*!< Unicode 码点（索引按它升序） */
    uint32_t off;       /*!< ADPCM 相对 data_offset 的偏移 */
    uint16_t bytes;     /*!< ADPCM 字节数（含 4 字节头） */
    uint16_t frames;    /*!< 解码后的采样点数 */
} vpk_index_t;

/* ============================ 内部状态 ============================ */

/** 素材索引（PSRAM，一次性读入） */
static vpk_index_t      *s_index       = NULL;
static uint16_t          s_count       = 0;
static uint32_t          s_data_off    = 0;
static uint32_t          s_sample_rate = 16000;
static const esp_partition_t *s_part   = NULL;
static bool              s_pack_ok     = false;

/** 开关（内存镜像；持久化在 app_settings） */
static bool              s_enabled     = false;
/** 是否正在播报（供 app_key 判断“要不要打断”） */
static volatile bool     s_speaking    = false;
/** 打断请求（播报任务每个块都会看） */
static volatile bool     s_stop        = false;

/** 功放是否已经打开（一轮里只开一次，避免每块都走 I2C） */
static bool              s_pa_on       = false;

/** 本轮统计 */
static uint32_t          s_round_chars   = 0;
static uint32_t          s_round_missing = 0;
static uint32_t          s_round_ms      = 0;
static uint32_t          s_dropped       = 0;   /*!< 队列满丢掉的消息数（本轮） */

/* ============================ 播放缓冲 ============================ */

/**
 * 一块 ADPCM（512B）解出 1024 个采样（64ms 音频），再扩成立体声写 I2S。
 *
 * 为什么只有这么点：音频是**边读边放**的 —— 每次从 Flash 读 512 字节，
 * 解完就写进 I2S DMA，写完复用同一块缓冲。不需要也不应该把整句/整段缓起来
 * （10 秒语音的 16k PCM 是 320KB，内部 RAM 根本放不下）。
 */
static uint8_t  s_adpcm[APP_TTS_ADPCM_BLOCK];
static int16_t  s_pcm[APP_TTS_ADPCM_BLOCK * 2];            /* 单声道：2048 字节 */
static int16_t  s_stereo[APP_TTS_ADPCM_BLOCK * 4];         /* 立体声：4096 字节（内部 RAM） */

/* ============================ ADPCM 解码表 ============================ */

/** IMA ADPCM 步长表（89 项，与 tools/voice/gen_voice.py 里完全一致） */
static const int16_t s_step_table[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34,
    37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157,
    173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598,
    658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878,
    2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
};

/** IMA ADPCM 步长索引调整表 */
static const int8_t s_index_table[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8,
};

/* ============================ 小工具 ============================ */

/**
 * @brief  解一个 UTF-8 字符
 * @return 字节数（1~4）；非法字节返回 1
 */
static int tts_utf8_decode(const char *s, uint32_t *cp)
{
    const unsigned char c = (unsigned char)s[0];

    if (c < 0x80) {
        *cp = c;
        return 1;
    }
    if ((c & 0xE0) == 0xC0 && ((unsigned char)s[1] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(c & 0x1F) << 6) | (uint32_t)((unsigned char)s[1] & 0x3F);
        return 2;
    }
    if ((c & 0xF0) == 0xE0 && ((unsigned char)s[1] & 0xC0) == 0x80 &&
        ((unsigned char)s[2] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(c & 0x0F) << 12) |
              ((uint32_t)((unsigned char)s[1] & 0x3F) << 6) |
              (uint32_t)((unsigned char)s[2] & 0x3F);
        return 3;
    }
    if ((c & 0xF8) == 0xF0 && ((unsigned char)s[1] & 0xC0) == 0x80 &&
        ((unsigned char)s[2] & 0xC0) == 0x80 && ((unsigned char)s[3] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(c & 0x07) << 18) |
              ((uint32_t)((unsigned char)s[1] & 0x3F) << 12) |
              ((uint32_t)((unsigned char)s[2] & 0x3F) << 6) |
              (uint32_t)((unsigned char)s[3] & 0x3F);
        return 4;
    }
    *cp = 0xFFFD;
    return 1;
}

/**
 * @brief  在索引里二分查找码点
 * @return 下标；找不到返回 -1
 */
static int tts_lookup(uint32_t cp)
{
    int lo = 0;
    int hi = (int)s_count - 1;

    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (s_index[mid].cp == cp) {
            return mid;
        }
        if (s_index[mid].cp < cp) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return -1;
}

/** 投递一条消息（生产者侧）；队列满就丢掉并计数，绝不阻塞 LLM 收包 */
static void tts_post(uint8_t type, uint32_t cp, uint16_t ms)
{
    app_tts_msg_t msg = {
        .type     = type,
        .reserved = 0,
        .ms       = ms,
        .cp       = cp,
    };
    if (app_bus_post_tts(&msg, 0) != ESP_OK) {
        s_dropped++;
    }
}

/* ============================ 一、字符分类（规则都在这里） ============================ */

/**
 * @brief  把一个 Unicode 码点翻译成“该发什么消息”
 *
 * @param  cp     码点
 * @param  out_ms 输出：PAUSE 的时长
 * @return 消息类型；返回 0xFF 表示“这个字符直接丢弃”（Markdown 符号、emoji 等）
 *
 * @note   分类规则（对应需求：标点变停顿、只覆盖常用汉字、生僻字用停顿替代）：
 *           常用汉字（素材库里有） -> CHAR
 *           生僻字（素材库里没有） -> PAUSE(70ms)   占位，别让句子粘在一起
 *           句末标点 。！？；\n     -> PAUSE(320ms)
 *           句内标点 ，、：         -> PAUSE(180ms)
 *           空格                   -> PAUSE(120ms)
 *           0-9 A-Z a-z            -> CHAR（素材里有对应的数字/字母音）
 *           Markdown 符号          -> 丢弃
 *           emoji / 其它文字       -> 丢弃
 */
static uint8_t tts_classify(uint32_t cp, uint16_t *out_ms)
{
    *out_ms = 0;

    /* ---- 句末标点 ---- */
    if (cp == 0x3002 || cp == 0xFF01 || cp == 0xFF1F || cp == 0xFF1B ||   /* 。！？； */
        cp == '!' || cp == '?' || cp == ';' || cp == '\n' || cp == 0x2026) {
        *out_ms = APP_TTS_PAUSE_SENTENCE;
        return APP_TTS_MSG_PAUSE;
    }

    /* ---- 句内标点 ---- */
    if (cp == 0xFF0C || cp == ',' || cp == 0xFF1A || cp == ':' ||         /* ，,：: */
        cp == 0x3001 || cp == 0x2014 ||                                   /* 、— */
        cp == 0x2018 || cp == 0x2019 || cp == 0x201C || cp == 0x201D) {   /* ‘’“” */
        *out_ms = APP_TTS_PAUSE_CLAUSE;
        return APP_TTS_MSG_PAUSE;
    }

    /* ---- 空白 ---- */
    if (cp == ' ' || cp == '\t' || cp == '\r' || cp == 0x3000) {
        *out_ms = APP_TTS_PAUSE_SPACE;
        return APP_TTS_MSG_PAUSE;
    }

    /* ---- 数字与字母：直接映射到素材里的字形 ---- */
    if ((cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) {
        return APP_TTS_MSG_CHAR;
    }

    /* ---- 汉字：查素材库 ---- */
    if (cp >= 0x4E00 && cp <= 0x9FFF) {
        if (tts_lookup(cp) >= 0) {
            return APP_TTS_MSG_CHAR;
        }
        /* 生僻字：素材库里没有 —— 用短停顿占位（需求明确要求） */
        *out_ms = APP_TTS_PAUSE_RARE;
        return APP_TTS_MSG_PAUSE;
    }

    /* ---- Markdown / 其它符号 / emoji：丢弃 ---- */
    return 0xFF;
}

/* ============================ 二、生产者：文本 -> 消息 ============================ */

void app_tts_feed(const char *text)
{
    if (!s_enabled || !s_pack_ok || text == NULL || text[0] == '\0') {
        return;
    }
    if (app_bus_tts_queue() == NULL) {
        return;
    }

    if (!s_speaking) {
        s_speaking      = true;
        s_stop          = false;
        s_round_chars   = 0;
        s_round_missing = 0;
        s_round_ms      = 0;
        s_dropped       = 0;
    }

    for (size_t i = 0; text[i] != '\0'; ) {
        uint32_t cp = 0;
        int      n  = tts_utf8_decode(text + i, &cp);
        i += (size_t)n;

        if (s_round_chars >= APP_TTS_MAX_CHARS) {
            return;                          /* 太长了，剩下的不念（保护喇叭/电量） */
        }

        uint16_t ms   = 0;
        uint8_t  type = tts_classify(cp, &ms);

        if (type == 0xFF) {
            continue;                        /* 丢弃 */
        }
        if (type == APP_TTS_MSG_PAUSE) {
            if (s_round_chars == 0) {
                continue;                    /* 开头不要停顿，会显得反应慢 */
            }
            tts_post(APP_TTS_MSG_PAUSE, 0, ms);
            continue;
        }

        if (cp >= 'a' && cp <= 'z') {
            cp = cp - 'a' + 'A';             /* 素材里只有大写字母 */
        }
        if (tts_lookup(cp) < 0) {
            /* 理论上 classify 已经过滤过；这里兜一层，避免消费者白查一次 */
            s_round_missing++;
            continue;
        }
        tts_post(APP_TTS_MSG_CHAR, cp, 0);
        s_round_chars++;
    }
}

void app_tts_end(void)
{
    if (!s_enabled || !s_pack_ok || !s_speaking) {
        return;
    }
    if (s_round_chars == 0) {
        /* 整条回复都被过滤掉了（例如只有 Markdown/表情），压根没出声：
         * 直接收摊，不必让任务跑一遍收尾流程（否则日志里会多一条“0 字”） */
        s_speaking = false;
        s_stop     = false;
        return;
    }
    tts_post(APP_TTS_MSG_END, 0, 0);
}

void app_tts_stop(void)
{
    QueueHandle_t q = app_bus_tts_queue();

    s_stop = true;                      /* 让正在播的任务在下一个块退出 */

    if (q != NULL) {
        xQueueReset(q);                 /* 丢掉还没念的消息 */
        if (s_speaking) {
            app_tts_msg_t end = { .type = APP_TTS_MSG_END };
            xQueueSend(q, &end, 0);     /* 叫醒任务去收尾（关功放/清标志） */
        }
    } else {
        s_speaking = false;
    }
}

void app_tts_cancel(void)
{
    app_tts_stop();
}

void app_tts_set_enabled(bool on)
{
    if (s_enabled == on) {
        return;
    }
    s_enabled = on;
    ESP_LOGI(TAG, "语音播报已%s", on ? "开启" : "关闭");

    if (!on) {
        app_tts_stop();
    }
}

bool app_tts_is_enabled(void)
{
    return s_enabled;
}

bool app_tts_is_speaking(void)
{
    return s_speaking;
}

bool app_tts_pack_ready(void)
{
    return s_pack_ok;
}

/* ============================ 三、消费者：解码 + 放音 ============================ */

/**
 * @brief  素材采样率 -> 喇叭采样率的上采样倍数
 *
 * @note   I2S 是按 16kHz 打开的（麦克风 ES7210 也是 16k，改格式会牵动整条音频链），
 *         所以 8kHz 素材必须在上层补齐：每个样本重复 factor 次。
 *         这是**整数倍**插值，时长和音高都不变，只是频响被限制在 rate/2
 *         （8k 素材 -> 4kHz 以上没有内容，听起来像电话音）。
 *         为什么不直接把 I2S 改成 8k：录音链路是 16k，来回切采样率会让
 *         ES8311 重新初始化，播报结束还得再切回来，代价远大于多写一次循环。
 */
static inline size_t tts_upsample_factor(void)
{
    if (s_sample_rate == 0 || s_sample_rate >= APP_TTS_OUT_RATE) {
        return 1;
    }
    size_t f = APP_TTS_OUT_RATE / s_sample_rate;
    return (f == 0) ? 1 : f;
}

/**
 * @brief  把单声道 PCM 扩成立体声写进 I2S（必要时按整数倍上采样）
 *
 * @note   为什么必须扩声道：I2S 是按 16bit/立体声打开的（麦克风 ES7210 也是这个格式，
 *         改格式会牵动整条音频链）。只塞单声道数据的话，左右声道会各分到一半采样，
 *         听起来是半速 + 破音。L=R 复制即可。
 * @note   这里直接用 esp_codec_dev_write 而不是 audio_play()：后者每次都会写一次
 *         PCA9557 的 PA_EN（I2C），而我们每 64ms 写一块 —— 没必要每条都去动 I2C，
 *         改成“一轮开头开一次功放、结尾关一次”。
 * @note   上采样后一次能写的 mono 样本数变少（缓冲仍是 4KB），所以内部按容量分批写；
 *         esp_codec_dev_write 是阻塞写，分批不会改变时序。
 */
static void tts_write_stereo(const int16_t *mono, size_t samples)
{
    esp_codec_dev_handle_t spk = audio_get_speaker();

    if (spk == NULL || samples == 0) {
        return;
    }

    const size_t up  = tts_upsample_factor();
    const size_t cap = (sizeof(s_stereo) / sizeof(s_stereo[0])) / 2 / up;

    size_t done = 0;
    while (done < samples) {
        size_t n = samples - done;
        if (n > cap) {
            n = cap;
        }

        int16_t *dst = s_stereo;
        for (size_t i = 0; i < n; i++) {
            int16_t v = mono[done + i];
            for (size_t k = 0; k < up; k++) {
                *dst++ = v;                 /* 左 */
                *dst++ = v;                 /* 右 */
            }
        }
        esp_codec_dev_write(spk, s_stereo, (int)(n * up * 2 * sizeof(int16_t)));
        done += n;
    }
}

/**
 * @brief  解一段 IMA ADPCM nibble 流（状态跨块延续）
 *
 * @param  in   压缩数据
 * @param  n    字节数
 * @param  out  输出 PCM
 * @param  max  最多解多少个采样
 * @param  pred 输入输出：预测值
 * @param  idx  输入输出：步长索引
 * @return 实际解出的采样数
 */
static size_t tts_adpcm_decode(const uint8_t *in, size_t n, int16_t *out, size_t max,
                               int16_t *pred, uint8_t *idx)
{
    size_t o = 0;

    for (size_t i = 0; i < n && o < max; i++) {
        for (int half = 0; half < 2 && o < max; half++) {
            uint8_t nib  = (half == 0) ? (uint8_t)(in[i] & 0x0F) : (uint8_t)(in[i] >> 4);
            int     step = s_step_table[*idx];
            int     diff = step >> 3;

            if (nib & 4) diff += step;
            if (nib & 2) diff += step >> 1;
            if (nib & 1) diff += step >> 2;

            int p = *pred + ((nib & 8) ? -diff : diff);
            if (p > 32767)  p = 32767;
            if (p < -32768) p = -32768;
            *pred = (int16_t)p;

            int ni = (int)*idx + s_index_table[nib];
            if (ni < 0)  ni = 0;
            if (ni > 88) ni = 88;
            *idx = (uint8_t)ni;

            out[o++] = (int16_t)p;
        }
    }
    return o;
}

/**
 * @brief  播一个字：查索引 -> 分块读 Flash -> 解码 -> 写 I2S
 *
 * @return 实际播放的音频毫秒数；-1 表示这个字没有素材
 *
 * @note   分块的意义：缓冲永远只有 512 字节，
 *         所以哪怕将来素材里放的是整句（几十 KB），这一层也不用改。
 */
static int tts_play_char(uint32_t cp)
{
    int i = tts_lookup(cp);
    if (i < 0) {
        return -1;
    }

    const vpk_index_t *e = &s_index[i];
    if (e->bytes <= 4 || e->frames == 0) {
        return -1;
    }

    /* 1. 读 4 字节头：初始预测值 + 步长索引 */
    uint8_t hdr[4];
    if (esp_partition_read(s_part, s_data_off + e->off, hdr, sizeof(hdr)) != ESP_OK) {
        ESP_LOGW(TAG, "读素材失败（cp=U+%04X）", (unsigned)cp);
        return -1;
    }
    int16_t  pred = (int16_t)((uint16_t)hdr[0] | ((uint16_t)hdr[1] << 8));
    uint8_t  idx  = hdr[2];

    /* 2. 逐块解码播放 */
    uint32_t pos    = 4;                 /* 已消费的 ADPCM 字节 */
    uint32_t played = 0;                 /* 已解码的采样数 */
    const uint32_t total_frames = e->frames;
    const size_t   pcm_cap = sizeof(s_pcm) / sizeof(s_pcm[0]);

    while (pos < e->bytes && played < total_frames) {
        if (s_stop) {
            break;
        }

        size_t chunk = e->bytes - pos;
        if (chunk > sizeof(s_adpcm)) {
            chunk = sizeof(s_adpcm);
        }
        if (esp_partition_read(s_part, s_data_off + e->off + pos, s_adpcm, chunk) != ESP_OK) {
            break;
        }
        pos += (uint32_t)chunk;

        size_t want = total_frames - played;
        if (want > pcm_cap) {
            want = pcm_cap;
        }
        size_t got = tts_adpcm_decode(s_adpcm, chunk, s_pcm, want, &pred, &idx);
        if (got == 0) {
            break;
        }
        tts_write_stereo(s_pcm, got);
        played += (uint32_t)got;
    }

    /* 真实耗时按**输出**采样率算：played 是素材里的采样数，
     * 8k 素材被上采样 2 倍后，实际播放时长 = played / 16000 */
    return (int)((uint64_t)played * 1000ULL / APP_TTS_OUT_RATE);
}

/** 可打断的停顿（分 50ms 一片，按键打断最多晚 50ms 生效） */
static void tts_pause(uint16_t ms)
{
    uint32_t left = ms;

    while (left > 0 && !s_stop) {
        uint32_t slice = (left > 50) ? 50 : left;
        vTaskDelay(pdMS_TO_TICKS(slice));
        left -= slice;
    }
}

/** 一轮结束/被打断时的收尾：关功放、清标志、打统计 */
static void tts_finish(bool aborted)
{
    if (s_pa_on) {
        /* 等 I2S DMA 把尾巴放完，否则最后一个字会被“咔”一下切断 */
        vTaskDelay(pdMS_TO_TICKS(220));
        audio_pa_enable(false);
        s_pa_on = false;
    }

    if (s_speaking) {
        ESP_LOGI(TAG, "本轮播报%s：%u 字 / %u ms 音频，缺字 %u，队列丢弃 %u",
                 aborted ? "被打断" : "完成",
                 (unsigned)s_round_chars, (unsigned)s_round_ms,
                 (unsigned)s_round_missing, (unsigned)s_dropped);
    }
    s_speaking      = false;
    s_stop          = false;
    s_round_chars   = 0;
    s_round_missing = 0;
    s_round_ms      = 0;
    s_dropped       = 0;
}

void app_tts_task(void *arg)
{
    (void)arg;

    QueueHandle_t q = app_bus_tts_queue();
    if (q == NULL) {
        ESP_LOGE(TAG, "tts 队列未初始化，任务退出");
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "语音播报任务启动（Core %d，优先级 %d）",
             xPortGetCoreID(), uxTaskPriorityGet(NULL));

    for (;;) {
        app_tts_msg_t msg;

        /* 阻塞等消息：没消息时完全不占 CPU */
        if (xQueueReceive(q, &msg, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        switch (msg.type) {
        case APP_TTS_MSG_CHAR:
            if (s_stop || !s_enabled) {
                break;
            }
            if (!s_pa_on) {
                audio_pa_enable(true);       /* 一轮只开一次 */
                s_pa_on = true;
                app_power_notify_activity(); /* 开始说话 = 用户还在，别让屏幕暗 */
            }
            {
                int ms = tts_play_char(msg.cp);
                if (ms > 0) {
                    s_round_ms += (uint32_t)ms;
                } else {
                    s_round_missing++;
                }
            }
            break;

        case APP_TTS_MSG_PAUSE:
            if (!s_stop && s_enabled) {
                app_power_notify_activity();     /* 停顿时也算“还在用”，长句子不会让屏幕暗掉 */
                tts_pause(msg.ms);
            }
            break;

        case APP_TTS_MSG_END:
        default:
            tts_finish(s_stop);
            break;
        }
    }
}

/* ============================ 四、初始化 ============================ */

/**
 * @brief  打开素材分区，把索引读进 PSRAM
 *
 * @note   失败不是致命错误：只意味着“没有语音”，文字对话照常。
 *         最常见原因：还没烧素材（python tools/voice/flash_voice.py）。
 */
static esp_err_t tts_pack_load(void)
{
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                      APP_TTS_PARTITION_SUBTYPE,
                                      APP_TTS_PARTITION_LABEL);
    if (s_part == NULL) {
        ESP_LOGW(TAG, "找不到素材分区 \"%s\"：语音播报将不可用"
                      "（先跑 python tools/voice/flash_voice.py 烧一次素材）",
                 APP_TTS_PARTITION_LABEL);
        return ESP_ERR_NOT_FOUND;
    }

    vpk_header_t hdr;
    if (esp_partition_read(s_part, 0, &hdr, sizeof(hdr)) != ESP_OK) {
        ESP_LOGE(TAG, "读素材包头失败");
        return ESP_FAIL;
    }
    if (memcmp(hdr.magic, VPK_MAGIC, 4) != 0) {
        ESP_LOGW(TAG, "素材分区里没有有效数据（magic=%.4s）：还没烧素材？", hdr.magic);
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (hdr.version != VPK_VERSION || hdr.codec != VPK_CODEC_IMA ||
        hdr.count == 0 || hdr.header_size != sizeof(vpk_header_t)) {
        ESP_LOGE(TAG, "素材包版本/格式不符（v%u codec=%u count=%u hsz=%u），请重新生成",
                 (unsigned)hdr.version, (unsigned)hdr.codec,
                 (unsigned)hdr.count, (unsigned)hdr.header_size);
        return ESP_ERR_INVALID_VERSION;
    }

    size_t need = (size_t)hdr.count * sizeof(vpk_index_t);
    s_index = (vpk_index_t *)heap_caps_malloc(need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_index == NULL) {
        s_index = (vpk_index_t *)malloc(need);      /* PSRAM 满了退回内部堆 */
    }
    if (s_index == NULL) {
        ESP_LOGE(TAG, "索引表分配失败（%u 字节）", (unsigned)need);
        return ESP_ERR_NO_MEM;
    }

    if (esp_partition_read(s_part, hdr.header_size, s_index, need) != ESP_OK) {
        ESP_LOGE(TAG, "读素材索引失败");
        free(s_index);
        s_index = NULL;
        return ESP_FAIL;
    }

    s_count       = hdr.count;
    s_data_off    = hdr.data_offset;
    s_sample_rate = hdr.sample_rate ? hdr.sample_rate : 16000;
    s_pack_ok     = true;

    ESP_LOGI(TAG, "素材包就绪：%u 个字，索引 %u 字节（PSRAM），采样率 %u Hz%s，"
                  "数据区 %u 字节，分区 %u KB",
             (unsigned)s_count, (unsigned)need, (unsigned)s_sample_rate,
             (tts_upsample_factor() > 1) ? "（设备端上采样到 16 kHz）" : "",
             (unsigned)hdr.data_size, (unsigned)(s_part->size / 1024));
    return ESP_OK;
}

esp_err_t app_tts_init(void)
{
    s_enabled = app_settings_get_tts_enabled();
    s_stop    = false;

    esp_err_t err = tts_pack_load();
    if (err != ESP_OK) {
        s_pack_ok = false;
        /* 开着播报却放不出声音会很困惑，开机给一句提示（只一次） */
        if (s_enabled) {
            app_bus_post_chat(CHAT_MSG_ERROR, "语音素材未烧写，播报不可用");
        }
    }

    ESP_LOGI(TAG, "语音播报：%s（开关：%s；素材：%s）",
             err == ESP_OK ? "可用" : "不可用",
             s_enabled ? "开" : "关",
             s_pack_ok ? "已加载" : "缺失");

    if (!audio_is_initialized()) {
        ESP_LOGW(TAG, "音频还没初始化，播报会静默跳过");
    }
    return (err == ESP_ERR_NO_MEM) ? err : ESP_OK;
}
