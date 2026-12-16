/*
 * Cloud_Broadcast_Screen - 下行消息处理
 *
 * 流程：MQTT 任务只把原始 JSON 丢给本模块；本模块任务里解析、上屏（标题 + 正文
 *       分页）、等级灯、可选播报、回执。解析和绘图都放在同一个任务里，避免跨任务
 *       操作 I2C 屏幕和在小栈上跑 cJSON。
 */

#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "liot_log.h"
#include "liot_os.h"
#include "liot_rtc.h"

#include "app_secrets.h"
#include "led.h"
#include "mq.h"
#include "msg.h"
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

extern void ui_draw_idle(void);

static liot_task_t s_task;
static char        s_imei[24];
static unsigned int s_seq;              /* 上行 seq，0..255 循环 */
static unsigned int s_count;            /* 已显示条数 */

static char s_ids[MSG_DEDUP_MAX][24];
static int  s_id_pos;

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

    snprintf(buf, sizeof(buf),
             "{\"imei\":\"%s\",\"ts\":%lld,\"type\":\"screen.ack\",\"seq\":%u,"
             "\"data\":{\"msgId\":\"%s\",\"status\":\"done\",\"shown\":true,"
             "\"spoken\":%s}}",
             s_imei, msg_now_ms(), s_seq++, msg_id, spoken ? "true" : "false");

    if (mq_publish_json(buf) == 0) {
        liot_trace("[M6] stage=ack queued msgId=%s spoken=%d\r\n", msg_id, spoken);
    } else {
        liot_trace("[M6] stage=ack failed\r\n");
    }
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

/* ------------------------------------------------------------------ */
/* 屏幕显示                                                            */
/* ------------------------------------------------------------------ */

static void msg_draw_page(const char *title, const char *content,
                          int level, int page, int pages)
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

    snprintf(line, sizeof(line), "L%d %d/%d", level, page + 1, pages);
    oled_text_center(52, line, 1);

    oled_flush();
}

static void msg_show(void)
{
    char msg_id[24];
    char title[96];
    char content[320];
    char speak[48];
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
        /* 只播标题，长文本交给 TTS 有风险，先保证稳定 */
        utf8_copy(speak, sizeof(speak), title, 12);
        liot_trace("[M6] stage=speak text=%s\r\n", speak);
        voice_speak(speak);
        spoken = 1;
    }

    for (page = 0; page < pages; page++) {
        liot_trace("[M6] stage=page %d\r\n", page + 1);
        msg_draw_page(title, content, level, page, pages);
        if (page + 1 < pages) {
            liot_rtos_task_sleep_ms(MSG_PAGE_MS);
        }
        if (s_raw_ready) {
            break;                      /* 有新消息插队，立刻接管 */
        }
    }

    liot_trace("[M6] stage=display done\r\n");
    ui_draw_idle();
    s_current_level = level;
    s_count++;
    msg_send_ack(msg_id, spoken);
}

/* ------------------------------------------------------------------ */
/* 下行解析（在消息任务里执行）                                        */
/* ------------------------------------------------------------------ */

static void msg_handle_json(const char *json)
{
    cJSON *root;
    cJSON *item;
    cJSON *data;
    const char *type;

    root = cJSON_Parse(json);
    if (root == NULL) {
        liot_trace("[M6] json parse failed\r\n");
        return;
    }

    item = cJSON_GetObjectItem(root, "type");
    type = cJSON_IsString(item) ? item->valuestring : "";

    item = cJSON_GetObjectItem(root, "ts");
    if (cJSON_IsNumber(item) && item->valuedouble > 1.0e12) {
        msg_sync_ts((long long)item->valuedouble);
    }

    if (strcmp(type, "sys.resp") == 0) {
        cJSON *code = cJSON_GetObjectItem(root, "code");
        cJSON *msg  = cJSON_GetObjectItem(root, "msg");

        liot_trace("[M6] sys.resp code=%d msg=%s\r\n",
                   cJSON_IsNumber(code) ? code->valueint : -1,
                   cJSON_IsString(msg) ? msg->valuestring : "");
        cJSON_Delete(root);
        return;
    }

    if (strcmp(type, "screen.msg") != 0) {
        liot_trace("[M6] ignore type=%s\r\n", type);
        cJSON_Delete(root);
        return;
    }

    data = cJSON_GetObjectItem(root, "data");
    if (!cJSON_IsObject(data)) {
        liot_trace("[M6] screen.msg without data\r\n");
        cJSON_Delete(root);
        return;
    }

    item = cJSON_GetObjectItem(data, "msgId");
    if (!cJSON_IsString(item) || item->valuestring[0] == '\0') {
        liot_trace("[M6] screen.msg without msgId\r\n");
        cJSON_Delete(root);
        return;
    }
    strncpy(s_msg_id, item->valuestring, sizeof(s_msg_id) - 1);
    s_msg_id[sizeof(s_msg_id) - 1] = '\0';

    if (msg_is_dup(s_msg_id)) {
        liot_trace("[M6] duplicate msgId=%s, ignored\r\n", s_msg_id);
        cJSON_Delete(root);
        return;
    }

    item = cJSON_GetObjectItem(data, "title");
    utf8_copy(s_title, sizeof(s_title), cJSON_IsString(item) ? item->valuestring : "", 40);

    item = cJSON_GetObjectItem(data, "content");
    utf8_copy(s_content, sizeof(s_content), cJSON_IsString(item) ? item->valuestring : "", 100);

    item = cJSON_GetObjectItem(data, "level");
    s_level = cJSON_IsNumber(item) ? item->valueint : 1;
    if (s_level < 1 || s_level > 3) {
        s_level = 1;
    }

    item = cJSON_GetObjectItem(data, "tts");
    s_tts = (cJSON_IsNumber(item) && item->valueint != 0) ? 1 : 0;

    cJSON_Delete(root);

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
    int  hb = 0;

    (void)argv;

    liot_trace("[M6] msg task running\r\n");

    while (1) {
        if (s_connect_event) {
            s_connect_event = 0;
            msg_send_reg();
        }

        if (!s_raw_ready) {
            liot_rtos_task_sleep_ms(200);
            if (++hb >= 5) {
                hb = 0;
                liot_trace("[M6] hb heap=%d\r\n", liot_xPortGetFreeHeapSize());
            }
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
