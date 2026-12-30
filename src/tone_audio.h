#pragma once

#include <Arduino.h>

/* V0.7.11: 板载扬声器摩斯音 (开机 59 / 关机 73)
 * 非阻塞状态机, 由 main loop() 调用 tone_audio::loop() 推进。 */
namespace tone_audio {

void begin();
void play_morse(const char* text);   // 支持数字 0-9, 空格为词间隔
void stop();
void loop();
bool busy();

} // namespace tone_audio
