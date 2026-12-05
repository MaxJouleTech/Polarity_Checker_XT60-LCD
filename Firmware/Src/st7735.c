/*
 *  ***  ST7735 display driver  ---  see st7735.h for the notes  ***
 *
 *  One display operation = one CS frame:
 *    CS low -> D/C low, command byte -> D/C high, parameters or pixels -> CS high
 *  D/C is only changed between SPI transfers (the SPI functions return after the
 *  last bit), so it is always stable when the controller samples it.
 */
#include <stddef.h>
#include "st7735.h"
#include "board.h"
#include "clock.h"
#include "gpio.h"

/* ST7735 commands used here */
#define CMD_SWRESET     0x01U
#define CMD_SLPIN       0x10U
#define CMD_SLPOUT      0x11U
#define CMD_NORON       0x13U
#define CMD_INVOFF      0x20U
#define CMD_INVON       0x21U
#define CMD_DISPOFF     0x28U
#define CMD_DISPON      0x29U
#define CMD_CASET       0x2AU
#define CMD_RASET       0x2BU
#define CMD_RAMWR       0x2CU
#define CMD_MADCTL      0x36U
#define CMD_COLMOD      0x3AU

#define COLMOD_16BIT    0x05U       /* 65K colours, RGB565 */

#define RAM_COLUMNS     132U        /* ST7735 frame memory, MV = 0 */
#define RAM_ROWS        162U

#define LCD_TIMEOUT_MS  20U         /* one SPI transfer here: at most ~0.5 ms at 18 MHz */
#define FILL_PIXELS     512U        /* fill buffer: 512 pixels = 1 KB, one DMA transfer */
#define DMA_MIN_BYTES   32U         /* shorter pixel runs are sent by polling */
#define WRITE_TIMEOUT_MS 50U        /* longest WriteArea: 128 x 128 pixels = 15 ms at 18 MHz */

/* Pixel pattern for fills, sent again and again by DMA (must be in RAM) */
static uint8_t  fill_buf[FILL_PIXELS * 2U];
static uint16_t fill_color;
static uint8_t  fill_valid;

/* =========================================================================
 *  Pins and low-level transfers
 * ========================================================================= */

static inline void cs_low(const ST7735_HwConfig *c)  { c->csPort->BSRR = 1UL << (c->csPin + 16U); }
static inline void cs_high(const ST7735_HwConfig *c) { c->csPort->BSRR = 1UL << c->csPin; }
static inline void dc_cmd(const ST7735_HwConfig *c)  { c->dcPort->BSRR = 1UL << (c->dcPin + 16U); }
static inline void dc_data(const ST7735_HwConfig *c) { c->dcPort->BSRR = 1UL << c->dcPin; }

static BareM_StatusTypeDef record(ST7735_Driver *lcd, BareM_StatusTypeDef st)
{
    if (st != Bare_OK) {
        lcd->last_error = st;
    }
    return st;
}

/* One complete command: CS frame with the command byte and its parameters.
 * Waits first for a WriteArea still running (it holds CS low). */
static BareM_StatusTypeDef command(ST7735_Driver *lcd, uint8_t cmd, const uint8_t *data, uint32_t n)
{
    const ST7735_HwConfig *c = lcd->config;
    BareM_StatusTypeDef st;

    if (lcd->busy != 0U) {
        st = ST7735_WaitReady(lcd, WRITE_TIMEOUT_MS);
        if (st != Bare_OK) {
            return st;
        }
    }

    cs_low(c);
    dc_cmd(c);
    st = SPI_Transmit(c->spi, &cmd, 1U, LCD_TIMEOUT_MS);
    if ((st == Bare_OK) && (n != 0U)) {
        dc_data(c);
        st = SPI_Transmit(c->spi, data, n, LCD_TIMEOUT_MS);
    }
    cs_high(c);
    return record(lcd, st);
}

/* RAM window in controller coordinates (offsets already added), inclusive */
static BareM_StatusTypeDef ram_window(ST7735_Driver *lcd, uint32_t x0, uint32_t y0,
                                      uint32_t x1, uint32_t y1)
{
    const uint8_t cols[4] = { (uint8_t)(x0 >> 8), (uint8_t)x0, (uint8_t)(x1 >> 8), (uint8_t)x1 };
    const uint8_t rows[4] = { (uint8_t)(y0 >> 8), (uint8_t)y0, (uint8_t)(y1 >> 8), (uint8_t)y1 };

    BareM_StatusTypeDef st = command(lcd, CMD_CASET, cols, 4U);
    if (st == Bare_OK) {
        st = command(lcd, CMD_RASET, rows, 4U);
    }
    return st;
}

/* RAMWR + 'pixels' times the same colour, into the window set just before */
static BareM_StatusTypeDef ram_fill(ST7735_Driver *lcd, uint32_t pixels, uint16_t color)
{
    const ST7735_HwConfig *c = lcd->config;
    const uint8_t cmd = CMD_RAMWR;
    BareM_StatusTypeDef st;

    if ((fill_valid == 0U) || (fill_color != color)) {
        for (uint32_t i = 0U; i < FILL_PIXELS; i++) {
            fill_buf[2U * i]      = (uint8_t)(color >> 8);      /* MSB first */
            fill_buf[2U * i + 1U] = (uint8_t)color;
        }
        fill_color = color;
        fill_valid = 1U;
    }

    cs_low(c);
    dc_cmd(c);
    st = SPI_Transmit(c->spi, &cmd, 1U, LCD_TIMEOUT_MS);
    dc_data(c);

    while ((st == Bare_OK) && (pixels != 0U)) {
        uint32_t n     = (pixels > FILL_PIXELS) ? FILL_PIXELS : pixels;
        uint32_t bytes = 2U * n;

        if (bytes < DMA_MIN_BYTES) {
            st = SPI_Transmit(c->spi, fill_buf, bytes, LCD_TIMEOUT_MS);
        } else {
            st = SPI_Transmit_DMA(c->spi, fill_buf, bytes);
            if (st == Bare_OK) {
                st = SPI_WaitReady(c->spi, LCD_TIMEOUT_MS);
            }
        }
        pixels -= n;
    }

    cs_high(c);
    return record(lcd, st);
}

/* =========================================================================
 *  Public functions
 * ========================================================================= */

BareM_StatusTypeDef ST7735_ApplySettings(ST7735_Driver *lcd)
{
    const uint8_t madctl = lcd->settings.madctl;

    BareM_StatusTypeDef st = command(lcd, CMD_MADCTL, &madctl, 1U);
    if (st == Bare_OK) {
        st = command(lcd, (lcd->settings.invert != 0U) ? CMD_INVON : CMD_INVOFF, NULL, 0U);
    }
    return st;
}

BareM_StatusTypeDef ST7735_Sleep(ST7735_Driver *lcd)
{
    BareM_StatusTypeDef st = ST7735_DisplayOn(lcd, 0U);     /* display off, then sleep in */
    if (st == Bare_OK) {
        st = command(lcd, CMD_SLPIN, NULL, 0U);
    }
    delay_ms(5U);                                           /* SLPIN takes 5 ms */
    return st;
}

BareM_StatusTypeDef ST7735_DisplayOn(ST7735_Driver *lcd, uint32_t on)
{
    return command(lcd, (on != 0U) ? CMD_DISPON : CMD_DISPOFF, NULL, 0U);
}

BareM_StatusTypeDef ST7735_Init(ST7735_Driver *lcd)
{
    const ST7735_HwConfig *c = lcd->config;
    const uint8_t colmod = COLMOD_16BIT;
    BareM_StatusTypeDef st;

    lcd->ready      = 0U;
    lcd->busy       = 0U;
    lcd->last_error = Bare_OK;
    fill_valid      = 0U;

    if (SPI_GetState(c->spi) == SPI_RESET) {
        return record(lcd, Bare_ERROR);             /* SPI_Init() first */
    }

    /* Pins: CS high (deselected), D/C high, RST high, all push-pull outputs */
    cs_high(c);
    gpio_set_mode(c->csPort, c->csPin, GPIO_MODE_OUTPUT);
    dc_data(c);
    gpio_set_mode(c->dcPort, c->dcPin, GPIO_MODE_OUTPUT);

    if (c->rstPort != NULL) {
        /* Hardware reset: low pulse >= 10 us, then 120 ms before any command */
        gpio_high(c->rstPort, c->rstPin);
        gpio_set_mode(c->rstPort, c->rstPin, GPIO_MODE_OUTPUT);
        delay_ms(1U);
        gpio_low(c->rstPort, c->rstPin);
        delay_ms(1U);
        gpio_high(c->rstPort, c->rstPin);
        delay_ms(120U);
    } else {
        st = command(lcd, CMD_SWRESET, NULL, 0U);
        if (st != Bare_OK) {
            return st;
        }
        delay_ms(120U);
    }

    /* Wake up: the booster and the oscillator need 120 ms */
    st = command(lcd, CMD_SLPOUT, NULL, 0U);
    if (st != Bare_OK) {
        return st;
    }
    delay_ms(120U);

    /* 16-bit colour, then orientation / colour order / inversion */
    st = command(lcd, CMD_COLMOD, &colmod, 1U);
    if (st == Bare_OK) { st = ST7735_ApplySettings(lcd); }

    /* Frame memory is random after power-on: clear all of it before display on */
    if (st == Bare_OK) { st = ST7735_FillRam(lcd, ST7735_BLACK); }
    if (st == Bare_OK) { st = command(lcd, CMD_NORON, NULL, 0U); }
    if (st == Bare_OK) { st = ST7735_DisplayOn(lcd, 1U); }
    if (st != Bare_OK) {
        return st;
    }

    lcd->ready = 1U;
    return Bare_OK;
}

BareM_StatusTypeDef ST7735_FillRect(ST7735_Driver *lcd, int32_t x, int32_t y,
                                    int32_t w, int32_t h, uint16_t color)
{
    const int32_t width  = (int32_t)lcd->config->width;
    const int32_t height = (int32_t)lcd->config->height;

    /* Clip to the screen */
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if ((x + w) > width)  { w = width - x; }
    if ((y + h) > height) { h = height - y; }
    if ((w <= 0) || (h <= 0)) {
        return Bare_OK;                             /* nothing visible */
    }

    const uint32_t x0 = (uint32_t)x + lcd->settings.xOffset;
    const uint32_t y0 = (uint32_t)y + lcd->settings.yOffset;

    BareM_StatusTypeDef st = ram_window(lcd, x0, y0, x0 + (uint32_t)w - 1U, y0 + (uint32_t)h - 1U);
    if (st == Bare_OK) {
        st = ram_fill(lcd, (uint32_t)w * (uint32_t)h, color);
    }
    return st;
}

BareM_StatusTypeDef ST7735_FillScreen(ST7735_Driver *lcd, uint16_t color)
{
    return ST7735_FillRect(lcd, 0, 0, (int32_t)lcd->config->width, (int32_t)lcd->config->height, color);
}

BareM_StatusTypeDef ST7735_DrawPixel(ST7735_Driver *lcd, int32_t x, int32_t y, uint16_t color)
{
    return ST7735_FillRect(lcd, x, y, 1, 1, color);
}

BareM_StatusTypeDef ST7735_FillRam(ST7735_Driver *lcd, uint16_t color)
{
    /* MV = 1 exchanges rows and columns of the RAM */
    const uint32_t mv   = (lcd->settings.madctl & ST7735_MADCTL_MV) != 0U;
    const uint32_t cols = mv ? RAM_ROWS : RAM_COLUMNS;
    const uint32_t rows = mv ? RAM_COLUMNS : RAM_ROWS;

    BareM_StatusTypeDef st = ram_window(lcd, 0U, 0U, cols - 1U, rows - 1U);
    if (st == Bare_OK) {
        st = ram_fill(lcd, cols * rows, color);
    }
    return st;
}

/* =========================================================================
 *  Pixel buffer transfer (non-blocking)
 * ========================================================================= */

/* SPI done hook: end of the pixel DMA (or error / abort), in interrupt context */
static void write_done(void *ctx, BareM_StatusTypeDef status)
{
    ST7735_Driver *lcd = (ST7735_Driver *)ctx;

    cs_high(lcd->config);
    if (status != Bare_OK) {
        lcd->last_error = status;
    }
    lcd->busy = 0U;
    ST7735_WriteDoneCallback(lcd);
}

BareM_StatusTypeDef ST7735_WriteArea(ST7735_Driver *lcd, int32_t x, int32_t y,
                                     int32_t w, int32_t h, const uint16_t *pixels)
{
    const ST7735_HwConfig *c = lcd->config;
    const uint8_t cmd = CMD_RAMWR;

    if ((lcd->ready == 0U) || (pixels == NULL) || (((uintptr_t)pixels & 1U) != 0U)
        || (x < 0) || (y < 0) || (w <= 0) || (h <= 0)
        || ((x + w) > (int32_t)c->width) || ((y + h) > (int32_t)c->height)) {
        return record(lcd, Bare_ERROR);
    }
    if (lcd->busy != 0U) {
        return Bare_BUSY;
    }

    const uint32_t x0 = (uint32_t)x + lcd->settings.xOffset;
    const uint32_t y0 = (uint32_t)y + lcd->settings.yOffset;

    BareM_StatusTypeDef st = ram_window(lcd, x0, y0, x0 + (uint32_t)w - 1U, y0 + (uint32_t)h - 1U);
    if (st != Bare_OK) {
        return st;
    }

    /* RAMWR by polling, then the pixels by DMA; CS stays low until write_done() */
    cs_low(c);
    dc_cmd(c);
    st = SPI_Transmit(c->spi, &cmd, 1U, LCD_TIMEOUT_MS);
    if (st == Bare_OK) {
        dc_data(c);
        lcd->busy = 1U;
        SPI_SetDoneHook(c->spi, write_done, lcd);
        st = SPI_Transmit16_DMA(c->spi, pixels, (uint32_t)w * (uint32_t)h);
        if (st != Bare_OK) {
            lcd->busy = 0U;                     /* not started: no hook will come */
        }
    }
    if (st != Bare_OK) {
        cs_high(c);
    }
    return record(lcd, st);
}

uint32_t ST7735_IsBusy(const ST7735_Driver *lcd)
{
    return lcd->busy;
}

BareM_StatusTypeDef ST7735_WaitReady(ST7735_Driver *lcd, uint32_t timeoutMs)
{
    const uint32_t start = tick_ms();

    while (lcd->busy != 0U) {
        if ((tick_ms() - start) >= timeoutMs) {
            SPI_Abort(lcd->config->spi);        /* calls write_done(): CS high, busy = 0 */
            lcd->last_error = Bare_TIMEOUT;
            return Bare_TIMEOUT;
        }
    }
    return Bare_OK;
}

__attribute__((weak)) void ST7735_WriteDoneCallback(ST7735_Driver *lcd) { (void)lcd; }

/* =========================================================================
 *  Display of this board: ER-TFT0.90-1 (ST7735P3, 128 x 128 round, IPS) on SPI1
 * ========================================================================= */

static const ST7735_HwConfig LcdConfig = {
    .spi     = &spi1,
    .csPort  = LCD_CS_PORT,  .csPin  = LCD_CS_PIN,
    .dcPort  = LCD_DC_PORT,  .dcPin  = LCD_DC_PIN,
    .rstPort = LCD_RST_PORT, .rstPin = LCD_RST_PIN,
    .width   = 128U,
    .height  = 128U,
};

/* Settings checked on the board with the step 3a test pattern (2026-12-05) */
ST7735_Driver lcd1 = {
    .config   = &LcdConfig,
    .settings = {
        .madctl  = ST7735_MADCTL_BGR,   /* no mirror, B-G-R colour filter order */
        .invert  = 1U,                  /* IPS panel */
        .xOffset = 2U,                  /* visible 128 x 128 starts at column 2, row 1 */
        .yOffset = 1U,
    },
    .ready    = 0U,
};
