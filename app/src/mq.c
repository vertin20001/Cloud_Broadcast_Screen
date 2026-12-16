/*
 * Cloud_Broadcast_Screen - MQTT 3.1.1 客户端（自建 broker，明文 1883）
 *
 * SDK 自带的 liot_mqtt 库会连带链接 TLS，固件放不下（程序区只有 284KB），
 * 所以这里直接用 lwip socket 实现协议最小集：
 *   CONNECT / SUBSCRIBE / PUBLISH(QoS1) / PUBACK / PINGREQ
 *
 * 任务流程：等联网 -> TCP 建链 -> CONNECT 等 CONNACK -> 订阅 -> 收包保活循环。
 */

#include <stdio.h>
#include <string.h>

#include "liot_log.h"
#include "liot_os.h"
#include "liot_sockets.h"

#include "app_secrets.h"
#include "mq.h"
#include "msg.h"
#include "net.h"

#define MQ_TASK_STACK       10240
#define MQ_KEEPALIVE_S      30
#define MQ_RECV_TIMEOUT_MS  2000
#define MQ_RETRY_S          5

#define MQ_BUF_LEN          448
#define MQ_TX_MAX           256

static liot_task_t s_task;

static char s_up_topic[64];
static char s_down_topic[72];
static char s_screen_topic[72];
static char s_ack_topic[72];
static char s_upb_topic[72];

static volatile int          s_connected;
static volatile unsigned int s_rx_count;
static char                  s_last_msg[400];

/* 统计：累计上行条数与其中收到 sys.resp 的成功条数，心跳里上报给服务器对账 */
static unsigned int          s_up_total;
static unsigned int          s_up_ok;

/* 待发上行（单槽，新的覆盖旧的）。指定 topic，用于 dev.reg/JSON 上报与 screen.ack 分流 */
static char                  s_tx_msg[MQ_TX_MAX];
static char                  s_tx_topic[72];
static volatile int          s_tx_pending;
static volatile int          s_tx_len;
static volatile int          s_tx_is_bin;

static uint8_t s_buf[MQ_BUF_LEN];

/* ------------------------------------------------------------------ */
/* 小工具                                                              */
/* ------------------------------------------------------------------ */

static uint16_t mq_htons(uint16_t v)
{
    return (uint16_t)((v >> 8) | (v << 8));
}

static int mq_str_to_ip(const char *ip, uint32_t *out)
{
    unsigned int a, b, c, d;

    if (sscanf(ip, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) {
        return -1;
    }
    *out = ((uint32_t)a << 24) | ((uint32_t)b << 16) | ((uint32_t)c << 8) | (uint32_t)d;
    return 0;
}

static int tcp_recv_all(int fd, uint8_t *p, int n)
{
    int got = 0;

    while (got < n) {
        int r = lwip_recv(fd, p + got, n - got, 0);

        if (r > 0) {
            got += r;
        } else if (r == 0) {
            return -1;              /* 对端关闭 */
        } else {
            return -2;              /* 超时或错误 */
        }
    }
    return got;
}

static int tcp_send_all(int fd, const uint8_t *p, int n)
{
    int sent = 0;

    while (sent < n) {
        int r = lwip_send(fd, p + sent, n - sent, 0);

        if (r <= 0) {
            return -1;
        }
        sent += r;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 报文组装                                                            */
/* ------------------------------------------------------------------ */

static int mq_put_len(uint8_t *p, int len)
{
    int i = 0;

    do {
        uint8_t b = (uint8_t)(len % 128);

        len /= 128;
        if (len > 0) {
            b |= 0x80;
        }
        p[i++] = b;
    } while (len > 0 && i < 4);

    return i;
}

static int mq_put_str(uint8_t *p, const char *s)
{
    int n = (int)strlen(s);

    p[0] = (uint8_t)(n >> 8);
    p[1] = (uint8_t)(n & 0xFF);
    memcpy(p + 2, s, n);
    return n + 2;
}

/* 打开 TCP 连接并设置接收超时 */
static int tcp_open(void)
{
    struct sockaddr_in addr;
    struct timeval tv;
    uint32_t ip;
    int fd;
    int ret;

    if (mq_str_to_ip(MQ_BROKER_IP, &ip) != 0) {
        liot_trace("[M5] bad broker ip\r\n");
        return -1;
    }

    fd = lwip_socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        liot_trace("[M5] socket failed\r\n");
        return -1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_port        = mq_htons(MQ_BROKER_PORT);
    addr.sin_addr.s_addr = ((ip & 0xFF) << 24) | ((ip >> 8 & 0xFF) << 16) |
                           ((ip >> 16 & 0xFF) << 8) | ((ip >> 24) & 0xFF);

    ret = lwip_connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (ret != 0) {
        liot_trace("[M5] tcp connect failed\r\n");
        (void)lwip_close(fd);
        return -1;
    }

    tv.tv_sec  = MQ_RECV_TIMEOUT_MS / 1000;
    tv.tv_usec = (MQ_RECV_TIMEOUT_MS % 1000) * 1000;
    (void)lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    return fd;
}

/* CONNECT：明文、账号密码、clean session、60s 保活 */
static int mq_send_connect_and_wait(int fd)
{
    int pos = 0;
    int rl;
    int rl_len;
    uint8_t flags = 0;
    int n;

    /* 固定头：类型 + 预留的剩余长度字节（内容从下标 2 开始写） */
    s_buf[pos++] = 0x10;
    pos++;

    /* 可变头 */
    s_buf[pos++] = 0x00;
    s_buf[pos++] = 0x04;
    s_buf[pos++] = 'M';
    s_buf[pos++] = 'Q';
    s_buf[pos++] = 'T';
    s_buf[pos++] = 'T';
    s_buf[pos++] = 0x04;                    /* 3.1.1 */

    flags |= 0x02;                          /* clean session */
    flags |= 0x80 | 0x40;                   /* 带 user 和 pass */
    s_buf[pos++] = flags;
    s_buf[pos++] = 0x00;
    s_buf[pos++] = 0x3C;                    /* keepalive 60s */

    pos += mq_put_str(s_buf + pos, MQ_CLIENT_ID);
    pos += mq_put_str(s_buf + pos, MQ_USER);
    pos += mq_put_str(s_buf + pos, MQ_PASS);

    rl = pos - 2;
    rl_len = mq_put_len(s_buf + 1, rl);
    if (rl_len != 1) {
        memmove(s_buf + 1 + rl_len, s_buf + 2, rl);
        pos += (rl_len - 1);
    }

    if (tcp_send_all(fd, s_buf, pos) != 0) {
        liot_trace("[M5] send connect failed\r\n");
        return -1;
    }

    /* 等 CONNACK：2 字节固定头 + 2 字节 body */
    n = tcp_recv_all(fd, s_buf, 4);
    if (n != 4 || s_buf[0] != 0x20) {
        liot_trace("[M5] connack invalid, n=%d\r\n", n);
        return -1;
    }
    if (s_buf[3] != 0x00) {
        liot_trace("[M5] connack rejected, rc=%d\r\n", s_buf[3]);
        return -1;
    }

    return 0;
}

static int mq_send_subscribe(int fd, const char *topic, uint16_t pkt_id)
{
    int pos = 0;
    int rl;
    int rl_len;
    int n;
    uint8_t lenbuf[4];

    s_buf[pos++] = 0x82;                    /* SUBSCRIBE */
    pos++;                                  /* 预留长度字节（按 1 字节算） */

    s_buf[pos++] = (uint8_t)(pkt_id >> 8);
    s_buf[pos++] = (uint8_t)(pkt_id & 0xFF);
    pos += mq_put_str(s_buf + pos, topic);
    s_buf[pos++] = 0x01;                    /* QoS 1 */

    rl = pos - 2;
    rl_len = mq_put_len(lenbuf, rl);
    if (rl_len > 1) {
        memmove(s_buf + 1 + rl_len, s_buf + 2, rl);
        pos += (rl_len - 1);
    }
    memcpy(s_buf + 1, lenbuf, rl_len);

    if (tcp_send_all(fd, s_buf, pos) != 0) {
        liot_trace("[M5] send sub failed\r\n");
        return -1;
    }

    /* 等 SUBACK：固定头 2 字节 + body >= 3 */
    n = tcp_recv_all(fd, s_buf, 5);
    if (n != 5 || ((s_buf[0] >> 4) & 0x0F) != 9) {
        liot_trace("[M5] suback invalid, n=%d\r\n", n);
        return -1;
    }

    liot_trace("[M5] sub ok: %s (qos1)\r\n", topic);
    return 0;
}

static int mq_send_publish(int fd, const char *topic, const char *payload, int n,
                           uint16_t pkt_id)
{
    int pos = 0;
    int rl;
    int rl_len;
    uint8_t lenbuf[4];

    s_buf[pos++] = 0x32;                    /* PUBLISH, QoS1 */
    pos++;                                  /* 预留长度，最多 2 字节，下面修正 */

    pos += mq_put_str(s_buf + pos, topic);
    s_buf[pos++] = (uint8_t)(pkt_id >> 8);
    s_buf[pos++] = (uint8_t)(pkt_id & 0xFF);
    memcpy(s_buf + pos, payload, n);
    pos += n;

    rl = pos - 2;
    rl_len = mq_put_len(lenbuf, rl);
    if (rl_len > 1) {
        /* 长度字段占 2 字节，先把内容整体右移，再写长度，否则会覆盖正文首字节 */
        memmove(s_buf + 1 + rl_len, s_buf + 2, rl);
        pos += (rl_len - 1);
    }
    memcpy(s_buf + 1, lenbuf, rl_len);

    return tcp_send_all(fd, s_buf, pos);
}

/* 处理一条下行报文，返回 0 表示继续用这条连接 */
static int mq_handle_packet(int fd, uint8_t *p, int len)
{
    int type = (p[0] >> 4) & 0x0F;
    int flags = p[0] & 0x0F;
    int off = 1;
    int qos;
    int tlen;
    int payload_len;

    /* 跳过 remaining length */
    while (off < len && (p[off] & 0x80) != 0) {
        off++;
    }
    off++;

    if (type != 3) {
        return 0;                           /* PUBACK/SUBACK/PINGRESP 等忽略 */
    }

    qos = (flags >> 1) & 0x03;
    tlen = (p[off] << 8) | p[off + 1];
    off += 2 + tlen;

    if (qos > 0) {
        uint16_t pkt_id = (uint16_t)((p[off] << 8) | p[off + 1]);
        uint8_t ack[4] = { 0x40, 0x02, 0, 0 };

        ack[2] = (uint8_t)(pkt_id >> 8);
        ack[3] = (uint8_t)(pkt_id & 0xFF);
        (void)tcp_send_all(fd, ack, 4);
        off += 2;
    }

    payload_len = len - off;
    if (payload_len < 0) {
        return 0;
    }
    if (payload_len > (int)sizeof(s_last_msg) - 1) {
        payload_len = (int)sizeof(s_last_msg) - 1;
    }
    memcpy(s_last_msg, p + off, payload_len);
    s_last_msg[payload_len] = '\0';

    s_rx_count++;
    liot_trace("[M5] down %s len=%d body=%s\r\n", s_down_topic, payload_len, s_last_msg);

    /* 交给消息模块：解析 screen.msg / sys.resp，触发上屏与回执 */
    msg_on_down(s_last_msg);
    return 0;
}

/* 收包 + 保活循环 */
static void mq_rx_loop(int fd)
{
    int last_ping = (int)liot_rtos_get_running_time();
    uint16_t pkt_id = 100;

    while (1) {
        int r;
        int off;
        int rem = 0;
        int mult = 1;
        int total;
        uint8_t hdr;

        if (!net_is_ready()) {
            liot_trace("[M5] net lost, drop mqtt\r\n");
            return;
        }

        /* 固定头 1 字节 */
        r = tcp_recv_all(fd, &hdr, 1);
        if (r == -1) {
            liot_trace("[M5] peer closed\r\n");
            return;
        }
        if (r < 0) {
            goto maybe_ping;
        }

        /* remaining length */
        off = 1;
        do {
            if (off >= (int)sizeof(s_buf)) {
                return;
            }
            r = tcp_recv_all(fd, s_buf + off, 1);
            if (r < 0) {
                goto maybe_ping;
            }
            rem += (s_buf[off] & 0x7F) * mult;
            mult *= 128;
            off++;
        } while ((s_buf[off - 1] & 0x80) != 0);

        total = off + rem;
        if (total > (int)sizeof(s_buf)) {
            liot_trace("[M5] packet too big %d\r\n", total);
            return;
        }

        if (rem > 0 && tcp_recv_all(fd, s_buf + off, rem) < 0) {
            goto maybe_ping;
        }

        s_buf[0] = hdr;
        (void)mq_handle_packet(fd, s_buf, total);

maybe_ping:
        /* 有排队的上行就发出去（放在公共路径，收包超时也要能发） */
        if (s_tx_pending) {
            s_tx_pending = 0;
            if (mq_send_publish(fd, s_tx_topic, s_tx_msg, s_tx_len, pkt_id++) == 0) {
                s_up_total++;
                if (s_tx_is_bin) {
                    liot_trace("[M5] up %s len=%d\r\n", s_tx_topic, s_tx_len);
                } else {
                    liot_trace("[M5] up %s body=%s\r\n", s_tx_topic, s_tx_msg);
                }
            }
        }

        if ((int)liot_rtos_get_running_time() - last_ping >= MQ_KEEPALIVE_S * 1000) {
            uint8_t ping[2] = { 0xC0, 0x00 };

            if (tcp_send_all(fd, ping, 2) != 0) {
                liot_trace("[M5] ping failed\r\n");
                return;
            }
            last_ping = (int)liot_rtos_get_running_time();
        }
    }
}

static void mq_task(void *argv)
{
    uint16_t pkt_id = 1;

    (void)argv;

    while (1) {
        int fd;

        if (!net_is_ready()) {
            liot_rtos_task_sleep_s(3);
            continue;
        }

        fd = tcp_open();
        if (fd < 0) {
            liot_rtos_task_sleep_s(MQ_RETRY_S);
            continue;
        }

        if (mq_send_connect_and_wait(fd) != 0) {
            (void)lwip_close(fd);
            liot_rtos_task_sleep_s(MQ_RETRY_S);
            continue;
        }

        liot_trace("[M5] mqtt connected, clientId=%s\r\n", MQ_CLIENT_ID);

        if (mq_send_subscribe(fd, s_down_topic, pkt_id++) != 0 ||
            mq_send_subscribe(fd, s_screen_topic, pkt_id++) != 0) {
            (void)lwip_close(fd);
            liot_rtos_task_sleep_s(MQ_RETRY_S);
            continue;
        }

        s_connected = 1;

        /* 连上就上报 dev.reg，服务器才会认这台设备 */
        msg_on_connected();

        mq_rx_loop(fd);
        s_connected = 0;
        (void)lwip_close(fd);

        liot_trace("[M5] mqtt down, reconnect later\r\n");
        liot_rtos_task_sleep_s(3);
    }
}

int mq_init(const char *imei)
{
    if (imei == NULL || imei[0] == '\0') {
        return -1;
    }

    snprintf(s_up_topic, sizeof(s_up_topic), "device/%s/up", imei);
    snprintf(s_down_topic, sizeof(s_down_topic), "device/%s/down", imei);
    snprintf(s_screen_topic, sizeof(s_screen_topic), "screen/%s/msg", imei);
    snprintf(s_ack_topic, sizeof(s_ack_topic), "screen/%s/ack", imei);
    snprintf(s_upb_topic, sizeof(s_upb_topic), "device/%s/upb", imei);
    strncpy(s_tx_topic, s_up_topic, sizeof(s_tx_topic) - 1);

    if (liot_rtos_task_create(&s_task, MQ_TASK_STACK, LIOT_APP_TASK_PRIORITY,
                              "mq_task", mq_task, NULL) != LIOT_OSI_SUCCESS) {
        return -1;
    }
    return 0;
}

int mq_is_connected(void)
{
    return s_connected;
}

unsigned int mq_rx_count(void)
{
    return s_rx_count;
}

const char *mq_status_str(void)
{
    return s_connected ? "ok" : "no";
}

const char *mq_last_msg(void)
{
    return s_last_msg;
}

int mq_publish_json(const char *json)
{
    if (json == NULL) {
        return -1;
    }

    strncpy(s_tx_topic, s_up_topic, sizeof(s_tx_topic) - 1);
    s_tx_topic[sizeof(s_tx_topic) - 1] = '\0';
    strncpy(s_tx_msg, json, sizeof(s_tx_msg) - 1);
    s_tx_msg[sizeof(s_tx_msg) - 1] = '\0';
    s_tx_len = (int)strlen(s_tx_msg);
    s_tx_is_bin = 0;
    s_tx_pending = 1;
    return 0;
}

/* 回执走 screen/{imei}/ack，与普通上报区分 */
int mq_publish_ack_json(const char *json)
{
    if (json == NULL) {
        return -1;
    }

    strncpy(s_tx_topic, s_ack_topic, sizeof(s_tx_topic) - 1);
    s_tx_topic[sizeof(s_tx_topic) - 1] = '\0';
    strncpy(s_tx_msg, json, sizeof(s_tx_msg) - 1);
    s_tx_msg[sizeof(s_tx_msg) - 1] = '\0';
    s_tx_len = (int)strlen(s_tx_msg);
    s_tx_is_bin = 0;
    s_tx_pending = 1;
    return 0;
}

/* 二进制上行（协议 B.1 的 0xAA 帧）走 device/{imei}/upb */
int mq_publish_bin(const void *data, int len)
{
    if (data == NULL || len <= 0 || len > (int)sizeof(s_tx_msg)) {
        return -1;
    }

    strncpy(s_tx_topic, s_upb_topic, sizeof(s_tx_topic) - 1);
    s_tx_topic[sizeof(s_tx_topic) - 1] = '\0';
    memcpy(s_tx_msg, data, len);
    s_tx_len = len;
    s_tx_is_bin = 1;
    s_tx_pending = 1;
    return 0;
}

unsigned int mq_up_total(void)
{
    return s_up_total;
}

/* 发送槽里还有报文没发出去（避免心跳把 dev.reg / 回执顶掉） */
int mq_tx_busy(void)
{
    return s_tx_pending;
}

unsigned int mq_up_ok(void)
{
    return s_up_ok;
}

/* 收到 sys.resp code=0 时由消息模块调用 */
void mq_note_up_ok(void)
{
    s_up_ok++;
}
