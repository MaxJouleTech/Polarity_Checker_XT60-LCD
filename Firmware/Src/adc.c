/*
 *  ***  ADC driver for STM32C5xx  ---  see adc.h  ***
 */
#include <stddef.h>
#include "adc.h"
#include "clock.h"

#define VREFINT_CAL_ADDR    ((const volatile uint16_t *)0x08FFF810UL)  /* factory, 12 bits at 3.300 V */

/* CR bits that start an action when written to 1: never write them back by accident */
#define CR_ACTION_BITS      (ADC_CR_ADCAL | ADC_CR_JADSTP | ADC_CR_ADSTP | ADC_CR_JADSTART \
                             | ADC_CR_ADSTART | ADC_CR_ADDIS | ADC_CR_ADEN)

#define CAL_TIMEOUT_MS      250U    /* ST: calibration max 228 ms at the slowest ADC clock */
#define ENABLE_TIMEOUT_MS   5U

/* Set one CR bit without re-triggering the others */
static inline void cr_set(ADC_TypeDef *a, uint32_t bit)
{
    a->CR = (a->CR & ~CR_ACTION_BITS) | bit;
}

static uint32_t timed_out(uint32_t start, uint32_t timeoutMs)
{
    return (tick_ms() - start) >= timeoutMs;
}

uint16_t ADC_VrefintCal(void)
{
    return *VREFINT_CAL_ADDR;
}

uint32_t ADC_VddaMv(uint16_t vrefint)
{
    if (vrefint == 0U) {
        return 0U;
    }
    /* VDDA = 3300 mV * (cal x 16) / result   (cal is 12 bits, result is 16 bits) */
    return (ADC_VREFINT_CAL_MV * (uint32_t)ADC_VrefintCal() * 16U + (vrefint / 2U)) / vrefint;
}

BareM_StatusTypeDef ADC_Init(const ADC_Config *cfg)
{
    ADC_TypeDef *a = cfg->adc;

    if ((cfg->count == 0U) || (cfg->count > ADC_MAX_CHANNELS)
        || (cfg->ovsLog2 < 4U) || (cfg->ovsLog2 > 10U)) {
        return Bare_ERROR;
    }

    /* 1. Clocks: ADC1/2 bus clock; kernel clock = HCLK / 8 (144 / 8 = 18 MHz) */
    RCC->AHB2ENR |= RCC_AHB2ENR_ADC12EN;
    (void)RCC->AHB2ENR;
    RCC->CCIPR2 = (RCC->CCIPR2 & ~(RCC_CCIPR2_ADCDACSEL | RCC_CCIPR2_ADCDACPRE))
                | (0UL << RCC_CCIPR2_ADCDACSEL_Pos)          /* HCLK */
                | (3UL << RCC_CCIPR2_ADCDACPRE_Pos);         /* / 8 */

    /* 2. Start from a disabled ADC */
    if ((a->CR & ADC_CR_ADEN) != 0U) {
        if ((a->CR & ADC_CR_ADSTART) != 0U) {
            cr_set(a, ADC_CR_ADSTP);
            while ((a->CR & ADC_CR_ADSTART) != 0U) { }
        }
        cr_set(a, ADC_CR_ADDIS);
        while ((a->CR & ADC_CR_ADEN) != 0U) { }
    }

    /* 3. Internal reference path, if the sequence uses it (5 us to settle) */
    for (uint32_t i = 0U; i < cfg->count; i++) {
        if (cfg->channels[i] == ADC_CHANNEL_VREFINT) {
            ADC12_COMMON->CCR |= ADCC_CCR_VREFEN;
        }
    }

    /* 4. Power: deep power-down off, internal regulator on (10 us to settle) */
    a->CR = a->CR & ~(CR_ACTION_BITS | ADC_CR_DEEPPWD);
    cr_set(a, ADC_CR_ADVREGEN);
    delay_ms(1U);

    /* 5. Self-calibration (ADC disabled) */
    cr_set(a, ADC_CR_ADCAL);
    uint32_t start = tick_ms();
    while ((a->CR & ADC_CR_ADCAL) != 0U) {
        if (timed_out(start, CAL_TIMEOUT_MS)) {
            return Bare_TIMEOUT;
        }
    }

    /* 6. Configuration (ADC disabled):
     *    12-bit, results in DR, overrun = overwrite, software start, single sequence */
    a->CFGR1 = ADC_CFGR1_OVRMOD;
    /*    Regular oversampling: 2^n conversions summed, shifted to 16 bits (12 + n - shift = 16) */
    a->CFGR2 = ADC_CFGR2_ROVSE
             | (((1UL << cfg->ovsLog2) - 1UL) << ADC_CFGR2_OVSR_Pos)
             | ((uint32_t)(cfg->ovsLog2 - 4U) << ADC_CFGR2_OVSS_Pos);

    /*    Sequence, preselection and sampling time of each channel */
    uint32_t sqr[4]   = { (uint32_t)(cfg->count - 1U) << ADC_SQR1_LEN_Pos, 0U, 0U, 0U };
    uint32_t pcsel    = 0U;
    uint32_t smpr1    = a->SMPR1;
    uint32_t smpr2    = a->SMPR2;
    for (uint32_t i = 0U; i < cfg->count; i++) {
        uint32_t ch   = cfg->channels[i];
        uint32_t rank = i + 1U;                         /* SQ1 is in SQR1 after LEN */
        sqr[rank / 5U] |= ch << (6U * (rank % 5U));
        pcsel |= 1UL << ch;
        if (ch < 10U) {
            smpr1 = (smpr1 & ~(7UL << (3U * ch))) | ((uint32_t)cfg->sampleTime << (3U * ch));
        } else {
            smpr2 = (smpr2 & ~(7UL << (3U * (ch - 10U)))) | ((uint32_t)cfg->sampleTime << (3U * (ch - 10U)));
        }
    }
    a->SQR1  = sqr[0];
    a->SQR2  = sqr[1];
    a->SQR3  = sqr[2];
    a->SQR4  = sqr[3];
    a->PCSEL = pcsel;
    a->SMPR1 = smpr1;
    a->SMPR2 = smpr2;

    /* 7. Enable: ADEN can be cleared by the calibration logic in the first 4 ADC
     *    cycles after ADCAL ends, so keep setting it until ADRDY (as ST does) */
    a->ISR = ADC_ISR_ADRDY;
    start = tick_ms();
    while ((a->ISR & ADC_ISR_ADRDY) == 0U) {
        if ((a->CR & ADC_CR_ADEN) == 0U) {
            cr_set(a, ADC_CR_ADEN);
        }
        if (timed_out(start, ENABLE_TIMEOUT_MS)) {
            return Bare_TIMEOUT;
        }
    }
    return Bare_OK;
}

BareM_StatusTypeDef ADC_ReadSequence(const ADC_Config *cfg, uint16_t *out, uint32_t timeoutMs)
{
    ADC_TypeDef *a = cfg->adc;

    if ((out == NULL) || ((a->CR & ADC_CR_ADEN) == 0U)) {
        return Bare_ERROR;
    }
    if ((a->CR & ADC_CR_ADSTART) != 0U) {
        return Bare_BUSY;
    }

    a->ISR = ADC_ISR_EOC | ADC_ISR_EOS | ADC_ISR_OVR;
    cr_set(a, ADC_CR_ADSTART);

    const uint32_t start = tick_ms();
    for (uint32_t i = 0U; i < cfg->count; i++) {
        while ((a->ISR & ADC_ISR_EOC) == 0U) {
            if (timed_out(start, timeoutMs)) {
                cr_set(a, ADC_CR_ADSTP);
                while ((a->CR & ADC_CR_ADSTART) != 0U) { }
                return Bare_TIMEOUT;
            }
        }
        out[i] = (uint16_t)a->DR;               /* reading DR clears EOC */
    }

    while ((a->ISR & ADC_ISR_EOS) == 0U) {
        if (timed_out(start, timeoutMs)) {
            return Bare_TIMEOUT;
        }
    }
    a->ISR = ADC_ISR_EOS;
    return Bare_OK;
}
