/*
 * Cloud_Broadcast_Screen - 下行消息处理
 *
 * 流程：MQTT 任务只把原始 JSON 丢给本模块；本模块任务里解析、上屏（标题 + 正文
 *       分页）、等级灯、可选播报、回执。解析和绘图都放在同一个任务里，避免跨任务
 *       操作 I2C 屏幕和在小栈上跑 cJSON。
 */

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "liot_log.h"
#include "liot_nw.h"
#include "liot_os.h"
#include "liot_rtc.h"

#include "app_secrets.h"
#include "led.h"
#include "mq.h"
#include "msg.h"
#include "net.h"
#include "oled.h"
#include "voice.h"

#ifndef APP_VERSION
#define APP_VERSION "appV00"
#endif

#define APP_PROJ            10          /* 项目编号：智能信息发布终端 */
#define APP_FW_VER          APP_VERSION

#define MSG_STACK           12288
#define MSG_DEDUP_MAX       8
#define MSG_LINE_CHARS      7           /* 16x16 汉字，128px 宽一行放 7 个留点边距 */
#define MSG_LINES           2
#define MSG_PAGE_CHARS      (MSG_LINE_CHARS * MSG_LINES)
#define MSG_PAGE_MS         3000
#define MSG_RAW_MAX         420         /* 下行 JSON 原文缓冲 */
#define MSG_HB_MS           30000       /* 心跳间隔，协议要求 30 秒一帧 */

extern void ui_draw_idle(void);

static liot_task_t s_task;
static char        s_imei[24];
static unsigned int s_seq;              /* 上行 seq，0..255 循环 */
static unsigned int s_count;            /* 已显示条数 */

static char s_ids[MSG_DEDUP_MAX][24];
static int  s_id_pos;

/* 心跳：IMEI 末两位数字单独占 1 字节（协议 B.1 字节2/字节3） */
static unsigned char s_imei_d2;
static unsigned char s_imei_d3;
static unsigned char s_hb_seq;
static int             s_hb_started;
static unsigned long   s_hb_last;

static char s_last_id[24];              /* 最近一次真正显示的消息，用于重复回执判定 */
static int  s_last_tts;

static volatile int s_raw_ready;        /* 有新报文待解析 */
static volatile int s_connect_event;    /* 刚连上 broker，需要发 dev.reg */
static char s_raw[MSG_RAW_MAX];

static char s_msg_id[24];
static char s_title[96];
static char s_content[320];
static int  s_level;
static int  s_tts;
static int  s_current_level = 1;

/* 服务器时间基准：收到过带 ts 的下行报文后，用本地 tick 换算当前时间 */
static long long s_ts_offset;
static int       s_ts_valid;

/* ------------------------------------------------------------------ */
/* 时间                                                                */
/* ------------------------------------------------------------------ */

static long long msg_now_ms(void)
{
    long rtc_s;
    long long ms;

    if (s_ts_valid) {
        ms = (long long)liot_rtos_get_running_time() + s_ts_offset;
        return ms;
    }

    rtc_s = (long)liot_rtc_get_time_s();
    if (rtc_s > 1700000000L) {
        return (long long)rtc_s * 1000;
    }
    return 0;
}

static void msg_sync_ts(long long server_ms)
{
    s_ts_offset = server_ms - (long long)liot_rtos_get_running_time();
    s_ts_valid  = 1;
}

/* ------------------------------------------------------------------ */
/* UTF-8 小工具                                                        */
/* ------------------------------------------------------------------ */

static int utf8_char_len(unsigned char c)
{
    if (c < 0x80) {
        return 1;
    }
    if ((c >> 5) == 0x06) {
        return 2;
    }
    if ((c >> 4) == 0x0E) {
        return 3;
    }
    return 4;
}

static const char *utf8_skip(const char *s, int chars)
{
    while (chars > 0 && *s != '\0') {
        s += utf8_char_len((unsigned char)*s);
        chars--;
    }
    return s;
}

static int utf8_count(const char *s)
{
    int n = 0;

    while (*s != '\0') {
        s += utf8_char_len((unsigned char)*s);
        n++;
    }
    return n;
}

/* 拷贝最多 max_chars 个字符到 dst */
static void utf8_copy(char *dst, int dst_size, const char *src, int max_chars)
{
    int used = 0;

    while (max_chars > 0 && *src != '\0') {
        int cl = utf8_char_len((unsigned char)*src);

        if (used + cl >= dst_size) {
            break;
        }
        memcpy(dst + used, src, cl);
        used += cl;
        src += cl;
        max_chars--;
    }
    dst[used] = '\0';
}

/* ------------------------------------------------------------------ */
/* 上行                                                                */
/* ------------------------------------------------------------------ */

void msg_on_connected(void)
{
    s_connect_event = 1;
    liot_trace("[M6] connect event queued\r\n");
}

static void msg_send_reg(void)
{
    char buf[224];

    snprintf(buf, sizeof(buf),
             "{\"imei\":\"%s\",\"ts\":%lld,\"type\":\"dev.reg\",\"seq\":%u,"
             "\"data\":{\"stuNo\":\"%s\",\"proj\":%d,\"fwVer\":\"%s\"}}",
             s_imei, msg_now_ms(), s_seq++, MQ_STU_NO, APP_PROJ, APP_FW_VER);

    if (mq_publish_json(buf) == 0) {
        liot_trace("[M6] dev.reg queued: %s\r\n", buf);
    } else {
        liot_trace("[M6] dev.reg queue failed\r\n");
    }
}

static void msg_send_ack(const char *msg_id, int spoken)
{
    char buf[224];

    /* status 语义见协议表 2：done=已显示且播报完成，displayed=仅显示 */
    snprintf(buf, sizeof(buf),
             "{\"imei\":\"%s\",\"ts\":%lld,\"type\":\"screen.ack\",\"seq\":%u,"
             "\"data\":{\"msgId\":\"%s\",\"status\":\"%s\",\"shown\":true}}",
             s_imei, msg_now_ms(), s_seq++, msg_id, spoken ? "done" : "displayed");

    if (mq_publish_ack_json(buf) == 0) {
        liot_trace("[M6] ack queued: msgId=%s status=%s\r\n",
                   msg_id, spoken ? "done" : "displayed");
    } else {
        liot_trace("[M6] ack queue failed\r\n");
    }
}

/* ------------------------------------------------------------------ */
/* 心跳（协议 B.1，19 字节 0xAA 帧）                                   */
/* ------------------------------------------------------------------ */

static void msg_hb_send(void)
{
    uint8_t  f[19];
    unsigned char csq = 99;
    unsigned int  sec = (unsigned int)(liot_rtos_get_running_time() / 1000);
    unsigned int  total = mq_up_total();
    unsigned int  ok = mq_up_ok();
    int rssi = -113;                    /* 查不到信号时按最差值上报 */
    uint8_t x = 0;
    int i;

    if (liot_nw_get_csq(0, &csq) == LIOT_NW_SUCCESS && csq <= 31) {
        rssi = 2 * (int)csq - 113;      /* 协议：rssi_dBm = 2 * csq - 113 */
    }

    f[0]  = 0xAA;                       /* 帧头 */
    f[1]  = s_imei_d2;                  /* IMEI 倒数第 2 位数字 */
    f[2]  = s_imei_d3;                  /* IMEI 最后 1 位数字 */
    f[3]  = 0x01;                       /* 消息类型：dev.hb */
    f[4]  = s_hb_seq;                   /* 上报计数，从 0 递增 */
    f[5]  = 0x00;                       /* payload 长度 10，大端 */
    f[6]  = 0x0A;
    f[7]  = (uint8_t)rssi;              /* 1: RSSI，有符号补码 */
    f[8]  = (uint8_t)(sec >> 24);       /* 2~5: 运行时长（秒），大端 */
    f[9]  = (uint8_t)(sec >> 16);
    f[10] = (uint8_t)(sec >> 8);
    f[11] = (uint8_t)sec;
    f[12] = (uint8_t)(total >> 8);      /* 6~7: 累计上报次数 */
    f[13] = (uint8_t)total;
    f[14] = (uint8_t)(ok >> 8);         /* 8~9: 累计成功次数 */
    f[15] = (uint8_t)ok;
    f[16] = 0x00;                       /* 10: 预留 */

    for (i = 0; i < 17; i++) {
        x ^= f[i];
    }
    f[17] = x;                          /* XOR：字节1 至 字节(7+N) */
    f[18] = 0x0F;                       /* 帧尾 */

    if (mq_publish_bin(f, sizeof(f)) == 0) {
        liot_trace("[M6] hb #%d rssi=%d up=%u ok=%u sec=%u\r\n",
                   s_hb_seq, rssi, total, ok, sec);
        s_hb_seq++;
    }
}

void msg_hb_poll(void)
{
    unsigned long now = (unsigned long)liot_rtos_get_running_time();

    if (!mq_is_connected()) {
        s_hb_started = 0;               /* 断线后重连，第一帧立即补发 */
        return;
    }

    if (s_hb_started && (now - s_hb_last) < MSG_HB_MS) {
        return;
    }

    if (mq_tx_busy()) {
        return;                         /* 等 dev.reg/回执先发出去，下一拍再来 */
    }

    s_hb_started = 1;
    s_hb_last = now;
    msg_hb_send();
}

/* ------------------------------------------------------------------ */
/* 去重                                                                */
/* ------------------------------------------------------------------ */

static int msg_is_dup(const char *msg_id)
{
    int i;

    for (i = 0; i < MSG_DEDUP_MAX; i++) {
        if (s_ids[i][0] != '\0' && strcmp(s_ids[i], msg_id) == 0) {
            return 1;
        }
    }

    strncpy(s_ids[s_id_pos], msg_id, sizeof(s_ids[0]) - 1);
    s_ids[s_id_pos][sizeof(s_ids[0]) - 1] = '\0';
    s_id_pos = (s_id_pos + 1) % MSG_DEDUP_MAX;
    return 0;
}

/* 重复的消息是否就是最近显示过的那条（决定回执 status 用 done 还是 displayed） */
static int msg_last_was_spoken(const char *msg_id)
{
    return (s_last_id[0] != '\0' && strcmp(s_last_id, msg_id) == 0) ? s_last_tts : 0;
}

/* ------------------------------------------------------------------ */
/* 屏幕显示                                                            */
/* ------------------------------------------------------------------ */

/* 状态栏：时间 + 连接状态（播报时替换为 TTS）+ 页码 */
static void msg_draw_status(int page, int pages, int speaking)
{
    char line[24];
    char hm[8];
    long long ms = msg_now_ms();

    if (ms > 0) {
        long long sec = ms / 1000 + 8 * 3600;       /* 本地时间按东八区显示 */
        snprintf(hm, sizeof(hm), "%02d:%02d",
                 (int)((sec / 3600) % 24), (int)((sec / 60) % 60));
    } else {
        snprintf(hm, sizeof(hm), "--:--");
    }

    snprintf(line, sizeof(line), "%s %s %d/%d", hm,
             speaking ? "TTS" : (net_is_ready() ? "4G" : "--"),
             page + 1, pages);
    oled_text_center(55, line, 1);
}

static void msg_draw_page(const char *title, const char *content,
                          int level, int page, int pages, int speaking)
{
    char line[32];
    int i;

    oled_clear();

    oled_rect(0, 0, OLED_WIDTH - 1, 19);
    utf8_copy(line, sizeof(line), title, MSG_LINE_CHARS);
    oled_text_cn_center(2, line, 1);

    for (i = 0; i < MSG_LINES; i++) {
        const char *p = utf8_skip(content, page * MSG_PAGE_CHARS + i * MSG_LINE_CHARS);

        if (*p == '\0') {
            break;
        }
        utf8_copy(line, sizeof(line), p, MSG_LINE_CHARS);
        oled_text_cn(8, 22 + i * 16, line, 1);
    }

    (void)level;
    msg_draw_status(page, pages, speaking);

    oled_flush();
}

static void msg_show(void)
{
    char msg_id[24];
    char title[96];
    char content[320];
    char speak[176];
    int  level;
    int  tts;
    int  chars;
    int  pages;
    int  page;
    int  spoken = 0;

    /* 拍快照：显示过程中可能来新消息，不能读到半截数据 */
    memcpy(msg_id, s_msg_id, sizeof(msg_id));
    memcpy(title, s_title, sizeof(title));
    memcpy(content, s_content, sizeof(content));
    level = s_level;
    tts   = s_tts;

    chars = utf8_count(content);
    pages = (chars + MSG_PAGE_CHARS - 1) / MSG_PAGE_CHARS;
    if (pages < 1) {
        pages = 1;
    }

    liot_trace("[M6] stage=show begin msgId=%s level=%d tts=%d pages=%d\r\n",
               msg_id, level, tts, pages);

    led_set_level(level);

    if (tts) {
        char head[64];
        char part[64];

        /* 播报“标题 + 正文开头”，正文太长只念前 24 字，避免播报时光长时间占着通道 */
        utf8_copy(head, sizeof(head), title, 14);
        utf8_copy(part, sizeof(part), content, 24);
        snprintf(speak, sizeof(speak), "%s。%s", head, part);
        liot_trace("[M6] stage=speak text=%s\r\n", speak);
        voice_speak(speak);
        spoken = 1;
    }

    for (page = 0; page < pages; page++) {
        liot_trace("[M6] stage=page %d\r\n", page + 1);
        msg_draw_page(title, content, level, page, pages, tts && page == 0);
        /* 每页都停留，包括只有一页的短消息，否则一闪就回三栏界面了 */
        liot_rtos_task_sleep_ms(MSG_PAGE_MS);
        if (s_raw_ready) {
            break;                      /* 有新消息插队，立刻接管 */
        }
    }

    liot_trace("[M6] stage=display done\r\n");
    ui_draw_idle();
    s_current_level = level;
    s_count++;
    strncpy(s_last_id, msg_id, sizeof(s_last_id) - 1);
    s_last_id[sizeof(s_last_id) - 1] = '\0';
    s_last_tts = spoken;
    msg_send_ack(msg_id, spoken);
}

/* ------------------------------------------------------------------ */
/* 下行解析（在消息任务里执行）                                        */
/* ------------------------------------------------------------------ */

/* 轻量 JSON 取值：报文结构固定（信封 + data 一层），直接用字符串定位，
 * 比引入 cJSON 省下约 6KB Flash，这些空间留给中文字库。 */

static const char *json_value(const char *json, const char *key)
{
    char pat[24];
    const char *p;

    snprintf(pat, sizeof(pat), "\"%s\"", key);
    p = strstr(json, pat);
    if (p == NULL) {
        return NULL;
    }
    p += strlen(pat);
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p != ':') {
        return NULL;
    }
    p++;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    return p;
}

static int json_get_str(const char *json, const char *key, char *out, int out_size)
{
    const char *p = json_value(json, key);
    int n = 0;

    if (p == NULL || *p != '"') {
        return -1;
    }
    p++;
    while (*p != '\0' && *p != '"' && n < out_size - 1) {
        if (*p == '\\' && p[1] != '\0') {
            p++;
        }
        out[n++] = *p++;
    }
    out[n] = '\0';
    return 0;
}

static int json_get_int(const char *json, const char *key, int *out)
{
    const char *p = json_value(json, key);

    if (p == NULL) {
        return -1;
    }
    if (*p == '"') {
        p++;
    }
    *out = atoi(p);
    return 0;
}

static int json_get_ll(const char *json, const char *key, long long *out)
{
    const char *p = json_value(json, key);

    if (p == NULL) {
        return -1;
    }
    *out = strtoll(p, NULL, 10);
    return 0;
}

static void msg_handle_json(const char *json)
{
    char type[24] = {0};
    long long ts = 0;

    if (json_get_str(json, "type", type, sizeof(type)) != 0) {
        liot_trace("[M6] json without type\r\n");
        return;
    }

    if (json_get_ll(json, "ts", &ts) == 0 && ts > 1000000000000LL) {
        msg_sync_ts(ts);
    }

    if (strcmp(type, "sys.resp") == 0) {
        int code = -1;
        char msg[32] = {0};

        (void)json_get_int(json, "code", &code);
        (void)json_get_str(json, "msg", msg, sizeof(msg));
        liot_trace("[M6] sys.resp code=%d msg=%s\r\n", code, msg);
        if (code == 0) {
            mq_note_up_ok();            /* 心跳里的“成功次数” */
        }
        return;
    }

    if (strcmp(type, "screen.msg") != 0) {
        liot_trace("[M6] ignore type=%s\r\n", type);
        return;
    }

    if (json_get_str(json, "msgId", s_msg_id, sizeof(s_msg_id)) != 0 ||
        s_msg_id[0] == '\0') {
        liot_trace("[M6] screen.msg without msgId\r\n");
        return;
    }

    if (msg_is_dup(s_msg_id)) {
        /* 重复下发：不重复刷屏/播报，但仍回一次回执，让服务器停止重发 */
        liot_trace("[M6] duplicate msgId=%s, ack only\r\n", s_msg_id);
        msg_send_ack(s_msg_id, msg_last_was_spoken(s_msg_id));
        return;
    }

    if (json_get_str(json, "title", s_title, sizeof(s_title)) != 0) {
        s_title[0] = '\0';
    }
    if (json_get_str(json, "content", s_content, sizeof(s_content)) != 0) {
        s_content[0] = '\0';
    }

    s_level = 1;
    (void)json_get_int(json, "level", &s_level);
    if (s_level < 1 || s_level > 3) {
        s_level = 1;
    }

    {
        int tts = 0;

        (void)json_get_int(json, "tts", &tts);
        s_tts = (tts != 0) ? 1 : 0;
    }

    liot_trace("[M6] stage=parse ok msgId=%s level=%d tts=%d title=%s\r\n",
               s_msg_id, s_level, s_tts, s_title);

    msg_show();
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                            */
/* ------------------------------------------------------------------ */

void msg_on_down(const char *json)
{
    int len;

    if (json == NULL) {
        return;
    }

    len = (int)strlen(json);
    if (len >= MSG_RAW_MAX) {
        liot_trace("[M6] down json too long %d\r\n", len);
        return;
    }

    memcpy(s_raw, json, len + 1);
    s_raw_ready = 1;
}

static void msg_task(void *argv)
{
    char local[MSG_RAW_MAX];

    (void)argv;

    while (1) {
        if (s_connect_event) {
            s_connect_event = 0;
            msg_send_reg();
        }

        if (!s_raw_ready) {
            liot_rtos_task_sleep_ms(200);
            continue;
        }

        s_raw_ready = 0;
        memcpy(local, s_raw, sizeof(local));
        local[sizeof(local) - 1] = '\0';
        msg_handle_json(local);
    }
}

int msg_init(const char *imei)
{
    if (imei == NULL || imei[0] == '\0') {
        return -1;
    }

    strncpy(s_imei, imei, sizeof(s_imei) - 1);
    s_imei[sizeof(s_imei) - 1] = '\0';

    /* IMEI 最后两位数字，心跳帧字节2/字节3 要用 */
    {
        int n = (int)strlen(s_imei);

        if (n >= 2) {
            s_imei_d2 = (unsigned char)(s_imei[n - 2] - '0');
            s_imei_d3 = (unsigned char)(s_imei[n - 1] - '0');
        }
    }

    if (liot_rtos_task_create(&s_task, MSG_STACK, LIOT_APP_TASK_PRIORITY,
                              "msg_task", msg_task, NULL) != LIOT_OSI_SUCCESS) {
        return -1;
    }
    return 0;
}

unsigned int msg_count(void)
{
    return s_count;
}

int msg_level(void)
{
    return s_current_level;
}
