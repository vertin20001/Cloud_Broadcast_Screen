/*
 * Cloud_Broadcast_Screen - 板载 WS2812B 三色灯
 */

#include <stddef.h>
#include <stdint.h>

#include "liot_log.h"
#include "ws2812b.h"

#include "led.h"

#define LED_SPI_PORT        0
#define LED_COUNT           1
#define LED_BRIGHTNESS      96      /* 板载灯近距离很刺眼，降低整体亮度 */

static ws2812b_handle_t s_led;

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
    return 0;
}

void led_set_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    if (s_led != NULL) {
        (void)ws2812b_set_color(s_led, -1, r, g, b);
    }
}

void led_set_level(int level)
{
    switch (level) {
    case 1:
        led_set_rgb(255, 0, 0);     /* 一级：红 */
        break;
    case 2:
        led_set_rgb(255, 160, 0);   /* 二级：黄 */
        break;
    case 3:
        led_set_rgb(0, 255, 0);     /* 三级：绿 */
        break;
    default:
        led_set_rgb(0, 0, 255);     /* 未定级：蓝 */
        break;
    }
}

void led_off(void)
{
    if (s_led != NULL) {
        (void)ws2812b_clear(s_led);
    }
}
