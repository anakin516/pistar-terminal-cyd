#include "tone_audio.h"

#include "board_pins.h"
#include "log.h"

#if defined(PIN_SPK) && (PIN_SPK >= 0) && defined(PIN_AMP_EN) && (PIN_AMP_EN >= 0)
#define TONE_AUDIO_ENABLED 1
#endif

namespace {

#if defined(TONE_AUDIO_ENABLED)

const uint32_t TONE_HZ = 700;    // CW 侧音频率
const uint16_t UNIT_MS = 60;     // 1 个摩斯单位 (~20 WPM): 点 1 / 划 3 / 点划间隔 1 / 字符间隔 3

enum SegKind : uint8_t { SEG_SILENCE = 0, SEG_TONE = 1 };
struct Seg { uint16_t ms; uint8_t kind; };

Seg     s_segs[64];
int     s_cnt = 0;
int     s_idx = 0;
unsigned long s_startMs = 0;
bool    s_active = false;

const char* morse_of(char c) {
  switch (c) {
    case '0': return "-----";
    case '1': return ".----";
    case '2': return "..---";
    case '3': return "...--";
    case '4': return "....-";
    case '5': return ".....";
    case '6': return "-....";
    case '7': return "--...";
    case '8': return "---..";
    case '9': return "----.";
    default:  return nullptr;
  }
}

void seg_push(uint16_t ms, uint8_t kind) {
  if (ms == 0) return;
  if (s_cnt > 0 && s_segs[s_cnt - 1].kind == kind) {
    s_segs[s_cnt - 1].ms = (uint16_t)(s_segs[s_cnt - 1].ms + ms);
    return;
  }
  if (s_cnt < (int)(sizeof(s_segs) / sizeof(s_segs[0]))) s_segs[s_cnt++] = { ms, kind };
}

void amp_on() {
#if defined(AMP_EN_ACTIVE_LOW) && (AMP_EN_ACTIVE_LOW == 1)
  digitalWrite(PIN_AMP_EN, LOW);    // 8002E SHUTDOWN 低有效: 拉低打开功放
#else
  digitalWrite(PIN_AMP_EN, HIGH);
#endif
}

void amp_off() {
#if defined(AMP_EN_ACTIVE_LOW) && (AMP_EN_ACTIVE_LOW == 1)
  digitalWrite(PIN_AMP_EN, HIGH);   // 静音
#else
  digitalWrite(PIN_AMP_EN, LOW);
#endif
}

void tone_set(bool on) {
  if (on) ledcWriteTone(PIN_SPK, TONE_HZ);   // 50% 占空比方波
  else    ledcWriteTone(PIN_SPK, 0);
}

#endif // TONE_AUDIO_ENABLED

} // namespace

namespace tone_audio {

void begin() {
#if defined(TONE_AUDIO_ENABLED)
  pinMode(PIN_AMP_EN, OUTPUT);
  amp_off();                      // 上电先静音, 避免爆音
  ledcAttach(PIN_SPK, TONE_HZ, 10);
  ledcWriteTone(PIN_SPK, 0);
  s_cnt = s_idx = 0;
  s_active = false;
  LOG_PRINTF("[TONE] 扬声器 GPIO%d / 功放使能 GPIO%d (低有效) 摩斯音就绪\n", PIN_SPK, PIN_AMP_EN);
#endif
}

void play_morse(const char* text) {
#if defined(TONE_AUDIO_ENABLED)
  if (!text) return;
  if (s_active) stop();
  s_cnt = s_idx = 0;
  bool first = true;
  const char* p = text;
  while (*p) {
    char c = *p++;
    if (c == ' ') {
      seg_push(UNIT_MS * 7, SEG_SILENCE);   // 词间隔
      continue;
    }
    const char* m = morse_of(c);
    if (!m) continue;
    if (!first) seg_push(UNIT_MS * 3, SEG_SILENCE);   // 字符间隔
    first = false;
    for (const char* q = m; *q; ++q) {
      if (q != m) seg_push(UNIT_MS, SEG_SILENCE);     // 点划间隔
      seg_push(*q == '-' ? (uint16_t)(UNIT_MS * 3) : UNIT_MS, SEG_TONE);
    }
  }
  if (s_cnt == 0) return;
  s_active = true;
  s_idx = 0;
  s_startMs = millis();
  amp_on();
  tone_set(s_segs[0].kind == SEG_TONE);
#endif
}

void stop() {
#if defined(TONE_AUDIO_ENABLED)
  if (s_active) tone_set(false);
  amp_off();
  s_active = false;
#endif
}

void loop() {
#if defined(TONE_AUDIO_ENABLED)
  if (!s_active) return;
  unsigned long now = millis();
  if (now - s_startMs < s_segs[s_idx].ms) return;
  s_startMs += s_segs[s_idx].ms;
  s_idx++;
  if (s_idx >= s_cnt) {
    stop();
    return;
  }
  tone_set(s_segs[s_idx].kind == SEG_TONE);
#endif
}

bool busy() {
#if defined(TONE_AUDIO_ENABLED)
  return s_active;
#else
  return false;
#endif
}

} // namespace tone_audio
