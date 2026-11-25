/*********************************************************************************************
    *   Filename        : app_main.c

    *   Description     :

    *   Copyright:(c)JIELI  2011-2019  @ , All Rights Reserved.
*********************************************************************************************/
#include "system/includes.h"
#include "app_config.h"
#include "app_action.h"
#include "app_main.h"
#include "update.h"
#include "update_loader_download.h"
#include "app_charge.h"
#include "app_power_manage.h"
#include "asm/charge.h"

#if TCFG_KWS_VOICE_RECOGNITION_ENABLE
#include "jl_kws/jl_kws_api.h"
#endif /* #if TCFG_KWS_VOICE_RECOGNITION_ENABLE */

#define LOG_TAG_CONST APP
#define LOG_TAG       "[APP]"
#define LOG_ERROR_ENABLE
#define LOG_DEBUG_ENABLE
#define LOG_INFO_ENABLE
/* #define LOG_DUMP_ENABLE */
#define LOG_CLI_ENABLE
#include "debug.h"

// #include "../../../apps/user_app/rf24g_key/rf24g_key_driver.h"
#include "../../../apps/user_app/one_wire/one_wire.h"
#include "../../../apps/user_app/led_strip/led_strip_sys.h"
#include "../../../apps/user_app/led_strip/led_strip_drive.h"
#include "../../../apps/user_app/led_strip/led_strip_voice.h"
#include "../../../apps/user_app/led_strip/led_strand_effect.h"
#include "../../../apps/user_app/protocol/app_protocol.h"
#include "../../../apps/user_app/save_flash/save_flash.h"
#include "../../../apps/user_app/ws2812-fx-lib/WS2812FX_C/ws2812fx_effect.h"
#include "../../../apps/user_app/ws2812-fx-lib/WS2812FX_C/WS2812FX.h"

#include "rf24g_key_driver.h"
#include "user_config.h"
#include "user_ble_notify.h"

// OS_SEM LED_TASK_SEM;

/*任务列表   */
const struct task_info task_info_table[] = {
#if CONFIG_APP_FINDMY
    {"app_core", 1, 0, 640 * 2, 128},
#else
    {"app_core", 1, 0, 640, 128},
#endif

    {"sys_event", 7, 0, 256, 0},
    {"btctrler", 4, 0, 512, 256},
    {"btencry", 1, 0, 512, 128},
    {"btstack", 3, 0, 768, 256},
    {"systimer", 7, 0, 128, 0},
    {"update", 1, 0, 512, 0},
    {"dw_update", 2, 0, 256, 128},
#if (RCSP_BTMATE_EN)
    {"rcsp_task", 2, 0, 640, 0},
#endif
#if (USER_UART_UPDATE_ENABLE)
    {"uart_update", 1, 0, 256, 128},
#endif
#if (XM_MMA_EN)
    {"xm_mma", 2, 0, 640, 256},
#endif
    {"usb_msd", 1, 0, 512, 128},
#if TCFG_AUDIO_ENABLE
    {"audio_dec", 3, 0, 768, 128},
    {"audio_enc", 4, 0, 512, 128},
#endif /*TCFG_AUDIO_ENABLE*/
#if TCFG_KWS_VOICE_RECOGNITION_ENABLE
    {"kws", 2, 0, 256, 64},
#endif /* #if TCFG_KWS_VOICE_RECOGNITION_ENABLE */
#if (TUYA_DEMO_EN)
    {"user_deal", 2, 0, 512, 512}, // 定义线程 tuya任务调度
#endif
#if (CONFIG_APP_HILINK)
    {"hilink_task", 2, 0, 1024, 0}, // 定义线程 hilink任务调度
#endif

    {"led_task", 2, 0, 512, 512}, // 灯光
    {"msg_task", 3, 0, 512, 256}, // 用户消息处理线程（app 指令解析 + 存盘）
    {"motor_task", 3, 0, 128, 128},
    {"usr_ble_task", 3, 0, 128, 128},
    {0, 0},
};

APP_VAR app_var;

void app_var_init(void)
{
    app_var.play_poweron_tone = 1;

    app_var.auto_off_time = TCFG_AUTO_SHUT_DOWN_TIME;
    app_var.warning_tone_v = 340;
    app_var.poweroff_tone_v = 330;
}

__attribute__((weak)) u8 get_charge_online_flag(void)
{
    return 0;
}

void clr_wdt(void);
void check_power_on_key(void)
{
#if TCFG_POWER_ON_NEED_KEY

    u32 delay_10ms_cnt = 0;
    while (1) {
        clr_wdt();
        os_time_dly(1);

        extern u8 get_power_on_status(void);
        if (get_power_on_status()) {
            log_info("+");
            delay_10ms_cnt++;
            if (delay_10ms_cnt > 70) {
                /* extern void set_key_poweron_flag(u8 flag); */
                /* set_key_poweron_flag(1); */
                return;
            }
        } else {
            log_info("-");
            delay_10ms_cnt = 0;
            log_info("enter softpoweroff\n");
            power_set_soft_poweroff();
        }
    }
#endif
}

void app_main()
{
    struct intent it;

    if (!UPDATE_SUPPORT_DEV_IS_NULL()) {
        int update = 0;
        update = update_result_deal();
    }

    printf(">>>>>>>>>>>>>>>>>app_main...\n");
    printf(">>> v220,2022-11-23 >>>\n");

    if (get_charge_online_flag()) {
#if (TCFG_SYS_LVD_EN == 1)
        vbat_check_init();
#endif
    } else {
        check_power_on_voltage();
    }

#if TCFG_POWER_ON_NEED_KEY
    check_power_on_key();
#endif

#if TCFG_AUDIO_ENABLE
    extern int audio_dec_init();
    extern int audio_enc_init();
    audio_dec_init();
    audio_enc_init();
#endif /*TCFG_AUDIO_ENABLE*/

#if TCFG_KWS_VOICE_RECOGNITION_ENABLE
    jl_kws_main_user_demo();
#endif /* #if TCFG_KWS_VOICE_RECOGNITION_ENABLE */

    init_intent(&it);

#if CONFIG_APP_SPP_LE
    it.name = "spp_le";
    it.action = ACTION_SPPLE_MAIN;

#elif CONFIG_APP_AT_COM || CONFIG_APP_AT_CHAR_COM
    it.name = "at_com";
    it.action = ACTION_AT_COM;

#elif CONFIG_APP_DONGLE
    it.name = "dongle";
    it.action = ACTION_DONGLE_MAIN;

#elif CONFIG_APP_MULTI
    it.name = "multi_conn";
    it.action = ACTION_MULTI_MAIN;

#elif CONFIG_APP_NONCONN_24G
    it.name = "nonconn_24g";
    it.action = ACTION_NOCONN_24G_MAIN;

#elif CONFIG_APP_HILINK
    it.name = "hilink";
    it.action = ACTION_HILINK_MAIN;

#elif CONFIG_APP_LL_SYNC
    it.name = "ll_sync";
    it.action = ACTION_LL_SYNC;

#elif CONFIG_APP_TUYA
    it.name = "tuya";
    it.action = ACTION_TUYA;

#elif CONFIG_APP_CENTRAL
    it.name = "central";
    it.action = ACTION_CENTRAL_MAIN;

#elif CONFIG_APP_DONGLE
    it.name = "dongle";
    it.action = ACTION_DONGLE_MAIN;

#elif CONFIG_APP_BEACON
    it.name = "beacon";
    it.action = ACTION_BEACON_MAIN;

#elif CONFIG_APP_IDLE
    it.name = "idle";
    it.action = ACTION_IDLE_MAIN;

#elif CONFIG_APP_CONN_24G
    it.name = "conn_24g";
    it.action = ACTION_CONN_24G_MAIN;

#elif CONFIG_APP_FINDMY
    it.name = "findmy";
    it.action = ACTION_FINDMY;

#else
    while (1) {
        printf("no app!!!");
    }
#endif

    log_info("run app>>> %s", it.name);
    log_info("%s,%s", __DATE__, __TIME__);

    start_app(&it);

#if TCFG_CHARGE_ENABLE
    set_charge_event_flag(1);
#endif
}

/*
 * app模式切换
 */
void app_switch(const char *name, int action)
{
    struct intent it;
    struct application *app;

    log_info("app_exit\n");

    init_intent(&it);
    app = get_current_app();
    if (app) {
        /*
         * 退出当前app, 会执行state_machine()函数中APP_STA_STOP 和 APP_STA_DESTORY
         */
        it.name = app->name;
        it.action = ACTION_BACK;
        start_app(&it);
    }

    /*
     * 切换到app (name)并执行action分支
     */
    it.name = name;
    it.action = action;
    start_app(&it);
}

int eSystemConfirmStopStatus(void)
{
    /* 系统进入在未来时间里，无任务超时唤醒，可根据用户选择系统停止，或者系统定时唤醒(100ms) */
    // 1:Endless Sleep
    // 0:100 ms wakeup
    /* log_info("100ms wakeup"); */
    return 1;
}

__attribute__((used)) int *__errno()
{
    static int err;
    return &err;
}

#if 1

// --------------------------------------------------------------------------定时器
static const u16 timer_div[] = {
    /*0000*/ 1,
    /*0001*/ 4,
    /*0010*/ 16,
    /*0011*/ 64,
    /*0100*/ 2,
    /*0101*/ 8,
    /*0110*/ 32,
    /*0111*/ 128,
    /*1000*/ 256,
    /*1001*/ 4 * 256,
    /*1010*/ 16 * 256,
    /*1011*/ 64 * 256,
    /*1100*/ 2 * 256,
    /*1101*/ 8 * 256,
    /*1110*/ 32 * 256,
    /*1111*/ 128 * 256,
};
// #define APP_TIMER_CLK (CONFIG_BT_NORMAL_HZ / 2) // clk_get("timer")
#define APP_TIMER_CLK (24000000) // clk_get("timer")
#define MAX_TIME_CNT  0x7fff
#define MIN_TIME_CNT  0x100
#define TIMER_UNIT    1

#define TIMER_CON   JL_TIMER2->CON
#define TIMER_CNT   JL_TIMER2->CNT
#define TIMER_PRD   JL_TIMER2->PRD
#define TIMER_VETOR IRQ_TIME2_IDX

___interrupt AT_VOLATILE_RAM_CODE void user_timer_isr(void) // 125us
{

    TIMER_CON |= BIT(14);

    extern void one_wire_send(void);
    one_wire_send(); // steomotor
}

void user_timer_init(void)
{
    u32 prd_cnt;
    u8 index;

    //	printf("********* user_timer_init **********\n");
    for (index = 0; index < (sizeof(timer_div) / sizeof(timer_div[0]));
         index++) {
        prd_cnt = TIMER_UNIT * (APP_TIMER_CLK / 8000) / timer_div[index];
        if (prd_cnt > MIN_TIME_CNT && prd_cnt < MAX_TIME_CNT) {
            break;
        }
    }

    TIMER_CNT = 0;
    TIMER_PRD = prd_cnt;
    request_irq(TIMER_VETOR, 3, user_timer_isr, 0);
    TIMER_CON = (0b0001 << 10) | (index << 4) |
                (0x01 << 0); // 选择晶振作为时钟源，分频系数，定时器计数模式
}
__initcall(user_timer_init);

#endif

/* ==========================================================================
 * 线程与周期任务
 * ========================================================================== */

/* 10ms 心跳信号量：定时器里只投递信号，重活放到线程里做 */
static OS_SEM led_tick_sem;

/* 电机线程：10ms 跑一次电机模式状态机（内部有阻塞发送，不能放在定时器里） */
static void motor_task(void)
{
    while (1) {
        motor_mode_tick();
        os_time_dly(1);
    }
}

/* app 通信线程：没有数据时阻塞在信号量上，有数据立即发送 */
static void ble_notify_task(void)
{
    user_ble_notify_obj.param_handle();
}

/*
    用户消息线程（主线程）：
    处理 app 下发指令、电机单线发送、存盘请求，避免在蓝牙线程里做业务
*/
static void user_msg_task(void)
{
    int msg[4] = {0};

    while (1) {
        int ret = os_taskq_pend("msg_task", msg, 2);

        if (OS_TASKQ != ret || msg[0] != Q_USER) {
            continue;
        }

        switch (msg[1]) {
        case MSG_SEQUENCER_ONE_WIRE_SEND_INFO: // 使能单线发送
            motor_send_data();
            break;

        case MSG_APP_PROTOCOL_RX: // app 下发的一帧数据（指针投递）
            app_protocol_rx_handle((void *)msg[2]);
            break;

        case MSG_APP_CONNECTED: // app 连接建立，上报全部状态
            app_report_all();
            break;

        case MSG_USER_SAVE_INFO: // 请求存盘（延时合并）
            save_user_data_enable();
            break;

        case MSG_USER_SAVE_WRITE: // 倒计时结束，真正写 flash
            save_user_data_area3();
            break;

        default:
            break;
        }
    }
}

/* 灯效线程：声音采集 + 动画计算（任务较重，独立线程运行） */
static void led_effect_task(void)
{
    while (1) {
        os_sem_pend(&led_tick_sem, 0); // 没有心跳就阻塞，不占 CPU

        /* 遥控器按键处理放在灯效线程：WS2812 的段参数只允许这一个线程修改 */
        rf24_key_handle();

        sound_handle();

        /* 统一处理 app / 遥控器的重配请求 */
        led_apply_now();

        run_tick_per_10ms();
        WS2812FX_service();
    }
}

/* 10ms 定时器：只做轻量的事，重活通过信号量/消息交给线程 */
static void app_tick_10ms(void)
{
    if (save_user_data_time_count_down()) {
        os_taskq_post("msg_task", 1, MSG_USER_SAVE_WRITE);
    }

    os_sem_post(&led_tick_sem);
}

/* ==========================================================================
 * 模块表：新增一个任务只需要在这里加一行
 * ========================================================================== */
typedef struct
{
    const char *name;   // 线程名
    void (*task)(void); // 线程入口
} app_task_item_t;

static const app_task_item_t app_task_table[] = {
    // 顺序即创建顺序：消息线程必须最先创建，其他线程会给它发消息
    {"msg_task", user_msg_task},
    {"usr_ble_task", ble_notify_task},
    {"motor_task", motor_task},
    {"led_task", led_effect_task},
};

void user_main(void)
{
    u8 i;
    u8 need_default_save;

    /* 1. 基础外设 */
    mic_gpio_init(); // mic
    mcu_com_init();  // 电机一线通信

    /* 2. 运行时资源：信号量必须在任务和定时器之前创建 */
    os_sem_create(&led_tick_sem, 0);
    user_ble_notify_init();

    /* 3. 状态恢复：读 flash（读不到就恢复默认），再初始化灯带 */
    need_default_save = read_flash_device_status_init();
    led_strip_init();

    /* 4. 创建线程 */
    for (i = 0; i < ARRAY_SIZE(app_task_table); i++) {
        task_create(app_task_table[i].task, NULL, app_task_table[i].name);
    }

    /* 5. 首次上电（或存储格式变化）时，把默认参数存起来 */
    if (need_default_save) {
        os_taskq_post("msg_task", 1, MSG_USER_SAVE_INFO);
    }

    /* 6. 启动电机 */
    motor_start();

    /* 7. 10ms 心跳 */
    sys_s_hi_timer_add(NULL, app_tick_10ms, 10);
}