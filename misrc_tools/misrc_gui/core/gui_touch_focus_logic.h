#ifndef MISRC_GUI_TOUCH_FOCUS_LOGIC_H
#define MISRC_GUI_TOUCH_FOCUS_LOGIC_H

/* Touch gestures for the mobile builds (Android, iOS): whole-screen pinch /
 * pan, plus panel focus (harrypm 2026-12-03):
 *
 *   "if you double tap on a panel pinch controls are disabled for all but
 *    the panel, if a panel is full screen this is automatic until tapped
 *    out this also allows tap to hide OSD features to work properly this
 *    should apply to both android and IOS versions"
 *
 * Unfocused (as before): two fingers pinch / pan the whole screen, one
 * finger pans it when zoomed, a single tap is delivered after a short delay
 * (so a second tap can still make a double tap). A double tap ON A PANEL
 * focuses that panel; a double tap elsewhere resets the whole-screen zoom.
 * immediate_taps (iOS: no 300 ms wait on every tap, harrypm 2026-11-08):
 * every first tap is delivered at once and a quick second tap on the same
 * spot does the double-tap action instead of a click.
 *
 * Focused (double-tapped panel, or the full-screen panel automatically):
 *   - whole-screen pinch / pan is off;
 *   - a pinch inside the panel drives the panel: panels with their own zoom
 *     (Scope, FFT, Spectro, Hi-Fi: own_zoom) get scroll steps at the pinch
 *     midpoint; the others are magnified (picture zoom, one finger pans);
 *   - taps inside the panel are delivered at once (no delay, no double-tap
 *     interception), so the panel's own double-click OSD hide works; a
 *     second tap close to the first is snapped onto it (a finger never
 *     lands within the panels' 6 px double-click radius);
 *   - a tap outside the panel ends focus (that tap is not a click);
 *     the full-screen panel stays focused until full screen is left.
 *
 * Pure logic, no raylib: driven by gui_android_viewport.h on device and by
 * test/gui_touch_focus_test.c on the desktop. Coordinates: "screen" = touch
 * pixels; "canvas" = the UI canvas before the whole-screen zoom (the space
 * panel rectangles are registered in, = layout units x UI scale).
 */

#include <math.h>
#include <stdbool.h>

#define GTF_MAX_ZOOM 3.0f            /* whole screen */
#define GTF_MAX_MAGNIFY 6.0f         /* focused panel picture */
#define GTF_DRAG_THRESHOLD 9.0f
#define GTF_DOUBLE_TAP_S 0.30
#define GTF_TAP_DELAY_S 0.30
#define GTF_DOUBLE_TAP_RADIUS 42.0f
#define GTF_FOCUS_SNAP_S 0.35        /* panels' double-click window (350 ms) */
#define GTF_SCROLL_STEP_RATIO 1.10f  /* pinch ratio per scroll step (panels zoom x1.10 per step) */
#define GTF_MAX_PANELS 8
#define GTF_MAX_OVERLAYS 4

typedef struct { float x, y; } gtf_vec2;
typedef struct { float x, y, w, h; } gtf_rect;

typedef struct {
    int slot;          /* channel * 2 + side */
    gtf_rect rect;     /* canvas space */
    bool own_zoom;     /* pinch -> the panel's own scroll zoom */
} gtf_panel;

enum { GTF_FOCUS_NONE = 0, GTF_FOCUS_ENTERED = 1, GTF_FOCUS_LEFT = 2 };

typedef struct {
    int n;                       /* touch contacts this frame */
    gtf_vec2 p[2];               /* first two contacts (screen) */
    double now;                  /* seconds */
    float screen_w, screen_h;
    const gtf_panel *panels;     /* grid panels drawn last frame */
    int panel_count;
    int fullscreen_slot;         /* -1 = no full-screen panel */
    gtf_rect fullscreen_rect;
    bool fullscreen_own_zoom;
    /* Controls drawn on top of a panel without its magnify (the corner
     * full-screen / exit buttons): taps on them are never magnify-mapped. */
    const gtf_rect *overlays;
    int overlay_count;
    bool immediate_taps;         /* iOS: deliver taps at once (see above) */
    float touch_scale;           /* screen px per touch-threshold px (iOS: dpi); 0 = 1 */
} gtf_input;

typedef struct {
    /* whole-screen view: screen = canvas * zoom + (x, y) */
    float zoom, x, y;
    /* focus */
    int focus_slot;              /* -1 = none */
    bool focus_fullscreen, focus_own_zoom;
    gtf_rect focus_rect;
    /* focused-panel magnify: canvas' = r.x + (canvas - r.x) * mz + mx */
    float mz, mx, my;
    gtf_rect overlays[GTF_MAX_OVERLAYS];
    int overlay_count;
    /* gesture tracking */
    int last_contacts;
    bool single_active, single_drag, single_in_focus;
    bool multi_active, multi_in_focus;
    gtf_vec2 start, previous, pinch_mid, last_screen;
    float pinch_distance, pinch_log_acc;
    bool queued_tap;
    gtf_vec2 queued_screen;
    double queued_time;
    bool focus_tap_valid;        /* last focused tap, for the double-tap snap */
    gtf_vec2 focus_tap_screen;
    double focus_tap_time;
    /* outputs of the last update */
    bool click_pulse, block_controls;
    gtf_vec2 click_screen;
    int scroll_steps, scroll_slot; /* + = pinch out = zoom in (scroll up) */
    gtf_vec2 scroll_screen;
    int focus_event;             /* GTF_FOCUS_* */
} gtf_state;

static inline float gtf_clamp(float v, float lo, float hi) { return fmaxf(lo, fminf(hi, v)); }

static inline bool gtf_inside(gtf_rect r, gtf_vec2 p)
{
    return r.w > 0.0f && r.h > 0.0f && p.x >= r.x && p.x < r.x + r.w && p.y >= r.y && p.y < r.y + r.h;
}

static inline void gtf_init(gtf_state *s)
{
    *s = (gtf_state){ .zoom = 1.0f, .focus_slot = -1, .mz = 1.0f, .scroll_slot = -1 };
}

/* Screen -> canvas through the whole-screen zoom only. */
static inline gtf_vec2 gtf_screen_to_canvas_global(const gtf_state *s, gtf_vec2 p)
{
    return (gtf_vec2){ (p.x - s->x) / s->zoom, (p.y - s->y) / s->zoom };
}

/* Screen -> canvas the panel sees: also undoes the focused panel's magnify
 * when the point is on it (taps land on what is drawn under the finger). */
static inline gtf_vec2 gtf_screen_to_canvas(const gtf_state *s, gtf_vec2 p)
{
    gtf_vec2 c = gtf_screen_to_canvas_global(s, p);
    for (int i = 0; i < s->overlay_count; i++)
        if (gtf_inside(s->overlays[i], c)) return c;   /* drawn unmagnified */
    if (s->focus_slot >= 0 && s->mz > 1.001f && gtf_inside(s->focus_rect, c)) {
        const gtf_rect r = s->focus_rect;
        c.x = r.x + (c.x - r.x - s->mx) / s->mz;
        c.y = r.y + (c.y - r.y - s->my) / s->mz;
    }
    return c;
}

static inline bool gtf_magnified(const gtf_state *s)
{
    return s->focus_slot >= 0 && s->mz > 1.001f;
}

static inline void gtf_limit_global(gtf_state *s, float w, float h)
{
    if (s->zoom <= 1.001f || w <= 0 || h <= 0) {
        s->zoom = 1.0f;
        s->x = s->y = 0.0f;
    } else {
        s->x = gtf_clamp(s->x, w * (1.0f - s->zoom), 0.0f);
        s->y = gtf_clamp(s->y, h * (1.0f - s->zoom), 0.0f);
    }
}

static inline void gtf_limit_magnify(gtf_state *s)
{
    if (s->mz <= 1.001f) {
        s->mz = 1.0f;
        s->mx = s->my = 0.0f;
    } else {
        s->mx = gtf_clamp(s->mx, s->focus_rect.w * (1.0f - s->mz), 0.0f);
        s->my = gtf_clamp(s->my, s->focus_rect.h * (1.0f - s->mz), 0.0f);
    }
}

static inline void gtf_zoom_global_at(gtf_state *s, gtf_vec2 focus, float zoom, float w, float h)
{
    if (!isfinite(zoom)) return;
    const float old = s->zoom;
    zoom = gtf_clamp(zoom, 1.0f, GTF_MAX_ZOOM);
    if (fabsf(zoom - old) < 0.0001f) return;
    const float lx = (focus.x - s->x) / old, ly = (focus.y - s->y) / old;
    s->zoom = zoom;
    s->x = focus.x - lx * zoom;
    s->y = focus.y - ly * zoom;
    gtf_limit_global(s, w, h);
}

/* Magnify the focused panel about canvas point c (global inverse applied). */
static inline void gtf_magnify_at(gtf_state *s, gtf_vec2 c, float mz)
{
    if (!isfinite(mz)) return;
    const float old = s->mz;
    mz = gtf_clamp(mz, 1.0f, GTF_MAX_MAGNIFY);
    if (fabsf(mz - old) < 0.0001f) return;
    const gtf_rect r = s->focus_rect;
    const float lx = (c.x - r.x - s->mx) / old, ly = (c.y - r.y - s->my) / old;
    s->mz = mz;
    s->mx = c.x - r.x - lx * mz;
    s->my = c.y - r.y - ly * mz;
    gtf_limit_magnify(s);
}

static inline void gtf_focus(gtf_state *s, int slot, gtf_rect r, bool own_zoom, bool fullscreen)
{
    s->focus_slot = slot;
    s->focus_rect = r;
    s->focus_own_zoom = own_zoom;
    s->focus_fullscreen = fullscreen;
    s->mz = 1.0f;
    s->mx = s->my = 0.0f;
    s->queued_tap = false;
    s->focus_tap_valid = false;
    s->focus_event = GTF_FOCUS_ENTERED;
}

static inline void gtf_unfocus(gtf_state *s)
{
    if (s->focus_slot < 0) return;
    s->focus_slot = -1;
    s->focus_fullscreen = false;
    s->mz = 1.0f;
    s->mx = s->my = 0.0f;
    s->focus_tap_valid = false;
    s->focus_event = GTF_FOCUS_LEFT;
}

static inline const gtf_panel *gtf_panel_at(const gtf_input *in, gtf_vec2 c)
{
    for (int i = 0; i < in->panel_count; i++)
        if (gtf_inside(in->panels[i].rect, c)) return &in->panels[i];
    return 0;
}

/* Keep focus in step with the layout: the full-screen panel is focused
 * automatically; a focused grid panel that is no longer drawn lets go. */
static inline void gtf_sync_focus(gtf_state *s, const gtf_input *in)
{
    if (in->fullscreen_slot >= 0) {
        if (s->focus_slot != in->fullscreen_slot || !s->focus_fullscreen)
            gtf_focus(s, in->fullscreen_slot, in->fullscreen_rect, in->fullscreen_own_zoom, true);
        s->focus_rect = in->fullscreen_rect;
        s->focus_own_zoom = in->fullscreen_own_zoom;
        s->zoom = 1.0f;                 /* the full-screen panel fills the screen */
        s->x = s->y = 0.0f;
        return;
    }
    if (s->focus_slot < 0) return;
    if (s->focus_fullscreen) {          /* full screen was left: tapped out */
        gtf_unfocus(s);
        return;
    }
    for (int i = 0; i < in->panel_count; i++) {
        if (in->panels[i].slot == s->focus_slot) {
            s->focus_rect = in->panels[i].rect;
            s->focus_own_zoom = in->panels[i].own_zoom;
            gtf_limit_magnify(s);
            return;
        }
    }
    gtf_unfocus(s);
}

static inline void gtf_update(gtf_state *s, const gtf_input *in)
{
    const int n = in->n;
    const float w = in->screen_w, h = in->screen_h;
    const float ts = in->touch_scale > 0.0f ? in->touch_scale : 1.0f;
    const float min_pinch = 12.0f * ts;
    s->click_pulse = false;
    s->scroll_steps = 0;
    s->focus_event = GTF_FOCUS_NONE;
    s->block_controls = (n != 0);
    s->overlay_count = 0;
    for (int i = 0; i < in->overlay_count && i < GTF_MAX_OVERLAYS; i++)
        s->overlays[s->overlay_count++] = in->overlays[i];
    gtf_sync_focus(s, in);
    const bool focused = s->focus_slot >= 0;

    if (n >= 2) {
        const gtf_vec2 a = in->p[0], b = in->p[1];
        const gtf_vec2 mid = { (a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f };
        const float distance = hypotf(a.x - b.x, a.y - b.y);
        s->queued_tap = false;          /* a gesture never becomes a click */
        s->last_screen = mid;
        if (!s->multi_active) {
            s->multi_in_focus = focused &&
                gtf_inside(s->focus_rect, gtf_screen_to_canvas_global(s, mid));
            s->pinch_log_acc = 0.0f;
        }
        if (!s->multi_active || s->last_contacts < 2 || distance <= min_pinch) {
            s->pinch_mid = mid;
            s->pinch_distance = distance;
        } else {
            const float ratio = s->pinch_distance > min_pinch ? distance / s->pinch_distance : 1.0f;
            /* A contact reorder or a lost touch must not jump the view. */
            const bool ratio_ok = ratio >= 0.65f && ratio <= 1.55f;
            if (!focused) {
                s->x += mid.x - s->pinch_mid.x;
                s->y += mid.y - s->pinch_mid.y;
                if (ratio_ok) gtf_zoom_global_at(s, mid, s->zoom * ratio, w, h);
                gtf_limit_global(s, w, h);
            } else if (s->multi_in_focus) {
                if (s->focus_own_zoom) {
                    if (ratio_ok) s->pinch_log_acc += logf(ratio);
                    const float step = logf(GTF_SCROLL_STEP_RATIO);
                    while (s->pinch_log_acc >= step) { s->scroll_steps++; s->pinch_log_acc -= step; }
                    while (s->pinch_log_acc <= -step) { s->scroll_steps--; s->pinch_log_acc += step; }
                    if (s->scroll_steps) {
                        s->scroll_slot = s->focus_slot;
                        s->scroll_screen = mid;
                    }
                } else {
                    s->mx += (mid.x - s->pinch_mid.x) / s->zoom;
                    s->my += (mid.y - s->pinch_mid.y) / s->zoom;
                    gtf_limit_magnify(s);
                    if (ratio_ok) gtf_magnify_at(s, gtf_screen_to_canvas_global(s, mid), s->mz * ratio);
                }
            }
            /* focused + pinch outside the panel: whole-screen pinch is off */
            s->pinch_mid = mid;
            s->pinch_distance = distance;
        }
        s->single_active = false;
        s->multi_active = true;
    } else if (n == 1) {
        const gtf_vec2 p = in->p[0];
        s->last_screen = p;
        if (s->multi_active) {
            s->single_active = false;   /* consume the leftover finger until all lift */
        } else if (!s->single_active) {
            s->single_active = true;
            s->single_drag = false;
            s->start = s->previous = p;
            s->single_in_focus = focused &&
                gtf_inside(s->focus_rect, gtf_screen_to_canvas_global(s, p));
        } else {
            if (hypotf(p.x - s->start.x, p.y - s->start.y) >= GTF_DRAG_THRESHOLD * ts) s->single_drag = true;
            if (s->single_drag) {
                if (!focused && s->zoom > 1.001f) {
                    s->x += p.x - s->previous.x;
                    s->y += p.y - s->previous.y;
                    gtf_limit_global(s, w, h);
                } else if (focused && s->single_in_focus && s->mz > 1.001f) {
                    s->mx += (p.x - s->previous.x) / s->zoom;
                    s->my += (p.y - s->previous.y) / s->zoom;
                    gtf_limit_magnify(s);
                }
            }
            s->previous = p;
        }
    } else {
        if (s->last_contacts == 1 && s->single_active && !s->single_drag && !s->multi_active) {
            if (focused) {
                if (s->single_in_focus) {
                    /* Delivered now; snap a quick second tap onto the first so
                     * the panel's 350 ms / 6 px double-click sees one spot. */
                    gtf_vec2 at = s->previous;
                    if (s->focus_tap_valid && in->now - s->focus_tap_time <= GTF_FOCUS_SNAP_S &&
                        hypotf(at.x - s->focus_tap_screen.x, at.y - s->focus_tap_screen.y) <= GTF_DOUBLE_TAP_RADIUS * ts) {
                        at = s->focus_tap_screen;
                        s->focus_tap_valid = false;     /* a third tap starts fresh */
                    } else {
                        s->focus_tap_valid = true;
                        s->focus_tap_screen = at;
                        s->focus_tap_time = in->now;
                    }
                    s->click_pulse = true;
                    s->click_screen = at;
                } else if (!s->focus_fullscreen) {
                    gtf_unfocus(s);             /* tap outside: focus ends, no click */
                }
            } else if (s->queued_tap && in->now - s->queued_time <= GTF_DOUBLE_TAP_S &&
                       hypotf(s->previous.x - s->queued_screen.x,
                              s->previous.y - s->queued_screen.y) <= GTF_DOUBLE_TAP_RADIUS * ts) {
                /* Second tap of a double tap: never a click. */
                s->queued_tap = false;
                const gtf_panel *pn = gtf_panel_at(in, gtf_screen_to_canvas_global(s, s->previous));
                if (pn) gtf_focus(s, pn->slot, pn->rect, pn->own_zoom, false);
                else gtf_zoom_global_at(s, (gtf_vec2){ 0, 0 }, 1.0f, w, h);
            } else {
                /* Remember the tap so a second one can make a double tap;
                 * Android delays it until that window passes, iOS sends it
                 * now. */
                s->queued_tap = true;
                s->queued_screen = s->previous;
                s->queued_time = in->now;
                if (in->immediate_taps) {
                    s->click_pulse = true;
                    s->click_screen = s->previous;
                }
            }
        }
        s->single_active = false;
        s->single_drag = false;
        s->multi_active = false;
        if (s->queued_tap && in->now - s->queued_time >= GTF_TAP_DELAY_S) {
            if (!in->immediate_taps) {      /* iOS already sent it */
                s->click_screen = s->queued_screen;
                s->click_pulse = true;
            }
            s->queued_tap = false;
        }
    }
    s->last_contacts = n;
    gtf_limit_global(s, w, h);
}

#endif /* MISRC_GUI_TOUCH_FOCUS_LOGIC_H */
