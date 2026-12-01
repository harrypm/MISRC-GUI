/*
 * MISRC GUI - app-drawn title bar: platform-independent decisions
 *
 * The Windows caption (gui_win32_modal.c + gui_ui.c "TitleBar") keeps two
 * decisions here so they are unit-tested without a window
 * (test/gui_caption_logic_test.c):
 *
 *  - gui_caption_click_step: min / max / close fire on RELEASE over the
 *    button that was pressed, like system caption buttons. Firing on the
 *    press was the v1.2.8 bug (harrypm 2026-12-01: "minimise/expand/close
 *    buttons at the top bar are broken"): the WM_SYSCOMMAND posted on the
 *    press arrived while the window still held mouse capture from the
 *    button-down and Windows dropped it, so nothing happened.
 *
 *  - gui_caption_hit: WM_NCHITTEST mapping for the client area once the
 *    system caption is removed: the drawn strip drags (caption), the
 *    buttons stay client, the top edge resizes (not while maximised).
 */

#ifndef GUI_CAPTION_LOGIC_H
#define GUI_CAPTION_LOGIC_H

#include <stdbool.h>

enum {
    GUI_CAPTION_BUTTON_NONE = -1,
    GUI_CAPTION_BUTTON_MIN = 0,
    GUI_CAPTION_BUTTON_MAX = 1,      // maximise, or restore when maximised
    GUI_CAPTION_BUTTON_CLOSE = 2
};

typedef struct {
    int armed;   // button pressed and not yet released, or NONE
} gui_caption_click_t;

#define GUI_CAPTION_CLICK_INIT { GUI_CAPTION_BUTTON_NONE }

// One frame of input. pressed / released: the left button's edges this
// frame (both may be true for a fast click). over: the caption button under
// the pointer (NONE when not over one). Returns the button to act on, or
// NONE. A press arms the button under it; the release fires it only when
// the pointer is still over that same button (dragging off cancels).
static inline int gui_caption_click_step(gui_caption_click_t *s, bool pressed,
                                         bool released, int over)
{
    if (pressed) s->armed = over;
    if (released) {
        const int armed = s->armed;
        s->armed = GUI_CAPTION_BUTTON_NONE;
        if (armed != GUI_CAPTION_BUTTON_NONE && armed == over) return armed;
    }
    return GUI_CAPTION_BUTTON_NONE;
}

typedef enum {
    GUI_CAPTION_HIT_DEFAULT = 0,   // keep the system answer (side / bottom resize borders)
    GUI_CAPTION_HIT_CLIENT,
    GUI_CAPTION_HIT_CAPTION,
    GUI_CAPTION_HIT_TOP,
    GUI_CAPTION_HIT_TOPLEFT,
    GUI_CAPTION_HIT_TOPRIGHT
} gui_caption_hit_t;

// x, y: client pixels. system_is_client: the system hit test said client
// (anything else, e.g. a side or bottom resize border, is kept). border:
// resize band in pixels. caption_h: drawn strip height; buttons_x0: first
// caption button's x (both from the last layout).
static inline gui_caption_hit_t gui_caption_hit(bool system_is_client, int x, int y,
                                                int client_w, int border, bool zoomed,
                                                int caption_h, int buttons_x0)
{
    if (!system_is_client) return GUI_CAPTION_HIT_DEFAULT;
    if (!zoomed && y < border) {
        if (x < border * 2) return GUI_CAPTION_HIT_TOPLEFT;
        if (x >= client_w - border * 2) return GUI_CAPTION_HIT_TOPRIGHT;
        return GUI_CAPTION_HIT_TOP;
    }
    if (y < caption_h && x < buttons_x0) return GUI_CAPTION_HIT_CAPTION;
    return GUI_CAPTION_HIT_CLIENT;
}

#endif // GUI_CAPTION_LOGIC_H
