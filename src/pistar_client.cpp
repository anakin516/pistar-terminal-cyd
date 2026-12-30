#include "pistar_client.h"

#include <ArduinoJson.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "config_store.h"
#include "http_mini.h"
#include "log.h"
#include "pistar_credentials.h"
#include "pistar_model.h"
#include "project_config.h"
#include "str_util.h"
#include "wifi_manager.h"

namespace {

pistar::ConnState st;
String  cookie;

/*
 * 线程模型: 网络请求可能同时来自 UI 任务 (保存配置/登录) 与数据任务 (周期刷新),
 * 用两把锁隔离:
 *   s_httpMux (递归) —— 串行化所有 HTTP/TLS 请求, 同一时刻只保留一条连接
 *   s_stMux  (递归) —— 保护状态结构 st 的读写, 对外只返回快照拷贝
 */
SemaphoreHandle_t s_httpMux = nullptr;
SemaphoreHandle_t s_stMux   = nullptr;

struct HttpLock {
  HttpLock()  { if (s_httpMux) xSemaphoreTakeRecursive(s_httpMux, portMAX_DELAY); }
  ~HttpLock() { if (s_httpMux) xSemaphoreGiveRecursive(s_httpMux); }
};
struct StLock {
  StLock()  { if (s_stMux) xSemaphoreTakeRecursive(s_stMux, portMAX_DELAY); }
  ~StLock() { if (s_stMux) xSemaphoreGiveRecursive(s_stMux); }
};

uint32_t resolvedIp     = 0;
unsigned long resolvedAt = 0;
unsigned long lastAutoRefresh = 0;
unsigned long lastProbe  = 0;
unsigned long lastLoginAttempt = 0;
bool     lastAttemptOk = false;
bool     loggedOnce = false;

/* V0.6.18: 后端识别状态。host 变化时重置, 由 ensure_backend() 惰性执行。 */
String   backendHostChecked = "";
unsigned long lastBackendProbe = 0;

const int MAX_DISC = 32;
String discPath[MAX_DISC];
int    discScore[MAX_DISC];
int    discCount  = 0;

String ip_str(uint32_t ip) {
  IPAddress a((uint8_t)(ip & 0xFF), (uint8_t)((ip >> 8) & 0xFF),
              (uint8_t)((ip >> 16) & 0xFF), (uint8_t)((ip >> 24) & 0xFF));
  return a.toString();
}

String scheme() { return store::ps_use_https() ? "https" : "http"; }

/* 解析主机: 支持 IP 或 mDNS 名称, 结果缓存 60 秒; mDNS 失败时回退到上次 IP */
uint32_t resolve_host() {
  String host = store::ps_host();
  if (host.length() == 0) return 0;

  IPAddress ip;
  if (ip.fromString(host)) return (uint32_t)ip;

  if (resolvedIp && (millis() - resolvedAt) < 60000) return resolvedIp;

  resolvedIp = wifi::resolve_host(host);
  resolvedAt = millis();
  if (resolvedIp) {
    { StLock l; st.ip = ip_str(resolvedIp); }
    store::set_ps_last_ip(resolvedIp);
    return resolvedIp;
  }

  // mDNS 偶发失败时, 回退到上次成功解析的 IP
  uint32_t cached = store::ps_last_ip();
  if (cached) {
    LOG_PRINTF("[PISTAR] mDNS 失败, 回退到上次 IP %s\n", ip_str(cached).c_str());
    resolvedIp = cached;
    resolvedAt = millis();
    { StLock l; st.ip = ip_str(cached); }
    return cached;
  }
  return 0;
}

/* Host 头: 使用配置中的名字 (pi-star.local), 避免服务端按 Host 重定向 */
String host_header() {
  String h = store::ps_host();
  if (h.length() == 0) return "";
  if (h[0] >= '0' && h[0] <= '9') return "";
  return h;
}

String base_url() {
  uint32_t ip = resolve_host();
  String host = ip ? ip_str(ip) : store::ps_host();
  return scheme() + "://" + host;
}

String url_for(const String& pathOrUrl) {
  if (pathOrUrl.startsWith("http://") || pathOrUrl.startsWith("https://")) return pathOrUrl;
  return base_url() + (pathOrUrl.startsWith("/") ? pathOrUrl : "/" + pathOrUrl);
}

String json_escape(const String& s) {
  String o;
  o.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); ++i) {
    char c = s[i];
    if (c == '"' || c == '\\') { o += '\\'; o += c; }
    else if (c == '\n') o += "\\n";
    else if (c == '\r') o += "\\r";
    else if (c == '\t') o += "\\t";
    else o += c;
  }
  return o;
}

/* 从 Set-Cookie 头中取第一个 "name=value" (Pi-Star 为 __Host-pistar-xxxx=hex) */
String first_cookie_pair(const String& setCookie) {
  String h = setCookie;
  int start = 0;
  while (start < (int)h.length()) {
    int sep = h.indexOf(';', start);
    String part = (sep < 0) ? h.substring(start) : h.substring(start, sep);
    part.trim();
    int eq = part.indexOf('=');
    if (eq > 0) {
      String name = trimmed(part.substring(0, eq));
      String value = trimmed(part.substring(eq + 1));
      if (name.length() && value.length()) return name + "=" + value;
    }
    if (sep < 0) break;
    start = sep + 1;
  }
  return "";
}

} // namespace

namespace pistar {

void begin() {
  if (!s_httpMux) s_httpMux = xSemaphoreCreateRecursiveMutex();
  if (!s_stMux)   s_stMux   = xSemaphoreCreateRecursiveMutex();
  st.host = store::ps_host();
  cookie = store::ps_cookie();
  if (cookie.length()) st.logged = true;
  LOG_PRINTF("[PISTAR] host=%s https=%d cookie=%d\n",
             st.host.c_str(), store::ps_use_https() ? 1 : 0, cookie.length() ? 1 : 0);
}

ConnState state() {
  StLock l;
  ConnState copy = st;
  return copy;
}

PiStarBackend backend() {
  StLock l;
  return st.backend;
}

const char* backend_name(PiStarBackend b) {
  switch (b) {
    case PiStarBackend::PISTAR_OS:      return "Pi-Star OS";
    case PiStarBackend::PISTAR_CLASSIC: return "Pi-Star 4.x";
    case PiStarBackend::JSTAR:          return "J-Star";
    default:                            return "未知系统";
  }
}

/*
 * 后端自动识别 (V0.6.18)
 * ------------------------------------------------------------------
 * 三套系统的 last-heard/activity 端点各不相同, 按"特征端点"逐个探测:
 *   1) /api/system/metrics 返回 JSON 且含 cpuUsage/cpuTemp/memTotal
 *      -> Pi-Star OS (MCP), 这是本固件原有路径, 也是最强特征。
 *   2) /api/?limit=1 返回 JSON 数组 (顶层 '[')
 *      -> J-Star (BI7JTA 桌面版, 沿用 WPSD dashboard 的 last-heard 端点)。
 *   3) /api/last_heard.php?num_transmissions=1 返回 JSON 数组
 *      -> 老版 Pi-Star 4.x。
 * 全部失败 -> UNKNOWN, 但保留 PISTAR_OS 作为默认读取路径 (向后兼容)。
 *
 * 只在首次连通或 host 变化时探测, 结果缓存于 st.backend; 失败后 30s 冷却,
 * 避免网络抖动时每秒重复 3 次 HTTPS 握手 (稳定性考虑)。
 */
bool ensure_backend() {
  PiStarBackend cur;
  { StLock l; cur = st.backend; }
  if (cur != PiStarBackend::UNKNOWN) return true;

  String host = store::ps_host();
  if (host != backendHostChecked) {
    backendHostChecked = host;
    lastBackendProbe = 0;              // host 变化 -> 允许立即重新识别
  }
  unsigned long now = millis();
  // 启动阶段 lastBackendProbe=0 视为可探测; 之后按 30s 冷却
  if (lastBackendProbe && (now - lastBackendProbe) < 30000UL) return false;
  lastBackendProbe = now;

  HttpLock hl;
  HttpResponse r;

  // 特征 1: Pi-Star OS 的 metrics JSON
  if (request("GET", PSP_PATH_METRICS, "", "", r) && r.code == 200 &&
      pmodel::looks_like_json(r.body) &&
      (r.body.indexOf("cpuUsage") >= 0 || r.body.indexOf("cpuTemp") >= 0 ||
       r.body.indexOf("memTotal") >= 0)) {
    { StLock l; st.backend = PiStarBackend::PISTAR_OS; }
    /* V0.6.23 (借鉴 原 4寸项目 V0.8.7): 新版 Pi-Star OS 的 http 端口会
     * 302 升级到 https。request() 跟随重定向后把最终绝对 URL 留在 r.location;
     * 若当前仍走 http, 固化 https 到 NVS, 避免后续每次请求多一次 302 往返。 */
    if (!store::ps_use_https() && r.location.startsWith("https://")) {
      store::set_ps_use_https(true);
      LOG_PRINTLN("[AUTO] 探测到 http→https 升级, 已固化 HTTPS 协议");
    }
    LOG_PRINTF("[AUTO] 后台系统识别: %s (metrics JSON)\n", backend_name(PiStarBackend::PISTAR_OS));
    return true;
  }

  // 特征 2: J-Star (WPSD dashboard) 的 /api/ last-heard JSON 数组
  // V0.6.19: 老版/J-Star 后台通常在 HTTP:80, 用 legacy_request 探测 (优先 http,
  // 失败回退 https), 避免全局 HTTPS 开关为 true 时探测不到。last-heard 匿名可读。
  if (legacy_request("GET", PSP_JSTAR_API "?limit=1&names=false&country=false", "", "", "", r) &&
      r.code == 200 && pmodel::looks_like_json(r.body)) {
    String body = r.body; body.trim();
    if (body.startsWith("[")) {
      { StLock l; st.backend = PiStarBackend::JSTAR; }
      LOG_PRINTF("[AUTO] 后台系统识别: %s (/api/ 数组)\n", backend_name(PiStarBackend::JSTAR));
      return true;
    }
  }

  // 特征 3: 老版 Pi-Star 的 last_heard.php JSON 数组 (同样优先 HTTP)
  if (legacy_request("GET", PSP_LEGACY_LASTHEARD "?num_transmissions=1", "", "", "", r) &&
      r.code == 200 && pmodel::looks_like_json(r.body)) {
    String body = r.body; body.trim();
    if (body.startsWith("[")) {
      { StLock l; st.backend = PiStarBackend::PISTAR_CLASSIC; }
      LOG_PRINTF("[AUTO] 后台系统识别: %s (last_heard.php 数组)\n", backend_name(PiStarBackend::PISTAR_CLASSIC));
      return true;
    }
  }

  LOG_PRINTLN("[AUTO] 后台系统识别失败, 暂按 Pi-Star OS 兼容模式读取");
  return false;
}

void loop() {
  if (!wifi::connected()) {
    bool had;
    { StLock l; had = st.reachable || st.logged; }
    if (had) {
      { StLock l; st.reachable = false; st.logged = false; }
      LOG_PRINTLN("[PISTAR] Wi-Fi 断开, 连接状态复位");
    }
    return;
  }
  bool busy;
  { StLock l; busy = st.busy; }
  if (busy) return;

  unsigned long now = millis();

  /* 1) 可达性探测 (每 8 秒直到连通, 连通后每 15 秒复检一次) */
  bool reachable;
  { StLock l; reachable = st.reachable; }
  unsigned long probeGap = reachable ? 15000 : 8000;
  if (now - lastProbe > probeGap) {
    lastProbe = now;
    String msg;
    bool ok = quick_check(msg);
    if (ok != reachable) {
      LOG_PRINTF("[PISTAR] %s (%s)\n", ok ? "已连通" : "不可达", msg.c_str());
    }
    if (!ok) return;
    { StLock l; reachable = st.reachable; }
  }
  if (!reachable) return;

  /* 1.5) V0.6.18: 识别后台系统类型 (匿名端点, 只做一次) */
  ensure_backend();
  PiStarBackend be;
  { StLock l; be = st.backend; }

  /* 2) 自动登录 —— 仅 Pi-Star OS 需要 (读取 last-heard 的其它系统匿名可读)
   * V0.6.18: 老版/J-Star 的登录是 PHP 表单, 本版只做读取适配, 跳过以免每 30s 无效重试。 */
  if (be == PiStarBackend::PISTAR_CLASSIC || be == PiStarBackend::JSTAR) {
    if (loggedOnce) {
      StLock l;
      st.logged = false;
      st.lastMsg = String("读取模式 (") + backend_name(be) + "), 无需登录";
    }
    loggedOnce = true;
    return;
  }

  bool logged;
  { StLock l; logged = st.logged; }
  if (!logged && (lastLoginAttempt == 0 || now - lastLoginAttempt > 30000)) {
    lastLoginAttempt = now;
    bool ok = login(store::ps_user(), store::ps_pass());
    String msg;
    { StLock l; msg = st.lastMsg; }
    if (ok != lastAttemptOk || ok) {
      LOG_PRINTF("[PISTAR] 自动登录%s (%s)\n", ok ? "成功" : "失败", msg.c_str());
    }
    lastAttemptOk = ok;
    logged = ok;
  }

  if (logged) { StLock l; st.lastOk = now; }
  (void)lastAutoRefresh;
}

bool quick_check(String& message) {
  if (!wifi::connected()) { message = "ESP32 尚未连接局域网"; return false; }
  HttpLock hl;

  String url = base_url() + PSP_PATH_METRICS;
  HttpResponse r;
  bool ok = httpmini::request("GET", url, "", "", cookie, r, 4096,
                              PISTAR_CONNECT_TIMEOUT_MS, host_header());
  if (!ok || r.code <= 0) {
    StLock l;
    st.lastCode = r.code;
    st.reachable = false;
    message = r.err.length() ? r.err : String("请求失败");
    st.lastMsg = message;
    return false;
  }
  message = String("HTTP ") + String(r.code) + " · " + (r.json() ? "JSON" : r.contentType);
  {
    StLock l;
    st.lastCode = r.code;
    st.reachable = true;
    if (r.code == 200) st.lastMsg = String("已连接 Pi-Star (") + st.ip + ")";
    else st.lastMsg = message;
  }
  return true;
}

void set_manual_cookie(const String& c) {
  HttpLock hl;
  cookie = trimmed(c);
  store::set_ps_cookie(cookie);
  StLock l;
  st.logged = cookie.length() > 0;
}

bool request(const String& method, const String& path, const String& body,
             const String& contentType, HttpResponse& resp) {
  if (!wifi::connected()) {
    StLock l;
    st.lastMsg = "本机未连接局域网";
    resp.err = st.lastMsg;
    return false;
  }
  HttpLock hl;
  uint32_t ip = resolve_host();
  if (!ip) {
    StLock l;
    st.lastMsg = String("无法解析主机 ") + store::ps_host();
    resp.err = st.lastMsg;
    return false;
  }
  {
    StLock l;
    st.host = store::ps_host();
    st.ip = ip_str(ip);
  }

  String ck;
  { StLock l; ck = cookie; }
  String url = url_for(path);
  bool ok = httpmini::request(method, url, body, contentType, ck, resp,
                              PISTAR_MAX_BODY, PISTAR_CONNECT_TIMEOUT_MS, host_header());
  {
    StLock l;
    st.lastCode = resp.code;
    if (resp.code > 0) st.reachable = true;
    if (resp.err.length()) st.lastMsg = resp.err;
    else if (resp.code >= 400) st.lastMsg = String("HTTP ") + String(resp.code);
  }
  return ok;
}

/* V0.6.19: 老版 Pi-Star / J-Star 专用请求 (HTTP Basic Auth, 通常 HTTP:80)。
 * 与 request() 的区别: 用 Basic Auth 头而非会话 Cookie; 协议优先 http,
 * 仅当连接层失败 (code==0) 才回退 https。凭据编译期固化于 pistar_credentials.h
 * (LEGACY_PISTAR_USER/PASS = pi-star/raspberry), 与设置页 user/pass 解耦 ——
 * 老版/J-Star 的默认凭据固定, 不受 Pi-Star OS 登录改动影响。
 * cookie 入参由调用方跨 GET/POST/ajax 保持 PHPSESSID (CSRF token 与日志偏移)。 */
bool legacy_request(const String& method, const String& path, const String& body,
                    const String& contentType, const String& cookie,
                    HttpResponse& resp) {
  if (!wifi::connected()) {
    resp.err = "本机未连接局域网";
    StLock l; st.lastMsg = resp.err;
    return false;
  }
  HttpLock hl;
  uint32_t ip = resolve_host();
  if (!ip) {
    resp.err = String("无法解析主机 ") + store::ps_host();
    StLock l; st.lastMsg = resp.err;
    return false;
  }
  {
    StLock l;
    st.host = store::ps_host();
    st.ip = ip_str(ip);
  }
  // V0.6.20: 老版/J-Star 凭据固化于 pistar_credentials.h, 与设置页解耦
  const String auth = String(LEGACY_PISTAR_USER) + ":" + String(LEGACY_PISTAR_PASS);
  const String rel = (path.startsWith("/") ? path : "/" + path);
  const String hh = host_header();

  // 优先 http://IP (老版/J-Star 常态), 连接层失败再回退 https://IP
  const char* schemes[] = {"http", "https"};
  bool ok = false;
  for (int i = 0; i < 2; ++i) {
    String url = String(schemes[i]) + "://" + ip_str(ip) + rel;
    ok = httpmini::request(method, url, body, contentType, cookie, resp,
                           PISTAR_MAX_BODY, PISTAR_CONNECT_TIMEOUT_MS, hh, auth);
    if (ok && resp.code > 0) break;   // 拿到任何 HTTP 响应即停止 (含 401/403)
  }
  StLock l;
  st.lastCode = resp.code;
  if (resp.code > 0) st.reachable = true;
  if (resp.err.length()) st.lastMsg = resp.err;
  else if (resp.code >= 400) st.lastMsg = String("HTTP ") + String(resp.code);
  return ok;
}

/* ------------------------------------------------------------------
 * 登录: POST /login 表单 (username / password / keep=1)
 * 成功判据: 拿到会话 Cookie 且 GET /admin/api/system/info 返回 200
 * ---------------------------------------------------------------- */
static bool verify_session() {
  HttpResponse r;
  if (!request("GET", PSP_ADM_SYSINFO, "", "", r)) return false;
  return r.code == 200 && r.body.length() > 10;
}

bool login(const String& user, const String& pass) {
  { StLock l; st.busy = true; st.busyMsg = "正在登录 Pi-Star…"; }
  bool ok = false;

  // 1) 已有会话直接验证
  String ck;
  { StLock l; ck = cookie; }
  if (ck.length() && verify_session()) {
    StLock l;
    st.logged = true;
    st.lastMsg = "已使用保存的会话";
    st.busy = false;
    return true;
  }

  // 2) 表单登录
  String body = "username=" + httpmini::urlEncode(user) +
                "&password=" + httpmini::urlEncode(pass) + "&keep=1";
  HttpResponse r;
  if (request("POST", PSP_PATH_LOGIN, body, "application/x-www-form-urlencoded", r)) {
    String newCookie = first_cookie_pair(r.setCookie);
    LOG_PRINTF("[PISTAR] POST /login -> %d, cookie=%d\n", r.code, newCookie.length() > 0 ? 1 : 0);
    if (newCookie.length()) {
      String old = cookie;
      cookie = newCookie;
      HttpResponse vr;
      bool vok = request("GET", PSP_ADM_SYSINFO, "", "", vr) && vr.code == 200;
      LOG_PRINTF("[PISTAR] 校验会话 GET %s -> %d\n", PSP_ADM_SYSINFO, vr.code);
      if (vok) {
        ok = true;
        store::set_ps_cookie(cookie);
        StLock l;
        st.logged = true;
        st.lastMsg = "登录成功";
      } else {
        cookie = old;
        StLock l;
        st.lastMsg = "登录被拒绝 (账号或密码不正确)";
      }
    } else if (r.body.indexOf("login-error") >= 0) {
      StLock l;
      st.lastMsg = "登录失败: 账号或密码不正确";
    } else {
      StLock l;
      st.lastMsg = String("登录失败: HTTP ") + String(r.code) + " 未下发会话 Cookie";
    }
  } else {
    StLock l;
    st.lastMsg = r.err.length() ? r.err : String("登录请求失败");
  }

  { StLock l; st.busy = false; st.logged = ok; }
  return ok;
}

/* ------------------------------------------------------------------ */
String path_for(pistar_role_t role) {
  if (role >= ROLE_MAX) return "";
  String b = store::binding(role);
  if (b.length()) return b;
  const char* const* c = PISTAR_CANDIDATES[role];
  return (c && c[0]) ? String(c[0]) : "";
}

bool read_role(pistar_role_t role, HttpResponse& resp) {
  String path = path_for(role);
  if (!path.length()) {
    StLock l;
    st.lastMsg = String("接口未配置: ") + PISTAR_ROLES[role].label;
    return false;
  }
  return request("GET", path, "", "", resp);
}

/* ------------------------------------------------------------------
 * 接口发现: 对已知真实端点逐个 GET, 按响应状态码打分
 *   200 -> 100 (可用)  401/403 -> 60 (需要登录)  30x -> 30  其它 -> 1
 * ---------------------------------------------------------------- */
bool discover() {
  HttpLock hl;
  { StLock l; st.busy = true; st.busyMsg = "正在探测 Pi-Star 接口…"; }
  discCount = 0;

  for (int i = 0; PISTAR_DISCOVERY_PATHS[i]; ++i) {
    String p = PISTAR_DISCOVERY_PATHS[i];
    HttpResponse r;
    bool ok = request("GET", p, "", "", r);
    int score = 1;
    if (ok) {
      if (r.code == 200) score = 100;
      else if (r.code == 401 || r.code == 403) score = 60;
      else if (r.code == 301 || r.code == 302 || r.code == 303) score = 30;
      else score = 5;
    }
    if (discCount < MAX_DISC) {
      discPath[discCount] = p;
      discScore[discCount] = score;
      discCount++;
    }
    LOG_PRINTF("[DISC] %-34s %d\n", p.c_str(), ok ? r.code : 0);
  }

  {
    StLock l;
    st.busy = false;
    st.lastMsg = String("接口探测完成, 共 ") + String(discCount) + " 项";
  }
  return discCount > 0;
}

int    discovered_count() { return discCount; }
String discovered_path(int i) { return (i >= 0 && i < discCount) ? discPath[i] : ""; }
int    discovered_score(int i) { return (i >= 0 && i < discCount) ? discScore[i] : 0; }

bool bind(pistar_role_t role, const String& path) {
  if (role >= ROLE_MAX || path.length() == 0) return false;
  store::set_binding(role, path);

  HttpResponse r;
  if (!request("GET", path, "", "", r)) {
    store::set_verif(role, VERIF_NONE);
    return false;
  }
  if (r.code >= 200 && r.code < 400) {
    store::set_verif(role, VERIF_PROBE);
  } else {
    store::set_verif(role, VERIF_NONE);
  }
  {
    StLock l;
    st.lastMsg = String("已绑定 ") + PISTAR_ROLES[role].label + " → " + path;
  }
  return true;
}

/* ------------------------------------------------------------------
 * 写入配置:
 *   POST /admin/api/apply   body {"radio": {<key>:<value>, ...}}
 *   然后重新 GET /admin/api/radio/settings 比对 values[<key>]
 * 返回: 1=写入并回读一致  2=已提交但回读不一致/无法确认  3=失败
 * ---------------------------------------------------------------- */
uint8_t write_and_verify(pistar_role_t role, const String& jsonBody,
                         const String& keyPath, const String& expectValue,
                         String& detail) {
  (void)role;
  detail = "";
  String ck0;
  { StLock l; ck0 = cookie; }
  if (ck0.length() == 0) {
    detail = "未登录 Pi-Star 后台, 请先点 登录";
    return 3;
  }

  // 组装 apply 请求体: {"radio":{...}}
  String body = "{\"radio\":" + jsonBody + "}";

  HttpResponse w;
  bool ok = request("POST", PSP_ADM_APPLY, body, "application/json", w);
  if (!ok || w.code <= 0) {
    detail = String("写入请求失败: ") + w.err;
    return 3;
  }
  if (w.code == 401 || w.code == 403) {
    { StLock l; st.logged = false; }
    detail = "会话已过期, 请重新登录";
    return 3;
  }
  if (w.code >= 400) {
    detail = String("写入失败: HTTP ") + String(w.code) + " " + w.body.substring(0, 48);
    return 3;
  }

  // 回读验证
  HttpResponse r;
  if (!request("GET", PSP_ADM_RADIO, "", "", r) || r.code != 200) {
    detail = String("写入已提交 (HTTP ") + String(w.code) + "), 但回读失败";
    return 2;
  }

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, r.body);
  if (err) {
    detail = "写入已提交, 但回读响应无法解析";
    return 2;
  }
  String got = "";
  if (doc["values"].is<JsonObject>() && doc["values"][keyPath].is<JsonVariant>()) {
    JsonVariant v = doc["values"][keyPath];
    if (v.is<const char*>()) got = String(v.as<const char*>());
    else if (v.is<bool>()) got = v.as<bool>() ? "1" : "0";
    else got = v.as<String>();
  } else {
    detail = String("写入已提交, 但回读中未找到字段 ") + keyPath;
    return 2;
  }

  if (expectValue.length() && got != expectValue) {
    detail = String("已提交但与回读不一致: 期望 ") + expectValue + ", 实际 " + got;
    return 2;
  }
  detail = String("写入成功并已回读校验 (") + keyPath + "=" + got + ")";
  return 1;
}

} // namespace pistar
