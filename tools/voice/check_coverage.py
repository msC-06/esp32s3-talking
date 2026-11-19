#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
check_coverage.py —— 复核字表覆盖率

做法：把工程里的中文语料（.md / .c / .h）当成一个小型文本库，
统计"按字频加权"的覆盖率，并列出最该补进去的高频缺字。

    python check_coverage.py            # 看覆盖率 + 缺字
    python check_coverage.py --top 60   # 看前 60 个缺字
"""

import argparse
import os
import sys
from collections import Counter

CJK_LO, CJK_HI = 0x4E00, 0x9FFF


def load_set(path):
    s = set()
    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.split("#")[0]
            for ch in line:
                if not ch.isspace():
                    s.add(ch)
    return s


def scan(root, exts=(".md", ".c", ".h")):
    cnt = Counter()
    files = 0
    for base, dirs, names in os.walk(root):
        dirs[:] = [d for d in dirs if d not in ("build", ".git", "managed_components", ".workbuddy")]
        for n in names:
            if not n.endswith(exts):
                continue
            p = os.path.join(base, n)
            try:
                with open(p, "r", encoding="utf-8", errors="ignore") as f:
                    text = f.read()
            except OSError:
                continue
            files += 1
            for ch in text:
                cnt[ch] += 1
    return cnt, files


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.abspath(os.path.join(here, "..", ".."))
    ap = argparse.ArgumentParser()
    ap.add_argument("--chars", default=os.path.join(here, "chars.txt"))
    ap.add_argument("--top", type=int, default=40)
    args = ap.parse_args()

    have = load_set(args.chars)
    han = {c: n for c, n in scan(root)[0].items() if CJK_LO <= ord(c) <= CJK_HI}

    total = sum(han.values())
    covered = sum(n for c, n in han.items() if c in have)
    print("语料：工程内中文（.md/.c/.h），汉字出现 %d 次，不同汉字 %d 个" % (total, len(han)))
    print("字表：%d 项（含数字/字母）" % len(have))
    print("按字频加权覆盖率：%.2f%%" % (100.0 * covered / max(1, total)))

    missing = [(c, n) for c, n in han.items() if c not in have]
    missing.sort(key=lambda x: -x[1])
    print("\n出现最多的 %d 个缺字：" % args.top)
    line = ""
    for c, n in missing[: args.top]:
        line += "%s(%d) " % (c, n)
        if len(line) > 90:
            print("  " + line)
            line = ""
    if line:
        print("  " + line)
    return 0


if __name__ == "__main__":
    sys.exit(main())
