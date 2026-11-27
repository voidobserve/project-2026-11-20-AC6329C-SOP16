#ifndef __APP_PROTOCOL_HANDLER_H__
#define __APP_PROTOCOL_HANDLER_H__

#include "cpu.h"

/****************************************************************** 指令处理 */
/*
    app 指令处理函数：帧校验由 app_protocol.c 做，命中后按 app_cmd_table[] 调用这里。
    参数位置：2 字节 ID 的首参数在 frame[5]；3 字节 ID（04 01 1E）在 frame[6]。
    约定：返回 void，非法参数静默忽略；全在 msg_task 执行，可直接读写 led_state。
*/

/* 01 02：选灯，frame[5]=灯索引(0~3/0xFF)，frame[6]=总灯数(可选)；回切灯应答 5 帧 */
void app_cmd_light_target(const u8 *frame, u16 len); // 01 02：选择要控制的灯
/* 01 03：app 请求同步全部状态，回 app_report_all() 整包 16 帧；不改任何灯效 */
void app_cmd_sync_all(const u8 *frame, u16 len);     // 01 03：与 app 同步全部状态
/* 01 01：开关，frame[5]=0x01 开/其它关；全部灯=整机(回 4 帧)，单颗只开关该灯(回 1 帧) */
void app_cmd_switch(const u8 *frame, u16 len);       // 01 01：当前受控对象的开关

/* 04 01 1E：静态 RGB，frame[6..8]=R G B，W 固定 0；灯关忽略，回 1 帧颜色 */
void app_cmd_static_rgb(const u8 *frame, u16 len); // 04 01：静态 RGB 颜色
/* 04 02：模式，frame[5]=0~6 静态色/0x07~0x20 动态；灯关忽略，回 1 帧实际模式 */
void app_cmd_mode(const u8 *frame, u16 len);       // 04 02：模式
/* 04 03：亮度，frame[5]=0~100（下游夹取）；灯关忽略，回 1 帧亮度 */
void app_cmd_brightness(const u8 *frame, u16 len); // 04 03：亮度
/* 04 04：速度，frame[5]=0~100；灯关忽略，回 1 帧速度 */
void app_cmd_speed(const u8 *frame, u16 len);      // 04 04：速度
/* 04 06：白光亮度，frame[5]=0~100；灯关忽略，切成自定义静态色并回 1 帧颜色 */
void app_cmd_white(const u8 *frame, u16 len);      // 04 06：白光

/* 06 04：手机麦律动色，frame[5..7]=R G B；灯关或非手机麦忽略，不上报 */
void app_cmd_phone_mic_color(const u8 *frame, u16 len); // 06 04：手机麦律动颜色
/* 06 06：声控模式，frame[5]=0~3；隐含切外麦，灯关忽略，回 1 帧模式 */
void app_cmd_music_mode(const u8 *frame, u16 len);      // 06 06：声控模式
/* 06 07：麦克风类型，frame[5]=0 手机麦/1 外麦；灯关忽略，回 1 帧 */
void app_cmd_mic_type(const u8 *frame, u16 len);        // 06 07：麦克风类型

/* 2F 00：流星灯模式，frame[5]=1~16；未开启时忽略，回 1 帧 */
void app_cmd_meteor_mode(const u8 *frame, u16 len);   // 2F 00：流星灯模式
/* 2F 01：流星灯速度，frame[5]=0~100；不判总开关，回 1 帧 */
void app_cmd_meteor_speed(const u8 *frame, u16 len);  // 2F 01：流星灯速度
/* 2F 02：流星灯开关，frame[5]=0x01 开/其它关；不判总开关，回 1 帧 */
void app_cmd_meteor_switch(const u8 *frame, u16 len); // 2F 02：流星灯开关
/* 2F 03：流星灯周期，frame[5]=2~20 秒；越界忽略，回 1 帧实际值 */
void app_cmd_meteor_period(const u8 *frame, u16 len); // 2F 03：流星灯周期

/* 2F 05：灵敏度，frame[5]=0~100，同时写音乐/流星灯/电机；回 1 帧 */
void app_cmd_sensitivity(const u8 *frame, u16 len); // 2F 05：声控灵敏度
/* 2F 06：电机模式，frame[5]=MOTOR_MODE_*；停止时重复下发=恢复上次模式，回 1 帧 */
void app_cmd_motor_mode(const u8 *frame, u16 len);  // 2F 06：电机模式
/* 2F 07：电机转速，frame[5] 须命中 motor_period[]；回 1 帧 period 值 */
void app_cmd_motor_speed(const u8 *frame, u16 len); // 2F 07：电机转速

#endif
