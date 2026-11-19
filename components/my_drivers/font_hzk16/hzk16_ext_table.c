/*
 * @file    hzk16_ext_table.c
 * @brief   扩展字形的“格子宽度”表（本文件由脚本自动生成，请勿手工修改）
 *
 * 生成脚本: tools/gen_font_ext.py
 * 索引规则: 扩展字形用虚拟码 0xFF00|索引 寻址，索引从 1 开始；
 *           0 号占位不用，这样 0 仍然可以表示“字库里没有这个字”。
 *
 * 目前 35 个扩展字形：
 *   - 索引 1..32：ASCII 标点，半角（8x16）
 *   - 索引 33..35：GB2312 缺字符号，全角（16x16）
 */

#include "hzk16_private.h"

/* 下标 = 扩展索引；0 号占位 */
static const uint8_t s_ext_width[] = {
    0,      /* 0: 占位 */
     8,     /*   1: U+0021  ASCII '!' <- ！（压缩） */
     8,     /*   2: U+0022  ASCII '"' <- ＂（压缩） */
     8,     /*   3: U+0023  ASCII '#' <- ＃（压缩） */
     8,     /*   4: U+0024  ASCII '$' <- 手工字形 */
     8,     /*   5: U+0025  ASCII '%' <- ％（压缩） */
     8,     /*   6: U+0026  ASCII '&' <- ＆（压缩） */
     8,     /*   7: U+0027  ASCII ''' <- ＇（压缩） */
     8,     /*   8: U+0028  ASCII '(' <- （（压缩） */
     8,     /*   9: U+0029  ASCII ')' <- ）（压缩） */
     8,     /*  10: U+002A  ASCII '*' <- ＊（压缩） */
     8,     /*  11: U+002B  ASCII '+' <- ＋（压缩） */
     8,     /*  12: U+002C  ASCII ',' <- ，（压缩） */
     8,     /*  13: U+002D  ASCII '-' <- 手工字形 */
     8,     /*  14: U+002E  ASCII '.' <- ．（压缩） */
     8,     /*  15: U+002F  ASCII '/' <- ／（压缩） */
     8,     /*  16: U+003A  ASCII ':' <- ：（压缩） */
     8,     /*  17: U+003B  ASCII ';' <- ；（压缩） */
     8,     /*  18: U+003C  ASCII '<' <- ＜（压缩） */
     8,     /*  19: U+003D  ASCII '=' <- ＝（压缩） */
     8,     /*  20: U+003E  ASCII '>' <- ＞（压缩） */
     8,     /*  21: U+003F  ASCII '?' <- ？（压缩） */
     8,     /*  22: U+0040  ASCII '@' <- ＠（压缩） */
     8,     /*  23: U+005B  ASCII '[' <- ［（压缩） */
     8,     /*  24: U+005C  ASCII '\' <- ＼（压缩） */
     8,     /*  25: U+005D  ASCII ']' <- ］（压缩） */
     8,     /*  26: U+005E  ASCII '^' <- ＾（压缩） */
     8,     /*  27: U+005F  ASCII '_' <- ＿（压缩） */
     8,     /*  28: U+0060  ASCII '`' <- ｀（压缩） */
     8,     /*  29: U+007B  ASCII '{' <- ｛（压缩） */
     8,     /*  30: U+007C  ASCII '|' <- ｜（压缩） */
     8,     /*  31: U+007D  ASCII '}' <- ｝（压缩） */
     8,     /*  32: U+007E  ASCII '~' <- 手工字形 */
    16,     /*  33: U+2014  — <- ― */
    16,     /*  34: U+00B7  · <- ・ */
    16,     /*  35: U+2022  • <- ・ */
};

#define HZK16_EXT_COUNT  ((uint32_t)(sizeof(s_ext_width) / sizeof(s_ext_width[0]) - 1))

uint32_t hzk16_ext_count(void)
{
    return HZK16_EXT_COUNT;
}

uint8_t hzk16_ext_width(uint16_t code)
{
    if (code < HZK16_EXT_CODE_BASE) {
        return 0;
    }
    uint32_t idx = (uint32_t)(code & 0xFFU);
    if (idx == 0U || idx > HZK16_EXT_COUNT) {
        return 0;
    }
    return s_ext_width[idx];
}
