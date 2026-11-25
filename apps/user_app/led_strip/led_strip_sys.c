/*****************************************************************************
 * led_strip_sys.c -- 灯效应用层总调度
 *
 * 职责：
 *   1. 维护全局灯效状态 led_state（总开关、工作模式、4 颗 RGB 灯的
 *      模式/亮度/速度/静态色、声控参数、流星灯参数）；
 *   2. 把 app / 遥控器下发的参数翻译成 WS2812FX 的段配置；
 *   3. 负责总开关、流星灯开关、声控 / 手机麦，以及配套电机的联动。
 *
 * 分层（自上而下，本文件处在第 1 层）：
 *   app 协议(app_protocol.c) / 遥控器(rf24g_key_handler.c)
 *        -> led_set_xxx()：只改 led_state 并置"重配请求位"，不碰硬件；
 *        -> led_apply_now()：灯效线程里消费请求位，真正配置 WS2812FX 段；
 *        -> led_strand_effect.c：效果表 + 颜色池 -> 段参数；
 *        -> ws2812fx：按 10ms 节拍算动画，写逻辑像素缓冲；
 *        -> Adafruit_NeoPixel：拆成两条灯带的输出数据并按灯做亮度缩放；
 *        -> led_strip_drive.c：LEDC 归零码输出（RGB 灯 PB7 / 流星灯 PA7）。
 *
 * 线程模型（改代码前务必先看这一段）：
 *   - "msg_task"（用户消息线程）：解析 app 指令、电机单线发送、写 flash。
 *     app 协议触发的 led_set_xxx() 全部跑在这个线程。
 *   - "led_task"（灯效线程，10ms 一拍）：rf24_key_handle() 遥控器按键、
 *     sound_handle() 声音采集、led_apply_now() 处理重配请求、
 *     WS2812FX_service() 跑动画。WS2812FX 的段参数只允许这个线程修改。
 *   - 所以 led_set_xxx() 可能被上面两个线程调用：本文件里对 WS2812FX 的
 *     操作一律推迟到灯效线程的 led_apply_now()，其余地方只写 led_state +
 *     led_apply_mask（volatile u8，读改写不是原子操作，但重配是幂等的，
 *     最坏只是多配置一次）。
 *   - 本文件不写 flash：参数改完后由调用方投递 MSG_USER_SAVE_INFO，在
 *     msg_task 里倒计时合并，最后由 save_flash.c 把 led_state /
 *     led_color_store / motor_state 整块写入。
 *
 * 灯珠与逻辑像素：
 *   逻辑像素 0 ~ 3   = 4 颗 SM16704PB RGBW 灯（段 LED_SEG_RGB_1 ~ 4）；
 *   逻辑像素 4 ~ 15  = 12 颗单色流星灯（段 LED_SEG_METEOR）。
 *   两条灯带是两条独立的 LEDC 数据线，逻辑像素只是软件层的统一编号。
 *****************************************************************************/

#include "system/includes.h"
#include "led_strip_sys.h"
#include "led_strip_drive.h"
#include "led_strand_effect.h"
#include "led_color_store.h"
#include "one_wire.h"
#include "WS2812FX.H"
#include "Adafruit_NeoPixel.H"
#include "ws2812fx_effect.h"

/* 逻辑像素缓冲的通道排列（内部用，与灯珠实际顺序无关）：
   WS2812FX / NeoPixel 的逻辑像素固定 4 字节，这个宏只决定库内部认为
   第 0/1/2/3 个字节分别是 R/B/G/W 中的哪个通道。真正送到灯珠的通道
   顺序由 neo_pixel.c 里的 rgb_light_order[] 按 SM16704PB 的
   "R7..R0 / G7..G0 / B7..B0 / W7..W0" 规格重排，所以这里写错只会
   导致颜色错位，不影响亮度和归零码时序。 */

#define LED_PIXEL_SEQUENCE NEO_RBGW

/* 全局唯一的灯效状态：总开关、工作模式、4 颗 RGB 灯参数、声控参数、
   流星灯参数。整块由 save_flash.c 写入 flash 并在上电时恢复，因此
   字段顺序/大小一改就必须同步升级 save_flash.c 的 FLASH_LAYOUT_VERSION，
   否则旧设备升级后会读到错位数据。
   并发约定：msg_task / led_effect_task 都会写它，灯效线程只读参数来配置段。 */
led_state_t led_state; // 全部灯效状态

/* 4 颗 RGB 灯的默认参数（当前四颗完全一致，需要"每颗不同"时改这张表）：
   - mode      ：LED_MODE_STATIC，即 app 模式 0，上电先出静态色；
   - brightness：亮度 50（百分比 0 ~ 100）；
   - speed     ：速度 100（百分比 0 ~ 100，100 最快；静态模式下不生效）；
   - color     ：LED_COLOR_CUSTOM，取 led_color_store.slot[i]，默认全 0（灭）。
   首次上电（flash 里没有有效数据）时由 led_state_set_default() 整表拷入。 */
static const rgb_light_cfg_t led_rgb_default[LED_LIGHT_NUM] = {
    {LED_MODE_STATIC, 50, 100, LED_COLOR_CUSTOM},
    {LED_MODE_STATIC, 50, 100, LED_COLOR_CUSTOM},
    {LED_MODE_STATIC, 50, 100, LED_COLOR_CUSTOM},
    {LED_MODE_STATIC, 50, 100, LED_COLOR_CUSTOM},
};

/* 命名色 -> 输出层 RGBW（应用层只认 led_color_t，这里统一转换）。
   下标就是 led_color_t 的值，长度 LED_COLOR_CUSTOM 表示只覆盖 0 ~ 6 这 7 个
   命名色；LED_COLOR_CUSTOM / LED_COLOR_MUSIC 不查这张表，分别取
   led_color_store 的 per-light 槽和 music 槽（见 led_color_value_get）。
   W 通道是独立灯珠：纯白只点 W，青/黄/紫是 R/G/B 两两组合且 W = 0，
   这样 SM16704PB 的 W 灯珠不会被"混白"提前点亮而偏色。 */
static const color_t led_named_color_tbl[LED_COLOR_CUSTOM] = {
    [LED_COLOR_RED] = {255, 0, 0, 0},
    [LED_COLOR_GREEN] = {0, 255, 0, 0},
    [LED_COLOR_BLUE] = {0, 0, 255, 0},
    [LED_COLOR_CYAN] = {0, 255, 255, 0},
    [LED_COLOR_YELLOW] = {255, 255, 0, 0},
    [LED_COLOR_PURPLE] = {255, 0, 255, 0},
    [LED_COLOR_WHITE] = {0, 0, 0, 255}, // 纯白只点 W 通道
};

/* 自定义色缓冲区：每颗灯的静态色（slot[0] ~ slot[3]）+ 手机麦律动色
   （slot[LED_COLOR_MUSIC_SLOT] == slot[4]），共用这一块。
   命名色不占存储（查 led_named_color_tbl），这里只存 app / 遥控器能改写的
   颜色，随 led_state 一起存 flash。 */
led_color_store_t led_color_store;

/**
 * @brief 颜色 ID -> 输出层 RGBW 数值
 *
 * 功能：把应用层只认的 led_color_t 颜色 ID 翻译成 WS2812FX / NeoPixel
 *       使用的 color_t（0 ~ 255 的 r/g/b/w 四通道）：
 *         - id 0 ~ 6（命名色）    ：查固定表 led_named_color_tbl；
 *         - id == LED_COLOR_CUSTOM：查 led_color_store.slot[light]，每颗灯独立；
 *         - id == LED_COLOR_MUSIC ：查 led_color_store.slot[LED_COLOR_MUSIC_SLOT]
 *                                   （手机下发的律动色，4 颗灯共用）。
 *
 * @param id    颜色 ID，见 led_color_t（LED_COLOR_RED ~ LED_COLOR_MUSIC）
 * @param light 灯索引 0 ~ 3；只有 LED_COLOR_CUSTOM 会用到，其它颜色忽略它。
 *              这里不接受 LED_LIGHT_ALL(0xFF)：传 0xFF 会走 light < LED_LIGHT_NUM
 *              判断失败的分支并返回全 0（黑色），需要"全部灯"时由调用方逐颗循环。
 * @return      输出层 RGBW 颜色；id 非法或 light 越界时返回 {0,0,0,0}（黑色），
 *              不会返回未初始化的数据。
 *
 * 副作用：无。纯查表：不写 led_state / led_color_store、不投递消息、
 *         不调用 led_request_apply、不写 flash。
 * 调用线程：任意线程（只读全局表）；当前由灯效线程在 led_rgb_light_apply() /
 *           led_phone_mic_apply() 中调用，msg_task 则经上报接口间接查询。
 */
color_t led_color_value_get(led_color_t id, u8 light)
{
    color_t color = {0, 0, 0, 0};

    if (id <= LED_COLOR_WHITE) {
        return led_named_color_tbl[id];
    }
    if (id == LED_COLOR_CUSTOM) {
        if (light < LED_LIGHT_NUM) {
            color = led_color_store.slot[light];
        }
        return color;
    }
    if (id == LED_COLOR_MUSIC) {
        return led_color_store.slot[LED_COLOR_MUSIC_SLOT];
    }
    return color;
}

/**
 * @brief 把自定义色缓冲区恢复成出厂默认
 *
 * 功能：先清零整个 led_color_store，再把 4 颗灯的静态色槽
 *       slot[0..3] 填成混白（R=G=B=255、W=0），最后把手机麦律动槽
 *       slot[LED_COLOR_MUSIC_SLOT] 置成白色（r=g=b=255、w=0）。
 *       配合 led_rgb_default[] 的 LED_MODE_STATIC + 亮度 50，
 *       上电就是 50% 亮度的混白静态色。
 *
 * @param 无
 * @return 无
 *
 * 副作用：只写全局 led_color_store（不动 led_state）；不投递消息、
 *         不写 flash。
 * 调用线程：初始化阶段由 led_state_set_default() 调用，实际执行者是
 *           user_main()（线程创建之前），无并发问题。
 */
static void led_color_store_set_default(void)
{
    u8 i;

    memset(&led_color_store, 0, sizeof(led_color_store));

    /* 4 颗灯的静态色默认是混白：R=G=B=255、W=0（不是纯白 W 通道） */
    for (i = 0; i < LED_LIGHT_NUM; i++) {
        led_color_store.slot[i].r = 255;
        led_color_store.slot[i].g = 255;
        led_color_store.slot[i].b = 255;
        led_color_store.slot[i].w = 0;
    }

    /* 手机麦律动色出厂仍是白色 */
    led_color_store.slot[LED_COLOR_MUSIC_SLOT].r = 255;
    led_color_store.slot[LED_COLOR_MUSIC_SLOT].g = 255;
    led_color_store.slot[LED_COLOR_MUSIC_SLOT].b = 255;
    led_color_store.slot[LED_COLOR_MUSIC_SLOT].w = 0;
}

/****************************************************************** 初始化 */
/**
 * @brief 恢复全部灯效参数的出厂默认值（只改内存，不碰硬件）
 *
 * 功能：先把 led_state 整块清零，再把自定义色缓冲区恢复默认
 *       （见 led_color_store_set_default()），然后逐项填默认值：
 *         - 总开关：开；工作模式：七彩独立（LED_WORK_MODE_RGB）；
 *         - app 当前控制灯：全部（LED_LIGHT_ALL）；上报用总灯数：4；
 *         - 4 颗 RGB 灯：静态色 + 亮度 50 + 速度 100 + 自定义色（混白）；
 *         - 声控：音乐模式 0、灵敏度 85、手机麦克风；
 *         - 流星灯：开、单流星、速度 80、周期 2s、灵敏度 85；
 *         - 流星灯亮度：100；
 *         - 电机：motor_state_set_default()（不在这里启动电机）。
 *
 * @param 无
 * @return 无
 *
 * 副作用：整块改写 led_state 与 led_color_store，并间接改 motor_state。
 *         不投递消息、不调用 led_request_apply、不碰 WS2812FX、不写 flash；
 *         上电时由 led_strip_init() 统一应用一次。
 * 调用线程：user_main() 里 read_flash_device_status_init() 中调用
 *           （线程创建之前）；需要"恢复出厂"时也可从 msg_task 调用。
 */
void led_state_set_default(void)
{
    u8 i;

    /* 先整块清零，再逐项赋默认值，避免漏字段留下野值 */
    memset(&led_state, 0, sizeof(led_state));
    /* 自定义色缓冲区（4 颗灯的静态色 + 手机麦色）一起恢复默认 */
    led_color_store_set_default();

    /* 上电默认开灯；工作模式为七彩独立模式（不是声控），
       app 当前控制"全部灯"，上报用总灯数为 4 */
    led_state.on_off = DEVICE_ON;
    led_state.work_mode = LED_WORK_MODE_RGB;
    led_state.active_light = LED_LIGHT_ALL;
    led_state.light_num = LED_LIGHT_NUM;

    /* 4 颗 RGB 灯整表拷默认参数：静态色 + 亮度 50 + 速度 100 + 混白自定义色 */
    for (i = 0; i < LED_LIGHT_NUM; i++) {
        led_state.rgb[i] = led_rgb_default[i];
    }

    /* 声控默认：渐变模式（0）、灵敏度 85、手机麦克风 */
    led_state.music.mode = 0;
    led_state.music.sensitivity = 85;
    led_state.music.mic_type = PHONE_MIC;

    /* 流星灯默认：开、单流星、速度 80、周期 2s、灵敏度 85；
       period_cnt 是动画库读取的毫秒值，由 period(秒) × 1000 换算而来 */
    led_state.meteor.on_off = DEVICE_ON;
    led_state.meteor.mode = LED_METEOR_COMET;
    led_state.meteor.speed = 80;
    led_state.meteor.period = 2;
    led_state.meteor.sensitivity = 85;
    led_state.meteor.mode_cycle = 0;
    led_state.meteor.period_cnt = (u16)led_state.meteor.period * 1000;

    /* 流星灯亮度 100%，与 RGB 灯的亮度完全独立 */
    led_state.meteor_brightness = 100;

    /* 电机参数交给 one_wire 模块恢复默认（这里只改状态，不启动电机） */
    motor_state_set_default();
}

/****************************************************************** 输出层 */
/**
 * @brief 按亮度缩放单个颜色通道（输出层的最后一步）
 *
 * 功能：result = value * brightness / 255（加 127 后整除，即四舍五入）。
 *       动画本身一律按"满亮度"运算，每颗灯的实际亮度只在输出时缩放一次，
 *       这样同一套动画函数可以给不同亮度的灯复用，也不会影响呼吸/渐变的算法。
 *
 * @param value      原始通道值，0 ~ 255（来自逻辑像素缓冲）
 * @param brightness 亮度系数，0 ~ 255；等于 LED_FULL_BRIGHTNESS(255) 时直接
 *                   返回原值（省一次乘除），0 时输出全黑
 * @return           缩放后的通道值，0 ~ 255
 *
 * 副作用：无（纯计算）。
 * 调用线程：灯效线程，由 neo_pixel.c 的 ws281x_show() 每帧输出时调用。
 */
u8 led_dim_byte(u8 value, u8 brightness)
{
    if (brightness >= LED_FULL_BRIGHTNESS) {
        return value;
    }
    return (u8)(((u16)value * brightness + 127) / 255);
}

/**
 * @brief 取某颗 RGB 灯的亮度缩放系数
 *
 * 功能：把 app 的百分比亮度（0 ~ 100）换算成输出层用的 0 ~ 255 系数，
 *       供 led_dim_byte() 使用。
 *
 * @param light 灯索引 0 ~ 3（只接受单颗灯，不接受 LED_LIGHT_ALL(0xFF)）
 * @return      0 ~ 255 的缩放系数；light 越界时返回 0（该灯输出全黑）
 *
 * 副作用：无，只读 led_state.rgb[light].brightness。
 * 调用线程：灯效线程（ws281x_show() 输出每帧时调用）。
 */
u8 led_rgb_brightness_scale(u8 light)
{
    if (light >= LED_LIGHT_NUM) {
        return 0;
    }
    return (u8)((u16)led_state.rgb[light].brightness * LED_FULL_BRIGHTNESS /
                100);
}

/**
 * @brief 取流星灯的亮度缩放系数
 *
 * 功能：把 led_state.meteor_brightness（0 ~ 100 百分比）换算成 0 ~ 255 系数。
 *
 * @param 无
 * @return 0 ~ 255 的缩放系数
 *
 * 副作用：无，只读 led_state.meteor_brightness。
 * 调用线程：灯效线程（ws281x_show() 输出每帧时调用）。
 */
u8 led_meteor_brightness_scale(void)
{
    return (u8)((u16)led_state.meteor_brightness * LED_FULL_BRIGHTNESS / 100);
}

/****************************************************************** 速度映射 */
/* 速度映射：app / 遥控器用 0 ~ 100 的百分比（100 最快），而 WS2812FX 的
   段速度值正好相反——数值越小动画跑得越快。两个函数分别对应两类段：
     RGB 灯段：LED_SPEED_SLOW(5000) ~ LED_SPEED_FAST(200)
     流星灯段：LED_METEOR_SPEED_SLOW(330) ~ LED_METEOR_SPEED_FAST(30)
   百分比先被钳到 0 ~ 100，再按 slow - percent*(slow-fast)/100 线性插值。 */
/**
 * @brief RGB 灯：百分比速度 -> 段速度值
 *
 * @param percent 0 ~ 100（100 最快），大于 100 按 100 处理
 * @return        段速度值，范围 LED_SPEED_FAST(200) ~ LED_SPEED_SLOW(5000)，
 *                数值越小越快
 *
 * 副作用：无（纯计算）。
 * 调用线程：灯效线程（led_apply_now() -> led_rgb_light_apply()）。
 */
static u16 led_rgb_speed_value(u8 percent)
{
    if (percent > 100) {
        percent = 100;
    }
    return (u16)(LED_SPEED_SLOW -
                 ((u32)percent * (LED_SPEED_SLOW - LED_SPEED_FAST)) / 100);
}

/**
 * @brief 流星灯：百分比速度 -> 段速度值
 *
 * @param percent 0 ~ 100（100 最快），大于 100 按 100 处理
 * @return        段速度值，范围 LED_METEOR_SPEED_FAST(30) ~
 *                LED_METEOR_SPEED_SLOW(330)，数值越小越快
 *
 * 副作用：无（纯计算）。
 * 调用线程：灯效线程（led_meteor_apply()）。
 */
static u16 led_meteor_speed_value(u8 percent)
{
    if (percent > 100) {
        percent = 100;
    }
    return (
        u16)(LED_METEOR_SPEED_SLOW -
             ((u32)percent * (LED_METEOR_SPEED_SLOW - LED_METEOR_SPEED_FAST)) /
                 100);
}

/****************************************************************** 效果应用 */
/**
 * @brief 把一颗 RGB 灯的当前参数配置到它自己的段
 *
 * 功能：读 led_state.rgb[light]，按模式分两路：
 *         - 静态色（LED_MODE_STATIC）：效果固定 LED_EFFECT_STATIC，颜色由
 *           cfg->color 经 led_color_value_get() 取出（命名色 / 自定义色 /
 *           手机麦色都可能）；
 *         - 动态模式（0x07 ~ 0x20）：从 led_mode_desc_get() 取固定颜色池
 *           （红绿蓝 / 七彩 / 蓝白等），效果函数也由模式表给出——app 只能
 *           选模式号，不能改动态模式的颜色。
 *       最后把速度（百分比换算成段速度值）和颜色池交给 led_segment_apply()，
 *       它内部会 setSegment + setColors + 重置该段运行数据，动画从头开始。
 *
 * @param light 灯索引 0 ~ 3（只接受单颗灯；LED_LIGHT_ALL 由调用方拆成循环）
 * @return 无（light 越界、模式表里查不到该模式时直接返回，不改任何段）
 *
 * 副作用：写 WS2812FX 的段（LED_SEG_RGB_1 + light）并重置该段动画进度，
 *         同时置 running 标志。不投递消息、不写 flash。
 * 调用线程：只能在灯效线程（"led_task"）里调用，由 led_apply_now() /
 *           led_effect_apply() 触发；WS2812FX 段参数不允许跨线程修改。
 */

void led_rgb_light_apply(u8 light)
{
    const led_effect_desc_t *desc;
    const led_mode_desc_t *mode_desc;
    const rgb_light_cfg_t *cfg;
    color_t colors[MAX_NUM_COLORS];
    u8 color_num = 1;
    u8 i;

    if (light >= LED_LIGHT_NUM) {
        return;
    }

    cfg = &led_state.rgb[light];

    if (cfg->mode == LED_MODE_STATIC) {
        // 静态色：统一从颜色表取（命名色 / 自定义色 / 手机麦色），
        // 颜色 ID 存在 cfg->color，具体 RGBW 由 led_color_value_get() 查出
        desc = led_effect_desc_get(LED_EFFECT_STATIC);
        colors[0] = led_color_value_get(cfg->color, light);
    } else {
        // 动态模式：模式表里带固定的颜色池（app 只能选模式，不能改颜色），
        // 颜色池是 RGBW 打包的 u32，按 w<<24|r<<16|g<<8|b 解包
        mode_desc = led_mode_desc_get(cfg->mode);
        if (!mode_desc) {
            return;
        }
        desc = led_effect_desc_get(mode_desc->effect);
        color_num = mode_desc->color_num;
        for (i = 0; i < color_num; i++) {
            colors[i] = led_color_from_u32(mode_desc->colors[i]);
        }
    }

    led_segment_apply(LED_SEG_RGB_1 + light, light, light, desc,
                      led_rgb_speed_value(cfg->speed), colors, color_num);
}

/**
 * @brief 声控模式：配置一颗灯跑声控动画
 *
 * 功能：把 led_state.music.mode（0 ~ 3）映射到 4 个声控效果：
 *         0 -> LED_EFFECT_MUSIC_GRADUAL （声控渐变）
 *         1 -> LED_EFFECT_MUSIC_BREATH  （声控呼吸）
 *         2 -> LED_EFFECT_MUSIC_STATIC  （声控静态）
 *         3 -> LED_EFFECT_MUSIC_TWINKLE （声控跳变）
 *       4 颗灯跑的是同一套声控动画，各自的亮度仍由输出层分别缩放；
 *       段速度固定传 100，真正的"节奏"由 led_strip_voice.c 在 sound_handle()
 *       里按声音大小驱动动画进度。
 *
 * @param light 灯索引 0 ~ 3（只接受单颗灯）
 * @return 无（music.mode 不在 0 ~ 3 时直接返回，不改段参数）
 *
 * 副作用：写 WS2812FX 段（LED_SEG_RGB_1 + light）并重置动画；
 *         不投递消息、不写 flash。
 * 调用线程：灯效线程（led_effect_apply() -> led_apply_now()）。
 */

static void led_music_apply(u8 light)
{
    const led_effect_desc_t *desc;
    color_t color = led_color_make(255, 255, 255);
    u8 effect;

    /* music.mode 只有 4 个有效值：0 渐变 / 1 呼吸 / 2 静态 / 3 跳变，
       与 app 声控界面的按钮一一对应；非法值保持原段配置不动 */
    switch (led_state.music.mode) {
    case 0:
        effect = LED_EFFECT_MUSIC_GRADUAL;
        break;
    case 1:
        effect = LED_EFFECT_MUSIC_BREATH;
        break;
    case 2:
        effect = LED_EFFECT_MUSIC_STATIC;
        break;
    case 3:
        effect = LED_EFFECT_MUSIC_TWINKLE;
        break;
    default:
        return;
    }

    desc = led_effect_desc_get(effect);
    led_segment_apply(LED_SEG_RGB_1 + light, light, light, desc, 100, &color,
                      1);
}

/**
 * @brief 手机麦律动：配置一颗灯显示手机下发的颜色
 *
 * 功能：效果固定为 LED_EFFECT_STATIC_MAX（手机麦专用的静态效果，颜色和
 *       亮度由手机持续下发的 rgb 值驱动），颜色取 led_color_store 的 music
 *       槽（由 led_music_set_phone_color() 写入，4 颗灯共用同一颜色）；
 *       段速度沿用该灯自己的 speed 参数。
 *
 * @param light 灯索引 0 ~ 3（只接受单颗灯）
 * @return 无
 *
 * 副作用：写 WS2812FX 段（LED_SEG_RGB_1 + light）并重置动画；
 *         不投递消息、不写 flash。
 * 调用线程：灯效线程（led_effect_apply() -> led_apply_now()）。
 */

static void led_phone_mic_apply(u8 light)
{
    const led_effect_desc_t *desc = led_effect_desc_get(LED_EFFECT_STATIC_MAX);
    color_t color = led_color_value_get(LED_COLOR_MUSIC, light);

    led_segment_apply(LED_SEG_RGB_1 + light, light, light, desc,
                      led_rgb_speed_value(led_state.rgb[light].speed), &color,
                      1);
}

/**
 * @brief 配置流星灯段（12 颗单色灯，逻辑像素 4 ~ 15）
 *
 * 功能：按 led_state.meteor 组装段配置：
 *         - meteor.on_off == DEVICE_OFF：效果换成 close_metemor（熄灭），
 *           段选项用 NO_OPTIONS；
 *         - 否则查 led_meteor_mode_desc_get(mode)：模式 1 ~ 16 对应
 *           单流星 / 长尾 / 反向 / 追逐 / 堆积 / 声控等动画；
 *         - 速度由 meteor.speed（0 ~ 100）换算成流星灯段速度值；
 *         - 颜色固定白色（单色灯带只取 W 通道），每颗灯的实际亮度由
 *           led_meteor_brightness_scale() 在输出层缩放。
 *
 * @param 无（全部参数取自全局 led_state.meteor）
 * @return 无（模式号非法、模式表查不到时直接返回，保持原段配置）
 *
 * 副作用：写 WS2812FX 的流星灯段（LED_SEG_METEOR）并重置动画；
 *         不投递消息、不写 flash。
 * 调用线程：灯效线程（led_apply_now()）。
 */
void led_meteor_apply(void)
{
    led_effect_desc_t desc;
    color_t color = led_color_make(255, 255, 255);
    const led_meteor_mode_desc_t *mode_desc;
    u16 speed = led_meteor_speed_value(led_state.meteor.speed);

    if (led_state.meteor.on_off == DEVICE_OFF) {
        // 熄灭流星灯：不查模式表，直接挂 close_metemor 并清掉段内像素
        desc.effect = close_metemor;
        desc.options = NO_OPTIONS;
    } else {
        mode_desc = led_meteor_mode_desc_get(led_state.meteor.mode);
        if (!mode_desc) {
            return;
        }
        desc.effect = mode_desc->effect;
        desc.options = mode_desc->options;
    }

    /* 流星灯段覆盖逻辑像素 METEOR_PIXEL_FIRST(4) ~ LED_PIXEL_NUM-1(15)，
       即 12 颗单色灯，像素区间是 [start, stop] 闭区间；
       颜色只给 1 个白色，亮度统一在输出层按 meteor_brightness 缩放 */
    led_segment_apply(LED_SEG_METEOR, METEOR_PIXEL_FIRST, LED_PIXEL_NUM - 1,
                      &desc, speed, &color, 1);
}

/**
 * @brief 按整组工作模式重新应用所有 RGB 灯（不含流星灯）
 *
 * 功能：总开关为关时直接返回（关灯由 led_apply_now() 输出黑帧处理），
 *       否则按 led_state.work_mode 分派：
 *         - LED_WORK_MODE_MUSIC    ：每颗灯跑声控动画（led_music_apply）；
 *         - LED_WORK_MODE_PHONE_MIC：每颗灯显示手机下发色（led_phone_mic_apply）；
 *         - LED_WORK_MODE_RGB / 其它：每颗灯各跑各的模式（led_rgb_light_apply）。
 *       流星灯不在这里处理，由 led_meteor_apply() 单独配置。
 *
 * @param 无
 * @return 无
 *
 * 副作用：批量写 4 个 RGB 段并重置动画；不投递消息、不写 flash。
 * 调用线程：只能在灯效线程里调用（led_apply_now() 处理 LED_APPLY_ALL 时）。
 */
void led_effect_apply(void)
{
    u8 i;

    if (led_state.on_off == DEVICE_OFF) {
        return;
    }

    /* 按整组工作模式分派：声控 / 手机麦是"4 颗灯统一"，七彩是"各灯独立" */
    for (i = 0; i < LED_LIGHT_NUM; i++) {
        switch (led_state.work_mode) {
        case LED_WORK_MODE_MUSIC:
            led_music_apply(i);
            break;
        case LED_WORK_MODE_PHONE_MIC:
            led_phone_mic_apply(i);
            break;
        case LED_WORK_MODE_RGB:
        default:
            led_rgb_light_apply(i);
            break;
        }
    }
}
/****************************************************************** 重配请求 */
/* 重配请求位（位图）：记录"哪些段需要重新配置"。
   - bit0 ~ bit3：4 颗 RGB 灯（LED_APPLY_RGB(i)）
   - bit4      ：流星灯（LED_APPLY_METEOR）
   - 0xFF      ：全部（LED_APPLY_ALL），见 led_strip_sys.h
   任何线程都只置位（led_request_apply），真正的 WS2812FX 配置由灯效线程
   统一消费（led_apply_now），避免多线程同时改段参数。
   用 volatile 是因为它会被 msg_task 和 led_task 两个线程读写；
   |= 不是原子操作，但重配是幂等的，最坏只是多配置一次。 */
static volatile u8 led_apply_mask = 0;

/**
 * @brief 请求重新配置灯效（任意线程可调用，只置标志位）
 *
 * 功能：把 mask 的位"或"进 led_apply_mask，等灯效线程下一拍（10ms 内）
 *       调用 led_apply_now() 时统一处理。
 *
 * @param mask 重配请求位：LED_APPLY_RGB(0 ~ 3) 单颗灯、LED_APPLY_METEOR
 *             流星灯、LED_APPLY_ALL(0xFF) 全部；传 0 不会触发任何动作
 * @return     无
 *
 * 副作用：只写 led_apply_mask（volatile u8）。不碰 WS2812FX、不碰硬件、
 *         不投递系统消息、不写 flash；真正的配置动作延迟到灯效线程。
 * 调用线程：任意线程（app 指令在 msg_task，遥控器按键在 led_effect_task）。
 */
void led_request_apply(u8 mask)
{
    led_apply_mask |= mask;
}

/**
 * @brief 消费重配请求，真正把配置写进 WS2812FX（只允许灯效线程调用）
 *
 * 功能：取出并清空 led_apply_mask，然后：
 *         1. 总开关为关：停掉动画（WS2812FX_stop）并输出一帧全黑
 *            （WS2812FX_strip_off）后直接返回——关灯不保留任何动画；
 *         2. 打开 running 标志，保证 WS2812FX_service() 继续跑动画；
 *         3. mask == LED_APPLY_ALL：整组重配（led_effect_apply() +
 *            led_meteor_apply()）；
 *         4. 否则按位处理：哪颗 RGB 灯的位被置了就重配哪颗，流星灯位被置了
 *            就重配流星灯段。
 *
 * @param 无
 * @return 无（没有挂起的请求时立即返回，不产生任何输出）
 *
 * 副作用：写 WS2812FX 段参数 / 停止动画 / 输出黑帧；不投递消息、不写 flash。
 * 调用线程：只允许灯效线程（"led_task"，10ms 一拍）调用；
 *           另外 led_strip_init() 在线程创建之前直接调用过一次。
 */
void led_apply_now(void)
{
    u8 mask = led_apply_mask;
    u8 i;

    if (mask == 0) {
        return;
    }
    led_apply_mask = 0;

    /* 关灯优先级最高：已经清掉请求位，直接黑屏返回，不恢复任何动画 */
    if (led_state.on_off == DEVICE_OFF) {
        /* 关灯：停掉动画并输出一帧全黑 */
        WS2812FX_stop();
        WS2812FX_strip_off();
        return;
    }

    /* 还有重配请求说明要亮，重新打开 running 标志让 service 继续跑动画 */
    WS2812FX_running_flag_set();

    /* LED_APPLY_ALL 是位图 0xFF，涵盖所有灯位：走整组重配，
       比逐颗判断少一次循环，也保证声控/手机麦能整组切过去 */
    if (mask == LED_APPLY_ALL) {
        led_effect_apply();
        led_meteor_apply();
        return;
    }

    /* 单颗重配：只动被置位的那颗灯，其它段的动画进度不受影响 */
    for (i = 0; i < LED_LIGHT_NUM; i++) {
        if (mask & LED_APPLY_RGB(i)) {
            led_rgb_light_apply(i);
        }
    }
    /* 流星灯单独一段：位 LED_APPLY_METEOR（bit4） */
    if (mask & LED_APPLY_METEOR) {
        led_meteor_apply();
    }
}

/****************************************************************** 电机 */
/* 电机联动：电机由 one_wire.c 的单线协议驱动，本文件只改 motor_state 并
   向 msg_task 投递 MSG_SEQUENCER_ONE_WIRE_SEND_INFO，由 motor_send_data()
   真正把数据发出去（发送可能阻塞，不能在本线程直接做）。
   电机自己的 on_off 不会被灯的总开关改动：
     - 关灯：只停转，把当前模式记进 last_mode；
     - 开灯：把停机前的模式恢复回去；
   所以"关灯再开灯"能回到原来的转向和转速。 */

/**
 * @brief 只让电机停转，不改变电机的开关状态（关灯时用）
 *
 * 功能：若电机当前不在停止态，先把当前模式记到 last_mode（last_mode
 *       永不保存 MOTOR_MODE_STOP），再把 mode 置为 MOTOR_MODE_STOP，
 *       组一帧单线数据并通知 msg_task 发送。
 *
 * @param 无
 * @return 无
 *
 * 副作用：写 motor_state.mode / last_mode；调用 motor_package_data() 组包；
 *         向 "msg_task" 投递 MSG_SEQUENCER_ONE_WIRE_SEND_INFO（异步发送，
 *         本函数不阻塞等待发送完成）。不写 flash。
 * 调用线程：msg_task（app 关机指令）或 led_effect_task（遥控器关机键）。
 */
static void led_motor_stop_only(void)
{
    if (motor_state.mode != MOTOR_MODE_STOP) {
        motor_state.last_mode = motor_state.mode;
    }
    motor_state.mode = MOTOR_MODE_STOP;
    motor_package_data(motor_state.mode, motor_state.period);
    os_taskq_post("msg_task", 1, MSG_SEQUENCER_ONE_WIRE_SEND_INFO);
}

/**
 * @brief 开电机：恢复停机前的模式并通知单线发送
 *
 * 功能：把 motor_state.on_off 置为 DEVICE_ON，mode 恢复成 last_mode，
 *       组包后投递消息让 msg_task 发送。
 *
 * @param 无
 * @return 无
 *
 * 副作用：写 motor_state.on_off / mode；motor_package_data() 组包；向
 *         "msg_task" 投递 MSG_SEQUENCER_ONE_WIRE_SEND_INFO。不写 flash。
 * 调用线程：msg_task / led_effect_task（总开关打开时由 led_power_on 调用）。
 */
void led_motor_on(void)
{
    motor_state.on_off = DEVICE_ON;
    motor_state.mode = motor_state.last_mode;
    motor_package_data(motor_state.mode, motor_state.period);
    os_taskq_post("msg_task", 1, MSG_SEQUENCER_ONE_WIRE_SEND_INFO);
}

/**
 * @brief 关电机：置关闭状态并立即停转
 *
 * 功能：motor_state.on_off 置 DEVICE_OFF，然后调用 led_motor_stop_only()
 *       停转（保留 last_mode）并投递单线发送消息。
 *
 * @param 无
 * @return 无
 *
 * 副作用：写 motor_state.on_off；停转并投递 MSG_SEQUENCER_ONE_WIRE_SEND_INFO。
 *         不写 flash。
 * 调用线程：msg_task / led_effect_task。
 */
void led_motor_off(void)
{
    motor_state.on_off = DEVICE_OFF;
    led_motor_stop_only();
}

/****************************************************************** 总开关 */
/**
 * @brief 总开关：开灯（同时恢复电机）
 *
 * 功能：led_state.on_off 置 DEVICE_ON；若关机前电机是开着的
 *       （motor_state.on_off == DEVICE_ON），一并调用 led_motor_on() 恢复
 *       停机前的转向/转速；最后请求整组重配（LED_APPLY_ALL），由灯效线程
 *       重新配置所有段并输出画面。
 *
 * @param 无
 * @return 无
 *
 * 副作用：写 led_state.on_off；可能调用 led_motor_on()（间接向 msg_task
 *         投递 MSG_SEQUENCER_ONE_WIRE_SEND_INFO）；调用
 *         led_request_apply(LED_APPLY_ALL)，本函数自身不配置 WS2812FX。
 *         不写 flash——存盘由调用方（app 协议层 / 遥控器）投递
 *         MSG_USER_SAVE_INFO 统一处理。
 * 调用线程：msg_task（app 开机指令）或 led_effect_task（遥控器开机键）。
 */
void led_power_on(void)
{
    led_state.on_off = DEVICE_ON;

    /* 关机前电机是开着的，开灯时一并恢复 */
    if (motor_state.on_off == DEVICE_ON) {
        led_motor_on();
    }

    led_request_apply(LED_APPLY_ALL);
}

/**
 * @brief 总开关：关灯（同时停电机）
 *
 * 功能：led_state.on_off 置 DEVICE_OFF，调用 led_motor_stop_only() 让电机
 *       停转（保留 last_mode 供下次开灯恢复），再请求整组重配；灯效线程
 *       收到请求后会走"关灯"分支：停动画 + 输出一帧全黑。
 *       注意这里不改 led_state.meteor.on_off，流星灯的开关状态会被保留，
 *       只是被黑帧盖住，下次开灯立即恢复。
 *
 * @param 无
 * @return 无
 *
 * 副作用：写 led_state.on_off；停电机并投递单线发送消息；调用
 *         led_request_apply(LED_APPLY_ALL)。不写 flash。
 * 调用线程：msg_task / led_effect_task。
 */
void led_power_off(void)
{
    led_state.on_off = DEVICE_OFF;

    led_motor_stop_only();

    /* 由灯效线程停止动画并输出一帧全黑 */
    led_request_apply(LED_APPLY_ALL);
}

/**
 * @brief 总开关：按参数分派到开灯 / 关灯
 *
 * @param on DEVICE_ON(1) 开灯、DEVICE_OFF(0) 关灯；其它值按关灯处理
 * @return 无
 *
 * 副作用：同 led_power_on() / led_power_off()。
 * 调用线程：msg_task / led_effect_task。
 */
void led_power_switch(u8 on)
{
    if (on == DEVICE_ON) {
        led_power_on();
    } else {
        led_power_off();
    }
}

/**
 * @brief 读总开关状态（协议层用它决定是否忽略调光/调色指令）
 *
 * @param 无
 * @return DEVICE_ON(1) 开灯 / DEVICE_OFF(0) 关灯
 *
 * 副作用：无（只读一个 u8）。
 * 调用线程：任意线程。
 */
u8 led_get_on_off(void)
{
    return led_state.on_off;
}

/****************************************************************** RGB 灯参数 */
/**
 * @brief 判断某颗灯是否属于本次操作的目标
 *
 * 功能：target 为 LED_LIGHT_ALL(0xFF) 时匹配所有灯，否则只匹配编号相同的
 *       那颗。所有 led_set_xxx() 都用它把"控制全部 / 控制单颗"统一成一次
 *       for 循环。
 *
 * @param target app 下发的目标灯：0 ~ 3，或 LED_LIGHT_ALL
 * @param light  循环里的当前灯号：0 ~ 3
 * @return 1 需要处理，0 跳过
 *
 * 副作用：无。
 * 调用线程：跟随调用者（msg_task / led_effect_task），纯计算。
 */
static u8 led_is_target(u8 target, u8 light)
{
    return (target == LED_LIGHT_ALL) || (target == light);
}

/**
 * @brief 把"目标灯"换算成重配请求位
 *
 * 功能：LED_LIGHT_ALL -> LED_APPLY_ALL(0xFF)；0 ~ 3 -> LED_APPLY_RGB(light)；
 *       越界灯号 -> 0（不请求任何重配）。
 *
 * @param light 0 ~ 3，或 LED_LIGHT_ALL
 * @return 0、LED_APPLY_RGB(i) 或 LED_APPLY_ALL
 *
 * 副作用：无。
 * 调用线程：跟随调用者，纯计算。
 */
static u8 led_apply_mask_of(u8 light)
{
    if (light == LED_LIGHT_ALL) {
        return LED_APPLY_ALL;
    }
    if (light >= LED_LIGHT_NUM) {
        return 0;
    }
    return LED_APPLY_RGB(light);
}

/**
 * @brief app 协议模式号 -> 内部模式 + 静态色
 *
 * 功能：把 app 下发的 u8 模式号翻译成内部表示（app 协议见 led_strip_sys.h）：
 *         - 0 ~ 6（<= LED_COLOR_WHITE）：预设静态色，颜色 ID 与模式号一一
 *           对应（0 红 / 1 绿 / 2 蓝 / 3 青 / 4 黄 / 5 紫 / 6 白），模式统一
 *           为 LED_MODE_STATIC；
 *         - 0xFE（LED_APP_MODE_CUSTOM_STATIC）：自定义静态色，颜色值随后由
 *           rgb 指令单独写进槽位，这里只置 LED_MODE_STATIC + LED_COLOR_CUSTOM；
 *         - 0x07 ~ 0x20（LED_MODE_JUMP_RGB ~ LED_MODE_LAST）：动态模式，模式号
 *           直接就是内部 led_mode_t，动画类型和颜色池由模式表提供；
 *         - 其它值：非法，返回 0。
 *
 * @param app_mode app 下发的模式号（u8）
 * @param mode     输出：内部模式（LED_MODE_STATIC 或某个动态模式）
 * @param color    输出：仅当结果是静态色时有效，指向命名色或
 *                 LED_COLOR_CUSTOM；动态模式不写这个参数，调用方需保留初值
 * @return 1 解析成功；0 模式号非法（此时不写 *mode / *color）
 *
 * 副作用：只写调用方给的两个输出参数，不碰 led_state、不投递消息。
 * 调用线程：跟随调用者（msg_task / led_effect_task），纯计算。
 */
static u8 led_app_mode_to_internal(u8 app_mode, led_mode_t *mode,
                                   led_color_t *color)
{
    if (app_mode <= (u8)LED_COLOR_WHITE) {
        // 0 ~ 6：预设静态色，模式号就是颜色 ID（0 红 1 绿 2 蓝 3 青 4 黄 5 紫 6 白）
        *mode = LED_MODE_STATIC;
        *color = (led_color_t)app_mode;
        return 1;
    }
    if (app_mode == LED_APP_MODE_CUSTOM_STATIC) {
        // 0xFE：自定义静态色，颜色值由后面的 rgb 指令单独写进 slot[light]，
        //       这里只把灯切成"静态 + 自定义色槽"
        *mode = LED_MODE_STATIC;
        *color = LED_COLOR_CUSTOM;
        return 1;
    }
    if (app_mode >= LED_MODE_JUMP_RGB && app_mode <= LED_MODE_LAST) {
        // 0x07 ~ 0x20：动态模式，枚举值与 app 模式号一一对应，
        //       动画类型和固定颜色池在 led_strand_effect.c 的模式表里
        *mode = (led_mode_t)app_mode;
        return 1;
    }
    return 0;
}

/**
 * @brief 设置单颗/全部 RGB 灯的模式（app 协议 0 ~ 6 / 0x07 ~ 0x20 / 0xFE）
 *
 * 功能：先用 led_app_mode_to_internal() 解析模式号；解析成功后把工作模式
 *       切回 LED_WORK_MODE_RGB（下发了具体模式，说明 app 已退出声控界面，
 *       各灯恢复独立模式），再对目标灯逐颗写 mode；只有静态色才改 color，
 *       动态模式下 color 字段无意义、保持原值。最后置重配请求位。
 *
 * @param light    0 ~ 3，或 LED_LIGHT_ALL(0xFF) 表示全部 4 颗
 * @param app_mode app 模式号：0 ~ 6 命名色、0x07 ~ 0x20 动态、
 *                 0xFE 自定义静态色
 * @return 无（模式号非法时静默返回，状态不变）
 *
 * 副作用：写 led_state.work_mode 与 led_state.rgb[i].mode / .color；
 *         调用 led_request_apply()（异步，真正的段配置在灯效线程）。
 *         不直接碰 WS2812FX、不写 flash。
 * 调用线程：msg_task（app 指令）/ led_effect_task（遥控器按键）。
 */
void led_set_mode(u8 light, u8 app_mode)
{
    led_mode_t mode;
    led_color_t color = LED_COLOR_CUSTOM;
    u8 i;

    if (!led_app_mode_to_internal(app_mode, &mode, &color)) {
        return;
    }

    /* 下发了具体模式，说明要退出声控模式，回到各灯独立模式 */
    led_state.work_mode = LED_WORK_MODE_RGB;

    /* 只改目标灯：light 为 LED_LIGHT_ALL 时循环里会命中全部 4 颗 */
    for (i = 0; i < LED_LIGHT_NUM; i++) {
        if (!led_is_target(light, i)) {
            continue;
        }
        led_state.rgb[i].mode = mode;
        if (mode == LED_MODE_STATIC) {
            led_state.rgb[i].color = color;
        }
    }

    led_request_apply(led_apply_mask_of(light));
}

/**
 * @brief 设置单颗/全部 RGB 灯的亮度
 *
 * 功能：把百分比亮度钳到 0 ~ 100 后写入目标灯的 brightness。
 *       亮度不在动画里体现，而是由输出层的 led_dim_byte() 每帧缩放，所以
 *       这里不重配段、也不重跑动画，只需把下一帧标记为"需要重画"
 *       （WS2812FX_trigger），让亮度变化立即生效、不用等动画的下一个周期。
 *       声控 / 手机麦模式下同样有效：它们也是靠输出层缩放亮度。
 *
 * @param light      0 ~ 3，或 LED_LIGHT_ALL 表示全部
 * @param brightness 0 ~ 100（百分比），大于 100 按 100 处理
 * @return 无
 *
 * 副作用：写 led_state.rgb[i].brightness；开灯状态下调用
 *         WS2812FX_trigger() 触发一帧重画。不投递消息、不重配动画、不写 flash。
 * 调用线程：msg_task（app 指令）/ led_effect_task（遥控器按键）。
 */
void led_set_brightness(u8 light, u8 brightness)
{
    u8 i;

    /* 亮度是 0 ~ 100 的百分比，先钳位，避免 app 传超范围值把输出算溢 */
    if (brightness > 100) {
        brightness = 100;
    }

    for (i = 0; i < LED_LIGHT_NUM; i++) {
        if (!led_is_target(light, i)) {
            continue;
        }
        /* 亮度是输出层做缩放，不需要重跑动画 */
        led_state.rgb[i].brightness = brightness;
    }

    /* 让下一帧立刻重画一次，亮度变化不用等动画的下一个周期 */
    if (led_state.on_off == DEVICE_ON) {
        WS2812FX_trigger();
    }
}

/**
 * @brief 设置单颗/全部 RGB 灯的速度
 *
 * 功能：把百分比速度钳到 0 ~ 100 后写入目标灯的 speed。
 *       速度是段参数，必须重配段才生效：仅当处于七彩独立模式
 *       （LED_WORK_MODE_RGB）时置重配请求位；声控 / 手机麦模式的节奏由
 *       声音驱动，这里只记参数、不动段。
 *
 * @param light 0 ~ 3，或 LED_LIGHT_ALL 表示全部
 * @param speed 0 ~ 100（100 最快），大于 100 按 100 处理
 * @return 无
 *
 * 副作用：写 led_state.rgb[i].speed；条件调用 led_request_apply()（异步）。
 *         不直接碰 WS2812FX、不写 flash。
 * 调用线程：msg_task / led_effect_task。
 */
void led_set_speed(u8 light, u8 speed)
{
    u8 i;

    if (speed > 100) {
        speed = 100;
    }

    for (i = 0; i < LED_LIGHT_NUM; i++) {
        if (!led_is_target(light, i)) {
            continue;
        }
        led_state.rgb[i].speed = speed;
    }

    if (led_state.work_mode == LED_WORK_MODE_RGB) {
        led_request_apply(led_apply_mask_of(light));
    }
}

/**
 * @brief 选一个命名静态色（红/绿/蓝/青/黄/紫/白）
 *
 * 功能：只接受 0 ~ 6 的命名色（LED_COLOR_RED ~ LED_COLOR_WHITE）；把工作
 *       模式切回七彩独立模式，目标灯的模式置 LED_MODE_STATIC、颜色置该
 *       命名色，然后请求重配。遥控器的红/绿/蓝等按键走这里。
 *
 * @param light 0 ~ 3，或 LED_LIGHT_ALL
 * @param color 命名色 ID（见 led_color_t）；超过 LED_COLOR_WHITE 的自定义色 /
 *              手机麦色会被拒绝——自定义色请走 led_set_static_raw()
 * @return 无（颜色非法时静默返回，状态不变）
 *
 * 副作用：写 led_state.work_mode 与 led_state.rgb[i].mode / .color；
 *         调用 led_request_apply()。不写 flash。
 * 调用线程：msg_task / led_effect_task。
 */
void led_set_static_color(u8 light, led_color_t color)
{
    u8 i;

    if (color > LED_COLOR_WHITE) {
        return; // 只接受命名色；自定义色走 led_set_static_raw()
    }

    led_state.work_mode = LED_WORK_MODE_RGB;

    for (i = 0; i < LED_LIGHT_NUM; i++) {
        if (!led_is_target(light, i)) {
            continue;
        }
        led_state.rgb[i].mode = LED_MODE_STATIC;
        led_state.rgb[i].color = color;
    }

    led_request_apply(led_apply_mask_of(light));
}

/**
 * @brief 设置自定义静态色（任意 RGBW 四通道）
 *
 * 功能：把 r/g/b/w 写进 led_color_store.slot[i]（每颗灯一个槽），同时把
 *       目标灯切成 LED_MODE_STATIC + LED_COLOR_CUSTOM——静态色查表时就会
 *       取到这组自定义值；最后请求重配。app 调色盘 / 遥控器 RGBW 按键都
 *       走这里，led_set_white() 也复用它。
 *
 * @param light 0 ~ 3，或 LED_LIGHT_ALL
 * @param r     红 0 ~ 255
 * @param g     绿 0 ~ 255
 * @param b     蓝 0 ~ 255
 * @param w     白（SM16704PB 的 W 灯珠，直通、不参与 RGB 混色）0 ~ 255
 * @return 无
 *
 * 副作用：写 led_color_store.slot[0 ~ 3]（全部灯时 4 个槽写同一组值）与
 *         led_state.work_mode / rgb[i].mode / .color；调用
 *         led_request_apply()。不直接碰 WS2812FX、不写 flash。
 * 调用线程：msg_task（app 调色）/ led_effect_task（遥控器按键）。
 */
void led_set_static_raw(u8 light, u8 r, u8 g, u8 b, u8 w)
{
    u8 i;

    led_state.work_mode = LED_WORK_MODE_RGB;

    for (i = 0; i < LED_LIGHT_NUM; i++) {
        if (!led_is_target(light, i)) {
            continue;
        }
        /* 自定义色按灯存槽：全部灯时 4 个槽写同一组值 */
        led_color_store.slot[i].r = r;
        led_color_store.slot[i].g = g;
        led_color_store.slot[i].b = b;
        led_color_store.slot[i].w = w;

        led_state.rgb[i].mode = LED_MODE_STATIC;
        led_state.rgb[i].color = LED_COLOR_CUSTOM;
    }

    led_request_apply(led_apply_mask_of(light));
}

/**
 * @brief 白光：只点 W 通道，亮度用百分比表示
 *
 * 功能：把 0 ~ 100 的百分比换算成 0 ~ 255 的 W 值（percent*255/100），
 *       r/g/b 固定 0，再交给 led_set_static_raw() 落地（因此也会把灯切成
 *       静态自定义色并请求重配）。只点 W 可以让白光更干净，不会因 RGB 混白
 *       偏色。
 *
 * @param light   0 ~ 3，或 LED_LIGHT_ALL
 * @param percent 0 ~ 100（白度），大于 100 按 100 处理
 * @return 无
 *
 * 副作用：同 led_set_static_raw()。
 * 调用线程：msg_task / led_effect_task。
 */
void led_set_white(u8 light, u8 percent)
{
    if (percent > 100) {
        percent = 100;
    }
    led_set_static_raw(light, 0, 0, 0, (u8)((u16)percent * 255 / 100));
}

/**
 * @brief 上报用：把内部模式转回 app 协议模式号
 *
 * 功能：静态色时，自定义色返回 0xFE（LED_APP_MODE_CUSTOM_STATIC）、命名色
 *       返回颜色 ID 本身（0 ~ 6）；动态模式直接返回模式号（0x07 ~ 0x20）。
 *
 * @param light 灯索引 0 ~ 3（只接受单颗灯，不接受 LED_LIGHT_ALL）
 * @return app 模式号；light 越界返回 0
 *
 * 副作用：无（只读 led_state）。
 * 调用线程：msg_task（协议层组上报帧时调用）。
 */
u8 led_get_app_mode(u8 light)
{
    const rgb_light_cfg_t *cfg;

    if (light >= LED_LIGHT_NUM) {
        return 0;
    }

    cfg = &led_state.rgb[light];
    if (cfg->mode == LED_MODE_STATIC) {
        return (cfg->color == LED_COLOR_CUSTOM) ? LED_APP_MODE_CUSTOM_STATIC
                                                : (u8)cfg->color;
    }
    return (u8)cfg->mode;
}

/**
 * @brief 上报用：读某颗灯当前静态色的 RGB（丢弃 W）
 *
 * 功能：内部转调 led_get_static_rgbw()，把 W 通道丢掉，兼容只认 RGB 的
 *       app 上报格式。
 *
 * @param light 灯索引 0 ~ 3（不接受 LED_LIGHT_ALL）
 * @param r/g/b  输出：0 ~ 255；light 越界时全部写 0
 * @return 无
 *
 * 副作用：只写三个输出指针；不投递消息、不写 flash。
 * 调用线程：msg_task。
 */
void led_get_static_rgb(u8 light, u8 *r, u8 *g, u8 *b)
{
    u8 w;

    led_get_static_rgbw(light, r, g, b, &w);
}

/**
 * @brief 上报用：读某颗灯当前静态色的 RGBW
 *
 * 功能：仅当该灯处于 LED_MODE_STATIC 时，用 led_color_value_get() 取颜色
 *       （命名色查表 / 自定义色查 slot[light] / 手机麦色查 music 槽）；
 *       动态模式下没有静态色，四个通道都返回 0。
 *
 * @param light   灯索引 0 ~ 3（不接受 LED_LIGHT_ALL）
 * @param r/g/b/w 输出：0 ~ 255；light 越界时全部写 0
 * @return 无
 *
 * 副作用：只写四个输出指针；不投递消息、不写 flash。
 * 调用线程：msg_task。
 */
void led_get_static_rgbw(u8 light, u8 *r, u8 *g, u8 *b, u8 *w)
{
    const rgb_light_cfg_t *cfg;
    color_t color = {0, 0, 0, 0};

    if (light >= LED_LIGHT_NUM) {
        *r = *g = *b = *w = 0;
        return;
    }

    cfg = &led_state.rgb[light];
    if (cfg->mode == LED_MODE_STATIC) {
        color = led_color_value_get(cfg->color, light);
    }

    *r = color.r;
    *g = color.g;
    *b = color.b;
    *w = color.w;
}

/**
 * @brief 新的 app 协议：01 02 灯索引 总灯数
 *
 * 功能：记录"app 当前在控制哪颗灯"以及"这台机器有几颗灯"：
 *       active_light 会成为后续所有 app 指令的默认目标灯（见
 *       app_protocol_handler.c 的 app_cmd_light()），遥控器也跟随它；
 *       light_num 只用于给 app 上报，不参与灯效运算。
 *       带前缀的 01 02 ... 帧和不带前缀的 4 字节老格式都会走到这里。
 *
 * @param light 灯索引 0 ~ 3，LED_LIGHT_ALL(0xFF) 表示控制所有灯；
 *              其它值忽略（保持原 active_light 不变）
 * @param total 总灯数，合法范围 1 ~ 4（LED_LIGHT_NUM），超出范围忽略
 * @return 无
 *
 * 副作用：写 led_state.active_light / led_state.light_num。
 *         不发重配请求（只记录目标、不改灯效）、不投递消息、不写 flash。
 * 调用线程：msg_task（app 指令解析）。
 */
void led_set_light_target(u8 light, u8 total)
{
    if (total > 0 && total <= LED_LIGHT_NUM) {
        led_state.light_num = total;
    }

    if (light == LED_LIGHT_ALL || light < LED_LIGHT_NUM) {
        led_state.active_light = light;
    }
}

/****************************************************************** 流星灯 */
/**
 * @brief 流星灯开关
 *
 * 功能：按参数置 meteor.on_off，然后请求重配流星灯段（LED_APPLY_METEOR）。
 *       关闭时 led_meteor_apply() 会把效果换成 close_metemor，段内像素被清掉。
 *       流星灯开关与灯的总开关相互独立：总开关关灯时整条灯带被黑帧覆盖，
 *       但这里的开关状态不会被修改，下次开灯原样恢复。
 *
 * @param on DEVICE_ON 打开、DEVICE_OFF 关闭；其它值按关闭处理
 * @return 无
 *
 * 副作用：写 led_state.meteor.on_off；调用
 *         led_request_apply(LED_APPLY_METEOR)（异步）。不写 flash。
 * 调用线程：msg_task（app 指令）/ led_effect_task（遥控器）。
 */
void led_meteor_switch(u8 on)
{
    led_state.meteor.on_off = (on == DEVICE_ON) ? DEVICE_ON : DEVICE_OFF;
    led_request_apply(LED_APPLY_METEOR);
}

/**
 * @brief 设置流星灯模式
 *
 * 功能：只接受 app 协议的模式号 1 ~ 16（见 led_meteor_mode_t）：
 *       1 ~ 4 单流星/长尾/反向，5 ~ 14 追逐/堆积/上下半轮流，
 *       15 ~ 16 声控（灵敏度取 meteor.sensitivity）。越界静默忽略。
 *       仅当流星灯开着时才请求重配；关着只记参数，等开灯时生效。
 *
 * @param mode 1 ~ 16
 * @return 无
 *
 * 副作用：写 led_state.meteor.mode；条件调用
 *         led_request_apply(LED_APPLY_METEOR)。不写 flash。
 * 调用线程：msg_task / led_effect_task。
 */
void led_meteor_set_mode(u8 mode)
{
    if (mode < LED_METEOR_COMET || mode > LED_METEOR_SOUND_BURST) {
        return;
    }
    led_state.meteor.mode = (led_meteor_mode_t)mode;
    if (led_state.meteor.on_off == DEVICE_ON) {
        led_request_apply(LED_APPLY_METEOR);
    }
}

/**
 * @brief 设置流星灯速度
 *
 * @param speed 0 ~ 100（100 最快），大于 100 按 100 处理
 * @return 无
 *
 * 副作用：写 led_state.meteor.speed；流星灯开着时调用
 *         led_request_apply(LED_APPLY_METEOR)（速度是段参数，必须重配段）。
 *         不写 flash。
 * 调用线程：msg_task / led_effect_task。
 */
void led_meteor_set_speed(u8 speed)
{
    if (speed > 100) {
        speed = 100;
    }
    led_state.meteor.speed = speed;
    if (led_state.meteor.on_off == DEVICE_ON) {
        led_request_apply(LED_APPLY_METEOR);
    }
}

/**
 * @brief 设置流星灯动画的播放周期
 *
 * 功能：周期是"一轮动画之间"的间隔时间。period_cnt 由秒换算成毫秒
 *       （× 1000）供动画库在每轮结束时读取；mode_cycle 清零表示从"正在跑"
 *       重新开始计时。周期是动画运行时读取的，所以本函数不请求重配，
 *       下一轮自然生效；流星灯关着时也照样记录参数。
 *
 * @param period 周期，单位秒，合法范围 2 ~ 20；越界静默返回
 * @return 无
 *
 * 副作用：写 led_state.meteor.period / period_cnt / mode_cycle。
 *         不调用 led_request_apply、不投递消息、不写 flash。
 * 调用线程：msg_task / led_effect_task。
 */
void led_meteor_set_period(u8 period)
{
    if (period < 2 || period > 20) {
        return;
    }
    led_state.meteor.period = period;
    /* 周期按秒存一份给 app，按毫秒存一份给动画库（×1000） */
    led_state.meteor.period_cnt = (u16)period * 1000;
    led_state.meteor.mode_cycle = 0;
}

/**
 * @brief 设置流星灯亮度
 *
 * 功能：钳到 0 ~ 100 后写入 led_state.meteor_brightness。亮度只在输出层
 *       缩放（led_dim_byte），不用重配段；开灯时用 WS2812FX_trigger() 让
 *       下一帧立即按新亮度重画。
 *
 * @param brightness 0 ~ 100（百分比），大于 100 按 100 处理
 * @return 无
 *
 * 副作用：写 led_state.meteor_brightness；开灯时调用 WS2812FX_trigger()。
 *         不投递消息、不写 flash。
 * 调用线程：msg_task / led_effect_task。
 */
void led_meteor_set_brightness(u8 brightness)
{
    if (brightness > 100) {
        brightness = 100;
    }
    led_state.meteor_brightness = brightness;

    if (led_state.on_off == DEVICE_ON) {
        WS2812FX_trigger();
    }
}

/****************************************************************** 音乐/声控 */
/**
 * @brief 声控模式：设置声控动画（0 ~ 3）并切到声控工作模式
 *
 * 功能：music.mode 只保留 0 ~ 3 的有效值（> 3 一律当 0），同时把整组工作
 *       模式切成 LED_WORK_MODE_MUSIC，让 4 颗灯都跑声控动画
 *       （led_music_apply），最后请求整组重配。
 *       声控触发源由 mic_type 决定：手机麦用 app 下发数据，外麦用板上 mic
 *       采样（led_strip_voice.c 的 sound_handle() 每 10ms 一次）。
 *
 * @param mode 0 渐变 / 1 呼吸 / 2 静态 / 3 跳变；> 3 按 0 处理
 * @return 无
 *
 * 副作用：写 led_state.music.mode / work_mode；调用
 *         led_request_apply(LED_APPLY_ALL)（异步）。不写 flash。
 * 调用线程：msg_task（app 指令）/ led_effect_task（遥控器声控键）。
 */
void led_music_set_mode(u8 mode)
{
    if (mode > 3) {
        mode = 0;
    }
    led_state.music.mode = mode;
    led_state.work_mode = LED_WORK_MODE_MUSIC;
    led_request_apply(LED_APPLY_ALL);
}

/**
 * @brief 声控模式：选择麦克风来源
 *
 * 功能：只接受 PHONE_MIC(0) / EXTERIOR_MIC(1)，其它值一律当手机麦；同时
 *       切到声控工作模式并请求整组重配。
 *
 * @param type mic_type_t：PHONE_MIC 手机麦 / EXTERIOR_MIC 板上外麦
 * @return 无
 *
 * 副作用：写 led_state.music.mic_type / work_mode；调用
 *         led_request_apply(LED_APPLY_ALL)。不写 flash。
 * 调用线程：msg_task / led_effect_task。
 */
void led_music_set_mic_type(u8 type)
{
    led_state.music.mic_type =
        (type == EXTERIOR_MIC) ? EXTERIOR_MIC : PHONE_MIC;
    led_state.work_mode = LED_WORK_MODE_MUSIC;
    led_request_apply(LED_APPLY_ALL);
}

/**
 * @brief 设置声控灵敏度（RGB 声控、流星灯声控、电机声控共用一份）
 *
 * 功能：钳到 0 ~ 100 后同时写三处——music.sensitivity（RGB 声控）、
 *       meteor.sensitivity（流星灯声控模式 15/16）、motor_state.sensitivity
 *       （电机声控模式 0x05）。灵敏度越大越容易触发。
 *
 * @param sensitivity 0 ~ 100，大于 100 按 100 处理
 * @return 无
 *
 * 副作用：写 led_state.music.sensitivity / led_state.meteor.sensitivity /
 *         motor_state.sensitivity。不请求重配、不投递消息、不写 flash。
 * 调用线程：msg_task / led_effect_task（遥控器 +/- 调灵敏度）。
 */
void led_music_set_sensitivity(u8 sensitivity)
{
    if (sensitivity > 100) {
        sensitivity = 100;
    }
    led_state.music.sensitivity = sensitivity;
    led_state.meteor.sensitivity = sensitivity;
    motor_state.sensitivity = sensitivity;
}

/**
 * @brief 手机麦律动：记录手机下发的颜色并切到手机麦模式
 *
 * 功能：把 r/g/b 写进 led_color_store 的 music 槽
 *       （slot[LED_COLOR_MUSIC_SLOT]，4 颗灯共用），W 固定 0；把工作模式
 *       切成 LED_WORK_MODE_PHONE_MIC，让 4 颗灯都显示这个颜色并由手机持续
 *       驱动亮度；最后请求整组重配。
 *
 * @param r 红 0 ~ 255
 * @param g 绿 0 ~ 255
 * @param b 蓝 0 ~ 255
 * @return 无
 *
 * 副作用：写 led_color_store.slot[4] 与 led_state.work_mode；调用
 *         led_request_apply(LED_APPLY_ALL)。不写 flash。
 * 调用线程：msg_task（app 指令；协议层会先确认当前是手机麦模式）。
 */
void led_music_set_phone_color(u8 r, u8 g, u8 b)
{
    led_color_store.slot[LED_COLOR_MUSIC_SLOT].r = r;
    led_color_store.slot[LED_COLOR_MUSIC_SLOT].g = g;
    led_color_store.slot[LED_COLOR_MUSIC_SLOT].b = b;
    led_color_store.slot[LED_COLOR_MUSIC_SLOT].w = 0;
    led_state.work_mode = LED_WORK_MODE_PHONE_MIC;
    led_request_apply(LED_APPLY_ALL);
}

/****************************************************************** 初始化 */
/**
 * @brief 灯带初始化：驱动、WS2812FX 参数，以及"应用一次当前效果"
 *
 * 功能：
 *   1. led_strip_driver_init()：初始化两条灯带的 LEDC 控制器
 *      （RGB 灯 PB7 / 流星灯 PA7）和归零码时序；
 *   2. WS2812FX_init(LED_PIXEL_NUM = 16, NEO_RBGW)：按 16 个逻辑像素建表；
 *   3. WS2812FX_setBrightness(255)：动画一律按满亮度运算，亮度分级统一由
 *      输出层的 led_rgb_brightness_scale() / led_meteor_brightness_scale()
 *      做，避免库内部亮度与 app 亮度重复相除；
 *   4. 请求整组重配并就地处理一次：此时灯效线程还没创建，直接调用
 *      led_apply_now() 不会和 10ms 线程抢 WS2812FX。
 *
 * @param 无
 * @return 无
 *
 * 副作用：初始化硬件（GPIO / LEDC / DMA 通道）；写 WS2812FX 段参数并输出
 *         第一帧；不写 flash。
 * 调用线程：只能在 user_main() 里、创建线程之前调用一次
 *           （线程起来后再调用会和灯效线程争用 WS2812FX）。
 */
void led_strip_init(void)
{
    /* 两条灯带各自一个 LEDC 控制器：RGB 灯走 LEDC1(PB7)，流星灯走 LEDC0(PA7) */
    led_strip_driver_init(); // 两条灯带的 ledc 控制器

    /* 4 颗 RGBW + 12 颗流星灯共 16 个逻辑像素，通道排列 R/B/G/W（内部约定） */
    WS2812FX_init(LED_PIXEL_NUM, LED_PIXEL_SEQUENCE);
    WS2812FX_setBrightness(LED_FULL_BRIGHTNESS); // 亮度分级改到输出层做

    /* 此时线程还没启动，直接应用一次 */
    led_request_apply(LED_APPLY_ALL);
    led_apply_now();
}
