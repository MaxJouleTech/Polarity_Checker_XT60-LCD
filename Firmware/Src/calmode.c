/*
 *  ***  Calibration mode: commands from a PC terminal over the UART  ---  see calmode.h  ***
 *
 *  Data path:
 *    PC -> USART1 (9600) -> DMA stream mode into rx_ring (driver, never stops)
 *       -> UART_RxCpltCallback_DMA (interrupt): bytes appended to 'line' until CR / LF,
 *          then the finished line is copied to 'cmd' and cmd_ready = 1
 *       -> CalMode_Poll (main loop): the command is decoded and executed
 *  Only the copy happens in the interrupt; all the work (and the replies) is done in
 *  the main loop. One command is handled at a time: a line arriving while the previous
 *  one is still waiting is dropped (a person typing cannot be that fast).
 *
 *  Adding a point takes 3 s: CalMode_OnMeasure() collects the next 30 readings (one
 *  every 100 ms), all of them must be "polarity OK". Their average is the "measured"
 *  value of the point; the PC's value is the "true" one (calib.c fits the line).
 */
#include <stdint.h>
#include "calmode.h"
#include "calib.h"
#include "uart.h"
#include "ui.h"
#include "clock.h"
#include "lvgl.h"               /* lv_snprintf (integer formatting, no float printf) */

#define CAL_BAUD            9600U
#define CAL_AVG_COUNT       30U     /* readings per point: 30 x 100 ms = 3 s */
#define SAVED_SHOW_MS       (UI_CAL_SAVED_MS + 40U)    /* ring fully erased, then main screen */
#define RX_RING_SIZE        64U     /* stream-mode ring: half = 32 bytes = 33 ms at 9600 */
#define CMD_LINE_MAX            32U     /* longest command line, incl. the end 0 */
#define TX_WAIT_MS          300U    /* longest wait for the previous reply to be sent */

/* ---- Reception (interrupt side) ---- */
static uint8_t           rx_ring[RX_RING_SIZE];
static char              line[CMD_LINE_MAX];        /* line being typed */
static uint32_t          line_len;
static uint32_t          line_skip;             /* line too long: ignore it until CR / LF */
static char              cmd[CMD_LINE_MAX];         /* finished line, for the main loop */
static volatile uint32_t cmd_ready;
static volatile uint32_t too_long;              /* a line longer than CMD_LINE_MAX was dropped */

/* ---- Calibration state (main loop side) ---- */
static char      tx[112];                       /* reply being sent (DMA reads it) */
static uint32_t  mode_on;                       /* calibration screen shown */
static uint32_t  collecting;                    /* readings still to average (0 = idle) */
static int32_t   pending_mv;                    /* value sent by the PC for this point */
static float     sum_mv;
static uint32_t  sum_n;
static uint32_t  saved_pending;                 /* "saved" shown, leaving mode soon */
static uint32_t  saved_at;

/* =========================================================================
 *  Reception: whole lines out of the byte stream
 * ========================================================================= */

/* Called by the UART driver (interrupt) with the bytes received since the last call.
 * They can be cut anywhere: a line may come in several pieces, or two lines in one. */
void UART_RxCpltCallback_DMA(UART_Driver *uart, const uint8_t *data, uint32_t length)
{
    (void)uart;
    for (uint32_t i = 0U; i < length; i++) {
        char c = (char)data[i];
        if ((c == '\r') || (c == '\n')) {               /* end of a line */
            if ((line_skip == 0U) && (line_len > 0U) && (cmd_ready == 0U)) {
                for (uint32_t k = 0U; k < line_len; k++) {
                    cmd[k] = line[k];
                }
                cmd[line_len] = '\0';
                cmd_ready = 1U;
            }
            line_len  = 0U;                             /* CR LF: the LF finds an empty line */
            line_skip = 0U;
        } else if (line_skip == 0U) {
            if (line_len < (CMD_LINE_MAX - 1U)) {
                line[line_len++] = c;
            } else {
                line_skip = 1U;                         /* too long: not a command */
                line_len  = 0U;
                too_long  = 1U;
            }
        }
    }
}

/* =========================================================================
 *  Small helpers
 * ========================================================================= */

/* Send one reply line (non-blocking; waits only if the previous one is still going) */
static void reply(const char *text)
{
    uint32_t t0 = tick_ms();
    while ((UART_GetTxState(&uart1) == UART_STATE_BUSY) && ((tick_ms() - t0) < TX_WAIT_MS)) {
    }
    uint32_t n = 0U;
    while ((text[n] != '\0') && (n < (sizeof tx - 1U))) {
        tx[n] = text[n];
        n++;
    }
    if (n > 0U) {
        (void)UART_Transmit_DMA(&uart1, (const uint8_t *)tx, n);
    }
}

/* mV -> "24.00" (2 decimals like the display and the usual meters, rounded to 10 mV,
 * sign only if negative) */
static void fmt_mv(char *buf, uint32_t size, int32_t mv)
{
    uint32_t a = (uint32_t)((mv < 0) ? -mv : mv);
    a = (a + 5U) / 10U;                                 /* in 10 mV steps */
    lv_snprintf(buf, size, "%s%lu.%02lu", ((mv < 0) && (a != 0U)) ? "-" : "",
                (unsigned long)(a / 100U), (unsigned long)(a % 100U));
}

/* "24", "24.0", "24.00", "24,00" (up to 3 decimals), also with a final "V" -> mV.
 * Returns 0 if not a number in that form. */
static uint32_t parse_volts(const char *s, int32_t *mv)
{
    uint32_t v = 0U;
    uint32_t digits = 0U;
    uint32_t dec = 0U;

    while (*s == ' ') { s++; }
    while ((*s >= '0') && (*s <= '9')) {
        if (digits++ >= 3U) { return 0U; }             /* more than 999 V: not a voltage */
        v = (v * 10U) + (uint32_t)(*s++ - '0');
    }
    v *= 1000U;
    if ((*s == '.') || (*s == ',')) {
        s++;
        uint32_t scale = 100U;
        while ((*s >= '0') && (*s <= '9')) {
            if (dec < 3U) { v += (uint32_t)(*s - '0') * scale; scale /= 10U; }
            dec++;
            s++;
        }
    }
    while (*s == ' ') { s++; }
    if (*s == 'V') {                                    /* unit allowed: "24.00 V" */
        s++;
        while (*s == ' ') { s++; }
    }
    if ((*s != '\0') || ((digits == 0U) && (dec == 0U))) {
        return 0U;
    }
    *mv = (int32_t)v;
    return 1U;
}

/* Upper case, spaces removed at both ends, in place */
static char *tidy(char *s)
{
    while (*s == ' ') { s++; }
    char *e = s;
    for (char *p = s; *p != '\0'; p++) {
        if ((*p >= 'a') && (*p <= 'z')) { *p = (char)(*p - 'a' + 'A'); }
        if (*p != ' ') { e = p + 1; }
    }
    *e = '\0';
    return s;
}

static void refuse(const char *why)
{
    char t[96];
    ui_cal_status("refused", UI_CAL_RED);
    lv_snprintf(t, sizeof t, "refused: %s\r\n", why);
    reply(t);
}

/* =========================================================================
 *  Commands
 * ========================================================================= */

static void enter_mode(void)
{
    if (mode_on == 0U) {
        mode_on = 1U;
        ui_cal_mode(true);
    }
    Cal_ClearPoints();
    collecting    = 0U;
    saved_pending = 0U;
    ui_cal_title(0U);
    ui_cal_status("0 / 4 points", UI_CAL_GREY);
}

static void cmd_point(int32_t mv)
{
    char v[16];
    char t[64];

    if (mode_on == 0U) {
        enter_mode();
        reply("calibration mode\r\n");
    }
    if (collecting != 0U) {
        reply("busy: still measuring the previous point\r\n");
        return;
    }
    saved_pending = 0U;
    switch (Cal_CheckTrue(mv)) {                /* what can be refused without measuring */
    case CAL_ERR_FULL:  refuse("already 4 points (SAVE, or CAL to start again)"); return;
    case CAL_ERR_RANGE: refuse("outside 5.00 .. 51.00 V");                        return;
    case CAL_ERR_CLOSE: refuse("less than 3 V from another point");               return;
    default:            break;
    }

    pending_mv = mv;
    sum_mv     = 0.0f;
    sum_n      = 0U;
    collecting = CAL_AVG_COUNT;
    fmt_mv(v, sizeof v, mv);
    lv_snprintf(t, sizeof t, "%s V", v);
    ui_cal_status_blink(t, UI_CAL_BLUE);        /* blinks during the 3 s, then tick or refused */
    lv_snprintf(t, sizeof t, "measuring at %s V (3 s)...\r\n", v);
    reply(t);
}

/* 30 readings collected: average, then accept or refuse the point */
static void finish_point(void)
{
    char v[16];
    char m[16];
    char t[112];
    float avg = sum_mv / (float)sum_n;
    int32_t avg_mv = (int32_t)((avg >= 0.0f) ? (avg + 0.5f) : (avg - 0.5f));

    fmt_mv(v, sizeof v, pending_mv);
    fmt_mv(m, sizeof m, avg_mv);

    switch (Cal_AddPoint(pending_mv, avg)) {
    case CAL_ACCEPTED:
        ui_cal_title(Cal_PointCount());
        lv_snprintf(t, sizeof t, "%s V " LV_SYMBOL_OK, v);
        ui_cal_status(t, UI_CAL_BLUE);
        lv_snprintf(t, sizeof t, "point %lu accepted: sent %s V, measured %s V\r\n",
                    (unsigned long)Cal_PointCount(), v, m);
        reply(t);
        break;
    case CAL_ERR_FAR:
        lv_snprintf(t, sizeof t, "measured %s V, sent %s V: more than 1 V apart", m, v);
        refuse(t);
        break;
    case CAL_ERR_CLOSE:
        refuse("less than 3 V from another point");
        break;
    case CAL_ERR_RANGE:
        refuse("outside 5.00 .. 51.00 V");
        break;
    case CAL_ERR_FULL:
        refuse("already 4 points (SAVE, or CAL to start again)");
        break;
    default:                                    /* CAL_ERR_FIT */
        refuse("with this point the correction would be implausible (check the values)");
        break;
    }
}

static void cmd_save(void)
{
    char g[16];
    char o[16];
    char t[112];

    if (collecting != 0U) {
        reply("busy: still measuring a point\r\n");
        return;
    }
    if (Cal_PointCount() == 0U) {
        reply("nothing to save: add points with CAL <volts>\r\n");
        return;
    }
    Cal_Line l = Cal_FitPoints();
    Cal_SetActive(&l);

    int32_t gain = (int32_t)((l.gain * 10000.0f) + 0.5f);        /* 1.0021 -> 10021 */
    lv_snprintf(g, sizeof g, "%ld.%04ld", (long)(gain / 10000), (long)(gain % 10000));
    int32_t off = (int32_t)((l.offset_mv >= 0.0f) ? (l.offset_mv + 0.5f) : (l.offset_mv - 0.5f));
    fmt_mv(o, sizeof o, off);
    lv_snprintf(t, sizeof t, "saved (%lu points): gain %s, offset %s%s V (until power-off in this version)\r\n",
                (unsigned long)Cal_PointCount(), g, (off >= 0) ? "+" : "", o);
    reply(t);

    if (mode_on != 0U) {
        ui_cal_saved(Cal_PointCount());         /* 2 s, then the main screen */
        saved_pending = 1U;
        saved_at      = tick_ms();
    }
}

static void cmd_clear(void)
{
    Cal_Line none = { 1.0f, 0.0f, 0U };
    Cal_SetActive(&none);
    Cal_ClearPoints();
    collecting    = 0U;
    saved_pending = 0U;
    reply("cleared: no correction\r\n");
    if (mode_on != 0U) {
        ui_cal_title(0U);
        ui_cal_status("cleared", UI_CAL_GREY);
    }
}

static void execute(char *c)
{
    int32_t mv;

    c = tidy(c);
    if ((c[0] == 'C') && (c[1] == 'A') && (c[2] == 'L') && (c[3] == '\0')) {
        enter_mode();
        reply("calibration mode: send CAL <volts> (1 to 4 points, 3 V apart), then SAVE\r\n");
    } else if ((c[0] == 'C') && (c[1] == 'A') && (c[2] == 'L') && (c[3] == ' ')) {
        if (parse_volts(&c[4], &mv) != 0U) {
            cmd_point(mv);
        } else {
            reply("not a voltage: write it like CAL 24.00\r\n");
        }
    } else if ((c[0] == 'S') && (c[1] == 'A') && (c[2] == 'V') && (c[3] == 'E') && (c[4] == '\0')) {
        cmd_save();
    } else if ((c[0] == 'C') && (c[1] == 'L') && (c[2] == 'E') && (c[3] == 'A') && (c[4] == 'R')
               && (c[5] == '\0')) {
        cmd_clear();
    } else {
        reply("unknown command. Commands: CAL, CAL <volts>, SAVE, CLEAR\r\n");
    }
}

/* =========================================================================
 *  Public functions
 * ========================================================================= */

BareM_StatusTypeDef CalMode_Init(void)
{
    BareM_StatusTypeDef st = UART_Init(&uart1, &UART_LINE_8N1(CAL_BAUD));
    if (st == Bare_OK) {
        st = UART_StartReceiveToIdleOnly_DMA(&uart1, rx_ring, RX_RING_SIZE);
    }
    return st;                                  /* silent: the board only answers commands */
}

void CalMode_OnMeasure(const Polarity_Result *r, BareM_StatusTypeDef st)
{
    if (collecting == 0U) {
        return;
    }
    if ((st != Bare_OK) || (r->state != POL_OK)) {
        collecting = 0U;
        refuse("polarity not OK during the measurement (REVERSED or no battery)");
        return;
    }
    sum_mv += (float)r->vbat_mv;
    sum_n++;
    collecting--;
    if (collecting == 0U) {
        finish_point();
    }
}

void CalMode_Poll(void)
{
    if (too_long != 0U) {
        too_long = 0U;
        reply("line too long: commands are CAL, CAL <volts>, SAVE, CLEAR\r\n");
    }
    if (cmd_ready != 0U) {
        char c[CMD_LINE_MAX];
        uint32_t i = 0U;
        do {
            c[i] = cmd[i];
        } while ((c[i++] != '\0') && (i < CMD_LINE_MAX));
        c[CMD_LINE_MAX - 1U] = '\0';
        cmd_ready = 0U;                         /* the next line may now come in */
        execute(c);
    }

    if ((saved_pending != 0U) && ((tick_ms() - saved_at) >= SAVED_SHOW_MS)) {
        saved_pending = 0U;
        mode_on       = 0U;
        ui_cal_mode(false);
    }
}

uint32_t CalMode_Active(void)
{
    return mode_on;
}

int32_t CalMode_Correct(int32_t measured_mv)
{
    if ((mode_on != 0U) && (Cal_PointCount() > 0U)) {
        Cal_Line l = Cal_FitPoints();           /* what SAVE would give */
        return Cal_Apply(&l, measured_mv);
    }
    Cal_Line a = Cal_GetActive();
    return Cal_Apply(&a, measured_mv);
}
