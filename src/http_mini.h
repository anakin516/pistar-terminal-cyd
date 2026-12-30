#pragma once

#include <Arduino.h>

/*
 * 轻量 HTTP / HTTPS 客户端
 * ---------------------------------------------------------------
 * 为什么不用 HTTPClient:
 *   Pi-Star MCP 使用自签证书, 且会话需要精确控制 Cookie 与重定向;
 *   这里自行实现以便完整掌控 Set-Cookie / Location / chunked 解码。
 */
struct HttpResponse {
  int    code       = 0;       // HTTP 状态码, 0 表示连接层失败
  String body       = "";      // 响应正文
  String err        = "";      // 错误描述
  String setCookie  = "";      // 原始 Set-Cookie 头
  String contentType= "";      // Content-Type
  String location   = "";      // Location (重定向)
  bool   chunked    = false;

  bool ok() const { return code > 0; }
  bool json() const { return contentType.indexOf("json") >= 0; }
};

namespace httpmini {

/* 执行一次请求, 内部自动跟随最多 3 次重定向
 * hostHeader: 可选的 Host 头覆盖 (用 IP 连接但保持 pi-star.local 主机名时使用)
 * basicAuth:  可选 HTTP Basic Auth 凭据 "user:pass" (老版 Pi-Star / J-Star 的
 *             /admin 走 nginx auth_basic; Pi-Star OS 不用, 留空即可) */
bool request(const String& method,
             const String& url,
             const String& body,
             const String& contentType,
             const String& cookie,
             HttpResponse& resp,
             uint16_t maxBody = 32768,
             uint16_t timeoutMs = 6000,
             const String& hostHeader = "",
             const String& basicAuth = "");

String urlEncode(const String& s);

/* 从 "Set-Cookie: a=b; Path=/" 中取出 "a=b" */
String extractCookieValue(const String& setCookieHeader, const String& name);

} // namespace httpmini
