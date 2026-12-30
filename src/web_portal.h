#pragma once

#include <Arduino.h>

/*
 * ESP32 自带 HTTP 门户:
 *   - 首次开机通过配置热点完成 Wi-Fi 配网
 *   - 已联网时用于查看状态、修改 Pi-Star 连接参数、手动指定 Pi-Star IP
 *   - 中文界面, 手机与电脑浏览器均可用
 */
namespace portal {

void begin();
void loop();
bool started();

} // namespace portal
