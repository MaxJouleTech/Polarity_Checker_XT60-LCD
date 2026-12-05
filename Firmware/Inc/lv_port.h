/*
 *  ***  LVGL port: tick + display (ST7735 on SPI1)  ***
 *
 *  lv_port_init() : lv_init(), LVGL tick = tick_ms(), display 128 x 128 RGB565
 *                   with two partial draw buffers (16 lines each, 4 KB each).
 *  The display must be ready first: SPI_Init() and ST7735_Init().
 *
 *  Flush: LVGL renders into one buffer while the DMA sends the other one
 *  (ST7735_WriteArea, non-blocking); the end of the DMA calls
 *  lv_display_flush_ready() from the interrupt.
 *
 *  In the main loop: call lv_timer_handler() regularly (see main.c).
 */
#ifndef LV_PORT_H
#define LV_PORT_H

#include <stdint.h>
#include "lvgl.h"

typedef struct {
    volatile uint32_t flushes;      /* areas sent to the display */
    volatile uint32_t errors;       /* WriteArea refused or failed */
} lv_port_stats_t;

extern lv_port_stats_t lv_port_stats;

lv_display_t *lv_port_init(void);

#endif /* LV_PORT_H */
