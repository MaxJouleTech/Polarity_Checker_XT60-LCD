/*
 *  ***  Polarity measurement  ---  XT60 probes A (pin P) and B (pin N)  ***
 *
 *  Board input network, per probe (schematic Pol_Checker, R3/R6/R7 and R2/R4/R5):
 *
 *      probe --- fuse --- 220k ---+--- ADC pin (100 nF, BAV199 clamp)
 *                                 +--- 47k --- +3.3VA     (bias: reads slightly negative)
 *                                 +--- 12k --- GND        (GND = bridge minus output)
 *
 *      ADC node = k * V_probe + b * VDDA        k = Rp/220k, b = Rp/47k, Rp = 220k//47k//12k
 *      =>  V_probe = VDDA * (ADC fraction - b) / k          range about -15 V .. +64 V
 *
 *  VDDA is measured at every reading with the factory-calibrated internal reference.
 *  V_bat = V_A - V_B: the bridge diode drop cancels; the sign is the polarity.
 *  Polarity is "OK" when A (XT60 P) is positive.
 */
#ifndef POLARITY_H
#define POLARITY_H

#include <stdint.h>
#include "BareM_Def.h"

typedef enum {
    POL_NONE = 0,       /* |V_bat| below the threshold */
    POL_OK,             /* A positive: battery connected the right way */
    POL_REVERSED        /* B positive */
} Polarity_State;

typedef struct {
    int32_t  va_mv;     /* probe A against board GND */
    int32_t  vb_mv;     /* probe B against board GND */
    int32_t  vbat_mv;   /* V_A - V_B */
    uint32_t vdda_mv;   /* measured supply / ADC reference */
    uint16_t raw_a, raw_b, raw_vref;    /* 16-bit ADC results */
    Polarity_State state;
} Polarity_Result;

BareM_StatusTypeDef Polarity_Init(void);

/* One complete measurement (about 3 ms, blocking) */
BareM_StatusTypeDef Polarity_Measure(Polarity_Result *r);

/* Debounce: returns the last state seen on POL_STABLE_COUNT consecutive calls.
 * Call once per measurement with r->state. Starts as POL_NONE. */
#define POL_STABLE_COUNT    3U
Polarity_State Polarity_Stable(Polarity_State now);

#endif /* POLARITY_H */
