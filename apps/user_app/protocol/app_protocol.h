#ifndef __APP_PROTOCOL_H__
#define __APP_PROTOCOL_H__

#include "cpu.h"
#include "led_strip_sys.h"

/*
    app 通信协议（自定义 BLE 透传）对外接口：收 app 指令执行动作，按同格式上报状态。
    帧格式：3 字节前缀 01 E9 00 + 指令 ID（2 或 3 字节）+ 参数（0 ~ 若干字节）。
    例：01 E9 00 01 01 01 = 受控对象开关 -> 开；01 E9 00 04 03 64 = 亮度 -> 100。
    线程：app_protocol_from_ble() 在蓝牙协议栈线程（只拷贝+投递）；
          其它 app_protocol_*()/app_cmd_*() 在 msg_task；
          app_report_*() 任意线程，只入队，由 usr_ble_task 发出。
*/

/****************************************************************** 帧格式 */
/* frame[0..2] = 01 E9 00 固定前缀；frame[3..] = 指令 ID（2 或 3 字节）；
   其后 = 参数 0 ~ 若干字节，含义由指令 ID 决定。 */
#define APP_FRAME_PREFIX_0   0x01
#define APP_FRAME_PREFIX_1   0xE9
#define APP_FRAME_PREFIX_2   0x00
#define APP_FRAME_PREFIX_LEN 3
#define APP_FRAME_MAX_LEN    20

/* 收到的一帧数据的最大长度（app 下发） */
#define APP_RX_FRAME_MAX_LEN 32

/****************************************************************** 蓝牙线程入口 */
/* 蓝牙线程收到 app 写入的数据：拷贝到静态槽位并投递给 msg_task，不做业务。
 * buf 回调返回后即失效；len 本次写入字节数。线程：蓝牙协议栈线程，不阻塞。 */
void app_protocol_from_ble(const u8 *buf, u16 len);

/* msg_task 里处理一个槽位：解析执行指令 -> 回收槽位 -> 投递 MSG_USER_SAVE_INFO。
 * slot 为 from_ble 投递的槽位指针，空则直接返回。线程：msg_task。 */
void app_protocol_rx_handle(void *slot);

/* 解析一帧：校验前缀/长度，按 app_cmd_table[] 匹配 ID，命中即执行并返回。
 * 校验失败、ID 不匹配、参数越界都静默丢弃。线程：msg_task。 */
void app_protocol_parse(const u8 *frame, u16 len);

/****************************************************************** 上报 */
/* 上报帧同格式；01 02 只作切灯应答和整包同步的寻址前导（参数帧不带）。 */
/* 当前受控对象的开关（01 01）：受控是 FF 时是整机总开关，单颗时是该灯开关 */
void app_report_switch(void);
/* 某一颗灯（或全部灯 0xFF，按第 1 颗灯的值）的亮度/模式/速度，各 1 帧，不带 01 02 前导 */
void app_report_brightness(u8 light_idx);
void app_report_speed(u8 light_idx);
void app_report_mode(u8 light_idx);
void app_report_rgb_value(u8 light_idx);
/* 切灯应答：01 02 前导 + 开关 + 该灯亮度/模式/速度，共 5 帧 */
void app_report_light_selected(void);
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

/* 上报全部状态（app 连上 / 收到 01 03 时）：设备信息、灯珠数量、当前受控灯一组
 * （01 02 -> 开关 -> 亮度 -> 模式 -> 速度）、流星灯 4 帧、灵敏度/麦克风/音乐、
 * 电机 2 帧，共 16 帧；只入队。线程：msg_task。 */
void app_report_all(void);

#endif
