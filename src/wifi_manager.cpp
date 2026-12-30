#include "wifi_manager.h"

#include <WiFi.h>
#include <ESPmDNS.h>

#include "config_store.h"
#include "log.h"
#include "project_config.h"
#include "wifi_presets.h"

namespace {

String apName;
bool   apRunning = false;
unsigned long lastReconnect = 0;
bool   mdnsStarted = false;
int    scanCount = 0;

/* 扫描结果缓存 */
struct ScanEntry { String ssid; int rssi; bool open; };
ScanEntry scanCache[WIFI_SCAN_MAX];

/* 候选凭据: NVS 中用户保存的优先, 其次固件预置热点 */
struct Cand { String ssid; String pass; bool fromNvs; };

/* V0.6.26: 配网热点改用固定 SSID (SETUP_AP_SSID)。
 * 原实现追加 efuse MAC 后 4 位做区分, 现按需求改为固定名称 "Pi-star Terminal"。
 * 注意: 同场多台终端会因 SSID 相同而无法区分, 需要区分时请改回带后缀的方案。 */
String make_ap_name() {
  return String(SETUP_AP_SSID);
}

void start_mdns() {
  if (mdnsStarted) return;
  if (MDNS.begin("pistar-terminal")) {
    MDNS.addService("http", "tcp", WEB_SERVER_PORT);
    mdnsStarted = true;
    LOG_PRINTLN("[MDNS] pistar-terminal.local");
  }
}

/* 把 Wi-Fi 状态码翻译成人话, 便于直接从串口判断失败原因 */
const char* status_text(wl_status_t s) {
  switch (s) {
    case WL_IDLE_STATUS:      return "空闲";
    case WL_NO_SSID_AVAIL:    return "找不到该 SSID";
    case WL_CONNECT_FAILED:   return "连接失败(密码可能不正确)";
    case WL_CONNECTION_LOST:  return "连接中断";
    case WL_DISCONNECTED:     return "已断开";
    case WL_CONNECTED:        return "已连接";
    default:                  return "未知状态";
  }
}

/* 组装候选列表 (NVS 在前, 预置热点在后, 按 SSID 去重) */
int build_candidates(Cand* out, int max) {
  int n = 0;
  String s, p;
  if (store::load_wifi(s, p) && s.length() > 0) {
    out[n].ssid = s; out[n].pass = p; out[n].fromNvs = true;
    ++n;
  }
  for (uint8_t i = 0; i < WIFI_PRESET_COUNT && n < max; ++i) {
    bool dup = false;
    for (int k = 0; k < n; ++k) {
      if (out[k].ssid == WIFI_PRESETS[i].ssid) { dup = true; break; }
    }
    if (dup) continue;
    out[n].ssid = WIFI_PRESETS[i].ssid;
    out[n].pass = WIFI_PRESETS[i].pass;
    out[n].fromNvs = false;
    ++n;
  }
  return n;
}

/*
 * 用一次同步扫描给候选排序并剔除当前不可见的热点:
 *   - 扫描成功: 只保留扫到的 SSID, 预置热点之间按 RSSI 降序 (NVS 保持最前)
 *   - 扫描失败: 全部保留, 按原顺序逐个尝试
 * 这样可以避免在"热点根本不在范围内"时白等满超时时间。
 */
int filter_by_visibility(Cand* c, int n) {
  if (n <= 0) return 0;
  int  rssi[WIFI_MAX_CANDIDATES];
  bool vis[WIFI_MAX_CANDIDATES];
  for (int i = 0; i < n; ++i) { rssi[i] = -999; vis[i] = false; }

  int found = WiFi.scanNetworks(false, true);
  LOG_PRINTF("[WIFI] 候选过滤扫描: 扫到 %d 个网络\n", found);
  if (found <= 0) {
    WiFi.scanDelete();
    return n;   // 扫描失败: 不淘汰任何候选
  }
  for (int i = 0; i < found; ++i) {
    String s = WiFi.SSID(i);
    for (int k = 0; k < n; ++k) {
      if (c[k].ssid == s && WiFi.RSSI(i) > rssi[k]) { rssi[k] = WiFi.RSSI(i); vis[k] = true; }
    }
  }
  WiFi.scanDelete();

  /* 稳定排序: 位置 0 是 NVS 凭据, 不参与重排; 其余按 可见优先 + RSSI 降序 */
  for (int i = (c[0].fromNvs ? 1 : 0); i < n - 1; ++i) {
    for (int j = i + 1; j < n; ++j) {
      bool swap = (!vis[i] && vis[j]) || (vis[i] == vis[j] && rssi[j] > rssi[i]);
      if (!swap) continue;
      Cand t = c[i]; c[i] = c[j]; c[j] = t;
      int  tr = rssi[i]; rssi[i] = rssi[j]; rssi[j] = tr;
      bool tv = vis[i];  vis[i]  = vis[j];  vis[j]  = tv;
    }
  }

  int kept = 0;
  for (int i = 0; i < n; ++i) {
    if (vis[i]) {
      LOG_PRINTF("[WIFI]   可见: %s (%d dBm)%s\n", c[i].ssid.c_str(), rssi[i],
                 c[i].fromNvs ? " [NVS]" : " [预置]");
      if (kept != i) c[kept] = c[i];
      ++kept;
    } else {
      LOG_PRINTF("[WIFI]   跳过 (当前不可见): %s\n", c[i].ssid.c_str());
    }
  }
  return kept;
}

/* 单次连接尝试 */
bool connect_once(const String& ssid, const String& pass, uint32_t timeoutMs) {
  if (ssid.length() == 0) return false;

  WiFi.mode(WIFI_AP_STA);          // 保持热点共存, 便于随时回退
  WiFi.setHostname("pistar-terminal");
  WiFi.begin(ssid.c_str(), pass.c_str());

  LOG_PRINTF("[WIFI] 连接 SSID: %s\n", ssid.c_str());
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) {
    delay(250);
    log_puts(".");
  }
  log_puts("\n");

  if (WiFi.status() == WL_CONNECTED) {
    LOG_PRINTF("[WIFI] 已连接 IP=%s RSSI=%d\n",
               WiFi.localIP().toString().c_str(), WiFi.RSSI());
    start_mdns();
    /* NTP 对时: 空闲页大时钟与记录页时间需要准确时间 */
    configTime(8 * 3600, 0, "ntp.aliyun.com", "pool.ntp.org", "cn.pool.ntp.org");
    return true;
  }
  LOG_PRINTF("[WIFI] 连接失败: %s (status=%d)\n",
             status_text(WiFi.status()), (int)WiFi.status());
  WiFi.disconnect(false, false);
  return false;
}

/*
 * 按候选列表依次尝试连接。
 *   nvsAttempts / nvsTimeoutMs     : NVS 凭据的重试次数与超时
 *   presetAttempts / presetTimeoutMs: 预置热点的重试次数与超时
 *   doScan                          : 是否先扫描过滤掉不可见的热点
 * 连接成功且用的是预置热点时, 把它写入 NVS, 下次开机优先直连。
 */
bool connect_candidates(uint32_t nvsTimeoutMs, int nvsAttempts,
                        uint32_t presetTimeoutMs, int presetAttempts,
                        bool doScan) {
  Cand c[WIFI_MAX_CANDIDATES];
  int n = build_candidates(c, WIFI_MAX_CANDIDATES);
  if (n == 0) {
    LOG_PRINTLN("[WIFI] 无可用凭据 (NVS 为空且固件未预置热点)");
    return false;
  }
  LOG_PRINTF("[WIFI] 候选凭据 %d 个 (NVS %d + 预置 %d)\n",
             n, (int)(c[0].fromNvs ? 1 : 0), (int)WIFI_PRESET_COUNT);

  if (doScan) n = filter_by_visibility(c, n);
  if (n == 0) {
    LOG_PRINTLN("[WIFI] 所有候选热点当前都不可见");
    return false;
  }

  for (int k = 0; k < n; ++k) {
    int attempts     = c[k].fromNvs ? nvsAttempts : presetAttempts;
    uint32_t timeout = c[k].fromNvs ? nvsTimeoutMs : presetTimeoutMs;
    for (int i = 0; i < attempts; ++i) {
      if (connect_once(c[k].ssid, c[k].pass, timeout)) {
        if (!c[k].fromNvs) {
          store::save_wifi(c[k].ssid, c[k].pass);
          LOG_PRINTF("[WIFI] 预置热点 %s 已写入 NVS\n", c[k].ssid.c_str());
        }
        return true;
      }
      if (i < attempts - 1) {
        LOG_PRINTF("[WIFI] %s 第 %d 次失败, 2 秒后重试\n", c[k].ssid.c_str(), i + 1);
        delay(2000);
      }
    }
  }
  return false;
}

} // namespace

namespace wifi {

void begin() {
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);
  LOG_PRINTLN("[WIFI] init");
}

bool connect_saved(uint32_t timeoutMs) {
  /*
   * 开机连接顺序:
   *   1. 先扫描一次, 剔除当前不可见的候选 (避免白等满超时)
   *   2. NVS 凭据重试 3 次 (路由器可能比终端启动得慢, 或首次握手偶发失败)
   *   3. 预置热点各重试 2 次, 超时取较短值, 保证开机总时长可控
   */
  return connect_candidates(timeoutMs, 3,
                            timeoutMs > 12000 ? 12000 : timeoutMs, 2,
                            true);
}

void start_ap() {
  if (apRunning) return;
  apName = make_ap_name();
  /* V0.6.26: 密码改用固件常量, 不再读 NVS 里的 appw
   * (旧固件可能已把 PISTAR1234 写进 NVS, 只改宏不会生效)。
   * 密码长度必须 8~64 字节, 否则 APClass::create() 直接返回 false。 */
  const char* pwd = SETUP_AP_PASSWORD;

  WiFi.mode(WIFI_AP_STA);          // 热点与 STA 共存, 便于配置完成后立即联网
  bool ok = WiFi.softAP(apName.c_str(), pwd);
  apRunning = ok;

  log_puts("\n");
  LOG_PRINTLN("========== Wi-Fi 配置热点 ==========");
  LOG_PRINTF("SSID     : %s\n", apName.c_str());
  LOG_PRINTF("密码     : %s\n", pwd);
  if (ok) {
    LOG_PRINTF("配网页面 : http://%s/\n", WiFi.softAPIP().toString().c_str());
  } else {
    LOG_PRINTF("[AP] 热点启动失败! 请确认密码长度在 8~64 字节之间 (当前 %d 字节)\n",
               (int)strlen(pwd));
  }
  LOG_PRINTLN("=====================================");
}

void stop_ap() {
  if (!apRunning) return;
  WiFi.softAPdisconnect(true);
  apRunning = false;
  LOG_PRINTLN("[AP] 配置热点已关闭");
}

bool   ap_active()      { return apRunning; }
String ap_ssid()        { return apName; }
String ap_ip()          { return WiFi.softAPIP().toString(); }
bool   connected()      { return WiFi.status() == WL_CONNECTED; }
String local_ip()       { return WiFi.localIP().toString(); }
int    rssi()           { return WiFi.RSSI(); }
String current_ssid()   { return WiFi.SSID(); }

int scan() {
  scanCount = 0;
  int n = WiFi.scanNetworks(false, true);
  LOG_PRINTF("[WIFI] 扫描到 %d 个网络\n", n);
  for (int i = 0; i < n && scanCount < WIFI_SCAN_MAX; ++i) {
    String ssid = WiFi.SSID(i);
    if (ssid.length() == 0) continue;
    scanCache[scanCount].ssid = ssid;
    scanCache[scanCount].rssi = WiFi.RSSI(i);
    scanCache[scanCount].open = (WiFi.encryptionType(i) == WIFI_AUTH_OPEN);
    scanCount++;
  }
  WiFi.scanDelete();
  return scanCount;
}

/* 异步扫描 (V0.5.4): 屏上配网页调用 scan_start() 后由 ui::loop 轮询 scan_poll(),
 * 扫描期间界面仍可刷新并显示进度, 不再阻塞 UI 线程。 */
int scan_start() {
  int st = WiFi.scanComplete();
  if (st == WIFI_SCAN_RUNNING) return -1;
  if (st >= 0 || st == WIFI_SCAN_FAILED) WiFi.scanDelete();
  scanCount = 0;
  int r = WiFi.scanNetworks(true, true);
  LOG_PRINTF("[WIFI] 启动异步扫描 -> %d\n", r);
  return r;
}

int scan_poll() {
  int n = WiFi.scanComplete();
  if (n == WIFI_SCAN_RUNNING) return -1;
  if (n == WIFI_SCAN_FAILED) {
    LOG_PRINTLN("[WIFI] 异步扫描失败");
    return -2;
  }
  scanCount = 0;
  for (int i = 0; i < n && scanCount < WIFI_SCAN_MAX; ++i) {
    String ssid = WiFi.SSID(i);
    if (ssid.length() == 0) continue;
    scanCache[scanCount].ssid = ssid;
    scanCache[scanCount].rssi = WiFi.RSSI(i);
    scanCache[scanCount].open = (WiFi.encryptionType(i) == WIFI_AUTH_OPEN);
    scanCount++;
  }
  WiFi.scanDelete();
  LOG_PRINTF("[WIFI] 扫描完成: %d 个网络, 保留 %d 个\n", n, scanCount);
  return scanCount;
}

int    scan_count()  { return scanCount; }
String scan_ssid(int i) { return (i >= 0 && i < scanCount) ? scanCache[i].ssid : ""; }
int    scan_rssi(int i) { return (i >= 0 && i < scanCount) ? scanCache[i].rssi : 0; }
bool   scan_open(int i) { return (i >= 0 && i < scanCount) ? scanCache[i].open : false; }

void loop() {
  if (connected()) return;
  if (millis() - lastReconnect <= WIFI_RETRY_INTERVAL_MS) return;
  lastReconnect = millis();

  String ssid, pass;
  bool hasNvs = store::load_wifi(ssid, pass) && ssid.length() > 0;

  /*
   * 即使处于配网热点模式也要持续尝试连接已保存的网络:
   * 用户可能在热点模式下完成配网, 或路由器在终端启动后才上线。
   * 之前这里只在 apRunning==false 时重连, 导致配网热点一开就永远不再重连。
   */
  if (apRunning || !hasNvs) {
    /* 配网热点开着, 或 NVS 里根本没有凭据: 走完整候选流程 (含预置热点) */
    LOG_PRINTLN("[WIFI] 重连中 (完整候选流程)...");
    if (connect_candidates(8000, 1, 8000, 1, false)) {
      if (apRunning) {
        stop_ap();
        LOG_PRINTLN("[WIFI] 已切换到已保存的网络, 配网热点已关闭");
      }
    }
    return;
  }

  /* 已有 NVS 凭据且热点未开: 先走系统快速重连, 不阻塞界面 */
  LOG_PRINTLN("[WIFI] 重连中...");
  WiFi.reconnect();
}

uint32_t resolve_host(const String& host) {
  if (host.length() == 0) return 0;

  // 形如 192.168.1.10 的直接解析
  if (host[0] >= '0' && host[0] <= '9') {
    IPAddress ip;
    if (ip.fromString(host)) return (uint32_t)ip;
  }

  if (!mdnsStarted) start_mdns();

  IPAddress ip = MDNS.queryHost(host.c_str(), 2500);
  if (ip != IPAddress(0, 0, 0, 0)) {
    LOG_PRINTF("[MDNS] %s -> %s\n", host.c_str(), ip.toString().c_str());
    return (uint32_t)ip;
  }
  // Arduoino-ESP32 的 lwIP 默认支持把 .local 查询转给 mDNS,
  // 这里再走一次系统 getaddrinfo, 成功则能拿到 IP 用于界面显示
  if (WiFi.hostByName(host.c_str(), ip)) {
    if (ip != IPAddress(0, 0, 0, 0)) {
      LOG_PRINTF("[DNS ] %s -> %s\n", host.c_str(), ip.toString().c_str());
      return (uint32_t)ip;
    }
  }
  LOG_PRINTF("[MDNS] 解析失败: %s\n", host.c_str());
  return 0;
}

} // namespace wifi
