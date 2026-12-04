/*
 * rtkit (RealtimeKit) priority requests for MISRC GUI threads.
 *
 * A desktop user normally may not lower a nice level (RLIMIT_NICE 0, no
 * CAP_SYS_NICE), so thrd_set_priority()'s elevation of the capture threads
 * failed silently and they ran at nice 0, level with every other program on
 * the machine: a busy recorder next to MISRC (vrecord's FFV1 encode and
 * preview) could hold a CPU the USB callback thread was waiting for, and the
 * MS2130 dropped frames. rtkit is the desktop's priority broker (PulseAudio
 * and PipeWire get their priority from it); its polkit policy lets an active
 * local session raise its own threads to rtkit's MinNiceLevel (-15) with no
 * password.
 *
 * Nice levels only: rtkit's realtime grant needs RLIMIT_RTTIME on the
 * process, and a capture thread overrunning it would be killed by SIGXCPU.
 *
 * Reached over the system D-Bus through libsystemd's sd-bus, loaded at run
 * time: no build dependency, and a system without libsystemd or rtkit keeps
 * the thread as it is. Each request runs on a short-lived detached thread,
 * so the requesting thread (a USB callback included) never waits on D-Bus.
 *
 * rtkit marks a raised thread SCHED_RESET_ON_FORK: threads and processes it
 * creates start at nice 0, so every capture thread asks for itself (as each
 * already calls thrd_set_priority()).
 */
#include "threading.h"

#if MISRC_THRD_RTKIT

#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct rtkit_sd_bus rtkit_sd_bus;
typedef struct rtkit_sd_bus_message rtkit_sd_bus_message;
/* sd_bus_error's public layout (sd-bus.h, stable ABI) */
typedef struct {
    const char *name;
    const char *message;
    int need_free;
} rtkit_sd_bus_error;

typedef struct {
    int (*open_system)(rtkit_sd_bus **bus);
    int (*set_method_call_timeout)(rtkit_sd_bus *bus, uint64_t usec);
    int (*call_method)(rtkit_sd_bus *bus, const char *destination, const char *path,
                       const char *interface, const char *member, rtkit_sd_bus_error *error,
                       rtkit_sd_bus_message **reply, const char *types, ...);
    rtkit_sd_bus *(*flush_close_unref)(rtkit_sd_bus *bus);
    rtkit_sd_bus_message *(*message_unref)(rtkit_sd_bus_message *message);
    void (*error_free)(rtkit_sd_bus_error *error);
} rtkit_sd_bus_api;

typedef struct {
    pid_t tid;
    int nice_target;
} rtkit_request;

static pthread_once_t s_load_once = PTHREAD_ONCE_INIT;
static rtkit_sd_bus_api s_api;
static bool s_api_ready;
static atomic_int s_fail_logged;

/* dlsym's object pointer into a function pointer, without type punning */
static void rtkit_sym(void *lib, const char *name, void *fn, size_t fn_size)
{
    void *sym = dlsym(lib, name);
    if (fn_size == sizeof(sym)) {
        memcpy(fn, &sym, sizeof(sym));
    }
}

static void rtkit_load(void)
{
    void *lib = dlopen("libsystemd.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        return;
    }
    rtkit_sym(lib, "sd_bus_open_system", &s_api.open_system, sizeof(s_api.open_system));
    rtkit_sym(lib, "sd_bus_set_method_call_timeout", &s_api.set_method_call_timeout,
              sizeof(s_api.set_method_call_timeout));
    rtkit_sym(lib, "sd_bus_call_method", &s_api.call_method, sizeof(s_api.call_method));
    rtkit_sym(lib, "sd_bus_flush_close_unref", &s_api.flush_close_unref,
              sizeof(s_api.flush_close_unref));
    rtkit_sym(lib, "sd_bus_message_unref", &s_api.message_unref, sizeof(s_api.message_unref));
    rtkit_sym(lib, "sd_bus_error_free", &s_api.error_free, sizeof(s_api.error_free));
    /* the timeout call is required: without it a hung bus would hold the
     * request thread for sd-bus's 25 s default */
    s_api_ready = s_api.open_system && s_api.set_method_call_timeout && s_api.call_method &&
                  s_api.flush_close_unref && s_api.message_unref && s_api.error_free;
    if (!s_api_ready) {
        dlclose(lib);
    }
}

static int rtkit_call(pid_t tid, int nice_target, char *why, size_t why_size)
{
    rtkit_sd_bus *bus = NULL;
    rtkit_sd_bus_message *reply = NULL;
    rtkit_sd_bus_error error = {NULL, NULL, 0};
    int r = s_api.open_system(&bus);
    if (r < 0) {
        snprintf(why, why_size, "system bus: %s", strerror(-r));
        return r;
    }
    (void)s_api.set_method_call_timeout(bus, 500000);  /* 0.5 s */
    /* rtkit takes the caller's PID from the bus connection, which this
     * process opened, and checks the thread is one of its own */
    r = s_api.call_method(bus, "org.freedesktop.RealtimeKit1", "/org/freedesktop/RealtimeKit1",
                          "org.freedesktop.RealtimeKit1", "MakeThreadHighPriority",
                          &error, &reply, "ti", (uint64_t)tid, (int32_t)nice_target);
    if (r < 0) {
        snprintf(why, why_size, "%s", error.message ? error.message : strerror(-r));
    }
    s_api.error_free(&error);
    if (reply) {
        s_api.message_unref(reply);
    }
    s_api.flush_close_unref(bus);
    return r;
}

static void *rtkit_request_thread(void *arg)
{
    rtkit_request request = *(rtkit_request *)arg;
    char why[192] = {0};
    free(arg);
    if (rtkit_call(request.tid, request.nice_target, why, sizeof(why)) >= 0) {
        fprintf(stderr, "[THREAD] rtkit: thread %d raised to nice %d\n",
                (int)request.tid, request.nice_target);
    } else if (atomic_exchange(&s_fail_logged, 1) == 0) {
        fprintf(stderr, "[THREAD] rtkit could not raise thread %d to nice %d: %s\n",
                (int)request.tid, request.nice_target, why);
    }
    return NULL;
}

static uint64_t rtkit_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* Synchronous request, for test/thread_rtkit_test.c: rtkit's answer (>= 0
 * granted) and, on refusal, why. */
int misrc_thrd_rtkit_raise_sync(pid_t tid, int nice_target, char *why, size_t why_size)
{
    if (why && why_size) {
        why[0] = '\0';
    }
    if (tid <= 0 || nice_target >= 0) {
        return -1;
    }
    pthread_once(&s_load_once, rtkit_load);
    if (!s_api_ready) {
        if (why && why_size) {
            snprintf(why, why_size, "libsystemd.so.0 (sd-bus) not available");
        }
        return -1;
    }
    char scratch[8];
    return rtkit_call(tid, nice_target, why ? why : scratch, why ? why_size : sizeof(scratch));
}

int misrc_thrd_rtkit_raise(pid_t tid, int nice_target)
{
    /* one request in flight per thread: a second thrd_set_priority() before
     * rtkit has answered would only repeat it (rtkit rate-limits a user) */
    static __thread uint64_t s_last_request_ms;
    static __thread int s_last_request_nice = 1;
    rtkit_request *request;
    pthread_attr_t attr;
    pthread_t thread;
    uint64_t now;
    int rc;

    if (tid <= 0 || nice_target >= 0) {
        return -1;
    }
    now = rtkit_now_ms();
    if (s_last_request_nice == nice_target && now - s_last_request_ms < 1000u) {
        return 0;
    }
    pthread_once(&s_load_once, rtkit_load);
    if (!s_api_ready) {
        return -1;
    }
    request = (rtkit_request *)malloc(sizeof(*request));
    if (!request) {
        return -1;
    }
    request->tid = tid;
    request->nice_target = nice_target;
    if (pthread_attr_init(&attr) != 0) {
        free(request);
        return -1;
    }
    (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    rc = pthread_create(&thread, &attr, rtkit_request_thread, request);
    (void)pthread_attr_destroy(&attr);
    if (rc != 0) {
        free(request);
        return -1;
    }
    s_last_request_ms = now;
    s_last_request_nice = nice_target;
    return 0;
}

#endif /* MISRC_THRD_RTKIT */
