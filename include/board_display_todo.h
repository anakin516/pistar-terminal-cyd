#pragma once

/*
 * 显示与触摸引脚 —— 已确认 (V0.6 · ES3C28P 2.8 寸)
 * ==============================================================
 * 依据 LCDWIKI 官方 "2.8inch ES3C28P&ES3N28P ESP-IDF / Arduino Demo
 * Instructions" 的引脚分配表 (Table 2.1) 确认本机板型, 并把引脚统一收敛到
 * include/board_pins.h。
 *
 * 确认依据:
 *   - 硬件特征完全吻合: ESP32-S3 双核 / 16MB Flash / 8MB OPI PSRAM (N16R8)
 *     + 2.8 英寸 ILI9341V 240x320 SPI IPS (262k 色 RGB666) + FT6336G 电容触摸
 *     + TF 卡槽 + 两节 18650 并联电池座
 *   - LCDWIKI 官方引脚表:
 *       TFT_CS   GPIO10   低电平有效
 *       TFT_DC   GPIO46   高=数据 低=命令 (strapping 脚, 运行后作输出)
 *       TFT_SCK  GPIO12   SPI2_HOST
 *       TFT_MOSI GPIO11
 *       TFT_MISO GPIO13
 *       TFT_RST  与 EN 共用 (板载 RESET 键), 不是独立 GPIO
 *       TFT_BL   GPIO45   高电平点亮
 *       TP_SDA   GPIO16   FT6336G I2C 地址 0x38
 *       TP_SCL   GPIO15   400 kHz
 *       TP_RST   GPIO18   低电平复位
 *       TP_INT   GPIO17   触摸事件拉低
 *       BAT_ADC  GPIO9    电池电压采样 (R14/R15 各 200K, 分压比 1/2)
 *       MicroSD  CLK38 / CMD40 / D0 39 / D1 41 / D2 48 / D3 47
 *       RGB LED  GPIO42   音频使能 GPIO1 (低有效)
 *
 * 与 4 寸 ES3C40P 的关系:
 *   GPIO 分配完全一致, 差别只在屏驱 IC (ILI9341V vs ST7796S) 与
 *   面板原生分辨率 (240x320 vs 320x480)。因此 board_pins.h 里两个 profile
 *   的引脚相同, 只有 BOARD_PANEL_* / PANEL_NATIVE_* / LCD_SPI_FREQ 不同。
 *
 * 屏参:
 *   SPI 40 MHz (官方示例值; 画面异常时回退 20 MHz), BGR 色序, inversion on,
 *   横屏 320x240 (panel 原生 240x320, rotation = 1)
 *
 * 颜色: 面板最高支持 262k 色 (RGB666), 固件仍以 RGB565 (16bpp) 渲染 ——
 *   离屏帧缓冲 320x240x2 = 150KB, 整屏推送约 31ms@40MHz, 兼顾流畅度与 PSRAM。
 *
 * 若手上并非该板型, 请在 include/board_pins.h 中新增 profile,
 * 并在 platformio.ini 的 build_flags 里切换 -DBOARD_xxx 宏。
 */
