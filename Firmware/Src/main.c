/*
 * main.c - Polarity Checker (STM32C551KEU6), bare metal / CMSIS only
 *
 * STEP 3b TEST: ST7735_WriteArea() - the non-blocking pixel-buffer transfer
 * that LVGL will use (16-bit SPI frames by DMA, CS released from the interrupt).
 *
 * What you should see (loop of about 4 s):
 *   1. A colour gradient over the whole screen: red grows from left to right,
 *      green grows from top to bottom (top-left dark, top-right red,
 *      bottom-left green, bottom-right yellow). Smooth: no noise, no stripes.
 *   2. After 2 s, a blue square with a white border in the centre, for 2 s.
 *
 * The gradient is sent in 4 strips of 128 x 32 with two buffers, like LVGL:
 * the CPU computes the next strip while the DMA sends the previous one.
 *
 *   Backlight steady   -> all tests pass (lcd_test.passes grows)
 *   Backlight blinks   -> see lcd_test.failed_test, failed_status, lcd1.last_error
 *
 * Expected: lcd_test.t_frame_ms about 15 (128 x 128 x 16 bits at 18 MHz),
 *           lcd_test.done_per_pass = 8.
 */
#include <stdint.h>
#include <stddef.h>
#include "stm32c5xx.h"
#include "board.h"
#include "clock.h"
#include "gpio.h"
#include "spi.h"
#include "st7735.h"

#define W           128
#define H           128
#define STRIP_H     32
#define HOLD_MS     2000U

typedef struct {
    uint32_t            passes;
    uint32_t            failed_test;
    BareM_StatusTypeDef failed_status;
    uint32_t            t_frame_ms;     /* full screen in 4 strips */
    uint32_t            done_per_pass;  /* WriteDone callbacks during the last pass */
} lcd_test_t;

volatile lcd_test_t lcd_test;

/* Two strip buffers, contiguous: buf[0] + buf[1] = one 128 x 64 area */
static uint16_t buf[2][W * STRIP_H];
static uint16_t square[40 * 40];

static volatile uint32_t cnt_done;

/* End of every WriteArea, from the interrupt (LVGL: lv_display_flush_ready) */
void ST7735_WriteDoneCallback(ST7735_Driver *lcd)
{
    if (lcd == &lcd1) {
        cnt_done++;
    }
}

static void check(uint32_t test, BareM_StatusTypeDef got, BareM_StatusTypeDef expected)
{
    if ((got != expected) && (lcd_test.failed_test == 0U)) {
        lcd_test.failed_test   = test;
        lcd_test.failed_status = got;
    }
}

static void check_true(uint32_t test, uint32_t condition)
{
    check(test, (condition != 0U) ? Bare_OK : Bare_ERROR, Bare_OK);
}

static void backlight_init(void)
{
    gpio_low(LCD_BL_PORT, LCD_BL_PIN);
    gpio_set_mode(LCD_BL_PORT, LCD_BL_PIN, GPIO_MODE_OUTPUT);
}

/* Strip number s of the gradient: red = x, green = y */
static void make_strip(uint16_t *p, int32_t s)
{
    for (int32_t y = 0; y < STRIP_H; y++) {
        int32_t gy = s * STRIP_H + y;
        for (int32_t x = 0; x < W; x++) {
            *p++ = ST7735_RGB(x * 2, gy * 2, 0);
        }
    }
}

static void make_square(void)
{
    for (int32_t y = 0; y < 40; y++) {
        for (int32_t x = 0; x < 40; x++) {
            uint32_t border = (x < 2) || (x >= 38) || (y < 2) || (y >= 38);
            square[y * 40 + x] = border ? ST7735_WHITE : ST7735_BLUE;
        }
    }
}

static void run_tests(void)
{
    cnt_done = 0U;

    /* 1. Full-screen gradient, 4 strips, double buffered */
    uint32_t t0 = tick_ms();
    for (int32_t s = 0; s < (H / STRIP_H); s++) {
        uint16_t *b = buf[s & 1];
        make_strip(b, s);                               /* while the other strip is sent */
        check(1U, ST7735_WaitReady(&lcd1, 50U), Bare_OK);
        check(1U, ST7735_WriteArea(&lcd1, 0, s * STRIP_H, W, STRIP_H, b), Bare_OK);
    }
    check(1U, ST7735_WaitReady(&lcd1, 50U), Bare_OK);
    lcd_test.t_frame_ms = tick_ms() - t0;
    delay_ms(HOLD_MS);

    /* 2. Busy: a second WriteArea during the first one is refused at once.
     *    (Redraws the top half with the same gradient: no visible change.) */
    make_strip(buf[0], 0);
    make_strip(buf[1], 1);
    check(2U, ST7735_WriteArea(&lcd1, 0, 0, W, 2 * STRIP_H, buf[0]), Bare_OK);
    check(2U, ST7735_WriteArea(&lcd1, 0, 0, 8, 8, buf[0]), Bare_BUSY);
    check_true(2U, ST7735_IsBusy(&lcd1));
    check(2U, ST7735_WaitReady(&lcd1, 50U), Bare_OK);

    /* 3. Timeout: a 7 ms transfer with a 1 ms wait is aborted, CS released */
    check(3U, ST7735_WriteArea(&lcd1, 0, 0, W, 2 * STRIP_H, buf[0]), Bare_OK);
    check(3U, ST7735_WaitReady(&lcd1, 1U), Bare_TIMEOUT);
    check_true(3U, ST7735_IsBusy(&lcd1) == 0U);
    check_true(3U, (LCD_CS_PORT->ODR & (1UL << LCD_CS_PIN)) != 0U);    /* CS high */
    check_true(3U, SPI_GetState(&spi1) == SPI_READY);
    lcd1.last_error = Bare_OK;                          /* expected, clear it */

    /* Repair the top half after the abort (blocking functions still work) */
    check(3U, ST7735_WriteArea(&lcd1, 0, 0, W, 2 * STRIP_H, buf[0]), Bare_OK);
    check(3U, ST7735_WaitReady(&lcd1, 50U), Bare_OK);      /* <-- add this line */
    
    /* 4. Parameter errors */
    check(4U, ST7735_WriteArea(&lcd1, 100, 0, 40, 10, buf[0]), Bare_ERROR);   /* off screen */
    check(4U, ST7735_WriteArea(&lcd1, 0, 0, 0, 10, buf[0]), Bare_ERROR);      /* empty */
    check(4U, ST7735_WriteArea(&lcd1, 0, 0, 4, 4, (const uint16_t *)((uintptr_t)buf[0] + 1U)),
          Bare_ERROR);                                                        /* misaligned */
    check(4U, ST7735_WriteArea(&lcd1, 0, 0, 4, 4, NULL), Bare_ERROR);
    lcd1.last_error = Bare_OK;

    /* 5. Centre square: non-blocking write, then a blocking fill must wait for it */
    check(5U, ST7735_WriteArea(&lcd1, (W - 40) / 2, (H - 40) / 2, 40, 40, square), Bare_OK);
    check(5U, ST7735_FillRect(&lcd1, 62, 62, 4, 4, ST7735_RED), Bare_OK);     /* centre dot */
    delay_ms(HOLD_MS);

    /* 6. Callbacks: strips 4 + busy test 1 + aborted 1 + repair 1 + square 1 = 8 */
    lcd_test.done_per_pass = cnt_done;
    check_true(6U, cnt_done == 8U);
    check_true(6U, (lcd1.last_error == Bare_OK) && (spi1.last_error == Bare_OK));
}

int main(void)
{
    clock_init();
    tick_init();
    board_init();
    backlight_init();
    make_square();

    SPI_Init(&spi1, SPI_DIV_8);                 /* 144 MHz / 8 = 18 MHz */
    check(0U, ST7735_Init(&lcd1), Bare_OK);
    gpio_high(LCD_BL_PORT, LCD_BL_PIN);

    for (;;) {
        run_tests();

        if (lcd_test.failed_test != 0U) {
            for (;;) {                          /* failure: blink 5 Hz, keep results */
                gpio_toggle(LCD_BL_PORT, LCD_BL_PIN);
                delay_ms(100);
            }
        }
        lcd_test.passes++;
    }
}
