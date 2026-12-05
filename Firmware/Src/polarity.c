/*
 *  ***  Polarity measurement  ---  see polarity.h  ***
 */
#include "polarity.h"
#include "adc.h"
#include "board.h"
#include "gpio.h"
#include "clock.h"

/* Input network (schematic): series, bias to VDDA, to GND. 0.1 % / 1 % / 0.1 % */
#define R_SERIES        220000.0f
#define R_BIAS          47000.0f
#define R_GND           12000.0f

#define R_PAR           (1.0f / (1.0f / R_SERIES + 1.0f / R_BIAS + 1.0f / R_GND))
#define K_PROBE         (R_PAR / R_SERIES)      /* 0.041642 */
#define B_BIAS          (R_PAR / R_BIAS)        /* 0.194922 */

#define POL_THRESHOLD_MV    1000                /* |V_bat| below this: no polarity */
#define MEASURE_TIMEOUT_MS  20U

/* Input filter: Rp (9.16 kOhm) x 100 nF = 0.92 ms. Settling to 1/2 LSB at 16 bits
 * = 11 time constants = 10 ms, counted from power-up (the bias network and the
 * capacitor start with VDDA). 20 ms = 2x margin, also covers the 3.3 V ramp. */
#define POL_SETTLE_MS       20U

/* ADC1 sequence: probe A (PA0 = IN0), probe B (PA1 = IN1), internal reference.
 * 289 cycles at 18 MHz = 16 us sampling (VREFINT needs > 4 us), x64 oversampling:
 * 3 x 64 x 301.5 cycles = 3.2 ms per measurement. */
static const ADC_Config AdcCfg = {
    .adc        = ADC1,
    .channels   = { 0U, 1U, ADC_CHANNEL_VREFINT },
    .count      = 3U,
    .sampleTime = ADC_SAMPLE_289,
    .ovsLog2    = 6U,
};

/* ADC result (16 bits) and VDDA -> probe voltage in mV */
static int32_t probe_mv(uint16_t raw, uint32_t vdda_mv)
{
    float frac = (float)raw / (float)ADC_FULL_SCALE;
    float v    = (float)vdda_mv * (frac - B_BIAS) / K_PROBE;
    return (int32_t)((v >= 0.0f) ? (v + 0.5f) : (v - 0.5f));
}

BareM_StatusTypeDef Polarity_Init(void)
{
    /* PA0 / PA1 analog (no pull) */
    RCC->AHB2ENR |= RCC_AHB2ENR_GPIOAEN;
    (void)RCC->AHB2ENR;
    gpio_set_pull(ADC_A_PORT, ADC_A_PIN, GPIO_PULL_NONE);
    gpio_set_pull(ADC_B_PORT, ADC_B_PIN, GPIO_PULL_NONE);
    gpio_set_mode(ADC_A_PORT, ADC_A_PIN, GPIO_MODE_ANALOG);
    gpio_set_mode(ADC_B_PORT, ADC_B_PIN, GPIO_MODE_ANALOG);

    BareM_StatusTypeDef st = ADC_Init(&AdcCfg);

    /* First measurement not before the input filters have settled after power-up.
     * tick_ms() counts from tick_init(), just after reset. Usually already past
     * (the display init takes ~250 ms), then this costs nothing. */
    while (tick_ms() < POL_SETTLE_MS) {
    }
    return st;
}

BareM_StatusTypeDef Polarity_Measure(Polarity_Result *r)
{
    uint16_t raw[3];

    BareM_StatusTypeDef st = ADC_ReadSequence(&AdcCfg, raw, MEASURE_TIMEOUT_MS);
    if (st != Bare_OK) {
        return st;
    }

    r->raw_a    = raw[0];
    r->raw_b    = raw[1];
    r->raw_vref = raw[2];
    r->vdda_mv  = ADC_VddaMv(raw[2]);
    r->va_mv    = probe_mv(raw[0], r->vdda_mv);
    r->vb_mv    = probe_mv(raw[1], r->vdda_mv);
    r->vbat_mv  = r->va_mv - r->vb_mv;

    if (r->vbat_mv >= POL_THRESHOLD_MV) {
        r->state = POL_OK;
    } else if (r->vbat_mv <= -POL_THRESHOLD_MV) {
        r->state = POL_REVERSED;
    } else {
        r->state = POL_NONE;
    }
    return Bare_OK;
}

Polarity_State Polarity_Stable(Polarity_State now)
{
    static Polarity_State stable    = POL_NONE;
    static Polarity_State candidate = POL_NONE;
    static uint32_t       count     = 0U;

    if (now == stable) {
        count = 0U;                             /* nothing new */
    } else if (now == candidate) {
        if (++count >= POL_STABLE_COUNT) {
            stable = now;                       /* seen often enough in a row */
            count  = 0U;
        }
    } else {
        candidate = now;                        /* a new state starts counting */
        count     = 1U;
    }
    return stable;
}
