#include "user_ble_notify.h"
#include "typedef.h"
#include "btstack_typedef.h"
#include "ble_multi_profile.h"
#include "att.h"
#include "system/includes.h"
#include "cpu.h"

/* 有数据待发送时投递信号量，负责发送的线程平时阻塞在信号量上 */
static OS_SEM ble_notify_sem;

/* 发送缓冲区会被多个线程写入，入队/出队要关中断保护 */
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

volatile user_ble_notify_t user_ble_notify_obj = {
    .send_buff_head = 0,
    .send_buff_tail = 0,
    .send_buff_num = 0,
    .param_put = ble_notify_param_put,
    .param_handle = ble_notify_param_handle,
};

void user_ble_notify_init(void)
{
    os_sem_create(&ble_notify_sem, 0);
}

/**
 * @brief 把一条指令放入发送缓冲区（可以在任意线程调用）
 */
static void ble_notify_param_put(u8 *buff, u16 len)
{
    if (!buff || len == 0 || len > USER_BLE_NOTIFY_SEND_BUFF_MAX_LEN) {
        return;
    }

    ble_notify_lock();

    // 如果缓冲区满，下面的操作会覆盖缓冲区中旧的数据
    // 先偏移索引，再存入数据
    user_ble_notify_obj.send_buff_head++;
    if (user_ble_notify_obj.send_buff_head >=
        USER_BLE_NOTIFY_SEND_BUFF_MAX_NUM) {
        user_ble_notify_obj.send_buff_head = 0;
    }

    memcpy(user_ble_notify_obj.send_buff[user_ble_notify_obj.send_buff_head],
           buff, len);
    user_ble_notify_obj.send_buff_len[user_ble_notify_obj.send_buff_head] = len;

    if (user_ble_notify_obj.send_buff_num < USER_BLE_NOTIFY_SEND_BUFF_MAX_NUM) {
        user_ble_notify_obj.send_buff_num++;
    }

    ble_notify_unlock();

    os_sem_post(&ble_notify_sem);
}

/**
 * @brief 取出一条指令并通过 notify 发出
 *
 * @return 0 发送成功，其他 协议栈暂时发不出去
 */
static int ble_notify_send_one(void)
{
    extern hci_con_handle_t ZD_HCI_handle;
    u8 tail;
    u16 len;

    // 先偏移索引，再取出数据
    tail = user_ble_notify_obj.send_buff_tail + 1;
    if (tail >= USER_BLE_NOTIFY_SEND_BUFF_MAX_NUM) {
        tail = 0;
    }
    len = user_ble_notify_obj.send_buff_len[tail];

    /* 协议栈的发送缓冲还没腾出来，等下一次再发 */
    if (!ble_comm_att_check_send(ZD_HCI_handle, len)) {
        return -1;
    }

    ble_notify_lock();
    user_ble_notify_obj.send_buff_tail = tail;
    user_ble_notify_obj.send_buff_num--;
    ble_notify_unlock();

    ble_comm_att_send_data(
        ZD_HCI_handle, ATT_CHARACTERISTIC_fff1_01_VALUE_HANDLE,
        user_ble_notify_obj.send_buff[tail], len, ATT_OP_AUTO_READ_CCC);
    return 0;
}

/**
 * @brief 指令处理线程：没有数据时阻塞等待，有数据立即发送
 */
/* 协议栈一直发不出去时，最多重试这么多次就丢掉一帧，避免死等 */
#define BLE_NOTIFY_RETRY_MAX 50

static void ble_notify_drop_all(void)
{
    ble_notify_lock();
    user_ble_notify_obj.send_buff_num = 0;
    user_ble_notify_obj.send_buff_tail = user_ble_notify_obj.send_buff_head;
    ble_notify_unlock();
}

/* 丢掉最旧的一帧 */
static void ble_notify_drop_one(void)
{
    u8 tail;

    ble_notify_lock();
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

static void ble_notify_param_handle(void)
{
    extern hci_con_handle_t ZD_HCI_handle;
    u8 retry = 0;

    while (1) {
        os_sem_pend(&ble_notify_sem, 0); // 没有数据，阻塞在这里

        while (user_ble_notify_obj.send_buff_num > 0) {
            if (ZD_HCI_handle == 0) {
                /* 没有连接，丢弃积压的数据 */
                ble_notify_drop_all();
                break;
            }

            if (ble_notify_send_one() != 0) {
                /* 协议栈缓冲满，让出 CPU 后再试 */
                if (++retry >= BLE_NOTIFY_RETRY_MAX) {
                    retry = 0;
                    ble_notify_drop_one(); // 长时间发不出去，丢掉最旧的一帧
                }
                os_time_dly(1);
            } else {
                retry = 0;
            }
        }
    }
}
