/*
 * Cloud_Broadcast_Screen - 板载 WS2812B 三色灯
 */

#include <stddef.h>
#include <stdint.h>

#include "liot_log.h"
#include "liot_os.h"
#include "ws2812b.h"

#include "led.h"

#define LED_SPI_PORT        0
#define LED_COUNT           1
#define LED_BRIGHTNESS      96      /* 板载灯近距离很刺眼，降低整体亮度 */

static ws2812b_handle_t s_led;
static liot_task_t      s_blink_task;
static volatile int     s_level;        /* 0=灭 1=绿 2=蓝 3=红闪 */

/* 紧急等级（level=3）需要红色闪烁，用一个很小的任务按 400ms 翻转 */
static void led_blink_task(void *argv)
{
    int on = 1;

    (void)argv;

    while (1) {
        if (s_level == 3) {
            led_set_rgb(on ? 255 : 0, 0, 0);
            on = !on;
        } else {
            on = 1;
        }
        liot_rtos_task_sleep_ms(400);
    }
}

int led_init(void)
{
    ws2812b_config_t cfg = {
        .spi_port   = LED_SPI_PORT,
        .spi_clk    = WS2812B_CLK_6_5MHZ,
        .led_num    = LED_COUNT,
        .brightness = LED_BRIGHTNESS,
    };

    s_led = ws2812b_init(&cfg);
    if (s_led == NULL) {
        liot_trace("[M2] ws2812b init failed\r\n");
        return -1;
    }

    ws2812b_clear(s_led);

    (void)liot_rtos_task_create(&s_blink_task, 2048, LIOT_APP_TASK_PRIORITY,
                                "led_blink", led_blink_task, NULL);
    return 0;
}

void led_set_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    if (s_led != NULL) {
        (void)ws2812b_set_color(s_led, -1, r, g, b);
    }
}

/* 等级灯效按协议：1-普通绿，2-提醒蓝，3-紧急红闪 */
void led_set_level(int level)
{
    s_level = level;

    switch (level) {
    case 1:
        led_set_rgb(0, 255, 0);     /* 普通：绿 */
        break;
    case 2:
        led_set_rgb(0, 0, 255);     /* 提醒：蓝 */
        break;
    case 3:
        led_set_rgb(255, 0, 0);     /* 紧急：红（之后由闪烁任务接管） */
        break;
    default:
        led_off();
        break;
    }
}

void led_off(void)
{
    if (s_led != NULL) {
        (void)ws2812b_clear(s_led);
    }
}
