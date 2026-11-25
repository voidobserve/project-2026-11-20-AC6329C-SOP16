#include "system/includes.h"
#include "app_protocol.h"
#include "app_protocol_handler.h"
#include "led_strip_sys.h"
#include "one_wire.h"

/*
    app 指令处理函数实现。

    调用链：蓝牙线程 app_protocol_from_ble() -> msg_task app_protocol_rx_handle()
            -> app_protocol_parse() -> 本文件的 app_cmd_*()
    所以这些函数全部运行在 msg_task（用户消息线程），可以安全读写
    led_state / motor_state，并可通过 app_report_*() 入队上报。

    参数位置约定（前缀 01 E9 00 固定占 frame[0..2]，指令 ID 从 frame[3] 开始）：
      - 2 字节 ID 的指令：第 1 个参数在 frame[5]，如 01 01 01
      - 3 字节 ID 的指令：第 1 个参数在 frame[6]，如 04 01 1E R G B
    帧长和参数范围主要由 app_protocol.c 的 app_cmd_table[] 校验；
    本文件里个别函数仍保留长度判断，属于二次防御（防止被别处直接调用）。

    共同的边界策略：
      - 灯关（led_get_on_off() == DEVICE_OFF）时，绝大多数"灯效类"指令直接忽略，
        避免关灯状态下把参数写脏、或让 app 以为已经生效；
      - 处理完都会把"实际生效值"上报一次，app 因此能自动纠正非法/被截断的值。
*/

/****************************************************************** 指令处理 */
/* 一次下发指令作用的灯：app 通过 01 02 指令指定 */
/**
 * @brief 取当前指令要作用的灯
 *
 * @return 灯索引：0 ~ 3，或 LED_LIGHT_ALL（0xFF，表示全部灯）
 *
 * @note 值来自 led_state.active_light，由 01 02 指令（led_set_light_target）
 *       或遥控器按键更新；本函数只读不写。
 * @note 线程：msg_task（只在本文件内被调用）。
 */
static u8 app_cmd_light(void)
{
    return led_state.active_light;
}

/**
 * @brief 选择要控制的灯（01 02）
 *
 * @param frame 完整帧：01 E9 00 01 02 灯索引 总灯数
 * @param len   整帧长度；小于 3 + 4 = 7 字节时视为非法帧
 * @return 无
 *
 * @note 参数：frame[5] = 灯索引（0 ~ 3，0xFF 表示全部），
 *             frame[6] = 总灯数（app 侧一共有几颗灯，仅用于上报）。
 * @note 下游 led_set_light_target() 会再校验：总灯数必须在 1 ~ LED_LIGHT_NUM
 *       才更新 light_num；灯索引必须是 0xFF 或 < LED_LIGHT_NUM 才更新 active_light。
 *       非法组合被静默忽略（保持原来的目标灯）。
 * @note 副作用：只改 led_state.active_light / light_num，不上报、不入队。
 * @note 线程：msg_task。
 */
void app_cmd_light_target(const u8 *frame, u16 len)
{
    /* 二次防御：帧长不够 7 字节（前缀 3 + ID 2 + 参数 2）直接返回 */
    if (len < (APP_FRAME_PREFIX_LEN + 4)) {
        return;
    }
    /* 参数 2 字节：灯索引 + 总灯数 */
    led_set_light_target(frame[5], frame[6]);
}

/**
 * @brief app 请求同步全部状态（01 03）
 *
 * @param frame 完整帧；本指令没有参数，frame 内容不使用
 * @param len   整帧长度（最小 5 字节，由指令表保证）
 * @return 无
 *
 * @note 效果等于把连接时的那一包完整上报再发一次：设备信息、灯珠数量、
 *       总开关、逐颗灯的亮度/模式/速度，以及流星灯、灵敏度、麦克风类型、
 *       声控模式、电机模式与转速（约 28 帧）。
 * @note 副作用：连续入队约 28 帧上报；不改变任何灯效状态，也不判总开关。
 * @note 线程：msg_task。
 */
void app_cmd_sync_all(const u8 *frame, u16 len)
{
    app_report_all();
}

/**
 * @brief 总开关（01 01）
 *
 * @param frame 完整帧：01 E9 00 01 01 X
 * @param len   整帧长度（最小 6 字节，由指令表保证）
 * @return 无
 *
 * @note 参数：frame[5]，只有 0x01 表示开，其余值（app 下发 0x02）都按关处理。
 * @note 关灯会联动：led_power_off() 内部停止电机并请求输出一帧全黑
 *       （不改 meteor.on_off，流星灯开关状态保留）；开灯会恢复灯效，
 *       并在关机前电机是开着的情况下恢复电机（见 led_strip_sys.c）。
 * @note 副作用：入队 4 帧上报 —— 总开关、流星灯开关、电机模式、电机转速。
 *       为什么一起报：关灯会连带改变流星灯与电机，app 的 UI 需要同步。
 * @note 线程：msg_task。
 */
void app_cmd_switch(const u8 *frame, u16 len)
{
    /* 只有 0x01 是开；app 用 0x02 表示关，其它值也按关处理 */
    led_power_switch((frame[5] == 0x01) ? DEVICE_ON : DEVICE_OFF);

    /* 总开关联动流星灯和电机，把联动后的实际状态一并上报 */
    app_report_switch();
    app_report_meteor_switch();
    app_report_motor_mode();
    app_report_motor_speed();
}

/**
 * @brief 设置自定义静态 RGB 颜色（04 01 1E）
 *
 * @param frame 完整帧：01 E9 00 04 01 1E R G B
 * @param len   整帧长度；小于 3 + 6 = 9 字节时视为非法帧
 * @return 无
 *
 * @note 参数：frame[6] = R，frame[7] = G，frame[8] = B。
 *       注意 ID 是 3 字节（04 01 1E），所以第 1 个参数在 frame[6] 而不是 frame[5]。
 * @note W 通道固定写 0：这条指令只表达 RGB，纯白请用 04 06（白光）指令。
 * @note 边界：灯关时直接忽略（不写状态、不上报）。
 * @note 副作用：把当前受控灯切成自定义静态色，并上报 01 02 前导 + 04 01 1E 颜色。
 * @note 线程：msg_task。
 */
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
    led_set_static_raw(app_cmd_light(), frame[6], frame[7], frame[8], 0);
    app_report_rgb_value(app_cmd_light());
}

/**
 * @brief 设置模式（04 02）
 *
 * @param frame 完整帧：01 E9 00 04 02 M
 * @param len   整帧长度（最小 6 字节，由指令表保证）
 * @return 无
 *
 * @note 参数：frame[5] = 模式号。协议层已限制在 0 ~ 0x20：
 *       0 ~ 6 命名静态色，0x07 ~ 0x20 动态模式。
 *       注意 0xFE（自定义静态色）不在指令表范围内，会被协议层过滤，
 *       自定义颜色请走 04 01 1E。
 * @note 边界：灯关时忽略；模式号非法时 led_set_mode() 内部直接返回，
 *       随后上报的是"实际生效"的模式，app 会自动纠正。
 * @note 副作用：切到 LED_WORK_MODE_RGB（退出声控），改当前受控灯模式，
 *       并上报 01 02 前导 + 04 02 模式号。
 * @note 线程：msg_task。
 */
void app_cmd_mode(const u8 *frame, u16 len)
{
    /* 灯关时忽略 */
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    /* 参数：模式号（0 ~ 6 静态色，0x07 ~ 0x20 动态模式） */
    led_set_mode(app_cmd_light(), frame[5]);
    app_report_mode(app_cmd_light());
}

/**
 * @brief 设置亮度（04 03）
 *
 * @param frame 完整帧：01 E9 00 04 03 B
 * @param len   整帧长度（最小 6 字节，由指令表保证）
 * @return 无
 *
 * @note 参数：frame[5] = 亮度 0 ~ 100；超过 100 由 led_set_brightness() 夹到 100。
 * @note 边界：灯关时忽略。
 * @note 副作用：改当前受控灯亮度（只影响输出层缩放，不重跑动画），
 *       并上报 01 02 前导 + 04 03 亮度。
 * @note 线程：msg_task。
 */
void app_cmd_brightness(const u8 *frame, u16 len)
{
    /* 灯关时忽略 */
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    /* 参数：亮度 0 ~ 100 */
    led_set_brightness(app_cmd_light(), frame[5]);
    app_report_brightness(app_cmd_light());
}

/**
 * @brief 设置速度（04 04）
 *
 * @param frame 完整帧：01 E9 00 04 04 S
 * @param len   整帧长度（最小 6 字节，由指令表保证）
 * @return 无
 *
 * @note 参数：frame[5] = 速度 0 ~ 100（100 最快）；超过 100 由 led_set_speed() 截断。
 * @note 边界：灯关时忽略。
 * @note 副作用：改当前受控灯速度（只在 LED_WORK_MODE_RGB 下重配动画），
 *       并上报 01 02 前导 + 04 04 速度。
 * @note 线程：msg_task。
 */
void app_cmd_speed(const u8 *frame, u16 len)
{
    /* 灯关时忽略 */
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    /* 参数：速度 0 ~ 100 */
    led_set_speed(app_cmd_light(), frame[5]);
    app_report_speed(app_cmd_light());
}

/**
 * @brief 设置白光亮度（04 06）
 *
 * @param frame 完整帧：01 E9 00 04 06 P
 * @param len   整帧长度（最小 6 字节，由指令表保证）
 * @return 无
 *
 * @note 参数：frame[5] = 百分比 0 ~ 100；led_set_white() 内部换算成
 *       W = percent * 255 / 100，R/G/B 写 0。
 * @note 边界：灯关时忽略。
 * @note 副作用：把当前受控灯切成自定义静态色（只有 W 通道），
 *       并上报 01 02 前导 + 04 01 1E 颜色（此时 RGB 为 0,0,0）。
 *       为什么上报颜色而不是白光值：app 侧统一用"静态色"表示结果，
 *       它看到 0xFE 自定义静态色 + 0,0,0 就知道当前是纯白。
 * @note 线程：msg_task。
 */
void app_cmd_white(const u8 *frame, u16 len)
{
    /* 灯关时忽略 */
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    /* 参数：白光百分比 0 ~ 100 */
    led_set_white(app_cmd_light(), frame[5]);
    app_report_rgb_value(app_cmd_light());
}

/**
 * @brief 手机麦克风律动颜色（06 04）
 *
 * @param frame 完整帧：01 E9 00 06 04 R G B
 * @param len   整帧长度；小于 3 + 5 = 8 字节时视为非法帧
 * @return 无
 *
 * @note 参数：frame[5] = R，frame[6] = G，frame[7] = B。
 * @note 边界（三重过滤）：
 *       1) 帧长不足直接返回；
 *       2) 灯关时忽略；
 *       3) 当前麦克风类型不是手机麦（PHONE_MIC）时忽略 ——
 *          用外麦时这条颜色没有意义，忽略可避免状态被无谓修改。
 * @note 副作用：写入音乐色槽并切到 LED_WORK_MODE_PHONE_MIC，触发全灯重配；
 *       不上报（颜色是 app 自己下发的，它会自己记住）。
 * @note 线程：msg_task。
 */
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

/**
 * @brief 声控模式（06 06）
 *
 * @param frame 完整帧：01 E9 00 06 06 M
 * @param len   整帧长度（最小 6 字节，由指令表保证）
 * @return 无
 *
 * @note 参数：frame[5] = 模式 0 ~ 3（协议层已限制范围，下游还会把 >3 归 0）。
 * @note 隐含语义：能收到这条指令，说明 app 已经切到"外麦声控"界面，
 *       所以这里主动把 mic_type 置为 EXTERIOR_MIC，避免后续仍按手机麦处理。
 * @note 边界：灯关时忽略。
 * @note 副作用：切到 LED_WORK_MODE_MUSIC、重配全部灯，并上报 06 06 模式。
 * @note 线程：msg_task。
 */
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

/**
 * @brief 麦克风类型（06 07）
 *
 * @param frame 完整帧：01 E9 00 06 07 T
 * @param len   整帧长度（最小 6 字节，由指令表保证）
 * @return 无
 *
 * @note 参数：frame[5]，0 = 手机麦（PHONE_MIC），1 = 外麦（EXTERIOR_MIC）；
 *       其它值由 led_music_set_mic_type() 一律按手机麦处理。
 * @note 边界：灯关时忽略。
 * @note 副作用：切到 LED_WORK_MODE_MUSIC、重配全部灯，并上报 06 07 麦克风类型。
 * @note 线程：msg_task。
 */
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

/**
 * @brief 流星灯模式（2F 00）
 *
 * @param frame 完整帧：01 E9 00 2F 00 M
 * @param len   整帧长度（最小 6 字节，由指令表保证）
 * @return 无
 *
 * @note 参数：frame[5] = 模式 1 ~ 16（对应 led_meteor_mode_t）；
 *       越界值由 led_meteor_set_mode() 直接忽略，不上报变化（上报的是旧值）。
 * @note 边界：流星灯未开启时忽略（灯关着改模式没有意义，
 *       保持"开灯时的模式"由开关指令之后的设置决定）。
 * @note 副作用：改模式（开启状态下重配流星灯段），并上报 2F 00 模式。
 * @note 线程：msg_task。
 */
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

/**
 * @brief 流星灯速度（2F 01）
 *
 * @param frame 完整帧：01 E9 00 2F 01 S
 * @param len   整帧长度（最小 6 字节，由指令表保证）
 * @return 无
 *
 * @note 参数：frame[5] = 速度 0 ~ 100；超过 100 由 led_meteor_set_speed() 截断。
 * @note 边界：不判断总开关；流星灯关着时下游只记参数、不重配动画，
 *       这样下次开流星灯就能直接用上新速度。
 * @note 副作用：改速度（必要时重配流星灯段），并上报 2F 01 速度。
 * @note 线程：msg_task。
 */
void app_cmd_meteor_speed(const u8 *frame, u16 len)
{
    /* 参数：流星灯速度 0 ~ 100 */
    led_meteor_set_speed(frame[5]);
    app_report_meteor_speed();
}

/**
 * @brief 流星灯开关（2F 02）
 *
 * @param frame 完整帧：01 E9 00 2F 02 X
 * @param len   整帧长度（最小 6 字节，由指令表保证）
 * @return 无
 *
 * @note 参数：frame[5]，0x01 = 开，其它值（app 用 0x02）按关处理。
 * @note 与总开关的关系：本函数不判断 led_state.on_off，
 *       流星灯开关独立于总开关（关灯只是输出黑帧，不改 meteor.on_off）。
 * @note 副作用：开/关流星灯段（重配动画），并上报 2F 02（1 开 / 2 关）。
 * @note 线程：msg_task。
 */
void app_cmd_meteor_switch(const u8 *frame, u16 len)
{
    /* 只有 0x01 是开，其余按关处理 */
    led_meteor_switch((frame[5] == 0x01) ? DEVICE_ON : DEVICE_OFF);
    app_report_meteor_switch();
}

/**
 * @brief 流星灯播放周期（2F 03）
 *
 * @param frame 完整帧：01 E9 00 2F 03 P
 * @param len   整帧长度（最小 6 字节，由指令表保证）
 * @return 无
 *
 * @note 参数：frame[5] = 周期秒数 2 ~ 20；
 *       越界值由 led_meteor_set_period() 直接忽略（不改 period_cnt / mode_cycle）。
 * @note 副作用：改周期（period_cnt = period * 1000 ms），并上报 2F 03；
 *       上报的是实际生效值，app 可据此纠正越界下发。
 * @note 线程：msg_task。
 */
void app_cmd_meteor_period(const u8 *frame, u16 len)
{
    /* 参数：周期秒数 2 ~ 20 */
    led_meteor_set_period(frame[5]);
    app_report_meteor_period();
}

/**
 * @brief 声控灵敏度（2F 05）
 *
 * @param frame 完整帧：01 E9 00 2F 05 S
 * @param len   整帧长度（最小 6 字节，由指令表保证）
 * @return 无
 *
 * @note 参数：frame[5] = 灵敏度 0 ~ 100；超过 100 由 led_music_set_sensitivity() 夹取。
 * @note 注意这条指令不判断总开关：灵敏度是"参数"而不是"灯效"，
 *       关灯时也允许预先设置。
 * @note 副作用：一个值同时写给 music / meteor / motor 三处灵敏度
 *       （声控、流星灯声控模式、电机声控模式共用），然后上报 2F 05。
 * @note 线程：msg_task。
 */
void app_cmd_sensitivity(const u8 *frame, u16 len)
{
    /* 参数：灵敏度 0 ~ 100（同时作用于音乐、流星灯、电机声控） */
    led_music_set_sensitivity(frame[5]);
    app_report_sensitivity();
}

/**
 * @brief 电机模式（2F 06）
 *
 * @param frame 完整帧：01 E9 00 2F 06 M
 * @param len   整帧长度（最小 6 字节，由指令表保证）
 * @return 无
 *
 * @note 参数：frame[5] = 电机模式，取值 MOTOR_MODE_*：
 *       0 停止 / 1 正转 / 2 反转 / 3 正反转 / 5 声控律动（4 未定义）。
 * @note 停止的特殊语义（app 的一个按键循环切换）：
 *       - 当前不是停止：记下 last_mode 再停（last_mode 不保存 STOP）；
 *       - 当前已经是停止：再下发一次表示"恢复上次模式"，同时把 on_off 置开。
 * @note 驱动方式按模式分三种：
 *       - 声控律动：先按"正转 + 最慢速度"起转，后续由声控状态机改速度；
 *       - 正反转：按 motor_state.dir 决定当前方向，用当前 period；
 *       - 其它：直接按 mode + period 打包。
 * @note 副作用：改 motor_state；motor_package_data() 只组包，
 *       真正发单线数据靠投递 MSG_SEQUENCER_ONE_WIRE_SEND_INFO
 *       （msg_task 里执行 motor_send_data，避免在别处直接操作单线时序）；
 *       最后上报 2F 06 电机模式。
 * @note 边界：本函数不判断总开关（电机模式允许在灯关时设置）。
 * @note 线程：msg_task。
 */
void app_cmd_motor_mode(const u8 *frame, u16 len)
{
    /* 参数：电机模式 */
    u8 mode = frame[5];

    if (mode == MOTOR_MODE_STOP) {
        if (motor_state.mode != MOTOR_MODE_STOP) {
            /* 关闭电机 */
            /* 记下停机前的模式，供下次"再按一次"恢复 */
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
        /* 声控模式，先按正转最慢速度驱动 */
        /* 起转用最慢速度，避免声控一开始就狂转；之后由状态机按灵敏度调速 */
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

/**
 * @brief 电机转速（2F 07）
 *
 * @param frame 完整帧：01 E9 00 2F 07 P
 * @param len   整帧长度（最小 6 字节，由指令表保证）
 * @return 无
 *
 * @note 参数：frame[5] = 转速值，必须精确命中 motor_period[] 的某一项
 *       （8 / 13 / 18 / 21 / 26 / 35，数值越小越快）。
 * @note 匹配策略：遍历 motor_period[] 找相等项，找到就记下 speed_index；
 *       一个都命中不了则 speed_index = 0（即最快档 8），不会写入非法转速。
 * @note 边界：总开关关着时只记录参数并上报，不驱动电机（避免关灯时电机转）。
 * @note 驱动策略：
 *       - 声控律动：只改参数，不发数据（速度由声控状态机消费）；
 *       - 正反转：按当前方向 + 新 period 打包；
 *       - 其它：按 mode + 新 period 打包；
 *       打包后投递 MSG_SEQUENCER_ONE_WIRE_SEND_INFO 让 msg_task 真正发送。
 * @note 副作用：改 motor_state.speed_index / period；可能入队单线发送消息；
 *       最后上报 2F 07（上报的是 period 值，不是索引）。
 * @note 线程：msg_task。
 */
void app_cmd_motor_speed(const u8 *frame, u16 len)
{
    u8 i;

    /* 下发值必须是 motor_period[] 里的某一项，否则用默认索引 */
    /* speed_index 0 对应 motor_period[0] = 8，即最快档，作为兜底值 */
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
        /* 速度由声控状态机（motor_music_rulation_mode_handle）按声音大小使用 */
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
