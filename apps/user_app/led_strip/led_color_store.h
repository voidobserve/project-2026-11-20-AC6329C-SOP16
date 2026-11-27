#ifndef __LED_COLOR_STORE_H__
#define __LED_COLOR_STORE_H__

#include "led_strip_sys.h"
#include "led_strand_effect.h"

/* 自定义颜色表：一个缓冲区同时存放"每颗灯的静态色"和"手机麦律动色"。
   命名色不占存储，由 led_color_value_get() 查固定表；本表只存需要由
   app / 遥控器改写的自定义颜色，并随参数一起存 flash。

   应用层只持有 led_color_t 颜色 ID，不接触这里的 RGBW 数值。 */
#define LED_COLOR_MUSIC_SLOT LED_LIGHT_NUM // 手机麦律动色在表里的下标

typedef struct
{
    color_t slot[LED_LIGHT_NUM + 1]; // 0 ~ 3：每颗灯的静态色；4：手机麦律动色
} led_color_store_t;

extern led_color_store_t led_color_store;

/* 颜色 ID -> 输出层 RGBW：
   命名色查固定表；LED_COLOR_CUSTOM 取 slot[light_idx]；LED_COLOR_MUSIC 取 slot[4] */
color_t led_color_value_get(led_color_t id, u8 light_idx);

#endif
