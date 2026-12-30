#include "battery.h"

#include <esp_attr.h>
#include <math.h>

#include "board_pins.h"
#include "config_store.h"
#include "log.h"
#include "project_config.h"

/*
 * V0.6.26: 移植自 原 4 寸项目 V0.8.8 (充电判定) + V0.9.1 (负载压降补偿)
 *          + V0.9.2 (RTC 轨迹 / 随时可取)。
 * 硬件前提已核实: ES3C28P 与 ES3C40P 的电池充放电管理电路拓扑完全一致
 * (TP4054 + Q3 SL2305 电源路径切换), 插 Type-C 时 Q3 截止、电池不带负载,
 * 因此"有外部电源时端电压即真实静置电压"这一锚点假设成立。
 */

namespace {

const unsigned long SAMPLE_MS = 1000;
const int   WARMUP_SAMPLES = 3;           // 开机先采 3 次再定初始电量, 避开上电瞬间摆动
const float PEAK_DECAY_MV_PER_S = 0.02f;  // 峰值保持的缓慢回落 (mV/s ≈1.2mV/min): 跟随放电, 又不被负载跌落拉低
const int   CHG_HV_MV      = 4180;        // 持续达到该端电压 => 充电器正在恒压充电 (静置满电 <=4.16V)
const int   CHG_STEP_MV    = 26;          // 插入外部电源瞬间的端电压跃升 (断开负载 + 充电电流)
const int   CHG_DROP_MV    = 35;          // 自充电峰值回落该值 => 充电结束/外部电源移除
const int   CHG_DROP_CNT   = 4;           // 连续满足的秒数
const int   CHG_STEP_GATE_MS = 90000;     // 开机 90s 后才启用"跃升"判定, 避开上电阶段负载骤变
const int   CHG_STEP_CONFIRM = 30;        // 跃升后需持续保持 30s 才确认 (防止网络请求结束造成的电压回升误判)
const int   TREND_RISE_MV  = 9;           // 12 分钟窗口内缓慢上升 => 充电中
const int   TREND_SLOTS    = 48;          // 15s x 48 = 12 min
const unsigned long TREND_STEP_MS = 15000;
const unsigned long TRACE_MS = 15000;
const int   TRACE_N        = 120;         // 最近 30 分钟, 每 15s 一条

/* --- 负载压降补偿 ------------------------------------------------------
 * 硬件事实 (4 寸板 V0.9.1 实测): 插着 USB 时端电压 4.21V; 拔掉 USB 后
 * (电池要带 ESP32 + WiFi 发射 + LCD) 端电压掉到 3.99V —— 差 220mV, 这是负载压降。
 * 旧算法把压降当成放电, 22 分钟内显示从 100% 掉到 83% (真实只掉 ~2%),
 * 再插上 USB 又瞬间跳回 100%。
 * 本板为两节 18650 并联, 内阻约为单节的一半, 实际压降预计更小 (待实测收敛)。
 * 修法: 有外部电源时记录"脱离负载"的真实电压做锚点; 拔掉后测出压降并补偿,
 *       使有效电压在插拔瞬间连续 (不会跳), 之后按真实放电速率下降。
 */
const float DROOP_DEFAULT_MV   = 200.0f;  // 无历史数据时的缺省压降
const float DROOP_MIN_MV       = 30.0f;
const float DROOP_MAX_MV       = 350.0f;
const unsigned long DROOP_SETTLE_MS = 90000;   // 拔掉外部电源后 90s 内收敛, 之后冻结
const float DROOP_ALPHA_FAST   = 0.05f;   // 收敛前 60s 快收敛 (τ≈20s)
const float DROOP_ALPHA_SLOW   = 0.02f;   // 之后中速收敛
const float ANCHOR_ALPHA       = 0.05f;   // 锚点 EMA (τ≈20s)
const float EFF_ALPHA          = 0.02f;   // 有效电压 EMA (τ≈50s), 压住 ±20mV 抖动
/* TP4054 充电电流约 290mA, 两节并联 6000mAh ≈ 0.05%/min —— 充电时电量最多每 5 分钟涨 1%,
 * 杜绝"刚插上 C 口电量瞬间跳到 100%"。 */
const unsigned long CHG_RISE_PERIOD_MS = 300000;

/* 锂电池静置电压 -> 剩余电量 (按 2.0 分压校准后标定;
 * 4.18V 以上视为充满 100% —— 充满静置 4.14~4.16V 仍显示 97~99%, 不再因松弛掉到 94%)。
 * 两节并联端电压与单节相同, 本表可直接沿用。 */
struct VpPoint { int mv; int pct; };
const VpPoint kCurve[] = {
  {4180, 100}, {4120, 96}, {4060, 90}, {4000, 82}, {3950, 75},
  {3900, 67},  {3850, 59}, {3800, 51}, {3750, 43}, {3700, 34},
  {3650, 25},  {3600, 16}, {3550, 10}, {3500, 6},  {3450, 3},
  {3400, 1},   {3300, 0},
};

int mv_to_pct(int mv) {
  if (mv >= kCurve[0].mv) return 100;
  const int n = (int)(sizeof(kCurve) / sizeof(kCurve[0]));
  if (mv <= kCurve[n - 1].mv) return 0;
  for (int i = 0; i + 1 < n; ++i) {
    int hiMv = kCurve[i].mv, hiPct = kCurve[i].pct;
    int loMv = kCurve[i + 1].mv, loPct = kCurve[i + 1].pct;
    if (mv <= hiMv && mv >= loMv) {
      return loPct + (mv - loMv) * (hiPct - loPct) / (hiMv - loMv);
    }
  }
  return 0;
}

/* ---- 诊断轨迹: 存于 RTC 不掉电内存, USB 串口连上电脑时补打最近 30 分钟数据。
 * 仅靠电池运行时没有 USB 串口, 插上 USB 的瞬间(不重启)会把之前的电池变化打出来。 ---- */
struct TraceRec { uint32_t up; uint16_t mv; uint16_t eff; int8_t pct; uint8_t flags; };
RTC_NOINIT_ATTR TraceRec g_trace[TRACE_N];
RTC_NOINIT_ATTR uint32_t g_traceMagic;
RTC_NOINIT_ATTR uint32_t g_traceHead;
RTC_NOINIT_ATTR uint32_t g_traceCount;
/* 魔数与 4 寸项目 (0xB47A5A02) 刻意不同: 本工程此前没有 RTC 轨迹,
 * 旧固件留在 RTC 里的可能是任意垃圾, 用独立魔数可确保整块作废后重建。 */
const uint32_t TRACE_MAGIC = 0xB47A5A03u;

unsigned long g_lastMs = 0;
bool  g_ready = false;
int   g_validCnt = 0;
float g_vPeak = 0.0f;      // 峰值保持后的端电压 (充电趋势判定用)
float g_vFast = 0.0f;      // 一阶平滑端电压 (原始端电压)
float g_effMv = 0.0f;      // 有效端电压 (补偿负载压降后, 与百分比同源)
float g_effSlow = 0.0f;    // 有效端电压慢速 EMA (算百分比用)
float g_vAnchor = 0.0f;    // 有外部电源时的真实静置电压 (EMA)
float g_vRef = 0.0f;       // 拔掉外部电源瞬间的锚点
float g_droopMv = 0.0f;    // 负载压降估计 (mV)
bool  g_hadExt = false;    // 是否经历过"有外部电源"阶段
bool  g_extLost = false;   // 外部电源是否已移除
bool  g_droopFrozen = false;// 压降估计是否已收敛冻结
unsigned long g_extLostMs = 0;
unsigned long g_lastDroopSaveMs = 0;
uint16_t g_droopSaved = 0;
int   g_pct = -1;

bool  g_chgSw = false;     // 软件判定
bool  g_chgHw = false;     // 硬件 CHRG 脚为低 (可选飞线)
bool  g_chg = false;       // 对外的充电状态
uint8_t g_chgMode = 0;     // 1=step 2=hv 3=trend 4=hw 5=usbhost
float g_chgRef = 0.0f;     // 本次充电期间端电压最高值
int   g_dropCnt = 0;
int   g_hvCnt = 0;
int   g_pendCnt = 0;       // 跃升待确认计数
float g_pendBase = 0.0f;
bool  g_chgUsb = false;    // USB 主机已枚举 (SOF): 接电脑时 C 口必然有电
unsigned long g_lastRiseMs = 0;   // 上次电量上升的时刻 (充电限速用)

float g_stepHist[6];
int   g_stepIdx = 0, g_stepCnt = 0;
uint16_t g_trendRing[TREND_SLOTS];
int   g_trendIdx = 0, g_trendCnt = 0;
unsigned long g_lastTrendMs = 0;
unsigned long g_lastTraceMs = 0;
unsigned long g_validSince = 0;
unsigned long g_lastPctLogMs = 0;
bool  g_traceDumped = false;

void trace_push(unsigned long now, float mv, float eff, int pct, uint8_t flags) {
  if (g_traceMagic != TRACE_MAGIC) return;
  TraceRec& r = g_trace[g_traceHead];
  r.up = (uint32_t)(now / 1000UL);
  r.mv = (uint16_t)(mv + 0.5f);
  r.eff = (uint16_t)(eff + 0.5f);
  r.pct = (int8_t)pct;
  r.flags = flags;
  g_traceHead = (g_traceHead + 1UL) % TRACE_N;
  if (g_traceCount < TRACE_N) g_traceCount++;
}

void trace_dump() {
  if (g_traceMagic != TRACE_MAGIC || g_traceCount == 0) return;
  log_puts("\n");
  LOG_PRINTF("[BAT] 电池采样轨迹 (每 15s 一条, 共 %lu 条; raw=端电压 eff=压降补偿后):\n",
             (unsigned long)g_traceCount);
  uint32_t start = (g_traceHead + TRACE_N - g_traceCount) % TRACE_N;
  for (uint32_t i = 0; i < g_traceCount; ++i) {
    const TraceRec& r = g_trace[(start + i) % TRACE_N];
    int drop = (int)r.eff - (int)r.mv;
    if (drop < 0) drop = 0;
    LOG_PRINTF("[BAT] BTR up=%lus raw=%.2fV eff=%.2fV drop=%dmV %d%% chg=%d%s%s%s\n",
               (unsigned long)r.up, (double)r.mv / 1000.0, (double)r.eff / 1000.0,
               drop, (int)r.pct,
               (r.flags & 0x02) ? 1 : 0,
               (r.flags & 0x01) ? "" : " invalid",
               (r.flags & 0x04) ? " hw" : "",
               (r.flags & 0x80) ? " [boot]" : "");
  }
  log_puts("\n");
}

const char* chg_mode_name(uint8_t m) {
  switch (m) {
    case 1: return "步进跃升";
    case 2: return "恒压端电压";
    case 3: return "缓慢上升";
    case 4: return "硬件CHRG";
    case 5: return "USB主机";
    default: return "无";
  }
}

} // namespace

namespace battery {

/* 轨迹文本化 (公开接口, 供 HTTP /battery-trace 与串口命令复用) */
size_t trace_text(char* out, size_t cap) {
  if (!out || cap < 8) return 0;
  size_t n = 0;
  int w = snprintf(out + n, cap - n,
                   "up_s,raw_V,eff_V,drop_mV,pct,chg,flags\n");
  if (w < 0 || (size_t)w >= cap - n) return n;
  n += (size_t)w;
  if (g_traceMagic != TRACE_MAGIC || g_traceCount == 0) {
    w = snprintf(out + n, cap - n, "(no data)\n");
    if (w > 0 && (size_t)w < cap - n) n += (size_t)w;
    return n;
  }
  uint32_t start = (g_traceHead + TRACE_N - g_traceCount) % TRACE_N;
  for (uint32_t i = 0; i < g_traceCount; ++i) {
    const TraceRec& r = g_trace[(start + i) % TRACE_N];
    int drop = (int)r.eff - (int)r.mv;
    if (drop < 0) drop = 0;
    w = snprintf(out + n, cap - n, "%lu,%.2f,%.2f,%d,%d,%d,0x%02X\n",
                 (unsigned long)r.up, (double)r.mv / 1000.0, (double)r.eff / 1000.0,
                 drop, (int)r.pct, (r.flags & 0x02) ? 1 : 0, (unsigned)r.flags);
    if (w < 0) break;
    if ((size_t)w >= cap - n) { n = cap - 1; break; }
    n += (size_t)w;
  }
  return n;
}

/* 轨迹补打到串口 (公开接口) */
bool trace_dump_to_serial() {
  if (g_traceMagic != TRACE_MAGIC || g_traceCount == 0) return false;
  trace_dump();
  return true;
}

void begin() {
#if PIN_BAT_ADC >= 0
  pinMode(PIN_BAT_ADC, INPUT);
  analogReadResolution(12);
  (void)analogReadMilliVolts(PIN_BAT_ADC);   // 预热一次采样
  g_lastMs = 0;
  g_ready = false;
  g_validCnt = 0;
  g_vPeak = 0.0f;
  g_vFast = 0.0f;
  g_effMv = 0.0f;
  g_effSlow = 0.0f;
  g_vAnchor = 0.0f;
  g_vRef = 0.0f;
  // 负载压降: 从 NVS 恢复上次实测值 (开机就在电池上时也能立刻给对电量)
  uint16_t saved = store::bat_droop();
  /* V0.7.7: 没有实测校准值时不虚构 200mV 压降补偿 —— 原缺省值会让纯电池冷启动时
   * 电量虚高 10~25% (甚至长时间显示 100%)。首次插拔 USB 完成锚点测量后会实测
   * 压降并写入 NVS, 之后纯电池启动也直接可用。 */
  g_droopMv = saved ? (float)saved : 0.0f;
  g_droopSaved = saved;
  g_lastDroopSaveMs = 0;
  g_hadExt = false;
  g_extLost = false;
  g_droopFrozen = false;
  g_extLostMs = 0;
  g_pct = -1;
  g_chgSw = false;
  g_chgHw = false;
  g_chg = false;
  g_chgMode = 0;
  g_chgRef = 0.0f;
  g_dropCnt = 0;
  g_hvCnt = 0;
  g_pendCnt = 0;
  g_pendBase = 0.0f;
  g_chgUsb = false;
  g_lastRiseMs = 0;
  g_stepIdx = g_stepCnt = 0;
  for (int i = 0; i < 6; ++i) g_stepHist[i] = 0.0f;
  g_trendIdx = g_trendCnt = 0;
  g_lastTrendMs = 0;
  g_lastTraceMs = 0;
  g_validSince = 0;
  g_lastPctLogMs = 0;
  if (g_traceMagic != TRACE_MAGIC) {
    g_traceMagic = TRACE_MAGIC;
    g_traceHead = 0;
    g_traceCount = 0;
  }

  LOG_PRINTF("[BAT] 电池电压采样 GPIO%d, 分压系数 x%.2f, 曲线 4.18V=100%% / 3.30V=0%%\n",
             PIN_BAT_ADC, (double)BAT_ADC_DIVIDER);
  LOG_PRINTF("[BAT] 负载压降补偿: 初始 %.0f mV (%s), 范围 %.0f~%.0f mV\n",
             (double)g_droopMv, saved ? "NVS 实测" : "缺省值",
             (double)DROOP_MIN_MV, (double)DROOP_MAX_MV);
#if PIN_CHG_DETECT >= 0
  pinMode(PIN_CHG_DETECT, INPUT_PULLUP);
  LOG_PRINTF("[BAT] 硬件充电检测 GPIO%d (TP4054 CHRG 飞线接此脚, 低=充电)\n",
             PIN_CHG_DETECT);
#else
  LOG_PRINTLN("[BAT] 充电状态由软件估算 (未接 CHRG 检测脚)");
#endif
#else
  LOG_PRINTLN("[BAT] 当前板型未定义电池 ADC 引脚, 电量显示为 —");
#endif
}

void loop() {
#if PIN_BAT_ADC >= 0
  unsigned long now = millis();

  /* USB 主机枚举 (SOF 包) 只可能来自电脑等 USB Host, 接电脑时 C 口必然有电;
   * 接充电头(无数据线)不会枚举, 由下面的 CHRG 脚 / 电压规则判断。
   * 板定义 esp32-s3-devkitc-1 带 -DARDUINO_USB_MODE=1, 即 HWCDC 模式, isPlugged() 可用。 */
  bool usbHost = false;
#if defined(ARDUINO_USB_CDC_ON_BOOT) && (ARDUINO_USB_MODE == 1)
  usbHost = Serial.isPlugged();
#endif

  // USB 串口刚连上(不重启)时, 把 RTC 里的电池轨迹补打到日志:
  // 纯电池运行期间没有串口, 插回电脑的瞬间即可看到之前的电压/电量变化。
  if (usbHost) {
    if (!g_traceDumped && g_traceCount >= 2) {
      g_traceDumped = true;
      trace_dump();
    }
  } else {
    g_traceDumped = false;      // 拔掉 USB 后允许下次再补打
  }

  if (g_lastMs != 0 && now - g_lastMs < SAMPLE_MS) return;
  g_lastMs = now;

  // 32 次采样去极值平均: 抑制 ADC 尖峰与发射瞬间的电压跌落
  int sum = 0;
  int n = 0;
  int vmin = 100000, vmax = -1;
  for (int i = 0; i < 32; ++i) {
    int v = (int)analogReadMilliVolts(PIN_BAT_ADC);
    if (v < vmin) vmin = v;
    if (v > vmax) vmax = v;
    sum += v;
    n++;
  }
  float pinMv = (float)(sum - vmin - vmax) / (float)(n - 2);
  float batMv = pinMv * BAT_ADC_DIVIDER;

  bool ok = (pinMv > 200.0f && batMv >= 2500.0f && batMv <= 5000.0f);
  if (!ok) {
    /* V0.7.5: 无效时也每 5s 打印一次采样值, 便于确认电池 ADC 引脚/分压 */
    static unsigned long s_lastInvalidLog = 0;
    if (g_ready || g_chg || s_lastInvalidLog == 0 || (now - s_lastInvalidLog) >= 5000UL) {
      s_lastInvalidLog = now;
      LOG_PRINTF("[BAT] 电池采样无效/无电池 (GPIO%d 引脚 %.0f mV, 折算 %.0f mV)\n",
                 PIN_BAT_ADC, (double)pinMv, (double)batMv);
    }
    g_chg = false; g_chgSw = false; g_chgHw = false; g_chgMode = 0;
    g_ready = false; g_validCnt = 0; g_pct = -1;
    g_vPeak = 0.0f; g_vFast = 0.0f; g_effMv = 0.0f; g_effSlow = 0.0f;
    g_vAnchor = 0.0f; g_vRef = 0.0f;
    g_hadExt = false; g_extLost = false; g_droopFrozen = false;
    g_hvCnt = 0; g_dropCnt = 0; g_stepCnt = 0;
    return;
  }

  if (g_vFast <= 0.0f) { g_vFast = batMv; g_vPeak = batMv; }
  else g_vFast += (batMv - g_vFast) * 0.35f;

  // 峰值保持: 端电压只能被负载拉低; 取近期最高值接近静置端电压, 缓慢回落跟随放电
  // (回落速率自适应: 负载压降 <30mV 时几乎不掉, 真实放电时快速跟随, 避免显示虚高)
  if (g_vFast > g_vPeak) g_vPeak = g_vFast;
  else {
    float gap = g_vPeak - g_vFast;
    float decay = PEAK_DECAY_MV_PER_S;
    if (gap > 80.0f) decay = 0.25f;
    else if (gap > 30.0f) decay = 0.08f;
    g_vPeak -= decay;
    if (g_vPeak < g_vFast) g_vPeak = g_vFast;
  }

  // ---------------- 充电检测 ----------------
  bool prevChg = g_chg;
  bool hwLow = false;
#if PIN_CHG_DETECT >= 0
  hwLow = (digitalRead(PIN_CHG_DETECT) == LOW);
#endif

  if (hwLow) {
    g_chgHw = true;
    g_chgSw = false;
    g_chgMode = 4;
  } else {
    if (g_chgHw) { g_chgHw = false; if (g_chgMode == 4) g_chgMode = 0; }
    if (usbHost) {
      g_chgSw = false;
      g_chgMode = 5;
      g_pendCnt = 0;
    } else if (g_chgMode == 5) {
      g_chgMode = 0;               // 电脑拔掉后回到电压规则 (保持原来的充电判定)
    }

    if (g_chgMode != 5) {
      if (!g_chgSw) {
        if (g_pendCnt > 0) {
          /* 跃升待确认: 端电压需在 30s 内始终保持在跃升前基线之上 >=18mV */
          if (g_vFast >= g_pendBase + 18.0f) {
            g_pendCnt++;
            if (g_pendCnt >= CHG_STEP_CONFIRM) {
              g_chgSw = true; g_chgMode = 1; g_chgRef = g_vFast; g_dropCnt = 0; g_pendCnt = 0;
              LOG_PRINTF("[BAT] 判定开始充电 (%s): 端电压 %.2fV, 较跃升前 +%.0f mV 保持 %ds\n",
                         chg_mode_name(g_chgMode), (double)g_vFast / 1000.0,
                         (double)(g_vFast - g_pendBase), CHG_STEP_CONFIRM);
            }
          } else if (g_vFast < g_pendBase + 10.0f) {
            LOG_PRINTF("[BAT] 端电压跃升后回落 (%.2fV), 视为负载变化而非充电\n", (double)g_vFast / 1000.0);
            g_pendCnt = 0;
          }
        } else {
          /* (1) 插入外部电源瞬间: 端电压跳到近 6 秒最高值以上 >= CHG_STEP_MV (开机 90s 后才启用) */
          float mx = -1.0f;
          for (int i = 0; i < g_stepCnt; ++i) if (g_stepHist[i] > mx) mx = g_stepHist[i];
          bool gateStep = g_ready && g_validSince && (now - g_validSince) > (unsigned long)CHG_STEP_GATE_MS;
          if (gateStep && g_stepCnt >= 4 && mx > 0.0f && g_vFast >= mx + (float)CHG_STEP_MV) {
            g_pendBase = mx;
            g_pendCnt = 1;
            LOG_PRINTF("[BAT] 检测到端电压跃升 +%.0f mV (%.2fV), 等待确认是否为外部电源...\n",
                       (double)(g_vFast - mx), (double)g_vFast / 1000.0);
          }
        }
        /* (2) 恒压阶段端电压持续 >= CHG_HV_MV */
        if (g_vFast >= (float)CHG_HV_MV) g_hvCnt++; else g_hvCnt = 0;
        if (!g_chgSw && g_hvCnt >= 10) {
          g_chgSw = true; g_chgMode = 2; g_chgRef = g_vFast; g_dropCnt = 0; g_pendCnt = 0;
          LOG_PRINTF("[BAT] 判定开始充电 (%s): 端电压 %.2fV 持续 >= %.2fV\n",
                     chg_mode_name(g_chgMode), (double)g_vFast / 1000.0, (double)CHG_HV_MV / 1000.0);
        }
      } else {
        if (g_vFast > g_chgRef) g_chgRef = g_vFast;
        if (g_vFast < g_chgRef - (float)CHG_DROP_MV) g_dropCnt++; else g_dropCnt = 0;
        if (g_dropCnt >= CHG_DROP_CNT) {
          LOG_PRINTF("[BAT] 判定充电结束/外部电源移除: 端电压 %.2fV (峰值 %.2fV)\n",
                     (double)g_vFast / 1000.0, (double)g_chgRef / 1000.0);
          g_chgSw = false; g_chgMode = 0; g_dropCnt = 0;
        }
      }
    }
  }

  // 推进 6 秒步进历史
  g_stepHist[g_stepIdx] = g_vFast;
  g_stepIdx = (g_stepIdx + 1) % 6;
  if (g_stepCnt < 6) g_stepCnt++;

  g_chgUsb = usbHost;
  g_chg = g_chgSw || g_chgHw || usbHost;
  if (g_chg && !prevChg && g_chgMode == 4)
    LOG_PRINTF("[BAT] 判定开始充电 (%s): CHRG 脚为低, 端电压 %.2fV\n",
               chg_mode_name(g_chgMode), (double)g_vFast / 1000.0);
  if (g_chg && !prevChg && g_chgMode == 5)
    LOG_PRINTF("[BAT] 检测到 USB 主机连接 (C 口有电), 端电压 %.2fV\n", (double)g_vFast / 1000.0);
  if (!g_chg && prevChg)
    LOG_PRINTF("[BAT] 充电结束/外部电源移除, 端电压 %.2fV\n", (double)g_vFast / 1000.0);

  // 每 15s: 记录趋势环 (12 分钟窗口) 与 RTC 轨迹
  if (g_lastTrendMs == 0) g_lastTrendMs = now;
  if (now - g_lastTrendMs >= TREND_STEP_MS) {
    g_lastTrendMs = now;
    uint16_t oldest = g_trendRing[g_trendIdx];
    if (!g_chgSw && !g_chgUsb && !g_chgHw && g_ready && g_trendCnt >= TREND_SLOTS &&
        g_validSince && (now - g_validSince) > (unsigned long)(TREND_SLOTS * TREND_STEP_MS + 60000UL)) {
      if (g_vPeak >= (float)oldest + (float)TREND_RISE_MV) {
        g_chgSw = true; g_chgMode = 3; g_chgRef = g_vFast; g_dropCnt = 0;
        LOG_PRINTF("[BAT] 判定开始充电 (%s): 12 分钟端电压 %.0f -> %.0f mV\n",
                   chg_mode_name(g_chgMode), (double)oldest, (double)g_vPeak);
        g_chg = true;
      }
    }
    g_trendRing[g_trendIdx] = (uint16_t)(g_vPeak + 0.5f);
    g_trendIdx = (g_trendIdx + 1) % TREND_SLOTS;
    if (g_trendCnt < TREND_SLOTS) g_trendCnt++;
  }

  /* ---------------- 负载压降补偿 ----------------
   * 有外部电源时 (USB 主机 / CHRG 脚 / 软件判定充电): Q3 截止, 电池不供电,
   *   端电压就是真实静置电压 -> 记为锚点 g_vAnchor。
   * 无外部电源时: 电池要带整机 (ESP32 + WiFi 发射 + LCD), 端电压被拉低。
   *   补偿量 = 拔线前锚点 - 当前端电压; 拔线后 90s 内收敛, 之后冻结,
   *   避免把真实放电也当成压降补偿进去 (否则电量会越放越"不掉")。
   * 效果: 有效电压在插拔瞬间连续 (不跳变), 之后按真实放电速率下降。 */
  bool extPower = usbHost || g_chgSw || g_chgHw;
  if (extPower) {
    if (g_vAnchor <= 0.0f) g_vAnchor = g_vFast;
    else g_vAnchor += (g_vFast - g_vAnchor) * ANCHOR_ALPHA;
    g_hadExt = true;
    g_extLost = false;
    g_droopFrozen = false;
    g_vRef = g_vAnchor;
  } else {
    if (g_hadExt && !g_extLost) {
      g_extLost = true;
      g_extLostMs = now;
      g_vRef = g_vAnchor;                 // 拔线瞬间的真实静置电压
      LOG_PRINTF("[BAT] 外部电源移除: 锚点 %.2fV, 开始测量负载压降\n", (double)g_vRef / 1000.0);
    }
    if (g_hadExt && g_extLost && !g_droopFrozen) {
      float target = g_vRef - g_vFast;
      if (target < DROOP_MIN_MV) target = DROOP_MIN_MV;
      if (target > DROOP_MAX_MV) target = DROOP_MAX_MV;
      float alpha = ((now - g_extLostMs) < 60000UL) ? DROOP_ALPHA_FAST : DROOP_ALPHA_SLOW;
      float before = g_droopMv;
      g_droopMv += (target - g_droopMv) * alpha;
      if (fabsf(g_droopMv - before) >= 8.0f) {
        LOG_PRINTF("[BAT] 负载压降估计 %.0f mV (目标 %.0f mV), 有效端电压 %.2fV\n",
                   (double)g_droopMv, (double)target, (double)(g_vFast + g_droopMv) / 1000.0);
      }
      if ((now - g_extLostMs) > DROOP_SETTLE_MS) {
        g_droopFrozen = true;
        LOG_PRINTF("[BAT] 负载压降估计收敛: %.0f mV (冻结)\n", (double)g_droopMv);
      }
    }
  }

  float eff = extPower ? g_vFast : (g_vFast + g_droopMv);
  g_effMv = eff;
  if (g_effSlow <= 0.0f) g_effSlow = eff;
  else g_effSlow += (eff - g_effSlow) * EFF_ALPHA;

  // 压降估计写回 NVS (变化 >=15mV 且间隔 >=120s, 避免频繁写 Flash)
  {
    uint16_t dv = (uint16_t)(g_droopMv + 0.5f);
    if (g_lastDroopSaveMs == 0) g_lastDroopSaveMs = now;
    /* V0.7.7: 只有经历过外部电源锚点、真正测量过的压降才写 NVS */
    if (g_hadExt && dv != g_droopSaved && (int)dv - (int)g_droopSaved >= 15 && (now - g_lastDroopSaveMs) >= 120000UL) {
      g_droopSaved = dv;
      g_lastDroopSaveMs = now;
      store::set_bat_droop(dv);
    }
  }

  // ---------------- 百分比 ----------------
  if (!g_ready) {
    g_validCnt++;
    g_pct = -1;
    if (g_validCnt >= WARMUP_SAMPLES) {
      g_ready = true;
      g_validSince = now;
      g_lastRiseMs = now;
      g_pct = mv_to_pct((int)(g_effSlow + 0.5f));
      LOG_PRINTF("[BAT] 检测到电池: 端电压 %.2fV, 有效 %.2fV (压降补偿 %.0fmV), 初始约 %d%% (充电=%d)\n",
                 (double)g_vFast / 1000.0, (double)g_effSlow / 1000.0, (double)g_droopMv,
                 g_pct, g_chg ? 1 : 0);
      trace_push(now, g_vFast, g_effSlow, g_pct, 0x01 | 0x80 | (g_chg ? 0x02 : 0) | (g_chgHw ? 0x04 : 0));
      g_lastTraceMs = now;
    }
  } else {
    int target = mv_to_pct((int)(g_effSlow + 0.5f));
    if (target != g_pct) {
      bool allow = (target < g_pct) || g_chg;   // 下降始终允许; 上升仅在判定充电时
      if (allow && target > g_pct) {
        /* 充电爬升限速: TP4054 约 290mA / 6000mAh ≈ 0.05%/min,
         * 因此电量最多每 5 分钟涨 1%。杜绝"插上 C 口瞬间跳到 100%"。 */
        uint32_t dt = now - g_lastRiseMs;
        int allowedUp = g_pct + (int)(dt / CHG_RISE_PERIOD_MS);
        if (allowedUp < target) target = allowedUp;
      }
      if (target != g_pct) {
        int old = g_pct;
        g_pct = target;
        if (target > old) g_lastRiseMs = now;
        if (now - g_lastPctLogMs >= 1000) {
          g_lastPctLogMs = now;
          LOG_PRINTF("[BAT] 电量 %d%% -> %d%% (端电压 %.2fV, 压降 %.0fmV, 有效 %.2fV, 充电=%d)\n",
                     old, g_pct, (double)g_vFast / 1000.0, (double)g_droopMv,
                     (double)g_effSlow / 1000.0, g_chg ? 1 : 0);
        }
      }
    }
  }

  if (now - g_lastTraceMs >= TRACE_MS) {
    g_lastTraceMs = now;
    uint8_t f = 0;
    if (g_ready) f |= 0x01;
    if (g_chg) f |= 0x02;
    if (g_chgHw) f |= 0x04;
    trace_push(now, g_vFast, g_effSlow, g_pct, f);
  }
#endif
}

bool valid() {
#if PIN_BAT_ADC >= 0
  return g_ready;
#else
  return false;
#endif
}

float voltage() {
#if PIN_BAT_ADC >= 0
  /* 返回"有效端电压"(已补偿负载压降), 与百分比同源 —— 界面上的
   * 电压与百分比必须自洽, 否则会出现"3.99V 却显示 83%"这种自相矛盾。 */
  return g_effMv / 1000.0f;
#else
  return 0.0f;
#endif
}

float raw_voltage() {
#if PIN_BAT_ADC >= 0
  return g_vFast / 1000.0f;
#else
  return 0.0f;
#endif
}

int droop_mv() {
#if PIN_BAT_ADC >= 0
  return (int)(g_droopMv + 0.5f);
#else
  return 0;
#endif
}

int percent() {
#if PIN_BAT_ADC >= 0
  return g_pct;
#else
  return -1;
#endif
}

bool charging() {
#if PIN_BAT_ADC >= 0
  return g_chg;
#else
  return false;
#endif
}

} // namespace battery
