#include "web_portal.h"

#include <WebServer.h>
#include <DNSServer.h>
#include <WiFi.h>

#include "battery.h"
#include "config_store.h"
#include "display.h"
#include "log.h"
#include "project_config.h"
#include "wifi_manager.h"

namespace pistar {
  // 由 pistar_client.cpp 实现
  bool quick_check(String& message);
}

namespace {

WebServer  server(WEB_SERVER_PORT);
DNSServer  dnsServer;
bool       dnsStarted = false;
bool       serverStarted = false;

String htmlHead() {
  String p;
  p.reserve(9000);
  p += F("<!doctype html><html lang='zh-CN'><head><meta charset='utf-8'>");
  p += F("<meta name='viewport' content='width=device-width,initial-scale=1'>");
  p += F("<title>" DEVICE_NAME_CN "</title><style>");
  p += F("body{font-family:-apple-system,'Microsoft Yahei',Arial,sans-serif;background:#eef1f4;margin:0;padding:16px;color:#202833}");
  p += F(".wrap{max-width:660px;margin:auto}.card{background:#fff;border-radius:14px;padding:18px;margin:12px 0;box-shadow:0 2px 10px #0001}");
  p += F("h2{margin:0 0 12px;color:#24364b;font-size:19px}h3{margin:18px 0 8px;color:#24364b;font-size:16px}");
  p += F("label{display:block;margin:12px 0 6px;font-weight:600;font-size:14px}");
  p += F("input,select{box-sizing:border-box;width:100%;padding:11px;border:1px solid #c7ced6;border-radius:8px;font-size:15px}");
  p += F("button,.btn{display:inline-block;background:#1769c2;color:#fff;border:0;border-radius:8px;padding:11px 15px;font-size:14px;text-decoration:none;margin:8px 6px 0 0;cursor:pointer}");
  p += F(".btn.danger{background:#b3261e}.muted{color:#647386;font-size:13px;line-height:1.6}.ok{color:#087b43}.bad{color:#b3261e}");
  p += F("table{width:100%;border-collapse:collapse;font-size:14px}td{padding:6px 4px;border-bottom:1px solid #eef1f4}");
  p += F("code{background:#f2f4f7;padding:2px 5px;border-radius:4px;font-size:13px}");
  p += F("</style></head><body><div class='wrap'>");
  p += F("<div class='card'><h2>" DEVICE_NAME_CN "</h2><div class='muted'>ESP32-S3 · 2.8 寸触摸屏 320x240 · 目标设备 Pi-Star OS 2026.12.12.1 (Pi-Star MCP)</div></div>");
  return p;
}

String htmlFoot() {
  return String("</div></body></html>");
}

String page(const String& body) {
  return htmlHead() + body + htmlFoot();
}

String esc(const String& s) {
  String o;
  o.reserve(s.length());
  for (size_t i = 0; i < s.length(); ++i) {
    char c = s[i];
    if (c == '&') o += "&amp;";
    else if (c == '<') o += "&lt;";
    else if (c == '>') o += "&gt;";
    else if (c == '"') o += "&quot;";
    else o += c;
  }
  return o;
}

String scanOptions() {
  int n = wifi::scan();
  String options;
  options.reserve(1200);
  if (n <= 0) {
    options = "<option value=''>未扫描到网络，请刷新本页重试</option>";
  } else {
    for (int i = 0; i < n; ++i) {
      options += "<option value=\"" + esc(wifi::scan_ssid(i)) + "\">" + esc(wifi::scan_ssid(i)) +
                 " (" + String(wifi::scan_rssi(i)) + " dBm)" +
                 (wifi::scan_open(i) ? " · 开放网络" : "") + "</option>";
    }
  }
  return options;
}

/* V0.6.26: 电池采样轨迹导出 (CSV)。
 * 轨迹原本只在"插上 USB 的那一瞬间"补打一次, 错过就要复位才能取回;
 * 这个端点让轨迹随时可取, 不依赖串口监听是否开启。 */
void handleBatteryTrace() {
  static char buf[5120];
  size_t n = battery::trace_text(buf, sizeof(buf));
  server.send(200, "text/csv; charset=utf-8", String(buf, (unsigned int)n));
}

void handleRoot() {
  String body;
  body += F("<div class='card'><h2>设备状态</h2><table>");
  body += "<tr><td>Wi-Fi</td><td>" + String(wifi::connected() ? "<span class='ok'>已连接</span>" : "<span class='bad'>未连接</span>") + "</td></tr>";
  body += "<tr><td>本机 IP</td><td><code>" + esc(wifi::local_ip()) + "</code></td></tr>";
  body += "<tr><td>本机 SSID</td><td>" + esc(wifi::current_ssid()) + "</td></tr>";
  body += "<tr><td>信号</td><td>" + String(wifi::connected() ? wifi::rssi() : 0) + " dBm</td></tr>";
  body += "<tr><td>配置热点</td><td>" + String(wifi::ap_active() ? "<span class='ok'>运行中 " + esc(wifi::ap_ssid()) + "</span>" : "未运行") + "</td></tr>";
  if (battery::valid()) {
    body += "<tr><td>电池</td><td>" + String(battery::percent()) + "% · " +
            String(battery::voltage(), 2) + "V" +
            (battery::charging() ? " · <span class='ok'>充电中</span>" : "") +
            " <a href='/battery-trace'>轨迹 CSV</a></td></tr>";
  } else {
    body += "<tr><td>电池</td><td>—</td></tr>";
  }
  body += "</table>";
  body += F("<div><a class='btn' href='/wifi'>配置 Wi-Fi</a><a class='btn' href='/pistar'>Pi-Star 设置</a>");
  body += F("<a class='btn danger' href='/reboot' onclick=\"return confirm('重启终端？')\">重启终端</a></div></div>");

  String psMsg;
  bool ok = pistar::quick_check(psMsg);
  body += F("<div class='card'><h3>Pi-Star 连通性</h3><p class='muted'>");
  body += (ok ? "<span class='ok'>" : "<span class='bad'>") + esc(psMsg) + "</span></p>";
  body += F("<div class='muted'>此处仅验证主机可达性（HTTP 状态码），不代表已完成 MCP 数据接口对接。</div></div>");

  server.send(200, "text/html; charset=utf-8", page(body));
}

void handleWifiPage() {
  String body;
  body += F("<div class='card'><h2>Wi-Fi 设置</h2><form method='POST' action='/save'>");
  body += F("<label>选择附近的 Wi-Fi</label><select name='ssid' required>");
  body += scanOptions();
  body += F("</select><label>或手动填写 Wi-Fi 名称（SSID，优先于上面的选择）</label>");
  body += F("<input name='ssid_manual' placeholder='例如 HomeNetwork'>");
  body += F("<label>Wi-Fi 密码</label><input name='password' type='password' autocomplete='new-password' placeholder='输入 Wi-Fi 密码'>");
  body += F("<button type='submit'>保存并连接</button></form>");
  body += F("<p class='muted'>凭据保存在 ESP32 本地 NVS，不会上传到互联网。保存后设备将重启并连接新网络。</p>");
  body += F("</div><div class='card'><a class='btn' href='/'>返回状态页</a>");
  body += F("<a class='btn danger' href='/forget' onclick=\"return confirm('清除已保存的 Wi-Fi 并重新配网？')\">清除 Wi-Fi</a></div>");
  server.send(200, "text/html; charset=utf-8", page(body));
}

void handleSave() {
  String ssid = server.arg("ssid_manual");
  ssid.trim();
  if (ssid.length() == 0) {
    ssid = server.arg("ssid");
    ssid.trim();
  }
  String password = server.arg("password");

  if (ssid.length() == 0 || ssid.length() > 32 || password.length() > 63) {
    server.send(400, "text/plain; charset=utf-8", "SSID 或密码长度不正确，请返回重新填写。");
    return;
  }
  store::save_wifi(ssid, password);
  server.send(200, "text/html; charset=utf-8",
              page("<div class='card'><h2>Wi-Fi 已保存</h2><p>设备将在 3 秒后重启并连接新网络。</p></div>"));
  delay(3000);
  ESP.restart();
}

void handleForget() {
  store::clear_wifi();
  server.send(200, "text/html; charset=utf-8",
              page("<div class='card'><h2>已清除 Wi-Fi 配置</h2><p>设备将在 2 秒后重启并进入配网模式。</p></div>"));
  delay(2000);
  ESP.restart();
}

void handlePiStarPage() {
  String body;
  body += F("<div class='card'><h2>Pi-Star 连接设置</h2><form method='POST' action='/pistar-save'>");
  body += F("<label>Pi-Star 主机地址（可填 pi-star.local 或手动 IP，例如 192.168.1.50）</label>");
  body += "<input name='host' value='" + esc(store::ps_host()) + "'>";
  body += String("<label>用户名</label><input name='user' value='") + esc(store::ps_user()) + "'>";
  body += String("<label>密码</label><input name='pass' type='text' value='") + esc(store::ps_pass()) + "'>";
  body += String("<label><input type='checkbox' name='https' value='1' style='width:auto' ") +
          (store::ps_use_https() ? "checked" : "") + "> 使用 HTTPS（Pi-Star OS 自签证书）</label>";
  body += String("<label><input type='checkbox' name='flip' value='1' style='width:auto' ") +
          (store::ui_display_flip() ? "checked" : "") +
          "> 屏幕显示 180° 翻转（显示与触摸一起旋转）</label>";
  body += F("<button type='submit'>保存</button></form>");
  body += F("<p class='muted'>说明：Pi-Star OS 2026 的管理面板使用自签证书，终端在客户端侧跳过证书校验。账号默认为 pi-star / raspberry，首次登录后请在面板内改密。</p>");
  body += F("</div><div class='card'><h3>接口绑定状态</h3><table>");
  for (int r = 0; r < ROLE_MAX; ++r) {
    String b = store::binding((pistar_role_t)r);
    uint8_t v = store::verif((pistar_role_t)r);
    const char* state = (v == VERIF_OK) ? "<span class='ok'>已验证</span>"
                      : (v == VERIF_PROBE) ? "已探测（语义待确认）" : "<span class='bad'>未验证</span>";
    body += "<tr><td>" + String(PISTAR_ROLES[r].label) + "</td><td><code>" +
            esc(b.length() ? b : String("—")) + "</code></td><td>" + state + "</td></tr>";
  }
  body += F("</table></div><div class='card'><a class='btn' href='/'>返回状态页</a></div>");
  server.send(200, "text/html; charset=utf-8", page(body));
}

void handlePiStarSave() {
  String host = server.arg("host");
  host.trim();
  String user = server.arg("user");
  user.trim();
  String pass = server.arg("pass");
  bool https = server.hasArg("https");

  if (host.length()) store::set_ps_host(host);
  if (user.length()) store::set_ps_user(user);
  store::set_ps_pass(pass);
  store::set_ps_use_https(https);
  {
    bool flip = server.hasArg("flip");
    store::set_ui_display_flip(flip);
    lcd.setDisplayFlip(flip);
  }

  server.send(200, "text/html; charset=utf-8",
              page("<div class='card'><h2>已保存</h2><p>Pi-Star 连接参数已更新，终端将在下次刷新时使用新设置。</p>"
                   "<div><a class='btn' href='/pistar'>返回</a><a class='btn' href='/'>状态页</a></div></div>"));
}

void handlePiStarCheck() {
  String msg;
  bool ok = pistar::quick_check(msg);
  server.sendHeader("Location", "/");
  server.send(303, "text/plain; charset=utf-8", ok ? ("OK: " + msg) : ("ERR: " + msg));
}

void handleReboot() {
  server.send(200, "text/html; charset=utf-8",
              page("<div class='card'><h2>终端即将重启</h2><p>请稍候几秒后重新连接热点或访问本机 IP。</p></div>"));
  delay(1500);
  ESP.restart();
}

void handleNotFound() {
  if (wifi::ap_active()) {
    server.sendHeader("Location", String("http://") + wifi::ap_ip() + "/");
    server.send(302, "text/plain", "Redirecting to setup portal");
  } else {
    server.send(404, "text/plain; charset=utf-8", "Not found. 打开 /wifi 配置 Wi-Fi, /pistar 配置 Pi-Star。");
  }
}

} // namespace

namespace portal {

void begin() {
  if (serverStarted) return;

  server.on("/", HTTP_GET, handleRoot);
  server.on("/battery-trace", HTTP_GET, handleBatteryTrace);
  server.on("/wifi", HTTP_GET, handleWifiPage);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/forget", HTTP_GET, handleForget);
  server.on("/pistar", HTTP_GET, handlePiStarPage);
  server.on("/pistar-save", HTTP_POST, handlePiStarSave);
  server.on("/pistar-check", HTTP_GET, handlePiStarCheck);
  server.on("/reboot", HTTP_GET, handleReboot);
  server.onNotFound(handleNotFound);
  server.begin();

  if (wifi::ap_active()) {
    IPAddress apIp = WiFi.softAPIP();
    dnsStarted = dnsServer.start(53, "*", apIp);
  }
  serverStarted = true;
  LOG_PRINTLN("[WEB] HTTP 服务已启动");
}

void loop() {
  if (dnsStarted) dnsServer.processNextRequest();
  server.handleClient();
}

bool started() { return serverStarted; }

} // namespace portal
