/*
 * MISRC GUI - playback cut markers (IN / OUT) for FLAC-Chop
 *
 * harrypm 2026-11-19: "add a marker option icon next to the play/loop icon
 * for cutting". One IN and one OUT per playback channel, in real RF samples
 * (the playhead's units, and FLAC-Chop's --units samples). Marks belong to
 * the file they were set on: loading another file hides them.
 *
 * UI thread only (no locking).
 */

#ifndef GUI_CUT_MARKERS_H
#define GUI_CUT_MARKERS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    bool has_in, has_out;
    uint64_t in, out;   // samples; when both are set, in < out
} gui_cut_marks_t;

typedef enum {
    GUI_CUT_SET_OK = 0,
    GUI_CUT_SET_DROPPED_OTHER   // the new mark crossed the other one, which was cleared
} gui_cut_set_result_t;

// Marks of channel ch (0 = A, 1 = B) for the file at path. Empty when the
// marks were set on another file (or path is NULL / empty).
gui_cut_marks_t gui_cut_marks_get(int ch, const char *path);

// Set IN (out_mark false) or OUT at pos on path. IN at or after OUT drops
// OUT; OUT at or before IN drops IN (reported as GUI_CUT_SET_DROPPED_OTHER).
gui_cut_set_result_t gui_cut_marks_set(int ch, const char *path, bool out_mark, uint64_t pos);

void gui_cut_marks_clear(int ch);

// Launch preset (--markers): marks that bind to the first file the channel
// shows. in / out of UINT64_MAX leave that mark unset.
void gui_cut_marks_preset(int ch, uint64_t in, uint64_t out);

// The FLAC-Chop executable for the copied command. FLAC-Chop's releases do
// not put it on PATH (the Windows installer puts it in %LOCALAPPDATA%\Programs,
// macOS has the .app, Linux an AppImage anywhere), so a bare "flac-chop"
// fails in a terminal. In order:
//   configured  the flac_chop_path setting: the executable, or on macOS the .app
//               (a relative path is made absolute)
//   Windows     %LOCALAPPDATA%\Programs\FLAC-Chop\flac-chop.exe, then
//               %ProgramFiles%\FLAC-Chop\flac-chop.exe (an 8.3 path when the
//               real one has a space or a non-ASCII letter, so cmd and
//               PowerShell both run it without quotes)
//   macOS       /Applications/FLAC-Chop.app, then ~/Applications/FLAC-Chop.app
//   any         flac-chop(.exe) on PATH (the Linux .deb's /usr/bin/flac-chop):
//               buf is then just "flac-chop"
//   Linux       the newest executable *FLAC-Chop*.AppImage beside MISRC's own
//               AppImage, in ~/Applications or in ~/Downloads
// False when none is found; buf is then "flac-chop".
bool gui_cut_flac_chop_locate(const char *configured, char *buf, size_t size);

// The marks the copied command carries: the channel's own, or, with neither
// IN nor OUT set, the playhead as IN. A command always holds a position
// that way: with none, FLAC-Chop opened the file at its start and the place
// found in the player was lost (harrypm 2026-12-21: "the flac chop command
// still does not have position data"). *from_playhead (may be NULL) says
// which it was.
gui_cut_marks_t gui_cut_marks_for_command(const gui_cut_marks_t *m, uint64_t playhead,
                                          bool *from_playhead);

// FLAC-Chop launch line for path with the set marks:
//   <exe> --gui "<path>" [--in N] [--out N] --units samples
// exe NULL or empty means flac-chop. The file is always quoted: '..' on
// POSIX, ".." on Windows. The executable is left bare when it has no space,
// shell character (or on Windows non-ASCII letter), which cmd and PowerShell
// both run; otherwise POSIX quotes it '..' and Windows writes PowerShell's
// & "<exe>", the Windows Terminal default. False when path is empty or buf
// is too small.
bool gui_cut_marks_flac_chop_command(const gui_cut_marks_t *m, const char *exe,
                                     const char *path, char *buf, size_t size);

#endif // GUI_CUT_MARKERS_H
