#pragma once

#include <Arduino.h>
#include "ui.h"

/*
 * 数据服务: 后台任务 (core 0) 周期性从 Pi-Star 读取数据并解析到界面模型。
 * 所有 getter 都返回快照值拷贝, 线程安全。
 *
 * 数据来源 (实机验证过的 Pi-Star OS 2026.12.12.1 接口):
 *   GET /api/activity?limit=N         通联活动 + config (呼号/频率/启用模式)
 *   GET /api/system/metrics           CPU/内存/磁盘/温度/运行时间
 *   GET /admin/api/radio/settings     电台设置与位置 (需登录)
 *   GET /admin/api/system/info        OS 版本/主机名 (需登录)
 *   GET /admin/api/supervisor/status  服务状态 (需登录)
 *
 * 演示模式 (store::ui_demo() != 0): 生成带明显 "演示" 标记的模拟数据,
 * 用于在不改变 Pi-Star 实际状态的前提下预览各数字模式布局。
 */
namespace appdata {

void begin();
void start_task();        // 启动后台数据任务 (core 0)
void loop();
void mark_stale();          // 请求后台任务尽快重新拉取全部数据
unsigned long data_beat_ms();  // V0.6.17: 数据任务心跳时刻, 供看门狗检测卡死
unsigned long activity_ping_seq();  // V0.7.8: 新通联通知序号 (含已 complete 的短通联)

void refresh_all();
bool refresh_monitor(bool withMetrics = true);
bool refresh_radio();       // 同时刷新电台设置与位置
bool refresh_location();
bool refresh_links();
bool refresh_system();

MonitorData  monitor();
RadioData    radio();
LocationData location();
SysData      system();
int          link_count();
LinkItem     link(int i);

/* 当前活动通联 (无活动时 valid=false) */
ActivityEntry current_activity();
/* DMR 时隙活动条目: slotIndex 0=TS1, 1=TS2 */
ActivityEntry slot_activity(int slotIndex);
bool          slot_busy(int slotIndex);

/* 最近通联记录 (最新在前) */
int           record_count();
ActivityEntry record(int i);

/* 配置方案 (Pi-Star Profiles): 一键切换数字制式
 *   GET  /admin/api/profiles                  -> {active, activeChanged, slots:[...]}
 *   POST /admin/api/profiles/{n}/load         -> 加载方案 (服务重启)
 *   POST /admin/api/profiles/{n}/save {name}  -> 把当前设置保存到槽位
 * 读写后都重新 GET /admin/api/profiles 回读校验。 */
int         profile_count();
ProfileItem profile(int i);
bool        profiles_loaded();
int         profile_active();        // 当前活动方案槽位号, 0 = 当前设置未保存
bool        refresh_profiles();
bool        load_profile(int slot, String& msg);                  // 加载 + 回读校验
bool        save_profile(int slot, const char* name, String& msg); // 保存当前设置 + 回读校验

/* 是否处于演示数据模式, 以及演示模式编号 -> 名称 (0=关) */
bool        is_demo();
const char* demo_mode_name(uint8_t demoId);

/* 软件包更新 (V0.5.4):
 *   POST /admin/api/updates/packages   启动更新 (409 = 已有任务在运行, 跟随轮询)
 *   GET  /admin/api/updates/status     每 1.5s 轮询 {status:running|complete|error, operation, output}
 * request_package_update() 只登记请求并立即返回, 实际请求在后台任务中执行。 */
UpdateInfo update_info();
bool       request_package_update(String& msg);

/* 取某个可写字段的当前值 (来自 Pi-Star 内存缓存) */
bool field_value(uint8_t writableIndex, String& out);

} // namespace appdata
