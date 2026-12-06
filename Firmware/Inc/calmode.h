/*
 *  ***  Calibration mode: commands from a PC terminal over the UART  ***
 *
 *  Terminal settings: 115200 baud, 8N1, no flow control (STLINK-V3 virtual COM port or
 *  the UART pads). One command per line, ended by Enter (CR and/or LF). Hercules: add
 *  $0D$0A after the command in the Send box, or press Enter in the main window after
 *  sending it. Commands are case-insensitive ("cal", "Save", "help"...).
 *
 *    READ            the voltage now (average of the last 1 s, = the screen) with the
 *                    polarity; when calibrated, the raw (uncorrected) value too. Works in
 *                    any mode; handy to check the calibration against a meter at other
 *                    voltages.
 *    CAL             calibration mode: the screen shows "CAL", earlier points cleared;
 *                    the answer explains how to send values and tells what is stored
 *    CAL 24.00       add a point: the PC says "the battery is at 24.00 V" (measured with
 *                    a good meter at the XT60; 0 to 3 decimals, "." or ",", "V" allowed at
 *                    the end; answers and screen use 2 decimals). The board averages 30
 *                    readings (3 s) and accepts or refuses the point. 1 to 4 points, at
 *                    least 3 V apart, 5..51 V, polarity OK. Also enters calibration mode.
 *    UNDO            while a point is being measured: stop it. Otherwise: remove the last
 *                    accepted point. Calibration mode only.
 *    SAVE            use it ONCE, after your last point (1 to 4 points): the best line
 *                    through all the points becomes the correction in use,
 *                    "Calibration / saved / n points" is shown for 2 s, then the main screen.
 *                    Stored in flash first (calstore.h): kept through power-off and normal
 *                    firmware updates. If the flash write fails, the answer says so, the
 *                    previous calibration stays and the board stays in calibration mode.
 *    CLEAR           removes all calibration points: no correction any more (the stored
 *                    calibration too, in flash)
 *    HELP  or INFO   name, version and build month (version.h), chip ID, the calibration
 *                    stored, and the list of commands. No change to the screen or mode.
 *
 *  Every command gets a text answer on the terminal (with the reason when a point is
 *  refused). The board sends nothing on its own, with one exception: after 10 minutes in
 *  calibration mode without any command it leaves that mode (power saving is paused in
 *  it), drops the points not saved and says so on the terminal.
 *  While in calibration mode, the big number on the screen is the reading corrected by
 *  the line through the points so far, i.e. what SAVE would give.
 *  Unplugging leaves calibration mode without saving.
 */
#ifndef CALMODE_H
#define CALMODE_H

#include <stdint.h>
#include "BareM_Def.h"
#include "polarity.h"

/* Load the calibration stored in flash, then start the UART (115200 baud) and listening.
 * Call once, before the first measurement is shown (no display access here). */
BareM_StatusTypeDef CalMode_Init(void);

/* Give every new measurement (every 100 ms): used for the 3-second average */
void CalMode_OnMeasure(const Polarity_Result *r, BareM_StatusTypeDef st);

/* Call from the main loop: handles received commands and timers */
void CalMode_Poll(void);

/* 1 while the calibration screen is shown (the main loop then pauses power saving) */
uint32_t CalMode_Active(void);

/* 1 if a command line came in since the last call (then cleared): someone is using the
 * board from the PC, so the main loop starts the power-saving time again. Any line
 * counts, even an unknown command: READ, HELP... all keep the board on. */
uint32_t CalMode_CommandSeen(void);

/* Reading (average, mV, uncorrected) -> value to show: corrected by the line of the
 * points so far in calibration mode (if any), else by the correction in use */
int32_t CalMode_Correct(int32_t measured_mv);

#endif /* CALMODE_H */
