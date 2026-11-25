#ifndef __LED_STRIP_SYS_H__
#define __LED_STRIP_SYS_H__

#include "cpu.h"
#include "led_strip_drive.h"

/****************************************************************** 灯具配置 */
/* 逻辑段：每颗 RGB 灯一段，流星灯一段。段号与逻辑像素的对应关系见 led_strip_drive.h */
enum
{
    LED_SEG_RGB_1 = 0, // RGB 灯 1 -> 逻辑像素 0
    LED_SEG_RGB_2,     // RGB 灯 2 -> 逻辑像素 1
    LED_SEG_RGB_3,     // RGB 灯 3 -> 逻辑像素 2
    LED_SEG_RGB_4,     // RGB 灯 4 -> 逻辑像素 3
    LED_SEG_METEOR,    // 流星灯   -> 逻辑像素 4 ~ 15
    LED_SEG_NUM
};

/* "控制所有灯"用的灯索引（app 下发） */
#define LED_LIGHT_ALL 0xFF
/* RGB 灯的编号范围 */
#define LED_LIGHT_NUM RGB_LIGHT_NUM

/* app 协议里"自定义静态色"的模式号；内部映射成 LED_MODE_STATIC + LED_COLOR_CUSTOM */
#define LED_APP_MODE_CUSTOM_STATIC 0xFE

/* 动画按满亮度运算，亮度分级统一在输出层做 */
#define LED_FULL_BRIGHTNESS 255
/* RGB 灯段速度映射范围（数值越小越快） */
#define LED_SPEED_SLOW 5000
#define LED_SPEED_FAST 200
/* 流星灯段速度映射范围 */
#define LED_METEOR_SPEED_SLOW 330
#define LED_METEOR_SPEED_FAST 30

/****************************************************************** 颜色 */
/* 应用层命名色：0 ~ 6 的顺序与 app 的静态模式 0 ~ 6 一一对应。
   具体 RGBW 数值由内部色表转换，应用层不直接操作输出通道。
   LED_COLOR_CUSTOM / LED_COLOR_MUSIC 的具体值也放在内部色表里。 */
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
/* 单颗 RGB 灯的模式：静态色 + app 下发的动态模式。
   动态模式的值就是 app 协议里的模式号 0x07 ~ 0x20；
   静态色统一为 LED_MODE_STATIC，具体颜色由 rgb_light_cfg_t.color 决定。 */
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

/* 流星灯模式：值就是 app 协议里的流星灯模式号 1 ~ 16 */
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

typedef enum
{
    PHONE_MIC = 0, // 手机麦克风
    EXTERIOR_MIC,  // 外部麦克风
} mic_type_t;

/****************************************************************** 运行参数 */
/* 整组工作模式 */
typedef enum
{
    LED_WORK_MODE_RGB = 0,   // 每颗 RGB 灯各跑各的模式
    LED_WORK_MODE_MUSIC,     // 声控模式（手机麦 / 外麦）
    LED_WORK_MODE_PHONE_MIC, // 手机麦克风律动
} led_work_mode_t;

/* 单颗 RGB 灯的运行参数 */
typedef struct
{
    led_mode_t mode;   // 模式（见 led_mode_t）
    u8 brightness;     // 亮度 0 ~ 100
    u8 speed;          // 速度 0 ~ 100（100 最快）
    led_color_t color; // 静态色 ID（mode == LED_MODE_STATIC 时有效）
} rgb_light_cfg_t;

typedef struct
{
    u8 mode;        // 音乐效果 0 ~ 3
    u8 sensitivity; // 声控灵敏度 0 ~ 100
    u8 mic_type;    // mic_type_t
} led_music_cfg_t;

typedef struct
{
    u8 on_off;              // 流星灯开关
    led_meteor_mode_t mode; // 流星灯模式（见 led_meteor_mode_t）
    u8 speed;               // 速度 0 ~ 100（100 最快）
    u8 period;              // 播放周期，单位秒（2 ~ 20）
    u8 sensitivity;         // 声控灵敏度 0 ~ 100

    /* 下面两个是动画库内部用的运行量，app 不直接设置 */
    u8 mode_cycle;  // 1: 动画跑完一轮；0: 正在跑
    u16 period_cnt; // 周期计数值，单位 ms（2s ~ 20s）
} led_meteor_cfg_t;

/* 全部灯效状态（整块存入 flash） */
typedef struct
{
    u8 on_off;       // 总开关
    u8 work_mode;    // led_work_mode_t
    u8 active_light; // app 当前控制的灯：0 ~ 3，LED_LIGHT_ALL 表示全部
    u8 light_num;    // app 下发的总灯数（仅用于上报）
    rgb_light_cfg_t rgb[LED_LIGHT_NUM];
    led_music_cfg_t music;
    led_meteor_cfg_t meteor;
    u8 meteor_brightness; // 流星灯亮度 0 ~ 100
} led_state_t;

extern led_state_t led_state;

/****************************************************************** 消息 */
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
void led_state_set_default(void); // 恢复默认参数（不碰硬件）
void led_strip_init(void);        // 初始化灯带 + 应用默认效果

/****************************************************************** 输出层 */
/* 按亮度缩放一个颜色分量：value、brightness 都是 0 ~ 255 */
u8 led_dim_byte(u8 value, u8 brightness);
/* 某颗 RGB 灯 / 流星灯当前的亮度缩放系数（0 ~ 255） */
u8 led_rgb_brightness_scale(u8 light);
u8 led_meteor_brightness_scale(void);

/****************************************************************** 效果调度 */
/* 重配请求位：标记哪一颗灯需要重新配置（WS2812FX 只在灯效线程里操作） */
#define LED_APPLY_RGB(i) (1 << (i))
#define LED_APPLY_METEOR (1 << LED_LIGHT_NUM)
#define LED_APPLY_ALL    0xFF

/* 请求重新配置（任意线程都可以调用，只置标志） */
void led_request_apply(u8 mask);
/* 处理挂起的重配请求（只在灯效线程里调用） */
void led_apply_now(void);

void led_effect_apply(void);        // 重新应用整组效果
void led_rgb_light_apply(u8 light); // 重新应用单颗 RGB 灯
void led_meteor_apply(void);        // 重新应用流星灯

/****************************************************************** 总开关 */
void led_power_on(void);
void led_power_off(void);
void led_power_switch(u8 on);
u8 led_get_on_off(void);

/****************************************************************** RGB 灯参数设置 */
/* light: 0 ~ 3，或 LED_LIGHT_ALL */
/* mode 用 app 协议的 u8 模式号：0 ~ 6 静态色，0x07 ~ 0x20 动态，0xFE 自定义静态色 */
void led_set_mode(u8 light, u8 mode);
void led_set_brightness(u8 light, u8 brightness);
void led_set_speed(u8 light, u8 speed);
/* 选命名静态色（红/绿/蓝/青/黄/紫/白） */
void led_set_static_color(u8 light, led_color_t color);
/* 自定义静态色（任意 RGBW，app / 遥控器下发） */
void led_set_static_raw(u8 light, u8 r, u8 g, u8 b, u8 w);
void led_set_white(u8 light, u8 percent);
void led_set_light_target(u8 light,
                          u8 total); // 新的 app 协议：01 02 索引 总灯数

/* 供协议层上报：转回 app 协议的模式号 / 当前静态色的 RGB（或 RGBW） */
u8 led_get_app_mode(u8 light);
void led_get_static_rgb(u8 light, u8 *r, u8 *g, u8 *b);
void led_get_static_rgbw(u8 light, u8 *r, u8 *g, u8 *b, u8 *w);

/****************************************************************** 流星灯 */
void led_meteor_switch(u8 on);
void led_meteor_set_mode(u8 mode); // app 协议模式号 1 ~ 16
void led_meteor_set_speed(u8 speed);
void led_meteor_set_period(u8 period);
void led_meteor_set_brightness(u8 brightness);

/****************************************************************** 音乐/声控 */
void led_music_set_mode(u8 mode);
void led_music_set_mic_type(u8 type);
void led_music_set_sensitivity(u8 sensitivity);
void led_music_set_phone_color(u8 r, u8 g, u8 b);

/****************************************************************** 电机 */
void led_motor_on(void);
void led_motor_off(void);

#endif
