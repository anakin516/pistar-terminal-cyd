#pragma once

#include <Arduino.h>

/*
 * Arduino-ESP32 core 3.x 中 String::trim() 返回 void (不再返回自身),
 * 这里提供可链式的 trimmed() 辅助函数。
 */
inline String trimmed(const String& s) {
  String t = s;
  t.trim();
  return t;
}

/* core 3.x 的 toLowerCase()/toUpperCase() 同样返回 void */
inline String lower_copy(const String& s) {
  String t = s;
  t.toLowerCase();
  return t;
}

inline String upper_copy(const String& s) {
  String t = s;
  t.toUpperCase();
  return t;
}
