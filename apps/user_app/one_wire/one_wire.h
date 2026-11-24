#ifndef __ONE_WIRE_H__
#define __ONE_WIRE_H__

#include "system/includes.h"

// 声控模式下电机的两个极端速度值（对应 motor_period[] 的首尾）
#define MOTOR_PERIOD_FASTEST 8
#define MOTOR_PERIOD_SLOWEST 35

// 定义与驱动电机ic通信的引脚
#define MOTOR_DATA_IO_PORT IO_PORTB_06

// 定义电机模式
enum
{
    MOTOR_MODE_STOP = 0,
    MOTOR_MODE_FORWARD, // 正转
    MOTOR_MODE_REVERSE, // 反转
    // 正反转（先正转、然后反转，再正转，以此作为循环）：
    MOTOR_MODE_FORWARD_REVERSE,
    // 音乐律动
    MOTOR_MODE_MUSIC_RULATION = 0x05,

    MOTOR_MODE_NUM
};
typedef u8 motor_mode_t;

/* 电机运行状态（整块存入 flash） */
typedef struct
{
    /*
        实际测得的模式
        0 -- 停止
        1 -- 反转，之后是摇摆，正转3s，反转3s
        2 -- 正转(约2min)，之后是摇摆，正转约2~3s，反转约2~3s
        3 -- 正转，之后是摇摆，正转5s，反转5s
        4 -- 正转
        5 -- 由主控控制的声控模式
    */
    u8 on_off;      // 电机开关
    u8 mode;        // 电机模式
    u8 period;      // 转速值：8/13/18/21/26/35
    u8 sensitivity; // 声控模式下的灵敏度 0 ~ 100
    /*
        记录关机前的电机模式，关机后再开机需要恢复成该模式，
        last_mode 不存放 MOTOR_MODE_STOP
    */
    u8 last_mode;
    u8 dir;         // 正反转模式下当前方向：0 正转，1 反转
    u8 speed_index; // 转速值索引（对应 motor_period[]）
} motor_state_t;

extern motor_state_t motor_state;
extern u8 motor_period[6];

/* 电机状态恢复默认值 */
void motor_state_set_default(void);

u8 is_one_wire_send_end(void);
void one_wire_send_enable(void);

void one_wire_set_mode(motor_mode_t mode);

// 设置电机周期（设置电机转速）
void one_wire_set_period(u8 p);

void motor_package_data(motor_mode_t mode, u8 speed_val);
void motor_send_data(void);

/* 10ms 调用一次：按当前模式跑对应的状态机 */
void motor_mode_tick(void);

/* 按当前状态启动电机（上电、开灯时调用） */
void motor_start(void);

/* 各模式的状态机 */
void motor_forward_reverse_mode_handle(void);
void motor_music_rulation_mode_handle(void);

#endif
