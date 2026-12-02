#ifndef __LED_STRIP_VOICE_H__
#define __LED_STRIP_VOICE_H__

#include "led_strand_effect.h"

/* ==========================================================================
 * mic 声控采集与声控触发分发
 *
 * 采样方式：外接 mic 接在 PA8（ADC 通道 AD_CH_PA8），由 led_strip_drive.c 的
 *           mic_gpio_init() 把该脚配置成模拟输入（关数字输入、高阻），
 *           mic_sample_get() 直接读 adc_get_value(MIC_CH) 的原始码值，
 *           属于"ADC 采样"而不是"GPIO 电平"方式。
 * 采样周期：sound_handle() 由 led_task 线程每 10ms 调用一次（10ms 心跳信号量
 *           唤醒），即采样率约 100Hz，对灯光/电机律动足够，也不占太多 CPU。
 * 触发判据：当前采样值 × 灵敏度 / 100 > 长期滑动平均值，即"短时能量明显
 *           高于环境底噪"就认为有声音；灵敏度越大越容易触发（门限越低）。
 * 三路输出：RGB 灯（WS2812FX 声控模式）、流星灯（模式 15/16）、
 *           电机（MOTOR_MODE_MUSIC_RULATION），互不影响，可同时触发。
 *
 * 线程约定：RGB 灯 / 流星灯两路标志的读写都在 led_task 线程内完成
 *           （rf24_key_handle、sound_handle、WS2812FX_service 顺序执行），
 *           所以不需要临界区；电机标志由 led_task 置位、由 motor_task 读取
 *           并清零，是"单字节 volatile 标志"的跨线程传递，靠单字节读写的
 *           原子性保证，同样不需要加锁。
 * ========================================================================== */

/* 读取 RGB 灯的声控触发标志（只读，不清零）：本帧有触发返回 1，否则 0 */
u8 get_sound_triggered_by_colorful_lights(void); // 获取 RGB 灯的声控结果
/* 清零 RGB 灯声控触发标志：一帧里所有 RGB 段都读过后，由 WS2812FX_service() 调用 */
void sound_triggered_by_colorful_lights_clear(void);
/* 读取并清零流星灯的声控触发标志：有一次触发返回 1，否则返回 0 */
u8 get_sound_triggered_by_meteor_lights(void);   // 获取流星灯的声控结果
/* 只读电机声控标志，不清零（清零要用 sound_triggered_by_motor_clear()） */
u8 sound_triggered_by_motor_get(void);           // 获取电机的声控结果
/* 清零电机声控标志，避免同一次声音被重复处理 */
void sound_triggered_by_motor_clear(void);

/* RGB 灯声控模式下的灵敏度 增加/减少 */
/* 功能：把 led_state.music.sensitivity 加/减 10（范围 0 ~ 100）
 * 参数：无
 * 返回：无
 * 副作用：不阻塞、不投递消息；只改内存里的运行参数，掉电靠上层存盘逻辑
 *         保存；非声控模式（work_mode != LED_WORK_MODE_MUSIC）直接返回；
 *         运行在 led_task 线程（遥控器按键处理路径）。 */
void colorful_lights_sound_sensitivity_add(void);
void colorful_lights_sound_sensitivity_sub(void);

/* 10ms 调用一次：采集 mic，判断各路是否被声音触发 */
/* 功能：采一个 ADC 值 -> 更新多级滑动平均 -> 与历史平均比较，
 *       超过门限则分别置 RGB / 流星灯 / 电机三路声控标志
 * 参数：无
 * 返回：无
 * 副作用：不阻塞、不投递消息；会读写 led_state / motor_state，
 *         并直接调用 WS2812FX_triggered_by_*() 通知动画库；
 *         必须在 led_task 线程、以 10ms 的固定周期调用（周期变了所有
 *         基于采样点数的超时/平均窗口都会跟着变）。 */
void sound_handle(void);

#endif
