/*
 *  ***  Calibration mode: commands from a PC terminal over the UART  ***
 *
 *  Terminal settings: 9600 baud, 8N1, no flow control (STLINK-V3 virtual COM port or
 *  the UART pads). One command per line, ended by Enter (CR and/or LF). Hercules: add
 *  $0D$0A after the command in the Send box, or press Enter in the main window after
 *  sending it. Upper or lower case.
 *
 *    CAL             calibration mode: the screen shows "CAL", earlier points cleared
 *    CAL 24.00       add a point: the PC says "the battery is at 24.00 V" (measured with
 *                    a good meter at the XT60; 0 to 3 decimals, "V" allowed at the end;
 *                    answers and screen use 2 decimals). The board averages 30 readings (3 s) and
 *                    accepts or refuses the point. 1 to 4 points, at least 3 V apart,
 *                    5..51 V, polarity OK. Also enters calibration mode if needed.
 *    SAVE            the best line through the points becomes the correction in use,
 *                    "Calibration / saved / n points" is shown for 2 s, then the main screen
 *                    (step 1: kept until power-off; step 2: stored in flash)
 *    CLEAR           no correction any more, points cleared
 *
 *  Every command gets a one-line text answer on the terminal (with the reason when a
 *  point is refused). The board never sends anything on its own. While in calibration mode, the big number on the screen is the
 *  reading corrected by the line through the points so far, i.e. what SAVE would give.
 *  Unplugging leaves calibration mode without saving.
 */
#ifndef CALMODE_H
#define CALMODE_H

#include <stdint.h>
#include "BareM_Def.h"
#include "polarity.h"

/* Start the UART (9600 baud) and listening. Call once, after ui_init(). */
BareM_StatusTypeDef CalMode_Init(void);

/* Give every new measurement (every 100 ms): used for the 3-second average */
void CalMode_OnMeasure(const Polarity_Result *r, BareM_StatusTypeDef st);

/* Call from the main loop: handles received commands and timers */
void CalMode_Poll(void);

/* 1 while the calibration screen is shown (the main loop then pauses power saving) */
uint32_t CalMode_Active(void);

/* Reading (average, mV, uncorrected) -> value to show: corrected by the line of the
 * points so far in calibration mode (if any), else by the correction in use */
int32_t CalMode_Correct(int32_t measured_mv);

#endif /* CALMODE_H */
