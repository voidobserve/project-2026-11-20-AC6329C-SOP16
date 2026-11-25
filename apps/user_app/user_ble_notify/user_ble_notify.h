#ifndef __USER_BLE_NOTIFY_H__
#define __USER_BLE_NOTIFY_H__

#include "typedef.h"

/* ==========================================================================
 * BLE notify 发送队列（灯具 -> 中道 app 的状态上报 / 指令回包通道）
 *
 * 数据流：
 *   [任意线程]  user_ble_notify_obj.param_put(buff, len)   写入一帧
 *                     |
 *                     +--> os_sem_post() 唤醒发送线程
 *                                     |
 *   [usr_ble_task 线程]  user_ble_notify_obj.param_handle()
 *                     +--> 平时阻塞在信号量上，被唤醒后逐帧调用
 *                          ble_comm_att_send_data() 以 GATT notify 发出
 *
 * 关键约束（改动前务必先读一遍）：
 *   1. 队列不是链表，是"40 个固定槽位 + 头/尾索引"的环形数组，
 *      全静态分配，不使用任何动态内存，天然不会产生碎片；
 *   2. 入队和出队共用同一块静态缓冲，临界区用 local_irq_disable() 实现，
 *      所以入队是"关中断级别的短临界区"，不能在里面做耗时操作；
 *   3. notify 走 ATT_OP_AUTO_READ_CCC，协议栈会先检查对端是否使能了
 *      CCC 描述符，未使能时数据发不出去（由上层重试/丢弃策略兜底）；
 *   4. 单帧净荷上限 30 字节，超过该长度的一帧会被 param_put() 整体丢弃，
 *      所以上层必须自己把长数据拆成多帧再依次入队。
 * ========================================================================== */

// 发送缓冲区中，一条指令最大的长度：
// 30 字节即一帧 notify 的净荷上限，超过这个长度 param_put() 会直接丢帧；
// 实际能发出去的长度还取决于连接协商后的 ATT MTU（默认 MTU 23 时净荷只有
// 20 字节），因此上层构造指令时要按最小 MTU 留好余量，或提前拆帧。
#define USER_BLE_NOTIFY_SEND_BUFF_MAX_LEN 30
// 发送缓冲区中，最大的指令数量：
// 连接后要一次上报 4 颗灯（每颗 4 帧）+ 设备信息/流星灯/电机等，约 28 帧，
// 这里留一些余量，避免上报过程中被新指令挤掉
// 取 40 是有意的：40 个槽位 + "先自增再用索引"的写法刚好能把 0 号槽位也用上
// （第 40 次入队写入的就是 0 号槽位），不会出现"少一个可用槽位"的浪费。
#define USER_BLE_NOTIFY_SEND_BUFF_MAX_NUM 40

typedef struct
{
    // 发送缓冲区
    // 二维数组即 40 个槽位，每个槽位最多放 30 字节的一帧净荷；
    // send_buff_len[] 记录对应槽位里"实际有效"的字节数（不一定写满 30）
    u8 send_buff[USER_BLE_NOTIFY_SEND_BUFF_MAX_NUM]
                [USER_BLE_NOTIFY_SEND_BUFF_MAX_LEN];
    // 每个槽位的实际数据长度（0 ~ 30 字节）
    u16 send_buff_len[USER_BLE_NOTIFY_SEND_BUFF_MAX_NUM];
    // 写索引：下一次入队要写入的槽位（先自增再写，见 .c 里的说明）
    u8 send_buff_head;
    // 读索引：指向"最近一次已发出的槽位"，下一次发送取 tail + 1
    u8 send_buff_tail;
    // 当前队列里积压的帧数，0 表示空，最大 40；
    // head/tail 单独看无法区分"空"和"满"，所以额外用该计数来判断
    u8 send_buff_num;

    // 存放指令（可以在任意线程调用）
    // 指向 ble_notify_param_put()：只入队，不阻塞、不等待发送完成
    void (*param_put)(u8 *buff, u16 len);
    // 指令处理函数：没有数据时阻塞等待
    // 指向 ble_notify_param_handle()：由 usr_ble_task 线程独占调用，
    // 内部是死循环 + 信号量阻塞，不会返回
    void (*param_handle)(void);
} user_ble_notify_t;

/* 全局唯一的队列对象，volatile 是因为它会被中断/多个线程同时访问 */
extern volatile user_ble_notify_t user_ble_notify_obj;

/* 初始化（创建信号量），必须在 param_put 之前调用 */
// 功能：创建初值为 0 的发送信号量，把队列置为空
// 参数：无
// 返回：无
// 副作用：不阻塞、不投递消息；必须在 user_main() 里、创建线程和
//         user_ble_notify_obj.param_put() 之前调用一次（只在初始化阶段调用）
void user_ble_notify_init(void);

#endif
