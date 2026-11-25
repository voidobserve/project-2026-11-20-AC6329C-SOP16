#ifndef __USER_BLE_NOTIFY_H__
#define __USER_BLE_NOTIFY_H__

#include "typedef.h"

// 发送缓冲区中，一条指令最大的长度：
#define USER_BLE_NOTIFY_SEND_BUFF_MAX_LEN 30
// 发送缓冲区中，最大的指令数量：
// 连接后要一次上报 4 颗灯（每颗 4 帧）+ 设备信息/流星灯/电机等，约 28 帧，
// 这里留一些余量，避免上报过程中被新指令挤掉
#define USER_BLE_NOTIFY_SEND_BUFF_MAX_NUM 40

typedef struct
{
    // 发送缓冲区
    u8 send_buff[USER_BLE_NOTIFY_SEND_BUFF_MAX_NUM]
                [USER_BLE_NOTIFY_SEND_BUFF_MAX_LEN];
    u16 send_buff_len[USER_BLE_NOTIFY_SEND_BUFF_MAX_NUM];
    u8 send_buff_head;
    u8 send_buff_tail;
    u8 send_buff_num;

    // 存放指令（可以在任意线程调用）
    void (*param_put)(u8 *buff, u16 len);
    // 指令处理函数：没有数据时阻塞等待
    void (*param_handle)(void);
} user_ble_notify_t;

extern volatile user_ble_notify_t user_ble_notify_obj;

/* 初始化（创建信号量），必须在 param_put 之前调用 */
void user_ble_notify_init(void);

#endif
