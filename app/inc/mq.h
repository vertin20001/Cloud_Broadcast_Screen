/*
 * Cloud_Broadcast_Screen - MQTT 客户端（自建 broker，账号密码认证）
 *
 * 上行 device/{imei}/up（JSON）、device/{imei}/upb（二进制），
 * 下行 device/{imei}/down，统一 QoS 1。
 */

#ifndef __MQ_H__
#define __MQ_H__

/* 启动 MQTT 任务（等联网成功后自动连接），imei 来自 liot_dev_get_imei，立即返回 0 */
int mq_init(const char *imei);

/* 1 = 已连上 broker 且订阅成功 */
int mq_is_connected(void);

/* 收到过的下行消息条数 */
unsigned int mq_rx_count(void);

/* ok / wait / 错误描述，用于周期日志 */
const char *mq_status_str(void);

/* 最近一条下行消息正文（调试用） */
const char *mq_last_msg(void);

/* 向上行主题发一条 JSON（QoS 1），成功返回 0 */
int mq_publish_json(const char *json);

/* 向回执主题 screen/{imei}/ack 发一条 JSON，成功返回 0 */
int mq_publish_ack_json(const char *json);

#endif /* __MQ_H__ */
