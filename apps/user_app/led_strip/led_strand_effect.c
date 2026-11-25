#include "system/includes.h"
#include "led_strand_effect.h"
#include "led_strip_drive.h"
#include "led_strip_sys.h"
#include "ws2812fx_effect.h"

/* 每个"效果类型"对应的动画函数和段选项。
   亮度分级不在这里做（在输出层统一做），所以动画都按满亮度运算 */
static const led_effect_desc_t led_effect_desc_tbl[LED_EFFECT_NUM] = {
    [LED_EFFECT_STATIC] = {colorful_lights_static, NO_OPTIONS},
    [LED_EFFECT_FLASH] = {colorful_lights_flash, NO_OPTIONS},
    [LED_EFFECT_JUMP] = {colorful_lights_jump, NO_OPTIONS},
    [LED_EFFECT_GRADUAL] = {colorful_lights_gradual, NO_OPTIONS},
    [LED_EFFECT_BREATH] = {colorful_lights_breathing, NO_OPTIONS},
    [LED_EFFECT_AUTO] = {colorful_lights_auto, NO_OPTIONS},
    [LED_EFFECT_MUSIC_GRADUAL] = {colorful_lights_sound_gradual_max_brightness,
                                  SIZE_MEDIUM | FADE_XSLOW},
    [LED_EFFECT_MUSIC_BREATH] = {colorful_lights_sound_breath_max_brightness,
                                 SIZE_MEDIUM | FADE_XSLOW},
    [LED_EFFECT_MUSIC_STATIC] = {colorful_lights_sound_static_max_brightness,
                                 SIZE_MEDIUM | FADE_XSLOW},
    [LED_EFFECT_MUSIC_TWINKLE] = {colorful_lights_sound_twinkle_max_brightness,
                                  SIZE_MEDIUM | FADE_XSLOW},
    [LED_EFFECT_OFF] = {colorful_lights_effect_close, NO_OPTIONS},
    [LED_EFFECT_STATIC_MAX] = {colorful_lights_static_max_brightness,
                               NO_OPTIONS},
};

/* app 的动态模式表：模式编号 0x07 ~ 0x20
   颜色池里的颜色按 RGBW 32bit 存放（w<<24 | r<<16 | g<<8 | b） */
static const led_mode_desc_t led_mode_desc_tbl[] = {
    {LED_MODE_JUMP_RGB, LED_EFFECT_JUMP, 3, {BLUE, GREEN, RED}},
    {LED_MODE_JUMP_RAINBOW,
     LED_EFFECT_JUMP,
     7,
     {BLUE, GREEN, RED, WHITE, YELLOW, CYAN, PURPLE}},
    {LED_MODE_GRADUAL_RGB, LED_EFFECT_GRADUAL, 3, {BLUE, GREEN, RED}},
    {LED_MODE_GRADUAL_RAINBOW,
     LED_EFFECT_GRADUAL,
     7,
     {BLUE, GREEN, RED, WHITE, YELLOW, CYAN, PURPLE}},
    {LED_MODE_BREATH_RED, LED_EFFECT_BREATH, 1, {RED}},
    {LED_MODE_BREATH_GREEN, LED_EFFECT_BREATH, 1, {GREEN}},
    {LED_MODE_BREATH_BLUE, LED_EFFECT_BREATH, 1, {BLUE}},
    {LED_MODE_BREATH_CYAN, LED_EFFECT_BREATH, 1, {CYAN}},
    {LED_MODE_BREATH_YELLOW, LED_EFFECT_BREATH, 1, {YELLOW}},
    {LED_MODE_BREATH_PURPLE, LED_EFFECT_BREATH, 1, {PURPLE}},
    {LED_MODE_BREATH_WHITE, LED_EFFECT_BREATH, 1, {PURE_WHITE}},
    {LED_MODE_GRADUAL_RED_GREEN, LED_EFFECT_GRADUAL, 2, {RED, GREEN}},
    {LED_MODE_GRADUAL_BLUE_RED, LED_EFFECT_GRADUAL, 2, {BLUE, RED}},
    {LED_MODE_GRADUAL_GREEN_BLUE, LED_EFFECT_GRADUAL, 2, {GREEN, BLUE}},
    {LED_MODE_FLASH_RAINBOW,
     LED_EFFECT_FLASH,
     7,
     {BLUE, GREEN, RED, WHITE, YELLOW, CYAN, PURPLE}},
    {LED_MODE_FLASH_RED, LED_EFFECT_FLASH, 1, {RED}},
    {LED_MODE_FLASH_GREEN, LED_EFFECT_FLASH, 1, {GREEN}},
    {LED_MODE_FLASH_BLUE, LED_EFFECT_FLASH, 1, {BLUE}},
    {LED_MODE_FLASH_CYAN, LED_EFFECT_FLASH, 1, {CYAN}},
    {LED_MODE_FLASH_YELLOW, LED_EFFECT_FLASH, 1, {YELLOW}},
    {LED_MODE_FLASH_PURPLE, LED_EFFECT_FLASH, 1, {PURPLE}},
    {LED_MODE_FLASH_WHITE, LED_EFFECT_FLASH, 1, {PURE_WHITE}},
    {LED_MODE_BREATH_RAINBOW,
     LED_EFFECT_BREATH,
     7,
     {BLUE, GREEN, RED, WHITE, YELLOW, CYAN, PURPLE}},
    {LED_MODE_BREATH_BLUE_WHITE, LED_EFFECT_BREATH, 1, {BLUE | PURE_WHITE}},
    {LED_MODE_GRADUAL_BLUE_WHITE,
     LED_EFFECT_GRADUAL,
     2,
     {BLUE, PURE_WHITE}},
    {LED_MODE_BREATH_BLUE_WHITE_MIX,
     LED_EFFECT_BREATH,
     3,
     {BLUE, PURE_WHITE, BLUE | PURE_WHITE}},
};

/* 流星灯模式表：模式编号 1 ~ 16 */
static const led_meteor_mode_desc_t led_meteor_mode_desc_tbl[] = {
    {LED_METEOR_COMET, WS2812FX_mode_comet_1_with_max_brightness,
     FADE_FAST}, // 单流星
    {LED_METEOR_COMET_LONG, WS2812FX_mode_comet_1_with_max_brightness,
     FADE_SLOW}, // 单流星（长尾）
    {LED_METEOR_COMET_REVERSE, WS2812FX_mode_comet_1_with_max_brightness,
     FADE_FAST | REVERSE}, // 单流星（反向）
    {LED_METEOR_COMET_LONG_REVERSE, WS2812FX_mode_comet_1_with_max_brightness,
     FADE_SLOW | REVERSE}, // 单流星（反向，长尾）
    {LED_METEOR_COMET_4, WS2812FX_mode_comet_4_with_max_brightness,
     NO_OPTIONS}, // 堆积流水
    {LED_METEOR_CHASE, meteor_lights_chase_with_max_brightness,
     NO_OPTIONS}, // 两段追逐
    {LED_METEOR_CHASE_REVERSE, meteor_lights_chase_with_max_brightness,
     REVERSE}, // 两段追逐（反向）
    {LED_METEOR_HALF_FLOW, meteor_lights_half_flow_with_max_brightness,
     FADE_MEDIUM}, // 上下半轮流
    {LED_METEOR_HALF_FLOW_REVERSE, meteor_lights_half_flow_with_max_brightness,
     REVERSE | FADE_MEDIUM}, // 上下半轮流（反向）
    {LED_METEOR_SINGLE_FLOW_STACK,
     meteor_lights_single_flow_and_stack_with_max_brightness,
     NO_OPTIONS}, // 单点流水 + 堆积
    {LED_METEOR_SINGLE_FLOW_STACK_REVERSE,
     meteor_lights_single_flow_and_stack_with_max_brightness,
     REVERSE}, // 单点流水 + 堆积（反向）
    {LED_METEOR_STACK_FLOW, meteor_lights_stack_flow_with_max_brightness,
     NO_OPTIONS}, // 堆积流水
    {LED_METEOR_STACK_FLOW_REVERSE, meteor_lights_stack_flow_with_max_brightness,
     REVERSE}, // 堆积流水（反向）
    {LED_METEOR_STACK_FLOW_BOTH,
     meteor_lights_stack_flow_plus_reverse_with_max_brightness,
     NO_OPTIONS}, // 正向 + 反向堆积流水
    {LED_METEOR_SOUND_COMET, meteor_with_max_brightness,
     NO_OPTIONS}, // 声控：单发流星
    {LED_METEOR_SOUND_BURST, music_meteor3_with_max_brightness,
     NO_OPTIONS}, // 声控：连发流星
};

const led_effect_desc_t *led_effect_desc_get(led_effect_type_t effect)
{
    if (effect >= LED_EFFECT_NUM) {
        return NULL;
    }
    return &led_effect_desc_tbl[effect];
}

const led_mode_desc_t *led_mode_desc_get(led_mode_t mode)
{
    u8 i;
    for (i = 0; i < ARRAY_SIZE(led_mode_desc_tbl); i++) {
        if (led_mode_desc_tbl[i].mode == mode) {
            return &led_mode_desc_tbl[i];
        }
    }
    return NULL;
}

const led_meteor_mode_desc_t *led_meteor_mode_desc_get(led_meteor_mode_t mode)
{
    u8 i;
    for (i = 0; i < ARRAY_SIZE(led_meteor_mode_desc_tbl); i++) {
        if (led_meteor_mode_desc_tbl[i].mode == mode) {
            return &led_meteor_mode_desc_tbl[i];
        }
    }
    return NULL;
}

color_t led_color_make(u8 r, u8 g, u8 b)
{
    color_t color;
    color.r = r;
    color.g = g;
    color.b = b;
    color.w = 0;
    return color;
}

u32 led_color_to_u32(color_t color)
{
    return ((u32)color.w << 24) | ((u32)color.r << 16) | ((u32)color.g << 8) |
           (u32)color.b;
}

color_t led_color_from_u32(u32 value)
{
    color_t color;
    color.w = (value >> 24) & 0xFF;
    color.r = (value >> 16) & 0xFF;
    color.g = (value >> 8) & 0xFF;
    color.b = value & 0xFF;
    return color;
}

/**
 * @brief 设置某一段的颜色池
 *
 * @param seg    段号
 * @param colors 颜色
 * @param num    颜色数量（0 ~ MAX_NUM_COLORS）
 */
void led_segment_set_colors(u8 seg, const color_t *colors, u8 num)
{
    u32 color_buf[MAX_NUM_COLORS];
    u8 i;

    if (num > MAX_NUM_COLORS) {
        num = MAX_NUM_COLORS;
    }

    /* WS2812FX_setColors() 固定读 MAX_NUM_COLORS 个，这里必须补齐 */
    for (i = 0; i < MAX_NUM_COLORS; i++) {
        color_buf[i] = (i < num) ? led_color_to_u32(colors[i]) : 0;
    }

    WS2812FX_set_coloQty(seg, num);
    WS2812FX_setColors(seg, color_buf);
}

/**
 * @brief 给某一段配置效果，动画从头开始跑
 *
 * @param seg       段号
 * @param start     起始像素
 * @param stop      结束像素
 * @param desc      效果（动画函数 + 段选项）
 * @param speed     段速度值
 * @param colors    颜色池
 * @param color_num 颜色数量
 */
void led_segment_apply(u8 seg, u16 start, u16 stop,
                       const led_effect_desc_t *desc, u16 speed,
                       const color_t *colors, u8 color_num)
{
    if (!desc || !desc->effect) {
        return;
    }

    WS2812FX_setSegment_colorOptions(seg, start, stop, desc->effect,
                                     /*color=*/0, speed, desc->options);
    led_segment_set_colors(seg, colors, color_num);
    WS2812FX_resetSegmentRuntime(seg);
    WS2812FX_running_flag_set();
}
