#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gen_font_ext.py —— 生成 HZK16 字库的「扩展字形区」+ 重写 Unicode 映射表。

为什么需要：
    标准 HZK16 只寻址 GB2312（区 1~87）。这带来两个盲区：
      1. ASCII 标点（- ~ # * / ( ) 等）是单字节，GB2312 里**只有全角形式**，
         映射表里查不到 -> 只能靠 lv_font_montserrat_14 回退。14px 的西文标点
         落在 16px 的中文行里又细又小，短横线/波浪线几乎看不见。
      2. LLM 常输出 GB2312 没有的符号（— 破折号、· 间隔号、• 项目符号），
         它们同样只能回退，字形和中文不搭。

做法：
    从 hzk16.bin 里**现有**的全角字形出发，生成一套扩展字模：
      - ASCII 标点：取对应的全角形（U+FF01..U+FF5E 与 ASCII 一一对应），
        按包围盒裁切后压到 8 像素宽（半角），塞进 8x16 的格子；
      - — / · / •：直接复用全角 ―(U+2015) / ・(U+30FB) 的点阵（16x16）。
    扩展字模写进 fontx 分区（见 partitions.csv），映射表里用虚拟码
        0xFF00 | 索引
    表示，驱动侧按索引取模，不需要再维护第二张表。

压缩算法（关键）：
    - 包围盒宽 <= 8：原样 1:1 居中放进 8 列（不缩放，笔画粗细不变）；
    - 包围盒宽 > 8：按列分组做 OR 归并（8 组），斜线不会被采样漏掉成虚线。
    "相邻两列直接 OR（不裁包围盒）" 会把居中字形劈成两半（！ -> #......#），
    所以必须先算包围盒。

用法（CMake 会自动调用；也可手工执行）：
    python tools/gen_font_ext.py hzk16.bin build/fontx.bin
输出：
    1) 指定的 fontx.bin 镜像（16 字节头 + 每字 32 字节）
    2) components/my_drivers/font_hzk16/hzk16_ext_table.c（索引 -> 格子宽度）
    3) components/my_drivers/font_hzk16/hzk16_unicode_table.c（Unicode -> 码位，含扩展项）
    内容没变就不重写文件，避免无谓的重新编译。
"""

import os
import sys

# ---------------------------------------------------------------------------
# 扩展字形表定义（索引顺序是**协议**：驱动、映射表、bin 三者必须一致）
# ---------------------------------------------------------------------------

EXT_CODE_BASE = 0xFF00          # 虚拟码前缀：0xFF00 | 索引
EXT_HEADER_BYTES = 16           # fontx 镜像头部长度
EXT_MAGIC = b"HXFX"
EXT_VERSION = 1

# ASCII 标点：排除数字(0x30-0x39)、大写(0x41-0x5A)、小写(0x61-0x7A)
ASCII_PUNCT = [c for c in range(0x21, 0x7F)
               if not (0x30 <= c <= 0x39 or 0x41 <= c <= 0x5A or 0x61 <= c <= 0x7A)]

# GB2312 完全没有、但中文文本很常见的符号：(目标字符, 源字符, 格子宽度)
FULLWIDTH_EXTRA = [
    ("\u2014", "\u2015", 16),   # —  破折号  <- ―(U+2015) 全角横线
    ("\u00B7", "\u30FB", 16),   # ·  间隔号  <- ・(日文中点)
    ("\u2022", "\u30FB", 16),   # •  项目符号 <- ・
]

# 只要改映射、不需要新字模的别名：(目标字符, 直接复用的 GB2312 编码字符)
ALIAS_ONLY = [
    ("\u2013", "-"),            # –  短破折号 -> 半角连字符字模
    ("\u22EF", "\u2026"),       # ⋯  居中省略号 -> …(U+2026) 字模
]

# 手工字形（8 列 x 16 行，'#' = 亮点）。只覆盖“压缩后不好看”的几个：
#   '-' 源字是 1 像素高的细线，压完仍然看不见 -> 画成 2 像素粗的短横
#   '~' 源字 15 列宽，压到 8 列波形会碎 -> 重画成 3 行连续波
#   '$' 源字里的竖线在压缩后和 S 缠在一起 -> 重画
MANUAL_HALF = {
    0x2D: [
        "........", "........", "........", "........", "........", "........",
        "........", "########", "########", "........", "........", "........",
        "........", "........", "........", "........",
    ],
    0x7E: [
        "........", "........", "........", "........", "........", "........",
        "..##....", "##..##..", "......##", "........", "........", "........",
        "........", "........", "........", "........",
    ],
    0x24: [
        "........", "...#....", "..####..", ".#..#...", ".#..#...", "..##....",
        "....##..", ".....#..", ".....#..", ".#....#.", "..####..", "...#....",
        "...#....", "........", "........", "........",
    ],
}

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_DIR = os.path.join(ROOT, "components", "my_drivers", "font_hzk16")

HZK16_VALID_BYTES = 87 * 94 * 32      # 261696


# ---------------------------------------------------------------------------
# 基础工具
# ---------------------------------------------------------------------------

def load_hzk(path):
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < HZK16_VALID_BYTES:
        print("[fontx] WARN: %s 只有 %d 字节，不足 %d（GB2312 区不完整）"
              % (path, len(data), HZK16_VALID_BYTES))
    return data


def gb_code(ch):
    """字符 -> GB2312 双字节码；不是 GB2312 双字节字符则返回 None"""
    try:
        b = ch.encode("gb2312")
    except UnicodeEncodeError:
        return None
    return (b[0] << 8) | b[1] if len(b) == 2 else None


def glyph_of(data, code):
    """按 GB2312 双字节码取 32 字节点阵"""
    qu, wei = (code >> 8) - 0xA0, (code & 0xFF) - 0xA0
    off = ((qu - 1) * 94 + (wei - 1)) * 32
    blk = data[off:off + 32]
    return blk if len(blk) == 32 else None


def to_rows(g):
    """32 字节 -> 16 行 x 16 列的 0/1 矩阵"""
    rows = []
    for y in range(16):
        hi, lo = g[y * 2], g[y * 2 + 1]
        rows.append([(hi >> (7 - x)) & 1 for x in range(8)] +
                    [(lo >> (7 - x)) & 1 for x in range(8)])
    return rows


def rows_to_glyph(rows):
    """16 行 x 16 列 -> 32 字节（高位在前）"""
    out = bytearray(32)
    for y in range(16):
        hi = lo = 0
        for x in range(8):
            if rows[y][x]:
                hi |= 1 << (7 - x)
            if rows[y][x + 8]:
                lo |= 1 << (7 - x)
        out[y * 2], out[y * 2 + 1] = hi, lo
    return bytes(out)


def bbox(rows):
    xs = [x for row in rows for x in range(16) if row[x]]
    if not xs:
        return None
    ys = [y for y in range(16) if any(rows[y])]
    return min(xs), max(xs), min(ys), max(ys)


def squash_half(rows):
    """
    16 列 -> 8 列（半角）。结果放在每行的**第一个字节**（左 8 列），右半字节清零。

    规则：包围盒宽 <= 8 原样居中；> 8 按列分组 OR 归并。
    """
    bb = bbox(rows)
    out = [[0] * 16 for _ in range(16)]
    if bb is None:
        return out

    x0, x1, y0, y1 = bb
    w = x1 - x0 + 1

    for y in range(y0, y1 + 1):
        for ox in range(8):
            if w <= 8:
                sx = x0 + ox - (8 - w) // 2
                hit = (x0 <= sx <= x1) and rows[y][sx]
            else:
                lo = x0 + (ox * w) // 8
                hi = x0 + ((ox + 1) * w) // 8 - 1
                if hi < lo:
                    hi = lo
                hit = any(rows[y][s] for s in range(lo, min(hi, x1) + 1))
            out[y][ox] = 1 if hit else 0
    return out


# ---------------------------------------------------------------------------
# 构建扩展字形表
# ---------------------------------------------------------------------------

def manual_rows(lines):
    """["...##..." x16] -> 16x16 的 0/1 矩阵（只占左 8 列）"""
    rows = []
    for y in range(16):
        line = lines[y] if y < len(lines) else ""
        row = [0] * 16
        for x, ch in enumerate(line[:8]):
            if ch == "#":
                row[x] = 1
        rows.append(row)
    return rows


def build_ext(data):
    """
    返回 (entries, errors)
    entries: [(索引, Unicode, 32 字节点阵, 格子宽度, 备注)]
    """
    entries = []
    errors = []
    idx = 1

    for c in ASCII_PUNCT:
        src = chr(0xFF00 + (c - 0x20))       # ASCII <-> 全角形的固定对应关系
        code = gb_code(src)
        if code is None:
            errors.append("ASCII 0x%02X 找不到全角源字 %s" % (c, src))
            continue
        g = glyph_of(data, code)
        if g is None or not any(g):
            errors.append("ASCII 0x%02X 的源字 %s 点阵为空" % (c, src))
            continue

        if c in MANUAL_HALF:
            squashed = rows_to_glyph(manual_rows(MANUAL_HALF[c]))
            note = "ASCII '%s' <- 手工字形" % chr(c)
        else:
            squashed = rows_to_glyph(squash_half(to_rows(g)))
            note = "ASCII '%s' <- %s（压缩）" % (chr(c), src)

        entries.append((idx, c, squashed, 8, note))
        idx += 1

    for dst, src, width in FULLWIDTH_EXTRA:
        code = gb_code(src)
        if code is None:
            errors.append("缺字符 %s 的源字 %s 不在 GB2312 里" % (dst, src))
            continue
        g = glyph_of(data, code)
        if g is None or not any(g):
            errors.append("缺字符 %s 的源字 %s 点阵为空" % (dst, src))
            continue
        entries.append((idx, ord(dst), g, width, "%s <- %s" % (dst, src)))
        idx += 1

    return entries, errors


def build_alias(entries):
    """只要改映射的别名：目标 Unicode -> 已有的扩展索引 或 GB2312 码"""
    by_char = {}
    for idx, uni, _g, _w, _note in entries:
        by_char[uni] = EXT_CODE_BASE | idx

    alias = []
    for dst, src in ALIAS_ONLY:
        if len(src) == 1 and ord(src) in by_char:
            alias.append((ord(dst), by_char[ord(src)]))
            continue
        code = gb_code(src)
        if code is not None:
            alias.append((ord(dst), code))
        else:
            print("[fontx] WARN: 别名 %r -> %r 无法解析，跳过" % (dst, src))
    return alias


# ---------------------------------------------------------------------------
# 输出：fontx 镜像
# ---------------------------------------------------------------------------

def write_fontx(path, entries):
    count = len(entries)
    buf = bytearray(EXT_HEADER_BYTES + count * 32)
    buf[0:4] = EXT_MAGIC
    buf[4] = EXT_VERSION
    buf[5] = 16                       # 格子高度（信息位）
    buf[6:8] = count.to_bytes(2, "little")
    for idx, _uni, g, _w, _note in entries:
        off = EXT_HEADER_BYTES + (idx - 1) * 32
        buf[off:off + 32] = g

    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    with open(path, "wb") as f:
        f.write(bytes(buf))
    print("[fontx] %s: %d 个扩展字形，%d 字节" % (path, count, len(buf)))


# ---------------------------------------------------------------------------
# 输出：C 表
# ---------------------------------------------------------------------------

def write_if_changed(path, text):
    old = None
    if os.path.exists(path):
        with open(path, "r", encoding="utf-8", newline="") as f:
            old = f.read()
    if old == text:
        print("[fontx] %s 未变化，跳过" % os.path.basename(path))
        return
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    print("[fontx] 已生成 %s (%.1f KB)" % (os.path.basename(path), len(text.encode("utf-8")) / 1024.0))


def emit_ext_table(entries):
    lines = []
    lines.append("/*")
    lines.append(" * @file    hzk16_ext_table.c")
    lines.append(" * @brief   扩展字形的“格子宽度”表（本文件由脚本自动生成，请勿手工修改）")
    lines.append(" *")
    lines.append(" * 生成脚本: tools/gen_font_ext.py")
    lines.append(" * 索引规则: 扩展字形用虚拟码 0xFF00|索引 寻址，索引从 1 开始；")
    lines.append(" *           0 号占位不用，这样 0 仍然可以表示“字库里没有这个字”。")
    lines.append(" *")
    lines.append(" * 目前 %d 个扩展字形：" % len(entries))
    lines.append(" *   - 索引 1..%d：ASCII 标点，半角（8x16）" % len(ASCII_PUNCT))
    lines.append(" *   - 索引 %d..%d：GB2312 缺字符号，全角（16x16）"
                 % (len(ASCII_PUNCT) + 1, len(entries)))
    lines.append(" */")
    lines.append("")
    lines.append('#include "hzk16_private.h"')
    lines.append("")
    lines.append("/* 下标 = 扩展索引；0 号占位 */")
    lines.append("static const uint8_t s_ext_width[] = {")
    lines.append("    0,      /* 0: 占位 */")
    for idx, uni, _g, w, note in entries:
        lines.append("    %2d,     /* %3d: U+%04X  %s */" % (w, idx, uni, note))
    lines.append("};")
    lines.append("")
    lines.append("#define HZK16_EXT_COUNT  ((uint32_t)(sizeof(s_ext_width) / sizeof(s_ext_width[0]) - 1))")
    lines.append("")
    lines.append("uint32_t hzk16_ext_count(void)")
    lines.append("{")
    lines.append("    return HZK16_EXT_COUNT;")
    lines.append("}")
    lines.append("")
    lines.append("uint8_t hzk16_ext_width(uint16_t code)")
    lines.append("{")
    lines.append("    if (code < HZK16_EXT_CODE_BASE) {")
    lines.append("        return 0;")
    lines.append("    }")
    lines.append("    uint32_t idx = (uint32_t)(code & 0xFFU);")
    lines.append("    if (idx == 0U || idx > HZK16_EXT_COUNT) {")
    lines.append("        return 0;")
    lines.append("    }")
    lines.append("    return s_ext_width[idx];")
    lines.append("}")
    lines.append("")
    write_if_changed(os.path.join(OUT_DIR, "hzk16_ext_table.c"), "\n".join(lines))


def build_uni_table(data, entries, alias):
    """GB2312 全量 + 扩展码 + 别名，按 Unicode 升序"""
    table = {}
    for qu in range(1, 95):
        for wei in range(1, 95):
            b1, b2 = 0xA0 + qu, 0xA0 + wei
            if b1 > 0xF7:
                continue
            off = ((qu - 1) * 94 + (wei - 1)) * 32
            if off + 32 > HZK16_VALID_BYTES:
                continue
            try:
                ch = bytes([b1, b2]).decode("gb2312")
            except UnicodeDecodeError:
                continue
            if len(ch) != 1:
                continue
            table[ord(ch)] = (b1 << 8) | b2

    for idx, uni, _g, _w, _note in entries:
        table[uni] = EXT_CODE_BASE | idx
    for uni, code in alias:
        table.setdefault(uni, code)

    return sorted(table.items())


def emit_uni_table(pairs, ext_count):
    lines = []
    lines.append("/*")
    lines.append(" * @file    hzk16_unicode_table.c")
    lines.append(" * @brief   Unicode -> 字库码位 映射表（本文件由脚本自动生成，请勿手工修改）")
    lines.append(" *")
    lines.append(" * 生成脚本: tools/gen_font_ext.py")
    lines.append(" * 码位数量: %d（GB2312 汉字/符号 + ASCII 标点 + GB2312 缺字符号）" % len(pairs))
    lines.append(" *")
    lines.append(" * 码位字段约定：")
    lines.append(" *   - 0xA1xx..0xF7xx：GB2312 双字节，偏移 = ((区-1)*94 + (位-1)) * 32")
    lines.append(" *   - 0xFF00|idx     ：扩展字形（%d 个），偏移见 fontx 分区 / hzk16_ext_table.c" % ext_count)
    lines.append(" */")
    lines.append("")
    lines.append('#include "hzk16_unicode_table.h"')
    lines.append("")
    lines.append("/* 表项 = { Unicode 码点, 字库码位 }，升序排列，供二分查找 */")
    lines.append("static const hzk16_uni_map_t s_uni_to_gb[] = {")
    for cp, code in pairs:
        ch = chr(cp) if cp >= 0x20 else "?"
        lines.append("    { 0x%04X, 0x%04X }, /* %s */" % (cp, code, ch))
    lines.append("};")
    lines.append("")
    lines.append("const hzk16_uni_map_t *hzk16_uni_table_get(void)")
    lines.append("{")
    lines.append("    return s_uni_to_gb;")
    lines.append("}")
    lines.append("")
    lines.append("uint32_t hzk16_uni_table_count(void)")
    lines.append("{")
    lines.append("    return (uint32_t)(sizeof(s_uni_to_gb) / sizeof(s_uni_to_gb[0]));")
    lines.append("}")
    lines.append("")
    write_if_changed(os.path.join(OUT_DIR, "hzk16_unicode_table.c"), "\n".join(lines))


# ---------------------------------------------------------------------------

def main():
    if len(sys.argv) != 3:
        print("usage: gen_font_ext.py <hzk16.bin> <out_fontx.bin>")
        return 2

    src, out = sys.argv[1], sys.argv[2]
    if not os.path.exists(src):
        print("[fontx] ERROR: 找不到 %s" % src)
        return 1

    data = load_hzk(src)
    entries, errors = build_ext(data)
    for e in errors:
        print("[fontx] WARN: %s" % e)

    write_fontx(out, entries)
    emit_ext_table(entries)

    alias = build_alias(entries)
    pairs = build_uni_table(data, entries, alias)
    emit_uni_table(pairs, len(entries))

    half = sum(1 for e in entries if e[3] == 8)
    print("[fontx] 扩展字形 %d 个（半角 %d / 全角 %d），映射表 %d 条，别名 %d 条"
          % (len(entries), half, len(entries) - half, len(pairs), len(alias)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
