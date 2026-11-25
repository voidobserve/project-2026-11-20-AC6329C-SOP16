
#ifndef __SAVE_FLASH_H__
#define __SAVE_FLASH_H__

#include "led_strip_sys.h"
#include "one_wire.h"

#pragma pack(1)
typedef struct
{
    u8 header; // 头部：FLASH_SAVE_MAGIC
    u8 size;   // 本结构体的大小，用来判断 flash 里存的是不是同一套布局
    led_state_t led;
    motor_state_t motor;
} save_flash_t;

#pragma pack()

// 需要保存数据时，延时保存的时间：（单位：ms）
#define DELAY_SAVE_FLASH_TIMES ((u16)3000)

u8 read_flash_device_status_init(void); // 返回 1 表示用了默认参数，需要存盘
void save_user_data_area3(void);

void save_user_data_enable(void);

u8 save_user_data_time_count_down(void); // 返回 1 表示倒计时结束，需要写 flash

#endif
