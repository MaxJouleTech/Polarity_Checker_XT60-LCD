/*
 * main.c - Polarity Checker (STM32C551KEU6), bare metal / CMSIS only
 *
 * STEP 4a TEST: LVGL v9.6 running on the ST7735 driver.
 *
 * What you should see (dark theme):
 *   - a blue arc around the edge of the round screen, filling 0 -> 100 % in
 *     2 s and emptying again, for ever
 *   - the percentage in large digits in the centre, following the arc
 *   - "LVGL 9.6" in small text below it
 * The animation must be smooth, without tearing lines or flicker.
 *
 * In the debugger: lv_port_stats.flushes grows, lv_port_stats.errors = 0.
 * Backlight blinks 5 Hz = the display init failed (see lcd1.last_error).
 */
#include <stdint.h>
#include "stm32c5xx.h"
#include "board.h"
#include "clock.h"
#include "gpio.h"
#include "spi.h"
#include "st7735.h"
#include "lv_port.h"

#define LV_MAX_SLEEP_MS     10U     /* longest pause between two lv_timer_handler() calls */

static lv_obj_t *arc;
static lv_obj_t *value_label;

static void backlight_init(void)
{
    gpio_low(LCD_BL_PORT, LCD_BL_PIN);
    gpio_set_mode(LCD_BL_PORT, LCD_BL_PIN, GPIO_MODE_OUTPUT);
}

/* Animation step: arc and label follow the animated value */
static void anim_cb(void *obj, int32_t v)
{
    (void)obj;
    lv_arc_set_value(arc, v);
    lv_label_set_text_fmt(value_label, "%d%%", (int)v);
}

static void ui_test_create(void)
{
    lv_obj_t *scr = lv_screen_active();

    /* Arc on the edge of the round screen, display only (no knob, no touch) */
    arc = lv_arc_create(scr);
    lv_obj_set_size(arc, 124, 124);
    lv_obj_center(arc);
    lv_arc_set_rotation(arc, 270);              /* 0 % at the top */
    lv_arc_set_bg_angles(arc, 0, 360);
    lv_arc_set_range(arc, 0, 100);
    lv_obj_remove_style(arc, NULL, LV_PART_KNOB);
    lv_obj_set_clickable(arc, false);
    lv_obj_set_style_arc_width(arc, 8, LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, 8, LV_PART_INDICATOR);

    /* Value in the centre */
    value_label = lv_label_create(scr);
    lv_obj_set_style_text_font(value_label, &lv_font_montserrat_28, 0);
    lv_label_set_text(value_label, "0%");
    lv_obj_align(value_label, LV_ALIGN_CENTER, 0, -6);

    /* Caption */
    lv_obj_t *caption = lv_label_create(scr);
    lv_label_set_text(caption, "LVGL 9.6");
    lv_obj_align(caption, LV_ALIGN_CENTER, 0, 22);

    /* 0 -> 100 in 2 s, back in 2 s, for ever */
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, arc);
    lv_anim_set_exec_cb(&a, anim_cb);
    lv_anim_set_values(&a, 0, 100);
    lv_anim_set_duration(&a, 2000);
    lv_anim_set_reverse_duration(&a, 2000);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&a);
}

int main(void)
{
    clock_init();
    tick_init();
    board_init();
    backlight_init();

    SPI_Init(&spi1, SPI_DIV_8);                 /* 144 MHz / 8 = 18 MHz */
    if (ST7735_Init(&lcd1) != Bare_OK) {
        for (;;) {                              /* display init failed: blink 5 Hz */
            gpio_toggle(LCD_BL_PORT, LCD_BL_PIN);
            delay_ms(100);
        }
    }

    lv_port_init();
    ui_test_create();
    lv_timer_handler();                         /* first frame drawn before the backlight */
    gpio_high(LCD_BL_PORT, LCD_BL_PIN);

    for (;;) {
        uint32_t next = lv_timer_handler();     /* ms until LVGL needs to run again */
        delay_ms((next < LV_MAX_SLEEP_MS) ? next : LV_MAX_SLEEP_MS);
    }
}
