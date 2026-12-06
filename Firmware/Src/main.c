/*
 * main.c - Polarity Checker (STM32C551KEU6), bare metal / CMSIS only
 *
 * STEP 5b: the real screen.
 *   - start-up logo "Max Joule": text and ring fade in (50 ms), the ring is drawn in two
 *     halves (300 ms); from 250 ms, 300 ms crossfade into the main screen (250-550 ms);
 *     readings already taken during the logo, so OK and the voltage appear together
 *   - measurement every 100 ms (ADC1: probes A/B + internal reference)
 *   - polarity shown after 3 identical readings in a row (debounce, ~0.3 s)
 *   - voltage figure: average of the readings, updated every 500 ms (VOLT_DISPLAY_MS)
 *   - screen: coloured ring + state word, battery voltage, which contact is +
 *   - power saving: after 10 min a 60 s countdown, then fade-out and Standby (replug to restart)
 *   - voltage calibration from a PC terminal over the UART (115200 baud): see calmode.h;
 *     stored in the last flash page (calstore.h), loaded at power-up
 *
 * Debugger: 'meas' (last measurement), 'shown_state', 'shown_mv', 'meas_status', 'meas_count'.
 */
#include <stdint.h>
#include "stm32c5xx.h"
#include "board.h"
#include "clock.h"
#include "gpio.h"
#include "spi.h"
#include "st7735.h"
#include "lv_port.h"
#include "polarity.h"
#include "ui.h"
#include "calmode.h"        /* calibration over the UART; the UART driver itself: see the
                               QUICK START at the top of uart.h (uart.h / uart.c) */

#define LV_MAX_SLEEP_MS     10U
#define MEASURE_PERIOD_MS   100U    /* polarity reacts fast: 3 readings = 0.3 s */
#define VOLT_DISPLAY_MS     500U    /* voltage figure: average, changed at most this often */
#define VOLT_AVG_COUNT      (VOLT_DISPLAY_MS / MEASURE_PERIOD_MS)  /* readings per update: 5 */
#define LOGO_MS             250U    /* start-up logo (text and ring fade in, ring drawn: ui.c),
                                       then 300 ms crossfade to the main screen (CROSSFADE_MS) */
#define LOGO_MEASURE_MS     50U     /* readings during the logo: the debounce is ready when
                                       the main screen appears (OK shows with the voltage) */

/* Power saving: the checker is powered by the battery it measures. After POWER_SAVE_AFTER_MS
 * connected, a warning counts down POWER_SAVE_WARN_S seconds, then the screen fades out and
 * the board goes to Standby (backlight off by R13, display asleep, MCU off). Unplug and
 * plug in again to restart. A command from the PC (calmode.h) starts the time again. */
#define POWER_SAVE_AFTER_MS (10UL * 60UL * 1000UL)  /* 10 min */
#define POWER_SAVE_WARN_S   60U                     /* countdown, seconds */
#define POWER_OFF_FADE_MS   300U

volatile Polarity_Result     meas;
volatile Polarity_State      shown_state;
volatile BareM_StatusTypeDef meas_status;
volatile uint32_t            meas_count;
volatile int32_t             shown_mv;      /* voltage on screen (average) */

static int32_t  volt_sum;                   /* readings since the last voltage update */
static uint32_t volt_n;

/* Lowest power until the next power-up. Backlight off, display asleep, then Standby:
 * no wake-up source is enabled, so only a power cycle (replugging) restarts the board.
 * In Standby the pins float: R13 keeps the backlight MOSFET off, R14 keeps the display's
 * CS high. */
static void power_off(void)
{
    gpio_low(LCD_BL_PORT, LCD_BL_PIN);
    (void)ST7735_Sleep(&lcd1);

    __disable_irq();
    SysTick->CTRL = 0U;                                 /* no tick interrupt */
    for (uint32_t i = 0U; i < (sizeof NVIC->ICER / sizeof NVIC->ICER[0]); i++) {
        NVIC->ICER[i] = 0xFFFFFFFFUL;                   /* all interrupts off ... */
        NVIC->ICPR[i] = 0xFFFFFFFFUL;                   /* ... and none pending */
    }
    PWR->PMCR = (PWR->PMCR & ~PWR_PMCR_LPMS) | PWR_PMCR_LPMS_1;    /* Standby */
    SCB->SCR |= SCB_SCR_SLEEPDEEP_Msk;
    __DSB();
    for (;;) {
        __WFI();
    }
}

static void backlight_init(void)
{
    gpio_low(LCD_BL_PORT, LCD_BL_PIN);
    gpio_set_mode(LCD_BL_PORT, LCD_BL_PIN, GPIO_MODE_OUTPUT);
}

/* One measurement: debounce of the polarity, sum for the voltage average */
static void measure(void)
{
    Polarity_Result r = { 0 };

    meas_status = Polarity_Measure(&r);
    shown_state = Polarity_Stable((meas_status == Bare_OK) ? r.state : POL_NONE);
    meas = r;
    meas_count++;
    CalMode_OnMeasure(&r, meas_status);         /* calibration: 3-second average of a point */

    if (meas_status == Bare_OK) {
        volt_sum += r.vbat_mv;
        volt_n++;
    }
}

/* Voltage figure: average of the readings since the last update, every VOLT_AVG_COUNT
 * readings (or now, if force = 1) */
static void update_voltage(uint32_t force)
{
    if ((force != 0U) || (volt_n >= VOLT_AVG_COUNT)) {
        if (volt_n != 0U) {
            int32_t n = (int32_t)volt_n;
            int32_t avg = (volt_sum >= 0) ? ((volt_sum + n / 2) / n) : ((volt_sum - n / 2) / n);
            shown_mv  = CalMode_Correct(avg);   /* calibration correction (none until saved) */
        }
        volt_sum = 0;
        volt_n   = 0U;
    }
}

int main(void)
{
    clock_init();
    tick_init();
    board_init();
    backlight_init();

    SPI_Init(&spi1, SPI_DIV_8);                 /* 144 MHz / 8 = 18 MHz */
    if (ST7735_Init(&lcd1) != Bare_OK) {
        for (;;) {                              /* display init failed: blink 5 Hz */
            gpio_toggle(LCD_BL_PORT, LCD_BL_PIN);
            delay_ms(100);
        }
    }

    lv_port_init();

    /* Calibration stored in flash loaded now, so the very first voltage shown is already
     * corrected; UART 115200 listening for calibration commands */
    (void)CalMode_Init();

    /* Start-up logo: drawn first, then the backlight comes on */
    ui_splash();
    lv_timer_handler();
    gpio_high(LCD_BL_PORT, LCD_BL_PIN);
    const uint32_t logo_start = tick_ms();

    /* While the logo shows: ADC start-up, then readings every 50 ms, so the polarity
     * debounce (3 identical readings) is complete when the main screen appears */
    meas_status = Polarity_Init();
    uint32_t last = tick_ms();
    while ((tick_ms() - logo_start) < LOGO_MS) {
        if ((tick_ms() - last) >= LOGO_MEASURE_MS) {
            last += LOGO_MEASURE_MS;
            measure();
        }
        lv_timer_handler();
        delay_ms(LV_MAX_SLEEP_MS);
    }

    /* Main screen, crossfading with the logo: state and voltage (average of the
     * logo-time readings) together */
    ui_init();
    measure();
    update_voltage(1U);
    ui_update(shown_state, shown_mv, meas_status);
    lv_timer_handler();

    uint32_t power_ref = 0U;                    /* power-saving time counts from here */
    last = tick_ms();
    for (;;) {
        if ((tick_ms() - last) >= MEASURE_PERIOD_MS) {
            last += MEASURE_PERIOD_MS;
            measure();
            update_voltage(0U);
            ui_update(shown_state, shown_mv, meas_status);
        }

        CalMode_Poll();                         /* calibration commands from the PC */

        /* Power saving: warning with countdown, then off. Counts from power-up; paused
         * while in calibration mode, and starts again from zero after it and after any
         * command from the PC (READ, HELP...: someone is using the board). */
        if ((CalMode_CommandSeen() != 0U) || (CalMode_Active() != 0U)) {
            power_ref = tick_ms();
            ui_power_warning_cancel();          /* command sent during the countdown */
        }
        uint32_t up = tick_ms() - power_ref;
        if (up >= POWER_SAVE_AFTER_MS) {
            uint32_t into = up - POWER_SAVE_AFTER_MS;
            if (into < (POWER_SAVE_WARN_S * 1000UL)) {
                ui_power_warning(POWER_SAVE_WARN_S - (into / 1000UL));
            } else {
                ui_fade_out(POWER_OFF_FADE_MS);
                const uint32_t t0 = tick_ms();
                while ((tick_ms() - t0) < (POWER_OFF_FADE_MS + 40U)) {
                    lv_timer_handler();
                    delay_ms(5U);
                }
                power_off();
            }
        }

        uint32_t next = lv_timer_handler();
        delay_ms((next < LV_MAX_SLEEP_MS) ? next : LV_MAX_SLEEP_MS);
    }
}
