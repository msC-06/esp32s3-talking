#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gen_voice.py —— 生成“汉字语音素材包”（voice.bin）

做什么
------
把一份字表里的每个汉字，用**在线女声**（百度短文本合成，默认度小鹿 5118）
逐字合成一段音频，然后：
    1. 掐掉首尾静音 + 加 5ms 淡入淡出（避免拼接时的“咔哒”声）；
    2. 用 IMA ADPCM（4bit）压缩，压缩比 4:1；采样率默认 8kHz（aue=5），
       单字约 1.5KB，3584KB 分区能放约 2500 字；--rate 16000 则约 1259 字；
    3. 打成一个带索引的二进制包，烧进 Flash 的 voice 分区。

素材来源
--------
百度短文本在线合成 REST 接口，aue=4 直接返回 16kHz/16bit 单声道裸 PCM。
发音人（per）在下面 PER 里改：5118=度小鹿（甜美女声，默认）/0=度小美/111=度小萌。

用法
----
    # 1. 先小批量试跑，看看体积和时间（20 个字）
    python gen_voice.py --limit 20

    # 2. 正式生成（默认 8kHz，按 voice 分区 3584KB 装满为止）
    python gen_voice.py --budget 3670016

    # 3. 想换回 16kHz（音质更好、字数减半）就加 --rate 16000
    python gen_voice.py --rate 16000 --budget 3670016

    # 4. 生成完会打印每个字平均多少字节、分区占用多少、还剩几个字的空间

缓存
----
每合成一个字就存进 .cache/voice_<rate>_<per>.pkl，重跑时已缓存的字直接跳过。
所以"先跑 2450 字看剩多少、再补到 2500"不会重复调接口；中途 Ctrl+C 也不丢进度。

密钥
----
默认从 components/app/app_config_secret.h 里读 BAIDU_ASR_API_KEY / SECRET_KEY
（语音合成和语音识别共用同一个应用的 access_token），也可以用
--key / --secret 直接传。
"""

import argparse
import json
import os
import pickle
import re
import sys
import time
import urllib.parse
import urllib.request
from struct import pack

# ---------------------------------------------------------------- 常量

TTS_URL = "https://tsn.baidu.com/text2audio"
TOKEN_URL = "https://aip.baidubce.com/oauth/2.0/token"

PER = 5118          # 发音人：5118 度小鹿（甜美女声）
SPD = 5             # 语速 0~15
PIT = 5             # 音调 0~15
VOL = 8             # 音量 0~15

# 采样率 / 编码格式
#   16000：百度的 aue=4，音质最好，单字约 2.9KB —— 3584KB 分区只能放约 1259 字
#    8000：百度的 aue=5，单字约 1.5KB —— 同样分区能放约 2500 字
# 8k 是**接口原生输出**（不是从 16k 重采样下来的），设备端 app_tts.c 每样本输出两次
# 插值回 16kHz，音高与时长都不变，只是高频截止到 4kHz（听起来像电话音）。
# 板载小喇叭本身 4kHz 以上就衰减得厉害，实际听感损失比数字看上去小。
DEFAULT_RATE = 8000
RATE_TO_AUE = {16000: 4, 8000: 5}
SAMPLE_RATE = DEFAULT_RATE
AUE = RATE_TO_AUE[DEFAULT_RATE]

# 掐静音的阈值（16bit，约 -38dBFS）和保留的边距
SILENCE_THR = 300
EDGE_PAD_MS = 25        # 掐完之后两端各补多少静音
FADE_MS = 5             # 淡入淡出时长
MAX_CLIP_MS = 900       # 单个字最长 0.9 秒（再长多半是合成异常）

MAGIC = b"VCPK"
VERSION = 1
HEADER_SIZE = 32
CODEC_IMA_ADPCM = 1

# 这些字符**永远优先分配预算**：0-9 与 A-Z。
# 原因：按字频装满时，chars.txt 末尾的数字/字母（只有 36 个）很容易被预算截掉，
# 结果 "WiFi" 里的 W/I/F 没有素材、变成 80ms 停顿，听起来像漏字。
# 它们一共只占 ~50KB（0.7% 分区），但决定了英文缩写能不能念出来，必须保底。
ALWAYS_INCLUDE = set("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ")

# ---------------------------------------------------------------- ADPCM

STEP_TABLE = [
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34,
    37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157,
    173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598,
    658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878,
    2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
]
INDEX_TABLE = [-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8]


def clamp16(v):
    return -32768 if v < -32768 else (32767 if v > 32767 else v)


def adpcm_encode(samples):
    """IMA ADPCM 编码（每段自己带头：predictor int16 + index uint8 + 2 字节保留）。

    返回 (header_bytes, nibble_bytes)。解码端拿到 header 里的 predictor/index
    就能独立解这一段，不需要上一段的状态。
    """
    if not samples:
        return struct_header(0, 0), b""

    predictor = int(samples[0])
    index = 0
    out = bytearray()
    nibbles = []

    for s in samples:
        step = STEP_TABLE[index]
        diff = int(s) - predictor

        sign = 0
        if diff < 0:
            sign = 8
            diff = -diff

        delta = 0
        vpdiff = step >> 3
        if diff >= step:
            delta |= 4
            diff -= step
            vpdiff += step
        if diff >= (step >> 1):
            delta |= 2
            diff -= step >> 1
            vpdiff += step >> 1
        if diff >= (step >> 2):
            delta |= 1
            vpdiff += step >> 2

        predictor += -vpdiff if sign else vpdiff
        predictor = clamp16(predictor)
        index += INDEX_TABLE[delta]
        index = 0 if index < 0 else (88 if index > 88 else index)

        nibbles.append(delta | sign)

    for i in range(0, len(nibbles) - 1, 2):
        out.append(nibbles[i] | (nibbles[i + 1] << 4))
    if len(nibbles) % 2:
        out.append(nibbles[-1])

    return struct_header(int(samples[0]), 0), bytes(out)


def struct_header(predictor, index):
    return pack("<hBB", clamp16(predictor), index, 0)


# ---------------------------------------------------------------- 音频处理

def pcm16_from_bytes(data):
    n = len(data) // 2
    return [int.from_bytes(data[2 * i:2 * i + 2], "little", signed=True) for i in range(n)]


def trim_and_shape(samples, rate):
    """掐首尾静音 + 两端补 EDGE_PAD_MS + 5ms 淡入淡出"""
    if not samples:
        return []

    start = 0
    end = len(samples) - 1
    while start < len(samples) and abs(samples[start]) < SILENCE_THR:
        start += 1
    while end > start and abs(samples[end]) < SILENCE_THR:
        end -= 1
    if start >= end:                      # 整段都是静音
        return []

    body = samples[start:end + 1]

    max_n = int(rate * MAX_CLIP_MS / 1000)
    if len(body) > max_n:
        body = body[:max_n]

    pad = int(rate * EDGE_PAD_MS / 1000)
    body = [0] * pad + body + [0] * pad

    fade = max(1, int(rate * FADE_MS / 1000))
    for i in range(fade):
        body[i] = int(body[i] * i / fade)
        body[-1 - i] = int(body[-1 - i] * i / fade)

    return body


# ---------------------------------------------------------------- 网络

def http_get(url, binary=True, timeout=20):
    req = urllib.request.Request(url, headers={"User-Agent": "esp32-talking/1.0"})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        data = r.read()
    return data if binary else data.decode("utf-8", "replace")


def get_token(key, secret):
    q = urllib.parse.urlencode({
        "grant_type": "client_credentials",
        "client_id": key,
        "client_secret": secret,
    })
    obj = json.loads(http_get(TOKEN_URL + "?" + q, binary=False))
    if "access_token" not in obj:
        raise RuntimeError("取 token 失败: %s" % obj)
    return obj["access_token"]


def synth(token, text, cuid="esp32s3-talking"):
    """合成一段文本，返回 16k/16bit 单声道 PCM bytes；失败返回 None"""
    q = urllib.parse.urlencode({
        "tex": text, "tok": token, "cuid": cuid, "ctp": 1, "lan": "zh",
        "spd": SPD, "pit": PIT, "vol": VOL, "per": PER, "aue": AUE,
    })
    for attempt in range(3):
        try:
            data = http_get(TTS_URL + "?" + q)
            if data[:1] == b"{":
                obj = json.loads(data.decode("utf-8", "replace"))
                print("    ! 接口错误 err_no=%s %s" % (obj.get("err_no"), obj.get("err_msg")))
                return None
            if len(data) < 320:        # 太短，当失败
                return None
            return data
        except Exception as e:         # noqa: BLE001
            if attempt == 2:
                print("    ! 请求异常: %s" % e)
                return None
            time.sleep(0.6 * (attempt + 1))
    return None


# ---------------------------------------------------------------- 主流程

def read_secret(path):
    key = secret = None
    try:
        with open(path, "r", encoding="utf-8") as f:
            text = f.read()
        m = re.search(r'#define\s+BAIDU_ASR_API_KEY\s+"([^"]+)"', text)
        if m:
            key = m.group(1)
        m = re.search(r'#define\s+BAIDU_ASR_SECRET_KEY\s+"([^"]+)"', text)
        if m:
            secret = m.group(1)
    except OSError:
        pass
    return key, secret


def load_chars(path):
    chars = []
    seen = set()
    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.split("#")[0].strip()
            for ch in line:
                if ch.isspace():
                    continue
                if ch not in seen:
                    seen.add(ch)
                    chars.append(ch)
    return chars


# ---------------------------------------------------------------- 断点续跑缓存
#
# 2500 个字大约要 20 分钟，中途断网/关窗口都会前功尽弃。
# 所以每合成一个字就写进 pickle（每 25 个字刷一次盘），下次跑同一条命令时
# 已缓存的字不再调接口，只补新的。这也让"按预算逐步逼近分区上限"变成可能：
# 先跑 2450 字，看还剩多少空间，再跑 2500 字，前面那 2450 个不会再花时间。
def cache_load(path):
    try:
        with open(path, "rb") as f:
            obj = pickle.load(f)
        if isinstance(obj, dict):
            return obj
    except (OSError, pickle.UnpicklingError, EOFError):
        pass
    return {}


def cache_save(path, cache):
    tmp = path + ".tmp"
    try:
        d = os.path.dirname(path)
        if d:
            os.makedirs(d, exist_ok=True)
        with open(tmp, "wb") as f:
            pickle.dump(cache, f, protocol=4)
        os.replace(tmp, path)
    except OSError as e:
        print("  ! 缓存写入失败（不影响本次生成）：%s" % e)


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.abspath(os.path.join(here, "..", ".."))

    ap = argparse.ArgumentParser()
    ap.add_argument("--chars", default=os.path.join(here, "chars.txt"))
    ap.add_argument("--out", default=os.path.join(root, "voice", "voice.bin"))
    ap.add_argument("--limit", type=int, default=0, help="只生成前 N 个字（试跑用）")
    ap.add_argument("--rate", type=int, default=DEFAULT_RATE, choices=sorted(RATE_TO_AUE),
                    help="音频采样率：8000（默认，约 2500 字）或 16000（约 1259 字）")
    ap.add_argument("--budget", type=int, default=0,
                    help="字节预算（分区大小）：装满就停，0 = 不做限制")
    ap.add_argument("--cache", default=None, help="断点续跑缓存（默认 .cache/voice_<rate>_<per>.pkl）")
    ap.add_argument("--key", default=None)
    ap.add_argument("--secret", default=None)
    ap.add_argument("--delay", type=float, default=0.25, help="每次请求间隔（秒）")
    args = ap.parse_args()

    # 采样率是全局的：synth() 用它决定 aue，trim_and_shape() 用它算补零长度
    global SAMPLE_RATE, AUE
    SAMPLE_RATE = args.rate
    AUE = RATE_TO_AUE[args.rate]

    cache_path = args.cache or os.path.join(here, ".cache",
                                           "voice_%d_%d.pkl" % (args.rate, PER))
    cache = cache_load(cache_path)

    key, secret = args.key, args.secret
    if not key or not secret:
        k2, s2 = read_secret(os.path.join(root, "components", "app", "app_config_secret.h"))
        key = key or k2
        secret = secret or s2
    if not key or not secret:
        print("× 找不到百度密钥（--key/--secret，或 app_config_secret.h）")
        return 1

    chars = load_chars(args.chars)
    if args.limit:
        chars = chars[: args.limit]
    # 数字/字母提到最前面，保证它们在预算里一定拿得到位置（详见 ALWAYS_INCLUDE 的注释）
    chars = ([c for c in chars if c in ALWAYS_INCLUDE]
             + [c for c in chars if c not in ALWAYS_INCLUDE])
    print("字表：%d 个字（%s）" % (len(chars), args.chars))
    print("采样率：%d Hz（aue=%d）  预算：%s"
          % (args.rate, AUE, ("%.1f KB" % (args.budget / 1024)) if args.budget else "不限"))
    print("缓存：%s（已有 %d 个字）" % (cache_path, len(cache)))

    token = get_token(key, secret)
    print("token 就绪：%s..." % token[:24])

    # 单字最长 900ms（MAX_CLIP_MS），换算成"最短还要留多少空间才能再放一个字"
    max_clip_bytes = int(SAMPLE_RATE * MAX_CLIP_MS / 1000) * 2 // 4 + 4 + 12

    clips = []           # (cp, adpcm_bytes, frames)
    used = HEADER_SIZE   # 32 字节头 + 每个字的索引与数据
    skipped_fail = 0
    skipped_full = 0
    t0 = time.time()
    dirty = 0

    for i, ch in enumerate(chars):
        if args.budget and used + max_clip_bytes > args.budget:
            print("  [%4d/%4d] 剩余 %d 字节，放不下最长的字了 —— 收工"
                  % (i + 1, len(chars), args.budget - used))
            break

        blob_frames = cache.get(ch)
        if blob_frames is None:
            pcm = synth(token, ch)
            if pcm is None:
                print("  [%4d/%4d] %s 合成失败，跳过" % (i + 1, len(chars), ch))
                skipped_fail += 1
                time.sleep(args.delay)
                continue

            samples = pcm16_from_bytes(pcm)
            shaped = trim_and_shape(samples, SAMPLE_RATE)
            if not shaped:
                print("  [%4d/%4d] %s 全是静音，跳过" % (i + 1, len(chars), ch))
                skipped_fail += 1
                time.sleep(args.delay)
                continue

            hdr, body = adpcm_encode(shaped)
            blob_frames = (hdr + body, len(shaped))
            cache[ch] = blob_frames
            dirty += 1
            if dirty >= 25:
                cache_save(cache_path, cache)
                dirty = 0
            time.sleep(args.delay)

        blob, frames = blob_frames

        # 预算检查：这个字放得下就收，放不下就跳过（后面的短字还有机会）
        if args.budget and used + 12 + len(blob) > args.budget:
            skipped_full += 1
            continue

        clips.append((ord(ch), blob, frames))
        used += 12 + len(blob)

        if len(clips) % 50 == 0:
            print("  [%4d/%4d] 已用 %.1f KB（%d 字），平均 %.0f 字节/字，用时 %.0f 秒"
                  % (i + 1, len(chars), used / 1024, len(clips),
                     sum(len(c[1]) for c in clips) / len(clips), time.time() - t0))

    if dirty:
        cache_save(cache_path, cache)

    if not clips:
        print("× 一个字都没合成成功")
        return 1

    # -------- 打包 --------
    clips.sort(key=lambda c: c[0])
    index_size = len(clips) * 12
    data_off = HEADER_SIZE + index_size
    data_off = (data_off + 15) // 16 * 16        # 16 字节对齐，方便将来 mmap

    blobs = []
    off = 0
    index = []
    for cp, blob, frames in clips:
        index.append((cp, off, len(blob), frames))
        blobs.append(blob)
        off += len(blob)

    out = bytearray()
    out += MAGIC
    out += pack("<HHH", VERSION, HEADER_SIZE, len(clips))     # 4+6 = 10
    out += pack("<BB", CODEC_IMA_ADPCM, 0)                    # +2  = 12
    out += pack("<III", SAMPLE_RATE, data_off, off)           # +12 = 24
    out += b"\x00" * (HEADER_SIZE - len(out))                 # 补齐到 32 字节
    assert len(out) == HEADER_SIZE, len(out)

    for cp, o, ln, frames in index:
        out += pack("<IIHH", cp, o, ln, min(frames, 0xFFFF))
    pad = data_off - len(out)
    out += b"\x00" * pad
    for blob in blobs:
        out += blob

    out_dir = os.path.dirname(os.path.abspath(args.out))
    os.makedirs(out_dir, exist_ok=True)
    with open(args.out, "wb") as f:
        f.write(out)

    total = len(out)
    print("\n==== 完成 ====")
    print("字数      : %d（跳过 %d 个放不下的）" % (len(clips), skipped_full))
    print("包大小    : %.3f MB（%d 字节）" % (total / 1024 / 1024, total))
    print("平均/字   : %.0f 字节" % (total / len(clips)))
    print("总时长    : %.1f 秒音频（%d Hz）" % (sum(c[2] for c in clips) / SAMPLE_RATE, SAMPLE_RATE))
    print("输出      : %s" % args.out)
    if args.budget:
        print("分区占用  : %.2f%%（预算 %d 字节，还剩 %d 字节 ≈ %.0f 字的空间）"
              % (100.0 * total / args.budget, args.budget, args.budget - total,
                 (args.budget - total) / (total / len(clips))))
    if skipped_fail:
        print("注意：有 %d 个字合成失败被跳过（重跑会补上，缓存里已有的不会重复请求）" % skipped_fail)
    print("提示：烧写用 `python tools/voice/flash_voice.py -p COMxx`；"
          "分区 3584KB，包不能超过它。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
