#ifndef __LED_STRAND_EFFECT_H__
#define __LED_STRAND_EFFECT_H__

#include "cpu.h"
#include "led_strip_sys.h"
#include "led_strip_drive.h"
#include "WS2812FX.H"

/* ======================================================================
 * 文件：led_strand_effect.h
 * 层次：效果描述层（模式表 + 颜色工具 + 段配置接口）
 *
 * 三张常量表构成了"app 下发的模式号"到"WS2812FX 动画函数"的映射：
 *   1. led_effect_cfg_tbl[]        — 动画类型 -> 动画函数 + 段选项
 *   2. led_mode_cfg_tbl[]          — app 动态模式号 0x07~0x20 -> 动画 + 颜色池
 *   3. led_meteor_mode_cfg_tbl[]   — 流星灯模式号 1~16  -> 动画 + 段选项
 * 三张表都放在 .c 里，本头文件只暴露结构体定义和查询/应用接口。
 *
 * 注意：所有 WS2812FX 段的读写只能发生在灯效线程（led_task）；
 * 其它线程要改灯效，必须先 led_request_apply() 置标志，再由灯效线程执行。
 * ====================================================================== */

/* 声控效果一帧内使用的 ADC 采样点个数（历史音量窗口长度）：
   窗口越长，律动越平滑但反应越迟钝；具体用法见 led_strip_voice.c */
#define MAX_SOUND 10 // 声音ADC采集个数

/****************************************************************** 输出层颜色 */
/* 效果/输出层使用的 RGBW 颜色值。应用层只使用 led_color_t 颜色 ID，
   到这里才转成带 W 通道的输出颜色。
   四个通道各自 0 ~ 255，最终按 w<<24|r<<16|g<<8|b 打包成一个 u32 交给
   WS2812FX（打包顺序见 led_color_to_u32()）。
   W 与 R/G/B 是物理上独立的两组灯珠：
     - 想发"纯白"就只给 w（W 灯珠全亮，颜色最正、最省电流）；
     - 想发"混白"就给 r=g=b（三色混出来，偏暖/偏冷由三色比例决定）。 */
typedef struct
{
    u8 r;
    u8 g;
    u8 b;
    u8 w; // RGBW 灯珠的白色通道，直通输出（"纯白"只给 w）
} color_t;

/* 效果类型：把"某颗灯要跑哪种动画"抽象成一个编号，
   每颗 RGB 灯的模式编号和流星灯的模式编号最终都映射到这里。
   枚举值同时是 led_effect_cfg_tbl[] 的下标，顺序不能随意调整
   （LED_EFFECT_NUM 必须是最后一个，作为表长/越界判断用）。 */
typedef enum
{
    LED_EFFECT_STATIC = 0, // 静态色（app 模式 0~6 及自定义静态色 0xFE）
    LED_EFFECT_FLASH,      // 频闪：颜色池里的颜色轮流闪，占空比约 50%
    LED_EFFECT_JUMP,       // 跳变：颜色池里的颜色按固定节拍整颗切换
    LED_EFFECT_GRADUAL,    // 渐变：颜色池里的颜色之间平滑过渡
    LED_EFFECT_BREATH,     // 呼吸：亮度按 0->最亮->0 的曲线起伏（三角波式呼吸）
    LED_EFFECT_AUTO,       // 自动：交给动画库内置的自动循环模式

    LED_EFFECT_MUSIC_GRADUAL, // 声控渐变（色轮流动，触发时换色加快）
    LED_EFFECT_MUSIC_BREATH,  // 声控呼吸（呼吸曲线起伏，触发时换色重新起亮）
    LED_EFFECT_MUSIC_STATIC,  // 声控静态（常亮，触发时换成色轮下一个颜色）
    LED_EFFECT_MUSIC_TWINKLE, // 声控跳变（有声音亮、没声音灭）

    LED_EFFECT_OFF,        // 熄灭（动画内部输出全黑，但不改段参数）
    LED_EFFECT_STATIC_MAX, // 静态色（手机麦律动用）：按最大亮度显示指定颜色

    LED_EFFECT_NUM
} led_effect_type_t;

/* 一个效果 = 动画函数 + 段选项
   effect ：WS2812FX 的动画回调（mode_ptr，返回下一次调用的间隔毫秒数，
            由 WS2812FX_service() 按这个间隔调度）；
   options：段选项位域（定义见 WS2812FX.H）：
            bit7      REVERSE，动画反向；
            bit4~6    FADE_*，拖尾长度/衰减速度；
            bit3      GAMMA，做伽马校正；
            bit1~2    SIZE_*，每组灯珠的宽度（如 3 灯一组）；
            bit0      保留。 */
typedef struct
{
    mode_ptr effect;
    u8 options;
} led_effect_cfg_t;

/* app 的动态模式表：模式编号 0x07 ~ 0x20
   mode      ：app 协议模式号（led_mode_t，见 led_strip_sys.h）；
   effect    ：该类模式使用的动画类型（跳变/渐变/呼吸/频闪/蓝白…）；
   color_num ：颜色池里实际有效的颜色个数；
   colors    ：颜色池，每个颜色是 u32，打包格式固定为
               w<<24 | r<<16 | g<<8 | b（与 WS2812FX 的像素格式一致）。
               顺序对应 RGBW 的 R/G/B/W，不能按 RGB 顺序理解：
                 0x00FF0000 = 只有 R      0x0000FF00 = 只有 G
                 0x000000FF = 只有 B      0xFF000000 = 只有 W（纯白）
               数组长度固定 MAX_NUM_COLORS（=8，见 WS2812FX.H），
               没用到的槽位必须为 0（0 = 全黑）。 */
typedef struct
{
    led_mode_t mode;             // 模式（见 led_strip_sys.h）
    led_effect_type_t effect;    // 动画类型
    u8 color_num;                // 颜色数量
    u32 colors[MAX_NUM_COLORS];  // 颜色池（RGBW 32bit，w<<24|r<<16|g<<8|b）
} led_mode_cfg_t;

/* 流星灯模式表：模式编号 1 ~ 16
   流星灯是单色灯珠（每颗只有亮度），所以这里没有颜色池；
   effect   ：流星灯专用动画（WS2812FX_mode_comet_* / meteor_lights_*）；
   options  ：与 RGB 同一套段选项位域，流星灯最常用的是
              REVERSE（正/反方向）和 FADE_*（拖尾长度），
              FADE_FAST 尾巴短、FADE_SLOW 尾巴长。 */
typedef struct
{
    led_meteor_mode_t mode; // 模式（见 led_strip_sys.h）
    mode_ptr effect;        // 动画函数
    u8 options;             // 段选项
} led_meteor_mode_cfg_t;

/* ------------------------------------------------------------------
 * 取某个效果对应的动画函数和段选项
 * 参数：effect —— 效果类型，0 ~ LED_EFFECT_NUM-1
 * 返回：常量表中的表项指针（只读，不要释放/改写）；
 *       effect 越界时返回 NULL
 * 副作用：纯查表，O(1)，不碰 WS2812FX 段；任何线程都能调
 * ------------------------------------------------------------------ */
const led_effect_cfg_t *led_effect_cfg_get(led_effect_type_t effect);
/* ------------------------------------------------------------------
 * 取某个 app 动态模式对应的描述
 * 参数：mode —— app 协议模式号（led_mode_t）
 * 返回：匹配的表项指针（只读）；静态色/未定义模式号返回 NULL
 * 副作用：线性查表，最坏 O(表长)，表很小可忽略；
 *         不碰 WS2812FX 段；任何线程都能调
 * ------------------------------------------------------------------ */
const led_mode_cfg_t *led_mode_cfg_get(led_mode_t mode);
/* ------------------------------------------------------------------
 * 取某个流星灯模式对应的描述
 * 参数：mode —— app 协议流星灯模式号 1 ~ 16（led_meteor_mode_t）
 * 返回：匹配的表项指针（只读）；未定义模式号返回 NULL
 * 副作用：线性查表，不碰 WS2812FX 段；任何线程都能调
 * ------------------------------------------------------------------ */
const led_meteor_mode_cfg_t *led_meteor_mode_cfg_get(led_meteor_mode_t mode);

/* 颜色工具 */
/* 只用 R/G/B 组一个颜色，W 通道固定为 0（三色混白） */
color_t led_color_make(u8 r, u8 g, u8 b);
/* 把 color_t 打包成 WS2812FX 用的 u32：w<<24 | r<<16 | g<<8 | b */
u32 led_color_to_u32(color_t color);
/* 把上面那种 u32 拆回 color_t（模式表颜色池 -> 输出颜色的必经之路） */
color_t led_color_from_u32(u32 value);

/* ------------------------------------------------------------------
 * 把 colors 设置到指定段（内部按 WS2812FX 要求补齐到 MAX_NUM_COLORS 个）
 *
 * 参数：seg    —— 段号（LED_SEG_RGB_1 ~ LED_SEG_METEOR，见 led_strip_sys.h）
 *        colors —— color_t 颜色数组，按顺序写进段的 color[0..num-1]
 *        num    —— 颜色个数 0 ~ MAX_NUM_COLORS，超出按 MAX_NUM_COLORS 截断
 * 返回：无
 * 副作用：
 *   - 直接改 WS2812FX 段的 c_n（颜色数量）和 colors[]（8 个槽位全写），
 *     剩余槽位填 0（全黑）；
 *   - 不重置运行数据，也不触发输出，所以本函数不能单独用，
 *     必须跟着 led_segment_apply() 一起调；
 *   - 只能在灯效线程里调用（其它线程请走 led_request_apply()）。
 * ------------------------------------------------------------------ */
void led_segment_set_colors(u8 seg, const color_t *colors, u8 num);

/* ------------------------------------------------------------------
 * 给某一段配置效果（会清掉该段的运行数据，动画从头开始）
 *
 * 参数：seg       —— 段号（0 ~ LED_SEG_NUM-1）
 *        start/stop—— 该段的像素范围（逻辑像素编号，含两端）。
 *                    单颗 RGB 灯：start == stop == light_idx（0~3）；
 *                    流星灯：start = 4，stop = LED_PIXEL_NUM-1 = 15。
 *        effect_cfg      —— 效果描述（动画函数 + 段选项），为 NULL 或 effect 为空
 *                     时直接返回，不做任何修改
 *        speed     —— 段速度值（数值越小越快，单位是 ms/帧，即动画每帧的间隔）：
 *                    RGB 灯由 led_strip_sys.c 的 led_rgb_speed_value()
 *                    把 app 的 0~100 映射到 200（最快）~ 5000（最慢）；
 *                    流星灯由 led_meteor_speed_value() 映射到
 *                    30（最快）~ 330（最慢）。不要直接传 0~100。
 *                    注意实际帧间隔会被 SPEED_MIN（10ms）兜底放大。
 *        colors    —— 颜色池（color_t 数组），流星灯传白色一项即可
 *        color_num —— 颜色个数 1 ~ MAX_NUM_COLORS。
 *                     必须是 1 起：传 0 会让段的 c_n = 0，而动画里会用
 *                     counter_mode_step % c_n 取色，等于除以 0。
 * 返回：无
 * 副作用：
 *   - 改写 WS2812FX 段的 start/stop/mode/speed/options 和颜色池；
 *   - 清空该段的运行数据（counter/aux_param/next_time），动画从第 0 帧开始；
 *   - 置"动画运行中"标志，让 WS2812FX_service() 立刻按新参数出帧；
 *   - 只能在灯效线程里调用：led_strip_init() 在任务创建前直接调一次，
 *     之后统一由 led_apply_now() 在灯效线程里调。
 * ------------------------------------------------------------------ */
void led_segment_apply(u8 seg, u16 start, u16 stop,
                       const led_effect_cfg_t *effect_cfg, u16 speed,
                       const color_t *colors, u8 color_num);

#endif
