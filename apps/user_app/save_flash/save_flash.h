
#ifndef __SAVE_FLASH_H__
#define __SAVE_FLASH_H__

#include "led_strip_sys.h"
#include "led_color_store.h"
#include "one_wire.h"

/*
    ==========================================================================
    掉电保存模块（布局定义）
    --------------------------------------------------------------------------
    需要掉电保存的内容一共三块，全部打进同一个 save_flash_t 里，作为一条
    记录写到 syscfg 区域 3（CFG_USER_LED_LEDGTH_DATA）：
        led    : LED 灯效状态（总开关 / 工作模式 / 每颗灯的模式·亮度·速度·静态色
                 / 声控参数 / 流星灯参数），类型 led_state_t
        colors : 自定义颜色表（每颗灯的静态色 + 手机麦律动色），类型
                 led_color_store_t，命名色不在表里，只存被 app / 遥控器改写的
                 自定义 RGBW
        motor  : 电机状态（开关 / 模式 / 转速 / 灵敏度 / 关机前模式 / 方向），
                 类型 motor_state_t
    之所以"整体打包成一条记录"而不是分字段存：一次 syscfg_write 就能完成
    一次完整快照，避免掉电时只写进一半字段（半新半旧）的状态。

    ==========================================================================
    存储布局（save_flash_t 的字段顺序就是 flash 里的字节顺序）
    --------------------------------------------------------------------------
       偏移 0                 : header  固定 FLASH_SAVE_MAGIC(0xC5)
       偏移 1 ~               : led / colors / motor 三个状态块紧挨着排列

    只有 header 一个自描述字段：升级流程每次都整片擦除 flash，不存在
    "旧布局数据被新固件读到"的情况，所以不再存布局版本号和结构体长度。
    以后如果出现"不擦除 flash 的升级"，需要重新加一个校验字段（比如 CRC）。

    ==========================================================================
    有效性判断
    --------------------------------------------------------------------------
    只看 header：等于 FLASH_SAVE_MAGIC(0xC5) 才把后面的字节 memcpy 到运行时
    状态；否则（空白 flash / 被别的模块踩过 / 升级时擦除过）一律调用
    led_state_set_default() 落回默认参数，并在上电后延时存盘一次。
*/
#pragma pack(1)
typedef struct
{
    u8 header; // 头部：FLASH_SAVE_MAGIC(0xC5)，表示"这条记录写过"；
               // 不等于该值就当作没存过参数
    led_state_t led;          // LED 灯效状态块（整块存、整块取）
    led_color_store_t colors; // 自定义色表（每颗灯 + 手机麦）
    motor_state_t motor;      // 电机状态块（整块存、整块取）
} save_flash_t;

#pragma pack()
/* pack(1) 的作用：三块子状态内部各自是自然对齐的，但结构体整体按 1 字节
   对齐可以保证"字段顺序 = 字节顺序"，不会插入填充字节。 */

// 需要保存数据时，延时保存的时间：（单位：ms）
// 作用：把 3 秒内连续发生的多次"要存盘"请求合并成一次 flash 写，
// 既减少 flash 擦写次数（寿命），也避免频繁写 flash 拖慢灯效。
#define DELAY_SAVE_FLASH_TIMES ((u16)3000)

/*
    ---------------------------------------------------------------- 接口
    典型调用序列（实现在 apps/spp_and_le/app_main.c）：
        上电   : read_flash_device_status_init() -> 返回 1 就投递 MSG_USER_SAVE_INFO
        运行中 : 任何状态变化 -> 投递 MSG_USER_SAVE_INFO -> save_user_data_enable()
                 启动 3s 倒计时
        每 10ms: save_user_data_time_count_down() -> 返回 1 就投递
                 MSG_USER_SAVE_WRITE -> save_user_data_area3() 真正写 flash
*/

/* 上电读取 flash 里保存的状态并恢复到运行时全局变量。
   返回 1 表示 flash 里没有可用数据（首次上电 / 布局版本或尺寸不匹配），
   本次已经用了默认参数，调用者应该安排一次存盘把默认值写下去；
   返回 0 表示成功恢复了 flash 里的参数。
   在 user_main() 初始化阶段调用（此时还没有其他业务线程，单线程上下文），
   只读 flash，不写 flash、不投递消息。 */
u8 read_flash_device_status_init(void); // 返回 1 表示用了默认参数，需要存盘

/* 把当前运行时状态快照成 save_flash_t 并写入 flash（区域 3）。
   会真正写 flash（耗时、可能阻塞），还会 os_time_dly(1) 让出 CPU。
   只允许在 msg_task 线程里调用（收到 MSG_USER_SAVE_WRITE 之后），
   不要在 10ms 定时器或中断里调用。不投递消息、不请求重绘。 */
void save_user_data_area3(void);

/* 请求存盘：只是把 3 秒倒计时重新装载并使能，不写 flash。
   多次调用会被合并成一次写盘（防抖）。在 msg_task 线程里由
   MSG_USER_SAVE_INFO 触发；灯效线程 / 蓝牙线程只负责投递消息，不直接调用。 */
void save_user_data_enable(void);

/* 存盘倒计时的 10ms 心跳。返回 1 表示倒计时结束，该真正写 flash 了
   （调用者据此投递 MSG_USER_SAVE_WRITE，把写 flash 挪到 msg_task 线程）。
   在 10ms 软件定时器上下文调用，必须保持轻量：只递减计数，不写 flash、
   不投递消息、不阻塞。 */
u8 save_user_data_time_count_down(void); // 返回 1 表示倒计时结束，需要写 flash

#endif
