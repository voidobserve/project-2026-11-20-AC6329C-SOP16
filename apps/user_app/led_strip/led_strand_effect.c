#include "system/includes.h"
#include "led_strand_effect.h"
#include "led_strip_drive.h"
#include "led_strip_sys.h"
#include "ws2812fx_effect.h"

/* ======================================================================
 * 文件：led_strand_effect.c
 * 层次：效果描述层实现（三张模式表 + 颜色工具 + 段配置接口）
 *
 * 三张表把"app 下发的模式号"翻译成 WS2812FX 的"动画函数 + 段选项"：
 *   led_effect_cfg_tbl[]      效果类型(12 项) -> 动画函数
 *   led_mode_cfg_tbl[]        RGB 动态模式 0x07~0x20 -> 动画 + 颜色池
 *   led_meteor_mode_cfg_tbl[] 流星灯模式 1~16 -> 动画 + 段选项
 *
 * 表都是 const，放在 flash 里，运行时不改写；查询接口只返回只读指针。
 * 真正写 WS2812FX 段的只有文件末尾两个接口，且只能在灯效线程里调用。
 * ====================================================================== */

/* 每个"效果类型"对应的动画函数和段选项。
   亮度分级不在这里做（在输出层统一做），所以动画都按满亮度运算 */
/* 表项格式：{动画函数, 段选项}，下标就是 led_effect_type_t，顺序必须与枚举一致。
 *
 * 普通彩色模式（静态/频闪/跳变/渐变/呼吸/自动）：NO_OPTIONS，
 *   即正方向、无拖尾、无 gamma、单灯为一组 —— 整段同色，看起来最"干净"。
 * 四种声控模式：SIZE_MEDIUM | FADE_XSLOW，
 *   SIZE_MEDIUM = SIZE_* 分组宽度"每 3 颗灯为一组"，
 *   FADE_XSLOW  = FADE_* 淡出档位 5（档位越大每帧衰减越少、拖尾越长），
 *   这两个位是动画库给声控效果配套的标准选项；
 *   注意当前这 4 个声控函数（ws2812fx_effect.c 的 colorful_lights_sound_*）
 *   都是"整段填充 + 返回固定间隔（10/50/100ms）"，并不读取分组/拖尾位，
 *   取色也走 WS2812FX_color_wheel() 的色轮而不是颜色池，
 *   所以这两项对本工程观感没有实际影响，保留原值只为与动画库用法一致。
 * LED_EFFECT_OFF 用 colorful_lights_effect_close()，
 *   它只把像素刷黑，不改段参数，所以关灯后仍能保留原来的模式配置。 */
static const led_effect_cfg_t led_effect_cfg_tbl[LED_EFFECT_NUM] = {
    /* 静态色：整段固定显示颜色池第 1 个颜色（app 模式 0~6 / 0xFE 走这里） */
    [LED_EFFECT_STATIC] = {colorful_lights_static, NO_OPTIONS},
    /* 频闪：颜色池里的颜色按固定节拍亮/灭交替 */
    [LED_EFFECT_FLASH] = {colorful_lights_flash, NO_OPTIONS},
    /* 跳变：颜色池里的颜色整颗硬切换，没有过渡（跳变与渐变的区别就在这里） */
    [LED_EFFECT_JUMP] = {colorful_lights_jump, NO_OPTIONS},
    /* 渐变：颜色池里相邻两色之间按色比插值过渡（过渡速度由段速度决定） */
    [LED_EFFECT_GRADUAL] = {colorful_lights_gradual, NO_OPTIONS},
    /* 呼吸：亮度按 0->最亮->0 的曲线起伏（七色呼吸/蓝白呼吸也用它，靠颜色池换色） */
    [LED_EFFECT_BREATH] = {colorful_lights_breathing, NO_OPTIONS},
    /* 自动：函数内部用状态机自己轮换子效果（频闪 -> 呼吸 -> …… 循环），
       不需要外部再改段参数 */
    [LED_EFFECT_AUTO] = {colorful_lights_auto, NO_OPTIONS},
    /* 声控渐变：颜色沿色轮连续流动，每次声音触发时色轮步进加快（换色更快） */
    [LED_EFFECT_MUSIC_GRADUAL] = {colorful_lights_sound_gradual_max_brightness,
                                  SIZE_MEDIUM | FADE_XSLOW},
    /* 声控呼吸：亮度按固定呼吸曲线起伏，声音触发时换一个色轮颜色并重新起亮 */
    [LED_EFFECT_MUSIC_BREATH] = {colorful_lights_sound_breath_max_brightness,
                                 SIZE_MEDIUM | FADE_XSLOW},
    /* 声控静态：两次触发之间保持常亮，声音触发时换成色轮上的下一个颜色 */
    [LED_EFFECT_MUSIC_STATIC] = {colorful_lights_sound_static_max_brightness,
                                 SIZE_MEDIUM | FADE_XSLOW},
    /* 声控跳变：有声音就亮、没声音就灭（每次触发换色），观感像跟着声音闪烁 */
    [LED_EFFECT_MUSIC_TWINKLE] = {colorful_lights_sound_twinkle_max_brightness,
                                  SIZE_MEDIUM | FADE_XSLOW},
    /* 熄灭：只把像素刷黑，不改段参数，所以下次开灯还能沿用原模式 */
    [LED_EFFECT_OFF] = {colorful_lights_effect_close, NO_OPTIONS},
    /* 手机麦律动：按最大亮度显示指定颜色，颜色由上层每帧下发 */
    [LED_EFFECT_STATIC_MAX] = {colorful_lights_static_max_brightness,
                               NO_OPTIONS},
};

/* app 的动态模式表：模式编号 0x07 ~ 0x20
   颜色池里的颜色按 RGBW 32bit 存放（w<<24 | r<<16 | g<<8 | b） */
/* 表项格式：{模式号, 动画类型, 颜色个数, {颜色池...}}
 *
 * 颜色池的 32bit 打包格式（与 WS2812FX 的像素格式完全一致）：
 *      bit31~24 = W    bit23~16 = R    bit15~8 = G    bit7~0 = B
 * 即 w<<24 | r<<16 | g<<8 | b，四个通道各 8bit，顺序是 RGBW 而不是 RGB：
 *      RED        = 0x00FF0000 -> r=0xFF（只有红色通道）
 *      GREEN      = 0x0000FF00 -> g=0xFF
 *      BLUE       = 0x000000FF -> b=0xFF
 *      WHITE      = 0xFFFFFFFF -> r=g=b=w=0xFF（三色 + W 全开，偏亮偏冷）
 *      PURE_WHITE = 0xFF000000 -> 只有 W=0xFF（纯白只点 W 灯珠，颜色最正）
 *      YELLOW     = 0x00FFFF00 -> r=g=0xFF
 *      CYAN       = 0x0000FFFF -> g=b=0xFF
 *      PURPLE     = 0x00FF00FF -> r=b=0xFF
 * 因为 W 在 bit31~24、R/G/B 在低 24 位，三者位域互不重叠，
 * 所以 "BLUE | PURE_WHITE" = 0xFF0000FF 表示"同时点亮 B 通道和 W 通道"，
 * 即蓝白混色（下面 0x1E/0x20 就用了这个技巧）。
 *
 * 颜色池顺序决定动画的配色顺序，比如三色跳变按 蓝->绿->红 循环；
 * color_num 必须与花括号里实际写的颜色个数一致，多写的会被忽略。
 *
 * ---- 模式分组说明 ----
 *   0x07/0x08        跳变：整颗硬切，节拍由段速度决定
 *   0x09/0x0A        渐变：颜色之间平滑过渡（彩虹色按色轮顺序排）
 *   0x0B ~ 0x11      呼吸：单色亮度起伏（红/绿/蓝/青/黄/紫/白）
 *   0x12 ~ 0x14      双向渐变：两色互相过渡（红绿/蓝红/绿蓝）
 *   0x15 ~ 0x1C      频闪：颜色快速亮灭（七彩/单色）
 *   0x1D             七色呼吸：颜色在呼吸的同时轮换
 *   0x1E ~ 0x20      蓝白系：蓝白呼吸 / 蓝白渐变 / 蓝(白)三色呼吸 */
static const led_mode_cfg_t led_mode_cfg_tbl[] = {
    /* ---- 跳变类：3 色跳变（红/绿/蓝），最经典的跑马灯 ---- */
    {LED_MODE_JUMP_RGB, LED_EFFECT_JUMP, 3, {BLUE, GREEN, RED}},
    /* ---- 跳变类：7 色跳变（彩虹 7 色） ---- */
    {LED_MODE_JUMP_RAINBOW,
     LED_EFFECT_JUMP,
     7,
     {BLUE, GREEN, RED, WHITE, YELLOW, CYAN, PURPLE}},
    /* ---- 渐变类：3 色渐变 ---- */
    {LED_MODE_GRADUAL_RGB, LED_EFFECT_GRADUAL, 3, {BLUE, GREEN, RED}},
    /* ---- 渐变类：7 色渐变（彩虹过渡） ---- */
    {LED_MODE_GRADUAL_RAINBOW,
     LED_EFFECT_GRADUAL,
     7,
     {BLUE, GREEN, RED, WHITE, YELLOW, CYAN, PURPLE}},
    /* ---- 呼吸类：单色呼吸（红/绿/蓝/青/黄/紫） ----
     * 每项只有 1 个颜色，亮度曲线由呼吸动画负责；
     * 白色呼吸用 PURE_WHITE（只点 W 通道），不是 WHITE，
     * 这样白光更纯、不会因三色混白而偏色/偏亮。 */
    {LED_MODE_BREATH_RED, LED_EFFECT_BREATH, 1, {RED}},
    {LED_MODE_BREATH_GREEN, LED_EFFECT_BREATH, 1, {GREEN}},
    {LED_MODE_BREATH_BLUE, LED_EFFECT_BREATH, 1, {BLUE}},
    {LED_MODE_BREATH_CYAN, LED_EFFECT_BREATH, 1, {CYAN}},
    {LED_MODE_BREATH_YELLOW, LED_EFFECT_BREATH, 1, {YELLOW}},
    {LED_MODE_BREATH_PURPLE, LED_EFFECT_BREATH, 1, {PURPLE}},
    {LED_MODE_BREATH_WHITE, LED_EFFECT_BREATH, 1, {PURE_WHITE}},
    /* ---- 双色渐变类：两色之间来回过渡 ---- */
    {LED_MODE_GRADUAL_RED_GREEN, LED_EFFECT_GRADUAL, 2, {RED, GREEN}},
    {LED_MODE_GRADUAL_BLUE_RED, LED_EFFECT_GRADUAL, 2, {BLUE, RED}},
    {LED_MODE_GRADUAL_GREEN_BLUE, LED_EFFECT_GRADUAL, 2, {GREEN, BLUE}},
    /* ---- 频闪类：7 色频闪 + 单色频闪（亮灭交替，占空比约 1:1） ---- */
    {LED_MODE_FLASH_RAINBOW,
     LED_EFFECT_FLASH,
     7,
     {BLUE, GREEN, RED, WHITE, YELLOW, CYAN, PURPLE}},
    {LED_MODE_FLASH_RED, LED_EFFECT_FLASH, 1, {RED}},
    {LED_MODE_FLASH_GREEN, LED_EFFECT_FLASH, 1, {GREEN}},
    {LED_MODE_FLASH_BLUE, LED_EFFECT_FLASH, 1, {BLUE}},
    {LED_MODE_FLASH_CYAN, LED_EFFECT_FLASH, 1, {CYAN}},
    {LED_MODE_FLASH_YELLOW, LED_EFFECT_FLASH, 1, {YELLOW}},
    {LED_MODE_FLASH_PURPLE, LED_EFFECT_FLASH, 1, {PURPLE}},
    {LED_MODE_FLASH_WHITE, LED_EFFECT_FLASH, 1, {PURE_WHITE}},
    /* ---- 呼吸类：7 色呼吸（呼吸的同时颜色轮换） ---- */
    {LED_MODE_BREATH_RAINBOW,
     LED_EFFECT_BREATH,
     7,
     {BLUE, GREEN, RED, WHITE, YELLOW, CYAN, PURPLE}},
    /* ---- 蓝白系：蓝白呼吸 ----
     * 只有 1 个颜色，但它是 "BLUE | PURE_WHITE" = B 通道 + W 通道同时亮，
     * 视觉上是偏冷的蓝白（W 灯珠提供白底，B 提供蓝调）。 */
    {LED_MODE_BREATH_BLUE_WHITE, LED_EFFECT_BREATH, 1, {BLUE | PURE_WHITE}},
    /* ---- 蓝白系：蓝白渐变（纯蓝 <-> 纯白 两色过渡） ---- */
    {LED_MODE_GRADUAL_BLUE_WHITE,
     LED_EFFECT_GRADUAL,
     2,
     {BLUE, PURE_WHITE}},
    /* ---- 蓝白系：蓝 / 纯白 / 蓝白混合 三色呼吸 ---- */
    {LED_MODE_BREATH_BLUE_WHITE_MIX,
     LED_EFFECT_BREATH,
     3,
     {BLUE, PURE_WHITE, BLUE | PURE_WHITE}},
};

/* 流星灯模式表：模式编号 1 ~ 16 */
/* 表项格式：{模式号, 动画函数, 段选项}
 * 流星灯是单色灯珠（只有亮度，没有颜色池），效果全靠"亮点位置 + 拖尾"表现。
 * 拖尾由 FADE_* 档位决定：动画每帧把整段往目标色衰减一次，
 * 档位越大每帧衰减越少 -> 尾巴越长（见 ws2812fx_tool.c 的 FADE_RATE 用法）：
 *   FADE_FAST  衰减快、拖尾短 —— 流星小而利落
 *   FADE_MEDIUM 中等拖尾
 *   FADE_SLOW  衰减慢、拖尾长 —— 大流星/慢速扫过
 *   REVERSE    动画方向反过来（从灯带尾部往头部跑），与"正向"模式成对出现
 *   声控两项（15/16）由声音触发，不按固定节拍跑，所以用 NO_OPTIONS。 */
static const led_meteor_mode_cfg_t led_meteor_mode_cfg_tbl[] = {
    /* 1：单流星（短尾、正向） */
    {LED_METEOR_COMET, WS2812FX_mode_comet_1_with_max_brightness,
     FADE_FAST}, // 单流星
    /* 2：单流星长尾（同一动画，只把拖尾调长） */
    {LED_METEOR_COMET_LONG, WS2812FX_mode_comet_1_with_max_brightness,
     FADE_SLOW}, // 单流星（长尾）
    /* 3：单流星反向（短尾、从尾往头跑） */
    {LED_METEOR_COMET_REVERSE, WS2812FX_mode_comet_1_with_max_brightness,
     FADE_FAST | REVERSE}, // 单流星（反向）
    /* 4：单流星反向长尾 */
    {LED_METEOR_COMET_LONG_REVERSE, WS2812FX_mode_comet_1_with_max_brightness,
     FADE_SLOW | REVERSE}, // 单流星（反向，长尾）
    /* 5：整条带逐颗填满、再逐颗清空（一波接一波的"堆积流水"） */
    {LED_METEOR_COMET_4, WS2812FX_mode_comet_4_with_max_brightness,
     NO_OPTIONS}, // 堆积流水
    /* 6/7：两段亮点互相追逐（正/反） */
    {LED_METEOR_CHASE, meteor_lights_chase_with_max_brightness,
     NO_OPTIONS}, // 两段追逐
    {LED_METEOR_CHASE_REVERSE, meteor_lights_chase_with_max_brightness,
     REVERSE}, // 两段追逐（反向）
    /* 8/9：灯带前后半段轮流点亮（正/反） */
    {LED_METEOR_HALF_FLOW, meteor_lights_half_flow_with_max_brightness,
     FADE_MEDIUM}, // 上下半轮流
    {LED_METEOR_HALF_FLOW_REVERSE, meteor_lights_half_flow_with_max_brightness,
     REVERSE | FADE_MEDIUM}, // 上下半轮流（反向）
    /* 10/11：单点流水，尾迹逐渐堆积不消失（正/反） */
    {LED_METEOR_SINGLE_FLOW_STACK,
     meteor_lights_single_flow_and_stack_with_max_brightness,
     NO_OPTIONS}, // 单点流水 + 堆积
    {LED_METEOR_SINGLE_FLOW_STACK_REVERSE,
     meteor_lights_single_flow_and_stack_with_max_brightness,
     REVERSE}, // 单点流水 + 堆积（反向）
    /* 12/13：整段逐颗填充成"流水堆积"效果（正/反） */
    {LED_METEOR_STACK_FLOW, meteor_lights_stack_flow_with_max_brightness,
     NO_OPTIONS}, // 堆积流水
    {LED_METEOR_STACK_FLOW_REVERSE, meteor_lights_stack_flow_with_max_brightness,
     REVERSE}, // 堆积流水（反向）
    /* 14：正向 + 反向两股流水同时进行（两端向中间/中间向两端） */
    {LED_METEOR_STACK_FLOW_BOTH,
     meteor_lights_stack_flow_plus_reverse_with_max_brightness,
     NO_OPTIONS}, // 正向 + 反向堆积流水
    /* 15/16：声控流星（单发 / 连发），由音量触发发射，不受段速度控制 */
    {LED_METEOR_SOUND_COMET, meteor_with_max_brightness,
     NO_OPTIONS}, // 声控：单发流星
    {LED_METEOR_SOUND_BURST, music_meteor3_with_max_brightness,
     NO_OPTIONS}, // 声控：连发流星
};

/* ------------------------------------------------------------------
 * 取某个效果类型对应的动画函数和段选项
 *
 * 参数：effect —— 效果类型（0 ~ LED_EFFECT_NUM-1）
 * 返回：指向常量表项的只读指针；越界时返回 NULL（调用者必须判空）
 * 副作用：纯查表 O(1)，不碰 WS2812FX 段，任何线程可调
 * ------------------------------------------------------------------ */
const led_effect_cfg_t *led_effect_cfg_get(led_effect_type_t effect)
{
    if (effect >= LED_EFFECT_NUM) {
        return NULL; // 越界保护：枚举值是表下标，越界会读到别的常量
    }
    return &led_effect_cfg_tbl[effect];
}

/* ------------------------------------------------------------------
 * 取某个 app 动态模式对应的描述（动画类型 + 颜色池）
 *
 * 参数：mode —— app 协议模式号（led_mode_t，0x07 ~ 0x20）
 * 返回：匹配表项的只读指针；静态色(0x00)或未定义模式号返回 NULL
 * 副作用：线性查找，表长 26，代价可忽略；不碰 WS2812FX 段
 * ------------------------------------------------------------------ */
const led_mode_cfg_t *led_mode_cfg_get(led_mode_t mode)
{
    u8 i;
    for (i = 0; i < ARRAY_SIZE(led_mode_cfg_tbl); i++) {
        if (led_mode_cfg_tbl[i].mode == mode) {
            return &led_mode_cfg_tbl[i];
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------
 * 取某个流星灯模式对应的描述（动画函数 + 段选项）
 *
 * 参数：mode —— app 协议流星灯模式号 1 ~ 16（led_meteor_mode_t）
 * 返回：匹配表项的只读指针；未定义模式号返回 NULL
 * 副作用：线性查找，表长 16；不碰 WS2812FX 段
 * ------------------------------------------------------------------ */
const led_meteor_mode_cfg_t *led_meteor_mode_cfg_get(led_meteor_mode_t mode)
{
    u8 i;
    for (i = 0; i < ARRAY_SIZE(led_meteor_mode_cfg_tbl); i++) {
        if (led_meteor_mode_cfg_tbl[i].mode == mode) {
            return &led_meteor_mode_cfg_tbl[i];
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------
 * 用 R/G/B 组一个颜色，W 通道固定 0
 *
 * 参数：r/g/b —— 各通道亮度 0 ~ 255
 * 返回：color_t（w = 0，即"三色混白"而不是纯白灯珠）
 * 副作用：无（纯值运算，不碰硬件/段）
 * ------------------------------------------------------------------ */
color_t led_color_make(u8 r, u8 g, u8 b)
{
    color_t color;
    color.r = r;
    color.g = g;
    color.b = b;
    color.w = 0;
    return color;
}

/* ------------------------------------------------------------------
 * 把 color_t 打包成 WS2812FX 使用的 32bit 颜色
 *
 * 参数：color —— 各通道 0 ~ 255
 * 返回：w<<24 | r<<16 | g<<8 | b（顺序固定为 W,R,G,B 从高到低，
 *       与 WS2812FX_setPixelColor() 的拆包顺序一致）
 * 副作用：无（纯值运算）
 * ------------------------------------------------------------------ */
u32 led_color_to_u32(color_t color)
{
    return ((u32)color.w << 24) | ((u32)color.r << 16) | ((u32)color.g << 8) |
           (u32)color.b;
}

/* ------------------------------------------------------------------
 * 把 32bit 颜色拆回 color_t（模式表颜色池 -> 输出颜色的必经之路）
 *
 * 参数：value —— w<<24 | r<<16 | g<<8 | b 格式的 32bit 颜色
 * 返回：color_t（每通道 8bit，多余的位被掩掉）
 * 副作用：无（纯值运算）
 * ------------------------------------------------------------------ */
color_t led_color_from_u32(u32 value)
{
    color_t color;
    color.w = (value >> 24) & 0xFF;
    color.r = (value >> 16) & 0xFF;
    color.g = (value >> 8) & 0xFF;
    color.b = value & 0xFF;
    return color;
}

/**
 * @brief 设置某一段的颜色池
 *
 * @param seg    段号
 * @param colors 颜色
 * @param num    颜色数量（0 ~ MAX_NUM_COLORS）
 *
 * 副作用：
 *   - 直接改 WS2812FX 段的 c_n（有效颜色数）和 colors[]（8 个槽位全写）；
 *   - 不重置运行数据、不触发输出，必须配合 led_segment_apply() 使用；
 *   - 只能在灯效线程里调用（其它线程请走 led_request_apply()）。
 */
void led_segment_set_colors(u8 seg, const color_t *colors, u8 num)
{
    u32 color_buf[MAX_NUM_COLORS];
    u8 i;

    /* 超长截断：段的颜色池只有 MAX_NUM_COLORS（=8）个槽位 */
    if (num > MAX_NUM_COLORS) {
        num = MAX_NUM_COLORS;
    }

    /* WS2812FX_setColors() 固定读 MAX_NUM_COLORS 个，这里必须补齐 */
    /* 有效颜色按 RGBW 32bit 打包；剩余槽位填 0（全黑），
       避免沿用上一次配置残留的颜色被动画误用。 */
    for (i = 0; i < MAX_NUM_COLORS; i++) {
        color_buf[i] = (i < num) ? led_color_to_u32(colors[i]) : 0;
    }

    /* 先告诉段"有几个有效颜色"，再整表拷入颜色池；
       两步都是纯赋值，关键是二者必须匹配：c_n 大于实际写入的颜色个数时，
       动画按 c_n 取模会取到填 0 的（黑的）槽位，看起来就是"少了几种颜色"。 */
    WS2812FX_set_coloQty(seg, num);
    WS2812FX_setColors(seg, color_buf);
}

/**
 * @brief 给某一段配置效果，动画从头开始跑
 *
 * @param seg       段号
 * @param start     起始像素
 * @param stop      结束像素
 * @param effect_cfg      效果（动画函数 + 段选项）
 * @param speed     段速度值
 * @param colors    颜色池
 * @param color_num 颜色数量
 *
 * 尺寸约定（本工程只有 5 个段，见 led_strip_sys.h 的 LED_SEG_*）：
 *   - 单颗 RGB 灯：段 0~3，start == stop == 灯号（0~3），1 颗像素/段；
 *   - 流星灯：段 4，start = METEOR_PIXEL_FIRST(4)，stop = LED_PIXEL_NUM-1(15)。
 * 速度约定：speed 是"段速度值"（数值越小越快），不是 app 的 0~100 百分比；
 *   RGB 灯 200 ~ 5000，流星灯 30 ~ 330，由调用者先映射好。
 *
 * 副作用：
 *   - 改写段参数 start/stop/mode/speed/options 和颜色池；
 *   - 清空该段运行数据，动画从第 1 帧重新开始（换模式不会接续旧进度）；
 *   - 置"动画运行中"标志，让 WS2812FX_service() 立刻按新参数出帧；
 *   - 只能在灯效线程里调用（led_strip_init 在任务创建前调一次）。
 */
void led_segment_apply(u8 seg, u16 start, u16 stop,
                       const led_effect_cfg_t *effect_cfg, u16 speed,
                       const color_t *colors, u8 color_num)
{
    /* 空指针保护：模式表查不到时上层传 NULL 进来，直接放弃本次配置 */
    if (!effect_cfg || !effect_cfg->effect) {
        return;
    }

    /* 先配段参数：color 传 0，真正的颜色池随后由 led_segment_set_colors()
       整表覆盖（这样 8 个槽位都是确定的，不会残留上一组颜色）。
       这一步还会把段加入活动段列表，否则后面的 resetRuntime 找不到它。 */
    WS2812FX_setSegment_colorOptions(seg, start, stop, effect_cfg->effect,
                                     /*color=*/0, speed, effect_cfg->options);
    led_segment_set_colors(seg, colors, color_num);
    /* 清运行数据（counter_mode_step/call、aux_param、next_time），
       让动画从第 0 帧开始；不清理会接着上次的进度，换效果时看起来像"跳帧" */
    WS2812FX_resetSegmentRuntime(seg);
    /* 重新拉起动画调度（关灯时被 stop 过，重配效果必须重新置运行标志） */
    WS2812FX_running_flag_set();
}
