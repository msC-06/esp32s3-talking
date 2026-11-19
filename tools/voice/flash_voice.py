#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
flash_voice.py —— 把 voice.bin 烧进 Flash 的 voice 分区

为什么要单独烧
--------------
素材包 3.2MB，是**数据分区**，不属于 idf.py 管的 app/bootloader/分区表，
所以 `idf.py flash` 不会带它。改素材时只需要跑这一条，不用重编固件。

前置条件
--------
1. 已经编译过一次（要 build/partition_table/partition-table.bin 来查偏移）；
2. voice/voice.bin 已经用 gen_voice.py 生成；
3. 串口没被别的程序占着。

esptool 从哪来
--------------
**不需要**先进入 IDF 命令行环境：脚本会自己按顺序找
  · PATH 上的 esptool.py / esptool；
  · IDF 自带 venv（C:\Espressif\tools\python\*\venv\Scripts\esptool.exe）；
  · 当前 python 的 -m esptool。
都找不到时用 --esptool 手动指定路径即可。
（所以在 Anaconda/base 环境里直接 `python tools/voice/flash_voice.py -p COM22` 也能用。）

用法
----
    python tools/voice/flash_voice.py -p COM22
    python tools/voice/flash_voice.py -p COM22 -b 460800
    python tools/voice/flash_voice.py --check-only      # 只打印偏移和大小，不烧

偏移怎么来的
------------
直接解析 build/partition_table/partition-table.bin（每条 32 字节：
magic/type/subtype/offset/size/label/flags），按 label == "voice" 找到那条。
所以改了 partitions.csv 也不用改这个脚本。
"""

import argparse
import glob
import os
import shutil
import struct
import subprocess
import sys

PART_ENTRY_SIZE = 32
MAGIC = b"\xaa\x50"


def find_partition(table_bin, label):
    with open(table_bin, "rb") as f:
        data = f.read()
    for i in range(0, len(data), PART_ENTRY_SIZE):
        e = data[i:i + PART_ENTRY_SIZE]
        if len(e) < PART_ENTRY_SIZE or e[0:2] != MAGIC:
            break
        ptype, subtype = e[2], e[3]
        off = struct.unpack("<I", e[4:8])[0]
        size = struct.unpack("<I", e[8:12])[0]
        name = e[12:28].split(b"\x00")[0].decode("utf-8", "replace")
        if name == label:
            return off, size, ptype, subtype
    return None


def find_esptool(explicit=None):
    """找出一个真正能用的 esptool，返回命令行前缀（list）或 None

    顺序很重要：先看 PATH（进了 IDF 命令行环境时最省事），
    再看 IDF 自带的 python 虚拟环境（很多人是在 Anaconda/base 环境里直接跑这个脚本，
    那种 python 里没有 esptool，必须借 IDF 的 venv）。
    """
    if explicit:                                   # 用户用 --esptool 指定
        return [explicit]

    cands = []

    # 1) PATH 上的 esptool
    for name in ("esptool.py", "esptool"):
        p = shutil.which(name)
        if p:
            cands.append([p])

    # 2) IDF 各版本自带的 venv（ESP-IDF 5.x 的 EIM / 离线安装器都是这个布局）
    tools_root = os.environ.get("IDF_TOOLS_PATH") or r"C:\Espressif"
    patterns = [
        os.path.join(tools_root, "tools", "python", "*", "venv", "Scripts", "esptool.exe"),
        os.path.join(tools_root, "tools", "python", "*", "venv", "bin", "esptool.py"),
        os.path.join(os.path.expanduser("~"), ".espressif", "python_env", "*", "Scripts", "esptool.exe"),
        os.path.join(os.path.expanduser("~"), ".espressif", "python_env", "*", "bin", "esptool.py"),
    ]
    for pat in patterns:
        for p in sorted(glob.glob(pat), reverse=True):   # 版本号大的排前面
            cands.append([p])

    # 3) 最后才用当前 python 的 -m esptool（base/Anaconda 环境里通常没有）
    cands.append([sys.executable, "-m", "esptool"])

    return cands


def run_esptool(args, explicit=None):
    """依次尝试候选 esptool，返回 (是否成功, 失败类型, 完整输出)

    失败类型：""=成功 / "missing"=没有可用的 esptool / "failed"=esptool 跑了但烧写失败

    注意：不能"第一个能启动就用它"——当前 python 里没装 esptool 时它也能启动，
    只是立刻报 No module named esptool 并退出。所以要按输出内容判断是否换下一个。
    """
    cands = find_esptool(explicit)
    if not cands:
        print("× 找不到 esptool。请先进入 ESP-IDF 命令行环境，或用 --esptool 指定路径。")
        return False, "missing", ""

    last_msg = ""
    for cmd in cands:
        shown = os.path.basename(cmd[0]) if len(cmd) == 1 else " ".join(cmd[:3])
        try:
            r = subprocess.run(cmd + args, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, text=True,
                               errors="replace")
        except (FileNotFoundError, OSError):
            continue

        out = r.stdout or ""
        # 这个候选根本没装 esptool 模块 / 不是 esptool —— 换下一个
        if "No module named" in out or "unrecognized arguments" in out:
            last_msg = out.strip().splitlines()[-1] if out.strip() else ""
            continue
        if "is not recognized" in out or "cannot find the file" in out.lower():
            continue

        # 真正的 esptool 输出：原样打给用户看（烧写进度/校验结果都在里面）
        sys.stdout.write(out)
        sys.stdout.flush()
        if r.returncode == 0:
            print("  （使用 %s）" % shown)
            return True, "", out
        return False, "failed", out      # 是 esptool 但烧失败了，别拿别的再试

    if last_msg:
        print("  esptool 最后一行输出：%s" % last_msg)
    print("× 找不到可用的 esptool。请先进入 ESP-IDF 命令行环境再运行，"
          "或用 --esptool 指定，例如：\n"
          r"    python tools/voice/flash_voice.py -p COM22 "
          r"--esptool C:\Espressif\tools\python\v5.5.5\venv\Scripts\esptool.exe")
    return False, "missing", last_msg


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.abspath(os.path.join(here, "..", ".."))

    ap = argparse.ArgumentParser()
    ap.add_argument("--file", default=os.path.join(root, "voice", "voice.bin"))
    ap.add_argument("--port", "-p", default=None, help="串口，例如 COM22")
    ap.add_argument("--baud", "-b", default="460800")
    ap.add_argument("--esptool", default=None,
                    help=r"手动指定 esptool 路径（不知道在哪就不用填，脚本会自己找 IDF 的）")
    ap.add_argument("--check-only", action="store_true")
    args = ap.parse_args()

    table = os.path.join(root, "build", "partition_table", "partition-table.bin")
    if not os.path.exists(table):
        print("× 找不到 %s\n  先编译一次：idf.py build" % table)
        return 1

    if not os.path.exists(args.file):
        print("× 找不到素材包 %s\n  先生成：python tools/voice/gen_voice.py" % args.file)
        return 1

    info = find_partition(table, "voice")
    if info is None:
        print("× 分区表里没有 voice 分区：检查 partitions.csv，然后 idf.py build")
        return 1
    off, size, ptype, subtype = info
    fsize = os.path.getsize(args.file)

    print("分区 voice : type=0x%02X subtype=0x%02X offset=0x%06X size=%u KB"
          % (ptype, subtype, off, size // 1024))
    print("素材包     : %s（%.2f MB）" % (args.file, fsize / 1024 / 1024))

    if fsize > size:
        print("× 素材包比分区大！要么调大 partitions.csv 的 voice 分区，"
              "要么把字表改小后重新生成")
        return 1
    if args.check_only:
        return 0
    if not args.port:
        print("× 需要串口：-p COM22（Windows 在设备管理器里看）")
        return 1

    print("开始烧写 ...")
    write_args = ["--chip", "esp32s3", "-p", args.port, "-b", args.baud,
                  "write_flash", "0x%06X" % off, args.file]
    ok, kind, out = run_esptool(write_args, args.esptool)

    # 串口打不开 → 换波特率也没用，直接说原因
    if not ok and ("Could not open" in out or "port is busy" in out):
        print("× 打开串口 %s 失败：串口被占用或不存在。\n"
              "  1) 关掉 idf.py monitor / 串口助手 / 其它占用该口的程序；\n"
              "  2) 在设备管理器里确认端口号（COMxx 写对了吗）。" % args.port)
        return 1

    # 460800 在部分 USB-TTL（CH340/CP210x）+ 长线的情况下会失败，自动降速再试一次
    if not ok and kind == "failed" and args.baud not in ("115200", "230400"):
        print("\n降速到 115200 再试一次（高速常受劣质 USB 线 / 延长线影响）...")
        write_args[5] = "115200"            # 列表里第 5 项是 -b 后面的波特率
        ok, kind, out = run_esptool(write_args, args.esptool)

    if not ok:
        print("× 烧写失败。常见原因：串口被占用（关掉串口监视器）、波特率太高、"
              "板子没进下载模式（按住 BOOT 再点一下 RST）")
        return 1

    print("√ 完成。复位后串口日志里应能看到：APP_TTS: 素材包就绪：N 个字 ...")
    return 0


if __name__ == "__main__":
    sys.exit(main())
