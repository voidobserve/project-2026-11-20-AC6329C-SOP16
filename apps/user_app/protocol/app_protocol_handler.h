#ifndef __APP_PROTOCOL_HANDLER_H__
#define __APP_PROTOCOL_HANDLER_H__

#include "cpu.h"

/****************************************************************** 指令处理 */
/*
    一条指令的处理函数：帧前缀、指令 ID、最小帧长、参数范围都由协议层
    （app_protocol.c）校验，校验通过后按 app_cmd_table[] 调用这里的函数。

    每个 app_cmd_*() 的功能、参数含义、副作用与调用线程见下面各自的注释块
    （实现在 app_protocol_handler.c）。

    约定：
      - 帧前缀 01 E9 00 占 frame[0..2]，指令 ID 占 frame[3..]；
        所以 2 字节 ID 的指令，第 1 个参数在 frame[5]；
        3 字节 ID 的指令（04 01 1E），第 1 个参数在 frame[6]。
      - 这些函数的参数原样来自 app_protocol_parse()：
          frame  指向带前缀的完整帧
          len    整帧长度
      - 返回类型统一为 void，没有成功/失败反馈；非法参数一律静默忽略
        （app 侧靠随后的状态上报同步真实值）。
      - 线程：全部在 msg_task（用户消息线程）里执行，
        因此可以直接读写 led_state / motor_state。
*/

/**
 * 功能：选择要控制的灯（01 02），后续不带灯号的指令都作用在这颗灯上
 * 参数：frame[5] = 灯索引（0 ~ 3，0xFF 表示全部灯），frame[6] = 总灯数
 * 返回：无
 * 副作用：只更新 led_state.active_light / light_num，不上报
 * 线程：msg_task
 */
void app_cmd_light_target(const u8 *frame, u16 len); // 01 02：选择要控制的灯
/**
 * 功能：app 请求同步全部状态（01 03），设备回一包完整上报
 * 参数：frame 无参数可用；len 仅用于接口统一
 * 返回：无
 * 副作用：连续入队约 28 帧上报（app_report_all），不改变任何灯效
 * 线程：msg_task
 */
void app_cmd_sync_all(const u8 *frame, u16 len);     // 01 03：与 app 同步全部状态
/**
 * 功能：总开关（01 01），同时联动上报流星灯与电机状态
 * 参数：frame[5]，0x01 = 开，其它值（app 下发 0x02）= 关
 * 返回：无
 * 副作用：切换总电源（关灯会停电机、输出全黑），并入队 4 帧上报
 * 线程：msg_task
 */
void app_cmd_switch(const u8 *frame, u16 len);       // 01 01：总开关

/**
 * 功能：设置自定义静态 RGB 颜色（04 01 1E）
 * 参数：frame[6..8] = R G B（W 固定按 0 处理）
 * 返回：无
 * 副作用：灯关时直接忽略；成功则改当前受控灯的颜色并入队上报
 * 线程：msg_task
 */
void app_cmd_static_rgb(const u8 *frame, u16 len); // 04 01：静态 RGB 颜色
/**
 * 功能：设置模式（04 02）
 * 参数：frame[5] = 模式号（0 ~ 6 静态色，0x07 ~ 0x20 动态，0xFE 自定义静态色）
 * 返回：无
 * 副作用：灯关时忽略；改当前受控灯的模式并上报实际生效的模式
 * 线程：msg_task
 */
void app_cmd_mode(const u8 *frame, u16 len);       // 04 02：模式
/**
 * 功能：设置亮度（04 03）
 * 参数：frame[5] = 亮度 0 ~ 100（下游再夹一次）
 * 返回：无
 * 副作用：灯关时忽略；改当前受控灯亮度并上报
 * 线程：msg_task
 */
void app_cmd_brightness(const u8 *frame, u16 len); // 04 03：亮度
/**
 * 功能：设置速度（04 04）
 * 参数：frame[5] = 速度 0 ~ 100（100 最快）
 * 返回：无
 * 副作用：灯关时忽略；改当前受控灯速度并上报
 * 线程：msg_task
 */
void app_cmd_speed(const u8 *frame, u16 len);      // 04 04：速度
/**
 * 功能：设置白光亮度（04 06）
 * 参数：frame[5] = 百分比 0 ~ 100（换算成 W 通道值）
 * 返回：无
 * 副作用：灯关时忽略；把该灯切到自定义静态色（只有 W 通道）并上报颜色
 * 线程：msg_task
 */
void app_cmd_white(const u8 *frame, u16 len);      // 04 06：白光

/**
 * 功能：手机麦克风律动颜色（06 04）
 * 参数：frame[5..7] = R G B
 * 返回：无
 * 副作用：灯关、或当前麦克风类型不是手机麦时忽略；不改状态以外的东西，不上报
 * 线程：msg_task
 */
void app_cmd_phone_mic_color(const u8 *frame, u16 len); // 06 04：手机麦律动颜色
/**
 * 功能：声控模式（06 06），并隐含切换为外麦
 * 参数：frame[5] = 模式 0 ~ 3
 * 返回：无
 * 副作用：灯关时忽略；会把 mic_type 置为外麦，改模式后上报
 * 线程：msg_task
 */
void app_cmd_music_mode(const u8 *frame, u16 len);      // 06 06：声控模式
/**
 * 功能：麦克风类型（06 07）
 * 参数：frame[5] = 0 手机麦 / 1 外麦（其它值按手机麦处理）
 * 返回：无
 * 副作用：灯关时忽略；切换麦克风类型并上报
 * 线程：msg_task
 */
void app_cmd_mic_type(const u8 *frame, u16 len);        // 06 07：麦克风类型

/**
 * 功能：流星灯模式（2F 00）
 * 参数：frame[5] = 模式 1 ~ 16（越界由下游忽略）
 * 返回：无
 * 副作用：流星灯未开启时忽略；否则改模式并上报
 * 线程：msg_task
 */
void app_cmd_meteor_mode(const u8 *frame, u16 len);   // 2F 00：流星灯模式
/**
 * 功能：流星灯速度（2F 01）
 * 参数：frame[5] = 速度 0 ~ 100
 * 返回：无
 * 副作用：灯灭时只记参数不重配动画；改速度后上报
 * 线程：msg_task
 */
void app_cmd_meteor_speed(const u8 *frame, u16 len);  // 2F 01：流星灯速度
/**
 * 功能：流星灯开关（2F 02）
 * 参数：frame[5] = 0x01 开 / 0x02 关（其它值按关处理）
 * 返回：无
 * 副作用：开关流星灯并上报（不受总开关判断）
 * 线程：msg_task
 */
void app_cmd_meteor_switch(const u8 *frame, u16 len); // 2F 02：流星灯开关
/**
 * 功能：流星灯播放周期（2F 03）
 * 参数：frame[5] = 周期秒数 2 ~ 20（越界由下游忽略）
 * 返回：无
 * 副作用：改周期后上报（上报的是实际生效值）
 * 线程：msg_task
 */
void app_cmd_meteor_period(const u8 *frame, u16 len); // 2F 03：流星灯周期

/**
 * 功能：声控灵敏度（2F 05）
 * 参数：frame[5] = 0 ~ 100（下游同时写给音乐/流星灯/电机）
 * 返回：无
 * 副作用：改灵敏度并上报
 * 线程：msg_task
 */
void app_cmd_sensitivity(const u8 *frame, u16 len); // 2F 05：声控灵敏度
/**
 * 功能：电机模式（2F 06），停止模式下重复下发表示恢复上次模式
 * 参数：frame[5] = MOTOR_MODE_*（0 停止 / 1 正转 / 2 反转 / 3 正反转 / 5 声控）
 * 返回：无
 * 副作用：改 motor_state，打包一帧电机数据并投递单线发送消息，上报电机模式
 * 线程：msg_task
 */
void app_cmd_motor_mode(const u8 *frame, u16 len);  // 2F 06：电机模式
/**
 * 功能：电机转速（2F 07）
 * 参数：frame[5] = 转速值，必须命中 motor_period[]（8/13/18/21/26/35），否则用索引 0
 * 返回：无
 * 副作用：改 motor_state.period；灯开时打包电机数据并投递单线发送，最后上报转速
 * 线程：msg_task
 */
void app_cmd_motor_speed(const u8 *frame, u16 len); // 2F 07：电机转速

#endif
