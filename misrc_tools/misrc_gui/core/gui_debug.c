/*
 * MISRC GUI - debug mode (--debug, --debug-log <file>)
 *
 * See gui_debug.h. No raylib here: this file includes <windows.h>, whose
 * names clash with raylib's.
 */

#include "gui_debug.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32) || defined(_WIN64)
#include <io.h>
#include <sys/stat.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/utsname.h>
#include <unistd.h>
#endif

#if defined(__x86_64__) || defined(_M_X64)
#define GUI_DEBUG_BUILD_ARCH "x86_64"
#elif defined(__aarch64__) || defined(_M_ARM64)
#define GUI_DEBUG_BUILD_ARCH "arm64"
#elif defined(__i386__) || defined(_M_IX86)
#define GUI_DEBUG_BUILD_ARCH "x86"
#elif defined(__arm__) || defined(_M_ARM)
#define GUI_DEBUG_BUILD_ARCH "arm"
#else
#define GUI_DEBUG_BUILD_ARCH "other"
#endif

bool gui_debug_log_value_ok(const char *value)
{
    return value && value[0] && value[0] != '-';
}

void gui_debug_scan_args(int argc, char **argv, gui_debug_args_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!argv) return;
    for (int i = 1; i < argc; i++) {
        if (!argv[i]) continue;
        if (strcmp(argv[i], "--debug") == 0) {
            out->enabled = true;
        } else if (strcmp(argv[i], "--debug-log") == 0) {
            out->enabled = true;
            if (i + 1 < argc && gui_debug_log_value_ok(argv[i + 1])) {
                out->log_arg_index = ++i;
                out->log_path = argv[i];
            }
        }
    }
}

char **gui_debug_strip_args(int argc, char **argv, int *out_argc)
{
    if (out_argc) *out_argc = 0;
    if (!argv || argc < 1 || !out_argc) return NULL;
    char **copy = calloc((size_t)argc + 1, sizeof(*copy));
    if (!copy) return NULL;
    int kept = 0;
    copy[kept++] = argv[0];
    for (int i = 1; i < argc; i++) {
        if (argv[i] && strcmp(argv[i], "--debug") == 0) continue;
        if (argv[i] && strcmp(argv[i], "--debug-log") == 0) {
            if (i + 1 < argc && gui_debug_log_value_ok(argv[i + 1])) i++;
            continue;
        }
        copy[kept++] = argv[i];
    }
    *out_argc = kept;
    return copy;
}

void gui_debug_enable_env(void)
{
    // misrc_debug_enabled() reads MISRC_GUI_DEBUG first, so a 0 left in the
    // user's environment does not win over the flag.
    static const char *const names[] = {
        "MISRC_GUI_DEBUG",
        "MISRC_DEBUG",
        "MISRC_PAUSED_TRACE",
        "MISRC_STEP_TRACE",
        "MISRC_AUDIO_TRACE",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
#if defined(_WIN32) || defined(_WIN64)
        (void)_putenv_s(names[i], "1");
#else
        (void)setenv(names[i], "1", 1);
#endif
    }
}

bool gui_debug_run_continues(void)
{
    const char *elevated = getenv("MISRC_GUI_ELEVATED");
    return (elevated && strcmp(elevated, "1") == 0) || getenv("MISRC_GL_RESCUE_ACTIVE") != NULL;
}

bool gui_debug_log_absolute(const char *path, char *out, size_t out_cap)
{
    if (!path || !path[0] || !out || out_cap == 0) return false;
    int n;
#if !defined(_WIN32) && !defined(_WIN64)
    if (path[0] != '/') {
        char cwd[4096];
        if (!getcwd(cwd, sizeof(cwd))) return false;
        n = snprintf(out, out_cap, "%s/%s", strcmp(cwd, "/") == 0 ? "" : cwd, path);
        return n > 0 && (size_t)n < out_cap;
    }
#endif
    n = snprintf(out, out_cap, "%s", path);
    return n > 0 && (size_t)n < out_cap;
}

static void debug_set_error(char *err, size_t err_cap, const char *what, const char *path, int code)
{
    if (!err || err_cap == 0) return;
    if (path) snprintf(err, err_cap, "%s %s: %s", what, path, strerror(code));
    else snprintf(err, err_cap, "%s", what);
}

#if defined(_WIN32) || defined(_WIN64)
static wchar_t *debug_wide_path(const char *utf8)
{
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, NULL, 0);
    if (count <= 0) return NULL;
    wchar_t *wide = malloc((size_t)count * sizeof(*wide));
    if (wide && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, wide, count)) {
        free(wide);
        wide = NULL;
    }
    return wide;
}

// Points stream at the log's descriptor. A GUI program started without a
// console has no descriptor behind stdout and stderr, so NUL gives the
// stream one first; with a console or a pipe that step only drops it. Both
// cases then run the same code.
static bool debug_bind_stream(FILE *stream, int log_fd, DWORD std_handle)
{
    if (!freopen("NUL", "w", stream)) return false;
    if (_dup2(log_fd, _fileno(stream)) != 0) return false;
    // No line buffering on Windows: unbuffered, so a crash loses nothing.
    setvbuf(stream, NULL, _IONBF, 0);
    // For code that writes through the Win32 handle (the Magewell driver).
    const intptr_t os_handle = _get_osfhandle(_fileno(stream));
    if (os_handle != -1) SetStdHandle(std_handle, (HANDLE)os_handle);
    return true;
}
#endif

bool gui_debug_log_open(const char *path, bool continued, char *err, size_t err_cap)
{
    if (err && err_cap) err[0] = '\0';
    if (!path || !path[0]) {
        debug_set_error(err, err_cap, "no file name", NULL, 0);
        return false;
    }
#if defined(_WIN32) || defined(_WIN64)
    wchar_t *wide = debug_wide_path(path);
    if (!wide) {
        debug_set_error(err, err_cap, "cannot open", path, EILSEQ);
        return false;
    }
    // One descriptor, shared by both streams: they then share one file
    // position, so their lines follow each other.
    const int fd = _wopen(wide, _O_WRONLY | _O_CREAT | _O_APPEND | _O_TEXT | (continued ? 0 : _O_TRUNC),
                          _S_IREAD | _S_IWRITE);
    const int open_errno = errno;
    free(wide);
    if (fd < 0) {
        debug_set_error(err, err_cap, "cannot open", path, open_errno);
        return false;
    }
    fflush(stdout);
    fflush(stderr);
    const bool out_ok = debug_bind_stream(stdout, fd, STD_OUTPUT_HANDLE);
    const bool err_ok = debug_bind_stream(stderr, fd, STD_ERROR_HANDLE);
    _close(fd);
    if (!out_ok || !err_ok) {
        debug_set_error(err, err_cap, "cannot send the output to the file", NULL, 0);
        return false;
    }
    return true;
#else
    // O_APPEND: the window process and its supervisor (Linux), or a
    // restarted instance, write to the same file without overwriting.
    const int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | (continued ? 0 : O_TRUNC), 0644);
    if (fd < 0) {
        debug_set_error(err, err_cap, "cannot open", path, errno);
        return false;
    }
    fflush(stdout);
    fflush(stderr);
    const bool ok = dup2(fd, STDOUT_FILENO) >= 0 && dup2(fd, STDERR_FILENO) >= 0;
    const int dup_errno = errno;
    if (fd != STDOUT_FILENO && fd != STDERR_FILENO) close(fd);
    if (!ok) {
        debug_set_error(err, err_cap, "cannot send the output to", path, dup_errno);
        return false;
    }
    // A line at a time: stdout (raylib's log) stays in order with stderr,
    // and a crash loses nothing that was printed. stderr is unbuffered.
    setvbuf(stdout, NULL, _IOLBF, 0);
    return true;
#endif
}

static void debug_system_name(char *out, size_t cap)
{
#if defined(_WIN32) || defined(_WIN64)
    // RtlGetVersion: GetVersionEx answers by the program's manifest, not by
    // the system it runs on.
    typedef LONG (WINAPI *debug_rtl_get_version_fn)(OSVERSIONINFOW *);
    OSVERSIONINFOW info;
    memset(&info, 0, sizeof(info));
    info.dwOSVersionInfoSize = sizeof(info);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const FARPROC proc = ntdll ? GetProcAddress(ntdll, "RtlGetVersion") : NULL;
    if (proc && ((debug_rtl_get_version_fn)(void (*)(void))proc)(&info) == 0) {
        snprintf(out, cap, "Windows %lu.%lu build %lu", (unsigned long)info.dwMajorVersion,
                 (unsigned long)info.dwMinorVersion, (unsigned long)info.dwBuildNumber);
    } else {
        snprintf(out, cap, "Windows");
    }
#else
    struct utsname names;
    if (uname(&names) == 0) {
        snprintf(out, cap, "%.64s %.64s %.32s", names.sysname, names.release, names.machine);
    } else {
        snprintf(out, cap, "unknown system");
    }
#endif
}

void gui_debug_print_header(const char *version, int argc, char **argv,
                            const char *log_path, bool continued)
{
    char when[40] = "unknown time";
    const time_t now = time(NULL);
    const struct tm *utc = gmtime(&now);   // called before any thread exists
    if (utc) strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S UTC", utc);
    char system_name[256];
    debug_system_name(system_name, sizeof(system_name));
#if defined(_WIN32) || defined(_WIN64)
    const unsigned long pid = (unsigned long)GetCurrentProcessId();
#else
    const unsigned long pid = (unsigned long)getpid();
#endif

    fprintf(stderr, "[DEBUG] MISRC GUI %s debug log%s\n", version ? version : "",
            continued ? ", continued (the program restarted itself)" : "");
    fprintf(stderr, "[DEBUG] started %s on %s (%s build), process %lu\n", when, system_name,
            GUI_DEBUG_BUILD_ARCH, pid);
    fprintf(stderr, "[DEBUG] command:");
    for (int i = 0; argv && i < argc; i++) {
        const char *arg = argv[i] ? argv[i] : "";
        const char *quote = (!arg[0] || strpbrk(arg, " \t")) ? "\"" : "";
        fprintf(stderr, " %s%s%s", quote, arg, quote);
    }
    fputc('\n', stderr);
    if (log_path) fprintf(stderr, "[DEBUG] log file: %s\n", log_path);
}
