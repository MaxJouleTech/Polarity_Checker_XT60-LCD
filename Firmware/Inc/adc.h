/*
 *  ***  ADC driver for STM32C5xx (ADC1/ADC2)  ---  regular sequence, polling, oversampling  ***
 *
 *  - One regular sequence of up to 8 channels, converted on request (single mode).
 *  - Hardware oversampling: each result is the sum of 2^ovsLog2 conversions, shifted so
 *    every result is 16 bits (full scale ADC_FULL_SCALE = 65520 for 12-bit x 16).
 *  - Sequence from ST's C5 drivers: deep power-down off -> regulator on -> calibration
 *    -> enable (ADEN until ADRDY) -> convert.
 *  - ADC kernel clock: HCLK / 8 = 18 MHz (CCIPR2, shared ADC1/ADC2/DAC setting).
 *  - Internal reference: channel ADC_CHANNEL_VREFINT (ADC1), factory value ADC_VrefintCal()
 *    measured at 3.300 V. VDDA = 3.3 V * cal * 16 / vrefint_result.
 *
 *  Not thread safe: call from the main loop only.
 */
#ifndef ADC_H
#define ADC_H

#include <stdint.h>
#include "stm32c5xx.h"
#include "BareM_Def.h"

#define ADC_MAX_CHANNELS    8U
#define ADC_FULL_SCALE      65520U          /* 4095 x 16: every result is scaled to 16 bits */
#define ADC_CHANNEL_VREFINT 13U             /* ADC1 internal channel: internal reference */
#define ADC_VREFINT_CAL_MV  3300U           /* VDDA during the factory measurement */

typedef enum {                              /* sampling time, in ADC clock cycles */
    ADC_SAMPLE_3 = 0U, ADC_SAMPLE_5, ADC_SAMPLE_8, ADC_SAMPLE_13,
    ADC_SAMPLE_25, ADC_SAMPLE_48, ADC_SAMPLE_139, ADC_SAMPLE_289
} ADC_SampleTime;

typedef struct {
    ADC_TypeDef    *adc;                    /* ADC1 (or ADC2: no internal channels) */
    uint8_t         channels[ADC_MAX_CHANNELS];     /* conversion order */
    uint8_t         count;                  /* 1..ADC_MAX_CHANNELS */
    ADC_SampleTime  sampleTime;             /* same for every channel */
    uint8_t         ovsLog2;                /* oversampling 2^n conversions: 4 to 10 */
} ADC_Config;

/* Clocks, power-up, calibration, sequence, enable. GPIO pins must be in analog mode
 * (done by the caller). Enables the internal reference path if the sequence uses it. */
BareM_StatusTypeDef ADC_Init(const ADC_Config *cfg);

/* Convert the whole sequence once; out[i] = result of cfg->channels[i] (0..ADC_FULL_SCALE).
 * Blocking: count x 2^ovsLog2 x (sampling + 12.5) ADC cycles. */
BareM_StatusTypeDef ADC_ReadSequence(const ADC_Config *cfg, uint16_t *out, uint32_t timeoutMs);

/* Factory VREFINT value (12 bits, at 3.300 V) */
uint16_t ADC_VrefintCal(void);

/* VDDA in millivolts from a 16-bit VREFINT result */
uint32_t ADC_VddaMv(uint16_t vrefint);

#endif /* ADC_H */
