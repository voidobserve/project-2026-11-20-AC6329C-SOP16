#ifndef led_strip_sys_h
#define led_strip_sys_h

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

/* 静态色预设数量：模式编号 0 ~ 6 */
#define LED_STATIC_PRESET_NUM 7
/* 自定义静态色（app 直接下发 RGB / 白光） */
#define LED_MODE_CUSTOM_STATIC 0xFE

/* 动画按满亮度运算，亮度分级统一在输出层做 */
#define LED_FULL_BRIGHTNESS 255
/* RGB 灯段速度映射范围（数值越小越快） */
#define LED_SPEED_SLOW 5000
#define LED_SPEED_FAST 200
/* 流星灯段速度映射范围 */
#define LED_METEOR_SPEED_SLOW 330
#define LED_METEOR_SPEED_FAST 30

/****************************************************************** 颜色 */
typedef struct
{
    u8 r;
    u8 g;
    u8 b;
    u8 w; // RGBW 灯珠的白色通道，直通输出（"纯白"只给 w）
} color_t;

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
    u8 mode;              // 模式编号：0 ~ 6 预设静态色，0x07 ~ 0x20 动态模式，
                          // LED_MODE_CUSTOM_STATIC 自定义静态色
    u8 brightness;        // 亮度 0 ~ 100
    u8 speed;             // 速度 0 ~ 100（100 最快）
    color_t static_color; // 自定义静态色（LED_MODE_CUSTOM_STATIC 时有效）
} rgb_light_cfg_t;

typedef struct
{
    u8 mode;        // 音乐效果 0 ~ 3
    u8 sensitivity; // 声控灵敏度 0 ~ 100
    u8 mic_type;    // mic_type_t
    color_t rgb;    // 手机麦律动时显示的颜色
} led_music_cfg_t;

typedef struct
{
    u8 on_off;      // 流星灯开关
    u8 mode;        // 流星灯模式 0 ~ 16
    u8 speed;       // 速度 0 ~ 100（100 最快）
    u8 period;      // 播放周期，单位秒（2 ~ 20）
    u8 sensitivity; // 声控灵敏度 0 ~ 100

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
void led_set_mode(u8 light, u8 mode);
void led_set_brightness(u8 light, u8 brightness);
void led_set_speed(u8 light, u8 speed);
void led_set_static_color(u8 light, color_t color);
void led_set_white(u8 light, u8 percent);
void led_set_light_target(u8 light,
                          u8 total); // 新的 app 协议：01 02 索引 总灯数

/****************************************************************** 流星灯 */
void led_meteor_switch(u8 on);
void led_meteor_set_mode(u8 mode);
void led_meteor_set_speed(u8 speed);
void led_meteor_set_period(u8 period);
void led_meteor_set_brightness(u8 brightness);

/****************************************************************** 音乐/声控 */
void led_music_set_mode(u8 mode);
void led_music_set_mic_type(u8 type);
void led_music_set_sensitivity(u8 sensitivity);
void led_music_set_phone_color(color_t color);

/****************************************************************** 电机 */
void led_motor_on(void);
void led_motor_off(void);

/****************************************************************** 段设置工具 */
void led_segment_set_colors(u8 seg, const color_t *colors, u8 num);

#endif
