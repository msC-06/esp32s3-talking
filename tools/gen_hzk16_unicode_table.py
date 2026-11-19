#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gen_hzk16_unicode_table.py —— 兼容入口（已并入 gen_font_ext.py）。

历史：
    本脚本最早只负责“GB2312 -> Unicode 映射表”。现在映射表还要包含
    ASCII 标点（虚拟码 0xFF00|索引）和 GB2312 缺字符号（— · •），
    这些扩展字形的点阵也必须和映射表**同时**生成，否则码位和字模会错位。
    所以生成逻辑统一搬到了 tools/gen_font_ext.py，本脚本只做转发，
    保证老的命令 `python tools/gen_hzk16_unicode_table.py` 仍然可用且结果一致。

用法（保持兼容）：
    python tools/gen_hzk16_unicode_table.py
等价于：
    python tools/gen_font_ext.py hzk16.bin build/fontx.bin
输出：
    - components/my_drivers/font_hzk16/hzk16_unicode_table.c（映射表）
    - components/my_drivers/font_hzk16/hzk16_ext_table.c   （扩展字形格子宽度）
    - build/fontx.bin                                      （扩展字形镜像，烧 fontx 分区）
"""

import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))

import gen_font_ext  # noqa: E402


def main():
    src = os.path.join(ROOT, "hzk16.bin")
    if not os.path.exists(src):
        print("[fontx] ERROR: 找不到 %s" % src)
        return 1
    out = os.path.join(ROOT, "build", "fontx.bin")
    sys.argv = ["gen_font_ext.py", src, out]
    return gen_font_ext.main()


if __name__ == "__main__":
    sys.exit(main())
