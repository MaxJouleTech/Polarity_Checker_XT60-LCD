/*
 *  ***  Polarity Checker screen  ---  see ui.h  ***
 */
#include "ui.h"
#include "lvgl.h"

/* ---- Look: change here ---------------------------------------------------- */
#define COLOR_OK        lv_color_hex(0x00C853)      /* green: "OK" text */
#define COLOR_REVERSED  lv_color_hex(0xFF1744)      /* red: "REVERSED" text */
#define RING_OK         lv_color_hex(0x008C4A)      /* ring: deep green, slight blue */
#define RING_REVERSED   lv_color_hex(0xA60F2C)      /* ring: same red, 35 % darker */
#define COLOR_NONE      lv_color_hex(0x404040)      /* dark grey */
#define COLOR_ERROR     lv_color_hex(0xFF9100)      /* orange */
#define COLOR_OK_HIGH   lv_color_hex(0xFF9100)      /* orange: "OK" near the maximum input voltage */
#define COLOR_VOLT_HIGH lv_color_hex(0xFFCC80)      /* light orange: the voltage, same zone */
#define COLOR_OK_LOW    lv_color_hex(0x4FC3F7)      /* light blue: "OK" and "Low", input voltage low */
#define COLOR_TEXT      lv_color_hex(0xFFFFFF)      /* white */
#define COLOR_BG        lv_color_hex(0x000000)      /* black */
#define RING_WIDTH      5                           /* px */

/* Near the maximum input voltage: the TVS diode (SMAJ51A) is rated 51 V continuous.
 * From OK_HIGH_MV the "OK" turns orange; back to green below OK_HIGH_MV - hysteresis. */
#define OK_HIGH_MV      49000                       /* mV */
#define OK_HIGH_HYST_MV 300                         /* mV */
#define LOOK_OK_HIGH    10                          /* screen state: OK, voltage high */
#define LOOK_ERROR      99                          /* screen state: measurement error */

/* Low input voltage: the LM5165 regulator (3.3 V) starts to lose regulation below about
 * 5 V at the XT60 (two bridge diode drops + its dropout). Below OK_LOW_MV: light blue
 * "OK" and "Low"; back to normal from OK_LOW_MV + hysteresis. */
#define OK_LOW_MV       5000                        /* mV */
#define OK_LOW_HYST_MV  300                         /* mV */
#define LOOK_OK_LOW     11                          /* screen state: OK, voltage low */

/* True overvoltage: above the TVS diode's continuous rating (SMAJ51A, 51 V). Same look as
 * the orange zone, plus "High" below the voltage; clears below OVER_MV - hysteresis. */
#define OVER_MV         51000                       /* mV */
#define OVER_HYST_MV    300                         /* mV */
#define LOOK_OK_OVER    12                          /* screen state: OK, overvoltage */

/* Start-up logo: "Max" / "Joule" in Fandore 22 px (logo glyphs only, ~2 KB) */
#define LOGO_BG_TOP         0x000000UL              /* background at the top: black ... */
#define LOGO_BG_BOTTOM      0x0A1020UL              /* ... to very dark slate blue at the bottom */
#define LOGO_COLOR          lv_color_hex(0xFFFFFF)  /* white */
#define LOGO_ROW_GAP        6                       /* px between the two rows */
#define LOGO_FADE_IN_MS     50U                     /* the text fades in over the background */
#define CROSSFADE_MS        300U                    /* logo out + main screen in, at the same time */
#define LOGO_RING_COLOR     lv_color_hex(0x8B5A2B)  /* brown ring traced around the logo */
#define LOGO_RING_TRACE_MS  300U                    /* two half rings, joined at the end */
#define LOGO_RING_WIDTH     5                       /* px: brown logo ring */

LV_FONT_DECLARE(font_fandore_22);
LV_FONT_DECLARE(font_volt_28);      /* Montserrat 28, tabular digits: the voltage never shifts */

#define FONT_OK         (&lv_font_montserrat_22)    /* "OK": between the state text and the voltage */
#define FONT_STATE      (&lv_font_montserrat_14)    /* "REVERSED", "---", "ERROR": must fit */
#define Y_OK            (-23)                       /* vertical positions from the centre */
#define Y_STATE         (-20)
#define Y_VOLT          13
#define Y_LOW           38                          /* "Low", below the voltage */
#define INFO_LINE_GAP   3                           /* px between the power-saving lines */
#define X_OK            (-1)                        /* horizontal shifts from the centre */

/* Calibration mode (see calmode.c): title near the top, voltage near the centre, one
 * line at the bottom for the value sent by the PC. Positions checked in the simulator
 * against the round glass: no text within 5 px of the ring. */
#define COLOR_CAL       lv_color_hex(0xFFD740)      /* yellow: "CAL n" */
#define COLOR_SAVED     lv_color_hex(0x81C784)      /* light green: "saved" after SAVE */
#define RING_CAL        lv_color_hex(0x6B6B2B)      /* khaki, between the green ring and the
                                                       logo's brown: polarity OK in CAL mode
                                                       (REVERSED stays red) */
#define COLOR_CAL_GREY  lv_color_hex(0x9E9E9E)      /* "0 / 4 points", "cleared" */
#define Y_CAL_TITLE     (-33)
#define Y_CAL_VOLT      2
#define Y_CAL_STATUS    32
#define Y_SAVED_GAP     24                          /* "Calibration saved n points": line spacing */
#define CAL_BLINK_ON_MS  150U                       /* value being measured: 150 ms shown ... */
#define CAL_BLINK_OFF_MS 75U                        /* ... 75 ms hidden (about 4.4 blinks per second) */
#define X_VOLT          1

/* REVERSED flashes: on 3 steps, off 1 step -> 750 ms on / 250 ms off, 1 s cycle */
#define BLINK_STEP_MS   250U
#define BLINK_STEPS     4U

static lv_obj_t   *splash;
static lv_obj_t   *splash_text;
static lv_obj_t   *splash_ring_l;                  /* left half: top -> down the left -> bottom */
static lv_obj_t   *splash_ring_r;                  /* right half: bottom -> up the right -> top */
static lv_obj_t   *splash_bg;

/* Logo background: a 4-pixel-wide dithered vertical gradient, tiled over the screen.
 * RGB565 has only 32 levels per colour (64 for green): a dark gradient has very few.
 * A 4 x 4 ordered (Bayer) pattern mixes neighbouring levels: 16 steps between each. */
#define BG_W    4
#define BG_H    128
static uint16_t       logo_bg_px[BG_H * BG_W];
static lv_image_dsc_t logo_bg_img;

/* One channel of one pixel: 8-bit start/end, row y -> dithered level of 'bits' bits */
static uint32_t dither_channel(uint32_t from, uint32_t to, uint32_t y, uint32_t bits, uint32_t th)
{
    uint32_t max = (1UL << bits) - 1U;
    uint32_t c16 = (from * 16U * (BG_H - 1U - y) + to * 16U * y) / (BG_H - 1U);  /* 1/16 steps */
    uint32_t l16 = (c16 * max) / 255U;                  /* in 1/16 of an output level */
    uint32_t l   = (l16 >> 4) + (((l16 & 15U) > th) ? 1U : 0U);
    return (l > max) ? max : l;
}

static void logo_bg_make(void)
{
    static const uint8_t bayer[4][4] = {
        {  0U,  8U,  2U, 10U }, { 12U,  4U, 14U,  6U },
        {  3U, 11U,  1U,  9U }, { 15U,  7U, 13U,  5U },
    };
    const uint32_t r0 = (LOGO_BG_TOP >> 16) & 0xFFU,    r1 = (LOGO_BG_BOTTOM >> 16) & 0xFFU;
    const uint32_t g0 = (LOGO_BG_TOP >> 8) & 0xFFU,     g1 = (LOGO_BG_BOTTOM >> 8) & 0xFFU;
    const uint32_t b0 = LOGO_BG_TOP & 0xFFU,            b1 = LOGO_BG_BOTTOM & 0xFFU;

    for (uint32_t y = 0U; y < BG_H; y++) {
        for (uint32_t x = 0U; x < BG_W; x++) {
            uint32_t th = bayer[y & 3U][x & 3U];
            uint32_t r  = dither_channel(r0, r1, y, 5U, th);
            uint32_t g  = dither_channel(g0, g1, y, 6U, th);
            uint32_t b  = dither_channel(b0, b1, y, 5U, th);
            logo_bg_px[y * BG_W + x] = (uint16_t)((r << 11) | (g << 5) | b);
        }
    }

    logo_bg_img.header.magic  = LV_IMAGE_HEADER_MAGIC;
    logo_bg_img.header.cf     = LV_COLOR_FORMAT_RGB565;
    logo_bg_img.header.w      = BG_W;
    logo_bg_img.header.h      = BG_H;
    logo_bg_img.header.stride = BG_W * 2U;
    logo_bg_img.data_size     = sizeof logo_bg_px;
    logo_bg_img.data          = (const uint8_t *)logo_bg_px;
}
static lv_obj_t   *ring;
static lv_obj_t   *state_label;
static lv_obj_t   *volt_label;
static lv_obj_t   *low_label;
static lv_obj_t   *info_label;                    /* power-saving message */
static bool        power_warning;                 /* the warning screen is shown */
static bool        cal_mode;                      /* calibration screen is shown */
static int32_t     last_look = -1;                /* state shown now (-1: redraw all) */
static int32_t     cal_ring = -1;                 /* calibration: ring colour shown (state) */
static lv_obj_t   *saved_lbl[3];                  /* "Calibration" / "saved" / "n points" */
static lv_obj_t   *saved_arc;                     /* khaki ring erasing during that message */
static lv_timer_t *cal_blink_timer;               /* bottom row blinking while measuring */
static void cal_blink_cb(lv_timer_t *t);
static lv_timer_t *blink_timer;
static uint32_t    blink_step;

/* mV -> "16.18" (rounded to 10 mV), no float printf needed */
static void fmt_volts(char *buf, uint32_t size, int32_t mv)
{
    uint32_t a = (uint32_t)((mv < 0) ? -mv : mv);
    a = (a + 5U) / 10U;
    lv_snprintf(buf, size, "%u.%02u", (unsigned)(a / 100U), (unsigned)(a % 100U));
}

/* LVGL timer, every BLINK_STEP_MS while REVERSED is shown: hidden on the last step */
static void blink_cb(lv_timer_t *t)
{
    (void)t;
    blink_step = (blink_step + 1U) % BLINK_STEPS;
    lv_obj_set_hidden(state_label, blink_step == (BLINK_STEPS - 1U));
}

static void blink(bool on)
{
    blink_step = 0U;
    lv_obj_set_hidden(state_label, false);      /* always start / stop visible */
    if (on) {
        lv_timer_reset(blink_timer);
        lv_timer_resume(blink_timer);
    } else {
        lv_timer_pause(blink_timer);
    }
}

/* Animation step: logo text opacity */
static void logo_opa_cb(void *obj, int32_t v)
{
    lv_obj_set_style_text_opa((lv_obj_t *)obj, (lv_opa_t)v, 0);
}

/* Animation step: logo background (gradient image) opacity, over black */
static void bg_opa_cb(void *obj, int32_t v)
{
    lv_obj_set_style_image_opa((lv_obj_t *)obj, (lv_opa_t)v, 0);
}

/* Animation step: main ring (border) opacity */
static void border_opa_cb(void *obj, int32_t v)
{
    lv_obj_set_style_border_opa((lv_obj_t *)obj, (lv_opa_t)v, 0);
}

/* End of the crossfade: the logo (parent of the gradient image) is deleted */
static void splash_gone_cb(lv_anim_t *a)
{
    lv_obj_delete(lv_obj_get_parent((lv_obj_t *)a->var));
}

/* Animation steps: logo ring opacity and traced angle */
static void ring_opa_cb(void *obj, int32_t v)
{
    lv_obj_set_style_arc_opa((lv_obj_t *)obj, (lv_opa_t)v, LV_PART_INDICATOR);
}

/* Arc angles: 0 = top (rotation 270), increasing clockwise. Both halves grow
 * counter-clockwise by v degrees (0..180) from their start point. */
static void ring_left_cb(void *obj, int32_t v)          /* from the top (360) down the left */
{
    lv_arc_set_angles((lv_obj_t *)obj, (lv_value_precise_t)(360 - v), 360);
}

static void ring_right_cb(void *obj, int32_t v)         /* from the bottom (180) up the right */
{
    lv_arc_set_angles((lv_obj_t *)obj, (lv_value_precise_t)(180 - v), 180);
}

/* One half of the logo ring: invisible at first, on the edge of the glass */
static lv_obj_t *logo_ring_half(lv_obj_t *parent)
{
    lv_obj_t *arc = lv_arc_create(parent);
    lv_obj_set_size(arc, 128, 128);
    lv_obj_set_pos(arc, 0, 0);
    lv_obj_set_style_pad_all(arc, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(arc, 0, LV_PART_INDICATOR);
    lv_obj_remove_style(arc, NULL, LV_PART_KNOB);
    lv_obj_set_clickable(arc, false);
    lv_obj_set_style_arc_opa(arc, LV_OPA_TRANSP, LV_PART_MAIN);            /* no track */
    lv_obj_set_style_arc_width(arc, LOGO_RING_WIDTH, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc, LOGO_RING_COLOR, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(arc, LV_OPA_TRANSP, LV_PART_INDICATOR);
    lv_arc_set_rotation(arc, 270);                                          /* 0 deg = top */
    lv_arc_set_bg_angles(arc, 0, 360);
    lv_arc_set_angles(arc, 0, 0);
    return arc;
}

/* Start one animation: obj, step function, from -> to, duration, curve */
static void anim_start(void *obj, lv_anim_exec_xcb_t cb, int32_t from, int32_t to,
                       uint32_t ms, lv_anim_path_cb_t path)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_exec_cb(&a, cb);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_duration(&a, ms);
    lv_anim_set_path_cb(&a, path);
    lv_anim_start(&a);
}

void ui_splash(void)
{
    /* On the top layer: drawn over the main screen until ui_init() deletes it */
    splash = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(splash);
    lv_obj_set_size(splash, 128, 128);
    lv_obj_set_pos(splash, 0, 0);
    lv_obj_set_style_bg_opa(splash, LV_OPA_TRANSP, 0);  /* the gradient image is the background:
                                                           the main screen shows through it */

    /* Dithered gradient background, tiled */
    logo_bg_make();
    lv_obj_t *bg = lv_image_create(splash);
    lv_image_set_src(bg, &logo_bg_img);
    lv_obj_set_size(bg, 128, 128);
    lv_image_set_inner_align(bg, LV_IMAGE_ALIGN_TILE);
    lv_obj_set_pos(bg, 0, 0);
    splash_bg = bg;

    /* Two rows, each centred, the pair centred vertically */
    lv_obj_t *logo = lv_label_create(splash);
    splash_text = logo;
    lv_obj_set_style_text_font(logo, &font_fandore_22, 0);
    lv_obj_set_style_text_color(logo, LOGO_COLOR, 0);
    lv_obj_set_style_text_align(logo, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_line_space(logo, LOGO_ROW_GAP, 0);
    lv_label_set_text(logo, "Max\nJoule");
    lv_obj_center(logo);

    /* Text starts invisible and fades in; the background is there at once */
    lv_obj_set_style_text_opa(logo, LV_OPA_TRANSP, 0);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, logo);
    lv_anim_set_exec_cb(&a, logo_opa_cb);
    lv_anim_set_values(&a, LV_OPA_TRANSP, LV_OPA_COVER);
    lv_anim_set_duration(&a, LOGO_FADE_IN_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);

    /* Outer ring in two halves drawn at the same time, both counter-clockwise:
     * left from the top to the bottom, right from the bottom to the top. They join
     * after LOGO_RING_TRACE_MS. Fading in with the text. */
    splash_ring_l = logo_ring_half(splash);
    splash_ring_r = logo_ring_half(splash);
    anim_start(splash_ring_l, ring_opa_cb, LV_OPA_TRANSP, LV_OPA_COVER, LOGO_FADE_IN_MS, lv_anim_path_ease_out);
    anim_start(splash_ring_r, ring_opa_cb, LV_OPA_TRANSP, LV_OPA_COVER, LOGO_FADE_IN_MS, lv_anim_path_ease_out);
    anim_start(splash_ring_l, ring_left_cb,  0, 180, LOGO_RING_TRACE_MS, lv_anim_path_ease_in_out);
    anim_start(splash_ring_r, ring_right_cb, 0, 180, LOGO_RING_TRACE_MS, lv_anim_path_ease_in_out);
}

/* Logo part of the crossfade: text, ring halves and gradient fade out. Each is a
 * plain per-object opacity (no full-screen layer), so it is cheap to draw. */
static void splash_fade_out(void)
{
    anim_start(splash_text,   logo_opa_cb, LV_OPA_COVER, LV_OPA_TRANSP, CROSSFADE_MS, lv_anim_path_ease_in_out);
    anim_start(splash_ring_l, ring_opa_cb, LV_OPA_COVER, LV_OPA_TRANSP, CROSSFADE_MS, lv_anim_path_ease_in_out);
    anim_start(splash_ring_r, ring_opa_cb, LV_OPA_COVER, LV_OPA_TRANSP, CROSSFADE_MS, lv_anim_path_ease_in_out);

    lv_anim_t a;                                    /* gradient; deletes the logo at the end */
    lv_anim_init(&a);
    lv_anim_set_var(&a, splash_bg);
    lv_anim_set_exec_cb(&a, bg_opa_cb);
    lv_anim_set_values(&a, LV_OPA_COVER, LV_OPA_TRANSP);
    lv_anim_set_duration(&a, CROSSFADE_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
    lv_anim_set_completed_cb(&a, splash_gone_cb);
    lv_anim_start(&a);
}

void ui_init(void)
{
    lv_obj_t *scr = lv_screen_active();             /* main screen, under the logo */
    lv_obj_set_style_bg_color(scr, COLOR_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    /* Ring: a transparent circle with a thick border, on the edge of the glass */
    ring = lv_obj_create(scr);
    lv_obj_remove_style_all(ring);
    lv_obj_set_size(ring, 128, 128);
    lv_obj_center(ring);
    lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(ring, RING_WIDTH, 0);
    lv_obj_set_style_border_color(ring, COLOR_NONE, 0);
    lv_obj_set_style_border_opa(ring, LV_OPA_COVER, 0);

    state_label = lv_label_create(scr);
    lv_obj_set_style_text_font(state_label, FONT_STATE, 0);
    lv_obj_set_style_text_color(state_label, COLOR_NONE, 0);
    lv_label_set_text(state_label, "---");
    lv_obj_align(state_label, LV_ALIGN_CENTER, 0, Y_STATE);

    volt_label = lv_label_create(scr);
    lv_obj_set_style_text_font(volt_label, &font_volt_28, 0);     /* tabular digits */
    lv_obj_set_style_text_color(volt_label, COLOR_TEXT, 0);
    lv_label_set_text(volt_label, "");
    lv_obj_align(volt_label, LV_ALIGN_CENTER, X_VOLT, Y_VOLT);

    low_label = lv_label_create(scr);               /* "Low" / "High": low zone / overvoltage */
    lv_obj_set_style_text_font(low_label, FONT_STATE, 0);
    lv_obj_set_style_text_color(low_label, COLOR_OK_LOW, 0);
    lv_label_set_text(low_label, "Low");
    lv_obj_align(low_label, LV_ALIGN_CENTER, 0, Y_LOW);
    lv_obj_set_hidden(low_label, true);

    blink_timer = lv_timer_create(blink_cb, BLINK_STEP_MS, NULL);
    lv_timer_pause(blink_timer);
    cal_blink_timer = lv_timer_create(cal_blink_cb, CAL_BLINK_ON_MS, NULL);
    lv_timer_pause(cal_blink_timer);

    if (splash != NULL) {
        /* Crossfade: the main screen (under the logo) fades in while the logo fades out */
        lv_obj_set_style_border_opa(ring, LV_OPA_TRANSP, 0);
        lv_obj_set_style_text_opa(state_label, LV_OPA_TRANSP, 0);
        lv_obj_set_style_text_opa(volt_label, LV_OPA_TRANSP, 0);
        anim_start(ring,        border_opa_cb, LV_OPA_TRANSP, LV_OPA_COVER, CROSSFADE_MS, lv_anim_path_ease_in_out);
        anim_start(state_label, logo_opa_cb,   LV_OPA_TRANSP, LV_OPA_COVER, CROSSFADE_MS, lv_anim_path_ease_in_out);
        anim_start(volt_label,  logo_opa_cb,   LV_OPA_TRANSP, LV_OPA_COVER, CROSSFADE_MS, lv_anim_path_ease_in_out);
        lv_obj_set_style_text_opa(low_label, LV_OPA_TRANSP, 0);
        anim_start(low_label,   logo_opa_cb,   LV_OPA_TRANSP, LV_OPA_COVER, CROSSFADE_MS, lv_anim_path_ease_in_out);
        splash_fade_out();                          /* the logo deletes itself at the end */
    }
    splash      = NULL;
    splash_text = NULL;
    splash_ring_l = NULL;
    splash_ring_r = NULL;
    splash_bg   = NULL;
}

/* Set a label's text only if it changed (setting it always triggers a redraw) */
static void set_text(lv_obj_t *label, const char *text)
{
    if (lv_strcmp(lv_label_get_text(label), text) != 0) {
        lv_label_set_text(label, text);
    }
}

void ui_update(Polarity_State stable, int32_t vbat_mv, BareM_StatusTypeDef st)
{
    if (power_warning) {
        return;                                 /* the power-saving message stays on screen */
    }
    char v[16];
    char text[24];
    static bool high = false;                   /* near the maximum voltage (with hysteresis) */
    int32_t a = (vbat_mv < 0) ? -vbat_mv : vbat_mv;
    if (high) {
        if (a < (OK_HIGH_MV - OK_HIGH_HYST_MV)) { high = false; }
    } else if (a >= OK_HIGH_MV) {
        high = true;
    }
    static bool over = false;                   /* overvoltage (with hysteresis) */
    if (over) {
        if (a < (OVER_MV - OVER_HYST_MV)) { over = false; }
    } else if (a > OVER_MV) {
        over = true;
    }
    static bool low = false;                    /* input voltage low (with hysteresis) */
    if (low) {
        if (a >= (OK_LOW_MV + OK_LOW_HYST_MV)) { low = false; }
    } else if (a < OK_LOW_MV) {
        low = true;
    }

    int32_t look = (st != Bare_OK) ? LOOK_ERROR : (int32_t)stable;

    /* Calibration screen: the ring keeps showing the polarity (a point is refused if
     * it is not OK), the title and bottom line belong to ui_cal_title / ui_cal_status,
     * no zone colours, no flashing. Only the voltage is updated here. */
    if (cal_mode) {
        if (look != cal_ring) {
            lv_color_t rc = (look == LOOK_ERROR) ? COLOR_ERROR
                          : (look == (int32_t)POL_OK) ? RING_CAL
                          : (look == (int32_t)POL_REVERSED) ? RING_REVERSED : COLOR_NONE;
            lv_obj_set_style_border_color(ring, rc, 0);
            cal_ring = look;
        }
        if (st != Bare_OK) {
            set_text(volt_label, "--.-- V");
        } else {
            fmt_volts(v, sizeof v, vbat_mv);
            lv_snprintf(text, sizeof text, "%s V", v);
            set_text(volt_label, text);
        }
        return;
    }

    if ((look == (int32_t)POL_OK) && over) {
        look = LOOK_OK_OVER;
    } else if ((look == (int32_t)POL_OK) && high) {
        look = LOOK_OK_HIGH;
    } else if ((look == (int32_t)POL_OK) && low) {
        look = LOOK_OK_LOW;
    }

    /* Ring and state word: only when the shown state changes */
    if (look != last_look) {
        lv_color_t color;
        lv_color_t ring_color;
        const char *state;
        const lv_font_t *font = FONT_STATE;
        int32_t x = 0;
        int32_t y = Y_STATE;

        switch (look) {
        case POL_OK:
            color = COLOR_OK;        ring_color = RING_OK;        state = "OK";
            font  = FONT_OK;         x = X_OK;   y = Y_OK;
            break;
        case POL_REVERSED:
            color = COLOR_REVERSED;  ring_color = RING_REVERSED;  state = "REVERSED";  break;
        case LOOK_OK_OVER:
        case LOOK_OK_HIGH:
            color = COLOR_OK_HIGH;   ring_color = RING_OK;        state = "OK";
            font  = FONT_OK;         x = X_OK;   y = Y_OK;
            break;
        case LOOK_OK_LOW:
            color = COLOR_OK_LOW;    ring_color = RING_OK;        state = "OK";
            font  = FONT_OK;         x = X_OK;   y = Y_OK;
            break;
        case LOOK_ERROR:
            color = COLOR_ERROR;     ring_color = COLOR_ERROR;    state = "ERROR";     break;
        default:
            color = COLOR_NONE;      ring_color = COLOR_NONE;     state = "---";       break;
        }
        lv_obj_set_style_border_color(ring, ring_color, 0);
        lv_obj_set_style_text_color(volt_label,
                                    ((look == LOOK_OK_HIGH) || (look == LOOK_OK_OVER))
                                    ? COLOR_VOLT_HIGH : COLOR_TEXT, 0);

        /* Word below the voltage: "Low" (light blue) or "High" (orange), else hidden */
        if (look == LOOK_OK_LOW) {
            lv_label_set_text(low_label, "Low");
            lv_obj_set_style_text_color(low_label, COLOR_OK_LOW, 0);
        } else if (look == LOOK_OK_OVER) {
            lv_label_set_text(low_label, "High");
            lv_obj_set_style_text_color(low_label, COLOR_OK_HIGH, 0);
        }
        lv_obj_set_hidden(low_label, (look != LOOK_OK_LOW) && (look != LOOK_OK_OVER));
        lv_obj_set_style_text_color(state_label, color, 0);
        lv_obj_set_style_text_font(state_label, font, 0);
        lv_label_set_text(state_label, state);
        lv_obj_align(state_label, LV_ALIGN_CENTER, x, y);
        blink(look == (int32_t)POL_REVERSED);
        last_look = look;
    }

    /* Voltage: only when the shown digits change */
    if (st != Bare_OK) {
        set_text(volt_label, "--.-- V");
    } else {
        fmt_volts(v, sizeof v, vbat_mv);
        lv_snprintf(text, sizeof text, "%s V", v);
        set_text(volt_label, text);
    }
}

/* ---- Calibration screen ----------------------------------------------------- */

/* LVGL timer while a value is being measured: bottom row on / off. The next period is
 * the length of the new phase: CAL_BLINK_OFF_MS hidden, CAL_BLINK_ON_MS shown. */
static void cal_blink_cb(lv_timer_t *t)
{
    bool hide = !lv_obj_is_hidden(low_label);
    lv_obj_set_hidden(low_label, hide);
    lv_timer_set_period(t, hide ? CAL_BLINK_OFF_MS : CAL_BLINK_ON_MS);
}

/* Stop the bottom-row blinking (the next text decides whether the row is shown) */
static void cal_blink_stop(void)
{
    lv_timer_pause(cal_blink_timer);
}

/* Remove the "Calibration saved" message (if shown): CAL layout visible again */
static void saved_hide(void)
{
    if (saved_lbl[0] == NULL) {
        return;
    }
    for (uint32_t i = 0U; i < 3U; i++) {
        lv_obj_delete(saved_lbl[i]);
        saved_lbl[i] = NULL;
    }
    lv_anim_delete(saved_arc, NULL);
    lv_obj_delete(saved_arc);
    saved_arc = NULL;
    lv_obj_set_hidden(state_label, false);
    lv_obj_set_hidden(volt_label, false);
    lv_obj_set_style_border_opa(ring, LV_OPA_COVER, 0);
}

static lv_obj_t *saved_line(const lv_font_t *font, lv_color_t color, int32_t y, const char *text)
{
    lv_obj_t *l = lv_label_create(lv_screen_active());
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_label_set_text(l, text);
    lv_obj_align(l, LV_ALIGN_CENTER, 0, y);
    return l;
}

/* Animation step: the visible part of the ring goes from the top (0) clockwise to v.
 * v goes 360 -> 0, so the end retreats counterclockwise: the ring erases that way. */
static void saved_arc_cb(void *obj, int32_t v)
{
    lv_arc_set_angles((lv_obj_t *)obj, 0, (lv_value_precise_t)v);
    lv_obj_set_hidden((lv_obj_t *)obj, v <= 0);
}

void ui_cal_saved(uint32_t points)
{
    char t[16];
    if (!cal_mode) {
        return;
    }
    cal_blink_stop();
    saved_hide();
    lv_obj_set_hidden(state_label, true);           /* only the three lines, no ring */
    lv_obj_set_hidden(volt_label, true);
    lv_obj_set_hidden(low_label, true);
    lv_obj_set_style_border_opa(ring, LV_OPA_TRANSP, 0);    /* replaced by the arc below */

    /* Olive ring drawn as an arc exactly over the normal ring (same size and width),
     * full at first, erasing counterclockwise over UI_CAL_SAVED_MS */
    saved_arc = logo_ring_half(lv_screen_active());
    lv_obj_set_style_arc_width(saved_arc, RING_WIDTH, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(saved_arc, RING_CAL, LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(saved_arc, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_arc_set_angles(saved_arc, 0, 360);
    anim_start(saved_arc, saved_arc_cb, 360, 0, UI_CAL_SAVED_MS, lv_anim_path_linear);

    lv_snprintf(t, sizeof t, "%u point%s", (unsigned)points, (points == 1U) ? "" : "s");
    saved_lbl[0] = saved_line(FONT_STATE, COLOR_TEXT, -Y_SAVED_GAP, "Calibration");
    saved_lbl[1] = saved_line(FONT_OK,    COLOR_SAVED, 0,           "saved");
    saved_lbl[2] = saved_line(FONT_STATE, COLOR_TEXT, Y_SAVED_GAP,  t);
}

void ui_cal_mode(bool on)
{
    if (on == cal_mode) {
        return;
    }
    cal_blink_stop();
    saved_hide();
    cal_mode = on;
    if (on) {
        blink(false);                           /* no REVERSED flashing in this mode */
        lv_obj_set_style_text_font(state_label, FONT_OK, 0);
        lv_obj_set_style_text_color(state_label, COLOR_CAL, 0);
        lv_label_set_text(state_label, "CAL");
        lv_obj_align(state_label, LV_ALIGN_CENTER, 0, Y_CAL_TITLE);
        lv_obj_set_style_text_color(volt_label, COLOR_TEXT, 0);
        lv_obj_align(volt_label, LV_ALIGN_CENTER, X_VOLT, Y_CAL_VOLT);
        lv_obj_set_style_text_font(low_label, FONT_STATE, 0);
        lv_obj_align(low_label, LV_ALIGN_CENTER, 0, Y_CAL_STATUS);
        lv_obj_set_hidden(low_label, true);
        cal_ring = -1;                          /* ring colour set at the next ui_update */
    } else {
        lv_obj_align(volt_label, LV_ALIGN_CENTER, X_VOLT, Y_VOLT);
        lv_obj_align(low_label, LV_ALIGN_CENTER, 0, Y_LOW);
        lv_obj_set_hidden(low_label, true);
        last_look = -1;                         /* normal screen redrawn at the next ui_update */
    }
}

void ui_cal_title(uint32_t points)
{
    char t[12];
    if (!cal_mode) {
        return;
    }
    saved_hide();
    if (points == 0U) {
        lv_snprintf(t, sizeof t, "CAL");
    } else {
        lv_snprintf(t, sizeof t, "CAL %u", (unsigned)points);
    }
    set_text(state_label, t);
}

void ui_cal_status(const char *text, UI_CalColor color)
{
    if (!cal_mode) {
        return;
    }
    saved_hide();
    lv_color_t c = (color == UI_CAL_BLUE)  ? COLOR_OK_LOW
                 : (color == UI_CAL_RED)   ? COLOR_REVERSED
                 : (color == UI_CAL_GREEN) ? COLOR_OK : COLOR_CAL_GREY;
    cal_blink_stop();
    lv_obj_set_style_text_color(low_label, c, 0);
    set_text(low_label, text);
    lv_obj_set_hidden(low_label, false);
}

void ui_cal_status_blink(const char *text, UI_CalColor color)
{
    if (!cal_mode) {
        return;
    }
    ui_cal_status(text, color);                 /* shown at once (stops any old blinking) */
    lv_timer_set_period(cal_blink_timer, CAL_BLINK_ON_MS);
    lv_timer_reset(cal_blink_timer);            /* first "off" CAL_BLINK_ON_MS from now */
    lv_timer_resume(cal_blink_timer);
}

/* ---- Power saving --------------------------------------------------------- */

void ui_power_warning(uint32_t secondsLeft)
{
    char text[48];

    if (!power_warning) {
        /* Hide the measurement; the ring keeps the polarity colour */
        power_warning = true;
        lv_timer_pause(blink_timer);
        lv_obj_set_hidden(state_label, true);
        lv_obj_set_hidden(volt_label, true);
        lv_obj_set_hidden(low_label, true);

        info_label = lv_label_create(lv_screen_active());
        lv_obj_set_style_text_font(info_label, FONT_STATE, 0);
        lv_obj_set_style_text_color(info_label, COLOR_TEXT, 0);
        lv_obj_set_style_text_align(info_label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_line_space(info_label, INFO_LINE_GAP, 0);
        lv_label_set_text(info_label, "");
        lv_obj_center(info_label);
    }

    lv_snprintf(text, sizeof text, "Power-saving\nwill turn off\nin %u sec", (unsigned)secondsLeft);
    set_text(info_label, text);
    lv_obj_center(info_label);
}

void ui_power_warning_cancel(void)
{
    if (!power_warning) {
        return;
    }
    power_warning = false;
    lv_obj_delete(info_label);
    info_label = NULL;
    lv_obj_set_hidden(state_label, false);
    lv_obj_set_hidden(volt_label, false);
    last_look = -1;                             /* normal screen redrawn at the next ui_update */
    cal_ring  = -1;
}

void ui_fade_out(uint32_t ms)
{
    anim_start(ring, border_opa_cb, LV_OPA_COVER, LV_OPA_TRANSP, ms, lv_anim_path_ease_in);
    if (info_label != NULL) {
        anim_start(info_label, logo_opa_cb, LV_OPA_COVER, LV_OPA_TRANSP, ms, lv_anim_path_ease_in);
    }
}

