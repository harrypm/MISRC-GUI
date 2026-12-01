/*
 * gui_caption_logic_test - app-drawn title bar decisions (gui_caption_logic.h)
 *
 * Regression for v1.2.8 (harrypm 2026-12-01: "minimise/expand/close buttons
 * at the top bar are broken"): the buttons acted on the PRESS, and Windows
 * dropped the posted WM_SYSCOMMAND while the button-down still held mouse
 * capture. They must act on the RELEASE over the pressed button. Also pins
 * the WM_NCHITTEST mapping (strip drags, buttons stay client, top edge
 * resizes unless maximised, side / bottom borders keep the system answer).
 */

#include <stdio.h>
#include "../misrc_gui/core/gui_caption_logic.h"

static int failures;

#define CHECK(cond, ...) do { \
    if (!(cond)) { fprintf(stderr, "FAIL: "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); failures++; } \
} while (0)

enum { NONE = GUI_CAPTION_BUTTON_NONE, MIN = GUI_CAPTION_BUTTON_MIN,
       MAX = GUI_CAPTION_BUTTON_MAX, CLOSE = GUI_CAPTION_BUTTON_CLOSE };

static void test_click(void)
{
    // The press alone never acts (the v1.2.8 bug acted here).
    for (int b = MIN; b <= CLOSE; b++) {
        gui_caption_click_t s = GUI_CAPTION_CLICK_INIT;
        CHECK(gui_caption_click_step(&s, true, false, b) == NONE, "press on %d must not act", b);
        CHECK(gui_caption_click_step(&s, false, false, b) == NONE, "holding %d must not act", b);
        CHECK(gui_caption_click_step(&s, false, true, b) == b, "release on %d must act", b);
        CHECK(gui_caption_click_step(&s, false, true, b) == NONE, "second release on %d must not act again", b);
    }
    // Press and release in one frame (fast click) acts once.
    {
        gui_caption_click_t s = GUI_CAPTION_CLICK_INIT;
        CHECK(gui_caption_click_step(&s, true, true, MAX) == MAX, "same-frame click on max must act");
    }
    // Dragging off the button before releasing cancels.
    {
        gui_caption_click_t s = GUI_CAPTION_CLICK_INIT;
        (void)gui_caption_click_step(&s, true, false, CLOSE);
        CHECK(gui_caption_click_step(&s, false, true, NONE) == NONE, "release off the button must cancel");
    }
    // Pressing one button and releasing on another does nothing.
    {
        gui_caption_click_t s = GUI_CAPTION_CLICK_INIT;
        (void)gui_caption_click_step(&s, true, false, MIN);
        CHECK(gui_caption_click_step(&s, false, true, CLOSE) == NONE, "min -> close release must not act");
    }
    // A press elsewhere, released over a button, does nothing.
    {
        gui_caption_click_t s = GUI_CAPTION_CLICK_INIT;
        (void)gui_caption_click_step(&s, true, false, NONE);
        CHECK(gui_caption_click_step(&s, false, true, MAX) == NONE, "release-only over max must not act");
    }
    // A release with no press (e.g. the press went to the system) does nothing.
    {
        gui_caption_click_t s = GUI_CAPTION_CLICK_INIT;
        CHECK(gui_caption_click_step(&s, false, true, CLOSE) == NONE, "unpressed release must not act");
    }
}

static void test_hit(void)
{
    // 1425 px wide client, 8 px resize band, 30 px strip, buttons from x 1287.
    const int w = 1425, border = 8, cap = 30, bx = 1287;
    CHECK(gui_caption_hit(true, 1402, 15, w, border, false, cap, bx) == GUI_CAPTION_HIT_CLIENT, "close button must be client");
    CHECK(gui_caption_hit(true, 1356, 15, w, border, false, cap, bx) == GUI_CAPTION_HIT_CLIENT, "max button must be client");
    CHECK(gui_caption_hit(true, 1310, 15, w, border, false, cap, bx) == GUI_CAPTION_HIT_CLIENT, "min button must be client");
    CHECK(gui_caption_hit(true, 400, 15, w, border, false, cap, bx) == GUI_CAPTION_HIT_CAPTION, "title strip must drag");
    CHECK(gui_caption_hit(true, 400, 60, w, border, false, cap, bx) == GUI_CAPTION_HIT_CLIENT, "toolbar must be client");
    CHECK(gui_caption_hit(true, 400, 3, w, border, false, cap, bx) == GUI_CAPTION_HIT_TOP, "top edge must resize");
    CHECK(gui_caption_hit(true, 5, 3, w, border, false, cap, bx) == GUI_CAPTION_HIT_TOPLEFT, "top-left corner");
    CHECK(gui_caption_hit(true, w - 5, 3, w, border, false, cap, bx) == GUI_CAPTION_HIT_TOPRIGHT, "top-right corner");
    // Maximised: no top resize band; the strip still drags, buttons still client.
    CHECK(gui_caption_hit(true, 400, 3, w, border, true, cap, bx) == GUI_CAPTION_HIT_CAPTION, "maximised top must drag, not resize");
    CHECK(gui_caption_hit(true, w - 5, 3, w, border, true, cap, bx) == GUI_CAPTION_HIT_CLIENT, "maximised close corner must be client");
    // Side / bottom borders keep the system answer.
    CHECK(gui_caption_hit(false, 0, 300, w, border, false, cap, bx) == GUI_CAPTION_HIT_DEFAULT, "side border must keep the system hit");
    // No strip drawn (layout not published): plain client.
    CHECK(gui_caption_hit(true, 400, 15, w, border, false, 0, 0) == GUI_CAPTION_HIT_CLIENT, "no strip -> client");
}

int main(void)
{
    test_click();
    test_hit();
    if (failures) {
        fprintf(stderr, "gui_caption_logic: %d failure(s)\n", failures);
        return 1;
    }
    printf("gui_caption_logic: all checks passed\n");
    return 0;
}
