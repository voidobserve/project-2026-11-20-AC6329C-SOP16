#ifndef __ONE_WIRE_H__
#define __ONE_WIRE_H__

#include "system/includes.h"

/* ==========================================================================
 * 中道单线通讯（步进电机驱动 IC）接口说明
 *
 * 硬件：一根线 MOTOR_DATA_IO_PORT（默认 PB06）输出控制波形，空闲为高电平。
 * 协议：16bit 控制字，LSB first；起始位 2ms 级 + 16 个数据位 +
 *       2ms 结束位；位宽由 125us 定时器节拍拼出来（0 = 1.0ms，1 = 1.5ms）。
 *       协议没有校验字节，靠连续发送 3 帧容错。
 * 时序：波形由 125us 定时器中断里的状态机产生（one_wire.c），
 *       一帧约 20ms，全程不占用任务时间。
 *
 * 典型调用顺序（app 下发一条电机指令）：
 *     one_wire_set_mode() / one_wire_set_period()    // 只改内存里的状态
 *     motor_package_data(mode, period)               // 组 16bit 控制字
 *     os_taskq_post("msg_task", 1, MSG_SEQUENCER_ONE_WIRE_SEND_INFO)
 *     -> user_msg_task 收到消息后调用 motor_send_data()  // 阻塞发送 3 帧
 *
 * 线程约定：
 *     - one_wire_set_xxx / motor_package_data：任意线程可调，不阻塞；
 *     - motor_send_data()：会 os_time_dly 等整帧发完，只能在 msg_task 调；
 *     - motor_mode_tick()：motor_task 线程每 10ms 调一次；
 *     - make_one_wire() / one_wire_send()：125us 中断上下文，见 one_wire.c。
 * ========================================================================== */

// 声控模式下电机的两个极端速度值（对应 motor_period[] 的首尾）
/* 8  = motor_period[0]，最快档；
   35 = motor_period[5]，最慢档（比 UI 五档里的 26 还要慢一档）。
   声控律动只在这两个极端值之间切换：有声音 -> 最快，静音 2s -> 最慢。 */
#define MOTOR_PERIOD_FASTEST 8
#define MOTOR_PERIOD_SLOWEST 35

// 定义与驱动电机ic通信的引脚
/* PB06 单线输出：既不是 I2C 也不是 UART，就是一根由定时器中断驱动的
   "宽窄脉冲"信号线；换硬件方案时只需要改这个宏。 */
#define MOTOR_DATA_IO_PORT IO_PORTB_06

// 定义电机模式
/* 前三个是"静态模式"：下发一次就保持，不需要周期性状态机；
   后两个是"复合模式"：由 motor_mode_tick() 每 10ms 驱动状态机，
   在合适的时机再以 FORWARD/REVERSE 重新组包下发。
   注意 MOTOR_MODE_MUSIC_RULATION 特意赋 0x05（跳过 4），
   这个值同时会写进 flash，改动会导致老设备读出的模式含义变化。 */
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
/* 注意：这个结构体会被整块写进 flash 并在上电时整块读回，
   所以（1）不要放"只在运行时有效"的临时字段；
        （2）不要随意调整字段顺序或删除字段，否则老设备存的数据会被
             按新布局解释，出现模式/转速错乱；
        （3）新增字段要保证 motor_state_set_default() 里有默认值。 */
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
    /* ↑ 上面是早期用不同电机 IC / 不同固件时实测出来的"模式编号 -> 实际动作"
       对照表，仅供参考：同一个编号在不同批次的 IC 上可能表现不同，
       现在的代码不依赖这张表，而是按 motor_package_data() 里的位定义下发。 */
    u8 on_off;      // 电机开关
    u8 mode;        // 电机模式
    u8 period;      // 转速值：8/13/18/21/26/35
    u8 sensitivity; // 声控模式下的灵敏度 0 ~ 100
    /*
        记录关机前的电机模式，关机后再开机需要恢复成该模式，
        last_mode 不存放 MOTOR_MODE_STOP
    */
    /* 之所以单独存一份 last_mode：用户关机时如果电机停在 STOP，
       下次开机不应该"记住停止"，而应该恢复成上次真正在跑的模式，
       所以 mode 可以被置成 STOP，last_mode 永远保存最后一个非 STOP 模式。 */
    u8 last_mode;
    u8 dir;         // 正反转模式下当前方向：0 正转，1 反转
    u8 speed_index; // 转速值索引（对应 motor_period[]）
} motor_state_t;

extern motor_state_t motor_state;
/* 6 个转速档位的取值表（定义在 one_wire.c）：
   下标 0~5 -> 8/13/18/21/26/35，数值越小转得越快 */
extern u8 motor_period[6];

/* 电机状态恢复默认值 */
/* 功能：把 motor_state 整块 memset 后填入出厂默认值
 *        （开关=开、模式=正转、last_mode=正转、speed_index=0、
 *          period=motor_period[0]=8、sensitivity=85）
 * 参数：无
 * 返回：无
 * 副作用：不阻塞、不投递消息、不发波形；只改内存；
 *         调用上下文：初始化阶段（读 flash 失败或存储格式变化时） */
void motor_state_set_default(void);

/* 功能：查询单线发送是否还在进行中（返回的其实是 send_en 使能位）
 * 参数：无
 * 返回：1 = 正在发送 / 已使能，0 = 空闲
 * 副作用：不阻塞、不投递消息；任意上下文可调（只读 volatile 变量） */
u8 is_one_wire_send_end(void);
/* 功能：使能一帧发送，并让状态机在下一拍从起始位重新开始
 * 参数：无
 * 返回：无
 * 副作用：不阻塞、不投递消息；只置 volatile 标志，
 *         波形由 125us 中断产生；任意上下文可调 */
void one_wire_send_enable(void);

/* 功能：记录电机模式（不发送、不组包）
 * 参数：mode —— 见 MOTOR_MODE_xxx
 * 返回：无
 * 副作用：不阻塞、不投递消息；只改 motor_state.mode；任意线程可调 */
void one_wire_set_mode(motor_mode_t mode);

// 设置电机周期（设置电机转速）
/* 功能：记录转速档位值（不发送、不组包）
 * 参数：p —— 8/13/18/21/26/35，数值越小越快
 * 返回：无
 * 副作用：不阻塞、不投递消息；只改 motor_state.period；任意线程可调
 *         注意：函数名里的 period 指的是"电机转速档位"，不是时间周期 */
void one_wire_set_period(u8 p);

/* 功能：按模式 + 速度组 16bit 控制字（只组包，不发送）
 * 参数：mode      —— STOP / FORWARD / REVERSE 三种有效
 *       speed_val —— 速度字节，写入控制字 bit8 ~ bit15
 * 返回：无
 * 副作用：不阻塞、不投递消息；只改静态 motor_mode_data；任意线程可调 */
void motor_package_data(motor_mode_t mode, u8 speed_val);
/* 功能：把 motor_mode_data 连发 3 帧到单线上
 * 参数：无
 * 返回：无
 * 副作用：**会阻塞**（每帧约 20ms，共约 60~70ms）；
 *         不投递消息；只能在 msg_task 这类允许阻塞的线程里调用，
 *         不能在中断或时间敏感任务里调用 */
void motor_send_data(void);

/* 10ms 调用一次：按当前模式跑对应的状态机 */
/* 功能：电机侧总入口——检测模式切换并统一复位计数器，再分发给对应处理函数
 * 参数：无
 * 返回：无
 * 副作用：可能阻塞（下游会调 motor_send_data()）、可能投递
 *         MSG_SEQUENCER_ONE_WIRE_SEND_INFO；运行在 motor_task 线程，
 *         必须严格 10ms 调用一次（超时都按调用次数折算） */
void motor_mode_tick(void);

/* 按当前状态启动电机（上电、开灯时调用） */
/* 功能：用 motor_state.last_mode 恢复电机运转（组包 + 投递发送消息）
 * 参数：无
 * 返回：无
 * 副作用：不阻塞；**会投递消息** MSG_SEQUENCER_ONE_WIRE_SEND_INFO；
 *         motor_state.on_off 为关时直接返回、不做任何事；
 *         调用上下文：开灯 / 上电恢复流程（非中断） */
void motor_start(void);

/* 各模式的状态机 */
/* 功能：正反转模式状态机，正转 10s、反转 10s 循环
 * 参数/返回：无
 * 副作用：**会阻塞**（内部 motor_send_data()），运行在 motor_task 线程，
 *         由 motor_mode_tick() 每 10ms 调一次，不要单独调用 */
void motor_forward_reverse_mode_handle(void);
/* 功能：音乐律动模式状态机，有声加速到 8 档、静音 2s 回 35 档
 * 参数/返回：无
 * 副作用：不阻塞；**会投递消息** MSG_SEQUENCER_ONE_WIRE_SEND_INFO；
 *         运行在 motor_task 线程，由 motor_mode_tick() 每 10ms 调一次 */
void motor_music_rulation_mode_handle(void);

#endif
