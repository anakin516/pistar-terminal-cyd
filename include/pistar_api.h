#pragma once

/*
 * ===========================================================================
 * Pi-Star OS 2026.12.12.1 接口契约表 (V0.3, 已对真实设备验证)
 * ===========================================================================
 *
 * 验证方式: 2026-12-15 对局域网内真实 Pi-Star OS 2026.12.12.1 (MCP 2026.12.11.4)
 * 逐条抓包确认, 所有路径/方法/请求体/响应字段均来自实机响应, 不是推测。
 *
 * 1) 传输: 管理面板走 HTTPS (自签证书), 端口 443; 80 端口 302 跳转到 443。
 * 2) 登录: POST /login, application/x-www-form-urlencoded
 *          body: username=<用户>&password=<密码>&keep=1
 *     成功: 303 See Other -> /admin, 并下发 Set-Cookie:
 *          __Host-pistar-xxxx=<64位十六进制>; Path=/; HttpOnly; Secure; SameSite=Strict
 *          无需 CSRF token。之后所有请求带该 Cookie 即可访问 /admin 与 /admin/api/*。
 * 3) 公开数据接口 (无需登录):
 *      GET /api/activity?limit=N   -> {config:{callsign,txFrequency,rxFrequency,duplex,
 *                                      hwInterface,modes{},qsoMap{lat,lon,...}}, entries:[...]}
 *      GET /api/system/metrics     -> {hostname,uptime,cpuTemp,cpuUsage,memTotal,memFree,
 *                                      diskTotal,diskFree}
 *      GET /api/supervisor/health  -> {alerts:[]}
 *      GET /api/features           -> {customText,liveRoute,modemStatus,...}
 * 4) 管理接口 (需登录):
 *      GET  /admin/api/system/info         -> {osName,osVersion,mcpVersion,hostname,model,...}
 *      GET  /admin/api/radio/settings      -> {schema:[...], values:{key:value,...}}
 *      POST /admin/api/apply               body {"radio":{key:value,...}} 局部写入, 未给出的键不变
 *                                          -> {status:"ok",applied:["radio"],restarted:[...]}
 *      GET  /admin/api/supervisor/status   -> {mmdvmhost:"running",...}
 *      GET  /admin/api/network/status      -> {wifi:{ssid,ipAddress,signal,...},...}
 *      GET  /admin/api/hardware/selection  -> {hwInterface,modems[],duplexMode,...}
 *      GET  /admin/api/services            -> [{name,displayName,enabled,...}]
 *      GET  /api/links                     -> {admin,dmr:{brandmeister,tgif},gateways[],keys}
 *      GET  /api/links/brandmeister        -> {network,static:[{slot,talkgroup}],dynamic:[...]}
 *      POST /admin/api/system/reboot       -> 重启主机
 *      GET  /admin/api/profiles            -> {active,activeChanged,slots:[{slot,empty,name,
 *                                              saved,callsign,rxFrequency,txFrequency,modes[]}]}
 *      POST /admin/api/profiles/{n}/load   -> 加载配置方案 (数字制式随方案切换, 服务重启)
 *      POST /admin/api/profiles/{n}/save   body {"name":"..."} 保存当前设置到槽位
 *      (以上 profiles 接口来自设备后台 profiles.js, 2026-12-15 实机 GET 验证)
 *      POST /admin/api/system/shutdown     -> 关闭主机 (官方 system.js, 倒计时 20s 安全断电)
 *      POST /admin/api/updates/packages    -> 启动软件包更新 (官方 updates.js; 409=已有任务在跑)
 *      GET  /admin/api/updates/status      -> {status:running|complete|error, operation, output}
 *      (updates 接口: 实机 GET /status 200; POST /updates/check 实机 202/轮询 complete
 *       验证流程; POST /packages 与 /shutdown 依据官方前端 JS, 未在实机触发以免中断设备)
 *
 * 重要 (2026-12-15 实机验证): 所有 /admin/api/* 的 POST/PUT 写请求必须携带
 *      X-Requested-With: XMLHttpRequest, 否则被 CSRF 中间件直接 403
 *      {"error":"missing X-Requested-With header"} (http_mini 已统一附带)。
 *
 * 写入闭环: POST /admin/api/apply -> 重新 GET /admin/api/radio/settings 比对 values[键]。
 * 未登录时 /admin/api/* 返回 401 {"error":"authentication required"}。
 * ===========================================================================
 */

#include <Arduino.h>

/* ---- 后端系统类型 (V0.6.18: 开机自动识别) ----------------------------
 * 三套系统的仪表盘 API 互不兼容, 启动时按特征端点探测后选择对应读取器。
 *   PISTAR_OS     Pi-Star OS 2026 (MCP),  JSON REST, 本固件原有路径
 *   PISTAR_CLASSIC 老版 Pi-Star 4.x (PHP), 唯一 JSON = /api/last_heard.php
 *   JSTAR         J-Star (BI7JTA 桌面版 Pi-Star, 用 WPSD dashboard),
 *                 JSON = /api/?limit=N —— 兼容 WPSD 同源面板
 *   UNKNOWN       尚未识别/识别失败, 默认按 PISTAR_OS 处理 (向后兼容)
 * ---------------------------------------------------------------------- */
enum class PiStarBackend : uint8_t {
  UNKNOWN = 0,
  PISTAR_OS = 1,
  PISTAR_CLASSIC = 2,
  JSTAR = 3
};

/* ---- 实际端点 (已实机验证) ---- */
#define PSP_PATH_LOGIN        "/login"
#define PSP_PATH_METRICS      "/api/system/metrics"
#define PSP_PATH_ACTIVITY     "/api/activity"
#define PSP_PATH_HEALTH       "/api/supervisor/health"
#define PSP_PATH_FEATURES     "/api/features"
#define PSP_PATH_LINKS        "/api/links"
#define PSP_PATH_LINKS_BM     "/api/links/brandmeister"
#define PSP_PATH_LINKS_TGIF   "/api/links/tgif"

/* 老版 Pi-Star 4.x / J-Star 的 last-heard JSON (匿名可读, 无需登录) */
#define PSP_LEGACY_LASTHEARD  "/api/last_heard.php"
#define PSP_JSTAR_API         "/api/"

/* V0.6.19: 老版 Pi-Star 4.x / J-Star 的软件包更新端点 (PHP 表单 + Basic Auth)。
 * 触发: POST /admin/update.php  body=confirm_update=1 (+ 新版需 csrf_token)
 * 进度: GET  /admin/update.php?ajax  -> 增量日志文本 (nl2br HTML 片段), 非 JSON。
 * 依据 AndyTaylorTweet/Pi-Star_DV_Dash admin/update.php 源码; J-Star/WPSD 同族
 * 推断 (其 admin/update.php 存在但未取到正文, 未实机验证)。 */
#define PSP_LEGACY_UPDATE     "/admin/update.php"

#define PSP_ADM_RADIO         "/admin/api/radio/settings"
#define PSP_ADM_APPLY         "/admin/api/apply"
#define PSP_ADM_SYSINFO       "/admin/api/system/info"
#define PSP_ADM_SUPERVISOR    "/admin/api/supervisor/status"
#define PSP_ADM_NETWORK       "/admin/api/network/status"
#define PSP_ADM_HARDWARE      "/admin/api/hardware/selection"
#define PSP_ADM_SERVICES      "/admin/api/services"
#define PSP_ADM_MODES_CONFIG  "/admin/api/modes/config"
#define PSP_ADM_PROFILES      "/admin/api/profiles"
#define PSP_ADM_PROFILE_LOAD  "/admin/api/profiles/%d/load"
#define PSP_ADM_PROFILE_SAVE  "/admin/api/profiles/%d/save"
#define PSP_ADM_SETUP         "/admin/api/setup/status"
#define PSP_ADM_REBOOT        "/admin/api/system/reboot"
#define PSP_ADM_SHUTDOWN      "/admin/api/system/shutdown"
#define PSP_ADM_UPDATES_PKG   "/admin/api/updates/packages"
#define PSP_ADM_UPDATES_STATUS "/admin/api/updates/status"

typedef enum {
    ROLE_LOGIN = 0,   // 登录 / 会话
    ROLE_STATUS,      // 实时监控数据 (活动记录)
    ROLE_RADIO,       // 电台配置
    ROLE_LOCATION,    // 站点位置
    ROLE_LINKS,       // 通话组 / 链路管理
    ROLE_SYSTEM,      // 系统信息
    ROLE_RESTART,     // 重启主机
    ROLE_MAX
} pistar_role_t;

/* 每个角色的功能是否已在实机验证通过 */
typedef enum {
    VERIF_NONE = 0,   // 未验证
    VERIF_PROBE,      // 已探测到响应
    VERIF_OK          // 已实机验证并读回校验通过
} pistar_verif_t;

struct pistar_role_desc_t {
    const char* key;        // NVS 中存储绑定路径的键名
    const char* label;      // 中文名称
    const char* method;     // HTTP 方法
    const char* note;       // 说明
};

static const pistar_role_desc_t PISTAR_ROLES[ROLE_MAX] = {
    {"login",    "登录会话", "POST", "POST /login (表单, 会话 Cookie)"},
    {"status",   "实时监控", "GET",  "GET /api/activity + /api/system/metrics"},
    {"radio",    "电台配置", "GET",  "GET /admin/api/radio/settings"},
    {"location", "站点位置", "GET",  "GET /admin/api/radio/settings"},
    {"links",    "链路管理", "GET",  "GET /api/links + /api/links/brandmeister"},
    {"system",   "系统信息", "GET",  "GET /admin/api/system/info"},
    {"restart",  "重启主机", "POST", "POST /admin/api/system/reboot"},
};

/*
 * 各角色的默认端点 (已实机验证)。
 * 仍保留 "绑定" 机制: 若用户在 NVS 中绑定了别的路径则优先用绑定值,
 * 这样后续 Pi-Star OS 升级改路径时无需重新编译固件。
 */
static const char* const PISTAR_CANDIDATE_LOGIN[] = {
    "/login", nullptr
};

static const char* const PISTAR_CANDIDATE_STATUS[] = {
    "/api/activity?limit=10", "/api/activity", nullptr
};

static const char* const PISTAR_CANDIDATE_RADIO[] = {
    "/admin/api/radio/settings", nullptr
};

static const char* const PISTAR_CANDIDATE_LOCATION[] = {
    "/admin/api/radio/settings", nullptr
};

static const char* const PISTAR_CANDIDATE_LINKS[] = {
    "/api/links", "/api/links/brandmeister", nullptr
};

static const char* const PISTAR_CANDIDATE_SYSTEM[] = {
    "/admin/api/system/info", nullptr
};

static const char* const PISTAR_CANDIDATE_RESTART[] = {
    "/admin/api/system/reboot", nullptr
};

static const char* const* const PISTAR_CANDIDATES[ROLE_MAX] = {
    PISTAR_CANDIDATE_LOGIN, PISTAR_CANDIDATE_STATUS, PISTAR_CANDIDATE_RADIO,
    PISTAR_CANDIDATE_LOCATION, PISTAR_CANDIDATE_LINKS, PISTAR_CANDIDATE_SYSTEM,
    PISTAR_CANDIDATE_RESTART
};

/*
 * 接口发现页探测的候选项 (全部为真实端点, 逐个 GET 检查状态码)
 */
static const char* const PISTAR_DISCOVERY_PATHS[] = {
    "/api/system/metrics",
    "/api/activity?limit=1",
    "/api/features",
    "/api/supervisor/health",
    "/api/links",
    "/api/links/brandmeister",
    "/admin/api/system/info",
    "/admin/api/radio/settings",
    "/admin/api/services",
    "/admin/api/supervisor/status",
    "/admin/api/network/status",
    "/admin/api/hardware/selection",
    "/admin/api/setup/status",
    nullptr
};

/*
 * JSON 字段别名表 —— 保留给 NVS 键路径缓存与兜底取值使用。
 * 当前版本主路径直接按真实字段名解析 (见 app_data.cpp), 这里仅作兼容。
 */
struct pistar_field_alias_t {
    const char* group;      // 数据组: monitor / radio / location / system
    const char* label;      // 中文显示名
    const char* keys;       // ';' 分隔的别名, 大小写不敏感匹配
};

static const pistar_field_alias_t PISTAR_FIELD_ALIASES[] = {
    {"monitor", "通联呼号",   "callsign;caller"},
    {"monitor", "通话组",     "target;talkgroup"},
    {"monitor", "模式",       "mode"},
    {"monitor", "时隙1",      "ts1"},
    {"monitor", "时隙2",      "ts2"},
    {"monitor", "发射频率",   "txfrequency"},
    {"monitor", "接收频率",   "rxfrequency"},
    {"monitor", "误码率",     "ber"},
    {"monitor", "丢包率",     "loss"},
    {"radio",   "硬件接口",   "hwInterface;hardware"},
    {"radio",   "呼号",       "callsign"},
    {"radio",   "Radio ID",   "dmrId;radioid"},
    {"radio",   "NXDN ID",    "nxdnId"},
    {"radio",   "单双工",     "duplex"},
    {"radio",   "接收频率",   "rxFrequency"},
    {"radio",   "发射频率",   "txFrequency"},
    {"location","位置描述",   "description;location"},
    {"location","纬度",       "latitude;lat"},
    {"location","经度",       "longitude;lon"},
    {"system",  "系统版本",   "osVersion;version"},
    {"system",  "主机名",     "hostname"},
    {"system",  "CPU 使用率", "cpuUsage;cpu"},
    {"system",  "内存使用率", "mem"},
    {"system",  "磁盘使用率", "disk"},
    {"system",  "CPU 温度",   "cpuTemp;temp"},
    {"system",  "运行时间",   "uptime"},
    {"system",  "服务状态",   "services"},
};

static const uint8_t PISTAR_FIELD_ALIAS_COUNT =
    sizeof(PISTAR_FIELD_ALIASES) / sizeof(PISTAR_FIELD_ALIASES[0]);

/* 可写字段 —— 对应 POST /admin/api/apply 中 "radio" 对象的键 */
struct pistar_writable_t {
    const char* label;      // 中文标签
    const char* group;      // 数据组 (radio / location)
    const char* keys;       // 真实字段名
    const char* type;       // text | number | bool | readonly
};

static const pistar_writable_t PISTAR_WRITABLE[] = {
    {"呼号",      "radio",   "callsign",    "text"},
    {"Radio ID",  "radio",   "dmrId",       "text"},
    {"NXDN ID",   "radio",   "nxdnId",      "text"},
    {"接收频率",  "radio",   "rxFrequency", "freq"},
    {"发射频率",  "radio",   "txFrequency", "freq"},
    {"单双工",    "radio",   "duplex",      "bool"},
    {"硬件接口",  "radio",   "hwInterface", "readonly"},
    {"位置描述",  "location","description", "text"},
    {"纬度",      "location","latitude",    "text"},
    {"经度",      "location","longitude",   "text"},
};

static const uint8_t PISTAR_WRITABLE_COUNT =
    sizeof(PISTAR_WRITABLE) / sizeof(PISTAR_WRITABLE[0]);

/* 需要登录才能访问的角色 */
static inline bool pistar_role_needs_auth(pistar_role_t role) {
    return role != ROLE_LOGIN && role != ROLE_STATUS && role != ROLE_LINKS;
}
