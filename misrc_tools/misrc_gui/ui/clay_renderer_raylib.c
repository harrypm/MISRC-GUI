/*
 * Clay renderer for raylib
 * Based on https://github.com/nicbarker/clay
 */

#include <clay.h>
#include "raylib.h"
#include "rlgl.h"
#include "../visualization/gui_custom_elements.h"
#include "../visualization/gui_panel.h"
#include "../visualization/gui_vu_meter.h"
#include "gui_ui.h"
#if defined(__ANDROID__)
#include "../core/gui_android_viewport.h"
#endif
#include "gui_font.h"
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

#define CLAY_RECTANGLE_TO_RAYLIB_RECTANGLE(rectangle) (Rectangle) { .x = rectangle.x, .y = rectangle.y, .width = rectangle.width, .height = rectangle.height }
#define CLAY_COLOR_TO_RAYLIB_COLOR(color) (Color) { .r = (unsigned char)roundf(color.r), .g = (unsigned char)roundf(color.g), .b = (unsigned char)roundf(color.b), .a = (unsigned char)roundf(color.a) }


Clay_Dimensions Raylib_MeasureText(Clay_StringSlice text, Clay_TextElementConfig *config, void *userData) {
    Font* fonts = (Font*)userData;
    Font fontToUse = fonts[config->fontId];
    // Font failed to load, likely the fonts are in the wrong place relative to the execution dir.
    // RayLib ships with a default font, so we can continue with that built in one.
    if (!fontToUse.glyphs) {
        fontToUse = GetFontDefault();
    }

    Vector2 size = gui_font_measure_text_n(fontToUse, text.chars,
        text.length > 0 ? (size_t)text.length : 0,
        (float)config->fontSize, (float)config->letterSpacing);
    // Clay handles line layout itself and expects the height of one line.
    return (Clay_Dimensions){size.x, (float)config->fontSize};
}

void Clay_Raylib_Initialize(int width, int height, const char *title, unsigned int flags) {
    SetConfigFlags(flags);
    InitWindow(width, height, title);
}

// A MALLOC'd buffer, that we keep modifying inorder to save from so many Malloc and Free Calls.
// Call Clay_Raylib_Close() to free
static char *temp_render_buffer = NULL;
static int temp_render_buffer_len = 0;

// Call after closing the window to clean up the render buffer
void Clay_Raylib_Close()
{
    if(temp_render_buffer) free(temp_render_buffer);
    temp_render_buffer_len = 0;

    CloseWindow();
}

void Clay_Raylib_Render(Clay_RenderCommandArray renderCommands, Font* fonts)
{
    float ui_scale = gui_ui_get_scale_factor();
    float canvas_zoom = 1.0f, canvas_x = 0.0f, canvas_y = 0.0f;
#if defined(__ANDROID__)
    gui_android_viewport_get_render_transform(&canvas_zoom, &canvas_x, &canvas_y);
#endif
    Matrix outer_modelview = rlGetMatrixModelview();
    rlDrawRenderBatchActive();
    rlScalef(ui_scale, ui_scale, 1.0f);

    for (int j = 0; j < renderCommands.length; j++)
    {
        Clay_RenderCommand *renderCommand = Clay_RenderCommandArray_Get(&renderCommands, j);
        Clay_BoundingBox boundingBox = {roundf(renderCommand->boundingBox.x), roundf(renderCommand->boundingBox.y), roundf(renderCommand->boundingBox.width), roundf(renderCommand->boundingBox.height)};
        switch (renderCommand->commandType)
        {
            case CLAY_RENDER_COMMAND_TYPE_TEXT: {
                Clay_TextRenderData *textData = &renderCommand->renderData.text;
                Font fontToUse = fonts[textData->fontId];

                int strlen = textData->stringContents.length + 1;

                if(strlen > temp_render_buffer_len) {
                    // Grow the temp buffer if we need a larger string
                    if(temp_render_buffer) free(temp_render_buffer);
                    temp_render_buffer = (char *) malloc(strlen);
                    temp_render_buffer_len = strlen;
                }

                // Raylib uses standard C strings so isn't compatible with cheap slices, we need to clone the string to append null terminator
                memcpy(temp_render_buffer, textData->stringContents.chars, textData->stringContents.length);
                temp_render_buffer[textData->stringContents.length] = '\0';
                gui_font_draw_text(fontToUse, temp_render_buffer, (Vector2){boundingBox.x, boundingBox.y}, (float)textData->fontSize, (float)textData->letterSpacing, CLAY_COLOR_TO_RAYLIB_COLOR(textData->textColor));

                break;
            }
            case CLAY_RENDER_COMMAND_TYPE_IMAGE: {
                Texture2D imageTexture = *(Texture2D *)renderCommand->renderData.image.imageData;
                Clay_Color tintColor = renderCommand->renderData.image.backgroundColor;
                if (tintColor.r == 0 && tintColor.g == 0 && tintColor.b == 0 && tintColor.a == 0) {
                    tintColor = (Clay_Color) { 255, 255, 255, 255 };
                }
                DrawTexturePro(
                    imageTexture,
                    (Rectangle) { 0, 0, imageTexture.width, imageTexture.height },
                    (Rectangle){boundingBox.x, boundingBox.y, boundingBox.width, boundingBox.height},
                    (Vector2) {},
                    0,
                    CLAY_COLOR_TO_RAYLIB_COLOR(tintColor));
                break;
            }
            case CLAY_RENDER_COMMAND_TYPE_SCISSOR_START: {
                Clay_BoundingBox box = renderCommand->boundingBox;
                /* BeginScissorMode uses framebuffer pixels, not the GL
                 * modelview. Match the same zoom + pan that draws the Clay
                 * shapes, otherwise text/panels get clipped while pinching.
                 * On desktop the transform is identity. */
                int left = (int)floorf(canvas_x + (box.x * ui_scale) * canvas_zoom);
                int top = (int)floorf(canvas_y + (box.y * ui_scale) * canvas_zoom);
                int right = (int)ceilf(canvas_x + ((box.x + box.width) * ui_scale) * canvas_zoom);
                int bottom = (int)ceilf(canvas_y + ((box.y + box.height) * ui_scale) * canvas_zoom);
                BeginScissorMode(left, top, right - left, bottom - top);
                break;
            }
            case CLAY_RENDER_COMMAND_TYPE_SCISSOR_END: {
                EndScissorMode();
                break;
            }
            case CLAY_RENDER_COMMAND_TYPE_RECTANGLE: {
                Clay_RectangleRenderData *config = &renderCommand->renderData.rectangle;
                if (config->cornerRadius.topLeft > 0) {
                    float radius = (config->cornerRadius.topLeft * 2) / (float)((boundingBox.width > boundingBox.height) ? boundingBox.height : boundingBox.width);
                    DrawRectangleRounded((Rectangle) { boundingBox.x, boundingBox.y, boundingBox.width, boundingBox.height }, radius, 8, CLAY_COLOR_TO_RAYLIB_COLOR(config->backgroundColor));
                } else {
                    DrawRectangle(boundingBox.x, boundingBox.y, boundingBox.width, boundingBox.height, CLAY_COLOR_TO_RAYLIB_COLOR(config->backgroundColor));
                }
                break;
            }
            case CLAY_RENDER_COMMAND_TYPE_BORDER: {
                Clay_BorderRenderData *config = &renderCommand->renderData.border;
                // Left border
                if (config->width.left > 0) {
                    DrawRectangle((int)roundf(boundingBox.x), (int)roundf(boundingBox.y + config->cornerRadius.topLeft), (int)config->width.left, (int)roundf(boundingBox.height - config->cornerRadius.topLeft - config->cornerRadius.bottomLeft), CLAY_COLOR_TO_RAYLIB_COLOR(config->color));
                }
                // Right border
                if (config->width.right > 0) {
                    DrawRectangle((int)roundf(boundingBox.x + boundingBox.width - config->width.right), (int)roundf(boundingBox.y + config->cornerRadius.topRight), (int)config->width.right, (int)roundf(boundingBox.height - config->cornerRadius.topRight - config->cornerRadius.bottomRight), CLAY_COLOR_TO_RAYLIB_COLOR(config->color));
                }
                // Top border
                if (config->width.top > 0) {
                    DrawRectangle((int)roundf(boundingBox.x + config->cornerRadius.topLeft), (int)roundf(boundingBox.y), (int)roundf(boundingBox.width - config->cornerRadius.topLeft - config->cornerRadius.topRight), (int)config->width.top, CLAY_COLOR_TO_RAYLIB_COLOR(config->color));
                }
                // Bottom border
                if (config->width.bottom > 0) {
                    DrawRectangle((int)roundf(boundingBox.x + config->cornerRadius.bottomLeft), (int)roundf(boundingBox.y + boundingBox.height - config->width.bottom), (int)roundf(boundingBox.width - config->cornerRadius.bottomLeft - config->cornerRadius.bottomRight), (int)config->width.bottom, CLAY_COLOR_TO_RAYLIB_COLOR(config->color));
                }
                if (config->cornerRadius.topLeft > 0) {
                    DrawRing((Vector2) { roundf(boundingBox.x + config->cornerRadius.topLeft), roundf(boundingBox.y + config->cornerRadius.topLeft) }, roundf(config->cornerRadius.topLeft - config->width.top), config->cornerRadius.topLeft, 180, 270, 10, CLAY_COLOR_TO_RAYLIB_COLOR(config->color));
                }
                if (config->cornerRadius.topRight > 0) {
                    DrawRing((Vector2) { roundf(boundingBox.x + boundingBox.width - config->cornerRadius.topRight), roundf(boundingBox.y + config->cornerRadius.topRight) }, roundf(config->cornerRadius.topRight - config->width.top), config->cornerRadius.topRight, 270, 360, 10, CLAY_COLOR_TO_RAYLIB_COLOR(config->color));
                }
                if (config->cornerRadius.bottomLeft > 0) {
                    DrawRing((Vector2) { roundf(boundingBox.x + config->cornerRadius.bottomLeft), roundf(boundingBox.y + boundingBox.height - config->cornerRadius.bottomLeft) }, roundf(config->cornerRadius.bottomLeft - config->width.bottom), config->cornerRadius.bottomLeft, 90, 180, 10, CLAY_COLOR_TO_RAYLIB_COLOR(config->color));
                }
                if (config->cornerRadius.bottomRight > 0) {
                    DrawRing((Vector2) { roundf(boundingBox.x + boundingBox.width - config->cornerRadius.bottomRight), roundf(boundingBox.y + boundingBox.height - config->cornerRadius.bottomRight) }, roundf(config->cornerRadius.bottomRight - config->width.bottom), config->cornerRadius.bottomRight, 0.1, 90, 10, CLAY_COLOR_TO_RAYLIB_COLOR(config->color));
                }
                break;
            }
            case CLAY_RENDER_COMMAND_TYPE_CUSTOM: {
                Clay_CustomRenderData *config = &renderCommand->renderData.custom;
                CustomLayoutElement *customElement = (CustomLayoutElement *)config->customData;
                if (!customElement) continue;
                switch (customElement->type) {
                    case CUSTOM_LAYOUT_ELEMENT_TYPE_CHANNEL_PANEL: {
                        CustomLayoutElement_ChannelPanel *panel = &customElement->customData.channel_panel;
                        if (panel->app) {
                            Color color = (panel->channel == 0) ? COLOR_CHANNEL_A : COLOR_CHANNEL_B;
                            render_channel_panels(panel->app, panel->channel,
                                                  boundingBox.x, boundingBox.y,
                                                  boundingBox.width, boundingBox.height, color);
                        }
                        break;
                    }
                    case CUSTOM_LAYOUT_ELEMENT_TYPE_VU_METER: {
                        CustomLayoutElement_VUMeter *vu = &customElement->customData.vu_meter;
                        render_vu_meter(boundingBox.x, boundingBox.y,
                                        boundingBox.width, boundingBox.height,
                                        vu->meter, vu->label, vu->is_clipping_pos,
                                        vu->is_clipping_neg, vu->channel_color);
                        break;
                    }
                    case CUSTOM_LAYOUT_ELEMENT_TYPE_CAPTION_MIN:
                    case CUSTOM_LAYOUT_ELEMENT_TYPE_CAPTION_MAX:
                    case CUSTOM_LAYOUT_ELEMENT_TYPE_CAPTION_RESTORE:
                    case CUSTOM_LAYOUT_ELEMENT_TYPE_CAPTION_CLOSE: {
                        // Title bar glyphs (Windows caption style, 10 x 10).
                        const float cx = roundf(boundingBox.x + boundingBox.width * 0.5f);
                        const float cy = roundf(boundingBox.y + boundingBox.height * 0.5f);
                        const float h = 5.0f;
                        const Color col = COLOR_TEXT;
                        if (customElement->type == CUSTOM_LAYOUT_ELEMENT_TYPE_CAPTION_MIN) {
                            DrawLineEx((Vector2){cx - h, cy + 0.5f}, (Vector2){cx + h, cy + 0.5f}, 1.0f, col);
                        } else if (customElement->type == CUSTOM_LAYOUT_ELEMENT_TYPE_CAPTION_MAX) {
                            DrawRectangleLinesEx((Rectangle){cx - h, cy - h, 2 * h, 2 * h}, 1.0f, col);
                        } else if (customElement->type == CUSTOM_LAYOUT_ELEMENT_TYPE_CAPTION_RESTORE) {
                            DrawRectangleLinesEx((Rectangle){cx - h, cy - h + 2, 2 * h - 2, 2 * h - 2}, 1.0f, col);
                            DrawLineEx((Vector2){cx - h + 2, cy - h + 2}, (Vector2){cx - h + 2, cy - h}, 1.0f, col);
                            DrawLineEx((Vector2){cx - h + 2, cy - h + 0.5f}, (Vector2){cx + h, cy - h + 0.5f}, 1.0f, col);
                            DrawLineEx((Vector2){cx + h - 0.5f, cy - h}, (Vector2){cx + h - 0.5f, cy + h - 2}, 1.0f, col);
                            DrawLineEx((Vector2){cx + h - 2, cy + h - 2.5f}, (Vector2){cx + h, cy + h - 2.5f}, 1.0f, col);
                        } else {
                            DrawLineEx((Vector2){cx - h, cy - h}, (Vector2){cx + h, cy + h}, 1.2f, col);
                            DrawLineEx((Vector2){cx - h, cy + h}, (Vector2){cx + h, cy - h}, 1.2f, col);
                        }
                        break;
                    }
                    case CUSTOM_LAYOUT_ELEMENT_TYPE_SETTINGS_ICON: {
                        // Simple gear icon drawn with primitives (no font dependency)
                        float cx = boundingBox.x + boundingBox.width * 0.5f;
                        float cy = boundingBox.y + boundingBox.height * 0.5f;
                        float r_outer = (boundingBox.width < boundingBox.height ? boundingBox.width : boundingBox.height) * 0.45f;
                        float r_inner = r_outer * 0.55f;
                        Color col = COLOR_TEXT;

                        DrawCircleLines((int)roundf(cx), (int)roundf(cy), r_outer, col);
                        DrawCircleLines((int)roundf(cx), (int)roundf(cy), r_inner, col);

                        // 8 teeth/spokes
                        for (int i = 0; i < 8; i++) {
                            float a = (float)i * (PI / 4.0f);
                            float x0 = cx + cosf(a) * r_inner;
                            float y0 = cy + sinf(a) * r_inner;
                            float x1 = cx + cosf(a) * r_outer;
                            float y1 = cy + sinf(a) * r_outer;
                            DrawLineEx((Vector2){x0, y0}, (Vector2){x1, y1}, 2.0f, col);
                        }
                        break;
                    }
                    case CUSTOM_LAYOUT_ELEMENT_TYPE_CLOCK_ICON: {
                        // Simple clock icon drawn with primitives (no font dependency)
                        float cx = boundingBox.x + boundingBox.width * 0.5f;
                        float cy = boundingBox.y + boundingBox.height * 0.5f;
                        float radius = (boundingBox.width < boundingBox.height ? boundingBox.width : boundingBox.height) * 0.45f;
                        Color col = COLOR_TEXT;

                        DrawCircleLines((int)roundf(cx), (int)roundf(cy), radius, col);
                        DrawCircle((int)roundf(cx), (int)roundf(cy), 1.8f, col);

                        // Hour hand (roughly 10 o'clock)
                        DrawLineEx((Vector2){cx, cy},
                                   (Vector2){cx - radius * 0.40f, cy - radius * 0.20f},
                                   2.2f, col);

                        // Minute hand (roughly 2 o'clock)
                        DrawLineEx((Vector2){cx, cy},
                                   (Vector2){cx + radius * 0.48f, cy - radius * 0.48f},
                                   2.0f, col);
                        break;
                    }
                    case CUSTOM_LAYOUT_ELEMENT_TYPE_LOOP_ICON: {
                        // Repeat glyph (playback loop toggle; harrypm
                        // 2026-11-19 "fix the loop icon": the old ring
                        // read as an "O" at 12-20 px). A rounded rectangle
                        // opened at the top-right and bottom-left corners:
                        // the top run ends in a right-pointing head, the
                        // bottom run in a left-pointing head.
                        float s = (boundingBox.width < boundingBox.height ? boundingBox.width : boundingBox.height);
                        float cx = boundingBox.x + boundingBox.width * 0.5f;
                        float cy = boundingBox.y + boundingBox.height * 0.5f;
                        float t = fmaxf(1.6f, s * 0.14f);          // stroke
                        float hw = s * 0.44f, hh = s * 0.27f;      // half box (centre line)
                        float L = cx - hw, R = cx + hw, T = cy - hh, B = cy + hh;
                        float r = fminf(hh * 0.9f, s * 0.20f);     // corner radius
                        float ah = fmaxf(2.5f, s * 0.24f);         // head length
                        float aw = fmaxf(2.2f, s * 0.22f);         // head half height
                        Color col = COLOR_TEXT;
                        // Top-left corner + left side up from mid; top run.
                        DrawRing((Vector2){L + r, T + r}, r - t * 0.5f, r + t * 0.5f, 180.0f, 270.0f, 12, col);
                        DrawLineEx((Vector2){L, cy + hh * 0.15f}, (Vector2){L, T + r}, t, col);
                        float top_tip = R - r * 0.2f;
                        DrawLineEx((Vector2){L + r, T}, (Vector2){top_tip - ah + 0.5f, T}, t, col);
                        // Bottom-right corner + right side down from mid; bottom run.
                        DrawRing((Vector2){R - r, B - r}, r - t * 0.5f, r + t * 0.5f, 0.0f, 90.0f, 12, col);
                        DrawLineEx((Vector2){R, cy - hh * 0.15f}, (Vector2){R, B - r}, t, col);
                        float bot_tip = L + r * 0.2f;
                        DrawLineEx((Vector2){R - r, B}, (Vector2){bot_tip + ah - 0.5f, B}, t, col);
                        // Heads. Counter-clockwise on screen (negative
                        // screen-space cross, as the dropdown arrows):
                        // the other order can be backface-culled.
                        DrawTriangle((Vector2){top_tip, T}, (Vector2){top_tip - ah, T - aw},
                                     (Vector2){top_tip - ah, T + aw}, col);
                        DrawTriangle((Vector2){bot_tip, B}, (Vector2){bot_tip + ah, B + aw},
                                     (Vector2){bot_tip + ah, B - aw}, col);
                        break;
                    }
                    case CUSTOM_LAYOUT_ELEMENT_TYPE_CUT_MARKER_ICON: {
                        // Cut markers glyph: [ | ] - a playhead between an
                        // IN bracket and an OUT bracket, each tinted once set.
                        CustomLayoutElement_CutMarkerIcon *ci = &customElement->customData.cut_marker_icon;
                        float s = (boundingBox.width < boundingBox.height ? boundingBox.width : boundingBox.height);
                        float cx = boundingBox.x + boundingBox.width * 0.5f;
                        float cy = boundingBox.y + boundingBox.height * 0.5f;
                        float t = fmaxf(1.6f, s * 0.14f);
                        float T = cy - s * 0.44f, B = cy + s * 0.44f;
                        float L = cx - s * 0.44f, R = cx + s * 0.44f;
                        float serif = s * 0.24f;
                        Color in_col = ci->has_in ? COLOR_CUT_IN : COLOR_TEXT;
                        Color out_col = ci->has_out ? COLOR_CUT_OUT : COLOR_TEXT;
                        DrawRectangleRec((Rectangle){L, T, t, B - T}, in_col);
                        DrawRectangleRec((Rectangle){L, T, serif + t, t}, in_col);
                        DrawRectangleRec((Rectangle){L, B - t, serif + t, t}, in_col);
                        DrawRectangleRec((Rectangle){R - t, T, t, B - T}, out_col);
                        DrawRectangleRec((Rectangle){R - t - serif, T, serif + t, t}, out_col);
                        DrawRectangleRec((Rectangle){R - t - serif, B - t, serif + t, t}, out_col);
                        // Playhead: thin line with a down-pointing head
                        // (counter-clockwise on screen, see the loop icon).
                        float ph = fmaxf(1.0f, t * 0.6f);
                        DrawRectangleRec((Rectangle){cx - ph * 0.5f, T + s * 0.16f, ph, B - T - s * 0.16f}, COLOR_TEXT);
                        float hw = s * 0.17f;
                        DrawTriangle((Vector2){cx, T + s * 0.30f}, (Vector2){cx + hw, T},
                                     (Vector2){cx - hw, T}, COLOR_TEXT);
                        break;
                    }
                    case CUSTOM_LAYOUT_ELEMENT_TYPE_LINK_ICON: {
                        // Two interlocked chain links (stop callout: this
                        // recording follows other apps' stops). Each link
                        // is a pill outline: two half rings joined by two
                        // runs; they overlap in the middle.
                        CustomLayoutElement_LinkIcon *li = &customElement->customData.link_icon;
                        float s = (boundingBox.width < boundingBox.height ? boundingBox.width : boundingBox.height);
                        float cx = boundingBox.x + boundingBox.width * 0.5f;
                        float cy = boundingBox.y + boundingBox.height * 0.5f;
                        float t = fmaxf(1.5f, s * 0.12f);           // stroke
                        float r = s * 0.17f;                         // end radius (centre line)
                        float run = s * 0.16f;                       // straight part
                        float off = s * 0.15f;                       // each link's shift from centre
                        Color col = li->color;
                        for (int k = -1; k <= 1; k += 2) {
                            float lx = cx + (float)k * off;
                            float l = lx - run * 0.5f, rr = lx + run * 0.5f;
                            DrawRing((Vector2){l, cy}, r - t * 0.5f, r + t * 0.5f, 90.0f, 270.0f, 12, col);
                            DrawRing((Vector2){rr, cy}, r - t * 0.5f, r + t * 0.5f, -90.0f, 90.0f, 12, col);
                            DrawLineEx((Vector2){l, cy - r}, (Vector2){rr, cy - r}, t, col);
                            DrawLineEx((Vector2){l, cy + r}, (Vector2){rr, cy + r}, t, col);
                        }
                        break;
                    }
                    case CUSTOM_LAYOUT_ELEMENT_TYPE_STEP_ARROW_ICON: {
                        // Filled up / down triangle for the CXADC DC: and
                        // Gain: step buttons (harrypm 2026-12-15: replaces
                        // the "\/" "/\" text). Counter-clockwise on screen,
                        // as the play glyph: the other order is culled.
                        CustomLayoutElement_StepArrowIcon *si = &customElement->customData.step_arrow_icon;
                        float cx = boundingBox.x + boundingBox.width * 0.5f;
                        float cy = boundingBox.y + boundingBox.height * 0.5f;
                        float s = (boundingBox.width < boundingBox.height ? boundingBox.width : boundingBox.height);
                        float hw = s * 0.50f, hh = s * 0.30f;
                        Color col = si->color;
                        if (si->up) {
                            DrawTriangle((Vector2){cx, cy - hh}, (Vector2){cx - hw, cy + hh},
                                         (Vector2){cx + hw, cy + hh}, col);
                        } else {
                            DrawTriangle((Vector2){cx, cy + hh}, (Vector2){cx + hw, cy - hh},
                                         (Vector2){cx - hw, cy - hh}, col);
                        }
                        break;
                    }
                    case CUSTOM_LAYOUT_ELEMENT_TYPE_PLAY_ICON: {
                        // Filled right-pointing triangle (transport play).
                        float cx = boundingBox.x + boundingBox.width * 0.5f;
                        float cy = boundingBox.y + boundingBox.height * 0.5f;
                        float s = (boundingBox.width < boundingBox.height ? boundingBox.width : boundingBox.height);
                        float half_h = s * 0.46f;
                        float base_w = s * 0.90f;
                        // Optical centering: nudge right so the triangle's
                        // visual mass sits centered like the other glyphs.
                        Vector2 tip = { cx + base_w * 0.54f, cy };
                        Vector2 top = { cx - base_w * 0.46f, cy - half_h };
                        Vector2 bot = { cx - base_w * 0.46f, cy + half_h };
                        // Winding matches the dropdown arrows (negative
                        // screen-space cross): the opposite order rendered as
                        // nothing on this pipeline (user report 2026-11-03:
                        // the play glyph never showed).
                        DrawTriangle(tip, top, bot, COLOR_TEXT);
                        break;
                    }
                    case CUSTOM_LAYOUT_ELEMENT_TYPE_PAUSE_ICON: {
                        // Two filled vertical bars (transport pause).
                        float cx = boundingBox.x + boundingBox.width * 0.5f;
                        float cy = boundingBox.y + boundingBox.height * 0.5f;
                        float s = (boundingBox.width < boundingBox.height ? boundingBox.width : boundingBox.height);
                        float bar_h = s * 0.92f;
                        float bar_w = s * 0.26f;
                        float bar_gap = s * 0.24f;
                        float y0 = cy - bar_h * 0.5f;
                        DrawRectangle((int)roundf(cx - bar_w - bar_gap * 0.5f), (int)roundf(y0),
                                      (int)roundf(bar_w), (int)roundf(bar_h), COLOR_TEXT);
                        DrawRectangle((int)roundf(cx + bar_gap * 0.5f), (int)roundf(y0),
                                      (int)roundf(bar_w), (int)roundf(bar_h), COLOR_TEXT);
                        break;
                    }
                    case CUSTOM_LAYOUT_ELEMENT_TYPE_VERSION_ICON: {
                        // Fixed left-side "i" info badge with a capture-state accent ring.
                        // Font-free (primitives only) so layout width is constant on every platform.
                        CustomLayoutElement_VersionIcon *vi = &customElement->customData.version_icon;
                        float cx = boundingBox.x + boundingBox.width * 0.5f;
                        float cy = boundingBox.y + boundingBox.height * 0.5f;
                        float r = (boundingBox.width < boundingBox.height ? boundingBox.width : boundingBox.height) * 0.5f;

                        // State accent color (current MISRC capture info)
                        Color accent;
                        switch (vi->state) {
                            case GUI_VERSION_ICON_RECORDING:  accent = COLOR_CLIP_RED;    break;
                            case GUI_VERSION_ICON_CAPTURING:  accent = COLOR_SYNC_GREEN;  break;
                            case GUI_VERSION_ICON_IDLE:
                            default:                          accent = COLOR_TEXT_DIM;    break;
                        }

                        // Badge background (subtle, slightly darker than toolbar) + state accent ring
                        DrawCircle((int)roundf(cx), (int)roundf(cy), r * 0.94f, (Color){ 35, 35, 42, 255 });
                        DrawCircleLines((int)roundf(cx), (int)roundf(cy), r * 0.94f, accent);

                        // "i" glyph in text color: dot above + rounded stem below
                        Color glyph = COLOR_TEXT;
                        float dot_r = r * 0.15f;
                        float dot_cy = cy - r * 0.30f;
                        DrawCircle((int)roundf(cx), (int)roundf(dot_cy), dot_r, glyph);

                        float stem_top = cy - r * 0.05f;
                        float stem_bot = cy + r * 0.34f;
                        float stem_w = r * 0.28f;
                        DrawLineEx((Vector2){cx, stem_top}, (Vector2){cx, stem_bot}, stem_w, glyph);
                        // Round the stem ends so it reads as a clean "i"
                        DrawCircle((int)roundf(cx), (int)roundf(stem_top), stem_w * 0.5f, glyph);
                        DrawCircle((int)roundf(cx), (int)roundf(stem_bot), stem_w * 0.5f, glyph);
                        break;
                    }
                    case CUSTOM_LAYOUT_ELEMENT_TYPE_SCROLL_ICON: {
                        // Compact white line-only scroll icon aligned with toolbar icon style.
                        float cx = boundingBox.x + boundingBox.width * 0.5f;
                        float cy = boundingBox.y + boundingBox.height * 0.5f;
                        float s = (boundingBox.width < boundingBox.height ? boundingBox.width : boundingBox.height);
                        Color glyph = COLOR_TEXT;
                        float body_w = s * 0.56f;
                        float body_h = s * 0.66f;
                        float body_x = cx - body_w * 0.5f;
                        float body_y = cy - body_h * 0.50f;
                        float body_r = s * 0.085f;
                        float stroke = 1.8f;
                        float left = body_x;
                        float right = body_x + body_w;
                        float top = body_y;
                        float bottom = body_y + body_h;

                        // Outer parchment contour
                        DrawLineEx((Vector2){left + body_r, top}, (Vector2){right - body_r, top}, stroke, glyph);
                        DrawLineEx((Vector2){left, top + body_r}, (Vector2){left, bottom - body_r}, stroke, glyph);
                        DrawLineEx((Vector2){left + body_r, bottom}, (Vector2){right - body_r, bottom}, stroke, glyph);
                        DrawLineEx((Vector2){right, top + body_r}, (Vector2){right, bottom - body_r}, stroke, glyph);

                        // Parchment rolled corners
                        float curl_r = s * 0.07f;
                        DrawCircleLines((int)roundf(right - body_r * 0.9f), (int)roundf(top + body_r * 0.9f), curl_r, glyph);
                        DrawCircleLines((int)roundf(left + body_r * 0.9f), (int)roundf(bottom - body_r * 0.9f), curl_r, glyph);

                        // Internal text lines
                        float line_l = body_x + body_w * 0.24f;
                        float line_r = body_x + body_w * 0.76f;
                        DrawLineEx((Vector2){line_l, body_y + body_h * 0.44f}, (Vector2){line_r, body_y + body_h * 0.44f}, 1.3f, glyph);
                        DrawLineEx((Vector2){line_l, body_y + body_h * 0.60f}, (Vector2){line_r, body_y + body_h * 0.60f}, 1.3f, glyph);
                        break;
                    }
                    default: break;
                }
                break;
            }
            default: {
                printf("Error: unhandled render command.");
                exit(1);
            }
        }
    }

    rlDrawRenderBatchActive();
    rlSetMatrixModelview(outer_modelview);
}
