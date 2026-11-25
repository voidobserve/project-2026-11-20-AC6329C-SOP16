#include "led_strip_drive.h"
#include "asm/adc_api.h"

/**************************  引脚分配  *************************/
#define LEDC_METEOR_PORT IO_PORTA_07 /* 流星灯控制信号输出 */
#define LEDC_RGB_PORT    IO_PORTB_07 /* 归零码输出，驱动 4 颗级联 RGBW 灯 */

#define MIC_PORT IO_PORTA_08
#define MIC_CH   AD_CH_PA8

/* RGBW 灯珠通道顺序，默认值见 RGB_LIGHT_ORDER_DEFAULT，可在初始化时修改 */
u8 rgb_light_order[RGB_BYTES_PER_LED] = RGB_LIGHT_ORDER_DEFAULT;

/**************************  流星灯（单色 8bit/颗）  *************************/
static const struct ledc_platform_data ledc_meteor_data = {
    .index = LEDC_INDEX_METEOR, // 控制器号
    .port = LEDC_METEOR_PORT,   // 输出引脚
    // .idle_level = 0,            // 当前帧的空闲电平，0：低电平
    // .out_inv = 0,               // 起始电平，0：高电平开始
    .idle_level = 1,     // 当前帧的空闲电平，0：低电平
    .out_inv = 1,        // 起始电平，0：高电平开始
    .bit_inv = 1,        // 取数据时按 8 位镜像
    .t_unit = t_42ns,    // 时间单位
    .t1h_cnt = 21,       // 1码高电平 = 21 * 42ns = 882ns
    .t1l_cnt = 7,        // 1码低电平 = 7 * 42ns = 294ns
    .t0h_cnt = 8,        // 0码高电平 = 8 * 42ns = 336ns
    .t0l_cnt = 30,       // 0码低电平 = 30 * 42ns = 1260ns
    .t_rest_cnt = 20000, // 复位信号 = 20000 * 42ns = 840us
    .cbfun = NULL,
};

/**************************  RGBW 灯（32bit/颗）  *************************/
/* 两个控制器共用同一个时基（t_unit 必须一致），
   时序计数值可以各自独立；若实测 RGBW 灯珠对时序更敏感，只改这里即可 */
static const struct ledc_platform_data ledc_rgb_data = {
    .index = LEDC_INDEX_RGB,
    .port = LEDC_RGB_PORT,
    // .idle_level = 0,
    // .out_inv = 0,
    .idle_level = 1,
    .out_inv = 1,
    .bit_inv = 1,
    .t_unit = t_42ns,
    .t1h_cnt = 21,
    .t1l_cnt = 7,
    .t0h_cnt = 8,
    .t0l_cnt = 30,
    .t_rest_cnt = 20000,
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
