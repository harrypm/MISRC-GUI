/* Debug mode contract (--debug / --debug-log <file>): the flags are found
 * wherever they stand on the command line, one call turns on every switch
 * the debug output hangs on, and the log file takes stdout and stderr in the
 * order they were printed - started empty by a new run, continued by an
 * instance the program restarted itself. */
#include "../misrc_gui/core/gui_debug.h"
#include "../common/misrc_debug.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#include <process.h>
static int t_dup(int fd) { return _dup(fd); }
static int t_dup2(int from, int to) { return _dup2(from, to); }
static int t_close(int fd) { return _close(fd); }
static int t_fileno(FILE *f) { return _fileno(f); }
static long t_pid(void) { return (long)_getpid(); }
static void set_env(const char *name, const char *value) { _putenv_s(name, value); }
static void clear_env(const char *name) { _putenv_s(name, ""); }
#else
#include <unistd.h>
static int t_dup(int fd) { return dup(fd); }
static int t_dup2(int from, int to) { return dup2(from, to); }
static int t_close(int fd) { return close(fd); }
static int t_fileno(FILE *f) { return fileno(f); }
static long t_pid(void) { return (long)getpid(); }
static void set_env(const char *name, const char *value) { setenv(name, value, 1); }
static void clear_env(const char *name) { unsetenv(name); }
#endif

static int failures;

#define CHECK(cond, what)                                   \
    do {                                                    \
        if (!(cond)) { printf("FAIL: %s\n", what); failures++; } \
    } while (0)

static bool env_is_one(const char *name) {
    const char *v = getenv(name);
    return v && strcmp(v, "1") == 0;
}

// Runs first: this file must not ask misrc_debug_enabled() before the switch
// is on, exactly as main() must not.
static void env_tests(void) {
    static const char *const names[] = {
        "MISRC_GUI_DEBUG", "MISRC_DEBUG", "MISRC_PAUSED_TRACE", "MISRC_STEP_TRACE", "MISRC_AUDIO_TRACE",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) clear_env(names[i]);
    set_env("MISRC_GUI_DEBUG", "0");   // an "off" left in the user's environment
    gui_debug_enable_env();
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        CHECK(env_is_one(names[i]), names[i]);
    }
    CHECK(misrc_debug_enabled(), "the verbose logs are on, over MISRC_GUI_DEBUG=0");

    clear_env("MISRC_GUI_ELEVATED");
    clear_env("MISRC_GL_RESCUE_ACTIVE");
    CHECK(!gui_debug_run_continues(), "a run the user started is a new run");
    set_env("MISRC_GUI_ELEVATED", "1");
    CHECK(gui_debug_run_continues(), "the macOS administrator restart continues the run");
    set_env("MISRC_GUI_ELEVATED", "0");
    CHECK(!gui_debug_run_continues(), "MISRC_GUI_ELEVATED=0 is a new run");
    clear_env("MISRC_GUI_ELEVATED");
    set_env("MISRC_GL_RESCUE_ACTIVE", "1");
    CHECK(gui_debug_run_continues(), "the Linux software-rendering retry continues the run");
    clear_env("MISRC_GL_RESCUE_ACTIVE");
}

static void scan_tests(void) {
    gui_debug_args_t a;

    char *none[] = { "misrc_gui", "--config", "x.json", "tape.flac" };
    gui_debug_scan_args(4, none, &a);
    CHECK(!a.enabled && !a.log_path && a.log_arg_index == 0, "no flag: off");

    char *view[] = { "misrc_gui", "--debug-view" };
    gui_debug_scan_args(2, view, &a);
    CHECK(!a.enabled, "--debug-view alone is not the debug mode");

    char *last[] = { "misrc_gui", "tape.flac", "--markers", "a:in=1", "--debug" };
    gui_debug_scan_args(5, last, &a);
    CHECK(a.enabled && !a.log_path, "--debug as the last argument");

    char *log[] = { "misrc_gui", "--debug-log", "run.log", "tape.flac" };
    gui_debug_scan_args(4, log, &a);
    CHECK(a.enabled && a.log_path && strcmp(a.log_path, "run.log") == 0 && a.log_arg_index == 2,
          "--debug-log <file>: on, with the file and its index");

    char *two[] = { "misrc_gui", "--debug-log", "one.log", "--debug", "--debug-log", "two.log" };
    gui_debug_scan_args(6, two, &a);
    CHECK(a.enabled && a.log_path && strcmp(a.log_path, "two.log") == 0 && a.log_arg_index == 5,
          "the last --debug-log wins");

    char *missing[] = { "misrc_gui", "--debug-log" };
    gui_debug_scan_args(2, missing, &a);
    CHECK(a.enabled && !a.log_path && a.log_arg_index == 0, "--debug-log with nothing after it: on, no file");

    char *flag_value[] = { "misrc_gui", "--debug-log", "--smoke-test" };
    gui_debug_scan_args(3, flag_value, &a);
    CHECK(a.enabled && !a.log_path && a.log_arg_index == 0, "--debug-log followed by a flag: no file");

    gui_debug_scan_args(0, NULL, &a);
    CHECK(!a.enabled && !a.log_path, "no command line at all");

    // The capture CLI gets the command line without the two flags.
    char *cli[] = { "misrc_gui", "--debug", "-a", "x.flac", "--debug-log", "f.log", "-n", "5", "--debug-log" };
    int cli_argc = -1;
    char **stripped = gui_debug_strip_args(9, cli, &cli_argc);
    CHECK(stripped && cli_argc == 5 && stripped[0] == cli[0] && strcmp(stripped[1], "-a") == 0 &&
          strcmp(stripped[2], "x.flac") == 0 && strcmp(stripped[3], "-n") == 0 &&
          strcmp(stripped[4], "5") == 0 && stripped[5] == NULL,
          "strip: the debug flags and the log file go, the rest keeps its order");
    CHECK(strcmp(cli[1], "--debug") == 0 && strcmp(cli[8], "--debug-log") == 0,
          "strip: the command line it was given is left as it is");
    free(stripped);
    char *plain[] = { "misrc_gui", "-a", "x.flac" };
    stripped = gui_debug_strip_args(3, plain, &cli_argc);
    CHECK(stripped && cli_argc == 3 && strcmp(stripped[2], "x.flac") == 0 && stripped[3] == NULL,
          "strip: a command line without them is copied unchanged");
    free(stripped);
    CHECK(gui_debug_strip_args(0, NULL, &cli_argc) == NULL && cli_argc == 0, "strip: no command line");

    CHECK(gui_debug_log_value_ok("run.log") && gui_debug_log_value_ok("./-odd.log"), "file names are values");
    CHECK(!gui_debug_log_value_ok(NULL) && !gui_debug_log_value_ok("") && !gui_debug_log_value_ok("--debug"),
          "nothing, an empty word and a flag are not");
}

static void absolute_tests(void) {
    char out[4096];
#ifdef _WIN32
    CHECK(gui_debug_log_absolute("run.log", out, sizeof(out)) && strcmp(out, "run.log") == 0,
          "Windows: the name is kept as given");
#else
    char cwd[2048];
    CHECK(gui_debug_log_absolute("/tmp/run.log", out, sizeof(out)) && strcmp(out, "/tmp/run.log") == 0,
          "an absolute name stays");
    const bool made = getcwd(cwd, sizeof(cwd)) && gui_debug_log_absolute("logs/run.log", out, sizeof(out));
    const size_t cwd_len = made ? strlen(cwd) : 0;
    CHECK(made && out[0] == '/' && strncmp(out, cwd, cwd_len) == 0 &&
          strcmp(out + (strcmp(cwd, "/") == 0 ? 0 : cwd_len), "/logs/run.log") == 0,
          "a relative name is put under the working folder");
#endif
    char tiny[4];
    CHECK(!gui_debug_log_absolute("run.log", tiny, sizeof(tiny)), "a name that does not fit: false");
    CHECK(!gui_debug_log_absolute("", out, sizeof(out)) && !gui_debug_log_absolute(NULL, out, sizeof(out)),
          "no name: false");
}

static void log_tests(void) {
    char name[64];
    char error[512] = "";
    static char text[16384];
    snprintf(name, sizeof(name), "gui_debug_test_%ld.log", t_pid());

    FILE *f = fopen(name, "w");
    if (f) { fputs("old run\n", f); fclose(f); }

    // Nothing is checked while the two streams point at the file: a FAIL
    // line would land in it.
    fflush(stdout);
    fflush(stderr);
    const int saved_out = t_dup(t_fileno(stdout));
    const int saved_err = t_dup(t_fileno(stderr));
    char *args[] = { "misrc_gui", "--debug-log", name, "my tape.flac" };

    const bool opened = gui_debug_log_open(name, false, error, sizeof(error));
    if (opened) {
        printf("out one\n");
        fprintf(stderr, "err two\n");
        printf("out three\n");
        gui_debug_print_header("v9.9.9", 4, args, name, false);
    }
    const bool continued = opened && gui_debug_log_open(name, true, error, sizeof(error));
    if (continued) {
        fprintf(stderr, "err four\n");
        gui_debug_print_header("v9.9.9", 1, args, NULL, true);
    }
    fflush(stdout);
    fflush(stderr);
    const bool restored = t_dup2(saved_out, t_fileno(stdout)) >= 0 && t_dup2(saved_err, t_fileno(stderr)) >= 0;
    t_close(saved_out);
    t_close(saved_err);

    size_t n = 0;
    f = fopen(name, "rb");
    if (f) {
        // Windows writes the file in text mode: drop the carriage returns.
        for (int c; n + 1 < sizeof(text) && (c = fgetc(f)) != EOF;) {
            if (c != '\r') text[n++] = (char)c;
        }
        fclose(f);
    }
    text[n] = '\0';
    remove(name);

    CHECK(opened, "the log file opens");
    CHECK(continued, "and opens again as a continued run");
    CHECK(restored, "stdout and stderr go back to the test's own output");
    CHECK(!strstr(text, "old run"), "a new run starts the file empty");
    const char *one = strstr(text, "out one\n");
    const char *two = strstr(text, "err two\n");
    const char *three = strstr(text, "out three\n");
    const char *four = strstr(text, "err four\n");
    CHECK(one && two && three && four && one < two && two < three && three < four,
          "stdout and stderr lines in the order printed; the continued run after them");
    CHECK(strstr(text, "[DEBUG] MISRC GUI v9.9.9 debug log\n") != NULL, "header: the version");
    const char *started = strstr(text, "[DEBUG] started ");
    CHECK(started && strstr(started, " UTC on ") && strstr(started, " build), process "),
          "header: the time, the system and the process");
    char expect[256];
    snprintf(expect, sizeof(expect), "[DEBUG] command: misrc_gui --debug-log %s \"my tape.flac\"\n", name);
    CHECK(strstr(text, expect) != NULL, "header: the command line, an argument with a space quoted");
    snprintf(expect, sizeof(expect), "[DEBUG] log file: %s\n", name);
    CHECK(strstr(text, expect) != NULL, "header: the log file");
    CHECK(strstr(text, "[DEBUG] MISRC GUI v9.9.9 debug log, continued (the program restarted itself)\n") != NULL,
          "header of a continued run");
    printf("---- the log file ----\n%s----\n", text);

    error[0] = '\0';
    CHECK(!gui_debug_log_open("gui_debug_test_no_such_folder/run.log", false, error, sizeof(error)),
          "a folder that does not exist: false");
    CHECK(strstr(error, "cannot open gui_debug_test_no_such_folder/run.log: ") != NULL, "with the reason");
    printf("  a failed open says: %s\n", error);
    error[0] = '\0';
    CHECK(!gui_debug_log_open("", false, error, sizeof(error)) && error[0], "no file name: false, with a reason");
}

int main(void) {
    env_tests();
    scan_tests();
    absolute_tests();
    log_tests();
    if (failures) {
        printf("gui_debug_test: %d FAILED\n", failures);
        return 1;
    }
    printf("gui_debug_test: OK\n");
    return 0;
}
