#include "config_store.h"

#include <Preferences.h>
#include <nvs_flash.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "board_pins.h"
#include "log.h"

namespace {

Preferences prefs;

/* NVS 访问串行化: 后台数据任务与 UI 任务都会写 NVS, 共享的 Preferences 对象不能并发使用 */
SemaphoreHandle_t g_storeMux = nullptr;
struct StoreLock {
  StoreLock() {
    if (!g_storeMux) g_storeMux = xSemaphoreCreateRecursiveMutex();
    if (g_storeMux) xSemaphoreTakeRecursive(g_storeMux, portMAX_DELAY);
  }
  ~StoreLock() { if (g_storeMux) xSemaphoreGiveRecursive(g_storeMux); }
};

bool g_nvsOk    = false;   // NVS 是否可用
bool g_keyDirty = false;   // 键路径是否有待落盘的变更

/* ------------------------------------------------------------------
 * 内存缓存 —— 所有读接口直接返回这里的数据
 * ---------------------------------------------------------------- */
char     g_wifiSsid[33]   = {0};
char     g_wifiPass[65]   = {0};
char     g_apPwd[17]      = {0};
char     g_psHost[64]     = {0};
char     g_psUser[64]     = {0};
char     g_psPass[64]     = {0};
char     g_psCookie[256]  = {0};
bool     g_psHttps        = true;
uint32_t g_psLastIp       = 0;
char     g_bind[ROLE_MAX][72] = {{0}};
uint8_t  g_verif[ROLE_MAX]    = {0};
char     g_keypath[PISTAR_FIELD_ALIAS_COUNT][26] = {{0}};
uint8_t  g_brightness    = 200;
uint8_t  g_displayFlip   = 1;   /* V0.6.2: 默认翻转 180° (可在 设置 页一键切回) */
uint16_t g_batDroop      = 0;   /* V0.6.26: 实测负载压降 (mV), 0=尚未测量 */

const char* NS_WIFI   = NVS_WIFI;
const char* NS_PISTAR = NVS_PISTAR;
const char* NS_BIND   = NVS_BIND;
const char* NS_UI     = NVS_UI;

/* 角色 -> NVS 键 (短名) */
const char* ROLE_KEYS[ROLE_MAX] = {
  "login", "status", "radio", "loc", "links", "sys", "rst"
};

/* V0.6.21: 验证状态原先用 ROLE_KEYS[role] 存 uint, 与同名的绑定路径 (string)
 * 在 NS_BIND 命名空间下共用同一个键, 写入其一必然覆盖另一个 —— 表现为
 * 每次刷新写验证状态会抹掉已绑定的接口路径, 重启后绑定丢失。改用独立前缀。 */
void verif_key(char* out, size_t cap, pistar_role_t role) {
  snprintf(out, cap, "v%s", ROLE_KEYS[role]);
}

/* 群组代码: 把 group 字符串映射为单字符前缀 */
char group_code(const char* group) {
  if (!group) return 'x';
  if (strcmp(group, "monitor") == 0)   return 'm';
  if (strcmp(group, "radio") == 0)     return 'r';
  if (strcmp(group, "location") == 0)  return 'l';
  if (strcmp(group, "system") == 0)    return 's';
  return 'x';
}

/* 键路径的 NVS 键名: <组代码><别名全局下标> */
void keypath_key(char* out, size_t cap, const char* group, uint8_t aliasIndex) {
  snprintf(out, cap, "%c%u", group_code(group), (unsigned)aliasIndex);
}

void copy_in(char* dst, size_t cap, const String& src) {
  if (!src.length()) { dst[0] = '\0'; return; }
  strncpy(dst, src.c_str(), cap - 1);
  dst[cap - 1] = '\0';
}

/* ------------------------------------------------------------------
 * NVS 访问封装 —— 一律用读写模式打开, 命名空间不存在时自动创建
 * ---------------------------------------------------------------- */

/* 底层打开: 不受 g_nvsOk 约束, 供 begin() 做一次性探测使用 */
bool raw_open(const char* ns) {
  StoreLock _sl;
  return prefs.begin(ns, false);
}

bool ns_open(const char* ns) {
  if (!g_nvsOk) return false;
  return raw_open(ns);
}

String ns_get(const char* ns, const char* key, const char* def) {
  StoreLock _sl;
  if (!ns_open(ns)) return String(def);
  if (!prefs.isKey(key)) { prefs.end(); return String(def); }   // 首次运行缺键属正常, 不打印 NVS 错误
  String v = prefs.getString(key, def);
  prefs.end();
  return v;
}

uint32_t ns_get_u32(const char* ns, const char* key, uint32_t def) {
  StoreLock _sl;
  if (!ns_open(ns)) return def;
  if (!prefs.isKey(key)) { prefs.end(); return def; }
  uint32_t v = prefs.getUInt(key, def);
  prefs.end();
  return v;
}

/* ------------------------------------------------------------------
 * 启动时一次性载入
 * ---------------------------------------------------------------- */
void load_all() {
  StoreLock _sl;
  g_wifiSsid[0] = '\0';
  g_wifiPass[0] = '\0';
  g_apPwd[0]    = '\0';

  copy_in(g_wifiSsid, sizeof(g_wifiSsid), ns_get(NS_WIFI, "ssid", ""));
  copy_in(g_wifiPass, sizeof(g_wifiPass), ns_get(NS_WIFI, "pass", ""));
  copy_in(g_apPwd,    sizeof(g_apPwd),    ns_get(NS_WIFI, "appw", SETUP_AP_PASSWORD));

  copy_in(g_psHost,   sizeof(g_psHost),   ns_get(NS_PISTAR, "host", PISTAR_HOSTNAME));
  copy_in(g_psUser,   sizeof(g_psUser),   ns_get(NS_PISTAR, "user", PISTAR_DEFAULT_USER));
  copy_in(g_psPass,   sizeof(g_psPass),   ns_get(NS_PISTAR, "pass", PISTAR_DEFAULT_PASS));
  copy_in(g_psCookie, sizeof(g_psCookie), ns_get(NS_PISTAR, "cookie", ""));
  g_psHttps  = (bool)ns_get_u32(NS_PISTAR, "https", 1);
  g_psLastIp = ns_get_u32(NS_PISTAR, "lastip", 0);

  for (int i = 0; i < ROLE_MAX; ++i) {
    copy_in(g_bind[i], sizeof(g_bind[i]), ns_get(NS_BIND, ROLE_KEYS[i], ""));
    char vk[12];
    verif_key(vk, sizeof(vk), (pistar_role_t)i);
    g_verif[i] = (uint8_t)ns_get_u32(NS_BIND, vk, VERIF_NONE);
  }

  for (uint8_t i = 0; i < PISTAR_FIELD_ALIAS_COUNT; ++i) {
    char key[8];
    keypath_key(key, sizeof(key), PISTAR_FIELD_ALIASES[i].group, i);
    copy_in(g_keypath[i], sizeof(g_keypath[i]), ns_get(NS_UI, key, ""));
  }

  g_brightness  = (uint8_t)ns_get_u32(NS_UI, "bright", 200);
  g_displayFlip = (uint8_t)(ns_get_u32(NS_UI, "flip", DEFAULT_DISPLAY_FLIP) & 1);   /* 板型默认方向 */
  /* V0.7.7: 键名改为 bdroop2 —— 旧固件会把未校准的缺省 200mV 当实测值写进 bdroop,
   * 必须忽略, 否则纯电池启动仍会虚高 200mV。 */
  g_batDroop    = (uint16_t)ns_get_u32(NS_UI, "bdroop2", 0);

  /* V0.5.4: 清理已废弃的旧设置:
   *   trot (触摸旋转, 会破坏触摸坐标映射) / demo (已移除的演示模式)
   * 旧固件保存的 trot 值不再生效, 升级后首启即恢复默认触摸方向。 */
  if (g_nvsOk && ns_open(NS_UI)) {
    if (prefs.isKey("trot")) prefs.remove("trot");
    if (prefs.isKey("demo")) prefs.remove("demo");
    prefs.end();
  }
}

/* 键路径整体落盘 */
void flush_keypaths() {
  StoreLock _sl;
  if (!g_nvsOk) { g_keyDirty = false; return; }
  if (!ns_open(NS_UI)) { return; }
  for (uint8_t i = 0; i < PISTAR_FIELD_ALIAS_COUNT; ++i) {
    if (!g_keypath[i][0]) continue;
    char key[8];
    keypath_key(key, sizeof(key), PISTAR_FIELD_ALIASES[i].group, i);
    prefs.putString(key, g_keypath[i]);
  }
  prefs.end();
  g_keyDirty = false;
}

} // namespace

namespace store {

// ---------------------------------------------------------------- 生命周期
void begin() {
  StoreLock _sl;
  /* 确保 NVS 分区可用; 若分区损坏则擦除重建 */
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    LOG_PRINTLN("[NVS] 分区异常, 正在重建…");
    nvs_flash_erase();
    err = nvs_flash_init();
  }
  if (err != ESP_OK) {
    LOG_PRINTF("[NVS] 初始化失败: %s —— 配置将仅保存在内存中\n", esp_err_to_name(err));
  }

  /*
   * 探测一次: 读写模式打开, 命名空间不存在时会被自动创建。
   * 注意此处必须调用 raw_open —— ns_open 依赖 g_nvsOk,
   * 而 g_nvsOk 此刻尚未被赋值, 用 ns_open 会导致自指死锁、探测恒为 false。
   */
  g_nvsOk = raw_open(NS_WIFI);
  if (g_nvsOk) {
    prefs.end();
    LOG_PRINTLN("[NVS] 就绪");
  } else {
    LOG_PRINTLN("[NVS] 不可用 —— 配置仅保存在内存中, 重启后丢失");
  }

  load_all();
}

void loop() {
  StoreLock _sl;
  if (!g_keyDirty) return;
  static unsigned long last = 0;
  unsigned long now = millis();
  if (now - last < 3000) return;   // 合并 3 秒内的多次变更
  last = now;
  flush_keypaths();
}

// ---------------------------------------------------------------- Wi-Fi
bool load_wifi(String& ssid, String& pass) {
  StoreLock _sl;
  ssid = String(g_wifiSsid);
  pass = String(g_wifiPass);
  return ssid.length() > 0;
}

void save_wifi(const String& ssid, const String& pass) {
  StoreLock _sl;
  copy_in(g_wifiSsid, sizeof(g_wifiSsid), ssid);
  copy_in(g_wifiPass, sizeof(g_wifiPass), pass);
  if (!ns_open(NS_WIFI)) return;
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.end();
}

void clear_wifi() {
  StoreLock _sl;
  g_wifiSsid[0] = '\0';
  g_wifiPass[0] = '\0';
  if (!ns_open(NS_WIFI)) return;
  prefs.remove("ssid");
  prefs.remove("pass");
  prefs.end();
}

String ap_password() { return String(g_apPwd); }

void set_ap_password(const String& pwd) {
  StoreLock _sl;
  copy_in(g_apPwd, sizeof(g_apPwd), pwd);
  if (!ns_open(NS_WIFI)) return;
  prefs.putString("appw", pwd);
  prefs.end();
}

// ---------------------------------------------------------------- Pi-Star
String ps_host()   { return String(g_psHost); }
String ps_user()   { return String(g_psUser); }
String ps_pass()   { return String(g_psPass); }
String ps_cookie() { return String(g_psCookie); }
bool     ps_use_https() { return g_psHttps; }
uint32_t ps_last_ip()  { return g_psLastIp; }

void set_ps_host(const String& h) {
  StoreLock _sl;
  copy_in(g_psHost, sizeof(g_psHost), h);
  if (!ns_open(NS_PISTAR)) return;
  prefs.putString("host", h);
  prefs.end();
}

void set_ps_user(const String& u) {
  StoreLock _sl;
  copy_in(g_psUser, sizeof(g_psUser), u);
  if (!ns_open(NS_PISTAR)) return;
  prefs.putString("user", u);
  prefs.end();
}

void set_ps_pass(const String& p) {
  StoreLock _sl;
  copy_in(g_psPass, sizeof(g_psPass), p);
  if (!ns_open(NS_PISTAR)) return;
  prefs.putString("pass", p);
  prefs.end();
}

void set_ps_cookie(const String& c) {
  StoreLock _sl;
  copy_in(g_psCookie, sizeof(g_psCookie), c);
  if (!ns_open(NS_PISTAR)) return;
  if (c.length()) prefs.putString("cookie", c);
  else prefs.remove("cookie");
  prefs.end();
}

void set_ps_use_https(bool v) {
  StoreLock _sl;
  g_psHttps = v;
  if (!ns_open(NS_PISTAR)) return;
  prefs.putBool("https", v);
  prefs.end();
}

void set_ps_last_ip(uint32_t ip) {
  StoreLock _sl;
  /* V0.6.21: mDNS 每次成功解析都会调用 (可达性探测周期), IP 未变则跳过写 Flash */
  if (g_psLastIp == ip) return;
  g_psLastIp = ip;
  if (!ns_open(NS_PISTAR)) return;
  prefs.putUInt("lastip", ip);
  prefs.end();
}

// ---------------------------------------------------------------- 绑定
String binding(pistar_role_t role) {
  if (role >= ROLE_MAX) return "";
  return String(g_bind[role]);
}

void set_binding(pistar_role_t role, const String& path) {
  StoreLock _sl;
  if (role >= ROLE_MAX) return;
  copy_in(g_bind[role], sizeof(g_bind[role]), path);
  if (!ns_open(NS_BIND)) return;
  if (path.length()) prefs.putString(ROLE_KEYS[role], path);
  else prefs.remove(ROLE_KEYS[role]);
  prefs.end();
}

uint8_t verif(pistar_role_t role) {
  if (role >= ROLE_MAX) return VERIF_NONE;
  return g_verif[role];
}

void set_verif(pistar_role_t role, uint8_t v) {
  StoreLock _sl;
  if (role >= ROLE_MAX) return;
  /* V0.6.21: 高频刷新每秒都会调用本函数 (refresh_monitor 末尾), 值未变时
   * 跳过 NVS 提交 —— 原实现每秒 putUInt+end 写 Flash, 每天 8.6 万次冗余
   * 写入, 既磨损 Flash 又让数据任务同步等待提交。内存值始终更新。 */
  if (g_verif[role] == v) return;
  g_verif[role] = v;
  if (!ns_open(NS_BIND)) return;
  char vk[12];
  verif_key(vk, sizeof(vk), role);
  prefs.putUInt(vk, v);
  prefs.end();
}

// ---------------------------------------------------------------- 键路径
String keypath(const char* group, uint8_t aliasIndex) {
  if (aliasIndex >= PISTAR_FIELD_ALIAS_COUNT) return "";
  return String(g_keypath[aliasIndex]);
}

void set_keypath(const char* group, uint8_t aliasIndex, const String& path) {
  StoreLock _sl;
  if (aliasIndex >= PISTAR_FIELD_ALIAS_COUNT) return;
  copy_in(g_keypath[aliasIndex], sizeof(g_keypath[aliasIndex]), path);
  g_keyDirty = true;   // 延迟落盘, 避免高频写 Flash
}

// ---------------------------------------------------------------- 界面
uint8_t ui_brightness() { return g_brightness; }

void set_ui_brightness(uint8_t v) {
  StoreLock _sl;
  g_brightness = v;
  if (!ns_open(NS_UI)) return;
  prefs.putUInt("bright", v);
  prefs.end();
}

uint8_t ui_display_flip() { return g_displayFlip; }

void set_ui_display_flip(bool flip) {
  StoreLock _sl;
  g_displayFlip = flip ? 1 : 0;
  if (!ns_open(NS_UI)) return;
  prefs.putUInt("flip", g_displayFlip);
  prefs.end();
}

uint8_t ui_demo() { return 0; }

/* V0.6.26: 实测负载压降 (mV)。
 * 电池带整机负载 (ESP32 + WiFi 发射 + LCD) 时端电压会被拉低 150~250mV,
 * 这是负载压降而非电量变化。压降值存 NVS 后, 开机即在电池上时也能立刻给出正确电量。
 * 只在变化 >=15mV 且间隔 >=120s 时写, 避免频繁写 Flash (调用方控制)。 */
uint16_t bat_droop() { return g_batDroop; }

void set_bat_droop(uint16_t mv) {
  StoreLock _sl;
  g_batDroop = mv;
  if (!ns_open(NS_UI)) return;
  prefs.putUInt("bdroop2", mv);
  prefs.end();
}

} // namespace store
