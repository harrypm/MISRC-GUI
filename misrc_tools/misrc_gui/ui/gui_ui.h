#ifndef GUI_UI_H
#define GUI_UI_H

#include "../core/gui_app.h"
#include "clay.h"
#include "gui_ui_scale.h"

// UI colors
#define COLOR_BG              (Color){ 30, 30, 35, 255 }
#define COLOR_PANEL_BG        (Color){ 40, 40, 48, 255 }
#define COLOR_TOOLBAR_BG      (Color){ 50, 50, 58, 255 }
#define COLOR_BUTTON          (Color){ 65, 65, 75, 255 }
#define COLOR_BUTTON_HOVER    (Color){ 80, 80, 92, 255 }
#define COLOR_BUTTON_ACTIVE   (Color){ 95, 95, 110, 255 }
#define COLOR_TEXT            (Color){ 220, 220, 230, 255 }
#define COLOR_TEXT_DIM        (Color){ 140, 140, 155, 255 }
#define COLOR_CHANNEL_A       (Color){ 80, 220, 100, 255 }
#define COLOR_CHANNEL_B       (Color){ 220, 200, 80, 255 }
#define COLOR_SYNC_GREEN      (Color){ 50, 200, 80, 255 }
#define COLOR_SYNC_RED        (Color){ 200, 60, 60, 255 }
// Playback cut markers (FLAC-Chop IN / OUT): scrub bar, Spectro, marker icon.
#define COLOR_CUT_IN          (Color){ 90, 230, 130, 255 }
#define COLOR_CUT_OUT         (Color){ 240, 80, 80, 255 }
#define COLOR_CLIP_RED        (Color){ 255, 50, 50, 255 }
#define COLOR_GRID            (Color){ 90, 90, 110, 130 }
#define COLOR_GRID_MAJOR      (Color){ 130, 130, 160, 180 }
#define COLOR_METER_BG        (Color){ 25, 25, 30, 255 }
#define COLOR_METER_GREEN     (Color){ 0, 255, 0, 255 }
#define COLOR_METER_YELLOW    (Color){ 255, 230, 0, 255 }
#define COLOR_METER_RED       (Color){ 255, 0, 0, 255 }

// Font sizes - adjust these to change all UI text sizes
#define FONT_SIZE_TITLE        26    // Main title "MISRC Capture"
#define FONT_SIZE_HEADING      20    // Section headings like "Statistics"
#define FONT_SIZE_NORMAL       18    // Normal UI text, buttons, labels
#define FONT_SIZE_DROPDOWN     18    // Dropdown menu headers
#define FONT_SIZE_DROPDOWN_OPT 16   // Dropdown menu option items
#define FONT_SIZE_STATUS       18    // Status bar text
#define FONT_SIZE_OSC_LABEL    20    // Oscilloscope channel labels "CH A", "CH B"
#define FONT_SIZE_OSC_SCALE    16    // Oscilloscope scale ticks "+1", "0", "-1"
#define FONT_SIZE_OSC_DIV      18    // Oscilloscope division labels "1ms/div", "1kHz/div"
#define FONT_SIZE_OSC_MSG      26    // Oscilloscope messages like "No Signal"
#define FONT_SIZE_VU_SCALE     16    // VU meter scale ticks
#define FONT_SIZE_VU_CLIP      14    // VU meter clip indicators "+CLIP", "-CLIP"
#define FONT_SIZE_STATS_LABEL  18    // Per-channel stats panel channel label
#define FONT_SIZE_STATS        16    // Per-channel stats panel text

// UI Layout functions
void gui_render_layout(gui_app_t *app);
void gui_handle_interactions(gui_app_t *app);

// True while the pointer is over a CXADC sidebar DC:/Gain: row the wheel
// steps: main() then keeps the wheel from also scrolling the sidebar.
bool gui_ui_cxadc_wheel_hover(const gui_app_t *app);
// Reconcile mode/device constraints immediately after device selection changes.
void gui_ui_sync_capture_mode_state(gui_app_t *app);
// True while a text field / editor window owns the keyboard.
bool gui_ui_keyboard_captured(void);

// Playback cut markers (FLAC-Chop IN / OUT; marker button beside Play/Loop,
// I / O keys, --markers). Sets the status line; false when the channel has
// no running playback file or the action had nothing to act on.
typedef enum {
    GUI_CUT_ACTION_SET_IN,
    GUI_CUT_ACTION_SET_OUT,
    GUI_CUT_ACTION_GOTO_IN,
    GUI_CUT_ACTION_GOTO_OUT,
    GUI_CUT_ACTION_CLEAR,
    GUI_CUT_ACTION_COPY_COMMAND,
    GUI_CUT_ACTION_COUNT
} gui_cut_action_t;
bool gui_ui_cut_marker_action(gui_app_t *app, int channel, gui_cut_action_t action);
// --markers <a|b>:...,menu=open - open that channel's marker menu.
void gui_ui_open_cut_marker_menu(int channel);
void gui_ui_net_mode_apply(gui_app_t *app, int mode);
void gui_ui_sync_android_keyboard_state(void);

// Application-controlled UI zoom. Layout and pointer coordinates remain in
// logical units while the renderer scales them into the window framebuffer.
void gui_ui_set_scale_percent(int percent);
float gui_ui_get_scale_factor(void);
// Windows app-drawn title bar: title text + icon, and (after Clay_EndLayout)
// publishing the drawn strip to the window hit test (gui_win32_modal.c).
void gui_ui_set_window_caption(const char *title, Texture2D icon);
void gui_ui_publish_caption_layout(void);
// MISRC_DEBUG_CAPTION_CLICK=<min|max|close>@<s>: one simulated title-bar
// button press (begin before the pointer update, end after interactions).
void gui_ui_debug_caption_click_begin(void);
void gui_ui_debug_caption_click_end(void);
// Physical framebuffer pixels per logical UI unit. This includes both the
// application zoom and any OS backing scale such as macOS Retina.
Vector2 gui_ui_get_render_scale(void);
void gui_ui_show_scale_hud(int percent);
int gui_ui_get_layout_width(void);
int gui_ui_get_layout_height(void);
Vector2 gui_ui_get_mouse_position(void);
// Pop-out windows: substitute that window's mouse (logical) while active.
void gui_ui_set_mouse_override(bool active, Vector2 logical_pos);
// Pop-out windows: that window's buttons (bit = raylib MouseButton) while
// the override is active. Panels read buttons through these, not raylib.
void gui_ui_set_mouse_override_buttons(unsigned down_mask, unsigned pressed_mask);
void gui_ui_set_mouse_override_released(unsigned released_mask);
bool gui_ui_mouse_button_released(int button);
bool gui_ui_mouse_button_pressed(int button);
bool gui_ui_mouse_button_down(int button);

// Check if UI consumed the current frame's click (prevents click-through to oscilloscope)
bool gui_ui_click_consumed(void);

// Text measurement function (from clay_renderer_raylib.c)
Clay_Dimensions Raylib_MeasureText(Clay_StringSlice text, Clay_TextElementConfig *config, void *userData);

// Raylib render function (from clay_renderer_raylib.c)
void Clay_Raylib_Render(Clay_RenderCommandArray renderCommands, Font* fonts);

#endif // GUI_UI_H
