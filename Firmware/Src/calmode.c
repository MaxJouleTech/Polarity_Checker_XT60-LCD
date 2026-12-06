/*
 *  ***  Calibration mode: commands from a PC terminal over the UART  ---  see calmode.h  ***
 *
 *  Data path:
 *    PC -> USART1 (115200) -> DMA stream mode into rx_ring (driver, never stops)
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
 *
 *  Storage: SAVE and CLEAR write the result to flash (calstore.c) BEFORE using it; if the
 *  flash write fails, the board says so and keeps the previous calibration. At power-up
 *  CalMode_Init() loads the stored calibration.
 */
#include <stdint.h>
#include "calmode.h"
#include "calib.h"
#include "calstore.h"
#include "version.h"
#include "uart.h"
#include "ui.h"
#include "clock.h"
#include "board.h"              /* board_uid(): chip ID for INFO */
#include "lvgl.h"               /* lv_snprintf (integer formatting, no float printf) */

#define CAL_BAUD            115200U   /* 8N1; the text of HELP says it too */
#define CAL_AVG_COUNT       30U     /* readings per point: 30 x 100 ms = 3 s */
#define SAVED_SHOW_MS       (UI_CAL_SAVED_MS + 40U)    /* ring fully erased, then main screen */
#define RX_RING_SIZE        64U     /* stream-mode ring: half = 32 bytes = 2.8 ms at 115200;
                                       the callback only copies bytes (a few us) */
#define CMD_LINE_MAX        32U     /* longest command line, incl. the end 0 */
#define TX_SIZE             1024U   /* longest reply: HELP / INFO, about 880 characters */
#define TX_WAIT_MS          150U    /* longest wait for the previous reply to be sent:
                                       a full tx[] (1024 characters) takes 89 ms at 115200 */
#define IDLE_EXIT_MS        (10UL * 60UL * 1000UL)  /* calibration mode left after 10 min
                                       without a command (power saving is paused in it) */
#define READ_AVG_COUNT      10U     /* READ: average of the last 10 readings = 1 s */

/* ---- Reception (interrupt side) ---- */
static uint8_t           rx_ring[RX_RING_SIZE];
static char              line[CMD_LINE_MAX];        /* line being typed */
static uint32_t          line_len;
static uint32_t          line_skip;             /* line too long: ignore it until CR / LF */
static char              cmd[CMD_LINE_MAX];         /* finished line, for the main loop */
static volatile uint32_t cmd_ready;
static volatile uint32_t too_long;              /* a line longer than CMD_LINE_MAX was dropped */
static volatile uint32_t rx_damaged;            /* a byte arrived damaged (framing, noise) */

/* ---- Calibration state (main loop side) ---- */
static char      tx[TX_SIZE];                   /* reply being sent (DMA reads it) */
static uint32_t  mode_on;                       /* calibration screen shown */
static uint32_t  collecting;                    /* readings still to average (0 = idle) */
static int32_t   pending_mv;                    /* value sent by the PC for this point */
static float     sum_mv;
static uint32_t  sum_n;
static uint32_t  saved_pending;                 /* "saved" shown, leaving mode soon */
static uint32_t  saved_at;
static uint32_t  stored_points;                 /* points behind the calibration in flash */
static uint32_t  last_cmd_at;                   /* tick of the last command (CAL mode timeout) */
static uint32_t  cmd_seen;                      /* a line came in: power saving starts again */

/* ---- Last readings, for READ (every 100 ms from CalMode_OnMeasure) ---- */
static int32_t        read_mv[READ_AVG_COUNT];  /* signed V_A - V_B, uncorrected */
static uint32_t       read_n;                   /* how many are filled (up to READ_AVG_COUNT) */
static uint32_t       read_i;                   /* where the next one goes */
static Polarity_State read_state = POL_NONE;    /* state of the last reading */

/* =========================================================================
 *  Reception: whole lines out of the byte stream
 * ========================================================================= */

/* Called by the UART driver (interrupt) when a byte arrives damaged: wrong baud rate in
 * the terminal, or a glitch on the RX line (when the USB / ST-LINK port opens or closes,
 * or the board is powered). The byte is still in the data: the next data callback
 * throws away its bytes and the line typed so far, so the next command starts clean. */
void UART_ErrorCallback(UART_Driver *uart)
{
    (void)uart;
    rx_damaged = 1U;
}

/* Called by the UART driver (interrupt) with the bytes received since the last call.
 * They can be cut anywhere: a line may come in several pieces, or two lines in one.
 *   - printable characters (space to '~') are added to the line;
 *   - Backspace (0x08) or DEL (0x7F) removes the last character, as in any terminal
 *     where you type key by key (Hercules main window, PuTTY...);
 *   - CR / LF end the line;
 *   - anything else (0x00, 0xFF, other control codes, line noise) is ignored.
 * Characters sent without Enter stay in the line until the next Enter: they end up in
 * front of the next command (the "unknown command" answer then shows them). */
void UART_RxCpltCallback_DMA(UART_Driver *uart, const uint8_t *data, uint32_t length)
{
    (void)uart;
    if (rx_damaged != 0U) {                             /* these bytes include a bad one */
        rx_damaged = 0U;
        line_len   = 0U;
        line_skip  = 0U;
        return;
    }
    for (uint32_t i = 0U; i < length; i++) {
        char c = (char)data[i];
        if ((c == '\b') || ((uint8_t)c == 0x7FU)) {      /* Backspace / DEL */
            if (line_len > 0U) {
                line_len--;
            }
            continue;
        }
        if (((uint8_t)c < 0x20U) && (c != '\r') && (c != '\n')) {
            continue;                                   /* other control character: ignored */
        }
        if ((uint8_t)c > 0x7EU) {
            continue;                                   /* 0x80..0xFF: ignored */
        }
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

/* Send a reply (non-blocking: the DMA sends it while the main loop goes on). If the
 * previous reply is still being sent, wait for it first: tx[] is in use by the DMA until
 * then and must not be overwritten. Should it not finish in time (UART problem), the
 * new reply is dropped. */
static void reply(const char *text)
{
    uint32_t t0 = tick_ms();
    while (UART_GetTxState(&uart1) == UART_STATE_BUSY) {
        if ((tick_ms() - t0) >= TX_WAIT_MS) {
            return;
        }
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

/* "gain 0.9975, offset +0.18 V" */
static void fmt_line(char *buf, uint32_t size, const Cal_Line *l)
{
    char o[16];
    int32_t gain = (int32_t)((l->gain * 10000.0f) + 0.5f);       /* 1.0021 -> 10021 */
    int32_t off  = (int32_t)((l->offset_mv >= 0.0f) ? (l->offset_mv + 0.5f) : (l->offset_mv - 0.5f));
    fmt_mv(o, sizeof o, off);
    lv_snprintf(buf, size, "gain %ld.%04ld, offset %s%s V", (long)(gain / 10000), (long)(gain % 10000),
                (off >= 0) ? "+" : "", o);
}

/* What is in use since power-up / the last SAVE or CLEAR (= what is in flash):
 * "2 points, gain 0.9975, offset +0.18 V" or "no calibration (no correction)" */
static void fmt_stored(char *buf, uint32_t size)
{
    Cal_Line a = Cal_GetActive();
    if (a.valid == 0U) {
        lv_snprintf(buf, size, "no calibration (no correction)");
        return;
    }
    char l[64];
    fmt_line(l, sizeof l, &a);
    lv_snprintf(buf, size, "%lu point%s, %s", (unsigned long)stored_points,
                (stored_points > 1U) ? "s" : "", l);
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
    char d[64];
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
    if (CalStore_Save(&l, Cal_PointCount()) != Bare_OK) {
        lv_snprintf(t, sizeof t, "flash write failed (FLASH_SR 0x%08lX): NOT saved, the previous "
                    "calibration stays\r\n", (unsigned long)CalStore_LastError());
        reply(t);
        ui_cal_status("flash error", UI_CAL_RED);
        return;                                 /* stay in CAL mode: SAVE can be retried */
    }
    Cal_SetActive(&l);
    stored_points = Cal_PointCount();

    fmt_line(d, sizeof d, &l);
    lv_snprintf(t, sizeof t, "saved in flash (%lu point%s): %s\r\n", (unsigned long)stored_points,
                (stored_points > 1U) ? "s" : "", d);
    reply(t);

    if (mode_on != 0U) {
        ui_cal_saved(Cal_PointCount());         /* 2 s, then the main screen */
        saved_pending = 1U;
        saved_at      = tick_ms();
    }
}

static void cmd_clear(void)
{
    char t[112];
    Cal_Line none = { 1.0f, 0.0f, 0U };

    collecting    = 0U;
    saved_pending = 0U;
    if (CalStore_Save(&none, 0U) != Bare_OK) {
        lv_snprintf(t, sizeof t, "flash write failed (FLASH_SR 0x%08lX): NOT cleared, the previous "
                    "calibration stays\r\n", (unsigned long)CalStore_LastError());
        reply(t);
        if (mode_on != 0U) {
            ui_cal_status("flash error", UI_CAL_RED);
        }
        return;
    }
    Cal_SetActive(&none);
    Cal_ClearPoints();
    stored_points = 0U;
    reply("cleared in flash: no correction\r\n");
    if (mode_on != 0U) {
        ui_cal_title(0U);
        ui_cal_status("cleared", UI_CAL_GREY);
    }
}

/* HELP and INFO: name, version, build month, chip ID, what is stored, the commands.
 * Built as one text and sent in one go (about 76 ms at 115200 baud; the DMA sends it, the
 * main loop goes on). */
static void cmd_help(void)
{
    static char t[TX_SIZE];
    char        cal[80];
    uint32_t    uid[3];

    fmt_stored(cal, sizeof cal);
    board_uid(uid);
    lv_snprintf(t, sizeof t,
        "\r\n%s %s, built %s\r\n"            /* new line first: starts below the echoed "help" */
        "Chip ID: %08lX %08lX %08lX\r\n"
        "Calibration stored: %s\r\n"
        "Commands (case-insensitive, end with Enter or $0D$0A), 8N1 115200 Baud:\r\n"
        "  READ         voltage now (average of 1 s), and the raw value if calibrated\r\n"
        "  CAL          calibration mode (the screen shows CAL)\r\n"
        "  CAL <volts>  add a point, e.g. CAL 24.00: 0 to 3 decimals, \".\" or \",\",\r\n"
        "               1 to 4 points, 5 to 51 V, 3 V apart, polarity OK\r\n"
        "  UNDO         remove the last point (or stop the one being measured)\r\n"
        "  SAVE         use it once, after your last point: the correction from all the\r\n"
        "               points is stored in flash, then back to the main screen\r\n"
        "  CLEAR        remove all calibration points (no more correction)\r\n"
        "  HELP, INFO   this text\r\n"
        "Calibration mode ends by itself after 10 min without a command\r\n"
        "(points not saved are lost).\r\n",
        FW_NAME, FW_VERSION, fw_build_date,
        (unsigned long)uid[2], (unsigned long)uid[1], (unsigned long)uid[0], cal);
    reply(t);
}

/* READ: average of the last readings (1 s), as on the screen. With a correction in use
 * (stored calibration, or the points so far in calibration mode) the raw value is given
 * too; without one both would be the same, so only one value is sent. */
static void cmd_read(void)
{
    char t[112];
    char c[16];
    char r[16];

    if (read_n == 0U) {
        reply("READ: no reading yet\r\n");
        return;
    }
    int32_t sum = 0;
    for (uint32_t i = 0U; i < read_n; i++) {
        sum += read_mv[i];
    }
    int32_t n   = (int32_t)read_n;
    int32_t avg = (sum >= 0) ? ((sum + (n / 2)) / n) : ((sum - (n / 2)) / n);
    int32_t cor = CalMode_Correct(avg);
    fmt_mv(c, sizeof c, (cor < 0) ? -cor : cor);
    fmt_mv(r, sizeof r, (avg < 0) ? -avg : avg);
    const char *pol = (read_state == POL_OK) ? "polarity OK"
                    : (read_state == POL_REVERSED) ? "polarity REVERSED" : "no battery";
    uint32_t by_points = ((mode_on != 0U) && (Cal_PointCount() > 0U)) ? 1U : 0U;
    if ((by_points == 0U) && (Cal_GetActive().valid == 0U)) {
        lv_snprintf(t, sizeof t, "READ: %s V (no calibration), %s\r\n", c, pol);
    } else {
        lv_snprintf(t, sizeof t, "READ: %s V (raw %s V), %s%s\r\n", c, r, pol,
                    (by_points != 0U) ? ", corrected by the points so far" : "");
    }
    reply(t);
}

/* UNDO: stop the point being measured, or remove the last accepted point */
static void cmd_undo(void)
{
    char v[16];
    char t[96];
    int32_t mv;

    if (mode_on == 0U) {
        reply("UNDO works in calibration mode only (send CAL first)\r\n");
        return;
    }
    fmt_mv(v, sizeof v, pending_mv);
    if (collecting != 0U) {
        collecting = 0U;
        lv_snprintf(t, sizeof t, "%s V cancelled", v);
        ui_cal_status(t, UI_CAL_GREY);
        lv_snprintf(t, sizeof t, "measurement at %s V cancelled, %lu point%s kept\r\n", v,
                    (unsigned long)Cal_PointCount(), (Cal_PointCount() == 1U) ? "" : "s");
        reply(t);
        return;
    }
    if (Cal_RemoveLast(&mv) == 0U) {
        reply("no point to remove\r\n");
        return;
    }
    fmt_mv(v, sizeof v, mv);
    ui_cal_title(Cal_PointCount());
    lv_snprintf(t, sizeof t, "%s V removed", v);
    ui_cal_status(t, UI_CAL_GREY);
    lv_snprintf(t, sizeof t, "point %s V removed, %lu point%s left\r\n", v,
                (unsigned long)Cal_PointCount(), (Cal_PointCount() == 1U) ? "" : "s");
    reply(t);
}

/* c is exactly the word w (c already upper case and trimmed by tidy()) */
static uint32_t is(const char *c, const char *w)
{
    while ((*w != '\0') && (*c == *w)) {
        c++;
        w++;
    }
    return ((*w == '\0') && (*c == '\0')) ? 1U : 0U;
}

static void execute(char *c)
{
    int32_t mv;

    c = tidy(c);                                /* upper case: "cal", "Save"... accepted */
    last_cmd_at = tick_ms();                    /* calibration mode timeout starts again */
    cmd_seen    = 1U;                           /* and power saving too (main.c) */
    if (is(c, "CAL") != 0U) {
        char st[80];
        char t[256];
        enter_mode();
        fmt_stored(st, sizeof st);
        lv_snprintf(t, sizeof t,
            "calibration mode: send CAL <volts> for each point (1 to 4 points), then SAVE\r\n"
            "values with 0 to 3 decimals, \".\" or \",\": CAL 24  CAL 24.5  CAL 24,50  CAL 24.000\r\n"
            "stored now: %s\r\n", st);
        reply(t);
    } else if ((c[0] == 'C') && (c[1] == 'A') && (c[2] == 'L') && (c[3] == ' ')) {
        if (parse_volts(&c[4], &mv) != 0U) {
            cmd_point(mv);
        } else {
            reply("not a voltage: write it like CAL 24.00\r\n");
        }
    } else if (is(c, "SAVE") != 0U) {
        cmd_save();
    } else if (is(c, "CLEAR") != 0U) {
        cmd_clear();
    } else if (is(c, "UNDO") != 0U) {
        cmd_undo();
    } else if (is(c, "READ") != 0U) {
        cmd_read();
    } else if ((is(c, "HELP") != 0U) || (is(c, "INFO") != 0U)) {
        cmd_help();
    } else {
        char t[CMD_LINE_MAX + 48U];                 /* show what arrived: helps when a */
        lv_snprintf(t, sizeof t,                    /* stray character got in front    */
                    "unknown command \"%s\": send HELP for the list\r\n", c);
        reply(t);
    }
}

/* =========================================================================
 *  Public functions
 * ========================================================================= */

BareM_StatusTypeDef CalMode_Init(void)
{
    Cal_Line stored;
    if (CalStore_Load(&stored, &stored_points) == Bare_OK) {
        Cal_SetActive(&stored);                 /* "no correction" if CLEAR was saved last */
    }                                           /* nothing stored: no correction (default) */

    BareM_StatusTypeDef st = UART_Init(&uart1, &UART_LINE_8N1(CAL_BAUD));
    if (st == Bare_OK) {
        st = UART_StartReceiveToIdleOnly_DMA(&uart1, rx_ring, RX_RING_SIZE);
    }
    return st;                                  /* silent: the board only answers commands */
}

void CalMode_OnMeasure(const Polarity_Result *r, BareM_StatusTypeDef st)
{
    if (st == Bare_OK) {                        /* kept for READ */
        read_mv[read_i] = r->vbat_mv;
        read_i = (read_i + 1U) % READ_AVG_COUNT;
        if (read_n < READ_AVG_COUNT) {
            read_n++;
        }
        read_state = r->state;
    }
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
        cmd_seen = 1U;
        reply("line too long: send HELP for the list of commands\r\n");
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

    /* Forgotten in calibration mode: leave it, so power saving works again */
    if ((mode_on != 0U) && (collecting == 0U) && (saved_pending == 0U)
        && ((tick_ms() - last_cmd_at) >= IDLE_EXIT_MS)) {
        mode_on = 0U;
        Cal_ClearPoints();
        ui_cal_mode(false);
        reply("calibration mode left: 10 min without a command (points not saved are lost)\r\n");
    }
}

uint32_t CalMode_Active(void)
{
    return mode_on;
}

uint32_t CalMode_CommandSeen(void)
{
    uint32_t seen = cmd_seen;
    cmd_seen = 0U;
    return seen;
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
