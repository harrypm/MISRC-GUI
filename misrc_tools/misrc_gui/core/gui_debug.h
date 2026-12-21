/*
 * MISRC GUI - debug mode (--debug, --debug-log <file>)
 *
 * One switch for every kind of debug output: the verbose logs behind
 * misrc_debug_enabled(), the paused / step / audio traces, raylib's own log
 * and, with --debug-log, a file that takes all of it. main() calls these
 * before anything else runs. User guide: docs/DEBUGGING.md.
 */
#ifndef GUI_DEBUG_H
#define GUI_DEBUG_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    bool enabled;          // --debug or --debug-log was given
    const char *log_path;  // the --debug-log value, NULL without one
    int log_arg_index;     // argv index of that value, 0 without one
} gui_debug_args_t;

// True for a usable --debug-log value: present, not empty, not another flag.
bool gui_debug_log_value_ok(const char *value);

// Finds --debug and --debug-log <file> anywhere on the command line, so the
// mode does not depend on where the flag stands. Only reads argv. The last
// --debug-log wins; one without a usable value still sets enabled.
void gui_debug_scan_args(int argc, char **argv, gui_debug_args_t *out);

// A copy of argv without --debug and --debug-log <file>, NULL-terminated,
// its count in *out_argc. For the capture CLI, which shares the program but
// does not know the two flags. The caller frees the array, not the strings
// (argv itself stays as it is: on Windows it is freed entry by entry at
// exit). NULL when memory runs out.
char **gui_debug_strip_args(int argc, char **argv, int *out_argc);

// Turns on every environment switch the debug output hangs on, for this
// process and the ones it starts. Call it before any thread exists and
// before the first misrc_debug_enabled(): each source file keeps the first
// answer it got.
void gui_debug_enable_env(void);

// True in an instance the program started itself (macOS administrator
// restart, Linux software-rendering retry): its log continues the file.
bool gui_debug_run_continues(void);

// Copies path to out, made absolute on POSIX systems (a restarted instance
// begins in another folder). False when it does not fit.
bool gui_debug_log_absolute(const char *path, char *out, size_t out_cap);

// Sends stdout and stderr to the file from here on. continued = false
// starts the file empty, true appends to it. On failure err holds the
// reason and the output stays where it was.
bool gui_debug_log_open(const char *path, bool continued, char *err, size_t err_cap);

// First lines of a debug run, on stderr: version, time, system, command
// line and, when log_path is not NULL, the log file.
void gui_debug_print_header(const char *version, int argc, char **argv,
                            const char *log_path, bool continued);

#endif /* GUI_DEBUG_H */
