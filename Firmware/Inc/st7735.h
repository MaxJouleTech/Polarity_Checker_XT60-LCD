/*
 *  ***  ST7735 display driver (ST7735P3 / ST7735S / ST7735R)  ---  on the SPI driver  ***
 *
 *  Init, panel settings, simple fills (blocking), and WriteArea: the non-blocking
 *  pixel-buffer transfer that LVGL's flush callback uses. Drawing (text, images,
 *  shapes) is LVGL's job, not this driver's.
 *
 *  Notes and instructions:
 *  - 4-wire SPI, write only: CS, D/C, SCL, SDA. 16-bit colour (RGB565), MSB first.
 *  - The driver drives CS itself (unlike the SPI driver), because one display
 *    operation is several SPI transfers that must stay inside one CS frame.
 *  - Commands and parameters use SPI polling; pixel data uses SPI DMA.
 *    All functions are blocking (they return when the data is on the wire),
 *    except ST7735_WriteArea().
 *  - Panel settings depend on how the glass is connected to the controller,
 *    not on the controller itself. They live in the driver (lcd->settings):
 *      madctl   : orientation (MY/MX/MV) and colour order (BGR)
 *      invert   : 1 = colour inversion on (most IPS panels need it)
 *      xOffset, yOffset : where the visible pixels start in the controller RAM
 *                         (the ST7735 RAM is 132 x 162, the panel smaller)
 *    Change them, then call ST7735_ApplySettings().
 *  - Coordinates are visible pixels: 0..width-1, 0..height-1. Rectangles are
 *    clipped to the screen, so a rectangle partly outside is allowed.
 */
#ifndef ST7735_H
#define ST7735_H

#include <stdint.h>
#include "stm32c5xx.h"
#include "BareM_Def.h"
#include "spi.h"

/* RGB565 colour from 8-bit components */
#define ST7735_RGB(r, g, b)  ((uint16_t)((((uint32_t)(r) & 0xF8U) << 8) | \
                                         (((uint32_t)(g) & 0xFCU) << 3) | \
                                         (((uint32_t)(b) & 0xF8U) >> 3)))

#define ST7735_BLACK    0x0000U
#define ST7735_WHITE    0xFFFFU
#define ST7735_RED      0xF800U
#define ST7735_GREEN    0x07E0U
#define ST7735_BLUE     0x001FU
#define ST7735_YELLOW   0xFFE0U
#define ST7735_CYAN     0x07FFU
#define ST7735_MAGENTA  0xF81FU

/* MADCTL (36h) bits */
#define ST7735_MADCTL_MY    0x80U   /* mirror rows (top <-> bottom) */
#define ST7735_MADCTL_MX    0x40U   /* mirror columns (left <-> right) */
#define ST7735_MADCTL_MV    0x20U   /* exchange rows and columns (rotate 90 deg with MX or MY) */
#define ST7735_MADCTL_ML    0x10U   /* refresh direction, vertical */
#define ST7735_MADCTL_BGR   0x08U   /* colour filter order B-G-R (red and blue swapped) */
#define ST7735_MADCTL_MH    0x04U   /* refresh direction, horizontal */

/* Board wiring and panel size: one constant per display */
typedef struct {
    SPI_Driver   *spi;
    GPIO_TypeDef *csPort;   uint32_t csPin;
    GPIO_TypeDef *dcPort;   uint32_t dcPin;
    GPIO_TypeDef *rstPort;  uint32_t rstPin;     /* rstPort = NULL: no reset line */
    uint16_t      width;                         /* visible pixels */
    uint16_t      height;
} ST7735_HwConfig;

/* Panel settings (see notes above) */
typedef struct {
    uint8_t madctl;
    uint8_t invert;
    uint8_t xOffset;
    uint8_t yOffset;
} ST7735_Settings;

typedef struct {
    const ST7735_HwConfig    *config;
    volatile ST7735_Settings  settings;          /* volatile: may be changed from the debugger */
    uint8_t                   ready;             /* 1 after a successful ST7735_Init() */
    volatile uint8_t          busy;              /* 1 while ST7735_WriteArea() is sending */
    volatile BareM_StatusTypeDef last_error;
} ST7735_Driver;

/* Reset, init sequence, whole controller RAM cleared to black, display on.
 * The SPI driver must be initialised first. Takes about 250 ms. */
BareM_StatusTypeDef ST7735_Init(ST7735_Driver *lcd);

/* Send lcd->settings (orientation, colour order, inversion) to the controller */
BareM_StatusTypeDef ST7735_ApplySettings(ST7735_Driver *lcd);

BareM_StatusTypeDef ST7735_DisplayOn(ST7735_Driver *lcd, uint32_t on);

/* Display off and controller in sleep mode (lowest current). ST7735_Init() to restart. */
BareM_StatusTypeDef ST7735_Sleep(ST7735_Driver *lcd);

BareM_StatusTypeDef ST7735_FillRect(ST7735_Driver *lcd, int32_t x, int32_t y,
                                    int32_t w, int32_t h, uint16_t color);
BareM_StatusTypeDef ST7735_FillScreen(ST7735_Driver *lcd, uint16_t color);
BareM_StatusTypeDef ST7735_DrawPixel(ST7735_Driver *lcd, int32_t x, int32_t y, uint16_t color);

/* Fill the WHOLE controller RAM (132 x 162), offsets ignored. For tests: shows
 * which RAM area the panel really displays. */
BareM_StatusTypeDef ST7735_FillRam(ST7735_Driver *lcd, uint16_t color);

/* ---- Pixel buffer transfer (LVGL "flush") ----------------------------------
 * Send w x h RGB565 pixels, row by row, to the rectangle (x, y, w, h).
 * NON-BLOCKING: sets the window, then the pixels go by DMA as 16-bit frames
 * (native uint16_t buffer, no byte swap) and the call returns at once. At the end
 * (from the interrupt) CS goes high, busy = 0, then ST7735_WriteDoneCallback().
 * - The rectangle must be completely on the screen (no clipping of a buffer).
 * - 'pixels' must stay valid and unchanged until the end, and be 2-byte aligned.
 * - Returns Bare_BUSY at once if the previous WriteArea is not finished.
 * - The other functions of this driver wait (up to 50 ms) for a WriteArea to end. */
BareM_StatusTypeDef ST7735_WriteArea(ST7735_Driver *lcd, int32_t x, int32_t y,
                                     int32_t w, int32_t h, const uint16_t *pixels);

uint32_t            ST7735_IsBusy(const ST7735_Driver *lcd);

/* Wait for the end of a WriteArea. On timeout the transfer is aborted (CS released)
 * and Bare_TIMEOUT is returned. */
BareM_StatusTypeDef ST7735_WaitReady(ST7735_Driver *lcd, uint32_t timeoutMs);

/* Weak callback, called from the interrupt at the end of every WriteArea (also
 * after an error: check lcd->last_error). Define it in your code to use it;
 * with LVGL it calls lv_display_flush_ready(). */
void ST7735_WriteDoneCallback(ST7735_Driver *lcd);

/* Display of this board: ER-TFT0.90-1, 128 x 128 round, on SPI1 */
extern ST7735_Driver lcd1;

#endif /* ST7735_H */
