/*
 *  ***  SPI bus - bare-metal driver for STM32C5xx  ---  polling & DMA modes  ***
 *
 *  Plain-C port of the F4 drivers (SPI1.c and spi.cpp/spi.hpp), rebuilt for the
 *  STM32C5 SPI peripheral (TSIZE / CSTART / EOT, separate TXDR and RXDR) and its
 *  LPDMA controller.
 *
 *  Notes and instructions:
 *  - 8-bit frames, master mode, NSS managed by software (CS = plain GPIO).
 *  - The driver never touches CS: pull CS low before a call and high after the
 *    transfer has finished, exactly as with the F4 driver.
 *  - Every wait has a timeout: a driver function can never hang the program.
 *    On a failure, spi->last_error and spi->last_sr (copy of SPI_SR) are kept.
 *  - Sizes are uint32_t: transfers longer than the hardware limit (65 534 frames)
 *    are split internally (polling: no gap; DMA: a gap of a few microseconds
 *    while the interrupt restarts the next chunk, CS stays low).
 *
 *  POLLING functions return when the last bit has left the shift register.
 *  - TransmitReceive() rule (same as the F4 C++ driver):
 *      txSize == rxSize          -> full duplex: rx[i] is received while tx[i] is sent
 *      txSize != rxSize, both >0 -> write then read: tx is sent first (incoming bytes
 *                                   discarded), then rxSize bytes are read with dummy bytes
 *      txSize == 0               -> same as Receive()
 *      rxSize == 0               -> same as Transmit()
 *  - Receive() clocks out spi->dummy_tx (default 0x00) while reading.
 *
 *  DMA functions are NON-BLOCKING (as in the F4 C++ driver): they start the transfer
 *  and return at once. The end is signalled by:
 *    - SPI_GetState() back to SPI_READY, or SPI_WaitReady(spi, timeout), and
 *    - the weak callbacks SPI_TxCpltCallback / SPI_RxCpltCallback / SPI_TxRxCpltCallback,
 *      called from the interrupt AFTER the state is back to READY (so a callback may
 *      raise CS or start the next transfer). SPI_ErrorCallback is called on errors.
 *  - Wait for SPI_READY before pulling CS high or reusing the buffers: the buffers
 *    must stay valid (not a local array of a function that has returned) until then.
 *  - TransmitReceive_DMA(): one size for both buffers (full duplex). For write-then-read,
 *    use Transmit_DMA() followed by Receive_DMA(), keeping CS low in between.
 *  - Transmit_DMA() runs the SPI in transmit-only mode: nothing is received, so no
 *    receive DMA channel is used and there is nothing to drain (unlike the F4).
 *  - A DMA call while a transfer is still running waits up to 10 ms, then returns
 *    Bare_BUSY. Polling calls wait for their own timeout, then return Bare_BUSY.
 *  - Callbacks run in interrupt context: keep them short. Inside a callback, only
 *    start a new DMA transfer or move CS: polling calls and SPI_WaitReady() count
 *    SysTick, which does not advance inside the (higher priority) SPI interrupt.
 *  - Interrupt priority: irqPriority in the instance config (SPI1: 5), same for the
 *    SPI and both LPDMA channels.
 */
#ifndef SPI_H
#define SPI_H

#include <stdint.h>
#include "stm32c5xx.h"
#include "BareM_Def.h"
#include "board.h"

/* Driver state, as in the F4 drivers */
typedef enum {
    SPI_RESET = 0,          /* SPI_Init() not called yet */
    SPI_READY,
    SPI_BUSY_RX,
    SPI_BUSY_TX,
    SPI_BUSY_TX_RX
} SPI_Status;

/* SCK = SPI kernel clock / prescaler. SPI1 kernel clock = PCLK2 = 144 MHz:
 *   DIV_2 = 72 MHz, DIV_4 = 36 MHz, DIV_8 = 18 MHz, DIV_16 = 9 MHz,
 *   DIV_32 = 4.5 MHz, DIV_64 = 2.25 MHz, DIV_128 = 1.125 MHz, DIV_256 = 562.5 kHz */
typedef enum {
    SPI_DIV_2   = (0UL << SPI_CFG1_MBR_Pos),
    SPI_DIV_4   = (1UL << SPI_CFG1_MBR_Pos),
    SPI_DIV_8   = (2UL << SPI_CFG1_MBR_Pos),
    SPI_DIV_16  = (3UL << SPI_CFG1_MBR_Pos),
    SPI_DIV_32  = (4UL << SPI_CFG1_MBR_Pos),
    SPI_DIV_64  = (5UL << SPI_CFG1_MBR_Pos),
    SPI_DIV_128 = (6UL << SPI_CFG1_MBR_Pos),
    SPI_DIV_256 = (7UL << SPI_CFG1_MBR_Pos)
} SPI_BaudRatePrescaler;

/* Clock polarity / phase */
typedef enum {
    SPI_MODE_0 = 0U,        /* CPOL 0, CPHA 0: idle low,  data sampled on rising edge  */
    SPI_MODE_1,             /* CPOL 0, CPHA 1: idle low,  data sampled on falling edge */
    SPI_MODE_2,             /* CPOL 1, CPHA 0: idle high, data sampled on falling edge */
    SPI_MODE_3              /* CPOL 1, CPHA 1: idle high, data sampled on rising edge  */
} SPI_Mode;

typedef void (*SPI_LowLevelInitFn)(void);

/* One-shot completion hook, for drivers built on top of this one (see SPI_SetDoneHook) */
typedef void (*SPI_DoneHook)(void *ctx, BareM_StatusTypeDef status);

/* Hardware description of one SPI instance (fixed, lives in flash) */
typedef struct {
    SPI_TypeDef          *spi;              /* SPI1, SPI2 or SPI3 */
    SPI_Mode              mode;
    SPI_LowLevelInitFn    lowLevelInit;     /* clocks (SPI, GPIO, LPDMA), pins, CS pins */
    IRQn_Type             spiIrq;           /* SPIx_IRQn */
    DMA_Channel_TypeDef  *dmaTx;            /* LPDMA channel for TX, e.g. LPDMA1_CH0 */
    uint32_t              dmaTxRequest;     /* LPDMA request number of SPIx_TX */
    IRQn_Type             dmaTxIrq;
    DMA_Channel_TypeDef  *dmaRx;            /* LPDMA channel for RX, e.g. LPDMA1_CH1 */
    uint32_t              dmaRxRequest;     /* LPDMA request number of SPIx_RX */
    IRQn_Type             dmaRxIrq;
    uint32_t              irqPriority;      /* NVIC priority of the three interrupts */
} SPI_HwConfig;

/* One driver instance per SPI peripheral */
typedef struct {
    const SPI_HwConfig            *config;
    volatile SPI_Status            state;
    uint8_t                        dummy_tx;    /* byte sent while receiving */
    volatile BareM_StatusTypeDef   last_error;  /* last failure (Bare_OK if none yet) */
    volatile uint32_t              last_sr;     /* SPI_SR captured at that failure */

    /* DMA transfer in progress (used by the interrupt handlers) */
    const uint8_t * volatile       dmaTxPtr;    /* next byte to send (NULL = dummy) */
    uint8_t * volatile             dmaRxPtr;    /* next byte to receive into */
    volatile uint32_t              dmaRemaining;    /* frames still to transfer */
    volatile uint32_t              dmaChunk;        /* frames of the chunk on the wire */
    volatile uint8_t               dmaFrameBytes;   /* 1 = 8-bit frames, 2 = 16-bit frames */

    SPI_DoneHook volatile          nextHook;        /* set by SPI_SetDoneHook, for the next DMA call */
    void * volatile                nextCtx;
    SPI_DoneHook volatile          doneHook;        /* hook of the DMA transfer in progress */
    void * volatile                doneCtx;
} SPI_Driver;

/* ---- Setup and state ------------------------------------------------------ */

BareM_StatusTypeDef SPI_Init(SPI_Driver *spi, SPI_BaudRatePrescaler prescaler);
BareM_StatusTypeDef SPI_SetPrescaler(SPI_Driver *spi, SPI_BaudRatePrescaler prescaler);
SPI_Status          SPI_GetState(const SPI_Driver *spi);

/* Wait until the driver is READY. On timeout the running transfer is aborted,
 * last_error = Bare_TIMEOUT, and Bare_TIMEOUT is returned. */
BareM_StatusTypeDef SPI_WaitReady(SPI_Driver *spi, uint32_t timeoutMs);

/* Stop any transfer at once (DMA channels and SPI), back to READY.
 * No weak callback; a pending done hook is called with Bare_ERROR. */
void                SPI_Abort(SPI_Driver *spi);

/* ---- Polling mode: block until the last bit has left the shift register --- */

BareM_StatusTypeDef SPI_Transmit(SPI_Driver *spi, const uint8_t *txData, uint32_t size, uint32_t timeoutMs);
BareM_StatusTypeDef SPI_Receive(SPI_Driver *spi, uint8_t *rxData, uint32_t size, uint32_t timeoutMs);
BareM_StatusTypeDef SPI_TransmitReceive(SPI_Driver *spi,
                                        const uint8_t *txData, uint32_t txSize,
                                        uint8_t *rxData, uint32_t rxSize,
                                        uint32_t timeoutMs);

/* ---- DMA mode: non-blocking ------------------------------------------------ */

BareM_StatusTypeDef SPI_Transmit_DMA(SPI_Driver *spi, const uint8_t *txData, uint32_t size);
BareM_StatusTypeDef SPI_Receive_DMA(SPI_Driver *spi, uint8_t *rxData, uint32_t size);
BareM_StatusTypeDef SPI_TransmitReceive_DMA(SPI_Driver *spi, const uint8_t *txData,
                                            uint8_t *rxData, uint32_t size);

/* Transmit 'count' 16-bit values as 16-bit frames, high byte first on the wire.
 * Same as Transmit_DMA otherwise (non-blocking, SPI_TxCpltCallback at the end).
 * Typical use: RGB565 pixels from a uint16_t buffer (LVGL) to a display, with no
 * byte swapping. txData must be 2-byte aligned. The SPI is back to 8-bit frames
 * after the transfer. */
BareM_StatusTypeDef SPI_Transmit16_DMA(SPI_Driver *spi, const uint16_t *txData, uint32_t count);

/* One-shot hook for the NEXT DMA call on this SPI: called once from the interrupt,
 * after the state is READY and before the weak callback, with Bare_OK at the end of
 * the transfer, or Bare_ERROR on an error or SPI_Abort(). It is used by drivers
 * built on this one (the display driver raises its CS with it), so the weak
 * callbacks stay free for the application.
 * Set it just before the DMA call; that call consumes it even if it fails. */
void SPI_SetDoneHook(SPI_Driver *spi, SPI_DoneHook hook, void *ctx);

/* Weak callbacks: define a function with the same name in your code to use one.
 * Use 'spi' to tell instances apart (spi == &spi1 ...). */
void SPI_TxCpltCallback(SPI_Driver *spi);
void SPI_RxCpltCallback(SPI_Driver *spi);
void SPI_TxRxCpltCallback(SPI_Driver *spi);
void SPI_ErrorCallback(SPI_Driver *spi);

/* Interrupt service, called from the vector handlers at the end of spi.c */
void SPI_IRQHandler(SPI_Driver *spi);
void SPI_DMA_TX_IRQHandler(SPI_Driver *spi);
void SPI_DMA_RX_IRQHandler(SPI_Driver *spi);

/* ---- Instances (defined at the end of spi.c) ------------------------------ */

extern SPI_Driver spi1;     /* SPI1: PA5 = SCK, PA7 = MOSI, no MISO on this board,
                               LPDMA1 channel 0 = TX, channel 1 = RX */

/* Chip selects on SPI1 (pins from board.h). CS1 = display. */
static inline void SPI1_CS1_Low(void)  { LCD_CS_PORT->BSRR = 1UL << (LCD_CS_PIN + 16U); }
static inline void SPI1_CS1_High(void) { LCD_CS_PORT->BSRR = 1UL << LCD_CS_PIN; }

#endif /* SPI_H */
