#ifndef __LED_STRIP_VOICE_H__
#define __LED_STRIP_VOICE_H__

#include "led_strand_effect.h"

u8 get_sound_triggered_by_colorful_lights(void); // 获取 RGB 灯的声控结果
u8 get_sound_triggered_by_meteor_lights(void);   // 获取流星灯的声控结果
u8 sound_triggered_by_motor_get(void);           // 获取电机的声控结果
void sound_triggered_by_motor_clear(void);

/* RGB 灯声控模式下的灵敏度 增加/减少 */
void colorful_lights_sound_sensitivity_add(void);
void colorful_lights_sound_sensitivity_sub(void);

/* 10ms 调用一次：采集 mic，判断各路是否被声音触发 */
void sound_handle(void);

#endif
