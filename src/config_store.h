#pragma once

#include <Arduino.h>
#include "pistar_api.h"
#include "project_config.h"

/*
 * 本地参数存储 (ESP32 NVS)
 *
 * 实现要点 (V0.2 修订):
 *  1. 全部配置在启动时一次性载入内存缓存, 读接口不再触碰 NVS。
 *     原实现每次读取都 open/close NVS, 既慢又会在命名空间不存在时
 *     因 NVS_READONLY 而报 "nvs_open failed: NOT_FOUND"。
 *  2. 命名空间一律以 "读写" 模式打开, 首次运行自动创建, 不再报错。
 *  3. 键路径 (JSON 字段定位) 采用延迟落盘, 避免数据刷新时高频写 Flash。
 *
 * 注意: Preferences 的键名长度上限 15 字符, 因此键名全部采用短名。
 */
namespace store {

// ---- 生命周期 ----
void begin();              // 初始化 NVS 并把全部配置载入内存
void loop();               // 周期性把脏数据落盘

// ---- Wi-Fi ----
bool     load_wifi(String& ssid, String& pass);
void     save_wifi(const String& ssid, const String& pass);
void     clear_wifi();
String   ap_password();
void     set_ap_password(const String& pwd);

// ---- Pi-Star 连接参数 ----
String   ps_host();            // pi-star.local 或手动 IP
void     set_ps_host(const String& h);
String   ps_user();
void     set_ps_user(const String& u);
String   ps_pass();
void     set_ps_pass(const String& p);
String   ps_cookie();          // 会话 Cookie
void     set_ps_cookie(const String& c);
bool     ps_use_https();
void     set_ps_use_https(bool v);
uint32_t ps_last_ip();         // 最近一次成功解析到的 IP (避免每次都查 mDNS)
void     set_ps_last_ip(uint32_t ip);

// ---- 接口绑定 (角色 -> 路径) ----
String   binding(pistar_role_t role);
void     set_binding(pistar_role_t role, const String& path);
uint8_t  verif(pistar_role_t role);
void     set_verif(pistar_role_t role, uint8_t v);

// ---- 字段键路径 (group + alias 全局下标) ----
String   keypath(const char* group, uint8_t aliasIndex);
void     set_keypath(const char* group, uint8_t aliasIndex, const String& path);

// ---- 界面偏好 ----
uint8_t  ui_brightness();      // 0-255
void     set_ui_brightness(uint8_t v);
uint8_t  ui_display_flip();    // 屏幕显示 180° 翻转: 0=关(正常横屏), 1=开
void     set_ui_display_flip(bool flip);
uint8_t  ui_demo();            // V0.5.4 起演示模式已移除, 恒返回 0 (保留接口供旧代码判假)

// ---- 电池 ----
uint16_t bat_droop();          // 实测负载压降 (mV), 0=尚未测量
void     set_bat_droop(uint16_t mv);

} // namespace store
