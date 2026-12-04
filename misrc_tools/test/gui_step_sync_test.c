/* Paused step presentation in lockstep (core/gui_step_sync.h): the panels of
 * a channel show a new playhead in the same drawn frame, once each was ready
 * in an earlier frame. */
#include "../misrc_gui/core/gui_step_sync.h"

#include <stdio.h>

static int failures;
static void check(bool condition, const char *description) {
    if (!condition) { fprintf(stderr, "FAIL: %s\n", description); failures++; }
}

int main(void) {
    static gui_step_sync_t sync;
    int video, spectro, other;   /* panel identities */

    check(gui_step_sync_present(&sync, 0, &video, 100, true) &&
          !gui_step_sync_present(&sync, 0, &video, 100, false),
          "before the first frame the answer is the panel's own readiness");

    /* One panel alone: as soon as it is ready. */
    gui_step_sync_begin_frame(&sync);
    check(!gui_step_sync_present(&sync, 0, &video, 100, false), "alone and not ready: wait");
    check(gui_step_sync_present(&sync, 0, &video, 100, true), "alone and ready: show");

    /* Two panels, the playhead moves: the Video is ready at once, the Spectro
     * three frames later. Neither shows the new playhead before both can. */
    for (int frame = 0; frame < 3; frame++) {
        gui_step_sync_begin_frame(&sync);
        check(!gui_step_sync_present(&sync, 0, &spectro, 200, false), "Spectro still reading: wait");
        check(!gui_step_sync_present(&sync, 0, &video, 200, true), "Video waits for the Spectro");
    }
    gui_step_sync_begin_frame(&sync);
    check(!gui_step_sync_present(&sync, 0, &spectro, 200, true) &&
          !gui_step_sync_present(&sync, 0, &video, 200, true),
          "the frame the last panel becomes ready shows nothing new, whichever draws first");
    gui_step_sync_begin_frame(&sync);
    check(gui_step_sync_present(&sync, 0, &video, 200, true) &&
          gui_step_sync_present(&sync, 0, &spectro, 200, true),
          "the next frame shows both");
    gui_step_sync_begin_frame(&sync);
    check(gui_step_sync_present(&sync, 0, &spectro, 200, true) &&
          gui_step_sync_present(&sync, 0, &video, 200, true), "and keeps showing them");

    /* The other channel is independent. */
    check(gui_step_sync_present(&sync, 1, &other, 999, true), "another channel's panel does not wait");

    /* The playhead moves again while one panel still asks for the old one. */
    gui_step_sync_begin_frame(&sync);
    check(!gui_step_sync_present(&sync, 0, &video, 300, true), "a panel on the new playhead waits for one on the old");
    check(!gui_step_sync_present(&sync, 0, &spectro, 300, true), "which is ready only from this frame");
    gui_step_sync_begin_frame(&sync);
    check(gui_step_sync_present(&sync, 0, &video, 300, true) &&
          gui_step_sync_present(&sync, 0, &spectro, 300, true), "both show the new playhead together");

    /* A panel that stops drawing (closed, or playing again) stops counting. */
    gui_step_sync_begin_frame(&sync);
    check(!gui_step_sync_present(&sync, 0, &spectro, 400, false) &&
          !gui_step_sync_present(&sync, 0, &video, 400, true), "waiting on the Spectro");
    gui_step_sync_begin_frame(&sync);
    check(!gui_step_sync_present(&sync, 0, &video, 400, true), "its last answer still counts one frame on");
    gui_step_sync_begin_frame(&sync);
    check(gui_step_sync_present(&sync, 0, &video, 400, true), "then the Video is alone");

    /* A panel that never becomes ready is left behind after the wait. */
    int waited = 0;
    bool shown = false;
    for (; waited < 200 && !shown; waited++) {
        gui_step_sync_begin_frame(&sync);
        (void)gui_step_sync_present(&sync, 0, &spectro, 500, false);
        shown = gui_step_sync_present(&sync, 0, &video, 500, true);
    }
    check(shown && waited > (int)GUI_STEP_SYNC_WAIT_FRAMES && waited <= (int)GUI_STEP_SYNC_WAIT_FRAMES + 3,
          "a panel stuck not ready holds the others for the wait, no longer");

    if (failures) return 1;
    puts("step sync: alone, two panels in one frame either draw order, channels apart, moved playhead, "
         "closed panel and stuck panel passed");
    return 0;
}
