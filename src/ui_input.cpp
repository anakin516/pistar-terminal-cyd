#include "ui.h"

#include "app_data.h"
#include "config_store.h"
#include "display.h"
#include "log.h"
#include "pistar_client.h"
#include "project_config.h"
#include "str_util.h"
#include "tone_audio.h"
#include "wifi_manager.h"

/*
 * 触摸与热区事件 (V0.6 · 2.8 寸 320x240 移植版)
 * ------------------------------------------------------------------
 * 热区编号约定 (与 ui_render.cpp 中 push_zone/button 的 id 对应):
 *   100..102   底部导航 (监控 / 记录 / 设置)
 *   200..499   保留 (旧 4 寸版电台页/网络页已删除)
 *   502        设置页 → 配置方案
 *   521/522    记录页 上一页 / 下一页
 *   523        记录详情 返回
 *   530..534   记录行 (点击看详情)
 *   540+slot   配置方案槽位
 *   550..553   配置方案 刷新 / 保存当前 / 下页 / 返回
 *   600..604   设置页 Wi-Fi 配网 / 亮度 / 翻转 / 更新软件包
 *   611..613   设置页 登录 / 重启 Pi-Star / 关闭 Pi-Star
 *   700..719   Wi-Fi 扫描结果行
 *   720..722   Wi-Fi 密码框 / 保存连接 / 扫描
 *   730/732    Wi-Fi 页 返回 / 下页
 *   1100..1149 键盘字符键 (r*16+c)
 *   1200..1205 键盘 退格 / 空格 / 大小写 / (1203 保留) / 确定 / 取消
 */

namespace ui {

static bool     wasPressed = false;
static int16_t  lastX = 0, lastY = 0;

/* ------------------------------------------------------------------ */
static void kb_append(const char* s) {
  size_t len = strlen(kbd.buffer);
  size_t add = strlen(s);
  if (len + add < sizeof(kbd.buffer) - 1) {
    strcat(kbd.buffer, s);
  }
}

static void kb_backspace() {
  size_t len = strlen(kbd.buffer);
  if (!len) return;
  // 回退一个完整 UTF-8 字符 (连续字节 10xxxxxx 一并删除), 避免留下半个汉字
  --len;
  while (len > 0 && ((unsigned char)kbd.buffer[len] & 0xC0) == 0x80) --len;
  kbd.buffer[len] = '\0';
}

/* ------------------------------------------------------------------ */
void on_zone(uint16_t id, int tx, int ty) {
  (void)tx; (void)ty;

  /* 键盘覆盖层优先 */
  if (kbd.active) {
    if (id >= 1100 && id < 1200) {
      static const char* KB_LOWER[4] = { "1234567890", "qwertyuiop", "asdfghjkl", "zxcvbnm" };
      static const char* KB_UPPER[4] = { "!@#$%^&*()", "QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM" };
      int r = (id - 1100) / 16;
      int c = (id - 1100) % 16;
      if (r < 0 || r > 3 || c < 0 || c > 9) { dirty = true; return; }
      const char* row = kbd.caps ? KB_UPPER[r] : KB_LOWER[r];
      if (c >= (int)strlen(row)) { dirty = true; return; }
      char key[2] = {row[c], 0};
      kb_append(key);
    } else if (id == 1200) {
      kb_backspace();
    } else if (id == 1201) {
      kb_append(" ");
    } else if (id == 1202) {
      kbd.caps = !kbd.caps;
    } else if (id == 1204) {
      strncpy(wifist.password, kbd.buffer, sizeof(wifist.password) - 1);
      wifist.password[sizeof(wifist.password) - 1] = '\0';
      kbd.active = false;
    } else if (id == 1205) {
      kbd.active = false;
    }
    dirty = true;
    return;
  }

  /* 底部导航: 监控 / 记录 / 设置 */
  if (id >= 100 && id < 100 + NAV_PAGE_COUNT) {
    goto_page((PageId)(id - 100));
    return;
  }

  /* ---- 通用返回类 ---- */
  if (id == 730) { goto_page(PAGE_SETTINGS); return; }
  if (id == 523) { goto_page(PAGE_RECORDS); return; }
  if (id == 553) {
    prof.saveMode = false;
    prof.pendingLoad = 0;
    prof.pendingSave = 0;
    goto_page(PAGE_SETTINGS);
    return;
  }

  /* ---- 记录页 ---- */
  if (id >= 530 && id < 530 + UI_RECS_PER_PAGE) {
    int idx = rec_page * UI_RECS_PER_PAGE + (int)(id - 530);
    if (idx < appdata::record_count()) {
      detail_index = idx;
      goto_page(PAGE_DETAIL);
    }
    return;
  }
  if (id == 521) {
    if (rec_page > 0) rec_page--;
    dirty = true;
    return;
  }
  if (id == 522) {
    if ((rec_page + 1) * UI_RECS_PER_PAGE < appdata::record_count()) rec_page++;
    else toast("已是最后一页");
    dirty = true;
    return;
  }

  /* ---- 设置页 ---- */
  if (id == 600) {
    wifist.scanning = true;
    wifist.selected = -1;
    wifist.page = 0;
    wifist.password[0] = '\0';
    wifist.ssid[0] = '\0';
    wifi::scan_start();          // 异步扫描, 由 ui::loop 轮询结果, 不阻塞界面
    goto_page(PAGE_WIFI);
    dirty = true;
    return;
  }
  if (id == 601) {
    uint8_t b = brightness();
    /* V0.7.5: 每阶 20 (原 60 一阶太粗, 容易一下过亮); 240 后回到 20, 不跳到 0 黑屏 */
    int nb = ((int)b / 20 + 1) * 20;
    if (nb > 255) nb = 20;
    set_brightness((uint8_t)nb);
    String msg = String("背光亮度 ") + String(nb) + "/255";
    toast(msg.c_str());
    return;
  }
  if (id == 602) {
    // 屏幕 180° 翻转: 显示面板旋转 1 <-> 3, 触摸坐标由 LovyanGFX 随面板自动换算
    bool nf = !(store::ui_display_flip() != 0);
    store::set_ui_display_flip(nf);
    lcd.setDisplayFlip(nf);
    toast(nf ? "屏幕已翻转 180°" : "屏幕方向已恢复");
    dirty = true;
    return;
  }
  if (id == 604) {
    // 更新软件包: 后台 POST /admin/api/updates/packages 并轮询 /admin/api/updates/status
    String msg;
    appdata::request_package_update(msg);
    toast(msg.c_str());
    dirty = true;
    return;
  }
  if (id == 611) {
    bool ok = pistar::login(store::ps_user(), store::ps_pass());
    String msg = ok ? String("登录成功") : (String("登录失败: ") + pistar::state().lastMsg);
    toast(msg.c_str());
    dirty = true;
    return;
  }
  if (id == 612 || id == 613) {
    // 两种电源模式: 612=重启 Pi-Star (POST /admin/api/system/reboot)
    //             613=关闭 Pi-Star (POST /admin/api/system/shutdown)
    if (!pistar::state().logged) { toast("请先登录 Pi-Star 后台"); return; }
    const bool isReboot = (id == 612);
    const char* name = isReboot ? "重启" : "关闭";
    unsigned long now = millis();
    if (power.pending != (int)id || power.pendingAt == 0 || now - power.pendingAt > 4000) {
      power.pending = (int)id;
      power.pendingAt = now;
      String m = String("再次点击 ") + name + " Pi-Star 确认";
      toast(m.c_str());
      dirty = true;
      return;
    }
    // 二次确认通过
    power.pending = 0;
    power.pendingAt = 0;
    const char* path = isReboot ? PSP_ADM_REBOOT : PSP_ADM_SHUTDOWN;
    HttpResponse r;
    bool ok = pistar::request("POST", path, "", "", r);
    bool sent = ok && r.code > 0 && r.code < 400;
    LOG_PRINTF("[POWER] POST %s -> http=%d ok=%d\n", path, r.code, ok ? 1 : 0);
    if (sent) {
      power.recent = (int)id;
      power.recentAt = now;
      toast(isReboot ? "已发送重启指令, 等待设备重启" : "已发送关机指令, 约 20 秒后可断电");
      /* V0.7.11: 确认关机 (关闭 Pi-Star) 成功后播放 73 摩斯音 (--... ...--), 约 1.7s */
      if (!isReboot) tone_audio::play_morse("73");
    } else {
      char mb[64];
      snprintf(mb, sizeof(mb), "%s请求失败 (HTTP %d)", name, r.code);
      toast(mb);
    }
    dirty = true;
    return;
  }
  if (id == 502) {
    prof.page = 0;
    prof.saveMode = false;
    prof.pendingLoad = 0;
    prof.pendingSave = 0;
    goto_page(PAGE_PROFILE);
    appdata::mark_stale();
    return;
  }

  /* ---- 配置方案页 (Pi-Star Profiles) ---- */
  if (id == 550) {
    bool ok = appdata::refresh_profiles();
    toast(ok ? "配置方案已刷新" : "刷新失败, 请确认已登录 Pi-Star");
    dirty = true;
    return;
  }
  if (id == 551) {
    prof.saveMode = !prof.saveMode;
    prof.pendingLoad = 0;
    prof.pendingSave = 0;
    toast(prof.saveMode ? "点击一个槽位保存当前设置" : "已取消保存");
    dirty = true;
    return;
  }
  if (id == 552) {
    int n = appdata::profile_count();
    int pages = (n + UI_PROFILES_PER_PAGE - 1) / UI_PROFILES_PER_PAGE;
    if (pages > 1) prof.page = (prof.page + 1) % pages;
    dirty = true;
    return;
  }
  if (id >= 541 && id <= 548) {
    int slot = id - 540;
    int n = appdata::profile_count();
    int idx = -1;
    for (int i = 0; i < n; ++i) {
      ProfileItem it = appdata::profile(i);
      if (it.slot == slot) { idx = i; break; }
    }
    if (idx < 0) return;
    ProfileItem it = appdata::profile(idx);

    if (prof.saveMode) {
      if (!pistar::state().logged) { toast("请先登录 Pi-Star 后台"); return; }
      // 非空槽位需二次点击确认覆盖; 超时(6s)后重新计为第一次点击
      if (prof.pendingSave == slot && millis() - prof.pendingSaveAt > 6000) prof.pendingSave = 0;
      if (!it.empty && prof.pendingSave != slot) {
        prof.pendingSave = slot;
        prof.pendingSaveAt = millis();
        String m = String("再点一次覆盖保存到 S") + String(slot);
        toast(m.c_str());
        dirty = true;
        return;
      }
      String name = it.empty ? (String("方案") + String(slot)) : String(it.name);
      prof.pendingSave = 0;
      String msg;
      bool ok = appdata::save_profile(slot, name.c_str(), msg);
      if (ok) {
        prof.saveMode = false;
        appdata::mark_stale();
      }
      toast(msg.c_str());
      dirty = true;
      return;
    }

    if (slot == appdata::profile_active()) { toast("已是当前方案"); return; }
    if (prof.pendingLoad == slot && millis() - prof.pendingLoadAt > 6000) prof.pendingLoad = 0;
    if (prof.pendingLoad != slot) {
      prof.pendingLoad = slot;
      prof.pendingLoadAt = millis();
      String m = String("再点一次加载 S") + String(slot) + " (服务将重启)";
      toast(m.c_str());
      dirty = true;
      return;
    }
    prof.pendingLoad = 0;
    String msg;
    bool ok = appdata::load_profile(slot, msg);
    toast(msg.c_str());
    if (ok) appdata::mark_stale();
    dirty = true;
    return;
  }

  /* ---- Wi-Fi 页 ---- */
  if (id >= 700 && id < 720) {
    int idx = id - 700;
    if (idx >= wifi::scan_count()) return;
    wifist.selected = idx;
    strncpy(wifist.ssid, wifi::scan_ssid(idx).c_str(), sizeof(wifist.ssid) - 1);
    wifist.ssid[sizeof(wifist.ssid) - 1] = '\0';
    dirty = true;
    return;
  }
  if (id == 732) {
    int n = wifi::scan_count();
    int pages = (n + UI_WIFI_PER_PAGE - 1) / UI_WIFI_PER_PAGE;
    if (pages > 1) wifist.page = (wifist.page + 1) % pages;
    dirty = true;
    return;
  }
  if (id == 720) {
    kbd.active = true;
    kbd.caps = false;
    kbd.buffer[0] = '\0';
    strncpy(kbd.buffer, wifist.password, sizeof(kbd.buffer) - 1);
    kbd.buffer[sizeof(kbd.buffer) - 1] = '\0';
    dirty = true;
    return;
  }
  if (id == 721) {
    if (!wifist.ssid[0]) { toast("请先选择一个 Wi-Fi"); return; }
    store::save_wifi(String(wifist.ssid), String(wifist.password));
    toast("已保存, 终端将重启并连接");
    dirty = true;
    delay(1500);
    ESP.restart();
    return;
  }
  if (id == 722) {
    wifist.scanning = true;
    wifist.page = 0;
    wifist.selected = -1;
    wifi::scan_start();          // 异步扫描, 不阻塞触摸/渲染
    dirty = true;
    return;
  }
}

/* ------------------------------------------------------------------ */
void handle_touch() {
  int16_t x = 0, y = 0;
  uint_fast8_t count = lcd.getTouch(&x, &y);

  if (count > 0) {
    if (!wasPressed) {
      // 按下即触发: 不再等抬指, 避免快速点击被丢失导致"点不动"
      wasPressed = true;
      lastX = x;
      lastY = y;
      uint16_t id = 0;
      bool hit = hit_zone(x, y, id);
      // 同时打印触摸 IC 原始坐标 (未换算) 与换算后的屏幕坐标, 便于核对
      // 触摸与显示的方向关系; 只在按下瞬间多读一次 I2C, 开销可忽略。
      int16_t rx = -1, ry = -1;
      if (lcd.getTouchRaw(&rx, &ry) == 0) { rx = -1; ry = -1; }
      LOG_PRINTF("[TOUCH] down x=%d y=%d zone=%d (raw=%d,%d)\n",
                 (int)x, (int)y, hit ? (int)id : -1, (int)rx, (int)ry);
      if (hit) {
        on_zone(id, x, y);
        dirty = true;
      }
    }
    return;
  }

  if (wasPressed) {
    wasPressed = false;   // 抬指: 仅复位按下标志, 不重复触发
  }
}

} // namespace ui
