/*
 *  ***  UART - bare-metal driver for STM32C5xx  ---  polling, interrupt and DMA modes  ***
 *
 *  Two files, two purposes:
 *    uart.h  HOW TO USE the driver: the functions, a quick start with examples, the
 *            limits (callback time, how long received data stays valid, stopping).
 *            Read it first: it is all you need to use the driver in a project.
 *    uart.c  (this file) HOW THE DRIVER WORKS INSIDE: register sequences, timing, and
 *            the reason behind each choice. Read it to change or debug the driver.
 *
 *  STM32C5 USART, compared with the F4 USART used by the original driver:
 *  - status in ISR, flags cleared by writing ICR (no more "read SR then DR"),
 *    data in RDR / TDR;
 *  - word length (M1:M0), parity, oversampling, stop bits, FIFO enable, flow control and
 *    single-wire mode can only be written while UE = 0: everything is configured first,
 *    UE is set last; after UE, the USART acknowledges TE and RE with TEACK / REACK;
 *  - PRESC divides the kernel clock before the baud-rate generator (low baud rates);
 *  - with oversampling by 8, BRR[3:0] = USARTDIV[3:0] >> 1 and BRR[3] = 0;
 *  - 8-byte TX and RX FIFOs (FIFOEN). RXNE / TXE become "RX FIFO not empty" /
 *    "TX FIFO not full", so the polling code is the same with or without FIFO.
 *
 *  Timing budget at high baud rates (5 Mbaud: 2 us per byte). Without FIFO a received
 *  byte must be taken within about one byte time; with the FIFO, within 8 byte times
 *  (16 us). Every path is built so that nothing slow happens inside that window:
 *  - interrupt receive: interrupt when the RX FIFO is half full (RXFT, 4 bytes), the
 *    handler empties the whole FIFO; IDLE takes the last bytes of a packet. When the
 *    buffer is full, the bytes already in the FIFO are moved to an 8-byte holding area
 *    BEFORE the callback, so the callback starts with the whole FIFO free (8 byte times);
 *    the next reception starts with them;
 *  - interrupt transmit: interrupt when the TX FIFO is empty (TXFE), refill 8 bytes;
 *  - DMA packet receive: two buffers. At the end of a packet the DMA is restarted on the
 *    other buffer FIRST (a few us), the callback comes after, so a long callback can
 *    never make the receiver overflow;
 *  - the RX DMA channel has high priority on the LPDMA, the display's SPI channels low.
 *
 *  CR1 / CR3 hold both TX and RX interrupt enables and the interrupt handler changes
 *  them too, so every read-modify-write of CR1 / CR3 outside the handler is done with
 *  interrupts masked (cr_set / cr_clear): otherwise an interrupt between the read and
 *  the write could have its change undone (the F4 driver had this hidden race).
 *
 *  DMA (LPDMA, same channel handling as the SPI driver):
 *  - transmit: channel memory -> TDR, then DMAT. The channel's transfer-complete means the
 *    last byte is in the TX FIFO: DMAT off, USART TCIE on; TC = last stop bit -> READY.
 *  - packet receive: one block of 'size' bytes RDR -> buffer. Channel transfer-complete
 *    (buffer full) or USART IDLE ends the packet.
 *  - stream receive: the LPDMA has no "circular" bit. A one-word linked-list item holds
 *    the buffer address; CLLR points to it with only UDA set (ULL = 0), so at the end of
 *    every block the LPDMA reloads the destination, reloads BNDT by itself, and keeps
 *    the same link: the channel runs forever. Write position = size - BNDT.
 *  - at IDLE the handler first waits (a few us, bounded) until the DMA has emptied the
 *    RX FIFO, so the last bytes of a packet are counted in that packet.
 *
 *  ---------------------------------------------------------------------------------
 *  HOW TO READ THIS FILE
 *  ---------------------------------------------------------------------------------
 *  Sections, in order:
 *    1. Low-level helpers ... timeouts, the READY/BUSY lock, safe CR1/CR3 changes,
 *                             LPDMA channel start / stop, baud-rate calculation
 *    2. Setup ............... UART_Init(), UART_DeInit(), UART_FlushRx()
 *    3. Holding area ........ the 8 bytes kept between two interrupt receptions
 *    4. Polling mode ........ UART_Transmit(), UART_Receive()
 *    5. End of a transfer ... stop_tx(), stop_rx(), the Abort functions
 *    6. Interrupt mode ...... UART_Transmit_IT(), UART_ReceiveToIdle_IT(), FIFO draining
 *    7. DMA mode ............ UART_Transmit_DMA(), packet mode, stream mode
 *    8. Interrupt handlers .. USART, DMA TX channel, DMA RX channel
 *    9. Weak callbacks, then the USART1 instance and its vector table entries
 *
 *  The code runs in three places ("contexts"):
 *    - the MAIN LOOP: every public function (UART_Init, UART_Transmit, ..._IT, ..._DMA);
 *    - the USART INTERRUPT: UART_IRQHandler() - FIFO thresholds, idle line, TC, errors;
 *    - the two DMA INTERRUPTS: UART_DMA_TX_IRQHandler(), UART_DMA_RX_IRQHandler().
 *    The three interrupts have the SAME priority (irqPriority), so on a Cortex-M one can
 *    never interrupt another: an interrupt handler always runs to its end alone. Only the
 *    main loop can be interrupted, which is why main-loop code protects its shared
 *    read-modify-writes (acquire, cr_set, cr_clear, hold_take, the Abort functions).
 *
 *  Each direction (TX, RX) has a STATE and a MODE:
 *    state  RESET --UART_Init--> READY --a transfer starts--> BUSY --it ends--> READY
 *    mode   NONE, POLLING, INTERRUPT, DMA (TX), DMA_IDLE (RX packet), DMA_IDLE_ONLY
 *           (RX stream): tells the interrupt handlers what the running transfer is.
 *    The state goes back to READY BEFORE a callback is called, so a callback may start
 *    the next transfer at once.
 *
 *  Life of a received byte, per mode:
 *    polling    pin -> RX FIFO -> UART_Receive() reads RDR -> your buffer
 *    interrupt  pin -> RX FIFO -(4 bytes: interrupt)-> rx_it_drain() -> your buffer
 *               -> buffer full or line idle -> UART_RxCpltCallback_IT()
 *    DMA packet pin -> RX FIFO -> DMA -> buf0 (or buf1) -> full or idle -> DMA switched
 *               to the other buffer -> UART_RxCpltCallback_DMA()
 *    DMA stream pin -> RX FIFO -> DMA -> ring, forever -> at half / end / idle:
 *               stream_flush() -> UART_RxCpltCallback_DMA() with the new bytes
 *
 *  Register reminders (STM32C5 USART):
 *    ISR  status flags, read only.   ICR  write 1 to clear a flag (0 = no effect).
 *    RDR  reading it takes the oldest byte out of the RX FIFO.
 *    TDR  writing it puts a byte into the TX FIFO.
 *    RQR  requests: RXFRQ empties the RX FIFO, TXFRQ empties the TX FIFO.
 *    RXNE_RXFNE = "RX FIFO not empty", TXE_TXFNF = "TX FIFO not full",
 *    TXFE = "TX FIFO empty", RXFT = "RX FIFO reached its threshold (4 bytes)",
 *    TC = "everything sent, last stop bit included", IDLE = "line quiet for 1 frame".
 */
#include <stddef.h>
#include "uart.h"
#include "clock.h"          /* tick_ms() for timeouts */
#include "gpio.h"

#define UART_GET_TICK()         tick_ms()
#define UART_ENABLE_TIMEOUT_MS  5U          /* TEACK / REACK after UE */
#define UART_MAX_BAUD_ERROR_PCT 2U          /* refuse a baud rate further off than this */
#define UART_RX_BUSY_WAIT_MS    10U         /* ReceiveToIdle_IT(waitIfBusy = 1), as the F4 driver */

/* Receive error flags. PE parity, FE framing (stop bit not high: wrong baud rate,
 * noise, cable plugged), NE noise (samples inside one bit disagree), ORE overrun (the
 * FIFO was full and a byte was lost). PE/FE/NE belong to the byte at the head of the
 * FIFO, ORE to the reception as a whole. */
#define ISR_RX_ERRORS           (USART_ISR_PE | USART_ISR_FE | USART_ISR_NE | USART_ISR_ORE)
#define ISR_BYTE_ERRORS         (USART_ISR_PE | USART_ISR_FE | USART_ISR_NE)  /* of the byte on top */
#define ICR_RX_ERRORS           (USART_ICR_PECF | USART_ICR_FECF | USART_ICR_NECF | USART_ICR_ORECF)
#define ICR_ALL                 (ICR_RX_ERRORS | USART_ICR_IDLECF | USART_ICR_TXFECF | USART_ICR_TCCF \
                                 | USART_ICR_TCBGTCF | USART_ICR_LBDCF | USART_ICR_CTSCF | USART_ICR_RTOCF \
                                 | USART_ICR_EOBCF | USART_ICR_UDRCF | USART_ICR_CMCF | USART_ICR_WUCF)

/* Interrupt enables used by this driver:
 *   CR1 TXFEIE  TX FIFO empty      -> interrupt transmit: refill up to 8 bytes
 *   CR1 TCIE    transmission done  -> end of an interrupt or DMA transmission
 *   CR1 IDLEIE  line idle          -> end of a packet (interrupt and DMA receive)
 *   CR1 PEIE    parity error
 *   CR3 RXFTIE  RX FIFO threshold  -> interrupt receive: empty the FIFO
 *   CR3 EIE     framing / noise / overrun errors */
#define CR1_TX_IT               (USART_CR1_TXFEIE | USART_CR1_TCIE)
#define CR1_RX_IT               (USART_CR1_IDLEIE | USART_CR1_PEIE)
#define CR3_RX_IT               (USART_CR3_RXFTIE | USART_CR3_EIE)
#define CR3_RXFT_HALF           (2UL << USART_CR3_RXFTCFG_Pos)     /* RX FIFO threshold: 4 of 8 */
/* Why 4 of 8: the interrupt comes when 4 bytes wait, which leaves 4 more places, i.e.
 * 4 byte times (8 us at 5 Mbaud) for the interrupt to start before anything is lost.
 * A lower threshold means more interrupts, a higher one less safety margin. */

/* LPDMA settings. A "block" is one programmed transfer of BNDT bytes. */
#define UART_DMA_MAX_BLOCK      0xFFFFUL    /* LPDMA BNDT is 16 bits */
#define DMA_SUSPEND_LOOPS       20000UL     /* bounded wait for a channel to suspend (~1 ms) */
#define RX_DRAIN_LOOPS          2000UL      /* bounded wait for the DMA to empty the RX FIFO */
#define DMA_PRIO_LOW            0UL
#define DMA_PRIO_HIGH           (3UL << DMA_CCR_PRIO_Pos)
/* The LPDMA serves its channels one transfer at a time. A HIGH priority channel is
 * always served before the LOW ones (display SPI, UART TX), so a received byte never
 * waits behind a long display transfer. */

#define DMA_FLAGS_ALL           (DMA_CFCR_TCF | DMA_CFCR_HTF | DMA_CFCR_DTEF | DMA_CFCR_ULEF \
                                 | DMA_CFCR_USEF | DMA_CFCR_SUSPF | DMA_CFCR_TOF)
#define DMA_FLAGS_ERRORS        (DMA_CSR_DTEF | DMA_CSR_ULEF | DMA_CSR_USEF)
#define DMA_IT_ERRORS           (DMA_CCR_DTEIE | DMA_CCR_ULEIE | DMA_CCR_USEIE)

/* =========================================================================
 *  Low-level helpers
 * ========================================================================= */

static inline uint32_t timed_out(uint32_t start, uint32_t timeoutMs)
{
    return (UART_GET_TICK() - start) >= timeoutMs;      /* wrap-around safe */
}

/* READY -> BUSY for one direction, atomically (safe against the interrupt handlers).
 * Waits up to timeoutMs for the direction to become READY.
 *
 * Why interrupts are masked around the test-and-set: without it, this could happen:
 *   main loop reads state = READY ... interrupt: a callback starts a transfer, BUSY ...
 *   main loop writes BUSY and starts its own transfer -> two transfers at once.
 * With the mask, "read READY, write BUSY" is one indivisible step.
 * timeoutMs = 0: try once (the _IT and _DMA functions return Bare_BUSY at once).
 * Called from a callback (interrupt context) it also works, with timeout 0, because the
 * driver sets READY before calling the callback. */
static BareM_StatusTypeDef acquire(volatile UART_State *state, uint32_t start, uint32_t timeoutMs)
{
    for (;;) {
        uint32_t primask = __get_PRIMASK();
        __disable_irq();
        UART_State s = *state;
        if (s == UART_STATE_READY) {
            *state = UART_STATE_BUSY;
        }
        __set_PRIMASK(primask);

        if (s == UART_STATE_READY) {
            return Bare_OK;
        }
        if (s == UART_STATE_RESET) {
            return Bare_ERROR;                  /* UART_Init() not called */
        }
        if (timed_out(start, timeoutMs)) {
            return Bare_BUSY;
        }
    }
}

/* Atomic set / clear of bits in CR1 or CR3 (shared with the interrupt handler).
 * "reg |= bits" is three steps: read, modify, write. Example of what masking prevents:
 *   main loop reads CR1 (TXFEIE = 1) to set IDLEIE ... interrupt: transmission done,
 *   handler clears TXFEIE ... main loop writes back its old copy with TXFEIE = 1
 *   -> the TX FIFO empty interrupt fires forever (empty FIFO, nothing left to send). */
static inline void cr_set(volatile uint32_t *reg, uint32_t bits)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    *reg |= bits;
    __set_PRIMASK(primask);
}

static inline void cr_clear(volatile uint32_t *reg, uint32_t bits)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    *reg &= ~bits;
    __set_PRIMASK(primask);
}

/* Remember the last failure for the debugger: last_error = what, last_isr = the status
 * register at that moment (USART_ISR, or the LPDMA channel CSR for a DMA error). */
static void fail(UART_Driver *uart, BareM_StatusTypeDef status, uint32_t isr)
{
    uart->last_error = status;
    uart->last_isr   = isr;
}

static inline uint32_t is_dma_rx(UART_Mode m)
{
    return (m == UART_MODE_DMA_IDLE) || (m == UART_MODE_DMA_IDLE_ONLY);
}

/* ---- LPDMA channel helpers (as in the SPI driver) ---- */

/* Stop a channel whatever its state (ST's sequence: suspend, wait, reset).
 * Returns the bytes it still had to transfer (BNDT), read once it has stopped.
 *
 * Why suspend first: clearing EN on a running channel is not allowed; SUSP asks the
 * channel to finish the single transfer in progress and pause (SUSPF = paused). IDLEF
 * means it was not running at all (finished or never started): nothing to wait for.
 * BNDT is read while paused, BEFORE the reset: that is the exact number of bytes the
 * channel had not transferred yet. RESET then puts the channel back to its idle state
 * (EN = 0) without touching CTR2 (request) or the priority, and the flags are cleared.
 * The wait is bounded (DMA_SUSPEND_LOOPS, about 1 ms); in practice it ends after a few
 * cycles, because one transfer is one byte. */
static uint32_t dma_channel_halt(DMA_Channel_TypeDef *ch)
{
    if ((ch->CSR & DMA_CSR_IDLEF) == 0U) {
        ch->CCR |= DMA_CCR_SUSP;
        for (uint32_t i = 0U; (i < DMA_SUSPEND_LOOPS) && ((ch->CSR & (DMA_CSR_SUSPF | DMA_CSR_IDLEF)) == 0U); i++) {
        }
    }
    uint32_t left = (ch->CBR1 & DMA_CBR1_BNDT) >> DMA_CBR1_BNDT_Pos;
    ch->CCR  = (ch->CCR & ~(DMA_CCR_EN | DMA_CCR_SUSP)) | DMA_CCR_RESET;
    ch->CFCR = DMA_FLAGS_ALL;
    return left;
}

/* Fixed part of a channel, written once by UART_Init():
 *   CTR2.REQSEL  which peripheral signal starts each transfer (USART1_TX = 13 ...).
 *                The channel moves one byte each time the USART raises its request
 *                (TX FIFO not full / RX FIFO not empty), never on its own.
 *   CTR2.TCEM=0  "transfer complete" at the end of every block.
 *   CCR.PRIO     priority among the LPDMA channels. */
static void dma_channel_init(DMA_Channel_TypeDef *ch, uint32_t request, uint32_t prio)
{
    (void)dma_channel_halt(ch);
    ch->CTR2  = request << DMA_CTR2_REQSEL_Pos;
    ch->CTR1  = 0U;
    ch->CLLR  = 0U;
    ch->CLBAR = 0U;
    ch->CCR   = prio;
}

/* Start a channel (idle, configured). cllr = 0: one block; else linked list.
 *   ctr1   DMA_CTR1_SINC: source address increments (memory -> TDR, transmit)
 *          DMA_CTR1_DINC: destination address increments (RDR -> memory, receive)
 *          the data register side never increments; byte-wide transfers (0).
 *   src/dst  CSAR / CDAR: where each byte is read from / written to.
 *   bytes  BNDT: block length (1..65535).
 *   clbar/cllr  linked list (stream mode only, see start_rx_dma): CLBAR holds the
 *          upper 16 address bits of the list item, CLLR the lower 16 plus the
 *          "update" bits saying which registers the item reloads.
 *   ie     interrupt enables: TCIE (block done), HTIE (half block), error enables.
 * The flags are cleared before EN, so an old flag can never cause a false interrupt. */
static void dma_channel_start(DMA_Channel_TypeDef *ch, uint32_t ctr1, uint32_t src, uint32_t dst,
                              uint32_t bytes, uint32_t clbar, uint32_t cllr, uint32_t ie)
{
    ch->CTR1  = ctr1;
    ch->CSAR  = src;
    ch->CDAR  = dst;
    ch->CBR1  = (ch->CBR1 & ~DMA_CBR1_BNDT) | (bytes << DMA_CBR1_BNDT_Pos);
    ch->CLBAR = clbar;
    ch->CLLR  = cllr;
    ch->CFCR  = DMA_FLAGS_ALL;
    ch->CCR   = (ch->CCR & DMA_CCR_PRIO) | ie;      /* interrupts, not suspended, not enabled */
    ch->CCR  |= DMA_CCR_EN;
}

static inline uint32_t dma_remaining(const DMA_Channel_TypeDef *ch)
{
    return (ch->CBR1 & DMA_CBR1_BNDT) >> DMA_CBR1_BNDT_Pos;
}

/* Kernel clock of the USART in Hz, 0 if it is not PCLK (CCIPR1 selection 00, the reset
 * value) or the instance is unknown. USART1 sits on APB2, the others on APB1.
 * Example on this board: SystemCoreClock = 144 MHz, APB2 prescaler /1 -> 144 MHz. */
static uint32_t kernel_clock_hz(const USART_TypeDef *u)
{
    uint32_t selPos;
    uint32_t ppreField;

    if (u == USART1)      { selPos = RCC_CCIPR1_USART1SEL_Pos; ppreField = (RCC->CFGR2 & RCC_CFGR2_PPRE2) >> RCC_CFGR2_PPRE2_Pos; }
    else if (u == USART2) { selPos = RCC_CCIPR1_USART2SEL_Pos; ppreField = (RCC->CFGR2 & RCC_CFGR2_PPRE1) >> RCC_CFGR2_PPRE1_Pos; }
    else if (u == USART3) { selPos = RCC_CCIPR1_USART3SEL_Pos; ppreField = (RCC->CFGR2 & RCC_CFGR2_PPRE1) >> RCC_CFGR2_PPRE1_Pos; }
    else if (u == UART4)  { selPos = RCC_CCIPR1_UART4SEL_Pos;  ppreField = (RCC->CFGR2 & RCC_CFGR2_PPRE1) >> RCC_CFGR2_PPRE1_Pos; }
    else if (u == UART5)  { selPos = RCC_CCIPR1_UART5SEL_Pos;  ppreField = (RCC->CFGR2 & RCC_CFGR2_PPRE1) >> RCC_CFGR2_PPRE1_Pos; }
    else                  { return 0U; }

    if (((RCC->CCIPR1 >> selPos) & 3UL) != 0U) {
        return 0U;                              /* HSI, LSE...: not handled */
    }

    /* PPRE: 0xx = /1, 100 = /2, 101 = /4, 110 = /8, 111 = /16. SystemCoreClock = HCLK. */
    uint32_t shift = (ppreField < 4U) ? 0U : (ppreField - 3U);
    return SystemCoreClock >> shift;
}

/* Baud-rate generator: smallest PRESC that gives a valid BRR (best resolution).
 * Returns 0 if the baud rate cannot be reached within UART_MAX_BAUD_ERROR_PCT.
 *
 * The USART sends one bit every USARTDIV kernel clocks / 16 (oversampling 16):
 *   baud = f / USARTDIV  ->  USARTDIV = f / baud, rounded to the nearest integer.
 * Worked examples at f = 144 MHz, oversampling 16:
 *   115200 baud: 144e6 / 115200 = 1250      -> exact
 *   5 Mbaud:     144e6 / 5e6    = 28.8 -> 29 -> 4 965 517 baud (-0.7 %)
 *   9 Mbaud:     144e6 / 9e6    = 16         -> exact (16 is the minimum: fastest rate)
 *   1200 baud:   144e6 / 1200   = 120000 > 65535 -> PRESC /2 -> 60000 -> exact
 * Oversampling 8 doubles the maximum rate: USARTDIV = 2f / baud, and BRR stores it
 * with its lowest 4 bits shifted right by one (RM rule, bit 3 must stay 0).
 * The smallest PRESC is kept because a larger USARTDIV gives finer steps. */
static uint32_t compute_brr(uint32_t fck, const UART_LineConfig *line, uint32_t *prescCode,
                            uint32_t *baudActual)
{
    static const uint16_t presc[] = { 1U, 2U, 4U, 6U, 8U, 10U, 12U, 16U, 32U, 64U, 128U, 256U };
    const uint32_t baud = line->baudRate;

    for (uint32_t i = 0U; i < (sizeof presc / sizeof presc[0]); i++) {
        uint32_t f = fck / presc[i];
        uint32_t div;
        uint32_t brr;
        uint32_t actual;

        if (line->overSampling == UART_OVERSAMPLING_8) {
            div = ((2U * f) + (baud / 2U)) / baud;              /* USARTDIV, rounded */
            brr = (div & 0xFFF0U) | ((div & 0x000FU) >> 1);
            actual = (div != 0U) ? ((2U * f) / div) : 0U;
        } else {
            div = (f + (baud / 2U)) / baud;
            brr = div;
            actual = (div != 0U) ? (f / div) : 0U;
        }

        if (div < 16U) {
            return 0U;              /* too fast for this clock (larger PRESC only worse) */
        }
        if (div <= 0xFFFFU) {
            uint32_t err = (actual > baud) ? (actual - baud) : (baud - actual);
            if ((err * 100U) > (baud * UART_MAX_BAUD_ERROR_PCT)) {
                return 0U;
            }
            *prescCode  = i;
            *baudActual = actual;
            return brr;
        }
    }
    return 0U;                      /* too slow even with PRESC = 256 */
}

/* =========================================================================
 *  Setup
 * ========================================================================= */

BareM_StatusTypeDef UART_Init(UART_Driver *uart, const UART_LineConfig *line)
{
    if ((uart == NULL) || (uart->config == NULL) || (line == NULL) || (line->baudRate == 0U)
        || (line->parity > UART_PARITY_ODD) || (line->stopBits > UART_STOP_1_5)
        || (line->flowControl > UART_FLOW_RTS_CTS) || (line->overSampling > UART_OVERSAMPLING_8)) {
        return Bare_ERROR;
    }
    if ((uart->txState == UART_STATE_BUSY) || (uart->rxState == UART_STATE_BUSY)) {
        return Bare_BUSY;
    }

    const UART_HwConfig *cfg = uart->config;
    USART_TypeDef       *u   = cfg->usart;

    if (cfg->lowLevelInit != NULL) {
        cfg->lowLevelInit();                    /* clocks and pins */
    }

    uint32_t prescCode = 0U;
    uint32_t actual    = 0U;
    uint32_t fck       = kernel_clock_hz(u);
    uint32_t brr       = (fck != 0U) ? compute_brr(fck, line, &prescCode, &actual) : 0U;
    if (brr == 0U) {
        fail(uart, Bare_ERROR, 0U);
        return Bare_ERROR;
    }

    /* 1. USART off: the frame format can only be written with UE = 0.
     *    Writing 0 also clears every interrupt enable left from before. */
    u->CR1 = 0U;

    /* 2. Frame format, flow control, FIFO threshold, single wire, baud rate */
    u->CR2   = (uint32_t)line->stopBits << USART_CR2_STOP_Pos;
    u->CR3   = ((uint32_t)line->flowControl << USART_CR3_RTSE_Pos) | CR3_RXFT_HALF
             | ((line->singleWire != 0U) ? USART_CR3_HDSEL : 0U);
    u->PRESC = prescCode;
    u->BRR   = brr;

    uint32_t cr1 = USART_CR1_TE | USART_CR1_RE | USART_CR1_FIFOEN;
    if (line->parity != UART_PARITY_NONE) {
        cr1 |= USART_CR1_PCE | USART_CR1_M0;    /* 8 data bits + parity = 9-bit frame */
        if (line->parity == UART_PARITY_ODD) {
            cr1 |= USART_CR1_PS;
        }
    }
    if (line->overSampling == UART_OVERSAMPLING_8) {
        cr1 |= USART_CR1_OVER8;
    }
    u->CR1 = cr1;

    /* 3. Enable last, then wait for the transmitter and receiver to be ready.
     *    TEACK / REACK are the USART's "TE and RE taken into account" answers; data
     *    written before them could be ignored. */
    u->CR1 = cr1 | USART_CR1_UE;
    uint32_t start = UART_GET_TICK();
    while ((u->ISR & (USART_ISR_TEACK | USART_ISR_REACK)) != (USART_ISR_TEACK | USART_ISR_REACK)) {
        if (timed_out(start, UART_ENABLE_TIMEOUT_MS)) {
            fail(uart, Bare_TIMEOUT, u->ISR);
            return Bare_TIMEOUT;
        }
    }

    /* 4. Start clean: no stale byte or flag (e.g. a glitch when the cable was plugged),
     *    nothing left in the holding area from before a re-init (other baud rate...) */
    u->RQR = USART_RQR_RXFRQ | USART_RQR_TXFRQ;
    u->ICR = ICR_ALL;
    uart->rxHoldN = 0U;
    uart->rxCount = 0U;

    /* 5. Interrupt lines (nothing is raised until an _IT or _DMA function enables it).
     *    A pending request left from before the re-init is cancelled first. */
    NVIC_SetPriority(cfg->irq, cfg->irqPriority);
    NVIC_ClearPendingIRQ(cfg->irq);
    NVIC_EnableIRQ(cfg->irq);

    /* 6. DMA channels (clock enabled by lowLevelInit), if the instance has them.
     *    RX high priority: a late RX transfer loses data, a late TX one only waits. */
    if (cfg->dmaTx != NULL) {
        dma_channel_init(cfg->dmaTx, cfg->dmaTxRequest, DMA_PRIO_LOW);
        NVIC_SetPriority(cfg->dmaTxIrq, cfg->irqPriority);
        NVIC_ClearPendingIRQ(cfg->dmaTxIrq);
        NVIC_EnableIRQ(cfg->dmaTxIrq);
    }
    if (cfg->dmaRx != NULL) {
        dma_channel_init(cfg->dmaRx, cfg->dmaRxRequest, DMA_PRIO_HIGH);
        NVIC_SetPriority(cfg->dmaRxIrq, cfg->irqPriority);
        NVIC_ClearPendingIRQ(cfg->dmaRxIrq);
        NVIC_EnableIRQ(cfg->dmaRxIrq);
    }

    uart->txMode     = UART_MODE_NONE;
    uart->rxMode     = UART_MODE_NONE;
    uart->baudActual = actual;
    uart->last_error = Bare_OK;
    uart->last_isr   = 0U;
    uart->txState    = UART_STATE_READY;
    uart->rxState    = UART_STATE_READY;
    return Bare_OK;
}

/* RCC bits of an instance: clock enable and reset, in APB2 (USART1) or APB1L (others).
 * The reset bit has the same position as the clock-enable bit in the matching RSTR
 * register (checked in the device header for USART1..UART5). */
static uint32_t rcc_bits(const USART_TypeDef *u, volatile uint32_t **enr, volatile uint32_t **rstr)
{
    if (u == USART1) { *enr = &RCC->APB2ENR;  *rstr = &RCC->APB2RSTR;  return RCC_APB2ENR_USART1EN; }
    *enr  = &RCC->APB1LENR;
    *rstr = &RCC->APB1LRSTR;
    if (u == USART2) { return RCC_APB1LENR_USART2EN; }
    if (u == USART3) { return RCC_APB1LENR_USART3EN; }
    if (u == UART4)  { return RCC_APB1LENR_UART4EN; }
    if (u == UART5)  { return RCC_APB1LENR_UART5EN; }
    return 0U;
}

BareM_StatusTypeDef UART_DeInit(UART_Driver *uart)
{
    if ((uart == NULL) || (uart->config == NULL)) {
        return Bare_ERROR;
    }

    const UART_HwConfig *cfg = uart->config;
    USART_TypeDef       *u   = cfg->usart;
    volatile uint32_t   *enr;
    volatile uint32_t   *rstr;
    uint32_t             bit = rcc_bits(u, &enr, &rstr);
    if (bit == 0U) {
        return Bare_ERROR;
    }

    /* 1. Stop what is running (both directions, no callbacks). Only if the USART is
     *    clocked: with the clock off (after a first DeInit) there is nothing to stop. */
    if ((*enr & bit) != 0U) {
        UART_AbortTransmit(uart);
        UART_AbortReceive(uart);
    }

    /* 2. No interrupt from this instance any more, none left pending */
    NVIC_DisableIRQ(cfg->irq);
    NVIC_ClearPendingIRQ(cfg->irq);
    if (cfg->dmaTx != NULL) {
        NVIC_DisableIRQ(cfg->dmaTxIrq);
        NVIC_ClearPendingIRQ(cfg->dmaTxIrq);
    }
    if (cfg->dmaRx != NULL) {
        NVIC_DisableIRQ(cfg->dmaRxIrq);
        NVIC_ClearPendingIRQ(cfg->dmaRxIrq);
    }

    /* 3. Its LPDMA channels halted and back to their reset values. The LPDMA clock
     *    stays on: other channels (the display's SPI) may be using the controller. */
    if (cfg->dmaTx != NULL) {
        dma_channel_init(cfg->dmaTx, 0U, 0U);
    }
    if (cfg->dmaRx != NULL) {
        dma_channel_init(cfg->dmaRx, 0U, 0U);
    }

    /* 4. USART off, then pins released (before the reset, so TX is never left as an
     *    undriven alternate-function output), then RCC reset pulse and clock off */
    if ((*enr & bit) != 0U) {
        u->CR1 = 0U;
    }
    if (cfg->lowLevelDeInit != NULL) {
        cfg->lowLevelDeInit();
    }
    *rstr |= bit;
    (void)*rstr;
    *rstr &= ~bit;
    *enr  &= ~bit;
    (void)*enr;

    /* 5. Driver back to "not initialised": every call returns Bare_ERROR */
    uart->txMode     = UART_MODE_NONE;
    uart->rxMode     = UART_MODE_NONE;
    uart->rxHoldN    = 0U;
    uart->rxCount    = 0U;
    uart->baudActual = 0U;
    uart->txState    = UART_STATE_RESET;
    uart->rxState    = UART_STATE_RESET;
    return Bare_OK;
}

UART_State UART_GetTxState(const UART_Driver *uart) { return uart->txState; }
UART_State UART_GetRxState(const UART_Driver *uart) { return uart->rxState; }

/* Throw away everything received so far and not yet read: holding area, RX FIFO,
 * error flags. Use it, for example, before waiting for an answer to a command. */
void UART_FlushRx(UART_Driver *uart)
{
    USART_TypeDef *u = uart->config->usart;
    uart->rxHoldN = 0U;
    u->RQR = USART_RQR_RXFRQ;                   /* empty the RX FIFO */
    u->ICR = ICR_RX_ERRORS;
}

/* ---- Holding area (interrupt receive): oldest bytes first ----
 *
 * Why it exists. Interrupt receive, 64-byte buffer, bytes still streaming in:
 *
 *   byte 64 stored -> buffer full -> callback must run. The FIFO may already hold
 *   bytes 65, 66, 67 (they kept coming while we copied). If we called the callback
 *   now, only 5 FIFO places would be left for the time it runs.
 *
 *   So first: bytes 65..67 -> rxHold[0..2]   (hold_fill, FIFO now empty: 8 places)
 *   then:     callback(buf, 64)              (may take up to 8 byte times)
 *   re-arm:   rxHold -> newbuf[0..2]         (hold_take, oldest bytes first)
 *             then the FIFO is emptied into newbuf[3...] as usual.
 *
 * In plain words: rxHold is a small 8-byte array inside the driver structure. It keeps
 * the bytes that arrived after your buffer was full, so the USART's own 8-byte receive
 * memory (the FIFO) is empty and can absorb 8 new bytes while your callback runs.
 * The order of the bytes is never changed. If the reception is not re-armed in the
 * callback, the held bytes wait for the next UART_ReceiveToIdle_IT() or UART_Receive(). */

/* Move up to 'size' held bytes to the start of 'dst', keep the rest. Returns how many.
 * Interrupts are masked because hold_fill() (interrupt) could change rxHold meanwhile. */
static uint32_t hold_take(UART_Driver *uart, uint8_t *dst, uint32_t size)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    uint32_t have = uart->rxHoldN;
    uint32_t n    = (have < size) ? have : size;
    for (uint32_t i = 0U; i < n; i++) {
        dst[i] = uart->rxHold[i];
    }
    for (uint32_t i = n; i < have; i++) {
        uart->rxHold[i - n] = uart->rxHold[i];
    }
    uart->rxHoldN = have - n;
    __set_PRIMASK(primask);
    return n;
}

/* Interrupt handler, buffer just filled: empty the FIFO into the holding area so the
 * callback starts with all 8 FIFO places free. Corrupt bytes are dropped and counted. */
static void hold_fill(UART_Driver *uart, USART_TypeDef *u)
{
    uint32_t n = uart->rxHoldN;
    while ((n < sizeof uart->rxHold) && ((u->ISR & USART_ISR_RXNE_RXFNE) != 0U)) {
        uint32_t isr = u->ISR;
        if ((isr & ISR_BYTE_ERRORS) != 0U) {
            u->ICR = USART_ICR_PECF | USART_ICR_FECF | USART_ICR_NECF;
            (void)u->RDR;
            uart->rx_errors++;
            fail(uart, Bare_ERROR, isr);
            continue;
        }
        uart->rxHold[n++] = (uint8_t)u->RDR;
    }
    uart->rxHoldN = n;
}

/* =========================================================================
 *  Polling mode
 * ========================================================================= */

/* Polling transmit: the CPU writes every byte itself and waits.
 * TXE_TXFNF ("FIFO not full") lets the CPU run up to 8 bytes ahead of the wire; at the
 * end TC waits for the FIFO and the shift register to be empty, so when this returns
 * the last stop bit has really left the pin (safe to switch an RS-485 driver, sleep...). */
BareM_StatusTypeDef UART_Transmit(UART_Driver *uart, const uint8_t *data, uint32_t size,
                                  uint32_t timeoutMs)
{
    if ((uart == NULL) || (data == NULL) || (size == 0U)) {
        return Bare_ERROR;
    }

    uint32_t start = UART_GET_TICK();
    BareM_StatusTypeDef st = acquire(&uart->txState, start, timeoutMs);
    if (st != Bare_OK) {
        return st;
    }

    USART_TypeDef *u = uart->config->usart;
    uart->txMode = UART_MODE_POLLING;

    for (uint32_t i = 0U; i < size; i++) {
        while ((u->ISR & USART_ISR_TXE_TXFNF) == 0U) {      /* room in the TX FIFO */
            if (timed_out(start, timeoutMs)) {
                fail(uart, Bare_TIMEOUT, u->ISR);
                uart->txMode  = UART_MODE_NONE;
                uart->txState = UART_STATE_READY;
                return Bare_TIMEOUT;
            }
        }
        u->TDR = data[i];
    }

    while ((u->ISR & USART_ISR_TC) == 0U) {                 /* last stop bit sent */
        if (timed_out(start, timeoutMs)) {
            fail(uart, Bare_TIMEOUT, u->ISR);
            uart->txMode  = UART_MODE_NONE;
            uart->txState = UART_STATE_READY;
            return Bare_TIMEOUT;
        }
    }

    uart->txMode  = UART_MODE_NONE;
    uart->txState = UART_STATE_READY;
    return Bare_OK;
}

/* Polling receive: the CPU waits for each byte. Order taken: holding area first (bytes
 * left by an interrupt reception), then the FIFO, then whatever arrives until 'size'
 * bytes or the timeout. One corrupt byte stops the call with Bare_ERROR (the caller
 * decides: retry, flush, ...). Timeout is not an error: 'received' says how many came. */
BareM_StatusTypeDef UART_Receive(UART_Driver *uart, uint8_t *data, uint32_t size,
                                 uint32_t *received, uint32_t timeoutMs)
{
    if (received != NULL) {
        *received = 0U;
    }
    if ((uart == NULL) || (data == NULL) || (size == 0U)) {
        return Bare_ERROR;
    }

    uint32_t start = UART_GET_TICK();
    BareM_StatusTypeDef st = acquire(&uart->rxState, start, timeoutMs);
    if (st != Bare_OK) {
        return st;
    }

    USART_TypeDef *u = uart->config->usart;
    uint32_t n = 0U;
    uart->rxMode = UART_MODE_POLLING;

    /* Overrun from before this call (nobody was listening): not an error of this
     * reception. The bytes waiting in the holding area and the FIFO are kept. */
    u->ICR = USART_ICR_ORECF;
    n = hold_take(uart, data, size);

    while (n < size) {
        uint32_t isr = u->ISR;

        if ((isr & ISR_RX_ERRORS) != 0U) {
            u->ICR = ICR_RX_ERRORS;
            if ((isr & ISR_BYTE_ERRORS) != 0U) {
                (void)u->RDR;                   /* the faulty byte is not stored */
            }
            uart->rx_errors++;
            fail(uart, Bare_ERROR, isr);
            st = Bare_ERROR;
            break;
        }
        if ((isr & USART_ISR_RXNE_RXFNE) != 0U) {
            data[n++] = (uint8_t)u->RDR;        /* reading RDR pops the FIFO */
            continue;
        }
        if (timed_out(start, timeoutMs)) {
            st = Bare_TIMEOUT;                  /* not a failure: last_error unchanged */
            break;
        }
    }

    if (received != NULL) {
        *received = n;
    }
    uart->rxMode  = UART_MODE_NONE;
    uart->rxState = UART_STATE_READY;
    return st;
}

/* =========================================================================
 *  End of a transfer (also from the interrupt handlers)
 * ========================================================================= */

/* Finish a transmission (TX back to READY). Called by the USART interrupt at TC, by a
 * DMA error, and by UART_AbortTransmit(). In DMA mode the channel and DMAT are switched
 * off too; in interrupt mode only the interrupt enables. */
static void stop_tx(UART_Driver *uart)
{
    USART_TypeDef *u = uart->config->usart;
    if (uart->txMode == UART_MODE_DMA) {
        (void)dma_channel_halt(uart->config->dmaTx);
        cr_clear(&u->CR3, USART_CR3_DMAT);
    }
    cr_clear(&u->CR1, CR1_TX_IT);
    uart->txMode  = UART_MODE_NONE;
    uart->txState = UART_STATE_READY;
}

/* Finish a reception (RX back to READY): all receive interrupt enables off, DMA request
 * off, DMA channel halted. Called when a reception ends (buffer full, idle), on a DMA
 * error, and by UART_AbortReceive(). The callback is called by the caller, AFTER this.
 * When called through Abort / Stop / DeInit there is no callback at all: bytes received
 * since the last callback are dropped (see "STOPPING" in uart.h). */
static void stop_rx(UART_Driver *uart)
{
    USART_TypeDef *u = uart->config->usart;
    cr_clear(&u->CR1, CR1_RX_IT);
    cr_clear(&u->CR3, CR3_RX_IT | USART_CR3_DMAR);
    if (is_dma_rx(uart->rxMode)) {
        (void)dma_channel_halt(uart->config->dmaRx);
    }
    uart->rxMode  = UART_MODE_NONE;
    uart->rxState = UART_STATE_READY;
}

/* Interrupts masked: the transfer cannot end in the handler at the same moment */
void UART_AbortTransmit(UART_Driver *uart)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    if ((uart->txMode == UART_MODE_INTERRUPT) || (uart->txMode == UART_MODE_DMA)) {
        stop_tx(uart);
        uart->config->usart->RQR = USART_RQR_TXFRQ;     /* drop what is still in the FIFO */
        uart->config->usart->ICR = USART_ICR_TCCF;
    }
    __set_PRIMASK(primask);
}

void UART_AbortReceive(UART_Driver *uart)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    if ((uart->rxMode == UART_MODE_INTERRUPT) || is_dma_rx(uart->rxMode)) {
        stop_rx(uart);
        uart->rxHoldN = 0U;
        uart->config->usart->RQR = USART_RQR_RXFRQ;
        uart->config->usart->ICR = USART_ICR_IDLECF | ICR_RX_ERRORS;
    }
    __set_PRIMASK(primask);
}

/* Old flags when a reception starts. Bytes may already wait in the RX FIFO (the tail
 * of a packet longer than the previous buffer): then IDLE is kept, because it may be
 * the end of exactly those bytes, and the handler is called at once to take them.
 *
 * Two cases:
 *   nothing waiting: an old IDLE belongs to an earlier packet -> clear it, otherwise
 *                    the new reception would end at once with 0 bytes.
 *   bytes waiting:   the line may already be quiet after them (IDLE set while nobody
 *                    listened). Clearing IDLE would leave those bytes stuck until the
 *                    next burst -> keep it; the handler ends the packet with them.
 * ORE is always cleared: an overrun while nobody listened is not this reception's. */
static uint32_t rx_start_flags(USART_TypeDef *u, uint32_t held)
{
    uint32_t waiting = (((u->ISR & USART_ISR_RXNE_RXFNE) != 0U) || (held != 0U)) ? 1U : 0U;
    u->ICR = USART_ICR_ORECF | ((waiting != 0U) ? 0U : USART_ICR_IDLECF);
    return waiting;
}

/* =========================================================================
 *  Interrupt mode
 * ========================================================================= */

/* Interrupt transmit, step by step:
 *   1. here: remember the buffer, enable TXFEIE. The FIFO is empty, so the interrupt
 *      comes at once.
 *   2. interrupt (TXFE): write bytes until the FIFO is full (8) or all are written.
 *      Repeats each time the FIFO is empty again: one interrupt per 8 bytes.
 *   3. last byte written: TXFEIE off, TCIE on.
 *   4. interrupt (TC): last stop bit sent -> READY, UART_TxCpltCallback(). */
BareM_StatusTypeDef UART_Transmit_IT(UART_Driver *uart, const uint8_t *data, uint32_t size)
{
    if ((uart == NULL) || (data == NULL) || (size == 0U)) {
        return Bare_ERROR;
    }

    BareM_StatusTypeDef st = acquire(&uart->txState, UART_GET_TICK(), 0U);
    if (st != Bare_OK) {
        return st;                              /* busy: no waiting, as the F4 driver */
    }

    USART_TypeDef *u = uart->config->usart;
    uart->txBuf   = data;
    uart->txSize  = size;
    uart->txCount = 0U;
    uart->txMode  = UART_MODE_INTERRUPT;

    u->ICR = USART_ICR_TCCF;
    cr_set(&u->CR1, USART_CR1_TXFEIE);          /* TX FIFO empty: first interrupt at once */
    return Bare_OK;
}

/* Interrupt receive, step by step:
 *   1. here: held bytes (if any) go to the start of the buffer, enable RXFTIE + IDLEIE
 *      (+ error interrupts).
 *   2. interrupt (RXFT, 4 bytes waiting): rx_it_drain() moves every waiting byte to the
 *      buffer. One interrupt per about 4 bytes.
 *   3a. buffer full -> rx_it_complete(): FIFO to holding area, READY, callback.
 *   3b. line idle  -> IDLE interrupt: take the last 1..3 bytes, then rx_it_complete().
 *   The callback usually calls this function again (re-arm). */
BareM_StatusTypeDef UART_ReceiveToIdle_IT(UART_Driver *uart, uint8_t *data, uint32_t size,
                                          uint32_t waitIfBusy)
{
    if ((uart == NULL) || (data == NULL) || (size == 0U)) {
        return Bare_ERROR;
    }

    uint32_t wait = (waitIfBusy != 0U) ? UART_RX_BUSY_WAIT_MS : 0U;
    BareM_StatusTypeDef st = acquire(&uart->rxState, UART_GET_TICK(), wait);
    if (st != Bare_OK) {
        return st;
    }

    const UART_HwConfig *cfg = uart->config;
    USART_TypeDef       *u   = cfg->usart;
    uart->rxBuf   = data;
    uart->rxSize  = size;
    uint32_t held = hold_take(uart, data, size);   /* bytes kept from the last reception */
    uart->rxCount = held;
    uart->rxMode  = UART_MODE_INTERRUPT;

    uint32_t waiting = rx_start_flags(u, held);
    cr_set(&u->CR3, CR3_RX_IT);                 /* FIFO half full, framing / noise / overrun */
    cr_set(&u->CR1, CR1_RX_IT);                 /* idle line, parity */
    if (waiting != 0U) {
        NVIC_SetPendingIRQ(cfg->irq);           /* bytes waiting: handle them now */
    }
    return Bare_OK;
}

/* Interrupt receive: empty the RX FIFO into the buffer. Ends the reception when the
 * buffer is full; if the callback re-arms, the remaining bytes go to the new buffer.
 *
 * The loop runs while a reception is armed and the FIFO is not empty. Bytes that arrive
 * while it runs are taken in the same pass, so a continuous stream needs one interrupt
 * per about 4 bytes, not one per byte. For each pass:
 *   - overrun (ORE): bytes were lost somewhere, the packet in the buffer is incomplete
 *     -> start it again from index 0 (as the F4 driver did), report the error;
 *   - corrupt byte (PE/FE/NE on the head byte): read it to remove it, report, restart;
 *   - good byte: store it; buffer full -> rx_it_complete() (callback, maybe re-arm). */
/* End of one interrupt reception (buffer full or line idle). Order matters:
 *   1. hold_fill: empty the FIFO NOW, so the callback has all 8 places (see above);
 *   2. stop_rx:   READY, interrupts of this reception off;
 *   3. callback:  the application copies the data and usually re-arms. */
static void rx_it_complete(UART_Driver *uart, USART_TypeDef *u)
{
    uint8_t *buf = uart->rxBuf;
    uint32_t n   = uart->rxCount;
    hold_fill(uart, u);                         /* FIFO empty while the callback runs */
    stop_rx(uart);
    UART_RxCpltCallback_IT(uart, buf, n);       /* may re-arm */
}

static void rx_it_drain(UART_Driver *uart, USART_TypeDef *u)
{
    while (uart->rxMode == UART_MODE_INTERRUPT) {
        if (uart->rxCount >= uart->rxSize) {    /* filled by held bytes alone */
            rx_it_complete(uart, u);
            continue;
        }
        uint32_t isr = u->ISR;

        if ((isr & USART_ISR_ORE) != 0U) {      /* FIFO overflowed: bytes lost */
            u->ICR = USART_ICR_ORECF;
            uart->rxCount = 0U;                 /* the packet is corrupt: start again */
            uart->rx_errors++;
            fail(uart, Bare_ERROR, isr);
            UART_ErrorCallback(uart);
        }
        if ((isr & USART_ISR_RXNE_RXFNE) == 0U) {
            break;                              /* FIFO empty */
        }
        if ((isr & ISR_BYTE_ERRORS) != 0U) {    /* this byte is corrupt: drop it */
            u->ICR = USART_ICR_PECF | USART_ICR_FECF | USART_ICR_NECF;
            (void)u->RDR;
            uart->rxCount = 0U;
            uart->rx_errors++;
            fail(uart, Bare_ERROR, isr);
            UART_ErrorCallback(uart);
            continue;
        }

        uint32_t n = uart->rxCount;
        uart->rxBuf[n++] = (uint8_t)u->RDR;
        uart->rxCount = n;
        if (n >= uart->rxSize) {                /* buffer full: end of this reception */
            rx_it_complete(uart, u);            /* may re-arm: the loop goes on */
        }
    }
}

/* =========================================================================
 *  DMA mode
 * ========================================================================= */

/* DMA transmit, step by step:
 *   1. here: program the TX channel (memory -> TDR, 'size' bytes), then DMAT = 1. From
 *      now on the USART asks for a byte whenever the TX FIFO has room, and the DMA
 *      writes it: no CPU work per byte.
 *   2. DMA interrupt (TC): all bytes are in the FIFO, but up to 8 are not sent yet
 *      -> DMAT off, USART TCIE on.
 *   3. USART interrupt (TC): last stop bit sent -> READY, UART_TxCpltCallback().
 * The buffer must stay unchanged until the callback: the DMA reads it while sending. */
BareM_StatusTypeDef UART_Transmit_DMA(UART_Driver *uart, const uint8_t *data, uint32_t size)
{
    if ((uart == NULL) || (data == NULL) || (size == 0U) || (size > UART_DMA_MAX_BLOCK)
        || (uart->config->dmaTx == NULL)) {
        return Bare_ERROR;
    }

    BareM_StatusTypeDef st = acquire(&uart->txState, UART_GET_TICK(), 0U);
    if (st != Bare_OK) {
        return st;                              /* busy: no waiting (the F4 one could hang) */
    }

    USART_TypeDef *u = uart->config->usart;
    uart->txBuf   = data;
    uart->txSize  = size;
    uart->txCount = 0U;
    uart->txMode  = UART_MODE_DMA;

    u->ICR = USART_ICR_TCCF;
    dma_channel_start(uart->config->dmaTx, DMA_CTR1_SINC,
                      (uint32_t)(uintptr_t)data, (uint32_t)(uintptr_t)&u->TDR, size,
                      0U, 0U, DMA_CCR_TCIE | DMA_IT_ERRORS);
    cr_set(&u->CR3, USART_CR3_DMAT);            /* FIFO not full: the first request comes at once */
    return Bare_OK;
}

/* Packet mode: one block of rxSize bytes into rxBuf (the buffer currently in use).
 * When the block is complete (buffer full) the channel stops by itself and raises TC. */
static void packet_block_start(UART_Driver *uart)
{
    const UART_HwConfig *cfg = uart->config;
    dma_channel_start(cfg->dmaRx, DMA_CTR1_DINC, (uint32_t)(uintptr_t)&cfg->usart->RDR,
                      (uint32_t)(uintptr_t)uart->rxBuf, uart->rxSize, 0U, 0U,
                      DMA_CCR_TCIE | DMA_IT_ERRORS);
}

/* Common start of both receive modes. Packet: buf1 = second buffer. Stream: buf1 unused.
 *
 * Stream mode, the circular trick (the LPDMA has no "circular" bit like the F4 DMA):
 *
 *   channel registers at start:  CDAR = ring[0], BNDT = size,
 *                                CLLR = UDA | address of dmaRxNode
 *   dmaRxNode (one word in RAM): ring[0]
 *
 *   ring[0] ... ring[size-1] filled byte by byte, BNDT counts down to 0
 *   end of block: the LPDMA reads the "linked-list item" at CLLR. UDA = 1 says "this
 *   item holds a new CDAR": CDAR = ring[0] again. BNDT is reloaded automatically.
 *   ULL = 0 says "do not load a new CLLR": the same item is used at the next lap.
 *   -> the channel never finishes: ring[0] ... ring[size-1], ring[0] ... forever.
 *
 *   HTIE / TCIE give an interrupt at half and at end of each lap; together with IDLE
 *   they decide when stream_flush() hands the new bytes over.
 *
 * Packet mode is simpler: one block into buf0, no linked list (see packet_done). */
static BareM_StatusTypeDef start_rx_dma(UART_Driver *uart, uint8_t *buf0, uint8_t *buf1,
                                        uint32_t size, UART_Mode mode)
{
    if ((uart == NULL) || (buf0 == NULL) || (size == 0U) || (size > UART_DMA_MAX_BLOCK)
        || (uart->config->dmaRx == NULL)
        || ((mode == UART_MODE_DMA_IDLE) && ((buf1 == NULL) || (buf1 == buf0)))) {
        return Bare_ERROR;
    }

    BareM_StatusTypeDef st = acquire(&uart->rxState, UART_GET_TICK(), 0U);
    if (st != Bare_OK) {
        return st;
    }

    const UART_HwConfig *cfg = uart->config;
    USART_TypeDef       *u   = cfg->usart;

    uart->rxBuf     = buf0;
    uart->rxPing[0] = buf0;
    uart->rxPing[1] = buf1;
    uart->rxPingIdx = 0U;
    uart->rxSize    = size;
    uart->rxCount   = 0U;
    uart->rxReadIdx = 0U;
    uart->rxMode    = mode;

    uart->rxHoldN = 0U;                         /* see uart.h: held bytes are dropped */
    (void)rx_start_flags(u, 0U);                /* waiting bytes: the DMA takes them at once */
    if (mode == UART_MODE_DMA_IDLE_ONLY) {
        uint32_t node = (uint32_t)(uintptr_t)&uart->dmaRxNode;
        uart->dmaRxNode = (uint32_t)(uintptr_t)buf0;    /* reloaded into CDAR every lap */
        dma_channel_start(cfg->dmaRx, DMA_CTR1_DINC, (uint32_t)(uintptr_t)&u->RDR,
                          (uint32_t)(uintptr_t)buf0, size,
                          node & DMA_CLBAR_LBA, DMA_CLLR_UDA | (node & DMA_CLLR_LA),
                          DMA_CCR_TCIE | DMA_CCR_HTIE | DMA_IT_ERRORS);
    } else {
        packet_block_start(uart);
    }
    cr_set(&u->CR3, USART_CR3_DMAR | USART_CR3_EIE);
    cr_set(&u->CR1, CR1_RX_IT);
    return Bare_OK;
}

BareM_StatusTypeDef UART_StartReceiveToIdle_DMA(UART_Driver *uart, uint8_t *buf0, uint8_t *buf1,
                                                uint32_t size)
{
    return start_rx_dma(uart, buf0, buf1, size, UART_MODE_DMA_IDLE);
}

BareM_StatusTypeDef UART_StartReceiveToIdleOnly_DMA(UART_Driver *uart, uint8_t *buf, uint32_t size)
{
    return start_rx_dma(uart, buf, NULL, size, UART_MODE_DMA_IDLE_ONLY);
}

BareM_StatusTypeDef UART_StopReceiveToIdle_DMA(UART_Driver *uart)
{
    if (uart == NULL) {
        return Bare_ERROR;
    }
    UART_AbortReceive(uart);
    return Bare_OK;
}

/* Packet mode: packet of n bytes finished in rxBuf, channel halted. Switch to the other
 * buffer and restart the DMA FIRST, then hand the finished buffer over.
 *
 *   time ->   [ packet A into buf0 ][ packet B into buf1 ][ packet C into buf0 ] ...
 *   callback               (buf0, A)             (buf1, B)
 *   buf0 untouched from callback(A) until packet C starts, i.e. during all of packet B.
 *
 * Between halt and restart only a few microseconds pass; a byte arriving then simply
 * waits in the RX FIFO (8 places) and the restarted DMA takes it. */
static void packet_done(UART_Driver *uart, uint32_t n)
{
    uint8_t *done = uart->rxBuf;
    uint32_t k    = uart->rxPingIdx ^ 1U;

    uart->rxPingIdx = k;
    uart->rxBuf     = uart->rxPing[k];
    packet_block_start(uart);
    UART_RxCpltCallback_DMA(uart, done, n);     /* may stop the reception */
}

/* At IDLE: let the DMA empty the RX FIFO first (a few us at most), so the last bytes of
 * the packet are in memory before they are counted.
 * Normally the loop ends at once: the DMA takes a byte within a fraction of a
 * microsecond, and IDLE only comes one frame time after the last byte. The bound
 * (RX_DRAIN_LOOPS) only matters if the DMA were stuck; the reception is not lost then,
 * the DMA keeps receiving on its own. */
static void rx_dma_settle(USART_TypeDef *u)
{
    for (uint32_t i = 0U; (i < RX_DRAIN_LOOPS) && ((u->ISR & USART_ISR_RXNE_RXFNE) != 0U); i++) {
    }
}

/* Packet mode, line idle: end of a short packet.
 * First read: a quick "anything since the last packet?" check, so an IDLE that follows a
 * full packet (already handed over by the DMA interrupt) does not halt the DMA for
 * nothing. The count actually used is the second one, read after the halt: it cannot
 * change any more. A byte arriving between the two reads came after the line went idle,
 * so it belongs to the next packet - and that is where it goes. */
static void packet_idle(UART_Driver *uart)
{
    DMA_Channel_TypeDef *ch = uart->config->dmaRx;
    const uint32_t size = uart->rxSize;

    if (dma_remaining(ch) == size) {
        return;                                 /* nothing since the last packet */
    }
    uint32_t n = size - dma_channel_halt(ch);   /* exact count, channel stopped */
    if (n > 0U) {
        packet_done(uart, n);                   /* n == size: full at the same moment */
    } else {
        packet_block_start(uart);
    }
}

/* Stream mode: hand over the bytes written since the last call (two calls on a wrap).
 * The bytes handed over stay in the ring, and the DMA keeps writing: they are valid
 * until the DMA comes around to them again, i.e. for at least half a ring of new bytes
 * (this function runs at every half ring). The callback must copy them in that time;
 * an overwrite is not detected (see "How long the data ... stays valid" in uart.h).
 *
 *   pos  = where the DMA writes next   = size - BNDT
 *   last = where the application stopped reading (rxReadIdx)
 *
 *   no wrap  (pos > last):   ring:  . . . [last ........ pos) . . .
 *                            -> one callback: &ring[last], pos - last
 *   wrap     (pos < last):   ring:  [0 .. pos) . . . . . [last .. size)
 *                            -> callback 1: &ring[last], size - last   (older bytes)
 *                            -> callback 2: &ring[0],    pos           (newer bytes)
 *
 * Example from the board test (64-byte ring, 15-byte messages): the 5th message came as
 * 4 bytes at offset 60 (callback 1, end of the ring) + 11 bytes at offset 0 (callback 2).
 * So a callback gives a CHUNK, not a message: the application finds message boundaries
 * in the data (length, end marker, COBS). IDLE only makes the delivery sooner.
 * pos == size can be read for an instant at the end of a lap (before BNDT reloads):
 * it is the same place as 0. */
static void stream_flush(UART_Driver *uart)
{
    const uint32_t size = uart->rxSize;
    uint32_t pos  = size - dma_remaining(uart->config->dmaRx);
    uint32_t last = uart->rxReadIdx;

    if (pos >= size) {
        pos = 0U;                               /* block just completed, BNDT reloading */
    }
    if (pos == last) {
        return;
    }
    uart->rxReadIdx = pos;                      /* before the callbacks: they may stop */
    if (pos > last) {
        UART_RxCpltCallback_DMA(uart, &uart->rxBuf[last], pos - last);
    } else {
        UART_RxCpltCallback_DMA(uart, &uart->rxBuf[last], size - last);
        if ((pos > 0U) && (uart->rxMode == UART_MODE_DMA_IDLE_ONLY)) {
            UART_RxCpltCallback_DMA(uart, uart->rxBuf, pos);
        }
    }
}

/* =========================================================================
 *  Interrupt handlers
 * ========================================================================= */

/* USART interrupt. One entry can have several causes at once; they are handled in this
 * order:
 *   1. receive: interrupt mode -> empty the FIFO; DMA modes -> only report errors
 *      (the DMA moves the bytes itself);
 *   2. line idle -> end of a packet (all three receive modes);
 *   3. transmit: interrupt mode -> refill the FIFO; TC -> end of an interrupt or DMA
 *      transmission.
 * Receive comes first because it is the one that can lose data if it waits. */
void UART_IRQHandler(UART_Driver *uart)
{
    USART_TypeDef *u = uart->config->usart;

    /* ---- Receive ---- */
    if (uart->rxMode == UART_MODE_INTERRUPT) {
        rx_it_drain(uart, u);
    } else if (is_dma_rx(uart->rxMode)) {
        uint32_t isr = u->ISR;                  /* the DMA keeps the byte: only report */
        if ((isr & ISR_RX_ERRORS) != 0U) {
            u->ICR = ICR_RX_ERRORS;
            uart->rx_errors++;
            fail(uart, Bare_ERROR, isr);
            UART_ErrorCallback(uart);
        }
    }

    /* ---- Line idle: end of a packet ---- */
    if (((u->ISR & USART_ISR_IDLE) != 0U) && ((u->CR1 & USART_CR1_IDLEIE) != 0U)) {
        u->ICR = USART_ICR_IDLECF;
        if (uart->rxMode == UART_MODE_INTERRUPT) {
            rx_it_drain(uart, u);               /* the last 1..3 bytes (below the threshold) */
            if ((uart->rxMode == UART_MODE_INTERRUPT) && (uart->rxCount > 0U)) {
                rx_it_complete(uart, u);        /* may re-arm */
            }
        } else if (uart->rxMode == UART_MODE_DMA_IDLE) {
            rx_dma_settle(u);
            packet_idle(uart);
        } else if (uart->rxMode == UART_MODE_DMA_IDLE_ONLY) {
            rx_dma_settle(u);
            stream_flush(uart);
        }
    }

    /* ---- Transmit (interrupt mode): refill the FIFO when it is empty ---- */
    uint32_t cr1 = u->CR1;
    uint32_t isr = u->ISR;
    if (((cr1 & USART_CR1_TXFEIE) != 0U) && ((isr & USART_ISR_TXFE) != 0U)) {
        uint32_t i = uart->txCount;
        const uint32_t size = uart->txSize;
        while ((i < size) && ((u->ISR & USART_ISR_TXE_TXFNF) != 0U)) {
            u->TDR = uart->txBuf[i++];
        }
        uart->txCount = i;
        u->ICR = USART_ICR_TXFECF;
        if (i >= size) {                        /* everything in the FIFO: wait for TC */
            u->CR1 = (u->CR1 & ~USART_CR1_TXFEIE) | USART_CR1_TCIE;
        }
    }
    if (((cr1 & USART_CR1_TCIE) != 0U) && ((isr & USART_ISR_TC) != 0U)) {
        u->ICR = USART_ICR_TCCF;
        stop_tx(uart);
        UART_TxCpltCallback(uart);              /* may start the next transmission */
    }
}

/* TX channel: all bytes handed to the FIFO -> wait for the last stop bit (USART TC).
 * The DMA's "complete" only means every byte left memory; up to 8 bytes are still in
 * the TX FIFO, so the end is signalled by the USART's TC, not here. */
void UART_DMA_TX_IRQHandler(UART_Driver *uart)
{
    DMA_Channel_TypeDef *ch  = uart->config->dmaTx;
    USART_TypeDef       *u   = uart->config->usart;
    uint32_t             csr = ch->CSR;

    if ((csr & DMA_FLAGS_ERRORS) != 0U) {
        fail(uart, Bare_ERROR, csr);
        stop_tx(uart);
        UART_ErrorCallback(uart);
        return;
    }
    if ((csr & DMA_CSR_TCF) != 0U) {
        ch->CFCR = DMA_CFCR_TCF | DMA_CFCR_HTF;
        uart->txCount = uart->txSize;
        cr_clear(&u->CR3, USART_CR3_DMAT);
        cr_set(&u->CR1, USART_CR1_TCIE);        /* the USART handler finishes the job */
    }
}

/* RX channel: packet mode -> buffer full; stream mode -> half / end of the buffer.
 * A DMA error (bad address, linked-list problem) stops the reception and is reported:
 * it would mean a wrong buffer pointer or a wrong instance setting, not line noise. */
void UART_DMA_RX_IRQHandler(UART_Driver *uart)
{
    DMA_Channel_TypeDef *ch  = uart->config->dmaRx;
    uint32_t             csr = ch->CSR;

    if ((csr & DMA_FLAGS_ERRORS) != 0U) {
        fail(uart, Bare_ERROR, csr);
        stop_rx(uart);
        UART_ErrorCallback(uart);
        return;
    }
    if ((csr & (DMA_CSR_TCF | DMA_CSR_HTF)) != 0U) {
        ch->CFCR = DMA_CFCR_TCF | DMA_CFCR_HTF;
        if (uart->rxMode == UART_MODE_DMA_IDLE) {
            if ((csr & DMA_CSR_TCF) != 0U) {
                (void)dma_channel_halt(ch);     /* finished: idle already, just reset */
                packet_done(uart, uart->rxSize);
            }
        } else if (uart->rxMode == UART_MODE_DMA_IDLE_ONLY) {
            stream_flush(uart);
        }
    }
}

/* =========================================================================
 *  Weak default callbacks: define your own with the same name to use them
 * ========================================================================= */

__attribute__((weak)) void UART_TxCpltCallback(UART_Driver *uart) { (void)uart; }
__attribute__((weak)) void UART_RxCpltCallback_IT(UART_Driver *uart, const uint8_t *data, uint32_t length)
{
    (void)uart; (void)data; (void)length;
}
__attribute__((weak)) void UART_RxCpltCallback_DMA(UART_Driver *uart, const uint8_t *data, uint32_t length)
{
    (void)uart; (void)data; (void)length;
}
__attribute__((weak)) void UART_ErrorCallback(UART_Driver *uart) { (void)uart; }

/* =========================================================================
 *  USART1 instance (Polarity Checker board: STLINK-V3 virtual COM port)
 *
 *  To add another USART in a future project (example: USART2, any free LPDMA channels):
 *    1. a LowLevelInit function: RCC clock of USART2 (APB1LENR) and of the GPIO port,
 *       the TX/RX pins in their alternate function (datasheet table), pull-up on RX,
 *       RCC_AHB1ENR_LPDMA1EN if DMA is used; and a LowLevelDeInit putting the pins
 *       back to analog (optional, NULL = pins left as they are);
 *    2. a const UART_HwConfig: USART2, USART2_IRQn, the two LPDMA channels and their
 *       IRQn, the request numbers (USART2_RX = 14, USART2_TX = 15 in ST's list order),
 *       the priority (same for the three interrupts);
 *    3. a UART_Driver uart2 = { .config = &..., .txState = UART_STATE_RESET, ... };
 *    4. the vector handlers: USART2_IRQHandler() calling UART_IRQHandler(&uart2), and
 *       the two LPDMA1_CHx_IRQHandler() calling the DMA handlers with &uart2;
 *    5. extern UART_Driver uart2; in uart.h.
 *  Channels already used here: LPDMA1 CH0/CH1 (SPI1), CH2/CH3 (USART1).
 * ========================================================================= */

/* LPDMA request numbers: order of ST's C5 request list (ADC1 = 0 ... SPI1_RX = 4,
 * SPI1_TX = 5 as used by the SPI driver ... USART1_RX = 12, USART1_TX = 13).
 * Confirmed on the board. */
#define LPDMA_REQUEST_USART1_RX 12U
#define LPDMA_REQUEST_USART1_TX 13U

/* Counterpart of Uart1_LowLevelInit for UART_DeInit(): PB6 / PB7 back to analog, no
 * pull (their reset state, lowest power). The GPIOB clock stays on (other pins use it). */
static void Uart1_LowLevelDeInit(void)
{
    gpio_set_pull(DBG_TX_PORT, DBG_TX_PIN, GPIO_PULL_NONE);
    gpio_set_pull(DBG_RX_PORT, DBG_RX_PIN, GPIO_PULL_NONE);
    gpio_set_mode(DBG_TX_PORT, DBG_TX_PIN, GPIO_MODE_ANALOG);
    gpio_set_mode(DBG_RX_PORT, DBG_RX_PIN, GPIO_MODE_ANALOG);
}

static void Uart1_LowLevelInit(void)
{
    /* 1. Clocks: GPIOB (TX, RX), LPDMA1, USART1 (APB2, kernel clock = PCLK2 by default) */
    RCC->AHB2ENR |= RCC_AHB2ENR_GPIOBEN;
    RCC->AHB1ENR |= RCC_AHB1ENR_LPDMA1EN;
    RCC->APB2ENR |= RCC_APB2ENR_USART1EN;
    (void)RCC->AHB1ENR;                         /* read back: clocks active */
    (void)RCC->APB2ENR;

    /* 2. PB6 = USART1_TX, PB7 = USART1_RX, AF7. Fast edges for the Mbaud rates.
     *    Pull-up on RX: the line idles high and does not float (false start bits)
     *    when the debugger is unplugged. */
    gpio_set_speed(DBG_TX_PORT, DBG_TX_PIN, GPIO_SPEED_HIGH);
    gpio_set_pull(DBG_RX_PORT, DBG_RX_PIN, GPIO_PULL_UP);
    gpio_set_af(DBG_TX_PORT, DBG_TX_PIN, DBG_UART_AF);
    gpio_set_af(DBG_RX_PORT, DBG_RX_PIN, DBG_UART_AF);
}

static const UART_HwConfig Uart1Config = {
    .usart        = USART1,
    .lowLevelInit   = Uart1_LowLevelInit,
    .lowLevelDeInit = Uart1_LowLevelDeInit,
    .irq          = USART1_IRQn,
    .dmaTx        = LPDMA1_CH2,
    .dmaTxRequest = LPDMA_REQUEST_USART1_TX,
    .dmaTxIrq     = LPDMA1_CH2_IRQn,
    .dmaRx        = LPDMA1_CH3,
    .dmaRxRequest = LPDMA_REQUEST_USART1_RX,
    .dmaRxIrq     = LPDMA1_CH3_IRQn,
    .irqPriority  = 4U,                         /* above SPI1 (5) */
};

UART_Driver uart1 = {
    .config  = &Uart1Config,
    .txState = UART_STATE_RESET,
    .rxState = UART_STATE_RESET,
};

/* Vector table entries (names from startup_stm32c551xx.c) */
void USART1_IRQHandler(void);
void LPDMA1_CH2_IRQHandler(void);
void LPDMA1_CH3_IRQHandler(void);

void USART1_IRQHandler(void)     { UART_IRQHandler(&uart1); }
void LPDMA1_CH2_IRQHandler(void) { UART_DMA_TX_IRQHandler(&uart1); }
void LPDMA1_CH3_IRQHandler(void) { UART_DMA_RX_IRQHandler(&uart1); }
