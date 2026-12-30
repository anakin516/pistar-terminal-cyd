#pragma once

#include <Arduino.h>

/*
 * Wi-Fi 管理: STA 连接 / 配置热点 / 扫描 / mDNS
 *
 * 连接优先级 (V0.6.1):
 *   1. NVS 中用户保存的凭据 (屏上配网 / 网页门户写入)
 *   2. include/wifi_presets.h 中随固件烧录的预置热点
 * 开机时先扫描一次, 只对当前可见的热点发起连接; 连上预置热点后会把该凭据
 * 写入 NVS, 下次开机优先直连。
 */
namespace wifi {

void   begin();                                   // 初始化, 设置持久化策略
bool   connect_saved(uint32_t timeoutMs);         // 用已保存凭据 + 预置热点连接, 返回是否成功
void   start_ap();                                // 启动配置热点 (与 STA 共存)
void   stop_ap();
bool   ap_active();
String ap_ssid();
String ap_ip();

bool   connected();
String local_ip();
int    rssi();
String current_ssid();

/* 扫描结果 */
int    scan();                                    // 同步扫描 (仅网页门户使用), 返回网络数量
int    scan_start();                              // 启动异步扫描, 立即返回 (不阻塞 UI)
int    scan_poll();                               // 轮询异步扫描: -1 进行中 / -2 失败 / >=0 网络数量
int    scan_count();
String scan_ssid(int i);
int    scan_rssi(int i);
bool   scan_open(int i);

/* 主循环: 断线重连 */
void   loop();

/* 解析 Pi-Star 主机名 (mDNS), 失败返回 0 */
uint32_t resolve_host(const String& host);

} // namespace wifi
