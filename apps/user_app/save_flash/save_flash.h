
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
       偏移 1                 : version 布局版本号 FLASH_LAYOUT_VERSION
       偏移 2                 : size    本结构体的字节数 sizeof(save_flash_t)
       偏移 3 ~               : led / colors / motor 三个状态块紧挨着排列

    三个"自描述"字段都放在最前面，且都是 1 字节（不会因对齐产生填充），
    这样无论结构体怎么增删字段，读 flash 时都先看这 3 个字节能立即判断
    "这条记录是不是当前固件能识别的格式"，再决定是否把后面的字节 memcpy
    到运行时状态里。

    ==========================================================================
    兼容 / 升级规则（FLASH_LAYOUT_VERSION 与 size 的分工）
    --------------------------------------------------------------------------
    1) header  : 只做"是否写过参数"的粗判。flash 是空白（全 0xFF）或者被别的
                 模块踩过时，一般不会是 0xC5，于是走默认参数。
    2) version : 语义版本。只要字段的"含义/类型/取值范围"发生变化（例如
                 brightness 从 0~255 改成 0~100、mode 枚举重排、某个
                 led_color_t 的编号变了），就必须在 save_flash.c 里把
                 FLASH_LAYOUT_VERSION 加 1。旧版本数据一律不解释，直接落回默认。
    3) size    : 结构布局指纹，取 sizeof(save_flash_t)，在编译期自动跟随字段
                 增删。它能识别"version 忘了加"的纯尺寸变化（字段增删、类型
                 宽度变化），把旧长度数据判为无效。
    也就是说：改语义 -> 改 version；改结构 -> size 自动变。两者任一不匹配
    都表示 flash 里的数据不可用，read_flash_device_status_init() 会用默认参数
    覆盖，并在上电后延时存盘一次，flash 里随即变成新布局。

    注意 size 只有 1 字节（u8），所以整个布局必须 <= 255 字节；save_flash.c
    里用编译期断言 save_flash_layout_size_check 来卡住这个上限，超了直接
    编译报错，而不是等运行时静默截断。
*/
#pragma pack(1)
typedef struct
{
    u8 header;  // 头部：FLASH_SAVE_MAGIC(0xC5)。表示"这条记录是被本模块写过的"
                // 有效数据；不等于该值就当作没存过参数
    u8 version; // 布局版本：字段含义变化时递增（见上面 FLASH_LAYOUT_VERSION
                // 升级规则）；与当前固件不一致时整条记录作废
    u8 size;    // 本结构体的大小（sizeof(save_flash_t)），用来判断 flash 里存的
                // 是不是同一套布局；布局一改这个值自动变，旧数据即失效
    led_state_t led;          // LED 灯效状态块（整块存、整块取）
    led_color_store_t colors; // 自定义色表（每颗灯 + 手机麦）
    motor_state_t motor;      // 电机状态块（整块存、整块取）
} save_flash_t;

#pragma pack()
/* pack(1) 的作用：三块子状态内部各自是自然对齐的，但结构体整体按 1 字节
   对齐可以保证"字段顺序 = 字节顺序"，不会插入填充字节。这样 size 字段
   才等价于真实占用的 flash 字节数，读写两端的长度计算也简单可靠。 */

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
