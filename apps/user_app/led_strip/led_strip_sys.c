/*****************************************************************************
 * led_strip_sys.c -- 灯效应用层总调度：维护 led_state，把 app / 遥控器参数翻成段配置，
 * 并联动总开关 / 流星灯 / 声控 / 电机。分层：协议层 -> led_set_xxx -> led_apply_now
 * （灯效线程）-> 效果表 -> ws2812fx -> NeoPixel -> led_strip_drive。
 * 线程：setter 与 power 类可在 msg_task 或 led_task 调；带 apply 的只能在 "led_task" 调；不写 flash。
 *****************************************************************************/

#include "system/includes.h"
#include "led_strip_sys.h"
#include "led_strip_drive.h"
#include "led_strand_effect.h"
#include "led_color_store.h"
#include "one_wire.h"
#include "WS2812FX.H"
#include "Adafruit_NeoPixel.H"
#include "ws2812fx_effect.h"

/* 灯珠线序：led_state.pixel_order 是 0~3 的排列就用它，否则按 LED_PIXEL_SEQUENCE 推导；
   宏必须是 4 字节 RGBW 类型（NEO_RGBW/NEO_GRBW…），否则编译报错。 */
#if (((LED_PIXEL_SEQUENCE >> 6) & 0x03) == ((LED_PIXEL_SEQUENCE >> 4) & 0x03))
#error "LED_PIXEL_SEQUENCE 必须是 4 字节的 RGBW 类型（如 NEO_RGBW / NEO_GRBW），不能是 NEO_RGB/NEO_GRB"
#endif
/* 当前生效的线序：输出第 i 个字节取逻辑像素的 led_pixel_order[i] 通道；仅灯效线程读 */
u8 led_pixel_order[RGB_BYTES_PER_LED] = {0, 1, 2, 3};

/* 全部灯效状态（整块存 flash；改字段顺序需在升级时擦 flash）。msg_task / led_task 都写，
   灯效线程只读来配段。 */
led_state_t led_state; // 全部灯效状态

/* 4 颗 RGB 灯出厂参数：开 / 静态色 / 亮度 50 / 速度 100 / 自定义色（混白） */
static const rgb_light_cfg_t led_rgb_default[LED_LIGHT_NUM] = {
    {DEVICE_ON, LED_MODE_STATIC, 50, 100, LED_COLOR_CUSTOM},
    {DEVICE_ON, LED_MODE_STATIC, 50, 100, LED_COLOR_CUSTOM},
    {DEVICE_ON, LED_MODE_STATIC, 50, 100, LED_COLOR_CUSTOM},
    {DEVICE_ON, LED_MODE_STATIC, 50, 100, LED_COLOR_CUSTOM},
};

/* 命名色 -> RGBW：青 / 黄 / 紫 W = 0，纯白只点 W 通道（避免混白偏色） */
static const color_t led_named_color_tbl[LED_COLOR_CUSTOM] = {
    [LED_COLOR_RED] = {255, 0, 0, 0},
    [LED_COLOR_GREEN] = {0, 255, 0, 0},
    [LED_COLOR_BLUE] = {0, 0, 255, 0},
    [LED_COLOR_CYAN] = {0, 255, 255, 0},
    [LED_COLOR_YELLOW] = {255, 255, 0, 0},
    [LED_COLOR_PURPLE] = {255, 0, 255, 0},
    [LED_COLOR_WHITE] = {0, 0, 0, 255}, // 纯白只点 W 通道
};

/* 自定义色缓冲区：4 颗灯的静态色槽 + 手机麦律动色槽（slot[LED_COLOR_MUSIC_SLOT]） */
led_color_store_t led_color_store;

/* @brief 颜色 ID -> 输出层 RGBW；非法 id 或 light_idx 越界返回全黑
   @param light_idx 只有 LED_COLOR_CUSTOM 用（0~3，不接受 LED_LIGHT_ALL）；纯查表，任意线程 */
color_t led_color_value_get(led_color_t id, u8 light_idx)
{
    color_t color = {0, 0, 0, 0};

    if (id <= LED_COLOR_WHITE) {
        return led_named_color_tbl[id];
    }
    if (id == LED_COLOR_CUSTOM) {
        if (light_idx < LED_LIGHT_NUM) {
            color = led_color_store.slot[light_idx];
        }
        return color;
    }
    if (id == LED_COLOR_MUSIC) {
        return led_color_store.slot[LED_COLOR_MUSIC_SLOT];
    }
    return color;
}

/* @brief 自定义色槽恢复出厂：4 颗灯混白(255,255,255,0)、音乐槽白色
   只写 led_color_store；初始化阶段（建线程前）调用 */
static void led_color_store_set_default(void)
{
    u8 i;

    memset(&led_color_store, 0, sizeof(led_color_store));

    for (i = 0; i < LED_LIGHT_NUM; i++) {
        led_color_store.slot[i].r = 255;
        led_color_store.slot[i].g = 255;
        led_color_store.slot[i].b = 255;
        led_color_store.slot[i].w = 0;
    }

    led_color_store.slot[LED_COLOR_MUSIC_SLOT].r = 255;
    led_color_store.slot[LED_COLOR_MUSIC_SLOT].g = 255;
    led_color_store.slot[LED_COLOR_MUSIC_SLOT].b = 255;
    led_color_store.slot[LED_COLOR_MUSIC_SLOT].w = 0;
}

/****************************************************************** 初始化 */
/* @brief 恢复全部灯效参数的出厂默认值（只改内存，不碰硬件、不写 flash）
   整块改写 led_state / led_color_store，并调 motor_state_set_default()；建线程前或 msg_task 调 */
void led_state_set_default(void)
{
    u8 i;

    memset(&led_state, 0, sizeof(led_state));
    led_color_store_set_default();

    /* 默认开灯、七彩独立模式、app 控制全部灯 */
    led_state.on_off = DEVICE_ON;
    led_state.work_mode = LED_WORK_MODE_RGB;
    led_state.active_light_idx = LED_LIGHT_ALL;
    led_state.light_num = LED_LIGHT_NUM;

    /* pixel_order 保持 memset 后的全 0 = 未设置，上电由 led_pixel_order_load() 用默认宏 */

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

    /* 流星灯亮度与七彩灯共用（同面板），默认跟随第 1 颗灯 */
    led_state.meteor_brightness = led_state.rgb[0].brightness;

    motor_state_set_default();
}

/****************************************************************** 输出层 */
/* @brief 按亮度系数缩放单个通道：value * brightness / 255（四舍五入）
   @param brightness 0~255；255 直通，0 输出全黑；纯计算，灯效线程每帧调 */
u8 led_dim_byte(u8 value, u8 brightness)
{
    if (brightness >= LED_FULL_BRIGHTNESS) {
        return value;
    }
    return (u8)(((u16)value * brightness + 127) / 255);
}

/* @brief 亮度百分比 0~100 -> 输出系数 25~255（0% 也给 25，不灭灯）
   @param percent 大于 100 按 100；纯计算，灯效线程与 msg_task（白光）都会调 */
static u8 led_brightness_percent_to_scale(u8 percent)
{
    if (percent == 0) {
        return LED_BRIGHTNESS_MIN;
    }
    if (percent > LED_BRIGHTNESS_PERCENT_MAX) {
        percent = LED_BRIGHTNESS_PERCENT_MAX;
    }
    return (u8)((LED_BRIGHTNESS_MIN + 1) +
                (u16)(percent - 1) *
                    (LED_FULL_BRIGHTNESS - LED_BRIGHTNESS_MIN - 1) /
                    (LED_BRIGHTNESS_PERCENT_MAX - 1));
}

/* @brief 某颗 RGB 灯的亮度系数 25~255（灯关或 light_idx 越界返回 0 = 全黑）
   只读 led_state；灯效线程 ws281x_show() */
u8 led_rgb_brightness_scale(u8 light_idx)
{
    if (light_idx >= LED_LIGHT_NUM) {
        return 0;
    }
    if (led_state.rgb[light_idx].on_off == DEVICE_OFF) {
        return 0;
    }
    return led_brightness_percent_to_scale(led_state.rgb[light_idx].brightness);
}

/* @brief 流星灯亮度系数 25~255（与七彩灯同一曲线，最低档不灭灯）
   只读 led_state.meteor_brightness；灯效线程 */
u8 led_meteor_brightness_scale(void)
{
    return led_brightness_percent_to_scale(led_state.meteor_brightness);
}

/* @brief 算出生效的灯珠线序写进 led_pixel_order[]
   优先用 led_state.pixel_order（须是 0~3 的排列），否则按 LED_PIXEL_SEQUENCE 推导；
   只写 led_pixel_order，上电 / 改完线序时调（最坏错位一帧） */
void led_pixel_order_load(void)
{
    const u8 *src = led_state.pixel_order;
    /* off[通道] = 该通道在缓冲里的字节偏移；0=R 1=G 2=B 3=W */
    u8 off[RGB_BYTES_PER_LED];
    u8 seen = 0;
    u8 ch, v;

    /* 1) 覆盖值须构成 0~3 的排列，否则按未设置处理 */
    for (ch = 0; ch < RGB_BYTES_PER_LED; ch++) {
        v = src[ch];
        if (v >= RGB_BYTES_PER_LED || (seen & (1u << v))) {
            seen = 0;
            break;
        }
        seen |= (1u << v);
    }
    if (seen == ((1u << RGB_BYTES_PER_LED) - 1u)) {
        for (ch = 0; ch < RGB_BYTES_PER_LED; ch++) {
            led_pixel_order[ch] = src[ch];
        }
        return;
    }

    /* 2) 没有覆盖值：按 LED_PIXEL_SEQUENCE 解码默认线序 */
    off[0] = (u8)((LED_PIXEL_SEQUENCE >> 4) & 0x03); /* R 的字节偏移 */
    off[1] = (u8)((LED_PIXEL_SEQUENCE >> 2) & 0x03); /* G */
    off[2] = (u8)(LED_PIXEL_SEQUENCE & 0x03);        /* B */
    off[3] = (u8)((LED_PIXEL_SEQUENCE >> 6) & 0x03); /* W */
    for (ch = 0; ch < RGB_BYTES_PER_LED; ch++) {
        led_pixel_order[ch] = ch; /* 兜底：恒等（正常不会走到） */
        for (v = 0; v < RGB_BYTES_PER_LED; v++) {
            if (off[v] == ch) {
                led_pixel_order[ch] = v;
                break;
            }
        }
    }
}

/****************************************************************** 速度映射 */
/* 速度映射：app 用 0~100（100 最快），WS2812FX 段速度数值越小越快，线性插值：
   RGB 段 5000~200，流星灯段 330~30 */
/* @brief RGB 灯：百分比速度 -> 段速度值（200~5000，越小越快）
   @param percent 大于 100 按 100；纯计算，灯效线程 */
static u16 led_rgb_speed_value(u8 percent)
{
    if (percent > 100) {
        percent = 100;
    }
    return (u16)(LED_SPEED_SLOW -
                 ((u32)percent * (LED_SPEED_SLOW - LED_SPEED_FAST)) / 100);
}

/* @brief 流星灯：百分比速度 -> 段速度值（30~330，越小越快）
   @param percent 大于 100 按 100；纯计算，灯效线程 */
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
/* @brief 按 led_state.rgb[light_idx] 配置该灯段（静态色查色表 / 动态模式查模式表）
   @param light_idx 只接受单颗 0~3；越界或模式查不到则不改段
   写 WS2812FX 段并重置动画；只能在灯效线程调 */
void led_rgb_light_apply(u8 light_idx)
{
    const led_effect_cfg_t *effect_cfg;
    const led_mode_cfg_t *mode_cfg;
    const rgb_light_cfg_t *cfg;
    color_t colors[MAX_NUM_COLORS];
    u8 color_num = 1;
    u8 i;

    if (light_idx >= LED_LIGHT_NUM) {
        return;
    }

    cfg = &led_state.rgb[light_idx];

    /* 单灯关：直接配黑段，动画停住 */
    if (cfg->on_off == DEVICE_OFF) {
        colors[0] = led_color_make(0, 0, 0);
        led_segment_apply(LED_SEG_RGB_1 + light_idx, light_idx, light_idx,
                          led_effect_cfg_get(LED_EFFECT_OFF),
                          led_rgb_speed_value(cfg->speed), colors, 1);
        return;
    }

    if (cfg->mode == LED_MODE_STATIC) {
        // 静态模式
        effect_cfg = led_effect_cfg_get(LED_EFFECT_STATIC);
        colors[0] = led_color_value_get(cfg->color_id, light_idx);
    } else {
        mode_cfg = led_mode_cfg_get(cfg->mode);
        if (!mode_cfg) {
            return;
        }
        effect_cfg = led_effect_cfg_get(mode_cfg->effect);
        color_num = mode_cfg->color_num;
        for (i = 0; i < color_num; i++) {
            colors[i] = led_color_from_u32(mode_cfg->colors[i]);
        }
    }

    led_segment_apply(LED_SEG_RGB_1 + light_idx, light_idx, light_idx, effect_cfg,
                      led_rgb_speed_value(cfg->speed), colors, color_num);
}

/* @brief 声控模式：music.mode 0~3 -> 4 种声控效果，配该灯段
   @param light_idx 只接受单颗 0~3；mode 非法则不改段；只能在灯效线程调 */
static void led_music_apply(u8 light_idx)
{
    const led_effect_cfg_t *effect_cfg;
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

    effect_cfg = led_effect_cfg_get(effect);
    led_segment_apply(LED_SEG_RGB_1 + light_idx, light_idx, light_idx, effect_cfg, 100, &color,
                      1);
}

/* @brief 手机麦：该灯段用 STATIC_MAX 效果显示 music 色槽的颜色
   @param light_idx 只接受单颗 0~3；只能在灯效线程调 */
static void led_phone_mic_apply(u8 light_idx)
{
    const led_effect_cfg_t *effect_cfg = led_effect_cfg_get(LED_EFFECT_STATIC_MAX);
    color_t color = led_color_value_get(LED_COLOR_MUSIC, light_idx);

    led_segment_apply(LED_SEG_RGB_1 + light_idx, light_idx, light_idx, effect_cfg,
                      led_rgb_speed_value(led_state.rgb[light_idx].speed), &color,
                      1);
}

/* @brief 配置流星灯段（逻辑像素 4~15，白色，速度取 meteor.speed）
   关灯时挂 close_metemor；模式查表失败则不改段；只能在灯效线程调 */
void led_meteor_apply(void)
{
    led_effect_cfg_t effect_cfg;
    color_t color = led_color_make(255, 255, 255);
    const led_meteor_mode_cfg_t *mode_cfg;
    u16 speed = led_meteor_speed_value(led_state.meteor.speed);

    if (led_state.meteor.on_off == DEVICE_OFF) {
        effect_cfg.effect = close_metemor;
        effect_cfg.options = NO_OPTIONS;
    } else {
        mode_cfg = led_meteor_mode_cfg_get(led_state.meteor.mode);
        if (!mode_cfg) {
            return;
        }
        effect_cfg.effect = mode_cfg->effect;
        effect_cfg.options = mode_cfg->options;
    }

    led_segment_apply(LED_SEG_METEOR, METEOR_PIXEL_FIRST, LED_PIXEL_NUM - 1,
                      &effect_cfg, speed, &color, 1);
}

/* @brief 按 work_mode 重配 4 颗 RGB 灯（不含流星灯）；总开关为关时直接返回
   只能在灯效线程调 */
void led_effect_apply(void)
{
    u8 i;

    if (led_state.on_off == DEVICE_OFF) {
        return;
    }

    for (i = 0; i < LED_LIGHT_NUM; i++) {
        /* 自己关着的灯一律黑段 */
        if (led_state.rgb[i].on_off == DEVICE_OFF) {
            led_rgb_light_apply(i);
            continue;
        }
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
/* 重配请求位：bit0~3 = 4 颗 RGB 灯，bit4 = 流星灯，0xFF = 全部。
   任意线程只置位，只有灯效线程消费（|= 非原子，但重配幂等） */
static volatile u8 led_apply_mask = 0;

/* @brief 置重配请求位（任意线程可调）
   @param mask LED_APPLY_RGB(i) / LED_APPLY_METEOR / LED_APPLY_ALL；只写 led_apply_mask */
void led_request_apply(u8 mask)
{
    led_apply_mask |= mask;
}

/* @brief 消费重配请求，真正改 WS2812FX；总开关关时停动画 + 输出一帧全黑
   无挂起请求立即返回；只能在灯效线程调（led_strip_init() 建线程前也调过一次） */
void led_apply_now(void)
{
    u8 mask = led_apply_mask;
    u8 i;

    if (mask == 0) {
        return;
    }
    led_apply_mask = 0;

    if (led_state.on_off == DEVICE_OFF) {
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
/* 电机：本文件只改 motor_state + 向 msg_task 投递单线发送消息（发送可能阻塞）。
   电机 on_off 不受灯总开关影响：关灯只停转并记 last_mode，开灯再恢复 */

/* @brief 只停转，不改电机开关（关灯时用）：记 last_mode 后停转并投递发送
   写 motor_state.mode / last_mode；异步投递 MSG_SEQUENCER_ONE_WIRE_SEND_INFO */
static void led_motor_stop_only(void)
{
    if (motor_state.mode != MOTOR_MODE_STOP) {
        motor_state.last_mode = motor_state.mode;
    }
    motor_state.mode = MOTOR_MODE_STOP;
    motor_package_data(motor_state.mode, motor_state.period);
    os_taskq_post("msg_task", 1, MSG_SEQUENCER_ONE_WIRE_SEND_INFO);
}

/* @brief 开电机：on_off = ON，mode 恢复 last_mode，投递单线发送
   写 motor_state；异步投递 MSG_SEQUENCER_ONE_WIRE_SEND_INFO；msg_task / led_task */
void led_motor_on(void)
{
    motor_state.on_off = DEVICE_ON;
    motor_state.mode = motor_state.last_mode;
    motor_package_data(motor_state.mode, motor_state.period);
    os_taskq_post("msg_task", 1, MSG_SEQUENCER_ONE_WIRE_SEND_INFO);
}

/* @brief 关电机：on_off = OFF 并立即停转（保留 last_mode）
   写 motor_state；异步投递 MSG_SEQUENCER_ONE_WIRE_SEND_INFO；msg_task / led_task */
void led_motor_off(void)
{
    motor_state.on_off = DEVICE_OFF;
    led_motor_stop_only();
}

/* @brief 设置电机转速档位并立即按当前模式下发（app 2F 07 与遥控器调速共用）
    @param speed_index 0 ~ 5（motor_period[] 下标，越小越快），越界按 5（最慢）
    写 speed_index / period；灯关着只记参数；声控模式只记参数、由状态机调速；
    其余模式按当前方向/模式重新组包并投递发送；不写 flash；msg_task / led_task */
void led_motor_set_speed_index(u8 speed_index)
{
    if (speed_index >= ARRAY_SIZE(motor_period)) {
        speed_index = ARRAY_SIZE(motor_period) - 1;
    }
    motor_state.speed_index = speed_index;
    motor_state.period = motor_period[speed_index];

    /* 灯没开：只记参数，不驱动电机 */
    if (led_state.on_off == DEVICE_OFF) {
        return;
    }

    if (motor_state.mode == MOTOR_MODE_MUSIC_RULATION) {
        /* 声控模式：速度由 motor_music_rulation_mode_handle 用 period 决定 */
        return;
    }

    if (motor_state.mode == MOTOR_MODE_FORWARD_REVERSE) {
        /* 正反转模式：保持当前方向，只更新转速 */
        motor_package_data(motor_state.dir ? MOTOR_MODE_REVERSE
                                           : MOTOR_MODE_FORWARD,
                           motor_state.period);
    } else {
        /* 正转 / 反转 / 停止：按模式 + 新转速打包 */
        motor_package_data(motor_state.mode, motor_state.period);
    }
    os_taskq_post("msg_task", 1, MSG_SEQUENCER_ONE_WIRE_SEND_INFO);
}

/****************************************************************** 总开关 */
/* @brief 开灯：on_off = ON，电机原来开着就一并恢复，然后请求整组重配
   只改 led_state + 置位，不写 flash；msg_task / led_task */
void led_power_on(void)
{
    led_state.on_off = DEVICE_ON;

    /* 关机前电机是开着的，开灯时一并恢复 */
    if (motor_state.on_off == DEVICE_ON) {
        led_motor_on();
    }

    led_request_apply(LED_APPLY_ALL);
}

/* @brief 关灯：on_off = OFF，电机停转，请求整组重配（灯效线程出黑帧）
   不动 meteor.on_off，下次开灯原样恢复；不写 flash；msg_task / led_task */
void led_power_off(void)
{
    led_state.on_off = DEVICE_OFF;

    led_motor_stop_only();

    led_request_apply(LED_APPLY_ALL);
}

/* @brief 按参数分派开灯 / 关灯
   @param on DEVICE_ON 开灯，其它值关灯；副作用同 led_power_on() / led_power_off()
   总开关 ON 时把 4 颗灯的单灯开关一并置 ON：总开关是"全部灯"这一层的开关，
   开回来时必须 4 颗全亮，不能只剩之前没被单颗关掉的那几颗（否则看起来像只开关了一颗）。
   总开关 OFF 不清单灯开关（关机前各自的状态留着，但下次 ON 会统一全开）。 */
void led_power_switch(u8 on)
{
    u8 i;

    if (on == DEVICE_ON) {
        for (i = 0; i < LED_LIGHT_NUM; i++) {
            led_state.rgb[i].on_off = DEVICE_ON;
        }
        led_power_on();
    } else {
        led_power_off();
    }
}

/* @brief 读总开关状态（协议层据此忽略调光 / 调色指令）
   @return DEVICE_ON / DEVICE_OFF；只读，任意线程 */
u8 led_get_on_off(void)
{
    return led_state.on_off;
}

/****************************************************************** RGB 灯参数 */
/* @brief 判断某颗灯是否属于本次操作目标（LED_LIGHT_ALL 命中全部）
   @return 1 处理 / 0 跳过；纯计算，任意线程 */
static u8 led_is_target(u8 target, u8 light_idx)
{
    return (target == LED_LIGHT_ALL) || (target == light_idx);
}

/* @brief 目标灯 -> 重配请求位（0xFF -> ALL，0~3 -> LED_APPLY_RGB(i)，越界 -> 0）
   纯计算，任意线程 */
static u8 led_apply_mask_of(u8 light_idx)
{
    if (light_idx == LED_LIGHT_ALL) {
        return LED_APPLY_ALL;
    }
    if (light_idx >= LED_LIGHT_NUM) {
        return 0;
    }
    return LED_APPLY_RGB(light_idx);
}

/* @brief app 模式号 -> 内部模式 + 静态色
   @param app_mode 0~6 命名色 / 0xFE 自定义静态色 / 0x07~0x20 动态
   @return 1 成功；0 非法（不写 *mode / *color_id）；只写输出参数，任意线程 */
static u8 led_app_mode_to_internal(u8 app_mode, led_mode_t *mode,
                                   led_color_t *color_id)
{
    if (app_mode <= (u8)LED_COLOR_WHITE) {
        *mode = LED_MODE_STATIC;
        *color_id = (led_color_t)app_mode;
        return 1;
    }
    if (app_mode == LED_APP_MODE_CUSTOM_STATIC) {
        *mode = LED_MODE_STATIC;
        *color_id = LED_COLOR_CUSTOM;
        return 1;
    }
    if (app_mode >= LED_MODE_JUMP_RGB && app_mode <= LED_MODE_LAST) {
        *mode = (led_mode_t)app_mode;
        return 1;
    }
    return 0;
}

/* @brief 单颗 RGB 灯的开关（app 01 01 选中单颗灯时走这里）
   @param light_idx 0~3（全部灯用 led_power_switch）；越界静默返回
   改 rgb[].on_off + 置位；整机关着时开单灯：先恢复整机电源，但只点亮这一颗
   （其余灯置 OFF），否则会把关机前开着的灯一起带亮；不写 flash */
void led_set_light_switch(u8 light_idx, u8 on)
{
    u8 i;

    if (light_idx >= LED_LIGHT_NUM) {
        return;
    }

    led_state.rgb[light_idx].on_off =
        (on == DEVICE_ON) ? DEVICE_ON : DEVICE_OFF;

    if (led_state.rgb[light_idx].on_off == DEVICE_ON &&
        led_state.on_off == DEVICE_OFF) {
        /* 整机电源是关的：要亮这一颗，必须先恢复整机电源；
           同时把其余灯置 OFF —— 用户既然是从"关机"里单独开一颗，
           期望的就是只亮这一颗，而不是把关机前开着的灯全带回来 */
        for (i = 0; i < LED_LIGHT_NUM; i++) {
            if (i != light_idx) {
                led_state.rgb[i].on_off = DEVICE_OFF;
            }
        }
        led_power_on(); // 恢复整机电源，内部会请求整组重配
        return;
    }

    led_request_apply(led_apply_mask_of(light_idx));
}

/* @brief 该灯的有效开关 = 总开关 && 该灯开关，供 app 上报
   @return DEVICE_ON / DEVICE_OFF（越界返回 OFF）；只读，任意线程 */
u8 led_get_light_switch(u8 light_idx)
{
    if (light_idx >= LED_LIGHT_NUM) {
        return DEVICE_OFF;
    }
    if (led_state.on_off == DEVICE_OFF ||
        led_state.rgb[light_idx].on_off == DEVICE_OFF) {
        return DEVICE_OFF;
    }
    return DEVICE_ON;
}

/* @brief 设置单颗 / 全部 RGB 灯的模式，并切回七彩独立模式
   @param light_idx 0~3 或 LED_LIGHT_ALL；app_mode 见 led_app_mode_to_internal()
   改 led_state + 置位，不碰 WS2812FX、不写 flash；msg_task / led_task */
void led_set_mode(u8 light_idx, u8 app_mode)
{
    led_mode_t mode;
    led_color_t color_id = LED_COLOR_CUSTOM;
    u8 i;

    if (!led_app_mode_to_internal(app_mode, &mode, &color_id)) {
        return;
    }

    /* 下发具体模式 = 退出声控，回到各灯独立 */
    led_state.work_mode = LED_WORK_MODE_RGB;

    for (i = 0; i < LED_LIGHT_NUM; i++) {
        if (!led_is_target(light_idx, i)) {
            continue;
        }
        led_state.rgb[i].mode = mode;
        if (mode == LED_MODE_STATIC) {
            led_state.rgb[i].color_id = color_id;
        }
    }

    led_request_apply(led_apply_mask_of(light_idx));
}

/* @brief 设置单颗 / 全部灯亮度（百分比 0~100），并同步流星灯亮度
   @param brightness 大于 100 按 100
   亮度只在输出层缩放：改 led_state + 开灯时 WS2812FX_trigger()，不重配动画、不写 flash */
void led_set_brightness(u8 light_idx, u8 brightness)
{
    u8 i;

    if (brightness > 100) {
        brightness = 100;
    }

    for (i = 0; i < LED_LIGHT_NUM; i++) {
        if (!led_is_target(light_idx, i)) {
            continue;
        }
        led_state.rgb[i].brightness = brightness;
    }

    /* 流星灯与七彩灯共用亮度（同面板）：单颗 / 全部都跟随本次下发值 */
    led_state.meteor_brightness = brightness;

    /* 立即重画一帧，不等动画下一个周期 */
    if (led_state.on_off == DEVICE_ON) {
        WS2812FX_trigger();
    }
}

/* @brief 设置单颗 / 全部灯速度
   @param speed 0~100（100 最快），大于 100 按 100
   改 rgb[].speed；仅七彩独立模式下置位重配（声控 / 手机麦节奏由声音驱动） */
void led_set_speed(u8 light_idx, u8 speed)
{
    u8 i;

    if (speed > 100) {
        speed = 100;
    }

    for (i = 0; i < LED_LIGHT_NUM; i++) {
        if (!led_is_target(light_idx, i)) {
            continue;
        }
        led_state.rgb[i].speed = speed;
    }

    if (led_state.work_mode == LED_WORK_MODE_RGB) {
        led_request_apply(led_apply_mask_of(light_idx));
    }
}

/* @brief 选命名静态色（0~6），切回七彩独立模式并重配
   @param color_id 只接受 0~6；自定义色走 led_set_static_raw()
   改 led_state + 置位，不写 flash；msg_task / led_task */
void led_set_static_color(u8 light_idx, led_color_t color_id)
{
    u8 i;

    if (color_id > LED_COLOR_WHITE) {
        return; // 只接受命名色；自定义色走 led_set_static_raw()
    }

    led_state.work_mode = LED_WORK_MODE_RGB;

    for (i = 0; i < LED_LIGHT_NUM; i++) {
        if (!led_is_target(light_idx, i)) {
            continue;
        }
        led_state.rgb[i].mode = LED_MODE_STATIC;
        led_state.rgb[i].color_id = color_id;
    }

    led_request_apply(led_apply_mask_of(light_idx));
}

/* @brief 写自定义静态色 r/g/b/w 到该灯色槽，并切成静态自定义色
   @param light_idx 0~3 或 LED_LIGHT_ALL；r/g/b/w 各 0~255
   改 led_color_store + led_state + 置位，不写 flash；msg_task / led_task */
void led_set_static_raw(u8 light_idx, u8 r, u8 g, u8 b, u8 w)
{
    u8 i;

    led_state.work_mode = LED_WORK_MODE_RGB;

    for (i = 0; i < LED_LIGHT_NUM; i++) {
        if (!led_is_target(light_idx, i)) {
            continue;
        }
        led_color_store.slot[i].r = r;
        led_color_store.slot[i].g = g;
        led_color_store.slot[i].b = b;
        led_color_store.slot[i].w = w;

        led_state.rgb[i].mode = LED_MODE_STATIC;
        led_state.rgb[i].color_id = LED_COLOR_CUSTOM;
    }

    led_request_apply(led_apply_mask_of(light_idx));
}

/* @brief 白光：只点 W 通道，percent 按亮度曲线换算（0% -> 25，不灭灯）
   @param percent 大于 100 按 100；内部走 led_set_static_raw()，副作用同它 */
void led_set_white(u8 light_idx, u8 percent)
{
    if (percent > LED_BRIGHTNESS_PERCENT_MAX) {
        percent = LED_BRIGHTNESS_PERCENT_MAX;
    }
    led_set_static_raw(light_idx, 0, 0, 0,
                       led_brightness_percent_to_scale(percent));
}

/* @brief 内部模式 -> app 协议模式号（自定义色返回 0xFE，命名色返回 0~6）
   @param light_idx 只接受 0~3，越界返回 0；只读，msg_task */
u8 led_get_app_mode(u8 light_idx)
{
    const rgb_light_cfg_t *cfg;

    if (light_idx >= LED_LIGHT_NUM) {
        return 0;
    }

    cfg = &led_state.rgb[light_idx];
    if (cfg->mode == LED_MODE_STATIC) {
        return (cfg->color_id == LED_COLOR_CUSTOM) ? LED_APP_MODE_CUSTOM_STATIC
                                                : (u8)cfg->color_id;
    }
    return (u8)cfg->mode;
}

/* @brief 读静态色 RGB（丢 W），兼容只认 RGB 的 app 上报
   内部转调 led_get_static_rgbw()，只写输出指针 */
void led_get_static_rgb(u8 light_idx, u8 *r, u8 *g, u8 *b)
{
    u8 w;

    led_get_static_rgbw(light_idx, r, g, b, &w);
}

/* @brief 读静态色 RGBW；非静态模式四个通道都返回 0
   @param light_idx 只接受 0~3，越界全写 0；只写输出指针，msg_task */
void led_get_static_rgbw(u8 light_idx, u8 *r, u8 *g, u8 *b, u8 *w)
{
    const rgb_light_cfg_t *cfg;
    color_t color = {0, 0, 0, 0};

    if (light_idx >= LED_LIGHT_NUM) {
        *r = *g = *b = *w = 0;
        return;
    }

    cfg = &led_state.rgb[light_idx];
    if (cfg->mode == LED_MODE_STATIC) {
        color = led_color_value_get(cfg->color_id, light_idx);
    }

    *r = color.r;
    *g = color.g;
    *b = color.b;
    *w = color.w;
}

/* @brief app 协议 01 02 灯索引 总灯数：只记录目标灯和上报灯数
   @param light_idx 0~3 或 0xFF（全部）；light_total 1~4，越界忽略
   只写 active_light_idx / light_num，不发重配、不写 flash；msg_task */
void led_set_light_target(u8 light_idx, u8 light_total)
{
    if (light_total > 0 && light_total <= LED_LIGHT_NUM) {
        led_state.light_num = light_total;
    }

    if (light_idx == LED_LIGHT_ALL || light_idx < LED_LIGHT_NUM) {
        led_state.active_light_idx = light_idx;
    }
}

/****************************************************************** 流星灯 */
/* @brief 流星灯开关：置 on_off 并请求重配流星灯段
   @param on DEVICE_ON 开，其它值关
   与灯总开关互相独立（总开关关灯只是黑帧盖住，不改这里的值）；不写 flash */
void led_meteor_switch(u8 on)
{
    led_state.meteor.on_off = (on == DEVICE_ON) ? DEVICE_ON : DEVICE_OFF;
    led_request_apply(LED_APPLY_METEOR);
}

/* @brief 设置流星灯模式
   @param mode 1~16（见 led_meteor_mode_t），越界忽略
   改 meteor.mode；灯开着才请求重配；msg_task / led_task */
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

/* @brief 设置流星灯速度
   @param speed 0~100（100 最快），大于 100 按 100
   改 meteor.speed；灯开着才请求重配（速度是段参数）；msg_task / led_task */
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

/* @brief 设置流星灯动画周期
   @param period 秒，2~20，越界忽略
   写 period / period_cnt(毫秒 = 秒 * 1000) / mode_cycle = 0；不重配，下一轮生效 */
void led_meteor_set_period(u8 period)
{
    if (period < 2 || period > 20) {
        return;
    }
    led_state.meteor.period = period;
    led_state.meteor.period_cnt = (u16)period * 1000;
    led_state.meteor.mode_cycle = 0;
}

/* @brief 单独设置流星灯亮度（当前无调用者，产品上跟随 led_set_brightness）
   @param brightness 大于 100 按 100
   改 meteor_brightness；开灯时 WS2812FX_trigger()，不重配段、不写 flash */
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
/* @brief 设声控动画 0~3 并切到声控工作模式（整组重配）
   @param mode 0 渐变 / 1 呼吸 / 2 静态 / 3 跳变；> 3 按 0
   改 music.mode / work_mode + 置位；msg_task / led_task */
void led_music_set_mode(u8 mode)
{
    if (mode > 3) {
        mode = 0;
    }
    led_state.music.mode = mode;
    led_state.work_mode = LED_WORK_MODE_MUSIC;
    led_request_apply(LED_APPLY_ALL);
}

/* @brief 选麦克风来源并切到声控工作模式（整组重配）
   @param type PHONE_MIC(0) / EXTERIOR_MIC(1)，其它值按手机麦
   改 music.mic_type / work_mode + 置位；msg_task / led_task */
void led_music_set_mic_type(u8 type)
{
    led_state.music.mic_type =
        (type == EXTERIOR_MIC) ? EXTERIOR_MIC : PHONE_MIC;
    led_state.work_mode = LED_WORK_MODE_MUSIC;
    led_request_apply(LED_APPLY_ALL);
}

/* @brief 设声控灵敏度，RGB / 流星灯 / 电机共用一份
   @param sensitivity 0~100，大于 100 按 100
   写 music / meteor / motor_state 三处 sensitivity；不重配、不写 flash */
void led_music_set_sensitivity(u8 sensitivity)
{
    if (sensitivity > 100) {
        sensitivity = 100;
    }
    led_state.music.sensitivity = sensitivity;
    led_state.meteor.sensitivity = sensitivity;
    motor_state.sensitivity = sensitivity;
}

/* @brief 记录手机下发的颜色并切到手机麦模式（整组重配）
   @param r/g/b 各 0~255，W 固定 0
   写 music 色槽 + work_mode + 置位，不写 flash；msg_task */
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
/* @brief 灯带初始化：线序、LEDC 驱动、WS2812FX(16 像素, 满亮度)，并应用一次效果
   初始化硬件 + 写段参数 + 输出第一帧，不写 flash
   只能在 user_main() 里、创建线程之前调一次 */
void led_strip_init(void)
{
    /* 先定线序，必须在 WS2812FX_init / 首帧之前 */
    led_pixel_order_load();

    /* 两条灯带各一个 LEDC：RGB 灯走 PB7，流星灯走 PA7 */
    led_strip_driver_init(); // 两条灯带的 ledc 控制器

    /* 16 个逻辑像素；通道布局由 LED_PIXEL_SEQUENCE 定，输出时按 led_pixel_order 重排 */
    WS2812FX_init(LED_PIXEL_NUM, LED_PIXEL_SEQUENCE);
    WS2812FX_setBrightness(LED_FULL_BRIGHTNESS); // 亮度分级改到输出层做

    led_request_apply(LED_APPLY_ALL);
    led_apply_now();
}
