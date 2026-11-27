#include "user_ble_notify.h"
#include "typedef.h"
#include "btstack_typedef.h"
#include "ble_multi_profile.h"
#include "att.h"
#include "system/includes.h"
#include "cpu.h"

/* ==========================================================================
 * 文件功能：BLE notify 发送队列的"生产者 / 消费者"实现
 *
 * 生产侧（任意线程）：
 *     user_ble_notify_obj.param_put(buff, len)
 *         -> 关中断，把一帧拷进环形队列的槽位，放锁，post 信号量
 *         -> 只做内存拷贝，不等待协议栈，调用者不会被阻塞
 *
 * 消费侧（只允许 usr_ble_task 一个线程）：
 *     user_ble_notify_obj.param_handle()
 *         -> os_sem_pend() 阻塞等信号量（没有数据时不占 CPU）
 *         -> 醒来后把队列排空：逐帧 ble_comm_att_check_send() 探测
 *            协议栈发送缓冲是否够用，够用才 ble_comm_att_send_data()
 *
 * 队列结构（40 帧 x 30 字节）：
 *     send_buff[40][30]      40 个固定槽位，每槽一帧净荷（全静态，无 malloc）
 *     send_buff_len[40]      每槽实际有效字节数
 *     send_buff_head         写索引，入队前先自增（到 40 回绕到 0）
 *     send_buff_tail         读索引，指向最近一次已发出的槽位
 *     send_buff_num          当前积压帧数，0 空 / 40 满
 *
 *   为什么用"先偏移索引、再存取数据"：这样 head 指向的永远是"最新写入"，
 *   tail 指向的永远是"最近发出"，读取端固定取 tail + 1 即为最旧一帧，
 *   天然满足 FIFO；而且 40 个槽位配 0 起始值刚好能把 0 号槽位也用上。
 *   注意：head == tail 并不只出现在空队列——例如从空队连续入队 40 帧后，
 *   两者都会回到 0。所以判断空/满只能看 num，不能看 head/tail。
 *
 * 丢帧策略（宁可丢帧也不让发送线程和内存卡死）：
 *   1. 入队时长度非法（空指针 / 0 字节 / 超过 30 字节）-> 直接丢弃该帧；
 *   2. 队满（num 已到 40）继续入队 -> 覆盖最旧的一帧，num 仍保持 40；
 *   3. 蓝牙未连接（app_hci_handle == 0）-> 一次性清空整个队列；
 *   4. 协议栈发送缓冲一直腾不出来（连续重试 50 次）-> 丢掉最旧的一帧，
 *      继续尝试后面的帧，避免一帧卡死整个队列。
 * ========================================================================== */

/* 有数据待发送时投递信号量，负责发送的线程平时阻塞在信号量上 */
/* 计数型信号量，初值 0。生产者每入队一帧就 post 一次，消费者被唤醒后
   一次性把队列排空；多余的 post 只会让消费者下一轮再检查一次（此时队列
   已空，会立刻重新阻塞），不会重复发送，也不会丢数据。 */
static OS_SEM ble_notify_sem;

/* 发送缓冲区会被多个线程写入，入队/出队要关中断保护 */
/* 这两层锁只是把 local_irq_disable()/enable() 包一层，便于阅读：
   - 临界区必须尽量短，里面不能调用任何可能阻塞的接口（如 os_time_dly、
     os_sem_pend、printf），否则会拉长中断关闭时间，影响 BLE 时序；
   - 关中断只能挡住线程切换和中断，挡不住 DMA，但本队列是纯内存操作，
     只有 memcpy 和索引自增，所以够用；
   - 调用约定：lock() 之后必须成对 unlock()，中间不要 return。 */
static void ble_notify_lock(void)
{
    local_irq_disable();
}

static void ble_notify_unlock(void)
{
    local_irq_enable();
}

static void ble_notify_param_put(u8 *buff, u16 len);
static void ble_notify_param_handle(void);

/* 全局队列对象：初始化时只赋索引为 0，并把两个函数指针挂上，
   上层统一通过 user_ble_notify_obj.param_put / param_handle 使用，
   以后换实现只需要改这里挂的函数，调用方不用动 */
volatile user_ble_notify_t user_ble_notify_obj = {
    .send_buff_head = 0,
    .send_buff_tail = 0,
    .send_buff_num = 0,
    .param_put = ble_notify_param_put,
    .param_handle = ble_notify_param_handle,
};

/**
 * @brief 初始化 notify 发送队列
 *
 * @note  只需调用一次，且必须在任何 param_put() / 创建 usr_ble_task 之前
 *        调用，否则生产者可能 post 一个还没创建的信号量。
 */
/* 功能：创建初值为 0 的发送信号量，让队列处于"空且无人等待"的初始状态
 * 参数：无
 * 返回：无
 * 副作用：不阻塞、不投递消息；在主线程 user_main() 的初始化阶段调用
 *         （调用后 usr_ble_task 线程才被创建，从而安全地阻塞在信号量上） */
void user_ble_notify_init(void)
{
    os_sem_create(&ble_notify_sem, 0);
}

/**
 * @brief 把一条指令放入发送缓冲区（可以在任意线程调用）
 */
/* 功能：把一帧数据拷进环形队列的"下一个"槽位，并唤醒发送线程
 * 参数：buff —— 待发送数据首地址，调用返回后即可复用/释放（内部已拷贝）
 *       len  —— 本帧有效字节数，必须 1 ~ USER_BLE_NOTIFY_SEND_BUFF_MAX_LEN
 * 返回：无（返回值被函数指针声明成 void，失败时静默丢帧）
 * 副作用：不阻塞、不等待发送完成，只做一次 memcpy + 一次 os_sem_post；
 *         内部有 local_irq_disable() 的短临界区；可在中断、蓝牙线程、
 *         消息线程中任意上下文调用。
 *         注意：本函数只保证"数据进了队列"，不保证对端真的收到，
 *         对端未使能 CCC 时数据会在协议栈里被丢弃。 */
static void ble_notify_param_put(u8 *buff, u16 len)
{
    /* 入参校验：任一条件不满足就直接丢帧。
       长度上限不是"建议值"而是硬限制，超长帧拷进去会踩到相邻槽位，
       所以这里必须挡住，上层长数据请自己拆成多帧再依次 put。 */
    if (!buff || len == 0 || len > USER_BLE_NOTIFY_SEND_BUFF_MAX_LEN) {
        return;
    }

    /* 下面要动 head / num / send_buff[]，多线程共享，关中断保护 */
    ble_notify_lock();

    // 如果缓冲区满，下面的操作会覆盖缓冲区中旧的数据
    // 先偏移索引，再存入数据
    /* 写索引先自增再使用：head 永远指向"最新写入的那个槽位"。
       到 40 回绕到 0。由于索引先加后存，第一次入队写的是 1 号槽位，
       第 40 次入队刚好写 0 号槽位，40 个槽位一个不浪费。 */
    user_ble_notify_obj.send_buff_head++;
    if (user_ble_notify_obj.send_buff_head >=
        USER_BLE_NOTIFY_SEND_BUFF_MAX_NUM) {
        user_ble_notify_obj.send_buff_head = 0;
    }

    /* 整帧拷贝：只拷 len 个字节，不拷贝 30 字节全宽，
       真实长度记在 send_buff_len[] 里，发送时按该长度发出。
       队满时这里覆盖的就是最旧的一帧（发送线程正等着读它），
       这是有意的丢帧策略：新数据比旧数据更有意义，且不会阻塞生产者。 */
    memcpy(user_ble_notify_obj.send_buff[user_ble_notify_obj.send_buff_head],
           buff, len);
    user_ble_notify_obj.send_buff_len[user_ble_notify_obj.send_buff_head] = len;

    /* 帧计数封顶在 40：队满后继续入队不再增加计数，
       因为覆盖写入并没有让队列里"可发的帧数"变多（永远是 40 满）。 */
    if (user_ble_notify_obj.send_buff_num < USER_BLE_NOTIFY_SEND_BUFF_MAX_NUM) {
        user_ble_notify_obj.send_buff_num++;
    }

    ble_notify_unlock();

    /* 放锁之后再 post：os_sem_post 可能引起线程调度，
       放在临界区内会延长关中断时间，属于必须避免的写法。
       每个生产者都 post，保证空闲的发送线程能立刻被唤醒并开始工作。 */
    os_sem_post(&ble_notify_sem);
}

/**
 * @brief 取出一条指令并通过 notify 发出
 *
 * @return 0 发送成功，其他 协议栈暂时发不出去
 */
/* 功能：把队列里最旧的一帧（tail + 1 号槽位）通过 GATT notify 发出去
 * 参数：无
 * 返回：0  —— 已交给协议栈（数据进了 notify 发送缓冲）
 *       非 0 —— 协议栈缓冲不够，本帧仍留在队列里，下次再试
 * 副作用：不阻塞、不投递消息；内部有短临界区；只允许 usr_ble_task 线程
 *         调用（依赖单消费者前提，多线程同时调会重复发送同一帧）。
 *         发送前会先探测协议栈剩余缓冲，避免 ble_comm_att_send_data()
 *         因缓冲不足被协议栈直接丢弃。 */
static int ble_notify_send_one(void)
{
    /* 手机 app 的 notify 句柄（对方连接时由协议栈记录的连接句柄），
       断开后会被清零，所以每次都要重新取，不能缓存 */
    extern hci_con_handle_t app_hci_handle;
    u8 tail;
    u16 len;

    // 先偏移索引，再取出数据
    /* 先算出"下一个要发的槽位"但不立即提交：tail 指向最近一次已发出的
       槽位，所以 tail + 1 才是最旧的一帧（FIFO）。
       这里先在局部变量里试算，只有真正发出去了才写回全局 tail，
       保证"发送失败时 tail 不动"，这一帧不会丢。 */
    tail = user_ble_notify_obj.send_buff_tail + 1;
    if (tail >= USER_BLE_NOTIFY_SEND_BUFF_MAX_NUM) {
        tail = 0;
    }
    len = user_ble_notify_obj.send_buff_len[tail];

    /* 协议栈的发送缓冲还没腾出来，等下一次再发 */
    /* ble_comm_att_check_send() 内部就是比较 notify 发送 cbuffer 的
       可用长度是否 >= len；不够就返回 false，此时绝不能调发送接口，
       否则协议栈会因为缓冲满而丢掉这一帧，帧就真丢了。 */
    if (!ble_comm_att_check_send(app_hci_handle, len)) {
        return -1;
    }

    /* 真正"提交"这一帧：推进 tail、减少积压帧数。
       必须在临界区里做，否则生产者入队时可能读到中间态。 */
    ble_notify_lock();
    user_ble_notify_obj.send_buff_tail = tail;
    user_ble_notify_obj.send_buff_num--;
    ble_notify_unlock();

    /* 真正发出去：handle 固定为 fff1 特征值，op 用 ATT_OP_AUTO_READ_CCC，
       即"协议栈自己检查对端 CCC 是否使能了 notify"，未使能时协议栈
       会丢弃并打印错误，本函数仍然返回 0（因为已经算"消费掉"了这一帧）。 */
    ble_comm_att_send_data(
        app_hci_handle, ATT_CHARACTERISTIC_fff1_01_VALUE_HANDLE,
        user_ble_notify_obj.send_buff[tail], len, ATT_OP_AUTO_READ_CCC);
    return 0;
}

/**
 * @brief 指令处理线程：没有数据时阻塞等待，有数据立即发送
 */
/* 功能：usr_ble_task 线程主体，取出队列帧并通过 notify 发出去
 * 参数：无
 * 返回：不返回（死循环）
 * 副作用：**会阻塞**（os_sem_pend 无数据时永久阻塞、发送失败时
 *         os_time_dly 让出 CPU）；会调用协议栈 notify 发送接口；
 *         运行在 usr_ble_task 线程上下文，不能在这里做耗时业务逻辑，
 *         也不要再反过来往队列里塞大量数据（会自我饿死）。
 */

/* 协议栈一直发不出去时，最多重试这么多次就丢掉一帧，避免死等 */
/* 每个失败回合末尾 os_time_dly(1) 让出 1 个系统节拍（约 10ms），
   50 次约 0.5s。也就是说：一帧最长等约 0.5s，之后被当作"过期数据"
   丢掉，换下一帧——防止某一帧把队头堵死导致后面所有帧都发不出去。 */
#define BLE_NOTIFY_RETRY_MAX 50

/* 功能：一次性清空整个队列（蓝牙未连接时使用）
 * 参数：无
 * 返回：无
 * 副作用：不阻塞、不投递消息；有短临界区；
 *         运行在 usr_ble_task 线程上下文。
 *         把 tail 拉到 head，等价于"所有未发的帧都当作已消费"，
 *         避免重连后把断开期间的陈旧状态又上报一遍。 */
static void ble_notify_drop_all(void)
{
    ble_notify_lock();
    user_ble_notify_obj.send_buff_num = 0;
    user_ble_notify_obj.send_buff_tail = user_ble_notify_obj.send_buff_head;
    ble_notify_unlock();
}

/* 丢掉最旧的一帧 */
/* 功能：丢弃队列里最旧的一帧（tail 前进一步，计数减一）
 * 参数：无
 * 返回：无
 * 副作用：不阻塞、不投递消息；有短临界区；
 *         运行在 usr_ble_task 线程上下文。
 *         用于"协议栈长期发不出去"的兜底：丢掉过期数据，
 *         让后面的帧有机会被发出去。 */
static void ble_notify_drop_one(void)
{
    u8 tail;

    ble_notify_lock();
    /* 空队列时什么都不做，否则 tail 会乱走、num 下溢成 255 */
    if (user_ble_notify_obj.send_buff_num > 0) {
        tail = user_ble_notify_obj.send_buff_tail + 1;
        if (tail >= USER_BLE_NOTIFY_SEND_BUFF_MAX_NUM) {
            tail = 0;
        }
        user_ble_notify_obj.send_buff_tail = tail;
        user_ble_notify_obj.send_buff_num--;
    }
    ble_notify_unlock();
}

/* 功能：发送线程主循环——阻塞等信号量，醒来后排空队列
 * 参数：无
 * 返回：不返回（while (1) 死循环）
 * 副作用：阻塞等待信号量；调用协议栈 notify；发送失败时 os_time_dly(1)
 *         主动让出 CPU；运行在 usr_ble_task 线程上下文。
 *         内部会把队列里的帧连续发完再回去阻塞，而不是一帧一 pend，
 *         这样一次唤醒就能把积压的 40 帧全部推出去。 */
static void ble_notify_param_handle(void)
{
    extern hci_con_handle_t app_hci_handle;
    /* 协议栈连续拒绝的次数。声明在循环外，跨"唤醒轮次"保留，
       所以即使中途又收到新帧，重试计数也不会被清零；
       只有真正发送成功（或丢帧）后才归零。 */
    u8 retry = 0;

    while (1) {
        /* 阻塞点：没有数据时永久睡眠（超时参数 0 表示一直等），
           生产者 os_sem_post() 后才会返回，期间不占 CPU。
           因为生产者"入队一帧 post 一次"，信号量可能累积多余计数，
           但下面的 while 会把队列排空，排空后重新 pend 会立刻返回一次
           再进入阻塞，逻辑上仍然正确。 */
        os_sem_pend(&ble_notify_sem, 0); // 没有数据，阻塞在这里

        /* 内层循环负责把当前积压的帧发完；
           每轮都重新读 send_buff_num，所以发送期间新入队的帧也会被带走。 */
        while (user_ble_notify_obj.send_buff_num > 0) {
            if (app_hci_handle == 0) {
                /* 没有连接，丢弃积压的数据 */
                /* 句柄为 0 表示 app 已断开：此时继续发只会让协议栈报错，
                   而且断开期间的状态已经过时，重连后会重新全量上报，
                   所以直接把整个队列清空最省事。 */
                ble_notify_drop_all();
                break;
            }

            if (ble_notify_send_one() != 0) {
                /* 协议栈缓冲满，让出 CPU 后再试 */
                /* 用 os_time_dly 而不是忙等：让 BLE 协议栈线程有机会跑，
                   把已入发送缓冲的 notify 真正空口发出去、腾出空间。
                   重试到上限就丢最旧的一帧（过期数据没意义），
                   让后面的帧继续走，避免整个队列被一帧堵死。 */
                if (++retry >= BLE_NOTIFY_RETRY_MAX) {
                    retry = 0;
                    ble_notify_drop_one(); // 长时间发不出去，丢掉最旧的一帧
                }
                os_time_dly(1);
            } else {
                /* 这一帧成功交给协议栈，连续成功则重试计数归零 */
                retry = 0;
            }
        }
    }
}
