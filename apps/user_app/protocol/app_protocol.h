#ifndef __APP_PROTOCOL_H__
#define __APP_PROTOCOL_H__

#include "cpu.h"
#include "led_strip_sys.h"

/*
    app 通信协议（自定义 BLE 透传协议）对外接口。

    本模块负责两件事：
      1. 收：把 app 下发的一帧数据解析成具体动作（灯/流星灯/电机）；
      2. 发：把设备当前状态按同样的帧格式上报给 app。

    线程约定（很重要）：
      - app_protocol_from_ble()    在蓝牙协议栈线程（multi_att_write_callback）里被调用，
                                   只允许做拷贝 + 投递，不能做业务；
      - app_protocol_rx_handle() /
        app_protocol_parse() /
        app_cmd_*()                都在 msg_task（用户消息线程）里执行；
      - app_report_*()             只往 user_ble_notify 的发送队列里塞帧（任意线程可调用），
                                   真正由 usr_ble_task 通过 notify 发出。
*/

/****************************************************************** 帧格式 */
/*
    一帧指令 = 3 字节前缀 + 指令 ID（2 或 3 字节）+ 参数
    前缀：0x01 0xE9 0x00

    字节序（按帧下标）：
      frame[0..2] = 01 E9 00        固定前缀
      frame[3..]  = 指令 ID          2 字节（如 01 01）或 3 字节（如 04 01 1E）
      其后        = 参数             0 ~ 若干字节，含义由指令 ID 决定

    举例：
      01 E9 00 01 01 01             总开关 -> 开
      01 E9 00 01 02 00 04          选择第 0 颗灯，总灯数 4
      01 E9 00 04 02 07             模式 -> 0x07（三色跳变）
      01 E9 00 04 03 64             亮度 -> 0x64（100）
      01 E9 00 2F 02 01             流星灯开关 -> 开
      01 E9 00 2F 07 08             电机转速 -> 8（motor_period[] 里的值）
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
 * @param buf 蓝牙协议栈给的接收缓冲区首地址（回调返回后即失效，必须立即拷贝）
 * @param len 本次写入的字节数，即一帧的长度（可能只是一帧的一部分，也可能多帧）
 *
 * @note 这里不能做业务处理，否则会阻塞蓝牙协议栈线程
 *       （灯效计算、电机单线发送都比较耗时，放在蓝牙线程会拖慢连接事件）
 *
 * @note 流程：找空槽位 -> 标记占用 -> memcpy 一次 -> 用槽位指针 post 给 msg_task。
 *       槽位由 msg_task 里的 app_protocol_rx_handle() 回收（used = 0）。
 *
 * @note 线程：蓝牙协议栈线程（BLE 回调）。返回值为空，不阻塞。
 */
void app_protocol_from_ble(const u8 *buf, u16 len);

/**
 * @brief msg_task 里调用：解析一帧数据（MSG_APP_PROTOCOL_RX 的 msg[2]）
 *
 * @param slot app_protocol_from_ble() 投递过来的槽位指针（app_rx_slot_t *），
 *             为空时直接返回
 *
 * @note 副作用：解析并执行指令；执行完回收槽位（used = 0）；
 *               再向 msg_task 投递 MSG_USER_SAVE_INFO，延时合并存盘。
 *
 * @note 线程：msg_task（用户消息线程）。
 */
void app_protocol_rx_handle(void *slot);

/**
 * @brief 解析一帧 app 指令
 *
 * @param frame 帧首地址（带 01 E9 00 前缀；也兼容 4 字节 01 02 索引 总灯数）
 * @param len   帧长度（字节）
 *
 * @note 先做前缀/最小长度校验，再按 app_cmd_table[] 的顺序逐条比对指令 ID，
 *       命中一条就调用对应的 app_cmd_*() 并返回（一条指令只执行一次）。
 *       校验失败、ID 不匹配、参数越界都静默丢弃，不回复。
 *
 * @note 线程：msg_task。
 */
void app_protocol_parse(const u8 *frame, u16 len);

/****************************************************************** 上报 */
/*
    上报帧同样使用 01 E9 00 + 指令 ID + 参数的格式。
    需要"指明是哪一颗灯"的上报，会先发一帧 01 02（灯索引 + 总灯数），
    再发具体数据帧；app 以最近一次 01 02 的索引作为后续数据的归属。
*/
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
 *
 * @note 只在 app 打开 notify（写 CCC）后由 msg_task 的 MSG_APP_CONNECTED 调用；
 *       一帧一帧塞进 user_ble_notify 的发送缓冲，由 usr_ble_task 依次发出。
 *       连接时的整包上报是逐颗灯 0~3，不使用 0xFF 广播索引。
 *
 * @note 线程：msg_task。
 */
void app_report_all(void);

#endif
