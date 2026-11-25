#ifndef __WS2812_BSP_H__
#define __WS2812_BSP_H__


#include "adafruit_typedef.h"

void ws281x_init(void);

void ws281x_show(unsigned char *pixels_pattern, uint16_t pattern_size);

unsigned long HAL_GetTick(void);

// 每10ms调用一次
void run_tick_per_10ms(void);



#endif
