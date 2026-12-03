/*
 * MISRC GUI - connected line segments in one render batch entry
 */

#include "gui_polyline.h"

#include <math.h>
#include <stdlib.h>

#include "rlgl.h"

/* MISRC_POLYLINE_LEGACY=1 draws with one DrawLineEx() per segment again, so
 * the two methods can be compared in the running GUI. */
static bool polyline_legacy(void)
{
    static int legacy = -1;
    if (legacy < 0) {
        const char *value = getenv("MISRC_POLYLINE_LEGACY");
        legacy = (value && value[0] && value[0] != '0') ? 1 : 0;
    }
    return legacy == 1;
}

void gui_draw_polyline(const Vector2 *points, int count, float thick, Color color)
{
    if (!points || count < 2 || thick <= 0.0f) return;

    /* Quads are textured: use the white texel raylib's own shapes use. */
    Texture2D shapes = GetShapesTexture();
    Rectangle white = GetShapesTextureRectangle();
    if (polyline_legacy() || shapes.id == 0 || shapes.width <= 0 || shapes.height <= 0) {
        for (int i = 1; i < count; i++) DrawLineEx(points[i - 1], points[i], thick, color);
        return;
    }

    rlSetTexture(shapes.id);
    rlBegin(RL_QUADS);
        rlNormal3f(0.0f, 0.0f, 1.0f);
        rlColor4ub(color.r, color.g, color.b, color.a);
        rlTexCoord2f((white.x + white.width * 0.5f) / (float)shapes.width,
                     (white.y + white.height * 0.5f) / (float)shapes.height);

        for (int i = 1; i < count; i++) {
            /* Corner positions as in raylib's DrawLineEx(). */
            Vector2 start = points[i - 1];
            Vector2 end = points[i];
            Vector2 delta = { end.x - start.x, end.y - start.y };
            float length = sqrtf(delta.x * delta.x + delta.y * delta.y);
            if (!(length > 0.0f)) continue;

            float scale = thick / (2 * length);
            Vector2 radius = { -scale * delta.y, scale * delta.x };
            Vector2 p0 = { start.x - radius.x, start.y - radius.y };
            Vector2 p1 = { start.x + radius.x, start.y + radius.y };
            Vector2 p2 = { end.x - radius.x, end.y - radius.y };
            Vector2 p3 = { end.x + radius.x, end.y + radius.y };

            /* DrawTriangleStrip() emits (p2, p0, p1) then (p3, p2, p1). rlgl
             * splits a quad (a, b, c, d) into (a, b, c) and (a, c, d): this
             * order gives those two triangles with the same winding. */
            rlVertex2f(p2.x, p2.y);
            rlVertex2f(p0.x, p0.y);
            rlVertex2f(p1.x, p1.y);
            rlVertex2f(p3.x, p3.y);
        }
    rlEnd();
    rlSetTexture(0);
}
