
#include "system/includes.h"
#include "syscfg_id.h"
#include "save_flash.h"
#include "led_strip_sys.h"
#include "one_wire.h"

#define FLASH_SAVE_MAGIC 0xC5
/* 布局版本：字段含义/类型变化时递增，旧数据自动回默认值 */
#define FLASH_LAYOUT_VERSION 3

/* save_flash_t.size 是 u8，布局不能超过 255 字节（超出会截断导致误判） */
typedef char save_flash_layout_size_check[(sizeof(save_flash_t) <= 255) ? 1
                                                                      : -1];

/*
    说明：flash 里存的布局可能和当前固件不一致（例如旧设备升级到新固件）。
    syscfg_read() 返回的是"实际读到的长度"，旧数据比新结构体长时会被截断成
    新结构体大小，只看长度判断会误判成有效数据。所以结构体里再存一份
    sizeof(save_flash_t) 作为布局标记：布局一变化（字段增加/减少/类型改变）
    这个值就跟着变，旧数据会被判定为无效，直接落回默认参数（默认覆盖）。
*/
#define FLASH_LAYOUT_SIZE ((u8)sizeof(save_flash_t))

static volatile u16 time_count_down = 0; // 存放当前的倒计时
static volatile u8 flag_is_enable_count_down = 0;

volatile save_flash_t save_data;

/**
 * @brief 上电读取 flash 里保存的状态
 *
 * 读不到或者格式版本不对时，恢复默认参数
 */
u8 read_flash_device_status_init(void)
{
    int ret = 0;
    u8 need_default = 0;

    ret = syscfg_read(CFG_USER_LED_LEDGTH_DATA, (u8 *)(&save_data),
                      sizeof(save_flash_t));
    if (ret != sizeof(save_flash_t)) {
        // 读取到的数据个数不一致
        memset((u8 *)&save_data, 0, sizeof(save_flash_t));
    }

    if (save_data.header != FLASH_SAVE_MAGIC ||
        save_data.version != FLASH_LAYOUT_VERSION ||
        save_data.size != FLASH_LAYOUT_SIZE) {
        // 第一次上电，或者 flash 里是旧布局的数据：用默认参数
        save_data.header = FLASH_SAVE_MAGIC;
        save_data.version = FLASH_LAYOUT_VERSION;
        save_data.size = FLASH_LAYOUT_SIZE;
        led_state_set_default();
        need_default = 1;
    } else {
        memcpy((u8 *)(&led_state), (u8 *)(&save_data.led), sizeof(led_state_t));
        memcpy((u8 *)(&led_color_store), (u8 *)(&save_data.colors),
               sizeof(led_color_store_t));
        memcpy((u8 *)(&motor_state), (u8 *)(&save_data.motor),
               sizeof(motor_state_t));
    }

    // 上电总是开灯
    led_state.on_off = DEVICE_ON;

    return need_default;
}

/**
 * @brief 写入 flash 倒计时
 *      10ms 调用一次，不需要特别准确
 *
 *      如果 flag_is_enable_count_down == 1，表示使能倒计时
 *      如果 flag_is_enable_count_down == 0，表示未使能倒计时
 *
 *      计时结束，将 flag_is_enable_to_save 置一
 */
u8 save_user_data_time_count_down(void)
{
    if (0 == flag_is_enable_count_down) {
        return 0;
    }

    if (time_count_down > 0) {
        time_count_down--;
    }

    if (0 == time_count_down) {
        flag_is_enable_count_down = 0;
        return 1; // 倒计时结束，可以写 flash 了
    }

    return 0;
}

/**
 * @brief 把用户数据写到区域3
 */
void save_user_data_area3(void)
{
    int ret = 0;

    save_data.header = FLASH_SAVE_MAGIC; // 表示数据有效
    save_data.version = FLASH_LAYOUT_VERSION;
    save_data.size = FLASH_LAYOUT_SIZE;

    memcpy((u8 *)(&save_data.led), (u8 *)(&led_state), sizeof(led_state_t));
    memcpy((u8 *)(&save_data.colors), (u8 *)(&led_color_store),
           sizeof(led_color_store_t));
    memcpy((u8 *)(&save_data.motor), (u8 *)(&motor_state),
           sizeof(motor_state_t));

    os_time_dly(1); // 先让出cpu，处理其他任务，防止看门狗复位
    ret = syscfg_write(CFG_USER_LED_LEDGTH_DATA, (u8 *)(&save_data),
                       sizeof(save_flash_t));

    printf("save info done \n");
}

/**
 * @brief 使能保存（延时 DELAY_SAVE_FLASH_TIMES 后真正写入）
 */
void save_user_data_enable(void)
{
    flag_is_enable_count_down = 0;
    // DELAY_SAVE_FLASH_TIMES / 10 ms 计时
    time_count_down = DELAY_SAVE_FLASH_TIMES / 10;
    flag_is_enable_count_down = 1;
}
