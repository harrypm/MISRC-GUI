/*
 * rtkit priority fallback (common/thread_rtkit.c): a capture thread that
 * may not lower its own nice level gets it through rtkit.
 *
 * Needs the desktop's rtkit-daemon and an active local session (polkit
 * allow_active). Without them - CI runners, SSH sessions, systems without
 * libsystemd - the test reports skipped (exit 77), not failed.
 */
#include "../common/threading.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

int misrc_thrd_rtkit_raise_sync(pid_t tid, int nice_target, char *why, size_t why_size);

#define SKIP 77

static int thread_nice(pid_t tid)
{
    errno = 0;
    int value = getpriority(PRIO_PROCESS, (id_t)tid);
    return errno == 0 ? value : 100;
}

static void wait_ms(int ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

typedef struct {
    pid_t tid;
    int nice_seen;
} capture_thread_result;

/* a capture thread as the GUI has them: asks for CRITICAL for itself */
static void *capture_thread(void *arg)
{
    capture_thread_result *result = (capture_thread_result *)arg;
    result->tid = thrd_current_tid();
    thrd_set_priority(THRD_PRIORITY_CRITICAL);
    /* the request is answered on another thread: wait for it */
    for (int i = 0; i < 100 && thread_nice(result->tid) != -15; i++) {
        wait_ms(10);
    }
    result->nice_seen = thread_nice(result->tid);
    return NULL;
}

int main(void)
{
    char why[256];
    pid_t self = thrd_current_tid();

    /* can this account lower a nice level by itself? then rtkit is not
     * needed and the fallback never runs */
    if (setpriority(PRIO_PROCESS, (id_t)self, -1) == 0) {
        puts("SKIP: this account may lower nice levels itself (CAP_SYS_NICE / RLIMIT_NICE)");
        return SKIP;
    }

    /* rtkit reachable and willing? (a synchronous probe on a helper thread
     * would be the same call; this thread is the simplest target) */
    int r = misrc_thrd_rtkit_raise_sync(self, -5, why, sizeof(why));
    if (r < 0) {
        printf("SKIP: rtkit unavailable or refused: %s\n", why[0] ? why : "(no reason)");
        return SKIP;
    }
    if (thread_nice(self) != -5) {
        fprintf(stderr, "FAIL: rtkit granted nice -5 but the thread is at %d\n", thread_nice(self));
        return EXIT_FAILURE;
    }

    /* the GUI's path: thrd_set_priority(CRITICAL) in a fresh thread, EPERM
     * from setpriority, the async rtkit request, nice -15 */
    capture_thread_result result = {0, 100};
    pthread_t thread;
    if (pthread_create(&thread, NULL, capture_thread, &result) != 0) {
        fprintf(stderr, "FAIL: pthread_create\n");
        return EXIT_FAILURE;
    }
    pthread_join(thread, NULL);
    if (result.nice_seen != -15) {
        fprintf(stderr, "FAIL: capture thread %d is at nice %d, not -15\n",
                (int)result.tid, result.nice_seen);
        return EXIT_FAILURE;
    }

    /* back to normal is always allowed (capture stop: nice 0) */
    if (setpriority(PRIO_PROCESS, (id_t)self, 0) != 0 || thread_nice(self) != 0) {
        fprintf(stderr, "FAIL: could not return to nice 0\n");
        return EXIT_FAILURE;
    }
    puts("rtkit: a capture thread without CAP_SYS_NICE reaches nice -15 through thrd_set_priority passed");
    return 0;
}
