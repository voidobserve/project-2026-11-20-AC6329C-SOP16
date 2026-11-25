#include "system/includes.h"
#include "led_strip_sys.h"
#include "led_strip_drive.h"
#include "led_strand_effect.h"
#include "led_color_store.h"
#include "one_wire.h"
#include "WS2812FX.H"
#include "Adafruit_NeoPixel.H"
#include "ws2812fx_effect.h"

/* 逻辑像素缓冲的通道排列（内部用，与灯珠实际顺序无关） */
#define LED_PIXEL_SEQUENCE NEO_RBGW

led_state_t led_state; // 全部灯效状态

/* 4 颗 RGB 灯的默认参数：模式、亮度、速度各不相同 */
static const rgb_light_cfg_t led_rgb_default[LED_LIGHT_NUM] = {
    {LED_MODE_STATIC, 100, 100, LED_COLOR_CUSTOM},
    {LED_MODE_GRADUAL_RAINBOW, 75, 80, LED_COLOR_CUSTOM},
    {LED_MODE_JUMP_RAINBOW, 55, 60, LED_COLOR_CUSTOM},
    {LED_MODE_FLASH_RAINBOW, 35, 40, LED_COLOR_CUSTOM},
};

/* 命名色 -> 输出层 RGBW（应用层只认 led_color_t，这里统一转换） */
static const color_t led_named_color_tbl[LED_COLOR_CUSTOM] = {
    [LED_COLOR_RED] = {255, 0, 0, 0},
    [LED_COLOR_GREEN] = {0, 255, 0, 0},
    [LED_COLOR_BLUE] = {0, 0, 255, 0},
    [LED_COLOR_CYAN] = {0, 255, 255, 0},
    [LED_COLOR_YELLOW] = {255, 255, 0, 0},
    [LED_COLOR_PURPLE] = {255, 0, 255, 0},
    [LED_COLOR_WHITE] = {0, 0, 0, 255}, // 纯白只点 W 通道
};

/* 自定义色缓冲区：每颗灯的静态色 + 手机麦律动色，共用这一块 */
led_color_store_t led_color_store;

color_t led_color_value_get(led_color_t id, u8 light)
{
    color_t color = {0, 0, 0, 0};

    if (id <= LED_COLOR_WHITE) {
        return led_named_color_tbl[id];
    }
    if (id == LED_COLOR_CUSTOM) {
        if (light < LED_LIGHT_NUM) {
            color = led_color_store.slot[light];
        }
        return color;
    }
    if (id == LED_COLOR_MUSIC) {
        return led_color_store.slot[LED_COLOR_MUSIC_SLOT];
    }
    return color;
}

static void led_color_store_set_default(void)
{
    memset(&led_color_store, 0, sizeof(led_color_store));
    led_color_store.slot[LED_COLOR_MUSIC_SLOT].r = 255;
    led_color_store.slot[LED_COLOR_MUSIC_SLOT].g = 255;
    led_color_store.slot[LED_COLOR_MUSIC_SLOT].b = 255;
    led_color_store.slot[LED_COLOR_MUSIC_SLOT].w = 0;
}

/****************************************************************** 初始化 */
void led_state_set_default(void)
{
    u8 i;

    memset(&led_state, 0, sizeof(led_state));
    led_color_store_set_default();

    led_state.on_off = DEVICE_ON;
    led_state.work_mode = LED_WORK_MODE_RGB;
    led_state.active_light = LED_LIGHT_ALL;
    led_state.light_num = LED_LIGHT_NUM;

    for (i = 0; i < LED_LIGHT_NUM; i++) {
        led_state.rgb[i] = led_rgb_default[i];
    }

    led_state.music.mode = 0;
    led_state.music.sensitivity = 85;
    led_state.music.mic_type = PHONE_MIC;

    led_state.meteor.on_off = DEVICE_ON;
    led_state.meteor.mode = LED_METEOR_COMET;
    led_state.meteor.speed = 80;
    led_state.meteor.period = 2;
    led_state.meteor.sensitivity = 85;
    led_state.meteor.mode_cycle = 0;
    led_state.meteor.period_cnt = (u16)led_state.meteor.period * 1000;

    led_state.meteor_brightness = 100;

    motor_state_set_default();
}

/****************************************************************** 输出层 */
u8 led_dim_byte(u8 value, u8 brightness)
{
    if (brightness >= LED_FULL_BRIGHTNESS) {
        return value;
    }
    return (u8)(((u16)value * brightness + 127) / 255);
}

u8 led_rgb_brightness_scale(u8 light)
{
    if (light >= LED_LIGHT_NUM) {
        return 0;
    }
    return (u8)((u16)led_state.rgb[light].brightness * LED_FULL_BRIGHTNESS /
                100);
}

u8 led_meteor_brightness_scale(void)
{
    return (u8)((u16)led_state.meteor_brightness * LED_FULL_BRIGHTNESS / 100);
}

/****************************************************************** 速度映射 */
/* 0 ~ 100（100 最快）映射到段速度值（数值越小越快） */
static u16 led_rgb_speed_value(u8 percent)
{
    if (percent > 100) {
        percent = 100;
    }
    return (u16)(LED_SPEED_SLOW -
                 ((u32)percent * (LED_SPEED_SLOW - LED_SPEED_FAST)) / 100);
}

static u16 led_meteor_speed_value(u8 percent)
{
    if (percent > 100) {
        percent = 100;
    }
    return (
        u16)(LED_METEOR_SPEED_SLOW -
             ((u32)percent * (LED_METEOR_SPEED_SLOW - LED_METEOR_SPEED_FAST)) /
                 100);
}

/****************************************************************** 效果应用 */
/* 单颗 RGB 灯：按自己的模式/速度/颜色配置到对应的段 */
void led_rgb_light_apply(u8 light)
{
    const led_effect_desc_t *desc;
    const led_mode_desc_t *mode_desc;
    const rgb_light_cfg_t *cfg;
    color_t colors[MAX_NUM_COLORS];
    u8 color_num = 1;
    u8 i;

    if (light >= LED_LIGHT_NUM) {
        return;
    }

    cfg = &led_state.rgb[light];

    if (cfg->mode == LED_MODE_STATIC) {
        // 静态色：统一从颜色表取（命名色 / 自定义色 / 手机麦色）
        desc = led_effect_desc_get(LED_EFFECT_STATIC);
        colors[0] = led_color_value_get(cfg->color, light);
    } else {
        // 动态模式：模式表里带固定的颜色池
        mode_desc = led_mode_desc_get(cfg->mode);
        if (!mode_desc) {
            return;
        }
        desc = led_effect_desc_get(mode_desc->effect);
        color_num = mode_desc->color_num;
        for (i = 0; i < color_num; i++) {
            colors[i] = led_color_from_u32(mode_desc->colors[i]);
        }
    }

    led_segment_apply(LED_SEG_RGB_1 + light, light, light, desc,
                      led_rgb_speed_value(cfg->speed), colors, color_num);
}

/* 声控模式：4 颗灯跑同一套声控动画，各自的亮度和速度独立 */
static void led_music_apply(u8 light)
{
    const led_effect_desc_t *desc;
    color_t color = led_color_make(255, 255, 255);
    u8 effect;

    switch (led_state.music.mode) {
    case 0:
        effect = LED_EFFECT_MUSIC_GRADUAL;
        break;
    case 1:
        effect = LED_EFFECT_MUSIC_BREATH;
        break;
    case 2:
        effect = LED_EFFECT_MUSIC_STATIC;
        break;
    case 3:
        effect = LED_EFFECT_MUSIC_TWINKLE;
        break;
    default:
        return;
    }

    desc = led_effect_desc_get(effect);
    led_segment_apply(LED_SEG_RGB_1 + light, light, light, desc, 100, &color,
                      1);
}

/* 手机麦克风律动：显示手机下发的颜色 */
static void led_phone_mic_apply(u8 light)
{
    const led_effect_desc_t *desc = led_effect_desc_get(LED_EFFECT_STATIC_MAX);
    color_t color = led_color_value_get(LED_COLOR_MUSIC, light);

    led_segment_apply(LED_SEG_RGB_1 + light, light, light, desc,
                      led_rgb_speed_value(led_state.rgb[light].speed), &color,
                      1);
}

void led_meteor_apply(void)
{
    led_effect_desc_t desc;
    color_t color = led_color_make(255, 255, 255);
    const led_meteor_mode_desc_t *mode_desc;
    u16 speed = led_meteor_speed_value(led_state.meteor.speed);

    if (led_state.meteor.on_off == DEVICE_OFF) {
        // 熄灭流星灯
        desc.effect = close_metemor;
        desc.options = NO_OPTIONS;
    } else {
        mode_desc = led_meteor_mode_desc_get(led_state.meteor.mode);
        if (!mode_desc) {
            return;
        }
        desc.effect = mode_desc->effect;
        desc.options = mode_desc->options;
    }

    led_segment_apply(LED_SEG_METEOR, METEOR_PIXEL_FIRST, LED_PIXEL_NUM - 1,
                      &desc, speed, &color, 1);
}

void led_effect_apply(void)
{
    u8 i;

    if (led_state.on_off == DEVICE_OFF) {
        return;
    }

    for (i = 0; i < LED_LIGHT_NUM; i++) {
        switch (led_state.work_mode) {
        case LED_WORK_MODE_MUSIC:
            led_music_apply(i);
            break;
        case LED_WORK_MODE_PHONE_MIC:
            led_phone_mic_apply(i);
            break;
        case LED_WORK_MODE_RGB:
        default:
            led_rgb_light_apply(i);
            break;
        }
    }
}
/****************************************************************** 重配请求 */
/* 只置标志：真正的 WS2812FX 配置在灯效线程里做，避免多线程同时改段参数 */
static volatile u8 led_apply_mask = 0;

void led_request_apply(u8 mask)
{
    led_apply_mask |= mask;
}

void led_apply_now(void)
{
    u8 mask = led_apply_mask;
    u8 i;

    if (mask == 0) {
        return;
    }
    led_apply_mask = 0;

    if (led_state.on_off == DEVICE_OFF) {
        /* 关灯：停掉动画并输出一帧全黑 */
        WS2812FX_stop();
        WS2812FX_strip_off();
        return;
    }

    WS2812FX_running_flag_set();

    if (mask == LED_APPLY_ALL) {
        led_effect_apply();
        led_meteor_apply();
        return;
    }

    for (i = 0; i < LED_LIGHT_NUM; i++) {
        if (mask & LED_APPLY_RGB(i)) {
            led_rgb_light_apply(i);
        }
    }
    if (mask & LED_APPLY_METEOR) {
        led_meteor_apply();
    }
}

/****************************************************************** 电机 */
/* 只停机，不改变电机开关状态（总开关关灯时用） */
static void led_motor_stop_only(void)
{
    if (motor_state.mode != MOTOR_MODE_STOP) {
        motor_state.last_mode = motor_state.mode;
    }
    motor_state.mode = MOTOR_MODE_STOP;
    motor_package_data(motor_state.mode, motor_state.period);
    os_taskq_post("msg_task", 1, MSG_SEQUENCER_ONE_WIRE_SEND_INFO);
}

void led_motor_on(void)
{
    motor_state.on_off = DEVICE_ON;
    motor_state.mode = motor_state.last_mode;
    motor_package_data(motor_state.mode, motor_state.period);
    os_taskq_post("msg_task", 1, MSG_SEQUENCER_ONE_WIRE_SEND_INFO);
}

void led_motor_off(void)
{
    motor_state.on_off = DEVICE_OFF;
    led_motor_stop_only();
}

/****************************************************************** 总开关 */
void led_power_on(void)
{
    led_state.on_off = DEVICE_ON;

    /* 关机前电机是开着的，开灯时一并恢复 */
    if (motor_state.on_off == DEVICE_ON) {
        led_motor_on();
    }

    led_request_apply(LED_APPLY_ALL);
}

void led_power_off(void)
{
    led_state.on_off = DEVICE_OFF;

    led_motor_stop_only();

    /* 由灯效线程停止动画并输出一帧全黑 */
    led_request_apply(LED_APPLY_ALL);
}

void led_power_switch(u8 on)
{
    if (on == DEVICE_ON) {
        led_power_on();
    } else {
        led_power_off();
    }
}

u8 led_get_on_off(void)
{
    return led_state.on_off;
}

/****************************************************************** RGB 灯参数 */
/* 遍历 app 指定的目标灯：light 为 LED_LIGHT_ALL 时表示全部 */
static u8 led_is_target(u8 target, u8 light)
{
    return (target == LED_LIGHT_ALL) || (target == light);
}

/* 目标灯对应的重配请求位 */
static u8 led_apply_mask_of(u8 light)
{
    if (light == LED_LIGHT_ALL) {
        return LED_APPLY_ALL;
    }
    if (light >= LED_LIGHT_NUM) {
        return 0;
    }
    return LED_APPLY_RGB(light);
}

/* app 模式号 -> 内部模式/颜色；返回 0 表示模式号非法 */
static u8 led_app_mode_to_internal(u8 app_mode, led_mode_t *mode,
                                   led_color_t *color)
{
    if (app_mode <= (u8)LED_COLOR_WHITE) {
        // 0 ~ 6：预设静态色
        *mode = LED_MODE_STATIC;
        *color = (led_color_t)app_mode;
        return 1;
    }
    if (app_mode == LED_APP_MODE_CUSTOM_STATIC) {
        // 0xFE：自定义静态色（颜色值由 rgb 指令单独下发）
        *mode = LED_MODE_STATIC;
        *color = LED_COLOR_CUSTOM;
        return 1;
    }
    if (app_mode >= LED_MODE_JUMP_RGB && app_mode <= LED_MODE_LAST) {
        // 0x07 ~ 0x20：动态模式
        *mode = (led_mode_t)app_mode;
        return 1;
    }
    return 0;
}

void led_set_mode(u8 light, u8 app_mode)
{
    led_mode_t mode;
    led_color_t color = LED_COLOR_CUSTOM;
    u8 i;

    if (!led_app_mode_to_internal(app_mode, &mode, &color)) {
        return;
    }

    /* 下发了具体模式，说明要退出声控模式，回到各灯独立模式 */
    led_state.work_mode = LED_WORK_MODE_RGB;

    for (i = 0; i < LED_LIGHT_NUM; i++) {
        if (!led_is_target(light, i)) {
            continue;
        }
        led_state.rgb[i].mode = mode;
        if (mode == LED_MODE_STATIC) {
            led_state.rgb[i].color = color;
        }
    }

    led_request_apply(led_apply_mask_of(light));
}

void led_set_brightness(u8 light, u8 brightness)
{
    u8 i;

    if (brightness > 100) {
        brightness = 100;
    }

    for (i = 0; i < LED_LIGHT_NUM; i++) {
        if (!led_is_target(light, i)) {
            continue;
        }
        /* 亮度是输出层做缩放，不需要重跑动画 */
        led_state.rgb[i].brightness = brightness;
    }

    /* 让下一帧立刻重画一次，亮度变化不用等动画的下一个周期 */
    if (led_state.on_off == DEVICE_ON) {
        WS2812FX_trigger();
    }
}

void led_set_speed(u8 light, u8 speed)
{
    u8 i;

    if (speed > 100) {
        speed = 100;
    }

    for (i = 0; i < LED_LIGHT_NUM; i++) {
        if (!led_is_target(light, i)) {
            continue;
        }
        led_state.rgb[i].speed = speed;
    }

    if (led_state.work_mode == LED_WORK_MODE_RGB) {
        led_request_apply(led_apply_mask_of(light));
    }
}

void led_set_static_color(u8 light, led_color_t color)
{
    u8 i;

    if (color > LED_COLOR_WHITE) {
        return; // 只接受命名色；自定义色走 led_set_static_raw()
    }

    led_state.work_mode = LED_WORK_MODE_RGB;

    for (i = 0; i < LED_LIGHT_NUM; i++) {
        if (!led_is_target(light, i)) {
            continue;
        }
        led_state.rgb[i].mode = LED_MODE_STATIC;
        led_state.rgb[i].color = color;
    }

    led_request_apply(led_apply_mask_of(light));
}

void led_set_static_raw(u8 light, u8 r, u8 g, u8 b, u8 w)
{
    u8 i;

    led_state.work_mode = LED_WORK_MODE_RGB;

    for (i = 0; i < LED_LIGHT_NUM; i++) {
        if (!led_is_target(light, i)) {
            continue;
        }
        led_color_store.slot[i].r = r;
        led_color_store.slot[i].g = g;
        led_color_store.slot[i].b = b;
        led_color_store.slot[i].w = w;

        led_state.rgb[i].mode = LED_MODE_STATIC;
        led_state.rgb[i].color = LED_COLOR_CUSTOM;
    }

    led_request_apply(led_apply_mask_of(light));
}

void led_set_white(u8 light, u8 percent)
{
    if (percent > 100) {
        percent = 100;
    }
    led_set_static_raw(light, 0, 0, 0, (u8)((u16)percent * 255 / 100));
}

u8 led_get_app_mode(u8 light)
{
    const rgb_light_cfg_t *cfg;

    if (light >= LED_LIGHT_NUM) {
        return 0;
    }

    cfg = &led_state.rgb[light];
    if (cfg->mode == LED_MODE_STATIC) {
        return (cfg->color == LED_COLOR_CUSTOM) ? LED_APP_MODE_CUSTOM_STATIC
                                                : (u8)cfg->color;
    }
    return (u8)cfg->mode;
}

void led_get_static_rgb(u8 light, u8 *r, u8 *g, u8 *b)
{
    u8 w;

    led_get_static_rgbw(light, r, g, b, &w);
}

void led_get_static_rgbw(u8 light, u8 *r, u8 *g, u8 *b, u8 *w)
{
    const rgb_light_cfg_t *cfg;
    color_t color = {0, 0, 0, 0};

    if (light >= LED_LIGHT_NUM) {
        *r = *g = *b = *w = 0;
        return;
    }

    cfg = &led_state.rgb[light];
    if (cfg->mode == LED_MODE_STATIC) {
        color = led_color_value_get(cfg->color, light);
    }

    *r = color.r;
    *g = color.g;
    *b = color.b;
    *w = color.w;
}

/**
 * @brief 新的 app 协议：01 02 灯索引 总灯数
 *
 * @param light 灯索引 0 ~ 3，LED_LIGHT_ALL 表示控制所有灯
 * @param total 总灯数
 */
void led_set_light_target(u8 light, u8 total)
{
    if (total > 0 && total <= LED_LIGHT_NUM) {
        led_state.light_num = total;
    }

    if (light == LED_LIGHT_ALL || light < LED_LIGHT_NUM) {
        led_state.active_light = light;
    }
}

/****************************************************************** 流星灯 */
void led_meteor_switch(u8 on)
{
    led_state.meteor.on_off = (on == DEVICE_ON) ? DEVICE_ON : DEVICE_OFF;
    led_request_apply(LED_APPLY_METEOR);
}

void led_meteor_set_mode(u8 mode)
{
    if (mode < LED_METEOR_COMET || mode > LED_METEOR_SOUND_BURST) {
        return;
    }
    led_state.meteor.mode = (led_meteor_mode_t)mode;
    if (led_state.meteor.on_off == DEVICE_ON) {
        led_request_apply(LED_APPLY_METEOR);
    }
}

void led_meteor_set_speed(u8 speed)
{
    if (speed > 100) {
        speed = 100;
    }
    led_state.meteor.speed = speed;
    if (led_state.meteor.on_off == DEVICE_ON) {
        led_request_apply(LED_APPLY_METEOR);
    }
}

void led_meteor_set_period(u8 period)
{
    if (period < 2 || period > 20) {
        return;
    }
    led_state.meteor.period = period;
    led_state.meteor.period_cnt = (u16)period * 1000;
    led_state.meteor.mode_cycle = 0;
}

void led_meteor_set_brightness(u8 brightness)
{
    if (brightness > 100) {
        brightness = 100;
    }
    led_state.meteor_brightness = brightness;

    if (led_state.on_off == DEVICE_ON) {
        WS2812FX_trigger();
    }
}

/****************************************************************** 音乐/声控 */
void led_music_set_mode(u8 mode)
{
    if (mode > 3) {
        mode = 0;
    }
    led_state.music.mode = mode;
    led_state.work_mode = LED_WORK_MODE_MUSIC;
    led_request_apply(LED_APPLY_ALL);
}

void led_music_set_mic_type(u8 type)
{
    led_state.music.mic_type =
        (type == EXTERIOR_MIC) ? EXTERIOR_MIC : PHONE_MIC;
    led_state.work_mode = LED_WORK_MODE_MUSIC;
    led_request_apply(LED_APPLY_ALL);
}

void led_music_set_sensitivity(u8 sensitivity)
{
    if (sensitivity > 100) {
        sensitivity = 100;
    }
    led_state.music.sensitivity = sensitivity;
    led_state.meteor.sensitivity = sensitivity;
    motor_state.sensitivity = sensitivity;
}

void led_music_set_phone_color(u8 r, u8 g, u8 b)
{
    led_color_store.slot[LED_COLOR_MUSIC_SLOT].r = r;
    led_color_store.slot[LED_COLOR_MUSIC_SLOT].g = g;
    led_color_store.slot[LED_COLOR_MUSIC_SLOT].b = b;
    led_color_store.slot[LED_COLOR_MUSIC_SLOT].w = 0;
    led_state.work_mode = LED_WORK_MODE_PHONE_MIC;
    led_request_apply(LED_APPLY_ALL);
}

/****************************************************************** 初始化 */
void led_strip_init(void)
{
    led_strip_driver_init(); // 两条灯带的 ledc 控制器

    WS2812FX_init(LED_PIXEL_NUM, LED_PIXEL_SEQUENCE);
    WS2812FX_setBrightness(LED_FULL_BRIGHTNESS); // 亮度分级改到输出层做

    /* 此时线程还没启动，直接应用一次 */
    led_request_apply(LED_APPLY_ALL);
    led_apply_now();
}
