#pragma once

#include <Arduino.h>
#include "LovyanGFX.hpp"

/*
 * 中文点阵字体渲染 (V0.6.2: 8bpp 抗锯齿)
 * --------------------------------------------------------------
 * 字库由 tools/gen_font.py 依据源码中实际用到的汉字自动生成,
 * 8bpp 灰度 (alpha 0..255, 覆盖率原样保留), 绘制时按 alpha 与
 * 背景色混合后整块贴图, 字体边缘平滑无锯齿。
 *
 * (V0.4~V0.6.1 用 4bpp + 对比度硬化曲线, 在 2.8 寸小屏上边缘会出现
 *  成片的灰色像素点、12px 汉字粘连, 已改为 8bpp 线性 alpha + 常规体。)
 */
namespace uifont {

// 与 include/project_config.h 中的 UI_FONT_* 对应
constexpr uint8_t FONT_SMALL = 12;
constexpr uint8_t FONT_BODY  = 16;
constexpr uint8_t FONT_TITLE = 20;
constexpr uint8_t FONT_CLOCK = 28;   // 仅 ASCII (数字时钟)

/* 绘制一行 UTF-8 文本; bg 为文字区域的底色 (调用方已知, 用于抗锯齿混合) */
void draw(LovyanGFX& gfx, int x, int y, const char* utf8, uint16_t fg, uint16_t bg, uint8_t size);

/* 文本像素宽度 */
int width(const char* utf8, uint8_t size);

/* 文本像素高度 */
int height(uint8_t size);

} // namespace uifont
