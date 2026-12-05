/*
 *  ***  LVGL port: tick + display (ST7735 on SPI1)  ---  see lv_port.h  ***
 */
#include "lv_port.h"
#include "clock.h"
#include "st7735.h"

#define LCD_W       128
#define LCD_H       128
#define BUF_LINES   16          /* 1/8 of the screen per buffer */
#define BUF_BYTES   (LCD_W * BUF_LINES * 2)     /* RGB565 = 2 bytes per pixel */

/* Two draw buffers: LVGL draws into one while the DMA sends the other.
 * 4-byte aligned (LV_DRAW_BUF_ALIGN), in RAM (the DMA reads them). */
static uint8_t draw_buf1[BUF_BYTES] __attribute__((aligned(4)));
static uint8_t draw_buf2[BUF_BYTES] __attribute__((aligned(4)));

static lv_display_t *disp;

lv_port_stats_t lv_port_stats;

/* LVGL asks: send these pixels (RGB565, row by row) to this area */
static void flush_cb(lv_display_t *d, const lv_area_t *area, uint8_t *px_map)
{
    int32_t w = lv_area_get_width(area);
    int32_t h = lv_area_get_height(area);

    BareM_StatusTypeDef st = ST7735_WriteArea(&lcd1, area->x1, area->y1, w, h,
                                              (const uint16_t *)(void *)px_map);
    if (st == Bare_OK) {
        lv_port_stats.flushes++;        /* lv_display_flush_ready() comes from the DMA end */
    } else {
        lv_port_stats.errors++;
        lv_display_flush_ready(d);      /* never leave LVGL waiting for ever */
    }
}

/* End of ST7735_WriteArea (interrupt): the buffer is free again */
void ST7735_WriteDoneCallback(ST7735_Driver *lcd)
{
    if ((lcd == &lcd1) && (disp != NULL)) {
        lv_display_flush_ready(disp);
    }
}

static uint32_t tick_cb(void)
{
    return tick_ms();
}

lv_display_t *lv_port_init(void)
{
    lv_init();
    lv_tick_set_cb(tick_cb);

    disp = lv_display_create(LCD_W, LCD_H);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(disp, draw_buf1, draw_buf2, sizeof draw_buf1,
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, flush_cb);
    return disp;
}
