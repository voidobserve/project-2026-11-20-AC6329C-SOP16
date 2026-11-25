#ifndef __APP_PROTOCOL_HANDLER_H__
#define __APP_PROTOCOL_HANDLER_H__

#include "cpu.h"

/****************************************************************** 指令处理 */
/*
    一条指令的处理函数：帧前缀、指令 ID、最小帧长、参数范围都由协议层
    （app_protocol.c）校验，校验通过后按 app_cmd_table[] 调用这里的函数。
*/
void app_cmd_light_target(const u8 *frame, u16 len); // 01 02：选择要控制的灯
void app_cmd_sync_all(const u8 *frame, u16 len);     // 01 03：与 app 同步全部状态
void app_cmd_switch(const u8 *frame, u16 len);       // 01 01：总开关

void app_cmd_static_rgb(const u8 *frame, u16 len); // 04 01：静态 RGB 颜色
void app_cmd_mode(const u8 *frame, u16 len);       // 04 02：模式
void app_cmd_brightness(const u8 *frame, u16 len); // 04 03：亮度
void app_cmd_speed(const u8 *frame, u16 len);      // 04 04：速度
void app_cmd_white(const u8 *frame, u16 len);      // 04 06：白光

void app_cmd_phone_mic_color(const u8 *frame, u16 len); // 06 04：手机麦律动颜色
void app_cmd_music_mode(const u8 *frame, u16 len);      // 06 06：声控模式
void app_cmd_mic_type(const u8 *frame, u16 len);        // 06 07：麦克风类型

void app_cmd_meteor_mode(const u8 *frame, u16 len);   // 2F 00：流星灯模式
void app_cmd_meteor_speed(const u8 *frame, u16 len);  // 2F 01：流星灯速度
void app_cmd_meteor_switch(const u8 *frame, u16 len); // 2F 02：流星灯开关
void app_cmd_meteor_period(const u8 *frame, u16 len); // 2F 03：流星灯周期

void app_cmd_sensitivity(const u8 *frame, u16 len); // 2F 05：声控灵敏度
void app_cmd_motor_mode(const u8 *frame, u16 len);  // 2F 06：电机模式
void app_cmd_motor_speed(const u8 *frame, u16 len); // 2F 07：电机转速

#endif
