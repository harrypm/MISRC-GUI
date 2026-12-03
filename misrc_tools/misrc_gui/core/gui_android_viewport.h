#ifndef MISRC_GUI_ANDROID_VIEWPORT_H
#define MISRC_GUI_ANDROID_VIEWPORT_H

/* Touch viewport (Android + iOS): whole-screen pinch zoom plus panel focus
 * (double-tap a panel: pinch / taps belong to that panel). The gesture
 * decisions are the pure logic in gui_touch_focus_logic.h (unit-tested on
 * the desktop by test/gui_touch_focus_test.c, shared with main); this file
 * feeds it raylib's touch input and applies its results. Only the core
 * translation unit defines GUI_ANDROID_VIEWPORT_IMPLEMENTATION; GUI/UI
 * modules use the declarations. Keeping the implementation here avoids
 * adding a new Meson source file. The implementation is plain raylib API
 * (touch events + render textures), so the same code serves Android
 * (rcore_android.c) and iOS (rcore_desktop_sdl.c) touch input.
 */
#if defined(__ANDROID__) || defined(MISRC_IOS)
#define MISRC_TOUCH_UI 1
#include <stdbool.h>
#include <raylib.h>

void gui_android_viewport_update(void);
bool gui_android_viewport_block_controls(void);
bool gui_android_viewport_click_pressed(int button);
Vector2 gui_android_viewport_pointer(void);
bool gui_android_viewport_begin_canvas(void);
void gui_android_viewport_present_canvas(bool active);
void gui_android_viewport_restore_canvas_after_texture(void);
/* Native-resolution render target size on iOS (the inset letterbox rect);
 * layout code uses this instead of the raw screen size. Android n/a. */
#if defined(MISRC_IOS)
void gui_ios_view_layout_size(int *w, int *h);
#endif
/* Native-resolution zoom transform, also used for Clay scissor bounds. */
void gui_android_viewport_get_render_transform(float *zoom, float *x, float *y);
void gui_android_viewport_shutdown(void);

/* Panel focus. Panels register where they were drawn (layout rectangle x UI
 * scale = canvas space) every frame; slot = channel * 2 + side. own_zoom =
 * the panel's scroll wheel zooms it (Scope, FFT, Spectro): a pinch on the
 * focused panel sends it scroll steps instead of magnifying. */
void gui_touch_register_panel(int slot, Rectangle canvas_rect, bool own_zoom);
void gui_touch_register_fullscreen(int slot, Rectangle canvas_rect, bool own_zoom);
/* A control drawn over a panel without its magnify, canvas space: taps on
 * it are not magnify-mapped. */
void gui_touch_register_overlay(Rectangle canvas_rect);
/* Pinch on a focused own-zoom panel: returns the pending scroll steps (+ =
 * zoom in) and its slot, and points gui_android_viewport_pointer() at the
 * pinch midpoint until gui_touch_end_panel_scroll(). */
int gui_touch_take_panel_scroll(int *slot);
void gui_touch_end_panel_scroll(void);
/* Magnified focused panel: draw it between begin / end (begin returns false
 * when this slot is not magnified - draw normally then). */
typedef struct {
    Matrix outer_modelview;
    bool scissor_was_on;
    Rectangle bounds;
    int tex_w, tex_h;
} gui_touch_magnify_t;
bool gui_touch_magnify_begin(int slot, Rectangle bounds, float ui_scale, gui_touch_magnify_t *ctx);
void gui_touch_magnify_end(gui_touch_magnify_t *ctx);

#if defined(GUI_ANDROID_VIEWPORT_IMPLEMENTATION)
#include <math.h>

#include <stdio.h>
#include "rlgl.h"
#include "gui_touch_focus_logic.h"

/* Defined elsewhere in the app: the Clay renderer's scissor flag and the
 * phosphor render-target hand-off used by panels that draw via textures. */
extern bool clay_raylib_scissor_active;
void phosphor_rt_set_outer_target(const RenderTexture2D *target);

typedef struct {
    gtf_state g;                  /* gesture logic + whole-screen zoom */
    gtf_panel drawn[GTF_MAX_PANELS], seen[GTF_MAX_PANELS];
    int drawn_count, seen_count;
    gtf_rect overlay_drawn[GTF_MAX_OVERLAYS], overlay_seen[GTF_MAX_OVERLAYS];
    int overlay_drawn_count, overlay_seen_count;
    int fs_drawn_slot, fs_seen_slot;
    Rectangle fs_drawn_rect, fs_seen_rect;
    bool fs_drawn_own_zoom, fs_seen_own_zoom;
    bool pointer_at_gesture;      /* during a panel scroll dispatch */
    RenderTexture2D magnify_rt;
    int magnify_w, magnify_h;
    RenderTexture2D canvas;
    int canvas_width, canvas_height;
    bool canvas_active;  // We are currently drawing the UI into the outer canvas.
} gui_android_viewport_state_t;

static gui_android_viewport_state_t s_android_view = {
    .g = { .zoom = 1.0f, .focus_slot = -1, .mz = 1.0f, .scroll_slot = -1 },
    .fs_drawn_slot = -1, .fs_seen_slot = -1,
};

#if defined(MISRC_IOS)
/* Letterbox (ANDROID MODEL): the UI canvas + Clay LAYOUT are the FULL
 * PHYSICAL render size with an inset that starts at the corner curve
 * (~64pt * dpi px, clearing the rounded corners / camera cutout); the
 * rest is black bars (the full-screen clear in present_canvas). Absolute-px
 * elements therefore have the SAME relative size as desktop/Android — a
 * clean 1:1 layout==canvas model, no point-space indirection. */
#include <stdio.h>
#include <stdlib.h>
#define MISRC_IOS_VIEW_INSET_PT 64
/* DPI scale: physical render px per screen POINT. Without
 * FLAG_WINDOW_HIGHDPI this is 1 (the old blurry 1x rendering). */
static float ios_view_dpi(void)
{
    const int sw = GetScreenWidth();
    return (sw > 0) ? (float)GetRenderWidth() / (float)sw : 1.0f;
}
/* Fit rect in PHYSICAL px (canvas == layout == this rect, 1:1 blit). */
static void ios_view_fit_rect(int *ox, int *oy, int *cw, int *ch)
{
    const int W = GetRenderWidth(), H = GetRenderHeight();
    if (W <= 0 || H <= 0) {
        *ox = *oy = 0;
        *cw = (W > 0) ? W : 1;
        *ch = (H > 0) ? H : 1;
        return;
    }
    const int inset = (int)(MISRC_IOS_VIEW_INSET_PT * ios_view_dpi());
    if (W > H) {
        /* Landscape: bars on the left/right, full height. */
        *oy = 0;      *ch = H;
        *ox = inset;
        *cw = W - 2 * inset;
    } else {
        /* Portrait: bars top/bottom, full width. */
        *ox = 0;      *cw = W;
        *oy = inset;
        *ch = H - 2 * inset;
    }
    if (*cw < 1) *cw = 1;
    if (*ch < 1) *ch = 1;
}

void gui_ios_view_layout_size(int *w, int *h)
{
    int ox, oy;
    ios_view_fit_rect(&ox, &oy, w, h);
}

/* TEMPORARY input debug (click investigation): append input events/state
 * to <home>/misrc_input.log so the host can verify what SDL delivers
 * (finger touches vs mouse) and the coordinate mapping. */
static void ios_view_input_log(const char *what, float a_x, float a_y,
                               float b_x, float b_y, int touches, int mdown)
{
    /* Documents/ (not HOME root): on device only the app container is
     * retrievable over devicectl, and Documents is proven writable (the
     * settings file lives there). */
    extern const char *ios_get_storage_path(void);
    const char *home = ios_get_storage_path();
    if (!home || !*home) return;
    char path[1024];
    snprintf(path, sizeof(path), "%s/misrc_input.log", home);
    FILE *f = fopen(path, "a");
    if (!f) return;
    int ox, oy, cw, ch;
    ios_view_fit_rect(&ox, &oy, &cw, &ch);
    gui_android_viewport_state_t *v = &s_android_view;
    fprintf(f, "%s A=(%.0f,%.0f) B=(%.1f,%.1f) touches=%d mdown=%d "
               "screen=(%dx%d) rect=(%d,%d %dx%d) canvas=(%dx%d) "
               "zoom=%.2f pan=(%.0f,%.0f)\n",
            what, a_x, a_y, b_x, b_y, touches, mdown,
            GetScreenWidth(), GetScreenHeight(), ox, oy, cw, ch,
            v->canvas_width, v->canvas_height, v->g.zoom, v->g.x, v->g.y);
    fclose(f);
}
#endif

static gtf_rect android_view_rect(Rectangle r) { return (gtf_rect){ r.x, r.y, r.width, r.height }; }

void gui_touch_register_panel(int slot, Rectangle canvas_rect, bool own_zoom)
{
    gui_android_viewport_state_t *v = &s_android_view;
    if (v->drawn_count >= GTF_MAX_PANELS || canvas_rect.width <= 0 || canvas_rect.height <= 0) return;
    v->drawn[v->drawn_count++] = (gtf_panel){ slot, android_view_rect(canvas_rect), own_zoom };
}

void gui_touch_register_fullscreen(int slot, Rectangle canvas_rect, bool own_zoom)
{
    gui_android_viewport_state_t *v = &s_android_view;
    v->fs_drawn_slot = slot;
    v->fs_drawn_rect = canvas_rect;
    v->fs_drawn_own_zoom = own_zoom;
}

void gui_touch_register_overlay(Rectangle canvas_rect)
{
    gui_android_viewport_state_t *v = &s_android_view;
    if (v->overlay_drawn_count >= GTF_MAX_OVERLAYS || canvas_rect.width <= 0 || canvas_rect.height <= 0) return;
    v->overlay_drawn[v->overlay_drawn_count++] = android_view_rect(canvas_rect);
}

void gui_android_viewport_update(void)
{
    gui_android_viewport_state_t *v = &s_android_view;
    const int n = GetTouchPointCount();
    gtf_input in = {
        .n = n,
        .now = GetTime(),
        .panels = v->seen,
        .panel_count = v->seen_count,
        .fullscreen_slot = v->fs_seen_slot,
        .fullscreen_rect = android_view_rect(v->fs_seen_rect),
        .fullscreen_own_zoom = v->fs_seen_own_zoom,
        .overlays = v->overlay_seen,
        .overlay_count = v->overlay_seen_count,
    };
#if defined(MISRC_IOS)
    /* SDL on iOS DEVICE intermittently reports a finger at exactly (0,0)
     * mid-touch (verified via misrc_input.log: positions flicker between
     * the real point and (0,0) while the finger is down). Consequences:
     * the (0,0)-jump exceeds the drag threshold so EVERY tap is rejected
     * as a drag, and the pinch midpoint jumps to (0,0) so the zoom
     * re-anchors at a wild focus (position never holds). Fix: track the
     * last real position per touch index and HOLD it while SDL reports
     * the phantom (0,0). The sim (synthesized mouse events) never sees
     * this, which is why it only reproduces on hardware. */
#define MISRC_TOUCH_SLOTS 8
    static Vector2 s_last_touch[MISRC_TOUCH_SLOTS];
    static bool s_touch_valid[MISRC_TOUCH_SLOTS];
    {
        const int nmax = (n < MISRC_TOUCH_SLOTS) ? n : MISRC_TOUCH_SLOTS;
        for (int i = 0; i < nmax; i++) {
            Vector2 p = GetTouchPosition(i);
            /* A NEW touch's first report is often (0,0) on device; holding
             * the last real position ACROSS touches (no per-lift reset)
             * keeps the gesture start stable — a real (0,0) touch lands in
             * the bar area where no controls live, so holding is safe. */
            if (p.x == 0.0f && p.y == 0.0f && s_touch_valid[i]) {
                /* phantom (0,0): hold the last real position */
            } else {
                s_last_touch[i] = p;
                s_touch_valid[i] = true;
            }
        }
    }
    /* TEMPORARY: per-frame input watcher — logs when touches or mouse
     * activity exist (plus a 1/45-frame heartbeat) so the host can see
     * exactly what SDL delivers. */
    {
        static int s_watch_frame = 0;
        static int s_last_n = -1;
        static bool s_last_mdown = false;
        const bool mdown = IsMouseButtonDown(MOUSE_BUTTON_LEFT);
        if (n > 0 || mdown || s_last_n != n || s_last_mdown != mdown ||
            (s_watch_frame % 45) == 0) {
            const Vector2 mp = GetMousePosition();
            const Vector2 t0 = (n > 0) ? GetTouchPosition(0) : (Vector2){ -1.0f, -1.0f };
            ios_view_input_log("WATCH", mp.x, mp.y, t0.x, t0.y, n, mdown ? 1 : 0);
        }
        s_last_n = n;
        s_last_mdown = mdown;
        s_watch_frame++;
    }
    /* Touches are window POINTS; the logic works in canvas PHYSICAL px
     * (the inset letterbox rect), thresholds scaled by the DPI. Taps are
     * delivered at once (no 300 ms wait, harrypm 2026-11-08); a quick
     * second tap does the double-tap action (panel focus / zoom reset). */
    int ox, oy, cw, ch;
    ios_view_fit_rect(&ox, &oy, &cw, &ch);
    const float dpi = ios_view_dpi();
    for (int i = 0; i < 2 && i < n; i++) {
        const Vector2 p = (i < MISRC_TOUCH_SLOTS) ? s_last_touch[i] : GetTouchPosition(i);
        in.p[i] = (gtf_vec2){ p.x * dpi - (float)ox, p.y * dpi - (float)oy };
    }
    in.screen_w = (float)cw;
    in.screen_h = (float)ch;
    in.touch_scale = dpi;
    in.immediate_taps = true;
#else
    for (int i = 0; i < 2 && i < n; i++) {
        const Vector2 p = GetTouchPosition(i);
        in.p[i] = (gtf_vec2){ p.x, p.y };
    }
    in.screen_w = (float)GetRenderWidth();
    in.screen_h = (float)GetRenderHeight();
#endif
    gtf_update(&v->g, &in);
    if (v->g.focus_event == GTF_FOCUS_ENTERED)
        fprintf(stderr, "[TOUCH] panel focus: CH%c %s%s\n", 'A' + v->g.focus_slot / 2,
                (v->g.focus_slot % 2) ? "right" : "left", v->g.focus_fullscreen ? " (full screen)" : "");
    else if (v->g.focus_event == GTF_FOCUS_LEFT)
        fprintf(stderr, "[TOUCH] panel focus: off\n");
#if defined(MISRC_IOS)
    if (v->g.click_pulse) {
        const gtf_vec2 c = gtf_screen_to_canvas(&v->g, v->g.click_screen);
        ios_view_input_log("TAP", v->g.click_screen.x, v->g.click_screen.y, c.x, c.y, 0, 0);
    }
    if (v->g.focus_event != GTF_FOCUS_NONE)
        ios_view_input_log(v->g.focus_event == GTF_FOCUS_ENTERED ? "FOCUS" : "UNFOCUS",
                           (float)v->g.focus_slot, 0, 0, 0, 0, 0);
    {
        /* Map raw mouse POINTS -> canvas PHYSICAL px:
         *   ((pt - ox_pt)*dpi - pan)/zoom
         *   = pt*(dpi/zoom) - (ox_pt*dpi + pan)/zoom
         *   = (pt + offset) * scale  with  scale = dpi/zoom,
         *     offset = -(ox_pt + pan/dpi). */
        SetMouseOffset((int)roundf(-(ox + v->g.x / dpi)),
                       (int)roundf(-(oy + v->g.y / dpi)));
        SetMouseScale(dpi / v->g.zoom, dpi / v->g.zoom);
    }
#else
    // raylib's GetMousePosition() becomes the *unzoomed* virtual coordinate,
    // so Clay hit testing and normal UI pointer math still agree with drawing.
    SetMouseOffset((int)roundf(-v->g.x), (int)roundf(-v->g.y));
    SetMouseScale(1.0f / v->g.zoom, 1.0f / v->g.zoom);
#endif
}

int gui_touch_take_panel_scroll(int *slot)
{
    gui_android_viewport_state_t *v = &s_android_view;
    const int steps = v->g.scroll_steps;
    v->g.scroll_steps = 0;
    if (!steps) return 0;
    if (slot) *slot = v->g.scroll_slot;
    v->pointer_at_gesture = true;
    return steps;
}

void gui_touch_end_panel_scroll(void)
{
    s_android_view.pointer_at_gesture = false;
}

bool gui_android_viewport_block_controls(void)
{
    return s_android_view.g.block_controls;
}

bool gui_android_viewport_click_pressed(int button)
{
    // Taps are dispatched on release, only after excluding pans, pinches
    // and double-taps. Desktop buttons never come through this path.
    return button == MOUSE_LEFT_BUTTON && s_android_view.g.click_pulse;
}

Vector2 gui_android_viewport_pointer(void)
{
    /* The logic's positions are canvas px already (iOS: points converted
     * in the update), so the mapping is the same on both platforms. */
    const gui_android_viewport_state_t *v = &s_android_view;
    gtf_vec2 c;
    if (v->pointer_at_gesture) {
        c = gtf_screen_to_canvas_global(&v->g, v->g.scroll_screen);   // own-zoom panels are never magnified
    } else if (v->g.click_pulse) {
        c = gtf_screen_to_canvas(&v->g, v->g.click_screen);
    } else if (gtf_magnified(&v->g)) {
        c = gtf_screen_to_canvas(&v->g, v->g.last_screen);
    } else {
        return GetMousePosition();
    }
    return (Vector2){ c.x, c.y };
}

/* Draw the *elements* at the final pinch zoom instead of magnifying a
 * previously rasterized screen-sized bitmap. The two bundled fonts already
 * use 64px atlases, so their glyphs keep their detail at normal pinch zooms.
 * Keep the off-screen canvas at physical display resolution: no zoom^2 GPU
 * memory consumption and no change to Clay's logical layout or pointer map.
 */
static void android_view_apply_canvas_transform(const gui_android_viewport_state_t *v)
{
    /* Android model: layout == canvas px 1:1; only the pinch zoom (and
     * its pan, already in canvas px) is applied. No DPI pre-scale. */
    rlTranslatef(v->g.x, v->g.y, 0.0f);
    rlScalef(v->g.zoom, v->g.zoom, 1.0f);
}

void gui_android_viewport_get_render_transform(float *zoom, float *x, float *y)
{
    if (zoom) *zoom = s_android_view.g.zoom;
    if (x) *x = s_android_view.g.x;
    if (y) *y = s_android_view.g.y;
}

bool gui_android_viewport_begin_canvas(void)
{
    gui_android_viewport_state_t *v = &s_android_view;
    /* Always draw through the canvas, including 1x. The direct-screen path
     * previously produced the clipping seen on some Android handsets. */
#if defined(MISRC_IOS)
    /* PHYSICAL-resolution canvas at the inset letterbox rect; the Clay
     * layout is the SAME size (Android model, 1:1). */
    int w, h;
    {
        int ox, oy;
        ios_view_fit_rect(&ox, &oy, &w, &h);
    }
#else
    const int w = GetRenderWidth(), h = GetRenderHeight();
#endif
    if (w <= 0 || h <= 0) return false;
    /* Panels drawn in the frame now finishing are what the next gesture
     * update hits (focus / pinch); start fresh lists for this frame. */
    for (int i = 0; i < v->drawn_count; i++) v->seen[i] = v->drawn[i];
    v->seen_count = v->drawn_count;
    v->drawn_count = 0;
    for (int i = 0; i < v->overlay_drawn_count; i++) v->overlay_seen[i] = v->overlay_drawn[i];
    v->overlay_seen_count = v->overlay_drawn_count;
    v->overlay_drawn_count = 0;
    v->fs_seen_slot = v->fs_drawn_slot;
    v->fs_seen_rect = v->fs_drawn_rect;
    v->fs_seen_own_zoom = v->fs_drawn_own_zoom;
    v->fs_drawn_slot = -1;
    if (w != v->canvas_width || h != v->canvas_height) {
        if (v->canvas.id) UnloadRenderTexture(v->canvas);
        v->canvas = LoadRenderTexture(w, h);
        v->canvas_width = w;
        v->canvas_height = h;
        if (v->canvas.id) SetTextureFilter(v->canvas.texture, TEXTURE_FILTER_BILINEAR);
    }
    if (!v->canvas.id) {
        v->g.zoom = 1.0f; v->g.x = v->g.y = 0.0f;
        SetMouseOffset(0, 0); SetMouseScale(1, 1);
        return false;
    }
    BeginTextureMode(v->canvas);
    v->canvas_active = true;
    android_view_apply_canvas_transform(v);
    return true;
}

void gui_android_viewport_present_canvas(bool active)
{
    if (!active) return;
    gui_android_viewport_state_t *v = &s_android_view;
    v->canvas_active = false;
    EndTextureMode();
    ClearBackground(BLACK);
    const Rectangle source = { 0, 0, (float)v->canvas_width,
                              -(float)v->canvas_height };
    /* Already drawn at pinch zoom; present at native pixel size. Scaling
     * the finished canvas again would reintroduce blurred text. */
#if defined(MISRC_IOS)
    /* Letterbox: blit the physical canvas 1:1 into the physical inset
     * rect; the full-screen clear leaves the bars starting at the corner
     * curve. */
    {
        int ox, oy, cw, ch;
        ios_view_fit_rect(&ox, &oy, &cw, &ch);
        const Rectangle dest = { (float)ox, (float)oy, (float)cw, (float)ch };
        DrawTexturePro(v->canvas.texture, source, dest, (Vector2){0, 0}, 0, WHITE);
    }
#else
    const Rectangle dest = { 0, 0,
                             (float)v->canvas_width,
                             (float)v->canvas_height };
    DrawTexturePro(v->canvas.texture, source, dest, (Vector2){0, 0}, 0, WHITE);
#endif
}


/* EndTextureMode() does not restore the enclosing render-texture state:
 * it selects the screen framebuffer AND resets raylib's viewport, projection
 * and current-FBO bookkeeping. Rebinding only the framebuffer ID therefore
 * leaves later Clay elements with a different projection than earlier ones
 * (visible as a shifted panel after the first phosphor/FFT pass on Android).
 *
 * Re-enter the existing canvas through raylib rather than binding its FBO
 * directly. BeginTextureMode() restores all of that state WITHOUT clearing
 * or reallocating the canvas, so previous UI drawing is preserved. The
 * phosphor renderer restores the outer Clay model-view transform afterward.
 *
 * Call this only after an inner EndTextureMode() while the Android canvas
 * is active, never after gui_android_viewport_present_canvas().
 */
void gui_android_viewport_restore_canvas_after_texture(void)
{
    const gui_android_viewport_state_t *v = &s_android_view;
    if (!v->canvas_active || !v->canvas.id) return;
    BeginTextureMode(v->canvas);
    /* Nested phosphor/FFT textures reset raylib's framebuffer AND its
     * projection/modelview. Restore the exact outer canvas transform. */
    android_view_apply_canvas_transform(v);
}

/* Focused-panel magnify: the panel is drawn into its own texture at the
 * screen's native resolution (as the pop-out windows draw panels), with the
 * magnify zoom / pan applied, then shown in the panel's place. Sharp at any
 * zoom, clipped to the panel, and panels that draw through their own
 * textures (phosphor) return into this one. */
bool gui_touch_magnify_begin(int slot, Rectangle bounds, float ui_scale, gui_touch_magnify_t *ctx)
{
    gui_android_viewport_state_t *v = &s_android_view;
    if (!ctx || slot != v->g.focus_slot || !gtf_magnified(&v->g)) return false;
    if (bounds.width <= 0 || bounds.height <= 0 || ui_scale <= 0) return false;
    const float k = ui_scale * v->g.zoom;          /* framebuffer pixels per layout unit */
    const int tw = (int)ceilf(bounds.width * k), th = (int)ceilf(bounds.height * k);
    if (tw < 2 || th < 2) return false;
    if (tw != v->magnify_w || th != v->magnify_h || !v->magnify_rt.id) {
        if (v->magnify_rt.id) UnloadRenderTexture(v->magnify_rt);
        v->magnify_rt = LoadRenderTexture(tw, th);
        v->magnify_w = tw;
        v->magnify_h = th;
        if (!v->magnify_rt.id) return false;
        SetTextureFilter(v->magnify_rt.texture, TEXTURE_FILTER_BILINEAR);
    }
    ctx->outer_modelview = rlGetMatrixModelview();
    ctx->bounds = bounds;
    ctx->tex_w = tw;
    ctx->tex_h = th;
    rlDrawRenderBatchActive();
    ctx->scissor_was_on = clay_raylib_scissor_active;
    if (ctx->scissor_was_on) rlDisableScissorTest();   /* framebuffer-space clip of the outer pass */
    BeginTextureMode(v->magnify_rt);
    phosphor_rt_set_outer_target(&v->magnify_rt);
    ClearBackground(BLACK);
    /* layout P -> texture pixel: k * ((P - R) * mz + m / ui_scale) */
    const float mz = v->g.mz;
    rlTranslatef(k * (v->g.mx / ui_scale - mz * bounds.x), k * (v->g.my / ui_scale - mz * bounds.y), 0.0f);
    rlScalef(k * mz, k * mz, 1.0f);
    return true;
}

void gui_touch_magnify_end(gui_touch_magnify_t *ctx)
{
    gui_android_viewport_state_t *v = &s_android_view;
    if (!ctx) return;
    rlDrawRenderBatchActive();
    phosphor_rt_set_outer_target(NULL);
    EndTextureMode();
    gui_android_viewport_restore_canvas_after_texture();
    rlSetMatrixModelview(ctx->outer_modelview);
    if (ctx->scissor_was_on) rlEnableScissorTest();
    const Rectangle src = { 0, 0, (float)ctx->tex_w, -(float)ctx->tex_h };
    DrawTexturePro(v->magnify_rt.texture, src, ctx->bounds, (Vector2){ 0, 0 }, 0.0f, WHITE);
}

void gui_android_viewport_shutdown(void)
{
    s_android_view.canvas_active = false;
    if (s_android_view.canvas.id) UnloadRenderTexture(s_android_view.canvas);
    s_android_view.canvas = (RenderTexture2D){0};
    if (s_android_view.magnify_rt.id) UnloadRenderTexture(s_android_view.magnify_rt);
    s_android_view.magnify_rt = (RenderTexture2D){0};
    SetMouseOffset(0, 0);
    SetMouseScale(1, 1);
}
#endif /* GUI_ANDROID_VIEWPORT_IMPLEMENTATION */
#endif /* __ANDROID__ || MISRC_IOS */
#endif /* MISRC_GUI_ANDROID_VIEWPORT_H */
