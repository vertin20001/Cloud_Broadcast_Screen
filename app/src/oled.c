/*
 * Cloud_Broadcast_Screen - SSD1306 128x64 OLED (I2C1, 0x3C)
 *
 * 走 SDK 自带的 LCD 框架：liot_ssd1306_12864_dev + liot_lcd_* 接口。
 * 参考 SDK 里 NT26F6D0 的已验证实现，保留了该面板所需的两次初始化
 * 与 0xA5/0xA4 显示模式复位，否则会停在"全亮"白屏。
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "lierda_app_main.h"
#include "liot_gpio2.h"
#include "liot_i2c.h"
#include "liot_lcd.h"
#include "liot_log.h"
#include "liot_os.h"
#include "liot_sleep.h"

#include "oled.h"
#include "cnfont.h"

LIOT_ADD_DISPLAY(liot_ssd1306_12864_dev);

#define OLED_I2C_NUM        1
#define OLED_I2C_ADDR_A     0x3C
#define OLED_I2C_ADDR_B     0x3D
#define OLED_SCL_PIN        66
#define OLED_SCL_FUNC       2
#define OLED_SDA_PIN        57
#define OLED_SDA_FUNC       3

static const uint8_t s_font_digits[10][5] = {
    {0x3E, 0x51, 0x49, 0x45, 0x3E},
    {0x00, 0x42, 0x7F, 0x40, 0x00},
    {0x42, 0x61, 0x51, 0x49, 0x46},
    {0x21, 0x41, 0x45, 0x4B, 0x31},
    {0x18, 0x14, 0x12, 0x7F, 0x10},
    {0x27, 0x45, 0x45, 0x45, 0x39},
    {0x3C, 0x4A, 0x49, 0x49, 0x30},
    {0x01, 0x71, 0x09, 0x05, 0x03},
    {0x36, 0x49, 0x49, 0x49, 0x36},
    {0x06, 0x49, 0x49, 0x29, 0x1E},
};

static const uint8_t s_font_upper[26][5] = {
    {0x7E, 0x11, 0x11, 0x11, 0x7E},
    {0x7F, 0x49, 0x49, 0x49, 0x36},
    {0x3E, 0x41, 0x41, 0x41, 0x22},
    {0x7F, 0x41, 0x41, 0x22, 0x1C},
    {0x7F, 0x49, 0x49, 0x49, 0x41},
    {0x7F, 0x09, 0x09, 0x09, 0x01},
    {0x3E, 0x41, 0x49, 0x49, 0x7A},
    {0x7F, 0x08, 0x08, 0x08, 0x7F},
    {0x00, 0x41, 0x7F, 0x41, 0x00},
    {0x20, 0x40, 0x41, 0x3F, 0x01},
    {0x7F, 0x08, 0x14, 0x22, 0x41},
    {0x7F, 0x40, 0x40, 0x40, 0x40},
    {0x7F, 0x02, 0x0C, 0x02, 0x7F},
    {0x7F, 0x04, 0x08, 0x10, 0x7F},
    {0x3E, 0x41, 0x41, 0x41, 0x3E},
    {0x7F, 0x09, 0x09, 0x09, 0x06},
    {0x3E, 0x41, 0x51, 0x21, 0x5E},
    {0x7F, 0x09, 0x19, 0x29, 0x46},
    {0x46, 0x49, 0x49, 0x49, 0x31},
    {0x01, 0x01, 0x7F, 0x01, 0x01},
    {0x3F, 0x40, 0x40, 0x40, 0x3F},
    {0x1F, 0x20, 0x40, 0x20, 0x1F},
    {0x7F, 0x20, 0x18, 0x20, 0x7F},
    {0x63, 0x14, 0x08, 0x14, 0x63},
    {0x03, 0x04, 0x78, 0x04, 0x03},
    {0x61, 0x51, 0x49, 0x45, 0x43},
};

static const uint8_t s_font_blank[5]  = {0x00, 0x00, 0x00, 0x00, 0x00};
static const uint8_t s_font_colon[5]  = {0x00, 0x36, 0x36, 0x00, 0x00};
static const uint8_t s_font_hyphen[5] = {0x08, 0x08, 0x08, 0x08, 0x08};
static const uint8_t s_font_dot[5]    = {0x00, 0x60, 0x60, 0x00, 0x00};
static const uint8_t s_font_slash[5]  = {0x20, 0x10, 0x08, 0x04, 0x02};

static liot_lcd_handle_t s_lcd;
static bool s_ready;
static uint8_t s_addr = OLED_I2C_ADDR_A;

static void oled_prepare_bus(void)
{
    Liot_SetPinFunc(OLED_SCL_PIN, OLED_SCL_FUNC);
    Liot_SetPinFunc(OLED_SDA_PIN, OLED_SDA_FUNC);
}

static const uint8_t *oled_glyph(char ch)
{
    if (ch >= '0' && ch <= '9') {
        return s_font_digits[(uint8_t)(ch - '0')];
    }
    if (ch >= 'A' && ch <= 'Z') {
        return s_font_upper[(uint8_t)(ch - 'A')];
    }

    switch (ch) {
    case ':':
        return s_font_colon;
    case '-':
        return s_font_hyphen;
    case '.':
        return s_font_dot;
    case '/':
        return s_font_slash;
    default:
        return s_font_blank;
    }
}

static void oled_draw_char(uint32_t x, uint32_t y, char ch, uint8_t scale)
{
    const uint8_t *glyph = oled_glyph(ch);
    uint32_t col;
    uint32_t row;
    uint32_t dx;
    uint32_t dy;

    for (col = 0; col < 5U; col++) {
        for (row = 0; row < 7U; row++) {
            if ((glyph[col] & (1U << row)) == 0U) {
                continue;
            }
            for (dx = 0; dx < scale; dx++) {
                for (dy = 0; dy < scale; dy++) {
                    liot_lcd_draw_point(s_lcd,
                                        x + col * scale + dx,
                                        y + row * scale + dy,
                                        WHITE);
                }
            }
        }
    }
}

static const cn_glyph_t *oled_cn_lookup(const char *utf8)
{
    int i;

    for (i = 0; i < CN_FONT_COUNT; i++) {
        const char *g = s_cn_font[i].utf8;
        if (utf8[0] == g[0] && utf8[1] == g[1] && utf8[2] == g[2]) {
            return &s_cn_font[i];
        }
    }

    return NULL;
}

static void oled_draw_cn_glyph(uint32_t x, uint32_t y,
                               const uint8_t *data, uint8_t scale)
{
    uint32_t row;
    uint32_t col;
    uint32_t dx;
    uint32_t dy;

    for (row = 0; row < CN_FONT_HEIGHT; row++) {
        for (col = 0; col < CN_FONT_WIDTH; col++) {
            if ((data[row * 2 + col / 8] & (1U << (7 - col % 8))) == 0U) {
                continue;
            }
            for (dx = 0; dx < scale; dx++) {
                for (dy = 0; dy < scale; dy++) {
                    liot_lcd_draw_point(s_lcd,
                                        x + col * scale + dx,
                                        y + row * scale + dy,
                                        WHITE);
                }
            }
        }
    }
}

int oled_cn_width(const char *text)
{
    const unsigned char *p = (const unsigned char *)text;
    int width = 0;

    while (p != NULL && *p != '\0') {
        if (*p < 0x80) {
            width += 12;    /* ASCII 在中文文本里放大一倍，高度接近汉字 */
            p++;
        } else {
            width += CN_FONT_WIDTH;
            p += 3;
        }
    }

    return width;
}

int oled_init(void)
{
    int ret;
    int ret_a;
    int ret_b;
    uint8_t probe_cmd = 0xAE;
    liot_hal_lcdDev_t *dev = &liot_ssd1306_12864_dev;
    LiotSleepModeCfg_t sleep_cfg = {LIOT_SLEEP_MODE_NORMAL};
    liot_lcd_config_t cfg = {
        .interface = {
            .type = LIOT_LCD_INTERFACE_I2C,
            .i2c = {
                .num   = OLED_I2C_NUM,
                .scl   = OLED_SCL_PIN,
                .sda   = OLED_SDA_PIN,
                .speed = LIOT_STANDARD_MODE,
                .addr  = OLED_I2C_ADDR_A,
                .cb    = NULL,
            },
            .blk.type  = LIOT_LCD_NO_BACKLIGHT,
            .blk.pin   = -1,
            .rst.pin   = -1,
            .rst.delay = 0,
        },
        .lcdDev = dev,
    };

    s_ready = false;

    Liot_AonPowerCtl(true);
    Liot_SetVoltage(L_DOMAIN_ALL, L_VOLT_3_30V);
    Liot_GpioInit(L_GPIO_25, L_IO_OUTPUT, L_IO_HIGH, NULL);
    Liot_SleepSetMode(&sleep_cfg);
    liot_rtos_task_sleep_ms(300);

    /* 先探地址：0x3C 是常见值，个别模块是 0x3D */
    oled_prepare_bus();
    ret = liot_I2cInit(OLED_I2C_NUM, LIOT_STANDARD_MODE);
    liot_trace("[M1] i2c init ret=%d\r\n", ret);
    if (ret != LIOT_I2C_SUCCESS) {
        return -1;
    }

    ret_a = liot_I2cWrite(OLED_I2C_NUM, OLED_I2C_ADDR_A, 0x00, &probe_cmd, 1);
    ret_b = liot_I2cWrite(OLED_I2C_NUM, OLED_I2C_ADDR_B, 0x00, &probe_cmd, 1);
    liot_I2cRelease(OLED_I2C_NUM);
    liot_trace("[M1] probe 0x3C=%d 0x3D=%d\r\n", ret_a, ret_b);

    if (ret_a == LIOT_I2C_SUCCESS) {
        s_addr = OLED_I2C_ADDR_A;
    } else if (ret_b == LIOT_I2C_SUCCESS) {
        s_addr = OLED_I2C_ADDR_B;
    } else {
        liot_trace("[M1] no oled at 0x3C/0x3D\r\n");
        return -2;
    }
    cfg.interface.i2c.addr = s_addr;

    oled_prepare_bus();
    s_lcd = liot_lcd_init(&cfg);
    if (s_lcd == NULL) {
        liot_trace("[M1] liot_lcd_init failed\r\n");
        return -3;
    }

    /* 这块面板需要在句柄建好后再跑一次控制器初始化序列 */
    oled_prepare_bus();
    if (dev->func.init == NULL) {
        liot_trace("[M1] ssd1306 driver missing init\r\n");
        return -4;
    }
    ret = dev->func.init(s_lcd);
    liot_trace("[M1] ssd1306 init ret=%d addr=0x%02X\r\n", ret, s_addr);
    if (ret != 0) {
        return -5;
    }

    /* 0xA5 让整屏点亮、0xA4 恢复按 RAM 显示；少了这步会一直白屏 */
    (void)liot_lcd_send_cmd(s_lcd, 0xA5, NULL, 0);
    liot_rtos_task_sleep_ms(300);
    oled_prepare_bus();
    (void)liot_lcd_send_cmd(s_lcd, 0xA4, NULL, 0);
    (void)liot_lcd_send_cmd(s_lcd, 0xA6, NULL, 0);

    s_ready = true;
    return 0;
}

int oled_is_ready(void)
{
    return (s_ready && s_lcd != NULL) ? 1 : 0;
}

void oled_clear(void)
{
    if (s_ready && s_lcd != NULL) {
        oled_prepare_bus();
        (void)liot_lcd_clear_screen(s_lcd, BLACK);
    }
}

void oled_flush(void)
{
    if (s_ready && s_lcd != NULL) {
        oled_prepare_bus();
        (void)liot_lcd_refresh(s_lcd);
    }
}

void oled_text(uint32_t x, uint32_t y, const char *text, uint8_t scale)
{
    size_t i;

    if (!s_ready || text == NULL || scale == 0U) {
        return;
    }

    for (i = 0; text[i] != '\0'; i++) {
        oled_draw_char(x, y, text[i], scale);
        x += 6U * scale;
    }
}

void oled_text_center(uint32_t y, const char *text, uint8_t scale)
{
    uint32_t width;
    uint32_t x;

    if (!s_ready || text == NULL || scale == 0U) {
        return;
    }

    width = (uint32_t)strlen(text) * 6U * scale;
    x = (width < OLED_WIDTH) ? (OLED_WIDTH - width) / 2U : 0U;
    oled_text(x, y, text, scale);
}

void oled_text_cn(uint32_t x, uint32_t y, const char *text, uint8_t scale)
{
    const unsigned char *p = (const unsigned char *)text;

    if (!s_ready || text == NULL || scale == 0U) {
        return;
    }

    while (*p != '\0') {
        if (*p < 0x80) {
            oled_draw_char(x, y, (char)(*p), 2);
            x += 12U * scale;
            p++;
        } else {
            const cn_glyph_t *glyph = oled_cn_lookup((const char *)p);

            if (glyph != NULL) {
                oled_draw_cn_glyph(x, y, glyph->data, scale);
            } else {
                /* 字库缺字：画个空心方框占位，并在日志里提示一次，方便补字 */
                static char last_missing[4];
                uint32_t r;
                uint32_t c;

                for (r = 0; r < CN_FONT_HEIGHT; r++) {
                    for (c = 0; c < CN_FONT_WIDTH; c++) {
                        if (r == 0 || r == CN_FONT_HEIGHT - 1 ||
                            c == 0 || c == CN_FONT_WIDTH - 1) {
                            (void)liot_lcd_draw_point(s_lcd,
                                                      x + c * scale,
                                                      y + r * scale,
                                                      WHITE);
                        }
                    }
                }
                if (last_missing[0] != p[0] || last_missing[1] != p[1] ||
                    last_missing[2] != p[2]) {
                    last_missing[0] = (char)p[0];
                    last_missing[1] = (char)p[1];
                    last_missing[2] = (char)p[2];
                    liot_trace("[M1] glyph missing: %c%c%c\r\n", p[0], p[1], p[2]);
                }
            }
            x += CN_FONT_WIDTH * scale;
            p += 3;     /* GB2312 汉字 UTF-8 均为 3 字节 */
        }
    }
}

void oled_text_cn_center(uint32_t y, const char *text, uint8_t scale)
{
    int width;
    uint32_t x;

    if (!s_ready || text == NULL || scale == 0U) {
        return;
    }

    width = oled_cn_width(text) * scale;
    x = (width < OLED_WIDTH) ? (uint32_t)(OLED_WIDTH - width) / 2U : 0U;
    oled_text_cn(x, y, text, scale);
}

void oled_hline(uint32_t x0, uint32_t x1, uint32_t y)
{
    if (s_ready && s_lcd != NULL) {
        (void)liot_lcd_draw_line(s_lcd, (uint16_t)x0, (uint16_t)y,
                                 (uint16_t)x1, (uint16_t)y, WHITE);
    }
}

void oled_vline(uint32_t x, uint32_t y0, uint32_t y1)
{
    if (s_ready && s_lcd != NULL) {
        (void)liot_lcd_draw_line(s_lcd, (uint16_t)x, (uint16_t)y0,
                                 (uint16_t)x, (uint16_t)y1, WHITE);
    }
}

void oled_rect(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    if (s_ready && s_lcd != NULL) {
        (void)liot_lcd_draw_rectangle(s_lcd, (uint16_t)x0, (uint16_t)y0,
                                      (uint16_t)x1, (uint16_t)y1, WHITE);
    }
}
