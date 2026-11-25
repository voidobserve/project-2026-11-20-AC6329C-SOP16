#ifndef __RF24G_KEY_HANDLER_H__
#define __RF24G_KEY_HANDLER_H__

#include "rf24g_key_driver.h"

#if (RF24GKEY_ENABLE)

// 给【指向遥控器按键事件处理函数的指针类型】起别名
typedef void (*rf24_key_handle_func_t)(void);

// 按键事件 -> 处理函数，由 rf24_key_handle() 查表调用
extern const rf24_key_handle_func_t
    rf24_28keys_handle_func_buff[RF24G_28_KEY_EVENT_MAX];

#endif // RF24GKEY_ENABLE

#endif // end of file
