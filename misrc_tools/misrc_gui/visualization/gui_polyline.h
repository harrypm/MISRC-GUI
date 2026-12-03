/*
 * MISRC GUI - connected line segments in one render batch entry
 *
 * The waveform panels draw a trace of up to DISPLAY_BUFFER_SIZE points twice
 * per frame. One DrawLineEx() per segment costs six vertices and its own
 * rlBegin / rlEnd; this draws the same segments as quads, four vertices
 * each, inside a single rlBegin.
 */

#ifndef GUI_POLYLINE_H
#define GUI_POLYLINE_H

#include "raylib.h"

/* Draw points[0]-points[1], points[1]-points[2], ... as separate segments of
 * the given thickness, exactly as a DrawLineEx() call per segment would:
 * same corner positions, the same two triangles per segment in the same
 * order, zero-length segments skipped. */
void gui_draw_polyline(const Vector2 *points, int count, float thick, Color color);

#endif /* GUI_POLYLINE_H */
