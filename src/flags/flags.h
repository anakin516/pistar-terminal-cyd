#pragma once

/*
 * 国旗数据适配层 (V0.6.5)
 * ------------------------------------------------------------------
 * 数据来源: lim3soft/QSO-Vision-for-Ai-Passport 的 qso_flag_data.c
 *   (源自 lipis/flag-icons 7.6.0, MIT, Copyright 2013 Panayiotis Lipiridis)
 * 原工程用 LVGL, 本项目用 LovyanGFX, 因此只保留纯 RGB565 像素数据,
 * 去掉所有 LVGL 依赖, 用 LovyanGFX 的 pushImage 直接绘制。
 *
 * 查询入口把国家代码/名称(大小写不敏感)映射到 16x12 RGB565 像素数组。
 */
#include <Arduino.h>
#include <stddef.h>

/* qso_flag_data.c 是 C 文件, 用 C++ 编译时需 extern "C" 避免名字修饰不匹配 */
#ifdef __cplusplus
extern "C" {
#endif

#define FLAG_W 16
#define FLAG_H 12

typedef struct {
  const char* code;
  const char* country;
  const uint16_t* pixels;
} FlagEntry;

extern const FlagEntry   qso_country_flags[];
extern const size_t      qso_country_flag_count;

/* 大小写不敏感查询: code(cn) 或名称(China) 均可; 未找到返回 nullptr */
const FlagEntry* flag_find(const char* key);

#ifdef __cplusplus
}
#endif

/* C++ 便捷封装 (flags.cpp) */
const uint16_t* flag_pixels(const char* key);
