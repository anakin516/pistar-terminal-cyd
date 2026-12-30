#pragma once

#include <Arduino.h>

/*
 * ===========================================================================
 * 双通道日志 + 启动日志补发
 * ===========================================================================
 *
 * 本终端的 ESP32-S3 板上有两个 USB 出口, 串口日志必须两路同时输出,
 * 否则用户插错口时会以为"设备没反应":
 *
 *   Serial   -> USB CDC (USB Serial/JTAG)  插板子原生 USB 口, Windows 显示为 COMx
 *   Serial0  -> UART0 (GPIO43 TX / GPIO44 RX)  插板子 UART 口, 经 CH340 桥显示为 COMx
 *
 * platformio.ini 中通过 -DARDUINO_USB_CDC_ON_BOOT=1 使 Serial 指向 HWCDC,
 * 此时 core 会把 UART0 的全局实例改名为 Serial0 (两者互斥, 不会冲突)。
 *
 * 另一个现实问题: USB CDC 在主机打开串口之前, 硬件 FIFO 会把先前的输出直接
 * 丢弃, 导致"开机横幅 / NVS 状态 / Wi-Fi 连接尝试"等最关键的日志看不到。
 * 因此这里额外维护一个内存环形缓冲, 待 USB 就绪后把缓冲内容补发给主机。
 * ===========================================================================
 */

void log_puts(const char* s);
void log_writef(const char* fmt, ...);
void log_pump(void);          // 主循环中调用: USB 就绪后补发缓冲日志

#define LOG_PRINT(s) \
  do { log_puts(s); } while (0)

#define LOG_PRINTLN(s) \
  do { log_puts(s); log_puts("\n"); } while (0)

#define LOG_PRINTF(...) \
  do { log_writef(__VA_ARGS__); } while (0)
