/*
 * MISRC GUI - Windows modal move/size loop render driver (interface)
 */

#ifndef GUI_WIN32_MODAL_H
#define GUI_WIN32_MODAL_H

#include <stdbool.h>
#include <stddef.h>

#if defined(_WIN32) || defined(_WIN64)

// Keep the window rendering while the user moves/resizes it. The Windows
// modal move/size loop inside DefWindowProc blocks raylib's event poll for
// the whole drag; this driver subclasses the window proc and calls the
// registered frame callback from a WM_TIMER inside the loop (render thread).
// See gui_win32_modal.c for the full mechanics + the rules the frame
// callback must obey (render only; never poll events).

// Subclass the current raylib (GLFW) window proc. Call once after
// InitWindow(). Returns false only when the window handle is unavailable.
bool gui_win32_modal_install(void);

// Register the render-only frame callback driven during the modal loop
// (called on the render thread, inside the loop; must not poll events).
void gui_win32_modal_set_frame(void (*frame)(void *ctx), void *ctx);

// Kill the timer and restore the original window proc. Call before
// CloseWindow().
void gui_win32_modal_shutdown(void);

// Drag-to-top snap intents, classified by how long the drag dwelled at
// the monitor's top edge (user request 2026-11-03). The wndproc only
// QUEUES these; the main loop consumes them after the event poll (acting
// on the window inside the wndproc would re-enter GLFW's window code).
//
// Take (consume) a pending quick-throw request: true when the window was
// thrown at the top edge and released quickly since the last call. The
// main loop answers with MaximizeWindow() - a normal maximized window,
// NOT borderless - which also overrides any Win11 snap-layout arrangement
// a fast gesture may have landed in.
bool gui_win32_modal_take_maximize_request(void);

// Take (consume) a pending hold request: true when the window was HELD at
// the top edge (>= 400 ms) before release. The main loop answers with
// gui_win32_modal_apply_top_half().
bool gui_win32_modal_take_top_half_request(void);

// Snap the window to the TOP HALF of its current monitor's work area
// (restoring it first if the native snap maximized it on release).
void gui_win32_modal_apply_top_half(void);

// Take (consume) the pending classification summary of the last window
// drag: fills dst with "zone=? recent=? dwell=..ms speed=.. -> verdict" and
// returns true once per drag release. Diagnostics for the snap intents
// above - display it wherever is convenient (the app shows it in the
// status bar; --debug-view's console attach does not surface output in
// every terminal).
bool gui_win32_modal_take_drag_summary(char *dst, size_t cap);

// Pop-out panel windows (harrypm 2026-11-26: moving the main window or a
// pop-out froze both): subclass another top-level window so its own
// move/size modal loop also drives the registered frame callback. Detach
// before destroying the window. True while any attached or main window is
// inside its modal loop (the frame callback must then stay render-only).
bool gui_win32_modal_attach_window(void *hwnd);
void gui_win32_modal_detach_window(void *hwnd);
bool gui_win32_modal_in_loop(void);

// Dark title bar (+ the app's caption colour on Windows 11). The main
// window is created hidden and shown after this, so the caption never
// flashes light on launch. Install / attach also call it.
void gui_win32_window_theme(void *hwnd);

// App-drawn caption on the main window (title bar in the app's colours;
// native drag / snap / resize kept). Needs gui_win32_modal_install() first.
// Active = enabled and the window has a caption style (not F11 borderless).
void gui_win32_caption_enable(bool on);
bool gui_win32_caption_active(void);
// Drawn strip height and the first caption button's x, in client pixels.
void gui_win32_caption_set_layout(int height_px, int buttons_x0_px);
bool gui_win32_caption_is_maximized(void);
// 0 minimise, 1 maximise / restore, 2 close (posted as WM_SYSCOMMAND).
void gui_win32_caption_command(int cmd);

#else
// Other platforms have no modal move/size loop (X11/Cocoa keep the app loop
// running during live resize): the call sites compile to no-ops, and
// install "succeeds" (nothing is needed).
static inline bool gui_win32_modal_install(void) { return true; }
static inline void gui_win32_modal_set_frame(void (*frame)(void *ctx), void *ctx)
{
    (void)frame;
    (void)ctx;
}
static inline void gui_win32_modal_shutdown(void) {}
static inline bool gui_win32_modal_take_maximize_request(void) { return false; }
static inline bool gui_win32_modal_take_top_half_request(void) { return false; }
static inline void gui_win32_modal_apply_top_half(void) {}
static inline bool gui_win32_modal_take_drag_summary(char *dst, size_t cap)
{
    (void)dst;
    (void)cap;
    return false;
}
static inline bool gui_win32_modal_attach_window(void *hwnd) { (void)hwnd; return true; }
static inline void gui_win32_modal_detach_window(void *hwnd) { (void)hwnd; }
static inline bool gui_win32_modal_in_loop(void) { return false; }
static inline void gui_win32_window_theme(void *hwnd) { (void)hwnd; }
static inline void gui_win32_caption_enable(bool on) { (void)on; }
static inline bool gui_win32_caption_active(void) { return false; }
static inline void gui_win32_caption_set_layout(int h, int x0) { (void)h; (void)x0; }
static inline bool gui_win32_caption_is_maximized(void) { return false; }
static inline void gui_win32_caption_command(int cmd) { (void)cmd; }

#endif

#endif // GUI_WIN32_MODAL_H
