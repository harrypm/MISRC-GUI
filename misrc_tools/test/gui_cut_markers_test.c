/* Cut markers contract: marks belong to the file they were set on, IN stays
 * before OUT (a crossing mark drops the other), a --markers preset binds to
 * the first file shown, the FLAC-Chop line carries exact sample counts with
 * both paths quoted for the host shell, and FLAC-Chop is found where its
 * releases install it (none of them put it on PATH, so the bare flac-chop
 * the command used to start with did not run when pasted in a terminal). */
#include "../misrc_gui/input/gui_cut_markers.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>
#endif

static int failures;

#define CHECK(cond, what)                                   \
    do {                                                    \
        if (!(cond)) { printf("FAIL: %s\n", what); failures++; } \
    } while (0)

static bool starts_with(const char *s, const char *prefix) {
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

// ---- Finding FLAC-Chop ------------------------------------------------------

#ifdef _WIN32
static void set_env(const char *name, const char *value) {
    char kv[600];
    snprintf(kv, sizeof(kv), "%s=%s", name, value);
    _putenv(kv);
    SetEnvironmentVariableA(name, value);
}

// A relative folder in the build directory stands in for %LOCALAPPDATA%.
static void locate_tests(void) {
    const char *exe = "fc_locate_test\\Programs\\FLAC-Chop\\flac-chop.exe";
    char buf[1400];
    CreateDirectoryA("fc_locate_test", NULL);
    CreateDirectoryA("fc_locate_test\\Programs", NULL);
    CreateDirectoryA("fc_locate_test\\Programs\\FLAC-Chop", NULL);
    set_env("LOCALAPPDATA", "fc_locate_none");
    set_env("ProgramFiles", "fc_locate_none");
    set_env("PATH", "fc_locate_none");
    bool found = gui_cut_flac_chop_locate(NULL, buf, sizeof(buf));
    CHECK(!found && strcmp(buf, "flac-chop") == 0, "nothing installed: false, flac-chop");

    FILE *f = fopen(exe, "wb");
    if (f) fclose(f);
    set_env("LOCALAPPDATA", "fc_locate_test");
    found = gui_cut_flac_chop_locate(NULL, buf, sizeof(buf));
    CHECK(found && strcmp(buf, exe) == 0, "the per-user install in LOCALAPPDATA");
    printf("  per-user install: %s\n", buf);

    set_env("LOCALAPPDATA", "fc_locate_none");
    char full[MAX_PATH];
    const DWORD n = GetFullPathNameA(exe, MAX_PATH, full, NULL);
    found = gui_cut_flac_chop_locate(exe, buf, sizeof(buf));
    CHECK(found, "configured executable found");
    // The build folder's own path decides whether the 8.3 form comes back:
    // only a path every shell runs bare comes back as given.
    bool plain = n > 0 && n < MAX_PATH;
    for (const char *p = full; plain && *p; p++) {
        const unsigned char c = (unsigned char)*p;
        plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                strchr("/\\._-+:~", c) != NULL;
    }
    if (plain) CHECK(strcmp(buf, full) == 0, "configured executable made absolute");
    printf("  configured: %s\n", buf);

    DeleteFileA(exe);
    RemoveDirectoryA("fc_locate_test\\Programs\\FLAC-Chop");
    RemoveDirectoryA("fc_locate_test\\Programs");
    RemoveDirectoryA("fc_locate_test");
}
#else
// Everything the test made, removed at the end (files first, then folders
// in reverse).
static char s_made[32][800];
static bool s_made_dir[32];
static int s_made_count;

// <dir><tail>, remembered for remove_made().
static const char *made(const char *dir, const char *tail, bool is_dir) {
    if (s_made_count >= 32) return "";
    char *p = s_made[s_made_count];
    snprintf(p, sizeof(s_made[0]), "%s%s", dir, tail);
    s_made_dir[s_made_count++] = is_dir;
    if (is_dir) mkdir(p, 0755);
    return p;
}

static const char *make_dir(const char *dir, const char *tail) {
    return made(dir, tail, true);
}

// A file with the given mode and, when mtime > 0, that modification time.
static const char *make_file(const char *dir, const char *tail, int mode, long mtime) {
    const char *p = made(dir, tail, false);
    FILE *f = fopen(p, "w");
    if (f) {
        fputs("#!/bin/sh\n", f);
        fclose(f);
    }
    chmod(p, (mode_t)mode);
    if (mtime > 0) {
        struct utimbuf t = { (time_t)mtime, (time_t)mtime };
        utime(p, &t);
    }
    return p;
}

static void remove_made(void) {
    for (int i = s_made_count - 1; i >= 0; i--) {
        if (!s_made_dir[i]) unlink(s_made[i]);
    }
    for (int i = s_made_count - 1; i >= 0; i--) {
        if (s_made_dir[i]) rmdir(s_made[i]);
    }
}

static void locate_tests(void) {
    const char *tmp = getenv("TMPDIR");
    char root[512];
    snprintf(root, sizeof(root), "%s/misrc_fc_locate_XXXXXX", tmp && tmp[0] ? tmp : "/tmp");
    if (!mkdtemp(root)) {
        printf("FAIL: could not make a folder from %s\n", root);
        failures++;
        return;
    }
    snprintf(s_made[0], sizeof(s_made[0]), "%s", root);
    s_made_dir[0] = true;
    s_made_count = 1;
    char buf[1400], want[1400];

    const char *home = make_dir(root, "/home");
    const char *bin = make_dir(root, "/bin");
    const char *own = make_dir(root, "/misrc dir");   // a space on purpose
    make_dir(home, "/Applications");
    const char *dl = make_dir(home, "/Downloads");
    setenv("HOME", home, 1);
    setenv("PATH", bin, 1);
    unsetenv("APPIMAGE");

    // macOS looks in /Applications before PATH: on a Mac with FLAC-Chop
    // installed, that copy answers every search below that finds nothing
    // closer.
    const char *sys_app = NULL;
#ifdef __APPLE__
    if (access("/Applications/FLAC-Chop.app/Contents/MacOS/FLAC-Chop", X_OK) == 0) {
        sys_app = "/Applications/FLAC-Chop.app/Contents/MacOS/FLAC-Chop";
    }
#endif
    const char *fallback = sys_app ? sys_app : "flac-chop";

    bool found = gui_cut_flac_chop_locate(NULL, buf, sizeof(buf));
    CHECK(found == (sys_app != NULL) && strcmp(buf, fallback) == 0, "nothing installed: false, flac-chop");

    // On PATH: the Linux .deb's /usr/bin/flac-chop.
    const char *on_path = make_file(bin, "/flac-chop", 0755, 0);
    found = gui_cut_flac_chop_locate("", buf, sizeof(buf));
    CHECK(found && strcmp(buf, sys_app ? sys_app : "flac-chop") == 0, "on PATH: flac-chop");
    chmod(on_path, 0644);
    found = gui_cut_flac_chop_locate(NULL, buf, sizeof(buf));
    CHECK(found == (sys_app != NULL), "a flac-chop on PATH that cannot run is not taken");

    // Configured: taken as given; a missing one falls back to the search.
    const char *cfg = make_file(own, "/flac-chop", 0755, 0);
    found = gui_cut_flac_chop_locate(cfg, buf, sizeof(buf));
    CHECK(found && strcmp(buf, cfg) == 0, "configured executable");
    found = gui_cut_flac_chop_locate("/nonexistent/flac-chop", buf, sizeof(buf));
    CHECK(found == (sys_app != NULL) && strcmp(buf, fallback) == 0, "a missing configured path falls back");
    char cwd[1024], root_real[1024];
    if (getcwd(cwd, sizeof(cwd)) && chdir(root) == 0 && getcwd(root_real, sizeof(root_real))) {
        found = gui_cut_flac_chop_locate("misrc dir/flac-chop", buf, sizeof(buf));
        snprintf(want, sizeof(want), "%s/misrc dir/flac-chop", root_real);
        CHECK(found && strcmp(buf, want) == 0, "a relative configured path is made absolute");
        CHECK(chdir(cwd) == 0, "back to the test folder");
    }

#ifdef __APPLE__
    const char *app = make_dir(root, "/My FC.app");
    make_dir(root, "/My FC.app/Contents");
    make_dir(root, "/My FC.app/Contents/MacOS");
    const char *in_app = make_file(root, "/My FC.app/Contents/MacOS/FLAC-Chop", 0755, 0);
    found = gui_cut_flac_chop_locate(app, buf, sizeof(buf));
    CHECK(found && strcmp(buf, in_app) == 0, "a configured .app runs its executable");
    if (!sys_app) {
        make_dir(home, "/Applications/FLAC-Chop.app");
        make_dir(home, "/Applications/FLAC-Chop.app/Contents");
        make_dir(home, "/Applications/FLAC-Chop.app/Contents/MacOS");
        const char *user_app = make_file(home, "/Applications/FLAC-Chop.app/Contents/MacOS/FLAC-Chop", 0755, 0);
        found = gui_cut_flac_chop_locate(NULL, buf, sizeof(buf));
        CHECK(found && strcmp(buf, user_app) == 0, "FLAC-Chop.app in ~/Applications");
    }
    (void)dl;
#else
    // AppImages: beside MISRC's own AppImage, in ~/Applications or in
    // ~/Downloads; the newest one that can run wins.
    snprintf(want, sizeof(want), "%s/MISRC-GUI.AppImage", own);
    setenv("APPIMAGE", want, 1);
    const char *beside = make_file(own, "/linux_FLAC-Chop_v1.2.1_x86.AppImage", 0755, 1700000000L);
    found = gui_cut_flac_chop_locate(NULL, buf, sizeof(buf));
    CHECK(found && strcmp(buf, beside) == 0, "the AppImage beside MISRC's own");
    const char *newer = make_file(dl, "/linux_FLAC-Chop_v1.2.2_x86.AppImage", 0755, 1700000100L);
    found = gui_cut_flac_chop_locate(NULL, buf, sizeof(buf));
    CHECK(found && strcmp(buf, newer) == 0, "the newest AppImage wins");
    make_file(home, "/Applications/flac-chop-test.appimage", 0644, 1700000200L);
    make_file(home, "/Applications/Other_v9.AppImage", 0755, 1700000300L);
    found = gui_cut_flac_chop_locate(NULL, buf, sizeof(buf));
    CHECK(found && strcmp(buf, newer) == 0, "an AppImage that cannot run, or is not FLAC-Chop, is skipped");
    chmod(on_path, 0755);
    found = gui_cut_flac_chop_locate(NULL, buf, sizeof(buf));
    CHECK(found && strcmp(buf, "flac-chop") == 0, "PATH comes before AppImages");
    printf("  AppImage found: %s\n", newer);
#endif
    remove_made();
}
#endif

int main(void) {
    const char *a = "C:/caps/tape1.flac", *b = "C:/caps/tape2.flac";
    gui_cut_marks_t m = gui_cut_marks_get(0, a);
    CHECK(!m.has_in && !m.has_out, "starts empty");

    CHECK(gui_cut_marks_set(0, a, false, 1000) == GUI_CUT_SET_OK, "set IN");
    CHECK(gui_cut_marks_set(0, a, true, 5000) == GUI_CUT_SET_OK, "set OUT");
    m = gui_cut_marks_get(0, a);
    CHECK(m.has_in && m.in == 1000 && m.has_out && m.out == 5000, "IN/OUT read back");
    m = gui_cut_marks_get(0, b);
    CHECK(!m.has_in && !m.has_out, "another file hides the marks");
    m = gui_cut_marks_get(1, a);
    CHECK(!m.has_in && !m.has_out, "channels are independent");

    CHECK(gui_cut_marks_set(0, a, false, 6000) == GUI_CUT_SET_DROPPED_OTHER, "IN past OUT reported");
    m = gui_cut_marks_get(0, a);
    CHECK(m.has_in && m.in == 6000 && !m.has_out, "IN past OUT drops OUT");
    CHECK(gui_cut_marks_set(0, a, true, 6000) == GUI_CUT_SET_DROPPED_OTHER, "OUT on IN reported");
    m = gui_cut_marks_get(0, a);
    CHECK(!m.has_in && m.has_out && m.out == 6000, "OUT at IN drops IN");

    gui_cut_marks_set(0, b, false, 42);
    m = gui_cut_marks_get(0, b);
    CHECK(m.has_in && m.in == 42 && !m.has_out, "setting on a new file starts fresh");
    m = gui_cut_marks_get(0, a);
    CHECK(!m.has_in && !m.has_out, "old file's marks are gone");

    gui_cut_marks_clear(0);
    m = gui_cut_marks_get(0, b);
    CHECK(!m.has_in && !m.has_out, "clear");

    gui_cut_marks_preset(1, 123456789012ULL, UINT64_MAX);
    m = gui_cut_marks_get(1, b);
    CHECK(m.has_in && m.in == 123456789012ULL && !m.has_out, "preset binds to the first file");
    m = gui_cut_marks_get(1, a);
    CHECK(!m.has_in, "preset bound to that file only");
    gui_cut_marks_preset(1, 500, 100);
    m = gui_cut_marks_get(1, a);
    CHECK(m.has_in && m.in == 500 && !m.has_out, "preset OUT before IN dropped");

    // ---- The command ----
    char cmd[512];
    const char *tape = "C:/caps/my tape.flac";
    gui_cut_marks_t both = { true, true, 20000000ULL, 1340000000ULL };
    CHECK(gui_cut_marks_flac_chop_command(&both, NULL, tape, cmd, sizeof(cmd)), "command");
#ifdef _WIN32
    const char *want = "flac-chop --gui \"C:/caps/my tape.flac\" --in 20000000 --out 1340000000 --units samples";
#else
    const char *want = "flac-chop --gui 'C:/caps/my tape.flac' --in 20000000 --out 1340000000 --units samples";
#endif
    CHECK(strcmp(cmd, want) == 0, "command text");
    printf("  %s\n", cmd);
    CHECK(gui_cut_marks_flac_chop_command(&both, "", tape, cmd, sizeof(cmd)) && strcmp(cmd, want) == 0,
          "an empty executable means flac-chop");

    // The executable: bare when every shell runs it so, quoted otherwise.
#ifdef _WIN32
    const char *bare[] = {
        "C:\\Users\\tape\\AppData\\Local\\Programs\\FLAC-Chop\\flac-chop.exe",
        "C:\\PROGRA~1\\FLAC-C~1\\FLAC-C~1.EXE",
    };
    const char *quoted[][2] = {
        { "C:\\Program Files\\FLAC-Chop\\flac-chop.exe", "& \"C:\\Program Files\\FLAC-Chop\\flac-chop.exe\" --gui \"" },
        { "C:\\Users\\Jos\xc3\xa9\\flac-chop.exe", "& \"C:\\Users\\Jos\xc3\xa9\\flac-chop.exe\" --gui \"" },
        { "C:\\a,b\\flac-chop.exe", "& \"C:\\a,b\\flac-chop.exe\" --gui \"" },
    };
#else
    const char *bare[] = {
        "/home/tape/Downloads/linux_FLAC-Chop_v1.2.2_x86.AppImage",
        "/Applications/FLAC-Chop.app/Contents/MacOS/FLAC-Chop",
        "/home/jos\xc3\xa9/flac-chop",
    };
    const char *quoted[][2] = {
        { "/opt/My Apps/flac-chop", "'/opt/My Apps/flac-chop' --gui '" },
        { "/opt/a\\b/flac-chop", "'/opt/a\\b/flac-chop' --gui '" },
        { "~/flac-chop", "'~/flac-chop' --gui '" },
        { "/opt/it's/flac-chop", "'/opt/it'\\''s/flac-chop' --gui '" },
    };
#endif
    char prefix[600];
    for (size_t i = 0; i < sizeof(bare) / sizeof(bare[0]); i++) {
        snprintf(prefix, sizeof(prefix), "%s --gui ", bare[i]);
        CHECK(gui_cut_marks_flac_chop_command(&both, bare[i], tape, cmd, sizeof(cmd)) &&
              starts_with(cmd, prefix), "an executable that needs no quotes stays bare");
        if (!starts_with(cmd, prefix)) printf("    got: %s\n", cmd);
    }
    for (size_t i = 0; i < sizeof(quoted) / sizeof(quoted[0]); i++) {
        CHECK(gui_cut_marks_flac_chop_command(&both, quoted[i][0], tape, cmd, sizeof(cmd)) &&
              starts_with(cmd, quoted[i][1]), "an executable that needs quotes is quoted");
        if (!starts_with(cmd, quoted[i][1])) printf("    got: %s\n", cmd);
    }
    printf("  %s\n", cmd);

#ifndef _WIN32
    CHECK(gui_cut_marks_flac_chop_command(&both, NULL, "/caps/it's.flac", cmd, sizeof(cmd)) &&
          strstr(cmd, "'/caps/it'\\''s.flac'") != NULL, "POSIX quote escape");
#endif
#ifdef _WIN32
    // A Windows capture path with spaces and '&' (harrypm's own layout): one
    // quoted word in cmd and in PowerShell, the positions after it.
    const char *win_tape = "L:\\000 RF Captures & Decode Stuff\\Tape_03\\video_rf_20msps.flac";
    CHECK(gui_cut_marks_flac_chop_command(&both, bare[0], win_tape, cmd, sizeof(cmd)) &&
          strstr(cmd, " --gui \"L:\\000 RF Captures & Decode Stuff\\Tape_03\\video_rf_20msps.flac\""
                      " --in 20000000 --out 1340000000 --units samples") != NULL,
          "a Windows path with spaces and & stays one word, positions after it");
    printf("  %s\n", cmd);
#endif
    gui_cut_marks_t in_only = { true, false, 7, 0 };
    CHECK(gui_cut_marks_flac_chop_command(&in_only, NULL, "x.flac", cmd, sizeof(cmd)) &&
          strstr(cmd, "--in 7 --units samples") && !strstr(cmd, "--out"), "IN only");
    gui_cut_marks_t out_only = { false, true, 0, 9 };
    CHECK(gui_cut_marks_flac_chop_command(&out_only, NULL, "x.flac", cmd, sizeof(cmd)) &&
          strstr(cmd, "--gui") && strstr(cmd, " --out 9 --units samples") && !strstr(cmd, "--in"), "OUT only");
    gui_cut_marks_t none = { false, false, 0, 0 };
    CHECK(gui_cut_marks_flac_chop_command(&none, NULL, "x.flac", cmd, sizeof(cmd)) &&
          !strstr(cmd, "--in") && !strstr(cmd, "--out") && strstr(cmd, "--units samples"), "no marks");

    // What the Copy item sends: the set marks as they are, and with none set
    // the playhead as IN, so the copied line always carries a position (it
    // had none then: harrypm 2026-12-21, "the flac chop command still does
    // not have position data").
    bool from_playhead = true;
    gui_cut_marks_t send = gui_cut_marks_for_command(&both, 777, &from_playhead);
    CHECK(!from_playhead && send.has_in && send.has_out && send.in == both.in && send.out == both.out,
          "set marks are sent as they are");
    from_playhead = true;
    send = gui_cut_marks_for_command(&in_only, 777, &from_playhead);
    CHECK(!from_playhead && send.has_in && send.in == 7 && !send.has_out, "IN only is sent as it is");
    from_playhead = true;
    send = gui_cut_marks_for_command(&out_only, 777, &from_playhead);
    CHECK(!from_playhead && !send.has_in && send.has_out && send.out == 9, "OUT only is sent as it is");
    send = gui_cut_marks_for_command(&none, 6441271296ULL, &from_playhead);
    CHECK(from_playhead && send.has_in && send.in == 6441271296ULL && !send.has_out,
          "no marks: the playhead is sent as IN");
    CHECK(gui_cut_marks_flac_chop_command(&send, NULL, "x.flac", cmd, sizeof(cmd)) &&
          strstr(cmd, " --in 6441271296 --units samples") && !strstr(cmd, "--out"),
          "no marks: the line carries the playhead");
    printf("  %s\n", cmd);
    send = gui_cut_marks_for_command(&none, 0, NULL);
    CHECK(send.has_in && send.in == 0 && gui_cut_marks_flac_chop_command(&send, NULL, "x.flac", cmd, sizeof(cmd)) &&
          strstr(cmd, " --in 0 --units samples"), "no marks at the start of the file: --in 0");
    send = gui_cut_marks_for_command(NULL, 5, &from_playhead);
    CHECK(from_playhead && send.has_in && send.in == 5 && !send.has_out, "NULL marks count as none");
    // Every case of marks leaves a position on the line.
    const gui_cut_marks_t *cases[] = { &both, &in_only, &out_only, &none };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        send = gui_cut_marks_for_command(cases[i], 12345, NULL);
        CHECK(gui_cut_marks_flac_chop_command(&send, NULL, "x.flac", cmd, sizeof(cmd)) &&
              (strstr(cmd, " --in ") || strstr(cmd, " --out ")), "the copied line has a position");
    }

    // The buffer edge: the whole line plus its NUL fits, one byte less fails.
    const char *long_exe = quoted[0][0];
    CHECK(gui_cut_marks_flac_chop_command(&both, long_exe, tape, cmd, sizeof(cmd)), "long line");
    const size_t need = strlen(cmd) + 1;
    char edge[512];
    CHECK(gui_cut_marks_flac_chop_command(&both, long_exe, tape, edge, need) && strcmp(edge, cmd) == 0,
          "a buffer of exactly the line's size");
    for (size_t size = 1; size < need; size++) {
        if (gui_cut_marks_flac_chop_command(&both, long_exe, tape, edge, size)) {
            printf("FAIL: a %zu byte buffer took a %zu byte line\n", size, need);
            failures++;
            break;
        }
    }
    CHECK(!gui_cut_marks_flac_chop_command(&both, NULL, "", cmd, sizeof(cmd)), "no file fails");

    locate_tests();

    if (failures) { printf("%d cut marker failure(s)\n", failures); return 1; }
    puts("Cut markers: per-file, IN before OUT, preset binding, FLAC-Chop found, its command ok and never without a position");
    return 0;
}
