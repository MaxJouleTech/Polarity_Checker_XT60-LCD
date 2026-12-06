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

#include <stdbool.h>
#include <stdint.h>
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

/* Calibration screen (driven by calmode.c):
 *   "CAL n" in yellow near the top (n = points accepted), the voltage near the centre,
 *   one status line at the bottom (value sent by the PC, "refused", "saved"...).
 *   The ring keeps showing the polarity; no zone colours, no flashing.
 * ui_cal_mode(true) switches the layout, ui_cal_mode(false) goes back to the normal
 * screen (redrawn at the next ui_update). ui_update() keeps updating the voltage. */
typedef enum {
    UI_CAL_GREY = 0,        /* neutral: "0 / 4 points", "cleared" */
    UI_CAL_BLUE,            /* a value sent by the PC: "24.00 V" (blinking while measured),
                               then "24.00 V (tick)" */
    UI_CAL_RED,             /* "refused" */
    UI_CAL_GREEN            /* (spare) */
} UI_CalColor;

void ui_cal_mode(bool on);
void ui_cal_title(uint32_t points);
void ui_cal_status(const char *text, UI_CalColor color);
/* Same, blinking fast (150 ms on / 75 ms off) until the next ui_cal_status, ui_cal_saved
 * or ui_cal_mode: used while a point is being measured (3 s) */
void ui_cal_status_blink(const char *text, UI_CalColor color);

/* After SAVE: only "Calibration" / "saved" (large, light green) / "n point(s)" and the khaki
 * ring, which erases counterclockwise from the top in UI_CAL_SAVED_MS. Call
 * ui_cal_mode(false) after that time (back to the main screen); ui_cal_title /
 * ui_cal_status before it (a new command) bring the CAL layout back. */
#define UI_CAL_SAVED_MS     2000U
void ui_cal_saved(uint32_t points);

/* Power-saving warning: hides the measurement and shows "Power-saving / will turn off /
 * in N sec" (the ring keeps its colour). Call it again to update N. From then on,
 * ui_update() leaves the screen unchanged. */
void ui_power_warning(uint32_t secondsLeft);

/* Remove the power-saving warning (calibration started during the countdown): back to
 * the measurement screen at the next ui_update(). */
void ui_power_warning_cancel(void);

/* Ring and message fade out to black over ms (before the board switches off). */
void ui_fade_out(uint32_t ms);

#endif /* UI_H */
