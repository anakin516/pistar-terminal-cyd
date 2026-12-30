#pragma once

#include <Arduino.h>
#include "pistar_api.h"
#include "ui_font.h"

/*
 * 界面状态与页面定义 (V0.6 · 2.8 寸 320x240 移植版)
 * ------------------------------------------------------------------
 * 固定结构: 顶部状态栏 (22) + 中央内容区 (170) + 底部导航 (40, 加高便于手指触摸)
 * 主导航: 监控 / 记录 / 设置  (3 个标签)
 * 覆盖页: Wi-Fi 配网 / 配置方案 / 记录详情 / 键盘
 *
 * 相比 4 寸版删除的页面: 电台页、网络页、通话组页、接口发现页。
 * 电台设置与站点位置的编辑功能、网络与系统状态页一并移除;
 * 其中仍有价值的信息 (本机 IP / Wi-Fi / 配网热点 / CPU / 内存 / 温度 /
 * 运行时间) 已并入监控页与设置页, 不丢失。
 */
enum PageId {
  PAGE_MONITOR = 0,   // 监控: 空闲时钟 / 通联 (按数字模式自适应)
  PAGE_RECORDS,       // 最近通联记录
  PAGE_SETTINGS,      // 设置 (配网/亮度/翻转/登录/方案/更新/电源)
  PAGE_WIFI,          // 覆盖页: 屏上 Wi-Fi 配网
  PAGE_PROFILE,       // 覆盖页: 配置方案 (Pi-Star Profiles, 一键切换数字制式)
  PAGE_DETAIL,        // 覆盖页: 单条通联记录详情
  PAGE_COUNT
};

#define NAV_PAGE_COUNT 3

/* 每页条目数 (渲染与触摸共用, 改一处即可) */
#define UI_RECS_PER_PAGE      5
#define UI_PROFILES_PER_PAGE  4
#define UI_WIFI_PER_PAGE      5

/*
 * 一条通联记录 / 当前活动条目
 * 所有字段都来自 Pi-Star /api/activity 的实际响应; 缺失的字段保持空串,
 * 界面显示为 "—", 绝不填充猜测值。
 */
struct ActivityEntry {
  bool  valid    = false;
  char  mode[16]     = "";
  char  callsign[24] = "";
  char  target[40]   = "";
  char  targetType[16] = "";   // group / user / ...
  char  source[16]   = "";     // rf / network / ...
  int   slot         = 0;      // DMR TS 1/2, 其它模式 0
  char  status[16]   = "";     // in_progress / complete
  float duration     = -1.0f;  // 秒 (接口值)
  float loss         = -1.0f;
  float ber          = -1.0f;
  unsigned long startEpoch = 0; // 由 timestamp 解析的 UTC 秒 (用于计时)
  char  timeText[12] = "";     // 本地时间 HH:MM:SS
  char  dateText[12] = "";     // 本地日期 MM-DD

  // 模式专属扩展字段 (来自 extra 对象; 缺失为空)
  char  srcId[16]    = "";     // DMR / NXDN 源 ID
  char  via[24]      = "";     // 中继/网络
  char  name[32]     = "";     // 通话者别名 (extra.name, 呼号库/用户设置的名字)
  char  country[24]  = "";     // 通话者国家代码 (extra.from, 如 cn / jp / us)
  char  dgid[16]     = "";     // YSF DG-ID
  char  nac[16]      = "";     // P25 NAC
  char  ran[16]      = "";     // NXDN RAN
  char  urcall[24]   = "";     // D-Star
  char  rpt1[24]     = "";     // D-Star
  char  rpt2[24]     = "";     // D-Star
  char  reflector[32] = "";    // D-Star / YSF / M17 房间
  char  module[16]   = "";     // D-Star / M17 模块
  char  text[96]     = "";     // POCSAG 消息 / 备注
  float rssi         = -1.0f;
  bool  fromRf       = false;
};

struct MonitorData {
  bool   valid   = false;
  bool   onAir   = false;
  bool   demo    = false;      // 演示数据标记 (顶栏会显示 "演示")
  char   caller[48]  = "";
  char   tg[32]      = "";
  char   mode[24]    = "";
  bool   ts1     = false;
  bool   ts2     = false;
  char   txFreq[20]  = "";
  char   rxFreq[20]  = "";
  float  ber     = -1.0f;
  float  loss    = -1.0f;
  float  cpu     = -1.0f;
  float  mem     = -1.0f;
  float  disk    = -1.0f;
  float  temp    = -1.0f;
  unsigned long uptime = 0;
  unsigned long stamp   = 0;    // 最近一次成功读取时间
  char   enabledModes[64] = ""; // config.modes 中为 true 的模式, 逗号分隔
};

struct RadioData {
  bool valid    = false;
  char hw[64]     = "";
  char callsign[40] = "";
  char radioId[20] = "";
  char nxdnId[20]  = "";
  char rx[20]      = "";
  char tx[20]      = "";
  bool duplex   = true;
};

struct LocationData {
  bool valid = false;
  char desc[96] = "";
  double lat = 0.0;
  double lon = 0.0;
  bool hasLat = false;
  bool hasLon = false;
};

struct LinkItem {
  char name[48] = "";
  char tg[24]   = "";
  bool dynamic  = false;
};

/* 配置方案 (Pi-Star /admin/api/profiles 的槽位数据) */
struct ProfileItem {
  int  slot = 0;
  bool empty = true;
  char name[40] = "";
  char modes[48] = "";     // 该方案启用的模式, 如 "DMR" / "DMR,P25"
  char callsign[16] = "";
  char rx[16] = "";        // MHz 文本 "430.700"
  char tx[16] = "";        // MHz 文本 "439.700"
  char saved[24] = "";     // 本地保存时间 "MM-DD HH:MM"
};

struct SysData {
  bool valid = false;
  char version[48]   = "";
  char hostname[48]  = "";
  char services[160] = "";
};

/* 软件包更新任务状态 (POST /admin/api/updates/packages + 轮询 /admin/api/updates/status) */
struct UpdateInfo {
  bool running = false;         // 后台更新任务进行中 (已提交 / 轮询中)
  bool hasResult = false;       // 最近一次任务已结束
  bool ok = false;              // 最近一次结果是否成功
  unsigned long resultSeq = 0;  // 每次任务结束自增, UI 用来只提示一次
  unsigned long elapsedSec = 0; // 已运行秒数 (running 时有效)
  unsigned long finishedAt = 0; // 结束时刻 millis()
  char operation[16] = "";      // packages / check / pistar / rollback / firmware
  char title[24] = "";          // 操作中文名
  char detail[96] = "";         // 运行中: output 最后一行; 结束: 中文结果摘要
};

/* 电源操作 (重启 / 关闭 Pi-Star) 状态 */
struct PowerState {
  int pending = 0;              // 已点一次待确认: 612=重启 613=关闭
  unsigned long pendingAt = 0;
  int recent = 0;               // 已发送的动作: 612=重启 613=关闭
  unsigned long recentAt = 0;
};

namespace ui {

/* 全局界面状态 */
extern PageId current_page;
extern bool     dirty;
extern char     toast_msg[96];
extern unsigned long toast_until;
extern int      rec_page;       // 记录页当前页
extern int      detail_index;   // 详情页显示的记录下标

/* 键盘状态 (仅用于 Wi-Fi 密码输入) */
struct KeyboardState {
  bool  active = false;
  bool  caps = false;
  char  buffer[64] = "";
};
extern KeyboardState kbd;

/* Wi-Fi 配网页状态 */
struct WifiState {
  int  selected = -1;            // 选中的扫描结果索引
  char password[64] = "";
  bool scanning = false;         // 异步扫描进行中
  int  page = 0;                 // 扫描结果页码
  char ssid[36] = "";
};
extern WifiState wifist;

/* 配置方案页状态 */
struct ProfileState {
  int  page = 0;
  bool saveMode = false;      // 保存当前设置到所选槽位
  int  pendingLoad = 0;       // 二次确认加载的槽位号 (0=无)
  unsigned long pendingLoadAt = 0;
  int  pendingSave = 0;       // 二次确认覆盖保存的槽位号 (0=无)
  unsigned long pendingSaveAt = 0;
};
extern ProfileState prof;
extern PowerState power;

/* 生命周期 */
void begin();
void loop();
void mark_dirty();
void toast(const char* msg);
void goto_page(PageId p);

/* 渲染 (ui_render.cpp) */
void render();
void draw_status_bar();
void draw_tabbar();
void draw_page_monitor();
void draw_page_records();
void draw_page_settings();
void draw_page_wifi();
void draw_page_profile();
void draw_page_detail();
void draw_keyboard();

/* 触摸 (ui_input.cpp) */
void handle_touch();
void on_zone(uint16_t id, int tx, int ty);

/* 绘图基元 */
void panel(int x, int y, int w, int h, uint16_t color);
void panel_outline(int x, int y, int w, int h, uint16_t color);
void label(int x, int y, const char* text, uint16_t color, uint8_t size = uifont::FONT_BODY);
void label_right(int right_x, int y, const char* text, uint16_t color, uint8_t size = uifont::FONT_BODY);
void value_line(int x, int y, int label_w, const char* name, const char* value,
                uint16_t nameColor, uint16_t valueColor, uint8_t size = uifont::FONT_BODY);
void button(int x, int y, int w, int h, const char* caption, uint16_t id,
            bool active = false, uint16_t bg = 0xFFFF);
void badge(int x, int y, const char* text, uint16_t bg, uint16_t fg);
void hline(int x, int y, int w, uint16_t color);

/* 触摸热区登记 */
void push_zone(int x, int y, int w, int h, uint16_t id);
void clear_zones();
bool hit_zone(int x, int y, uint16_t& id);

/* 屏幕与亮度 */
void set_brightness(uint8_t v);
uint8_t brightness();

} // namespace ui
