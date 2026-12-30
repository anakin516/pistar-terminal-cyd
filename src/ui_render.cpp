#include "ui.h"

#include <time.h>

#include "app_data.h"
#include "battery.h"
#include "board_lgfx.hpp"
#include "config_store.h"
#include "display.h"
#include "flags/flags.h"
#include "log.h"
#include "pistar_client.h"
#include "project_config.h"
#include "str_util.h"
#include "wifi_manager.h"

/* 全局显示实例 (ui_input.cpp 共享) */
LGFX lcd;

/*
 * 离屏帧缓冲 (PSRAM): 整屏先在内存里画完, 最后一次性推送到屏幕,
 * 彻底消除逐块刷新带来的频闪与撕裂。
 */
static LGFX_Sprite uiCanvas;
static bool        s_canvasOk = false;

static inline LovyanGFX& G() {
  return s_canvasOk ? (LovyanGFX&)uiCanvas : (LovyanGFX&)lcd;
}

/*
 * 字形墨迹度量 (tools/gen_font.py 用微软雅黑粗体渲染, 实测值):
 *   12px: CJK 墨迹 y+3..y+14, ASCII 大写 y+4..y+12
 *   16px: CJK 墨迹 y+3..y+18, ASCII 大写 y+5..y+16
 *   20px: CJK 墨迹 y+5..y+24, ASCII 大写 y+7..y+21
 *   28px: CJK 墨迹 y+7..y+33, ASCII 大写 y+9..y+29
 * 布局里所有 "垂直居中" 都按 ASCII 墨迹上下沿计算, 保证中英文混排不偏。
 */
static int ink_top(uint8_t s) {
  switch (s) {
    case 12: return 3;
    case 16: return 3;
    case 20: return 5;
    default: return 9;   // 28
  }
}
static int ink_bot(uint8_t s) {
  switch (s) {
    case 12: return 12;
    case 16: return 16;
    case 20: return 21;
    default: return 29;  // 28
  }
}
/* 让字号 s 的文字墨迹在 [by, by+bh) 内垂直居中, 返回绘制原点 y */
static int center_y(int by, int bh, uint8_t s) {
  return by + (bh - (ink_bot(s) - ink_top(s) + 1)) / 2 - ink_top(s);
}

/* ---- 内容区几何 (顶部状态栏 22 + 底部导航 40 之外的全部空间) ---- */
#define CY      26      /* 内容区卡片顶边 */
#define CH      170     /* 内容区卡片高度 (26..195), 底部导航从 200 开始 */
#define CX      4       /* 内容区卡片左边 */
#define CW      312     /* 内容区卡片宽度 (4..315) */

namespace ui {

PageId current_page = PAGE_MONITOR;
bool     dirty = true;
char     toast_msg[96] = "";
unsigned long toast_until = 0;
int      rec_page = 0;
int      detail_index = 0;

KeyboardState kbd;
WifiState     wifist;
ProfileState  prof;
PowerState    power;

static uint16_t cur_bg = COLOR_BG;

/* 触摸热区 */
struct Zone { int x, y, w, h; uint16_t id; };
static Zone zones[64];
static int zoneCount = 0;

static const char* PAGE_NAMES[NAV_PAGE_COUNT] = {"监控", "记录", "设置"};

/* ------------------------------------------------------------------
 * WROOM 直绘模式的秒级局部刷新 (V0.7.4)
 *   无 PSRAM 时没有整屏离屏缓冲; 若每秒整帧重绘, 屏上会看到明显频闪。
 *   因此整屏 render() 只在页面/数据真正变化时执行; 每秒变化的内容
 *   (空闲页大时钟、通联页已持续时间) 只重绘各自的小矩形区域。
 * ---------------------------------------------------------------- */
enum ElFieldKind : uint8_t { EL_NONE = 0, EL_HEADER, EL_GRID, EL_LINE };
struct ElField {
  int16_t  x, y, w, h;   // 擦除/重绘区域 (底色 COLOR_PANEL)
  int16_t  rightX;       // EL_HEADER: 右对齐基准 x
  int16_t  maxW;         // EL_GRID: label_fit 最大宽度
  int16_t  oldW;         // EL_HEADER: 上次文本像素宽度
  uint8_t  kind;
  uint8_t  size;
  uint8_t  src;          // EL_LINE: 0=当前通联, 1=DMR TS1, 2=DMR TS2
};
static ElField s_el[4];
static int     s_elCount = 0;
static bool    s_inActivity = false;      // 监控页当前显示通联卡 (含结束保持 4s)
static unsigned long s_holdUntil = 0;

static void el_add(const ElField& f) {
  if (s_elCount < (int)(sizeof(s_el) / sizeof(s_el[0]))) s_el[s_elCount++] = f;
}

/* ------------------------------------------------------------------ */
void push_zone(int x, int y, int w, int h, uint16_t id) {
  if (zoneCount >= (int)(sizeof(zones) / sizeof(zones[0]))) return;
  zones[zoneCount++] = {x, y, w, h, id};
}

void clear_zones() { zoneCount = 0; }

bool hit_zone(int x, int y, uint16_t& id) {
  for (int i = zoneCount - 1; i >= 0; --i) {
    if (x >= zones[i].x && x < zones[i].x + zones[i].w &&
        y >= zones[i].y && y < zones[i].y + zones[i].h) {
      id = zones[i].id;
      return true;
    }
  }
  return false;
}

/* ------------------------------------------------------------------ */
void mark_dirty() { dirty = true; }

void toast(const char* msg) {
  strncpy(toast_msg, msg ? msg : "", sizeof(toast_msg) - 1);
  toast_msg[sizeof(toast_msg) - 1] = '\0';
  toast_until = millis() + 3000;
  dirty = true;
}

void goto_page(PageId p) {
  current_page = p;
  dirty = true;
}

/* ------------------------------------------------------------------ */
void set_brightness(uint8_t v) {
  store::set_ui_brightness(v);
  lcd.setBrightness(v);
  dirty = true;
}

uint8_t brightness() { return store::ui_brightness(); }

/* ------------------------------------------------------------------ */
void panel(int x, int y, int w, int h, uint16_t color) {
  G().fillRoundRect(x, y, w, h, 6, color);
  cur_bg = color;
}

void panel_outline(int x, int y, int w, int h, uint16_t color) {
  G().drawRoundRect(x, y, w, h, 6, color);
}

void label(int x, int y, const char* text, uint16_t color, uint8_t size) {
  uifont::draw(G(), x, y, text ? text : "", color, cur_bg, size);
}

void label_right(int right_x, int y, const char* text, uint16_t color, uint8_t size) {
  int w = uifont::width(text ? text : "", size);
  uifont::draw(G(), right_x - w, y, text ? text : "", color, cur_bg, size);
}

static void label_fit(int x, int y, int maxw, const char* text, uint16_t color, uint8_t size);

/* 一行 "标签: 值" —— w 是整行可用宽度 (从 x 到行右边界)。
 * 值足够短时右对齐成一列; 太长时自动从标签右侧开始并缩放/截断,
 * 绝不会向左越过标签或溢出卡片。 */
void value_line(int x, int y, int w, const char* name, const char* value,
                uint16_t nameColor, uint16_t valueColor, uint8_t size) {
  const char* val = (value && value[0]) ? value : "—";
  label(x, y, name, nameColor, size);
  int vx = x + uifont::width(name, size) + 6;
  int vw = (x + w) - vx;
  if (vw < 24) vw = 24;
  if (uifont::width(val, size) <= vw) {
    label_right(x + w, y, val, valueColor, size);
  } else {
    label_fit(vx, y, vw, val, valueColor, size);
  }
}

void hline(int x, int y, int w, uint16_t color) {
  G().drawFastHLine(x, y, w, color);
}

/* 徽标: 12px 文字 + 上下各 3px 内边距, 高 16px */
void badge(int x, int y, const char* text, uint16_t bg, uint16_t fg) {
  int tw = uifont::width(text, uifont::FONT_SMALL);
  G().fillRoundRect(x, y, tw + 8, 16, 4, bg);
  uint16_t save = cur_bg;
  cur_bg = bg;
  uifont::draw(G(), x + 4, center_y(y, 16, uifont::FONT_SMALL), text, fg, bg, uifont::FONT_SMALL);
  cur_bg = save;
}

void button(int x, int y, int w, int h, const char* caption, uint16_t id,
            bool active, uint16_t bg) {
  uint16_t fill = active ? COLOR_ACCENT : bg;
  uint16_t txt = active ? 0x0000 : COLOR_TEXT;
  G().fillRoundRect(x, y, w, h, 5, fill);
  uint16_t save = cur_bg;
  cur_bg = fill;
  int tw = uifont::width(caption, uifont::FONT_BODY);
  uint8_t fs = uifont::FONT_BODY;
  /* 按钮较窄时自动改用 12px 字号, 保证文字不超出按钮 */
  if (tw > w - 6) {
    int sw = uifont::width(caption, uifont::FONT_SMALL);
    if (sw <= w - 4) { fs = uifont::FONT_SMALL; tw = sw; }
  }
  uifont::draw(G(), x + (w - tw) / 2, center_y(y, h, fs), caption, txt, fill, fs);
  cur_bg = save;
  /* 热区比视觉边界外扩 1px: 现有按钮间距多为 2px, 外扩后相邻热区无缝衔接,
     避免手指点进缝隙落空 (实测设置页 y=94/95 曾连续三次命中失败)。
     hit_zone 逆序遍历 (后注册优先), 因此重叠不会造成误触。 */
  push_zone(x - 1, y - 1, w + 2, h + 2, id);
}

/* ------------------------------------------------------------------
 * 通用文本/模式/时间格式化工具
 * ---------------------------------------------------------------- */
static bool ieq(const char* a, const char* b) {
  if (!a || !b) return false;
  while (*a && *b) {
    char ca = *a, cb = *b;
    if (ca >= 'A' && ca <= 'Z') ca += 32;
    if (cb >= 'A' && cb <= 'Z') cb += 32;
    if (ca != cb) return false;
    ++a; ++b;
  }
  return *a == 0 && *b == 0;
}

static int mode_index_of(const char* m) {
  if (!m || !m[0]) return -1;
  if (ieq(m, "dmr")) return 0;
  if (ieq(m, "d-star") || ieq(m, "dstar")) return 1;
  if (ieq(m, "ysf")) return 2;
  if (ieq(m, "p25")) return 3;
  if (ieq(m, "nxdn")) return 4;
  if (ieq(m, "m17")) return 5;
  if (ieq(m, "pocsag")) return 6;
  return -1;
}

static uint16_t mode_color(const char* m) {
  switch (mode_index_of(m)) {
    case 0: return COLOR_MODE_DMR;
    case 1: return COLOR_MODE_DSTAR;
    case 2: return COLOR_MODE_YSF;
    case 3: return COLOR_MODE_P25;
    case 4: return COLOR_MODE_NXDN;
    case 5: return COLOR_MODE_M17;
    case 6: return COLOR_MODE_POCSAG;
    default: return COLOR_ACCENT;
  }
}

/* 文本超宽时自动缩小字号, 再不行按 UTF-8 字符边界截断并加省略号 */
static void label_fit(int x, int y, int maxw, const char* text, uint16_t color, uint8_t size) {
  if (!text) text = "";
  if (maxw <= 0) return;
  if (uifont::width(text, size) <= maxw) {
    uifont::draw(G(), x, y, text, color, cur_bg, size);
    return;
  }
  if (size > uifont::FONT_SMALL && uifont::width(text, uifont::FONT_SMALL) <= maxw) {
    int dy = (uifont::height(size) - uifont::height(uifont::FONT_SMALL)) / 2;
    uifont::draw(G(), x, y + (dy > 0 ? dy : 0), text, color, cur_bg, uifont::FONT_SMALL);
    return;
  }
  int ell = uifont::width("…", size);
  int budget = maxw - ell;
  if (budget < 0) budget = maxw;
  const unsigned char* p = (const unsigned char*)text;
  int used = 0;
  int bytes = 0;
  while (*p) {
    int len = 1;
    unsigned char c = *p;
    if ((c & 0xE0) == 0xC0) len = 2;
    else if ((c & 0xF0) == 0xE0) len = 3;
    else if ((c & 0xF8) == 0xF0) len = 4;
    char ch[5];
    int copyLen = len;
    if (copyLen > 4) copyLen = 4;
    memcpy(ch, p, copyLen);
    ch[copyLen] = '\0';
    int w = uifont::width(ch, size);
    if (used + w > budget) break;
    used += w;
    bytes += len;
    p += len;
  }
  char buf[160];
  if (bytes > 150) bytes = 150;
  // 防止把多字节字符截半
  while (bytes > 0 && (((unsigned char)text[bytes] & 0xC0) == 0x80)) bytes--;
  memcpy(buf, text, bytes);
  buf[bytes] = '\0';
  strcat(buf, "…");
  uifont::draw(G(), x, y, buf, color, cur_bg, size);
}

/* 与 label_fit 同样的 UTF-8 边界截断, 但不绘制: 供徽标等需要先测文本宽度的场景
 * 把结果写入 out (含结尾省略号)。状态栏配置名徽标用它控制宽度, 避免挤占右侧状态块。 */
static void fit_text(const char* text, int maxPx, uint8_t size, char* out, size_t outSize) {
  if (!text || !out || outSize == 0) return;
  out[0] = '\0';
  if (maxPx <= 0) return;
  if (uifont::width(text, size) <= maxPx) {
    strncpy(out, text, outSize - 1);
    out[outSize - 1] = '\0';
    return;
  }
  int ell = uifont::width("…", size);
  int budget = maxPx - ell;
  if (budget < 0) budget = 0;
  const unsigned char* p = (const unsigned char*)text;
  int used = 0;
  size_t o = 0;
  while (*p && o + 4 < outSize) {
    int len = 1;
    unsigned char c = *p;
    if ((c & 0xE0) == 0xC0) len = 2;
    else if ((c & 0xF0) == 0xE0) len = 3;
    else if ((c & 0xF8) == 0xF0) len = 4;
    char ch[5];
    int copyLen = len > 4 ? 4 : len;
    memcpy(ch, p, copyLen);
    ch[copyLen] = '\0';
    int w = uifont::width(ch, size);
    if (used + w > budget) break;
    used += w;
    memcpy(out + o, p, len);
    o += len;
    p += len;
  }
  out[o] = '\0';
  strncat(out, "…", outSize - o - 1);
}

static String fmt_dur(float s) {
  if (s < 0) return "—";
  int t = (int)(s + 0.5f);
  char b[24];
  if (t >= 3600) snprintf(b, sizeof(b), "%d:%02d:%02d", t / 3600, (t % 3600) / 60, t % 60);
  else snprintf(b, sizeof(b), "%02d:%02d", t / 60, t % 60);
  return String(b);
}

static String fmt_uptime(unsigned long s) {
  char b[32];
  if (s == 0) return "—";
  if (s >= 86400) snprintf(b, sizeof(b), "%lu天%lu时", s / 86400, (s % 86400) / 3600);
  else if (s >= 3600) snprintf(b, sizeof(b), "%lu时%lu分", s / 3600, (s % 3600) / 60);
  else snprintf(b, sizeof(b), "%lu分%lu秒", s / 60, s % 60);
  return String(b);
}

/* 活动条目的已持续时间: 优先用时间戳实时计算, 其次用接口 duration */
static String elapsed_str(const ActivityEntry& e) {
  long sec = -1;
  time_t now = time(nullptr);
  if (now > 1700000000 && e.startEpoch > 0 && (unsigned long)now >= e.startEpoch) {
    sec = (long)((unsigned long)now - e.startEpoch);
  } else if (e.duration >= 0) {
    sec = (long)(e.duration + 0.5f);
  }
  if (sec < 0) return "--:--";
  char b[24];
  if (sec >= 3600) snprintf(b, sizeof(b), "%ld:%02ld:%02ld", sec / 3600, (sec % 3600) / 60, sec % 60);
  else snprintf(b, sizeof(b), "%02ld:%02ld", sec / 60, sec % 60);
  return String(b);
}

static const char* src_cn(const ActivityEntry& e) {
  if (e.fromRf) return "RF";
  if (!e.source[0]) return "—";
  if (ieq(e.source, "network")) return "网络";
  return e.source;
}

/* 通话者国家: 数据来自 /api/activity 条目 extra.from (ISO 3166-1 alpha-2 小写代码),
 * 这里只做显示层翻译, 未给出的显示 "—", 未收录的代码原样转大写显示。 */
struct CountryName { const char* code; const char* name; };
static const CountryName kCountryNames[] = {
  {"cn", "中国"}, {"hk", "中国香港"}, {"mo", "中国澳门"}, {"tw", "中国台湾"},
  {"us", "美国"}, {"jp", "日本"}, {"kr", "韩国"}, {"gb", "英国"}, {"uk", "英国"},
  {"de", "德国"}, {"fr", "法国"}, {"it", "意大利"}, {"es", "西班牙"}, {"pt", "葡萄牙"},
  {"ru", "俄罗斯"}, {"ua", "乌克兰"}, {"ca", "加拿大"}, {"mx", "墨西哥"}, {"br", "巴西"},
  {"ar", "阿根廷"}, {"cl", "智利"}, {"au", "澳大利亚"}, {"nz", "新西兰"},
  {"sg", "新加坡"}, {"my", "马来西亚"}, {"th", "泰国"}, {"vn", "越南"}, {"ph", "菲律宾"},
  {"id", "印度尼西亚"}, {"in", "印度"}, {"pk", "巴基斯坦"}, {"bd", "孟加拉国"},
  {"nl", "荷兰"}, {"be", "比利时"}, {"lu", "卢森堡"}, {"ch", "瑞士"}, {"at", "奥地利"},
  {"se", "瑞典"}, {"no", "挪威"}, {"dk", "丹麦"}, {"fi", "芬兰"}, {"is", "冰岛"},
  {"pl", "波兰"}, {"cz", "捷克"}, {"sk", "斯洛伐克"}, {"hu", "匈牙利"}, {"ro", "罗马尼亚"},
  {"bg", "保加利亚"}, {"gr", "希腊"}, {"tr", "土耳其"}, {"il", "以色列"},
  {"ae", "阿联酋"}, {"sa", "沙特阿拉伯"}, {"ir", "伊朗"}, {"eg", "埃及"},
  {"za", "南非"}, {"ng", "尼日利亚"}, {"ke", "肯尼亚"}, {"ma", "摩洛哥"},
};

static const char* country_cn(const ActivityEntry& e) {
  if (!e.country[0]) return "—";
  char lo[24];
  size_t n = strlen(e.country);
  if (n >= sizeof(lo)) n = sizeof(lo) - 1;
  for (size_t i = 0; i < n; ++i) {
    char c = e.country[i];
    lo[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
  }
  lo[n] = '\0';
  for (size_t i = 0; i < sizeof(kCountryNames) / sizeof(kCountryNames[0]); ++i) {
    if (strcmp(lo, kCountryNames[i].code) == 0) return kCountryNames[i].name;
  }
  static char up[24];   // 未收录: 显示大写代码 (渲染线程单线程访问, 安全)
  for (size_t i = 0; i < n; ++i) up[i] = (lo[i] >= 'a' && lo[i] <= 'z') ? (char)(lo[i] - 32) : lo[i];
  up[n] = '\0';
  return up;
}

static const char* nn(const char* s) { return (s && s[0]) ? s : "—"; }

/* 状态栏颜色: RF 绿 / 网络橙 / 空闲灰 / 错误红 */
static uint16_t src_color(const ActivityEntry& e) {
  if (e.fromRf) return COLOR_OK;
  if (!e.source[0]) return COLOR_IDLE;
  if (ieq(e.source, "network")) return COLOR_WARN;
  return COLOR_ACCENT;
}

static String ber_str(float v) {
  if (v < 0) return "—";
  char b[16];
  snprintf(b, sizeof(b), "%.2f", v);
  return String(b);
}

static String loss_str(float v) {
  if (v < 0) return "—";
  char b[16];
  snprintf(b, sizeof(b), "%.1f%%", v);
  return String(b);
}

/* ------------------------------------------------------------------
 * 电池显示: 颜色 绿>50% / 橙 20..50% / 红<=20% / 灰无数据
 * ---------------------------------------------------------------- */
static uint16_t bat_color(bool v, int pct) {
  if (!v || pct < 0) return COLOR_IDLE;
  if (pct > 50) return COLOR_OK;
  if (pct > 20) return COLOR_WARN;
  return COLOR_ERR;
}

/* 18x9 电池图标: 外框 16x9 + 正极凸起 2x5 + 按百分比填充 */
static void draw_bat_icon(int x, int y, int pct, uint16_t color) {
  G().drawRoundRect(x, y, 16, 9, 2, color);
  G().fillRect(x + 16, y + 2, 2, 5, color);
  if (pct >= 0) {
    int inner = 12 * pct / 100;
    if (inner < 1) inner = 1;
    if (inner > 12) inner = 12;
    G().fillRect(x + 2, y + 2, inner, 5, color);
  }
}

/* ------------------------------------------------------------------
 * 顶部状态栏 (22px): 呼号 · 模式徽标 · 电池 · Pi-Star 状态 · Wi-Fi
 * ---------------------------------------------------------------- */
void draw_status_bar() {
  G().fillRect(0, 0, SCREEN_WIDTH, UI_HEADER_H, COLOR_PANEL);
  cur_bg = COLOR_PANEL;

  RadioData r = appdata::radio();
  MonitorData m = appdata::monitor();
  const pistar::ConnState st = pistar::state();

  const int TXT_Y = center_y(0, UI_HEADER_H, uifont::FONT_SMALL);
  const int DOT_Y = 11;   // 圆点圆心与 12px 文字墨迹中心对齐

  // ---- 右侧先排 (从右向左): 演示标签 / 电池 / Wi-Fi / Pi-Star ----
  int rx = SCREEN_WIDTH - 5;
  if (m.demo || appdata::is_demo()) {
    int bw = uifont::width("演示", uifont::FONT_SMALL) + 8;
    rx -= bw;
    badge(rx, 3, "演示", COLOR_WARN, 0x0000);
    rx -= 5;
  }

  // 电池电量: [图标] 86% (GPIO9 ADC 实测; 无数据显示 "—"; 充电中整体转绿)
  {
    bool bv = battery::valid();
    int pct = battery::percent();
    bool chg = battery::charging();
    uint16_t bc = chg ? COLOR_OK : bat_color(bv, pct);
    char bt[8];
    if (bv && pct >= 0) snprintf(bt, sizeof(bt), "%d%%", pct);
    else strcpy(bt, "—");
    int tw = uifont::width(bt, uifont::FONT_SMALL);
    uifont::draw(G(), rx - tw, TXT_Y, bt, bc, COLOR_PANEL, uifont::FONT_SMALL);
    draw_bat_icon(rx - tw - 3 - 18, 7, (bv && pct >= 0) ? pct : -1, bc);
    rx = rx - tw - 3 - 18 - 8;
  }

  // Wi-Fi: "● Wi-Fi"
  {
    bool wok = wifi::connected();
    const char* wt = wok ? "Wi-Fi" : "无网络";
    uint16_t wc = wok ? COLOR_OK : COLOR_ERR;
    int tw = uifont::width(wt, uifont::FONT_SMALL);
    int tx = rx - tw;
    uifont::draw(G(), tx, TXT_Y, wt, wc, COLOR_PANEL, uifont::FONT_SMALL);
    G().fillCircle(tx - 6, DOT_Y, 2, wc);
    rx = tx - 6 - 2 - 8;
  }

  // Pi-Star 状态: "● 在线"
  {
    const char* pt = st.reachable ? "在线" : "离线";
    uint16_t pc = st.reachable ? COLOR_OK : COLOR_ERR;
    int tw = uifont::width(pt, uifont::FONT_SMALL);
    int tx = rx - tw;
    uifont::draw(G(), tx, TXT_Y, pt, pc, COLOR_PANEL, uifont::FONT_SMALL);
    G().fillCircle(tx - 6, DOT_Y, 2, pc);
    rx = tx - 6 - 2;
  }

  // ---- 左侧: 呼号 + 当前配置方案名徽标, 总宽受右侧块约束, 绝不重叠 ----
  const int leftLimit = rx - 6;          // 左侧内容可用的右边界
  const char* call = r.callsign[0] ? r.callsign : "—";   // 呼号只取自后端, 缺失显示 — 不编造
  const int callY = center_y(0, UI_HEADER_H, uifont::FONT_BODY);

  // 配置名徽标: 显示当前活动方案 (呼号右侧), 便于一眼确认正在应用哪个配置。
  // 取数复用方案页逻辑: active>0 找同名槽位名, 否则回退 S{n}; active<=0 显示 "未保存"。
  char cfgName[24] = "";
  const int activeSlot = appdata::profile_active();
  if (activeSlot > 0) {
    const int pcnt = appdata::profile_count();
    for (int i = 0; i < pcnt; ++i) {
      ProfileItem it = appdata::profile(i);
      if (it.slot == activeSlot) { strncpy(cfgName, it.name, sizeof(cfgName) - 1); break; }
    }
    if (!cfgName[0]) snprintf(cfgName, sizeof(cfgName), "S%d", activeSlot);
  } else {
    strncpy(cfgName, "未保存", sizeof(cfgName) - 1);
  }
  // 徽标文字按预算截断, 防止长方案名挤占呼号或右侧状态块
  const int CALL_MIN = 40;
  const int nameBudget = leftLimit - 4 - (CALL_MIN + 6) - 8;
  char nameTxt[28];
  fit_text(cfgName, nameBudget, uifont::FONT_SMALL, nameTxt, sizeof(nameTxt));
  int badgeW = nameTxt[0] ? (uifont::width(nameTxt, uifont::FONT_SMALL) + 8) : 0;
  int callMax = leftLimit - 4 - (badgeW ? badgeW + 6 : 0);
  if (callMax < CALL_MIN) { callMax = CALL_MIN; badgeW = 0; }   // 空间不足时放弃徽标
  label_fit(4, callY, callMax, call, COLOR_ACCENT, uifont::FONT_BODY);
  if (badgeW) {
    badge(4 + callMax + 6, 3, nameTxt, COLOR_ACCENT, 0x0000);
  }

  G().drawFastHLine(0, UI_HEADER_H - 1, SCREEN_WIDTH, COLOR_LINE);
  cur_bg = COLOR_BG;
}

/* ------------------------------------------------------------------
 * 底部导航 (40px, 加大便于手指触摸): 监控 / 记录 / 设置
 * ---------------------------------------------------------------- */
void draw_tabbar() {
  int y = SCREEN_HEIGHT - UI_TABBAR_H;
  G().fillRect(0, y, SCREEN_WIDTH, UI_TABBAR_H, COLOR_PANEL);
  cur_bg = COLOR_PANEL;

  int w = SCREEN_WIDTH / NAV_PAGE_COUNT;
  const int ty = center_y(y, UI_TABBAR_H, uifont::FONT_TITLE);
  for (int i = 0; i < NAV_PAGE_COUNT; ++i) {
    bool active = (current_page == (PageId)i);
    int x = i * w;
    int tw = uifont::width(PAGE_NAMES[i], uifont::FONT_TITLE);
    int tx = x + (w - tw) / 2;
    if (active) {
      G().fillRoundRect(x + 4, y + 4, w - 8, UI_TABBAR_H - 8, 7, COLOR_TAB);
      cur_bg = COLOR_TAB;
      uifont::draw(G(), tx, ty, PAGE_NAMES[i], 0x0000, COLOR_TAB, uifont::FONT_TITLE);
    } else {
      cur_bg = COLOR_PANEL;
      uifont::draw(G(), tx, ty, PAGE_NAMES[i], COLOR_TAB_INACTIVE, COLOR_PANEL, uifont::FONT_TITLE);
    }
    // 热区向上扩 4px, 覆盖到内容卡片下沿, 提高标签栏命中率
    push_zone(x, y - 4, w, UI_TABBAR_H + 4, 100 + i);
  }
  cur_bg = COLOR_BG;
}

/* ------------------------------------------------------------------
 * 进度条行 (CPU / 内存 / 磁盘): 12px 标签 + 8px 进度条 + 百分比
 * ---------------------------------------------------------------- */
static void draw_percent(int x, int y, int w, const char* name, float val, uint16_t color) {
  label(x, y, name, COLOR_TEXT_DIM, uifont::FONT_SMALL);
  if (val < 0) {
    label(x + 32, y, "— 未获取", COLOR_TEXT_DIM, uifont::FONT_SMALL);
    return;
  }
  char buf[16];
  snprintf(buf, sizeof(buf), "%.0f%%", val);
  label_right(x + w, y, buf, color, uifont::FONT_SMALL);
  int bx = x + 32, bw = w - 32 - 30;
  if (bw > 20) {
    G().drawRoundRect(bx, y + 4, bw, 8, 2, COLOR_LINE);
    int fill = (int)(bw * (val > 100 ? 100 : val) / 100.0f);
    if (fill > 0) G().fillRoundRect(bx, y + 4, fill, 8, 2, color);
  }
}

/* ------------------------------------------------------------------
 * 监控页 · 空闲态
 * ---------------------------------------------------------------- */
/* 空闲页左侧大时钟区 (y 28..75): 全量绘制与秒级局部刷新共用 */
static void draw_idle_clock_block(bool erase) {
  const int LX = 12, LW = 140;
  if (erase) G().fillRect(LX - 2, 28, LW + 4, 48, COLOR_PANEL);
  cur_bg = COLOR_PANEL;

  struct tm tmv;
  bool hasTime = getLocalTime(&tmv, 0);
  char clock[12] = "--:--";
  if (hasTime) snprintf(clock, sizeof(clock), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
  uifont::draw(G(), LX, 28, clock, hasTime ? COLOR_TEXT : COLOR_IDLE, COLOR_PANEL, uifont::FONT_CLOCK);
  if (hasTime) {
    char secb[8];
    snprintf(secb, sizeof(secb), ":%02d", tmv.tm_sec);
    // 28px 墨迹底边在 y+29, 12px 在 y+12: 让秒数与时钟底边对齐
    uifont::draw(G(), LX + uifont::width(clock, uifont::FONT_CLOCK) + 2, 45, secb,
                 COLOR_TEXT_DIM, COLOR_PANEL, uifont::FONT_SMALL);

    static const char* WD[] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
    char dateBuf[48];
    snprintf(dateBuf, sizeof(dateBuf), "%04d-%02d-%02d %s",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, WD[tmv.tm_wday]);
    label_fit(LX, 62, LW, dateBuf, COLOR_TEXT_DIM, uifont::FONT_SMALL);
  } else {
    uifont::draw(G(), LX, 62, "时间同步中…", COLOR_TEXT_DIM, COLOR_PANEL, uifont::FONT_SMALL);
  }
}

static void draw_idle_page(const MonitorData& m) {
  RadioData r = appdata::radio();
  const pistar::ConnState st = pistar::state();

  // ---- 左卡 (4..159): 大时钟 + 电台状态 ----
  panel(4, CY, 156, CH, COLOR_PANEL);
  cur_bg = COLOR_PANEL;
  const int LX = 12, LW = 140;
  draw_idle_clock_block(false);

  hline(LX, 80, LW, COLOR_LINE);
  cur_bg = COLOR_PANEL;

  uifont::draw(G(), LX, 84, "电台呼号", COLOR_TEXT_DIM, COLOR_PANEL, uifont::FONT_SMALL);
  label_fit(LX, 96, LW, r.callsign[0] ? r.callsign : "—", COLOR_TEXT, uifont::FONT_TITLE);

  value_line(LX, 124, LW, "启用模式", m.enabledModes[0] ? m.enabledModes : "—",
             COLOR_TEXT_DIM, COLOR_ACCENT, uifont::FONT_SMALL);
  value_line(LX, 142, LW, "TX 发射", m.txFreq[0] ? m.txFreq : "—",
             COLOR_TEXT_DIM, COLOR_TEXT, uifont::FONT_SMALL);
  value_line(LX, 160, LW, "RX 接收", m.rxFreq[0] ? m.rxFreq : "—",
             COLOR_TEXT_DIM, COLOR_TEXT, uifont::FONT_SMALL);

  // 电池电量: 百分比 + 有效端电压 (本机 ADC 实测, 无电池/无数据时显示 "—")
  {
    bool bv = battery::valid();
    int pct = battery::percent();
    bool chg = battery::charging();
    uint16_t bc = chg ? COLOR_OK : bat_color(bv, pct);
    char bb[48];
    if (bv && pct >= 0) {
      /* V0.6.26: 电压为"有效端电压"(已补偿负载压降), 与百分比同源自洽;
       * 充电时追加状态并整体转绿。 */
      if (chg) snprintf(bb, sizeof(bb), "%d%% · %.2fV · 充电中", pct, (double)battery::voltage());
      else     snprintf(bb, sizeof(bb), "%d%% · %.2fV", pct, (double)battery::voltage());
    }
    else strcpy(bb, "—");
    value_line(LX, 178, LW, "电池", bb, COLOR_TEXT_DIM, bc, uifont::FONT_SMALL);
  }

  // ---- 右上卡 (164..315, 26..105): Pi-Star 在线状态与地址 ----
  panel(164, CY, 152, 80, COLOR_PANEL);
  cur_bg = COLOR_PANEL;
  const int RX = 172, RW = 136;
  uifont::draw(G(), RX, 30, "Pi-Star", COLOR_ACCENT, COLOR_PANEL, uifont::FONT_SMALL);
  {
    const char* ot = st.reachable ? "在线" : "离线";
    uint16_t oc = st.reachable ? COLOR_OK : COLOR_ERR;
    int tw = uifont::width(ot, uifont::FONT_SMALL);
    uifont::draw(G(), RX + RW - tw, 30, ot, oc, COLOR_PANEL, uifont::FONT_SMALL);
    G().fillCircle(RX + RW - tw - 6, 37, 2, oc);
  }
  label_fit(RX, 48, RW, st.ip[0] ? st.ip.c_str() : "未连接", COLOR_TEXT, uifont::FONT_BODY);
  label_fit(RX, 70, RW, store::ps_host().c_str(), COLOR_TEXT_DIM, uifont::FONT_SMALL);
  // V0.6.18: 老版/J-Star 显示识别出的系统类型, Pi-Star OS 维持原会话状态
  {
    PiStarBackend be = pistar::backend();
    if (be == PiStarBackend::PISTAR_CLASSIC || be == PiStarBackend::JSTAR) {
      String sysLine = String(pistar::backend_name(be)) + " · 只读";
      label_fit(RX, 86, RW, sysLine.c_str(), COLOR_SYS, uifont::FONT_SMALL);
    } else {
      label_fit(RX, 86, RW, st.logged ? "会话: 已登录" : "会话: 未登录",
                st.logged ? COLOR_OK : COLOR_WARN, uifont::FONT_SMALL);
    }
  }

  // ---- 右下卡 (164..315, 110..195): 系统指标 ----
  panel(164, 110, 152, 86, COLOR_PANEL);
  cur_bg = COLOR_PANEL;
  uifont::draw(G(), RX, 114, "系统", COLOR_ACCENT, COLOR_PANEL, uifont::FONT_SMALL);
  draw_percent(RX, 130, RW, "CPU", m.cpu, COLOR_SYS);
  draw_percent(RX, 146, RW, "内存", m.mem, COLOR_SYS);

  char tb[24];
  if (m.temp >= 0) snprintf(tb, sizeof(tb), "%.1f°C", m.temp); else strcpy(tb, "—");
  value_line(RX, 164, RW, "温度", tb, COLOR_TEXT_DIM, m.temp > 70 ? COLOR_WARN : COLOR_TEXT, uifont::FONT_SMALL);
  value_line(RX, 180, RW, "运行", fmt_uptime(m.uptime).c_str(), COLOR_TEXT_DIM, COLOR_TEXT, uifont::FONT_SMALL);
}

/* 字段单元: 双行 (名称 12px 灰色 + 值 16px 白色), 单元高 29px */
static void field_cell(int x, int y, int w, const char* name, const char* value) {
  label(x, y, name, COLOR_TEXT_DIM, uifont::FONT_SMALL);
  label_fit(x, y + 12, w, nn(value), COLOR_TEXT, uifont::FONT_BODY);
}

/* V0.7.12: 详情页紧凑字段单元 —— 值也用 12px (原来 16px 比名称大、墨迹高过 25px
 * 行距导致上下行叠字); 名称 12px 灰 + 值 12px 白, 行距 25px 不再重叠。 */
static void field_cell_small(int x, int y, int w, const char* name, const char* value) {
  label(x, y, name, COLOR_TEXT_DIM, uifont::FONT_SMALL);
  label_fit(x, y + 12, w, nn(value), COLOR_TEXT, uifont::FONT_SMALL);
}

/* 字段单元: 单行 (名称 12px 灰 + 值 16px 白, 右对齐/超宽自适应) */
static void field_cell_line(int x, int y, int w, const char* name, const char* value) {
  label(x, y + 3, name, COLOR_TEXT_DIM, uifont::FONT_SMALL);
  const char* val = nn(value);
  int vx = x + uifont::width(name, uifont::FONT_SMALL) + 6;
  int vw = (x + w) - vx;
  if (vw < 24) vw = 24;
  if (uifont::width(val, uifont::FONT_BODY) <= vw) {
    label_right(x + w, y, val, COLOR_TEXT, uifont::FONT_BODY);
  } else {
    label_fit(vx, y, vw, val, COLOR_TEXT, uifont::FONT_BODY);
  }
}

/* DMR 双时隙卡片 (并列时每张 154x132) */
static void draw_slot_card(int x, int y, int w, int h, int slotNo, const ActivityEntry& e, bool live) {
  panel(x, y, w, h, COLOR_PANEL);
  cur_bg = COLOR_PANEL;
  uint16_t sc = src_color(e);
  G().drawRoundRect(x, y, w, h, 6, sc);

  const int ix = x + 8, iw = w - 16;
  char hdr[12];
  snprintf(hdr, sizeof(hdr), "TS%d", slotNo);
  uifont::draw(G(), ix, y + 6, hdr, COLOR_ACCENT, COLOR_PANEL, uifont::FONT_BODY);
  const char* stTxt = live ? "通联中" : "已结束";
  badge(ix + iw - (uifont::width(stTxt, uifont::FONT_SMALL) + 8), y + 6,
        stTxt, live ? sc : COLOR_IDLE, live ? 0x0000 : COLOR_TEXT);

  label_fit(ix, y + 26, iw, nn(e.callsign), COLOR_TEXT, uifont::FONT_TITLE);
  label_fit(ix, y + 52, iw, nn(e.target), COLOR_TEXT_DIM, uifont::FONT_SMALL);

  int ry = y + 66;
  value_line(ix, ry, iw, "国家", country_cn(e), COLOR_TEXT_DIM, COLOR_TEXT, uifont::FONT_SMALL); ry += 13;
  value_line(ix, ry, iw, "ID", nn(e.srcId), COLOR_TEXT_DIM, COLOR_TEXT, uifont::FONT_SMALL); ry += 13;
  value_line(ix, ry, iw, "BER", ber_str(e.ber).c_str(), COLOR_TEXT_DIM, e.ber > 5 ? COLOR_ERR : COLOR_TEXT, uifont::FONT_SMALL); ry += 13;
  value_line(ix, ry, iw, "丢包", loss_str(e.loss).c_str(), COLOR_TEXT_DIM, e.loss > 5 ? COLOR_ERR : COLOR_TEXT, uifont::FONT_SMALL);
}

/* DMR 单时隙大卡片 (312x132, 左呼号区 + 右详细数据) */
static void draw_slot_card_single(int x, int y, int w, int h, int slotNo, int otherSlot,
                                  const ActivityEntry& e, bool live) {
  panel(x, y, w, h, COLOR_PANEL);
  cur_bg = COLOR_PANEL;
  uint16_t sc = src_color(e);
  G().drawRoundRect(x, y, w, h, 6, sc);

  char tb[32];
  snprintf(tb, sizeof(tb), "TS%d · %s", slotNo, live ? "通联中" : "已结束");
  uifont::draw(G(), x + 10, y + 6, tb, COLOR_ACCENT, COLOR_PANEL, uifont::FONT_BODY);

  // 左: 呼号与目标
  const int lw = 148;
  label_fit(x + 10, y + 30, lw, nn(e.callsign), COLOR_TEXT, uifont::FONT_TITLE);
  label_fit(x + 10, y + 56, lw, nn(e.target), COLOR_TEXT_DIM, uifont::FONT_BODY);
  if (e.name[0]) {
    label_fit(x + 10, y + 78, lw, e.name, COLOR_TEXT_DIM, uifont::FONT_SMALL);
  }
  snprintf(tb, sizeof(tb), "另一时隙 TS%d: 空闲", otherSlot);
  uifont::draw(G(), x + 10, y + 102, tb, COLOR_IDLE, COLOR_PANEL, uifont::FONT_SMALL);

  // 右: 详细数据
  const int rx = x + 170, rw = w - 170 - 10;
  int ry = y + 10;
  value_line(rx, ry, rw, "国家", country_cn(e), COLOR_TEXT_DIM, COLOR_TEXT, uifont::FONT_SMALL); ry += 18;
  value_line(rx, ry, rw, "Radio ID", nn(e.srcId), COLOR_TEXT_DIM, COLOR_TEXT, uifont::FONT_SMALL); ry += 18;
  value_line(rx, ry, rw, "误码 BER", ber_str(e.ber).c_str(), COLOR_TEXT_DIM, e.ber > 5 ? COLOR_ERR : COLOR_TEXT, uifont::FONT_SMALL); ry += 18;
  value_line(rx, ry, rw, "丢包", loss_str(e.loss).c_str(), COLOR_TEXT_DIM, e.loss > 5 ? COLOR_ERR : COLOR_TEXT, uifont::FONT_SMALL); ry += 18;
  value_line(rx, ry, rw, "中继", nn(e.via), COLOR_TEXT_DIM, COLOR_TEXT, uifont::FONT_SMALL); ry += 18;
  value_line(rx, ry, rw, "持续时间", elapsed_str(e).c_str(), COLOR_TEXT_DIM, COLOR_TEXT, uifont::FONT_SMALL);
  if (!s_canvasOk) {
    ElField f{}; f.kind = EL_LINE; f.size = uifont::FONT_SMALL;
    f.x = rx; f.y = ry; f.w = rw; f.h = 15; f.src = (uint8_t)slotNo;
    el_add(f);
  }
}

/* 通用模式字段页: 2 列 x 4 行, 单元 29px, 行距 31px */
struct FieldRow { const char* name; String value; };

static void draw_mode_grid(const ActivityEntry& e, const FieldRow* rows, int n) {
  panel(CX, 76, CW, 120, COLOR_PANEL);
  cur_bg = COLOR_PANEL;
  G().drawRoundRect(CX, 76, CW, 120, 6, src_color(e));

  const int colX[2] = {12, 164};
  const int rowY[4] = {80, 107, 134, 161};   // 末行值墨迹到 191 < 196 卡片底
  for (int i = 0; i < n && i < 8; ++i) {
    int col = i % 2, row = i / 2;
    field_cell(colX[col], rowY[row], 144, rows[i].name, rows[i].value.c_str());
    if (!s_canvasOk && strcmp(rows[i].name, "持续时间") == 0) {
      ElField f{}; f.kind = EL_GRID; f.size = uifont::FONT_BODY;
      f.x = colX[col]; f.y = rowY[row] + 12; f.w = 144; f.h = 17; f.maxW = 144;
      el_add(f);
    }
  }
}

/* 当前通联条目 (无活动条目时用 monitor 兜底); 全量绘制与局部刷新共用 */
static ActivityEntry effective_activity(const MonitorData& m) {
  ActivityEntry e = appdata::current_activity();
  if (!e.valid) {
    // 兜底: 用 monitor 里的最近条目构造, 不遗漏任何已有字段
    memset(&e, 0, sizeof(e));
    e.valid = m.caller[0] != 0;
    e.duration = -1; e.loss = -1; e.ber = -1; e.rssi = -1;
    strncpy(e.mode, m.mode, sizeof(e.mode) - 1);
    strncpy(e.callsign, m.caller, sizeof(e.callsign) - 1);
    strncpy(e.target, m.tg, sizeof(e.target) - 1);
    e.ber = m.ber;
    e.loss = m.loss;
  }
  return e;
}

static void draw_activity_page(const MonitorData& m) {
  ActivityEntry e = effective_activity(m);

  // ---- 通联头部 (26..71): 模式 + 呼号 + 已持续时间 + 状态行 ----
  panel(CX, CY, CW, 46, COLOR_PANEL);
  cur_bg = COLOR_PANEL;
  uint16_t mc = mode_color(e.mode);
  const char* modeTxt = e.mode[0] ? e.mode : "未知";
  badge(10, 31, modeTxt, mc, 0x0000);

  int cx = 10 + uifont::width(modeTxt, uifont::FONT_SMALL) + 8 + 8;
  String el = elapsed_str(e);
  int ew = uifont::width(el.c_str(), uifont::FONT_TITLE);
  // 取消音频后呼号区扩展到通话计时前方 (原喇叭图标位置让出)
  label_fit(cx, 30, 306 - ew - cx - 6, nn(e.callsign), COLOR_TEXT, uifont::FONT_TITLE);
  uifont::draw(G(), 306 - ew, 30, el.c_str(), COLOR_ACCENT, COLOR_PANEL, uifont::FONT_TITLE);
  if (!s_canvasOk) {
    ElField f{}; f.kind = EL_HEADER; f.size = uifont::FONT_TITLE;
    f.rightX = 306; f.x = 306 - ew; f.y = 30; f.w = ew; f.h = 24; f.oldW = ew;
    el_add(f);
  }

  {
    uint16_t sc = src_color(e);
    char s2[48];
    snprintf(s2, sizeof(s2), "%s · 国家 %s", m.onAir ? "通联中" : "通联结束", country_cn(e));
    G().fillCircle(13, 60, 2, sc);
    label_fit(20, 54, 286, s2, sc, uifont::FONT_SMALL);
  }

  // ---- 按数字模式选择独立布局模块 ----
  switch (mode_index_of(e.mode)) {
    case 0: {  // DMR
      bool b0 = appdata::slot_busy(0);
      bool b1 = appdata::slot_busy(1);
      if (b0 && b1) {
        draw_slot_card(4, 76, 154, 120, 1, appdata::slot_activity(0), m.onAir);
        draw_slot_card(162, 76, 154, 120, 2, appdata::slot_activity(1), m.onAir);
      } else if (b0 || b1) {
        int slotNo = b0 ? 1 : 2;
        draw_slot_card_single(4, 76, 312, 120, slotNo, b0 ? 2 : 1,
                              b0 ? appdata::slot_activity(0) : appdata::slot_activity(1), m.onAir);
      } else {
        FieldRow rows[8] = {
          {"呼号", nn(e.callsign)}, {"目标", nn(e.target)},
          {"Radio ID", nn(e.srcId)}, {"国家", country_cn(e)},
          {"时隙", e.slot ? (String("TS") + String(e.slot)) : String("—")}, {"状态", m.onAir ? "通联中" : "已结束"},
          {"误码 BER", ber_str(e.ber)}, {"丢包", loss_str(e.loss)},
        };
        draw_mode_grid(e, rows, 8);
      }
      break;
    }
    case 1: {  // D-Star
      FieldRow rows[8] = {
        {"MYCALL", nn(e.callsign)}, {"URCALL", nn(e.urcall[0] ? e.urcall : e.target)},
        {"RPT1", nn(e.rpt1)}, {"RPT2", nn(e.rpt2)},
        {"Reflector", nn(e.reflector)}, {"Module", nn(e.module)},
        {"国家", country_cn(e)}, {"持续时间", elapsed_str(e)},
      };
      draw_mode_grid(e, rows, 8);
      break;
    }
    case 2: {  // YSF
      FieldRow rows[8] = {
        {"呼号", nn(e.callsign)}, {"房间 / Reflector", nn(e.reflector[0] ? e.reflector : e.target)},
        {"DG-ID", nn(e.dgid)}, {"国家", country_cn(e)},
        {"状态", m.onAir ? "通联中" : "已结束"}, {"持续时间", elapsed_str(e)},
        {"误码 BER", ber_str(e.ber)}, {"丢包", loss_str(e.loss)},
      };
      draw_mode_grid(e, rows, 8);
      break;
    }
    case 3: {  // P25
      FieldRow rows[8] = {
        {"呼号 / 源地址", nn(e.callsign)}, {"Talkgroup", nn(e.target)},
        {"别名", nn(e.name)}, {"国家", country_cn(e)},
        {"状态", m.onAir ? "通联中" : "已结束"}, {"持续时间", elapsed_str(e)},
        {"误码 BER", ber_str(e.ber)}, {"丢包", loss_str(e.loss)},
      };
      draw_mode_grid(e, rows, 8);
      break;
    }
    case 4: {  // NXDN
      FieldRow rows[8] = {
        {"呼号", nn(e.callsign)}, {"Source ID", nn(e.srcId)},
        {"Talkgroup / Unit", nn(e.target)}, {"RAN", nn(e.ran)},
        {"国家", country_cn(e)}, {"状态", m.onAir ? "通联中" : "已结束"},
        {"误码 BER", ber_str(e.ber)}, {"丢包", loss_str(e.loss)},
      };
      draw_mode_grid(e, rows, 8);
      break;
    }
    case 5: {  // M17
      FieldRow rows[8] = {
        {"呼号", nn(e.callsign)}, {"目标呼号", nn(e.target)},
        {"模块 / 房间", nn(e.reflector[0] ? e.reflector : e.module)},
        {"国家", country_cn(e)},
        {"状态", m.onAir ? "通联中" : "已结束"}, {"持续时间", elapsed_str(e)},
        {"误码 BER", ber_str(e.ber)}, {"丢包", loss_str(e.loss)},
      };
      draw_mode_grid(e, rows, 8);
      break;
    }
    case 6: {  // POCSAG 寻呼
      panel(CX, 76, CW, 120, COLOR_PANEL);
      cur_bg = COLOR_PANEL;
      G().drawRoundRect(CX, 76, CW, 120, 6, src_color(e));
      uifont::draw(G(), 12, 80, "POCSAG 寻呼", COLOR_ACCENT, COLOR_PANEL, uifont::FONT_SMALL);
      FieldRow rows[4] = {
        {"地址 / 呼号", nn(e.callsign[0] ? e.callsign : e.target)},
        {"RIC", nn(e.target)},
        {"时间", e.timeText[0] ? e.timeText : "—"},
        {"状态", m.onAir ? "寻呼中" : "已结束"},
      };
      for (int i = 0; i < 4; ++i) {
        int col = i % 2, row = i / 2;
        field_cell_line(12 + col * 152, 96 + row * 22, 144, rows[i].name, rows[i].value.c_str());
      }
      // 消息内容
      uifont::draw(G(), 12, 142, "消息内容", COLOR_TEXT_DIM, COLOR_PANEL, uifont::FONT_SMALL);
      G().fillRoundRect(12, 156, 296, 32, 5, COLOR_PANEL2);
      cur_bg = COLOR_PANEL2;
      label_fit(20, 162, 280, nn(e.text), COLOR_TEXT, uifont::FONT_BODY);
      cur_bg = COLOR_PANEL;
      break;
    }
    default: {  // 其它/未知模式
      FieldRow rows[8] = {
        {"呼号", nn(e.callsign)}, {"目标", nn(e.target)},
        {"模式", nn(e.mode)}, {"国家", country_cn(e)},
        {"时隙", e.slot ? (String("TS") + String(e.slot)) : String("—")}, {"状态", m.onAir ? "通联中" : "已结束"},
        {"误码 BER", ber_str(e.ber)}, {"丢包", loss_str(e.loss)},
      };
      draw_mode_grid(e, rows, 8);
      break;
    }
  }
}

/* 通联状态机: onAir 结束保持显示 4 秒再回空闲页; 返回 true 表示刚切回空闲页 */
static bool update_activity_state(const MonitorData& m) {
  unsigned long now = millis();
  if (m.onAir) {
    s_inActivity = true;
    s_holdUntil = 0;
  } else if (s_inActivity) {
    if (!s_holdUntil) s_holdUntil = now + 4000;
    if (now >= s_holdUntil) {
      s_inActivity = false;
      s_holdUntil = 0;
      return true;
    }
  }
  return false;
}

void draw_page_monitor() {
  MonitorData m = appdata::monitor();
  // 通联结束后保持显示 4 秒再自动回到空闲页, 避免刚结束就闪回
  update_activity_state(m);
  if (s_inActivity) draw_activity_page(m);
  else draw_idle_page(m);
}

/* 记录行国旗: 按 ISO 国家代码取 16x12 RGB565 像素 (无匹配则不画)
 * 注意: 数据是标准 RGB565, 必须强转为 lgfx::rgb565_t*, 否则 LovyanGFX
 * 按 uint16_t(swap565) 解读会把红蓝颠倒 (中国旗变青色)。 */
static void draw_flag(int x, int y, const char* country, uint16_t bg) {
  const uint16_t* px = country && country[0] ? flag_pixels(country) : nullptr;
  if (!px) return;
  G().fillRect(x - 1, y - 1, FLAG_W + 2, FLAG_H + 2, bg);  // 底色描边, 避免与行背景混色
  G().pushImage(x, y, FLAG_W, FLAG_H, reinterpret_cast<const lgfx::rgb565_t*>(px));
}

/* ------------------------------------------------------------------
 * 记录页 (每页 5 条, 行高 25px)
 * ---------------------------------------------------------------- */
void draw_page_records() {
  panel(CX, CY, CW, CH, COLOR_PANEL);
  cur_bg = COLOR_PANEL;
  uifont::draw(G(), 12, 30, "最近通联记录", COLOR_ACCENT, COLOR_PANEL, uifont::FONT_BODY);

  int total = appdata::record_count();
  bool demo = appdata::is_demo();
  int pages = (total + UI_RECS_PER_PAGE - 1) / UI_RECS_PER_PAGE;
  if (pages < 1) pages = 1;
  if (rec_page >= pages) rec_page = pages - 1;
  if (rec_page < 0) rec_page = 0;

  char pb[40];
  snprintf(pb, sizeof(pb), "%s第 %d/%d 页", demo ? "演示 · " : "", rec_page + 1, pages);
  label_right(308, 32, pb, demo ? COLOR_WARN : COLOR_TEXT_DIM, uifont::FONT_SMALL);

  if (total == 0) {
    uifont::draw(G(), 12, 76, "暂无通联记录", COLOR_TEXT_DIM, COLOR_PANEL, uifont::FONT_BODY);
    uifont::draw(G(), 12, 100, "Pi-Star 有通联活动后会自动出现在这里", COLOR_TEXT_DIM, COLOR_PANEL, uifont::FONT_SMALL);
  } else {
    int y = 50;
    for (int i = 0; i < UI_RECS_PER_PAGE; ++i) {
      int idx = rec_page * UI_RECS_PER_PAGE + i;
      if (idx >= total) break;
      ActivityEntry r = appdata::record(idx);
      bool alt = (i & 1) != 0;
      if (alt) {
        G().fillRoundRect(8, y, 304, 24, 4, COLOR_PANEL2);
        cur_bg = COLOR_PANEL2;
      } else {
        cur_bg = COLOR_PANEL;
      }
      uifont::draw(G(), 12, y + 6, r.timeText[0] ? r.timeText : "--:--:--", COLOR_TEXT_DIM, cur_bg, uifont::FONT_SMALL);
      draw_flag(60, y + 6, r.country, cur_bg);
      label_fit(80, y + 2, 66, nn(r.callsign), COLOR_TEXT, uifont::FONT_BODY);
      badge(150, y + 4, r.mode[0] ? r.mode : "?", mode_color(r.mode), 0x0000);
      label_fit(192, y + 6, 78, nn(r.target), COLOR_TEXT_DIM, uifont::FONT_SMALL);
      label_right(308, y + 6, fmt_dur(r.duration).c_str(), COLOR_TEXT_DIM, uifont::FONT_SMALL);
      push_zone(8, y, 304, 24, 530 + i);
      cur_bg = COLOR_PANEL;
      y += 24;
    }
  }

  button(12, 172, 72, 22, "上一页", 521, false, COLOR_PANEL2);
  button(88, 172, 72, 22, "下一页", 522, false, COLOR_PANEL2);
  uifont::draw(G(), 170, 177, "点击记录查看详情", COLOR_TEXT_DIM, COLOR_PANEL, uifont::FONT_SMALL);
}

/* ------------------------------------------------------------------
 * 记录详情页 (3 列 x 3 行字段 + 目标行 + 消息行)
 * ---------------------------------------------------------------- */
void draw_page_detail() {
  panel(CX, CY, CW, CH, COLOR_PANEL);
  cur_bg = COLOR_PANEL;
  int total = appdata::record_count();
  int i = detail_index;
  button(244, 28, 64, 22, "返回", 523, false, COLOR_PANEL2);
  if (i < 0 || i >= total) {
    uifont::draw(G(), 12, 60, "记录不存在", COLOR_TEXT_DIM, COLOR_PANEL, uifont::FONT_BODY);
    return;
  }
  ActivityEntry e = appdata::record(i);

  uifont::draw(G(), 12, 30, "通联详情", COLOR_ACCENT, COLOR_PANEL, uifont::FONT_BODY);
  badge(92, 33, e.mode[0] ? e.mode : "?", mode_color(e.mode), 0x0000);

  label_fit(12, 54, 180, nn(e.callsign), COLOR_TEXT, uifont::FONT_TITLE);
  {
    char tb[40];
    snprintf(tb, sizeof(tb), "%s %s", e.dateText[0] ? e.dateText : "", e.timeText[0] ? e.timeText : "--:--:--");
    label_right(308, 60, tb, COLOR_TEXT_DIM, uifont::FONT_SMALL);
  }

  hline(12, 78, 296, COLOR_LINE);
  cur_bg = COLOR_PANEL;

  // 目标行 (单行)
  field_cell_line(12, 80, 296, "目标", nn(e.target));

  const int colX[3] = {12, 116, 220};
  const int rowY[3] = {100, 125, 150};   // 单元 25px, 值用 12px (V0.7.12: 防叠字), 末行墨迹到 176
  FieldRow rows[9] = {
    {"模式", nn(e.mode)}, {"国家", country_cn(e)},
    {"时隙", e.slot ? (String("TS") + String(e.slot)) : String("—")},
    {"Radio ID", nn(e.srcId)}, {"别名", nn(e.name)}, {"中继", nn(e.via)},
    {"时长", fmt_dur(e.duration)}, {"误码 BER", ber_str(e.ber)}, {"丢包", loss_str(e.loss)},
  };
  for (int k = 0; k < 9; ++k) {
    field_cell_small(colX[k % 3], rowY[k / 3], 92, rows[k].name, rows[k].value.c_str());
  }

  if (e.text[0]) {
    label_fit(12, 182, 296, (String("消息: ") + e.text).c_str(), COLOR_TEXT_DIM, uifont::FONT_SMALL);
  }
}

/* ------------------------------------------------------------------
 * 设置页: 左卡终端设置 / 右卡 Pi-Star 管理
 * ---------------------------------------------------------------- */
/* 设置页右卡末行: 电源动作倒计时 / 更新进度 / 最近一次后端消息
 * V0.7.13: 抽出为独立函数, 供秒级局部刷新只重绘这一行 (约 140x15px),
 * 不再整屏重绘设置页 (原实现每圈 dirty=true 导致屏幕颤抖)。 */
static void draw_settings_power_line(bool erase) {
  const pistar::ConnState st = pistar::state();
  const UpdateInfo up = appdata::update_info();
  const unsigned long now = millis();
  char b[96];
  if (erase) {
    G().fillRect(170, 179, 140, 15, COLOR_PANEL);
    cur_bg = COLOR_PANEL;
  }
  if (power.recent == 613 && power.recentAt && now - power.recentAt < 300000UL) {
    unsigned long el = (now - power.recentAt) / 1000;
    if (el < 20) snprintf(b, sizeof(b), "正在关闭… %lus 后可断电", 20 - el);
    else snprintf(b, sizeof(b), "Pi-Star 已关闭, 可安全断电");
    label_fit(172, 178, 136, b, COLOR_WARN, uifont::FONT_SMALL);
  } else if (power.recent == 612 && power.recentAt && now - power.recentAt < 90000UL) {
    unsigned long el = (now - power.recentAt) / 1000;
    if (el < 45) snprintf(b, sizeof(b), "正在重启… 约 %lus", 45 - el);
    else snprintf(b, sizeof(b), "重启中, 等待恢复…");
    label_fit(172, 178, 136, b, COLOR_WARN, uifont::FONT_SMALL);
  } else if (up.running) {
    if (up.detail[0]) snprintf(b, sizeof(b), "%s中 %lus · %s", up.title, up.elapsedSec, up.detail);
    else snprintf(b, sizeof(b), "%s中 %lus", up.title, up.elapsedSec);
    label_fit(172, 178, 136, b, COLOR_WARN, uifont::FONT_SMALL);
  } else if (up.hasResult && up.finishedAt && now - up.finishedAt < 60000UL) {
    label_fit(172, 178, 136, up.detail[0] ? up.detail : (up.ok ? "操作完成" : "操作失败"),
              up.ok ? COLOR_OK : COLOR_ERR, uifont::FONT_SMALL);
  } else {
    label_fit(172, 178, 136, st.lastMsg[0] ? st.lastMsg.c_str() : "配置写入后回读校验",
              COLOR_TEXT_DIM, uifont::FONT_SMALL);
  }
}

void draw_page_settings() {
  const pistar::ConnState st = pistar::state();
  const UpdateInfo up = appdata::update_info();
  const unsigned long now = millis();
  char b[96];

  // ---- 左卡 (4..155): 终端设置 ----
  panel(4, CY, 152, CH, COLOR_PANEL);
  cur_bg = COLOR_PANEL;
  uifont::draw(G(), 12, 30, "终端设置", COLOR_ACCENT, COLOR_PANEL, uifont::FONT_BODY);

  button(12, 48, 136, 26, "Wi-Fi 配网", 600, false, COLOR_PANEL2);
  snprintf(b, sizeof(b), "屏幕亮度 %d", (int)brightness());
  button(12, 76, 136, 26, b, 601, false, COLOR_PANEL2);
  bool flip = (store::ui_display_flip() != 0);
  snprintf(b, sizeof(b), "屏幕 180° 翻转: %s", flip ? "开" : "关");
  button(12, 104, 136, 26, b, 602, flip, COLOR_PANEL2);

  // 左卡下半部: 本机网络信息 (只读展示)
  const bool wc = wifi::connected();
  cur_bg = COLOR_PANEL;
  value_line(12, 132, 136, "本机 IP", wc ? wifi::local_ip().c_str() : "—",
             COLOR_TEXT_DIM, wc ? COLOR_TEXT : COLOR_TEXT_DIM, uifont::FONT_SMALL);
  value_line(12, 148, 136, "Wi-Fi", wc ? wifi::current_ssid().c_str() : "—",
             COLOR_TEXT_DIM, wc ? COLOR_TEXT : COLOR_TEXT_DIM, uifont::FONT_SMALL);

  // ---- 右卡 (164..315): Pi-Star 管理 ----
  panel(164, CY, 152, CH, COLOR_PANEL);
  cur_bg = COLOR_PANEL;
  uifont::draw(G(), 172, 30, "Pi-Star 管理", COLOR_ACCENT, COLOR_PANEL, uifont::FONT_BODY);
  label_right(308, 32, st.logged ? "已登录" : "未登录", st.logged ? COLOR_OK : COLOR_WARN, uifont::FONT_SMALL);

  button(172, 48, 136, 22, "登录 Pi-Star 后台", 611, false, COLOR_PANEL2);
  button(172, 72, 136, 22, "配置方案", 502, false, COLOR_PANEL2);
  button(172, 96, 136, 22, "更新软件包", 604, up.running, COLOR_PANEL2);
  bool pRestart = (power.pending == 612 && now - power.pendingAt < 4000);
  bool pShutdown = (power.pending == 613 && now - power.pendingAt < 4000);
  button(172, 122, 66, 22, "重启", 612, pRestart, COLOR_PANEL2);
  button(242, 122, 66, 22, "关闭", 613, pShutdown, COLOR_PANEL2);

  label_fit(172, 150, 136, "固件 V" FIRMWARE_VERSION " · " BOARD_SHORT_NAME, COLOR_TEXT_DIM, uifont::FONT_SMALL);
  label_fit(172, 164, 136, "目标 OS " TARGET_PISTAR_VERSION, COLOR_TEXT_DIM, uifont::FONT_SMALL);

  // 末行: 优先显示电源动作倒计时 / 更新进度 / 最近一次后端消息
  draw_settings_power_line(false);
}

/* ------------------------------------------------------------------
 * 覆盖页: Wi-Fi 配网 (每页 5 个 SSID, 行高 22px)
 * ---------------------------------------------------------------- */
void draw_page_wifi() {
  panel(CX, CY, CW, CH, COLOR_PANEL);
  cur_bg = COLOR_PANEL;
  uifont::draw(G(), 12, 30, "Wi-Fi 配网", COLOR_ACCENT, COLOR_PANEL, uifont::FONT_BODY);
  button(244, 28, 64, 22, "返回", 730, false, COLOR_PANEL2);

  int n = wifi::scan_count();
  int pages = (n + UI_WIFI_PER_PAGE - 1) / UI_WIFI_PER_PAGE;
  if (pages < 1) pages = 1;
  if (wifist.page >= pages) wifist.page = 0;
  if (pages > 1) {
    char pb[24];
    snprintf(pb, sizeof(pb), "下页 %d/%d", wifist.page + 1, pages);
    button(170, 28, 70, 22, pb, 732, false, COLOR_PANEL2);
  }

  if (wifist.scanning) {
    uifont::draw(G(), 12, 72, "正在扫描附近 Wi-Fi 网络…", COLOR_WARN, COLOR_PANEL, uifont::FONT_BODY);
    uifont::draw(G(), 12, 96, "请稍候, 扫描完成后自动列出", COLOR_TEXT_DIM, COLOR_PANEL, uifont::FONT_SMALL);
  } else if (n == 0) {
    uifont::draw(G(), 12, 72, "未扫描到网络", COLOR_TEXT_DIM, COLOR_PANEL, uifont::FONT_BODY);
    label_fit(12, 96, 296, "点右下角 扫描 重试; 也可用手机连设备热点配网", COLOR_TEXT_DIM, uifont::FONT_SMALL);
  } else {
    int y = 56;
    for (int k = 0; k < UI_WIFI_PER_PAGE; ++k) {
      int idx = wifist.page * UI_WIFI_PER_PAGE + k;
      if (idx >= n) break;
      bool sel = (wifist.selected == idx);
      if (sel) {
        G().fillRoundRect(8, y, 304, 21, 4, COLOR_PANEL2);
        cur_bg = COLOR_PANEL2;
      } else {
        cur_bg = COLOR_PANEL;
      }
      label_fit(14, y + 1, 200, wifi::scan_ssid(idx).c_str(), sel ? COLOR_ACCENT : COLOR_TEXT, uifont::FONT_BODY);
      char rssi[24];
      snprintf(rssi, sizeof(rssi), "%d dBm%s", wifi::scan_rssi(idx), wifi::scan_open(idx) ? " 开放" : "");
      label_right(306, y + 5, rssi, COLOR_TEXT_DIM, uifont::FONT_SMALL);
      push_zone(8, y, 304, 21, 700 + idx);
      y += 22;
    }
  }
  cur_bg = COLOR_PANEL;

  // 底部一行: 已选 SSID / 密码框 / 保存 / 扫描
  uifont::draw(G(), 12, 173, "已选", COLOR_TEXT_DIM, COLOR_PANEL, uifont::FONT_SMALL);
  label_fit(38, 173, 62, wifist.ssid[0] ? wifist.ssid : "未选择", COLOR_TEXT, uifont::FONT_SMALL);

  G().fillRoundRect(106, 168, 78, 24, 5, COLOR_PANEL2);
  {
    uint16_t save = cur_bg;
    cur_bg = COLOR_PANEL2;
    label_fit(112, 174, 68, wifist.password[0] ? wifist.password : "密码", COLOR_TEXT, uifont::FONT_SMALL);
    cur_bg = save;
  }
  push_zone(106, 168, 78, 24, 720);
  button(186, 168, 72, 24, "保存连接", 721, false, COLOR_PANEL2);
  button(262, 168, 46, 24, wifist.scanning ? "扫描中" : "扫描", 722, wifist.scanning, COLOR_PANEL2);
}

/* ------------------------------------------------------------------
 * 覆盖页: 配置方案 (Pi-Star Profiles — 一键切换数字制式)
 * 数据来自 GET /admin/api/profiles; 加载 POST .../{n}/load;
 * 保存当前设置 POST .../{n}/save; 均回读校验。
 * ---------------------------------------------------------------- */
static uint16_t first_mode_color(const char* modes) {
  char first[16];
  int i = 0;
  while (modes && modes[i] && modes[i] != ',' && i < 15) { first[i] = modes[i]; ++i; }
  first[i] = '\0';
  return i ? mode_color(first) : COLOR_TEXT_DIM;
}

void draw_page_profile() {
  const pistar::ConnState st = pistar::state();
  panel(CX, CY, CW, CH, COLOR_PANEL);
  cur_bg = COLOR_PANEL;

  uifont::draw(G(), 12, 30, "配置方案", COLOR_ACCENT, COLOR_PANEL, uifont::FONT_BODY);

  int cnt = appdata::profile_count();
  int active = appdata::profile_active();

  // 标题行右侧: 当前活动方案
  {
    char act[48];
    if (active <= 0) {
      snprintf(act, sizeof(act), "当前: 未保存");
    } else {
      const char* an = "";
      for (int i = 0; i < cnt; ++i) {
        ProfileItem it = appdata::profile(i);
        if (it.slot == active) { an = it.name; break; }
      }
      if (an[0]) snprintf(act, sizeof(act), "当前: %.20s", an);
      else snprintf(act, sizeof(act), "当前: S%d", active);
    }
    label_right(308, 32, act, active > 0 ? COLOR_OK : COLOR_TEXT_DIM, uifont::FONT_SMALL);
  }

  // 提示行
  if (!st.logged) {
    label_fit(12, 50, 296, "请先到 设置 页登录 Pi-Star 后台", COLOR_WARN, uifont::FONT_SMALL);
  } else if (prof.saveMode) {
    label_fit(12, 50, 296, "点击槽位保存当前设置 (再点 取消保存 退出)", COLOR_WARN, uifont::FONT_SMALL);
  } else {
    label_fit(12, 50, 296, "点击方案加载并切换数字制式 (服务将重启)", COLOR_TEXT_DIM, uifont::FONT_SMALL);
  }

  if (cnt == 0) {
    const char* l1 = "正在读取配置方案…";
    const char* l2 = "";
    if (!st.logged) { l1 = "尚未登录, 无法读取配置方案"; l2 = "登录后点击 刷新方案"; }
    else if (appdata::profiles_loaded()) { l1 = "Pi-Star 中没有已保存的配置方案"; l2 = "请先在网页后台 Profiles 页保存方案"; }
    uifont::draw(G(), 12, 96, l1, COLOR_TEXT_DIM, COLOR_PANEL, uifont::FONT_BODY);
    if (l2[0]) label_fit(12, 120, 296, l2, COLOR_TEXT_DIM, uifont::FONT_SMALL);
  } else {
    int pages = (cnt + UI_PROFILES_PER_PAGE - 1) / UI_PROFILES_PER_PAGE;
    if (pages < 1) pages = 1;
    if (prof.page >= pages) prof.page = 0;
    for (int k = 0; k < UI_PROFILES_PER_PAGE; ++k) {
      int idx = prof.page * UI_PROFILES_PER_PAGE + k;
      if (idx >= cnt) break;
      ProfileItem it = appdata::profile(idx);
      if (it.slot <= 0) continue;
      int ry = 64 + k * 25;
      bool isActive = (it.slot == active);
      bool pendLoad = (prof.pendingLoad == it.slot);
      bool pendSave = (prof.saveMode && prof.pendingSave == it.slot);

      uint16_t rowBg = COLOR_PANEL2;
      G().fillRoundRect(8, ry, 304, 24, 5, rowBg);
      cur_bg = rowBg;
      if (pendSave)      G().drawRoundRect(8, ry, 304, 24, 5, COLOR_WARN);
      else if (isActive) G().drawRoundRect(8, ry, 304, 24, 5, COLOR_OK);
      else if (pendLoad) G().drawRoundRect(8, ry, 304, 24, 5, COLOR_ACCENT);

      char sB[8];
      snprintf(sB, sizeof(sB), "S%d", it.slot);
      uifont::draw(G(), 14, ry + 6, sB, isActive ? COLOR_OK : COLOR_ACCENT, rowBg, uifont::FONT_SMALL);
      label_fit(40, ry + 2, 106, it.empty ? "空槽位" : nn(it.name),
                it.empty ? COLOR_TEXT_DIM : COLOR_TEXT, uifont::FONT_BODY);
      if (!it.empty) {
        label_fit(152, ry + 6, 86, it.modes[0] ? it.modes : "—", first_mode_color(it.modes), uifont::FONT_SMALL);
      }
      if (prof.saveMode) {
        if (pendSave) label_right(306, ry + 6, "再点保存", COLOR_WARN, uifont::FONT_SMALL);
        else label_right(306, ry + 6, it.empty ? "保存到此" : "覆盖保存", COLOR_TEXT_DIM, uifont::FONT_SMALL);
      } else if (isActive) {
        label_right(306, ry + 6, "当前", COLOR_OK, uifont::FONT_SMALL);
      } else if (it.empty) {
        label_right(306, ry + 6, "空", COLOR_TEXT_DIM, uifont::FONT_SMALL);
      } else if (pendLoad) {
        label_right(306, ry + 6, "再点加载", COLOR_ACCENT, uifont::FONT_SMALL);
      } else {
        label_right(306, ry + 6, "加载", COLOR_ACCENT, uifont::FONT_SMALL);
      }
      push_zone(8, ry, 304, 24, 540 + it.slot);
    }
  }

  cur_bg = COLOR_PANEL;
  button(12, 168, 70, 22, "刷新方案", 550, false, COLOR_PANEL2);
  button(86, 168, 80, 22, prof.saveMode ? "取消保存" : "保存当前", 551, prof.saveMode, COLOR_PANEL2);
  int pages = (cnt + UI_PROFILES_PER_PAGE - 1) / UI_PROFILES_PER_PAGE;
  if (pages > 1) {
    button(170, 168, 56, 22, "下页", 552, false, COLOR_PANEL2);
  }
  button(244, 168, 64, 22, "返回", 553, false, COLOR_PANEL2);
}

/* ------------------------------------------------------------------
 * 屏上键盘 (仅用于 Wi-Fi 密码; 320x240 全屏覆盖层)
 * ---------------------------------------------------------------- */
static const char* KB_ROWS[4] = {
  "1234567890",
  "qwertyuiop",
  "asdfghjkl",
  "zxcvbnm"
};

static const char* KB_CAPS_ROWS[4] = {
  "!@#$%^&*()",
  "QWERTYUIOP",
  "ASDFGHJKL",
  "ZXCVBNM"
};

void draw_keyboard() {
  if (!kbd.active) return;

  G().fillRect(0, 0, SCREEN_WIDTH, SCREEN_HEIGHT, 0x0000);
  cur_bg = COLOR_PANEL2;

  const int bx = 4, by = 4, bw = 312, bh = 232;
  G().fillRoundRect(bx, by, bw, bh, 8, COLOR_PANEL2);
  cur_bg = COLOR_PANEL2;

  label(bx + 10, 10, "Wi-Fi 密码", COLOR_ACCENT, uifont::FONT_BODY);
  label_right(bx + bw - 10, 12, kbd.caps ? "大写" : "小写", COLOR_TEXT_DIM, uifont::FONT_SMALL);

  G().fillRoundRect(bx + 10, 30, bw - 20, 24, 4, COLOR_BG);
  cur_bg = COLOR_BG;
  label_fit(bx + 16, 34, bw - 32, kbd.buffer[0] ? kbd.buffer : "请输入…", COLOR_TEXT, uifont::FONT_BODY);
  cur_bg = COLOR_PANEL2;

  const int ky = 60, kw = 29, kh = 26;
  for (int r = 0; r < 4; ++r) {
    const char* row = kbd.caps ? KB_CAPS_ROWS[r] : KB_ROWS[r];
    int len = strlen(row);
    int x = bx + 10 + (r == 2 ? 14 : (r == 3 ? 29 : 0));
    for (int c = 0; c < len; ++c) {
      char key[2] = {row[c], 0};
      button(x + c * kw, ky + r * kh, kw - 3, kh - 2, key, 1100 + r * 16 + c, false, COLOR_PANEL);
    }
  }

  const int fy = ky + 4 * kh + 4;   // 168
  button(bx + 10, fy, 52, 24, "退格", 1200, false, COLOR_PANEL);
  button(bx + 65, fy, 52, 24, "空格", 1201, false, COLOR_PANEL);
  button(bx + 120, fy, 64, 24, "大小写", 1202, kbd.caps, COLOR_PANEL);
  button(bx + 187, fy, 115, 24, "确定", 1204, false, COLOR_OK);
  button(bx + 10, fy + 28, bw - 20, 24, "取消", 1205, false, COLOR_PANEL);
}

/* ------------------------------------------------------------------ */
void begin() {
#if defined(BOARD_HAS_PSRAM)
  uiCanvas.setColorDepth(16);
  uiCanvas.setPsram(true);
  s_canvasOk = (uiCanvas.createSprite(SCREEN_WIDTH, SCREEN_HEIGHT) != nullptr);
  LOG_PRINTF("[UI] 离屏帧缓冲: %s\n",
             s_canvasOk ? "已启用 (PSRAM 320x240)" : "创建失败, 回退直绘");
#else
  /* ESP32-WROOM-32 无 PSRAM: 320x240x2 = 150KB 帧缓冲放不下, 使用直绘模式。
   * 直绘只在页面/键盘/通联态切换时整屏清屏, 常规 1s 刷新由各面板覆盖自身区域, 避免闪烁。 */
  s_canvasOk = false;
  LOG_PRINTLN("[UI] 离屏帧缓冲: 无 PSRAM, 使用直绘模式 (仅切换页面时整屏清屏)");
#endif
  current_page = PAGE_MONITOR;
  dirty = true;
  toast_msg[0] = '\0';
  rec_page = 0;
  detail_index = 0;
  memset(&kbd, 0, sizeof(kbd));
  memset(&wifist, 0, sizeof(wifist));
  memset(&prof, 0, sizeof(prof));
  memset(&power, 0, sizeof(power));
}

void render() {
  clear_zones();
  if (!s_canvasOk) s_elCount = 0;   // 重置本次布局的秒级局部刷新区域记录
  G().startWrite();

  /* 无帧缓冲直绘时: 整屏清屏会闪烁, 只在布局发生切换时清一次。
   * 同一页面内各卡片/顶栏/导航栏都会用不透明底色覆盖自身区域。 */
  static PageId s_lastPage = (PageId)-1;
  static bool   s_lastKbd = false;
  static bool   s_lastOnAir = false;
  static bool   s_lastActivity = false;
  bool needClear = true;
  if (!s_canvasOk) {
    MonitorData md = appdata::monitor();
    if (current_page == PAGE_MONITOR) update_activity_state(md);
    bool act = (current_page == PAGE_MONITOR) && s_inActivity;
    /* V0.7.9: 通联卡(活动页) <-> 空闲页 切换也必须清屏。活动页页头/通联卡占据
     * 4..316 连续区域, 而空闲页是左右两列卡片 (中间 x160..164、右侧 y106..110
     * 有 4px 缝隙), 不清屏会在缝隙和圆角外沿留下旧像素 (弹窗消失后残影)。
     * 短通联由 complete 条目弹卡时 onAir 始终为 false, 仅靠 onAir 变化会漏判。 */
    needClear = (current_page != s_lastPage) || (kbd.active != s_lastKbd) ||
                (md.onAir != s_lastOnAir) || (act != s_lastActivity);
    s_lastPage = current_page;
    s_lastKbd = kbd.active;
    s_lastOnAir = md.onAir;
    s_lastActivity = act;
  }
  if (needClear) G().fillScreen(COLOR_BG);
  cur_bg = COLOR_BG;

  draw_status_bar();

  switch (current_page) {
    case PAGE_MONITOR:   draw_page_monitor();   break;
    case PAGE_RECORDS:   draw_page_records();   break;
    case PAGE_SETTINGS:  draw_page_settings();  break;
    case PAGE_WIFI:      draw_page_wifi();      break;
    case PAGE_PROFILE:   draw_page_profile();   break;
    case PAGE_DETAIL:    draw_page_detail();    break;
    default: break;
  }

  draw_tabbar();

  // 提示条
  if (toast_msg[0] && millis() < toast_until) {
    int w = uifont::width(toast_msg, uifont::FONT_SMALL) + 16;
    if (w > SCREEN_WIDTH - 8) w = SCREEN_WIDTH - 8;
    int x = (SCREEN_WIDTH - w) / 2;
    G().fillRoundRect(x, 2, w, 18, 5, COLOR_PANEL2);
    cur_bg = COLOR_PANEL2;
    label_fit(x + 8, 5, w - 16, toast_msg, COLOR_TEXT, uifont::FONT_SMALL);
  }

  draw_keyboard();

  G().endWrite();
  if (s_canvasOk) {
    uiCanvas.pushSprite(&lcd, 0, 0);   // 一次整屏推送, 无频闪
  }
  dirty = false;
}

/* 无 PSRAM 直绘模式的每秒局部刷新: 只重绘秒级变化的小区域,
 * 不再整屏重绘, 消除 1Hz 频闪 (V0.7.4)。 */
static void refresh_second() {
  if (current_page == PAGE_SETTINGS) {
    unsigned long now = millis();
    if (power.recent &&
        ((power.recent == 613 && now - power.recentAt < 300000UL) ||
         (power.recent == 612 && now - power.recentAt < 90000UL))) {
      /* V0.7.13: 电源倒计时只局部重绘右下角这一行 (~140x15px) */
      G().startWrite();
      draw_settings_power_line(true);
      G().endWrite();
    }
    return;
  }
  if (current_page != PAGE_MONITOR) return;

  MonitorData m = appdata::monitor();
  if (update_activity_state(m)) { dirty = true; return; }   // 通联结束回空闲页: 整屏重绘一次

  if (!s_inActivity) {
    /* 空闲页: 只重绘大时钟区 (~144x48px) */
    G().startWrite();
    draw_idle_clock_block(true);
    G().endWrite();
    return;
  }

  /* 通联页: 只重绘"持续时间"文本 (页头 + 当前布局中的计时字段) */
  ActivityEntry e = effective_activity(m);
  String el = elapsed_str(e);
  bool needFull = false;
  G().startWrite();
  for (int i = 0; i < s_elCount; ++i) {
    ElField& f = s_el[i];
    if (f.kind == EL_HEADER) {
      int nw = uifont::width(el.c_str(), f.size);
      if (nw > f.oldW) { needFull = true; break; }   // 文本变宽 (跨小时等): 回退整屏重绘一次
      G().fillRect(f.rightX - f.oldW - 1, f.y, f.oldW + 1, f.h, COLOR_PANEL);
      uifont::draw(G(), f.rightX - nw, f.y, el.c_str(), COLOR_ACCENT, COLOR_PANEL, f.size);
      f.oldW = (int16_t)nw;
    } else if (f.kind == EL_GRID) {
      G().fillRect(f.x, f.y, f.w, f.h, COLOR_PANEL);
      cur_bg = COLOR_PANEL;
      label_fit(f.x, f.y, f.maxW, el.c_str(), COLOR_TEXT, f.size);
    } else if (f.kind == EL_LINE) {
      String v = (f.src == 1) ? elapsed_str(appdata::slot_activity(0))
                : (f.src == 2) ? elapsed_str(appdata::slot_activity(1)) : el;
      G().fillRect(f.x, f.y, f.w, f.h, COLOR_PANEL);
      cur_bg = COLOR_PANEL;
      value_line(f.x, f.y, f.w, "持续时间", v.c_str(), COLOR_TEXT_DIM, COLOR_TEXT, f.size);
    }
  }
  G().endWrite();
  if (needFull) dirty = true;
}

/* ------------------------------------------------------------------
 * UI 主循环 (core 1): 只做触摸与渲染, 网络请求都在后台任务
 * ---------------------------------------------------------------- */
void loop() {
  /* V0.6.15: 通联开始自动弹回监控页 (QSO-Vision 弹页设计)。
   * 通联卡只在监控页绘制, 若用户当时停留在记录/设置页, 即使 m.onAir=true
   * 也看不到弹窗。用 onAir 上升沿触发一次跳页; 用户在键盘输入/二次确认/
   * Wi-Fi 配网/详情页时不打断, 避免误操作。演示模式不跳 (避免干扰演示)。 */
  {
    MonitorData md = appdata::monitor();
    static bool s_prevOnAir = false;
    bool onAir = md.valid && md.onAir && !md.demo;
    if (onAir && !s_prevOnAir) {
      bool busy = kbd.active || wifist.scanning ||
                  (current_page == PAGE_WIFI) || (current_page == PAGE_DETAIL) ||
                  (prof.pendingLoad != 0) || (prof.pendingSave != 0) || (power.pending != 0);
      if (!busy && current_page != PAGE_MONITOR) goto_page(PAGE_MONITOR);
    }
    s_prevOnAir = onAir;
  }

  /* V0.7.8: 新通联条目立即弹卡。Pi-Star OS 对短 DMR 通联的 in_progress 窗口只有
   * 0.4~1s, 常被 1s 轮询错过而只拿到 complete 条目 (以前只在记录页可见);
   * app_data 对这类新条目也会递增 activity_ping_seq, 这里同样弹通联卡并保持 4s。 */
  {
    unsigned long seq = appdata::activity_ping_seq();
    static unsigned long s_seqSeen = 0;
    if (seq != s_seqSeen) {
      s_seqSeen = seq;
      s_inActivity = true;
      s_holdUntil = 0;     // 交给 update_activity_state 置为 now+4000 (onAir 时自动延长)
      bool busy = kbd.active || wifist.scanning ||
                  (current_page == PAGE_WIFI) || (current_page == PAGE_DETAIL) ||
                  (prof.pendingLoad != 0) || (prof.pendingSave != 0) || (power.pending != 0);
      if (!busy && current_page != PAGE_MONITOR) goto_page(PAGE_MONITOR);
      dirty = true;
    }
  }

  // Wi-Fi 异步扫描轮询 (非阻塞, 扫描期间界面照常刷新/响应)
  if (wifist.scanning && current_page == PAGE_WIFI) {
    int r = wifi::scan_poll();
    if (r >= 0) {
      wifist.scanning = false;
      wifist.page = 0;
      dirty = true;
      if (r == 0) toast("未扫描到 Wi-Fi 网络, 请重试");
    } else if (r == -2) {
      wifist.scanning = false;
      dirty = true;
      toast("Wi-Fi 扫描失败, 请重试");
    }
  }

  // 软件包更新/后台任务结束提示: 每次任务结束只提示一次
  {
    UpdateInfo up = appdata::update_info();
    static unsigned long lastSeq = 0;
    if (up.hasResult && up.resultSeq && up.resultSeq != lastSeq) {
      lastSeq = up.resultSeq;
      toast(up.detail[0] ? up.detail : (up.ok ? "操作完成" : "操作失败"));
      dirty = true;
    }
  }

  handle_touch();

  /* 提示条 / 二次确认按钮按时间到期: 需要重绘一次 (原来靠每秒整屏重绘顺带刷新) */
  {
    unsigned long now = millis();
    static bool s_toastShown = false;
    bool tv = (toast_msg[0] != '\0') && now < toast_until;
    if (s_toastShown && !tv) dirty = true;
    s_toastShown = tv;

    bool cleared = false;
    if (power.pending && now - power.pendingAt >= 4000) { power.pending = 0; cleared = true; }
    if (prof.pendingLoad && now - prof.pendingLoadAt >= 6000) { prof.pendingLoad = 0; cleared = true; }
    if (prof.pendingSave && now - prof.pendingSaveAt >= 6000) { prof.pendingSave = 0; cleared = true; }
    if (cleared) dirty = true;
  }

  /* 空闲页大时钟 / 通联页已持续时间 / 设置页电源倒计时: 每秒刷新 */
  static unsigned long lastTick = 0;
  unsigned long sec = millis() / 1000;
  if (sec != lastTick) {
    lastTick = sec;
    /* V0.7.13: 无 PSRAM 时设置页电源倒计时也走 refresh_second 局部重绘一行;
     * 之前倒计时判断在主循环里每圈 (约 4ms) dirty=true -> 点击「关闭」后
     * 设置页持续整屏重绘, 屏幕颤抖。 */
    if (s_canvasOk) dirty = true;      // 有 PSRAM 帧缓冲: 整帧推屏无频闪
    else refresh_second();             // 无 PSRAM: 仅局部重绘秒级变化区域
  }
  if (dirty) render();
}

} // namespace ui
