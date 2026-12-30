#include "http_mini.h"

#include <WiFi.h>
#include <WiFiClientSecure.h>

#include "str_util.h"
#include "project_config.h"

namespace httpmini {

/* Base64 编码 (HTTP Basic Auth 用). 小而自包含, 不依赖外部库。 */
static String base64_encode(const String& in) {
  static const char* TBL = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  String out;
  out.reserve(((in.length() + 2) / 3) * 4);
  size_t i = 0;
  while (i + 2 < in.length()) {
    uint32_t v = ((uint32_t)(uint8_t)in[i] << 16) | ((uint32_t)(uint8_t)in[i+1] << 8) | (uint8_t)in[i+2];
    out += TBL[(v >> 18) & 0x3F]; out += TBL[(v >> 12) & 0x3F];
    out += TBL[(v >> 6) & 0x3F];  out += TBL[v & 0x3F];
    i += 3;
  }
  size_t rem = in.length() - i;
  if (rem == 1) {
    uint32_t v = (uint32_t)(uint8_t)in[i] << 16;
    out += TBL[(v >> 18) & 0x3F]; out += TBL[(v >> 12) & 0x3F]; out += "==";
  } else if (rem == 2) {
    uint32_t v = ((uint32_t)(uint8_t)in[i] << 16) | ((uint32_t)(uint8_t)in[i+1] << 8);
    out += TBL[(v >> 18) & 0x3F]; out += TBL[(v >> 12) & 0x3F]; out += TBL[(v >> 6) & 0x3F]; out += "=";
  }
  return out;
}

String urlEncode(const String& s) {
  String out;
  out.reserve(s.length() * 3);
  for (size_t i = 0; i < s.length(); ++i) {
    char c = s[i];
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        c == '-' || c == '_' || c == '.' || c == '~') {
      out += c;
    } else if (c == ' ') {
      out += '+';
    } else {
      char buf[4];
      snprintf(buf, sizeof(buf), "%%%02X", (uint8_t)c);
      out += buf;
    }
  }
  return out;
}

String extractCookieValue(const String& header, const String& name) {
  // header 形如: "session=abc123; Path=/; HttpOnly"
  int start = 0;
  while (start < (int)header.length()) {
    int sep = header.indexOf(';', start);
    String part = (sep < 0) ? header.substring(start) : header.substring(start, sep);
    part.trim();
    int eq = part.indexOf('=');
    if (eq > 0 && trimmed(part.substring(0, eq)) == name) {
      return trimmed(part.substring(eq + 1));
    }
    if (sep < 0) break;
    start = sep + 1;
  }
  return "";
}

/* ------------------------------------------------------------------
 * URL 解析
 * ---------------------------------------------------------------- */
struct UrlParts {
  bool secure = false;
  String host;
  uint16_t port = 80;
  String path = "/";
};

static bool parse_url(const String& url, UrlParts& out) {
  int p = url.indexOf("://");
  if (p < 0) return false;
  String scheme = url.substring(0, p);
  scheme.toLowerCase();
  out.secure = (scheme == "https");
  int q = url.indexOf('/', p + 3);
  String hostPort = (q < 0) ? url.substring(p + 3) : url.substring(p + 3, q);
  out.path = (q < 0) ? "/" : url.substring(q);
  if (out.path.length() == 0) out.path = "/";

  int colon = hostPort.indexOf(':');
  if (colon > 0) {
    out.host = hostPort.substring(0, colon);
    out.port = (uint16_t)hostPort.substring(colon + 1).toInt();
  } else {
    out.host = hostPort;
    out.port = out.secure ? 443 : 80;
  }
  return out.host.length() > 0;
}

/* 绝对化一个 (可能相对的) Location */
static String absolutize(const String& base, const String& location) {
  if (location.length() == 0) return base;
  if (location.startsWith("http://") || location.startsWith("https://")) return location;

  UrlParts bp;
  if (!parse_url(base, bp)) return location;

  if (location.startsWith("/")) {
    String scheme = bp.secure ? "https" : "http";
    String p = (bp.port == 80 || bp.port == 443) ? base.substring(0, base.indexOf('/', base.indexOf("://") + 3))
                                                 : base.substring(0, base.indexOf('/', base.indexOf("://") + 3)) + ":" + String(bp.port);
    (void)p;
    String hostPart = bp.host;
    if ((bp.secure && bp.port != 443) || (!bp.secure && bp.port != 80)) {
      hostPart += ":" + String(bp.port);
    }
    return String(scheme) + "://" + hostPart + location;
  }
  // 相对路径: 用 base 的目录
  int slash = base.lastIndexOf('/');
  String dir = (slash > 0) ? base.substring(0, slash + 1) : base + "/";
  return dir + location;
}

/* ------------------------------------------------------------------
 * 单次请求 (不跟随重定向)
 * ---------------------------------------------------------------- */
static bool do_once(const String& method, const String& url, const String& body,
                    const String& contentType, const String& cookie,
                    HttpResponse& resp, uint16_t maxBody, uint16_t timeoutMs,
                    const String& hostHeader, const String& basicAuth) {
  /* V0.6.23: 跟随重定向时 request() 复用同一 resp 再次调用 do_once。
   * 若不在此清空 body/err, 前一跳 (如 302 的 "Found" 页) 正文会拼到最终
   * 响应前面, 导致 JSON 解析失败。原 4寸项目 V0.8.7 同类修复。 */
  resp.body = "";
  resp.err = "";

  UrlParts u;
  if (!parse_url(url, u)) {
    resp.err = "URL 解析失败";
    return false;
  }

  WiFiClient plain;
  WiFiClientSecure secure;
  WiFiClient* client = &plain;

  if (u.secure) {
    secure.setInsecure();                 // Pi-Star 使用自签证书
    secure.setTimeout(timeoutMs);
    client = &secure;
  } else {
    plain.setTimeout(timeoutMs);
  }

  if (!client->connect(u.host.c_str(), u.port, timeoutMs)) {
    resp.err = String("连接失败: ") + u.host + ":" + String(u.port);
    resp.code = 0;
    return false;
  }

  String req;
  req.reserve(512);
  req += method + " " + u.path + " HTTP/1.1\r\n";
  req += "Host: " + (hostHeader.length() ? hostHeader : u.host);
  if ((u.secure && u.port != 443) || (!u.secure && u.port != 80)) {
    if (!hostHeader.length()) req += ":" + String(u.port);
  }
  req += "\r\n";
  req += "User-Agent: " DEVICE_NAME "\r\n";
  req += "Accept: */*\r\n";
  /* Pi-Star 管理接口的 CSRF 中间件要求写请求带此头 (实机 403:"missing X-Requested-With header") */
  req += "X-Requested-With: XMLHttpRequest\r\n";
  /* 老版 Pi-Star / J-Star 的 /admin 由 nginx auth_basic 保护 (Pi-Star OS 留空) */
  if (basicAuth.length()) req += "Authorization: Basic " + base64_encode(basicAuth) + "\r\n";
  req += "Connection: close\r\n";
  if (cookie.length()) req += "Cookie: " + cookie + "\r\n";
  if (body.length() || method == "POST" || method == "PUT") {
    req += "Content-Type: " + (contentType.length() ? contentType : String("application/json")) + "\r\n";
    req += "Content-Length: " + String(body.length()) + "\r\n";
  }
  req += "\r\n";

  client->print(req);
  if (body.length()) client->print(body);

  // ---- 读取状态行 ----
  unsigned long deadline = millis() + timeoutMs;
  while (!client->available()) {
    if (!client->connected() || millis() > deadline) break;
    delay(2);
  }
  if (!client->available()) {
    resp.err = "等待响应超时";
    client->stop();
    return false;
  }

  String statusLine = client->readStringUntil('\n');
  resp.code = 0;
  {
    int sp = statusLine.indexOf(' ');
    if (sp > 0) {
      String codeStr = statusLine.substring(sp + 1);
      resp.code = codeStr.toInt();
    }
  }
  if (resp.code == 0) {
    resp.err = "无法解析状态行";
    client->stop();
    return false;
  }

  // ---- 读取响应头 ----
  int contentLength = -1;
  resp.setCookie = "";
  resp.contentType = "";
  resp.location = "";
  resp.chunked = false;

  while (true) {
    if (!client->available()) {
      if (millis() > deadline) break;
      delay(2);
      continue;
    }
    String line = client->readStringUntil('\n');
    line.trim();
    if (line.length() == 0) break;   // 头结束

    int colon = line.indexOf(':');
    if (colon <= 0) continue;
    String key = line.substring(0, colon);
    key.trim();
    key.toLowerCase();
    String val = line.substring(colon + 1);
    val.trim();

    if (key == "content-length") contentLength = val.toInt();
    else if (key == "content-type") resp.contentType = val;
    else if (key == "set-cookie") {
      if (resp.setCookie.length()) resp.setCookie += "; ";
      resp.setCookie += val;
    }
    else if (key == "location") resp.location = val;
    else if (key == "transfer-encoding" && lower_copy(val).indexOf("chunked") >= 0) resp.chunked = true;
  }

  // ---- 读取正文 ----
  resp.body.reserve(1024);
  if (resp.chunked) {
    while (true) {
      if (!client->available()) {
        if (millis() > deadline) break;
        delay(2);
        continue;
      }
      String sizeLine = client->readStringUntil('\n');
      sizeLine.trim();
      if (sizeLine.length() == 0) continue;
      int sz = (int)strtol(sizeLine.c_str(), nullptr, 16);
      if (sz <= 0) break;
      if (resp.body.length() + sz > maxBody) sz = maxBody - resp.body.length();
      for (int i = 0; i < sz; ++i) {
        while (!client->available()) {
          if (millis() > deadline) { i = sz; break; }
          delay(1);
        }
        resp.body += (char)client->read();
      }
      client->readStringUntil('\n');   // 丢弃 CRLF
      if (sz <= 0) break;
    }
  } else {
    // 非 chunked: 有 Content-Length 时按长度精确读取 (多读/按 C 字符串追加会把
    // 缓冲区残留字节带进正文, 导致 JSON 解析 InvalidInput);
    // 没有 Content-Length 时退化为读到连接关闭。
    int need = contentLength;
    while (true) {
      if (need == 0) break;
      if (!client->available()) {
        if (client->connected() && millis() < deadline) { delay(2); continue; }
        break;
      }
      int avail = client->available();
      int n = avail > 512 ? 512 : avail;
      if (need > 0 && n > need) n = need;
      uint8_t buf[512];
      int read = client->readBytes(buf, n);
      if (read <= 0) break;
      if (resp.body.length() + read > maxBody) read = maxBody - (int)resp.body.length();
      if (read <= 0) break;
      resp.body.concat((const char*)buf, (unsigned int)read);
      if (need > 0) need -= read;
    }
  }

  client->stop();
  return true;
}

bool request(const String& method, const String& url, const String& body,
             const String& contentType, const String& cookie,
             HttpResponse& resp, uint16_t maxBody, uint16_t timeoutMs,
             const String& hostHeader, const String& basicAuth) {
  String current = url;
  String curMethod = method;
  String curBody = body;
  String savedCookie;            // 重定向过程中保留首个 Set-Cookie
  String savedLocation = "";

  for (int hop = 0; hop < 4; ++hop) {
    if (!do_once(curMethod, current, curBody, contentType, cookie, resp, maxBody, timeoutMs, hostHeader, basicAuth)) {
      return false;
    }
    // 303/302 重定向会清空 do_once 里的 setCookie, 必须跨跳转保留
    if (resp.setCookie.length() && savedCookie.length() == 0) {
      savedCookie = resp.setCookie;
    }
    bool isRedirect = (resp.code == 301 || resp.code == 302 || resp.code == 303 ||
                       resp.code == 307 || resp.code == 308);
    if (!isRedirect || resp.location.length() == 0 || hop == 3) break;

    savedLocation = absolutize(current, resp.location);
    current = savedLocation;

    // 303 See Other (以及 301/302 的 POST) 必须改用 GET 跟随,
    // 否则登录成功后的 303 /admin 会被当成二次 POST
    if (resp.code == 303 || ((resp.code == 301 || resp.code == 302) && curMethod != "GET")) {
      curMethod = "GET";
      curBody = "";
    }
  }
  if (savedCookie.length()) resp.setCookie = savedCookie;
  if (savedLocation.length()) resp.location = savedLocation;
  return true;
}

} // namespace httpmini
