/*****************************************************************************
 * led_strip_sys.h -- 灯效应用层的对外接口与状态定义
 *
 * 一句话：本文件定义"app 和遥控器能看到、能设置的东西"，具体怎么驱动灯珠
 * 由 led_strip_drive.c / WS2812FX / NeoPixel 负责，应用层不接触输出时序。
 *
 * 参数口径（改协议前先看这里）：
 *   - light   ：灯索引，0 ~ 3 是单颗灯，LED_LIGHT_ALL(0xFF) 表示全部 4 颗。
 *               查询类接口（led_get_xxx / led_color_value_get）不接受 0xFF。
 *   - 模式    ：app 模式号 0 ~ 6 = 命名静态色，0x07 ~ 0x20 = 动态效果，
 *               0xFE = 自定义静态色（颜色随后由 rgb 指令单独下发）。
 *   - 亮度/速度/灵敏度：统一 0 ~ 100 百分比（100 最亮 / 最快 / 最灵敏）。
 *   - 周期    ：流星灯动画周期，单位秒，2 ~ 20。
 *   - 颜色    ：应用层只传 led_color_t 颜色 ID，RGBW 数值在内部色表里。
 *
 * 线程约定：
 *   - led_set_xxx / led_power_xxx / led_meteor_xxx / led_music_xxx 可以在
 *     msg_task（app 指令）或 led_effect_task（遥控器按键）里调用：它们只改
 *     led_state 并置"重配请求位"，不直接操作 WS2812FX。
 *   - 名字里带 apply 的函数（led_effect_apply / led_rgb_light_apply /
 *     led_meteor_apply / led_apply_now）只能在灯效线程里调用。
 *   - 以上接口都不写 flash：存盘由协议层统一投递 MSG_USER_SAVE_INFO，
 *     在 msg_task 里合并后整块写入 led_state / led_color_store / motor_state。
 *****************************************************************************/

#ifndef __LED_STRIP_SYS_H__
#define __LED_STRIP_SYS_H__

#include "cpu.h"
#include "led_strip_drive.h"

/****************************************************************** 灯具配置 */
/* 逻辑段：每颗 RGB 灯一段，流星灯一段。段是 WS2812FX 的配置单位，
   每段独立设置效果 / 速度 / 颜色，段号与逻辑像素的对应关系见 led_strip_drive.h：
     段 LED_SEG_RGB_1 ~ 4 -> 逻辑像素 0 ~ 3（4 颗 SM16704PB RGBW 灯）
     段 LED_SEG_METEOR    -> 逻辑像素 4 ~ 15（12 颗单色流星灯，取 W 通道）
   LED_SEG_NUM 是段的数量，所有按段号定长的数组都以它为准。 */
enum
{
    LED_SEG_RGB_1 = 0, // RGB 灯 1 -> 逻辑像素 0
    LED_SEG_RGB_2,     // RGB 灯 2 -> 逻辑像素 1
    LED_SEG_RGB_3,     // RGB 灯 3 -> 逻辑像素 2
    LED_SEG_RGB_4,     // RGB 灯 4 -> 逻辑像素 3
    LED_SEG_METEOR,    // 流星灯   -> 逻辑像素 4 ~ 15
    LED_SEG_NUM
};

/* "控制所有灯"用的灯索引（app 下发）：0xFF。
   只有 led_set_xxx 类接口认这个值；查询类接口（led_get_app_mode /
   led_get_static_rgb(w) / led_rgb_brightness_scale / led_color_value_get）
   只接受 0 ~ 3，传 0xFF 会得到 0 或黑色。 */
#define LED_LIGHT_ALL 0xFF
/* RGB 灯的编号范围：0 ~ 3（等于硬件灯珠数 RGB_LIGHT_NUM，流星灯不在其中） */
#define LED_LIGHT_NUM RGB_LIGHT_NUM

/* app 协议里"自定义静态色"的模式号 0xFE：内部映射成
   LED_MODE_STATIC + LED_COLOR_CUSTOM，具体颜色由后面的 rgb 指令单独写入。
   入口：app 调色盘 / 遥控器 RGBW 按键 -> led_set_static_raw()。 */
#define LED_APP_MODE_CUSTOM_STATIC 0xFE

/* 动画按满亮度（255）运算，亮度分级统一在输出层做：
   ws281x_show() 每帧用 led_dim_byte() 把颜色乘上"该灯亮度百分比换算出的
   0 ~ 255 系数"，这样同一套动画函数可以给不同亮度的灯复用，
   也不会影响呼吸 / 渐变等依赖亮度曲线的算法。 */
#define LED_FULL_BRIGHTNESS 255
/* RGB 灯段速度映射范围（WS2812FX 的速度值，数值越小越快）：
   app 的 0 ~ 100 百分比经 led_rgb_speed_value() 线性映射到 5000 ~ 200 */
#define LED_SPEED_SLOW 5000
#define LED_SPEED_FAST 200
/* 流星灯段速度映射范围（数值越小越快）：
   app 的 0 ~ 100 百分比经 led_meteor_speed_value() 映射到 330 ~ 30 */
#define LED_METEOR_SPEED_SLOW 330
#define LED_METEOR_SPEED_FAST 30

/****************************************************************** 颜色 */
/* 应用层命名色：0 ~ 6 的顺序与 app 的静态模式 0 ~ 6 一一对应
   （红 / 绿 / 蓝 / 青 / 黄 / 紫 / 白），具体 RGBW 数值由内部色表转换，
   应用层不直接操作输出通道。
   除命名色外还有两个"动态颜色 ID"：
     LED_COLOR_CUSTOM：每颗灯一个自定义色槽（4 颗可以不同色），
                       由 led_set_static_raw() 写入；
     LED_COLOR_MUSIC ：手机麦律动色，所有灯共用一个槽，
                       由 led_music_set_phone_color() 写入。
   颜色 ID 只在本层使用，进效果层前由 led_color_value_get() 转成 RGBW。 */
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
   取值口径与 app 协议一致：
     0x00        ：静态色（app 的 0 ~ 6 / 0xFE 在接口层都映射到这里，
                   具体颜色由 rgb_light_cfg_t.color 决定）
     0x07 ~ 0x20 ：动态效果，枚举值就是 app 模式号，一一对应
     其它值      ：非法，led_set_mode() 会静默忽略
   每个动态模式的动画类型、颜色池、颜色数量在 led_strand_effect.c 的
   模式表里定义，本枚举只声明"有哪些模式"。 */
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

/* 流星灯模式：值就是 app 协议里的流星灯模式号 1 ~ 16。
   1 ~ 4   ：单流星（普通 / 长尾 / 反向 / 反向长尾）
   5 ~ 14  ：追逐、上下半轮流、单点流水、堆积流水（含反向 / 双向）
   15 ~ 16 ：声控（单发 / 连发），灵敏度取 led_state.meteor.sensitivity
   每个模式的动画函数和段选项在 led_strand_effect.c 的流星灯模式表里。 */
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

/* 通用开关状态：0 关、1 开。app 下发的开关字节 0x01 会被协议层转成
   DEVICE_ON，其它值转成 DEVICE_OFF。 */
typedef enum
{
    DEVICE_OFF = 0,
    DEVICE_ON,
} on_off_state_t;

/* 声控触发源：
     PHONE_MIC    手机麦克风（app 把音量 / 颜色下发给主控）
     EXTERIOR_MIC 板上外置麦克风（mic_gpio_init + mic_sample_get 自己采样）
   led_strip_voice.c 按这个字段决定声控数据从哪里来。 */
typedef enum
{
    PHONE_MIC = 0, // 手机麦克风
    EXTERIOR_MIC,  // 外部麦克风
} mic_type_t;

/****************************************************************** 运行参数 */
/* 整组工作模式：决定 4 颗 RGB 灯"用哪套调度"。
   它和单灯模式（rgb_light_cfg_t.mode）是两层：work_mode 决定走哪套逻辑，
   单灯模式只在 LED_WORK_MODE_RGB 下生效。
   切换来源：
     LED_WORK_MODE_RGB      ：led_set_mode / led_set_static_color /
                              led_set_static_raw（收到具体模式就回到独立模式）
     LED_WORK_MODE_MUSIC    ：led_music_set_mode / led_music_set_mic_type
     LED_WORK_MODE_PHONE_MIC：led_music_set_phone_color
   切模式后统一请求整组重配，由灯效线程重新配置 4 个段。 */
typedef enum
{
    LED_WORK_MODE_RGB = 0,   // 每颗 RGB 灯各跑各的模式
    LED_WORK_MODE_MUSIC,     // 声控模式（手机麦 / 外麦）
    LED_WORK_MODE_PHONE_MIC, // 手机麦克风律动
} led_work_mode_t;

/* 单颗 RGB 灯的运行参数（4 份，下标 0 ~ 3 就是灯号）：
     mode       ：当前模式，只有 LED_MODE_STATIC 时 color 才有效
     brightness ：0 ~ 100 百分比，只在输出层缩放，不影响动画算法
     speed      ：0 ~ 100 百分比（100 最快），只有动态模式有意义
     color      ：静态色 ID（命名色 / 自定义色 / 手机麦色）
   4 颗灯可以各配各的、互不影响；整组随 led_state 存 flash。 */
typedef struct
{
    led_mode_t mode;   // 模式（见 led_mode_t）
    u8 brightness;     // 亮度 0 ~ 100
    u8 speed;          // 速度 0 ~ 100（100 最快）
    led_color_t color; // 静态色 ID（mode == LED_MODE_STATIC 时有效）
} rgb_light_cfg_t;

/* 声控参数：
     mode        ：0 渐变 / 1 呼吸 / 2 静态 / 3 跳变
     sensitivity ：0 ~ 100，越大越容易触发（RGB / 流星灯 / 电机共用一份）
     mic_type    ：mic_type_t，决定声控数据来自手机还是板上麦克风 */
typedef struct
{
    u8 mode;        // 音乐效果 0 ~ 3
    u8 sensitivity; // 声控灵敏度 0 ~ 100
    u8 mic_type;    // mic_type_t
} led_music_cfg_t;

/* 流星灯参数：
     on_off      ：流星灯自己的开关（独立于总开关）
     mode        ：1 ~ 16（见 led_meteor_mode_t）
     speed       ：0 ~ 100（100 最快）
     period      ：动画周期，单位秒（2 ~ 20）
     sensitivity ：0 ~ 100，只对 15 / 16 两个声控模式有效
   mode_cycle / period_cnt 是动画库内部运行量，app 不直接设置。 */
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

/* 全部灯效状态（整块存入 flash）：
   这里是"参数的唯一权威来源"——app 设置、遥控器设置、协议上报都围绕它；
   灯效线程只读它（配合 led_color_store）来配置段。
   改字段顺序或大小必须同步升级 save_flash.c 的 FLASH_LAYOUT_VERSION，
   否则旧设备升级后会读到错位数据（版本号不匹配时会恢复默认）。 */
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
/* 用户消息线程（"msg_task"）的消息号，统一用 os_taskq_post 投递。
   app 指令、电机单线发送、写 flash 都走这个线程，避免在蓝牙线程或
   10ms 定时器里做耗时操作（写 flash、阻塞发送）。 */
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
/* 恢复默认参数：只改内存里的 led_state / led_color_store / motor_state，
   不碰硬件、不写 flash；首次上电或 flash 数据失效时由 save_flash.c 调用。
   初始化灯带：初始化两条灯带的 LEDC + WS2812FX，并应用一次当前参数；
   必须在创建线程之前从 user_main() 调用一次。 */
void led_state_set_default(void); // 恢复默认参数（不碰硬件）
void led_strip_init(void);        // 初始化灯带 + 应用默认效果

/****************************************************************** 输出层 */
/* 按亮度缩放一个颜色分量：value、brightness 都是 0 ~ 255。
   brightness 为 255 时直接返回 value（省一次乘除），为 0 时返回 0。
   只在 ws281x_show() 输出每帧时调用。 */
u8 led_dim_byte(u8 value, u8 brightness);
/* 某颗 RGB 灯 / 流星灯当前的亮度缩放系数（0 ~ 255）：
   RGB 灯取 rgb[light].brightness（0 ~ 100 百分比，light 只接受 0 ~ 3），
   流星灯取 meteor_brightness（0 ~ 100 百分比），由 ws281x_show() 每帧调用。 */
/* light 0 ~ 3；越界返回 0（该灯输出全黑） */
u8 led_rgb_brightness_scale(u8 light);
/* 流星灯亮度系数，0 ~ 255 */
u8 led_meteor_brightness_scale(void);

/****************************************************************** 效果调度 */
/* 重配请求位（位图，u8）：标记哪一段需要重新配置。
   bit0 ~ bit3：4 颗 RGB 灯（LED_APPLY_RGB(i)，i = 0 ~ 3）
   bit4      ：流星灯（LED_APPLY_METEOR）
   LED_APPLY_ALL = 0xFF：全部段（led_apply_now 对它是"整体重配"的特判）
   任意线程都可以置位，只有灯效线程能消费，这样 WS2812FX 的段参数
   永远由单线程修改。 */
#define LED_APPLY_RGB(i) (1 << (i))
#define LED_APPLY_METEOR (1 << LED_LIGHT_NUM)
#define LED_APPLY_ALL    0xFF

/* 请求重新配置（任意线程都可以调用，只置标志，不碰 WS2812FX）：
   mask 取 LED_APPLY_RGB(i) / LED_APPLY_METEOR / LED_APPLY_ALL 的组合，
   灯效线程下一拍（10ms 内）统一处理。 */
void led_request_apply(u8 mask);
/* 处理挂起的重配请求（只在灯效线程里调用）：
   关灯时停动画 + 输出一帧全黑，否则按位重配对应段。 */
void led_apply_now(void);

/* 下面三个是"真正配置段"的函数，会重置对应段的动画进度，只能在灯效线程调用：
     led_effect_apply    ：按 work_mode 重配 4 颗 RGB 灯（不含流星灯）
     led_rgb_light_apply ：重配单颗 RGB 灯（light 0 ~ 3）
     led_meteor_apply    ：重配流星灯段 */
void led_effect_apply(void);        // 重新应用整组效果
void led_rgb_light_apply(u8 light); // 重新应用单颗 RGB 灯
void led_meteor_apply(void);        // 重新应用流星灯

/****************************************************************** 总开关 */
/* 总开关：开灯 / 关灯 / 按状态分派 / 读状态。
   开灯会顺带恢复电机（电机自己的 on_off 为开时），关灯会顺带停电机；
   两者都只改状态 + 请求整组重配，不写 flash（存盘由调用方统一投递）。 */
void led_power_on(void);
/* 关灯：停电机 + 请求整组重配，灯效线程会输出一帧全黑 */
void led_power_off(void);
/* on: DEVICE_ON / DEVICE_OFF，分派到上面两个函数 */
void led_power_switch(u8 on);
/* 返回 DEVICE_ON(1) / DEVICE_OFF(0) */
u8 led_get_on_off(void);

/****************************************************************** RGB 灯参数设置 */
/* light: 0 ~ 3 单颗灯，或 LED_LIGHT_ALL(0xFF) 全部灯。
   下面的 setter 都只改 led_state 并置重配请求位，不直接操作 WS2812FX、
   不写 flash；真正的段配置在灯效线程的 led_apply_now() 里完成。 */
/* mode 用 app 协议的 u8 模式号：0 ~ 6 静态色，0x07 ~ 0x20 动态，
   0xFE 自定义静态色；非法值静默忽略。 */
void led_set_mode(u8 light, u8 mode);
/* 亮度 0 ~ 100（百分比，> 100 按 100）：只做输出层缩放，不重跑动画 */
void led_set_brightness(u8 light, u8 brightness);
/* 速度 0 ~ 100（百分比，100 最快）：七彩模式下会请求重配段 */
void led_set_speed(u8 light, u8 speed);
/* 选命名静态色（红/绿/蓝/青/黄/紫/白，0 ~ 6）。
   只接受命名色，自定义色请用 led_set_static_raw()。 */
void led_set_static_color(u8 light, led_color_t color);
/* 自定义静态色（任意 RGBW，app / 遥控器下发）：r/g/b/w 各 0 ~ 255，
   写进该灯的自定义色槽并把灯切成"静态 + 自定义色"。 */
void led_set_static_raw(u8 light, u8 r, u8 g, u8 b, u8 w);
/* 白光：percent 0 ~ 100，只点 W 通道（内部换算 percent*255/100） */
void led_set_white(u8 light, u8 percent);
/* 新的 app 协议：01 02 索引 总灯数。
   只记录 active_light / light_num，不改灯效、不发重配请求。 */
void led_set_light_target(u8 light,
                          u8 total); // 新的 app 协议：01 02 索引 总灯数

/* 供协议层上报：转回 app 协议的模式号 / 当前静态色的 RGB（或 RGBW）。
   light 只接受 0 ~ 3（不接受 LED_LIGHT_ALL），越界时返回 0 / 全黑。 */
u8 led_get_app_mode(u8 light);
/* 输出 r/g/b（各 0 ~ 255）；light 0 ~ 3，越界时全写 0 */
void led_get_static_rgb(u8 light, u8 *r, u8 *g, u8 *b);
/* 输出 r/g/b/w（各 0 ~ 255）；light 0 ~ 3，越界时全写 0 */
void led_get_static_rgbw(u8 light, u8 *r, u8 *g, u8 *b, u8 *w);

/****************************************************************** 流星灯 */
/* 流星灯的 setter：都只改 led_state.meteor（亮度改 meteor_brightness）。
   开关 / 模式 / 速度在流星灯开着时请求重配段；周期和亮度不用重配
   （周期下一轮自然生效，亮度由输出层每帧缩放）。均不写 flash。 */
void led_meteor_switch(u8 on);
void led_meteor_set_mode(u8 mode); // app 协议模式号 1 ~ 16
/* speed 0 ~ 100（100 最快）；流星灯开着时请求重配 */
void led_meteor_set_speed(u8 speed);
/* period 单位秒，2 ~ 20；只记参数，下一轮动画生效 */
void led_meteor_set_period(u8 period);
/* brightness 0 ~ 100（百分比），只在输出层缩放 */
void led_meteor_set_brightness(u8 brightness);

/****************************************************************** 音乐/声控 */
/* 声控 / 手机麦的 setter：都会把 work_mode 切到对应模式并请求整组重配
   （灵敏度除外，它只记参数）。均不写 flash。 */
void led_music_set_mode(u8 mode);
/* type: PHONE_MIC(0) 手机麦 / EXTERIOR_MIC(1) 板上外麦 */
void led_music_set_mic_type(u8 type);
/* sensitivity 0 ~ 100（> 100 按 100），RGB / 流星灯 / 电机共用 */
void led_music_set_sensitivity(u8 sensitivity);
/* r/g/b 各 0 ~ 255，写 music 色槽并切到手机麦模式 */
void led_music_set_phone_color(u8 r, u8 g, u8 b);

/****************************************************************** 电机 */
/* 电机联动：开关灯时由 led_strip_sys.c 自动调用；单独的电机指令走
   app_protocol_handler.c 的 app_cmd_motor_mode()。
   两个函数都只改 motor_state 并向 msg_task 投递单线发送消息（异步），
   不阻塞等待发送完成，也不写 flash。 */
void led_motor_on(void);
/* 置 on_off = DEVICE_OFF 并立即停转 */
void led_motor_off(void);

#endif
