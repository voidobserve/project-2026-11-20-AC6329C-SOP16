#include "led_strip_voice.h"
#include "asm/adc_api.h"
#include "led_strip_drive.h"
#include "led_strip_sys.h"
#include "one_wire.h"
#include "WS2812FX.H"
#include "user_config.h"

/* 采样相关 */
#define SOUND_SAMPLE_N    20   // 滑动窗口里的采样点个数
#define SOUND_AVRG_N      10   // 平均值窗口个数
#define SOUND_TOTAL_N     15   // 历史平均值个数
#define SOUND_WARMUP_N    2000 // 上电后先累积多少个采样点再开始判断
#define SOUND_ADC_ERR_MAX 1000 // ADC 值超过该值认为硬件异常

static volatile u8 flag_sound_triggered_in_colorful_lights =
    0;                                                        // RGB 灯声控触发
static volatile u8 flag_sound_triggered_in_meteor_lights = 0; // 流星灯声控触发
static volatile u8 flag_sound_triggered_in_motor = 0;         // 电机声控触发

// 获取 RGB 灯的声控结果
u8 get_sound_triggered_by_colorful_lights(void)
{
    u8 ret = flag_sound_triggered_in_colorful_lights;
    flag_sound_triggered_in_colorful_lights = 0;
    return ret;
}

// 获取流星灯的声控结果
u8 get_sound_triggered_by_meteor_lights(void)
{
    u8 ret = flag_sound_triggered_in_meteor_lights;
    flag_sound_triggered_in_meteor_lights = 0;
    return ret;
}

u8 sound_triggered_by_motor_get(void)
{
    return flag_sound_triggered_in_motor;
}

void sound_triggered_by_motor_clear(void)
{
    flag_sound_triggered_in_motor = 0;
}

/**
 * @brief RGB 灯声控模式下的灵敏度 增加
 */
void colorful_lights_sound_sensitivity_add(void)
{
    const u8 step = 10;

    if (led_state.work_mode != LED_WORK_MODE_MUSIC) {
        return;
    }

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
void colorful_lights_sound_sensitivity_sub(void)
{
    const u8 step = 10;

    if (led_state.work_mode != LED_WORK_MODE_MUSIC) {
        return;
    }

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
void sound_handle(void)
{
    static volatile u32 adc_sum = 0;
    static volatile u32 adc_sum_n = 0;
    static volatile u8 adc_v_n = 0;
    static volatile u8 adc_avrg_n = 0;
    static volatile u16 adc_v[SOUND_SAMPLE_N] = {0};
    static volatile u32 adc_avrg[SOUND_AVRG_N] = {0};
    static volatile u32 adc_total[SOUND_TOTAL_N] = {0};

    u32 adc_all = 0;
    u32 adc_ttl = 0;
    u32 adc_sum_avrg;
    u16 adc = 0;
    u8 i;

    adc = mic_sample_get(); // 每次进入采集一个 ad 值

    if (adc >= SOUND_ADC_ERR_MAX) {
        return; // ADC 值异常，说明硬件电路有问题
    }

    if (adc_sum_n < SOUND_WARMUP_N) {
        // 从 0 开始累积，每 10ms 加一，约 20s
        adc_sum_n++;
    }

    if (adc_sum_n == SOUND_WARMUP_N) {
        if (adc / (adc_sum / adc_sum_n) > 3) {
            return; // adc 突变，大于平均值的 3 倍，丢弃该值
        }
        adc_sum = adc_sum - adc_sum / adc_sum_n;
    }

    adc_sum += adc;

    adc_v_n %= SOUND_SAMPLE_N;
    adc_v[adc_v_n] = adc;
    adc_v_n++;

    for (i = 0; i < SOUND_SAMPLE_N; i++) {
        adc_all += adc_v[i];
    }

    adc_avrg_n %= SOUND_AVRG_N;
    adc_avrg[adc_avrg_n] = adc_all / SOUND_SAMPLE_N;
    adc_avrg_n++;

    for (i = 0; i < SOUND_AVRG_N; i++) {
        adc_ttl += adc_avrg[i];
    }

    // 将数据往前挪一个，最后一个位置放最新的平均值
    memmove((u8 *)adc_total, (u8 *)adc_total + 4, (SOUND_TOTAL_N - 1) * 4);
    adc_total[SOUND_TOTAL_N - 1] = adc_ttl / SOUND_AVRG_N;

    if (adc_sum_n == 0) {
        return;
    }

    adc_sum_avrg = adc_sum / adc_sum_n;

    if (adc * led_state.music.sensitivity / 100 <= adc_sum_avrg) {
        return;
    }

    // RGB 灯：声控模式并且总开关打开
    if (led_state.on_off == DEVICE_ON &&
        led_state.work_mode == LED_WORK_MODE_MUSIC) {
        flag_sound_triggered_in_colorful_lights = 1;
        WS2812FX_triggered_by_colorful_lights();
    }

    // 电机：声控模式
    if (led_state.on_off == DEVICE_ON &&
        motor_state.mode == MOTOR_MODE_MUSIC_RULATION) {
        flag_sound_triggered_in_motor = 1;
    }

    // 流星灯：声控模式（模式 15/16）并且流星灯打开
    if (led_state.meteor.on_off == DEVICE_ON &&
        (led_state.meteor.mode == LED_METEOR_SOUND_COMET ||
         led_state.meteor.mode == LED_METEOR_SOUND_BURST) &&
        adc * led_state.meteor.sensitivity / 100 > adc_sum_avrg) {
        flag_sound_triggered_in_meteor_lights = 1;
        WS2812FX_triggered_by_meteor_lights();
    }
}
