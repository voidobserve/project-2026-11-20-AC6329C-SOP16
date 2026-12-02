#include "rf24g_key_handler.h"
#include "app_protocol.h"
#include "led_strip_sys.h"
#include "led_strip_voice.h"
#include "one_wire.h"
#include "user_config.h"

#if (RF24GKEY_ENABLE)

/*
    =============================================================================
    2.4G 遥控器（28 键）按键事件处理
    -----------------------------------------------------------------------------
    本文件只做"按键事件 -> 业务动作"的映射：扫描/解码在 rf24g_key_driver.c，
    事件号 RF24G_28_KEY_EVENT_R<行>C<列>_PRESS 由 rf24_28keys_handle_func_buff[]
    查到这里的处理函数，全部在 led_task（灯效线程）里调用。

    键位功能（详细说明见 docs/用户区域功能与流程.md §7）：
      R1：+10 / -10 / 关机 / 开机
      R2：红 / 绿 / 蓝 / 纯白
      R3：暖橙 / 黄 / 草绿 / 混白
      R4：深蓝 / 洋红 / 砖红 / 声控模式 1
      R5：选全部灯 / FADE 七色渐变 / BREATH 七色呼吸 / FLASH 七色频闪
      R6：选第 1 / 2 / 3 / 4 颗灯
      R7：电机开 / 电机关 / 电机加速 / 电机减速

    线程与副作用约定：
      1) 处理函数可以改 led_state、调用 led_set_xxx()：这些 setter 只改参数并置
         "需要重配"标志，出图由本线程随后的 led_apply_now() 完成（请求重绘）。
      2) app_notify_xxx() 只是把帧放进 ble 通知队列，不阻塞。
      3) 本文件不写 flash：驱动层在分发成功后统一投递 MSG_USER_SAVE_INFO。
      4) 除 R1C3（关机）/ R1C4（开机）外，所有键都先判总开关，关机状态直接 return。
    =============================================================================
*/

/* 亮度 / 速度 / 灵敏度统一 0~100 百分比 */
#define RF24_PERCENT_MAX 100
/* 每次 +/- 的步进 */
#define RF24_ADJUST_STEP 10
/* 声控音乐效果：遥控器固定用模式 1（呼吸） */
#define RF24_MUSIC_MODE 1

/* 除开关机键外，关机状态下按任何键都直接忽略（避免黑灯改参数、误存盘） */
#define RF24_IGNORE_IF_OFF()                                                   \
    if (led_get_on_off() == DEVICE_OFF) {                                      \
        return;                                                                \
    }

/* R6C1~R6C4 对应的灯索引（0~3，即 led_state.rgb[] 下标） */
enum
{
    RF24_LIGHT_IDX_1 = 0,
    RF24_LIGHT_IDX_2,
    RF24_LIGHT_IDX_3,
    RF24_LIGHT_IDX_4,
};

/* R3/R4 固定色（RGBW），数值来自遥控器功能表 */
typedef struct
{
    u8 r;
    u8 g;
    u8 b;
    u8 w;
} rf24_rgbw_t;

enum
{
    RF24_PALETTE_WARM_ORANGE = 0, /* (235, 84, 5, 0) 暖橙 */
    RF24_PALETTE_YELLOW,          /* (255, 255, 0, 0) 黄 */
    RF24_PALETTE_GRASS_GREEN,     /* (134, 192, 142, 0) 草绿 */
    RF24_PALETTE_MIX_WHITE,       /* (255, 255, 255, 0) 混白 */
    RF24_PALETTE_NAVY,            /* (44, 66, 149, 0) 深蓝 */
    RF24_PALETTE_MAGENTA,         /* (255, 0, 255, 0) 洋红 */
    RF24_PALETTE_BRICK_RED,       /* (214, 79, 60, 0) 砖红 */
    RF24_PALETTE_NUM
};

static const rf24_rgbw_t rf24_palette[RF24_PALETTE_NUM] = {
    {235, 84, 5, 0},
    {255, 255, 0, 0},
    {134, 192, 142, 0},
    {255, 255, 255, 0},
    {44, 66, 149, 0},
    {255, 0, 255, 0},
    {214, 79, 60, 0},
};

/* ---------------------------------------------------------------- 工具 */

/* 读参数用的灯号：受控灯是"全部"(0xFF) 时取第 1 颗，避免下标越界 */
static u8 rf24_read_light_idx(void)
{
    return (led_state.active_light_idx == LED_LIGHT_ALL)
               ? 0
               : led_state.active_light_idx;
}

/* 当前受控灯是否静态模式（决定 +/- 调亮度还是调速度） */
static u8 rf24_is_static(void)
{
    return led_state.rgb[rf24_read_light_idx()].mode == LED_MODE_STATIC;
}

/* 亮度步进：限幅 0~100，按受控灯下发并上报（0% 只是最暗，不灭灯） */
static void rf24_brightness_step(s8 step)
{
    s16 value = (s16)led_state.rgb[rf24_read_light_idx()].brightness + step;

    if (value < 0) {
        value = 0;
    } else if (value > RF24_PERCENT_MAX) {
        value = RF24_PERCENT_MAX;
    }

    led_set_brightness(led_state.active_light_idx, (u8)value);
    app_notify_brightness(led_state.active_light_idx);
}

/* 速度步进：速度数值越大越快，限幅 0~100 后下发并上报 */
static void rf24_speed_step(s8 step)
{
    s16 value = (s16)led_state.rgb[rf24_read_light_idx()].speed + step;

    if (value < 0) {
        value = 0;
    } else if (value > RF24_PERCENT_MAX) {
        value = RF24_PERCENT_MAX;
    }

    led_set_speed(led_state.active_light_idx, (u8)value);
    app_notify_speed(led_state.active_light_idx);
}

/* 自定义静态色：写入当前受控灯的色槽，并上报实际 RGBW */
static void rf24_set_static_raw(u8 r, u8 g, u8 b, u8 w)
{
    led_set_static_raw(led_state.active_light_idx, r, g, b, w);
    app_notify_rgb_value(led_state.active_light_idx);
}

/* 命名静态色（红/绿/蓝/纯白 等） */
static void rf24_set_static_named(led_color_t color_id)
{
    led_set_static_color(led_state.active_light_idx, color_id);
    app_notify_rgb_value(led_state.active_light_idx);
}

/* 把当前受控灯切成色表里的固定色 */
static void rf24_set_palette(u8 palette_idx)
{
    const rf24_rgbw_t *color = &rf24_palette[palette_idx];

    rf24_set_static_raw(color->r, color->g, color->b, color->w);
}

/* 切换动态模式（参数是 app 协议模式号） */
static void rf24_set_mode(u8 mode)
{
    led_set_mode(led_state.active_light_idx, mode);
    app_notify_mode(led_state.active_light_idx);
}

/* 选中一颗灯（0~3 或 LED_LIGHT_ALL），并回切灯应答 5 帧 */
static void rf24_select_light(u8 light_idx)
{
    led_set_light_target(light_idx, LED_LIGHT_NUM);
    app_notify_light_selected();
}

/* 总开关：开/关会联动电机和流星灯，所以把相关状态一起上报，并请求存盘 */
static void rf24_power(u8 on)
{
    led_power_switch(on);

    app_notify_switch();
    app_notify_meteor_switch();
    app_notify_motor_mode();
    app_notify_motor_speed();

    os_taskq_post("msg_task", 1, MSG_USER_SAVE_INFO);
}

/* 亮度/速度/灵敏度 +10：声控模式调灵敏度，静态模式调亮度，动态模式调速度 */
static void rf24_adjust_up(void)
{
    if (led_state.work_mode == LED_WORK_MODE_MUSIC) {
        colorful_lights_sound_sensitivity_add();
        app_notify_sensitivity();
    } else if (rf24_is_static()) {
        rf24_brightness_step(RF24_ADJUST_STEP);
    } else {
        rf24_speed_step(RF24_ADJUST_STEP);
    }
}

/* 上面的反向操作，分支完全对称 */
static void rf24_adjust_down(void)
{
    if (led_state.work_mode == LED_WORK_MODE_MUSIC) {
        colorful_lights_sound_sensitivity_sub();
        app_notify_sensitivity();
    } else if (rf24_is_static()) {
        rf24_brightness_step(-RF24_ADJUST_STEP);
    } else {
        rf24_speed_step(-RF24_ADJUST_STEP);
    }
}

/* 电机调速：step > 0 加快（档位索引减小），step < 0 减慢；限幅后下发并上报 */
static void rf24_motor_speed_step(s8 step)
{
    s16 index = (s16)motor_state.speed_index - step;

    if (index < 0) {
        index = 0;
    } else if (index >= (s16)ARRAY_SIZE(motor_period)) {
        index = (s16)ARRAY_SIZE(motor_period) - 1;
    }

    led_motor_set_speed_index((u8)index);
    app_notify_motor_speed();
}

/* ---------------------------------------------------------------- 按键 */

/* R1C1：静态调亮度 / 动态调速度 / 声控调灵敏度 + */
void rf24g_28keys_event_r1c1_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_adjust_up();
}

/* R1C2：上面的反向 */
void rf24g_28keys_event_r1c2_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_adjust_down();
}

/* R1C3：关机（灯 + 电机 + 流星灯），重复按也幂等 */
void rf24g_28keys_event_r1c3_press_handle(void)
{
    rf24_power(DEVICE_OFF);
}

/* R1C4：开机（灯 + 电机 + 流星灯，电机恢复关机前的模式） */
void rf24g_28keys_event_r1c4_press_handle(void)
{
    rf24_power(DEVICE_ON);
}

/* R2C1：红色 */
void rf24g_28keys_event_r2c1_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_set_static_named(LED_COLOR_RED);
}

/* R2C2：绿色 */
void rf24g_28keys_event_r2c2_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_set_static_named(LED_COLOR_GREEN);
}

/* R2C3：蓝色 */
void rf24g_28keys_event_r2c3_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_set_static_named(LED_COLOR_BLUE);
}

/* R2C4：纯白（只点 W 通道） */
void rf24g_28keys_event_r2c4_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_set_static_named(LED_COLOR_WHITE);
}

/* R3C1：暖橙 */
void rf24g_28keys_event_r3c1_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_set_palette(RF24_PALETTE_WARM_ORANGE);
}

/* R3C2：黄 */
void rf24g_28keys_event_r3c2_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_set_palette(RF24_PALETTE_YELLOW);
}

/* R3C3：草绿 */
void rf24g_28keys_event_r3c3_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_set_palette(RF24_PALETTE_GRASS_GREEN);
}

/* R3C4：混白（RGB 三通道全开） */
void rf24g_28keys_event_r3c4_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_set_palette(RF24_PALETTE_MIX_WHITE);
}

/* R4C1：深蓝 */
void rf24g_28keys_event_r4c1_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_set_palette(RF24_PALETTE_NAVY);
}

/* R4C2：洋红 */
void rf24g_28keys_event_r4c2_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_set_palette(RF24_PALETTE_MAGENTA);
}

/* R4C3：砖红 */
void rf24g_28keys_event_r4c3_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_set_palette(RF24_PALETTE_BRICK_RED);
}

/* R4C4：声控模式，参数固定 1 */
void rf24g_28keys_event_r4c4_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    led_music_set_mode(RF24_MUSIC_MODE);
    app_notify_music_mode();
}

/* R5C1：选中所有灯 */
void rf24g_28keys_event_r5c1_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_select_light(LED_LIGHT_ALL);
}

/* R5C2：FADE 七色渐变 */
void rf24g_28keys_event_r5c2_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_set_mode(LED_MODE_GRADUAL_RAINBOW);
}

/* R5C3：BREATH 七色呼吸 */
void rf24g_28keys_event_r5c3_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_set_mode(LED_MODE_BREATH_RAINBOW);
}

/* R5C4：FLASH 七色频闪 */
void rf24g_28keys_event_r5c4_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_set_mode(LED_MODE_FLASH_RAINBOW);
}

/* R6C1：选中第 1 颗灯 */
void rf24g_28keys_event_r6c1_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_select_light(RF24_LIGHT_IDX_1);
}

/* R6C2：选中第 2 颗灯 */
void rf24g_28keys_event_r6c2_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_select_light(RF24_LIGHT_IDX_2);
}

/* R6C3：选中第 3 颗灯 */
void rf24g_28keys_event_r6c3_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_select_light(RF24_LIGHT_IDX_3);
}

/* R6C4：选中第 4 颗灯 */
void rf24g_28keys_event_r6c4_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_select_light(RF24_LIGHT_IDX_4);
}

/* R7C1：电机开（恢复关机前的模式） */
void rf24g_28keys_event_r7c1_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    led_motor_on();
    app_notify_motor_mode();
}

/* R7C2：电机关（保留 last_mode，下次开恢复） */
void rf24g_28keys_event_r7c2_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    led_motor_off();
    app_notify_motor_mode();
}

/* R7C3：电机速度加（档位索引 -1，更快） */
void rf24g_28keys_event_r7c3_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_motor_speed_step(1);
}

/* R7C4：电机速度减（档位索引 +1，更慢） */
void rf24g_28keys_event_r7c4_press_handle(void)
{
    RF24_IGNORE_IF_OFF();
    rf24_motor_speed_step(-1);
}

/*
    按键事件 -> 处理函数 查表数组：
    - 下标是 RF24G_28_KEY_EVENT_xxx，值为处理函数；NULL 表示该事件不处理
      （驱动层查到 NULL 直接返回，不调用、也不投递存盘消息）；
    - 数组大小固定 RF24G_28_KEY_EVENT_MAX，未列出的项自动为 NULL。
*/
const rf24_key_handle_func_t
    rf24_28keys_handle_func_buff[RF24G_28_KEY_EVENT_MAX] = {
        /* ---- 第 1 行：+10 / -10 / 关机 / 开机 ---- */
        [RF24G_28_KEY_EVENT_R1C1_PRESS] = rf24g_28keys_event_r1c1_press_handle,
        [RF24G_28_KEY_EVENT_R1C2_PRESS] = rf24g_28keys_event_r1c2_press_handle,
        [RF24G_28_KEY_EVENT_R1C3_PRESS] = rf24g_28keys_event_r1c3_press_handle,
        [RF24G_28_KEY_EVENT_R1C4_PRESS] = rf24g_28keys_event_r1c4_press_handle,

        /* ---- 第 2 行：红 / 绿 / 蓝 / 纯白 ---- */
        [RF24G_28_KEY_EVENT_R2C1_PRESS] = rf24g_28keys_event_r2c1_press_handle,
        [RF24G_28_KEY_EVENT_R2C2_PRESS] = rf24g_28keys_event_r2c2_press_handle,
        [RF24G_28_KEY_EVENT_R2C3_PRESS] = rf24g_28keys_event_r2c3_press_handle,
        [RF24G_28_KEY_EVENT_R2C4_PRESS] = rf24g_28keys_event_r2c4_press_handle,

        /* ---- 第 3 行：暖橙 / 黄 / 草绿 / 混白 ---- */
        [RF24G_28_KEY_EVENT_R3C1_PRESS] = rf24g_28keys_event_r3c1_press_handle,
        [RF24G_28_KEY_EVENT_R3C2_PRESS] = rf24g_28keys_event_r3c2_press_handle,
        [RF24G_28_KEY_EVENT_R3C3_PRESS] = rf24g_28keys_event_r3c3_press_handle,
        [RF24G_28_KEY_EVENT_R3C4_PRESS] = rf24g_28keys_event_r3c4_press_handle,

        /* ---- 第 4 行：深蓝 / 洋红 / 砖红 / 声控模式 1 ---- */
        [RF24G_28_KEY_EVENT_R4C1_PRESS] = rf24g_28keys_event_r4c1_press_handle,
        [RF24G_28_KEY_EVENT_R4C2_PRESS] = rf24g_28keys_event_r4c2_press_handle,
        [RF24G_28_KEY_EVENT_R4C3_PRESS] = rf24g_28keys_event_r4c3_press_handle,
        [RF24G_28_KEY_EVENT_R4C4_PRESS] = rf24g_28keys_event_r4c4_press_handle,

        /* ---- 第 5 行：选全部 / FADE / BREATH / FLASH ---- */
        [RF24G_28_KEY_EVENT_R5C1_PRESS] = rf24g_28keys_event_r5c1_press_handle,
        [RF24G_28_KEY_EVENT_R5C2_PRESS] = rf24g_28keys_event_r5c2_press_handle,
        [RF24G_28_KEY_EVENT_R5C3_PRESS] = rf24g_28keys_event_r5c3_press_handle,
        [RF24G_28_KEY_EVENT_R5C4_PRESS] = rf24g_28keys_event_r5c4_press_handle,

        /* ---- 第 6 行：选第 1~4 颗灯 ---- */
        [RF24G_28_KEY_EVENT_R6C1_PRESS] = rf24g_28keys_event_r6c1_press_handle,
        [RF24G_28_KEY_EVENT_R6C2_PRESS] = rf24g_28keys_event_r6c2_press_handle,
        [RF24G_28_KEY_EVENT_R6C3_PRESS] = rf24g_28keys_event_r6c3_press_handle,
        [RF24G_28_KEY_EVENT_R6C4_PRESS] = rf24g_28keys_event_r6c4_press_handle,

        /* ---- 第 7 行：电机开 / 关 / 加速 / 减速 ---- */
        [RF24G_28_KEY_EVENT_R7C1_PRESS] = rf24g_28keys_event_r7c1_press_handle,
        [RF24G_28_KEY_EVENT_R7C2_PRESS] = rf24g_28keys_event_r7c2_press_handle,
        [RF24G_28_KEY_EVENT_R7C3_PRESS] = rf24g_28keys_event_r7c3_press_handle,
        [RF24G_28_KEY_EVENT_R7C4_PRESS] = rf24g_28keys_event_r7c4_press_handle,
};

#endif // RF24GKEY_ENABLE
