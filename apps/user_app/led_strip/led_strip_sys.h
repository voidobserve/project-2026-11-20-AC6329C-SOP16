/*****************************************************************************
 * led_strip_sys.h -- 灯效应用层的对外接口与状态定义（不涉及输出时序）。
 * 口径：light_idx 0~3 = 单颗，0xFF(LED_LIGHT_ALL) = 全部（查询类不接受 0xFF）；
 * 模式 0~6 命名静态色 / 0x07~0x20 动态 / 0xFE 自定义静态色；亮度·速度·灵敏度统一 0~100。
 * 线程：setter 与 power 类可在 msg_task 或 led_task 调；带 apply 的只能在灯效线程调；不写 flash。
 *****************************************************************************/

#ifndef __LED_STRIP_SYS_H__
#define __LED_STRIP_SYS_H__

#include "cpu.h"
#include "led_strip_drive.h"

/* 段 = WS2812FX 的配置单位：LED_SEG_RGB_1~4 -> 逻辑像素 0~3，LED_SEG_METEOR -> 4~15。 */
enum
{
    LED_SEG_RGB_1 = 0, // RGB 灯 1 -> 逻辑像素 0
    LED_SEG_RGB_2,     // RGB 灯 2 -> 逻辑像素 1
    LED_SEG_RGB_3,     // RGB 灯 3 -> 逻辑像素 2
    LED_SEG_RGB_4,     // RGB 灯 4 -> 逻辑像素 3
    LED_SEG_METEOR,    // 流星灯   -> 逻辑像素 4 ~ 15
    LED_SEG_NUM
};

/* "控制全部灯"的灯索引 0xFF：只有 led_set_xxx 类认，查询类只接受 0~3（越界得 0 / 黑） */
#define LED_LIGHT_ALL 0xFF
#define LED_LIGHT_NUM RGB_LIGHT_NUM

/* app 的"自定义静态色"模式号 0xFE：内部为 LED_MODE_STATIC + LED_COLOR_CUSTOM */
#define LED_APP_MODE_CUSTOM_STATIC 0xFE

/* 动画按满亮度 255 运算，亮度缩放统一在输出层 ws281x_show() 做 */
#define LED_FULL_BRIGHTNESS 255
/* 亮度下限：0% 输出系数 25（不灭灯），1%~100% 映射到 26~255 */
#define LED_BRIGHTNESS_MIN 25
#define LED_BRIGHTNESS_PERCENT_MAX 100
/* RGB 段速度范围（越小越快）：0~100% 线性映射到 5000~200 */
#define LED_SPEED_SLOW 5000
#define LED_SPEED_FAST 200
/* 流星灯段速度范围（越小越快）：0~100% 映射到 330~30 */
#define LED_METEOR_SPEED_SLOW 330
#define LED_METEOR_SPEED_FAST 30

/****************************************************************** 颜色 */
/* 命名色 0~6（红/绿/蓝/青/黄/紫/白）与 app 静态模式号一一对应；CUSTOM 每灯一槽，MUSIC 共用 */
typedef enum
{
    LED_COLOR_RED = 0, // 红
    LED_COLOR_GREEN,   // 绿
    LED_COLOR_BLUE,    // 蓝
    LED_COLOR_CYAN,    // 青
    LED_COLOR_YELLOW,  // 黄
    LED_COLOR_PURPLE,  // 紫
    LED_COLOR_WHITE,   // 纯白（只点 W 通道）
    LED_COLOR_CUSTOM,  // 自定义色：内部色表里按灯区分的 custom 槽
    LED_COLOR_MUSIC,   // 手机麦律动色：内部色表里的 music 槽
    LED_COLOR_NUM
} led_color_t;

/****************************************************************** 模式 */
/* 单颗 RGB 灯模式：0x00 静态色、0x07~0x20 动态效果（枚举值即 app 模式号） */
typedef enum
{
    LED_MODE_STATIC = 0x00, // 静态色（app 模式 0 ~ 6 / 0xFE 在接口层映射到这里）

    LED_MODE_JUMP_RGB = 0x07,       // 三色跳变（红/绿/蓝）
    LED_MODE_JUMP_RAINBOW = 0x08,   // 七色跳变
    LED_MODE_GRADUAL_RGB = 0x09,    // 三色渐变
    LED_MODE_GRADUAL_RAINBOW = 0x0A, // 七色渐变
    LED_MODE_BREATH_RED = 0x0B,     // 红色呼吸
    LED_MODE_BREATH_GREEN = 0x0C,   // 绿色呼吸
    LED_MODE_BREATH_BLUE = 0x0D,    // 蓝色呼吸
    LED_MODE_BREATH_CYAN = 0x0E,    // 青色呼吸
    LED_MODE_BREATH_YELLOW = 0x0F,  // 黄色呼吸
    LED_MODE_BREATH_PURPLE = 0x10,  // 紫色呼吸
    LED_MODE_BREATH_WHITE = 0x11,   // 白色呼吸
    LED_MODE_GRADUAL_RED_GREEN = 0x12, // 红绿渐变
    LED_MODE_GRADUAL_BLUE_RED = 0x13,  // 蓝红渐变
    LED_MODE_GRADUAL_GREEN_BLUE = 0x14, // 绿蓝渐变
    LED_MODE_FLASH_RAINBOW = 0x15,  // 七色频闪
    LED_MODE_FLASH_RED = 0x16,      // 红色频闪
    LED_MODE_FLASH_GREEN = 0x17,    // 绿色频闪
    LED_MODE_FLASH_BLUE = 0x18,     // 蓝色频闪
    LED_MODE_FLASH_CYAN = 0x19,     // 青色频闪
    LED_MODE_FLASH_YELLOW = 0x1A,   // 黄色频闪
    LED_MODE_FLASH_PURPLE = 0x1B,   // 紫色频闪
    LED_MODE_FLASH_WHITE = 0x1C,    // 白色频闪
    LED_MODE_BREATH_RAINBOW = 0x1D, // 七色呼吸
    LED_MODE_BREATH_BLUE_WHITE = 0x1E,      // 蓝白呼吸
    LED_MODE_GRADUAL_BLUE_WHITE = 0x1F,     // 蓝白渐变
    LED_MODE_BREATH_BLUE_WHITE_MIX = 0x20,  // 蓝/纯白/蓝白 三色呼吸

    LED_MODE_LAST = LED_MODE_BREATH_BLUE_WHITE_MIX, // 最后一个动态模式
} led_mode_t;

/* 流星灯模式 = app 协议号 1~16：1~4 单流星，5~14 追逐 / 流水 / 堆积，15~16 声控 */
typedef enum
{
    LED_METEOR_COMET = 1,              // 单流星
    LED_METEOR_COMET_LONG = 2,         // 单流星（长尾）
    LED_METEOR_COMET_REVERSE = 3,      // 单流星（反向）
    LED_METEOR_COMET_LONG_REVERSE = 4, // 单流星（反向，长尾）
    LED_METEOR_COMET_4 = 5,            // 堆积流水
    LED_METEOR_CHASE = 6,              // 两段追逐
    LED_METEOR_CHASE_REVERSE = 7,      // 两段追逐（反向）
    LED_METEOR_HALF_FLOW = 8,          // 上下半轮流
    LED_METEOR_HALF_FLOW_REVERSE = 9,  // 上下半轮流（反向）
    LED_METEOR_SINGLE_FLOW_STACK = 10, // 单点流水 + 堆积
    LED_METEOR_SINGLE_FLOW_STACK_REVERSE = 11, // 单点流水 + 堆积（反向）
    LED_METEOR_STACK_FLOW = 12,        // 堆积流水
    LED_METEOR_STACK_FLOW_REVERSE = 13, // 堆积流水（反向）
    LED_METEOR_STACK_FLOW_BOTH = 14,   // 正向 + 反向堆积流水
    LED_METEOR_SOUND_COMET = 15,       // 声控：单发流星
    LED_METEOR_SOUND_BURST = 16,       // 声控：连发流星
} led_meteor_mode_t;

typedef enum
{
    DEVICE_OFF = 0,
    DEVICE_ON,
} on_off_state_t;

/* 声控触发源：手机麦 / 板上外麦（led_strip_voice.c 按它决定数据来源） */
typedef enum
{
    PHONE_MIC = 0, // 手机麦克风
    EXTERIOR_MIC,  // 外部麦克风
} mic_type_t;

/****************************************************************** 运行参数 */
/* 整组工作模式：决定 4 颗 RGB 灯走哪套调度；单灯模式只在 RGB 模式下生效 */
typedef enum
{
    LED_WORK_MODE_RGB = 0,   // 每颗 RGB 灯各跑各的模式
    LED_WORK_MODE_MUSIC,     // 声控模式（手机麦 / 外麦）
    LED_WORK_MODE_PHONE_MIC, // 手机麦克风律动
} led_work_mode_t;

/* 单颗 RGB 灯运行参数（4 份，下标即灯号）；brightness / speed 是 0~100 百分比 */
typedef struct
{
    u8 on_off;         // 这颗灯自己的开关（DEVICE_ON / DEVICE_OFF）
    led_mode_t mode;   // 模式（见 led_mode_t）
    u8 brightness;     // 亮度 0 ~ 100
    u8 speed;          // 速度 0 ~ 100（100 最快）
    led_color_t color_id; // 静态色 ID（mode == LED_MODE_STATIC 时有效）
} rgb_light_cfg_t;

/* 声控参数：mode 0 渐变 / 1 呼吸 / 2 静态 / 3 跳变；sensitivity 三处共用一份 */
typedef struct
{
    u8 mode;        // 音乐效果 0 ~ 3
    u8 sensitivity; // 声控灵敏度 0 ~ 100
    u8 mic_type;    // mic_type_t
} led_music_cfg_t;

/* 流星灯参数：period 单位秒（2~20）；mode_cycle / period_cnt 是动画库内部运行量 */
typedef struct
{
    u8 on_off;              // 流星灯开关
    led_meteor_mode_t mode; // 流星灯模式（见 led_meteor_mode_t）
    u8 speed;               // 速度 0 ~ 100（100 最快）
    u8 period;              // 播放周期，单位秒（2 ~ 20）
    u8 sensitivity;         // 声控灵敏度 0 ~ 100

    u8 mode_cycle;  // 1: 动画跑完一轮；0: 正在跑
    u16 period_cnt; // 周期计数值，单位 ms（2s ~ 20s）
} led_meteor_cfg_t;

/* 全部灯效状态（整块存 flash；改字段顺序 / 大小需在升级时擦 flash） */
typedef struct
{
    u8 on_off;       // 总开关
    u8 work_mode;    // led_work_mode_t
    u8 active_light_idx; // app 当前控制的灯：0 ~ 3，LED_LIGHT_ALL 表示全部
    u8 light_num;    // app 下发的总灯数（仅用于上报）
    /* 灯珠线序：输出第 i 个字节取逻辑像素的哪个通道（0=R / 1=G / 2=B / 3=W）；全 0 = 用默认宏 */
    u8 pixel_order[RGB_BYTES_PER_LED];
    rgb_light_cfg_t rgb[LED_LIGHT_NUM];
    led_music_cfg_t music;
    led_meteor_cfg_t meteor;
    u8 meteor_brightness; // 流星灯亮度 0 ~ 100，与七彩灯共用（led_set_brightness 同步）
} led_state_t;

extern led_state_t led_state;

/****************************************************************** 消息 */
/* msg_task 的消息号（os_taskq_post 投递）：app 指令 / 单线发送 / 写 flash */
enum
{
    MSG_SEQUENCER_NONE = 0x00,
    MSG_SEQUENCER_ONE_WIRE_SEND_INFO, // 使能单线发送（控制电机）
    MSG_USER_SAVE_INFO,               // 请求存盘（延时合并）
    MSG_USER_SAVE_WRITE,              // 倒计时结束，真正写 flash
    MSG_APP_PROTOCOL_RX, // 收到一条 app 下发数据，msg[2] = 数据指针
    MSG_APP_CONNECTED,   // app 建立连接，需要上报全部灯的状态
};

/****************************************************************** 初始化 */
/* led_state_set_default：只改内存（不碰硬件 / flash）；led_strip_init：建线程前调一次 */
void led_state_set_default(void); // 恢复默认参数（不碰硬件）
void led_strip_init(void);        // 初始化灯带 + 应用默认效果

/****************************************************************** 输出层 */
u8 led_dim_byte(u8 value, u8 brightness);
/* 亮度系数（0~255），ws281x_show() 每帧调用；light_idx 0~3，越界返回 0（全黑） */
u8 led_rgb_brightness_scale(u8 light_idx);
/* 流星灯亮度系数 0~255（随七彩灯亮度一起变） */
u8 led_meteor_brightness_scale(void);

/* 生效的灯珠线序：下标 = 送出第几个字节，值 = 取逻辑像素哪个通道（0=R..3=W）；只在灯效线程读 */
extern u8 led_pixel_order[RGB_BYTES_PER_LED];
/* 从 led_state.pixel_order 恢复线序（未设置则用 LED_PIXEL_SEQUENCE）；上电调一次即可 */
void led_pixel_order_load(void);

/****************************************************************** 效果调度 */
/* 重配请求位：bit0~3 = 4 颗 RGB 灯，bit4 = 流星灯，0xFF = 全部；任意线程置位，灯效线程消费 */
#define LED_APPLY_RGB(i) (1 << (i))
#define LED_APPLY_METEOR (1 << LED_LIGHT_NUM)
#define LED_APPLY_ALL    0xFF

/* 请求重配：只置标志，灯效线程下一拍（10ms 内）处理 */
void led_request_apply(u8 mask);
/* 消费重配请求（只在灯效线程调）：关灯时停动画 + 出黑帧，否则按位重配 */
void led_apply_now(void);

/* 下面三个会重置对应段的动画进度，只能在灯效线程调 */
void led_effect_apply(void);        // 重新应用整组效果
void led_rgb_light_apply(u8 light_idx); // 重新应用单颗 RGB 灯
void led_meteor_apply(void);        // 重新应用流星灯

/****************************************************************** 总开关 */
/* 总开关：开灯顺带恢复电机、关灯顺带停电机；只改状态 + 请求整组重配，不写 flash */
void led_power_on(void);
/* 关灯：停电机 + 整组重配，灯效线程出黑帧 */
void led_power_off(void);
void led_power_switch(u8 on);
u8 led_get_on_off(void);

/****************************************************************** RGB 灯参数设置 */
/* 下面 setter：light_idx 0~3 或 LED_LIGHT_ALL；只改 led_state + 置位，不碰 WS2812FX、不写 flash */
/* 单颗灯开关：关 = 黑段、开 = 按原 mode 重配；整机关着会顺带开机。light_idx 0~3 */
void led_set_light_switch(u8 light_idx, u8 on);
/* 有效开关 = 总开关 && 该灯开关（上报用）；越界返回 DEVICE_OFF */
u8 led_get_light_switch(u8 light_idx);
/* app 模式号：0~6 静态 / 0x07~0x20 动态 / 0xFE 自定义；非法值静默忽略 */
void led_set_mode(u8 light_idx, u8 mode);
/* 亮度 0~100（>100 按 100）：只做输出层缩放，不重跑动画 */
void led_set_brightness(u8 light_idx, u8 brightness);
/* 速度 0~100（100 最快）：七彩模式下会请求重配 */
void led_set_speed(u8 light_idx, u8 speed);
/* 命名静态色 0~6；自定义色请用 led_set_static_raw() */
void led_set_static_color(u8 light_idx, led_color_t color_id);
/* 自定义静态色 r/g/b/w 各 0~255，写入该灯色槽并切成静态自定义色 */
void led_set_static_raw(u8 light_idx, u8 r, u8 g, u8 b, u8 w);
/* 白光：percent 0~100，只点 W 通道（与七彩灯同一曲线，0% 不灭灯） */
void led_set_white(u8 light_idx, u8 percent);
/* app 协议 01 02 索引 [总灯数]：只记录目标，不改灯效、不发重配；
   总灯数可选，传 0 表示保持原值 */
void led_set_light_target(u8 light_idx,
                          u8 light_total); // 01 02：目标灯 + 可选总灯数

/* 上报用：转回 app 模式号 / 当前静态色 RGB(W)；light_idx 只接受 0~3 */
u8 led_get_app_mode(u8 light_idx);
/* 输出 r/g/b（0~255）；light_idx 0~3，越界全写 0 */
void led_get_static_rgb(u8 light_idx, u8 *r, u8 *g, u8 *b);
/* 输出 r/g/b/w（各 0~255）；light_idx 0~3，越界全写 0 */
void led_get_static_rgbw(u8 light_idx, u8 *r, u8 *g, u8 *b, u8 *w);

/****************************************************************** 流星灯 */
/* 流星灯 setter：只改 led_state.meteor；开关 / 模式 / 速度在灯开着时重配段；亮度跟随七彩灯（用 led_set_brightness） */
void led_meteor_switch(u8 on);
void led_meteor_set_mode(u8 mode); // app 协议模式号 1 ~ 16
void led_meteor_set_speed(u8 speed);
/* period 单位秒，2~20；只记参数，下一轮动画生效 */
void led_meteor_set_period(u8 period);
void led_meteor_set_brightness(u8 brightness);

/****************************************************************** 音乐/声控 */
/* 声控 / 手机麦 setter：切 work_mode 并请求整组重配（灵敏度只记参数）。不写 flash */
void led_music_set_mode(u8 mode);
/* type: PHONE_MIC(0) 手机麦 / EXTERIOR_MIC(1) 板上外麦 */
void led_music_set_mic_type(u8 type);
/* sensitivity 0~100（>100 按 100），RGB / 流星灯 / 电机共用 */
void led_music_set_sensitivity(u8 sensitivity);
/* r/g/b 各 0~255，写 music 色槽并切到手机麦模式 */
void led_music_set_phone_color(u8 r, u8 g, u8 b);

/****************************************************************** 电机 */
/* 电机：只改 motor_state + 向 msg_task 投递单线发送（异步），不阻塞、不写 flash */
void led_motor_on(void);
void led_motor_off(void);
/* 电机转速档位：index 0~5 对应 motor_period[]（越小越快），越界按 5 处理；
   灯关着只记参数不驱动，声控模式只记参数；不写 flash */
void led_motor_set_speed_index(u8 speed_index);

#endif
