/*
 * Cloud_Broadcast_Screen - 板载 WS2812B 三色灯
 *
 * 用 SDK 的 ws2812b 驱动（内部用 SPI0 模拟单总线时序），
 * 数据线接 SPI0 默认 MOSI。等级到颜色的映射在这里统一维护。
 */

#ifndef __LED_H__
#define __LED_H__

#include <stdint.h>

/* 初始化成功返回 0，失败返回 -1 */
int led_init(void);

/* 直接指定 RGB，用于自检 */
void led_set_rgb(uint8_t r, uint8_t g, uint8_t b);

/* 等级映射：1=红 2=黄 3=绿，其他=蓝（未定级） */
void led_set_level(int level);

void led_off(void);

#endif /* __LED_H__ */
