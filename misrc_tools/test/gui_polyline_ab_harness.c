/*
 * Waveform trace drawing A/B: gui_draw_polyline() against one DrawLineEx()
 * per segment, rendered on the real GPU and compared pixel for pixel.
 *
 * Needs a display (a hidden window gives the GL context); exits 77 (skipped)
 * without one. Pass "msaa" to compare on a 4x multisampled back buffer too;
 * that mode shows its window while it runs.
 */

#include "raylib.h"
#include "rlgl.h"

#include "../misrc_gui/visualization/gui_polyline.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { MAX_POINTS = 4096 };

static unsigned s_rng = 0x2545f491u;

static float random_unit(void)
{
    s_rng = s_rng * 1664525u + 1013904223u;
    return (float)(s_rng >> 8) / 16777216.0f;
}

/* Trace shapes the panels draw: RF-like noise, a clipped signal with flat
 * rails and vertical edges, repeated points, and sub-pixel point spacing. */
static int make_points(int kind, int count, float x, float y, float w, float h, Vector2 *points)
{
    float step = count > 1 ? w / (float)(count - 1) : 0.0f;
    float centre = y + h / 2.0f;
    for (int i = 0; i < count; i++) {
        float value;
        switch (kind) {
            case 0: value = 0.6f * sinf((float)i * 0.37f) + 0.3f * (random_unit() - 0.5f); break;
            case 1: value = 2.5f * sinf((float)i * 0.05f); break;                 /* clamps to the rails */
            case 2: value = (i / 7) % 2 ? 0.8f : -0.8f; break;                    /* flat runs, vertical edges */
            case 3: value = random_unit() * 2.0f - 1.0f; break;                   /* full-scale noise */
            default: value = 0.25f; break;                                        /* horizontal line */
        }
        float py = centre - value * (h / 2.0f);
        if (py < y) py = y;
        if (py > y + h) py = y + h;
        points[i].x = x + (float)i * step;
        points[i].y = py;
    }
    /* Zero-length segments must be skipped by both methods. */
    if (count > 12) { points[10] = points[9]; points[11] = points[9]; }
    return count;
}

static void draw_reference(const Vector2 *points, int count, float thick, Color color)
{
    for (int i = 1; i < count; i++) DrawLineEx(points[i - 1], points[i], thick, color);
}

typedef void (*draw_fn_t)(const Vector2 *points, int count, float thick, Color color);

/* The phosphor pass: additive blending into a render texture through a
 * scaled modelview, after a textured draw has used the batch. */
static void render_phosphor_style(RenderTexture2D target, draw_fn_t draw, const Vector2 *points,
                                  int count, float thick, Color color, float sx, float sy,
                                  Texture2D previous)
{
    Matrix outer = rlGetMatrixModelview();
    BeginTextureMode(target);
    ClearBackground(BLACK);
    DrawTextureRec(previous, (Rectangle){0, 0, (float)previous.width, -(float)previous.height},
                   (Vector2){0, 0}, (Color){255, 255, 255, 40});
    BeginBlendMode(BLEND_ADDITIVE);
    rlScalef(sx, sy, 1.0f);
    draw(points, count, thick, color);
    EndBlendMode();
    EndTextureMode();
    rlSetMatrixModelview(outer);
}

/* The overlay pass: alpha blending, text drawn before and after. */
static void render_overlay_style(RenderTexture2D target, draw_fn_t draw, const Vector2 *points,
                                 int count, float thick, Color color)
{
    BeginTextureMode(target);
    ClearBackground((Color){12, 14, 20, 255});
    DrawText("CH A  100us/div", 6, 4, 10, RAYWHITE);
    draw(points, count, thick, color);
    DrawText("+0.5", 6, 40, 10, GRAY);
    DrawRectangle(2, 60, 20, 3, RED);
    EndTextureMode();
}

static long compare_textures(Texture2D a, Texture2D b, long *lit)
{
    Image ia = LoadImageFromTexture(a);
    Image ib = LoadImageFromTexture(b);
    long differing = -1;
    *lit = 0;
    if (ia.data && ib.data && ia.width == ib.width && ia.height == ib.height && ia.format == ib.format) {
        const unsigned char *pa = ia.data, *pb = ib.data;
        size_t bytes = (size_t)GetPixelDataSize(ia.width, ia.height, ia.format);
        differing = 0;
        for (size_t i = 0; i < bytes; i += 4) {
            if (memcmp(pa + i, pb + i, 4) != 0) differing++;
            if (pa[i] > 40 || pa[i + 1] > 40 || pa[i + 2] > 40) (*lit)++;
        }
    }
    UnloadImage(ia);
    UnloadImage(ib);
    return differing;
}

int main(int argc, char **argv)
{
    const bool msaa = argc > 1 && strcmp(argv[1], "msaa") == 0;
    if (!getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY")) {
        puts("polyline A/B: skipped (no display)");
        return 77;
    }
    SetTraceLogLevel(LOG_WARNING);
    /* A hidden window has no readable back buffer, so the screen comparison
     * shows its window for the moment it runs. */
    SetConfigFlags(msaa ? FLAG_MSAA_4X_HINT : FLAG_WINDOW_HIDDEN);
    InitWindow(1280, 480, "MISRC polyline A/B");
    if (!IsWindowReady()) {
        puts("polyline A/B: skipped (no window)");
        return 77;
    }

    static Vector2 points[MAX_POINTS];
    const int sizes[][2] = {{576, 300}, {1151, 317}, {1920, 220}, {333, 97}};
    const int counts[] = {2, 3, 576, 1151, 2048, 4096};
    const float thicks[] = {1.0f, 1.5f, 2.0f};
    const Color colors[] = {{40, 255, 90, 64}, {255, 220, 60, 200}, {80, 160, 255, 255}};
    long cases = 0, failed = 0, total_lit = 0, worst = 0;

    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        const int w = sizes[s][0], h = sizes[s][1];
        /* Render textures 1x and 1.5x the logical size, as on scaled UIs. */
        for (int hi_dpi = 0; hi_dpi < 2; hi_dpi++) {
            const float sx = hi_dpi ? 1.5f : 1.0f;
            const int tw = (int)((float)w * sx), th = (int)((float)h * sx);
            RenderTexture2D a = LoadRenderTexture(tw, th);
            RenderTexture2D b = LoadRenderTexture(tw, th);
            RenderTexture2D previous = LoadRenderTexture(tw, th);
            BeginTextureMode(previous);
            ClearBackground((Color){0, 30, 10, 255});
            EndTextureMode();
            for (size_t c = 0; c < sizeof(counts) / sizeof(counts[0]); c++) {
                for (int kind = 0; kind < 5; kind++) {
                    for (size_t t = 0; t < sizeof(thicks) / sizeof(thicks[0]); t++) {
                        const Color color = colors[(c + (size_t)kind + t) % 3];
                        long lit = 0, differing;

                        /* Phosphor pass: logical coordinates from 0, scaled. */
                        int n = make_points(kind, counts[c], 0.0f, 0.0f, (float)w, (float)h, points);
                        render_phosphor_style(a, draw_reference, points, n, thicks[t], color, sx, sx, previous.texture);
                        render_phosphor_style(b, gui_draw_polyline, points, n, thicks[t], color, sx, sx, previous.texture);
                        differing = compare_textures(a.texture, b.texture, &lit);
                        cases++; total_lit += lit;
                        if (differing != 0) { failed++; if (differing > worst) worst = differing;
                            printf("DIFF phosphor %dx%d x%.1f points=%d kind=%d thick=%.1f: %ld pixels\n", w, h, sx, n, kind, thicks[t], differing); }

                        /* Overlay pass: panel at a fractional screen offset. */
                        n = make_points(kind, counts[c], 3.5f, 2.25f, (float)tw - 7.0f, (float)th - 5.0f, points);
                        render_overlay_style(a, draw_reference, points, n, thicks[t], color);
                        render_overlay_style(b, gui_draw_polyline, points, n, thicks[t], color);
                        differing = compare_textures(a.texture, b.texture, &lit);
                        cases++; total_lit += lit;
                        if (differing != 0) { failed++; if (differing > worst) worst = differing;
                            printf("DIFF overlay %dx%d points=%d kind=%d thick=%.1f: %ld pixels\n", tw, th, n, kind, thicks[t], differing); }
                    }
                }
            }
            UnloadRenderTexture(a);
            UnloadRenderTexture(b);
            UnloadRenderTexture(previous);
        }
    }

    long screen_cases = 0, screen_failed = 0;
    if (msaa) {
        /* Back buffer with 4x MSAA: draw, read back, repeat with the other method. */
        for (int kind = 0; kind < 5; kind++) {
            int n = make_points(kind, kind == 0 ? 4096 : 1151, 20.5f, 10.25f, 1200.0f, 440.0f, points);
            Image shots[2];
            for (int method = 0; method < 2; method++) {
                BeginDrawing();
                ClearBackground((Color){12, 14, 20, 255});
                DrawText("CH A", 6, 4, 10, RAYWHITE);
                if (method == 0) draw_reference(points, n, 1.0f, (Color){255, 220, 60, 200});
                else gui_draw_polyline(points, n, 1.0f, (Color){255, 220, 60, 200});
                rlDrawRenderBatchActive();
                shots[method] = LoadImageFromScreen();
                EndDrawing();
            }
            long differing = 0, lit = 0;
            if (shots[0].data && shots[1].data && shots[0].width == shots[1].width && shots[0].height == shots[1].height) {
                const unsigned char *pa = shots[0].data, *pb = shots[1].data;
                size_t bytes = (size_t)GetPixelDataSize(shots[0].width, shots[0].height, shots[0].format);
                for (size_t i = 0; i < bytes; i += 4) {
                    if (memcmp(pa + i, pb + i, 4) != 0) differing++;
                    if (pa[i] > 100) lit++;
                }
            } else differing = -1;
            screen_cases++;
            if (differing != 0 || lit == 0) { screen_failed++;
                printf("%s msaa screen kind=%d: %ld differing, %ld lit pixels\n", lit == 0 ? "BLANK" : "DIFF", kind, differing, lit); }
            UnloadImage(shots[0]);
            UnloadImage(shots[1]);
        }
    }

    printf("polyline A/B%s: %ld render-texture cases, %ld differ (worst %ld pixels), %ld lit pixels compared",
           msaa ? " (msaa)" : "", cases, failed, worst, total_lit);
    if (msaa) printf("; %ld screen cases, %ld differ or blank", screen_cases, screen_failed);
    printf("\n");
    CloseWindow();
    if (total_lit == 0) return 1;       /* nothing was drawn: the comparison proves nothing */
    return (failed || screen_failed) ? 1 : 0;
}
