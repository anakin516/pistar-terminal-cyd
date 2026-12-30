/* 自动生成, 请勿手工修改 —— 由 tools/gen_font.py 生成 */
#pragma once
#include <stdint.h>

typedef struct {
    uint16_t cp;      /* Unicode 码点 */
    uint32_t off;     /* 点阵在位图区中的偏移 (位图区超过 64KB) */
    uint16_t len;     /* 点阵字节长度 */
    uint8_t  w;       /* 点阵宽 */
    uint8_t  h;       /* 点阵高 */
    int8_t   xoff;    /* 相对绘制原点的 X 偏移 */
    int8_t   yoff;    /* 相对行顶的 Y 偏移 */
    uint8_t  adv;     /* 前进宽度 */
} ui_glyph_t;
