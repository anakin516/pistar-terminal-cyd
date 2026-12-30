#include "app_data.h"

#include <ArduinoJson.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <time.h>

#include "config_store.h"
#include "http_mini.h"
#include "log.h"
#include "pistar_client.h"
#include "project_config.h"
#include "wifi_manager.h"

namespace {

MonitorData  g_monitor;
RadioData    g_radio;
LocationData g_location;
SysData      g_system;
LinkItem     g_links[16];
int          g_linkCount = 0;
/* V0.7.8: 新通联通知序号 —— Pi-Star OS 的 in_progress 窗口很短 (实测 0.4~1s),
 * 轮询常只拿到 status=complete 的新条目; 每出现一条“刚开始不久”的新条目就自增,
 * UI 任务据此立即弹出通联卡 (不再只进记录页)。 */
unsigned long g_activityPingSeq = 0;

/* 配置方案 (Pi-Star Profiles) */
ProfileItem  g_profiles[8];
int          g_profileCount = 0;
int          g_profileActive = 0;
bool         g_profilesLoaded = false;

ActivityEntry g_cur;
ActivityEntry g_slot[2];
bool          g_slotHas[2] = {false, false};
ActivityEntry g_records[RECORDS_MAX];
int           g_recCount = 0;

/*
 * 网络刷新运行在独立任务(core 0), UI 渲染运行在 Arduino loop 任务(core 1)。
 * 所有跨任务共享的模型数据都用这把互斥锁保护, 对外只返回值拷贝。
 */
SemaphoreHandle_t g_mux = nullptr;
String  g_rawFields[PISTAR_WRITABLE_COUNT];   // 可写字段的原始字符串值
volatile bool g_stale = false;

unsigned long lastFast = 0;
unsigned long lastSlow = 0;
bool     monOkLogged = false;

/* V0.6.17: 后台数据任务心跳 (volatile, 跨任务读)。任务每次循环推进,
 * UI 任务据此判断数据任务是否卡死。正常循环 20ms 一次, 即使某次 HTTPS
 * 请求 8 秒超时也远小于 WATCHDOG 阈值, 不会误判。 */
volatile unsigned long g_dataBeatMs = 0;

/* 软件包更新运行时状态 (后台任务单线程读写, 由 g_mux 保护) */
struct UpdateRuntime {
  bool req = false;            // UI 已请求开始更新, 等待后台 POST
  bool running = false;        // 任务进行中 (已提交并轮询状态)
  bool done = false;           // 最近一次任务已结束
  bool ok = false;             // 最近一次结果是否成功
  bool ownStart = false;       // 由本机 POST 启动: 需先看到 operation=packages, 忽略上一任务残留状态
  bool sawOwn = false;
  unsigned long startMs = 0;
  unsigned long postAt = 0;
  unsigned long lastPollMs = 0;
  unsigned long finishedMs = 0;
  unsigned long resultSeq = 0;
  String operation;
  String title;
  String detail;
};
UpdateRuntime g_upd;

struct MuxGuard {
  MuxGuard()   { if (g_mux) xSemaphoreTake(g_mux, portMAX_DELAY); }
  ~MuxGuard()  { if (g_mux) xSemaphoreGive(g_mux); }
};

void copy_str(char* dst, size_t cap, const String& src) {
  if (cap == 0) return;
  strncpy(dst, src.c_str(), cap - 1);
  dst[cap - 1] = '\0';
}

/* 把 Hz 字符串 ("439700000") 或 MHz 字符串格式化成 "439.700" */
String fmt_mhz(const String& raw) {
  String s = raw;
  s.trim();
  if (s.length() == 0) return "";
  double v = atof(s.c_str());
  if (v <= 0) return "";
  if (v >= 10000.0) v /= 1000000.0;    // Hz -> MHz
  char buf[24];
  snprintf(buf, sizeof(buf), "%.3f", v);
  return String(buf);
}

/* 从 JSON 对象中取字符串字段 (数字也转成字符串) */
String jstr(JsonObject obj, const char* key) {
  if (obj.isNull()) return "";
  JsonVariant v = obj[key];
  if (v.is<const char*>()) return String(v.as<const char*>());
  if (v.is<double>()) {
    char buf[32];
    double d = v.as<double>();
    if (d == (double)(long long)d) snprintf(buf, sizeof(buf), "%lld", (long long)d);
    else snprintf(buf, sizeof(buf), "%g", d);
    return String(buf);
  }
  if (v.is<bool>()) return v.as<bool>() ? "1" : "0";
  return "";
}

/* 从 extra 对象按多个候选键名取字符串 */
String exstr(JsonObject ex, const char* k1, const char* k2 = nullptr, const char* k3 = nullptr) {
  if (ex.isNull()) return "";
  String s = jstr(ex, k1);
  if (!s.length() && k2) s = jstr(ex, k2);
  if (!s.length() && k3) s = jstr(ex, k3);
  return s;
}

/* 把字符串数值解析为 double, 失败返回 false */
bool parse_double(const String& s, double& out) {
  if (s.length() == 0) return false;
  char* end = nullptr;
  double d = strtod(s.c_str(), &end);
  if (end == s.c_str()) return false;
  out = d;
  return true;
}

/* ---------------- 时间工具 (不依赖 TZ 设置) ---------------- */
long days_from_civil(int y, int m, int d) {
  y -= (m <= 2);
  long era = (y >= 0 ? y : y - 399) / 400;
  unsigned yoe = (unsigned)(y - era * 400);
  unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097L + (long)doe - 719468L;
}

/* 解析 "2026-12-15T07:07:16Z" / "2026-12-15 07:07:16" 为 UTC 秒 */
bool parse_iso_utc(const char* ts, unsigned long& epochOut) {
  int Y, M, D, h, m, s;
  if (!ts) return false;
  if (sscanf(ts, "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &m, &s) < 6) {
    if (sscanf(ts, "%d-%d-%d %d:%d:%d", &Y, &M, &D, &h, &m, &s) < 6) return false;
  }
  if (Y < 2000 || M < 1 || M > 12 || D < 1 || D > 31) return false;
  long days = days_from_civil(Y, M, D);
  epochOut = (unsigned long)(days * 86400L + h * 3600 + m * 60 + s);
  return true;
}

/* UTC 秒 -> 本地时间 (固定 UTC+8, 与国内 Pi-Star 使用场景一致) */
void fmt_local(unsigned long epochUtc, char* timeOut, size_t tcap, char* dateOut, size_t dcap) {
  time_t t = (time_t)(epochUtc + 8UL * 3600UL);
  struct tm tmv;
  gmtime_r(&t, &tmv);
  if (timeOut && tcap) strftime(timeOut, tcap, "%H:%M:%S", &tmv);
  if (dateOut && dcap) strftime(dateOut, dcap, "%m-%d", &tmv);
}

/* ---------------- 活动条目解析 ---------------- */
void parse_entry(JsonObject e, ActivityEntry& out) {
  memset(&out, 0, sizeof(out));
  out.duration = -1.0f;
  out.loss = -1.0f;
  out.ber = -1.0f;
  out.rssi = -1.0f;

  String id = jstr(e, "id");
  out.valid = id.length() > 0 || e["callsign"].is<const char*>();
  copy_str(out.mode, sizeof(out.mode), jstr(e, "mode"));
  copy_str(out.callsign, sizeof(out.callsign), jstr(e, "callsign"));
  copy_str(out.target, sizeof(out.target), jstr(e, "target"));
  copy_str(out.targetType, sizeof(out.targetType), jstr(e, "targetType"));
  copy_str(out.source, sizeof(out.source), jstr(e, "source"));
  copy_str(out.status, sizeof(out.status), jstr(e, "status"));
  out.slot = e["slot"] | 0;
  if (e["duration"].is<double>()) out.duration = (float)e["duration"].as<double>();
  if (e["loss"].is<double>()) out.loss = (float)e["loss"].as<double>();
  if (e["ber"].is<double>()) out.ber = (float)e["ber"].as<double>();

  String src = out.source;
  src.toLowerCase();
  out.fromRf = (src == "rf" || src == "radio" || src == "local");

  // 时间戳 -> UTC 秒 + 本地 HH:MM:SS
  String ts = jstr(e, "timestamp");
  if (ts.length() && parse_iso_utc(ts.c_str(), out.startEpoch)) {
    fmt_local(out.startEpoch, out.timeText, sizeof(out.timeText), out.dateText, sizeof(out.dateText));
  }

  // extra 对象中的模式专属字段 (缺失则留空, 界面显示 "—")
  if (e["extra"].is<JsonObject>()) {
    JsonObject ex = e["extra"].as<JsonObject>();
    copy_str(out.srcId, sizeof(out.srcId), exstr(ex, "srcId", "sourceId", "src"));
    copy_str(out.via, sizeof(out.via), exstr(ex, "via", "network", "server"));
    copy_str(out.name, sizeof(out.name), exstr(ex, "name", "operator", "fromName"));
    copy_str(out.country, sizeof(out.country), exstr(ex, "from", "country", "countryCode"));
    copy_str(out.dgid, sizeof(out.dgid), exstr(ex, "dgid", "dgId", "dg-id"));
    copy_str(out.nac, sizeof(out.nac), exstr(ex, "nac", "NAC"));
    copy_str(out.ran, sizeof(out.ran), exstr(ex, "ran", "RAN"));
    copy_str(out.urcall, sizeof(out.urcall), exstr(ex, "urcall", "urCall", "ur"));
    copy_str(out.rpt1, sizeof(out.rpt1), exstr(ex, "rpt1", "rpt1Call"));
    copy_str(out.rpt2, sizeof(out.rpt2), exstr(ex, "rpt2", "rpt2Call"));
    copy_str(out.reflector, sizeof(out.reflector), exstr(ex, "reflector", "room", "refl"));
    copy_str(out.module, sizeof(out.module), exstr(ex, "module", "mod"));
    String tx = exstr(ex, "text", "message", "msg");
    if (!tx.length()) tx = jstr(ex, "data");
    copy_str(out.text, sizeof(out.text), tx);
    if (ex["rssi"].is<double>()) out.rssi = (float)ex["rssi"].as<double>();
  }
}

/* ---------------- V0.6.18: 老版 Pi-Star / J-Star 的 last-heard 解析 ------
 * 两套 PHP 系统的 /api/last_heard.php 与 /api/ 返回顶层 JSON 数组, 字段为
 * {time, mode, callsign, target, src, duration, loss, bit_error_rate, rssi}。
 * 与原生的 config/entries 结构不同, 这里归一化到同一个 ActivityEntry。
 */
bool parse_legacy_time(const char* ts, unsigned long& epochOut) {
  if (!ts || !*ts) return false;
  if (parse_iso_utc(ts, epochOut)) return true;   // ISO 优先

  // Pi-Star 传统格式: "17:12:42 Mar 5th" / "17:12:42 Mar 05"
  int h = 0, mi = 0, s = 0, D = 0;
  char mon[8] = {0};
  int got = sscanf(ts, "%d:%d:%d %7s %d", &h, &mi, &s, mon, &D);
  if (got < 3) return false;

  time_t now = time(nullptr);
  struct tm tmv;
  gmtime_r(&now, &tmv);
  int Y = tmv.tm_year + 1900;
  int M = tmv.tm_mon + 1;
  if (got >= 5) {
    static const char* MN[12] = {"jan","feb","mar","apr","may","jun",
                                 "jul","aug","sep","oct","nov","dec"};
    String ml = String(mon); ml.toLowerCase();
    M = 0;
    for (int i = 0; i < 12; ++i) {
      if (ml.startsWith(MN[i])) { M = i + 1; break; }
    }
    if (M < 1) return false;
  }
  if (M < 1 || M > 12 || D < 1 || D > 31 || h > 23 || mi > 59 || s > 59) return false;

  long days = days_from_civil(Y, M, D);
  // 记录时间是本地墙面时间 (UTC+8), 还原为 UTC epoch
  epochOut = (unsigned long)(days * 86400L + h * 3600L + mi * 60L + s - 8L * 3600L);
  return true;
}

void parse_lastheard_entry(JsonObject e, ActivityEntry& out) {
  memset(&out, 0, sizeof(out));
  out.duration = -1.0f; out.loss = -1.0f; out.ber = -1.0f; out.rssi = -1.0f;

  String cs = jstr(e, "callsign");
  if (!cs.length()) cs = jstr(e, "call");
  copy_str(out.callsign, sizeof(out.callsign), cs);

  String mode = jstr(e, "mode");
  out.valid = cs.length() > 0;
  copy_str(out.target, sizeof(out.target), jstr(e, "target"));

  // 部分 J-Star/WPSD 面板在 mode 里带 "DMR Slot 1/2", 拆出时隙
  if (mode.indexOf("DMR") >= 0) {
    copy_str(out.mode, sizeof(out.mode), "DMR");
    if (mode.indexOf("Slot 2") >= 0 || mode.indexOf("TS2") >= 0) out.slot = 2;
    else if (mode.indexOf("Slot 1") >= 0 || mode.indexOf("TS1") >= 0) out.slot = 1;
  } else {
    copy_str(out.mode, sizeof(out.mode), mode);
  }

  String src = jstr(e, "src");
  if (!src.length()) src = jstr(e, "source");
  copy_str(out.source, sizeof(out.source), src);
  String sl = src; sl.toLowerCase();
  out.fromRf = (sl == "rf" || sl == "radio" || sl == "local");

  // last-heard 全部是历史记录, 固定 status=complete
  copy_str(out.status, sizeof(out.status), "complete");

  double d;
  if (parse_double(jstr(e, "duration"), d)) out.duration = (float)d;
  if (parse_double(jstr(e, "loss"), d)) out.loss = (float)d;
  if (parse_double(jstr(e, "bit_error_rate"), d)) out.ber = (float)d;
  else if (parse_double(jstr(e, "ber"), d)) out.ber = (float)d;
  if (parse_double(jstr(e, "rssi"), d)) out.rssi = (float)d;

  String tm = jstr(e, "time");
  if (!tm.length()) tm = jstr(e, "time_utc");
  if (!tm.length()) tm = jstr(e, "timestamp");
  if (parse_legacy_time(tm.c_str(), out.startEpoch)) {
    fmt_local(out.startEpoch, out.timeText, sizeof(out.timeText),
              out.dateText, sizeof(out.dateText));
  }

  copy_str(out.name, sizeof(out.name), jstr(e, "name"));
}

} // namespace

namespace appdata {

void begin() {
  if (!g_mux) g_mux = xSemaphoreCreateMutex();
  {
    MuxGuard g;
    g_upd = UpdateRuntime();
    memset(&g_monitor, 0, sizeof(g_monitor));
    memset(&g_radio, 0, sizeof(g_radio));
    memset(&g_location, 0, sizeof(g_location));
    memset(&g_system, 0, sizeof(g_system));
    g_linkCount = 0;
    g_profileCount = 0;
    g_profileActive = 0;
    g_profilesLoaded = false;
    g_recCount = 0;
    g_cur = ActivityEntry();
    g_slot[0] = ActivityEntry();
    g_slot[1] = ActivityEntry();
    g_slotHas[0] = g_slotHas[1] = false;
    for (uint8_t i = 0; i < PISTAR_WRITABLE_COUNT; ++i) g_rawFields[i] = "";
  }
  g_stale = true;
}

void mark_stale() { g_stale = true; }

bool is_demo() { return store::ui_demo() != 0; }

MonitorData monitor() {
  MuxGuard g;
  return g_monitor;
}

RadioData radio() {
  MuxGuard g;
  return g_radio;
}

LocationData location() {
  MuxGuard g;
  return g_location;
}

SysData system() {
  MuxGuard g;
  return g_system;
}

int link_count() {
  MuxGuard g;
  return g_linkCount;
}

LinkItem link(int i) {
  MuxGuard g;
  LinkItem out = LinkItem();
  if (i >= 0 && i < g_linkCount) out = g_links[i];
  return out;
}

ActivityEntry current_activity() {
  MuxGuard g;
  return g_cur;
}

ActivityEntry slot_activity(int slotIndex) {
  MuxGuard g;
  ActivityEntry out = ActivityEntry();
  if (slotIndex >= 0 && slotIndex < 2 && g_slotHas[slotIndex]) out = g_slot[slotIndex];
  return out;
}

bool slot_busy(int slotIndex) {
  MuxGuard g;
  return (slotIndex >= 0 && slotIndex < 2) ? g_slotHas[slotIndex] : false;
}

int record_count() {
  MuxGuard g;
  return g_recCount;
}

ActivityEntry record(int i) {
  MuxGuard g;
  ActivityEntry out = ActivityEntry();
  if (i >= 0 && i < g_recCount) out = g_records[i];
  return out;
}

/* ------------------------------------------------------------------
 * 演示数据: 不访问网络, 生成带明显 "演示" 标记的模型数据,
 * 周期 18s: 12s 通联 -> 6s 空闲, 用于展示空闲/通联自动切换。
 * DMR 演示在通联阶段先单时隙 (0-5s) 再双时隙 (6-11s)。
 * ---------------------------------------------------------------- */
const char* demo_mode_name(uint8_t demoId) {
  switch (demoId) {
    case 1: return "DMR";
    case 2: return "D-Star";
    case 3: return "YSF";
    case 4: return "P25";
    case 5: return "NXDN";
    case 6: return "M17";
    case 7: return "POCSAG";
    default: return "关";
  }
}

namespace {

unsigned long demo_now_utc() {
  time_t t = time(nullptr);
  if (t > 1700000000) return (unsigned long)t;
  // 未对时: 固定为 2026-12-15 09:00:00 UTC (本地 17:00)
  return (unsigned long)(days_from_civil(2026, 12, 15) * 86400L + 9 * 3600);
}

ActivityEntry demo_entry(uint8_t dm, int idx, bool live, unsigned long nowS, int elapsed) {
  ActivityEntry e;
  e.valid = true;
  copy_str(e.mode, sizeof(e.mode), demo_mode_name(dm));
  static const char* CALLS[] = {"BG0DPE", "BA7NYV", "BD7OUC", "BG8APZ", "BM2OOG", "JH1ABC", "VR2XU", "BY1AAA"};
  static const char* NAMES[] = {"David", "Kent", "Ming", "Hua", "Wei", "Ken", "Tak", "Jian"};
  static const char* CTCS[]  = {"cn", "cn", "cn", "cn", "tw", "jp", "hk", "cn"};
  e.slot = 0;
  strcpy(e.source, (idx % 2 == 1) ? "rf" : "network");
  e.fromRf = (idx % 2 == 1);
  e.ber = (float)((idx * 7) % 25) / 10.0f;
  e.loss = 0.0f;
  strcpy(e.status, live ? "in_progress" : "complete");
  e.duration = live ? (float)elapsed : (float)(8 + idx * 5);
  e.rssi = -70.0f - (float)(idx % 5) * 3.0f;

  unsigned long startS = live ? (nowS - (unsigned long)elapsed) : (nowS - (unsigned long)(idx + 1) * 95UL);
  e.startEpoch = startS;
  fmt_local(startS, e.timeText, sizeof(e.timeText), e.dateText, sizeof(e.dateText));

  copy_str(e.callsign, sizeof(e.callsign), CALLS[idx % 8]);
  copy_str(e.name, sizeof(e.name), NAMES[idx % 8]);
  copy_str(e.country, sizeof(e.country), CTCS[idx % 8]);

  char tbuf[40];
  switch (dm) {
    case 1:  // DMR
      snprintf(tbuf, sizeof(tbuf), "TG %d", (idx % 2) ? 46020 : 46001);
      copy_str(e.target, sizeof(e.target), tbuf);
      strcpy(e.targetType, "group");
      e.slot = (idx % 2) ? 2 : 1;
      snprintf(tbuf, sizeof(tbuf), "%d", 4609220 + idx * 131);
      copy_str(e.srcId, sizeof(e.srcId), tbuf);
      copy_str(e.via, sizeof(e.via), "BrandMeister");
      break;
    case 2:  // D-Star
      copy_str(e.target, sizeof(e.target), "CQCQCQ");
      strcpy(e.targetType, "urcall");
      strcpy(e.urcall, "CQCQCQ");
      strcpy(e.rpt1, "BY1AAA B");
      snprintf(e.reflector, sizeof(e.reflector), "REF%03d", 30 + (idx % 4));
      copy_str(e.module, sizeof(e.module), (idx % 2) ? "C" : "A");
      snprintf(e.rpt2, sizeof(e.rpt2), "REF%03d %s", 30 + (idx % 4), (idx % 2) ? "C" : "A");
      break;
    case 3:  // YSF
      copy_str(e.target, sizeof(e.target), "YSF-CN 02704");
      copy_str(e.reflector, sizeof(e.reflector), "YSF-CN 02704");
      snprintf(e.dgid, sizeof(e.dgid), "%02d", 20 + idx);
      strcpy(e.targetType, "room");
      break;
    case 4:  // P25
      snprintf(tbuf, sizeof(tbuf), "TG %d", (idx % 2) ? 293 : 101);
      copy_str(e.target, sizeof(e.target), tbuf);
      strcpy(e.nac, "293");
      strcpy(e.targetType, "group");
      break;
    case 5:  // NXDN
      snprintf(tbuf, sizeof(tbuf), "TG %d", 65000 + (idx % 3));
      copy_str(e.target, sizeof(e.target), tbuf);
      snprintf(e.srcId, sizeof(e.srcId), "%d", 13771 + idx * 17);
      strcpy(e.ran, "12");
      strcpy(e.targetType, "group");
      break;
    case 6:  // M17
      copy_str(e.target, sizeof(e.target), (idx % 2) ? "ALL" : "BY1AAA");
      copy_str(e.reflector, sizeof(e.reflector), "M17-CN");
      copy_str(e.module, sizeof(e.module), (idx % 2) ? "C" : "A");
      strcpy(e.targetType, "callsign");
      break;
    case 7:  // POCSAG
      snprintf(tbuf, sizeof(tbuf), "#%07d", 1234567 + idx * 3);
      copy_str(e.target, sizeof(e.target), tbuf);
      copy_str(e.text, sizeof(e.text), (idx % 2) ? "POCSAG 寻呼测试 1234567" : "页面测试 Pi-Star 2026");
      strcpy(e.targetType, "ric");
      break;
    default: break;
  }
  return e;
}

void refresh_demo() {
  uint8_t dm = store::ui_demo();
  if (dm == 0) return;

  unsigned long nowS = demo_now_utc();
  unsigned long sec = millis() / 1000;
  unsigned long t = sec % 18;
  bool active = (t < 12);
  bool dmrBoth = (dm == 1) && active && (t >= 6);

  static unsigned long lastKey = 0;
  unsigned long key = (sec & 0xFFFFUL) | ((unsigned long)dm << 20) |
                      (active ? 0x100000UL : 0UL) | (dmrBoth ? 0x200000UL : 0UL);
  if (key == lastKey) return;
  lastKey = key;

  MonitorData m;
  m.valid = true;
  m.demo = true;
  m.onAir = active;
  copy_str(m.enabledModes, sizeof(m.enabledModes), demo_mode_name(dm));
  copy_str(m.txFreq, sizeof(m.txFreq), "439.700 MHz");
  copy_str(m.rxFreq, sizeof(m.rxFreq), "430.700 MHz");
  m.cpu = 12.0f + (float)((sec / 3) % 6);
  m.mem = 37.4f;
  m.disk = 22.1f;
  m.temp = 46.8f;
  m.uptime = 128934UL + sec;
  m.stamp = millis();

  ActivityEntry cur;
  ActivityEntry s0, s1;
  bool has0 = false, has1 = false;

  if (active) {
    int elapsed = (int)((dm == 1) ? ((t % 6) + 3) : (t + 3));
    cur = demo_entry(dm, 0, true, nowS, elapsed);
    copy_str(m.caller, sizeof(m.caller), cur.callsign);
    copy_str(m.tg, sizeof(m.tg), cur.target);
    copy_str(m.mode, sizeof(m.mode), cur.mode);
    m.ber = cur.ber;
    m.loss = cur.loss;
    if (dm == 1) {
      cur.slot = 1;
      s0 = cur; has0 = true;
      m.ts1 = true; m.ts2 = dmrBoth;
      if (dmrBoth) {
        s1 = demo_entry(dm, 1, true, nowS, elapsed);
        s1.slot = 2;
        has1 = true;
      }
    }
  }

  // 最近 8 条记录 (始终为当前演示模式生成)
  static ActivityEntry recs[16];
  int rc = 8;
  for (int i = 0; i < rc; ++i) {
    recs[i] = demo_entry(dm, i + 1, false, nowS, 0);
  }

  {
    MuxGuard g;
    g_monitor = m;
    g_cur = cur;
    g_slot[0] = s0;
    g_slot[1] = s1;
    g_slotHas[0] = has0;
    g_slotHas[1] = has1;
    g_recCount = rc;
    for (int i = 0; i < rc; ++i) g_records[i] = recs[i];
  }
  ui::mark_dirty();
}

} // namespace

/* ------------------------------------------------------------------
 * 真实数据刷新
 * ---------------------------------------------------------------- */

/* V0.6.26: 内容比较 —— 只有数据真变了才通知 UI 重绘 (移植自 4 寸项目)。
 * 1s 活动轮询若每次 mark_dirty, 无论当前在哪一页都会每秒整屏重绘一次;
 * 整屏绘制+推屏期间无法采样触摸, 在记录页/详情页表现为点击经常落空。
 * 只在数据真变了 (新通联/指标变化/切模式) 才通知 UI 重绘。
 * 注意: MonitorData.stamp 每次刷新都不同, 必须排除, 否则判定恒为"已变化"。 */
static bool str_eq(const char* a, const char* b) { return strcmp(a, b) == 0; }
static bool feq(float a, float b) { float d = a - b; if (d < 0) d = -d; return d < 0.001f; }

/* V0.7.4: 其余数据模型的内容比较, 只有真变了才通知 UI 整屏重绘
 * (WROOM 直绘无帧缓冲, 无谓整屏重绘会表现为频闪)。 */
static bool radio_equal(const RadioData& a, const RadioData& b) {
  return a.valid == b.valid && a.duplex == b.duplex &&
         str_eq(a.hw, b.hw) && str_eq(a.callsign, b.callsign) &&
         str_eq(a.radioId, b.radioId) && str_eq(a.nxdnId, b.nxdnId) &&
         str_eq(a.rx, b.rx) && str_eq(a.tx, b.tx);
}

static bool location_equal(const LocationData& a, const LocationData& b) {
  return a.valid == b.valid && a.hasLat == b.hasLat && a.hasLon == b.hasLon &&
         str_eq(a.desc, b.desc) && a.lat == b.lat && a.lon == b.lon;
}

static bool sys_equal(const SysData& a, const SysData& b) {
  return a.valid == b.valid && str_eq(a.version, b.version) &&
         str_eq(a.hostname, b.hostname) && str_eq(a.services, b.services);
}

static bool profile_equal(const ProfileItem& a, const ProfileItem& b) {
  return a.slot == b.slot && a.empty == b.empty && str_eq(a.name, b.name) &&
         str_eq(a.modes, b.modes) && str_eq(a.callsign, b.callsign) &&
         str_eq(a.rx, b.rx) && str_eq(a.tx, b.tx) && str_eq(a.saved, b.saved);
}

static bool entry_equal(const ActivityEntry& a, const ActivityEntry& b) {
  return a.valid == b.valid &&
         str_eq(a.mode, b.mode) && str_eq(a.callsign, b.callsign) &&
         str_eq(a.target, b.target) && str_eq(a.targetType, b.targetType) &&
         str_eq(a.source, b.source) && a.slot == b.slot &&
         /* V0.7.4: 不比较 duration —— 进行中的通联 duration 每秒都在增长,
          * 会比较每 1s 触发整屏重绘造成频闪; 界面计时由 elapsed_str 本地计算并局部刷新 */
         str_eq(a.status, b.status) &&
         feq(a.loss, b.loss) && feq(a.ber, b.ber) &&
         a.startEpoch == b.startEpoch &&
         str_eq(a.timeText, b.timeText) && str_eq(a.dateText, b.dateText) &&
         str_eq(a.srcId, b.srcId) && str_eq(a.via, b.via) &&
         str_eq(a.name, b.name) && str_eq(a.country, b.country) &&
         str_eq(a.dgid, b.dgid) && str_eq(a.nac, b.nac) &&
         str_eq(a.ran, b.ran) && str_eq(a.urcall, b.urcall) &&
         str_eq(a.rpt1, b.rpt1) && str_eq(a.rpt2, b.rpt2) &&
         str_eq(a.reflector, b.reflector) && str_eq(a.module, b.module) &&
         str_eq(a.text, b.text) && feq(a.rssi, b.rssi) &&
         a.fromRf == b.fromRf;
}

static bool monitor_equal(const MonitorData& a, const MonitorData& b) {
  return a.valid == b.valid && a.onAir == b.onAir && a.demo == b.demo &&
         a.ts1 == b.ts1 && a.ts2 == b.ts2 &&
         str_eq(a.caller, b.caller) && str_eq(a.tg, b.tg) &&
         str_eq(a.mode, b.mode) && str_eq(a.txFreq, b.txFreq) &&
         str_eq(a.rxFreq, b.rxFreq) && feq(a.ber, b.ber) &&
         feq(a.loss, b.loss) && feq(a.cpu, b.cpu) && feq(a.mem, b.mem) &&
         feq(a.disk, b.disk) && feq(a.temp, b.temp) &&
         a.uptime == b.uptime && str_eq(a.enabledModes, b.enabledModes);
}

/* 监控: GET /api/activity?limit=N + (可选) GET /api/system/metrics
 * V0.6.15: withMetrics=false 时只拉活动, 用于 ~1s 高频通联检测。系统指标
 * 字段从上一帧 g_monitor 继承, 避免高频轮询每次都做两次 TLS 握手。 */
bool refresh_monitor(bool withMetrics) {
  MonitorData m;
  {
    MuxGuard g;
    m = g_monitor;             // 继承上次的指标/频率等字段 (高频轮询不重拉)
  }
  bool any = false;
  bool changed = false;      // V0.6.26: 数据是否真的变了 (决定是否通知 UI 重绘)
  PiStarBackend be = pistar::backend();

  HttpResponse r;
  /* V0.6.26 (移植自 4 寸项目 V0.8.9): 快刷只取最近 3 条 (载荷 ~1.3KB),
   * 完整刷新取 12 条。快刷是通联卡弹出的关键路径, 载荷减到 1/4 可缩短
   * 传输与 JSON 解析时间; 记录页需要的 12 条由低频完整刷新维护。
   * V0.6.18: 按识别出的后台系统选择活动端点 (三套 JSON 结构不同, 下面分支解析) */
  const bool fast = !withMetrics;
  const int limit = fast ? ACTIVITY_FAST_LIMIT : ACTIVITY_FULL_LIMIT;
  String activityPath;
  if (be == PiStarBackend::JSTAR)
    activityPath = String(PSP_JSTAR_API) + "?limit=" + String(limit) + "&names=true";
  else if (be == PiStarBackend::PISTAR_CLASSIC)
    activityPath = String(PSP_LEGACY_LASTHEARD) + "?num_transmissions=" + String(limit);
  else
    activityPath = String(PSP_PATH_ACTIVITY) + "?limit=" + String(limit);

  if (pistar::request("GET", activityPath, "", "", r) && r.code == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, r.body)) {
      any = true;
      m.valid = true;

      // config 段仅 Pi-Star OS 具备 (老版/J-Star 的 last-heard 是纯数组)
      JsonObject cfg = (be == PiStarBackend::PISTAR_OS || be == PiStarBackend::UNKNOWN)
                       ? doc["config"].as<JsonObject>() : JsonObject();
      if (!cfg.isNull()) {
        String tx = fmt_mhz(jstr(cfg, "txFrequency"));
        String rx = fmt_mhz(jstr(cfg, "rxFrequency"));
        if (tx.length()) copy_str(m.txFreq, sizeof(m.txFreq), tx + " MHz");
        if (rx.length()) copy_str(m.rxFreq, sizeof(m.rxFreq), rx + " MHz");

        // 启用的数字模式: config.modes 中值为 true 的键
        String modesOn;
        // V0.6.21: 先取局部 JsonObject, 避免对 as<JsonObject>() 临时代理取引用
        // (-Wdangling-reference); 语义与原 is<JsonObject>() 判断等价。
        JsonObject modesObj = cfg["modes"].as<JsonObject>();
        if (!modesObj.isNull()) {
          for (JsonPair kv : modesObj) {
            bool on = false;
            if (kv.value().is<bool>()) on = kv.value().as<bool>();
            else if (kv.value().is<int>()) on = kv.value().as<int>() != 0;
            if (!on) continue;
            if (modesOn.length()) modesOn += ",";
            modesOn += kv.key().c_str();
          }
        }
        copy_str(m.enabledModes, sizeof(m.enabledModes), modesOn);
      }

      // 解析活动条目 (static: RECORDS_MAX 条记录, 避免占用 TLS 任务栈)
      static ActivityEntry entries[RECORDS_MAX];
      int n = 0;
      if (be == PiStarBackend::JSTAR || be == PiStarBackend::PISTAR_CLASSIC) {
        // 老版 / J-Star: 顶层就是 last-heard JSON 数组
        JsonArray arr = doc.as<JsonArray>();
        for (JsonVariant ev : arr) {
          if (n >= RECORDS_MAX) break;
          JsonObject e = ev.as<JsonObject>();
          if (e.isNull()) continue;
          parse_lastheard_entry(e, entries[n]);
          n++;
        }
      } else {
        // Pi-Star OS: {config:{}, entries:[...]}
        JsonArray arr = doc["entries"].as<JsonArray>();
        for (JsonVariant ev : arr) {
          if (n >= RECORDS_MAX) break;
          JsonObject e = ev.as<JsonObject>();
          if (e.isNull()) continue;
          parse_entry(e, entries[n]);
          n++;
        }
      }

      ActivityEntry cur;
      ActivityEntry s0, s1;
      bool has0 = false, has1 = false;
      bool onAir = false;
      bool legacy = (be == PiStarBackend::JSTAR || be == PiStarBackend::PISTAR_CLASSIC);

      // 老版/J-Star 的 last-heard 没有 in_progress 状态, 只有开始时间。
      // 用"最新一条的开始时间距今在窗口内"推断正在通联 (NTP 已对时才有效)。
      // 这是尽力而为的推断, 无法达到 Pi-Star OS 原生状态字段的精度。
      const unsigned long LEGACY_AIR_WINDOW_MS = 12000UL;
      bool legacyAir = false;
      if (legacy && n > 0) {
        unsigned long nowUtc = (unsigned long)time(nullptr);
        unsigned long st = entries[0].startEpoch;
        if (nowUtc > 1700000000UL && st > 1700000000UL && nowUtc >= st &&
            (nowUtc - st) * 1000UL <= LEGACY_AIR_WINDOW_MS) {
          legacyAir = true;
        }
      }

      for (int i = 0; i < n; ++i) {
        bool active = legacy ? (legacyAir && i == 0)
                             : (strcmp(entries[i].status, "in_progress") == 0);
        if (active) {
          onAir = true;
          if (strcmp(entries[i].mode, "DMR") == 0) {
            if (entries[i].slot == 1) {
              s0 = entries[i]; has0 = true;
            } else if (entries[i].slot == 2) {
              s1 = entries[i]; has1 = true;
            }
          }
          if (cur.valid) continue;
          cur = entries[i];
        }
      }
      if (!onAir && n > 0) {
        // 无活动时保留最近一条用于空闲页显示 "最近通联"
        cur = entries[0];
      }

      /* V0.6.26 (移植自 4 寸项目 V0.8.9): 通联开始时打印"发射已持续多久才被检测到"
       * —— 该值 = Pi-Star 发布 in_progress 条目的延迟 + 我们的轮询间隔,
       * 是评估弹卡速度的直接指标。 */
      {
        static bool s_prevOnAir = false;
        if (onAir && !s_prevOnAir && cur.valid) {
          time_t nowT = time(nullptr);
          int age = (nowT > 0 && cur.startEpoch > 0) ? (int)(nowT - cur.startEpoch) : -1;
          LOG_PRINTF("[DATA] 通联开始: %s %s %s (发射已持续 %ds 才检测到)\n",
                     cur.callsign, cur.mode, cur.target, age);
        }
        s_prevOnAir = onAir;
      }

      /* V0.7.8: 新条目立即弹卡。实测 Pi-Star OS 对短 DMR 通联的 in_progress 只维持
       * 0.4~1s, 1s 级 TLS 轮询经常错过; 若等下一次拿到 complete 条目才处理, 就只剩
       * 记录页可见而不会弹卡。这里对“开始时间在最近 12s 内”的新条目 (无论当前是
       * in_progress 还是 complete) 都发一次弹卡通知。 */
      if (n > 0 && entries[0].valid) {
        static ActivityEntry s_lastPing;
        time_t nowT = time(nullptr);
        unsigned long st = entries[0].startEpoch;
        bool fresh = (nowT > 1700000000 && st > 1700000000 &&
                      (unsigned long)nowT >= st && (unsigned long)nowT - st <= 12UL);
        bool isNew = (st != s_lastPing.startEpoch) ||
                     !str_eq(entries[0].callsign, s_lastPing.callsign) ||
                     !str_eq(entries[0].target, s_lastPing.target) ||
                     !str_eq(entries[0].mode, s_lastPing.mode);
        if (fresh && isNew) {
          s_lastPing = entries[0];
          { MuxGuard g; g_activityPingSeq++; }
          LOG_PRINTF("[DATA] 新通联弹卡: %s %s %s (%s, 开始于 %lds 前)\n",
                     entries[0].callsign, entries[0].mode, entries[0].target,
                     entries[0].status, (long)((unsigned long)nowT - st));
        }
      }

      m.onAir = onAir;
      m.ts1 = has0;
      m.ts2 = has1;
      if (cur.valid) {
        copy_str(m.caller, sizeof(m.caller), cur.callsign);
        copy_str(m.tg, sizeof(m.tg), cur.target);
        copy_str(m.mode, sizeof(m.mode), cur.mode);
        m.ber = cur.ber;
        m.loss = cur.loss;
      }

      {
        MuxGuard g;
        changed = !monitor_equal(g_monitor, m);
        if (g_cur.valid != cur.valid || (cur.valid && !entry_equal(g_cur, cur))) changed = true;
        if (!changed) {
          const bool nh[2] = { has0, has1 };
          const ActivityEntry* ns[2] = { &s0, &s1 };
          for (int s = 0; s < 2; ++s) {
            if (g_slotHas[s] != nh[s]) { changed = true; break; }
            if (nh[s] && !entry_equal(g_slot[s], *ns[s])) { changed = true; break; }
          }
        }
        if (fast) {
          /* V0.6.26: 快刷只带 3 条 —— 若直接覆盖会把记录页截断成 3 条。
           * 改为按 startEpoch 降序把"新出现"的条目增量插入记录头部,
           * 记录页因此在 1s 内就能看到新通联, 不必等 20s 的完整刷新。 */
          for (int i = 0; i < n; ++i) {
            if (!entries[i].valid) continue;
            int pos = 0;
            while (pos < g_recCount && g_records[pos].startEpoch > entries[i].startEpoch) pos++;
            bool dup = false;
            for (int k = pos; k < g_recCount; ++k) {
              if (g_records[k].startEpoch == entries[i].startEpoch &&
                  str_eq(g_records[k].mode, entries[i].mode) &&
                  str_eq(g_records[k].callsign, entries[i].callsign)) { dup = true; break; }
            }
            if (dup) continue;
            int last = (g_recCount < RECORDS_MAX) ? g_recCount : (RECORDS_MAX - 1);
            for (int k = last; k > pos; --k) g_records[k] = g_records[k - 1];
            g_records[pos] = entries[i];
            if (g_recCount < RECORDS_MAX) g_recCount++;
            changed = true;
          }
        } else {
          if (!changed) {
            if (g_recCount != n) changed = true;
            else {
              for (int i = 0; i < n; ++i) {
                if (!entry_equal(g_records[i], entries[i])) { changed = true; break; }
              }
            }
          }
          g_recCount = n;
          for (int i = 0; i < n && i < RECORDS_MAX; ++i) g_records[i] = entries[i];
        }
        g_cur = cur;
        g_slot[0] = s0; g_slot[1] = s1;
        g_slotHas[0] = has0; g_slotHas[1] = has1;
      }
    }
  }

  // 系统指标: 仅完整刷新时拉取 (高频活动轮询跳过, 字段已从 g_monitor 继承)
  if (withMetrics) {
    HttpResponse mr;
    if (pistar::request("GET", PSP_PATH_METRICS, "", "", mr) && mr.code == 200) {
      JsonDocument doc;
      if (!deserializeJson(doc, mr.body)) {
        any = true;
        m.valid = true;
        if (doc["cpuUsage"].is<double>()) m.cpu = (float)doc["cpuUsage"].as<double>();
        if (doc["cpuTemp"].is<double>())  m.temp = (float)doc["cpuTemp"].as<double>();
        if (doc["uptime"].is<double>())   m.uptime = (unsigned long)doc["uptime"].as<double>();

        double mt = doc["memTotal"].is<double>() ? doc["memTotal"].as<double>() : 0;
        double mf = doc["memFree"].is<double>() ? doc["memFree"].as<double>() : 0;
        if (mt > 0) m.mem = (float)((mt - mf) * 100.0 / mt);

        double dt = doc["diskTotal"].is<double>() ? doc["diskTotal"].as<double>() : 0;
        double df = doc["diskFree"].is<double>() ? doc["diskFree"].as<double>() : 0;
        if (dt > 0) m.disk = (float)((dt - df) * 100.0 / dt);
      }
    }
  }

  if (!any) {
    if (monOkLogged) {
      monOkLogged = false;
      LOG_PRINTLN("[DATA] 监控数据读取失败");
    }
    return false;
  }

  m.stamp = millis();
  {
    MuxGuard g;
    /* metrics 在活动块之后才写入 m, 因此这里补判一次:
     * 活动块内未检测到变化时, 再比较一次以捕获 CPU/内存/温度等指标变化。 */
    if (!changed) changed = !monitor_equal(g_monitor, m);
    g_monitor = m;
  }
  store::set_verif(ROLE_STATUS, VERIF_OK);
  if (!monOkLogged) {
    monOkLogged = true;
    LOG_PRINTF("[DATA] 监控已更新: caller=%s target=%s mode=%s onAir=%d slot=%d/%d cpu=%.0f mem=%.0f disk=%.0f temp=%.1f up=%lu modes=%s\n",
               m.caller, m.tg, m.mode, m.onAir ? 1 : 0, m.ts1 ? 1 : 0, m.ts2 ? 1 : 0,
               m.cpu, m.mem, m.disk, m.temp, m.uptime, m.enabledModes);
  }
  /* V0.6.26: 只有数据真变了才通知 UI 重绘 (快刷每秒一次, 无谓重绘会阻塞触摸采样)。
   * V0.7.4: 慢刷 (withMetrics) 也不再无条件重绘 —— monitor_equal 已包含 metrics 字段,
   * 无变化时整屏重绘在直绘屏上是可见频闪。 */
  if (changed) ui::mark_dirty();
  return true;
}

/* ------------------------------------------------------------------
 * 电台设置 + 位置: GET /admin/api/radio/settings -> values{}
 * ---------------------------------------------------------------- */
bool refresh_radio() {
  RadioData d;
  LocationData loc;
  String rawVals[PISTAR_WRITABLE_COUNT];
  bool haveRaw = false;

  HttpResponse r;
  bool got = false;
  if (pistar::state().logged &&
      pistar::request("GET", PSP_ADM_RADIO, "", "", r) && r.code == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, r.body) && doc["values"].is<JsonObject>()) {
      JsonObject v = doc["values"].as<JsonObject>();
      got = true;
      copy_str(d.callsign, sizeof(d.callsign), jstr(v, "callsign"));
      copy_str(d.radioId, sizeof(d.radioId), jstr(v, "dmrId"));
      copy_str(d.nxdnId, sizeof(d.nxdnId), jstr(v, "nxdnId"));
      String rx = fmt_mhz(jstr(v, "rxFrequency"));
      String tx = fmt_mhz(jstr(v, "txFrequency"));
      if (rx.length()) copy_str(d.rx, sizeof(d.rx), rx + " MHz");
      if (tx.length()) copy_str(d.tx, sizeof(d.tx), tx + " MHz");
      String dup = jstr(v, "duplex");
      d.duplex = !(dup == "0" || dup == "false" || dup == "simplex");
      d.valid = true;
      store::set_verif(ROLE_RADIO, VERIF_OK);

      // 位置
      loc.valid = true;
      String desc = jstr(v, "description");
      String name = jstr(v, "location");
      if (desc.length() && name.length() && desc != name) copy_str(loc.desc, sizeof(loc.desc), name + " · " + desc);
      else if (name.length()) copy_str(loc.desc, sizeof(loc.desc), name);
      else copy_str(loc.desc, sizeof(loc.desc), desc);
      double lat = 0, lon = 0;
      if (parse_double(jstr(v, "latitude"), lat) && lat != 0) { loc.lat = lat; loc.hasLat = true; }
      if (parse_double(jstr(v, "longitude"), lon) && lon != 0) { loc.lon = lon; loc.hasLon = true; }
      store::set_verif(ROLE_LOCATION, VERIF_OK);

      for (uint8_t i = 0; i < PISTAR_WRITABLE_COUNT; ++i) {
        rawVals[i] = jstr(v, PISTAR_WRITABLE[i].keys);
      }
      haveRaw = true;
    }
  }

  // 未登录时用 /api/activity 的公开 config 兜底 (字段较少)
  if (!got) {
    HttpResponse ar;
    if (pistar::request("GET", PSP_PATH_ACTIVITY "?limit=1", "", "", ar) && ar.code == 200) {
      JsonDocument doc;
      if (!deserializeJson(doc, ar.body) && doc["config"].is<JsonObject>()) {
        JsonObject cfg = doc["config"].as<JsonObject>();
        copy_str(d.callsign, sizeof(d.callsign), jstr(cfg, "callsign"));
        String rx = fmt_mhz(jstr(cfg, "rxFrequency"));
        String tx = fmt_mhz(jstr(cfg, "txFrequency"));
        if (rx.length()) copy_str(d.rx, sizeof(d.rx), rx + " MHz");
        if (tx.length()) copy_str(d.tx, sizeof(d.tx), tx + " MHz");
        d.duplex = cfg["duplex"] | true;
        copy_str(d.hw, sizeof(d.hw), jstr(cfg, "hwInterface"));
        d.valid = true;
      }
    }
  }

  if (!d.valid) return false;
  if (d.hw[0] == '\0') {
    RadioData old = radio();
    if (old.hw[0]) copy_str(d.hw, sizeof(d.hw), old.hw);
  }

  {
    MuxGuard g;
    bool changed = !radio_equal(g_radio, d) || (loc.valid && !location_equal(g_location, loc));
    if (haveRaw) {
      for (uint8_t i = 0; i < PISTAR_WRITABLE_COUNT; ++i) {
        if (g_rawFields[i] != rawVals[i]) changed = true;
      }
    }
    g_radio = d;
    if (loc.valid) g_location = loc;
    if (haveRaw) {
      for (uint8_t i = 0; i < PISTAR_WRITABLE_COUNT; ++i) g_rawFields[i] = rawVals[i];
    }
    if (changed) ui::mark_dirty();
  }
  return true;
}

bool refresh_location() {
  return refresh_radio();
}

/* ------------------------------------------------------------------
 * 链路: /api/links/brandmeister + /api/links/tgif 的通话组列表
 * ---------------------------------------------------------------- */
bool refresh_links() {
  LinkItem items[16];
  int count = 0;
  if (!pistar::state().logged) {
    MuxGuard g;
    g_linkCount = 0;
    return false;
  }

  auto pull = [&](const char* path, const char* label) {
    HttpResponse r;
    if (!pistar::request("GET", path, "", "", r) || r.code != 200) return;
    JsonDocument doc;
    if (deserializeJson(doc, r.body)) return;
    const char* lists[2] = {"static", "dynamic"};
    for (int li = 0; li < 2; ++li) {
      JsonArray arr = doc[lists[li]].as<JsonArray>();
      for (JsonVariant ev : arr) {
        if (count >= 16) return;
        JsonObject e = ev.as<JsonObject>();
        if (e.isNull()) continue;
        LinkItem it;
        copy_str(it.name, sizeof(it.name), label);
        char buf[32];
        snprintf(buf, sizeof(buf), "%d (TS%d)", e["talkgroup"] | 0, e["slot"] | 1);
        copy_str(it.tg, sizeof(it.tg), buf);
        it.dynamic = (li == 1);
        items[count++] = it;
      }
    }
  };
  pull(PSP_PATH_LINKS_BM, "BrandMeister");
  pull(PSP_PATH_LINKS_TGIF, "TGIF");

  bool changed = false;
  {
    MuxGuard g;
    changed = (g_linkCount != count);
    for (int i = 0; i < count && !changed; ++i) {
      if (!str_eq(g_links[i].name, items[i].name) || !str_eq(g_links[i].tg, items[i].tg) ||
          g_links[i].dynamic != items[i].dynamic) changed = true;
    }
    g_linkCount = count;
    for (int i = 0; i < count; ++i) g_links[i] = items[i];
  }
  if (count > 0) store::set_verif(ROLE_LINKS, VERIF_OK);
  if (changed) ui::mark_dirty();
  return count > 0;
}

/* ------------------------------------------------------------------
 * 系统信息: /admin/api/system/info + /admin/api/supervisor/status
 * ---------------------------------------------------------------- */
/* ------------------------------------------------------------------
 * 配置方案 (Pi-Star Profiles): 一键切换数字制式
 *   GET  /admin/api/profiles 返回 active + slots[] (实时抓包确认)
 *   加载/保存后都重新 GET 回读, 不凭 HTTP 200 就认为成功。
 * ---------------------------------------------------------------- */
bool refresh_profiles() {
  if (!pistar::state().logged) {
    MuxGuard g;
    g_profileCount = 0;
    g_profileActive = 0;
    g_profilesLoaded = false;
    return false;
  }
  HttpResponse r;
  bool reqOk = pistar::request("GET", PSP_ADM_PROFILES, "", "", r);
  if (!reqOk || r.code != 200) {
    static unsigned long lastFailLog = 0;
    if (millis() - lastFailLog > 10000) {
      lastFailLog = millis();
      LOG_PRINTF("[PROFILE] 读取失败 reqOk=%d http=%d err=%s\n", reqOk ? 1 : 0, r.code, r.err.c_str());
    }
    return false;
  }
  JsonDocument doc;
  DeserializationError de = deserializeJson(doc, r.body);
  if (de) {
    LOG_PRINTF("[PROFILE] JSON 解析失败: %s (len=%u)\n", de.c_str(), (unsigned)r.body.length());
    return false;
  }

  static ProfileItem items[8];   // static: 后台任务栈空间有限
  int count = 0;
  JsonArray slots = doc["slots"].as<JsonArray>();
  for (JsonVariant sv : slots) {
    if (count >= 8) break;
    JsonObject so = sv.as<JsonObject>();
    ProfileItem it;
    it.slot = so["slot"] | (count + 1);
    it.empty = so["empty"] | true;
    copy_str(it.name, sizeof(it.name), jstr(so, "name"));
    copy_str(it.callsign, sizeof(it.callsign), jstr(so, "callsign"));
    String rx = fmt_mhz(jstr(so, "rxFrequency"));
    String tx = fmt_mhz(jstr(so, "txFrequency"));
    copy_str(it.rx, sizeof(it.rx), rx);
    copy_str(it.tx, sizeof(it.tx), tx);

    String modes;
    JsonArray ma = so["modes"].as<JsonArray>();
    for (JsonVariant mv : ma) {
      const char* ms = mv.as<const char*>();
      if (!ms || !ms[0]) continue;
      if (modes.length()) modes += ",";
      modes += ms;
    }
    copy_str(it.modes, sizeof(it.modes), modes);

    String saved = jstr(so, "saved");
    unsigned long ep = 0;
    if (saved.length() && parse_iso_utc(saved.c_str(), ep)) {
      char tbuf[12], dbuf[12], out[24];
      fmt_local(ep, tbuf, sizeof(tbuf), dbuf, sizeof(dbuf));
      snprintf(out, sizeof(out), "%s %.5s", dbuf, tbuf);   // MM-DD HH:MM
      strncpy(it.saved, out, sizeof(it.saved) - 1);
    }
    if (it.empty) it.name[0] = '\0';
    items[count++] = it;
  }
  int active = doc["active"] | 0;
  {
    MuxGuard g;
    bool changed = (g_profileCount != count || g_profileActive != active);
    for (int i = 0; i < count && !changed; ++i) {
      if (!profile_equal(g_profiles[i], items[i])) changed = true;
    }
    for (int i = 0; i < count; ++i) g_profiles[i] = items[i];
    g_profileCount = count;
    g_profileActive = active;
    g_profilesLoaded = true;
    if (changed) ui::mark_dirty();
  }
  // 仅在数量/活动方案变化时打一行日志, 便于串口核对读取与切换结果
  static int lastCount = -1, lastActive = -1;
  if (count != lastCount || active != lastActive) {
    lastCount = count;
    lastActive = active;
    LOG_PRINTF("[PROFILE] 配置方案 %d 个, 当前活动 S%d:", count, active);
    for (int i = 0; i < count; ++i) LOG_PRINTF(" S%d=%s[%s]", items[i].slot, items[i].name, items[i].modes);
    LOG_PRINTLN("");
  }
  return true;
}

int profile_count() {
  MuxGuard g;
  return g_profileCount;
}

ProfileItem profile(int i) {
  MuxGuard g;
  ProfileItem out = ProfileItem();   // V0.6.21: 值初始化, 越界时避免未定义行为
  if (i >= 0 && i < g_profileCount) out = g_profiles[i];
  return out;
}

bool profiles_loaded() {
  MuxGuard g;
  return g_profilesLoaded;
}

int profile_active() {
  MuxGuard g;
  return g_profileActive;
}

/* 从响应体里取 errors[0] (官方前端对 load/save 失败的判定) */
static bool profile_resp_error(const String& body, String& msg) {
  JsonDocument doc;
  if (deserializeJson(doc, body)) return false;
  JsonArray errs = doc["errors"].as<JsonArray>();
  if (errs.isNull() || errs.size() == 0) return false;
  String first;
  for (JsonVariant ev : errs) {
    if (ev.is<const char*>()) { first = ev.as<const char*>(); break; }
  }
  msg = first.length() ? first : String("服务端返回错误");
  return true;
}

bool load_profile(int slot, String& msg) {
  if (!pistar::state().logged) { msg = "请先登录 Pi-Star 后台"; return false; }
  char path[64];
  snprintf(path, sizeof(path), PSP_ADM_PROFILE_LOAD, slot);
  HttpResponse r;
  bool ok = pistar::request("POST", path, "", "", r);
  LOG_PRINTF("[PROFILE] load S%d http=%d ok=%d\n", slot, r.code, ok ? 1 : 0);

  // 2xx: 先检查服务端是否返回 errors[]; 4xx: 明确拒绝, 直接报错
  if (ok && r.code >= 200 && r.code < 300) {
    String em;
    if (profile_resp_error(r.body, em)) { msg = "加载失败: " + em; return false; }
  } else if (ok && r.code >= 400 && r.code < 500) {
    String em;
    if (profile_resp_error(r.body, em)) { msg = "加载失败: " + em; return false; }
    msg = String("加载失败 (HTTP ") + String((int)r.code) + ")";
    return false;
  }
  /*
   * 加载方案会让 Pi-Star 重启服务, POST 响应可能超出客户端超时
   * (实机: 服务端已成功切换, 但连接超时返回 code=0)。
   * 因此 2xx 或连接中断/5xx 时, 都以回读 GET /admin/api/profiles 的
   * active 槽位作为最终判据, 而不是仅凭 POST 的即时响应下结论。
   */
  bool verified = false;
  for (int attempt = 0; attempt < 5; ++attempt) {
    if (attempt == 0) delay(600); else delay(1200);
    if (refresh_profiles() && profile_active() == slot) { verified = true; break; }
  }
  if (!verified) {
    if (!ok || r.code <= 0) msg = "加载请求超时, 请稍后点 刷新方案 查看";
    else if (r.code >= 200 && r.code < 300) msg = "已提交, 但回读的活动方案不一致";
    else msg = String("加载失败 (HTTP ") + String((int)r.code) + ")";
    return false;
  }
  msg = String("已加载 S") + String(slot) + " 方案 · 服务重启中";
  return true;
}

bool save_profile(int slot, const char* name, String& msg) {
  if (!pistar::state().logged) { msg = "请先登录 Pi-Star 后台"; return false; }
  String nm = (name && name[0]) ? String(name) : (String("方案") + String(slot));

  String esc;
  esc.reserve(nm.length() + 4);
  for (size_t i = 0; i < nm.length(); ++i) {
    char c = nm[i];
    if (c == '"' || c == '\\') { esc += '\\'; esc += c; }
    else if ((unsigned char)c < 0x20) continue;
    else esc += c;
  }
  String body = String("{\"name\":\"") + esc + "\"}";
  char path[64];
  snprintf(path, sizeof(path), PSP_ADM_PROFILE_SAVE, slot);
  HttpResponse r;
  bool ok = pistar::request("POST", path, body, "application/json", r);
  LOG_PRINTF("[PROFILE] save S%d http=%d\n", slot, r.code);
  if (!ok || r.code < 200 || r.code >= 300) {
    msg = String("保存失败 (HTTP ") + String((int)r.code) + ")";
    return false;
  }
  String em;
  if (profile_resp_error(r.body, em)) { msg = "保存失败: " + em; return false; }

  // 回读校验: 槽位非空且名称与写入一致
  if (!refresh_profiles()) { msg = "已提交, 但回读方案失败"; return false; }
  int n = profile_count();
  for (int i = 0; i < n; ++i) {
    ProfileItem it = profile(i);
    if (it.slot == slot && !it.empty && strcmp(it.name, nm.c_str()) == 0) {
      msg = String("已保存当前设置到 S") + String(slot) + " " + nm;
      return true;
    }
  }
  msg = "已提交, 但回读的方案名称不一致";
  return false;
}

bool refresh_system() {
  SysData s = system();
  bool any = false;

  if (pistar::state().logged) {
    HttpResponse r;
    if (pistar::request("GET", PSP_ADM_SYSINFO, "", "", r) && r.code == 200) {
      JsonDocument doc;
      if (!deserializeJson(doc, r.body)) {
        any = true;
        JsonObject obj = doc.as<JsonObject>();
        String ver = jstr(obj, "osVersion");
        if (ver.length() == 0) ver = jstr(obj, "osName");
        if (ver.length()) copy_str(s.version, sizeof(s.version), ver);
        String hn = jstr(obj, "hostname");
        if (hn.length()) copy_str(s.hostname, sizeof(s.hostname), hn);

        String svc;
        HttpResponse sr;
        if (pistar::request("GET", PSP_ADM_SUPERVISOR, "", "", sr) && sr.code == 200) {
          JsonDocument sd;
          if (!deserializeJson(sd, sr.body) && sd.is<JsonObject>()) {
            for (JsonPair kv : sd.as<JsonObject>()) {
              if (svc.length()) svc += " · ";
              String val = kv.value().is<const char*>() ? String(kv.value().as<const char*>()) : "";
              svc += kv.key().c_str();
              svc += " ";
              svc += val;
            }
          }
        }
        copy_str(s.services, sizeof(s.services), svc);
        s.valid = true;
        store::set_verif(ROLE_SYSTEM, VERIF_OK);
      }
    }
  }

  if (!any && !s.valid) return false;
  {
    MuxGuard g;
    bool changed = !sys_equal(g_system, s);
    g_system = s;
    if (changed) ui::mark_dirty();
  }
  return s.valid;
}


/* ------------------------------------------------------------------
 * 软件包更新 (V0.5.4)
 *   POST /admin/api/updates/packages   启动更新 (官方 updates.js: 任何 2xx 即已提交)
 *   GET  /admin/api/updates/status     轮询 {status, operation, output}
 *     status = "running" 进行中; "complete" 完成; 其它 (error) 失败
 *   409 = 已有任务在运行, 官方前端会改为跟随查询该任务状态。
 *   全程在后台任务执行, UI 只读取 update_info() 快照并显示进度。
 * ------------------------------------------------------------------ */
static String upd_op_title(const String& op) {
  if (op == "packages")    return "软件包更新";
  if (op == "check")       return "检查更新";
  if (op == "pistar")      return "系统升级";
  if (op == "rollback")    return "系统回滚";
  if (op == "firmware")    return "固件更新";
  if (op.length())         return op;
  return "更新任务";
}

/* 把 UTF-8 字符串按字符边界安全拷贝进定长缓冲 */
static void copy_utf8(char* dst, size_t cap, const String& src) {
  if (!cap) return;
  size_t n = src.length();
  if (n > cap - 1) {
    n = cap - 1;
    while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) --n;
  }
  memcpy(dst, src.c_str(), n);
  dst[n] = '\0';
}

/* 取多行文本最后一个非空行 (并截到 ≤ cap-1 字节且不截断 UTF-8 字符) */
static void upd_last_line(const char* text, char* dst, size_t cap) {
  if (!dst || cap == 0) return;
  dst[0] = '\0';
  if (!text || !text[0]) return;
  const char* end = text + strlen(text);
  while (end > text && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t')) --end;
  const char* start = end;
  while (start > text && start[-1] != '\n' && start[-1] != '\r') --start;
  while (start < end && (*start == ' ' || *start == '\t')) ++start;
  size_t len = (size_t)(end - start);
  if (len > cap - 1) {
    len = cap - 1;
    while (len > 0 && ((unsigned char)start[len] & 0xC0) == 0x80) --len;
  }
  for (size_t i = 0; i < len; ++i) {
    unsigned char c = (unsigned char)start[i];
    dst[i] = (c < 0x20) ? ' ' : (char)c;
  }
  dst[len] = '\0';
}

static void update_finish(bool ok, const String& summary, const String& operation) {
  {
    MuxGuard g;
    g_upd.running = false;
    g_upd.req = false;
    g_upd.done = true;
    g_upd.ok = ok;
    g_upd.ownStart = false;
    g_upd.sawOwn = false;
    g_upd.finishedMs = millis();
    g_upd.resultSeq++;
    if (operation.length()) {
      g_upd.operation = operation;
      g_upd.title = upd_op_title(operation);
    }
    g_upd.detail = summary;
  }
  LOG_PRINTF("[UPD] 结束: %s (ok=%d)\n", summary.c_str(), ok ? 1 : 0);
  ui::mark_dirty();
}

/* ------------------------------------------------------------------
 * V0.6.19: 老版 Pi-Star 4.x / J-Star 软件包更新 (未实机验证)
 * ------------------------------------------------------------------
 * 依据 AndyTaylorTweet/Pi-Star_DV_Dash admin/update.php 源码实现:
 *   1) GET  /admin/update.php            -> 取 PHPSESSID cookie + 可选 csrf_token
 *      (2026-04-25 之后的版本表单带 csrf_token, 之前的旧镜像没有)
 *   2) POST /admin/update.php            -> body: confirm_update=1[&csrf_token=xxx]
 *      触发 sudo pistar-update 后台执行; 2xx 即视为已提交
 *   3) GET  /admin/update.php?ajax       -> 增量日志片段 (nl2br HTML), 轮询显示进度
 * 完成判定: 该端点没有 JSON 状态字段, 只能用日志关键词做启发式判断 + 20 分钟超时
 * 兜底。J-Star/WPSD 同族机制推断 (其 update.php 存在但未取到正文)。
 *
 * 会话 cookie 与 csrf_token 是本任务内的局部状态 (数据任务单线程串行, 无并发)。
 * ---------------------------------------------------------------- */
static void update_service_legacy(unsigned long now) {
  static String s_cookie;      // PHPSESSID=xxx (跨 GET/POST/ajax 保持 update_offset)
  static bool   s_posted = false;
  static String s_logTail;     // 累积日志末行

  bool doStart = false;
  {
    MuxGuard g;
    if (g_upd.req) {
      g_upd.req = false;
      g_upd.running = true;
      g_upd.done = false;
      g_upd.ok = false;
      g_upd.startMs = now;
      g_upd.postAt = now;
      g_upd.lastPollMs = now;
      g_upd.operation = "packages";
      g_upd.title = "软件包更新";
      g_upd.detail = "准备更新…";
      doStart = true;
    }
  }
  if (doStart) {
    s_cookie = "";
    s_posted = false;
    s_logTail = "";
  }

  bool running;
  unsigned long startMs, postAt;
  {
    MuxGuard g;
    running = g_upd.running;
    startMs = g_upd.startMs;
    postAt = g_upd.postAt;
  }
  if (!running) return;

  // 步骤 1+2: 取 cookie/token 并 POST 触发 (只做一次)
  if (!s_posted) {
    // GET 表单: 建立会话并取 csrf_token (新版有, 旧版无 —— 兼容两者)
    HttpResponse form;
    pistar::legacy_request("GET", PSP_LEGACY_UPDATE, "", "", s_cookie, form);
    if (form.code == 200) {
      // 从 Set-Cookie 提取 PHPSESSID (CSRF 与 update_offset 都依赖同一会话)
      String phpsess = httpmini::extractCookieValue(form.setCookie, "PHPSESSID");
      if (phpsess.length()) s_cookie = phpsess;
    }

    // 构造 POST body: confirm_update=1[&csrf_token=xxx]
    // 解析不依赖 HTML 属性顺序: 先定位 csrf_token 出现处, 在其附近 (±96 字节) 找 value="..."
    String csrf;
    if (form.code == 200) {
      int p = form.body.indexOf("csrf_token");
      if (p >= 0) {
        int lo = p > 96 ? p - 96 : 0;
        int hi = p + 96 < (int)form.body.length() ? p + 96 : form.body.length();
        String near = form.body.substring(lo, hi);
        int q = near.indexOf("value=\"");
        if (q >= 0) {
          int e = near.indexOf('"', q + 7);
          if (e > q) csrf = near.substring(q + 7, e);
        }
      }
    }
    String body = "confirm_update=1";
    if (csrf.length() == 64) { body += "&csrf_token=" + csrf; }
    LOG_PRINTF("[UPD] legacy POST %s (csrf=%d, cookie=%d)\n", PSP_LEGACY_UPDATE,
               csrf.length() ? 1 : 0, s_cookie.length() ? 1 : 0);

    HttpResponse r;
    bool ok = pistar::legacy_request("POST", PSP_LEGACY_UPDATE, body,
                                     "application/x-www-form-urlencoded", s_cookie, r);
    if (!ok || (r.code >= 200 && r.code < 300)) {
      s_posted = true;
      { MuxGuard g; g_upd.lastPollMs = now; g_upd.detail = "更新已提交, 等待完成…"; }
      LOG_PRINTF("[UPD] legacy 更新已提交 http=%d\n", r.code);
    } else if (r.code == 303 || r.code == 302) {
      // 新版缺 csrf_token 时 csrf.php 会 303 回表单 -> 明确报错, 不空等
      update_finish(false, "更新被拒绝: 会话/CSRF 校验失败 (HTTP 303)", "packages");
      return;
    } else if (r.code == 403) {
      update_finish(false, "更新被拒绝: CSRF 校验失败 (HTTP 403)", "packages");
      return;
    } else {
      String msg = String("更新启动失败 (HTTP ") + String(r.code) + ")";
      if (r.code == 401) msg = "更新启动失败: 老版后台 Basic Auth 认证失败, 请核对 pistar_credentials.h 固化凭据";
      else if (r.code == 0) msg = "更新启动失败: 无法连接后台";
      update_finish(false, msg, "packages");
      return;
    }
  }

  // 步骤 3: 轮询增量日志 (?ajax), 累积末行到 detail
  {
    MuxGuard g;
    if (now - g_upd.lastPollMs < 2000) return;
    g_upd.lastPollMs = now;
  }
  HttpResponse lg;
  bool ok = pistar::legacy_request("GET", PSP_LEGACY_UPDATE "?ajax", "", "", s_cookie, lg);
  if (ok && lg.code == 200 && lg.body.length()) {
    // 日志是 nl2br 后的 HTML 片段, 去掉 <br /> 取最后一行
    String txt = lg.body;
    txt.replace("<br />", "\n");
    txt.replace("<br/>", "\n");
    txt.replace("<br>", "\n");
    char line[96];
    upd_last_line(txt.c_str(), line, sizeof(line));
    s_logTail = line;
    { MuxGuard g; g_upd.detail = s_logTail; }
    ui::mark_dirty();

    // 启发式完成判定 (该端点无状态字段, 强关键词 + 未实机验证):
    // 失败: pistar-update 回滚/失败行; 成功: 明确的整句收尾 (避免 "Updating..."
    // 中途的 "done" 字样误判)。宁可让任务靠超时兜底, 也不提前误报完成。
    String low = txt; low.toLowerCase();
    bool fail = low.indexOf("not successfull") >= 0 || low.indexOf("reverting") >= 0 ||
                low.indexOf("更新失败") >= 0 || low.indexOf("update failed") >= 0;
    bool done = low.indexOf("updates were successful") >= 0 ||
                low.indexOf("update complete") >= 0 ||
                low.indexOf("更新过程已完成") >= 0 ||
                low.indexOf("更新完成") >= 0;
    if (fail) {
      update_finish(false, String("软件包更新失败: ") + s_logTail, "packages");
      return;
    }
    if (done) {
      update_finish(true, "软件包更新完成", "packages");
      g_stale = true;   // 更新完成后刷新全部数据
      return;
    }
  }

  // 超时兜底 (20 分钟, 与 OS 分支一致)。老版端点无状态字段, 收尾关键词未必命中,
  // 超时后按"已提交"处理而非硬失败 —— 更新在设备后台可能已成功, 只是无法确认。
  if (now - startMs > 20UL * 60UL * 1000UL) {
    update_finish(true, "更新已提交超 20 分钟, 请到后台确认结果", "packages");
    g_stale = true;
  }
  (void)postAt;
}

static void update_service(unsigned long now) {
  // V0.6.19: 老版/J-Star 的更新走 PHP 表单 + Basic Auth, 与 Pi-Star OS 的 JSON API 不同
  PiStarBackend be = pistar::backend();
  if (be == PiStarBackend::PISTAR_CLASSIC || be == PiStarBackend::JSTAR) {
    update_service_legacy(now);
    return;
  }
  bool doPost = false;
  {
    MuxGuard g;
    if (g_upd.req) {
      g_upd.req = false;
      g_upd.running = true;
      g_upd.done = false;
      g_upd.ok = false;
      g_upd.ownStart = true;
      g_upd.sawOwn = false;
      g_upd.startMs = now;
      g_upd.postAt = now;
      g_upd.lastPollMs = now;
      g_upd.operation = "packages";
      g_upd.title = "软件包更新";
      g_upd.detail = "";
      doPost = true;
    }
  }

  bool running, ownStart, sawOwn;
  unsigned long lastPoll, startMs, postAt;
  {
    MuxGuard g;
    running  = g_upd.running;
    ownStart = g_upd.ownStart;
    sawOwn   = g_upd.sawOwn;
    lastPoll = g_upd.lastPollMs;
    startMs  = g_upd.startMs;
    postAt   = g_upd.postAt;
  }
  if (!running) return;

  if (!pistar::state().logged) {
    // 登录会话丢失: 若尚未确认任务启动, 8 秒后判定未启动; 已启动的任务保持等待 (登录恢复/超时兜底)
    if (ownStart && !sawOwn && now - postAt > 8000) {
      update_finish(false, "未登录 Pi-Star 后台, 更新未启动", "packages");
    }
    return;
  }

  if (doPost) {
    HttpResponse r;
    bool ok = pistar::request("POST", PSP_ADM_UPDATES_PKG, "", "", r);
    LOG_PRINTF("[UPD] POST %s -> http=%d ok=%d\n", PSP_ADM_UPDATES_PKG, r.code, ok ? 1 : 0);
    if (ok && r.code >= 200 && r.code < 300) {
      lastPoll = now;                     // 1.5s 后再查状态, 避免读到上一任务的残留结果
    } else if (ok && r.code == 409) {
      // 已有任务在运行: 与官方前端一致, 改为跟随查询该任务状态
      ownStart = false;
      sawOwn = true;
      lastPoll = now - 2000;              // 立即查询
      MuxGuard g;
      g_upd.ownStart = false;
      g_upd.sawOwn = true;
      g_upd.lastPollMs = lastPoll;
      LOG_PRINTLN("[UPD] 已有更新任务在运行 (HTTP 409), 跟随查询状态");
    } else {
      String msg = String("更新启动失败 (HTTP ") + String((int)r.code) + ")";
      if (r.code == 401) msg = "更新启动失败: 请重新登录 Pi-Star 后台";
      else if (r.code == 403) msg = "更新启动失败: 请求被拒绝 (CSRF)";
      else if (r.code == 0) msg = "更新启动失败: 无法连接 Pi-Star";
      update_finish(false, msg, "packages");
      return;
    }
    if (r.code >= 200 && r.code < 300) {
      MuxGuard g;
      g_upd.lastPollMs = lastPoll;
    }
  }

  if (now - startMs > 20UL * 60UL * 1000UL) {
    update_finish(false, "等待更新完成超时 (20 分钟)", "");
    return;
  }
  if (now - lastPoll < 1500) return;
  {
    MuxGuard g;
    g_upd.lastPollMs = now;
  }

  HttpResponse r;
  bool ok = pistar::request("GET", PSP_ADM_UPDATES_STATUS, "", "", r);
  if (!ok || r.code != 200) {
    // 更新时服务可能短暂重启/网络抖动: 不中断, 继续轮询 (超时兜底)
    static unsigned long lastErrLog = 0;
    if (now - lastErrLog > 10000) {
      lastErrLog = now;
      LOG_PRINTF("[UPD] 状态查询失败 ok=%d http=%d err=%s\n", ok ? 1 : 0, r.code, r.err.c_str());
    }
    return;
  }

  JsonDocument filter;
  filter["status"] = true;
  filter["operation"] = true;
  filter["output"] = true;
  JsonDocument doc;
  DeserializationError de = deserializeJson(doc, r.body, DeserializationOption::Filter(filter));
  if (de) {
    LOG_PRINTF("[UPD] 状态 JSON 解析失败: %s (len=%u)\n", de.c_str(), (unsigned)r.body.length());
    return;
  }

  JsonObject root = doc.as<JsonObject>();
  String status = jstr(root, "status");
  String op = jstr(root, "operation");
  String output = jstr(root, "output");
  char line[56];
  upd_last_line(output.c_str(), line, sizeof(line));

  // 本机 POST 成功后的第一次有效状态必须是 packages (或另一个正在运行的任务);
  // 若仍是旧任务残留的 complete/error, 忽略并继续等, 超过 10 秒才判定未启动。
  if (ownStart && !sawOwn) {
    if (op == "packages") {
      sawOwn = true;
      MuxGuard g;
      g_upd.sawOwn = true;
    } else if (status == "running") {
      ownStart = false;
      sawOwn = true;
      MuxGuard g;
      g_upd.ownStart = false;
      g_upd.sawOwn = true;
    } else {
      if (now - postAt > 10000) update_finish(false, "未检测到软件包更新任务启动", op);
      return;
    }
  }

  String title = upd_op_title(op);
  if (status == "running") {
    MuxGuard g;
    g_upd.operation = op;
    g_upd.title = title;
    g_upd.detail = line;
    if (op.length() && op != "packages") g_upd.ownStart = false;
  } else {
    bool okStatus = (status == "complete");
    if (op == "packages") {
      String msg;
      if (okStatus) {
        msg = "软件包更新完成";
      } else {
        msg = "软件包更新失败";
        if (line[0]) { msg += ": "; msg += line; }
      }
      update_finish(okStatus, msg, op);
      if (okStatus) g_stale = true;   // 更新完成后刷新全部数据
    } else {
      String msg = String("另一任务(") + title + ")" + (okStatus ? "已完成" : "失败") +
                   ", 未执行软件包更新";
      update_finish(false, msg, op);
    }
  }
  ui::mark_dirty();
}

UpdateInfo update_info() {
  MuxGuard g;
  UpdateInfo out;
  out.running = g_upd.running || g_upd.req;
  out.hasResult = g_upd.done && !out.running;
  out.ok = g_upd.ok;
  out.resultSeq = g_upd.resultSeq;
  if (g_upd.running && g_upd.startMs) out.elapsedSec = (millis() - g_upd.startMs) / 1000;
  out.finishedAt = g_upd.finishedMs;
  copy_utf8(out.operation, sizeof(out.operation), g_upd.operation);
  copy_utf8(out.title, sizeof(out.title), g_upd.title);
  copy_utf8(out.detail, sizeof(out.detail), g_upd.detail);
  return out;
}

bool request_package_update(String& msg) {
  if (!wifi::connected()) { msg = "请先连接 Wi-Fi"; return false; }
  // V0.6.19: 老版/J-Star 走 HTTP Basic Auth (凭据即后台账号密码), 无会话登录概念
  {
    PiStarBackend be = pistar::backend();
    bool legacy = (be == PiStarBackend::PISTAR_CLASSIC || be == PiStarBackend::JSTAR);
    if (!legacy && !pistar::state().logged) {
      msg = "请先登录 Pi-Star 后台";
      return false;
    }
  }
  MuxGuard g;
  if (g_upd.req || g_upd.running) {
    msg = "更新任务正在进行, 请稍候";
    return false;
  }
  g_upd.req = true;
  g_upd.running = false;
  g_upd.done = false;
  g_upd.ok = false;
  g_upd.ownStart = true;
  g_upd.sawOwn = false;
  g_upd.startMs = millis();
  g_upd.postAt = millis();
  g_upd.operation = "packages";
  g_upd.title = "软件包更新";
  g_upd.detail = "";
  msg = "已提交软件包更新请求…";
  LOG_PRINTLN("[UPD] 用户请求更新软件包");
  return true;
}

void refresh_all() {
  refresh_monitor();
  refresh_radio();
  refresh_links();
  refresh_profiles();
  refresh_system();
}

/* ------------------------------------------------------------------
 * 后台循环: 演示模式走本地模拟, 否则按周期拉取真实数据
 * ---------------------------------------------------------------- */
void loop() {
  bool demo = store::ui_demo() != 0;
  // 演示模式不依赖 Wi-Fi (无网络也能展示界面与多模式效果)
  if (!wifi::connected() && !demo) return;
  if (pistar::state().busy) return;

  unsigned long now = millis();

  /* V0.6.26: 失败退避与辅助刷新分步的状态 (声明在 g_stale 之前, 供其重置) */
  static uint8_t monFail = 0;
  static uint8_t auxStage = 0;
  static unsigned long auxNext = 0;

  // 软件包更新任务状态机 (提交 POST / 轮询 status), 独立于常规刷新
  update_service(now);

  if (g_stale) {
    g_stale = false;
    lastFast = now;
    lastSlow = now;
    monFail = 0;
    auxStage = 0;
    if (demo) {
      refresh_demo();
    } else {
      refresh_monitor();
      refresh_radio();
      refresh_system();
      refresh_links();
    }
    if (pistar::state().logged) refresh_profiles();
    return;
  }

  if (demo) {
    refresh_demo();
    if (now - lastSlow >= 20000) {
      lastSlow = now;
      // 演示模式下若已登录, 系统/电台页仍显示真实 Pi-Star 信息
      if (pistar::state().logged) {
        refresh_system();
        refresh_radio();
        refresh_profiles();
      }
    }
    return;
  }

  /* 登录状态由未登录变为已登录时, 立即补拉一次需要认证的数据 */
  static bool hadLogin = false;
  bool logged = pistar::state().logged;
  if (logged && !hadLogin) g_stale = true;
  hadLogin = logged;

  /* V0.6.26 (移植自 4 寸项目 V0.7.3 / V0.8.9): 失败退避 + 慢刷拆分
   *  - 连续失败时把活动轮询间隔逐步拉到 2/5/10/20s, 避免 Pi-Star 重启/离线期间
   *    每 1s 反复发起 TLS 握手加重两端负担; 成功后立刻恢复 1s。
   *    退避按失败次数分档 (单次瞬时失败只退到 2s), 避免一次抖动就让通联卡迟到数秒。
   *  - 完整刷新只拉 activity+metrics, system/radio/profiles 拆到后续 1.2s 间隔分步执行,
   *    避免一轮 4 个 HTTPS 连发。
   *  - 慢刷与快刷同拍时不再重复拉一次 /api/activity。 */

  auto trackMonitor = [&](bool ok) {
    if (ok) {
      if (monFail) {
        LOG_PRINTF("[DATA] 监控恢复 (此前连续失败 %u 次)\n", (unsigned)monFail);
        monFail = 0;
      }
    } else if (monFail < 250) {
      monFail++;
    }
  };

  /* V0.6.15: 活动检测高频轮询 (~1s) —— 只拉 /api/activity, 单次 TLS 握手。
   * 这是通联弹窗/音频订阅的关键路径: 手台短 PTT(1-3s) 若落在 5s 轮询间隙
   * 会被完全漏检 (m.onAir 始终为 false, 弹窗不弹)。活动与系统指标解耦后,
   * 高频只付一次轻量请求, CPU/温度等指标由下方低频完整刷新维护。 */
  if (now - lastSlow >= 20000) {
    lastSlow = now;
    lastFast = now;                        // 与慢刷同拍, 不再重复拉一次 /api/activity
    trackMonitor(refresh_monitor(true));   // 低频完整刷新 (活动 + metrics)
    auxStage = 1;                          // 其余接口分步刷新
    auxNext = now + 1200;
  } else {
    unsigned long fastGap = ACTIVITY_POLL_MS;
    if (monFail >= 4)      fastGap = 20000;
    else if (monFail == 3) fastGap = 10000;
    else if (monFail == 2) fastGap = 5000;
    else if (monFail == 1) fastGap = 2000;
    if (now - lastFast >= fastGap) {
      lastFast = now;
      trackMonitor(refresh_monitor(false));   // 只拉活动, 继承上次的 metrics 字段
    }
  }

  /* 辅助刷新分步执行: 每 1.2s 只发一个请求 (system, 之后 radio, 最后 profiles) */
  if (auxStage && now >= auxNext) {
    if (auxStage == 1) {
      refresh_system();
      auxNext = now + 1200;
      auxStage = 2;
    } else if (auxStage == 2) {
      refresh_radio();
      auxNext = now + 1200;
      auxStage = 3;
    } else {
      if (logged) refresh_profiles();
      auxStage = 0;
    }
  }
}

/* V0.6.17: 数据任务最后一次心跳时刻 (供 UI 任务看门狗检测) */
unsigned long data_beat_ms() { return g_dataBeatMs; }

/* V0.7.8: 新通联通知序号 (UI 用来立即弹出通联卡) */
unsigned long activity_ping_seq() {
  MuxGuard g;
  return g_activityPingSeq;
}

/* ------------------------------------------------------------------
 * 取可写字段当前值 (纯内存读取, 不发网络请求)
 * ---------------------------------------------------------------- */
bool field_value(uint8_t writableIndex, String& out) {
  if (writableIndex >= PISTAR_WRITABLE_COUNT) return false;
  const pistar_writable_t& w = PISTAR_WRITABLE[writableIndex];

  if (strcmp(w.keys, "hwInterface") == 0) {
    RadioData r = radio();
    if (r.hw[0]) { out = r.hw; return true; }
    return false;
  }

  String raw;
  {
    MuxGuard g;
    raw = g_rawFields[writableIndex];
  }
  if (raw.length() == 0) return false;

  if (strcmp(w.type, "freq") == 0) {
    String mhz = fmt_mhz(raw);
    if (mhz.length() == 0) return false;
    out = mhz;
    return true;
  }
  out = raw;
  return true;
}

/* 后台数据任务 (core 0): 所有 HTTPS 往返都在这里完成,
 * UI 任务 (Arduino loop, core 1) 只做渲染与触摸。 */
void start_task() {
  static bool s_taskStarted = false;
  if (s_taskStarted) return;
  s_taskStarted = true;
  BaseType_t ok = xTaskCreatePinnedToCore([](void*) {
    for (;;) {
      /* V0.6.17: 连接/登录状态机 (含 HTTPS 探测) 与本任务的数据刷新共用
       * 同一个 httpMux, 放到本任务后所有网络请求串行执行, UI 任务不再被
       * portMAX_DELAY 锁等待阻塞。pistar::loop 有自身周期节制 (探测 15s/
       * 登录失败 30s 重试), 不会挤占数据刷新。 */
      pistar::loop();
      loop();
      g_dataBeatMs = millis();     // 心跳: 本轮完整走完才推进
      vTaskDelay(pdMS_TO_TICKS(20));
    }
  }, "pistar_data", 14336, nullptr, 1, nullptr, 0);
  LOG_PRINTF("[DATA] 后台数据任务: %s\n", ok == pdPASS ? "已启动 (core 0, 14KB 栈, 含连接探测)" : "创建失败");
}

} // namespace appdata
