#pragma once

// ===========================================================================
// Pi-Star Terminal —— 全局配置
// 目标设备: Pi-Star OS 2026.12.12.1 (Pi-Star MCP)
// ===========================================================================

// ---- 项目标识 ----------------------------------------------------------
// 呼号不写死在固件里, 运行时取自 Pi-Star 后端 /api/activity 的 config.callsign;
// 这里只放不含呼号的通用设备标识 (V0.6.4)。
#define DEVICE_NAME             "PiStar-Terminal"
#define DEVICE_NAME_CN          "Pi-Star 监控终端"
#define FIRMWARE_VERSION        "0.7.14"
#define TARGET_PISTAR_VERSION   "2026.12.12.1"

// ---- Wi-Fi 配网 ---------------------------------------------------------
/* V0.6.26: 配网热点改为固定名称与固定密码 (不再追加 MAC 后缀, 也不再读 NVS 里的 appw)。
 * 密码长度必须 >= 8 字节 —— ESP32 SDK 在 APClass::create() (libraries/WiFi/src/AP.cpp)
 * 中直接拒绝 1~7 位的密码并返回 false, 配网热点会起不来。 */
#define SETUP_AP_SSID           "Pi-star Terminal"
#define SETUP_AP_PASSWORD       "12345678"
#define SETUP_AP_PREFIX         "PISTAR-SETUP"   // 已弃用, 仅保留供旧引用
#define WIFI_CONNECT_TIMEOUT_MS 20000
#define WIFI_RETRY_INTERVAL_MS  15000
#define WIFI_SCAN_MAX           20

// ---- Web 配网门户 (ESP32 自身) -----------------------------------------
#define WEB_SERVER_PORT         80

// ---- Pi-Star 连接 ------------------------------------------------------
// Pi-Star OS 2026 的管理面板使用自签证书 HTTPS:
//   https://pi-star.local  (官方 beta 说明: "Pi-Star makes its own certificate")
// 同时保留 HTTP 作为回退, 客户端会自动尝试 https -> http。
#define PISTAR_HOSTNAME         "pi-star.local"
#define PISTAR_URL_HTTPS        "https://pi-star.local"
#define PISTAR_URL_HTTP         "http://pi-star.local"
#define PISTAR_DEFAULT_USER     "pi-star"
#define PISTAR_DEFAULT_PASS     "raspberry"
#define PISTAR_CONNECT_TIMEOUT_MS 8000
#define PISTAR_SESSION_TIMEOUT_MS 25000
#define PISTAR_MAX_BODY         (48 * 1024)    // 单次响应最大字节
#define PISTAR_DISCOVERY_MAX_JS (768 * 1024)   // JS bundle 抓取上限

// ---- 界面 (按 2.8 寸 320x240 横屏布局) --------------------------------
#define UI_HEADER_H             22
#define UI_TABBAR_H             40     // 底部导航加高, 便于手指触摸
#define UI_PAGE_MARGIN          4
#define UI_FONT_SMALL           12
#define UI_FONT_BODY            16
#define UI_FONT_TITLE           20
#define UI_FONT_CLOCK           28     // 仅 ASCII (数字时钟)
/*
 * V0.6.15 通联弹窗修复: 活动检测从完整监控刷新中拆出, 高频轻量轮询。
 * 旧值 5000ms 会漏检短 PTT (1-3s) —— 手台发射时若通联恰好落在两次轮询
 * 之间, m.onAir 全程为 false, 弹窗永不弹出。
 * ACTIVITY_POLL_MS 只拉 /api/activity (单次 TLS 握手, JSON 很小), 用于
 * 通联检测/弹窗/音频订阅; METRICS/系统页维持 20s 低频。
 *
 * V0.6.26 (移植自 4 寸项目 V0.8.9): 快刷只取最近 3 条而非 12 条。
 * 实测 Pi-Star 的 /api/activity 在发射开始后约 1.5~2.5s 才会出现
 * status=in_progress 条目, 再叠加 1s 轮询周期 (平均再等 0.5s), 总延迟 2~4s。
 * 把载荷从 12 条 (~4KB) 降到 3 条 (~1.3KB) 可缩短单次请求的传输与解析时间,
 * 4 寸板实测 Pi-Star 侧 CPU 占用 2.7~3.1%、温度 50.5->51.5 度, 负载可接受。
 * 记录页需要的 12 条仍由低频完整刷新维护。
 */
#define ACTIVITY_POLL_MS        500             // 通联活动高频轮询周期 (V0.7.8: 1000->500ms, 更快抓到 in_progress)
#define ACTIVITY_FAST_LIMIT     3               // 高频轮询取几条 (只用于实时通联卡)
#define ACTIVITY_FULL_LIMIT     32              // 完整刷新取几条 (记录页, V0.7.5: 12 -> 32)
#define RECORDS_MAX             32              // 记录缓存容量 (与 ACTIVITY_FULL_LIMIT 对齐)
#define UI_REFRESH_MS           5000            // 完整监控刷新周期 (含 metrics, 保留兼容)

/* V0.6.17 软件看门狗: 数据任务心跳停止超过此值即主动重启。
 * 远大于单次 HTTP 8s 超时 + 慢速网络重试, 只捕获真正死锁/永久阻塞。 */
#define DATA_WDT_MS             120000UL        // 120s 无心跳 -> 重启自恢复

/* V0.6.17 堆水位护栏: 空闲堆长期低于阈值说明碎片化/泄漏已积累到危险水平,
 * 主动重启比继续运行直至自然死机更可靠。仅在[连续 N 次心跳]都低于阈值
 * 才触发, 避免 HTTPS 握手瞬时占用造成的误判。
 * ESP32-S3 可用堆约 300KB, 24KB 是极保守下限 (正常远高于此)。 */
#define HEAP_GUARD_BYTES        24576U          // 24KB 空闲堆下限
#define HEAP_GUARD_STRIKES      6               // 连续 6 次心跳 (60s) 低于下限才重启

// ---- 本地存储 NVS 命名空间 --------------------------------------------
#define NVS_WIFI                "wifi"
#define NVS_PISTAR              "pistar"
#define NVS_BIND                "bind"
#define NVS_UI                  "ui"

// ---- 主题色 (RGB565) --------------------------------------------------
#define COLOR_BG                0x0860   // 深蓝黑
#define COLOR_PANEL             0x10E2   // 面板底
#define COLOR_PANEL2            0x1904   // 次级面板
#define COLOR_LINE              0x4208   // 分隔线
#define COLOR_TEXT              0xFFFF   // 主文字
#define COLOR_TEXT_DIM          0xBDF7   // 次要文字: 浅灰 (黑底可读, 不再用暗灰)
#define COLOR_ACCENT            0x07FF   // 青色高亮 (原 0xE01F 是洋红/紫, 黑底发暗已弃用)
#define COLOR_OK                0x07E0   // 绿
#define COLOR_WARN              0xFD20   // 橙
#define COLOR_ERR               0xF800   // 红
#define COLOR_TX                0xF800   // 发射红
#define COLOR_TAB               0xFC60   // 标签栏选中: 醒目橙色
#define COLOR_TAB_INACTIVE      0xC618   // 标签栏未选中: 浅灰
#define COLOR_SYS               0x35BF   // 系统信息: 亮天蓝
#define COLOR_IDLE              0xA699   // 空闲态: 中浅灰 (原 0x8410 黑底太暗)

// ---- 数字模式专属色 (亮色系, 黑底可读; 不使用紫/洋红) ---------------
#define COLOR_MODE_DMR          0xFC60   // 橙
#define COLOR_MODE_DSTAR        0x35BF   // 天蓝
#define COLOR_MODE_YSF          0x07FF   // 青
#define COLOR_MODE_P25          0x9FE0   // 黄绿
#define COLOR_MODE_NXDN         0xFFE0   // 亮黄
#define COLOR_MODE_M17          0x07E0   // 绿
#define COLOR_MODE_POCSAG       0xC618   // 浅灰
