#include "log.h"

#include <stdarg.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>

namespace {

constexpr uint16_t RING_SIZE = 4096;

char     g_ring[RING_SIZE];
uint16_t g_head    = 0;    // 下一个写入位置
uint16_t g_len     = 0;    // 当前有效字节数
bool     g_flushed = false; // 是否已完成首次补发

/* V0.6.21: UI 任务与后台数据任务都会调用 LOG_PRINTF, 环形缓冲此前无保护 —
 * 两任务并发推进 g_head/g_len 会产生竞态 (日志错乱)。用自旋锁只保护环形
 * 缓冲的写入段, 不覆盖串口输出, 避免拖慢日志。无 ISR 调用, 用临界区安全。 */
portMUX_TYPE g_logMux = portMUX_INITIALIZER_UNLOCKED;

} // namespace

void log_puts(const char* s) {
  if (!s) return;

  /* 串口直出 (ESP32-S3 双路 / WROOM-32 单路 UART0) */
  Serial.print(s);
#if defined(ARDUINO_USB_CDC_ON_BOOT) && (ARDUINO_USB_CDC_ON_BOOT)
  Serial0.print(s);
#endif

  /* 同时存入环形缓冲, 供 USB 就绪后补发 (跨任务互斥) */
  portENTER_CRITICAL(&g_logMux);
  while (*s) {
    g_ring[g_head] = *s++;
    g_head = (uint16_t)((g_head + 1) % RING_SIZE);
    if (g_len < RING_SIZE) g_len++;
  }
  portEXIT_CRITICAL(&g_logMux);
}

void log_writef(const char* fmt, ...) {
  char buf[256];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (n < 0) return;
  if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
  buf[n] = '\0';
  log_puts(buf);
}

void log_pump(void) {
#if !defined(ARDUINO_USB_CDC_ON_BOOT) || !(ARDUINO_USB_CDC_ON_BOOT)
  /* 经典 ESP32 的 UART0 没有 USB CDC 就绪等待问题, 日志已直出 */
  g_flushed = true;
  return;
#else
  if (g_flushed) return;

  /* 没有内容可补发 */
  if (!g_len) { g_flushed = true; return; }

  /*
   * 等待 USB CDC 真正连通 (主机已打开串口)。
   * HWCDC::operator bool() 等价于 isCDC_Connected()。
   */
  if (!Serial) return;

  /* 从最旧的一条开始补发 */
  uint16_t start = (uint16_t)((g_head + RING_SIZE - g_len) % RING_SIZE);
  for (uint16_t i = 0; i < g_len; ++i) {
    uint16_t idx = (uint16_t)((start + i) % RING_SIZE);
    Serial.write(g_ring[idx]);
  }

  g_head    = 0;
  g_len     = 0;
  g_flushed = true;
#endif
}
