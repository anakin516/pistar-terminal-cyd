#pragma once

/*
 * 开发板引脚方案 (board profile)
 * ------------------------------------------------------------------
 * 本工程的硬件基线: LCDWIKI ES3C28P 2.8 寸 ESP32-S3 IPS 显示模块
 *   - ESP32-S3 双核 / 16MB Flash / 8MB OPI PSRAM (N16R8)
 *   - ILI9341V 240x320 SPI4 IPS (262k 色 RGB666 面板) + FT6336G 电容触摸 (I2C 0x38)
 *   - TF 卡槽 / WS2812 / ES8311 音频 / 两节 18650 并联电池座
 *
 * 引脚依据: LCDWIKI 官方 "2.8inch ES3C28P&ES3N28P ESP-IDF / Arduino Demo
 * Instructions" 引脚分配表 (Table 2.1)。
 *
 * 注意: ES3C28P (2.8") 与 ES3C40P (4.0") 的 GPIO 分配完全一致, 差别只在
 * 屏驱 IC (ILI9341V vs ST7796S) 与面板原生分辨率 (240x320 vs 320x480)。
 *
 * 若手上是其它厂牌的板子, 请在下面新增一个 profile,
 * 并在 platformio.ini 里切换 -DBOARD_xxx。
 */

#include <Arduino.h>

// ------------------------------------------------------------------
// profile 0: ESP32-WROOM-32 + 2.8" ILI9341 (ESP32-2432S028 / CYD)
// ------------------------------------------------------------------
// 常见 "ESP32 2.8 inch TFT" 黄板 (ESP32-2432S028 / CYD 2USB 变体):
//   - ESP32-WROOM-32 (双核 / 4MB Flash / 无 PSRAM)
//   - ILI9341 240x320 SPI (横屏 320x240) + XPT2046 电阻触摸 (软件 SPI)
//   - 背光 GPIO21, 电池电压检测 GPIO35 (电池版 CYD, 2:1 分压)
//   - 2USB 变体的玻璃按 320x240 原生横屏排列, 需用镜像旋转 (4..7) 才能正向显示
// 若手上是 ST7789 面板的变体, 在 build_flags 追加
//   -DBOARD_SUNTON_2432S028_7789
// 若触摸方向/颜色异常, 调整下面 TP_OFFSET_ROTATION / LCD_RGB_ORDER 即可。
#if defined(BOARD_SUNTON_2432S028) || defined(BOARD_SUNTON_2432S028_7789)

#define BOARD_PROFILE_NAME      "ESP32-2432S028 2.8\" (WROOM-32)"
#define BOARD_SHORT_NAME        "2432S028"
#if defined(BOARD_SUNTON_2432S028_7789)
#define BOARD_PANEL_ST7789      1
#else
#define BOARD_PANEL_ILI9341     1
#endif
#define BOARD_TOUCH_XPT2046     1

#define PIN_TFT_SCLK            14
#define PIN_TFT_MOSI            13
#define PIN_TFT_MISO            12
#define PIN_TFT_CS              15
#define PIN_TFT_DC              2
#define PIN_TFT_RST             -1     // 与 EN 共用, 用板载 RESET 键
#define PIN_TFT_BL              21     // 高电平点亮
#define PIN_TFT_BL_PWM          true

// 扬声器 (CYD 2USB 板载 8002E 功放 + SPEAKER 接口): 音频信号 GPIO26,
// 功放 SHUTDOWN 使能脚 GPIO4 (低有效: 拉低打开功放, 拉高静音)。
// V0.7.11: 开机/关机摩斯音 (59 / 73) 使用
#define PIN_SPK                 26
#define PIN_AMP_EN              4
#define AMP_EN_ACTIVE_LOW       1

// XPT2046 电阻触摸: 独立软件 SPI (与显示 HSPI 不共用引脚)
#define PIN_TP_SCLK             25
#define PIN_TP_MOSI             32
#define PIN_TP_MISO             39
#define PIN_TP_CS               33
#define PIN_TP_INT              -1
#define TP_I2C_ADDRESS          0x38   // 仅 I2C 触摸 (FT6336) 使用
#define TP_I2C_FREQUENCY        400000
// 显示内部旋转 = 4 (见下), 触摸 offset=7 使 convertRawXY 的 r=3, 与经典 CYD 同一坐标帧
#define TP_OFFSET_ROTATION      7
#define TP_X_MIN                300
#define TP_X_MAX                3900
#define TP_Y_MIN                3700
#define TP_Y_MAX                200

#define LCD_SPI_HOST            SPI2_HOST
#define LCD_SPI_FREQ            40000000   // 画面异常时回退 20000000
#define LCD_BACKLIGHT_ON        HIGH
#define LCD_PANEL_INVERT        0          // ILI9341 TN 屏不反色
#define LCD_PANEL_RGB_ORDER     1          // 2USB 变体玻璃为 RGB (颜色反了改回 0)
#define LCD_OFFSET_ROTATION     0

// CYD 2USB 变体面板参数 (LovyanGFX Panel_LCD::setRotation 公式):
//   内存/面板都按 320x240 横屏原生方向声明且 offset 全 0。
//   V0.7.10: 之前 memory=240x320 + offset_y=80 只对旋转 4 成立; 旋转 6 (180° 翻转)
//   会算出 _colstart = 240-320 = -80、_rowstart = 80 -> 错位+镜像花屏。
//   改为 memory=320x240 后: 旋转 4 -> colstart 0 / rowstart 0 (MADCTL 0x90 MY),
//   旋转 6 -> colstart 0 / rowstart 0 (MADCTL 0x44 MX), 两者相差 180°, 均正常。
#define LCD_PANEL_W             320
#define LCD_PANEL_H             240
#define LCD_MEMORY_W            320
#define LCD_MEMORY_H            240
#define LCD_OFFSET_X            0
#define LCD_OFFSET_Y            0
// LovyanGFX: 0..3 为正常旋转, 4..7 为对应镜像旋转; 本玻璃需镜像横屏
#define LCD_ROTATION_BASE       4          // 正常显示 (顺时针 90° 后正向)
#define LCD_ROTATION_FLIP       6          // 设置里翻转 180°

// 面板内存几何 (竖屏方向) 与 UI 画布尺寸 (横屏 320x240)
#define PANEL_NATIVE_W          240
#define PANEL_NATIVE_H          320

// 电池电压检测 (V0.7.6 实测): 本 CYD 2USB 变体的电池分压接 GPIO34 (ADC1_CH6),
// 2:1 分压: 实测引脚 2.10V ≈ 4.20V 电池/2; GPIO35 实测无电压 (0.18V, 非电池分压)
// 若实测偏差, 用 万用表电压 / 串口 [BAT] 日志中的引脚 mV 校准 BAT_ADC_DIVIDER
#define PIN_BAT_ADC             34
#define BAT_ADC_DIVIDER         2.0f
#define PIN_CHG_DETECT          -1

// 该板型默认不翻转 180° (原 ES3C28P 默认翻转)
#define DEFAULT_DISPLAY_FLIP    0

// ------------------------------------------------------------------
// profile 1: LCDWIKI ES3C28P 2.8" (ESP32-S3, 保留)
// ------------------------------------------------------------------
#elif defined(BOARD_LCDWIKI_ES3C28P)

#define BOARD_PROFILE_NAME      "LCDWIKI ES3C28P 2.8\""
#define BOARD_SHORT_NAME        "ES3C28P"
#define BOARD_PANEL_ILI9341     1
#define BOARD_TOUCH_FT5x06      1
#define TP_OFFSET_ROTATION      2
#define LCD_PANEL_INVERT        1
#define LCD_PANEL_RGB_ORDER     0
#define LCD_OFFSET_ROTATION     0
#define DEFAULT_DISPLAY_FLIP    1

#define PIN_TFT_SCLK            12
#define PIN_TFT_MOSI            11
#define PIN_TFT_MISO            13
#define PIN_TFT_CS              10
#define PIN_TFT_DC              46
#define PIN_TFT_RST             -1     // 与 ESP32-S3 EN 共用复位, 用板载 RESET 键
#define PIN_TFT_BL              45     // 高电平点亮
#define PIN_TFT_BL_PWM          true

#define PIN_TP_SDA              16
#define PIN_TP_SCL              15
#define PIN_TP_INT              17
#define PIN_TP_RST              18
#define TP_I2C_ADDRESS          0x38
#define TP_I2C_FREQUENCY        400000

#define LCD_SPI_HOST            SPI2_HOST
#define LCD_SPI_FREQ            40000000   // 官方示例用 40MHz; 画面异常时回退 20MHz
#define LCD_BACKLIGHT_ON        HIGH

// 面板原生几何 (竖屏方向), 旋转后为横屏 320x240
#define PANEL_NATIVE_W          240
#define PANEL_NATIVE_H          320

// 电池电压检测: BAT+ -- R14 200K --+-- R15 200K -- GND, 中点 BAT_ADC 接 GPIO9
// ES3C28P 原理图确认 R14=R15=200K, 分压比恰为 1/2, 实际电池电压 = 引脚电压 x 2.0
// (4 寸 ES3C40P 手册写 x2.1 是含 ADC 衰减误差的经验值, 本板按标称 2.0 并在
//  battery.cpp 中保留校准入口)
#define PIN_BAT_ADC             9
#define BAT_ADC_DIVIDER         2.0f

// 可选充电检测: TP4054 的 CHRG 脚 (充电时拉低) 飞线到扩展口 IO2 后, 改为 2 即可启用。
// 官方手册图 3.13 确认扩展口 P3 引出 IO2/IO3/IO14/IO21。
// 默认 -1 = 不启用, 充电状态由 battery.cpp 的软件估算判定 (未接线时不会误判)。
#define PIN_CHG_DETECT          -1

// ------------------------------------------------------------------
// profile 2: LCDWIKI ES3C40P 4.0" (旧板型, 保留备查)
// ------------------------------------------------------------------
#elif defined(BOARD_LCDWIKI_ES3C40P)

#define BOARD_PROFILE_NAME      "LCDWIKI ES3C40P 4.0\""
#define BOARD_SHORT_NAME        "ES3C40P"
#define BOARD_PANEL_ST7796      1
#define BOARD_TOUCH_FT5x06      1
#define TP_OFFSET_ROTATION      2
#define LCD_PANEL_INVERT        1
#define LCD_PANEL_RGB_ORDER     0
#define LCD_OFFSET_ROTATION     0
#define DEFAULT_DISPLAY_FLIP    1

#define PIN_TFT_SCLK            12
#define PIN_TFT_MOSI            11
#define PIN_TFT_MISO            13
#define PIN_TFT_CS              10
#define PIN_TFT_DC              46
#define PIN_TFT_RST             -1     // 与 ESP32-S3 EN 共用复位, 用板载 RESET 键
#define PIN_TFT_BL              45     // 高电平点亮
#define PIN_TFT_BL_PWM          true

#define PIN_TP_SDA              16
#define PIN_TP_SCL              15
#define PIN_TP_INT              17
#define PIN_TP_RST              18
#define TP_I2C_ADDRESS          0x38
#define TP_I2C_FREQUENCY        400000

#define LCD_SPI_HOST            SPI2_HOST
#define LCD_SPI_FREQ            80000000
#define LCD_BACKLIGHT_ON        HIGH

#define PANEL_NATIVE_W          320
#define PANEL_NATIVE_H          480

// 电池电压检测: BAT+ -- R14 200K --+-- R15 200K -- GND, 中点 BAT_ADC 接 GPIO9
// 官方手册: 实际电池电压 = 引脚电压 x 2.1 (ESP32-S3 ADC 量程 3.3V, 4.2V 需分压)
#define PIN_BAT_ADC             9
#define BAT_ADC_DIVIDER         2.1f
#define PIN_CHG_DETECT          -1

// ------------------------------------------------------------------
// profile 3: Waveshare ESP32-S3-Touch-LCD-3.5 (ST7796, 3.5")
// ------------------------------------------------------------------
#elif defined(BOARD_WAVESHARE_S3_35)

#define BOARD_PROFILE_NAME      "Waveshare ESP32-S3-Touch-LCD-3.5"
#define BOARD_SHORT_NAME        "WS-S3-3.5"
#define BOARD_PANEL_ST7796      1
#define BOARD_TOUCH_FT5x06      1
#define TP_OFFSET_ROTATION      2
#define LCD_PANEL_INVERT        1
#define LCD_PANEL_RGB_ORDER     0
#define LCD_OFFSET_ROTATION     0
#define DEFAULT_DISPLAY_FLIP    1

#define PIN_TFT_SCLK            5
#define PIN_TFT_MOSI            1
#define PIN_TFT_MISO            2
#define PIN_TFT_CS              -1
#define PIN_TFT_DC              3
#define PIN_TFT_RST             -1
#define PIN_TFT_BL              6
#define PIN_TFT_BL_PWM          true

#define PIN_TP_SDA              8
#define PIN_TP_SCL              7
#define PIN_TP_INT              -1
#define PIN_TP_RST              -1
#define TP_I2C_ADDRESS          0x38
#define TP_I2C_FREQUENCY        400000

#define LCD_SPI_HOST            SPI2_HOST
#define LCD_SPI_FREQ            80000000
#define LCD_BACKLIGHT_ON        LOW

#define PANEL_NATIVE_W          320
#define PANEL_NATIVE_H          480

#define PIN_BAT_ADC             -1       // 该板型未引出电池 ADC
#define BAT_ADC_DIVIDER         2.0f
#define PIN_CHG_DETECT          -1

// ------------------------------------------------------------------
// profile 4: 通用散屏方案 (自行接线, 默认走 SPI2 原生脚)
// ------------------------------------------------------------------
#elif defined(BOARD_GENERIC_SPI)

#define BOARD_PROFILE_NAME      "通用 ILI9341 + FT6336 (自行接线)"
#define BOARD_SHORT_NAME        "GENERIC"
#define BOARD_PANEL_ILI9341     1
#define BOARD_TOUCH_FT5x06      1
#define TP_OFFSET_ROTATION      2
#define LCD_PANEL_INVERT        1
#define LCD_PANEL_RGB_ORDER     0
#define LCD_OFFSET_ROTATION     0
#define DEFAULT_DISPLAY_FLIP    1

#define PIN_TFT_SCLK            12
#define PIN_TFT_MOSI            11
#define PIN_TFT_MISO            13
#define PIN_TFT_CS              10
#define PIN_TFT_DC              9
#define PIN_TFT_RST             8
#define PIN_TFT_BL              45
#define PIN_TFT_BL_PWM          true

#define PIN_TP_SDA              16
#define PIN_TP_SCL              15
#define PIN_TP_INT              17
#define PIN_TP_RST              18
#define TP_I2C_ADDRESS          0x38
#define TP_I2C_FREQUENCY        400000

#define LCD_SPI_HOST            SPI2_HOST
#define LCD_SPI_FREQ            40000000
#define LCD_BACKLIGHT_ON        HIGH

#define PANEL_NATIVE_W          240
#define PANEL_NATIVE_H          320

#define PIN_BAT_ADC             -1       // 通用方案未定义电池 ADC, 可按实际接线修改
#define BAT_ADC_DIVIDER         2.0f
#define PIN_CHG_DETECT          -1

#else
#error "请在 platformio.ini 的 build_flags 中指定一个开发板方案, 例如 -DBOARD_LCDWIKI_ES3C28P"
#endif

// ------------------------------------------------------------------
// 屏幕几何: 横屏, 宽 = 面板原生高, 高 = 面板原生宽
// ------------------------------------------------------------------
#define SCREEN_WIDTH            PANEL_NATIVE_H
#define SCREEN_HEIGHT           PANEL_NATIVE_W
