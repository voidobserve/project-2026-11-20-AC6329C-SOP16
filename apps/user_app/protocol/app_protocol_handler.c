#include "system/includes.h"
#include "app_protocol.h"
#include "app_protocol_handler.h"
#include "led_strip_sys.h"
#include "one_wire.h"

/*
    app 指令处理实现：app_protocol_parse() 校验通过后按 app_cmd_table[] 调用，全在 msg_task。
    参数位置：2 字节 ID 的首参数在 frame[5]；3 字节 ID（04 01 1E）在 frame[6]。
    帧格式：01 E9 00 + 指令 ID + 参数；例：01 E9 00 01 01 01 = 受控对象开关 -> 开。
    边界：灯关时灯效类指令静默忽略；处理完上报实际生效值，app 可据此纠正。
*/

/****************************************************************** 指令处理 */
/* 取当前指令作用的灯：0~3 或 0xFF（全部），只读 led_state.active_light_idx。 */
static u8 app_cmd_light_idx(void)
{
    return led_state.active_light_idx;
}

/* 01 02：选灯，frame[5]=灯索引(0~3/0xFF)，frame[6]=总灯数(可选)；回切灯应答 5 帧。 */
void app_cmd_light_target(const u8 *frame, u16 len)
{
    u8 light_total = led_state.light_num; // 没带总灯数就沿用原来的

    /* 二次防御：前缀 3 + ID 2 + 灯索引 1，最少 6 字节 */
    if (len < (APP_FRAME_PREFIX_LEN + 3)) {
        return;
    }
    /* 老格式多带一个总灯数：01 E9 00 01 02 XX TT */
    if (len >= (APP_FRAME_PREFIX_LEN + 4)) {
        light_total = frame[6];
    }

    led_set_light_target(frame[5], light_total);
    /* 切灯应答：确认当前受控灯 + 该灯开关 + 亮度/模式/速度 */
    app_report_light_selected();
}

/* 01 03：app 请求同步，回 app_report_all() 整包 16 帧，不改灯效、不判总开关。 */
void app_cmd_sync_all(const u8 *frame, u16 len)
{
    app_report_all();
}

/* 01 01：frame[5]=0x01 开/其它关；全部灯=整机开关(回 4 帧)，单颗只开关该灯(回 1 帧)。 */
void app_cmd_switch(const u8 *frame, u16 len)
{
    u8 on = (frame[5] == 0x01) ? DEVICE_ON : DEVICE_OFF;

    /* 01 01 的含义跟着当前受控对象走：全部灯 = 整机，单颗灯 = 只开关该灯 */
    if (led_state.active_light_idx == LED_LIGHT_ALL) {
        led_power_switch(on);
        /* 总开关联动流星灯和电机，把联动后的实际状态一并上报 */
        app_report_switch();
        app_report_meteor_switch();
        app_report_motor_mode();
        app_report_motor_speed();
        return;
    }

    led_set_light_switch(led_state.active_light_idx, on);
    app_report_switch();
}

/* 04 01 1E：静态色，frame[6..8]=R G B，W 固定 0；灯关忽略，回 1 帧颜色。 */
void app_cmd_static_rgb(const u8 *frame, u16 len)
{
    /* 二次防御：前缀 3 + ID 3 + 参数 3 = 9 字节 */
    if (len < (APP_FRAME_PREFIX_LEN + 6)) {
        return;
    }
    /* 灯关时忽略：避免关灯状态下改颜色，app 的界面与实物不一致 */
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    /* 参数 R G B（frame[6..8]），W 固定 0 */
    led_set_static_raw(app_cmd_light_idx(), frame[6], frame[7], frame[8], 0);
    app_report_rgb_value(app_cmd_light_idx());
}

/* 04 02：模式，frame[5]=0~6 静态色/0x07~0x20 动态；灯关忽略，回 1 帧实际模式。 */
void app_cmd_mode(const u8 *frame, u16 len)
{
    /* 灯关时忽略 */
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    /* 参数：模式号（0 ~ 6 静态色，0x07 ~ 0x20 动态模式） */
    led_set_mode(app_cmd_light_idx(), frame[5]);
    app_report_mode(app_cmd_light_idx());
}

/* 04 03：亮度，frame[5]=0~100（超过下游夹取）；灯关忽略，回 1 帧亮度。 */
void app_cmd_brightness(const u8 *frame, u16 len)
{
    /* 灯关时忽略 */
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    /* 参数：亮度 0 ~ 100 */
    led_set_brightness(app_cmd_light_idx(), frame[5]);
    app_report_brightness(app_cmd_light_idx());
}

/* 04 04：速度，frame[5]=0~100；灯关忽略，回 1 帧速度。 */
void app_cmd_speed(const u8 *frame, u16 len)
{
    /* 灯关时忽略 */
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    /* 参数：速度 0 ~ 100 */
    led_set_speed(app_cmd_light_idx(), frame[5]);
    app_report_speed(app_cmd_light_idx());
}

/* 04 06：白光亮度，frame[5]=0~100 百分比；灯关忽略，切成自定义静态色并回 1 帧颜色。 */
void app_cmd_white(const u8 *frame, u16 len)
{
    /* 灯关时忽略 */
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    /* 参数：白光百分比 0 ~ 100 */
    led_set_white(app_cmd_light_idx(), frame[5]);
    app_report_rgb_value(app_cmd_light_idx());
}

/* 06 04：手机麦律动色，frame[5..7]=R G B；灯关或非手机麦忽略，不上报。 */
void app_cmd_phone_mic_color(const u8 *frame, u16 len)
{
    /* 二次防御：前缀 3 + ID 2 + 参数 3 = 8 字节 */
    if (len < (APP_FRAME_PREFIX_LEN + 5)) {
        return;
    }
    /* 灯关时忽略 */
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    /* 只有手机麦模式下这条颜色才有效 */
    if (led_state.music.mic_type != PHONE_MIC) {
        return;
    }

    /* 参数 R G B（frame[5..7]） */
    led_music_set_phone_color(frame[5], frame[6], frame[7]);
}

/* 06 06：声控模式，frame[5]=0~3；灯关忽略；隐含切外麦，回 1 帧模式。 */
void app_cmd_music_mode(const u8 *frame, u16 len)
{
    /* 灯关时忽略 */
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    /* 收到该指令说明 app 已经切到外麦声控界面 */
    led_state.music.mic_type = EXTERIOR_MIC;
    /* 参数：声控模式 0 ~ 3 */
    led_music_set_mode(frame[5]);
    app_report_music_mode();
}

/* 06 07：麦克风类型，frame[5]=0 手机麦/1 外麦；灯关忽略，回 1 帧。 */
void app_cmd_mic_type(const u8 *frame, u16 len)
{
    /* 灯关时忽略 */
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    /* 参数：麦克风类型 0 手机麦 / 1 外麦 */
    led_music_set_mic_type(frame[5]);
    app_report_mic_type();
}

/* 2F 00：流星灯模式，frame[5]=1~16；流星灯未开启时忽略，回 1 帧模式。 */
void app_cmd_meteor_mode(const u8 *frame, u16 len)
{
    /* 流星灯未开启时忽略 */
    if (led_state.meteor.on_off != DEVICE_ON) {
        return;
    }

    /* 参数：流星灯模式 1 ~ 16 */
    led_meteor_set_mode(frame[5]);
    app_report_meteor_mode();
}

/* 2F 01：流星灯速度，frame[5]=0~100；不判总开关，灯灭只记参数，回 1 帧。 */
void app_cmd_meteor_speed(const u8 *frame, u16 len)
{
    /* 参数：流星灯速度 0 ~ 100 */
    led_meteor_set_speed(frame[5]);
    app_report_meteor_speed();
}

/* 2F 02：流星灯开关，frame[5]=0x01 开/其它关；不判总开关，回 1 帧（1 开/2 关）。 */
void app_cmd_meteor_switch(const u8 *frame, u16 len)
{
    /* 只有 0x01 是开，其余按关处理 */
    led_meteor_switch((frame[5] == 0x01) ? DEVICE_ON : DEVICE_OFF);
    app_report_meteor_switch();
}

/* 2F 03：流星灯周期，frame[5]=2~20 秒；越界由下游忽略，回 1 帧实际值。 */
void app_cmd_meteor_period(const u8 *frame, u16 len)
{
    /* 参数：周期秒数 2 ~ 20 */
    led_meteor_set_period(frame[5]);
    app_report_meteor_period();
}

/* 2F 05：灵敏度，frame[5]=0~100，同时写音乐/流星灯/电机；不判总开关，回 1 帧。 */
void app_cmd_sensitivity(const u8 *frame, u16 len)
{
    /* 参数：灵敏度 0 ~ 100（同时作用于音乐、流星灯、电机声控） */
    led_music_set_sensitivity(frame[5]);
    app_report_sensitivity();
}

/* 2F 06：电机模式，frame[5]=MOTOR_MODE_*（0 停/1 正/2 反/3 正反/5 声控）；
 * 停止时重复下发 = 恢复 last_mode；打包后投递单线发送，回 1 帧模式。 */
void app_cmd_motor_mode(const u8 *frame, u16 len)
{
    /* 参数：电机模式 */
    u8 mode = frame[5];

    if (mode == MOTOR_MODE_STOP) {
        if (motor_state.mode != MOTOR_MODE_STOP) {
            /* 关闭电机：记下停机前的模式，供下次“再按一次”恢复 */
            motor_state.last_mode = motor_state.mode;
            motor_state.mode = MOTOR_MODE_STOP;
            motor_state.on_off = DEVICE_OFF;
        } else {
            /* 已经是停止状态，再下发一次表示恢复原来的模式 */
            motor_state.mode = motor_state.last_mode;
            motor_state.on_off = DEVICE_ON;
        }
    } else {
        /* 非停止模式：直接记录并打开电机 */
        motor_state.on_off = DEVICE_ON;
        motor_state.mode = mode;
    }

    if (motor_state.mode == MOTOR_MODE_MUSIC_RULATION) {
        /* 声控模式：起转用最慢速度，之后由状态机按灵敏度调速 */
        motor_package_data(MOTOR_MODE_FORWARD, MOTOR_PERIOD_SLOWEST);
    } else if (motor_state.mode == MOTOR_MODE_FORWARD_REVERSE) {
        /* 正反转模式，按当前方向驱动 */
        motor_package_data(motor_state.dir ? MOTOR_MODE_REVERSE
                                           : MOTOR_MODE_FORWARD,
                           motor_state.period);
    } else {
        /* 正转 / 反转 / 停止：直接按当前模式与转速打包 */
        motor_package_data(motor_state.mode, motor_state.period);
    }

    /* 单线发送统一回到 msg_task 执行（motor_send_data） */
    os_taskq_post("msg_task", 1, MSG_SEQUENCER_ONE_WIRE_SEND_INFO);
    app_report_motor_mode();
}

/* 2F 07：电机转速，frame[5] 须精确命中 motor_period[]（8/13/18/21/26/35），
 * 否则用索引 0；灯关只记参数，声控模式只改参数；回 1 帧 period。 */
void app_cmd_motor_speed(const u8 *frame, u16 len)
{
    u8 i;

    /* 下发值须命中 motor_period[]，否则用索引 0（motor_period[0] = 8，最快档）兜底 */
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
        /* 声控模式：只改参数，速度由声控状态机（motor_music_rulation_mode_handle）使用 */
    } else if (motor_state.mode == MOTOR_MODE_FORWARD_REVERSE) {
        /* 正反转模式：保持当前方向，只更新转速 */
        motor_package_data(motor_state.dir ? MOTOR_MODE_REVERSE
                                           : MOTOR_MODE_FORWARD,
                           motor_state.period);
        os_taskq_post("msg_task", 1, MSG_SEQUENCER_ONE_WIRE_SEND_INFO);
    } else {
        /* 正转 / 反转 / 停止：按模式 + 新转速打包 */
        motor_package_data(motor_state.mode, motor_state.period);
        os_taskq_post("msg_task", 1, MSG_SEQUENCER_ONE_WIRE_SEND_INFO);
    }

    app_report_motor_speed();
}
