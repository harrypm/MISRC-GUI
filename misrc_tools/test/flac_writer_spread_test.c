/*
 * Low-power systems (common/threading.h core policy): the capture's FLAC
 * writer thread keeps to the fast cluster, and libFLAC's encoder workers -
 * which libFLAC starts inside the first process() calls and which inherit
 * the calling thread's affinity - run on every core (flac_writer.c,
 * thrd_flac_worker_mask).
 *
 * harrypm 2026-12-04: "ARM64 boards and low power systems that are not
 * android should try and make use of all cores fast and slow diving up the
 * tasks approparly".
 *
 * A synthetic policy stands in for a big.LITTLE board on any Linux machine
 * with 4+ CPUs: two CPUs are "the fast cluster". Control case: a desktop
 * policy (no worker spread), where the workers stay with the writer.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE  /* cpu_set_t, pthread_*affinity_np */
#endif
#include "../common/threading.h"
#include "../common/flac_writer.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "line %d: %s\n", __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

enum { MAX_TASKS = 256, SAMPLES = 1048576, THREADS = 4 };

static int list_tasks(pid_t *tids) {
    int n = 0;
    DIR *dir = opendir("/proc/self/task");
    CHECK(dir != NULL);
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL && n < MAX_TASKS) {
        if (entry->d_name[0] != '.') tids[n++] = (pid_t)atoi(entry->d_name);
    }
    closedir(dir);
    return n;
}

static int contains(const pid_t *tids, int n, pid_t tid) {
    for (int i = 0; i < n; i++) {
        if (tids[i] == tid) return 1;
    }
    return 0;
}

typedef struct {
    cpu_set_t fast;
    cpu_set_t expect_workers;
    int workers_checked;
} run_t;

static void *writer_thread(void *arg) {
    run_t *run = arg;
    pid_t before[MAX_TASKS], after[MAX_TASKS];
    /* the capture writer: on the fast cluster, as thrd_set_priority() puts it */
    CHECK(pthread_setaffinity_np(pthread_self(), sizeof(run->fast), &run->fast) == 0);

    FILE *file = tmpfile();
    CHECK(file != NULL);
    flac_writer_config_t config = flac_writer_default_config();
    config.bits_per_sample = 16;
    config.num_threads = THREADS;
    flac_writer_t *writer = flac_writer_create_stream(file, &config);
    CHECK(writer != NULL);
    int32_t *samples = malloc(SAMPLES * sizeof(int32_t));
    CHECK(samples != NULL);
    uint32_t state = 1;
    for (int i = 0; i < SAMPLES; i++) {
        state = state * 1664525u + 1013904223u;
        samples[i] = (int16_t)(state >> 16);
    }

    int n_before = list_tasks(before);
    CHECK(flac_writer_process(writer, samples, SAMPLES) == SAMPLES);
    int n_after = list_tasks(after);

    /* the writer is back on its own CPUs */
    cpu_set_t own;
    CHECK(pthread_getaffinity_np(pthread_self(), sizeof(own), &own) == 0);
    CHECK(CPU_EQUAL(&own, &run->fast));

    /* libFLAC's workers: the threads that process() started */
    for (int i = 0; i < n_after; i++) {
        if (contains(before, n_before, after[i])) continue;
        cpu_set_t mask;
        CHECK(sched_getaffinity(after[i], sizeof(mask), &mask) == 0);
        CHECK(CPU_EQUAL(&mask, &run->expect_workers));
        run->workers_checked++;
    }
    /* more frames after the window: no new threads, writer still pinned */
    CHECK(flac_writer_process(writer, samples, SAMPLES) == SAMPLES);
    CHECK(pthread_getaffinity_np(pthread_self(), sizeof(own), &own) == 0);
    CHECK(CPU_EQUAL(&own, &run->fast));
    CHECK(flac_writer_finish(writer) == FLAC_WRITER_OK);
    fclose(file);
    free(samples);
    return NULL;
}

static int run_case(run_t *run) {
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, writer_thread, run) == 0);
    CHECK(pthread_join(thread, NULL) == 0);
    return run->workers_checked;
}

int main(void) {
    cpu_set_t allowed;
    CHECK(sched_getaffinity(0, sizeof(allowed), &allowed) == 0);
    if (CPU_COUNT(&allowed) < 4) {
        puts("SKIP: needs 4 CPUs");
        return 77;
    }
    run_t run;
    memset(&run, 0, sizeof(run));
    CPU_ZERO(&run.fast);
    for (int cpu = 0, picked = 0; cpu < CPU_SETSIZE && picked < 2; cpu++) {
        if (CPU_ISSET(cpu, &allowed)) {
            CPU_SET(cpu, &run.fast);
            picked++;
        }
    }

    /* a low-power policy: hot path on the two "fast" CPUs, FLAC workers on
     * every allowed CPU */
    pthread_mutex_lock(&misrc_thrd_core_policy_lock);
    memset(&misrc_thrd_core_policy_state, 0, sizeof(misrc_thrd_core_policy_state));
    misrc_thrd_core_policy_state.ready = 1;
    misrc_thrd_core_policy_state.low_power = 1;
    misrc_thrd_core_policy_state.core_mask = run.fast;
    misrc_thrd_core_policy_state.core_count = 2;
    misrc_thrd_core_policy_state.worker_mask = allowed;
    misrc_thrd_core_policy_state.worker_count = CPU_COUNT(&allowed);
    pthread_mutex_unlock(&misrc_thrd_core_policy_lock);
    run.expect_workers = allowed;
    CHECK(run_case(&run) == THREADS - 1);

    /* a desktop policy: no spread, the workers stay with the writer */
    pthread_mutex_lock(&misrc_thrd_core_policy_lock);
    misrc_thrd_core_policy_state.low_power = 0;
    misrc_thrd_core_policy_state.worker_count = 0;
    CPU_ZERO(&misrc_thrd_core_policy_state.worker_mask);
    pthread_mutex_unlock(&misrc_thrd_core_policy_lock);
    run.expect_workers = run.fast;
    run.workers_checked = 0;
    CHECK(run_case(&run) == THREADS - 1);

    puts("FLAC worker spread: on low-power systems libFLAC's workers run on every core while the "
         "writer keeps to the fast cluster; on desktops they stay with the writer passed");
    return 0;
}
