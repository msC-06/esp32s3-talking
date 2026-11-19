/**
 * @file    hzk16_private.h
 * @brief   font_hzk16 模块内部接口（只在模块内的 .c 文件之间使用，不对外暴露）
 *
 * @note    应用层只需要包含 hzk16.h；本文件里的函数属于实现细节，随时可能调整。
 */

#ifndef __HZK16_PRIVATE_H
#define __HZK16_PRIVATE_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 扩展字形用“虚拟码”寻址：0xFF00 | 索引（索引从 1 开始，0 留给“没有这个字”）。
 *
 * 为什么需要扩展字形：GB2312 只寻址区 1~87，ASCII 标点（- ~ # * 等）在 GB2312 里
 * 只有全角形式，映射表里查不到，只能靠 lv_font_montserrat_14 回退，14px 的细标点
 * 落在 16px 中文行里几乎看不见；—、·、• 这类符号 GB2312 干脆没有。
 * 扩展字形由 tools/gen_font_ext.py 生成，放在 fontx 分区，
 * 索引 -> 格子宽度 的对应关系在 hzk16_ext_table.c（同样是脚本生成）。
 *
 * 真实 GB2312 码位最大到 0xF7FE，所以 0xFF00 以上不会和它们冲突。
 */
#define HZK16_EXT_CODE_BASE   0xFF00u

/** 扩展字形个数（fontx 分区没烧时为 0） */
uint32_t hzk16_ext_count(void);

/**
 * @brief  扩展字形的格子宽度
 * @param  code 虚拟码（>= HZK16_EXT_CODE_BASE）
 * @return 8（半角）/ 16（全角）；0 表示该码不是合法扩展码
 */
uint8_t hzk16_ext_width(uint16_t code);

/** 扩展字形区是否可用（fontx 分区存在且头部校验通过） */
bool hzk16_ext_ready(void);

/**
 * @brief  把 Unicode 码点转换成 GB2312 双字节编码（查表 + 二分查找）
 *
 * @param  unicode Unicode 码点
 * @return 字库码位（GB2312 双字节，或 0xFF00|扩展索引）；0 表示字库里没有
 */
uint16_t hzk16_unicode_to_gb(uint32_t unicode);

/**
 * @brief  按 GB2312 编码读取点阵数据（不做 Unicode 转换，LVGL 取字模时直接用它）
 *
 * @param  gb2312     GB2312 双字节编码，高字节在前，例如 0xD6D0 = '中'
 * @param  bitmap_out 输出缓冲区，长度必须为 HZK16_GLYPH_BYTES(32)
 * @return ESP_OK / ESP_ERR_INVALID_ARG / ESP_ERR_NOT_FOUND / esp_partition_read 错误码
 */
esp_err_t hzk16_read_glyph_by_gb(uint16_t gb2312, uint8_t *bitmap_out);

#ifdef __cplusplus
}
#endif

#endif /* __HZK16_PRIVATE_H */
