#include <Arduino.h>

#include "app_data.h"
#include "battery.h"
#include "config_store.h"
#include "display.h"
#include "log.h"
#include "pistar_client.h"
#include "project_config.h"
#include "tone_audio.h"
#include "ui.h"
#include "web_portal.h"
#include "wifi_manager.h"

/*
 * Pi-Star OS 仪表盘 V" FIRMWARE_VERSION
 * ------------------------------------------------------------------
 * 目标设备: Pi-Star OS 2026.12.12.1 (Pi-Star MCP)
 * 硬件    : ESP32-S3 + ILI9341V 2.8" 320x240 (横屏) + FT6336G
 *
 * 启动流程:
 *   1. 初始化屏幕与触摸, 显示开机画面
 *   2. 读取 NVS 中的 Wi-Fi 凭据并连接; 没有凭据或连接失败则建立配置热点
 *   3. 启动 ESP32 自身的 HTTP 门户 (配网 / 状态 / Pi-Star 参数)
 *   4. 初始化 Pi-Star MCP 客户端与数据服务
 */

static void draw_splash() {
  lcd.fillScreen(COLOR_BG);
  lcd.fillRoundRect(20, 44, 280, 152, 10, COLOR_PANEL);
  char buf[72];
  /* V0.7.11: 开机画面显示项目名, 不再显示呼号 */
  snprintf(buf, sizeof(buf), "Pi-Star OS 仪表盘监控");
  uifont::draw(lcd, 36, 58, buf, COLOR_ACCENT, COLOR_PANEL, uifont::FONT_BODY);
  snprintf(buf, sizeof(buf), "V%s · 目标 Pi-Star OS %s", FIRMWARE_VERSION, TARGET_PISTAR_VERSION);
  uifont::draw(lcd, 36, 92, buf, COLOR_TEXT_DIM, COLOR_PANEL, uifont::FONT_SMALL);
  snprintf(buf, sizeof(buf), "板型: %s", BOARD_PROFILE_NAME);
  uifont::draw(lcd, 36, 112, buf, COLOR_TEXT_DIM, COLOR_PANEL, uifont::FONT_SMALL);
  snprintf(buf, sizeof(buf), "屏幕: %dx%d 横屏 · %d 个标签页",
           (int)SCREEN_WIDTH, (int)SCREEN_HEIGHT, (int)NAV_PAGE_COUNT);
  uifont::draw(lcd, 36, 132, buf, COLOR_TEXT_DIM, COLOR_PANEL, uifont::FONT_SMALL);
  uifont::draw(lcd, 36, 152, "底部导航: 监控 / 记录 / 设置", COLOR_TEXT_DIM, COLOR_PANEL, uifont::FONT_SMALL);
}

/* 屏幕初始化结果 —— 供心跳日志汇报, 便于只凭串口确认显示是否正常 */
static bool     s_lcdOk = false;
static uint16_t s_lcdW = 0;
static uint16_t s_lcdH = 0;

void setup() {
#if defined(ARDUINO_USB_CDC_ON_BOOT) && (ARDUINO_USB_CDC_ON_BOOT)
  /* ESP32-S3 双通道日志: Serial = USB CDC, Serial0 = UART0 (CH340) */
  Serial.begin(115200);
  Serial0.begin(115200);
#else
  /* ESP32-WROOM-32: Serial = UART0 (CH340/CP2102), 115200 */
  Serial.begin(115200);
#endif
  delay(400);

  log_puts("\n");
  LOG_PRINTLN("==============================================");
  LOG_PRINTLN(" Pi-Star OS 仪表盘监控 V" FIRMWARE_VERSION);
  LOG_PRINTLN(" Target : Pi-Star OS " TARGET_PISTAR_VERSION " (Pi-Star MCP)");
  LOG_PRINTLN(" Board  : " BOARD_PROFILE_NAME);
  LOG_PRINTLN("==============================================");

  /* ---- 参数存储 (NVS) ---- */
  store::begin();

  /* ---- 电池电压采样 (板型 PIN_BAT_ADC, 独立于网络/Pi-Star) ---- */
  battery::begin();

  /* ---- 屏幕与触摸 ---- */
  bool lcdOk = lcd.init();
  s_lcdOk = lcdOk;
  s_lcdW  = lcd.width();
  s_lcdH  = lcd.height();
  if (!lcdOk) {
    LOG_PRINTLN("[LCD] 初始化失败 —— 请检查排线与引脚配置");
  } else {
    LOG_PRINTF("[LCD] 初始化完成 %dx%d 背光=%d\n", s_lcdW, s_lcdH, lcd.getBrightness());
  }
  lcd.setBrightness(store::ui_brightness());
  /* 屏幕 180° 翻转: 只旋转显示面板, 触摸坐标由 LovyanGFX 随面板旋转自动换算,
     触摸 offset_rotation 永远固定为 0 (V0.5.3 的"触摸旋转"已移除)。 */
  bool flipped = (store::ui_display_flip() != 0);
  lcd.setDisplayFlip(flipped);
  LOG_PRINTF("[LCD] 屏幕方向: %s (rotation=%d)\n", flipped ? "已翻转 180°" : "正常横屏", (int)lcd.getRotation());
  /* lcd.init() 内部已经调用过 panel()->initTouch(), 这里只报告触摸驱动是否挂载成功,
     不再重复 init (重复初始化 I2C 会失败并误报) */
  {
    bool tpOk = (lcd.panel()->getTouch() != nullptr);
#if defined(BOARD_TOUCH_XPT2046)
    LOG_PRINTF("[TOUCH] XPT2046 驱动%s, 坐标随显示方向自动换算 (offset=%d)\n",
               tpOk ? "已挂载 (软件 SPI)" : "未挂载", (int)TP_OFFSET_ROTATION);
#else
    LOG_PRINTF("[TOUCH] FT6336 驱动%s, 坐标随显示方向自动换算 (offset=%d)\n",
               tpOk ? "已挂载 (I2C 0x38 轮询)" : "未挂载", (int)TP_OFFSET_ROTATION);
#endif
  }
  tone_audio::begin();
  draw_splash();
  /* V0.7.11: 开机摩斯音 59 (..... ----.) 随开机画面播放, 播完再进入联网 */
  tone_audio::play_morse("59");
  while (tone_audio::busy()) { tone_audio::loop(); delay(5); }
  delay(150);

  /* ---- Wi-Fi ---- */
  wifi::begin();
  bool wifiOk = wifi::connect_saved(WIFI_CONNECT_TIMEOUT_MS);
  if (!wifiOk) {
    wifi::start_ap();
    LOG_PRINTLN("[WIFI] 进入配网模式, 请用手机或电脑连接热点后打开配网页面");
  }

  /* ---- 网页门户 ---- */
  portal::begin();

  /* ---- Pi-Star ---- */
  pistar::begin();
  appdata::begin();
  appdata::start_task();

  ui::begin();
  ui::mark_dirty();

  if (wifiOk) {
    ui::toast("已连接局域网, 正在准备 Pi-Star 数据");
  } else {
    ui::toast("请连接热点完成 Wi-Fi 配网");
  }
}

void loop() {
  /* USB 就绪后补发开机阶段的日志 (之前会被硬件 FIFO 丢弃) */
  log_pump();
  tone_audio::loop();

  /* V0.6.26: 串口调试命令 (移植自 4 寸项目 V0.9.2)
   *   't' -> 打印最近 30 分钟电池采样轨迹
   *   'b' -> 打印当前电池状态
   * 轨迹原本只能在"插上 USB 的那一瞬间"补打一次, 错过就只能复位;
   * 加了命令后可随时手动取回, HTTP 端点 /battery-trace 同样可取。 */
  while (Serial.available() > 0) {
    int c = Serial.read();
    if (c == 't' || c == 'T') {
      if (!battery::trace_dump_to_serial())
        LOG_PRINTLN("[BAT] 当前没有可用的采样轨迹");
    } else if (c == 'b' || c == 'B') {
      if (battery::valid())
        LOG_PRINTF("[BAT] 当前状态: %d%% · 有效 %.2fV · 端电压 %.2fV · 压降 %dmV · 充电=%d\n",
                   battery::percent(), (double)battery::voltage(),
                   (double)battery::raw_voltage(), battery::droop_mv(),
                   battery::charging() ? 1 : 0);
      else
        LOG_PRINTLN("[BAT] 当前状态: 无有效电池读数");
    } else if (c == 'p' || c == 'P') {
      /* V0.7.5 电池 ADC 诊断: 打印空闲 ADC 引脚的原始读数, 用于定位电池分压接线 */
      static const uint8_t pins[] = {34, 35, 36, 37, 38, 0, 4, 26, 27};
      for (uint8_t i = 0; i < sizeof(pins); ++i) {
        int raw = (int)analogRead(pins[i]);
        int mv  = (int)analogReadMilliVolts(pins[i]);
        LOG_PRINTF("[ADC] GPIO%-2u raw=%4d mv=%4d\n", (unsigned)pins[i], raw, mv);
      }
    }
  }

  wifi::loop();
  portal::loop();
  /* V0.6.17: pistar::loop() 已移入后台数据任务。它内部的 quick_check/login
   * 含 HTTPS 往返 (8s 超时) 且竞争 httpMux(portMAX_DELAY), 放在 UI 任务会
   * 在数据任务持锁时冻结界面 —— 这是长时间运行后"死机无反应"的主因之一。
   * UI 任务现在只做轻量渲染/触摸/门户响应, 绝不执行网络请求。 */
  battery::loop();
  ui::loop();
  store::loop();

  /*
   * 运行心跳 —— 终端是长时间无人值守设备, 必须能仅凭串口确认固件存活,
   * 无需依赖屏幕显示或恰好抓到开机横幅。
   */
  static unsigned long lastBeat = 0;
  unsigned long now = millis();
  if (now - lastBeat > 10000) {
    lastBeat = now;
    const pistar::ConnState st = pistar::state();
    char batb[48];
    if (battery::valid()) {
      /* V0.6.26: 电压为"有效端电压"(已补偿负载压降); 电池带负载时额外打印补偿量,
       * 便于核对"端电压被负载拉低了多少"。 */
      int drop = battery::droop_mv();
      if (!battery::charging() && drop > 5)
        snprintf(batb, sizeof(batb), "%.2fV/%d%%/d%dmV", (double)battery::voltage(),
                 battery::percent(), drop);
      else
        snprintf(batb, sizeof(batb), "%.2fV/%d%%%s", (double)battery::voltage(),
                 battery::percent(), battery::charging() ? "/CHG" : "");
    }
    else strcpy(batb, "--");

    /* V0.6.17 软件看门狗: 数据任务若卡死 (如 TLS 底层死锁 / 锁无法释放),
     * 心跳会停止推进。连续 DATA_WDT_MS 无心跳则主动重启自恢复 —— 长时间
     * 无人值守设备宁可重启, 也不能永久无响应。阈值远大于单次 HTTP 8s
     * 超时, 不会误判。g_dataBeatMs=0 表示任务尚未启动, 跳过。 */
    const unsigned long beat = appdata::data_beat_ms();
    const uint32_t freeHeap = ESP.getFreeHeap();
    const uint32_t minHeap  = ESP.getMinFreeHeap();
    if (beat != 0 && now - beat > DATA_WDT_MS) {
      LOG_PRINTF("[WDT] 数据任务心跳停止 %lus (阈值 %lus), 主动重启自恢复\n",
                 (unsigned long)((now - beat) / 1000), (unsigned long)(DATA_WDT_MS / 1000));
      delay(200);
      ESP.restart();
    }

    /* 堆水位护栏: 连续多次采样低于下限才重启, 避免 TLS 握手瞬时占用误判。
     * 正常空闲堆 >100KB, 24KB 下限只在严重碎片化/泄漏时触及。 */
    static int s_lowHeapStrikes = 0;
    if (freeHeap < HEAP_GUARD_BYTES) {
      if (++s_lowHeapStrikes >= HEAP_GUARD_STRIKES) {
        LOG_PRINTF("[WDT] 空闲堆持续低于 %u bytes (当前 %u, min %u), 主动重启回收内存\n",
                   HEAP_GUARD_BYTES, freeHeap, minHeap);
        delay(200);
        ESP.restart();
      }
    } else {
      s_lowHeapStrikes = 0;
    }

    LOG_PRINTF("[HB] up=%lus lcd=%dx%d ok=%d rot=%d wifi=%d ip=%s ap=%d host=%s ip=%s reach=%d sess=%d http=%d bat=%s beat=%lus heap=%u/%u\n",
                (unsigned long)(now / 1000),
                s_lcdW, s_lcdH, s_lcdOk ? 1 : 0, (int)lcd.getRotation(),
                wifi::connected() ? 1 : 0,
                wifi::local_ip().c_str(),
                wifi::ap_active() ? 1 : 0,
                store::ps_host().c_str(),
                st.ip.c_str(),
                st.reachable ? 1 : 0,
                st.logged ? 1 : 0,
                st.lastCode, batb,
                (unsigned long)((now - beat) / 1000), freeHeap, minHeap);
  }
  delay(4);
}
