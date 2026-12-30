#pragma once

/*
 * 固件预置 Wi-Fi 凭据 (V0.7.2: 已清空, 不再内置任何热点密码)
 * ------------------------------------------------------------------
 * 终端开机时按下列顺序自动尝试连接:
 *
 *   1. NVS 中用户自己保存的凭据 (屏上"设置 → Wi-Fi 配网"或网页门户写入的)
 *   2. 本表中的预置热点 (当前为空)
 *
 * 未找到可用凭据时自动开启配置热点 "Pi-star Terminal" (密码 12345678),
 * 手机连热点访问 http://192.168.4.1/ 或在屏上完成配网即可。
 *
 * 如需重新加入编译期预置热点, 把 WIFI_PRESETS 改成数组并填 { "ssid", "pass" }。
 * 注意: SSID 区分大小写, 含空格时必须整体加引号。
 */

#include <stdint.h>

struct wifi_preset_t {
  const char* ssid;
  const char* pass;
};

static const wifi_preset_t* const WIFI_PRESETS = nullptr;
static const uint8_t WIFI_PRESET_COUNT = 0;

/* 单个候选的最大连接尝试次数上限 (避免长时间阻塞 UI) */
#define WIFI_MAX_CANDIDATES 8
