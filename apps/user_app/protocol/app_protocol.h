#ifndef __APP_PROTOCOL_H__
#define __APP_PROTOCOL_H__

#include "cpu.h"
#include "led_strip_sys.h"

/****************************************************************** 帧格式 */
/*
    一帧指令 = 3 字节前缀 + 指令 ID（2 或 3 字节）+ 参数
    前缀：0x01 0xE9 0x00
*/
#define APP_FRAME_PREFIX_0   0x01
#define APP_FRAME_PREFIX_1   0xE9
#define APP_FRAME_PREFIX_2   0x00
#define APP_FRAME_PREFIX_LEN 3
#define APP_FRAME_MAX_LEN    20

/* 收到的一帧数据的最大长度（app 下发） */
#define APP_RX_FRAME_MAX_LEN 32

/****************************************************************** 蓝牙线程入口 */
/**
 * @brief 蓝牙线程收到 app 写入的数据：只做一次拷贝 + 投递给 msg_task
 *
 * @note 这里不能做业务处理，否则会阻塞蓝牙协议栈线程
 */
void app_protocol_from_ble(const u8 *buf, u16 len);

/**
 * @brief msg_task 里调用：解析一帧数据（MSG_APP_PROTOCOL_RX 的 msg[2]）
 */
void app_protocol_rx_handle(void *slot);

/**
 * @brief 解析一帧 app 指令
 */
void app_protocol_parse(const u8 *frame, u16 len);

/****************************************************************** 上报 */
/* 总开关状态 */
void app_report_switch(void);
/* 某一颗灯（或全部灯）的亮度/模式/速度，会先上报灯索引 */
void app_report_brightness(u8 light);
void app_report_speed(u8 light);
void app_report_mode(u8 light);
void app_report_rgb_value(u8 light);
/* 设备信息（灯具类型） */
void app_report_device_info(void);
/* 灵敏度 */
void app_report_sensitivity(void);
/* 麦克风类型 / 音乐模式 */
void app_report_mic_type(void);
void app_report_music_mode(void);
/* 流星灯 */
void app_report_meteor_switch(void);
void app_report_meteor_speed(void);
void app_report_meteor_period(void);
void app_report_meteor_mode(void);
/* 电机 */
void app_report_motor_mode(void);
void app_report_motor_speed(void);

/**
 * @brief 上报全部状态（app 连接建立后调用）
 *
 * 顺序：设备信息、总开关，
 *       然后每颗 RGB 灯：灯索引 -> 亮度 -> 模式 -> 速度，
 *       最后是流星灯、灵敏度、电机
 */
void app_report_all(void);

#endif
