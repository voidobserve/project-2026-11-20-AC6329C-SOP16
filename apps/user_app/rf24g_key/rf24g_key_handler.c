#include "rf24g_key_handler.h"
#include "app_protocol.h"
#include "led_strip_sys.h"
#include "led_strip_voice.h"
#include "user_config.h"

#if (RF24GKEY_ENABLE)

// =============================================================================
/* ---------------------------------------------------------------- 工具 */
/*
    遥控器操作的灯跟随 app 当前选中的灯（led_state.active_light）：
      静态模式：+/- 调亮度
      动态模式：+/- 调速度
      声控模式：+/- 调灵敏度
*/
#define RF24_ADJUST_STEP 10

/* 读取参数时用的灯号（LED_LIGHT_ALL 时取第 1 颗） */
static u8 rf24_read_light(void)
{
    return (led_state.active_light == LED_LIGHT_ALL) ? 0
                                                     : led_state.active_light;
}

/* 当前灯是否为静态模式 */
static u8 rf24_is_static(void)
{
    return led_state.rgb[rf24_read_light()].mode == LED_MODE_STATIC;
}

static void rf24_brightness_step(s8 step)
{
    s16 value = (s16)led_state.rgb[rf24_read_light()].brightness + step;

    if (value < 0) {
        value = 0;
    } else if (value > 100) {
        value = 100;
    }

    led_set_brightness(led_state.active_light, (u8)value);
    app_report_brightness(led_state.active_light);
}

static void rf24_speed_step(s8 step)
{
    s16 value = (s16)led_state.rgb[rf24_read_light()].speed + step;

    if (value < 0) {
        value = 0;
    } else if (value > 100) {
        value = 100;
    }

    led_set_speed(led_state.active_light, (u8)value);
    app_report_speed(led_state.active_light);
}

static void rf24_set_static_raw(u8 r, u8 g, u8 b, u8 w)
{
    led_set_static_raw(led_state.active_light, r, g, b, w);
    app_report_rgb_value(led_state.active_light);
}

static void rf24_set_static_named(led_color_t color)
{
    led_set_static_color(led_state.active_light, color);
    app_report_rgb_value(led_state.active_light);
}

static void rf24_set_mode(u8 mode)
{
    led_set_mode(led_state.active_light, mode);
    app_report_mode(led_state.active_light);
}

/* 开关机 + 状态上报 */
static void rf24_power(u8 on)
{
    led_power_switch(on);

    app_report_switch();
    app_report_meteor_switch();
    app_report_motor_mode();
    app_report_motor_speed();

    os_taskq_post("msg_task", 1, MSG_USER_SAVE_INFO);
}

/* 亮度/速度/灵敏度 +10 */
static void rf24_adjust_up(void)
{
    if (led_state.work_mode == LED_WORK_MODE_MUSIC) {
        colorful_lights_sound_sensitivity_add();
        app_report_sensitivity();
    } else if (rf24_is_static()) {
        rf24_brightness_step(RF24_ADJUST_STEP);
    } else {
        rf24_speed_step(RF24_ADJUST_STEP);
    }
}

/* 亮度/速度/灵敏度 -10 */
static void rf24_adjust_down(void)
{
    if (led_state.work_mode == LED_WORK_MODE_MUSIC) {
        colorful_lights_sound_sensitivity_sub();
        app_report_sensitivity();
    } else if (rf24_is_static()) {
        rf24_brightness_step(-RF24_ADJUST_STEP);
    } else {
        rf24_speed_step(-RF24_ADJUST_STEP);
    }
}

// =============================================================================
// 按键处理
// =============================================================================

void rf24g_28keys_event_r1c1_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_adjust_up();
}

void rf24g_28keys_event_r1c2_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_adjust_down();
}

void rf24g_28keys_event_r1c3_press_handle(void)
{
    // 关灯 + 关电机 + 关流星灯
    rf24_power(DEVICE_OFF);
}

void rf24g_28keys_event_r1c4_press_handle(void)
{
    // 开灯 + 开电机 + 开流星灯
    rf24_power(DEVICE_ON);
}

void rf24g_28keys_event_r2c1_press_handle(void)
{
#if USER_DEBUG_ENABLE
    printf("%s %d\n", __FUNCTION__, __LINE__);
#endif
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_adjust_up();
}

void rf24g_28keys_event_r2c2_press_handle(void)
{
#if USER_DEBUG_ENABLE
    printf("%s %d\n", __FUNCTION__, __LINE__);
#endif
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_adjust_down();
}

void rf24g_28keys_event_r2c3_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    // 声控模式
    led_music_set_mode(1);
    app_report_music_mode();
}

void rf24g_28keys_event_r2c4_press_handle(void)
{
    // 总开关：开/关 七彩灯 + 电机 + 流星灯
    rf24_power((led_get_on_off() == DEVICE_ON) ? DEVICE_OFF : DEVICE_ON);
}

void rf24g_28keys_event_r3c1_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_named(LED_COLOR_RED); // 红
}

void rf24g_28keys_event_r3c2_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_named(LED_COLOR_GREEN); // 绿
}

void rf24g_28keys_event_r3c3_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_named(LED_COLOR_BLUE); // 蓝
}

void rf24g_28keys_event_r3c4_press_handle(void)
{
    const rgb_light_cfg_t *cfg;
    u8 r, g, b, w;

    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    cfg = &led_state.rgb[rf24_read_light()];
    led_get_static_rgbw(rf24_read_light(), &r, &g, &b, &w);

    if (cfg->mode == LED_MODE_STATIC && cfg->color == LED_COLOR_CUSTOM &&
        r == 0 && g == 0 && b == 0 && w == 0xFF) {
        // 之前是纯白色，换成混白色
        rf24_set_static_raw(0xFF, 0xFF, 0xFF, 0);
    } else {
        // 纯白色
        rf24_set_static_raw(0, 0, 0, 0xFF);
    }
}

void rf24g_28keys_event_r4c1_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(235, 84, 5, 0);
}

void rf24g_28keys_event_r4c2_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(60, 176, 53, 0);
}

void rf24g_28keys_event_r4c3_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(1, 145, 216, 0);
}

void rf24g_28keys_event_r4c4_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_mode(0x08); // 七色跳变
}

void rf24g_28keys_event_r5c1_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(238, 131, 3, 0);
}

void rf24g_28keys_event_r5c2_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(48, 185, 191, 0);
}

void rf24g_28keys_event_r5c3_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(49, 32, 126, 0);
}

void rf24g_28keys_event_r5c4_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_mode(0x0A); // 七色渐变
}

void rf24g_28keys_event_r6c1_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(251, 190, 4, 0);
}

void rf24g_28keys_event_r6c2_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(0, 170, 177, 0);
}

void rf24g_28keys_event_r6c3_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(104, 58, 146, 0);
}

void rf24g_28keys_event_r6c4_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_mode(0x1D); // 七彩呼吸
}

void rf24g_28keys_event_r7c1_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(255, 255, 0, 0);
}

void rf24g_28keys_event_r7c2_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(2, 130, 143, 0);
}

void rf24g_28keys_event_r7c3_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(255, 0, 255, 0); // 粉
}

void rf24g_28keys_event_r7c4_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_mode(0x15); // 七色频闪
}

const rf24_key_handle_func_t rf24_28keys_handle_func_buff[RF24G_28_KEY_EVENT_MAX] = {
    // [RF24G_28_KEY_EVENT_R1C1_PRESS] = rf24g_28keys_event_r1c1_press_handle,

    // [RF24G_28_KEY_EVENT_R1C2_PRESS] = rf24g_28keys_event_r1c2_press_handle,

    // [RF24G_28_KEY_EVENT_R1C3_PRESS] = rf24g_28keys_event_r1c3_press_handle,

    // [RF24G_28_KEY_EVENT_R1C4_PRESS] = rf24g_28keys_event_r1c4_press_handle,
    // =======================================================================

    [RF24G_28_KEY_EVENT_R2C1_PRESS] = rf24g_28keys_event_r2c1_press_handle,

    [RF24G_28_KEY_EVENT_R2C2_PRESS] = rf24g_28keys_event_r2c2_press_handle,

    [RF24G_28_KEY_EVENT_R2C3_PRESS] = rf24g_28keys_event_r2c3_press_handle,

    [RF24G_28_KEY_EVENT_R2C4_PRESS] = rf24g_28keys_event_r2c4_press_handle,

    // =======================================================================
    [RF24G_28_KEY_EVENT_R3C1_PRESS] = rf24g_28keys_event_r3c1_press_handle,

    [RF24G_28_KEY_EVENT_R3C2_PRESS] = rf24g_28keys_event_r3c2_press_handle,

    [RF24G_28_KEY_EVENT_R3C3_PRESS] = rf24g_28keys_event_r3c3_press_handle,

    [RF24G_28_KEY_EVENT_R3C4_PRESS] = rf24g_28keys_event_r3c4_press_handle,
    // =======================================================================
    [RF24G_28_KEY_EVENT_R4C1_PRESS] = rf24g_28keys_event_r4c1_press_handle,

    [RF24G_28_KEY_EVENT_R4C2_PRESS] = rf24g_28keys_event_r4c2_press_handle,

    [RF24G_28_KEY_EVENT_R4C3_PRESS] = rf24g_28keys_event_r4c3_press_handle,

    [RF24G_28_KEY_EVENT_R4C4_PRESS] = rf24g_28keys_event_r4c4_press_handle,
    // =======================================================================
    [RF24G_28_KEY_EVENT_R5C1_PRESS] = rf24g_28keys_event_r5c1_press_handle,

    [RF24G_28_KEY_EVENT_R5C2_PRESS] = rf24g_28keys_event_r5c2_press_handle,

    [RF24G_28_KEY_EVENT_R5C3_PRESS] = rf24g_28keys_event_r5c3_press_handle,

    [RF24G_28_KEY_EVENT_R5C4_PRESS] = rf24g_28keys_event_r5c4_press_handle,
    // =======================================================================
    [RF24G_28_KEY_EVENT_R6C1_PRESS] = rf24g_28keys_event_r6c1_press_handle,

    [RF24G_28_KEY_EVENT_R6C2_PRESS] = rf24g_28keys_event_r6c2_press_handle,

    [RF24G_28_KEY_EVENT_R6C3_PRESS] = rf24g_28keys_event_r6c3_press_handle,

    [RF24G_28_KEY_EVENT_R6C4_PRESS] = rf24g_28keys_event_r6c4_press_handle,
    // =======================================================================
    [RF24G_28_KEY_EVENT_R7C1_PRESS] = rf24g_28keys_event_r7c1_press_handle,

    [RF24G_28_KEY_EVENT_R7C2_PRESS] = rf24g_28keys_event_r7c2_press_handle,

    [RF24G_28_KEY_EVENT_R7C3_PRESS] = rf24g_28keys_event_r7c3_press_handle,

    [RF24G_28_KEY_EVENT_R7C4_PRESS] = rf24g_28keys_event_r7c4_press_handle,

};

#endif // RF24GKEY_ENABLE
