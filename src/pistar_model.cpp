#include "pistar_model.h"

#include <ArduinoJson.h>

#include "str_util.h"

namespace {

/* 别名表匹配: aliases 以 ';' 分隔, 大小写不敏感 */
bool alias_match(const String& key, const char* aliases) {
  if (!aliases) return false;
  String k = lower_copy(key);
  const char* p = aliases;
  while (p && *p) {
    const char* sep = strchr(p, ';');
    size_t len = sep ? (size_t)(sep - p) : strlen(p);
    if (len && k == String(p, len)) return true;
    if (!sep) break;
    p = sep + 1;
  }
  return false;
}

String variant_to_string(JsonVariant v) {
  if (v.isNull()) return "";
  if (v.is<const char*>()) return String(v.as<const char*>());
  if (v.is<bool>()) return v.as<bool>() ? "true" : "false";
  if (v.is<int>() || v.is<unsigned>()) return String(v.as<long>());
  if (v.is<double>()) return String(v.as<double>(), 6);
  if (v.is<JsonObject>() || v.is<JsonArray>()) {
    String out;
    serializeJson(v, out);
    return out;
  }
  return String(v.as<String>());
}

/* 递归深度搜索 */
bool deep_search(JsonVariant v, const char* aliases, String& out, String& path,
                 String& hitKey, int depth) {
  if (depth > 6 || out.length()) return out.length() > 0;

  if (v.is<JsonObject>()) {
    JsonObject o = v.as<JsonObject>();
    // 第一遍: 同层直接匹配
    for (JsonPair kv : o) {
      if (alias_match(kv.key().c_str(), aliases)) {
        out = variant_to_string(kv.value());
        hitKey = kv.key().c_str();
        path = path.length() ? path + "." + hitKey : hitKey;
        return true;
      }
    }
    // 第二遍: 下钻
    for (JsonPair kv : o) {
      String sub = path.length() ? path + "." + kv.key().c_str() : kv.key().c_str();
      if (deep_search(kv.value(), aliases, out, path, hitKey, depth + 1)) return true;
      (void)sub;
    }
  } else if (v.is<JsonArray>()) {
    JsonArray a = v.as<JsonArray>();
    size_t n = a.size();
    for (size_t i = 0; i < n && i < 32; ++i) {
      if (deep_search(a[i], aliases, out, path, hitKey, depth + 1)) return true;
    }
  }
  return false;
}

/* 解析 JSON, 失败返回 false */
bool parse(const String& json, JsonDocument& doc) {
  if (json.length() < 2) return false;
  DeserializationError err = deserializeJson(doc, json);
  return !err;
}

} // namespace

namespace pmodel {

bool looks_like_json(const String& body) {
  String t = body;
  t.trim();
  if (t.length() < 2) return false;
  char c = t[0];
  return (c == '{' || c == '[');
}

bool json_get(const String& json, const String& keyPath, String& out) {
  if (keyPath.length() == 0) return false;
  JsonDocument doc;
  if (!parse(json, doc)) return false;

  JsonVariant cur = doc.as<JsonVariant>();
  int start = 0;
  while (start < (int)keyPath.length()) {
    int dot = keyPath.indexOf('.', start);
    String seg = (dot < 0) ? keyPath.substring(start) : keyPath.substring(start, dot);
    seg.trim();
    if (seg.length() == 0) return false;

    if (cur.is<JsonObject>() && cur[seg].isNull() == false) {
      cur = cur[seg];
    } else if (cur.is<JsonArray>() && seg.toInt() < (int)cur.size()) {
      cur = cur[seg.toInt()];
    } else {
      return false;
    }
    if (dot < 0) break;
    start = dot + 1;
  }
  if (cur.isNull()) return false;
  out = variant_to_string(cur);
  return true;
}

bool json_find_deep(const String& json, const char* aliases, String& out, String& keyPathOut) {
  out = "";
  keyPathOut = "";
  JsonDocument doc;
  if (!parse(json, doc)) return false;
  String path, hit;
  if (deep_search(doc.as<JsonVariant>(), aliases, out, path, hit, 0)) {
    keyPathOut = path;
    return true;
  }
  return false;
}

bool json_num(const String& json, const char* aliases, float& out, String& keyPathOut) {
  String s;
  if (!json_find_deep(json, aliases, s, keyPathOut)) return false;
  char* end = nullptr;
  double v = strtod(s.c_str(), &end);
  if (end == s.c_str()) return false;
  out = (float)v;
  return true;
}

bool json_bool(const String& json, const char* aliases, bool& out, String& keyPathOut) {
  String s;
  if (!json_find_deep(json, aliases, s, keyPathOut)) return false;
  String l = lower_copy(s);
  if (l == "true" || l == "1" || l == "on" || l == "yes" || l == "simplex") { out = true; return true; }
  if (l == "false" || l == "0" || l == "off" || l == "no" || l == "duplex") { out = false; return true; }
  // 数字
  if (l.length() && isdigit((unsigned char)l[0])) { out = (l.toInt() != 0); return true; }
  return false;
}

void extract_js_urls(const String& html, String* out, int maxOut) {
  int count = 0;
  for (size_t i = 0; i < html.length() && count < maxOut; ++i) {
    // 找到 .js 之前的引号位置
    if (html[i] != '"' && html[i] != '\'') continue;
    char quote = html[i];
    size_t end = html.indexOf(quote, i + 1);
    if (end < 0) break;
    String ref = html.substring(i + 1, end);
    if (ref.length() > 3 && ref.endsWith(".js")) {
      bool dup = false;
      for (int k = 0; k < count; ++k) if (out[k] == ref) { dup = true; break; }
      if (!dup) out[count++] = ref;
    }
    i = end;
  }
}

} // namespace pmodel
