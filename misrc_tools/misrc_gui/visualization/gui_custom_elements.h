/*
 * MISRC GUI - Custom Clay Element Types
 *
 * Shared definitions for custom Clay rendering elements.
 * Used by both gui_ui.c (element creation) and clay_renderer_raylib.c (rendering).
 */

#ifndef GUI_CUSTOM_ELEMENTS_H
#define GUI_CUSTOM_ELEMENTS_H

#include <stdbool.h>
#include "raylib.h"

// Forward declarations
typedef struct gui_app gui_app_t;
typedef struct vu_meter_state vu_meter_state_t;

//-----------------------------------------------------------------------------
// Custom Element Types
//-----------------------------------------------------------------------------

typedef enum {
    CUSTOM_LAYOUT_ELEMENT_TYPE_CHANNEL_PANEL,  // Channel panel area (waveform, FFT, histogram, etc.)
    CUSTOM_LAYOUT_ELEMENT_TYPE_VU_METER,
    CUSTOM_LAYOUT_ELEMENT_TYPE_SETTINGS_ICON,
    CUSTOM_LAYOUT_ELEMENT_TYPE_CLOCK_ICON,
    CUSTOM_LAYOUT_ELEMENT_TYPE_LOOP_ICON,
    CUSTOM_LAYOUT_ELEMENT_TYPE_PLAY_ICON,       // Transport play glyph (filled triangle)
    CUSTOM_LAYOUT_ELEMENT_TYPE_PAUSE_ICON,      // Transport pause glyph (two bars)
    CUSTOM_LAYOUT_ELEMENT_TYPE_CUT_MARKER_ICON, // Cut markers glyph ([ | ], IN / OUT tinted when set)
    CUSTOM_LAYOUT_ELEMENT_TYPE_VERSION_ICON,    // Fixed left-side badge showing MISRC capture state
    CUSTOM_LAYOUT_ELEMENT_TYPE_SCROLL_ICON,     // Metadata page icon
    CUSTOM_LAYOUT_ELEMENT_TYPE_CAPTION_MIN,     // App-drawn title bar: minimise
    CUSTOM_LAYOUT_ELEMENT_TYPE_CAPTION_MAX,     //   maximise
    CUSTOM_LAYOUT_ELEMENT_TYPE_CAPTION_RESTORE, //   restore (window maximised)
    CUSTOM_LAYOUT_ELEMENT_TYPE_CAPTION_CLOSE,   //   close
    CUSTOM_LAYOUT_ELEMENT_TYPE_STEP_ARROW_ICON, // Step button glyph: filled up / down triangle (CXADC DC, Gain)
    CUSTOM_LAYOUT_ELEMENT_TYPE_LINK_ICON        // Stop callout glyph: two chain links (Follow external stop)
} CustomLayoutElementType;

//-----------------------------------------------------------------------------
// Custom Element Data Structures
//-----------------------------------------------------------------------------

typedef struct {
    gui_app_t *app;
    int channel;  // 0 = A, 1 = B
} CustomLayoutElement_ChannelPanel;

typedef struct {
    vu_meter_state_t *meter;
    const char *label;
    bool is_clipping_pos;
    bool is_clipping_neg;
    Color channel_color;
} CustomLayoutElement_VUMeter;

// Capture state conveyed by the version/status badge color.
typedef enum {
    GUI_VERSION_ICON_IDLE,      // not capturing (dim)
    GUI_VERSION_ICON_CAPTURING, // live capture, not recording (green)
    GUI_VERSION_ICON_RECORDING  // recording to disk (red)
} gui_version_icon_state_t;

typedef struct {
    gui_version_icon_state_t state;
} CustomLayoutElement_VersionIcon;

typedef struct {
    bool has_in, has_out;   // tint the [ / ] in the IN / OUT colours
} CustomLayoutElement_CutMarkerIcon;

typedef struct {
    bool up;      // points up (increase) or down (decrease)
    Color color;  // the button's text colour (dimmed when disabled)
} CustomLayoutElement_StepArrowIcon;

typedef struct {
    Color color;  // the toggle's text colour
} CustomLayoutElement_LinkIcon;

typedef struct {
    CustomLayoutElementType type;
    union {
        CustomLayoutElement_ChannelPanel channel_panel;
        CustomLayoutElement_VUMeter vu_meter;
        CustomLayoutElement_VersionIcon version_icon;
        CustomLayoutElement_CutMarkerIcon cut_marker_icon;
        CustomLayoutElement_StepArrowIcon step_arrow_icon;
        CustomLayoutElement_LinkIcon link_icon;
    } customData;
} CustomLayoutElement;

#endif // GUI_CUSTOM_ELEMENTS_H
