
#include "system/includes.h"
#include "syscfg_id.h"
#include "save_flash.h"
#include "led_strip_sys.h"
#include "one_wire.h"

/*
    ==========================================================================
    掉电保存模块（实现）
    --------------------------------------------------------------------------
    把"灯效 + 自定义色表 + 电机"三块状态打包成一条 save_flash_t 记录，
    存进 syscfg 的 CFG_USER_LED_LEDGTH_DATA 区域（区域 3）。

    数据流：
        上电: read_flash_device_status_init()
                -> 校验 header/version/size
                -> 校验通过: memcpy 到 led_state / led_color_store / motor_state
                -> 校验失败: led_state_set_default() 用默认参数，返回 1
        运行: 状态一变就投递 MSG_USER_SAVE_INFO
                -> save_user_data_enable()        (装载 3s 倒计时)
        心跳: app_tick_10ms() 每 10ms 调 save_user_data_time_count_down()
                -> 倒计时归零返回 1 -> 投递 MSG_USER_SAVE_WRITE
        落盘: save_user_data_area3()               (在 msg_task 线程里写 flash)

    为什么要 3 秒防抖：遥控器连按、app 连续调亮度时状态每几十毫秒就变一次，
    如果每次都写 flash，既浪费寿命（syscfg 写要擦除）也会让灯效卡顿。所以
    只在"最后一次变化之后 3 秒内没有新变化"才真正落盘。
    ==========================================================================
*/

#define FLASH_SAVE_MAGIC 0xC5
/* 布局版本：字段含义/类型变化时递增，旧数据自动回默认值 */
/*
    升级规则（和 save_flash.h 里的说明配套）：
      - 只是增删字段、或字段类型宽度变了、导致 sizeof(save_flash_t) 变化：
        size 字段会自动变，旧数据已经能被识别成无效，version 可以不改；
        但为了日志里能一眼看出"是哪一版布局"，建议一并递增。
      - 字段的语义变了但总大小没变（例如 brightness 从 0~255 改成 0~100、
        枚举编号重排、颜色 ID 含义调整）：必须把本宏加 1，否则旧值会被
        当成新语义直接使用，导致亮度/颜色错乱。
    递增后不需要写迁移代码：旧数据会整体作废、落回默认参数，上电后延时
    存盘一次，flash 里就变成新布局了。
*/
#define FLASH_LAYOUT_VERSION 3

/* save_flash_t.size 是 u8，布局不能超过 255 字节（超出会截断导致误判） */
/*
    编译期断言：sizeof(save_flash_t) <= 255 时数组长度为 1（合法），
    否则为 -1（非法长度，直接编译报错）。这样一旦有人往结构体里加字段
    把布局撑过 255 字节，会在编译阶段就被拦住，而不是等到运行时 size
    被截断、新旧数据互相误判。
*/
typedef char save_flash_layout_size_check[(sizeof(save_flash_t) <= 255) ? 1
                                                                      : -1];

/*
    说明：flash 里存的布局可能和当前固件不一致（例如旧设备升级到新固件）。
    syscfg_read() 返回的是"实际读到的长度"，旧数据比新结构体长时会被截断成
    新结构体大小，只看长度判断会误判成有效数据。所以结构体里再存一份
    sizeof(save_flash_t) 作为布局标记：布局一变化（字段增加/减少/类型改变）
    这个值就跟着变，旧数据会被判定为无效，直接落回默认参数（默认覆盖）。
*/
/*
    补充：正因为"读长度会被截断"，所以不能只靠 ret == sizeof(save_flash_t)
    来判断数据有效性——那只能过滤"没写满"的情况。真正的有效性判断统一放在
    下面 read_flash_device_status_init() 里对 header/version/size 三个字段的
    组合校验上，长度检查只负责把读失败/读短的情况先清干净。
*/
#define FLASH_LAYOUT_SIZE ((u8)sizeof(save_flash_t))

/* 存盘倒计时剩余值，单位：10ms（初值 = DELAY_SAVE_FLASH_TIMES / 10 = 300，
   也就是 3 秒）。
   volatile：在 10ms 定时器里递减、在 msg_task 线程里重新装载，两个上下文
   都会访问，必须让编译器每次都从内存读，不能缓存到寄存器。 */
static volatile u16 time_count_down = 0; // 存放当前的倒计时
/* 倒计时使能标志：1 = 正在计时（到点会返回 1 请求写盘）；0 = 空闲。
   volatile 原因同上。用"标志 + 计数分离"的写法，是为了让"清零计时"
   和"使能计时"成为一个原子性足够好的两步操作（见 save_user_data_enable）。 */
static volatile u8 flag_is_enable_count_down = 0;

/* flash 的读写中转缓冲：写盘前先把运行时状态 memcpy 到这里再整条写入，
   读盘时也先整条读到这里再校验/分发。
   volatile：它被 flash 驱动（按字节指针访问）和业务线程同时使用，
   加 volatile 主要是提醒不要做跨调用的寄存器缓存优化。 */
volatile save_flash_t save_data;

/**
 * @brief 上电读取 flash 里保存的状态
 *
 * 读不到或者格式版本不对时，恢复默认参数
 *
 * @note 调用线程：user_main() 初始化阶段（创建业务线程/10ms 定时器之前），
 *       属于单线程上下文，不存在并发问题。
 * @note 副作用：
 *       - 读 syscfg（区域 3），不写 flash；
 *       - 校验通过时把 led / colors / motor 三块拷进对应的运行时全局变量；
 *       - 校验失败时调用 led_state_set_default() 生成默认参数：该函数内部会
 *         memset led_state、把 led_color_store 重置为默认色表，并顺带调用
 *         motor_state_set_default()，所以三块内容一起回到出厂默认；它只改
 *         软件状态、不碰硬件输出（真正的出图在 led_strip_init()）；
 *       - 无论成功失败都会把 led_state.on_off 强制设为 DEVICE_ON（上电总是开灯）；
 *       - 不投递消息、不请求重绘（led_strip_init() 之后才由灯效线程出图）。
 *
 * @return 1：flash 里没有可用数据，本次用的是默认参数，调用者应安排一次存盘；
 *         0：成功从 flash 恢复了参数。
 */
u8 read_flash_device_status_init(void)
{
    int ret = 0;
    u8 need_default = 0;

    /* 一次性把整条记录读进 save_data。syscfg_read 返回实际读到的字节数：
       返回值 != sizeof(save_flash_t) 表示"没写过"（返回 0/负数）或者"写短了"，
       这两种情况下后面的内容都是脏的，先把缓冲区清零，让 header 必然不等于
       FLASH_SAVE_MAGIC，从而统一走下面的默认参数分支。 */
    ret = syscfg_read(CFG_USER_LED_LEDGTH_DATA, (u8 *)(&save_data),
                      sizeof(save_flash_t));
    if (ret != sizeof(save_flash_t)) {
        // 读取到的数据个数不一致
        memset((u8 *)&save_data, 0, sizeof(save_flash_t));
    }

    /* 三重校验，任一不匹配都认为 flash 里的数据不能用：
         header  : 是否被本模块写过（区分空白/被踩过的 flash）
         version : 字段语义是否还是当前固件认识的那一版
         size    : 结构布局（字段增删/宽度变化）是否一致
       注意这里是"或"的关系：只要有一条对不上，就整条记录作废。 */
    if (save_data.header != FLASH_SAVE_MAGIC ||
        save_data.version != FLASH_LAYOUT_VERSION ||
        save_data.size != FLASH_LAYOUT_SIZE) {
        // 第一次上电，或者 flash 里是旧布局的数据：用默认参数
        /* 先把三个自描述字段按当前固件补齐，这样即使本次不立刻存盘，
           save_data 也已经是一份"当前布局"的合法快照。 */
        save_data.header = FLASH_SAVE_MAGIC;
        save_data.version = FLASH_LAYOUT_VERSION;
        save_data.size = FLASH_LAYOUT_SIZE;
        /* 灯效部分用默认值（不碰硬件输出，真正的出图在 led_strip_init()）。
           led_state_set_default() 内部会 memset led_state，并连带把
           led_color_store 重置为默认色表、调用 motor_state_set_default()
           重置电机状态，所以 led / colors / motor 三块都一起回到出厂默认。 */
        led_state_set_default();
        /* 告诉调用者需要存盘：上电后由 user_main() 投递 MSG_USER_SAVE_INFO，
           经过 3 秒防抖后把这份默认参数写进 flash，避免每次上电都重复走
           "默认参数"分支。 */
        need_default = 1;
    } else {
        /* 校验通过：把 flash 里的三块状态分别拷回运行时全局变量。
           用 memcpy 而不是整体赋值 save_data = xxx，是为了让"读 flash 的缓冲"
           和"运行时状态"保持解耦：缓冲里带着 header/version/size，不能污染
           业务结构体。三块各自 memcpy 的长度都用 sizeof(运行时类型)，
           由于前面已校验过 size，这里长度必然一致。 */
        memcpy((u8 *)(&led_state), (u8 *)(&save_data.led), sizeof(led_state_t));
        memcpy((u8 *)(&led_color_store), (u8 *)(&save_data.colors),
               sizeof(led_color_store_t));
        memcpy((u8 *)(&motor_state), (u8 *)(&save_data.motor),
               sizeof(motor_state_t));
    }

    // 上电总是开灯
    /* 无论 flash 里存的是开机还是关机状态，上电都强制开灯：
       产品要求"插电即亮"，用户不需要再按一次开关。
       注意这句在 else 分支之后，所以它会覆盖刚从 flash 恢复的 on_off。 */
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
 *
 * @note 调用线程：10ms 软件定时器 app_tick_10ms() 上下文（中断/定时器级），
 *       必须保持极轻量：只做递减和返回，不能写 flash、不能 printf、不能阻塞。
 * @note 副作用：递减静态倒计时；归零时清使能标志（一次性事件）。
 *       真正的写 flash 不在这里做，而是在返回 1 后由调用者投递
 *       MSG_USER_SAVE_WRITE，交给 msg_task 线程执行 save_user_data_area3()。
 * @note 定时器抖动/丢拍只会让存盘略微推迟，不影响正确性（要求"不需要特别准确"）。
 *
 * @return 1：倒计时刚结束，需要写 flash（只在归零那一拍返回一次）；
 *         0：未使能，或还在计时中。
 */
u8 save_user_data_time_count_down(void)
{
    /* 未使能（从来没请求过存盘，或上一次已经写完了）：直接返回，
       这样空闲时这个 10ms 回调几乎零开销。 */
    if (0 == flag_is_enable_count_down) {
        return 0;
    }

    /* 递减剩余时间。每次调用代表 10ms，所以 300 次 ≈ 3 秒。 */
    if (time_count_down > 0) {
        time_count_down--;
    }

    /* 归零：先清使能标志，保证只上报一次（下一拍开始直接走上面的 return 0），
       再返回 1 让调用者投递写盘消息。
       时序上"先清标志再返回"很重要：如果先返回再由调用者清，中间若又被
       save_user_data_enable() 重新装载，就会出现一次多余的写盘。 */
    if (0 == time_count_down) {
        flag_is_enable_count_down = 0;
        return 1; // 倒计时结束，可以写 flash 了
    }

    return 0;
}

/**
 * @brief 把用户数据写到区域3
 *
 * @note 调用线程：msg_task（user_msg_task）线程，由 MSG_USER_SAVE_WRITE 触发。
 *       绝对不要在 10ms 定时器/中断里调用：syscfg_write 会擦写 flash，耗时
 *       且可能阻塞，放在定时器里会拖垮灯效并可能触发看门狗。
 * @note 副作用：
 *       - 修改全局 save_data（写入 header/version/size 和三块状态快照）；
 *       - os_time_dly(1) 让出 CPU 一拍，给其他任务运行机会，防止写 flash
 *         期间看门狗复位；
 *       - 真正写 flash（syscfg_write，区域 3）；掉电发生在写入过程中时，
 *         记录可能不完整，下次上电会被 header/size 校验识别为无效并回默认值；
 *       - 打印调试信息（printf）。
 *       不投递消息、不请求重绘；写完后 led_state 等运行时状态不受影响。
 *
 * @return 无（写入结果只通过 printf 观察，失败不重试：下一次状态变化会
 *         重新触发一轮 3 秒防抖存盘）。
 */
void save_user_data_area3(void)
{
    int ret = 0;

    save_data.header = FLASH_SAVE_MAGIC; // 表示数据有效
    save_data.version = FLASH_LAYOUT_VERSION;
    save_data.size = FLASH_LAYOUT_SIZE;

    /* 先把当前运行时状态整体快照到 save_data，形成一份"同一时刻"的完整记录。
       顺序：灯效 -> 自定义色表 -> 电机。
       注意这三条 memcpy 要在 os_time_dly(1)（让出 CPU）之前做完：一旦让出
       CPU，别的线程可能改动 led_state/motor_state，快照就会"半新半旧"。 */
    memcpy((u8 *)(&save_data.led), (u8 *)(&led_state), sizeof(led_state_t));
    memcpy((u8 *)(&save_data.colors), (u8 *)(&led_color_store),
           sizeof(led_color_store_t));
    memcpy((u8 *)(&save_data.motor), (u8 *)(&motor_state),
           sizeof(motor_state_t));

    /* 主动让出一拍 CPU：syscfg_write 内部要擦除/写入 flash，耗时较长，
       这里先让其他任务跑一轮，避免长时间独占 CPU 触发看门狗复位。 */
    os_time_dly(1); // 先让出cpu，处理其他任务，防止看门狗复位
    /* 整条记录一次写入：要么写成功，要么下次上电校验失败回默认值，
       不存在"只更新了部分字段"的中间状态。ret 仅用于调试观察。 */
    ret = syscfg_write(CFG_USER_LED_LEDGTH_DATA, (u8 *)(&save_data),
                       sizeof(save_flash_t));

    printf("save info done \n");
}

/**
 * @brief 使能保存（延时 DELAY_SAVE_FLASH_TIMES 后真正写入）
 *
 * @note 调用线程：msg_task（user_msg_task）线程，由 MSG_USER_SAVE_INFO 触发。
 *       本函数不写 flash，只重新装载倒计时，因此可以被高频调用（防抖合并）。
 * @note 副作用：把 time_count_down 重置为 300（= 3000ms / 10ms）并使能倒计时。
 *       若倒计时本来就在跑，则被"重新计时"（即每次请求都从头数 3 秒），
 *       所以连续操作只会在最后一次操作结束 3 秒后落盘一次。
 *       不投递消息、不请求重绘。
 *
 * @return 无
 */
void save_user_data_enable(void)
{
    /* 先清使能标志，再装载计数，最后再使能：
       这样即使中间被 10ms 定时器打断，定时器看到的要么是"未使能"（直接返回，
       不会把刚装载的值误减到 0），要么是"已经装载好的新计数"，
       不会出现"计数是 0 但使能了"导致立刻误写盘的情况。 */
    flag_is_enable_count_down = 0;
    // DELAY_SAVE_FLASH_TIMES / 10 ms 计时
    time_count_down = DELAY_SAVE_FLASH_TIMES / 10;
    flag_is_enable_count_down = 1;
}
