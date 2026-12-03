/*
 * gui_touch_focus_test - mobile touch gestures (core/gui_touch_focus_logic.h)
 *
 * harrypm 2026-12-03: "if you double tap on a panel pinch controls are
 * disabled for all but the panel, if a panel is full screen this is
 * automatic until tapped out this also allows tap to hide OSD features to
 * work properly this should apply to both android and IOS versions".
 * Pinch on a focused panel: own-zoom panels (Scope / FFT / Spectro / Hi-Fi)
 * get scroll steps, the others are magnified ("Both"); a tap outside the
 * panel ends focus. Pins the unfocused behaviour too (whole-screen pinch,
 * delayed single tap, double tap off a panel resets the zoom).
 */

#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "../misrc_gui/core/gui_touch_focus_logic.h"

static int failures;

#define CHECK(cond, ...) do { \
    if (!(cond)) { fprintf(stderr, "FAIL: "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); failures++; } \
} while (0)

/* 1000 x 600 screen; CH A split: left panel (slot 0, WFM: magnify) and
 * right panel (slot 1, FFT: own zoom); CH B single panel (slot 2). */
static const gtf_panel k_panels[] = {
    { 0, { 0, 0, 500, 300 }, false },
    { 1, { 500, 0, 500, 300 }, true },
    { 2, { 0, 300, 1000, 300 }, false },
};

typedef struct {
    gtf_state s;
    double t;
    int fs_slot;
    bool immediate;      /* iOS tap mode */
    float touch_scale;
    int clicks;
    gtf_vec2 last_click;
    int scroll;
} rig_t;

static void rig_init(rig_t *r)
{
    gtf_init(&r->s);
    r->t = 10.0;
    r->fs_slot = -1;
    r->immediate = false;
    r->touch_scale = 0.0f;
    r->clicks = 0;
    r->scroll = 0;
}

static void frame(rig_t *r, int n, gtf_vec2 a, gtf_vec2 b)
{
    gtf_input in = { .n = n, .p = { a, b }, .now = r->t, .screen_w = 1000, .screen_h = 600,
                     .panels = k_panels, .panel_count = 3, .fullscreen_slot = r->fs_slot,
                     .fullscreen_rect = { 0, 0, 1000, 600 }, .fullscreen_own_zoom = false,
                     .immediate_taps = r->immediate, .touch_scale = r->touch_scale };
    gtf_update(&r->s, &in);
    if (r->s.click_pulse) {
        r->clicks++;
        r->last_click = gtf_screen_to_canvas(&r->s, r->s.click_screen);
    }
    r->scroll += r->s.scroll_steps;
    r->t += 1.0 / 60.0;
}

static void idle(rig_t *r, double seconds)
{
    const double until = r->t + seconds;
    while (r->t < until) frame(r, 0, (gtf_vec2){ 0, 0 }, (gtf_vec2){ 0, 0 });
}

static void tap(rig_t *r, float x, float y)
{
    frame(r, 1, (gtf_vec2){ x, y }, (gtf_vec2){ 0, 0 });
    frame(r, 1, (gtf_vec2){ x, y }, (gtf_vec2){ 0, 0 });
    frame(r, 0, (gtf_vec2){ 0, 0 }, (gtf_vec2){ 0, 0 });
}

/* Two fingers centred on (cx, cy), spread from d0 to d1 over 20 frames. */
static void pinch(rig_t *r, float cx, float cy, float d0, float d1)
{
    for (int i = 0; i <= 20; i++) {
        const float d = d0 + (d1 - d0) * (float)i / 20.0f;
        frame(r, 2, (gtf_vec2){ cx - d / 2, cy }, (gtf_vec2){ cx + d / 2, cy });
    }
    frame(r, 0, (gtf_vec2){ 0, 0 }, (gtf_vec2){ 0, 0 });
}

static void drag(rig_t *r, gtf_vec2 from, gtf_vec2 to)
{
    for (int i = 0; i <= 20; i++) {
        const float f = (float)i / 20.0f;
        frame(r, 1, (gtf_vec2){ from.x + (to.x - from.x) * f, from.y + (to.y - from.y) * f }, (gtf_vec2){ 0, 0 });
    }
    frame(r, 0, (gtf_vec2){ 0, 0 }, (gtf_vec2){ 0, 0 });
}

static void test_unfocused_unchanged(void)
{
    rig_t r;
    rig_init(&r);
    pinch(&r, 250, 150, 100, 200);
    CHECK(r.s.zoom > 1.5f, "unfocused pinch zooms the whole screen (zoom %.2f)", r.s.zoom);
    CHECK(r.s.focus_slot < 0 && r.s.mz == 1.0f, "unfocused pinch focuses nothing");

    rig_init(&r);
    tap(&r, 100, 100);
    CHECK(r.clicks == 0, "a single tap waits for a possible second tap");
    idle(&r, 0.35);
    CHECK(r.clicks == 1, "the single tap is delivered after the delay (%d)", r.clicks);

    /* Double tap off every panel: the rig's panels cover the whole screen,
     * so this case runs with none registered. */
    rig_init(&r);
    pinch(&r, 500, 300, 100, 250);
    const float z = r.s.zoom;
    {
        rig_t q;
        rig_init(&q);
        q.s.zoom = z;
        gtf_input none = { .n = 1, .p = { { 50, 50 } }, .now = q.t, .screen_w = 1000, .screen_h = 600,
                           .panels = k_panels, .panel_count = 0, .fullscreen_slot = -1 };
        for (int k = 0; k < 2; k++) {
            none.n = 1; none.now = q.t; gtf_update(&q.s, &none); q.t += 1.0 / 60.0;
            none.n = 1; none.now = q.t; gtf_update(&q.s, &none); q.t += 1.0 / 60.0;
            none.n = 0; none.now = q.t; gtf_update(&q.s, &none); q.t += 1.0 / 60.0;
            CHECK(!q.s.click_pulse, "double tap off a panel never clicks");
        }
        CHECK(q.s.zoom == 1.0f && q.s.focus_slot < 0, "double tap off a panel resets the whole-screen zoom");
    }
}

static void test_double_tap_focuses(void)
{
    rig_t r;
    rig_init(&r);
    pinch(&r, 500, 300, 100, 160);              /* some whole-screen zoom first */
    const float z = r.s.zoom, x = r.s.x, y = r.s.y;
    tap(&r, 250, 150);
    tap(&r, 255, 152);
    CHECK(r.s.focus_slot >= 0, "double tap on a panel focuses it");
    CHECK(r.clicks == 0, "the focusing double tap is not a click (%d)", r.clicks);
    CHECK(r.s.zoom == z && r.s.x == x && r.s.y == y, "focusing keeps the whole-screen view");
    idle(&r, 0.5);
    CHECK(r.clicks == 0, "no stale delayed click after focusing");
}

static void focus_slot(rig_t *r, int slot)
{
    const gtf_panel *p = &k_panels[slot];
    const float cx = p->rect.x + p->rect.w / 2, cy = p->rect.y + p->rect.h / 2;
    tap(r, cx, cy);
    tap(r, cx, cy);
    idle(r, 0.5);
    CHECK(r->s.focus_slot == slot, "slot %d focused (got %d)", slot, r->s.focus_slot);
    r->clicks = 0;
}

static void test_focused_pinch(void)
{
    /* Magnify panel: pinch inside zooms the panel only. */
    rig_t r;
    rig_init(&r);
    focus_slot(&r, 0);
    pinch(&r, 250, 150, 80, 200);
    CHECK(r.s.mz > 2.0f, "pinch on a focused magnify panel magnifies it (mz %.2f)", r.s.mz);
    CHECK(r.s.zoom == 1.0f, "whole-screen zoom stays off while focused (zoom %.2f)", r.s.zoom);
    CHECK(r.scroll == 0, "a magnify panel gets no scroll steps");
    /* The point under the pinch centre stays put. */
    {
        const gtf_vec2 c = gtf_screen_to_canvas(&r.s, (gtf_vec2){ 250, 150 });
        CHECK(fabsf(c.x - 250) < 1.0f && fabsf(c.y - 150) < 1.0f,
              "magnify keeps the pinch centre under the fingers (%.1f, %.1f)", c.x, c.y);
    }
    /* Pinch outside the focused panel: nothing zooms. */
    const float mz = r.s.mz;
    pinch(&r, 500, 450, 80, 200);
    CHECK(r.s.zoom == 1.0f && r.s.mz == mz, "pinch outside the focused panel does nothing");

    /* One-finger drag pans the magnified picture, not the screen. */
    const float mx = r.s.mx;
    drag(&r, (gtf_vec2){ 200, 150 }, (gtf_vec2){ 300, 150 });
    CHECK(r.s.mx != mx && r.s.x == 0.0f, "drag pans the magnified panel (mx %.1f -> %.1f)", mx, r.s.mx);
    CHECK(r.clicks == 0, "a drag is not a click");

    /* Own-zoom panel: pinch out = zoom in steps, pinch in = zoom out. */
    rig_init(&r);
    focus_slot(&r, 1);
    pinch(&r, 750, 150, 80, 200);
    CHECK(r.scroll > 0, "pinch out on an own-zoom panel sends zoom-in steps (%d)", r.scroll);
    CHECK(r.s.mz == 1.0f && r.s.zoom == 1.0f, "own-zoom panels are not magnified");
    const int up = r.scroll;
    pinch(&r, 750, 150, 200, 80);
    CHECK(r.scroll < up, "pinch in sends zoom-out steps (%d -> %d)", up, r.scroll);
    CHECK(r.s.scroll_slot == 1, "steps target the focused panel");
    CHECK(abs(up - (int)floorf(logf(200.0f / 80.0f) / logf(GTF_SCROLL_STEP_RATIO))) <= 1,
          "one step per x1.10 of pinch (%d steps for x2.5)", up);
}

static void test_focused_taps(void)
{
    rig_t r;
    rig_init(&r);
    focus_slot(&r, 0);
    tap(&r, 100, 100);
    CHECK(r.clicks == 1, "a tap in the focused panel is delivered at once (%d)", r.clicks);
    /* Double tap with the second finger 20 px off: both clicks land on the
     * same spot inside the panel's 350 ms double-click window. */
    rig_init(&r);
    focus_slot(&r, 0);
    tap(&r, 100, 100);
    const gtf_vec2 first = r.last_click;
    const double t_first = r.t;
    tap(&r, 120, 108);
    CHECK(r.clicks == 2, "both taps of a double tap are delivered (%d)", r.clicks);
    CHECK(fabsf(r.last_click.x - first.x) < 0.01f && fabsf(r.last_click.y - first.y) < 0.01f,
          "the second tap is snapped onto the first (%.1f,%.1f vs %.1f,%.1f)",
          r.last_click.x, r.last_click.y, first.x, first.y);
    CHECK(r.t - t_first < 0.35, "inside the panels' 350 ms double-click window");
    /* A third tap starts fresh. */
    tap(&r, 300, 200);
    CHECK(r.clicks == 3 && fabsf(r.last_click.x - 300) < 0.01f, "a later tap is not snapped");

    /* Taps on a magnified panel land on what is drawn under the finger. */
    rig_init(&r);
    focus_slot(&r, 0);
    pinch(&r, 250, 150, 80, 160);              /* x2 about (250, 150) */
    tap(&r, 250 + 40, 150);
    CHECK(fabsf(r.last_click.x - (250 + 40 / r.s.mz)) < 0.6f && fabsf(r.last_click.y - 150) < 0.6f,
          "tap maps through the magnify (%.2f, %.2f)", r.last_click.x, r.last_click.y);

    /* Tap outside the focused panel: focus ends, no click. */
    rig_init(&r);
    focus_slot(&r, 0);
    tap(&r, 500, 450);
    idle(&r, 0.5);
    CHECK(r.s.focus_slot < 0, "a tap outside the focused panel ends focus");
    CHECK(r.clicks == 0, "the tap that ends focus is not a click (%d)", r.clicks);
    pinch(&r, 500, 300, 100, 200);
    CHECK(r.s.zoom > 1.5f, "whole-screen pinch works again after focus ends");
}

static void test_fullscreen(void)
{
    rig_t r;
    rig_init(&r);
    pinch(&r, 500, 300, 100, 200);             /* whole-screen zoom before going full screen */
    r.fs_slot = 2;
    frame(&r, 0, (gtf_vec2){ 0, 0 }, (gtf_vec2){ 0, 0 });
    CHECK(r.s.focus_slot == 2 && r.s.focus_fullscreen, "the full-screen panel is focused automatically");
    CHECK(r.s.zoom == 1.0f, "full screen fills the screen (whole-screen zoom reset)");
    tap(&r, 900, 50);
    CHECK(r.clicks == 1, "full-screen taps are delivered at once (%d)", r.clicks);
    CHECK(r.s.focus_slot == 2, "taps never end full-screen focus");
    pinch(&r, 500, 300, 80, 200);
    CHECK(r.s.mz > 2.0f && r.s.zoom == 1.0f, "full-screen pinch magnifies the panel only");
    r.fs_slot = -1;                             /* tapped out of full screen */
    frame(&r, 0, (gtf_vec2){ 0, 0 }, (gtf_vec2){ 0, 0 });
    CHECK(r.s.focus_slot < 0 && r.s.mz == 1.0f, "leaving full screen ends focus and magnify");
}

static void test_overlay_unmagnified(void)
{
    /* The full-screen exit button is drawn over the magnified panel without
     * the magnify: a tap on it must land on it (iOS has no Back button). */
    static const gtf_rect exit_btn = { 940, 560, 50, 32 };
    gtf_state s;
    gtf_init(&s);
    double t = 10.0;
    gtf_input in = { .now = t, .screen_w = 1000, .screen_h = 600, .panels = k_panels, .panel_count = 3,
                     .fullscreen_slot = 2, .fullscreen_rect = { 0, 0, 1000, 600 },
                     .overlays = &exit_btn, .overlay_count = 1 };
    gtf_update(&s, &in);
    for (int i = 0; i <= 20; i++) {             /* magnify x2.5 about the centre */
        const float d = 80.0f + 120.0f * (float)i / 20.0f;
        in.n = 2; in.p[0] = (gtf_vec2){ 500 - d / 2, 300 }; in.p[1] = (gtf_vec2){ 500 + d / 2, 300 };
        in.now = (t += 1.0 / 60.0);
        gtf_update(&s, &in);
    }
    in.n = 0; in.now = (t += 1.0 / 60.0); gtf_update(&s, &in);
    CHECK(s.mz > 2.0f, "full-screen panel magnified (mz %.2f)", s.mz);
    const gtf_vec2 on_btn = gtf_screen_to_canvas(&s, (gtf_vec2){ 960, 575 });
    CHECK(fabsf(on_btn.x - 960) < 0.01f && fabsf(on_btn.y - 575) < 0.01f,
          "a tap on the exit button is not magnify-mapped (%.1f, %.1f)", on_btn.x, on_btn.y);
    const gtf_vec2 on_panel = gtf_screen_to_canvas(&s, (gtf_vec2){ 700, 300 });
    CHECK(fabsf(on_panel.x - 700) > 10.0f, "a tap beside it still maps through the magnify (%.1f)", on_panel.x);
}

static void test_ios_immediate_taps(void)
{
    /* iOS: no 300 ms wait on taps (harrypm 2026-11-08), yet a double tap on
     * a panel still focuses it. */
    rig_t r;
    rig_init(&r);
    r.immediate = true;
    tap(&r, 100, 100);
    CHECK(r.clicks == 1, "iOS: a tap is delivered at once (%d)", r.clicks);
    idle(&r, 0.5);
    CHECK(r.clicks == 1, "iOS: no second, delayed copy of the tap (%d)", r.clicks);

    rig_init(&r);
    r.immediate = true;
    tap(&r, 250, 150);
    tap(&r, 260, 150);
    CHECK(r.clicks == 1, "iOS: only the first tap of the double tap clicks (%d)", r.clicks);
    CHECK(r.s.focus_slot == 0, "iOS: double tap on a panel focuses it (%d)", r.s.focus_slot);
    tap(&r, 100, 100);
    CHECK(r.clicks == 2, "iOS: focused taps are delivered at once (%d)", r.clicks);

    /* Thresholds follow touch_scale (iOS feeds physical px; dpi 3). */
    rig_init(&r);
    r.immediate = true;
    r.touch_scale = 3.0f;
    frame(&r, 1, (gtf_vec2){ 300, 100 }, (gtf_vec2){ 0, 0 });
    frame(&r, 1, (gtf_vec2){ 315, 100 }, (gtf_vec2){ 0, 0 });   /* 15 px = 5 pt: still a tap */
    frame(&r, 0, (gtf_vec2){ 0, 0 }, (gtf_vec2){ 0, 0 });
    CHECK(r.clicks == 1, "iOS: a 5 pt wobble is still a tap at dpi 3 (%d)", r.clicks);
}

static void test_panel_gone(void)
{
    rig_t r;
    rig_init(&r);
    focus_slot(&r, 1);
    gtf_input in = { .n = 0, .now = r.t, .screen_w = 1000, .screen_h = 600,
                     .panels = k_panels, .panel_count = 1, .fullscreen_slot = -1 };
    gtf_update(&r.s, &in);
    CHECK(r.s.focus_slot < 0, "focus lets go when the panel is no longer drawn");
}

int main(void)
{
    test_unfocused_unchanged();
    test_double_tap_focuses();
    test_focused_pinch();
    test_focused_taps();
    test_fullscreen();
    test_overlay_unmagnified();
    test_ios_immediate_taps();
    test_panel_gone();
    if (failures) {
        printf("gui_touch_focus_test: %d FAILED\n", failures);
        return 1;
    }
    printf("gui_touch_focus_test: all checks passed\n");
    return 0;
}
