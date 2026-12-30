#include "ui_font.h"

#include <LovyanGFX.hpp>

#include "fonts/font12.h"
#include "fonts/font16.h"
#include "fonts/font20.h"
#include "fonts/font28.h"

/* ------------------------------------------------------------------
 * UTF-8 解码: 返回码点, 并把后续字节指针前移
 * ---------------------------------------------------------------- */
static uint32_t utf8_next(const char*& p) {
  const uint8_t* u = reinterpret_cast<const uint8_t*>(p);
  uint32_t cp = 0;
  int extra = 0;

  if (u[0] < 0x80) { cp = u[0]; extra = 0; }
  else if ((u[0] & 0xE0) == 0xC0) { cp = u[0] & 0x1F; extra = 1; }
  else if ((u[0] & 0xF0) == 0xE0) { cp = u[0] & 0x0F; extra = 2; }
  else if ((u[0] & 0xF8) == 0xF0) { cp = u[0] & 0x07; extra = 3; }
  else { p++; return 0xFFFD; }

  for (int i = 1; i <= extra; ++i) {
    if ((u[i] & 0xC0) != 0x80) { p++; return 0xFFFD; }
    cp = (cp << 6) | (u[i] & 0x3F);
  }
  p += extra + 1;
  return cp;
}

/* ------------------------------------------------------------------
 * 字形查找 (字表按码点升序, 二分查找)
 * ---------------------------------------------------------------- */
static const ui_glyph_t* find_glyph(uint16_t cp, uint8_t size) {
  const ui_glyph_t* tbl = nullptr;
  uint16_t cnt = 0;

  switch (size) {
    case 12: tbl = ui_font12_glyphs; cnt = ui_font12_glyph_count; break;
    case 16: tbl = ui_font16_glyphs; cnt = ui_font16_glyph_count; break;
    case 20: tbl = ui_font20_glyphs; cnt = ui_font20_glyph_count; break;
    case 28: tbl = ui_font28_glyphs; cnt = ui_font28_glyph_count; break;
    default: return nullptr;
  }

  int lo = 0, hi = (int)cnt - 1;
  while (lo <= hi) {
    int mid = (lo + hi) / 2;
    if (tbl[mid].cp == cp) return &tbl[mid];
    if (tbl[mid].cp < cp) lo = mid + 1; else hi = mid - 1;
  }
  return nullptr;
}

static const uint8_t* bits_for(uint8_t size) {
  switch (size) {
    case 12: return ui_font12_bits;
    case 16: return ui_font16_bits;
    case 20: return ui_font20_bits;
    case 28: return ui_font28_bits;
    default: return nullptr;
  }
}

/* ------------------------------------------------------------------
 * RGB565 颜色按 alpha (0..255) 在 fg / bg 之间混合
 * ---------------------------------------------------------------- */
static inline uint16_t blend565(uint16_t fg, uint16_t bg, uint8_t a) {
  if (a == 0) return bg;
  if (a == 255) return fg;
  uint32_t ia = 255 - a;
  uint32_t fr = (fg >> 11) & 0x1F, fg6 = (fg >> 5) & 0x3F, fb = fg & 0x1F;
  uint32_t br = (bg >> 11) & 0x1F, bg6 = (bg >> 5) & 0x3F, bb = bg & 0x1F;
  uint32_t r = (fr * a + br * ia + 127) / 255;
  uint32_t g = (fg6 * a + bg6 * ia + 127) / 255;
  uint32_t b = (fb * a + bb * ia + 127) / 255;
  return (uint16_t)((r << 11) | (g << 5) | b);
}

/* 单字形贴图缓冲 (最大 28x28, 仅 UI 线程使用) */
static uint16_t g_glyphBuf[48 * 48];

namespace uifont {

int height(uint8_t size) {
  switch (size) {
    case 12: return 12;
    case 16: return 16;
    case 20: return 20;
    case 28: return 28;
    default: return size;
  }
}

int width(const char* utf8, uint8_t size) {
  if (!utf8) return 0;
  int w = 0;
  const char* p = utf8;
  while (*p) {
    uint32_t cp = utf8_next(p);
    const ui_glyph_t* g = find_glyph((uint16_t)cp, size);
    w += g ? g->adv : (size / 2);
  }
  return w;
}

void draw(LovyanGFX& gfx, int x, int y, const char* utf8, uint16_t fg, uint16_t bg, uint8_t size) {
  if (!utf8) return;
  const uint8_t* bits = bits_for(size);
  if (!bits) return;

  const char* p = utf8;
  int cx = x;
  while (*p) {
    uint32_t cp = utf8_next(p);
    const ui_glyph_t* g = find_glyph((uint16_t)cp, size);
    if (!g) { cx += size / 2; continue; }

    if (g->w && g->h && g->w <= 48 && g->h <= 48) {
      const uint8_t* src = bits + g->off;
      int px = cx + g->xoff, py = y + g->yoff;

      /*
       * 抗锯齿关键 1: 先读取字形区域下方的真实像素, 再按 alpha 把前景色混合上去。
       * (V0.4 用调用方传入的 bg 直接合成, 一旦 bg 与实际底色不一致, 字形四周
       *  就会出现一块异色底纹; 读取真实像素后与任何底色都能无缝融合。)
       *
       * 抗锯齿关键 2 (V0.5.2): LovyanGFX 的 readRect(uint16_t*) 读出的缓冲与
       * pushImage(uint16_t*) 接受的缓冲都是 swap565 线序 (高/低字节互换),
       * 而 fg 是原生 RGB565。之前直接在 swap565 底色上混原生 fg 再按线序写回,
       * 导致绿色(0x07E0)被当成 0xE007 显示成洋红、边缘出现彩色噪点。
       * 这里先换回原生值混合, 再换回线序写回。
       *
       * 抗锯齿关键 3 (V0.6.2): 字库由 4bpp 升为 8bpp, alpha 0..255 原样保留,
       * 不再做任何截断与 gamma 硬化。4bpp + 硬化曲线在 2.8 寸小屏上会让文字
       * 边缘出现成片的灰色像素点、12px 汉字粘连, 256 级 alpha 才能给出平滑过渡。
       */
#if defined(BOARD_HAS_PSRAM)
      gfx.readRect(px, py, g->w, g->h, g_glyphBuf);   // 读取真实底色 (void 返回)
      (void)bg;
      for (int ry = 0; ry < g->h; ++ry) {
        const uint8_t* row = src + ry * g->w;
        uint16_t* dst = g_glyphBuf + ry * g->w;
        for (int rx = 0; rx < g->w; ++rx) {
          uint8_t a = row[rx];
          if (a == 0) continue;                    // 透明像素保持原样 (仍为线序)
          uint16_t raw = dst[rx];
          uint16_t bgNative = (uint16_t)((raw >> 8) | (raw << 8));
          uint16_t outNative = blend565(fg, bgNative, a);
          dst[rx] = (uint16_t)((outNative >> 8) | (outNative << 8));
        }
      }
#else
      /* 无 PSRAM (ESP32-WROOM-32): 直接用调用方传入的底色合成, 不做 LCD readRect。
       * 每次从 ILI9341 回读像素区域会额外产生一次 SPI 往返, 整屏上百个字形会明显
       * 拖慢刷新并可影响触摸响应; 界面所有文字都绘制在不透明底色 (cur_bg/显式 bg) 上。 */
      for (int ry = 0; ry < g->h; ++ry) {
        const uint8_t* row = src + ry * g->w;
        uint16_t* dst = g_glyphBuf + ry * g->w;
        for (int rx = 0; rx < g->w; ++rx) {
          uint8_t a = row[rx];
          uint16_t outNative = blend565(fg, bg, a);
          dst[rx] = (uint16_t)((outNative >> 8) | (outNative << 8));
        }
      }
#endif
      gfx.pushImage(px, py, g->w, g->h, g_glyphBuf);
    }
    cx += g->adv;
  }
}

} // namespace uifont
