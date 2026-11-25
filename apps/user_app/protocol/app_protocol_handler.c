#include "system/includes.h"
#include "app_protocol.h"
#include "app_protocol_handler.h"
#include "led_strip_sys.h"
#include "led_strand_effect.h"
#include "one_wire.h"

/****************************************************************** 指令处理 */
/* 一次下发指令作用的灯：app 通过 01 02 指令指定 */
static u8 app_cmd_light(void)
{
    return led_state.active_light;
}

void app_cmd_light_target(const u8 *frame, u16 len)
{
    if (len < (APP_FRAME_PREFIX_LEN + 4)) {
        return;
    }
    led_set_light_target(frame[5], frame[6]);
}

void app_cmd_sync_all(const u8 *frame, u16 len)
{
    app_report_all();
}

void app_cmd_switch(const u8 *frame, u16 len)
{
    led_power_switch((frame[5] == 0x01) ? DEVICE_ON : DEVICE_OFF);

    app_report_switch();
    app_report_meteor_switch();
    app_report_motor_mode();
    app_report_motor_speed();
}

void app_cmd_static_rgb(const u8 *frame, u16 len)
{
    if (len < (APP_FRAME_PREFIX_LEN + 6)) {
        return;
    }
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    led_set_static_color(app_cmd_light(),
                         led_color_make(frame[6], frame[7], frame[8]));
    app_report_rgb_value(app_cmd_light());
}

void app_cmd_mode(const u8 *frame, u16 len)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    led_set_mode(app_cmd_light(), frame[5]);
    app_report_mode(app_cmd_light());
}

void app_cmd_brightness(const u8 *frame, u16 len)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    led_set_brightness(app_cmd_light(), frame[5]);
    app_report_brightness(app_cmd_light());
}

void app_cmd_speed(const u8 *frame, u16 len)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    led_set_speed(app_cmd_light(), frame[5]);
    app_report_speed(app_cmd_light());
}

void app_cmd_white(const u8 *frame, u16 len)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    led_set_white(app_cmd_light(), frame[5]);
    app_report_rgb_value(app_cmd_light());
}

void app_cmd_phone_mic_color(const u8 *frame, u16 len)
{
    if (len < (APP_FRAME_PREFIX_LEN + 5)) {
        return;
    }
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    if (led_state.music.mic_type != PHONE_MIC) {
        return;
    }

    led_music_set_phone_color(led_color_make(frame[5], frame[6], frame[7]));
}

void app_cmd_music_mode(const u8 *frame, u16 len)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    /* 收到该指令说明 app 已经切到外麦声控界面 */
    led_state.music.mic_type = EXTERIOR_MIC;
    led_music_set_mode(frame[5]);
    app_report_music_mode();
}

void app_cmd_mic_type(const u8 *frame, u16 len)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    led_music_set_mic_type(frame[5]);
    app_report_mic_type();
}

void app_cmd_meteor_mode(const u8 *frame, u16 len)
{
    if (led_state.meteor.on_off != DEVICE_ON) {
        return;
    }

    led_meteor_set_mode(frame[5]);
    app_report_meteor_mode();
}

void app_cmd_meteor_speed(const u8 *frame, u16 len)
{
    led_meteor_set_speed(frame[5]);
    app_report_meteor_speed();
}

void app_cmd_meteor_switch(const u8 *frame, u16 len)
{
    led_meteor_switch((frame[5] == 0x01) ? DEVICE_ON : DEVICE_OFF);
    app_report_meteor_switch();
}

void app_cmd_meteor_period(const u8 *frame, u16 len)
{
    led_meteor_set_period(frame[5]);
    app_report_meteor_period();
}

void app_cmd_sensitivity(const u8 *frame, u16 len)
{
    led_music_set_sensitivity(frame[5]);
    app_report_sensitivity();
}

void app_cmd_motor_mode(const u8 *frame, u16 len)
{
    u8 mode = frame[5];

    if (mode == MOTOR_MODE_STOP) {
        if (motor_state.mode != MOTOR_MODE_STOP) {
            /* 关闭电机 */
            motor_state.last_mode = motor_state.mode;
            motor_state.mode = MOTOR_MODE_STOP;
            motor_state.on_off = DEVICE_OFF;
        } else {
            /* 已经是停止状态，再下发一次表示恢复原来的模式 */
            motor_state.mode = motor_state.last_mode;
            motor_state.on_off = DEVICE_ON;
        }
    } else {
        motor_state.on_off = DEVICE_ON;
        motor_state.mode = mode;
    }

    if (motor_state.mode == MOTOR_MODE_MUSIC_RULATION) {
        /* 声控模式，先按正转最慢速度驱动 */
        motor_package_data(MOTOR_MODE_FORWARD, MOTOR_PERIOD_SLOWEST);
    } else if (motor_state.mode == MOTOR_MODE_FORWARD_REVERSE) {
        /* 正反转模式，按当前方向驱动 */
        motor_package_data(motor_state.dir ? MOTOR_MODE_REVERSE
                                           : MOTOR_MODE_FORWARD,
                           motor_state.period);
    } else {
        motor_package_data(motor_state.mode, motor_state.period);
    }

    os_taskq_post("msg_task", 1, MSG_SEQUENCER_ONE_WIRE_SEND_INFO);
    app_report_motor_mode();
}

void app_cmd_motor_speed(const u8 *frame, u16 len)
{
    u8 i;

    /* 下发值必须是 motor_period[] 里的某一项，否则用默认索引 */
    motor_state.speed_index = 0;
    for (i = 0; i < ARRAY_SIZE(motor_period); i++) {
        if (motor_period[i] == frame[5]) {
            motor_state.speed_index = i;
            break;
        }
    }
    motor_state.period = motor_period[motor_state.speed_index];

    if (led_get_on_off() == DEVICE_OFF) {
        /* 灯没开，只记参数，不驱动电机 */
        app_report_motor_speed();
        return;
    }

    if (motor_state.mode == MOTOR_MODE_MUSIC_RULATION) {
        /* 声控模式：只改参数，不发数据 */
    } else if (motor_state.mode == MOTOR_MODE_FORWARD_REVERSE) {
        motor_package_data(motor_state.dir ? MOTOR_MODE_REVERSE
                                           : MOTOR_MODE_FORWARD,
                           motor_state.period);
        os_taskq_post("msg_task", 1, MSG_SEQUENCER_ONE_WIRE_SEND_INFO);
    } else {
        motor_package_data(motor_state.mode, motor_state.period);
        os_taskq_post("msg_task", 1, MSG_SEQUENCER_ONE_WIRE_SEND_INFO);
    }

    app_report_motor_speed();
}
