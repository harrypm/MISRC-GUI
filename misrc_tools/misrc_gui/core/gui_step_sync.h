/*
 * MISRC GUI - paused step presentation in lockstep
 *
 * Paused in player mode, several panels on a channel follow the playhead:
 * the Video panel (a kept or re-decoded picture) and the Spectro (a window
 * read and transformed off the render thread). Each is ready for a new
 * playhead at a different time. So that a field / frame step moves them
 * together (harrypm 2026-12-04: "Both video and spectrograph should move in
 * lockstep"), every such panel asks here, once per drawn frame, whether to
 * show the new playhead's picture: the answer turns true for all of them in
 * the same frame, once each was ready in an earlier frame.
 *
 * Main (render) thread only. The state is zero-initialised (gui_app_t).
 */

#ifndef MISRC_GUI_STEP_SYNC_H
#define MISRC_GUI_STEP_SYNC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GUI_STEP_SYNC_PANELS 8
/* A panel that is not ready this many drawn frames after the playhead moved
 * no longer holds the others back (a slow or failed read): about 0.75 s at
 * 60 frames per second. */
#define GUI_STEP_SYNC_WAIT_FRAMES 45u

typedef struct {
    const void *panel;      /* identity: the panel's state */
    uint64_t seen_frame;    /* last frame it asked */
    uint64_t cue;           /* playhead it last asked for */
    uint64_t cue_frame;     /* frame that playhead was first asked for */
    uint64_t ready_frame;   /* frame it became ready for it */
    bool ready;
} gui_step_sync_panel_t;

typedef struct {
    uint64_t frame;         /* drawn-frame counter; 0 = lockstep off */
    gui_step_sync_panel_t panels[2][GUI_STEP_SYNC_PANELS];
} gui_step_sync_t;

/* Once per drawn frame, before the panels render. */
static inline void gui_step_sync_begin_frame(gui_step_sync_t *sync)
{
    if (sync) sync->frame++;
}

/* A paused panel that follows the playhead calls this every frame it draws.
 * `ready`: it can show the picture for `cue` now. Returns whether to show it
 * this frame: true once every panel asking on the channel was ready for the
 * same playhead before this frame (or, alone, as soon as it is ready). */
static inline bool gui_step_sync_present(gui_step_sync_t *sync, int channel, const void *panel,
                                         uint64_t cue, bool ready)
{
    if (!sync || !sync->frame || channel < 0 || channel > 1 || !panel) return ready;
    const uint64_t frame = sync->frame;
    gui_step_sync_panel_t *list = sync->panels[channel], *self = NULL, *spare = NULL;
    for (int i = 0; i < GUI_STEP_SYNC_PANELS; i++) {
        const bool live = list[i].panel && list[i].seen_frame + 1 >= frame;
        if (live && list[i].panel == panel) self = &list[i];
        else if (!live && !spare) spare = &list[i];
    }
    if (!self) {
        if (!spare) return ready;
        self = spare;
        *self = (gui_step_sync_panel_t){ .panel = panel, .cue = cue, .cue_frame = frame };
    }
    if (self->cue != cue) {
        self->cue = cue;
        self->cue_frame = frame;
        self->ready = false;
    }
    self->seen_frame = frame;
    if (ready && !self->ready) self->ready_frame = frame;
    self->ready = ready;

    bool others = false, together = ready && self->ready_frame < frame;
    for (int i = 0; i < GUI_STEP_SYNC_PANELS; i++) {
        const gui_step_sync_panel_t *o = &list[i];
        if (o == self || !o->panel || o->seen_frame + 1 < frame) continue;
        /* A panel stuck on this playhead for too long is left behind. */
        if (o->cue == cue && !o->ready && frame - o->cue_frame > GUI_STEP_SYNC_WAIT_FRAMES) continue;
        others = true;
        if (o->cue != cue || !o->ready || o->ready_frame >= frame) together = false;
    }
    return others ? together : ready;
}

#endif /* MISRC_GUI_STEP_SYNC_H */
