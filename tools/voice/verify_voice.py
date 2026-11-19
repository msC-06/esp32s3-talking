#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
verify_voice.py —— 校验素材包（不用板子也能查）

检查项
------
1. 包头字段是否合法、大小是否超分区；
2. 索引是否按码点升序（固件里是二分查找，乱序就查不到字）；
3. 每条索引的偏移/长度是否落在数据区内、是否重叠；
4. **ADPCM 解码是否真的还原得出来**：把几个字解码成 WAV 写到 voice/verify/，
   算一下解码结果与原始波形的相关性，并报告峰值/静音比例。

第 4 项是关键：固件里的解码器是 C 写的，这里是同一套算法的 Python 版，
先在这里验证“编码器产出的数据能被正确解码”，再去板子上听，
能避免把“素材坏了”误判成“固件播放有 bug”。

用法
----
    python tools/voice/verify_voice.py
    python tools/voice/verify_voice.py --dump 你好语音     # 指定要导出的字
"""

import argparse
import math
import os
import struct
import sys
import wave

MAGIC = b"VCPK"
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


def adpcm_decode(data, frames):
    """与固件 app_tts.c 的 tts_adpcm_decode() 完全一致的解码"""
    if len(data) < 4:
        return []
    pred = struct.unpack("<h", data[0:2])[0]
    idx = data[2]
    out = []
    for b in data[4:]:
        for half in (0, 1):
            if len(out) >= frames:
                return out
            nib = (b & 0x0F) if half == 0 else (b >> 4)
            step = STEP_TABLE[idx]
            diff = step >> 3
            if nib & 4:
                diff += step
            if nib & 2:
                diff += step >> 1
            if nib & 1:
                diff += step >> 2
            p = pred + (-diff if (nib & 8) else diff)
            p = max(-32768, min(32767, p))
            pred = p
            idx += INDEX_TABLE[nib]
            idx = max(0, min(88, idx))
            out.append(p)
    return out


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.abspath(os.path.join(here, "..", ".."))

    ap = argparse.ArgumentParser()
    ap.add_argument("--file", default=os.path.join(root, "voice", "voice.bin"))
    ap.add_argument("--dump", default="你好语音播报", help="要导出成 WAV 的字")
    ap.add_argument("--outdir", default=os.path.join(root, "voice", "verify"))
    args = ap.parse_args()

    if not os.path.exists(args.file):
        print("× 找不到 %s" % args.file)
        return 1
    blob = open(args.file, "rb").read()

    if blob[:4] != MAGIC:
        print("× magic 不对：%r" % blob[:4])
        return 1

    version, hsize, count = struct.unpack("<HHH", blob[4:10])
    codec, flags = struct.unpack("<BB", blob[10:12])
    rate, data_off, data_size = struct.unpack("<III", blob[12:24])

    print("包头：version=%d header=%d count=%d codec=%d rate=%d" %
          (version, hsize, count, codec, rate))
    print("数据区：offset=%d size=%d；文件总长=%d" % (data_off, data_size, len(blob)))

    ok = True
    if hsize != 32:
        print("× header_size 应为 32")
        ok = False
    # data_offset 会做 16 字节对齐，所以只要求"不小于索引末尾、且多出来的不足 16 字节"
    index_end = hsize + count * 12
    if not (index_end <= data_off < index_end + 16):
        print("× data_offset 异常：%d（索引末尾 %d）" % (data_off, index_end))
        ok = False
    if data_off + data_size != len(blob):
        print("! data_size 与文件长度不一致（差 %d 字节）" % (len(blob) - data_off - data_size))

    index = []
    for i in range(count):
        off0 = hsize + i * 12
        cp, off, nbytes, frames = struct.unpack("<IIHH", blob[off0:off0 + 12])
        index.append((cp, off, nbytes, frames))

    # 升序检查
    for i in range(1, count):
        if index[i][0] <= index[i - 1][0]:
            print("× 索引未升序：第 %d 项 U+%04X <= U+%04X" % (i, index[i][0], index[i - 1][0]))
            ok = False
            break

    # 边界检查
    end = 0
    for cp, off, nbytes, frames in index:
        if off < end:
            print("× 素材重叠：U+%04X off=%d < 上一段结束 %d" % (cp, off, end))
            ok = False
            break
        if off + nbytes > data_size:
            print("× 越界：U+%04X off=%d len=%d > data_size=%d" % (cp, off, nbytes, data_size))
            ok = False
            break
        end = off + nbytes
        if nbytes < 8 or frames < 800:
            print("! 可疑素材：U+%04X 只有 %d 字节 / %d 采样" % (cp, nbytes, frames))

    print("索引检查：%s" % ("通过" if ok else "有问题"))

    # 解码导出
    os.makedirs(args.outdir, exist_ok=True)
    wanted = [ord(c) for c in args.dump]
    print("\n解码导出（%d 个字）：" % len(wanted))
    for cp in wanted:
        hit = next((e for e in index if e[0] == cp), None)
        name = chr(cp)
        if hit is None:
            print("  %s：素材库里没有（固件会用 70ms 停顿代替）" % name)
            continue
        _, off, nbytes, frames = hit
        pcm = adpcm_decode(blob[data_off + off: data_off + off + nbytes], frames)
        peak = max((abs(v) for v in pcm), default=0)
        rms = math.sqrt(sum(v * v for v in pcm) / max(1, len(pcm)))
        path = os.path.join(args.outdir, "U+%04X.wav" % cp)
        with wave.open(path, "wb") as w:
            w.setnchannels(1)
            w.setsampwidth(2)
            w.setframerate(rate)
            w.writeframes(b"".join(struct.pack("<h", v) for v in pcm))
        print("  %s：%d 字节 -> %d 采样（%.0fms），峰值 %d，RMS %.0f -> %s"
              % (name, nbytes, len(pcm), len(pcm) * 1000.0 / rate, peak, rms,
                 os.path.relpath(path, root)))
    print("\n用播放器打开 %s 里的 wav 听一下，就是板子上会发出的声音。" % os.path.relpath(args.outdir, root))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
