/*
 * Cloud_Broadcast_Screen - SSD1306 128x64 OLED (I2C1, 0x3C)
 *
 * 只暴露本项目需要的绘图原语：清屏、刷屏、画线、画框、写字。
 * 字库暂时只有数字、大写字母和少量符号，中文留到下一阶段。
 */

#ifndef __OLED_H__
#define __OLED_H__

#include <stdint.h>

#define OLED_WIDTH      128
#define OLED_HEIGHT     64

/* 初始化成功返回 0，失败返回负数，失败原因会打到日志里 */
int oled_init(void);
int oled_is_ready(void);

/* 清屏只清 RAM 缓冲，需要 oled_flush() 才真正送到屏幕 */
void oled_clear(void);
void oled_flush(void);

/* 坐标原点在左上角，x 向右、y 向下；scale=1 时每个字符 6x7 像素 */
void oled_text(uint32_t x, uint32_t y, const char *text, uint8_t scale);
void oled_text_center(uint32_t y, const char *text, uint8_t scale);

/* 中文（UTF-8）绘制：汉字 16x16，行内 ASCII 自动放大一倍 */
void oled_text_cn(uint32_t x, uint32_t y, const char *text, uint8_t scale);
void oled_text_cn_center(uint32_t y, const char *text, uint8_t scale);
int  oled_cn_width(const char *text);

void oled_hline(uint32_t x0, uint32_t x1, uint32_t y);
void oled_vline(uint32_t x, uint32_t y0, uint32_t y1);
void oled_rect(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1);

#endif /* __OLED_H__ */
