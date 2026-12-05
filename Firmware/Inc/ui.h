/*
 *  ***  Polarity Checker screen (LVGL, 128 x 128 round)  ***
 *
 *  Black background, white numbers. The state is shown in colour:
 *    - ring around the edge and state word: green OK (large) / red REVERSED
 *      (flashing 750 ms on, 250 ms off) / grey unknown
 *    - battery voltage, large, white
 */
#ifndef UI_H
#define UI_H

#include "BareM_Def.h"
#include "polarity.h"

/* Start-up logo ("Max" / "Joule", white on a dithered black-to-dark-blue-grey gradient) */
void ui_splash(void);

/* Main screen. If the logo is shown: crossfade over 300 ms (CROSSFADE_MS in ui.c),
 * the logo fades out while the main screen fades in, then the logo is deleted.
 * Call ui_update() right after, so the main screen has its values during the fade. */
void ui_init(void);

/* stable: debounced state (Polarity_Stable); vbat_mv: voltage to show (sign ignored);
 * st: measurement status. Only what changed is redrawn. */
void ui_update(Polarity_State stable, int32_t vbat_mv, BareM_StatusTypeDef st);

/* Power-saving warning: hides the measurement and shows "Power-saving / will turn off /
 * in N sec" (the ring keeps its colour). Call it again to update N. From then on,
 * ui_update() leaves the screen unchanged. */
void ui_power_warning(uint32_t secondsLeft);

/* Ring and message fade out to black over ms (before the board switches off). */
void ui_fade_out(uint32_t ms);

#endif /* UI_H */
