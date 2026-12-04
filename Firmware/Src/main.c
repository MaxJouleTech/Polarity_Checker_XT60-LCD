/*
 * main.c - Polarity Checker (STM32C551KEU6), bare metal / CMSIS only
 *
 * STEP 3a TEST: ST7735 display driver - first light and panel settings.
 *
 * Every 7 seconds the loop shows:
 *   1. full screen RED, GREEN, BLUE, WHITE, BLACK (0.7 s each)
 *   2. a test pattern for 3.5 s:
 *        - the whole controller RAM painted MAGENTA, then the 128 x 128 screen BLACK:
 *          any magenta you can see = the offsets are wrong
 *        - 4-pixel bands on the edges: top RED, bottom GREEN, left BLUE, right WHITE
 *        - a YELLOW square in the top-left quarter
 *
 * The panel settings (lcd1.settings) are read again at every loop, so they can
 * be changed live from the debugger: pause, edit the value, continue.
 *   lcd1.settings.madctl   0x00 = normal; add 0x08 to swap red/blue,
 *                         0x40 to mirror left/right, 0x80 to mirror top/bottom
 *   lcd1.settings.invert   1 / 0
 *   lcd1.settings.xOffset, lcd1.settings.yOffset
 *
 * Backlight blinking 5 Hz = an SPI/display error (see lcd_test and lcd1.last_error).
 */
#include <stdint.h>
#include "stm32c5xx.h"
#include "board.h"
#include "clock.h"
#include "gpio.h"
#include "spi.h"
#include "st7735.h"

#define COLOR_MS    700U
#define PATTERN_MS  3500U
#define BAND        4

typedef struct {
    uint32_t            cycles;         /* complete loops without error */
    BareM_StatusTypeDef init_status;
    BareM_StatusTypeDef status;         /* first error, else Bare_OK */
    uint32_t            t_fill_ms;      /* time of one full-screen fill */
} lcd_test_t;

volatile lcd_test_t lcd_test;

static void backlight_init(void)
{
    gpio_low(LCD_BL_PORT, LCD_BL_PIN);
    gpio_set_mode(LCD_BL_PORT, LCD_BL_PIN, GPIO_MODE_OUTPUT);
}

static void keep(BareM_StatusTypeDef st)
{
    if ((st != Bare_OK) && (lcd_test.status == Bare_OK)) {
        lcd_test.status = st;
    }
}

static void show_colors(void)
{
    static const uint16_t colors[5] = {
        ST7735_RED, ST7735_GREEN, ST7735_BLUE, ST7735_WHITE, ST7735_BLACK
    };

    for (uint32_t i = 0U; i < 5U; i++) {
        uint32_t t0 = tick_ms();
        keep(ST7735_FillScreen(&lcd1, colors[i]));
        lcd_test.t_fill_ms = tick_ms() - t0;
        delay_ms(COLOR_MS);
    }
}

static void show_pattern(void)
{
    const int32_t w = 128;
    const int32_t h = 128;

    keep(ST7735_FillRam(&lcd1, ST7735_MAGENTA));                 /* outside of the screen */
    keep(ST7735_FillScreen(&lcd1, ST7735_BLACK));                /* the screen itself */
    keep(ST7735_FillRect(&lcd1, 0, 0, w, BAND, ST7735_RED));     /* top */
    keep(ST7735_FillRect(&lcd1, 0, h - BAND, w, BAND, ST7735_GREEN));  /* bottom */
    keep(ST7735_FillRect(&lcd1, 0, 0, BAND, h, ST7735_BLUE));    /* left */
    keep(ST7735_FillRect(&lcd1, w - BAND, 0, BAND, h, ST7735_WHITE));  /* right */
    keep(ST7735_FillRect(&lcd1, 28, 28, 20, 20, ST7735_YELLOW)); /* top-left marker */
    delay_ms(PATTERN_MS);
}

int main(void)
{
    clock_init();
    tick_init();
    board_init();
    backlight_init();

    SPI_Init(&spi1, SPI_DIV_8);                 /* 144 MHz / 8 = 18 MHz */

    lcd_test.init_status = ST7735_Init(&lcd1);
    keep(lcd_test.init_status);
    gpio_high(LCD_BL_PORT, LCD_BL_PIN);         /* backlight on after the RAM is cleared */

    for (;;) {
        keep(ST7735_ApplySettings(&lcd1));       /* picks up changes made in the debugger */
        show_colors();
        show_pattern();

        if (lcd_test.status != Bare_OK) {
            for (;;) {                          /* error: blink 5 Hz, keep results */
                gpio_toggle(LCD_BL_PORT, LCD_BL_PIN);
                delay_ms(100);
            }
        }
        lcd_test.cycles++;
    }
}
