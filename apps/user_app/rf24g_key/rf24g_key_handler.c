#include "rf24g_key_handler.h"
#include "app_protocol.h"
#include "led_strip_sys.h"
#include "led_strand_effect.h"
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
    u8 mode = led_state.rgb[rf24_read_light()].mode;

    return (mode < LED_STATIC_PRESET_NUM) || (mode == LED_MODE_CUSTOM_STATIC);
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

static void rf24_set_static(color_t color)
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
    rf24_set_static(led_color_make(255, 0, 0)); // 红
}

void rf24g_28keys_event_r3c2_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static(led_color_make(0, 255, 0)); // 绿
}

void rf24g_28keys_event_r3c3_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static(led_color_make(0, 0, 255)); // 蓝
}

void rf24g_28keys_event_r3c4_press_handle(void)
{
    color_t color;
    color_t current;

    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    current = led_state.rgb[rf24_read_light()].static_color;

    if (led_state.rgb[rf24_read_light()].mode == LED_MODE_CUSTOM_STATIC &&
        current.r == 0 && current.g == 0 && current.b == 0 &&
        current.w == 0xFF) {
        // 之前是纯白色，换成混白色
        color = led_color_make(0xFF, 0xFF, 0xFF);
    } else {
        // 纯白色
        color.r = 0;
        color.g = 0;
        color.b = 0;
        color.w = 0xFF;
    }

    rf24_set_static(color);
}

void rf24g_28keys_event_r4c1_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static(led_color_make(235, 84, 5));
}

void rf24g_28keys_event_r4c2_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static(led_color_make(60, 176, 53));
}

void rf24g_28keys_event_r4c3_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static(led_color_make(1, 145, 216));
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
    rf24_set_static(led_color_make(238, 131, 3));
}

void rf24g_28keys_event_r5c2_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static(led_color_make(48, 185, 191));
}

void rf24g_28keys_event_r5c3_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static(led_color_make(49, 32, 126));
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
    rf24_set_static(led_color_make(251, 190, 4));
}

void rf24g_28keys_event_r6c2_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static(led_color_make(0, 170, 177));
}

void rf24g_28keys_event_r6c3_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static(led_color_make(104, 58, 146));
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
    rf24_set_static(led_color_make(255, 255, 0));
}

void rf24g_28keys_event_r7c2_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static(led_color_make(2, 130, 143));
}

void rf24g_28keys_event_r7c3_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static(led_color_make(255, 0, 255)); // 粉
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
