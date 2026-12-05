/*
 *  ***  SPI bus - bare-metal driver for STM32C5xx  ---  polling & DMA modes  ***
 *
 *  How a transfer works on the STM32C5 SPI (sequence taken from ST's own C5 drivers):
 *
 *    SPE = 0  ->  COMM (direction), TSIZE (number of frames), DMA enables may be written
 *    SPE = 1  ->  CSTART = 1  ->  feed TXDR when TXP = 1 / read RXDR when RXP = 1
 *    EOT = 1  ->  TSIZE frames are on the wire, last bit included
 *    clear flags, SPE = 0  ->  ready for the next transfer
 *
 *  AFCNTR keeps SCK and MOSI driven at their idle level while SPE = 0, so the lines
 *  never float between two transfers (for example between a command and its data).
 *
 *  Data registers are always accessed 8 bits wide (CPU and DMA): a 16- or 32-bit
 *  access to TXDR would push 2 or 4 frames at once (data packing).
 *
 *  DMA (LPDMA), same order as ST's C5 driver:
 *    start RX channel -> start TX channel -> TSIZE -> RXDMAEN -> TXDMAEN -> SPE -> CSTART
 *  End of a DMA transfer (as ST's C5 HAL):
 *    - transmit only : TX channel "transfer complete" (last byte handed to the SPI)
 *                      enables the SPI EOT interrupt; EOT = last bit on the wire.
 *    - with receive  : RX channel "transfer complete" (last byte is in RAM) enables
 *                      the SPI EOT interrupt. Closing on EOT alone could cut off the
 *                      last received byte still in the RX FIFO.
 *    EOTIE is never set at start: it also fires on TXC, which can be 1 before CSTART.
 *    EOT interrupt: close the SPI, start the next chunk if any, else READY + callback.
 */
#include <stddef.h>
#include "spi.h"
#include "clock.h"          /* tick_ms() for timeouts */
#include "gpio.h"

#define SPI_GET_TICK()          tick_ms()

#define SPI_MAX_CHUNK           0xFFFEUL    /* TSIZE is 16 bits; ST keeps it below 0xFFFF.
                                               Also below the 65 535-byte LPDMA block limit. */
#define SPI_RX_WINDOW           4UL         /* polling: max frames sent ahead of those read */
#define SPI_DMA_BUSY_WAIT_MS    10U         /* DMA call while busy: wait this long, then BUSY */
#define DMA_SUSPEND_LOOPS       20000UL     /* bounded wait for a channel to suspend (~1 ms) */

#define SPI_COMM_FULL_DUPLEX    0UL
#define SPI_COMM_SIMPLEX_TX     SPI_CFG2_COMM_0

#define SPI_IFCR_ALL            (SPI_IFCR_EOTC | SPI_IFCR_TXTFC | SPI_IFCR_UDRC | SPI_IFCR_OVRC \
                                 | SPI_IFCR_CRCEC | SPI_IFCR_TIFREC | SPI_IFCR_MODFC | SPI_IFCR_SUSPC)
#define SPI_SR_ERRORS           (SPI_SR_OVR | SPI_SR_UDR | SPI_SR_MODF | SPI_SR_TIFRE)

#define DMA_FLAGS_ALL           (DMA_CFCR_TCF | DMA_CFCR_HTF | DMA_CFCR_DTEF | DMA_CFCR_ULEF \
                                 | DMA_CFCR_USEF | DMA_CFCR_SUSPF | DMA_CFCR_TOF)
#define DMA_FLAGS_ERRORS        (DMA_CSR_DTEF | DMA_CSR_ULEF | DMA_CSR_USEF)
#define DMA_IT_ERRORS           (DMA_CCR_DTEIE | DMA_CCR_ULEIE | DMA_CCR_USEIE)

/* =========================================================================
 *  Low-level helpers
 * ========================================================================= */

static inline void put8(SPI_TypeDef *s, uint8_t b)
{
    *((volatile uint8_t *)(uintptr_t)&s->TXDR) = b;
}

static inline uint8_t get8(SPI_TypeDef *s)
{
    return *((volatile const uint8_t *)(uintptr_t)&s->RXDR);
}

static inline uint32_t timed_out(uint32_t start, uint32_t timeoutMs)
{
    return (SPI_GET_TICK() - start) >= timeoutMs;       /* wrap-around safe */
}

/* Direction for the next transfer (SPE must be 0). Written only when it changes. */
static inline void set_comm(SPI_TypeDef *s, uint32_t comm)
{
    uint32_t cfg2 = s->CFG2;
    if ((cfg2 & SPI_CFG2_COMM) != comm) {
        s->CFG2 = (cfg2 & ~SPI_CFG2_COMM) | comm;
    }
}

static inline void set_tsize(SPI_TypeDef *s, uint32_t frames)
{
    s->CR2 = (s->CR2 & ~SPI_CR2_TSIZE) | (frames << SPI_CR2_TSIZE_Pos);
}

static inline void start_transfer(SPI_TypeDef *s, uint32_t frames)
{
    set_tsize(s, frames);
    s->CR1 |= SPI_CR1_SPE;
    s->CR1 |= SPI_CR1_CSTART;
}

#define CFG1_FRAMES_8   ((7UL << SPI_CFG1_DSIZE_Pos) | (7UL << SPI_CFG1_CRCSIZE_Pos))
#define CFG1_FRAMES_16  ((15UL << SPI_CFG1_DSIZE_Pos) | (15UL << SPI_CFG1_CRCSIZE_Pos))

/* End of a transfer: clear flags, disable SPI, then (SPE = 0) DMA requests off,
 * frames back to 8 bits (after SPI_Transmit16_DMA), interrupts off */
static inline void close_transfer(SPI_TypeDef *s)
{
    s->IFCR = SPI_IFCR_ALL;             /* EOT, TXTF, SUSP... cleared before disabling */
    s->CR1 &= ~SPI_CR1_SPE;
    s->CFG1 = (s->CFG1 & ~(SPI_CFG1_TXDMAEN | SPI_CFG1_RXDMAEN | SPI_CFG1_DSIZE | SPI_CFG1_CRCSIZE))
            | CFG1_FRAMES_8;
    s->IER  = 0U;
}

/* Take the one-shot done hook (NULL if none) */
static SPI_DoneHook take_hook(SPI_Driver *spi, void **ctx)
{
    SPI_DoneHook hook = spi->doneHook;
    *ctx = spi->doneCtx;
    spi->doneHook = NULL;
    return hook;
}

static void call_hook(SPI_Driver *spi, BareM_StatusTypeDef status)
{
    void *ctx;
    SPI_DoneHook hook = take_hook(spi, &ctx);
    if (hook != NULL) {
        hook(ctx, status);
    }
}

/* Wait until the last frame of the current TSIZE session is on the wire */
static inline uint32_t wait_eot(SPI_TypeDef *s, uint32_t start, uint32_t timeoutMs)
{
    while ((s->SR & SPI_SR_EOT) == 0U) {
        if (timed_out(start, timeoutMs)) {
            return 0U;
        }
    }
    return 1U;
}

/* READY -> busy, atomically (safe against the DMA interrupts) */
static uint32_t try_acquire(SPI_Driver *spi, SPI_Status busy)
{
    uint32_t primask = __get_PRIMASK();
    uint32_t ok = 0U;

    __disable_irq();
    if (spi->state == SPI_READY) {
        spi->state = busy;
        ok = 1U;
    }
    __set_PRIMASK(primask);
    return ok;
}

/* Take the bus: wait (with timeout) for a previous transfer, then mark busy */
static BareM_StatusTypeDef acquire(SPI_Driver *spi, SPI_Status busy, uint32_t start, uint32_t timeoutMs)
{
    if (spi->state == SPI_RESET) {
        return Bare_ERROR;
    }
    while (try_acquire(spi, busy) == 0U) {
        if (timed_out(start, timeoutMs)) {
            return Bare_BUSY;
        }
    }
    return Bare_OK;
}

/* Polling abort after an error: keep a copy of SR, stop the SPI, back to READY */
static BareM_StatusTypeDef fail(SPI_Driver *spi, BareM_StatusTypeDef status)
{
    SPI_TypeDef *s = spi->config->spi;
    spi->last_sr    = s->SR;
    spi->last_error = status;
    close_transfer(s);
    spi->state = SPI_READY;
    return status;
}

/* =========================================================================
 *  LPDMA channel helpers
 * ========================================================================= */

/* Stop a channel whatever its state (ST's sequence: suspend, wait, reset) */
static void dma_channel_stop(DMA_Channel_TypeDef *ch)
{
    if ((ch->CSR & DMA_CSR_IDLEF) == 0U) {
        ch->CCR |= DMA_CCR_SUSP;
        for (uint32_t i = 0U; (i < DMA_SUSPEND_LOOPS) && ((ch->CSR & (DMA_CSR_SUSPF | DMA_CSR_IDLEF)) == 0U); i++) {
        }
    }
    ch->CCR = (ch->CCR & ~(DMA_CCR_EN | DMA_CCR_SUSP)) | DMA_CCR_RESET;
    ch->CFCR = DMA_FLAGS_ALL;
}

/* Fixed part of a channel: peripheral request, priority, single block */
static void dma_channel_init(DMA_Channel_TypeDef *ch, uint32_t request, uint32_t prio)
{
    dma_channel_stop(ch);
    ch->CTR2 = (request << DMA_CTR2_REQSEL_Pos);    /* HW request, single/burst, TC at block end */
    ch->CTR1 = 0U;                                  /* byte to byte, no increment (set per transfer) */
    ch->CLLR = 0U;                                  /* no linked list: one block */
    ch->CCR  = prio;
}

/* Start one block on an idle channel (order of ST's DMA_StartDirectXfer) */
static void dma_channel_start(DMA_Channel_TypeDef *ch, uint32_t ctr1,
                              uint32_t src, uint32_t dst, uint32_t bytes, uint32_t ie)
{
    ch->CTR1 = ctr1;
    ch->CSAR = src;
    ch->CDAR = dst;
    ch->CBR1 = (ch->CBR1 & ~DMA_CBR1_BNDT) | (bytes << DMA_CBR1_BNDT_Pos);
    ch->CFCR = DMA_FLAGS_ALL;
    ch->CCR  = (ch->CCR & DMA_CCR_PRIO) | ie;       /* interrupts, not suspended, not enabled */
    ch->CCR |= DMA_CCR_EN;
}

/* =========================================================================
 *  DMA transfer engine
 * ========================================================================= */

/* Put one chunk on the wire. State, pointers and dmaRemaining are already set. SPE = 0. */
static void dma_start_chunk(SPI_Driver *spi)
{
    const SPI_HwConfig *cfg = spi->config;
    SPI_TypeDef        *s   = cfg->spi;
    const uint32_t fb       = spi->dmaFrameBytes;           /* 1 or 2 (transmit only) */
    const uint32_t maxChunk = SPI_MAX_CHUNK / fb;           /* LPDMA block <= 65 535 bytes */
    uint32_t chunk = (spi->dmaRemaining > maxChunk) ? maxChunk : spi->dmaRemaining;
    uint32_t txdr  = (uint32_t)(uintptr_t)&s->TXDR;
    uint32_t rxdr  = (uint32_t)(uintptr_t)&s->RXDR;

    spi->dmaChunk = chunk;

    if (spi->state == SPI_BUSY_TX) {
        /* Transmit only: TX channel memory -> TXDR (its TC enables the SPI EOT interrupt).
         * 16-bit frames: DSIZE = 16 bits and half-word DMA accesses, so one access = one
         * frame, sent MSB first. close_transfer() puts the 8-bit frames back. */
        uint32_t ctr1 = DMA_CTR1_SINC;
        if (fb == 2U) {
            s->CFG1 = (s->CFG1 & ~(SPI_CFG1_DSIZE | SPI_CFG1_CRCSIZE)) | CFG1_FRAMES_16;
            ctr1 |= DMA_CTR1_SDW_LOG2_0 | DMA_CTR1_DDW_LOG2_0;
        }
        set_comm(s, SPI_COMM_SIMPLEX_TX);
        dma_channel_start(cfg->dmaTx, ctr1,
                          (uint32_t)(uintptr_t)spi->dmaTxPtr, txdr, chunk * fb,
                          DMA_CCR_TCIE | DMA_IT_ERRORS);
        set_tsize(s, chunk);
        s->CFG1 |= SPI_CFG1_TXDMAEN;
        s->IER   = SPI_IER_UDRIE | SPI_IER_TIFREIE | SPI_IER_MODFIE;
    } else {
        /* Full duplex: RX channel RXDR -> memory (its TC ends the transfer),
         * TX channel memory or fixed dummy byte -> TXDR */
        set_comm(s, SPI_COMM_FULL_DUPLEX);
        dma_channel_start(cfg->dmaRx, DMA_CTR1_DINC,
                          rxdr, (uint32_t)(uintptr_t)spi->dmaRxPtr, chunk,
                          DMA_CCR_TCIE | DMA_IT_ERRORS);
        if (spi->dmaTxPtr != NULL) {
            dma_channel_start(cfg->dmaTx, DMA_CTR1_SINC,
                              (uint32_t)(uintptr_t)spi->dmaTxPtr, txdr, chunk, DMA_IT_ERRORS);
        } else {
            dma_channel_start(cfg->dmaTx, 0U,       /* source not incremented: same dummy byte */
                              (uint32_t)(uintptr_t)&spi->dummy_tx, txdr, chunk, DMA_IT_ERRORS);
        }
        set_tsize(s, chunk);
        s->CFG1 |= SPI_CFG1_RXDMAEN;
        s->CFG1 |= SPI_CFG1_TXDMAEN;
        s->IER   = SPI_IER_OVRIE | SPI_IER_TIFREIE | SPI_IER_MODFIE;   /* EOTIE: by RX channel TC */
    }

    s->CR1 |= SPI_CR1_SPE;
    s->CR1 |= SPI_CR1_CSTART;
}

/* Stop everything after an error or an abort; returns the SR copy */
static uint32_t dma_stop_all(SPI_Driver *spi)
{
    const SPI_HwConfig *cfg = spi->config;
    uint32_t sr = cfg->spi->SR;

    dma_channel_stop(cfg->dmaTx);
    dma_channel_stop(cfg->dmaRx);
    close_transfer(cfg->spi);
    spi->dmaRemaining = 0U;
    return sr;
}

/* Error during a DMA transfer (called from an interrupt) */
static void dma_fail(SPI_Driver *spi, BareM_StatusTypeDef status)
{
    spi->last_sr    = dma_stop_all(spi);
    spi->last_error = status;
    spi->state      = SPI_READY;
    call_hook(spi, status);
    SPI_ErrorCallback(spi);
}

/* A DMA call refused before starting: its done hook is dropped, not kept for later */
static BareM_StatusTypeDef dma_refuse(SPI_Driver *spi, BareM_StatusTypeDef status)
{
    spi->nextHook = NULL;
    return status;
}

/* Common start of the DMA functions. 'size' in frames, frameBytes = 1 or 2. */
static BareM_StatusTypeDef dma_begin(SPI_Driver *spi, SPI_Status busy,
                                     const uint8_t *tx, uint8_t *rx, uint32_t size,
                                     uint8_t frameBytes)
{
    if (spi->state == SPI_RESET) {
        return dma_refuse(spi, Bare_ERROR);
    }
    const uint32_t start = SPI_GET_TICK();
    while (try_acquire(spi, busy) == 0U) {
        if (timed_out(start, SPI_DMA_BUSY_WAIT_MS)) {
            return dma_refuse(spi, Bare_BUSY);
        }
    }

    spi->doneHook      = spi->nextHook;     /* the hook now belongs to this transfer */
    spi->doneCtx       = spi->nextCtx;
    spi->nextHook      = NULL;
    spi->dmaTxPtr      = tx;
    spi->dmaRxPtr      = rx;
    spi->dmaRemaining  = size;
    spi->dmaFrameBytes = frameBytes;
    dma_start_chunk(spi);
    return Bare_OK;
}

/* =========================================================================
 *  Full-duplex polling engine (Receive and TransmitReceive)
 *
 *  Sends 'total' frames: tx[0..txSize-1] first, then dummy bytes.
 *  Received frame number i is stored in rx[i - skip] when skip <= i < skip + rxSize,
 *  otherwise discarded. At most SPI_RX_WINDOW frames are sent ahead of the frames
 *  read back, so the receive FIFO can never overflow, even if an interrupt delays
 *  this loop for a long time (the clock simply pauses).
 * ========================================================================= */
static BareM_StatusTypeDef full_duplex(SPI_Driver *spi,
                                       const uint8_t *tx, uint32_t txSize,
                                       uint8_t *rx, uint32_t rxSize,
                                       uint32_t skip, uint32_t total,
                                       uint32_t start, uint32_t timeoutMs)
{
    SPI_TypeDef  *s     = spi->config->spi;
    const uint8_t dummy = spi->dummy_tx;
    uint32_t      txIdx = 0U;               /* frames sent so far (whole call) */
    uint32_t      rxIdx = 0U;               /* frames read so far (whole call) */

    set_comm(s, SPI_COMM_FULL_DUPLEX);

    while (rxIdx < total) {
        uint32_t chunk    = ((total - rxIdx) > SPI_MAX_CHUNK) ? SPI_MAX_CHUNK : (total - rxIdx);
        uint32_t chunkEnd = rxIdx + chunk;

        start_transfer(s, chunk);

        while (rxIdx < chunkEnd) {
            uint32_t sr = s->SR;

            if ((txIdx < chunkEnd) && ((txIdx - rxIdx) < SPI_RX_WINDOW) && ((sr & SPI_SR_TXP) != 0U)) {
                put8(s, (txIdx < txSize) ? tx[txIdx] : dummy);
                txIdx++;
            }

            if ((sr & SPI_SR_RXP) != 0U) {
                uint8_t  b = get8(s);
                uint32_t k = rxIdx - skip;          /* wraps to a huge value while rxIdx < skip */
                if ((rxIdx >= skip) && (k < rxSize)) {
                    rx[k] = b;
                }
                rxIdx++;
            } else if (timed_out(start, timeoutMs)) {
                return fail(spi, Bare_TIMEOUT);
            }
        }

        if (wait_eot(s, start, timeoutMs) == 0U) {
            return fail(spi, Bare_TIMEOUT);
        }
        close_transfer(s);
    }

    spi->state = SPI_READY;
    return Bare_OK;
}

/* =========================================================================
 *  Setup and state
 * ========================================================================= */

BareM_StatusTypeDef SPI_Init(SPI_Driver *spi, SPI_BaudRatePrescaler prescaler)
{
    const SPI_HwConfig *cfg = spi->config;
    SPI_TypeDef        *s   = cfg->spi;

    if (cfg->lowLevelInit != NULL) {
        cfg->lowLevelInit();                    /* clocks, pins, CS high */
    }

    /* Stop everything, clear flags (registers below may only change with SPE = 0) */
    s->CR1  = 0U;
    s->IER  = 0U;
    s->IFCR = SPI_IFCR_ALL;

    /* Internal NSS high before configuring as master: no mode fault (as ST's LL does) */
    s->CR1 = SPI_CR1_SSI;

    /* CFG1: 8-bit frames, 1-frame FIFO packets, baud rate, no CRC, no DMA.
     * CRCSIZE must equal (or be a multiple of) the data size even with CRC off:
     * it is set to 8 bits, its reset value. */
    s->CFG1 = (s->CFG1 & ~(SPI_CFG1_DSIZE | SPI_CFG1_FTHLV | SPI_CFG1_CRCSIZE | SPI_CFG1_CRCEN
                          | SPI_CFG1_TXDMAEN | SPI_CFG1_RXDMAEN | SPI_CFG1_MBR | SPI_CFG1_BPASS))
            | (7UL << SPI_CFG1_DSIZE_Pos)
            | (7UL << SPI_CFG1_CRCSIZE_Pos)
            | (uint32_t)prescaler;

    /* CFG2: master, software NSS, Motorola, MSB first, full duplex, pins kept driven */
    uint32_t cfg2 = s->CFG2 & ~(SPI_CFG2_AFCNTR | SPI_CFG2_SSOM | SPI_CFG2_SSOE | SPI_CFG2_SSIOP
                                | SPI_CFG2_SSM | SPI_CFG2_CPOL | SPI_CFG2_CPHA | SPI_CFG2_LSBFRST
                                | SPI_CFG2_MASTER | SPI_CFG2_SP | SPI_CFG2_COMM | SPI_CFG2_IOSWP
                                | SPI_CFG2_MIDI | SPI_CFG2_MSSI);
    cfg2 |= SPI_CFG2_MASTER | SPI_CFG2_SSM | SPI_CFG2_AFCNTR;
    if (((uint32_t)cfg->mode & 2U) != 0U) { cfg2 |= SPI_CFG2_CPOL; }
    if (((uint32_t)cfg->mode & 1U) != 0U) { cfg2 |= SPI_CFG2_CPHA; }
    s->CFG2 = cfg2;

    /* DMA channels: RX at high priority so the receive FIFO never overflows */
    dma_channel_init(cfg->dmaTx, cfg->dmaTxRequest, DMA_CCR_PRIO_1);   /* low prio, high weight */
    dma_channel_init(cfg->dmaRx, cfg->dmaRxRequest, DMA_CCR_PRIO);     /* high priority */

    NVIC_SetPriority(cfg->spiIrq,   cfg->irqPriority);
    NVIC_SetPriority(cfg->dmaTxIrq, cfg->irqPriority);
    NVIC_SetPriority(cfg->dmaRxIrq, cfg->irqPriority);
    NVIC_ClearPendingIRQ(cfg->spiIrq);
    NVIC_ClearPendingIRQ(cfg->dmaTxIrq);
    NVIC_ClearPendingIRQ(cfg->dmaRxIrq);
    NVIC_EnableIRQ(cfg->spiIrq);
    NVIC_EnableIRQ(cfg->dmaTxIrq);
    NVIC_EnableIRQ(cfg->dmaRxIrq);

    spi->dmaTxPtr     = NULL;
    spi->dmaRxPtr     = NULL;
    spi->dmaRemaining  = 0U;
    spi->dmaChunk      = 0U;
    spi->dmaFrameBytes = 1U;
    spi->nextHook      = NULL;
    spi->doneHook      = NULL;
    spi->last_error    = Bare_OK;
    spi->last_sr       = 0U;
    spi->state         = SPI_READY;
    return Bare_OK;
}

BareM_StatusTypeDef SPI_SetPrescaler(SPI_Driver *spi, SPI_BaudRatePrescaler prescaler)
{
    if (spi->state != SPI_READY) {
        return (spi->state == SPI_RESET) ? Bare_ERROR : Bare_BUSY;
    }
    SPI_TypeDef *s = spi->config->spi;                  /* SPE is 0 between transfers */
    s->CFG1 = (s->CFG1 & ~(SPI_CFG1_MBR | SPI_CFG1_BPASS)) | (uint32_t)prescaler;
    return Bare_OK;
}

SPI_Status SPI_GetState(const SPI_Driver *spi)
{
    return spi->state;
}

void SPI_Abort(SPI_Driver *spi)
{
    if (spi->state == SPI_RESET) {
        return;
    }
    uint32_t primask = __get_PRIMASK();
    __disable_irq();                        /* no SPI/DMA interrupt in the middle */
    (void)dma_stop_all(spi);
    NVIC_ClearPendingIRQ(spi->config->spiIrq);      /* nothing left over for the next transfer */
    NVIC_ClearPendingIRQ(spi->config->dmaTxIrq);
    NVIC_ClearPendingIRQ(spi->config->dmaRxIrq);
    spi->state = SPI_READY;
    void *ctx;
    SPI_DoneHook hook = take_hook(spi, &ctx);
    __set_PRIMASK(primask);

    if (hook != NULL) {
        hook(ctx, Bare_ERROR);              /* the upper driver must release its CS */
    }
}

BareM_StatusTypeDef SPI_WaitReady(SPI_Driver *spi, uint32_t timeoutMs)
{
    if (spi->state == SPI_RESET) {
        return Bare_ERROR;
    }
    const uint32_t start = SPI_GET_TICK();
    while (spi->state != SPI_READY) {
        if (timed_out(start, timeoutMs)) {
            spi->last_sr    = spi->config->spi->SR;
            spi->last_error = Bare_TIMEOUT;
            SPI_Abort(spi);
            return Bare_TIMEOUT;
        }
    }
    return Bare_OK;
}

/* =========================================================================
 *  Polling mode
 * ========================================================================= */

BareM_StatusTypeDef SPI_Transmit(SPI_Driver *spi, const uint8_t *txData, uint32_t size, uint32_t timeoutMs)
{
    if ((txData == NULL) || (size == 0U)) {
        return Bare_ERROR;
    }

    const uint32_t start = SPI_GET_TICK();
    BareM_StatusTypeDef st = acquire(spi, SPI_BUSY_TX, start, timeoutMs);
    if (st != Bare_OK) {
        return st;
    }

    SPI_TypeDef *s = spi->config->spi;
    set_comm(s, SPI_COMM_SIMPLEX_TX);           /* transmit only: nothing to read back */

    while (size != 0U) {
        uint32_t chunk = (size > SPI_MAX_CHUNK) ? SPI_MAX_CHUNK : size;

        start_transfer(s, chunk);

        for (uint32_t i = 0U; i < chunk; ) {
            if ((s->SR & SPI_SR_TXP) != 0U) {
                put8(s, *txData++);
                i++;
            } else if (timed_out(start, timeoutMs)) {
                return fail(spi, Bare_TIMEOUT);
            }
        }

        if (wait_eot(s, start, timeoutMs) == 0U) {
            return fail(spi, Bare_TIMEOUT);
        }
        close_transfer(s);
        size -= chunk;
    }

    spi->state = SPI_READY;
    return Bare_OK;
}

BareM_StatusTypeDef SPI_Receive(SPI_Driver *spi, uint8_t *rxData, uint32_t size, uint32_t timeoutMs)
{
    if ((rxData == NULL) || (size == 0U)) {
        return Bare_ERROR;
    }

    const uint32_t start = SPI_GET_TICK();
    BareM_StatusTypeDef st = acquire(spi, SPI_BUSY_RX, start, timeoutMs);
    if (st != Bare_OK) {
        return st;
    }

    return full_duplex(spi, NULL, 0U, rxData, size, 0U, size, start, timeoutMs);
}

BareM_StatusTypeDef SPI_TransmitReceive(SPI_Driver *spi,
                                        const uint8_t *txData, uint32_t txSize,
                                        uint8_t *rxData, uint32_t rxSize,
                                        uint32_t timeoutMs)
{
    if (((txSize == 0U) && (rxSize == 0U))
        || ((txSize != 0U) && (txData == NULL))
        || ((rxSize != 0U) && (rxData == NULL))) {
        return Bare_ERROR;
    }

    if (rxSize == 0U) {
        return SPI_Transmit(spi, txData, txSize, timeoutMs);
    }
    if (txSize == 0U) {
        return SPI_Receive(spi, rxData, rxSize, timeoutMs);
    }

    uint32_t total;
    uint32_t skip;
    if (txSize == rxSize) {             /* full duplex */
        total = txSize;
        skip  = 0U;
    } else {                            /* write, then read */
        total = txSize + rxSize;
        skip  = txSize;
    }

    const uint32_t start = SPI_GET_TICK();
    BareM_StatusTypeDef st = acquire(spi, SPI_BUSY_TX_RX, start, timeoutMs);
    if (st != Bare_OK) {
        return st;
    }

    return full_duplex(spi, txData, txSize, rxData, rxSize, skip, total, start, timeoutMs);
}

/* =========================================================================
 *  DMA mode (non-blocking)
 * ========================================================================= */

void SPI_SetDoneHook(SPI_Driver *spi, SPI_DoneHook hook, void *ctx)
{
    spi->nextCtx  = ctx;
    spi->nextHook = hook;
}

BareM_StatusTypeDef SPI_Transmit_DMA(SPI_Driver *spi, const uint8_t *txData, uint32_t size)
{
    if ((txData == NULL) || (size == 0U)) {
        return dma_refuse(spi, Bare_ERROR);
    }
    return dma_begin(spi, SPI_BUSY_TX, txData, NULL, size, 1U);
}

BareM_StatusTypeDef SPI_Transmit16_DMA(SPI_Driver *spi, const uint16_t *txData, uint32_t count)
{
    if ((txData == NULL) || (count == 0U) || (((uintptr_t)txData & 1U) != 0U)) {
        return dma_refuse(spi, Bare_ERROR);             /* half-word DMA needs 2-byte alignment */
    }
    return dma_begin(spi, SPI_BUSY_TX, (const uint8_t *)txData, NULL, count, 2U);
}

BareM_StatusTypeDef SPI_Receive_DMA(SPI_Driver *spi, uint8_t *rxData, uint32_t size)
{
    if ((rxData == NULL) || (size == 0U)) {
        return dma_refuse(spi, Bare_ERROR);
    }
    return dma_begin(spi, SPI_BUSY_RX, NULL, rxData, size, 1U);    /* NULL tx = dummy bytes */
}

BareM_StatusTypeDef SPI_TransmitReceive_DMA(SPI_Driver *spi, const uint8_t *txData,
                                            uint8_t *rxData, uint32_t size)
{
    if ((txData == NULL) || (rxData == NULL) || (size == 0U)) {
        return dma_refuse(spi, Bare_ERROR);
    }
    return dma_begin(spi, SPI_BUSY_TX_RX, txData, rxData, size, 1U);
}

/* =========================================================================
 *  Interrupt service
 * ========================================================================= */

void SPI_IRQHandler(SPI_Driver *spi)
{
    SPI_TypeDef *s       = spi->config->spi;
    uint32_t     pending = s->SR & s->IER;

    if ((pending & SPI_SR_ERRORS) != 0U) {
        dma_fail(spi, Bare_ERROR);
        return;
    }
    if ((pending & SPI_SR_EOT) == 0U) {
        return;
    }

    /* End of one chunk: last bit sent and, with receive, last byte already in RAM */
    close_transfer(s);

    uint32_t chunk = spi->dmaChunk;
    uint32_t bytes = chunk * spi->dmaFrameBytes;
    if (spi->dmaTxPtr != NULL) { spi->dmaTxPtr += bytes; }
    if (spi->dmaRxPtr != NULL) { spi->dmaRxPtr += bytes; }
    spi->dmaRemaining -= chunk;

    if (spi->dmaRemaining != 0U) {
        dma_start_chunk(spi);               /* next chunk, CS still low */
        return;
    }

    SPI_Status done = spi->state;
    spi->state = SPI_READY;                 /* READY before the hook and the callback */
    call_hook(spi, Bare_OK);
    if (done == SPI_BUSY_TX) {
        SPI_TxCpltCallback(spi);
    } else if (done == SPI_BUSY_RX) {
        SPI_RxCpltCallback(spi);
    } else {
        SPI_TxRxCpltCallback(spi);
    }
}

void SPI_DMA_TX_IRQHandler(SPI_Driver *spi)
{
    DMA_Channel_TypeDef *ch  = spi->config->dmaTx;
    uint32_t             csr = ch->CSR;

    if ((csr & DMA_FLAGS_ERRORS) != 0U) {
        dma_fail(spi, Bare_ERROR);
        return;
    }
    if ((csr & DMA_CSR_TCF) != 0U) {
        ch->CFCR = DMA_CFCR_TCF | DMA_CFCR_HTF;
        if (spi->state == SPI_BUSY_TX) {        /* transmit only: last byte handed to the SPI */
            spi->config->spi->IER |= SPI_IER_EOTIE;
        }
    }
}

void SPI_DMA_RX_IRQHandler(SPI_Driver *spi)
{
    DMA_Channel_TypeDef *ch  = spi->config->dmaRx;
    uint32_t             csr = ch->CSR;

    if ((csr & DMA_FLAGS_ERRORS) != 0U) {
        dma_fail(spi, Bare_ERROR);
        return;
    }
    if ((csr & DMA_CSR_TCF) != 0U) {
        ch->CFCR = DMA_CFCR_TCF | DMA_CFCR_HTF;
        spi->config->spi->IER |= SPI_IER_EOTIE; /* last byte in RAM: let EOT close the chunk */
    }
}

/* =========================================================================
 *  Weak default callbacks: define your own with the same name to use them
 * ========================================================================= */

__attribute__((weak)) void SPI_TxCpltCallback(SPI_Driver *spi)   { (void)spi; }
__attribute__((weak)) void SPI_RxCpltCallback(SPI_Driver *spi)   { (void)spi; }
__attribute__((weak)) void SPI_TxRxCpltCallback(SPI_Driver *spi) { (void)spi; }
__attribute__((weak)) void SPI_ErrorCallback(SPI_Driver *spi)    { (void)spi; }

/* =========================================================================
 *  SPI1 instance (Polarity Checker board)
 * ========================================================================= */

/* LPDMA request numbers (ST LL driver: LL_LPDMA1_REQUEST_SPI1_RX / _TX, same on LPDMA2) */
#define LPDMA_REQUEST_SPI1_RX   4U
#define LPDMA_REQUEST_SPI1_TX   5U

static void Spi1_LowLevelInit(void)
{
    /* 1. Clocks: GPIOA (SCK, MOSI, CS), LPDMA1, SPI1 (APB2, kernel clock = PCLK2) */
    RCC->AHB2ENR |= RCC_AHB2ENR_GPIOAEN;
    RCC->AHB1ENR |= RCC_AHB1ENR_LPDMA1EN;
    RCC->APB2ENR |= RCC_APB2ENR_SPI1EN;
    (void)RCC->AHB1ENR;                         /* read back: clocks active */
    (void)RCC->APB2ENR;

    /* 2. PA5 = SPI1_SCK, PA7 = SPI1_MOSI, AF5, fast edges.
     *    No MISO: PA6 (the SPI1_MISO position) is the display D/C line on this board. */
    gpio_set_speed(LCD_SCK_PORT, LCD_SCK_PIN, GPIO_SPEED_HIGH);
    gpio_set_speed(LCD_SDA_PORT, LCD_SDA_PIN, GPIO_SPEED_HIGH);
    gpio_set_af(LCD_SCK_PORT, LCD_SCK_PIN, LCD_SPI_AF);
    gpio_set_af(LCD_SDA_PORT, LCD_SDA_PIN, LCD_SPI_AF);

    /* 3. CS1 = PA4 (display), push-pull output, starts high (deselected) */
    SPI1_CS1_High();
    gpio_set_speed(LCD_CS_PORT, LCD_CS_PIN, GPIO_SPEED_HIGH);
    gpio_set_mode(LCD_CS_PORT, LCD_CS_PIN, GPIO_MODE_OUTPUT);
}

static const SPI_HwConfig Spi1Config = {
    .spi          = SPI1,
    .mode         = SPI_MODE_0,
    .lowLevelInit = Spi1_LowLevelInit,
    .spiIrq       = SPI1_IRQn,
    .dmaTx        = LPDMA1_CH0,
    .dmaTxRequest = LPDMA_REQUEST_SPI1_TX,
    .dmaTxIrq     = LPDMA1_CH0_IRQn,
    .dmaRx        = LPDMA1_CH1,
    .dmaRxRequest = LPDMA_REQUEST_SPI1_RX,
    .dmaRxIrq     = LPDMA1_CH1_IRQn,
    .irqPriority  = 5U,
};

SPI_Driver spi1 = {
    .config   = &Spi1Config,
    .state    = SPI_RESET,
    .dummy_tx = 0x00U,
};

/* Vector table entries (names from startup_stm32c551xx.c) */
void SPI1_IRQHandler(void);
void LPDMA1_CH0_IRQHandler(void);
void LPDMA1_CH1_IRQHandler(void);

void SPI1_IRQHandler(void)       { SPI_IRQHandler(&spi1); }
void LPDMA1_CH0_IRQHandler(void) { SPI_DMA_TX_IRQHandler(&spi1); }
void LPDMA1_CH1_IRQHandler(void) { SPI_DMA_RX_IRQHandler(&spi1); }
