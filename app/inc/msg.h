/*
 * Cloud_Broadcast_Screen - 下行消息处理
 *
 * 负责：dev.reg 注册、screen.msg 解析、上屏分页、等级灯、TTS 播报、
 * screen.ack 回执、msgId 去重。
 */

#ifndef __MSG_H__
#define __MSG_H__

/* 启动消息处理任务，imei 用于上报（立即返回 0） */
int msg_init(const char *imei);

/* MQTT 连接建立并订阅成功后调用，用来上报 dev.reg */
void msg_on_connected(void);

/* MQTT 收到下行 JSON 时调用 */
void msg_on_down(const char *json);

/* 已处理的屏幕消息条数，用于周期日志 */
unsigned int msg_count(void);

/* 最近一条消息的等级（1~3），供三栏界面显示 */
int msg_level(void);

/* 心跳轮询：主循环每 5 秒调一次，内部按 30 秒节拍发 0xAA 帧 */
void msg_hb_poll(void);

#endif /* __MSG_H__ */
