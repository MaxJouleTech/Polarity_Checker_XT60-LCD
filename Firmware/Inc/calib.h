/*
 *  ***  Voltage calibration: best straight line through 1 to 4 points  ***
 *
 *  HOW IT WORKS
 *  The measurement chain (resistor dividers + ADC) is a straight line: its errors are an
 *  offset (mostly the 1 % bias resistors, up to about +/-0.25 V) and a small gain error
 *  (about 0.2 %). The calibration measures the battery voltage at 1 to 4 known voltages
 *  and fits the best straight line (least squares):
 *
 *      corrected = gain x measured + offset
 *
 *    1 point:     gain = 1, offset only (the largest error)
 *    2..4 points: gain and offset; extra points average out the small error of each
 *                 point (reference meter reading, noise)
 *
 *  The same line is applied to the signed reading V_A - V_B, so a REVERSED reading gets
 *  the offset correction too (only the small difference between the two probes' gains
 *  is left).
 *
 *  This module only does the arithmetic and keeps the points; it knows nothing about
 *  the UART or the screen (see calmode.c).
 */
#ifndef CALIB_H
#define CALIB_H

#include <stdint.h>

#define CAL_MAX_POINTS      4U
#define CAL_MIN_MV          5000        /* calibration voltage range (board limits) */
#define CAL_MAX_MV          51000
#define CAL_MAX_DIFF_MV     1000        /* sent value vs. reading: more = typo / wiring */
#define CAL_MIN_SPACING_MV  3000        /* closer points make the gain unreliable */
#define CAL_MAX_GAIN_ERR    0.02f       /* |gain - 1| above this = not resistor tolerance */
#define CAL_MAX_OFFSET_MV   1000.0f

/* Correction line. valid = 0: no correction (gain 1, offset 0). */
typedef struct {
    float    gain;
    float    offset_mv;
    uint32_t valid;
} Cal_Line;

typedef enum {
    CAL_ACCEPTED = 0,
    CAL_ERR_FULL,           /* already CAL_MAX_POINTS points */
    CAL_ERR_RANGE,          /* sent voltage outside CAL_MIN_MV..CAL_MAX_MV */
    CAL_ERR_FAR,            /* reading more than CAL_MAX_DIFF_MV from the sent voltage */
    CAL_ERR_CLOSE,          /* less than CAL_MIN_SPACING_MV from an existing point */
    CAL_ERR_FIT             /* the line would need an implausible gain or offset */
} Cal_Result;

/* Points being collected (calibration in progress) */
void       Cal_ClearPoints(void);
uint32_t   Cal_PointCount(void);
/* true_mv: voltage sent by the PC; measured_mv: average reading (uncorrected).
 * On CAL_ACCEPTED the point is kept; on any error nothing changes. */
Cal_Result Cal_AddPoint(int32_t true_mv, float measured_mv);
/* Checks that only need the PC's value (count, range, spacing): done before measuring,
 * so a wrong value is refused at once instead of after 3 s. CAL_ACCEPTED = go ahead. */
Cal_Result Cal_CheckTrue(int32_t true_mv);
/* UNDO: remove the last point added. Returns 1 and its PC value in *true_mv, or 0 if
 * there is no point. */
uint32_t   Cal_RemoveLast(int32_t *true_mv);
/* Best line through the points collected so far (valid = 0 if none) */
Cal_Line   Cal_FitPoints(void);

/* Correction in use for the display (step 1: RAM; step 2: stored in flash) */
void       Cal_SetActive(const Cal_Line *line);
Cal_Line   Cal_GetActive(void);

/* Apply a line to a reading in mV (rounded). valid = 0: reading unchanged. */
int32_t    Cal_Apply(const Cal_Line *line, int32_t measured_mv);

#endif /* CALIB_H */
