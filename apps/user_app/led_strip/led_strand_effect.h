#ifndef __LED_STRAND_EFFECT_H__
#define __LED_STRAND_EFFECT_H__

#include "cpu.h"
#include "led_strip_sys.h"
#include "led_strip_drive.h"
#include "WS2812FX.H"

#define MAX_SOUND 10 // 声音ADC采集个数

/****************************************************************** 输出层颜色 */
/* 效果/输出层使用的 RGBW 颜色值。应用层只使用 led_color_t 颜色 ID，
   到这里才转成带 W 通道的输出颜色。 */
typedef struct
{
    u8 r;
    u8 g;
    u8 b;
    u8 w; // RGBW 灯珠的白色通道，直通输出（"纯白"只给 w）
} color_t;

/* 效果类型：把"某颗灯要跑哪种动画"抽象成一个编号，
   每颗 RGB 灯的模式编号和流星灯的模式编号最终都映射到这里 */
typedef enum
{
    LED_EFFECT_STATIC = 0, // 静态色
    LED_EFFECT_FLASH,      // 频闪
    LED_EFFECT_JUMP,       // 跳变
    LED_EFFECT_GRADUAL,    // 渐变
    LED_EFFECT_BREATH,     // 呼吸
    LED_EFFECT_AUTO,       // 自动

    LED_EFFECT_MUSIC_GRADUAL, // 声控渐变
    LED_EFFECT_MUSIC_BREATH,  // 声控呼吸
    LED_EFFECT_MUSIC_STATIC,  // 声控静态
    LED_EFFECT_MUSIC_TWINKLE, // 声控跳变

    LED_EFFECT_OFF,        // 熄灭
    LED_EFFECT_STATIC_MAX, // 静态色（手机麦律动用）

    LED_EFFECT_NUM
} led_effect_type_t;

/* 一个效果 = 动画函数 + 段选项 */
typedef struct
{
    mode_ptr effect;
    u8 options;
} led_effect_desc_t;

/* app 的动态模式表：模式编号 0x07 ~ 0x20 */
typedef struct
{
    led_mode_t mode;             // 模式（见 led_strip_sys.h）
    led_effect_type_t effect;    // 动画类型
    u8 color_num;                // 颜色数量
    u32 colors[MAX_NUM_COLORS];  // 颜色池（RGBW 32bit，w<<24|r<<16|g<<8|b）
} led_mode_desc_t;

/* 流星灯模式表：模式编号 1 ~ 16 */
typedef struct
{
    led_meteor_mode_t mode; // 模式（见 led_strip_sys.h）
    mode_ptr effect;        // 动画函数
    u8 options;             // 段选项
} led_meteor_mode_desc_t;

/* 取某个效果对应的动画函数和段选项，找不到返回 NULL */
const led_effect_desc_t *led_effect_desc_get(led_effect_type_t effect);
/* 取某个 app 动态模式对应的描述，找不到返回 NULL */
const led_mode_desc_t *led_mode_desc_get(led_mode_t mode);
/* 取某个流星灯模式对应的描述，找不到返回 NULL */
const led_meteor_mode_desc_t *led_meteor_mode_desc_get(led_meteor_mode_t mode);

/* 颜色工具 */
color_t led_color_make(u8 r, u8 g, u8 b);
u32 led_color_to_u32(color_t color);
color_t led_color_from_u32(u32 value);

/* 把 colors 设置到指定段（内部按 WS2812FX 要求补齐到 MAX_NUM_COLORS 个） */
void led_segment_set_colors(u8 seg, const color_t *colors, u8 num);

/* 给某一段配置效果（会清掉该段的运行数据，动画从头开始） */
void led_segment_apply(u8 seg, u16 start, u16 stop,
                       const led_effect_desc_t *desc, u16 speed,
                       const color_t *colors, u8 color_num);

#endif
