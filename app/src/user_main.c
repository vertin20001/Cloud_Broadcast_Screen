/*
 * Cloud_Broadcast_Screen - 云播报屏
 *
 * 已完成：串口日志、OLED 三栏界面、三色灯等级、TTS 语音播报、4G 拨号联网、MQTT 接入。
 */

#include <stdio.h>
#include <string.h>

#include "liot_dev.h"
#include "liot_log.h"
#include "liot_os.h"

#include "led.h"
#include "mq.h"
#include "msg.h"
#include "net.h"
#include "oled.h"
#include "voice.h"

#ifndef APP_VERSION
#define APP_VERSION "appV01"
#endif

static char g_imei[24] = "unknown";

static void print_device_info(void)
{
    char model[32] = {0};
    char fw[64] = {0};

    if (liot_dev_get_imei(g_imei, sizeof(g_imei), 0) == LIOT_DEV_SUCCESS) {
        liot_trace("[M0] IMEI: %s\r\n", g_imei);
    } else {
        strcpy(g_imei, "unknown");
        liot_trace("[M0] get IMEI failed\r\n");
    }

    if (liot_dev_get_model(model, sizeof(model)) == LIOT_DEV_SUCCESS) {
        liot_trace("[M0] model: %s\r\n", model);
    }

    if (liot_dev_get_firmware_version(fw, sizeof(fw)) == LIOT_DEV_SUCCESS) {
        liot_trace("[M0] firmware: %s\r\n", fw);
    }

    liot_trace("[M0] app version: %s\r\n", APP_VERSION);
    liot_trace("[M0] heap total=%d free=%d\r\n",
               liot_xPortGetTotalHeapSize(), liot_xPortGetFreeHeapSize());
}

/* 三栏主界面：顶部标题栏 / 等级·联网·消息三栏 / 底部信息栏 */
void ui_draw_idle(void)
{
    char tail[24] = {0};
    char level_txt[8] = {0};

    if (!oled_is_ready()) {
        return;
    }

    snprintf(level_txt, sizeof(level_txt), "L%d", msg_level());
    oled_clear();

    oled_rect(0, 0, OLED_WIDTH - 1, 19);
    oled_text_cn_center(2, "云播报屏", 1);

    oled_vline(42, 21, 49);
    oled_vline(85, 21, 49);

    oled_text_cn(5, 22, "等级", 1);
    oled_text_cn(48, 22, "联网", 1);
    oled_text_cn(91, 22, "消息", 1);

    oled_text(15, 39, level_txt, 1);
    oled_text(58, 39, net_is_ready() ? "OK" : "NA", 1);
    snprintf(tail, sizeof(tail), "%u", msg_count());
    oled_text(104, 39, tail, 1);

    oled_hline(0, OLED_WIDTH - 1, 50);

    if (strlen(g_imei) >= 6) {
        snprintf(tail, sizeof(tail), "IMEI %s", g_imei + strlen(g_imei) - 6);
        oled_text_center(53, tail, 1);
    }

    oled_flush();
}

void user_main(void)
{
    unsigned int tick = 0;
    int oled_ret;
    int led_ret;
    int voice_ret;
    int net_drawn;

    liot_trace("\r\n========================================\r\n");
    liot_trace(" Cloud_Broadcast_Screen M4 network\r\n");
    liot_trace("========================================\r\n");

    print_device_info();

    oled_ret = oled_init();
    if (oled_ret == 0) {
        liot_trace("[M1] oled ready\r\n");
        ui_draw_idle();
        liot_trace("[M1] ui drawn\r\n");
    } else {
        liot_trace("[M1] oled init failed, ret=%d\r\n", oled_ret);
    }

    led_ret = led_init();
    if (led_ret == 0) {
        /* 自检：红 -> 绿 -> 蓝，确认三个通道都能亮，最后停在等级 1 的红色 */
        liot_trace("[M2] led ready, self-test R/G/B\r\n");
        led_set_rgb(255, 0, 0);
        liot_rtos_task_sleep_ms(700);
        led_set_rgb(0, 255, 0);
        liot_rtos_task_sleep_ms(700);
        led_set_rgb(0, 0, 255);
        liot_rtos_task_sleep_ms(700);
        led_set_level(1);
        liot_trace("[M2] led level=1 (red)\r\n");
    } else {
        liot_trace("[M2] led init failed\r\n");
    }

    voice_ret = voice_init();
    if (voice_ret == 0) {
        /* 初始化在 voice 任务里做，这里先把开机播报排进队列 */
        liot_trace("[M3] voice task started, queue hello\r\n");
        voice_speak("云播报屏启动成功");
    } else {
        liot_trace("[M3] voice task create failed, ret=%d\r\n", voice_ret);
    }

    /* 联网任务自己会一直重试，不会阻塞这里 */
    if (net_init() == 0) {
        liot_trace("[M4] net task started\r\n");
    } else {
        liot_trace("[M4] net task create failed\r\n");
    }

    net_drawn = net_is_ready();

    /* MQTT 任务自己等联网成功，不阻塞这里 */
    if (mq_init(g_imei) == 0) {
        liot_trace("[M5] mqtt task started\r\n");
    } else {
        liot_trace("[M5] mqtt task create failed\r\n");
    }

    /* 消息处理任务：解析下行 screen.msg、上屏、回执 */
    if (msg_init(g_imei) == 0) {
        liot_trace("[M6] msg task started\r\n");
    } else {
        liot_trace("[M6] msg task create failed\r\n");
    }

    /* 启动横幅可能早于日志通道建立而丢失，因此把版本号放进每条周期日志 */
    while (1) {
        tick++;
        liot_trace("[M6] alive #%u ver=%s imei=%s oled=%s led=%s voice=%s net=%s ip=%s mqtt=%s rx=%u msg=%u heap=%d\r\n",
                   tick, APP_VERSION, g_imei,
                   oled_is_ready() ? "ok" : "fail",
                   (led_ret == 0) ? "ok" : "fail",
                   voice_status_str(),
                   net_status_str(),
                   net_ip_str(),
                   mq_status_str(),
                   mq_rx_count(),
                   msg_count(),
                   liot_xPortGetFreeHeapSize());

        /* 联网状态变化时刷新三栏界面 */
        if (net_is_ready() != net_drawn) {
            net_drawn = net_is_ready();
            ui_draw_idle();
        }

        /* 心跳：内部 30 秒一帧，发到 device/{imei}/upb */
        msg_hb_poll();

        liot_rtos_task_sleep_s(5);
    }
}
