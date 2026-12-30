#pragma once

#include <Arduino.h>
#include "pistar_api.h"
#include "http_mini.h"

/*
 * Pi-Star MCP 客户端
 * ==================================================================
 * 设计原则:
 *   1. 不臆造 API: 所有端点都来自 (a) 官方文档已确认的事实, 或
 *      (b) 运行时对真实设备探测得到的结果。
 *   2. 认证机制未知: 登录会尝试多种常见形态 (JSON / 表单 / 不同字段名),
 *      并以 "拿到会话 Cookie 且再次访问首页不再返回登录页" 作为成功判据。
 *   3. 每一步都有可观测的状态码与消息, 界面如实展示, 不美化。
 * ==================================================================
 */
namespace pistar {

struct ConnState {
  bool   reachable = false;    // 主机可达
  bool   logged    = false;    // 已建立会话
  bool   busy      = false;    // 正在执行耗时操作
  String busyMsg   = "";       // 正在做什么
  String lastMsg   = "";       // 最近一次操作结果
  int    lastCode  = 0;        // 最近一次 HTTP 状态码
  String host      = "";       // 配置中的主机名
  String ip        = "";       // 解析到的 IP
  uint32_t lastOk  = 0;        // 最近一次成功时间 (millis)
  PiStarBackend backend = PiStarBackend::UNKNOWN;  // V0.6.18: 自动识别的后台系统类型
};

void   begin();
void   loop();
ConnState  state();        // 线程安全快照 (值返回)

/* V0.6.18: 后台系统类型查询 (自动识别, 首次连通后确定) */
PiStarBackend backend();
const char*   backend_name(PiStarBackend b);   // 稳定的中文/英文简称, 供 UI 与日志
bool          ensure_backend();               // 尝试识别, 已识别则直接返回 true

/* 快速连通性检查 (用于门户) */
bool quick_check(String& message);

/* 登录: 自动尝试候选端点与多种请求形态 */
bool login(const String& user, const String& pass);

/* 使用手动提供的 Cookie (从浏览器开发者工具复制) */
void   set_manual_cookie(const String& cookie);

/* 通用请求 (自动附带会话 Cookie) */
bool   request(const String& method, const String& path, const String& body,
               const String& contentType, HttpResponse& resp);

/* V0.6.20: 老版 Pi-Star / J-Star 专用请求。
 * 这些系统的 /admin 走 nginx HTTP Basic Auth (非 Pi-Star OS 的会话 Cookie),
 * 凭据编译期固化于 pistar_credentials.h (pi-star/raspberry, 与设置页解耦),
 * 通常监听 HTTP:80。先试 http, 连接失败再试 https。
 * cookie 由调用方跨 GET/POST/ajax 保持 (PHPSESSID + update_offset)。 */
bool   legacy_request(const String& method, const String& path, const String& body,
                      const String& contentType, const String& cookie,
                      HttpResponse& resp);

/* 读取某个角色的数据 (使用已绑定的路径) */
bool   read_role(pistar_role_t role, HttpResponse& resp);

/* 写入配置并回读校验: 返回 0=未测试 1=成功 2=写入后回读不一致 3=请求失败 */
uint8_t write_and_verify(pistar_role_t role, const String& jsonBody,
                          const String& keyPath, const String& expectValue,
                          String& detail);

/* 接口发现: 抓取首页与 JS bundle, 提取候选 API 路径 */
bool   discover();
int    discovered_count();
String discovered_path(int i);
int    discovered_score(int i);

/* 绑定某个角色到某个已发现的路径 */
bool   bind(pistar_role_t role, const String& path);

/* 读取某个角色对应的接口路径 (已绑定则返回, 否则返回候选表第一项) */
String path_for(pistar_role_t role);

} // namespace pistar
