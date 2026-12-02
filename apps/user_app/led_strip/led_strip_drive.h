
#ifndef __LED_STRIP_DRIVE_H__
#define __LED_STRIP_DRIVE_H__

#include "board_ac632n_demo_cfg.h"
#include "asm/gpio.h"
#include "asm/ledc.h"

/* ======================================================================
 * 文件：led_strip_drive.h
 * 层次：最底层的"硬件输出层"（LEDC 归零码驱动 + mic 采集脚）
 *
 * 本工程有两条互相独立的物理灯带，各占一个 LEDC 控制器：
 *   灯带 1（RGBW）：PB7 -> 9014 反相级 -> SM16704PB DIN
 *                   4 颗级联 RGBW 灯，每颗 32bit（R/G/B/W 各 8bit）
 *   灯带 2（流星灯）：PA7 -> 12 颗单色灯珠，每颗 8bit（只有亮度）
 *
 * 本文件只描述"灯珠数量、通道顺序、引脚与控制器编号、发送接口"这些硬件
 * 事实；模式、颜色、动画属于 led_strand_effect.h / led_strip_sys.h，
 * 三层之间不要互相越界（驱动层不认识"段"，效果层不碰寄存器）。
 * ====================================================================== */

/* ------------------------- 灯珠/灯带硬件参数 ------------------------- */
/* 级联的 RGBW 灯珠数量（归零码，每颗 32bit）
 * 4 颗 SM16704PB 串联：U8 -> U9 -> U10 -> U11，数据从 DIN 进、从 DOUT 出，
 * 逐级下传；所以 4 颗共用一帧 4 * 4 = 16 字节数据，中间不能断帧。
 * 改灯珠数量时，像素编号（见下文）和 led_strip_sys.c 里的段划分会自动跟着变。 */
#define RGB_LIGHT_NUM     4
/* 一颗 RGBW 灯珠占 4 字节：R、G、B、W 各 1 字节（每字节高位先发）。
 * 不能改成 3：SM16704PB 是 32bit 器件，少发 8bit 会让整条带子错位甚至不亮。 */
#define RGB_BYTES_PER_LED 4

/* 流星灯灯珠数量（单色归零码，每颗 8bit）
 * 12 颗单色灯珠，一帧 12 字节；单颗只有 RGBW 灯 1/4 的数据量（8bit vs 32bit）。 */
#define METEOR_LED_NUM       12
/* 一颗流星灯珠占 1 字节：整字节就是该灯的亮度（0 = 灭，255 = 最亮）。 */
#define METEOR_BYTES_PER_LED 1

/* 逻辑像素编号：0 ~ 3 给 RGBW 灯，4 起给流星灯。
   两条灯带是两条物理数据线，逻辑像素只是软件里的统一编号：
   WS2812FX 内部只有一套 0 ~ LED_PIXEL_NUM-1 的线性像素缓冲，
   输出时由 ws281x_show() 按这里的编号把缓冲拆回两条物理灯带。
   因此像素编号与 LEDC 控制器/引脚无关，纯粹是数组下标；
   效果层的段 start/stop 也用这套编号（见 led_strip_sys.c 的 LED_SEG_*）。 */
#define RGB_PIXEL_NUM      RGB_LIGHT_NUM
#define METEOR_PIXEL_FIRST RGB_PIXEL_NUM
#define LED_PIXEL_NUM      (RGB_LIGHT_NUM + METEOR_LED_NUM)

/* 灯珠线序：RGBW 四个通道在数据线上的先后顺序，取 Adafruit_NeoPixel.H 里的
   NEO_* 类型宏（NEO_WBGR / NEO_RGBW / NEO_GRBW / NEO_RBGW / NEO_BGRW ...）。

   *** 换灯珠型号、改板导致线序变化时，只改这一行 ***
     - 本工程现用 SM16704PB 模组：W,B,G,R -> NEO_WBGR（默认）
     - SM16704PB 规格书标称：R,G,B,W -> NEO_RGBW
     - SK6812 / WS2812B-RGBW 常见：G,R,B,W -> NEO_GRBW

   注意：
     1) 必须选 4 字节的 RGBW 类型，不能用 NEO_RGB / NEO_GRB 这种 3 字节的，
        否则 pixels[] 每像素只有 3 字节，而输出层按 4 字节读写会越界；
        led_strip_sys.c 里有编译期检查（#error）。
     2) 运行期还可以被 flash 里的 led_state.pixel_order 覆盖（留给以后 BLE 改线序），
        没有存过覆盖值时就用这里的默认值。
     3) NEO_* 的数值只在 led_strip_sys.c 里展开（那里 include 了 Adafruit_NeoPixel.H），
        本头文件不需要 include 它。

   详见 docs/用户区域功能与流程.md §2.5。 */
#define LED_PIXEL_SEQUENCE NEO_WBGR

/* 两个 ledc 控制器的编号（芯片内有 LEDC0 / LEDC1 两路独立的归零码发生器）
   两路可以各自发送、互不阻塞，所以 RGBW 灯和流星灯能各跑各的动画帧。
   注意：两路共用同一个时基，ledc_platform_data.t_unit 必须一致。 */
#define LEDC_INDEX_METEOR 0 /* PA7：流星灯 */
#define LEDC_INDEX_RGB    1 /* PB7：RGB 灯 */

/* ------------------------------------------------------------------
 * 初始化两条灯带的 LEDC 控制器（只配置硬件，不发数据、不点灯）
 *
 * 参数：无
 * 返回：无
 * 副作用：
 *   - 占用 LEDC0 + PA7（流星灯）、LEDC1 + PB7（RGBW 灯）两组硬件资源；
 *   - 内部对两份 ledc_platform_data 各调用一次 ledc_init()，寄存器配置生效；
 *   - 不操作 WS2812FX 的段/像素缓冲，与灯效无关；
 *   - 只在 led_strip_init() 里调用一次，且必须在灯效线程启动之前调用，
 *     线程跑起来之后不要再重配 LEDC。
 * ------------------------------------------------------------------ */
void led_strip_driver_init(void);

/* ------------------------------------------------------------------
 * 输出一帧 RGBW 灯数据（非阻塞，上一帧没发完则丢弃本帧）
 *
 * 参数：
 *   buf     —— 数据缓冲，每颗灯 4 字节，已按灯珠线序排好（由 ws281x_show()
 *              按 led_pixel_order[] 重排，高位先发），建议 4 字节对齐；
 *              长度必须 >= led_num * RGB_BYTES_PER_LED
 *   led_num —— 灯珠个数，1 ~ RGB_LIGHT_NUM（正常为 RGB_LIGHT_NUM = 4）
 *
 * 返回：无。被丢弃时静默失败，没有返回值/状态可查。
 *
 * 副作用：
 *   - 启动 LEDC1 的归零码发送，由中断逐位搬数据，函数立即返回；
 *   - 上一帧还没发完时本帧直接丢弃（不排队），因此调用间隔不要小于
 *     一帧的发送时间（4 颗 * 32bit = 128bit，按当前时序约 0.3ms）；
 *   - 不操作 WS2812FX 段；唯一调用点是 ws281x_show()，
 *     也就是灯效线程（led_task -> WS2812FX_service）。
 * ------------------------------------------------------------------ */
void led_strip_send_rgb(const u8 *buf, u8 led_num);
/* ------------------------------------------------------------------
 * 输出一帧流星灯数据（非阻塞，上一帧没发完则丢弃本帧）
 *
 * 参数：
 *   buf     —— 数据缓冲，每颗灯 1 字节（该灯亮度 0 ~ 255，高位先发），
 *              长度必须 >= led_num * METEOR_BYTES_PER_LED
 *   led_num —— 灯珠个数，1 ~ METEOR_LED_NUM（正常为 METEOR_LED_NUM = 12）
 *
 * 返回：无。
 *
 * 副作用：
 *   - 启动 LEDC0 的归零码发送，由中断逐位搬数据，函数立即返回；
 *   - 上一帧未发完则丢弃本帧（不排队）；一帧 12 * 8 = 96bit，约 0.15ms；
 *   - 与 RGB 通道完全独立，两路可以同时发送；
 *   - 不操作 WS2812FX 段；调用点同样是 ws281x_show()（灯效线程）。
 * ------------------------------------------------------------------ */
void led_strip_send_meteor(const u8 *buf, u8 led_num);

/* ------------------------------------------------------------------
 * mic（声音采集）采样脚初始化：PA8 / AD_CH_PA8
 *
 * 参数：无
 * 返回：无
 * 副作用：
 *   - 把 AD_CH_PA8 加入 ADC 采样通道表（adc_add_sample_ch）；
 *   - 把 PA8 配成高阻输入（关数字输入、方向=输入、关下拉），
 *     避免数字口干扰 mic 的模拟电平；
 *   - 必须在 ADC / AD_KEY 初始化之前调用（ADC 通道表要先建好）；
 *   - 与灯效段无关；在 user_main() 里调用一次。
 * ------------------------------------------------------------------ */
void mic_gpio_init(void);
/* ------------------------------------------------------------------
 * 读一次 mic 的 ADC 采样值
 *
 * 参数：无
 * 返回：ADC 原始采样值（u16，截断自 adc_get_value() 的 32bit 返回值）；
 *       本项目按 0 ~ 1000 视为有效范围，>= 1000 认为硬件异常
 *       （见 led_strip_voice.c 的 SOUND_ADC_ERR_MAX）
 * 副作用：触发一次 AD_CH_PA8 采样，耗时可忽略；
 *         不操作灯效/段；在灯效线程里由 sound_handle() 每 10ms 调一次。
 * ------------------------------------------------------------------ */
u16 mic_sample_get(void);

#endif
