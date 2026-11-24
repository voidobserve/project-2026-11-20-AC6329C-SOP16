#include "system/includes.h"
#include "app_protocol.h"
#include "led_strip_sys.h"
#include "led_strand_effect.h"
#include "led_strip_drive.h"
#include "one_wire.h"
#include "user_ble_notify.h"
#include "user_include.h"

/****************************************************************** 指令 ID */
static const u8 app_id_switch[] = {0x01, 0x01};
static const u8 app_id_light_target[] = {0x01, 0x02};
static const u8 app_id_sync_all[] = {0x01, 0x03};

static const u8 app_id_static_rgb[] = {0x04, 0x01, 0x1E};
static const u8 app_id_mode[] = {0x04, 0x02};
static const u8 app_id_brightness[] = {0x04, 0x03};
static const u8 app_id_speed[] = {0x04, 0x04};
static const u8 app_id_white[] = {0x04, 0x06};
static const u8 app_id_led_num[] = {0x04, 0x08};

static const u8 app_id_device_info[] = {0x07, 0x01};

static const u8 app_id_phone_mic_color[] = {0x06, 0x04};
static const u8 app_id_music_mode[] = {0x06, 0x06};
static const u8 app_id_mic_type[] = {0x06, 0x07};

static const u8 app_id_meteor_mode[] = {0x2F, 0x00};
static const u8 app_id_meteor_speed[] = {0x2F, 0x01};
static const u8 app_id_meteor_switch[] = {0x2F, 0x02};
static const u8 app_id_meteor_period[] = {0x2F, 0x03};
static const u8 app_id_sensitivity[] = {0x2F, 0x05};
static const u8 app_id_motor_mode[] = {0x2F, 0x06};
static const u8 app_id_motor_speed[] = {0x2F, 0x07};

/* 灯具类型：RGBW（上报设备信息用，与旧协议保持一致） */
#define APP_LED_TYPE_RGBW 0x02
/* 灯珠长度上报用 */
#define APP_LED_NUM_HI(v) ((u8)((v) >> 8))
#define APP_LED_NUM_LO(v) ((u8)((v) & 0xFF))

/****************************************************************** 组包发送 */
/**
 * @brief 组一帧数据并入队（由 ble 线程真正发出）
 */
static void app_frame_send(const u8 *id, u8 id_len, const u8 *value, u8 val_len)
{
    u8 buf[APP_FRAME_MAX_LEN];
    u8 len = 0;
    u8 i;

    if ((u32)APP_FRAME_PREFIX_LEN + id_len + val_len > sizeof(buf)) {
        return;
    }

    buf[len++] = APP_FRAME_PREFIX_0;
    buf[len++] = APP_FRAME_PREFIX_1;
    buf[len++] = APP_FRAME_PREFIX_2;

    for (i = 0; i < id_len; i++) {
        buf[len++] = id[i];
    }
    for (i = 0; i < val_len; i++) {
        buf[len++] = value[i];
    }

    user_ble_notify_obj.param_put(buf, len);
}

/* 上报 1 字节的值 */
static void app_frame_send_u8(const u8 *id, u8 id_len, u8 value)
{
    app_frame_send(id, id_len, &value, 1);
}

/****************************************************************** 上报实现 */
void app_report_switch(void)
{
    app_frame_send_u8(app_id_switch, ARRAY_SIZE(app_id_switch),
                      led_state.on_off);
}

/* 读取参数时用的灯号：LED_LIGHT_ALL 取第 1 颗（上报的灯索引仍然是 ALL） */
static u8 app_read_light(u8 light)
{
    return (light == LED_LIGHT_ALL) ? 0 : light;
}

/* 灯索引 + 总灯数：告诉 app 后面的数据属于哪颗灯 */
static void app_report_light_target(u8 light)
{
    u8 buf[2];

    buf[0] = light;
    buf[1] = (led_state.light_num > 0) ? led_state.light_num : LED_LIGHT_NUM;
    app_frame_send(app_id_light_target, ARRAY_SIZE(app_id_light_target), buf,
                   2);
}

void app_report_brightness(u8 light)
{
    app_report_light_target(light);
    app_frame_send_u8(app_id_brightness, ARRAY_SIZE(app_id_brightness),
                      led_state.rgb[app_read_light(light)].brightness);
}

void app_report_speed(u8 light)
{
    app_report_light_target(light);
    app_frame_send_u8(app_id_speed, ARRAY_SIZE(app_id_speed),
                      led_state.rgb[app_read_light(light)].speed);
}

void app_report_mode(u8 light)
{
    app_report_light_target(light);
    app_frame_send_u8(app_id_mode, ARRAY_SIZE(app_id_mode),
                      led_state.rgb[app_read_light(light)].mode);
}

void app_report_rgb_value(u8 light)
{
    u8 buf[3];

    buf[0] = led_state.rgb[app_read_light(light)].static_color.r;
    buf[1] = led_state.rgb[app_read_light(light)].static_color.g;
    buf[2] = led_state.rgb[app_read_light(light)].static_color.b;

    app_report_light_target(light);
    app_frame_send(app_id_static_rgb, ARRAY_SIZE(app_id_static_rgb), buf, 3);
}

void app_report_device_info(void)
{
    u8 buf[2];

    buf[0] = 0x01;              // 灯具类型
    buf[1] = APP_LED_TYPE_RGBW; // RGBW（与旧协议保持一致）
    app_frame_send(app_id_device_info, ARRAY_SIZE(app_id_device_info), buf, 2);
}

/* 上报 RGB 灯珠数量 */
static void app_report_led_num(void)
{
    u8 buf[2];
    u16 num = RGB_LIGHT_NUM;

    buf[0] = APP_LED_NUM_HI(num);
    buf[1] = APP_LED_NUM_LO(num);
    app_frame_send(app_id_led_num, ARRAY_SIZE(app_id_led_num), buf, 2);
}

void app_report_sensitivity(void)
{
    app_frame_send_u8(app_id_sensitivity, ARRAY_SIZE(app_id_sensitivity),
                      led_state.music.sensitivity);
}

void app_report_mic_type(void)
{
    app_frame_send_u8(app_id_mic_type, ARRAY_SIZE(app_id_mic_type),
                      led_state.music.mic_type);
}

void app_report_music_mode(void)
{
    app_frame_send_u8(app_id_music_mode, ARRAY_SIZE(app_id_music_mode),
                      led_state.music.mode);
}

void app_report_meteor_switch(void)
{
    /* app 侧：1 开启，2 关闭 */
    app_frame_send_u8(app_id_meteor_switch, ARRAY_SIZE(app_id_meteor_switch),
                      (led_state.meteor.on_off == DEVICE_ON) ? 1 : 2);
}

void app_report_meteor_speed(void)
{
    app_frame_send_u8(app_id_meteor_speed, ARRAY_SIZE(app_id_meteor_speed),
                      led_state.meteor.speed);
}

void app_report_meteor_period(void)
{
    app_frame_send_u8(app_id_meteor_period, ARRAY_SIZE(app_id_meteor_period),
                      led_state.meteor.period);
}

void app_report_meteor_mode(void)
{
    app_frame_send_u8(app_id_meteor_mode, ARRAY_SIZE(app_id_meteor_mode),
                      led_state.meteor.mode);
}

void app_report_motor_mode(void)
{
    app_frame_send_u8(app_id_motor_mode, ARRAY_SIZE(app_id_motor_mode),
                      motor_state.mode);
}

void app_report_motor_speed(void)
{
    app_frame_send_u8(app_id_motor_speed, ARRAY_SIZE(app_id_motor_speed),
                      motor_state.period);
}

void app_report_all(void)
{
    u8 i;

    app_report_device_info();
    app_report_led_num();
    app_report_switch();

    /* 每颗 RGB 灯：灯索引 -> 亮度 -> 模式 -> 速度 */
    for (i = 0; i < LED_LIGHT_NUM; i++) {
        app_report_light_target(i);
        app_frame_send_u8(app_id_brightness, ARRAY_SIZE(app_id_brightness),
                          led_state.rgb[i].brightness);
        app_frame_send_u8(app_id_mode, ARRAY_SIZE(app_id_mode),
                          led_state.rgb[i].mode);
        app_frame_send_u8(app_id_speed, ARRAY_SIZE(app_id_speed),
                          led_state.rgb[i].speed);
    }

    /* 流星灯 */
    app_report_meteor_switch();
    app_report_meteor_speed();
    app_report_meteor_mode();
    app_report_meteor_period();

    /* 灵敏度与电机 */
    app_report_sensitivity();
    app_report_mic_type();
    app_report_music_mode();
    app_report_motor_mode();
    app_report_motor_speed();
}

/****************************************************************** 指令处理 */
/* 一次下发指令作用的灯：app 通过 01 02 指令指定 */
static u8 app_cmd_light(void)
{
    return led_state.active_light;
}

static void app_cmd_light_target(const u8 *frame, u16 len)
{
    if (len < (APP_FRAME_PREFIX_LEN + 4)) {
        return;
    }
    led_set_light_target(frame[5], frame[6]);
}

static void app_cmd_sync_all(const u8 *frame, u16 len)
{
    app_report_all();
}

static void app_cmd_switch(const u8 *frame, u16 len)
{
    led_power_switch((frame[5] == 0x01) ? DEVICE_ON : DEVICE_OFF);

    app_report_switch();
    app_report_meteor_switch();
    app_report_motor_mode();
    app_report_motor_speed();
}

static void app_cmd_static_rgb(const u8 *frame, u16 len)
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

static void app_cmd_mode(const u8 *frame, u16 len)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    led_set_mode(app_cmd_light(), frame[5]);
    app_report_mode(app_cmd_light());
}

static void app_cmd_brightness(const u8 *frame, u16 len)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    led_set_brightness(app_cmd_light(), frame[5]);
    app_report_brightness(app_cmd_light());
}

static void app_cmd_speed(const u8 *frame, u16 len)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    led_set_speed(app_cmd_light(), frame[5]);
    app_report_speed(app_cmd_light());
}

static void app_cmd_white(const u8 *frame, u16 len)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    led_set_white(app_cmd_light(), frame[5]);
    app_report_rgb_value(app_cmd_light());
}

static void app_cmd_phone_mic_color(const u8 *frame, u16 len)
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

static void app_cmd_music_mode(const u8 *frame, u16 len)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    /* 收到该指令说明 app 已经切到外麦声控界面 */
    led_state.music.mic_type = EXTERIOR_MIC;
    led_music_set_mode(frame[5]);
    app_report_music_mode();
}

static void app_cmd_mic_type(const u8 *frame, u16 len)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    led_music_set_mic_type(frame[5]);
    app_report_mic_type();
}

static void app_cmd_meteor_mode(const u8 *frame, u16 len)
{
    if (led_state.meteor.on_off != DEVICE_ON) {
        return;
    }

    led_meteor_set_mode(frame[5]);
    app_report_meteor_mode();
}

static void app_cmd_meteor_speed(const u8 *frame, u16 len)
{
    led_meteor_set_speed(frame[5]);
    app_report_meteor_speed();
}

static void app_cmd_meteor_switch(const u8 *frame, u16 len)
{
    led_meteor_switch((frame[5] == 0x01) ? DEVICE_ON : DEVICE_OFF);
    app_report_meteor_switch();
}

static void app_cmd_meteor_period(const u8 *frame, u16 len)
{
    led_meteor_set_period(frame[5]);
    app_report_meteor_period();
}

static void app_cmd_sensitivity(const u8 *frame, u16 len)
{
    led_music_set_sensitivity(frame[5]);
    app_report_sensitivity();
}

static void app_cmd_motor_mode(const u8 *frame, u16 len)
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

static void app_cmd_motor_speed(const u8 *frame, u16 len)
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

/****************************************************************** 指令表 */
typedef struct
{
    const u8 *id; // 指令 ID
    u8 id_len;    // ID 长度
    u8 min_len;   // 整帧最小长度（含 3 字节前缀）
    u8 has_range; // 是否检查第 1 个参数的范围
    u8 val_min;   // 参数最小值
    u8 val_max;   // 参数最大值
    void (*handler)(const u8 *frame, u16 len);
} app_cmd_item_t;

static const app_cmd_item_t app_cmd_table[] = {
    // 选择要控制的灯：01 02 灯索引 总灯数
    {app_id_light_target, 2, APP_FRAME_PREFIX_LEN + 4, 0, 0, 0,
     app_cmd_light_target},
    // 与 app 同步全部状态
    {app_id_sync_all, 2, APP_FRAME_PREFIX_LEN + 2, 0, 0, 0, app_cmd_sync_all},
    // 总开关
    {app_id_switch, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0, app_cmd_switch},

    // 静态 RGB 颜色
    {app_id_static_rgb, 3, APP_FRAME_PREFIX_LEN + 6, 0, 0, 0,
     app_cmd_static_rgb},
    // 模式：0 ~ 6 静态色，0x07 ~ 0x20 动态模式
    {app_id_mode, 2, APP_FRAME_PREFIX_LEN + 3, 1, 0, 0x20, app_cmd_mode},
    {app_id_brightness, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0,
     app_cmd_brightness},
    {app_id_speed, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0, app_cmd_speed},
    {app_id_white, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0, app_cmd_white},

    // 手机麦律动颜色 / 声控模式 / 麦克风类型
    {app_id_phone_mic_color, 2, APP_FRAME_PREFIX_LEN + 5, 0, 0, 0,
     app_cmd_phone_mic_color},
    {app_id_music_mode, 2, APP_FRAME_PREFIX_LEN + 3, 1, 0, 3,
     app_cmd_music_mode},
    {app_id_mic_type, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0, app_cmd_mic_type},

    // 流星灯
    {app_id_meteor_mode, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0,
     app_cmd_meteor_mode},
    {app_id_meteor_speed, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0,
     app_cmd_meteor_speed},
    {app_id_meteor_switch, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0,
     app_cmd_meteor_switch},
    {app_id_meteor_period, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0,
     app_cmd_meteor_period},

    // 灵敏度 / 电机
    {app_id_sensitivity, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0,
     app_cmd_sensitivity},
    {app_id_motor_mode, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0,
     app_cmd_motor_mode},
    {app_id_motor_speed, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0,
     app_cmd_motor_speed},
};

void app_protocol_parse(const u8 *frame, u16 len)
{
    const app_cmd_item_t *item;
    u8 i;

    if (!frame) {
        return;
    }

    /* 兼容不带前缀的 4 字节形式： 01 02 灯索引 总灯数 */
    if (len == 4 && frame[0] == 0x01 && frame[1] == 0x02) {
        led_set_light_target(frame[2], frame[3]);
        return;
    }

    if (len < (APP_FRAME_PREFIX_LEN + 2)) {
        return;
    }
    if (frame[0] != APP_FRAME_PREFIX_0 || frame[1] != APP_FRAME_PREFIX_1 ||
        frame[2] != APP_FRAME_PREFIX_2) {
        return;
    }

    for (i = 0; i < ARRAY_SIZE(app_cmd_table); i++) {
        item = &app_cmd_table[i];

        if (len < item->min_len) {
            continue;
        }
        if (memcmp(&frame[APP_FRAME_PREFIX_LEN], item->id, item->id_len)) {
            continue;
        }
        if (item->has_range &&
            (frame[APP_FRAME_PREFIX_LEN + item->id_len] < item->val_min ||
             frame[APP_FRAME_PREFIX_LEN + item->id_len] > item->val_max)) {
            continue;
        }

        item->handler(frame, len);
        return; // 一条指令只命中一次
    }
}

/****************************************************************** 收数据队列 */
/*
    蓝牙线程只负责把数据拷到一个静态槽位里，然后把槽位指针投递给 msg_task，
    真正的解析和执行都在 msg_task 里做，避免阻塞蓝牙线程。

    槽位用指针投递，只有一次拷贝（协议栈的 buffer 在回调返回后就失效了）。
*/
#define APP_RX_SLOT_NUM 4

typedef struct
{
    u8 data[APP_RX_FRAME_MAX_LEN];
    u16 len;
    u8 used;
} app_rx_slot_t;

static app_rx_slot_t app_rx_slot[APP_RX_SLOT_NUM];

void app_protocol_from_ble(const u8 *buf, u16 len)
{
    u8 i;

    if (!buf || len == 0 || len > APP_RX_FRAME_MAX_LEN) {
        return;
    }

    for (i = 0; i < APP_RX_SLOT_NUM; i++) {
        if (app_rx_slot[i].used) {
            continue;
        }

        app_rx_slot[i].used = 1;
        memcpy(app_rx_slot[i].data, buf, len);
        app_rx_slot[i].len = len;

        if (os_taskq_post("msg_task", 2, MSG_APP_PROTOCOL_RX,
                          (int)(&app_rx_slot[i])) != 0) {
            /* 投递失败，归还槽位 */
            app_rx_slot[i].used = 0;
        }
        return;
    }

    /* 没有空闲槽位，丢弃本条指令 */
}

void app_protocol_rx_handle(void *slot)
{
    app_rx_slot_t *rx = (app_rx_slot_t *)slot;

    if (!rx) {
        return;
    }

    app_protocol_parse(rx->data, rx->len);
    rx->used = 0;

    /* 指令执行完，延时存盘 */
    os_taskq_post("msg_task", 1, MSG_USER_SAVE_INFO);
}
