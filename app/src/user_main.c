/*
 * Cloud_Broadcast_Screen - M0 bring-up
 *
 * 目标：验证 SDK、工程、编译和串口日志链路可用。
 * 本阶段不初始化 OLED、WS2812B、TTS 和网络。
 */

#include <stdio.h>
#include <string.h>

#include "liot_dev.h"
#include "liot_log.h"
#include "liot_os.h"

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

void user_main(void)
{
    unsigned int tick = 0;

    liot_trace("\r\n========================================\r\n");
    liot_trace(" Cloud_Broadcast_Screen M0 bring-up\r\n");
    liot_trace("========================================\r\n");

    print_device_info();

    /* 启动横幅可能早于日志通道建立而丢失，因此把版本号放进每条周期日志 */
    while (1) {
        tick++;
        liot_trace("[M0] alive #%u ver=%s imei=%s free heap=%d\r\n",
                   tick, APP_VERSION, g_imei, liot_xPortGetFreeHeapSize());
        liot_rtos_task_sleep_s(5);
    }
}
