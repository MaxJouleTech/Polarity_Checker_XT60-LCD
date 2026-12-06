/*
 *  ***  Voltage calibration: best straight line through 1 to 4 points  ---  see calib.h  ***
 *
 *  Least squares, x = measured, y = true (sent by the PC):
 *    gain   = sum((x - mean_x) * (y - mean_y)) / sum((x - mean_x)^2)
 *    offset = mean_y - gain * mean_x
 *  Computed in float (the Cortex-M33 has an FPU); x is centred on its mean first, so
 *  the sums stay small and float precision is plenty (errors far below 1 mV).
 */
#include "calib.h"

typedef struct {
    float x_mv;     /* measured (average, uncorrected) */
    float y_mv;     /* true (sent by the PC) */
} Cal_Point;

static Cal_Point pts[CAL_MAX_POINTS];
static uint32_t  n_pts;
static Cal_Line  active = { 1.0f, 0.0f, 0U };

static float fabs_f(float v) { return (v < 0.0f) ? -v : v; }

/* Line through 'n' points of 'p' (n >= 1) */
static Cal_Line fit(const Cal_Point *p, uint32_t n)
{
    Cal_Line l = { 1.0f, 0.0f, 0U };
    if (n == 0U) {
        return l;
    }

    float mx = 0.0f;
    float my = 0.0f;
    for (uint32_t i = 0U; i < n; i++) {
        mx += p[i].x_mv;
        my += p[i].y_mv;
    }
    mx /= (float)n;
    my /= (float)n;

    if (n == 1U) {                              /* offset only */
        l.gain = 1.0f;
    } else {
        float sxy = 0.0f;
        float sxx = 0.0f;
        for (uint32_t i = 0U; i < n; i++) {
            float dx = p[i].x_mv - mx;
            sxy += dx * (p[i].y_mv - my);
            sxx += dx * dx;
        }
        l.gain = (sxx > 0.0f) ? (sxy / sxx) : 1.0f;
    }
    l.offset_mv = my - (l.gain * mx);
    l.valid     = 1U;
    return l;
}

void Cal_ClearPoints(void)
{
    n_pts = 0U;
}

uint32_t Cal_PointCount(void)
{
    return n_pts;
}

Cal_Result Cal_CheckTrue(int32_t true_mv)
{
    if (n_pts >= CAL_MAX_POINTS) {
        return CAL_ERR_FULL;
    }
    if ((true_mv < CAL_MIN_MV) || (true_mv > CAL_MAX_MV)) {
        return CAL_ERR_RANGE;
    }
    for (uint32_t i = 0U; i < n_pts; i++) {
        if (fabs_f(pts[i].y_mv - (float)true_mv) < (float)CAL_MIN_SPACING_MV) {
            return CAL_ERR_CLOSE;
        }
    }
    return CAL_ACCEPTED;
}

Cal_Result Cal_AddPoint(int32_t true_mv, float measured_mv)
{
    Cal_Result r = Cal_CheckTrue(true_mv);
    if (r != CAL_ACCEPTED) {
        return r;
    }
    if (fabs_f((float)true_mv - measured_mv) > (float)CAL_MAX_DIFF_MV) {
        return CAL_ERR_FAR;
    }

    /* Try the line with the new point; keep the point only if the line is plausible */
    pts[n_pts].x_mv = measured_mv;
    pts[n_pts].y_mv = (float)true_mv;
    Cal_Line l = fit(pts, n_pts + 1U);
    if ((fabs_f(l.gain - 1.0f) > CAL_MAX_GAIN_ERR) || (fabs_f(l.offset_mv) > CAL_MAX_OFFSET_MV)) {
        return CAL_ERR_FIT;
    }
    n_pts++;
    return CAL_ACCEPTED;
}

uint32_t Cal_RemoveLast(int32_t *true_mv)
{
    if (n_pts == 0U) {
        return 0U;
    }
    n_pts--;
    float y = pts[n_pts].y_mv;
    *true_mv = (int32_t)((y >= 0.0f) ? (y + 0.5f) : (y - 0.5f));
    return 1U;
}

Cal_Line Cal_FitPoints(void)
{
    return fit(pts, n_pts);
}

void Cal_SetActive(const Cal_Line *line)
{
    active = *line;
}

Cal_Line Cal_GetActive(void)
{
    return active;
}

int32_t Cal_Apply(const Cal_Line *line, int32_t measured_mv)
{
    if ((line == 0) || (line->valid == 0U)) {
        return measured_mv;
    }
    float v = (line->gain * (float)measured_mv) + line->offset_mv;
    return (int32_t)((v >= 0.0f) ? (v + 0.5f) : (v - 0.5f));
}
