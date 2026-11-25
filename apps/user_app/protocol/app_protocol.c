#include "system/includes.h"
#include "app_protocol.h"
#include "app_protocol_handler.h"
#include "led_strip_sys.h"
#include "one_wire.h"
#include "user_ble_notify.h"

/*
    app 协议层：帧的组包/发送、指令表匹配与分发。

    收方向（app -> 设备）：
    ┌─ 蓝牙协议栈线程 ──────────────────────────────────────────┐
    │ multi_att_write_callback()                                │
    │   -> app_protocol_from_ble(buf, len)                      │
    │        只 memcpy 一次到静态槽位，再把槽位指针 post 给       │
    │        msg_task（MSG_APP_PROTOCOL_RX，msg[2] = 指针）       │
    └───────────────────────────────────────────────────────────┘
    ┌─ msg_task（用户消息线程）──────────────────────────────────┐
    │  app_protocol_rx_handle(slot)                             │
    │    -> app_protocol_parse(frame, len)                      │
    │         -> app_cmd_*()   （在 app_protocol_handler.c 里）  │
    │    -> 回收槽位（used = 0）+ 投递 MSG_USER_SAVE_INFO        │
    └───────────────────────────────────────────────────────────┘

    发方向（设备 -> app）：
      app_report_*() 组帧 -> user_ble_notify_obj.param_put() 入队
      -> usr_ble_task 里的 param_handle() 真正通过 notify 发出。
      上报可以在任意线程调用，param_put 内部只操作发送缓冲。

    帧格式见 app_protocol.h 的“帧格式”注释：
      01 E9 00 + 指令 ID（2 或 3 字节）+ 参数
*/

/****************************************************************** 指令 ID */
/*
    指令 ID 是前缀后面的 1 ~ 3 个字节。用数组描述是因为长度不统一：
      - 2 字节 ID：绝大多数指令，如 01 01、04 02、2F 06；
      - 3 字节 ID：只有静态 RGB 的 04 01 1E（第三个字节 0x1E 属于 ID，不是参数）。

    这里的 app_id_*[] 同时被两个方向使用：
      - 组包上报：app_frame_send() 的 id 参数；
      - 收包匹配：本文件后半段的 app_cmd_table[]。
    有的 ID 只用于上报，例如 04 08（灯珠数量）、07 01（设备信息），
    收包匹配表里没有它们，app 下发也不会命中。
*/

/* ---- 01 xx：总控类 ---- */

/* 01 01：总开关，参数 1 字节，0x01 开、其它值（app 下发 0x02）关 */
static const u8 app_id_switch[] = {0x01, 0x01};
/* 01 02：选择要控制的灯，参数 2 字节：灯索引 + 总灯数 */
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

/*
    设备信息帧（07 01）的参数：byte0 固定 0x01；byte1 是灯具类型。
    这里固定上报 RGBW，与旧版 app 的约定保持一致（app 靠它决定 UI 显示几路通道）。
*/
/* 灯具类型：RGBW（上报设备信息用，与旧协议保持一致） */
#define APP_LED_TYPE_RGBW 0x02
/* 灯珠长度上报用 */
/* 灯珠数量是 16 位，按大端拆成高、低两个字节上报（当前 4 颗，高字节恒为 0） */
#define APP_LED_NUM_HI(v) ((u8)((v) >> 8))
#define APP_LED_NUM_LO(v) ((u8)((v) & 0xFF))

/****************************************************************** 组包发送 */
/**
 * @brief 组一帧数据并入队（由 ble 线程真正发出）
 *
 * @param id      指令 ID 数组（app_id_*），实际长度 2 或 3
 * @param id_len  指令 ID 的字节数
 * @param value   参数首地址（val_len 为 0 时可为 NULL）
 * @param val_len 参数字节数
 * @return 无
 *
 * @note 帧结构：[01 E9 00] + [id...] + [value...]
 *       总长度超过 APP_FRAME_MAX_LEN（20 字节）时整帧丢弃，不做截断
 *       —— 截断会产生 app 无法解析的残帧。
 *
 * @note 副作用：只把帧拷进 user_ble_notify 的发送队列，不会立即发出；
 *       真正的 notify 由 usr_ble_task 的 param_handle() 完成。
 *       队列满时 param_put 内部会覆盖最旧的一帧（有意丢帧，不阻塞生产者），
 *       本函数不感知。
 *
 * @note 线程：任意线程可调用（param_put 只是往发送缓冲里写）。
 */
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

/**
 * @brief 组一帧“只有一个 u8 参数”的上报并入队
 *
 * @param id      指令 ID 数组
 * @param id_len  指令 ID 字节数
 * @param value   参数值（1 字节，按值传递，地址在栈上，调用内即用完）
 * @return 无
 *
 * @note 副作用：同 app_frame_send()，只入队不直接发送。
 * @note 线程：任意线程可调用。
 */
/* 上报 1 字节的值 */
static void app_frame_send_u8(const u8 *id, u8 id_len, u8 value)
{
    app_frame_send(id, id_len, &value, 1);
}

/****************************************************************** 上报实现 */
/**
 * @brief 上报总开关状态（01 01）
 *
 * @return 无
 * @note 参数取 led_state.on_off：1 开 / 0 关。
 * @note 副作用：入队 1 帧，由 usr_ble_task 发出。
 * @note 线程：msg_task / led_task（只入队，不碰状态）。
 */
void app_report_switch(void)
{
    /* 参数 1 字节：总开关状态（DEVICE_ON = 1 / DEVICE_OFF = 0） */
    app_frame_send_u8(app_id_switch, ARRAY_SIZE(app_id_switch),
                      led_state.on_off);
}

/*
    app_read_light()：把“当前控制的灯”换算成 led_state.rgb[] 的合法下标。

    - 0 ~ 3：直接返回，取对应灯的状态；
    - LED_LIGHT_ALL（0xFF）：返回 0。广播设置时所有目标灯写入的是同一个值，
      所以回 0xFF 时取任意一颗都一样；
    - 上报时用 0xFF 表示“所有灯都是这个值”，由 app 更新全部灯的 UI；
    - 连接后 / 收到 01 03 的整包上报仍然逐颗 0 ~ 3（见 app_report_all），
      因为各灯状态可能不同，不能用 0xFF 合并。

    注意：本函数不做越界判断，调用方 app_report_xxx() 还要再判一次
    idx >= LED_LIGHT_NUM 才继续，非法的 light（如 0x10）不会被上报。
*/
/* 读取参数时用的灯号：LED_LIGHT_ALL 取第 1 颗。
   广播设置时所有目标灯写入的是同一个值，所以回 0xFF 时取任意一颗都相同；
   0xFF 表示"所有灯都是这个值"，由 app 更新全部灯的 UI。
   连接后/收到 01 03 的整包上报仍逐颗 0~3，因为各灯状态可能不同。 */
static u8 app_read_light(u8 light)
{
    return (light == LED_LIGHT_ALL) ? 0 : light;
}

/**
 * @brief 上报“灯索引 + 总灯数”（01 02），作为后续数据帧的寻址前导
 *
 * @param light 灯索引：0 ~ 3，或 LED_LIGHT_ALL（0xFF 表示全部灯）
 * @return 无
 *
 * @note 这是“前导帧”：app 收到 01 02 后，会把紧跟其后的亮度/模式/速度/颜色帧
 *       记到这个索引（或全部灯）名下。所以任何带灯号的上报都必须先发它。
 * @note 总灯数取 led_state.light_num（app 通过 01 02 下发的值）；
 *       为 0（app 还没下发过）时退回编译期的 LED_LIGHT_NUM，保证 app 能画出 UI。
 * @note 副作用：入队 1 帧。
 * @note 线程：msg_task / led_task（只入队）。
 */
/* 灯索引 + 总灯数：告诉 app 后面的数据属于哪颗灯（或 0xFF 表示全部） */
static void app_report_light_target(u8 light)
{
    u8 buf[2];

    /* buf[0] = 灯索引（0xFF 表示全部）；buf[1] = 总灯数 */
    buf[0] = light;
    buf[1] = (led_state.light_num > 0) ? led_state.light_num : LED_LIGHT_NUM;
    app_frame_send(app_id_light_target, ARRAY_SIZE(app_id_light_target), buf,
                   2);
}

/**
 * @brief 上报某一颗灯（或全部灯）的亮度（04 03）
 *
 * @param light 灯索引 0 ~ 3，或 LED_LIGHT_ALL（0xFF）
 * @return 无
 *
 * @note 先发 01 02 前导，再发亮度值（0 ~ 100），顺序不能颠倒。
 * @note light 换算后越界（idx >= LED_LIGHT_NUM）时不发任何帧，连前导也不发，
 *       避免 app 把后面的数据记到一个不存在的灯上。
 * @note 副作用：入队 1 ~ 2 帧。
 * @note 线程：msg_task / led_task（只入队）。
 */
void app_report_brightness(u8 light)
{
    u8 idx = app_read_light(light);

    /* 非法灯号：直接不上报 */
    if (idx >= LED_LIGHT_NUM) {
        return;
    }

    /* 先上报灯索引，告诉 app 后面的亮度属于哪颗灯 */
    app_report_light_target(light);
    app_frame_send_u8(app_id_brightness, ARRAY_SIZE(app_id_brightness),
                      led_state.rgb[idx].brightness);
}

/**
 * @brief 上报某一颗灯（或全部灯）的速度（04 04）
 *
 * @param light 灯索引 0 ~ 3，或 LED_LIGHT_ALL（0xFF）
 * @return 无
 *
 * @note 顺序：01 02 前导 -> 04 04 速度值（0 ~ 100）。
 * @note 越界灯号不上报。
 * @note 副作用：入队 1 ~ 2 帧。
 * @note 线程：msg_task / led_task（只入队）。
 */
void app_report_speed(u8 light)
{
    u8 idx = app_read_light(light);

    /* 非法灯号：直接不上报 */
    if (idx >= LED_LIGHT_NUM) {
        return;
    }

    app_report_light_target(light);
    app_frame_send_u8(app_id_speed, ARRAY_SIZE(app_id_speed),
                      led_state.rgb[idx].speed);
}

/**
 * @brief 上报某一颗灯（或全部灯）的模式（04 02）
 *
 * @param light 灯索引 0 ~ 3，或 LED_LIGHT_ALL（0xFF）
 * @return 无
 *
 * @note 内部模式要用 led_get_app_mode() 转回 app 协议的模式号再发：
 *       0 ~ 6 静态色、0x07 ~ 0x20 动态模式、0xFE 自定义静态色。
 * @note 顺序：01 02 前导 -> 04 02 模式号。
 * @note 越界灯号不上报。
 * @note 副作用：入队 1 ~ 2 帧。
 * @note 线程：msg_task / led_task（只入队）。
 */
void app_report_mode(u8 light)
{
    u8 idx = app_read_light(light);

    /* 非法灯号：直接不上报 */
    if (idx >= LED_LIGHT_NUM) {
        return;
    }

    app_report_light_target(light);
    app_frame_send_u8(app_id_mode, ARRAY_SIZE(app_id_mode),
                      led_get_app_mode(idx));
}

/**
 * @brief 上报某一颗灯（或全部灯）当前的静态颜色（04 01 1E）
 *
 * @param light 灯索引 0 ~ 3，或 LED_LIGHT_ALL（0xFF）
 * @return 无
 *
 * @note 顺序：01 02 前导 -> 04 01 1E + R G B（3 字节）。
 * @note 只上报 RGB 三个分量（W 通道不上报，app 侧按 RGBW 的 RGB 部分显示）。
 * @note 越界灯号不上报。
 * @note 副作用：入队 1 ~ 2 帧。
 * @note 线程：msg_task / led_task（只入队）。
 */
void app_report_rgb_value(u8 light)
{
    u8 buf[3];
    u8 idx = app_read_light(light);

    /* 非法灯号：直接不上报 */
    if (idx >= LED_LIGHT_NUM) {
        return;
    }

    /* 取当前静态色（内部按 RGBW 存储，这里只取 RGB） */
    led_get_static_rgb(idx, &buf[0], &buf[1], &buf[2]);

    app_report_light_target(light);
    app_frame_send(app_id_static_rgb, ARRAY_SIZE(app_id_static_rgb), buf, 3);
}

/**
 * @brief 上报设备信息（07 01）：固定 0x01 + 灯具类型 RGBW
 *
 * @return 无
 * @note 参数 2 字节：buf[0] 固定 0x01（字段标识），buf[1] = APP_LED_TYPE_RGBW。
 * @note 副作用：入队 1 帧。
 * @note 线程：msg_task / led_task（只入队）。
 */
void app_report_device_info(void)
{
    u8 buf[2];

    /* buf[0] 固定字段标识 0x01；buf[1] 灯具类型 */
    buf[0] = 0x01;              // 灯具类型
    buf[1] = APP_LED_TYPE_RGBW; // RGBW（与旧协议保持一致）
    app_frame_send(app_id_device_info, ARRAY_SIZE(app_id_device_info), buf, 2);
}

/**
 * @brief 上报 RGB 灯珠数量（04 08），参数为 16 位大端（高字节 + 低字节）
 *
 * @return 无
 * @note 数量取编译期常量 RGB_LIGHT_NUM（4 颗），当前高字节恒为 0。
 * @note 只在上报方向使用，app 下发该 ID 不会命中指令表。
 * @note 副作用：入队 1 帧。
 * @note 线程：msg_task / led_task（只入队）。
 */
/* 上报 RGB 灯珠数量 */
static void app_report_led_num(void)
{
    u8 buf[2];
    u16 num = RGB_LIGHT_NUM;

    /* 16 位数量拆成高、低两个字节（大端） */
    buf[0] = APP_LED_NUM_HI(num);
    buf[1] = APP_LED_NUM_LO(num);
    app_frame_send(app_id_led_num, ARRAY_SIZE(app_id_led_num), buf, 2);
}

/**
 * @brief 上报声控灵敏度（2F 05）
 *
 * @return 无
 * @note 参数取 led_state.music.sensitivity（0 ~ 100）。
 *       注意 led_music_set_sensitivity() 会同时写 music / meteor / motor 三处灵敏度，
 *       所以上报一份即可代表全部。
 * @note 副作用：入队 1 帧。
 * @note 线程：msg_task / led_task（只入队）。
 */
void app_report_sensitivity(void)
{
    app_frame_send_u8(app_id_sensitivity, ARRAY_SIZE(app_id_sensitivity),
                      led_state.music.sensitivity);
}

/**
 * @brief 上报当前麦克风类型（06 07）
 *
 * @return 无
 * @note 参数取 led_state.music.mic_type：0 手机麦（PHONE_MIC）/ 1 外麦（EXTERIOR_MIC）。
 * @note 副作用：入队 1 帧。
 * @note 线程：msg_task / led_task（只入队）。
 */
void app_report_mic_type(void)
{
    app_frame_send_u8(app_id_mic_type, ARRAY_SIZE(app_id_mic_type),
                      led_state.music.mic_type);
}

/**
 * @brief 上报当前声控/音乐模式（06 06）
 *
 * @return 无
 * @note 参数取 led_state.music.mode（0 ~ 3）。
 * @note 副作用：入队 1 帧。
 * @note 线程：msg_task / led_task（只入队）。
 */
void app_report_music_mode(void)
{
    app_frame_send_u8(app_id_music_mode, ARRAY_SIZE(app_id_music_mode),
                      led_state.music.mode);
}

/**
 * @brief 上报流星灯开关（2F 02）
 *
 * @return 无
 * @note 内部状态与 app 取值不同，需要转换：DEVICE_ON -> 1（开），
 *       其它（DEVICE_OFF）-> 2（关）。app 侧约定 1 开、2 关。
 * @note 副作用：入队 1 帧。
 * @note 线程：msg_task / led_task（只入队）。
 */
void app_report_meteor_switch(void)
{
    /* app 侧：1 开启，2 关闭 */
    app_frame_send_u8(app_id_meteor_switch, ARRAY_SIZE(app_id_meteor_switch),
                      (led_state.meteor.on_off == DEVICE_ON) ? 1 : 2);
}

/**
 * @brief 上报流星灯速度（2F 01）
 *
 * @return 无
 * @note 参数取 led_state.meteor.speed（0 ~ 100，100 最快）。
 * @note 副作用：入队 1 帧。
 * @note 线程：msg_task / led_task（只入队）。
 */
void app_report_meteor_speed(void)
{
    app_frame_send_u8(app_id_meteor_speed, ARRAY_SIZE(app_id_meteor_speed),
                      led_state.meteor.speed);
}

/**
 * @brief 上报流星灯播放周期（2F 03）
 *
 * @return 无
 * @note 参数取 led_state.meteor.period（单位秒，2 ~ 20）。
 * @note 副作用：入队 1 帧。
 * @note 线程：msg_task / led_task（只入队）。
 */
void app_report_meteor_period(void)
{
    app_frame_send_u8(app_id_meteor_period, ARRAY_SIZE(app_id_meteor_period),
                      led_state.meteor.period);
}

/**
 * @brief 上报流星灯模式（2F 00）
 *
 * @return 无
 * @note 参数取 led_state.meteor.mode（1 ~ 16），内部枚举值就是 app 协议的模式号，
 *       这里强转成 u8 直接发出。
 * @note 副作用：入队 1 帧。
 * @note 线程：msg_task / led_task（只入队）。
 */
void app_report_meteor_mode(void)
{
    app_frame_send_u8(app_id_meteor_mode, ARRAY_SIZE(app_id_meteor_mode),
                      (u8)led_state.meteor.mode);
}

/**
 * @brief 上报电机模式（2F 06）
 *
 * @return 无
 * @note 参数取 motor_state.mode（MOTOR_MODE_*）。
 * @note 副作用：入队 1 帧。
 * @note 线程：msg_task / led_task（只入队，电机状态由 msg_task 修改）。
 */
void app_report_motor_mode(void)
{
    app_frame_send_u8(app_id_motor_mode, ARRAY_SIZE(app_id_motor_mode),
                      motor_state.mode);
}

/**
 * @brief 上报电机转速（2F 07）
 *
 * @return 无
 * @note 注意：上报的是 motor_state.period（实际转速值，8/13/18/21/26/35），
 *       不是 speed_index 索引 —— app 下发和回收的都是转速值本身。
 * @note 副作用：入队 1 帧。
 * @note 线程：msg_task / led_task（只入队）。
 */
void app_report_motor_speed(void)
{
    app_frame_send_u8(app_id_motor_speed, ARRAY_SIZE(app_id_motor_speed),
                      motor_state.period);
}

/**
 * @brief 上报全部状态（app 连接建立 / 收到 01 03 时调用）
 *
 * @return 无
 *
 * @note 顺序：设备信息 -> 灯珠数量 -> 总开关 -> 每颗 RGB 灯（灯索引 + 亮度 +
 *       模式 + 速度）-> 流星灯（开关/速度/模式/周期）-> 灵敏度 -> 麦克风类型 ->
 *       声控模式 -> 电机模式 -> 电机转速。
 *       这个顺序与 app 的解析状态机对应：先拿到灯具类型和总灯数，才能正确
 *       渲染后面的逐颗灯数据。
 *
 * @note 逐颗上报用的是 0 ~ 3 的具体索引，不使用 0xFF 广播索引：
 *       连接时各灯状态可能不同，必须一颗一颗给。
 *
 * @note 帧数估算：设备信息 2 + 总开关 1 + 4 颗 x 4 + 流星灯 4 + 其余 5 = 28 帧，
 *       user_ble_notify 的发送缓冲是 40 帧，留有余量，正常不会挤掉。
 *
 * @note 副作用：连续入队约 28 帧（不阻塞，不等待发送完成）。
 * @note 线程：msg_task（MSG_APP_CONNECTED）、以及 01 03 的处理函数。
 */
void app_report_all(void)
{
    u8 i;

    /* 先上报设备信息（灯具类型）和灯珠数量，app 靠这两帧确定 UI 规模 */
    app_report_device_info();
    app_report_led_num();
    app_report_switch();

    /* 每颗 RGB 灯：灯索引 -> 亮度 -> 模式 -> 速度 */
    for (i = 0; i < LED_LIGHT_NUM; i++) {
        /* 先给本颗灯的索引，后面三帧都归属这颗灯 */
        app_report_light_target(i);
        app_frame_send_u8(app_id_brightness, ARRAY_SIZE(app_id_brightness),
                          led_state.rgb[i].brightness);
        app_frame_send_u8(app_id_mode, ARRAY_SIZE(app_id_mode),
                          led_get_app_mode(i));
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

/****************************************************************** 指令表 */
/*
    指令表项说明（app_protocol_parse 按本表顺序逐条匹配）：

      id        指令 ID 数组，长度见 id_len（2 或 3 字节）
      id_len    ID 字节数
      min_len   整帧最小长度（含 3 字节前缀），不足则跳过本项
      has_range 是否检查第 1 个参数（frame[3 + id_len]）的范围
      val_min   参数最小值（has_range 为真时有效）
      val_max   参数最大值（has_range 为真时有效）
      handler   匹配成功后的处理函数（app_protocol_handler.c）

    匹配顺序规则：
      - 逐字节 memcmp，ID 长度不同自然不会误命中（2 字节 vs 3 字节）；
      - 命中一条就执行并 return，一帧只执行一条指令；
      - len 不足某一条的 min_len 时只是“跳过这一条”，继续看后面的，
        不整体丢弃帧（例如 01 02 与 01 03 前缀相同、长度不同）；
      - 参数范围不在这里校验的指令（has_range = 0），由 app_cmd_* 或下游
        led_set_*() / led_meteor_set_*() 自己夹取或忽略。
*/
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
    /* {ID, ID 长度, 最小帧长, 是否查范围, 最小值, 最大值, 处理函数} */
    // 选择要控制的灯：01 02 灯索引 总灯数
    /* min_len = 3 + 4 = 7：前缀 3 + ID 2 + 参数 2，参数不在这里查范围 */
    {app_id_light_target, 2, APP_FRAME_PREFIX_LEN + 4, 0, 0, 0,
     app_cmd_light_target},
    // 与 app 同步全部状态
    /* min_len = 3 + 2 = 5：只有前缀 + ID，无参数；处理函数回一包全量上报 */
    {app_id_sync_all, 2, APP_FRAME_PREFIX_LEN + 2, 0, 0, 0, app_cmd_sync_all},
    // 总开关
    /* min_len = 3 + 3 = 6：前缀 3 + ID 2 + 参数 1 */
    {app_id_switch, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0, app_cmd_switch},

    // 静态 RGB 颜色
    /* min_len = 3 + 6 = 9：前缀 3 + ID 3（04 01 1E）+ 参数 3（R G B） */
    {app_id_static_rgb, 3, APP_FRAME_PREFIX_LEN + 6, 0, 0, 0,
     app_cmd_static_rgb},
    // 模式：0 ~ 6 静态色，0x07 ~ 0x20 动态模式
    /* 这里做参数范围校验：只放行 0 ~ 0x20；0xFE 自定义静态色会被过滤，改走 04 01 1E */
    {app_id_mode, 2, APP_FRAME_PREFIX_LEN + 3, 1, 0, 0x20, app_cmd_mode},
    /* 亮度：范围在下游 led_set_brightness() 夹到 0 ~ 100 */
    {app_id_brightness, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0,
     app_cmd_brightness},
    /* 速度：范围在下游 led_set_speed() 夹到 0 ~ 100 */
    {app_id_speed, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0, app_cmd_speed},
    /* 白光：百分比，范围在下游 led_set_white() 处理 */
    {app_id_white, 2, APP_FRAME_PREFIX_LEN + 3, 0, 0, 0, app_cmd_white},

    // 手机麦律动颜色 / 声控模式 / 麦克风类型
    /* min_len = 3 + 5 = 8：前缀 3 + ID 2 + 参数 3（R G B） */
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

/**
 * @brief 解析一帧 app 指令并分发到对应的 app_cmd_*()
 *
 * @param frame 帧首地址（带 01 E9 00 前缀；也兼容 4 字节 01 02 索引 总灯数）
 * @param len   帧长度（字节）
 * @return 无
 *
 * @note 处理顺序（先便宜校验、后逐条匹配）：
 *       1. 空指针保护；
 *       2. 兼容 4 字节短帧 01 02 灯索引 总灯数（不带 01 E9 00 前缀的写法）；
 *       3. 最小长度 + 前缀校验；
 *       4. 按 app_cmd_table[] 顺序比对 ID（含可选参数范围），命中即执行并返回。
 *
 * @note 任何一步不通过都静默丢弃：不回错误帧、不重传，
 *       避免把蓝牙链路拖进重传/断连。
 *
 * @note 副作用：间接改变灯效/电机状态，并可能通过 app_cmd_* 触发上报；
 *       本函数自身不投递消息。
 *
 * @note 线程：msg_task（由 app_protocol_rx_handle 调用），
 *       因此 handler 里可以安全地操作 led_state / motor_state。
 */
void app_protocol_parse(const u8 *frame, u16 len)
{
    const app_cmd_item_t *item;
    u8 i;

    /* 1. 空指针保护 */
    if (!frame) {
        return;
    }

    /* 兼容不带前缀的 4 字节形式： 01 02 灯索引 总灯数 */
    /* 2. 兼容分支必须放在前缀校验之前，否则这种短帧会被前缀检查丢掉。
          它只设置“当前控制哪颗灯”，不做别的，直接返回。 */
    if (len == 4 && frame[0] == 0x01 && frame[1] == 0x02) {
        led_set_light_target(frame[2], frame[3]);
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
/*
    蓝牙线程只负责把数据拷到一个静态槽位里，然后把槽位指针投递给 msg_task，
    真正的解析和执行都在 msg_task 里做，避免阻塞蓝牙线程。

    槽位用指针投递，只有一次拷贝（协议栈的 buffer 在回调返回后就失效了）。
*/
/*
    为什么不能在蓝牙线程做业务？
      - 蓝牙协议栈线程还要处理连接事件和收发确认，任何耗时操作都会导致
        延迟上升甚至断连；
      - led_state / WS2812 段参数只允许在 msg_task、led_task 里修改，
        在蓝牙线程直接改会与灯效线程并发；
      - 电机单线发送（motor_send_data）、写 flash 存盘都必须回到消息线程串行执行，
        所以这里只做“拷贝 + 投递”。

    槽位机制（4 个静态槽位）：
      - used = 1 表示已投递、msg_task 还没处理完；
      - 蓝牙线程只找 used == 0 的空槽位，找不到就丢弃本条
        （宁可丢一帧，也不能在回调里等）；
      - 先置 used = 1 占位，再 memcpy，防止 msg_task 还没取走就被下一次写入覆盖；
      - os_taskq_post 失败时立刻把 used 清回 0 归还槽位；
      - 成功投递的槽位由 app_protocol_rx_handle() 在处理完指令后回收。
*/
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

/**
 * @brief 蓝牙线程收包入口：一次拷贝 + 指针投递 + 槽位回收/丢弃
 *
 * @param buf 协议栈接收缓冲首地址（回调返回后即失效，必须在本函数内拷完）
 * @param len 本次写入的字节数；为 0 或超过 APP_RX_FRAME_MAX_LEN 时直接丢弃
 * @return 无
 *
 * @note 完整流程：
 *       1) 参数校验（空指针 / 长度 0 / 超长）；
 *       2) 遍历 app_rx_slot[] 找一个 used == 0 的空槽位；
 *       3) 先 used = 1 占位，再 memcpy —— 全程只拷这一次；
 *       4) 把 &app_rx_slot[i] 作为 msg[2] 投递给 msg_task；
 *       5) 投递失败（os_taskq_post 返回非 0）立即把 used 清 0，归还槽位；
 *          投递成功则由 app_protocol_rx_handle() 处理完后回收；
 *       6) 4 个槽位全被占用时丢弃本条（说明 msg_task 处理不过来）。
 *
 * @note 为什么用“指针投递”而不是把帧塞进消息：
 *       消息队列只能带少量整型参数，指针投递省掉第二次拷贝；
 *       代价是指针指向静态槽位，所以必须用 used 做生命周期管理，
 *       并且只能有一个消费者（msg_task）。
 *
 * @note 副作用：不改任何灯效/业务状态，不上报，不阻塞。
 * @note 线程：蓝牙协议栈线程（multi_att_write_callback 里调用）。
 */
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

/**
 * @brief msg_task 里处理一个已投递的槽位
 *
 * @param slot app_protocol_from_ble() 投递过来的槽位指针；为空直接返回
 * @return 无
 *
 * @note 流程：解析并执行指令 -> 回收槽位（used = 0）-> 投递 MSG_USER_SAVE_INFO。
 *       used 必须等 app_protocol_parse() 返回后才清 0，
 *       否则蓝牙线程可能在解析过程中复用该槽位、覆盖正在读的数据。
 *
 * @note 副作用：
 *       - 通过 app_cmd_*() 改灯效/电机状态，可能触发上报帧入队；
 *       - 投递 MSG_USER_SAVE_INFO，由消息线程延时合并后写 flash。
 *
 * @note 线程：msg_task（用户消息线程），从 os_taskq_pend 收到
 *       MSG_APP_PROTOCOL_RX 时调用。
 */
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
