#include "led_strip_drive.h"
#include "asm/adc_api.h"

/**************************  引脚分配  *************************/
#define LEDC_METEOR_PORT IO_PORTA_07 /* 流星灯控制信号输出 */
#define LEDC_RGB_PORT    IO_PORTB_07 /* 归零码输出，驱动 4 颗级联 RGBW 灯 */

#define MIC_PORT IO_PORTA_08
#define MIC_CH   AD_CH_PA8

/* RGBW 灯珠通道顺序，默认值见 RGB_LIGHT_ORDER_DEFAULT，可在初始化时修改 */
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
 * ------------------------------------------------------------------------- */
/* 9014 关断延迟补偿（DIN 实测定标）：
   低电平统一 19 个单位（798ns）后，DIN 上实测延迟约 660~670ns，
   且 0/1 码一致。高电平按 660ns 预补偿：
     0 码：23 个单位（966ns）→ DIN 上约 300ns（规格 200~400ns）
     1 码：37 个单位（1554ns）→ DIN 上约 890ns（规格 800~1000ns）
   DIN 上低电平约 798+660≈1460ns（0 码 ≥800、1 码 ≥200，均满足；
   规格只要求低电平 <20us，码元周期 ≥1200ns）。 */
#define LEDC_TIMING_T1H_CNT 37 /* 1554ns -> DIN 约 890ns */
#define LEDC_TIMING_T1L_CNT 19 /* 798ns  */
#define LEDC_TIMING_T0H_CNT 23 /* 966ns  -> DIN 约 300ns */
#define LEDC_TIMING_T0L_CNT 19 /* 798ns  */

/**************************  流星灯（单色 8bit/颗）  *************************/
/* 本次只改幻彩灯：流星灯的相位和时序保持原样，待幻彩灯确认后再统一处理 */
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
 * 两个控制器共用同一个时基（t_unit 必须一致）。 */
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

void led_strip_driver_init(void)
{
    ledc_init(&ledc_meteor_data);
    ledc_init(&ledc_rgb_data);
}

void led_strip_send_rgb(const u8 *buf, u8 led_num)
{
    ledc_send_bits_isr(LEDC_INDEX_RGB, (u8 *)buf,
                       (u32)led_num * RGB_BYTES_PER_LED * 8, 0);
}

void led_strip_send_meteor(const u8 *buf, u8 led_num)
{
    ledc_send_bits_isr(LEDC_INDEX_METEOR, (u8 *)buf,
                       (u32)led_num * METEOR_BYTES_PER_LED * 8, 0);
}

/*********************************  mic 采集脚  *********************************/
void mic_gpio_init(void)
{
    adc_add_sample_ch(MIC_CH); // 注意：初始化AD_KEY之前，先初始化ADC
    gpio_set_die(MIC_PORT, 0);
    gpio_set_direction(MIC_PORT, 1);
    gpio_set_pull_down(MIC_PORT, 0);
}

u16 mic_sample_get(void)
{
    return adc_get_value(MIC_CH);
}
