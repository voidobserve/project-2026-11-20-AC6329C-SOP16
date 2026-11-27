#include "rf24g_key_handler.h"
#include "app_protocol.h"
#include "led_strip_sys.h"
#include "led_strip_voice.h"
#include "user_config.h"

#if (RF24GKEY_ENABLE)

/*
    =============================================================================
    2.4G 遥控器（28 键）按键事件处理
    -----------------------------------------------------------------------------
    本文件只做"按键事件 -> 业务动作"的映射，不直接操作驱动层：
    遥控器扫描/解码在 rf24g_key_driver.c 里完成，得到的键值经查表转换成
    RF24G_28_KEY_EVENT_xxx 事件号，再在 rf24_key_handle() 里用本文件的
    rf24_28keys_handle_func_buff[] 表查到对应处理函数并调用。

    28 键布局：7 行 x 4 列，事件号命名 R<行>C<列>，行/列从 1 开始。

    -----------------------------------------------------------------------------
    线程与副作用约定（很重要）
    -----------------------------------------------------------------------------
    1) 本文件所有 *_press_handle() 都由 rf24_key_handle() 在 led_task（灯效线程）
       里调用。WS2812 的段参数只允许灯效线程修改，所以这里可以安全地改
       led_state / 调用 led_set_xxx()。这些 led_set_xxx() 只负责改参数 + 置
       "需要重配"标志，真正的出图在本线程随后的 led_apply_now() /
       WS2812FX_service() 里完成 —— 也就是"请求重绘"，不是立即刷灯。
    2) 所有上报函数 app_report_xxx() 只是把一帧数据放进 ble 通知队列
       （user_ble_notify_obj），由 ble 线程真正发出去，本线程不阻塞等发送。
    3) 本文件任何处理函数都不写 flash。写盘请求统一走消息：
       rf24g_key_driver.c 在每次成功分发按键后投递 MSG_USER_SAVE_INFO，本文件
       的 rf24_power() 额外自己投递一次（开关机是必须立刻记住的状态）。
       MSG_USER_SAVE_INFO -> msg_task 线程里的 save_user_data_enable() 装载
       3 秒防抖倒计时 -> 归零后由 save_user_data_area3() 真正写 flash。
    4) 除开关机键（r1c3/r1c4/r2c4）以外，所有按键都先判断总开关：
       关机状态下按其它键直接 return，避免"黑着灯改参数"，也避免关机后误存盘。
    =============================================================================
*/

// =============================================================================
/* ---------------------------------------------------------------- 工具 */
/*
    遥控器操作的灯跟随 app 当前选中的灯（led_state.active_light_idx）：
      静态模式：+/- 调亮度
      动态模式：+/- 调速度
      声控模式：+/- 调灵敏度
*/
/* 步进值：亮度 / 速度 / 灵敏度每次按 +/- 各走 10 个单位（三者都是 0~100） */
#define RF24_ADJUST_STEP 10

/* 读取参数时用的灯号（LED_LIGHT_ALL 时取第 1 颗）
 *
 * 功能：把 active_light_idx 换算成"用于读取数值"的合法灯索引。
 * 参数：无（直接读全局 led_state.active_light_idx）。
 * 返回：0 ~ 3 的灯索引。
 * 副作用：无（纯读）。
 * 线程：led_task（灯效线程），在按键处理里调用。
 *
 * 说明：active_light_idx 可能是 LED_LIGHT_ALL(0xFF)，但 led_state.rgb[] 只有
 * 每颗灯自己的参数，没有"全部"这一项，直接拿 0xFF 当下标会越界。
 * 广播设置时所有目标灯写入的是同一个值，所以取第 1 颗（下标 0）读到的
 * 就是"全部灯共同的那个值"，据此算出的新值再按 active_light_idx 广播下去，
 * 效果与逐颗计算等价。
 * 注意：这里只用于"读"，写操作仍然传 led_state.active_light_idx（可能是 0xFF），
 * 由 led_set_xxx() 内部展开成全部灯。
 */
static u8 rf24_read_light_idx(void)
{
    return (led_state.active_light_idx == LED_LIGHT_ALL) ? 0
                                                     : led_state.active_light_idx;
}

/* 当前灯是否为静态模式
 *
 * 功能：判断 active_light_idx 指向的灯（LED_LIGHT_ALL 时取第 1 颗）是不是静态色模式。
 * 参数：无。
 * 返回：1 = 静态模式（LED_MODE_STATIC）；0 = 动态模式。
 * 副作用：无。
 * 线程：led_task（灯效线程）。
 *
 * 用途：决定 +/- 键调整的是"亮度"（静态）还是"速度"（动态）。
 */
static u8 rf24_is_static(void)
{
    return led_state.rgb[rf24_read_light_idx()].mode == LED_MODE_STATIC;
}

/* 亮度步进
 *
 * 功能：把当前灯亮度加/减 step，并限幅到 0 ~ 100，然后下发 + 上报。
 * 参数：step  正数调亮，负数调暗（单位与 brightness 相同，0~100）。
 * 返回：无。
 * 副作用：
 *       - 修改 led_state 里全部目标灯的 brightness（经 led_set_brightness）；
 *       - 请求重绘（led_set_brightness 内部置重配标志，灯效线程随后出图）；
 *       - ble 上报一帧亮度（app_report_brightness），不阻塞；
 *       - 不写 flash（存盘由驱动层统一投递 MSG_USER_SAVE_INFO）。
 * 线程：led_task（灯效线程）。
 *
 * 说明：用 s16 参与运算再限幅，避免 u8 直接加减时的回绕（例如 0 - 10 变 246）。
 * 读取用 rf24_read_light_idx()（0xFF 时取第 1 颗），下发用 active_light_idx（0xFF
 * 表示全部灯一起调），这样 app 选了"全部"时遥控器能整体调亮度。
 * 最低档（0）不关灯：输出层系数最小 25（led_brightness_percent_to_scale()），
 * 按 "-" 调到 0 只是最暗，不会把灯调灭。
 */
static void rf24_brightness_step(s8 step)
{
    s16 value = (s16)led_state.rgb[rf24_read_light_idx()].brightness + step;

    /* 限幅到 0 ~ 100：两个边界都要卡，否则会下发出超范围值 */
    if (value < 0) {
        value = 0;
    } else if (value > 100) {
        value = 100;
    }

    /* 下发（light_idx 传 active_light_idx，可能为 LED_LIGHT_ALL）+ 上报 */
    led_set_brightness(led_state.active_light_idx, (u8)value);
    app_report_brightness(led_state.active_light_idx);
}

/* 速度步进
 *
 * 功能：把当前灯的动态效果速度加/减 step，限幅 0 ~ 100，下发 + 上报。
 * 参数：step  正数加快，负数减慢。
 * 返回：无。
 * 副作用：修改 speed、请求重绘、ble 上报速度；不写 flash。
 * 线程：led_task（灯效线程）。
 *
 * 说明："速度"数值越大越快（见 rgb_light_cfg_t.speed 的 100 最快），
 * 所以 +号键直接加、-号键直接减，不需要取反。
 */
static void rf24_speed_step(s8 step)
{
    s16 value = (s16)led_state.rgb[rf24_read_light_idx()].speed + step;

    if (value < 0) {
        value = 0;
    } else if (value > 100) {
        value = 100;
    }

    led_set_speed(led_state.active_light_idx, (u8)value);
    app_report_speed(led_state.active_light_idx);
}

/* 设置自定义静态色（RGBW 原始值）
 *
 * 功能：把当前灯切成"自定义静态色"，色值由调用者直接给 RGBW 分量。
 * 参数：r/g/b/w  各通道 0 ~ 255（W 是独立白光通道）。
 * 返回：无。
 * 副作用：
 *       - 修改 led_state（模式置 LED_MODE_STATIC、颜色置 LED_COLOR_CUSTOM，
 *         并把 RGBW 写进 led_color_store 的对应槽位，随参数一起存 flash）；
 *       - 请求重绘；ble 上报当前静态色 RGBW。
 * 线程：led_task（灯效线程）。
 *
 * 说明：led_set_static_raw() 内部按 active_light_idx 展开（0xFF 时所有灯一起变），
 * 所以遥控器的调色键作用于 app 当前选中的灯（或全部）。
 */
static void rf24_set_static_raw(u8 r, u8 g, u8 b, u8 w)
{
    led_set_static_raw(led_state.active_light_idx, r, g, b, w);
    app_report_rgb_value(led_state.active_light_idx);
}

/* 设置命名静态色（红/绿/蓝/青/黄/紫/白）
 *
 * 功能：把当前灯切成某个命名色。
 * 参数：color_id  命名色 ID（见 led_color_t），不占颜色表存储。
 * 返回：无。
 * 副作用：修改模式/颜色、请求重绘、ble 上报静态色 RGBW；不写 flash。
 * 线程：led_task（灯效线程）。
 */
static void rf24_set_static_named(led_color_t color_id)
{
    led_set_static_color(led_state.active_light_idx, color_id);
    app_report_rgb_value(led_state.active_light_idx);
}

/* 切换动态模式
 *
 * 功能：把当前灯切换到 app 协议里的某个动态模式号。
 * 参数：mode  app 协议模式号（0x07 ~ 0x20，见 led_mode_t）。
 * 返回：无。
 * 副作用：修改模式、请求重绘、ble 上报模式号；不写 flash。
 * 线程：led_task（灯效线程）。
 *
 * 说明：这里传的是"app 协议模式号"而不是内部枚举，接口层负责映射；
 * 传入的模式号会原样存进 led_state.rgb[].mode 并随参数存 flash。
 */
static void rf24_set_mode(u8 mode)
{
    led_set_mode(led_state.active_light_idx, mode);
    app_report_mode(led_state.active_light_idx);
}

/* 开关机 + 状态上报
 *
 * 功能：总开关（灯 + 电机 + 流星灯一起动作），随后把受影响的各项状态全部上报。
 * 参数：on  DEVICE_ON 开机 / DEVICE_OFF 关机。
 * 返回：无。
 * 副作用：
 *       - led_power_switch()：改 led_state.on_off；关机时让电机停转（保留
 *         last_mode，即关机前的电机模式），开机时若电机原本是开着的就恢复
 *         停转前的模式（内部会投递 MSG_SEQUENCER_ONE_WIRE_SEND_INFO 让
 *         msg_task 发出单线数据）；同时请求重绘（由灯效线程输出全黑/恢复动画）；
 *       - ble 上报 4 项：总开关、流星灯开关、电机模式、电机速度（开关机
 *         会连带改变电机与流星灯状态，所以一并同步给 app）；
 *       - 投递 MSG_USER_SAVE_INFO：开关机状态必须尽快落盘，避免"关了机拔电，
 *         下次上电又亮"。
 * 线程：led_task（灯效线程）——只投递消息，不写 flash。
 *
 * 说明：驱动层在按键分发完成后还会统一再投递一次 MSG_USER_SAVE_INFO，
 * 两次投递被 3 秒防抖合并成一次写盘，不会造成重复擦写。
 */
static void rf24_power(u8 on)
{
    led_power_switch(on);

    /* 开关机会连带改变电机、流星灯状态，这里把 app 关心的都同步一遍，
       避免 app 界面与灯具实际状态不一致 */
    app_report_switch();
    app_report_meteor_switch();
    app_report_motor_mode();
    app_report_motor_speed();

    /* 请求存盘：只投递消息，msg_task 线程收到后启动 3 秒防抖倒计时 */
    os_taskq_post("msg_task", 1, MSG_USER_SAVE_INFO);
}

/* 亮度/速度/灵敏度 +10
 *
 * 功能：按当前工作模式决定"+"键调什么：
 *       声控模式 -> 灵敏度 +（colorful_lights_sound_sensitivity_add）
 *       静态模式 -> 亮度 +10
 *       动态模式 -> 速度 +10
 * 参数：无。
 * 返回：无。
 * 副作用：修改对应参数并上报；请求重绘（仅亮度/速度会影响输出，
 *         灵敏度只影响声控算法）；不写 flash。
 * 线程：led_task（灯效线程）。
 */
static void rf24_adjust_up(void)
{
    /* 声控模式优先：此时每颗灯的亮度/速度不再由用户调整，调的是灵敏度 */
    if (led_state.work_mode == LED_WORK_MODE_MUSIC) {
        colorful_lights_sound_sensitivity_add();
        app_report_sensitivity();
    } else if (rf24_is_static()) {
        /* 静态色：+ 调亮度 */
        rf24_brightness_step(RF24_ADJUST_STEP);
    } else {
        /* 动态效果：+ 调速度 */
        rf24_speed_step(RF24_ADJUST_STEP);
    }
}

/* 亮度/速度/灵敏度 -10
 *
 * 功能：rf24_adjust_up() 的反向操作，分支判断完全对称。
 * 参数：无。
 * 返回：无。
 * 副作用：同 rf24_adjust_up()；不写 flash。
 * 线程：led_task（灯效线程）。
 */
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
/*
    以下每个函数对应遥控器上的一个按键，函数名后缀就是键位（R=行，C=列）。
    统一的调用约定（由 rf24_key_handle() 在 led_task 线程里查表调用）：
        功能：该键对应的唯一动作
        参数：无（事件号由表定位，键值本身不再传入）
        返回值：无
        副作用：改 led_state / 调用 led_set_xxx 请求重绘 / ble 上报；
                都不写 flash，写盘由驱动层在该函数返回后投递 MSG_USER_SAVE_INFO
        线程：led_task（灯效线程）
    除开关机类按键外，都先判断总开关，关机状态按下时直接返回（无任何副作用）。
*/

/* 键位 R1C1：亮度/速度/灵敏度 +10（当前未挂到事件表，见文末表里的注释）
 * 副作用：同 rf24_adjust_up()；关机时忽略。 */
void rf24g_28keys_event_r1c1_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_adjust_up();
}

/* 键位 R1C2：亮度/速度/灵敏度 -10（当前未挂到事件表）
 * 副作用：同 rf24_adjust_down()；关机时忽略。 */
void rf24g_28keys_event_r1c2_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_adjust_down();
}

/* 键位 R1C3：关机键（当前未挂到事件表）
 * 功能：关灯 + 关电机 + 关流星灯，并上报状态、请求存盘。
 * 副作用：见 rf24_power()；关机状态下重复按下也照常执行（保证幂等）。
 */
void rf24g_28keys_event_r1c3_press_handle(void)
{
    // 关灯 + 关电机 + 关流星灯
    rf24_power(DEVICE_OFF);
}

/* 键位 R1C4：开机键（当前未挂到事件表）
 * 功能：开灯 + 开电机 + 开流星灯（电机恢复关机前的模式），上报并请求存盘。
 * 副作用：见 rf24_power()。
 */
void rf24g_28keys_event_r1c4_press_handle(void)
{
    // 开灯 + 开电机 + 开流星灯
    rf24_power(DEVICE_ON);
}

/* 键位 R2C1："+" 键
 * 功能：亮度/速度/灵敏度 +10（按当前工作模式与灯的静态/动态区分）。
 * 副作用：修改参数、请求重绘、ble 上报；关机时忽略。 */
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

/* 键位 R2C2："-" 键
 * 功能：亮度/速度/灵敏度 -10。
 * 副作用：修改参数、请求重绘、ble 上报；关机时忽略。 */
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

/* 键位 R2C3：声控模式键
 * 功能：把整组灯切到声控（音乐律动）模式，参数固定传 1。
 * 副作用：修改 led_state.work_mode / music.mode 等（由 led_music_set_mode
 *         内部处理）并请求重绘，ble 上报音乐模式；关机时忽略。
 * 线程：led_task（灯效线程）。 */
void rf24g_28keys_event_r2c3_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    // 声控模式
    led_music_set_mode(1);
    app_report_music_mode();
}

/* 键位 R2C4：总开关（切换）键
 * 功能：按当前状态取反 —— 亮着就全部关（灯 + 电机 + 流星灯），
 *       灭着就全部开。
 * 副作用：见 rf24_power()；不判断当前开关状态（本键本身就是要切换状态）。
 * 线程：led_task（灯效线程）。 */
void rf24g_28keys_event_r2c4_press_handle(void)
{
    // 总开关：开/关 七彩灯 + 电机 + 流星灯
    rf24_power((led_get_on_off() == DEVICE_ON) ? DEVICE_OFF : DEVICE_ON);
}

/* 键位 R3C1：红色
 * 功能：当前灯切成命名色"红"。
 * 副作用：请求重绘 + ble 上报；关机时忽略。 */
void rf24g_28keys_event_r3c1_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_named(LED_COLOR_RED); // 红
}

/* 键位 R3C2：绿色
 * 功能：当前灯切成命名色"绿"。
 * 副作用：请求重绘 + ble 上报；关机时忽略。 */
void rf24g_28keys_event_r3c2_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_named(LED_COLOR_GREEN); // 绿
}

/* 键位 R3C3：蓝色
 * 功能：当前灯切成命名色"蓝"。
 * 副作用：请求重绘 + ble 上报；关机时忽略。 */
void rf24g_28keys_event_r3c3_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_named(LED_COLOR_BLUE); // 蓝
}

/* 键位 R3C4：纯白 / 混白 切换键
 *
 * 功能：在"纯白（只点 W 通道）"和"混白（RGB 三通道全开混出白光）"之间切换。
 *       两者观感不同（纯白只用 W 通道，更亮更纯；混白由 RGB 三色叠加，
 *       会略微偏色但更柔和），用户按一下换一种。
 * 参数：无。
 * 返回：无。
 * 副作用：
 *       - 修改当前灯的模式（静态自定义色）与颜色表中的 RGBW 值；
 *       - 请求重绘；ble 上报当前静态色 RGBW；
 *       - 不写 flash（由驱动层统一投递存盘消息）；关机时忽略。
 * 线程：led_task（灯效线程）。
 *
 * 判定逻辑（先读回"当前实际生效的 RGBW"，再决定切到哪一边）：
 *   1) 读 cfg = 当前灯的配置，用 led_get_static_rgbw() 取实际生效的 RGBW
 *      （不直接读颜色表，是因为命名色不落在颜色表里，只有读接口才能拿到
 *      实际值；同时 LED_LIGHT_ALL 也要按"第 1 颗"读，见 rf24_read_light_idx）。
 *   2) 只有"当前确实是静态模式 + 自定义色 + RGBW == (0,0,0,0xFF)"这一种情况，
 *      才说明现在是纯白，此时按"切成混白"处理；
 *   3) 其余所有情况（含本来就不是纯白的任意颜色）一律切到纯白。
 *      这样本键的行为是"一键回到纯白，再按一下变混白"，不会卡在中间态。
 *
 * 两种白的取值：
 *      纯白 = (0, 0, 0, 0xFF)     只开 W 通道
 *      混白 = (0xFF, 0xFF, 0xFF, 0)  RGB 全开、W 关
 * 两者都作为"自定义色"存入颜色表，所以掉电后能原样恢复。
 */
void rf24g_28keys_event_r3c4_press_handle(void)
{
    const rgb_light_cfg_t *cfg;
    u8 r, g, b, w;

    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }

    /* 当前灯的配置 + 当前实际生效的 RGBW（LED_LIGHT_ALL 时都取第 1 颗） */
    cfg = &led_state.rgb[rf24_read_light_idx()];
    led_get_static_rgbw(rf24_read_light_idx(), &r, &g, &b, &w);

    /* 判断"现在是纯白"必须三个条件同时成立：
         静态模式（不是动态动画，此时 RGBW 才有确定含义）
         自定义色（命名色"白"走的是固定表，不在这里翻转）
         RGBW 恰好是 (0,0,0,0xFF)（只点 W 通道 = 纯白）
       是纯白 -> 切成混白；否则（包括当前是红/绿/蓝/混白等）-> 切成纯白。 */
    if (cfg->mode == LED_MODE_STATIC && cfg->color_id == LED_COLOR_CUSTOM &&
        r == 0 && g == 0 && b == 0 && w == 0xFF) {
        // 之前是纯白色，换成混白色
        rf24_set_static_raw(0xFF, 0xFF, 0xFF, 0);
    } else {
        // 纯白色
        rf24_set_static_raw(0, 0, 0, 0xFF);
    }
}

/* 键位 R4C1：暖橙色（235, 84, 5）
 * 功能：当前灯切成该自定义静态色。
 * 副作用：请求重绘 + ble 上报；关机时忽略。 */
void rf24g_28keys_event_r4c1_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(235, 84, 5, 0);
}

/* 键位 R4C2：草绿色（60, 176, 53）
 * 功能：当前灯切成该自定义静态色。
 * 副作用：请求重绘 + ble 上报；关机时忽略。 */
void rf24g_28keys_event_r4c2_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(60, 176, 53, 0);
}

/* 键位 R4C3：天蓝色（1, 145, 216）
 * 功能：当前灯切成该自定义静态色。
 * 副作用：请求重绘 + ble 上报；关机时忽略。 */
void rf24g_28keys_event_r4c3_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(1, 145, 216, 0);
}

/* 键位 R4C4：七色跳变（模式 0x08）
 * 功能：当前灯切成动态模式 LED_MODE_JUMP_RAINBOW。
 * 副作用：请求重绘 + ble 上报模式号；关机时忽略。 */
void rf24g_28keys_event_r4c4_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_mode(0x08); // 七色跳变
}

/* 键位 R5C1：橙色（238, 131, 3）
 * 功能：当前灯切成该自定义静态色。
 * 副作用：请求重绘 + ble 上报；关机时忽略。 */
void rf24g_28keys_event_r5c1_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(238, 131, 3, 0);
}

/* 键位 R5C2：青色（48, 185, 191）
 * 功能：当前灯切成该自定义静态色。
 * 副作用：请求重绘 + ble 上报；关机时忽略。 */
void rf24g_28keys_event_r5c2_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(48, 185, 191, 0);
}

/* 键位 R5C3：深紫色（49, 32, 126）
 * 功能：当前灯切成该自定义静态色。
 * 副作用：请求重绘 + ble 上报；关机时忽略。 */
void rf24g_28keys_event_r5c3_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(49, 32, 126, 0);
}

/* 键位 R5C4：七色渐变（模式 0x0A）
 * 功能：当前灯切成动态模式 LED_MODE_GRADUAL_RAINBOW。
 * 副作用：请求重绘 + ble 上报模式号；关机时忽略。 */
void rf24g_28keys_event_r5c4_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_mode(0x0A); // 七色渐变
}

/* 键位 R6C1：黄色（251, 190, 4）
 * 功能：当前灯切成该自定义静态色。
 * 副作用：请求重绘 + ble 上报；关机时忽略。 */
void rf24g_28keys_event_r6c1_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(251, 190, 4, 0);
}

/* 键位 R6C2：青绿色（0, 170, 177）
 * 功能：当前灯切成该自定义静态色。
 * 副作用：请求重绘 + ble 上报；关机时忽略。 */
void rf24g_28keys_event_r6c2_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(0, 170, 177, 0);
}

/* 键位 R6C3：紫色（104, 58, 146）
 * 功能：当前灯切成该自定义静态色。
 * 副作用：请求重绘 + ble 上报；关机时忽略。 */
void rf24g_28keys_event_r6c3_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(104, 58, 146, 0);
}

/* 键位 R6C4：七色呼吸（模式 0x1D）
 * 功能：当前灯切成动态模式 LED_MODE_BREATH_RAINBOW。
 * 副作用：请求重绘 + ble 上报模式号；关机时忽略。 */
void rf24g_28keys_event_r6c4_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_mode(0x1D); // 七彩呼吸
}

/* 键位 R7C1：黄色（255, 255, 0，纯黄：R+G 全开）
 * 功能：当前灯切成该自定义静态色。
 * 副作用：请求重绘 + ble 上报；关机时忽略。 */
void rf24g_28keys_event_r7c1_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(255, 255, 0, 0);
}

/* 键位 R7C2：青绿色（2, 130, 143，偏暗）
 * 功能：当前灯切成该自定义静态色。
 * 副作用：请求重绘 + ble 上报；关机时忽略。 */
void rf24g_28keys_event_r7c2_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(2, 130, 143, 0);
}

/* 键位 R7C3：粉色（255, 0, 255，R+B 全开）
 * 功能：当前灯切成该自定义静态色。
 * 副作用：请求重绘 + ble 上报；关机时忽略。 */
void rf24g_28keys_event_r7c3_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_static_raw(255, 0, 255, 0); // 粉
}

/* 键位 R7C4：七色频闪（模式 0x15）
 * 功能：当前灯切成动态模式 LED_MODE_FLASH_RAINBOW。
 * 副作用：请求重绘 + ble 上报模式号；关机时忽略。 */
void rf24g_28keys_event_r7c4_press_handle(void)
{
    if (led_get_on_off() == DEVICE_OFF) {
        return;
    }
    rf24_set_mode(0x15); // 七色频闪
}

/*
    按键事件 -> 处理函数 的查表数组。
    - 下标就是 RF24G_28_KEY_EVENT_xxx 事件号，值是处理函数指针；
    - rf24_key_handle() 用它把事件号翻译成动作，表项为 NULL 表示该事件不处理
      （驱动层查到 NULL 会直接 return，既不调用处理函数、也不会投递存盘消息，
      所以未注册的键按下后完全没有副作用）；
    - 数组大小固定为 RF24G_28_KEY_EVENT_MAX，用指定下标初始化可以乱序/跳过，
      未列出的项自动为 0（NULL）。
    注意：
    1) R1 行（R1C1 ~ R1C4）目前整行被注释掉。r1c1/r1c2 与 R2C1/R2C2 功能重复，
       r1c3/r1c4 是"固定关/固定开"，与 R2C4 的切换式总开关效果重叠，故暂不启用；
       对应的处理函数仍然保留（编译通过、可随时恢复），启用时取消注释即可。
    2) 每行之间用分隔线分组，方便对照遥控器面板的 7 行 x 4 列布局。
*/
const rf24_key_handle_func_t rf24_28keys_handle_func_buff[RF24G_28_KEY_EVENT_MAX] = {
    // [RF24G_28_KEY_EVENT_R1C1_PRESS] = rf24g_28keys_event_r1c1_press_handle,

    // [RF24G_28_KEY_EVENT_R1C2_PRESS] = rf24g_28keys_event_r1c2_press_handle,

    // [RF24G_28_KEY_EVENT_R1C3_PRESS] = rf24g_28keys_event_r1c3_press_handle,

    // [RF24G_28_KEY_EVENT_R1C4_PRESS] = rf24g_28keys_event_r1c4_press_handle,
    // =======================================================================

    /* ---- 第 2 行：调光/调速 + 声控 + 总开关 ---- */
    [RF24G_28_KEY_EVENT_R2C1_PRESS] = rf24g_28keys_event_r2c1_press_handle,

    [RF24G_28_KEY_EVENT_R2C2_PRESS] = rf24g_28keys_event_r2c2_press_handle,

    [RF24G_28_KEY_EVENT_R2C3_PRESS] = rf24g_28keys_event_r2c3_press_handle,

    [RF24G_28_KEY_EVENT_R2C4_PRESS] = rf24g_28keys_event_r2c4_press_handle,

    // =======================================================================
    /* ---- 第 3 行：红 / 绿 / 蓝 命名色 + 纯白-混白切换 ---- */
    [RF24G_28_KEY_EVENT_R3C1_PRESS] = rf24g_28keys_event_r3c1_press_handle,

    [RF24G_28_KEY_EVENT_R3C2_PRESS] = rf24g_28keys_event_r3c2_press_handle,

    [RF24G_28_KEY_EVENT_R3C3_PRESS] = rf24g_28keys_event_r3c3_press_handle,

    [RF24G_28_KEY_EVENT_R3C4_PRESS] = rf24g_28keys_event_r3c4_press_handle,
    // =======================================================================
    /* ---- 第 4 行：三种自定义色 + 七色跳变 ---- */
    [RF24G_28_KEY_EVENT_R4C1_PRESS] = rf24g_28keys_event_r4c1_press_handle,

    [RF24G_28_KEY_EVENT_R4C2_PRESS] = rf24g_28keys_event_r4c2_press_handle,

    [RF24G_28_KEY_EVENT_R4C3_PRESS] = rf24g_28keys_event_r4c3_press_handle,

    [RF24G_28_KEY_EVENT_R4C4_PRESS] = rf24g_28keys_event_r4c4_press_handle,
    // =======================================================================
    /* ---- 第 5 行：三种自定义色 + 七色渐变 ---- */
    [RF24G_28_KEY_EVENT_R5C1_PRESS] = rf24g_28keys_event_r5c1_press_handle,

    [RF24G_28_KEY_EVENT_R5C2_PRESS] = rf24g_28keys_event_r5c2_press_handle,

    [RF24G_28_KEY_EVENT_R5C3_PRESS] = rf24g_28keys_event_r5c3_press_handle,

    [RF24G_28_KEY_EVENT_R5C4_PRESS] = rf24g_28keys_event_r5c4_press_handle,
    // =======================================================================
    /* ---- 第 6 行：三种自定义色 + 七彩呼吸 ---- */
    [RF24G_28_KEY_EVENT_R6C1_PRESS] = rf24g_28keys_event_r6c1_press_handle,

    [RF24G_28_KEY_EVENT_R6C2_PRESS] = rf24g_28keys_event_r6c2_press_handle,

    [RF24G_28_KEY_EVENT_R6C3_PRESS] = rf24g_28keys_event_r6c3_press_handle,

    [RF24G_28_KEY_EVENT_R6C4_PRESS] = rf24g_28keys_event_r6c4_press_handle,
    // =======================================================================
    /* ---- 第 7 行：三种自定义色 + 七色频闪 ---- */
    [RF24G_28_KEY_EVENT_R7C1_PRESS] = rf24g_28keys_event_r7c1_press_handle,

    [RF24G_28_KEY_EVENT_R7C2_PRESS] = rf24g_28keys_event_r7c2_press_handle,

    [RF24G_28_KEY_EVENT_R7C3_PRESS] = rf24g_28keys_event_r7c3_press_handle,

    [RF24G_28_KEY_EVENT_R7C4_PRESS] = rf24g_28keys_event_r7c4_press_handle,

};

#endif // RF24GKEY_ENABLE
