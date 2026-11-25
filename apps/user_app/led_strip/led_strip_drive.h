
#ifndef led_strip_drive_h
#define led_strip_drive_h

#include "board_ac632n_demo_cfg.h"
#include "asm/gpio.h"
#include "asm/ledc.h"

/* ------------------------- 灯珠/灯带硬件参数 ------------------------- */
/* 级联的 RGBW 灯珠数量（归零码，每颗 32bit） */
#define RGB_LIGHT_NUM     4
#define RGB_BYTES_PER_LED 4

/* 流星灯灯珠数量（单色归零码，每颗 8bit） */
#define METEOR_LED_NUM       12
#define METEOR_BYTES_PER_LED 1

/* 逻辑像素编号：0 ~ 3 给 RGBW 灯，4 起给流星灯。
   两条灯带是两条物理数据线，逻辑像素只是软件里的统一编号 */
#define RGB_PIXEL_NUM      RGB_LIGHT_NUM
#define METEOR_PIXEL_FIRST RGB_PIXEL_NUM
#define LED_PIXEL_NUM      (RGB_LIGHT_NUM + METEOR_LED_NUM)

/* RGBW 灯珠的通道顺序：送出的第 0/1/2/3 个字节分别取逻辑像素的哪个通道。
   默认 WS2812B-RGBW / SK6812-RGBW 为 GRBW，若实物是别的顺序，在初始化时改
   rgb_light_order[] 即可 */
#define RGB_LIGHT_ORDER_DEFAULT {1, 0, 2, 3} /* G, R, B, W */
extern u8 rgb_light_order[RGB_BYTES_PER_LED];

/* 两个 ledc 控制器的编号 */
#define LEDC_INDEX_METEOR 0 /* PA7：流星灯 */
#define LEDC_INDEX_RGB    1 /* PB7：RGB 灯 */

void led_strip_driver_init(void);

/* 输出一帧数据（非阻塞，上一帧没发完则丢弃本帧） */
void led_strip_send_rgb(const u8 *buf, u8 led_num);
void led_strip_send_meteor(const u8 *buf, u8 led_num);

void mic_gpio_init(void);
u16 mic_sample_get(void);

#endif
