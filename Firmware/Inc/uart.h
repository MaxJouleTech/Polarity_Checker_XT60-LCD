/*
 *  ***  UART - bare-metal driver for STM32C5xx  ---  polling, interrupt and DMA modes  ***
 *
 *  This file: HOW TO USE the driver - everything needed to use it in a project.
 *  uart.c explains HOW IT WORKS INSIDE (only needed to change or debug the driver).
 *
 *  Plain-C port of the F4 driver (uart.c / uart.h, UART3 on STM32F469), rebuilt for
 *  the STM32C5 USART (ISR / ICR / RDR / TDR registers, PRESC, 8-byte FIFOs) and its LPDMA.
 *  Same organisation as the C5 SPI driver: one fixed hardware description in flash
 *  (UART_HwConfig), one driver instance per USART (UART_Driver), BareM status codes.
 *
 *  Designed for high baud rates (tested up to 9 Mbaud): at 5 Mbaud a byte arrives every
 *  2 us. The USART FIFOs are always on (8 bytes each way), so the receiver can wait up
 *  to 8 byte times (16 us at 5 Mbaud) for the CPU or the DMA before a byte is lost.
 *
 *  Instances supported: USART1, USART2, USART3, UART4, UART5 (LPUART1 has a different
 *  baud-rate formula: not supported). Kernel clock: the APB clock (PCLK), which is the
 *  reset selection in RCC_CCIPR1; UART_Init() returns Bare_ERROR for another source.
 *  The baud rate is computed from SystemCoreClock and the APB prescaler at UART_Init(),
 *  so call UART_Init() after the clock setup (and again if the clock changes).
 *  With PCLK = 144 MHz these rates are exact: 1, 2, 3, 4.5, 6, 9 Mbaud (9 = maximum).
 *  5 Mbaud gives 4.966 Mbaud (-0.7 %), within the 2 % the driver accepts.
 *
 *  Frame: 8 data bits, optional parity (then the frame is 9 bits, set automatically),
 *  1 / 0.5 / 2 / 1.5 stop bits, optional RTS/CTS flow control, oversampling 16 or 8,
 *  optional single-wire (half-duplex) mode.
 *
 *  POLLING functions:
 *  - UART_Transmit() returns when the last stop bit has left the pin (TC).
 *  - UART_Receive() returns when 'size' bytes have arrived, or after timeoutMs in total
 *    (then Bare_TIMEOUT, and *received tells how many bytes did arrive).
 *  - A byte received with an error (overrun, framing, noise, parity) ends UART_Receive()
 *    with Bare_ERROR; uart->last_error and uart->last_isr (copy of USART_ISR) are kept,
 *    and uart->rx_errors counts them. The error flags are cleared, so the next call works.
 *  - Bytes that arrive while nobody is receiving wait in the RX FIFO (up to 8); more are
 *    lost (overrun). UART_Receive() clears a stale overrun flag when it starts and keeps
 *    the waiting bytes. UART_FlushRx() discards them.
 *  - Every wait has a timeout: a driver function can never hang the program.
 *  - Timeouts count SysTick (tick_ms()): do not call polling functions from an
 *    interrupt with a higher priority than SysTick.
 *
 *  INTERRUPT functions are NON-BLOCKING: they start the transfer and return at once.
 *  They work per FIFO, not per byte: one transmit interrupt refills up to 8 bytes,
 *  one receive interrupt (FIFO half full, 4 bytes) empties everything waiting.
 *  - UART_Transmit_IT(): at the end (last stop bit sent, TC) the TX state is READY
 *    again and UART_TxCpltCallback(uart) is called.
 *    If a transmission is still running it returns Bare_BUSY at once (no waiting).
 *  - UART_ReceiveToIdle_IT(): a reception ends when 'size' bytes have arrived, or when
 *    the line goes idle (one frame time without a start bit) after at least one byte.
 *    Then the RX state is READY and UART_RxCpltCallback_IT(uart, data, length) is called.
 *    Re-arm inside the callback (allowed, the state is already READY) to keep listening.
 *    Bytes that arrive in between are kept. Example, 64-byte buffer, data still coming:
 *    when byte 64 is stored, bytes 65, 66, 67 may already wait inside the USART. Before
 *    calling you, the driver copies them into a small 8-byte array of its own (rxHold,
 *    inside the uart1 structure). When you re-arm, it puts them at the start of your
 *    next buffer, before anything newer: no byte lost, order kept. This also empties
 *    the USART's 8-byte receive memory, so it has all 8 places free while your callback
 *    runs. TIME LIMIT: the callback runs inside
 *    the interrupt while bytes keep arriving, and must return before the FIFO is full
 *    again: 8 byte times = 16 us at 5 Mbaud, 8.9 us at 9 Mbaud, 690 us at 115200.
 *    memcpy() of 64 bytes takes under 1 us; a byte-by-byte loop at -O0 about 14 us.
 *    For longer work: give the next buffer, set a flag, process in the main loop.
 *  - Receive error (overrun, framing, noise, parity): the reception goes on but starts
 *    again at the beginning of the buffer (the packet is corrupt, as in the F4 driver);
 *    rx_errors, last_error, last_isr are updated and UART_ErrorCallback(uart) is called.
 *  - The buffers must stay valid until the callback (not a local array of a function
 *    that has returned). The callback's 'data' is the buffer given to the call.
 *  - Callbacks run in interrupt context: keep them short (copy the data, set a flag).
 *    Inside a callback only the _IT / _DMA functions may be used, not the polling ones.
 *  - UART_AbortTransmit() / UART_AbortReceive() stop a running transfer (no callback).
 *  - TX and RX are independent: for example a polling UART_Transmit() while a
 *    UART_ReceiveToIdle_IT() is listening is fine.
 *  - Interrupt priority: irqPriority in the instance config (USART1: 4), same for the
 *    USART and its two LPDMA channels.
 *  - Above about 1 Mbaud prefer the DMA functions: the interrupt ones then use a large
 *    part of the CPU (one interrupt every 4 bytes = every 8 us at 5 Mbaud).
 *
 *  DMA functions (LPDMA, one channel per direction) are NON-BLOCKING. The RX channel has
 *  high priority on the LPDMA (above the display's SPI channels):
 *  - UART_Transmit_DMA(): the DMA feeds the TX FIFO; at the end (last stop bit sent) the
 *    TX state is READY and UART_TxCpltCallback(uart) is called, as in interrupt mode.
 *    Up to 65 535 bytes per call. Bare_BUSY at once if a transmission is running.
 *  - UART_StartReceiveToIdle_DMA(uart, buf0, buf1, size)  - PACKET mode
 *    Two buffers of 'size' bytes, used in turn (ping-pong). A packet ends when 'size'
 *    bytes have arrived or when the line goes idle. The driver then restarts the DMA on
 *    the OTHER buffer first (a few microseconds, covered by the FIFO), and only then
 *    calls UART_RxCpltCallback_DMA(uart, buf, length) with the finished one. That buffer
 *    stays untouched until the following packet ends: use or copy it before then.
 *    No re-arming: packets keep coming until UART_StopReceiveToIdle_DMA().
 *  - UART_StartReceiveToIdleOnly_DMA(uart, buf, size)  - STREAM mode
 *    buf is a circular buffer that the DMA fills forever. New bytes are handed over by
 *    UART_RxCpltCallback_DMA(uart, data, length) when the line goes idle, and also when
 *    the DMA reaches half and end of the buffer. These are only moments of DELIVERY:
 *    a chunk is not a message. Find message boundaries in the data (see above). When the new bytes wrap around the end
 *    of the buffer, the callback is called twice (end part, then start part).
 *    The callback must have run before the DMA comes back to unread data: half the
 *    buffer's time. Size: 256 bytes = 256 us at 5 Mbaud for each half, plenty for a
 *    copy in the callback; if the main loop reads the ring directly instead, the
 *    buffer must cover the main loop's longest delay (e.g. 20 ms = 10 KB at 5 Mbaud).
 *  - UART_StopReceiveToIdle_DMA() stops either receive mode.
 *  - Starting a DMA reception throws away the bytes still in the driver's rxHold array
 *    (bytes received after the last interrupt reception finished, if it was not
 *    re-armed). UART_Receive() and UART_ReceiveToIdle_IT() use them first instead.
 *  - Receive errors in DMA mode: the byte is still stored by the DMA; rx_errors,
 *    last_error, last_isr are updated and UART_ErrorCallback(uart) is called.
 *  - DMA buffers must be in RAM and stay valid while the DMA uses them.
 */
/*
 *  ---------------------------------------------------------------------------------
 *  QUICK START (uart1 = USART1 on this board; every function returns a BareM status)
 *  ---------------------------------------------------------------------------------
 *  Setup, once, after the clock:
 *      UART_Init(&uart1, &UART_LINE_8N1(115200));
 *
 *  1. Polling - simplest, the CPU waits:
 *      UART_Transmit(&uart1, (const uint8_t *)"hello\r\n", 7, 100);     // 100 ms max
 *      uint8_t c;  uint32_t got;
 *      if (UART_Receive(&uart1, &c, 1, &got, 1000) == Bare_OK) { ... }  // 1 s max
 *
 *  2. Interrupt - non-blocking, for low and medium baud rates:
 *      static uint8_t rx[64];
 *      void UART_RxCpltCallback_IT(UART_Driver *u, const uint8_t *d, uint32_t n)
 *      {
 *          memcpy(my_copy, d, n);  my_len = n;          // short: copy + flag
 *          UART_ReceiveToIdle_IT(u, rx, sizeof rx, 0);  // keep listening
 *      }
 *      UART_ReceiveToIdle_IT(&uart1, rx, sizeof rx, 0);   // start
 *      UART_Transmit_IT(&uart1, msg, len);                // msg must stay valid
 *
 *  3. DMA packet mode - one callback per packet (ends when full or line quiet):
 *      static uint8_t pa[64], pb[64];
 *      void UART_RxCpltCallback_DMA(UART_Driver *u, const uint8_t *d, uint32_t n)
 *      {
 *          memcpy(my_copy, d, n);  my_len = n;          // d stays valid during the
 *      }                                                // whole next packet
 *      UART_StartReceiveToIdle_DMA(&uart1, pa, pb, sizeof pa);   // runs until Stop
 *
 *  4. DMA stream mode - continuous data, any message length, framing in the data:
 *      static uint8_t ring[256];
 *      void UART_RxCpltCallback_DMA(UART_Driver *u, const uint8_t *d, uint32_t n)
 *      {
 *          append_and_look_for_end_marker(d, n);       // chunks, may be split anywhere
 *      }
 *      UART_StartReceiveToIdleOnly_DMA(&uart1, ring, sizeof ring);
 *      UART_Transmit_DMA(&uart1, msg, len);               // msg must stay valid
 *
 *  Which one: polling for tests and simple tools; interrupt up to about 1 Mbaud;
 *  DMA packet for short messages that end with a pause (MCU to MCU); DMA stream for
 *  a PC through a USB adapter (it pauses inside messages), large or framed data.
 *
 *  WHAT DECIDES WHERE A MESSAGE ENDS - important when choosing:
 *    - interrupt and DMA PACKET mode: the line pause (IDLE, one frame of silence) or
 *      the buffer size, whichever comes first. A sender that pauses in the middle of
 *      a message (USB-serial adapters do) splits it into several packets.
 *    - DMA STREAM mode: NOT the pause. IDLE (and half / end of the ring) only makes
 *      the driver hand over the bytes received so far, sooner; the chunks can be cut
 *      anywhere. The end of a message must come from the DATA itself: a length field,
 *      an end marker ('\n' for text) or COBS framing (0x00) for binary.
 *    - exactly N bytes whatever the pauses: UART_Receive(..., N, ...) (polling, never
 *      looks at IDLE), or stream mode counting bytes in the callback (non-blocking).
 *    - Modbus RTU (message end = 3.5 characters of silence, not 1): IDLE ends too
 *      early; it would need the USART receiver timeout (RTOR), not in this driver.
 *
 *  HOW LONG THE DATA GIVEN TO A CALLBACK STAYS VALID - and who protects it.
 *  The driver never copies your data; before calling you it only makes sure the
 *  reception that continues does not write over the bytes it is giving you:
 *    - INTERRUPT mode: data = your buffer. After the callback nothing writes into it
 *      any more: it stays valid until YOU give it again to UART_ReceiveToIdle_IT().
 *      If you re-arm with the same buffer in the callback, copy the data first.
 *    - DMA PACKET mode: data = one of your two buffers. Before calling you, the driver
 *      has already pointed the DMA at the OTHER buffer. Yours is rewritten only when
 *      the packet after the next one starts: it stays valid while the NEXT packet is
 *      being received. How long that is depends on the next packet:
 *        next packet full (64 bytes at 5 Mbaud): 64 x 2 us = at least 128 us;
 *        next packet 1 byte, then a short pause: only a few microseconds.
 *      So if short packets can follow each other quickly, copy inside the callback
 *      too; if the other side waits for your answer before sending again (command /
 *      reply), the buffer stays valid until you answer.
 *    - DMA STREAM mode: data = a piece of your ring. There is only one ring, so the
 *      driver cannot move the DMA anywhere else: it keeps writing, in a circle, while
 *      your callback runs. The bytes you were given are overwritten when the DMA has
 *      gone once around the ring and reaches them again. Because you are called every
 *      half ring, you have at least the time to receive HALF A RING of new bytes:
 *        256-byte ring:  128 bytes x 2 us = 256 us at 5 Mbaud, 11 ms at 115200.
 *      Copy inside the callback (memcpy of 128 bytes: about 1 us). If interrupts are
 *      ever blocked longer than that, old bytes are overwritten SILENTLY: the driver
 *      does not detect it. Size the ring for the longest delay of your program.
 *
 *  STOPPING. UART_StopReceiveToIdle_DMA(), UART_AbortReceive() and UART_DeInit() stop
 *  a reception WITHOUT a final callback. During a reception you get the callback at
 *  idle, at half / end of the ring (stream) or when a buffer is full (packet) - but
 *  bytes that arrived after the last of those callbacks and before you stop are NOT
 *  handed over: they are dropped. Normally there are none (the line went idle first,
 *  so they were delivered). Stopping in the middle of incoming data loses the last
 *  few. Same behaviour as the F469 driver's StopReceiveToIdle_DMA.
 *  A stream-mode reception never stops by itself: only these calls, or a DMA error
 *  (wrong buffer address, bad setting: UART_ErrorCallback). Line errors (framing,
 *  noise, overrun) and silence do not stop it.
 *
 *  Switching off: UART_DeInit(&uart1) stops everything, resets the USART, removes its
 *  clock and interrupts, and gives the pins back (analog, lowest power). UART_Init()
 *  starts it again.
 *  One callback name serves both DMA modes: use only one DMA receive mode at a time
 *  per instance, or tell them apart in the callback with a variable of your own.
 *  Debugging: uart1.last_error, uart1.last_isr, uart1.rx_errors, uart1.baudActual.
 */
#ifndef UART_H
#define UART_H

#include <stdint.h>
#include "stm32c5xx.h"
#include "BareM_Def.h"
#include "board.h"

/* ---- Line settings ---------------------------------------------------------- */

typedef enum {
    UART_PARITY_NONE = 0U,
    UART_PARITY_EVEN,
    UART_PARITY_ODD
} UART_Parity;

typedef enum {                          /* values = CR2.STOP field */
    UART_STOP_1   = 0U,
    UART_STOP_0_5 = 1U,
    UART_STOP_2   = 2U,
    UART_STOP_1_5 = 3U
} UART_StopBits;

typedef enum {
    UART_FLOW_NONE    = 0U,
    UART_FLOW_RTS     = 1U,             /* values = CR3.RTSE (bit 8) and CTSE (bit 9) */
    UART_FLOW_CTS     = 2U,
    UART_FLOW_RTS_CTS = 3U
} UART_FlowControl;

typedef enum {
    UART_OVERSAMPLING_16 = 0U,          /* more tolerant to clock errors (default) */
    UART_OVERSAMPLING_8  = 1U           /* allows twice the baud rate */
} UART_OverSampling;

typedef struct {
    uint32_t          baudRate;
    UART_Parity       parity;
    UART_StopBits     stopBits;
    UART_FlowControl  flowControl;
    UART_OverSampling overSampling;
    uint32_t          singleWire;       /* 1 = half-duplex on the TX pin: the receiver also
                                           hears what is sent (self-test, single-wire bus).
                                           The USART releases TX when not sending: the pin
                                           needs a pull-up (internal or external). */
} UART_LineConfig;

/* The usual setting: UART_Init(&uart1, &UART_LINE_8N1(115200)) */
#define UART_LINE_8N1(baud)  ((UART_LineConfig){ .baudRate = (baud), .parity = UART_PARITY_NONE, \
                                                 .stopBits = UART_STOP_1, .flowControl = UART_FLOW_NONE, \
                                                 .overSampling = UART_OVERSAMPLING_16, .singleWire = 0U })

/* ---- Driver ----------------------------------------------------------------- */

/* State of each direction (TX and RX are independent, as in the F4 driver) */
typedef enum {
    UART_STATE_RESET = 0,               /* UART_Init() not called yet */
    UART_STATE_READY,
    UART_STATE_BUSY                     /* a transfer is running in this direction */
} UART_State;

/* How the running transfer of a direction is done (as rxMode / txMode in the F4 driver) */
typedef enum {
    UART_MODE_NONE = 0,                 /* nothing running */
    UART_MODE_POLLING,
    UART_MODE_INTERRUPT,
    UART_MODE_DMA,                      /* transmit by DMA */
    UART_MODE_DMA_IDLE,                 /* receive: packet mode (two buffers) */
    UART_MODE_DMA_IDLE_ONLY             /* receive: stream mode (circular buffer) */
} UART_Mode;

typedef void (*UART_LowLevelInitFn)(void);

/* Hardware description of one USART instance (fixed, lives in flash) */
typedef struct {
    USART_TypeDef        *usart;            /* USART1, USART2, USART3, UART4 or UART5 */
    UART_LowLevelInitFn   lowLevelInit;     /* clocks (USART, GPIO, LPDMA), TX/RX (RTS/CTS) pins */
    UART_LowLevelInitFn   lowLevelDeInit;   /* pins back to analog (NULL: pins left as they
                                               are). Shared clocks (GPIO, LPDMA) stay on. */
    IRQn_Type             irq;              /* USARTx_IRQn */
    DMA_Channel_TypeDef  *dmaTx;            /* LPDMA channel for TX (NULL: no DMA) */
    uint32_t              dmaTxRequest;     /* LPDMA request number of USARTx_TX */
    IRQn_Type             dmaTxIrq;
    DMA_Channel_TypeDef  *dmaRx;            /* LPDMA channel for RX (NULL: no DMA) */
    uint32_t              dmaRxRequest;     /* LPDMA request number of USARTx_RX */
    IRQn_Type             dmaRxIrq;
    uint32_t              irqPriority;      /* NVIC priority of the USART and DMA interrupts */
} UART_HwConfig;

/* One driver instance per USART */
typedef struct {
    const UART_HwConfig           *config;
    volatile UART_State            txState;
    volatile UART_State            rxState;
    uint32_t                       baudActual;  /* baud rate really obtained (rounding) */
    volatile BareM_StatusTypeDef   last_error;  /* last failure (Bare_OK if none yet) */
    volatile uint32_t              last_isr;    /* USART_ISR (or LPDMA CSR) at that failure */
    volatile uint32_t              rx_errors;   /* received bytes with an error, total */

    /* Transfer in progress (used by the interrupt handlers) */
    volatile UART_Mode             txMode;
    volatile UART_Mode             rxMode;
    const uint8_t * volatile       txBuf;
    volatile uint32_t              txSize;
    volatile uint32_t              txCount;     /* bytes handed to the USART so far */
    uint8_t * volatile             rxBuf;       /* buffer being filled */
    volatile uint32_t              rxSize;
    volatile uint32_t              rxCount;     /* interrupt mode: bytes stored so far */
    volatile uint32_t              rxReadIdx;   /* stream mode: next unread byte in rxBuf */
    uint8_t                        rxHold[8];   /* interrupt mode: FIFO bytes moved out
                                                   before the callback, for the next buffer */
    volatile uint32_t              rxHoldN;
    uint8_t * volatile             rxPing[2];   /* packet mode: the two buffers */
    volatile uint32_t              rxPingIdx;   /* packet mode: index of rxBuf in rxPing */
    uint32_t                       dmaRxNode;   /* stream mode: linked-list item of the RX
                                                   channel (destination reloaded each lap) */
} UART_Driver;

/* ---- Setup ------------------------------------------------------------------ */

/* Configure and enable the USART (TX and RX, FIFOs on). Bare_ERROR: bad parameter,
 * baud rate impossible with this clock, or kernel clock not PCLK. Bare_TIMEOUT: the
 * USART did not acknowledge the enable. May be called again to change the settings
 * (both directions must be idle). */
BareM_StatusTypeDef UART_Init(UART_Driver *uart, const UART_LineConfig *line);

/* Switch the USART off completely, for low power or to reuse its pins:
 *   1. a running transfer is stopped (no callback), both directions;
 *   2. USART, its interrupt and its two DMA interrupts disabled, nothing left pending;
 *   3. its two LPDMA channels halted and cleared (other channels untouched);
 *   4. the USART is reset through RCC (all registers to reset values), clock off;
 *   5. lowLevelDeInit(): pins to analog;
 *   6. states RESET: every call returns Bare_ERROR until UART_Init() again.
 * The diagnostic counters (rx_errors, last_error, last_isr) are kept.
 * Call it from the main loop, not from a callback. Calling it twice is harmless. */
BareM_StatusTypeDef UART_DeInit(UART_Driver *uart);

UART_State UART_GetTxState(const UART_Driver *uart);
UART_State UART_GetRxState(const UART_Driver *uart);

/* Throw away every byte received and not yet read (in the USART's receive memory and in
 * the driver's rxHold array) and clear the error flags */
void UART_FlushRx(UART_Driver *uart);

/* ---- Polling mode ----------------------------------------------------------- */

BareM_StatusTypeDef UART_Transmit(UART_Driver *uart, const uint8_t *data, uint32_t size,
                                  uint32_t timeoutMs);

/* 'received' may be NULL. On Bare_OK it equals size. */
BareM_StatusTypeDef UART_Receive(UART_Driver *uart, uint8_t *data, uint32_t size,
                                 uint32_t *received, uint32_t timeoutMs);

/* ---- Interrupt mode: non-blocking --------------------------------------------- */

BareM_StatusTypeDef UART_Transmit_IT(UART_Driver *uart, const uint8_t *data, uint32_t size);

/* waitIfBusy = 1: if a reception is running, wait up to 10 ms for it to end (as the
 * F4 driver), then Bare_BUSY. waitIfBusy = 0: Bare_BUSY at once. */
BareM_StatusTypeDef UART_ReceiveToIdle_IT(UART_Driver *uart, uint8_t *data, uint32_t size,
                                          uint32_t waitIfBusy);

/* Stop a running interrupt or DMA transfer at once, back to READY, no callback.
 * A transmission is cut after the byte on the wire (the TX FIFO is emptied).
 * A reception drops the bytes waiting in the RX FIFO. */
void UART_AbortTransmit(UART_Driver *uart);
void UART_AbortReceive(UART_Driver *uart);

/* ---- DMA mode: non-blocking ------------------------------------------------------ */

BareM_StatusTypeDef UART_Transmit_DMA(UART_Driver *uart, const uint8_t *data, uint32_t size);
BareM_StatusTypeDef UART_StartReceiveToIdle_DMA(UART_Driver *uart, uint8_t *buf0, uint8_t *buf1,
                                                uint32_t size);
BareM_StatusTypeDef UART_StartReceiveToIdleOnly_DMA(UART_Driver *uart, uint8_t *buf, uint32_t size);
BareM_StatusTypeDef UART_StopReceiveToIdle_DMA(UART_Driver *uart);

/* Weak callbacks: define a function with the same name in your code to use one.
 * Use 'uart' to tell instances apart (uart == &uart1 ...). */
void UART_TxCpltCallback(UART_Driver *uart);
void UART_RxCpltCallback_IT(UART_Driver *uart, const uint8_t *data, uint32_t length);
void UART_RxCpltCallback_DMA(UART_Driver *uart, const uint8_t *data, uint32_t length);
void UART_ErrorCallback(UART_Driver *uart);

/* Interrupt service, called from the vector handlers at the end of uart.c */
void UART_IRQHandler(UART_Driver *uart);
void UART_DMA_TX_IRQHandler(UART_Driver *uart);
void UART_DMA_RX_IRQHandler(UART_Driver *uart);

/* ---- Instances (defined at the end of uart.c) ------------------------------- */

extern UART_Driver uart1;   /* USART1: PB6 = TX, PB7 = RX (AF7), STLINK-V3 virtual COM port,
                               LPDMA1 channel 2 = TX, channel 3 = RX (0 and 1: SPI1) */

#endif /* UART_H */
