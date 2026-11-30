/*
 * MISRC GUI - Scopes on the RF Preview's decoded output (see gui_rf_scopes.h).
 */
#include "gui_rf_scopes.h"

#include "../../common/threading.h"

#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define RF_SCOPES_IN_USE_MS 500u

typedef struct {
    gui_vectorscope_t vs;
    gui_wfm_t wfm;
    bool vs_ok, wfm_ok;                 // initialised (main thread, before any use)
    atomic_uint_fast64_t vs_ms, wfm_ms; // last time a panel used them
    bool vs_live, wfm_live;             // RF worker thread: this field feeds them
    gui_rf_scope_sink_t sink;
    // Histogram Parade ring (gui_rf_scopes.h): allocated on first use.
    _Atomic(float *) par_yuv;
    gui_rf_parade_line_t par_meta[GUI_RF_PARADE_LINES];
    atomic_uint_fast64_t par_written, par_ms;
    atomic_int par_frame_lines;
    bool par_live;                      // RF worker thread: this field feeds it
    float tv_ire[GUI_RF_PARADE_W], tv_u[GUI_RF_PARADE_W], tv_v[GUI_RF_PARADE_W];   // tbc view row
} rf_scope_channel_t;

static rf_scope_channel_t s_ch[2];

static bool rf_scopes_recent(atomic_uint_fast64_t *ms) {
    const uint64_t t = atomic_load(ms);
    return t && get_time_ms() - t < RF_SCOPES_IN_USE_MS;
}

//-----------------------------------------------------------------------------
// RF worker thread (the decoder's field renderer)
//-----------------------------------------------------------------------------

static void rf_scopes_begin_field(void *ctx) {
    rf_scope_channel_t *c = ctx;
    c->vs_live = c->vs_ok && rf_scopes_recent(&c->vs_ms);
    c->wfm_live = c->wfm_ok && rf_scopes_recent(&c->wfm_ms);
    c->par_live = atomic_load(&c->par_yuv) && rf_scopes_recent(&c->par_ms);
    if (c->vs_live) gui_vectorscope_begin_field(&c->vs);
}

// Scope levels as tbc-analyse shows a vhs-decode TBC (harrypm 2026-11-28/30:
// "THE WFM should 1:1 within 5% ... match ... tbc-analyse"). vhs-decode
// writes IRE x as 16-bit NTSC 15360 + 358.4x / PAL 16384 + 376.32x, but its
// default --level_adjust 0.1 stores the JSON black / white references
// x0.9 / x1.1 (chroma-decoder RGB headroom), and tbc-analyse draws IRE from
// those (NTSC blanking derived from the 7.5 IRE black, tbc_cvbs_conversion.h).
// So tbc-analyse shows a + b * x: NTSC 5.46 + 0.827x, PAL 3.67 + 0.842x.
// Daimler NTSC SP check: flat white 112.9 -> 98.8, porch 0.6 -> 6.0.
#define RF_SCOPES_TBC_LEVEL_ADJUST 0.1   // vhs-decode -L default
static void rf_scopes_tbc_view(bool ntsc, float *a, float *b) {
    const double L = RF_SCOPES_TBC_LEVEL_ADJUST;
    const double blank0 = ntsc ? 15360.0 : 16384.0, white0 = ntsc ? 51200.0 : 54016.0;
    const double black0 = ntsc ? 18048.0 : blank0;   // NTSC: 7.5 IRE setup
    const double B = (1.0 - L) * black0, W = (1.0 + L) * white0;
    const double blank = ntsc ? B - 7.5 * (W - B) / 92.5 : B;
    const double span = W - blank;
    *a = (float)((blank0 - blank) / span * 100.0);
    *b = (float)((white0 - blank0) / span);
}

static void rf_scopes_line(void *ctx, const gui_rf_scope_line_t *l_in) {
    rf_scope_channel_t *c = ctx;
    gui_rf_scope_line_t tl = *l_in;
    const gui_rf_scope_line_t *l = &tl;
    if ((c->wfm_live || c->par_live) && l_in->count > 0) {
        float a, b;
        rf_scopes_tbc_view(l_in->format == GUI_RF_NTSC, &a, &b);
        const int n = l_in->count < GUI_RF_PARADE_W ? l_in->count : GUI_RF_PARADE_W;
        for (int i = 0; i < n; i++) c->tv_ire[i] = a + b * l_in->ire[i];
        if (l_in->color) for (int i = 0; i < n; i++) { c->tv_u[i] = b * l_in->u[i]; c->tv_v[i] = b * l_in->v[i]; }
        tl.ire = c->tv_ire; tl.u = c->tv_u; tl.v = c->tv_v; tl.count = n;
    }
    const bool ntsc = l->format == GUI_RF_NTSC;
    if (c->vs_live && l_in->color && (c->vs.field_view == GUI_VSCOPE_FIELD_WHOLE || l_in->picture)) {
        gui_vectorscope_t *vs = &c->vs;
        const int system = ntsc ? GUI_VSCOPE_SYS_NTSC : GUI_VSCOPE_SYS_PAL;
        const int stride = vs->stride > 0 ? vs->stride : 1;
        // Lines: Active = the active window; Whole / Burst = the whole row
        // the decoder rendered (Full frame mode: sync, burst and picture).
        const bool active_only = vs->lines_view == GUI_VSCOPE_LINES_ACTIVE;
        bool any = false;
        gui_vectorscope_break(vs);
        for (int i = 0; i < l_in->count; i += stride) {
            const double t = l_in->t0_us + i * l_in->dt_us;
            if (active_only && (t < l_in->active_start_us || t >= l_in->active_end_us)) continue;
            gui_vectorscope_add(vs, system, l_in->u[i], l_in->v[i]);
            any = true;
        }
        if (any) gui_vectorscope_count_line(vs);
    }
    float *par = c->par_live ? atomic_load(&c->par_yuv) : NULL;
    if (par && l->count > 0) {
        const uint64_t w = atomic_load(&c->par_written);
        const unsigned slot = (unsigned)(w % GUI_RF_PARADE_LINES);
        const int n = l->count < GUI_RF_PARADE_W ? l->count : GUI_RF_PARADE_W;
        float *dst = par + (size_t)slot * 3u * GUI_RF_PARADE_W;
        memcpy(dst, l->ire, (size_t)n * sizeof(float));
        if (l->color) {
            memcpy(dst + GUI_RF_PARADE_W, l->u, (size_t)n * sizeof(float));
            memcpy(dst + 2 * GUI_RF_PARADE_W, l->v, (size_t)n * sizeof(float));
        } else {
            memset(dst + GUI_RF_PARADE_W, 0, (size_t)n * sizeof(float));
            memset(dst + 2 * GUI_RF_PARADE_W, 0, (size_t)n * sizeof(float));
        }
        double a0 = ceil((l->active_start_us - l->t0_us) / l->dt_us);
        double a1 = ceil((l->active_end_us - l->t0_us) / l->dt_us);
        a0 = a0 < 0.0 ? 0.0 : a0 > n ? n : a0;
        a1 = a1 < a0 ? a0 : a1 > n ? n : a1;
        c->par_meta[slot] = (gui_rf_parade_line_t){ (uint16_t)n, (uint16_t)a0, (uint16_t)a1,
                                                   (uint8_t)(l->picture ? 1 : 0) };
        atomic_store(&c->par_frame_lines, ntsc ? 525 : 625);
        atomic_store(&c->par_written, w + 1);
    }
    if (c->wfm_live) {
        const double fsc = ntsc ? 315e6 / 88.0 : 4433618.75;
        const double cycles = fsc * 1e-6 * l->line_us * (double)l->line;
        const double two_pi = 6.283185307179586;
        const gui_wfm_decoded_line_t dl = {
            .ire = l->ire,
            .u = l->color ? l->u : NULL,
            .v = l->color ? l->v : NULL,
            .count = l->count,
            .t0_us = l->t0_us,
            .dt_us = l->dt_us,
            .rate = 4.0 * fsc,
            .fsc_hz = fsc,
            .phase0 = two_pi * (cycles - floor(cycles)),
            .line_us = l->line_us,
            .active_start_us = l->active_start_us,
            .active_end_us = l->active_end_us,
            .system = ntsc ? GUI_WFM_SYS_NTSC : GUI_WFM_SYS_PAL,
            .picture = l->picture,
        };
        gui_wfm_add_decoded_line(&c->wfm, &dl);
    }
}

static void rf_scopes_end_field(void *ctx, int parity, int field1_parity) {
    rf_scope_channel_t *c = ctx;
    if (c->vs_live) gui_vectorscope_end_field_parity(&c->vs, parity == field1_parity ? 0 : 1);
    if (c->wfm_live) gui_wfm_end_field_locked(&c->wfm, parity, field1_parity, false);
}

//-----------------------------------------------------------------------------
// Main thread
//-----------------------------------------------------------------------------

static rf_scope_channel_t *rf_scopes_channel(int channel) {
    if (channel < 0 || channel > 1) return NULL;
    rf_scope_channel_t *c = &s_ch[channel];
    if (!c->sink.line) {
        c->sink.ctx = c;
        c->sink.begin_field = rf_scopes_begin_field;
        c->sink.line = rf_scopes_line;
        c->sink.end_field = rf_scopes_end_field;
    }
    return c;
}

gui_vectorscope_t *gui_rf_scopes_vectorscope(int channel) {
    rf_scope_channel_t *c = rf_scopes_channel(channel);
    if (!c) return NULL;
    if (!c->vs_ok) c->vs_ok = gui_vectorscope_init(&c->vs);
    if (!c->vs_ok) return NULL;
    atomic_store(&c->vs_ms, get_time_ms());
    return &c->vs;
}

gui_wfm_t *gui_rf_scopes_wfm(int channel) {
    rf_scope_channel_t *c = rf_scopes_channel(channel);
    if (!c) return NULL;
    if (!c->wfm_ok) c->wfm_ok = gui_wfm_init(&c->wfm);
    if (!c->wfm_ok) return NULL;
    atomic_store(&c->wfm_ms, get_time_ms());
    return &c->wfm;
}

const gui_rf_scope_sink_t *gui_rf_scopes_sink(int channel) {
    rf_scope_channel_t *c = rf_scopes_channel(channel);
    if (!c) return NULL;
    const bool used = (c->vs_ok && rf_scopes_recent(&c->vs_ms)) ||
                      (c->wfm_ok && rf_scopes_recent(&c->wfm_ms)) ||
                      (atomic_load(&c->par_yuv) && rf_scopes_recent(&c->par_ms));
    return used ? &c->sink : NULL;
}

bool gui_rf_scopes_parade(int channel, gui_rf_parade_view_t *out) {
    rf_scope_channel_t *c = rf_scopes_channel(channel);
    if (!c || !out) return false;
    float *yuv = atomic_load(&c->par_yuv);
    if (!yuv) {
        yuv = calloc((size_t)GUI_RF_PARADE_LINES * 3u * GUI_RF_PARADE_W, sizeof(float));
        if (!yuv) return false;
        atomic_store(&c->par_yuv, yuv);
    }
    atomic_store(&c->par_ms, get_time_ms());
    out->yuv = yuv;
    out->meta = c->par_meta;
    out->written = atomic_load(&c->par_written);
    out->frame_lines = atomic_load(&c->par_frame_lines);
    return out->written > 0 && out->frame_lines > 0;
}
