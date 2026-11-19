#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build_chars.py —— 生成最终字表 chars.txt

思路（两步合成，互相补短板）
----------------------------
1. **工程内中文语料**（.md/.c/.h）算真实字频：
   它天然包含"的/是/在/不/我/你/这/那/了/有/和/就/都/也/很/到/说/要/去/会…"
   这些最高频字，而且是设备自己会说的话（界面提示、日志、文档），
   权重最靠谱。缺点是偏技术（栈、缓存、队列一堆），缺生活词。
2. **手写先验表 prior.txt**（约 800 字）补生活/聊天词：
   吃、喝、睡、天气、朋友、爸爸、妈妈、漂亮、好吃……这些在工程文档里几乎没有，
   但语音播报最常见。给它们一个固定的加分，保证进榜。

最后按 score 从高到低取前 N 个（N 由 Flash 预算决定），
再追加 0-9 与 A-Z（给"2026""WiFi"这类文本用），输出 chars.txt。

    python build_chars.py                 # 默认 1000 字
    python build_chars.py --count 2500    # 想多覆盖一些就把 N 调大（注意 Flash 预算）

候选范围（--universe）
---------------------
  gb2312（默认）只收 **GB2312 一级字表 3755 个常用字**。
        为什么要有这一步：工程语料里其实有 6779 个不同的汉字（含"熵/栈/爻"这类
        技术字与生僻字），如果直接按语料频次排到 2500 名，尾部会混进一堆日常对话
        根本不会出现的字；而 GB2312 一级字表本身就是"现代汉语常用字"。语料里没出现
        过的常用字给 1 分保底，按码位（≈拼音序）排在后面，顺序稳定可复现。
  cjk   不加限制，语料 + 先验表里出现过的所有汉字（旧行为）。
"""

import argparse
import os
import sys
from collections import Counter

CJK_LO, CJK_HI = 0x4E00, 0x9FFF
PRIOR_BONUS = 60          # 先验表里的字额外加多少"语料频次"
DIGITS_LETTERS = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"


def gb2312_level1():
    """GB2312 一级汉字（3755 个）：区位 16~55 区，即首字节 0xB0~0xD7"""
    out = []
    for hi in range(0xB0, 0xD8):
        for lo in range(0xA1, 0xFF):
            try:
                ch = bytes((hi, lo)).decode("gb2312")
            except UnicodeDecodeError:
                continue
            if CJK_LO <= ord(ch) <= CJK_HI:
                out.append(ch)
    return out


def load_chars(path):
    out = []
    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.split("#")[0]
            for ch in line:
                if not ch.isspace():
                    out.append(ch)
    return out


def scan(root, exts=(".md", ".c", ".h")):
    cnt = Counter()
    for base, dirs, names in os.walk(root):
        dirs[:] = [d for d in dirs if d not in ("build", ".git", "managed_components", ".workbuddy")]
        for n in names:
            if not n.endswith(exts):
                continue
            try:
                with open(os.path.join(base, n), "r", encoding="utf-8", errors="ignore") as f:
                    text = f.read()
            except OSError:
                continue
            for ch in text:
                if CJK_LO <= ord(ch) <= CJK_HI:
                    cnt[ch] += 1
    return cnt


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.abspath(os.path.join(here, "..", ".."))

    ap = argparse.ArgumentParser()
    ap.add_argument("--prior", default=os.path.join(here, "prior.txt"))
    ap.add_argument("--out", default=os.path.join(here, "chars.txt"))
    ap.add_argument("--count", type=int, default=1000, help="汉字个数（不含数字/字母）")
    ap.add_argument("--universe", choices=("gb2312", "cjk"), default="gb2312",
                    help="候选范围：gb2312=一级字表 3755 常用字（默认），cjk=语料里出现过的全部")
    args = ap.parse_args()

    corpus = scan(root)
    prior = load_chars(args.prior)

    score = Counter()
    for ch, n in corpus.items():
        score[ch] += n
    for ch in prior:
        if CJK_LO <= ord(ch) <= CJK_HI:
            score[ch] += PRIOR_BONUS

    if args.universe == "gb2312":
        universe = gb2312_level1()
        for ch in universe:
            if score[ch] == 0:
                score[ch] = 1              # 保底 1 分：语料没出现也要能进榜
        ranked = sorted(universe, key=lambda c: (-score[c], ord(c)))
    else:
        universe = []
        ranked = [c for c, _ in score.most_common() if CJK_LO <= ord(c) <= CJK_HI]

    picked = ranked[: args.count]

    prior_only = sum(1 for c in picked if corpus.get(c, 0) == 0)
    total = sum(corpus.values())
    covered = sum(corpus.get(c, 0) for c in picked)
    print("候选范围 %s：%d 个字" % (args.universe, len(ranked)))
    print("语料汉字 %d 个 / %d 次" % (len(corpus), total))
    print("先验表 %d 个字（其中 %d 个字不在工程语料里）" % (len(prior), prior_only))
    print("选中 %d 个字，语料加权覆盖 %.2f%%" % (len(picked), 100.0 * covered / max(1, total)))

    with open(args.out, "w", encoding="utf-8") as f:
        f.write("# 自动生成：tools/voice/build_chars.py（按字频排序，越前越常用）\n")
        f.write("# 改字表请改 prior.txt 后重新运行，本文件会被覆盖\n\n")
        for i in range(0, len(picked), 30):
            f.write("".join(picked[i:i + 30]) + "\n")
        f.write("\n# 数字与字母（给 2026 / WiFi 这类文本用）\n")
        for i in range(0, len(DIGITS_LETTERS), 30):
            f.write(" ".join(DIGITS_LETTERS[i:i + 30]) + "\n")

    print("已写出：%s（共 %d 个汉字 + %d 个数字/字母）"
          % (args.out, len(picked), len(DIGITS_LETTERS)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
