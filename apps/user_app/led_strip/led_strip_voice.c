#include "led_strip_voice.h"
#include "asm/adc_api.h"
#include "led_strip_drive.h"
#include "led_strip_sys.h"
#include "one_wire.h"
#include "WS2812FX.H"
#include "user_config.h"

/* ==========================================================================
 * 文件功能：mic 声控采样 + 声控触发分发
 *
 * 一、采样通路
 *     mic 接在 PA8，led_strip_drive.c 的 mic_gpio_init() 把该脚配成模拟输入：
 *         adc_add_sample_ch(MIC_CH)   // MIC_CH = AD_CH_PA8，把 PA8 加入 ADC 采样通道
 *         gpio_set_die(MIC_PORT, 0)   // 关数字输入，避免数字门电路吃掉模拟信号
 *         gpio_set_direction(MIC_PORT, 1)
 *         gpio_set_pull_down(MIC_PORT, 0)  // 关下拉，否则会改变 mic 偏置
 *     所以这里是"ADC 采样"方式：每个周期调用 mic_sample_get() 读一次
 *     adc_get_value(MIC_CH) 的原始码值（不用 GPIO 比较器，也就没有电平抖动问题）。
 *
 * 二、采样周期
 *     sound_handle() 由 led_task 线程每 10ms 调用一次（app_tick_10ms 每 10ms
 *     post 一次 led_tick_sem，led_task 醒来后依次跑 rf24_key_handle ->
 *     sound_handle -> led_apply_now -> run_tick_per_10ms -> WS2812FX_service）。
 *     即采样率约 100Hz：既能抓住拍手/鼓点这类瞬态，又不会把 CPU 占满。
 *     下面的所有"点数"只有在 10ms 周期下才等于注释里写的毫秒数。
 *
 * 三、判据（三层平均 + 一个百分比门限）
 *     adc_v[20]   最近 20 个采样点（200ms 短窗）      -> 先求一次平均
 *     adc_avrg[10] 最近 10 次短窗平均（2s 中窗）      -> 再求一次平均
 *     adc_total[15] 最近 15 次中窗平均（30s 历史窗）  -> 只做记录/调试
 *     adc_sum / adc_sum_n  上电以来的长期平均（预热 2000 点后变成滑动平均）
 *     门限：adc * sensitivity / 100 > 长期平均  ->  认为"这一拍有声音"
 *           sensitivity 越大越容易触发；sensitivity = 0 时永不触发。
 *
 * 四、三路输出（互相独立，可同时触发）
 *     RGB 灯   : 总开关开 + work_mode == 声控模式 -> 置标志 + 通知动画库
 *     电机     : 总开关开 + motor 模式 == 音乐律动 -> 只置标志（由电机线程取走）
 *     流星灯   : 流星灯开 + 模式 15/16（声控单发/连发）-> 用自己的灵敏度二次判定
 * ========================================================================== */

/* 采样相关 */
#define SOUND_SAMPLE_N    20   // 滑动窗口里的采样点个数
#define SOUND_AVRG_N      10   // 平均值窗口个数
#define SOUND_TOTAL_N     15   // 历史平均值个数
#define SOUND_WARMUP_N    2000 // 上电后先累积多少个采样点再开始判断
#define SOUND_ADC_ERR_MAX 1000 // ADC 值超过该值认为硬件异常

/* 上面四个窗口在 10ms 采样周期下的实际时长（改周期必须同步理解这些含义）：
 *   SOUND_SAMPLE_N  = 20  -> 20 x 10ms  = 200ms  短窗，抓"这一拍"
 *   SOUND_AVRG_N    = 10  -> 10 x 200ms = 2s     中窗，平滑掉单点毛刺
 *   SOUND_TOTAL_N   = 15  -> 15 x 2s    = 30s    历史窗，只作记录，不参与判据
 *   SOUND_WARMUP_N  = 2000-> 2000 x 10ms = 20s   预热期，用于建立长期平均
 * SOUND_ADC_ERR_MAX 是硬件自检门限：mic 电路虚焊/短路时 ADC 会顶到接近满量程，
 * 超过 1000（正常语音环境底噪在几百量级）就认为这一路不可信，直接丢弃该次采样。 */

static volatile u8 flag_sound_triggered_in_colorful_lights =
    0;                                                        // RGB 灯声控触发
static volatile u8 flag_sound_triggered_in_meteor_lights = 0; // 流星灯声控触发
static volatile u8 flag_sound_triggered_in_motor = 0;         // 电机声控触发

/* 三个标志分别对应三路消费者：
 *   RGB 灯标志是"整帧有效"：本帧所有 RGB 段调用 get_xxx() 时都只读，
 *   帧末由 WS2812FX_service() 调用 sound_triggered_by_colorful_lights_clear() 统一清零；
 *   流星灯标志只有一个段消费，仍由 get_xxx() 读后即清；
 *   电机的标志由电机线程 motor_music_rulation_mode_handle() 读取后
 *   显式调用 sound_triggered_by_motor_clear() 清零。
 * 三个标志都由 led_task 线程写，也基本由 led_task 线程读，
 * 加 volatile 是为了防止编译器把它优化进寄存器导致读到旧值。 */

// 获取 RGB 灯的声控结果
/* 功能：读取"RGB 灯被声音触发"标志（只读，不清零）
 * 参数：无
 * 返回：1 表示本帧有过触发，0 表示没有
 * 副作用：不清零：一帧里 4 个 RGB 段都要读到同一次触发，
 *         清零由 WS2812FX_service() 在帧末调用
 *         sound_triggered_by_colorful_lights_clear() 完成；
 *         不阻塞、不投递消息；运行在 led_task 线程（动画库取标志时调用） */
u8 get_sound_triggered_by_colorful_lights(void)
{
    return flag_sound_triggered_in_colorful_lights;
}

/* 功能：清零"RGB 灯被声音触发"标志
 * 参数：无
 * 返回：无
 * 副作用：只写标志；由 WS2812FX_service() 在一帧动画的所有 RGB 段都跑完后调用，
 *         保证 4 颗灯拿到的是同一次触发；运行在 led_task 线程 */
void sound_triggered_by_colorful_lights_clear(void)
{
    flag_sound_triggered_in_colorful_lights = 0;
}

// 获取流星灯的声控结果
/* 功能：读取并清零"流星灯被声音触发"标志
 * 参数：无
 * 返回：1 表示有过触发，0 表示没有
 * 副作用：读后即清；不阻塞、不投递消息；运行在 led_task 线程
 *         （WS2812FX 的声控流星特效每帧调用） */
u8 get_sound_triggered_by_meteor_lights(void)
{
    u8 ret = flag_sound_triggered_in_meteor_lights;
    flag_sound_triggered_in_meteor_lights = 0;
    return ret;
}

/* 功能：读取"电机被声音触发"标志（不清零）
 * 参数：无
 * 返回：1 表示有触发，0 表示没有
 * 副作用：不阻塞、不投递消息、不改状态；
 *         运行在 motor_task 线程（电机模式状态机里轮询） */
u8 sound_triggered_by_motor_get(void)
{
    return flag_sound_triggered_in_motor;
}

/* 功能：清零"电机被声音触发"标志
 * 参数：无
 * 返回：无
 * 副作用：不阻塞、不投递消息；运行在 motor_task 线程
 *         必须由读取方在处理完一次触发后调用，否则同一次声音会被
 *         连续多个 10ms 周期重复当作新的触发 */
void sound_triggered_by_motor_clear(void)
{
    flag_sound_triggered_in_motor = 0;
}

/**
 * @brief RGB 灯声控模式下的灵敏度 增加
 */
/* 功能：把 RGB 声控灵敏度加 10，上限 100
 * 参数：无
 * 返回：无
 * 副作用：不阻塞、不投递消息；只改 led_state.music.sensitivity 这个运行参数；
 *         非声控模式直接返回（避免在普通灯效下误改参数）；
 *         运行在 led_task 线程（遥控器按键处理路径 rf24_key_handle）。
 *         灵敏度越大，sound_handle() 里的门限越低，越容易触发。 */
void colorful_lights_sound_sensitivity_add(void)
{
    /* 每次 ±10，共 11 档（0/10/.../100） */
    const u8 step = 10;

    /* 只有 RGB 声控模式才允许调灵敏度 */
    if (led_state.work_mode != LED_WORK_MODE_MUSIC) {
        return;
    }

    /* 先判断"加了会不会超上限"：用 < (100 - step) 而不是 <= ，
       是为了让最后一步正好落在 100，不会卡在 90 */
    if (led_state.music.sensitivity < (100 - step)) {
        led_state.music.sensitivity += step;
    } else {
        led_state.music.sensitivity = 100;
    }

    printf("music sensitivity %u\n", (u16)led_state.music.sensitivity);
}

/**
 * @brief RGB 灯声控模式下的灵敏度 减少
 */
/* 功能：把 RGB 声控灵敏度减 10，下限 0（0 时永不触发）
 * 参数：无
 * 返回：无
 * 副作用：不阻塞、不投递消息；只改 led_state.music.sensitivity；
 *         非声控模式直接返回；运行在 led_task 线程（遥控器按键处理路径）。
 *         灵敏度越小，门限越高，越难触发；减到 0 等于关闭声控触发。 */
void colorful_lights_sound_sensitivity_sub(void)
{
    const u8 step = 10;

    if (led_state.work_mode != LED_WORK_MODE_MUSIC) {
        return;
    }

    /* 对称地处理下限：用 > step 保证最后一步正好落在 0 */
    if (led_state.music.sensitivity > step) {
        led_state.music.sensitivity -= step;
    } else {
        led_state.music.sensitivity = 0;
    }

    printf("music sensitivity %u\n", (u16)led_state.music.sensitivity);
}

/**
 * @brief 10ms 调用一次，采集 mic 并判断各路是否被声音触发
 */
/* 功能：采 1 个 ADC 值 -> 更新三级滑动平均 -> 与长期平均比较，
 *       超过门限就分别置 RGB / 流星灯 / 电机三路声控标志
 * 参数：无
 * 返回：无
 * 副作用：不阻塞、不投递消息（直接改标志 + 调动画库的 trigger 接口）；
 *         所有 static 变量都是"函数内静态存储"，跨周期保留，掉电丢失，
 *         不需要也不会存 flash；
 *         必须在 led_task 线程、以 10ms 固定周期调用，且只能有一个调用者，
 *         否则采样窗口的时间含义会被破坏（这些 static 变量无锁保护）。
 * 设计说明：全部用整数运算（没有浮点），避免在无 FPU 的 AC6329C 上引入
 *           软浮点开销；除法只在少数几处，100Hz 下开销可忽略。 */
void sound_handle(void)
{
    /* ---- 跨周期保留的静态变量（相当于本模块私有的滤波器状态） ----
       adc_sum    长期累加和
       adc_sum_n  长期平均的样本数（预热期递增，到 SOUND_WARMUP_N 后固定）
       adc_v_n    短窗写索引 0 ~ 19
       adc_avrg_n 中窗写索引 0 ~ 9
       adc_v[]    短窗：每 10ms 存一个原始采样值
       adc_avrg[] 中窗：每次存一次短窗平均值
       adc_total[] 历史窗：每次存一次中窗平均值                      */
    static volatile u32 adc_sum = 0;
    static volatile u32 adc_sum_n = 0;
    static volatile u8 adc_v_n = 0;
    static volatile u8 adc_avrg_n = 0;
    static volatile u16 adc_v[SOUND_SAMPLE_N] = {0};
    static volatile u32 adc_avrg[SOUND_AVRG_N] = {0};
    static volatile u32 adc_total[SOUND_TOTAL_N] = {0};

    /* ---- 本周期内的临时量，放在栈上，每次调用重新计算 ----
       adc_all      短窗求和，除以 SOUND_SAMPLE_N 得到短窗平均值
       adc_ttl      中窗求和，除以 SOUND_AVRG_N 得到中窗平均值
       adc_sum_avrg 长期平均值，即触发判据的基准线
       adc          本次采样值                                       */
    u32 adc_all = 0;
    u32 adc_ttl = 0;
    u32 adc_sum_avrg;
    u16 adc = 0;
    u8 i;

    adc = mic_sample_get(); // 每次进入采集一个 ad 值
    /* 采样周期 10ms 由调用方保证；这里不做任何延时，取完立刻返回，
       保证一次 sound_handle() 的耗时远小于 10ms。 */

    /* 硬件自检：超过门限说明 mic 电路有问题（虚焊、短路、偏置丢失），
       这一帧直接丢弃，既不参与平均也不触发，避免"一直满量程"导致
       平均值被拉高后所有声音都触发不了，或者反过来一直误触发。 */
    if (adc >= SOUND_ADC_ERR_MAX) {
        return; // ADC 值异常，说明硬件电路有问题
    }

    /* 预热计数：从 0 累积到 SOUND_WARMUP_N（2000 点 ≈ 20s）后停止递增。
       预热期内 adc_sum_n 就是"已经积累了多少个样本"，所以平均值的分母
       随之增长；到 2000 之后分母固定，转为滑动平均。 */
    if (adc_sum_n < SOUND_WARMUP_N) {
        // 从 0 开始累积，每 10ms 加一，约 20s
        adc_sum_n++;
    }

    /* 预热刚满的那一刻（只进一次）做两件事：
       1) 突变剔除：如果当前值大于长期平均的 3 倍，认为是被环境噪声
          （敲击、风噪、上电冲击）污染的样本，直接 return 丢弃；
       2) 扣掉一份平均值，为下面的"加一份新样本"腾位置，
          这样 adc_sum 的窗口长度就固定在 SOUND_WARMUP_N 个点。 */
    if (adc_sum_n == SOUND_WARMUP_N) {
        if (adc / (adc_sum / adc_sum_n) > 3) {
            return; // adc 突变，大于平均值的 3 倍，丢弃该值
        }
        adc_sum = adc_sum - adc_sum / adc_sum_n;
    }

    adc_sum += adc;

    /* ---- 第一级：短窗（20 点，200ms），原样保存最近 20 个采样值 ---- */
    /* 取模后再自增：写满一轮后 adc_v_n 在 0 ~ 19 之间循环，
       adc_v_n 回到 0 时正好覆盖最旧的那个点，天然构成环形窗口。
       这里的"先取模、再写入、最后自增"三步顺序不要调换，
       否则窗口覆盖的顺序会变（调试时容易误判成滤波系数有问题）。 */
    adc_v_n %= SOUND_SAMPLE_N;
    adc_v[adc_v_n] = adc;
    adc_v_n++;

    /* 每次把 20 个点全加起来求平均（20 次加法，100Hz 下完全可接受），
       比"滑动求和 - 最旧 + 最新"更省代码也更好读 */
    for (i = 0; i < SOUND_SAMPLE_N; i++) {
        adc_all += adc_v[i];
    }

    /* ---- 第二级：中窗（10 次短窗平均，2s） ---- */
    adc_avrg_n %= SOUND_AVRG_N;
    adc_avrg[adc_avrg_n] = adc_all / SOUND_SAMPLE_N;
    adc_avrg_n++;

    for (i = 0; i < SOUND_AVRG_N; i++) {
        adc_ttl += adc_avrg[i];
    }

    // 将数据往前挪一个，最后一个位置放最新的平均值
    /* ---- 第三级：历史窗（15 次中窗平均，30s） ---- */
    /* 用 memmove 整块朝下标更小的方向前移一个元素，空出最后一个位置放最新值；
       这样 adc_total[14] 永远是最新，adc_total[0] 是 30s 前。
       长度用 (SOUND_TOTAL_N - 1) 个元素、每个元素 sizeof(u32) == 4 字节，
       即拷贝 (SOUND_TOTAL_N - 1) * 4 字节；4 这个数字与 u32 的宽度绑定，
       若将来改数组类型必须同步修改，否则会拷错边界。
       该窗口目前只用于调试观察，不参与触发判据。 */
    memmove((u8 *)adc_total, (u8 *)adc_total + 4, (SOUND_TOTAL_N - 1) * 4);
    adc_total[SOUND_TOTAL_N - 1] = adc_ttl / SOUND_AVRG_N;

    /* 防御性判断：adc_sum_n 为 0 时下面要做除法，直接返回。
       实际上经过上面的预热计数，第一次调用后它就是 1，所以这里不会命中，
       保留是为了防止将来改动预热逻辑时踩到除零异常（AC6329C 上除零会触发异常）。 */
    if (adc_sum_n == 0) {
        return;
    }

    /* 长期平均值：判据的基准线（预热期是"累计平均"，之后是"滑动平均"） */
    adc_sum_avrg = adc_sum / adc_sum_n;

    /* ================= 主门限：这一拍算不算"有声音" =================
       把当前值按灵敏度百分比放大后再和长期平均比较：
         sensitivity = 100 -> adc > avg          （极易触发）
         sensitivity = 50  -> adc > 2 * avg      （较难触发）
         sensitivity = 0   -> 0 > avg 永不成立   （关闭声控）
       小于等于基准说明"只是环境底噪"，三路都不触发，直接返回。 */
    if (adc * led_state.music.sensitivity / 100 <= adc_sum_avrg) {
        return;
    }

    /* ---------- 第一路：RGB 灯 ---------- */
    // RGB 灯：声控模式并且总开关打开
    /* 两个条件都要满足：
       on_off == DEVICE_ON   —— 灯总开关打开，关灯时即使有声音也不响应；
       work_mode == MUSIC    —— 当前整组处于声控模式。
       置标志是为了让轮询方（get_sound_triggered_by_colorful_lights）拿到，
       同时直接调 WS2812FX_triggered_by_colorful_lights() 通知动画库
       切下一拍/触发闪动——两条消费路径都需要，少一个灯效就不跟着声音变。 */
    if (led_state.on_off == DEVICE_ON &&
        led_state.work_mode == LED_WORK_MODE_MUSIC) {
        flag_sound_triggered_in_colorful_lights = 1;
        WS2812FX_triggered_by_colorful_lights();
    }

    /* ---------- 第二路：电机 ---------- */
    // 电机：声控模式
    /* 这里只置标志，不直接发单线数据——真正的加速/减速由 motor_task 线程
       的 motor_music_rulation_mode_handle() 读取标志后决策并投递消息，
       因为发送单线数据要阻塞等 125us 中断把一帧发完，不能在本线程里做。 */
    if (led_state.on_off == DEVICE_ON &&
        motor_state.mode == MOTOR_MODE_MUSIC_RULATION) {
        flag_sound_triggered_in_motor = 1;
    }

    /* ---------- 第三路：流星灯 ---------- */
    // 流星灯：声控模式（模式 15/16）并且流星灯打开
    /* 流星灯有自己独立的灵敏度 led_state.meteor.sensitivity，
       所以这里在已经通过主门限的前提下再判一次：
         adc * meteor.sensitivity / 100 > adc_sum_avrg
       两个灵敏度可以不同（比如 RGB 容易触发、流星灯更迟钝），
       互不干扰。模式只认 15（声控单发）和 16（声控连发），
       其他流星模式是纯时间驱动，不需要也不应该被声音打断。 */
    if (led_state.meteor.on_off == DEVICE_ON &&
        (led_state.meteor.mode == LED_METEOR_SOUND_COMET ||
         led_state.meteor.mode == LED_METEOR_SOUND_BURST) &&
        adc * led_state.meteor.sensitivity / 100 > adc_sum_avrg) {
        flag_sound_triggered_in_meteor_lights = 1;
        WS2812FX_triggered_by_meteor_lights();
    }
}
