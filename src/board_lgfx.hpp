#pragma once

/*
 * LovyanGFX v1 板级配置
 *   - ESP32-S3 + ILI9341V/ST7796S + FT6336 (原板型, 保留)
 *   - ESP32-WROOM-32 + ILI9341/ST7789 + XPT2046 (ESP32-2432S028 / CYD 2.8")
 * 引脚来源: include/board_pins.h
 *
 * 依赖 LovyanGFX v1 API:
 *   - lgfx::Bus_SPI            : spi_host / pin_sclk / pin_mosi / pin_miso / pin_dc
 *   - lgfx::Panel_ILI9341      : 240x320 SPI (2.8")
 *   - lgfx::Panel_ST7796       : 320x480 (4.0")
 *   - lgfx::Panel_ST7789       : 240x320 (部分 2.8" 变体)
 *   - lgfx::Touch_FT5x06       : 电容触摸 I2C
 *   - lgfx::Touch_XPT2046      : 电阻触摸, 软件 SPI (spi_host = -1)
 *   - lgfx::Light_PWM          : 背光调光
 */

#include <Arduino.h>
#include <LovyanGFX.hpp>
#include "board_pins.h"

/* 面板类型按板型 profile 选择 */
#if defined(BOARD_PANEL_ILI9341)
using PanelType = lgfx::Panel_ILI9341;
#elif defined(BOARD_PANEL_ST7796)
using PanelType = lgfx::Panel_ST7796;
#elif defined(BOARD_PANEL_ST7789)
using PanelType = lgfx::Panel_ST7789;
#else
#error "board_pins.h 未定义面板驱动宏 (BOARD_PANEL_ILI9341 / ST7796 / ST7789)"
#endif

/* 触摸类型 */
#if defined(BOARD_TOUCH_XPT2046)
using TouchType = lgfx::Touch_XPT2046;
#elif defined(BOARD_TOUCH_FT5x06)
using TouchType = lgfx::Touch_FT5x06;
#else
#error "board_pins.h 未定义触摸驱动宏 (BOARD_TOUCH_XPT2046 / BOARD_TOUCH_FT5x06)"
#endif

/* 板型未定义时的默认面板几何/旋转 (原 240x320 竖屏原生面板) */
#ifndef LCD_PANEL_W
#define LCD_PANEL_W             PANEL_NATIVE_W
#define LCD_PANEL_H             PANEL_NATIVE_H
#define LCD_MEMORY_W            PANEL_NATIVE_W
#define LCD_MEMORY_H            PANEL_NATIVE_H
#define LCD_OFFSET_X            0
#define LCD_OFFSET_Y            0
#define LCD_ROTATION_BASE       1
#define LCD_ROTATION_FLIP       3
#endif

class LGFX : public lgfx::LGFX_Device {
  lgfx::Bus_SPI     _bus_spi;
  PanelType         _panel;
  TouchType         _touch;

  static lgfx::ILight* make_backlight() {
    auto bl = new lgfx::Light_PWM();
    auto cfg = bl->config();
    cfg.pin_bl      = PIN_TFT_BL;
    cfg.freq       = 12000;
    cfg.pwm_channel = 7;
    cfg.offset     = 0;
    cfg.invert     = !LCD_BACKLIGHT_ON;   // invert=false 表示高电平点亮
    bl->config(cfg);
    return bl;
  }

public:
  LGFX() {
    // ---------------- SPI 总线 ----------------
    {
      auto cfg = _bus_spi.config();
      cfg.spi_host   = LCD_SPI_HOST;
      cfg.pin_sclk   = PIN_TFT_SCLK;
      cfg.pin_mosi   = PIN_TFT_MOSI;
      cfg.pin_miso   = PIN_TFT_MISO;
      cfg.pin_dc     = PIN_TFT_DC;
      cfg.spi_mode   = 0;
      cfg.spi_3wire  = false;    // 四线 SPI (使用 MISO)
      cfg.freq_write = LCD_SPI_FREQ;
      cfg.freq_read  = 16000000;
      cfg.use_lock   = true;
      _bus_spi.config(cfg);
    }

    // ---------------- 面板 ----------------
    {
      auto cfg = _panel.config();
      cfg.pin_cs           = PIN_TFT_CS;
      cfg.pin_rst          = PIN_TFT_RST;
      cfg.memory_width     = LCD_MEMORY_W;
      cfg.memory_height    = LCD_MEMORY_H;
      cfg.panel_width      = LCD_PANEL_W;
      cfg.panel_height     = LCD_PANEL_H;
      cfg.offset_x         = LCD_OFFSET_X;
      cfg.offset_y         = LCD_OFFSET_Y;
      cfg.offset_rotation  = LCD_OFFSET_ROTATION;
      cfg.dummy_read_pixel = 8;
      cfg.readable         = true;
      cfg.invert           = LCD_PANEL_INVERT;
      cfg.rgb_order        = LCD_PANEL_RGB_ORDER;
      cfg.dlen_16bit       = false;
      cfg.bus_shared       = false;
      _panel.config(cfg);
      _panel.setRotation(LCD_ROTATION_BASE);
      _panel.light(make_backlight());
    }

    // ---------------- 触摸 ----------------
    {
      auto cfg = _touch.config();
#if defined(BOARD_TOUCH_XPT2046)
      // XPT2046 电阻触摸: 独立软件 SPI (spi_host = -1), 不与显示总线争用。
      // 阈值/上下沿来自 LovyanGFX 对 Sunton 2432S028 的官方配置。
      cfg.x_min           = TP_X_MIN;
      cfg.x_max           = TP_X_MAX;
      cfg.y_min           = TP_Y_MIN;
      cfg.y_max           = TP_Y_MAX;
      cfg.pin_int         = -1;
      cfg.bus_shared      = false;
      cfg.spi_host        = -1;        // -1: 软件 SPI
      cfg.pin_sclk        = PIN_TP_SCLK;
      cfg.pin_mosi        = PIN_TP_MOSI;
      cfg.pin_miso        = PIN_TP_MISO;
      cfg.pin_cs          = PIN_TP_CS;
      cfg.freq            = 1000000;
      cfg.offset_rotation = TP_OFFSET_ROTATION;
#else
      // FT6336G / FT6336U 电容触摸 (I2C 0x38)
      cfg.x_min           = 0;
      cfg.x_max           = PANEL_NATIVE_W - 1;
      cfg.y_min           = 0;
      cfg.y_max           = PANEL_NATIVE_H - 1;
      // INT 脚在本板的电平/时序与驱动假定不一致会导致读不到触摸,
      // 改为 -1 纯 I2C 轮询: 每次 loop 读一次, 可靠且开销可忽略。
      cfg.pin_int         = -1;
      cfg.pin_rst         = PIN_TP_RST;
      cfg.pin_sda         = PIN_TP_SDA;
      cfg.pin_scl         = PIN_TP_SCL;
      cfg.i2c_addr        = TP_I2C_ADDRESS;
      cfg.i2c_port        = 0;
      cfg.freq            = TP_I2C_FREQUENCY;
      // 关键: 触摸相对显示需要额外转 180° (offset=2)。
      // 显示翻转 180° 时面板 rotation 1<->3, 换算用的 r 同步变化, 触摸始终跟随显示。
      cfg.offset_rotation = TP_OFFSET_ROTATION;
      cfg.bus_shared      = false;
#endif
      _touch.config(cfg);
    }

    setPanel(&_panel);
    panel()->setBus(&_bus_spi);
    panel()->touch(&_touch);
  }

  /*
   * 屏幕显示 180° 翻转: LCD_ROTATION_BASE <-> LCD_ROTATION_FLIP。
   * (经典 CYD 为 1 <-> 3; 2USB 变体为 4 <-> 6, 镜像旋转)
   * 只旋转面板, LovyanGFX 的 convertRawXY() 会读取面板旋转角自动换算触摸坐标,
   * 因此显示与触摸始终保持一致。
   */
  void setDisplayFlip(bool flip) {
    setRotation(flip ? LCD_ROTATION_FLIP : LCD_ROTATION_BASE);
  }
};
