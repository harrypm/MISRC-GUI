/*
 * MISRC GUI - playback cut markers (IN / OUT) for FLAC-Chop
 * See gui_cut_markers.h.
 */

#include "gui_cut_markers.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define CUT_PATH_MAX 1024

typedef struct {
    gui_cut_marks_t marks;
    char path[CUT_PATH_MAX];   // file the marks belong to
    bool preset;               // --markers: adopt the first file shown
} cut_channel_t;

static cut_channel_t s_cut[2];

static cut_channel_t *cut_channel(int ch) {
    return &s_cut[ch == 1 ? 1 : 0];
}

gui_cut_marks_t gui_cut_marks_get(int ch, const char *path) {
    cut_channel_t *c = cut_channel(ch);
    gui_cut_marks_t none = {0};
    if (!path || !path[0]) return none;
    if (c->preset) {
        snprintf(c->path, sizeof(c->path), "%s", path);
        c->preset = false;
    }
    if (strcmp(c->path, path) != 0) return none;
    return c->marks;
}

gui_cut_set_result_t gui_cut_marks_set(int ch, const char *path, bool out_mark, uint64_t pos) {
    cut_channel_t *c = cut_channel(ch);
    if (!path || !path[0]) return GUI_CUT_SET_OK;
    if (c->preset || strcmp(c->path, path) != 0) {
        memset(&c->marks, 0, sizeof(c->marks));
        snprintf(c->path, sizeof(c->path), "%s", path);
        c->preset = false;
    }
    gui_cut_set_result_t r = GUI_CUT_SET_OK;
    if (out_mark) {
        if (c->marks.has_in && pos <= c->marks.in) {
            c->marks.has_in = false;
            r = GUI_CUT_SET_DROPPED_OTHER;
        }
        c->marks.has_out = true;
        c->marks.out = pos;
    } else {
        if (c->marks.has_out && pos >= c->marks.out) {
            c->marks.has_out = false;
            r = GUI_CUT_SET_DROPPED_OTHER;
        }
        c->marks.has_in = true;
        c->marks.in = pos;
    }
    return r;
}

void gui_cut_marks_clear(int ch) {
    cut_channel_t *c = cut_channel(ch);
    memset(&c->marks, 0, sizeof(c->marks));
    c->preset = false;
}

void gui_cut_marks_preset(int ch, uint64_t in, uint64_t out) {
    cut_channel_t *c = cut_channel(ch);
    memset(c, 0, sizeof(*c));
    c->marks.has_in = in != UINT64_MAX;
    c->marks.in = c->marks.has_in ? in : 0;
    c->marks.has_out = out != UINT64_MAX;
    c->marks.out = c->marks.has_out ? out : 0;
    if (c->marks.has_in && c->marks.has_out && c->marks.out <= c->marks.in) c->marks.has_out = false;
    c->preset = true;
}

gui_cut_marks_t gui_cut_marks_for_command(const gui_cut_marks_t *m, uint64_t playhead,
                                          bool *from_playhead) {
    gui_cut_marks_t send = {0};
    if (m) send = *m;
    const bool none = !send.has_in && !send.has_out;
    if (none) {
        send.has_in = true;
        send.in = playhead;
    }
    if (from_playhead) *from_playhead = none;
    return send;
}

// ---- Where FLAC-Chop is installed ------------------------------------------

static bool cut_copy(char *buf, size_t size, const char *s) {
    const size_t n = strlen(s);
    if (n >= size) return false;
    memcpy(buf, s, n + 1);
    return true;
}

// True when s runs as one word without quotes in the host shells: sh on
// POSIX, where '\' escapes; cmd and PowerShell on Windows, where '\' is the
// separator, ',' makes an array, '@' splats, and curly quotes are quotes,
// so Windows keeps to ASCII. '~' only expands at the start of a word.
static bool cut_is_bare_word(const char *s) {
    if (!s[0] || s[0] == '~') return false;
    for (const char *p = s; *p; p++) {
        const unsigned char c = (unsigned char)*p;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  strchr("/._-+:~", c) != NULL;
#ifdef _WIN32
        ok = ok || c == '\\';
#else
        ok = ok || c >= 0x80;
#endif
        if (!ok) return false;
    }
    return true;
}

#ifdef _WIN32
static bool cut_utf8(const wchar_t *w, char *buf, size_t size) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, (int)size, NULL, NULL);
    return n > 0;
}

static bool cut_win_is_file(const wchar_t *w) {
    const DWORD a = GetFileAttributesW(w);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// A found executable as a path cmd and PowerShell both run without quotes:
// the 8.3 form when the real path needs quoting (a space, a non-ASCII
// letter) and the volume keeps short names. Otherwise the real path, which
// the command then writes as & "<exe>".
static bool cut_win_take(const wchar_t *w, char *buf, size_t size) {
    if (!cut_win_is_file(w) || !cut_utf8(w, buf, size)) return false;
    if (cut_is_bare_word(buf)) return true;
    wchar_t s[MAX_PATH];
    char short_utf8[MAX_PATH * 3];
    const DWORD n = GetShortPathNameW(w, s, MAX_PATH);
    if (n > 0 && n < MAX_PATH && cut_utf8(s, short_utf8, sizeof(short_utf8)) &&
        cut_is_bare_word(short_utf8)) {
        return cut_copy(buf, size, short_utf8);
    }
    return true;
}

// <env var>\<tail>, when the variable is set.
static bool cut_win_try_env(const wchar_t *var, const wchar_t *tail, char *buf, size_t size) {
    const wchar_t *base = _wgetenv(var);
    if (!base || !base[0]) return false;
    wchar_t w[MAX_PATH * 2];
    if (_snwprintf(w, MAX_PATH * 2, L"%ls\\%ls", base, tail) < 0) return false;
    w[MAX_PATH * 2 - 1] = L'\0';
    return cut_win_take(w, buf, size);
}
#else
static bool cut_posix_is_exec(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode) && access(p, X_OK) == 0;
}

static bool cut_on_path(const char *name) {
    const char *path = getenv("PATH");
    if (!path) return false;
    char dir[1024], full[1300];
    while (*path) {
        const char *end = strchr(path, ':');
        const size_t n = end ? (size_t)(end - path) : strlen(path);
        if (n > 0 && n < sizeof(dir)) {
            memcpy(dir, path, n);
            dir[n] = '\0';
            snprintf(full, sizeof(full), "%s/%s", dir, name);
            if (cut_posix_is_exec(full)) return true;
        }
        if (!end) break;
        path = end + 1;
    }
    return false;
}

#ifndef __APPLE__
// The newest executable *FLAC-Chop*.AppImage in dir (case ignored).
static void cut_find_appimage(const char *dir, char *best, size_t size, time_t *best_mtime) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const char *name = e->d_name;
        const size_t n = strlen(name);
        if (n < 9 || strcasecmp(name + n - 9, ".AppImage") != 0) continue;
        bool match = false;
        for (const char *p = name; *p && !match; p++) match = strncasecmp(p, "flac-chop", 9) == 0;
        if (!match) continue;
        char full[1300];
        if (snprintf(full, sizeof(full), "%s/%s", dir, name) >= (int)sizeof(full)) continue;
        struct stat st;
        if (!cut_posix_is_exec(full) || stat(full, &st) != 0) continue;
        if (best[0] && st.st_mtime <= *best_mtime) continue;
        if (cut_copy(best, size, full)) *best_mtime = st.st_mtime;
    }
    closedir(d);
}
#endif
#endif

bool gui_cut_flac_chop_locate(const char *configured, char *buf, size_t size) {
    if (!buf || size == 0) return false;
    buf[0] = '\0';
#ifdef _WIN32
    if (configured && configured[0]) {
        // Made absolute: the command runs in a terminal's folder, not ours.
        wchar_t w[MAX_PATH * 2], full[MAX_PATH * 2];
        if (MultiByteToWideChar(CP_UTF8, 0, configured, -1, w, MAX_PATH * 2) > 0) {
            const DWORD n = GetFullPathNameW(w, MAX_PATH * 2, full, NULL);
            if (n > 0 && n < MAX_PATH * 2 && cut_win_take(full, buf, size)) return true;
        }
    }
    if (cut_win_try_env(L"LOCALAPPDATA", L"Programs\\FLAC-Chop\\flac-chop.exe", buf, size)) return true;
    if (cut_win_try_env(L"ProgramFiles", L"FLAC-Chop\\flac-chop.exe", buf, size)) return true;
    // PATH only: a NULL search path would also take MISRC's own folder and
    // the system folders, which a terminal does not look in.
    const wchar_t *path_env = _wgetenv(L"PATH");
    wchar_t found[MAX_PATH];
    if (path_env && path_env[0] &&
        SearchPathW(path_env, L"flac-chop.exe", NULL, MAX_PATH, found, NULL) > 0) {
        return cut_copy(buf, size, "flac-chop");
    }
#else
    const char *home = getenv("HOME");
    char p[1300];
    if (configured && configured[0]) {
        // Made absolute: the command runs in a terminal's folder, not ours.
        char abs_cfg[1300], cwd[1024];
        if (configured[0] != '/' && getcwd(cwd, sizeof(cwd)) &&
            snprintf(abs_cfg, sizeof(abs_cfg), "%s/%s", cwd, configured) < (int)sizeof(abs_cfg)) {
            configured = abs_cfg;
        }
#ifdef __APPLE__
        const size_t n = strlen(configured);
        if (n > 4 && strcmp(configured + n - 4, ".app") == 0 &&
            snprintf(p, sizeof(p), "%s/Contents/MacOS/FLAC-Chop", configured) < (int)sizeof(p) &&
            cut_posix_is_exec(p)) return cut_copy(buf, size, p);
#endif
        if (cut_posix_is_exec(configured) && cut_copy(buf, size, configured)) return true;
    }
#ifdef __APPLE__
    if (cut_posix_is_exec("/Applications/FLAC-Chop.app/Contents/MacOS/FLAC-Chop")) {
        return cut_copy(buf, size, "/Applications/FLAC-Chop.app/Contents/MacOS/FLAC-Chop");
    }
    if (home && snprintf(p, sizeof(p), "%s/Applications/FLAC-Chop.app/Contents/MacOS/FLAC-Chop", home) <
                    (int)sizeof(p) && cut_posix_is_exec(p)) return cut_copy(buf, size, p);
#endif
    if (cut_on_path("flac-chop")) return cut_copy(buf, size, "flac-chop");
#ifndef __APPLE__
    char best[1300] = "";
    time_t best_mtime = 0;
    const char *own = getenv("APPIMAGE");   // MISRC's own AppImage
    if (own && own[0]) {
        char dir[1300];
        if (cut_copy(dir, sizeof(dir), own)) {
            char *slash = strrchr(dir, '/');
            if (slash && slash != dir) {
                *slash = '\0';
                cut_find_appimage(dir, best, sizeof(best), &best_mtime);
            }
        }
    }
    if (home) {
        if (snprintf(p, sizeof(p), "%s/Applications", home) < (int)sizeof(p)) {
            cut_find_appimage(p, best, sizeof(best), &best_mtime);
        }
        if (snprintf(p, sizeof(p), "%s/Downloads", home) < (int)sizeof(p)) {
            cut_find_appimage(p, best, sizeof(best), &best_mtime);
        }
    }
    if (best[0] && cut_copy(buf, size, best)) return true;
#endif
#endif
    (void)cut_copy(buf, size, "flac-chop");
    return false;
}

// ---- The command ------------------------------------------------------------

static bool cut_append(char *buf, size_t size, size_t *len, const char *s) {
    const size_t n = strlen(s);
    if (*len + n >= size) return false;
    memcpy(buf + *len, s, n + 1);
    *len += n;
    return true;
}

// Append src quoted for the host shell; false when it does not fit.
static bool cut_append_quoted(char *buf, size_t size, size_t *len, const char *src) {
#ifdef _WIN32
    // Windows paths cannot contain '"'.
    int n = snprintf(buf + *len, size - *len, "\"%s\"", src);
    if (n < 0 || (size_t)n >= size - *len) return false;
    *len += (size_t)n;
    return true;
#else
    // POSIX: '...' with each ' written as '\''.
    if (*len + 1 >= size) return false;
    buf[(*len)++] = '\'';
    for (const char *p = src; *p; p++) {
        const char *piece = *p == '\'' ? "'\\''" : NULL;
        size_t pn = piece ? 4 : 1;
        if (*len + pn + 1 >= size) return false;
        if (piece) {
            memcpy(buf + *len, piece, pn);
        } else {
            buf[*len] = *p;
        }
        *len += pn;
    }
    if (*len + 2 > size) return false;
    buf[(*len)++] = '\'';
    buf[*len] = '\0';
    return true;
#endif
}

static bool cut_build_command(const gui_cut_marks_t *m, const char *exe, const char *path,
                              char *buf, size_t size) {
    size_t len = 0;
    char num[40];
    if (cut_is_bare_word(exe)) {
        if (!cut_append(buf, size, &len, exe)) return false;
    } else {
#ifdef _WIN32
        // cmd runs "<exe>" args, PowerShell only & "<exe>" args: PowerShell
        // is the Windows Terminal default.
        if (!cut_append(buf, size, &len, "& ")) return false;
#endif
        if (!cut_append_quoted(buf, size, &len, exe)) return false;
    }
    if (!cut_append(buf, size, &len, " --gui ") || !cut_append_quoted(buf, size, &len, path)) return false;
    if (m && m->has_in) {
        snprintf(num, sizeof(num), " --in %" PRIu64, m->in);
        if (!cut_append(buf, size, &len, num)) return false;
    }
    if (m && m->has_out) {
        snprintf(num, sizeof(num), " --out %" PRIu64, m->out);
        if (!cut_append(buf, size, &len, num)) return false;
    }
    return cut_append(buf, size, &len, " --units samples");
}

bool gui_cut_marks_flac_chop_command(const gui_cut_marks_t *m, const char *exe,
                                     const char *path, char *buf, size_t size) {
    if (!buf || size == 0) return false;
    buf[0] = '\0';
    if (!path || !path[0]) return false;
    if (!exe || !exe[0]) exe = "flac-chop";
    if (cut_build_command(m, exe, path, buf, size)) return true;
    buf[0] = '\0';   // never a cut-off line
    return false;
}
