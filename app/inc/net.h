/*
 * Cloud_Broadcast_Screen - 4G 联网（注网 + 数据拨号）
 */

#ifndef __NET_H__
#define __NET_H__

/* 启动联网任务，立即返回 0 */
int net_init(void);

/* 是否已拿到 IP */
int net_is_ready(void);

/* 当前状态：init / reg:码 / call:码 / ok 等，用于周期日志 */
const char *net_status_str(void);

/* 拿到的 IPv4 地址字符串，未联网时为空串 */
const char *net_ip_str(void);

#endif /* __NET_H__ */
