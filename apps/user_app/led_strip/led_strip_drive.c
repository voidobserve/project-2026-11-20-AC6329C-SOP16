#include "led_strip_drive.h"
#include "asm/adc_api.h"

/* ======================================================================
 * 文件：led_strip_drive.c
 * 层次：硬件输出层实现（LEDC 归零码驱动 + mic 采集脚）
 *
 * 两条物理灯带各占一个 LEDC 控制器：
 *   灯带 1（RGBW）  ：LEDC1 -> PB7 -> 9014 反相级 -> SM16704PB DIN，
 *                     4 颗级联，每颗 32bit（R/G/B/W），一帧 16 字节，
 *                     逻辑像素编号 0 ~ 3（一颗一段，见 led_strip_sys.h）；
 *   灯带 2（流星灯）：LEDC0 -> PA7 -> 12 颗单色灯珠，每颗 8bit，一帧 12 字节，
 *                     逻辑像素编号 4 ~ 15（合起来是同一个段 LED_SEG_METEOR）。
 *
 * 本文件只做"把字节流按归零码时序打到引脚上"，不关心模式/颜色/亮度；
 * 亮度缩放和通道重排在 ws281x_show() 里做，段参数在效果层做。
 * ====================================================================== */

/**************************  引脚分配  *************************/
/* 流星灯数据线：PA7 -> LEDC0，直接推 12 颗单色灯珠 */
#define LEDC_METEOR_PORT IO_PORTA_07 /* 流星灯控制信号输出 */
/* RGBW 数据线：PB7 -> LEDC1，经 9014 反相级驱动 4 颗级联 SM16704PB。
   9014 在此处当反相/电平搬移用：PB7 高 -> 9014 导通 -> DIN 被拉低，
   所以引脚的"空闲电平"和"码元极性"都要按反相来配（见下面的 idle_level/out_inv）。 */
#define LEDC_RGB_PORT    IO_PORTB_07 /* 归零码输出，驱动 4 颗级联 RGBW 灯 */

/* mic（声音采集）模拟输入脚：PA8 走 ADC 通道 AD_CH_PA8 */
#define MIC_PORT IO_PORTA_08
#define MIC_CH   AD_CH_PA8

/* RGBW 灯珠通道顺序，默认值见 RGB_LIGHT_ORDER_DEFAULT，可在初始化时修改：
   下标 = 送出的字节位置，值 = 逻辑像素内的通道号（0=R,1=G,2=B,3=W）。
   SM16704PB 为 R,G,B,W，保持默认即可；运行时整体改写可适配 GRBW 的灯珠。 */
u8 rgb_light_order[RGB_BYTES_PER_LED] = RGB_LIGHT_ORDER_DEFAULT;

/* -------------------------------------------------------------------------
 * 幻彩灯（4 颗 SM16704PB 级联）归零码时序
 * 依据规格书 IBIBZIV1.3 第 5 页：
 *
 *   码元周期 T  : >= 1200ns（800Kbps 标称 1250ns）
 *   0 码 T0H    : 200 ~ 400ns（典型 300）
 *   0 码 T0L    : >= 800ns（典型 900）
 *   1 码 T1H    : 800 ~ 1000ns（典型 900）
 *   1 码 T1L    : >= 200ns（典型 300）
 *   复位 Trst   : 低电平 >= 200us
 *
 * 9014 驱动级的最终固件参数（42ns 时基）：
 *   0 码 = 966ns 高 + 798ns 低 = 1764ns
 *   1 码 = 1554ns 高 + 798ns 低 = 2352ns
 * 低电平统一 798ns，是为了让 9014 的关断延迟一致；高电平已按 DIN 上
 * 实测的约 660ns 延迟预先加长，DIN 上看到的是规格内的 0/1 码。
 *
 * 注意：9014 是反相级，所以 idle_level=1、out_inv=1，DIN 上才是
 *       空闲低 + 正相归零码。流星灯本次暂不调整，保持原相位/时序。
 *
 * 时序参数与硬件强相关，改动前必须实测 DIN 波形，不要只按计算值调：
 *   - t_unit 是 LEDC 的时间基准（t_42ns = 42ns/单位），
 *     所有 *_cnt 都以它为单位，两个控制器必须用同一时基；
 *   - 0/1 码的"高电平个数"决定 DIN 上的窄脉冲宽度（0 码窄、1 码宽），
 *     "低电平个数"决定码元之间的间隔，两者共同决定码元周期；
 *   - idle_level / out_inv 决定帧内空闲时引脚停在哪一级、码元从哪个电平开始，
 *     它们是配合 9014 的反相特性选的：PB7 空闲高 -> 9014 导通 -> DIN 空闲低；
 *     PB7 每个码元先从低电平开始（out_inv=1）-> DIN 先从高电平开始，符合归零码；
 *   - t_rest_cnt 是帧与帧之间的复位（latch）时间：数据发完后引脚保持空闲电平
 *     840us，让所有灯珠把收到的数据锁存并重新等待新的帧头。
 *     规格只要求 >= 200us，这里留了 4 倍余量，低速动画下也绝对安全。
 * ------------------------------------------------------------------------- */
/* 9014 关断延迟补偿（DIN 实测定标）：
   低电平统一 19 个单位（798ns）后，DIN 上实测延迟约 660~670ns，
   且 0/1 码一致。高电平按 660ns 预补偿：
     0 码：23 个单位（966ns）→ DIN 上约 300ns（规格 200~400ns）
     1 码：37 个单位（1554ns）→ DIN 上约 890ns（规格 800~1000ns）
   DIN 上低电平约 798+660≈1460ns（0 码 ≥800、1 码 ≥200，均满足；
   规格只要求低电平 <20us，码元周期 ≥1200ns）。 */
/* 1 码：PB7 侧高电平 37 * 42ns = 1554ns，DIN 侧约 890ns（规格 800~1000ns） */
#define LEDC_TIMING_T1H_CNT 37 /* 1554ns -> DIN 约 890ns */
/* 两个码元共用的低电平长度 19 * 42ns = 798ns，保证 9014 关断延迟一致 */
#define LEDC_TIMING_T1L_CNT 19 /* 798ns  */
/* 0 码：PB7 侧高电平 23 * 42ns = 966ns，DIN 侧约 300ns（规格 200~400ns） */
#define LEDC_TIMING_T0H_CNT 23 /* 966ns  -> DIN 约 300ns */
/* 0 码的低电平与 1 码相同，同为 798ns */
#define LEDC_TIMING_T0L_CNT 19 /* 798ns  */

/**************************  流星灯（单色 8bit/颗）  *************************/
/* 本次只改幻彩灯：流星灯的相位和时序保持原样，待幻彩灯确认后再统一处理 */
/* LEDC0 控制器配置：PA7 推 12 颗单色灯珠（每颗 8bit，一帧 12 字节）
 *   index      = 0           使用 LEDC0
 *   port       = PA7         数据输出脚
 *   idle_level = 1           帧内空闲时引脚为高电平（与 RGB 通道同一套极性）
 *   out_inv    = 1           码元以反相极性输出（起始为低电平），
 *                            与 RGB 通道一致；本路暂未按 DIN 实测重新标定
 *   bit_inv    = 1           8 位镜像：每个字节先发最高位（归零码要求 MSB 先行）
 *   t_unit     = 42ns        时间基准，必须与 RGB 通道相同（两路共用时基）
 *   t1h/t1l    = 21 / 7      1 码：882ns 高 + 294ns 低 = 1176ns
 *   t0h/t0l    = 8 / 30      0 码：336ns 高 + 1260ns 低 = 1596ns
 *   t_rest_cnt = 20000       帧间复位 840us（规格 >= 200us）
 *   cbfun      = NULL        不注册中断回调：发送完成不通知应用层 */
static const struct ledc_platform_data ledc_meteor_data = {
    .index = LEDC_INDEX_METEOR, // 控制器号
    .port = LEDC_METEOR_PORT,   // 输出引脚
    .idle_level = 1,            // 保持原样：空闲高电平
    .out_inv = 1,               // 保持原样：反相
    .bit_inv = 1,               // 取数据时按 8 位镜像
    .t_unit = t_42ns,           // 时间单位
    .t1h_cnt = 21,              // 1码高电平 = 21 * 42ns = 882ns
    .t1l_cnt = 7,               // 1码低电平 = 7 * 42ns = 294ns
    .t0h_cnt = 8,               // 0码高电平 = 8 * 42ns = 336ns
    .t0l_cnt = 30,              // 0码低电平 = 30 * 42ns = 1260ns
    .t_rest_cnt = 20000,        // 复位信号 = 20000 * 42ns = 840us
    .cbfun = NULL,
};

/**************************  RGBW 灯（32bit/颗）  *************************/
/* 4 颗 SM16704PB 级联（U8 -> U9 -> U10 -> U11），每颗 32bit：
 * R7..R0 / G7..G0 / B7..B0 / W7..W0，高位在前（见规格书第 5 页）。
 * 两个控制器共用同一个时基（t_unit 必须一致）。
 *
 * LEDC1 控制器配置（PB7 经 9014 反相级 -> SM16704PB DIN）：
 *   idle_level = 1  PB7 空闲高 -> 9014 导通 -> DIN 空闲低（灯珠等待帧头）
 *   out_inv    = 1  PB7 每 bit 先低后高 -> 9014 反相后 DIN 先高后低，
 *                   即符合"高电平起始"的归零码；
 *                   out_inv 的反相与 9014 的反相相互抵消，DIN 上是正相
 *   bit_inv    = 1  8 位镜像，每字节 MSB 先发（SM16704PB 高位在前）
 *   t_unit     = 42ns（与流星灯同一时基）
 *   0/1 码的四个计数见 LEDC_TIMING_*，已按 9014 的 660ns 延迟预补偿
 *   t_rest_cnt = 20000  帧间复位 840us，远大于规格要求的 200us */
static const struct ledc_platform_data ledc_rgb_data = {
    .index = LEDC_INDEX_RGB,
    .port = LEDC_RGB_PORT,
    .idle_level = 1,  // 空闲高：9014 反相后 DIN 为低
    .out_inv = 1,     // 反相：9014 再反一次，DIN 为正相
    .bit_inv = 1,     // 8 位镜像 -> 每字节高位先发
    .t_unit = t_42ns, // 时间单位 42ns
    .t1h_cnt = LEDC_TIMING_T1H_CNT,
    .t1l_cnt = LEDC_TIMING_T1L_CNT,
    .t0h_cnt = LEDC_TIMING_T0H_CNT,
    .t0l_cnt = LEDC_TIMING_T0L_CNT,
    // .t1h_cnt = 21,
    // .t1l_cnt = 7,
    // .t0h_cnt = 8,
    // .t0l_cnt = 30,
    .t_rest_cnt = 20000, // 复位信号 = 20000 * 42ns = 840us（>=200us）
    .cbfun = NULL,
};

/* ------------------------------------------------------------------
 * 初始化两条灯带的 LEDC 控制器（只配置硬件，不发数据、不点灯）
 *
 * 参数：无
 * 返回：无
 * 副作用：
 *   - 占用 LEDC0 + PA7、LEDC1 + PB7；
 *   - 两次 ledc_init() 各自完成寄存器配置与（内部）引脚复用；
 *   - 不操作 WS2812FX 段/像素缓冲，与灯效无关；
 *   - 只调一次，且必须在灯效线程启动前（led_strip_init() 内部调用）。
 * ------------------------------------------------------------------ */
void led_strip_driver_init(void)
{
    ledc_init(&ledc_meteor_data);
    ledc_init(&ledc_rgb_data);
}

/* ------------------------------------------------------------------
 * 输出一帧 RGBW 灯数据（非阻塞，上一帧没发完则丢弃本帧）
 *
 * 参数：
 *   buf     —— 4 字节/灯的字节流（R,G,B,W 顺序，高位先发）；
 *              长度必须 >= led_num * RGB_BYTES_PER_LED
 *   led_num —— 灯珠个数 1 ~ RGB_LIGHT_NUM（正常为 4）
 *
 * 返回：无
 * 副作用：
 *   - 通过 ledc_send_bits_isr() 启动 LEDC1 中断发送，
 *     total_bits = 灯珠数 * 4 字节 * 8 位 = 128bit（4 颗时），函数立即返回；
 *   - 最后一个参数 again_cnt = 0 表示"只发一次"，不重复发送；
 *   - 上一帧未发完则本帧丢弃，不做排队；
 *   - 不操作 WS2812FX 段；调用点：ws281x_show()（灯效线程）。
 * ------------------------------------------------------------------ */
void led_strip_send_rgb(const u8 *buf, u8 led_num)
{
    ledc_send_bits_isr(LEDC_INDEX_RGB, (u8 *)buf,
                       (u32)led_num * RGB_BYTES_PER_LED * 8, 0);
}

/* ------------------------------------------------------------------
 * 输出一帧流星灯数据（非阻塞，上一帧没发完则丢弃本帧）
 *
 * 参数：
 *   buf     —— 1 字节/灯的字节流（该灯亮度，高位先发）；
 *              长度必须 >= led_num * METEOR_BYTES_PER_LED
 *   led_num —— 灯珠个数 1 ~ METEOR_LED_NUM（正常为 12）
 *
 * 返回：无
 * 副作用：
 *   - 启动 LEDC0 中断发送，total_bits = 灯珠数 * 1 字节 * 8 位 = 96bit（12 颗时）；
 *   - again_cnt = 0：只发一次；
 *   - 与 RGB 通道完全独立，可同时发送；未发完则丢弃；
 *   - 不操作 WS2812FX 段；调用点：ws281x_show()（灯效线程）。
 * ------------------------------------------------------------------ */
void led_strip_send_meteor(const u8 *buf, u8 led_num)
{
    ledc_send_bits_isr(LEDC_INDEX_METEOR, (u8 *)buf,
                       (u32)led_num * METEOR_BYTES_PER_LED * 8, 0);
}

/*********************************  mic 采集脚  *********************************/
/* ------------------------------------------------------------------
 * mic 采样脚初始化：PA8 / AD_CH_PA8
 *
 * 参数：无
 * 返回：无
 * 副作用：
 *   - adc_add_sample_ch() 把 PA8 加入 ADC 采样通道表；
 *   - PA8 配成高阻模拟输入（gpio_set_die=0 关数字输入、方向=输入、
 *     gpio_set_pull_down=0 关下拉），防止数字口影响 mic 偏置；
 *   - 与灯效段无关，可在 user_main() 里调一次。
 * ------------------------------------------------------------------ */
void mic_gpio_init(void)
{
    adc_add_sample_ch(MIC_CH); // 注意：初始化AD_KEY之前，先初始化ADC
    gpio_set_die(MIC_PORT, 0);
    gpio_set_direction(MIC_PORT, 1);
    gpio_set_pull_down(MIC_PORT, 0);
}

/* ------------------------------------------------------------------
 * 读一次 mic 的 ADC 采样值
 *
 * 参数：无
 * 返回：AD_CH_PA8 的原始采样值（u16，截断自 adc_get_value() 的 32bit 返回值）
 * 副作用：
 *   - 触发一次 ADC 采样/读取，耗时可忽略；
 *   - 不操作灯效/段；在灯效线程里由 sound_handle() 每 10ms 调一次。
 * ------------------------------------------------------------------ */
u16 mic_sample_get(void)
{
    return adc_get_value(MIC_CH);
}
