#include "system/includes.h"
#include "app_protocol.h"
#include "app_protocol_handler.h"
#include "led_strip_sys.h"
#include "one_wire.h"
#include "user_ble_notify.h"

/*
    app 协议层：收方向由蓝牙线程拷贝+投递、msg_task 解析分发；发方向组帧入队。
    帧格式：3 字节前缀 01 E9 00 + 指令 ID（2 或 3 字节）+ 参数（0 ~ 若干字节）。
    例：01 E9 00 01 01 01 = 受控对象开关 -> 开；01 E9 00 04 03 64 = 亮度 -> 100。
    线程：app_protocol_from_ble() 蓝牙协议栈线程（只拷贝+投递）；
          app_protocol_rx_handle()/app_protocol_parse()/app_cmd_*() 在 msg_task。
*/

/****************************************************************** 指令 ID */
/* app_id_*[]：指令 ID（多数 2 字节，仅 04 01 1E 是 3 字节）；收发两个方向共用，
   04 08 / 07 01 只用于上报。 */

/* ---- 01 xx：总控类 ---- */

/* 01 01：开关，参数 1 字节，0x01 开、其它值（app 下发 0x02）关 */
static const u8 app_id_switch[] = {0x01, 0x01};
/* 01 02：选择要控制的灯，参数：灯索引 [+ 总灯数] */
static const u8 app_id_light_target[] = {0x01, 0x02};
/* 01 03：app 请求同步全部状态（无参数），设备用整包上报回应 */
static const u8 app_id_sync_all[] = {0x01, 0x03};

/* ---- 04 xx：RGB 灯 ---- */

/* 04 01 1E：自定义静态色，3 字节 ID，参数 R G B（W 固定按 0 下发） */
static const u8 app_id_static_rgb[] = {0x04, 0x01, 0x1E};
/* 04 02：模式，参数 1 字节：0 ~ 6 静态色、0x07 ~ 0x20 动态、0xFE 自定义静态色 */
static const u8 app_id_mode[] = {0x04, 0x02};
/* 04 03：亮度，参数 1 字节 0 ~ 100 */
static const u8 app_id_brightness[] = {0x04, 0x03};
/* 04 04：速度，参数 1 字节 0 ~ 100（100 最快） */
static const u8 app_id_speed[] = {0x04, 0x04};
/* 04 06：白光亮度，参数 1 字节 0 ~ 100（直接给 W 通道百分比） */
static const u8 app_id_white[] = {0x04, 0x06};
/* 04 08：灯珠数量，只上报（高字节 + 低字节），不收 */
static const u8 app_id_led_num[] = {0x04, 0x08};

/* ---- 07 xx：设备信息 ---- */

/* 07 01：设备信息，参数 2 字节：0x01 + 灯具类型（0x02 表示 RGBW） */
static const u8 app_id_device_info[] = {0x07, 0x01};

/* ---- 06 xx：音乐 / 声控 ---- */

/* 06 04：手机麦律动颜色，参数 R G B */
static const u8 app_id_phone_mic_color[] = {0x06, 0x04};
/* 06 06：声控模式，参数 1 字节 0 ~ 3 */
static const u8 app_id_music_mode[] = {0x06, 0x06};
/* 06 07：麦克风类型，参数 1 字节：0 手机麦、1 外麦 */
static const u8 app_id_mic_type[] = {0x06, 0x07};

/* ---- 2F xx：流星灯 / 灵敏度 / 电机 ---- */

/* 2F 00：流星灯模式，参数 1 字节 1 ~ 16 */
static const u8 app_id_meteor_mode[] = {0x2F, 0x00};
/* 2F 01：流星灯速度，参数 1 字节 0 ~ 100（100 最快） */
static const u8 app_id_meteor_speed[] = {0x2F, 0x01};
/* 2F 02：流星灯开关，参数 1 字节：0x01 开、0x02 关 */
static const u8 app_id_meteor_switch[] = {0x2F, 0x02};
/* 2F 03：流星灯播放周期，参数 1 字节 2 ~ 20（单位秒） */
static const u8 app_id_meteor_period[] = {0x2F, 0x03};
/* 2F 05：声控灵敏度，参数 1 字节 0 ~ 100 */
static const u8 app_id_sensitivity[] = {0x2F, 0x05};
/* 2F 06：电机模式，参数 1 字节，取值见 MOTOR_MODE_* */
static const u8 app_id_motor_mode[] = {0x2F, 0x06};
/* 2F 07：电机转速，参数 1 字节，必须是 motor_period[] 里出现过的值 */
static const u8 app_id_motor_speed[] = {0x2F, 0x07};

/* 设备信息(07 01)参数：byte0 固定 0x01，byte1 = 灯具类型，固定 RGBW */
#define APP_LED_TYPE_RGBW 0x02
/* 灯珠数量是 16 位，按大端拆成高/低两字节上报（4 颗，高字节恒为 0） */
#define APP_LED_NUM_HI(v) ((u8)((v) >> 8))
#define APP_LED_NUM_LO(v) ((u8)((v) & 0xFF))

/****************************************************************** 组包发送 */
/* 组一帧 [01 E9 00]+[id]+[value] 入队；超过 APP_FRAME_MAX_LEN 整帧丢弃，不截断。
 * 副作用：只入队（队列满时 param_put 覆盖最旧帧）。线程：任意线程。 */
static void app_frame_send(const u8 *id, u8 id_len, const u8 *value, u8 val_len)
{
    /* 组帧缓冲：只在栈上使用，入队时 param_put 会自己再拷一份 */
    u8 buf[APP_FRAME_MAX_LEN];
    u8 len = 0;
    u8 i;

    /* 长度保护：前缀 + ID + 参数必须放得进 APP_FRAME_MAX_LEN */
    if ((u32)APP_FRAME_PREFIX_LEN + id_len + val_len > sizeof(buf)) {
        return;
    }

    /* 固定 3 字节前缀 01 E9 00 */
    buf[len++] = APP_FRAME_PREFIX_0;
    buf[len++] = APP_FRAME_PREFIX_1;
    buf[len++] = APP_FRAME_PREFIX_2;

    /* 指令 ID：整体拷入，长度由调用方给（静态 RGB 是 3 字节，其余 2 字节） */
    for (i = 0; i < id_len; i++) {
        buf[len++] = id[i];
    }
    /* 参数：原样追加，不做类型转换，字节序就是数组顺序 */
    for (i = 0; i < val_len; i++) {
        buf[len++] = value[i];
    }

    /* 入队，交给 ble 线程发送 */
    user_ble_notify_obj.param_put(buf, len);
}

/* 组一帧只有 1 个 u8 参数的上报并入队（同上，只入队）。 */
static void app_frame_send_u8(const u8 *id, u8 id_len, u8 value)
{
    app_frame_send(id, id_len, &value, 1);
}

/****************************************************************** 上报实现 */
/* 上报 01 01：参数 = 受控对象的开关（全部灯为整机，单颗为该灯）；入队 1 帧。 */
void app_report_switch(void)
{
    /* 参数 1 字节：全部灯给整机开关，单颗灯给该灯的有效开关 */
    u8 on = (led_state.active_light_idx == LED_LIGHT_ALL)
                ? led_state.on_off
                : led_get_light_switch(led_state.active_light_idx);

    app_frame_send_u8(app_id_switch, ARRAY_SIZE(app_id_switch), on);
}

/* 取参数用的灯号：0xFF（全部灯）按第 1 颗灯的值上报；不做越界判断。 */
static u8 app_read_light_idx(u8 light_idx)
{
    return (light_idx == LED_LIGHT_ALL) ? 0 : light_idx;
}

/* 上报 01 02：灯索引 + 总灯数，标识后续数据属于哪颗灯（0xFF=全部）；1 帧。 */
static void app_report_light_target(u8 light_idx)
{
    u8 buf[2];

    /* buf[0] = 灯索引（0xFF 表示全部）；buf[1] = 总灯数 */
    buf[0] = light_idx;
    buf[1] = (led_state.light_num > 0) ? led_state.light_num : LED_LIGHT_NUM;
    app_frame_send(app_id_light_target, ARRAY_SIZE(app_id_light_target), buf,
                   2);
}

/* 上报 04 03：该灯亮度，1 帧，不带 01 02 前导；越界灯号不上报。 */
void app_report_brightness(u8 light_idx)
{
    u8 idx = app_read_light_idx(light_idx);

    /* 非法灯号：直接不上报 */
    if (idx >= LED_LIGHT_NUM) {
        return;
    }

    app_frame_send_u8(app_id_brightness, ARRAY_SIZE(app_id_brightness),
                      led_state.rgb[idx].brightness);
}

/* 上报 04 04：该灯速度，1 帧，不带前导；越界灯号不上报。 */
void app_report_speed(u8 light_idx)
{
    u8 idx = app_read_light_idx(light_idx);

    /* 非法灯号：直接不上报 */
    if (idx >= LED_LIGHT_NUM) {
        return;
    }

    app_frame_send_u8(app_id_speed, ARRAY_SIZE(app_id_speed),
                      led_state.rgb[idx].speed);
}

/* 上报 04 02：该灯模式，1 帧（内部模式经 led_get_app_mode() 转 app 模式号）。 */
void app_report_mode(u8 light_idx)
{
    u8 idx = app_read_light_idx(light_idx);

    /* 非法灯号：直接不上报 */
    if (idx >= LED_LIGHT_NUM) {
        return;
    }

    app_frame_send_u8(app_id_mode, ARRAY_SIZE(app_id_mode),
                      led_get_app_mode(idx));
}

/* 上报 04 01 1E：该灯静态色 R G B，1 帧（W 通道不上报）。 */
void app_report_rgb_value(u8 light_idx)
{
    u8 buf[3];
    u8 idx = app_read_light_idx(light_idx);

    /* 非法灯号：直接不上报 */
    if (idx >= LED_LIGHT_NUM) {
        return;
    }

    /* 取当前静态色（内部按 RGBW 存储，这里只取 RGB） */
    led_get_static_rgb(idx, &buf[0], &buf[1], &buf[2]);

    app_frame_send(app_id_static_rgb, ARRAY_SIZE(app_id_static_rgb), buf, 3);
}

/* 切灯应答：01 02 前导 + 开关 + 亮度/模式/速度，共 5 帧（0xFF 时参数按第 1 颗灯）。 */
void app_report_light_selected(void)
{
    /* 1) 前导帧：确认当前受控灯（0 ~ 3 或 0xFF=全部） */
    app_report_light_target(led_state.active_light_idx);
    /* 2) 当前受控对象的开关（01 01 的语义跟着受控对象走，见 app_report_switch） */
    app_report_switch();
    /* 3) 该灯的 3 个参数：0xFF 时 app_read_light_idx() 会取第 1 颗灯 */
    app_report_brightness(led_state.active_light_idx);
    app_report_mode(led_state.active_light_idx);
    app_report_speed(led_state.active_light_idx);
}

/* 上报 07 01：固定 0x01 + 灯具类型 RGBW，1 帧。 */
void app_report_device_info(void)
{
    u8 buf[2];

    /* buf[0] 固定字段标识 0x01；buf[1] 灯具类型 */
    buf[0] = 0x01;              // 灯具类型
    buf[1] = APP_LED_TYPE_RGBW; // RGBW（与旧协议保持一致）
    app_frame_send(app_id_device_info, ARRAY_SIZE(app_id_device_info), buf, 2);
}

/* 上报 04 08：灯珠数量，16 位大端 2 字节参数，1 帧。 */
static void app_report_led_num(void)
{
    u8 buf[2];
    u16 num = RGB_LIGHT_NUM;

    /* 16 位数量拆成高、低两个字节（大端） */
    buf[0] = APP_LED_NUM_HI(num);
    buf[1] = APP_LED_NUM_LO(num);
    app_frame_send(app_id_led_num, ARRAY_SIZE(app_id_led_num), buf, 2);
}

/* 上报 2F 05：声控灵敏度 0~100（音乐/流星灯/电机共用一份），1 帧。 */
void app_report_sensitivity(void)
{
    app_frame_send_u8(app_id_sensitivity, ARRAY_SIZE(app_id_sensitivity),
                      led_state.music.sensitivity);
}

/* 上报 06 07：麦克风类型，0 手机麦 / 1 外麦，1 帧。 */
void app_report_mic_type(void)
{
    app_frame_send_u8(app_id_mic_type, ARRAY_SIZE(app_id_mic_type),
                      led_state.music.mic_type);
}

/* 上报 06 06：声控模式 0~3，1 帧。 */
void app_report_music_mode(void)
{
    app_frame_send_u8(app_id_music_mode, ARRAY_SIZE(app_id_music_mode),
                      led_state.music.mode);
}

/* 上报 2F 02：流星灯开关，1 开 / 2 关（内部 DEVICE_ON 转换），1 帧。 */
void app_report_meteor_switch(void)
{
    /* app 侧：1 开启，2 关闭 */
    app_frame_send_u8(app_id_meteor_switch, ARRAY_SIZE(app_id_meteor_switch),
                      (led_state.meteor.on_off == DEVICE_ON) ? 1 : 2);
}

/* 上报 2F 01：流星灯速度 0~100，1 帧。 */
void app_report_meteor_speed(void)
{
    app_frame_send_u8(app_id_meteor_speed, ARRAY_SIZE(app_id_meteor_speed),
                      led_state.meteor.speed);
}

/* 上报 2F 03：流星灯周期 2~20 秒，1 帧。 */
void app_report_meteor_period(void)
{
    app_frame_send_u8(app_id_meteor_period, ARRAY_SIZE(app_id_meteor_period),
                      led_state.meteor.period);
}

/* 上报 2F 00：流星灯模式 1~16，1 帧。 */
void app_report_meteor_mode(void)
{
    app_frame_send_u8(app_id_meteor_mode, ARRAY_SIZE(app_id_meteor_mode),
                      (u8)led_state.meteor.mode);
}

/* 上报 2F 06：电机模式 MOTOR_MODE_*，1 帧。 */
void app_report_motor_mode(void)
{
    app_frame_send_u8(app_id_motor_mode, ARRAY_SIZE(app_id_motor_mode),
                      motor_state.mode);
}

/* 上报 2F 07：电机转速值 period（不是索引），1 帧。 */
void app_report_motor_speed(void)
{
    app_frame_send_u8(app_id_motor_speed, ARRAY_SIZE(app_id_motor_speed),
                      motor_state.period);
}

/* 上报全部状态：设备信息、灯珠数量、当前受控灯一组(5)、流星灯(4)、
 * 灵敏度/麦克风/音乐(3)、电机(2)，共 16 帧；只入队。线程：msg_task。 */
void app_report_all(void)
{
    /* 设备信息 + 灯珠数量，app 靠这两帧确定 UI 规模 */
    app_report_device_info();
    app_report_led_num();

    /* 只报“当前受控灯”这一组：前导 -> 开关 -> 亮度 -> 模式 -> 速度 */
    app_report_light_target(led_state.active_light_idx);
    app_report_switch();
    app_report_brightness(led_state.active_light_idx);
    app_report_mode(led_state.active_light_idx);
    app_report_speed(led_state.active_light_idx);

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

/****************************************************************** 指令表 */
/* app_cmd_table[] 字段：id/id_len、min_len（整帧最小长度，含 3 字节前缀）、
   has_range + val_min/val_max（可选校验第 1 个参数）、handler。
   逐条 memcmp 匹配，命中即执行并返回；len 不足只跳过该条，不整帧丢弃；
   未做范围校验的参数由下游 led_set_*() / led_meteor_set_*() 夹取。 */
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
    /* 01 02：灯索引 + 可选总灯数；min_len 6 = 前缀 3 + ID 2 + 灯索引 1 */
    {app_id_light_target, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0,
     app_cmd_light_target},
    // 与 app 同步全部状态
    /* min_len 5 = 前缀 + ID，无参数；回整包上报 */
    {app_id_sync_all, 2, APP_FRAME_PREFIX_LEN + 2, 0, 0, 0, app_cmd_sync_all},
    // 总开关
    /* min_len 6 = 前缀 3 + ID 2 + 参数 1 */
    {app_id_switch, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0, app_cmd_switch},

    // 静态 RGB 颜色
    /* min_len 9 = 前缀 3 + ID 3（04 01 1E）+ 参数 3 */
    {app_id_static_rgb, 3, APP_FRAME_PREFIX_LEN + 6, 0, 0, 0,
     app_cmd_static_rgb},
    // 模式：0 ~ 6 静态色，0x07 ~ 0x20 动态模式
    /* 范围校验 0 ~ 0x20；0xFE 自定义静态色改走 04 01 1E */
    {app_id_mode, 2, APP_FRAME_PREFIX_LEN + 3, 1, 0, 0x20, app_cmd_mode},
    /* 亮度 0 ~ 100，下游 led_set_brightness() 再夹取；0 不关灯 */
    {app_id_brightness, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0,
     app_cmd_brightness},
    /* 速度：范围在下游 led_set_speed() 夹到 0 ~ 100 */
    {app_id_speed, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0, app_cmd_speed},
    /* 白光：百分比，换算与最低档不灭灯都在下游 led_set_white() 处理 */
    {app_id_white, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0, app_cmd_white},

    // 手机麦律动颜色 / 声控模式 / 麦克风类型
    /* min_len 8 = 前缀 3 + ID 2 + 参数 3 */
    {app_id_phone_mic_color, 2, APP_FRAME_PREFIX_LEN + 5, 0, 0, 0,
     app_cmd_phone_mic_color},
    /* 声控模式：参数范围 0 ~ 3，越界直接不命中（下游还会兜底把非法值归 0） */
    {app_id_music_mode, 2, APP_FRAME_PREFIX_LEN + 3, 1, 0, 3,
     app_cmd_music_mode},
    /* 麦克风类型：0 手机麦 / 1 外麦，下游按 == EXTERIOR_MIC 判断 */
    {app_id_mic_type, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0, app_cmd_mic_type},

    // 流星灯
    /* 流星灯模式：范围由 led_meteor_set_mode() 夹到 1 ~ 16 */
    {app_id_meteor_mode, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0,
     app_cmd_meteor_mode},
    /* 流星灯速度：范围由 led_meteor_set_speed() 夹到 0 ~ 100 */
    {app_id_meteor_speed, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0,
     app_cmd_meteor_speed},
    /* 流星灯开关：0x01 开，其它值按关处理 */
    {app_id_meteor_switch, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0,
     app_cmd_meteor_switch},
    /* 流星灯周期：范围由 led_meteor_set_period() 夹到 2 ~ 20 秒 */
    {app_id_meteor_period, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0,
     app_cmd_meteor_period},

    // 灵敏度 / 电机
    /* 灵敏度：范围由 led_music_set_sensitivity() 夹到 0 ~ 100 */
    {app_id_sensitivity, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0,
     app_cmd_sensitivity},
    /* 电机模式：取值 MOTOR_MODE_*，处理函数自己做状态迁移 */
    {app_id_motor_mode, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0,
     app_cmd_motor_mode},
    /* 电机转速：参数必须命中 motor_period[]，否则处理函数用索引 0 兜底 */
    {app_id_motor_speed, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0,
     app_cmd_motor_speed},
};

/* 解析一帧并分发：空指针 -> 兼容 4 字节 01 02 短帧 -> 前缀/长度校验 ->
 * 按表匹配（含可选范围），命中即执行返回；任何一步失败静默丢弃。线程：msg_task。 */
void app_protocol_parse(const u8 *frame, u16 len)
{
    const app_cmd_item_t *item;
    u8 i;

    /* 1. 空指针保护 */
    if (!frame) {
        return;
    }

    /* 2. 兼容不带前缀的 4 字节短帧 01 02 灯索引 总灯数：必须放在前缀校验之前，处理完直接返回 */
    if (len == 4 && frame[0] == 0x01 && frame[1] == 0x02) {
        led_set_light_target(frame[2], frame[3]);
        app_report_light_selected();
        return;
    }

    /* 3. 最短帧 = 3 字节前缀 + 2 字节指令 ID；参数可以没有（如 01 03） */
    if (len < (APP_FRAME_PREFIX_LEN + 2)) {
        return;
    }
    /* 3.1 前缀必须完全等于 01 E9 00，否则不是本协议的帧 */
    if (frame[0] != APP_FRAME_PREFIX_0 || frame[1] != APP_FRAME_PREFIX_1 ||
        frame[2] != APP_FRAME_PREFIX_2) {
        return;
    }

    /* 4. 按表顺序匹配：命中一条就执行并 return，一帧只处理一条指令 */
    for (i = 0; i < ARRAY_SIZE(app_cmd_table); i++) {
        item = &app_cmd_table[i];

        /* 4.1 帧长不够这一条的最小长度：跳过这一条，继续匹配后面的项
               （不能整体丢弃，因为 01 02 / 01 03 这类指令前缀相同、长度不同） */
        if (len < item->min_len) {
            continue;
        }
        /* 4.2 指令 ID 逐字节比对；ID 长度不同（2 vs 3）自然不会相等 */
        if (memcmp(&frame[APP_FRAME_PREFIX_LEN], item->id, item->id_len)) {
            continue;
        }
        /* 4.3 可选范围校验：只看第 1 个参数（frame[3 + id_len]），越界视为不命中 */
        if (item->has_range &&
            (frame[APP_FRAME_PREFIX_LEN + item->id_len] < item->val_min ||
             frame[APP_FRAME_PREFIX_LEN + item->id_len] > item->val_max)) {
            continue;
        }

        /* 4.4 命中：调用处理函数（参数长度已由 min_len 保证不越界） */
        item->handler(frame, len);
        return; // 一条指令只命中一次
    }
}

/****************************************************************** 收数据队列 */
/* 蓝牙线程只拷贝到静态槽位并把槽位指针投递 msg_task，解析/执行都在 msg_task 里做，
   避免阻塞蓝牙协议栈线程。槽位 4 个，靠 used 交接；找不到空槽位或投递失败即丢帧。 */
#define APP_RX_SLOT_NUM 4

typedef struct
{
    /* 帧数据副本：长度上限 APP_RX_FRAME_MAX_LEN（32 字节） */
    u8 data[APP_RX_FRAME_MAX_LEN];
    /* 实际帧长（字节） */
    u16 len;
    /* 槽位状态：1 已占用（已投递或正在处理），0 空闲可用 */
    u8 used;
} app_rx_slot_t;

/* 静态槽位池：蓝牙线程写、msg_task 读，靠 used 标志交接，不需要额外加锁 */
static app_rx_slot_t app_rx_slot[APP_RX_SLOT_NUM];

/* 蓝牙线程收包：校验长度 -> 找空槽位 -> 占位+一次拷贝 -> 指针投递给 msg_task。
 * 槽位满或投递失败丢弃本帧；不改业务状态、不阻塞。线程：蓝牙协议栈线程。 */
void app_protocol_from_ble(const u8 *buf, u16 len)
{
    u8 i;

    /* 1. 参数校验：空指针、空帧、超长帧一律丢弃 */
    if (!buf || len == 0 || len > APP_RX_FRAME_MAX_LEN) {
        return;
    }

    /* 2. 找空槽位；used 为 1 说明上一帧还没被 msg_task 处理完 */
    for (i = 0; i < APP_RX_SLOT_NUM; i++) {
        if (app_rx_slot[i].used) {
            continue;
        }

        /* 3. 先占位再拷贝：避免拷贝期间槽位被判定为空而被并发复用 */
        app_rx_slot[i].used = 1;
        /* 3.1 唯一的一次拷贝：协议栈 buffer 在回调返回后就失效了 */
        memcpy(app_rx_slot[i].data, buf, len);
        app_rx_slot[i].len = len;

        /* 4. 指针投递：msg[2] 就是槽位地址，业务全部在 msg_task 里做 */
        if (os_taskq_post("msg_task", 2, MSG_APP_PROTOCOL_RX,
                          (int)(&app_rx_slot[i])) != 0) {
            /* 投递失败，归还槽位 */
            app_rx_slot[i].used = 0;
        }
        return;
    }

    /* 没有空闲槽位，丢弃本条指令 */
}

/* msg_task 处理槽位：解析执行指令 -> 回收槽位（used = 0）-> 投递 MSG_USER_SAVE_INFO。
 * slot 为空直接返回。线程：msg_task。 */
void app_protocol_rx_handle(void *slot)
{
    app_rx_slot_t *rx = (app_rx_slot_t *)slot;

    /* 防御：消息里的指针为空（异常投递）时直接返回 */
    if (!rx) {
        return;
    }

    /* 解析 + 执行（内部按前缀/指令表分发到 app_cmd_*） */
    app_protocol_parse(rx->data, rx->len);
    /* 回收槽位：此后蓝牙线程可以复用这一格 */
    rx->used = 0;

    /* 指令执行完，延时存盘 */
    os_taskq_post("msg_task", 1, MSG_USER_SAVE_INFO);
}
