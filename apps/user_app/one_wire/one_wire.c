// 中道单线通讯
// 控制步进电机
#include "system/includes.h"
#include "one_wire.h"
#include "led_strip_sys.h"
#include "led_strip_voice.h"
#include "user_config.h"

/* ==========================================================================
 * 文件功能：中道单线协议 —— 用一根 GPIO（MOTOR_DATA_IO_PORT = PB06）给电机
 *          驱动 IC 发送 16bit 控制字，控制步进电机的启停、方向、转速。
 *
 * 一、为什么用"定时器中断 + 状态机"而不是软件延时
 *     位宽最窄只有 0.5ms（4 个 125us 节拍），如果在任务里用 os_time_dly 打拍
 *     会被系统节拍（10ms）和被抢占打断，波形必然变形，电机 IC 会误判。
 *     所以这里把"打一个节拍"的活儿放在 125us 的硬件定时器中断里：
 *         user_timer_isr()（app_main.c，125us 进一次）
 *             -> one_wire_send()
 *                 -> make_one_wire()  每次中断只推进 1 个 125us 节拍
 *     一帧大约 20ms，也就是约 160 次中断才发完，期间不会阻塞任何线程。
 *
 * 二、波形与协议（全部按 125us 为一个节拍 T，W_xxxMS 都是节拍数）
 *     起始位：低电平 ~9T（约 1.1ms） + 高电平 8T（1.0ms），合计约 2.1ms
 *     数据位：先低 4T（0.5ms），再按数据决定高电平宽度：
 *                bit = 0 -> 高 4T（0.5ms）  该位共 1.0ms
 *                bit = 1 -> 高 8T（1.0ms）  该位共 1.5ms
 *     结束位：低电平 16T（2.0ms），然后回到空闲高电平
 *     数据顺序：先发 bit0（LSB first），共 INS_LEN = 16 位
 *     校验：协议本身没有校验字节！靠 motor_send_data() 连发 3 帧来容错，
 *           电机 IC 只要收到一帧正确波形就会执行。
 *
 * 三、16bit 控制字的位定义（motor_package_data() 组包）
 *         bit0 ~ bit2 : 模式  0b000 停止 / 0b100 正转 / 0b101 反转
 *         bit6        : 方向  0 = 正转，1 = 反转（反转模式必须置 1）
 *         bit8 ~ bit15: 速度  转速档位值，取自 motor_period[]，
 *                              数值越小转得越快（8 最快，35 最慢）
 *         bit3 ~ bit5、bit7 以及高字节以外的位保留，固定为 0
 *     例：正转 + 8 档 -> 0x0804；反转 + 8 档 -> 0x0845；停止 + 8 档 -> 0x0800
 *
 * 四、线程模型
 *     - make_one_wire()：125us 定时器中断上下文，必须极短、绝不阻塞、不打印；
 *     - one_wire_send()：同上（只被中断调用）；
 *     - motor_send_data()：会 os_time_dly 等待整帧发完，只能在 msg_task 里调；
 *     - motor_mode_tick()：motor_task 线程每 10ms 调一次；
 *     - 其余 set/pack 接口都是普通函数，只改内存变量，不阻塞。
 * ========================================================================== */

static volatile u16 send_base_ins = 0;
u8 motor_period[6] = {
    8,  13, 18,
    21, 26, 35}; // 转速  app指令，需要将 8 13 18 21 26 转换成相应的16进制

/* 转速档位表：下标即 motor_state.speed_index（0 ~ 5），对应 app 的 6 个速度档。
   数值直接作为控制字的 bit8 ~ bit15 下发，数值越小电机转得越快（周期越短）：
     8  -> 最快（声控模式下"加速"用这个值）
     35 -> 最慢（声控模式下"减速"用这个值，见 MOTOR_PERIOD_SLOWEST）
   注意：app 下发的 8/13/18/21/26 本来就是十进制数值，下发时不需要"转成
   16 进制"——它们就是速度字节的原值，只是写文档时习惯用 0x08/0x0D 表示。
   表中 6 个档位，而 UI 常用的是前 5 个；35 是声控模式专用的最慢档。 */

/* 已经组好包、等待被 make_one_wire() 取走发送的 16bit 控制字 */
static volatile u16 motor_mode_data = 0;

/* 电机运行状态 */
/* 该结构体会整块存入 flash（见 one_wire.h 里的说明），所以不要随手加
   只在运行时有效的临时字段，否则会把垃圾数据写进存储区。 */
motor_state_t motor_state;

// ======================================================================
// 发送数据期间，使用到的各个变量和配置：
static volatile u8 flag_is_just_begin =
    1; // 标志位，是否刚开始进入发送；0--否，1--是
// #define INS_LEN (7) // 指令长度
// #define INS_LEN (16 - 1) // 指令长度
#define INS_LEN (16) // 指令长度
#define W_0_5MS 4    // 脉宽0.5ms
#define W_1MS   8
#define W_2MS   16
static volatile u8 send_cnt = 0;
static volatile u8 step = 0;       // 控制发送阶段的状态机
static volatile u8 _125ms_cnt = 0; // 125us
static volatile u8 h_l = 0;        // 0:输出低电平，1：高电平
static volatile u8 send_en = 0;    // 0:不发送， 1：发送   使能变量
static volatile u16 count_ = 0;
// ======================================================================

/* 上面这些变量的含义再展开说明一次（都是 make_one_wire 的状态机私有量，
   因为中断函数没有"调用栈上还能跨次保留"的能力，只能放静态量）：
     INS_LEN     = 16，一帧的数据位数，发满 16 位就进结束位阶段
     W_0_5MS = 4   4 个 125us 节拍 = 0.5ms
     W_1MS   = 8   8 个 125us 节拍 = 1.0ms
     W_2MS   = 16  16 个 125us 节拍 = 2.0ms
     send_cnt    已经发出的数据位数 0 ~ 15
     step        状态机阶段：0 = 起始位，1 = 发数据位，2 = 结束位
     _125ms_cnt  当前电平面已经持续了几个 125us 节拍（到 W_xxxMS 就翻转）
     h_l         当前电平阶段：0 = 正在输出低电平，1 = 正在输出高电平
     send_en     发送使能：0 = 空闲（中断里直接返回），1 = 发送中
     count_      起始位之前的"引导等待"计数器（见 case 0 的注释）
     flag_is_just_begin 1 = 下一次调用要重新装载数据并复位所有状态机变量 */

/**
 * @brief  mcu通讯接口
 *
 */
/* 功能：把电机通信脚配置成推挽输出，空闲态为高电平
 * 参数：无
 * 返回：无
 * 副作用：不阻塞、不投递消息；只配置 GPIO；在 user_main() 初始化阶段调用
 *         （必须在使能 125us 定时器中断之前，否则第一帧波形会打到未配置的脚上）
 * 说明：
 *   gpio_set_die(port, 1)        使能数字输入（这里虽然只做输出，但 SDK
 *                                的推挽输出配置习惯上会一起打开）
 *   gpio_set_pull_up(port, 1)    打开上拉，保证空闲时总线是高电平，
 *                                协议规定空闲态为高（对应结束位之后的电平）
 *   gpio_direction_output(port, 1) 设为输出并立刻输出高电平 */
void mcu_com_init(void)
{
    gpio_set_die(MOTOR_DATA_IO_PORT, 1);
    gpio_set_pull_up(MOTOR_DATA_IO_PORT, 1);
    gpio_direction_output(MOTOR_DATA_IO_PORT, 1);
}

/**
 * @brief 打包基本数据  数据包
 *
 */
/* ↑ 下面是"老版本"的组包实现，已经被 motor_package_data() 取代，
     整体用注释保留下来作为协议位定义的参考资料（里面能看到早期的位分配：
     bit0~bit2 模式、bit6 方向、bit7 开关灯、bit8~bit15 速度）。
     注意它没有参与编译，改动它不会影响任何行为，但也不要直接删掉——
     位定义的历史依据都在这里。
   当前实际使用的组包函数见文件末尾的 motor_package_data()。 */
// void pack_base(void)
// {
// #if 0

//     u8 p;
//     send_base_ins = 0;
//     send_base_ins |= motor_state.mode; // bit0 ~ bit2 电机模式

//     // 验证速度值范围是否正确
//     {
//         for (p = 0; p < 6; p++)
//         {
//             if (motor_period[p] == motor_state.period)
//             {
//                 break;
//             }
//         }

//         if (p > 5)
//         {
//             p = 0;
//         }

//         send_base_ins |= ((u16)motor_period[p] << 8); // bit8 ~ bit15，电机速度
//     }

//     if (motor_state.dir)
//     {
//         send_base_ins |= BIT(6); // bit6 0:正转，1:反转
//     }
// #endif

//     send_base_ins = 0;

//     // 速度值
//     send_base_ins |= ((u16)motor_state.period << 8); // bit8 ~ bit15，电机速度

//     switch (motor_state.mode)
//     {
//     case MOTOR_MODE_STOP:
//         // send_base_ins &= ~(0x07 << 0); // 0b-000 停止
//         break;
//     case MOTOR_MODE_FORWARD:
//         send_base_ins |= 0x01 << 2; // 0b-100 360度转动
//         // send_base_ins &= ~(0x01 << 6); // bit6 0:正转
//         break;
//     case MOTOR_MODE_REVERSE:
//         send_base_ins |= (0x01 << 2 | 0x01 << 0); //
//         send_base_ins |= 0x01 << 6;               // bit6 1：反转
//         break;
//     case MOTOR_MODE_FORWARD_REVERSE:
//         // 正反转，由程序控制
//         break;
//     case MOTOR_MODE_MUSIC_RULATION:
//         // 音乐律动，由程序控制
//         break;
//     }

//     // bit7 0：开灯，1：关灯
//     // send_base_ins &= ~(0x01 << 7); // 实际测试是 关灯
//     // send_base_ins |= (0x01 << 7); // 实际测试是 开灯

//     // printf("send_base_ins == 0x %x\n", (u16)send_base_ins);
// }

/* 功能：查询单线发送是否还在进行中
 * 参数：无
 * 返回：1 = 正在发送（send_en 还没被状态机清掉），0 = 空闲
 * 副作用：不阻塞、不投递消息；可在任意上下文调用（只读一个 volatile 变量）
 * 注意命名：函数名叫 ..._send_end，但语义是"返回发送使能位"，
 *           1 表示"还没发完"，别按字面理解成"发送已结束"。 */
u8 is_one_wire_send_end(void)
{
    return send_en;
}

/* 功能：使能一帧单线发送
 * 参数：无
 * 返回：无
 * 副作用：不阻塞、不投递消息；只置两个 volatile 变量；
 *         真正的波形由 125us 中断里的 make_one_wire() 产生，
 *         所以本函数调用后不会立刻发出任何电平变化，只等下一个节拍。
 *         可在任意上下文调用（包括中断），但一般由 msg_task 调用。 */
void one_wire_send_enable(void)
{
    /* flag_is_just_begin 必须在 send_en 之前置 1：
       状态机在 flag_is_just_begin 为 1 时会先复位 send_cnt/step/h_l/count_，
       并一次性把 send_base_ins 拷进静态的 dat，保证这一帧从头开始发。 */
    flag_is_just_begin = 1;
    send_en = 1;
}

/* 功能：立刻停止单线发送（把使能位清零）
 * 参数：无
 * 返回：无
 * 副作用：不阻塞、不投递消息；只清 send_en；
 *         中断里 make_one_wire() 下一拍就会发现 send_en == 0 而复位状态机，
 *         波形会在当前电平上被打断（电机 IC 会丢弃这一帧，这是预期行为）。
 *         用于 motor_send_data() 在重新装数据前"先停后发"，避免新旧数据串帧。 */
void one_wire_send_disable(void)
{
    send_en = 0;
}

/**
 * @brief 构造单线通讯协议，16bit  构造波形
 *          从dat的最低位开始发送
 *
 * @param dat
 */
/* 功能：单线波形状态机——每次调用只推进一个 125us 节拍，产出 1bit 的电平
 * 参数：无（数据从全局 send_base_ins 取，只在"刚开始"那一刻取一次）
 * 返回：无
 * 副作用：不阻塞、不开中断、不投递消息；直接操作 GPIO；
 *         **运行在 125us 定时器中断上下文**，函数体必须极短，
 *         绝对不能调用 printf / os_time_dly / 信号量等任何阻塞接口。
 *         标记为 weak 是为了允许应用层（或不同电机 IC 的方案）用同名
 *         强符号整体替换这套波形生成逻辑，不改本文件也能换协议。
 *
 * 状态流转（step）：
 *     0 起始位  ->  1 依次发 16 个数据位  ->  2 结束位  ->  清 send_en 回空闲
 * 电平流转（h_l）：
 *     每个位都由"先低后高"两段拼成，h_l 记录当前处在哪一段，
 *     _125ms_cnt 记录当前段已经持续了几个节拍。 */
void __attribute__((weak)) make_one_wire(void)
{
    static volatile u16 dat = 0;

    /* 未使能：复位"刚开始"标志后立刻返回。
       放在函数最前面是为了让"关掉发送"这条路径的开销最小——
       空闲时每 125us 都会进一次这里，必须尽快退出。 */
    if (send_en == 0) {
        flag_is_just_begin = 1;
        return;
    }

    /* 一帧的"第一拍"：把所有状态机变量复位，并把待发数据锁存到 dat。
       数据只在开头取一次（而不是每一拍都去读 send_base_ins），
       因为发送要持续约 20ms，期间上层可能已经改写了 send_base_ins，
       逐拍去读会导致同一帧里前后位不一致、电机转速乱跳。 */
    if (flag_is_just_begin) {
        flag_is_just_begin = 0;
        count_ = 0;
        h_l = 0;
        send_cnt = 0;
        step = 0;

        dat = send_base_ins; // 每次发送只获取一次数据，避免重复获取
        // printf("just begin\n");
    }

    // printf("dat == 0x %x\n", (u16)dat); // 这里打印看不出问题

    /* 三阶段状态机：起始位 / 数据位 / 结束位。
       每个 case 里都只做"计数 + 到点翻转电平"，没有任何延时或循环等待，
       所以单次执行时间是常数级（几十个指令周期），满足中断里的时间要求。 */
    switch (step) {
    case 0: // 起始位
        /***********************************************************/
        // 解决了app发送指令的，波形不正确的问题，但是问题愿意未清晰
        /* 引导等待：先空跑一段再拉低，给上一次发送（或上电）留出总线
           稳定时间，也避免紧跟在上一条指令后面时电机 IC 把两次的起始位
           连起来误判成更宽的脉冲。
           计数单位是 125us 节拍：40 个节拍 = 5ms（原注释按半周期记为 2.5ms，
           以节拍数计算为准）。注意 count_ 到 41 才往下走，所以实际是
           41 x 125us ≈ 5.1ms。 */
        if (count_ <= 40) // 2.5ms
        {
            count_++;
            return;
        }
        /**********************************************************/
        /* 起始位 = 低电平约 1.1ms + 高电平 1.0ms：
           - h_l == 0（低电平段）：一直输出低，节拍数超过 W_1MS(8) 后翻高。
             因为这里用的是 ">" 而不是 "=="，计数值要走到 9 才翻高，
             所以低电平是 9 个节拍（约 1.125ms）而不是 8 个；
             这个偏差是实测可用的，电机 IC 的容差足够覆盖。
           - h_l == 1（高电平段）：数满 W_1MS(8) 个节拍后拉低，
             并把 step 推进到 1，开始发数据位。 */
        if (h_l == 0) {
            gpio_direction_output(MOTOR_DATA_IO_PORT, 0);
            _125ms_cnt++;

            //++_125ms_cnt;
            if (_125ms_cnt > (W_1MS)) // 从1开始
            {
                gpio_direction_output(MOTOR_DATA_IO_PORT, 1);

                h_l = 1;
                _125ms_cnt = 0;
            }
        } else {
            // gpio_direction_output(MOTOR_DATA_IO_PORT, 1);
            _125ms_cnt++;

            if (_125ms_cnt == W_1MS) {
                gpio_direction_output(MOTOR_DATA_IO_PORT, 0);
                h_l = 0;
                step = 1;
                _125ms_cnt = 0;
            }
        }
        break;

    case 1: // 发送中
        /* 数据位的公共低电平段：无论这一位是 0 还是 1，都先低 W_0_5MS(4) 个
           节拍（0.5ms）。这一段结束后把电平翻高，再按位的值决定高电平持续
           0.5ms（0）还是 1.0ms（1）——接收端就是靠高电平的宽度来区分 0/1 的。 */
        if (h_l == 0) {
            // gpio_direction_output(MOTOR_DATA_IO_PORT, 0);
            _125ms_cnt++;

            if (_125ms_cnt == W_0_5MS) {

                gpio_direction_output(MOTOR_DATA_IO_PORT, 1);
                h_l = 1;
                _125ms_cnt = 0;
            }
        } else {
            /* 高电平段：从 dat 的最低位开始，send_cnt 指向当前正在发的位。
               (dat >> send_cnt) & 0x01 取出该位（LSB first，与电机 IC 一致）。 */
            if ((dat >> send_cnt) & 0x01) // 1
            {
                /* 该位为 1：高电平保持 W_1MS(8) 个节拍 = 1.0ms，
                   整位 0.5 + 1.0 = 1.5ms。数满后拉低并推进到下一位。 */
                // gpio_direction_output(MOTOR_DATA_IO_PORT, 1);
                _125ms_cnt++;

                if (_125ms_cnt == W_1MS) {
                    gpio_direction_output(MOTOR_DATA_IO_PORT, 0);

                    h_l = 0;
                    _125ms_cnt = 0;
                    // 完成1bit发送
                    send_cnt++;
                    /* 16 位发满就进结束位阶段（step = 2），
                       send_cnt 在这里先清 0，等结束位发完再回空闲。 */
                    if (send_cnt == INS_LEN) {
                        send_cnt = 0;
                        step = 2;
                    }
                }
            } else {
                /* 该位为 0：高电平只保持 W_0_5MS(4) 个节拍 = 0.5ms，
                   整位 1.0ms。其余逻辑与 bit = 1 完全对称。 */
                // gpio_direction_output(MOTOR_DATA_IO_PORT, 1);
                _125ms_cnt++;
                if (_125ms_cnt == W_0_5MS) {
                    gpio_direction_output(MOTOR_DATA_IO_PORT, 0);
                    h_l = 0;
                    _125ms_cnt = 0;
                    // 完成1bit发送
                    send_cnt++;
                    if (send_cnt == INS_LEN) {
                        send_cnt = 0;
                        step = 2;
                    }
                }
            }
        }

        break;

    case 2: // 发送结束
        /* 结束位（帧停止位）：低电平保持 W_2MS(16) 个节拍 = 2.0ms，
           然后拉高回到空闲态。
           收尾时把 step/send_cnt 复位、send_en 清零、flag_is_just_begin 置 1，
           这样下一帧（或下一次使能）一定从起始位重新开始，不会接在半帧后面。
           这里只处理 h_l == 0 的低电平段——因为进入 case 2 时电平已经是低，
           拉高之后不再需要别的动作，直接等下一次使能即可。 */
        if (h_l == 0) {
            gpio_direction_output(MOTOR_DATA_IO_PORT, 0);
            _125ms_cnt++;
            if (_125ms_cnt == W_2MS) {
                gpio_direction_output(MOTOR_DATA_IO_PORT, 1);

                _125ms_cnt = 0;
                step = 0;
                send_cnt = 0;
                send_en = 0; // 等待下一次触发
                flag_is_just_begin =
                    1; // 发送完成，清除该标志位，等待下一次发送

                // printf("send end\n");
            }
        }
        break;
    }
    //  gpio_direction_output(IO_PORTA_01, 0);
}

// 数据发送使能
// void enable_one_wire(void)
// {
//     // send_en = 0; // 不让发送中断继续发送
//     // pack_base(); // 打包数据
//     // flag_is_just_begin = 1;
//     // send_en = 1;

//     one_wire_send_disable();
//     motor_mode_package_data(motor_state.mode, motor_state.period);
//     send_base_ins = motor_mode_data; // send_base_ins ， 最终要发送给电机ic的数据
//     one_wire_send_enable();
// }
/* ↑ 老版本的"一次发送"封装，已被 motor_send_data()（带 3 次重发）取代，
     保留作参考：可以看出"先 disable、再装 send_base_ins、最后 enable"
     这个顺序是必须的，否则中断可能在数据只拷了一半时就开始发。 */

/**
 * @brief 125ms调用一次  放在定时器使用
 *
 */
/* ↑ 函数名上面的注释写的是 125ms，实际是 **125us** 调用一次
     （app_main.c 的 user_timer_isr 是 125us 周期定时器）；
     如果真按 125ms 调用，波形会被拉长 1000 倍，电机完全不能工作。 */
/* 功能：125us 定时器中断里调用，驱动单线波形状态机
 * 参数：无
 * 返回：无
 * 副作用：不阻塞、不投递消息；直接操作 GPIO；
 *         **运行在定时器中断上下文**，只允许调用 make_one_wire()，
 *         不要在这里加任何打印、延时或业务逻辑。
 * 说明：AT_VOLATILE_RAM_CODE（放在 RAM 里执行）被注释掉了，
 *       目前函数体在 flash 中运行；若遇到"中断里访问 flash 与擦写冲突"
 *       导致的偶发波形异常，可以把它打开验证。 */
// AT_VOLATILE_RAM_CODE
void one_wire_send(void)
{
    /*
        发送未使能，不发送

        测试发现，即使准备发送的数据打印出来没有问题，
        实际观察发现电机转速变了

        可能是中断导致数组访问冲突，还未准备完数据就已经有中断
    */
    /* 这里的 !is_one_wire_send_end() 就是 !send_en：
       send_en == 0（空闲）时直接返回，不进状态机，
       让 125us 中断的开销降到最低（空闲时几乎不占 CPU）。
       上面那段原始笔记说的是一个真实踩过的坑：上层"组包"和中断"取包"
       之间没有同步，如果中断在上层只写到一半时就进来发，
       发出去的会是新旧混合的数据（表现为电机转速莫名其妙变了）。
       解决办法就是"整帧只锁存一次 dat" + "先 disable 再改 send_base_ins"，
       见 make_one_wire() 开头和 motor_send_data()。 */
    if (!is_one_wire_send_end()) {
        return;
    }

    make_one_wire();
}

// -------------------------------------------------------------------API
/**
 * @brief 设置电机的模式
 *
 * @param mode
 */
/* 功能：记录电机模式（停止/正转/反转/正反转/音乐律动）
 * 参数：mode —— motor_mode_t，取值见 one_wire.h 的 MOTOR_MODE_xxx
 * 返回：无
 * 副作用：不阻塞、不投递消息、不发送数据；只改 motor_state.mode；
 *         真正的下发要另外调用 motor_package_data() + 投递
 *         MSG_SEQUENCER_ONE_WIRE_SEND_INFO 消息，由 msg_task 执行发送；
 *         可在任意线程调用（一般来自 app 协议处理）。 */
void one_wire_set_mode(motor_mode_t mode)
{
    motor_state.mode = mode;
#if USER_DEBUG_ENABLE
    printf("base_ins.mode = %u\n", (u16)motor_state.mode);
#endif
}

/**
 * @brief 设置电机转速
 *
 * @param p ：8s 13s 18s 21s 26s
 */
/* 功能：记录电机转速档位值（直接作为控制字 bit8 ~ bit15 下发）
 * 参数：p —— 转速值，取 motor_period[] 里的某个值：8/13/18/21/26/35，
 *            数值越小转得越快（8 最快，35 最慢）
 * 返回：无
 * 副作用：不阻塞、不投递消息；只改 motor_state.period，不发送数据；
 *         可在任意线程调用。
 *         传进来的值不做合法性校验——如果传了表外的值，电机 IC 可能按
 *         未知档位处理，所以调用点请只用 motor_period[] 或
 *         MOTOR_PERIOD_FASTEST / MOTOR_PERIOD_SLOWEST 这两个宏。 */
void one_wire_set_period(u8 p)
{
    // if (motor_state.mode == 0x05)
    // { // 如果是声控模式，直接返回
    //     return;
    // }
    /* ↑ 曾经想"声控模式不允许手动改转速"，后来放开了：
       声控模式的速度由 motor_music_rulation_mode_handle() 自己控制，
       手动设置不会影响它（下次状态机跑起来会覆盖），所以这段限制被注释掉。 */
    motor_state.period = p;

#if USER_DEBUG_ENABLE
    printf("base_ins.period = %d\n", motor_state.period);
#endif
}

/**
 * @brief 设置电机正反转
 *
 */
// void one_wire_set_dir(void)
// {
//     printf("base_ins.dir = %d\n", motor_state.dir);
//     motor_state.dir = !motor_state.dir;
// }
/* ↑ 直接翻转 motor_state.dir 的接口：只改标志、不重发数据，容易和
     正反转状态机（motor_forward_reverse_mode_handle）打架，已弃用。
     现在方向统一由状态机在切换正/反转时显式赋值再组包发送。 */

/*************************************音乐律动模式**************************************/

/**
 * @brief 效果：反转
 *
 */
// void stepmotor_direction(void)
// {
//     // one_wire_set_dir();
//     motor_state.dir = 1;
// }
/* ↑ 已被状态机取代：声控/正反转模式下方向由状态机统一管理，
     单独置 dir 而不重新组包发送，对电机没有任何实际作用。 */

/**
 * @brief 效果：调到最慢速度
 *
 */
/* 功能：把 motor_state.period 设为 26（历史实现里的"最慢档"）
 * 参数：无
 * 返回：无
 * 副作用：不阻塞、不投递消息、不发送数据；只改 motor_state.period；
 *         不判断当前模式，调用方（effect_stepmotor）负责判断。
 * 注意：26 是 motor_period[4]，属于"UI 五档"里的最慢；
 *       新代码（motor_music_rulation_mode_handle）用的是
 *       MOTOR_PERIOD_SLOWEST = 35，比这里更慢一档。 */
void stepmotor_music_minSpeed(void)
{

    // motor_state.dir = 0;
    motor_state.period = 26;
}

/**
 * @brief 效果：调到最快速度
 *
 */
/* 功能：把 motor_state.period 设为 8（最快档）
 * 参数：无
 * 返回：无
 * 副作用：不阻塞、不投递消息、不发送数据；只改 motor_state.period；
 *         不判断当前模式，调用方负责判断。
 *         8 是 motor_period[0]，也就是 MOTOR_PERIOD_FASTEST。 */
void stepmotor_music_maxSpeed(void)
{
    // motor_state.dir = 0;
    motor_state.period = 8;
}

/**
 * @brief 设置是最慢
 *
 */
/* 功能：如果当前不是最慢档，就切到最慢档并投递一次发送请求
 * 参数：无
 * 返回：无
 * 副作用：不阻塞（只 post 任务消息，不等待发送完成）；**会投递消息**
 *         os_taskq_post("msg_task", MSG_SEQUENCER_ONE_WIRE_SEND_INFO)，
 *         由 user_msg_task 调 motor_send_data() 真正发波形；
 *         可在非中断上下文调用（os_taskq_post 不能在中断里用）。
 * 说明：先比较 period 再动，是为了避免同一个速度被重复组包/重复发送，
 *       省掉无意义的 BLE 无关的电机报文和 CPU 开销。 */
void set_stepmotor_slow(void)
{
    if (motor_state.period != 26) {
        stepmotor_music_minSpeed();
        motor_package_data(motor_state.mode, motor_state.period);
        os_taskq_post("msg_task", 1, MSG_SEQUENCER_ONE_WIRE_SEND_INFO);
    }
}

/**
 * @brief 设置是最快
 *
 */
/* 功能：如果当前不是最快档，就切到最快档并投递一次发送请求
 * 参数：无
 * 返回：无
 * 副作用：不阻塞；**会投递消息** MSG_SEQUENCER_ONE_WIRE_SEND_INFO；
 *         可在非中断上下文调用。
 *         与 set_stepmotor_slow() 对称：值没变就不重发。 */
void set_stepmotor_fast(void)
{
    if (motor_state.period != 8) {
        stepmotor_music_maxSpeed();
        motor_package_data(motor_state.mode, motor_state.period);
        os_taskq_post("msg_task", 1, MSG_SEQUENCER_ONE_WIRE_SEND_INFO);
    }
}

/**
 * @brief 声控步进电机
 *
 */
/* 功能：声控律动的"旧实现"——听到声音就加速，静音超时就减速
 * 参数：无
 * 返回：无
 * 副作用：不阻塞；通过 set_stepmotor_fast/slow() 间接**投递消息**；
 *         内部有 static 计数值，跨调用保留。
 * 说明：
 *   1) 只在 MOTOR_MODE_MUSIC_RULATION 模式下动作，其他模式直接跳过；
 *   2) 超时门限 100 次：按 10ms 调用一次算约 1s 没有声音就降速；
 *   3) 目前工程内没有找到本函数的调用点，实际生效的是
 *      motor_music_rulation_mode_handle()（2s 超时 + 快慢两档），
 *      这里保留作为历史实现，改动它不会影响现有行为。 */
void effect_stepmotor(void)
{
    static u8 stepmotor_sound_cnt = 0; // 超时计数值

    if (motor_state.mode == MOTOR_MODE_MUSIC_RULATION) {

        /* 有声控触发：立刻切最快，并把超时计数清零（重新开始计时） */
        if (get_sound_triggered_by_motor()) {
            set_stepmotor_fast();
            // printf("1111\n");
            stepmotor_sound_cnt = 0;
        }

        /* 计数值封顶在 100，避免 u8 溢出回绕后误判"刚静音" */
        if (stepmotor_sound_cnt < 100) {
            stepmotor_sound_cnt++;
        }

        /* 连续 100 次（约 1s）没有声音：降到最慢档，进入"等待下一次声音"状态。
           set_stepmotor_slow() 内部会判断是否已经是最慢，已经是就不重发。 */
        if (stepmotor_sound_cnt >= 100) {
            // printf("2222\n");
            set_stepmotor_slow();
        }
    }
}

/**
 * @brief 准备要发送给电机ic的数据
 *
 * @param mode 只支持停止、正转、反转，其他模式需要结合当前函数和对应的处理函数来处理
 *          MOTOR_MODE_STOP
 *          MOTOR_MODE_FORWARD
 *          MOTOR_MODE_REVERSE
 * @param speed_val 速度值，0~255
 */
/* 功能：把模式 + 速度拼成一个 16bit 控制字，暂存在 motor_mode_data 里
 * 参数：mode      —— 只处理 STOP / FORWARD / REVERSE 三种；
 *                    FORWARD_REVERSE 和 MUSIC_RULATION 是"由程序控制"的复合模式，
 *                    它们的实际下发由各自的状态机在合适的时机用
 *                    FORWARD / REVERSE 调用本函数完成，所以这里不处理。
 *       speed_val —— 速度字节（控制字 bit8 ~ bit15），一般传 motor_state.period
 * 返回：无
 * 副作用：不阻塞、不投递消息、不发波形；只改静态变量 motor_mode_data；
 *         可在任意线程调用，但要真正发出去必须再调 motor_send_data()
 *         或投递 MSG_SEQUENCER_ONE_WIRE_SEND_INFO。
 * 组包结果（以 speed = 8 为例）：
 *     STOP    -> 0x0800   （bit0~2 全 0 = 停止）
 *     FORWARD -> 0x0804   （bit2 = 1，0b100 = 360 度正转）
 *     REVERSE -> 0x0845   （bit2 = 1、bit0 = 1，且 bit6 = 1 置反转）
 * 注意 REVERSE 必须同时置 bit6：电机 IC 只有在 bit6 = 1 时才认 bit0 的
 * 反转含义（详见下面 case 里的注释）。 */
void motor_package_data(motor_mode_t mode, u8 speed_val)
{
    motor_mode_data = 0;

    // 速度值
    /* 速度放在高字节：bit8 ~ bit15。低字节留给模式和方向位，
       这样速度范围（0~255）不会被模式位挤掉。 */
    motor_mode_data |= ((u16)speed_val << 8); // bit8 ~ bit15，电机速度

    /* 模式位只用 bit0 ~ bit2 三位，其余保留为 0：
       停止 0b000 / 正转 0b100 / 反转 0b101。
       这里没有 default 分支——传入复合模式（3、5）时只有速度位有效，
       相当于"只保速不动模式"，不会破坏当前电机状态。 */
    switch (mode) {
    case MOTOR_MODE_STOP:
        // motor_mode_data &= ~(0x07 << 0); // 0b-000 停止
        /* 停止就是把模式位全留 0，而 motor_mode_data 刚清零过，
           所以这里不需要任何操作（那句注释掉的历史代码是等价的写法）。 */
        break;
    case MOTOR_MODE_FORWARD:
        motor_mode_data |= 0x01 << 2; // 0b-100 360度转动
        // motor_mode_data &= ~(0x01 << 6); // bit6 0:正转
        /* bit6 保持 0 即正转，所以这行清 bit6 的代码可有可无，已注释。 */
        break;
    case MOTOR_MODE_REVERSE:
        // 由于电机ic的反转模式只在声控模式的前提下有效，这里需要设置电机的模式为声控模式
        /* 反转的两个必要动作：
             置 bit2 | bit0 = 0b101，告诉 IC 进入"反转"这个子模式；
             置 bit6 = 1，这才是 IC 真正识别的方向位。
           实测只置 bit0/bit2 而不置 bit6 时，电机仍然按正转跑，
           所以这两步缺一不可。 */
        motor_mode_data |= (0x01 << 2 | 0x01 << 0);
        motor_mode_data |= 0x01 << 6; // bit6 1:反转
        break;
    }
}

/**
 * @brief 完成一次数据的发送
 *
 * @attention 内部调用了 os_time_dly ，不能在时间敏感的任务中调用
 */
/* 功能：把 motor_mode_data 真正发到总线上——连发 3 帧，提高电机 IC 的接收成功率
 * 参数：无
 * 返回：无
 * 副作用：**会阻塞**：每帧都要 os_time_dly(1) 等 125us 中断把约 20ms 的
 *         波形发完，3 帧下来约 60~70ms，期间会主动让出 CPU；
 *         不投递消息；直接写 send_base_ins 并开关 send_en；
 *         只能在 msg_task（user_msg_task 收到 MSG_SEQUENCER_ONE_WIRE_SEND_INFO
 *         时）这类允许阻塞的线程里调用，**不能在中断或时间敏感任务里调用**。
 * 为什么发 3 次：单线协议没有校验字段，电机 IC 在干扰下可能漏收或误判某一位；
 *         连发 3 帧后只要有一帧被正确解析就会执行，代价只是几十毫秒的延迟，
 *         而人眼看到的只是一次转动，因此这个重发策略非常划算。 */
void motor_send_data(void)
{
    // 防止电机ic接收时丢失了数据，这里要多发送几次
    for (u8 i = 0; i < 3; i++) {
        /* 等上一帧彻底发完（send_en 被状态机清零）才能动 send_base_ins，
           否则中断可能正在按旧数据打波形，新旧数据混在一帧里，
           表现为"电机转速突然变了"（见 one_wire_send 里的笔记）。 */
        while (is_one_wire_send_end()) {
            // 如果之前的数据没有发送完成，等待发送完成
            os_time_dly(1);
        }

        /* 必须先 disable 再改数据：中断里看到 send_en == 0 只会复位标志，
           不会去读 send_base_ins，这样改数据的过程是安全的。
           顺序颠倒（先改数据再 disable）会出现"半帧旧数据 + 半帧新数据"。 */
        one_wire_send_disable();
        send_base_ins = motor_mode_data;
#if USER_DEBUG_ENABLE
        // printf("motor_mode_data == %x\n", motor_mode_data);
#endif
        /* 置 flag_is_just_begin，中断下一拍就会重新锁存 dat 并从起始位开始发 */
        one_wire_send_enable();
    }
}

// ======================================================================
// 电机模式状态机
// ----------------------------------------------------------------------
// 各模式的状态机在"进入模式"时要复位自己的计数器，
// 这里统一在模式切换时做复位，处理函数里就不用再判断模式了
/* 这样设计的好处：处理函数只关心"进入模式之后要做什么"，
   不用在每个函数里写 if (mode != last_mode) 之类的重复判断；
   复位点只有 motor_mode_tick() 一处，逻辑集中、不易漏。 */
enum
{
    MOTOR_FR_STATE_BEGIN = 0, // 刚进入正反转，先正转
    MOTOR_FR_STATE_HANDLING,  // 正在处理正反转
};

#define MOTOR_FR_TIMEOUT_CNT (10 * 1000 / 10) // 10s，10ms 调用一次
/* 正/反转各持续 10s：10*1000/10 = 1000 次 10ms 计数。
   写成表达式而不是 1000，是为了让"10 秒"这个意图一眼可见。 */

/* 声控模式下，电机快速转动的超时时间（2s，10ms 调用一次） */
/* 2s 没有声音就回到最慢档：2000/10 = 200 次计数。
   这个值决定了"音乐停下来之后电机多久变慢"，改小会让律动更灵敏但更抖。 */
#define MOTOR_MUSIC_TIMEOUT_CNT (2000 / 10)

static u8 motor_fr_state = MOTOR_FR_STATE_BEGIN;
static u32 motor_fr_time_cnt = 0;
static u8 motor_music_timeout_cnt = 0;
static u8 motor_music_is_slowest = 0;

/**
 * @brief 电机正反转：正转 10s、反转 10s 循环
 */
/* 功能：正反转模式的 10ms 状态机——先正转 10s，再反转 10s，如此循环
 * 参数：无
 * 返回：无
 * 副作用：**会阻塞**（内部调用 motor_send_data()，约 60ms）；
 *         不投递消息，直接发波形；运行在 motor_task 线程（10ms 一次），
 *         因此不能把它挪到定时器中断里。
 * 说明：
 *   - 第一次进入（BEGIN）先无条件发一帧正转，保证模式一进来电机就动；
 *   - 之后每满 MOTOR_FR_TIMEOUT_CNT 次调用（10s）翻转一次方向；
 *   - motor_state.dir 与实际下发的方向保持一致，供上层状态上报使用。 */
void motor_forward_reverse_mode_handle(void)
{
    if (motor_fr_state == MOTOR_FR_STATE_BEGIN) {
        // 刚进入正反转模式，先让电机正转
        motor_state.dir = 0;
        motor_package_data(MOTOR_MODE_FORWARD, motor_state.period);
        motor_send_data();
        motor_fr_state = MOTOR_FR_STATE_HANDLING;
    }

    /* 10ms 计时：时间没到就一直累加并返回（只做一次自增，开销可忽略） */
    motor_fr_time_cnt++;
    if (motor_fr_time_cnt < MOTOR_FR_TIMEOUT_CNT) {
        return;
    }

    /* 时间到：清计时、翻转方向、重新组包并发送 */
    motor_fr_time_cnt = 0;
    motor_state.dir = !motor_state.dir;

    /* 按 dir 选模式：1 -> 反转（带 bit6），0 -> 正转。
       注意这里必须用 MOTOR_MODE_REVERSE/FORWARD 这两个"单次"模式，
       不能直接传 MOTOR_MODE_FORWARD_REVERSE（那样组包函数不会置方向位）。 */
    motor_package_data(motor_state.dir ? MOTOR_MODE_REVERSE
                                       : MOTOR_MODE_FORWARD,
                       motor_state.period);
    motor_send_data();
}

/**
 * @brief 电机声控模式：有声控信号时加速，超时后回到最慢
 *
 * @note 速度只与 motor_state.sensitivity 有关，与 period 无关
 */
/* 功能：音乐律动模式的 10ms 状态机——收到声控触发就切最快档并重置计时，
 *       连续 2s 没有声音就回到最慢档（只发一次，不反复发）
 * 参数：无
 * 返回：无
 * 副作用：不阻塞；通过 os_taskq_post 投递 **MSG_SEQUENCER_ONE_WIRE_SEND_INFO**
 *         消息（由 msg_task 调 motor_send_data() 真正发波形，因为发送要阻塞，
 *         不能在本线程做）；运行在 motor_task 线程。
 * @note 原始注释说"速度只与 sensitivity 有关、与 period 无关"，
 *       现在的实现是"只切两个极端档"：最快 MOTOR_PERIOD_FASTEST(8)、
 *       最慢 MOTOR_PERIOD_SLOWEST(35)，motor_state.sensitivity 目前
 *       没有参与这里的计算（保留给以后做"按音量分档调速"用）。 */
void motor_music_rulation_mode_handle(void)
{
    /* 有声音：取走并清掉触发标志（不清会被连续多个周期重复当成新触发） */
    if (sound_triggered_by_motor_get()) {
        sound_triggered_by_motor_clear();

        if (motor_music_is_slowest) {
            // 当前是最慢速度，收到声控信号后加速
            /* 只有"当前处于最慢"时才需要发一帧加速，已经在快档就不重复发——
               否则每一拍声音都会触发一次 60ms 的阻塞发送，电机线程会被打爆。 */
            motor_music_is_slowest = 0;
            motor_package_data(MOTOR_MODE_FORWARD, MOTOR_PERIOD_FASTEST);
            os_taskq_post("msg_task", 1, MSG_SEQUENCER_ONE_WIRE_SEND_INFO);
        }

        // 有声控信号，重置超时时间
        /* 注意这里在 if 外面：即使已经在快档、没发数据，也要把计时清零，
           否则声音一直持续但计时到点会把速度降下来，律动就断了。 */
        motor_music_timeout_cnt = 0;
    }

    /* 还没到 2s：继续计时并返回。计数值封顶在 MOTOR_MUSIC_TIMEOUT_CNT，
       所以"超时"是一个稳定状态，不会每轮都重新判断一次而抖动。 */
    if (motor_music_timeout_cnt < MOTOR_MUSIC_TIMEOUT_CNT) {
        motor_music_timeout_cnt++;
        return;
    }

    // 超时，把电机速度设置为最慢（只发送一次）
    /* motor_music_is_slowest 作为"是否已降速"的状态位，
       保证降速帧只发一次（重复发没有意义，还会一直占用 msg_task）。 */
    if (motor_music_is_slowest == 0) {
        motor_package_data(MOTOR_MODE_FORWARD, MOTOR_PERIOD_SLOWEST);
        os_taskq_post("msg_task", 1, MSG_SEQUENCER_ONE_WIRE_SEND_INFO);
        motor_music_is_slowest = 1;
    }
}

/* 电机模式处理函数表，下标为电机模式 */
/* 用"表驱动"代替 switch，好处是加新模式只要加一行、且越界判断只需一处
   （见 motor_mode_tick 里的 ARRAY_SIZE 检查）。 */
typedef void (*motor_mode_handler_t)(void);

/* 空处理函数：停止/正转/反转这三种"静态"模式没有周期性动作，
   它们的状态在切模式/组包时就已经发下去了，每 10ms 不需要再做任何事。 */
static void motor_mode_none(void)
{
}

/* 下标就是 motor_mode_t：0 停止、1 正转、2 反转、3 正反转、5 音乐律动。
   注意下标 4 是空的（NULL），因为枚举里 4 没有定义模式名——
   所以 motor_mode_tick() 里必须判 handler 非空才能调用。 */
static const motor_mode_handler_t motor_mode_handler[] = {
    [MOTOR_MODE_STOP] = motor_mode_none,
    [MOTOR_MODE_FORWARD] = motor_mode_none,
    [MOTOR_MODE_REVERSE] = motor_mode_none,
    [MOTOR_MODE_FORWARD_REVERSE] = motor_forward_reverse_mode_handle,
    [MOTOR_MODE_MUSIC_RULATION] = motor_music_rulation_mode_handle,
};

/**
 * @brief 电机模式状态机，10ms 调用一次
 */
/* 功能：电机侧的总入口——检测模式切换、统一复位各状态机，再分发到对应处理函数
 * 参数：无
 * 返回：无
 * 副作用：可能**阻塞**（下游处理函数里会调 motor_send_data()）；
 *         可能**投递消息**（音乐律动模式投递 MSG_SEQUENCER_ONE_WIRE_SEND_INFO）；
 *         运行在 motor_task 线程，必须严格 10ms 调一次
 *         （所有按"次数"折算的超时都依赖这个周期）。
 * 说明：last_mode 初值给 0xFF 是故意的——保证第一次调用时一定满足
 *       "模式变了"，从而做一次完整复位，避免开机时沿用未初始化的计数器。 */
void motor_mode_tick(void)
{
    static u8 last_mode = 0xFF;
    motor_mode_handler_t handler;

    if (last_mode != motor_state.mode) {
        // 模式切换：复位各状态机的计数器
        /* 统一的复位点：不管从哪个模式切到哪个模式，所有状态变量都清一遍。
           这样各处理函数内部就不用再关心"我是不是刚被切进来"。 */
        last_mode = motor_state.mode;
        motor_fr_state = MOTOR_FR_STATE_BEGIN;
        motor_fr_time_cnt = 0;
        motor_music_timeout_cnt = 0;
        motor_music_is_slowest = 0;
    }

    /* 越界保护：app 下发异常模式值时不要读表外的函数指针（会跑飞） */
    if (motor_state.mode >= ARRAY_SIZE(motor_mode_handler)) {
        return;
    }
    handler = motor_mode_handler[motor_state.mode];
    /* 双保险：表里 4 号槽位是 NULL（枚举未定义），必须判空再调 */
    if (handler) {
        handler();
    }
}

/**
 * @brief 按当前状态启动电机（上电、开灯时调用）
 */
/* 功能：按"关机前记录的模式"重新启动电机，用于上电恢复和开灯恢复
 * 参数：无
 * 返回：无
 * 副作用：不阻塞（只组包 + 投递消息）；**会投递消息**
 *         MSG_SEQUENCER_ONE_WIRE_SEND_INFO，由 msg_task 执行 motor_send_data()；
 *         调用上下文：led_strip_sys.c 的开灯/上电流程（非中断上下文）。
 * 说明：这里用的是 motor_state.last_mode 而不是 motor_state.mode，
 *       因为 last_mode 专门记录"关机前的模式"（且约定不存 STOP），
 *       这样开机就能回到用户上次看到的转动效果，而不是停在停止状态。 */
void motor_start(void)
{
    /* 电机总开关关着就什么都不做（关电机时不应该再发转动指令） */
    if (motor_state.on_off != DEVICE_ON) {
        return;
    }

    motor_state.mode = motor_state.last_mode;
    motor_package_data(motor_state.mode, motor_state.period);
    os_taskq_post("msg_task", 1, MSG_SEQUENCER_ONE_WIRE_SEND_INFO);
}

/**
 * @brief 电机状态恢复默认值
 */
/* 功能：把 motor_state 整体恢复成出厂默认值
 * 参数：无
 * 返回：无
 * 副作用：不阻塞、不投递消息、不发波形；只改内存，存盘由上层负责
 *         （一般在读 flash 失败/存储格式变化时调用，之后会触发一次默认存盘）；
 *         调用上下文：初始化阶段（user_main 里 read_flash_device_status_init）。
 * 说明：先 memset 清零再逐项赋值，保证以后给结构体加了新字段也会是 0，
 *       不会残留栈上的随机值（该结构体会整块写进 flash）。 */
void motor_state_set_default(void)
{
    memset(&motor_state, 0, sizeof(motor_state));
    motor_state.on_off = DEVICE_ON;
    /* 默认模式给"正转"，而不是"停止"：用户开灯就希望看到电机转起来 */
    motor_state.mode = MOTOR_MODE_FORWARD;
    motor_state.last_mode = MOTOR_MODE_FORWARD;
    /* speed_index = 0 对应 motor_period[0] = 8，也就是最快的档位 */
    motor_state.speed_index = 0;
    motor_state.period = motor_period[motor_state.speed_index];
    /* 声控灵敏度默认 85：比中间值稍灵敏一点，
       这样普通音乐/说话就能带动电机，又不至于环境噪声一直触发 */
    motor_state.sensitivity = 85;
}