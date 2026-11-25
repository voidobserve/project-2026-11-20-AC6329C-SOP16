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
 * 归零码时序（两条灯带一致，按 SM16704PB 规格书 IBIBZIV1.3 第 5 页）
 *
 *   码元周期 T  : >= 1200ns（800Kbps 标称 1250ns）
 *   0 码 T0H    : 200 ~ 400ns（典型 300）
 *   0 码 T0L    : >= 800ns（典型 900）
 *   1 码 T1H    : 800 ~ 1000ns（典型 900）
 *   1 码 T1L    : >= 200ns（典型 300）
 *   复位 Trst   : 低电平 >= 200us
 *
 * 用 42ns 时基实现（8/22/22/8）：
 *   0 码 = 336ns 高 + 924ns 低 = 1260ns
 *   1 码 = 924ns 高 + 336ns 低 = 1260ns
 * 两种码元周期一致，且全部落在规格范围内。
 *
 * 注意：idle_level 必须是 0（复位/帧间空闲为低电平），out_inv 必须是 0
 *       （不反相）。反相 + 空闲高电平不是 SM16704 的协议，芯片不会响应。
 * ------------------------------------------------------------------------- */
#define LEDC_TIMING_T1H_CNT 22 /* 924ns */
#define LEDC_TIMING_T1L_CNT 8  /* 336ns */
#define LEDC_TIMING_T0H_CNT 8  /* 336ns */
#define LEDC_TIMING_T0L_CNT 22 /* 924ns */

/**************************  流星灯（单色 8bit/颗）  *************************/
static const struct ledc_platform_data ledc_meteor_data = {
    .index = LEDC_INDEX_METEOR, // 控制器号
    .port = LEDC_METEOR_PORT,   // 输出引脚
    .idle_level = 0,            // 空闲电平：低（复位码要求低电平）
    .out_inv = 0,               // 不反相
    .bit_inv = 1,               // 8 位镜像 -> 每字节高位先发
    .t_unit = t_42ns,           // 时间单位 42ns
    .t1h_cnt = LEDC_TIMING_T1H_CNT,
    .t1l_cnt = LEDC_TIMING_T1L_CNT,
    .t0h_cnt = LEDC_TIMING_T0H_CNT,
    .t0l_cnt = LEDC_TIMING_T0L_CNT,
    .t_rest_cnt = 20000, // 复位信号 = 20000 * 42ns = 840us（>=200us）
    .cbfun = NULL,
};

/**************************  RGBW 灯（32bit/颗）  *************************/
/* 4 颗 SM16704PB 级联（U8 -> U9 -> U10 -> U11），每颗 32bit：
 * R7..R0 / G7..G0 / B7..B0 / W7..W0，高位在前（见规格书第 5 页）。
 * 两个控制器共用同一个时基（t_unit 必须一致）。 */
static const struct ledc_platform_data ledc_rgb_data = {
    .index = LEDC_INDEX_RGB,
    .port = LEDC_RGB_PORT,
    .idle_level = 0,  // 空闲电平：低（复位码要求低电平）
    .out_inv = 0,     // 不反相
    .bit_inv = 1,     // 8 位镜像 -> 每字节高位先发
    .t_unit = t_42ns, // 时间单位 42ns
    .t1h_cnt = LEDC_TIMING_T1H_CNT,
    .t1l_cnt = LEDC_TIMING_T1L_CNT,
    .t0h_cnt = LEDC_TIMING_T0H_CNT,
    .t0l_cnt = LEDC_TIMING_T0L_CNT,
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
