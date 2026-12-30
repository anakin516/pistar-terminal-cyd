#pragma once

#include <Arduino.h>

/*
 * 数据模型与 JSON 取值
 * ------------------------------------------------------------------
 * Pi-Star MCP 的 JSON 结构未公开, 因此这里采用 "键路径 + 别名深度搜索"
 * 两种取值方式:
 *   - 键路径: 探测阶段自动记录的实际键路径 (如 "data.callsign"), 精确度高
 *   - 别名搜索: 在整个 JSON 树中按别名表递归查找, 作为兜底
 * 两种方式都只读取实际响应, 不做任何假设性写入。
 */
namespace pmodel {

/* 按键路径取值, 如 "data.callsign"; 路径为空时返回整棵树的匹配结果 */
bool json_get(const String& json, const String& keyPath, String& out);

/* 按别名表 (分号分隔) 在 JSON 树中深度搜索, 返回值与命中的键路径 */
bool json_find_deep(const String& json, const char* aliases, String& out, String& keyPathOut);

/* 数值型取值 */
bool json_num(const String& json, const char* aliases, float& out, String& keyPathOut);

/* 布尔型取值 (接受 true/false、1/0、"on"/"off") */
bool json_bool(const String& json, const char* aliases, bool& out, String& keyPathOut);

/* 判断响应是否为 JSON */
bool looks_like_json(const String& body);

/* 从 HTML 中提取 script/link 引用的 js 文件路径 */
void extract_js_urls(const String& html, String* out, int maxOut);

} // namespace pmodel
