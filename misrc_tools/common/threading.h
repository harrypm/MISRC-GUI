/*
 * MISRC Common - Platform-Agnostic Threading and Timing Primitives
 *
 * Provides a unified threading and timing API for Windows and POSIX systems.
 * For GUI code, avoids including windows.h to prevent conflicts with raylib.
 */

#ifndef MISRC_THREADING_H
#define MISRC_THREADING_H

#include <stdint.h>

#ifdef _WIN32
  #include <process.h>

  typedef void* thrd_t;
  typedef unsigned (__stdcall *thrd_start_t)(void*);

  #define thrd_success 0

  #define thrd_create(a,b,c) \
    (((*(a)=(thrd_t)_beginthreadex(NULL,0,(thrd_start_t)b,c,0,NULL))==0)?-1:thrd_success)

  /* Windows constants - define if not already defined (avoids windows.h) */
  #ifndef INFINITE
    #define INFINITE 0xFFFFFFFF
  #endif
  #ifndef WAIT_OBJECT_0
    #define WAIT_OBJECT_0 0
  #endif

  /* Thread join implementation that avoids windows.h */
  static inline int thrd_join_impl(thrd_t t, int *res) {
    /* Forward declare Windows API functions to avoid including windows.h */
    extern __declspec(dllimport) unsigned long __stdcall WaitForSingleObject(void*, unsigned long);
    extern __declspec(dllimport) int __stdcall GetExitCodeThread(void*, unsigned long*);
    extern __declspec(dllimport) int __stdcall CloseHandle(void*);

    unsigned long exitcode = 0;
    if (WaitForSingleObject(t, INFINITE) != WAIT_OBJECT_0) return -1;
    GetExitCodeThread(t, &exitcode);
    if (res) *res = (int)exitcode;
    CloseHandle(t);
    return thrd_success;
  }
  #define thrd_join(a,b) thrd_join_impl(a,b)

  static inline void thrd_detach(thrd_t thread) {
    extern __declspec(dllimport) int __stdcall CloseHandle(void*);
    CloseHandle(thread);
  }

  /* Sleep for milliseconds */
  static inline void thrd_sleep_ms(int ms) {
    extern __declspec(dllimport) void __stdcall Sleep(unsigned long);
    Sleep((unsigned long)ms);
  }

  /* Alias for compatibility with CLI code */
  #define sleep_ms(x) thrd_sleep_ms(x)

  /* Core policy (see the POSIX branch): Linux only. */
  static inline int thrd_system_is_low_power(void) { return 0; }

  /* Thread priority constants */
  #define THRD_PRIORITY_NORMAL    0
  #define THRD_PRIORITY_ABOVE     1
  #define THRD_PRIORITY_HIGH      2
  #define THRD_PRIORITY_CRITICAL  3
  static inline int thrd_create_with_priority(thrd_t *thread,
                                              int (*func)(void *),
                                              void *arg,
                                              int priority) {
    (void)priority;
    return (((*thread = (thrd_t)_beginthreadex(NULL, 0, (thrd_start_t)func, arg, 0, NULL)) == 0)
            ? -1
            : thrd_success);
  }

  /* Set thread priority for current thread */
  static inline void thrd_set_priority(int priority) {
    extern __declspec(dllimport) void* __stdcall GetCurrentThread(void);
    extern __declspec(dllimport) int __stdcall SetThreadPriority(void*, int);
    /* Windows thread priorities: NORMAL=0, ABOVE_NORMAL=1, HIGHEST=2, TIME_CRITICAL=15 */
    int winprio = 0;  /* THREAD_PRIORITY_NORMAL */
    if (priority == THRD_PRIORITY_ABOVE) winprio = 1;          /* THREAD_PRIORITY_ABOVE_NORMAL */
    else if (priority == THRD_PRIORITY_HIGH) winprio = 2;      /* THREAD_PRIORITY_HIGHEST */
    else if (priority >= THRD_PRIORITY_CRITICAL) winprio = 15; /* THREAD_PRIORITY_TIME_CRITICAL */
    SetThreadPriority(GetCurrentThread(), winprio);
  }

  /* Process priority constants */
  #define PROC_PRIORITY_NORMAL      0
  #define PROC_PRIORITY_ABOVE       1
  #define PROC_PRIORITY_HIGH        2
  #define PROC_PRIORITY_CRITICAL    3

  /* Set process priority class - affects all threads including library-spawned ones */
  static inline void proc_set_priority(int priority) {
    extern __declspec(dllimport) void* __stdcall GetCurrentProcess(void);
    extern __declspec(dllimport) int __stdcall SetPriorityClass(void*, unsigned long);
    /* Windows priority classes */
    unsigned long prio_class = 0x00000020;  /* NORMAL_PRIORITY_CLASS */
    if (priority == PROC_PRIORITY_ABOVE) prio_class = 0x00008000;          /* ABOVE_NORMAL_PRIORITY_CLASS */
    else if (priority == PROC_PRIORITY_HIGH) prio_class = 0x00000080;      /* HIGH_PRIORITY_CLASS */
    else if (priority >= PROC_PRIORITY_CRITICAL) prio_class = 0x00000100;  /* REALTIME_PRIORITY_CLASS */
    SetPriorityClass(GetCurrentProcess(), prio_class);
  }

  /* Get current time in milliseconds (for timeouts, elapsed time tracking) */
  static inline uint64_t get_time_ms(void) {
    extern __declspec(dllimport) unsigned long __stdcall GetTickCount(void);
    return (uint64_t)GetTickCount();
  }

  /* Get current time in microseconds (for performance measurements) */
  static inline uint64_t get_time_us(void) {
    extern __declspec(dllimport) unsigned long long __stdcall GetTickCount64(void);
    return (uint64_t)GetTickCount64() * 1000ULL;
  }

#else
  /* POSIX implementation */
  #include <pthread.h>
  #include <sched.h>
  #include <errno.h>
  #include <stdio.h>
  #include <stdlib.h>
  #include <sys/resource.h>
  #include <sys/types.h>
  #include <time.h>
  #include <sys/time.h>
  #include <unistd.h>
#if defined(__APPLE__)
  #include <pthread/qos.h>
  #include <signal.h>
  #include <mach/mach.h>
  #include <mach/mach_time.h>
  #include <mach/thread_policy.h>
  #include <mach/task_policy.h>
#endif
#if defined(__linux__)
  #include <dirent.h>
  #include <sys/syscall.h>
#endif
/* Core set pinning (common/threading.h users): needs glibc's GNU affinity
 * API (cpu_set_t / CPU_SET, sched_setaffinity,
 * pthread_attr_setaffinity_np). meson defines _GNU_SOURCE on Linux; a
 * compile without it (CI guard harnesses) or Android bionic (no
 * pthread_attr_setaffinity_np) keeps the default affinity. */
#if defined(__linux__) && !defined(__ANDROID__) && defined(CPU_SET)
#define MISRC_THRD_CORE_SET_AFFINITY 1
#else
#define MISRC_THRD_CORE_SET_AFFINITY 0
#endif
/* rtkit fallback for nice levels a desktop user may not set directly:
 * defined in common/thread_rtkit.c, which only misrc_gui links. Elsewhere
 * the weak symbol is null and the fallback is skipped. */
#if defined(__linux__) && !defined(__ANDROID__)
#define MISRC_THRD_RTKIT 1
  extern int misrc_thrd_rtkit_raise(pid_t tid, int nice_target) __attribute__((weak));
#else
#define MISRC_THRD_RTKIT 0
#endif
/* The sysfs readers below open through file_open_read_utf8 (the repo's open
 * convention) so every FILE is paired with the same close path: a plain
 * fopen here broke the gui_playback harnesses, whose fclose override
 * tracks the opens (2026-12-12: the first thrd_create_with_priority on the
 * UI thread aborted the loading regression with an unregistered fclose). */
#include "file_utils.h"

  typedef pthread_t thrd_t;

  #define thrd_success 0

  #define thrd_create(a,b,c) pthread_create(a,NULL,(void* (*)(void *))b,c)
  #define thrd_join(a,b) pthread_join(a,(void**)(b))
  #define thrd_detach(thread) pthread_detach(thread)

  /* Sleep for milliseconds */
  static inline void thrd_sleep_ms(int ms) {
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000 };
    nanosleep(&ts, NULL);
  }

  /* Alias for compatibility with CLI code */
  #define sleep_ms(x) usleep((x)*1000)

  /* Thread priority constants */
  #define THRD_PRIORITY_NORMAL    0
  #define THRD_PRIORITY_ABOVE     1
  #define THRD_PRIORITY_HIGH      2
  #define THRD_PRIORITY_CRITICAL  3
#if MISRC_THRD_CORE_SET_AFFINITY
/* MISRC's core policy: which CPUs the capture process runs on.
 *
 * - Fast cluster: the cores within 15 % of the fastest max clock. A real
 *   big.LITTLE split is far wider (RK3399 A72 1.8 vs A53 1.4 GHz, RK3588
 *   A76 2.4 vs A55 1.8, Alder Lake P 4.9 vs E 3.9 GHz). Turbo Boost Max 3.0
 *   favoured cores and AMD CPPC preferred cores are the same cores a few
 *   percent apart: an i9-7980XE has two at 4.4 GHz and sixteen at 4.2, and
 *   taking those two for "the big cluster" pinned the whole GUI to 2 of its
 *   18 cores (2026-12-04).
 * - Desktops: a core set of half the fast cluster's physical cores, never
 *   fewer than 4 (all of them when the cluster has 4 or fewer), with no
 *   upper limit: 8 cores -> 4, 18 -> 9, 32 -> 16. The whole process keeps
 *   to it (thrd_apply_process_core_set() from main()), so a capture has
 *   cores of its own instead of trailing over every CPU the desktop uses.
 * - Low-power systems use every core, fast and slow. These are: not x86
 *   (ARM64 boards and other SoCs); anything with a system battery; a hybrid
 *   CPU with 4 or fewer fast cores. The process is not restricted:
 *   - ABOVE+ threads, the capture hot path (USB callback, extraction, ring
 *     and file writers), keep to the fast cluster;
 *   - FLAC's encoder workers spread over every core (flac_writer.c,
 *     thrd_flac_worker_mask());
 *   - the UI / render thread and the rest go where the kernel puts them.
 *   Android is not covered: bionic has no pthread_attr_setaffinity_np.
 * - Which cores (desktop set): the core holding CPU 0 last (timer and
 *   housekeeping work), the least favoured cores first (the kernel's ITMT
 *   steers every program's busiest threads onto the favoured ones), then
 *   highest core first. A core's SMT siblings come with it.
 * - Only CPUs the process may use already: a taskset / cgroup limit is
 *   kept, and a re-exec'd child picks the same set again.
 * - MISRC_CPU_CORES=<n>: a core set of n physical cores for the whole
 *   process, on any system. MISRC_CPU_CORES=0: no core policy at all. */
#include <sched.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#if defined(__x86_64__) || defined(__i386__)
#define MISRC_THRD_IS_X86 1
#else
#define MISRC_THRD_IS_X86 0
#endif
typedef struct {
  int cpu;       /* logical CPU number */
  int core;      /* physical core: lowest CPU number among its SMT siblings */
  long max_khz;  /* cpuinfo_max_freq; 0 when unknown */
  int allowed;   /* in the process's affinity */
} thrd_cpu_info_t;

/* Physical cores in total and in the fast cluster (within 15 % of the
 * fastest max clock; a core without cpufreq counts as fast). */
static inline void thrd_cpu_count_cores(const thrd_cpu_info_t *cpus, int n,
                                        int *fast_cores, int *all_cores) {
  long best = 0, floor_khz;
  int fast = 0, all = 0;
  for (int i = 0; i < n; i++) {
    if (cpus[i].max_khz > best) best = cpus[i].max_khz;
  }
  floor_khz = best - best * 15 / 100;
  for (int i = 0; i < n; i++) {
    int seen = 0;
    long khz = 0;
    for (int j = 0; j < n; j++) {
      if (cpus[j].core != cpus[i].core) continue;
      if (j < i) { seen = 1; break; }
      if (cpus[j].max_khz > khz) khz = cpus[j].max_khz;
    }
    if (seen) continue;
    all++;
    if (best == 0 || khz == 0 || khz >= floor_khz) fast++;
  }
  if (fast_cores) *fast_cores = fast;
  if (all_cores) *all_cores = all;
}

/* Pure picker (test/thread_core_set_test.c). cores_override: <0 automatic,
 * 0 no core set, >0 that many physical cores. low_power: the automatic size
 * is the whole fast cluster instead of half of it. Returns the set's CPU
 * count, or 0 when the set would be every allowed CPU (nothing to
 * restrict). */
static inline int thrd_core_set_pick(const thrd_cpu_info_t *cpus, int n,
                                     int cores_override, int low_power,
                                     cpu_set_t *out) {
  typedef struct { int core; long khz; int has_cpu0; int allowed; int picked; } core_t;
  core_t *cores;
  long best = 0, floor_khz;
  int ncores = 0, allowed_total = 0, budget, count;
  if (!out) return 0;
  CPU_ZERO(out);
  if (!cpus || n <= 0 || cores_override == 0) return 0;
  for (int i = 0; i < n; i++) {
    if (cpus[i].max_khz > best) best = cpus[i].max_khz;
    if (cpus[i].allowed) allowed_total++;
  }
  floor_khz = best - best * 15 / 100;
  cores = (core_t *)calloc((size_t)n, sizeof(*cores));
  if (!cores) return 0;
  for (int i = 0; i < n; i++) {
    int c;
    if (best > 0 && cpus[i].max_khz > 0 && cpus[i].max_khz < floor_khz) continue;
    for (c = 0; c < ncores && cores[c].core != cpus[i].core; c++) {}
    if (c == ncores) { cores[c].core = cpus[i].core; ncores++; }
    if (cpus[i].max_khz > cores[c].khz) cores[c].khz = cpus[i].max_khz;
    if (cpus[i].cpu == 0) cores[c].has_cpu0 = 1;
    if (cpus[i].allowed) cores[c].allowed++;
  }
  if (cores_override > 0) budget = cores_override;
  else if (low_power) budget = ncores;
  else budget = ncores / 2 < 4 ? 4 : ncores / 2;  /* half, at least 4, no cap */
  for (int taken = 0; taken < budget; taken++) {
    int pick = -1;
    for (int c = 0; c < ncores; c++) {
      if (cores[c].picked || cores[c].allowed == 0) continue;
      if (pick < 0) { pick = c; continue; }
      /* not CPU 0's, then least favoured (lowest max clock), then highest */
      if (cores[c].has_cpu0 != cores[pick].has_cpu0) {
        if (!cores[c].has_cpu0) pick = c;
      } else if (cores[c].khz != cores[pick].khz) {
        if (cores[c].khz < cores[pick].khz) pick = c;
      } else if (cores[c].core > cores[pick].core) {
        pick = c;
      }
    }
    if (pick < 0) break;
    cores[pick].picked = 1;
  }
  for (int i = 0; i < n; i++) {
    if (!cpus[i].allowed || cpus[i].cpu < 0 || cpus[i].cpu >= CPU_SETSIZE) continue;
    for (int c = 0; c < ncores; c++) {
      if (cores[c].picked && cores[c].core == cpus[i].core) {
        CPU_SET(cpus[i].cpu, out);
        break;
      }
    }
  }
  free(cores);
  count = CPU_COUNT(out);
  if (count == 0 || count >= allowed_total) {
    CPU_ZERO(out);
    return 0;
  }
  return count;
}

/* The low-power test (pure, tested). is_x86 0: an ARM64 board or another
 * SoC. has_battery: a laptop or handheld. A hybrid CPU (cores below the
 * fast cluster) with 4 or fewer fast cores: U / P-series mini PCs. Writes
 * the reason for the log. */
static inline int thrd_low_power_pick(const thrd_cpu_info_t *cpus, int n, int is_x86,
                                      int has_battery, char *why, size_t why_size) {
  int fast = 0, all = 0;
  if (why && why_size) why[0] = '\0';
  if (!is_x86) {
    if (why && why_size) snprintf(why, why_size, "not x86");
    return 1;
  }
  if (has_battery) {
    if (why && why_size) snprintf(why, why_size, "battery");
    return 1;
  }
  if (cpus && n > 0) {
    thrd_cpu_count_cores(cpus, n, &fast, &all);
    if (fast < all && fast <= 4) {
      if (why && why_size) snprintf(why, why_size, "hybrid CPU, %d fast cores of %d", fast, all);
      return 1;
    }
  }
  return 0;
}

typedef struct {
  int ready;
  int low_power;     /* see above; also sizes the record output queue */
  int process_wide;  /* core_mask applies to the whole process (desktops, MISRC_CPU_CORES=n) */
  int core_count;    /* CPUs in core_mask; 0 = ABOVE+ threads are not pinned */
  int worker_count;  /* CPUs in worker_mask; 0 = FLAC workers stay with their writer */
  cpu_set_t core_mask;
  cpu_set_t worker_mask;
  char why[64];      /* the low-power reason */
} thrd_core_policy_t;

/* Pure policy (tested): the low-power test, then the core set and the
 * FLAC worker spread. */
static inline void thrd_core_policy_pick(const thrd_cpu_info_t *cpus, int n, int cores_override,
                                         int is_x86, int has_battery, thrd_core_policy_t *out) {
  memset(out, 0, sizeof(*out));
  CPU_ZERO(&out->core_mask);
  CPU_ZERO(&out->worker_mask);
  out->ready = 1;
  out->low_power = thrd_low_power_pick(cpus, n, is_x86, has_battery, out->why, sizeof(out->why));
  if (!cpus || n <= 0 || cores_override == 0) return;
  if (cores_override > 0 || !out->low_power) {
    out->core_count = thrd_core_set_pick(cpus, n, cores_override, 0, &out->core_mask);
    out->process_wide = out->core_count > 0;
    return;
  }
  /* low power: hot path on the fast cluster (nothing to pin when every
   * core is fast), FLAC workers on every allowed core */
  out->core_count = thrd_core_set_pick(cpus, n, -1, 1, &out->core_mask);
  if (out->core_count > 0) {
    for (int i = 0; i < n; i++) {
      if (cpus[i].allowed && cpus[i].cpu >= 0 && cpus[i].cpu < CPU_SETSIZE) {
        CPU_SET(cpus[i].cpu, &out->worker_mask);
      }
    }
    out->worker_count = CPU_COUNT(&out->worker_mask);
  }
}

static inline long thrd_read_sysfs_long(const char *path) {
  long value = -1;
  FILE *f = file_open_read_utf8(path);
  if (!f) return -1;
  if (fscanf(f, "%ld", &value) != 1) value = -1;
  fclose(f);
  return value;
}

/* The online CPUs as sysfs describes them, allowed = in the process's
 * affinity (the main thread's: a FLAC writer's own pin does not count).
 * Returns the count; *out is malloc'd, the caller frees it. */
static inline int thrd_core_set_read_cpus(thrd_cpu_info_t **out) {
  cpu_set_t allowed;
  thrd_cpu_info_t *list;
  long nconf = sysconf(_SC_NPROCESSORS_CONF);
  int n = 0;
  *out = NULL;
  CPU_ZERO(&allowed);
  if (nconf <= 0 || nconf > CPU_SETSIZE) return 0;
  if (sched_getaffinity(getpid(), sizeof(allowed), &allowed) != 0) return 0;
  list = (thrd_cpu_info_t *)calloc((size_t)nconf, sizeof(*list));
  if (!list) return 0;
  for (int i = 0; i < (int)nconf; i++) {
    char path[112];
    long core, khz;
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/online", i);
    if (thrd_read_sysfs_long(path) == 0) continue;  /* offline (cpu0 has no file) */
    /* "8,26" or "0-1": the first number is the lowest sibling */
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", i);
    core = thrd_read_sysfs_long(path);
    if (core < 0) continue;
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
    khz = thrd_read_sysfs_long(path);
    list[n].cpu = i;
    list[n].core = (int)core;
    list[n].max_khz = khz > 0 ? khz : 0;
    list[n].allowed = CPU_ISSET(i, &allowed) ? 1 : 0;
    n++;
  }
  *out = list;
  return n;
}

/* A system battery: a power_supply of type Battery whose scope is not
 * "Device" (a mouse, keyboard or pen battery). */
static inline int thrd_system_has_battery(void) {
  DIR *dir = opendir("/sys/class/power_supply");
  struct dirent *entry;
  int found = 0;
  if (!dir) return 0;
  while (!found && (entry = readdir(dir)) != NULL) {
    char path[320], word[32];
    FILE *f;
    if (entry->d_name[0] == '.') continue;
    snprintf(path, sizeof(path), "/sys/class/power_supply/%s/type", entry->d_name);
    f = file_open_read_utf8(path);
    if (!f) continue;
    if (fscanf(f, "%31s", word) != 1) word[0] = '\0';
    fclose(f);
    if (strcmp(word, "Battery") != 0) continue;
    snprintf(path, sizeof(path), "/sys/class/power_supply/%s/scope", entry->d_name);
    f = file_open_read_utf8(path);
    word[0] = '\0';
    if (f) {
      if (fscanf(f, "%31s", word) != 1) word[0] = '\0';
      fclose(f);
    }
    if (strcmp(word, "Device") != 0) found = 1;
  }
  closedir(dir);
  return found;
}

/* One policy per process, shared by every translation unit: the linker
 * merges these weak definitions into one. A unit asking first after the
 * main thread was pinned must not read that pin as the process's limit. */
extern pthread_mutex_t misrc_thrd_core_policy_lock;
extern thrd_core_policy_t misrc_thrd_core_policy_state;
extern int misrc_thrd_main_is_ui;
__attribute__((weak)) pthread_mutex_t misrc_thrd_core_policy_lock = PTHREAD_MUTEX_INITIALIZER;
__attribute__((weak)) thrd_core_policy_t misrc_thrd_core_policy_state;
__attribute__((weak)) int misrc_thrd_main_is_ui;

static inline const thrd_core_policy_t *thrd_core_policy(void) {
  pthread_mutex_lock(&misrc_thrd_core_policy_lock);
  if (!misrc_thrd_core_policy_state.ready) {
    thrd_cpu_info_t *cpus = NULL;
    int cores_override = -1;
    int n = thrd_core_set_read_cpus(&cpus);
    const char *env = getenv("MISRC_CPU_CORES");
    if (env && *env) {
      char *end = NULL;
      long v = strtol(env, &end, 10);
      if (end != env && v >= 0 && v <= CPU_SETSIZE) cores_override = (int)v;
    }
    thrd_core_policy_pick(cpus, n, cores_override, MISRC_THRD_IS_X86,
                          thrd_system_has_battery(), &misrc_thrd_core_policy_state);
    free(cpus);
  }
  pthread_mutex_unlock(&misrc_thrd_core_policy_lock);
  return &misrc_thrd_core_policy_state;
}

/* CPUs for ABOVE+ threads. Returns the count, or 0 when they keep the
 * default affinity. */
static inline int thrd_capture_core_mask(cpu_set_t *mask) {
  const thrd_core_policy_t *policy = thrd_core_policy();
  if (mask && policy->core_count > 0) *mask = policy->core_mask;
  return policy->core_count;
}

/* CPUs FLAC's encoder workers spread over (low-power systems with a fast
 * cluster). Returns the count, or 0 when the workers stay with their
 * writer thread. */
static inline int thrd_flac_worker_mask(cpu_set_t *mask) {
  const thrd_core_policy_t *policy = thrd_core_policy();
  if (mask && policy->worker_count > 0) *mask = policy->worker_mask;
  return policy->worker_count;
}

static inline int thrd_system_is_low_power(void) {
  return thrd_core_policy()->low_power;
}

/* misrc_gui: the main thread is the UI / render loop. Capture start calls
 * thrd_set_priority() on it before a device library creates its threads;
 * it must not get a raised nice level through rtkit, and on low-power
 * systems it is not pinned to the fast cluster. */
static inline void thrd_set_main_is_ui(void) {
  misrc_thrd_main_is_ui = 1;
}

/* "9,11-17,27,29-35" for logs. */
static inline void thrd_cpu_set_format(const cpu_set_t *set, char *buf, size_t size) {
  size_t used = 0;
  if (!buf || size == 0) return;
  buf[0] = '\0';
  for (int i = 0; i < CPU_SETSIZE && used + 1 < size; i++) {
    int j = i;
    int w;
    if (!CPU_ISSET(i, set)) continue;
    while (j + 1 < CPU_SETSIZE && CPU_ISSET(j + 1, set)) j++;
    w = (j > i) ? snprintf(buf + used, size - used, "%s%d-%d", used ? "," : "", i, j)
                : snprintf(buf + used, size - used, "%s%d", used ? "," : "", i);
    if (w < 0) break;
    used += (size_t)w;
    if (used >= size) { buf[size - 1] = '\0'; break; }
    i = j;
  }
}

/* One line for the log, e.g. "Core set: 18 CPUs (7,9,11-17,25,27,29-35)"
 * or "Low-power system (not x86): every CPU; capture threads on 4-5, FLAC
 * workers on 0-5". */
static inline void thrd_core_policy_describe(const thrd_core_policy_t *policy, char *buf, size_t size) {
  char cores[256], workers[256];
  if (!buf || size == 0) return;
  thrd_cpu_set_format(&policy->core_mask, cores, sizeof(cores));
  thrd_cpu_set_format(&policy->worker_mask, workers, sizeof(workers));
  if (policy->process_wide) {
    snprintf(buf, size, "Core set: %d CPUs (%s)%s%s%s", policy->core_count, cores,
             policy->low_power ? ", low-power system (" : "",
             policy->low_power ? policy->why : "", policy->low_power ? ")" : "");
  } else if (policy->low_power && policy->core_count > 0) {
    snprintf(buf, size, "Low-power system (%s): every CPU; capture threads on %s, FLAC workers on %s",
             policy->why, cores, workers);
  } else if (policy->low_power) {
    snprintf(buf, size, "Low-power system (%s): every CPU", policy->why);
  } else {
    snprintf(buf, size, "No core set: every CPU");
  }
}

/* Desktops: keep the whole process on the core set, so every thread
 * created after this inherits it. Call first thing in main(). Returns the
 * set's CPU count and describes the policy in desc (also when the process
 * keeps its affinity, as on low-power systems; then it returns 0). */
static inline int thrd_apply_process_core_set(char *desc, size_t desc_size) {
  const thrd_core_policy_t *policy = thrd_core_policy();
  if (desc && desc_size) thrd_core_policy_describe(policy, desc, desc_size);
  if (!policy->process_wide || policy->core_count <= 0) return 0;
  if (sched_setaffinity(0, sizeof(policy->core_mask), &policy->core_mask) != 0) return 0;
  return policy->core_count;
}
#else
static inline int thrd_system_is_low_power(void) { return 0; }
#endif

  static inline int thrd_create_with_priority(thrd_t *thread,
                                              int (*func)(void *),
                                              void *arg,
                                              int priority) {
#if defined(__APPLE__)
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (rc != 0) {
      return rc;
    }

    qos_class_t qos = QOS_CLASS_DEFAULT;
    int relpri = 0;
    int set_qos = 0;
#if defined(__arm64__) || defined(__aarch64__)
    if (priority >= THRD_PRIORITY_ABOVE) {
      qos = QOS_CLASS_USER_INTERACTIVE;
      relpri = 0;
      set_qos = 1;
    }
#else
    if (priority >= THRD_PRIORITY_CRITICAL) {
      qos = QOS_CLASS_USER_INTERACTIVE;
      relpri = 0;
      set_qos = 1;
    } else if (priority >= THRD_PRIORITY_HIGH) {
      qos = QOS_CLASS_USER_INTERACTIVE;
      relpri = -4;
      set_qos = 1;
    } else if (priority >= THRD_PRIORITY_ABOVE) {
      qos = QOS_CLASS_USER_INITIATED;
      relpri = 0;
      set_qos = 1;
    }
#endif
    if (set_qos) {
      (void)pthread_attr_set_qos_class_np(&attr, qos, relpri);
    }

    rc = pthread_create(thread, &attr, (void* (*)(void *))func, arg);
    (void)pthread_attr_destroy(&attr);
    return rc;
#else
#if MISRC_THRD_CORE_SET_AFFINITY
    /* Linux: ABOVE+ threads start on the core set (see
     * thrd_capture_core_mask). No privileges required. */
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (rc != 0) {
      return rc;
    }
    if (priority >= THRD_PRIORITY_ABOVE) {
      cpu_set_t core_mask;
      if (thrd_capture_core_mask(&core_mask) > 0) {
        (void)pthread_attr_setaffinity_np(&attr, sizeof(core_mask), &core_mask);
      }
    }
    rc = pthread_create(thread, &attr, (void* (*)(void *))func, arg);
    (void)pthread_attr_destroy(&attr);
    return rc;
#else
    (void)priority;
    return thrd_create(thread, func, arg);
#endif
#endif
  }

  /* Set absolute nice value for current thread on Linux, otherwise process-wide fallback. */
  static inline int thrd_set_nice_target(int nice_target) {
#if defined(__linux__)
    pid_t tid = 0;
#if defined(SYS_gettid)
    tid = (pid_t)syscall(SYS_gettid);
#elif defined(__NR_gettid)
    tid = (pid_t)syscall(__NR_gettid);
#endif
    if (tid > 0) {
      /* already there (e.g. raised by rtkit before): nothing to ask for */
      errno = 0;
      int current = getpriority(PRIO_PROCESS, (id_t)tid);
      if (errno == 0 && current == nice_target) {
        return 0;
      }
      return setpriority(PRIO_PROCESS, (id_t)tid, nice_target);
    }
#endif
    return setpriority(PRIO_PROCESS, 0, nice_target);
  }

  static inline pid_t thrd_current_tid(void) {
#if defined(__linux__) && defined(SYS_gettid)
    return (pid_t)syscall(SYS_gettid);
#elif defined(__linux__) && defined(__NR_gettid)
    return (pid_t)syscall(__NR_gettid);
#else
    return 0;
#endif
  }

  /* The calling thread is misrc_gui's UI / render loop (thrd_set_main_is_ui). */
  static inline int thrd_on_ui_thread(void) {
#if MISRC_THRD_CORE_SET_AFFINITY
    return misrc_thrd_main_is_ui && thrd_current_tid() == getpid();
#else
    return 0;
#endif
  }

  static inline int thrd_priority_to_nice_target(int priority) {
    if (priority == THRD_PRIORITY_ABOVE) return -5;
    if (priority == THRD_PRIORITY_HIGH) return -10;
    if (priority >= THRD_PRIORITY_CRITICAL) return -15;
    return 0;
  }

  static inline void thrd_log_priority_failure_once(const char *scope,
                                                    int priority,
                                                    int rt_err,
                                                    int nice_err) {
    static int warned_once = 0;
    if (warned_once) return;
    warned_once = 1;
    fprintf(stderr,
            "[THREAD] %s priority request %d could not be elevated (rt_err=%d, nice_err=%d)\n",
            scope, priority, rt_err, nice_err);
  }

  /* Try realtime scheduler for this thread (best-effort, usually requires elevated privileges). */
  static inline int thrd_try_realtime(int priority) {
#if defined(SCHED_FIFO) && defined(SCHED_RR)
    int policy = (priority >= THRD_PRIORITY_CRITICAL) ? SCHED_FIFO : SCHED_RR;
    int min_prio = sched_get_priority_min(policy);
    int max_prio = sched_get_priority_max(policy);
    if (min_prio < 0 || max_prio < min_prio) {
      return ENOTSUP;
    }

    struct sched_param param;
    if (priority >= THRD_PRIORITY_CRITICAL) {
      param.sched_priority = max_prio;
    } else {
      param.sched_priority = min_prio + ((max_prio - min_prio) * 3) / 4;
    }

    int rc = pthread_setschedparam(pthread_self(), policy, &param);
    if (rc == 0) {
      return 0;
    }

#if defined(__linux__)
    pid_t tid = 0;
#if defined(SYS_gettid)
    tid = (pid_t)syscall(SYS_gettid);
#elif defined(__NR_gettid)
    tid = (pid_t)syscall(__NR_gettid);
#endif
    if (tid > 0 && sched_setscheduler(tid, policy, &param) == 0) {
      return 0;
    }
    if (errno != 0) {
      return errno;
    }
#endif

    return (rc > 0) ? rc : EINVAL;
#else
    (void)priority;
    return ENOTSUP;
#endif
  }

#if defined(__linux__)
  static inline int proc_set_nice_all_threads(int nice_target) {
    DIR *task_dir = opendir("/proc/self/task");
    if (!task_dir) {
      return setpriority(PRIO_PROCESS, 0, nice_target);
    }

    int first_err = 0;
    struct dirent *entry = NULL;
    while ((entry = readdir(task_dir)) != NULL) {
      char *end = NULL;
      long tid = strtol(entry->d_name, &end, 10);
      if (end == entry->d_name || (end && *end != '\0') || tid <= 0) {
        continue;
      }
      if (setpriority(PRIO_PROCESS, (id_t)tid, nice_target) != 0 && first_err == 0) {
        first_err = (errno != 0) ? errno : EINVAL;
      }
    }
    closedir(task_dir);

    if (first_err != 0) {
      errno = first_err;
      return -1;
    }
    return 0;
  }
#endif
#if defined(__APPLE__)
  static inline void thrd_set_precedence_current_thread(integer_t importance) {
    thread_t thread = mach_thread_self();
    if (thread == MACH_PORT_NULL) {
      return;
    }
    thread_precedence_policy_data_t precedence;
    precedence.importance = importance;
    (void)thread_policy_set(thread,
                            THREAD_PRECEDENCE_POLICY,
                            (thread_policy_t)&precedence,
                            THREAD_PRECEDENCE_POLICY_COUNT);
    (void)mach_port_deallocate(mach_task_self(), thread);
  }

  /* Make the current thread non-timeshare (fixed priority). On Apple Silicon
   * this strongly biases the scheduler toward P-cluster placement, because
   * timeshare threads are the class that the CLPC scheduler happily migrates
   * onto E-cores when utilisation looks "low". */
  static inline void thrd_set_non_timeshare_current_thread(void) {
    thread_t thread = mach_thread_self();
    if (thread == MACH_PORT_NULL) {
      return;
    }
    thread_extended_policy_data_t ep;
    ep.timeshare = 0;
    (void)thread_policy_set(thread,
                            THREAD_EXTENDED_POLICY,
                            (thread_policy_t)&ep,
                            THREAD_EXTENDED_POLICY_COUNT);
    (void)mach_port_deallocate(mach_task_self(), thread);
  }

  /* Mark the current task as a foreground application. Without this the
   * kernel may classify the process (for example, children of osascript
   * "do shell script ... with administrator privileges") as background and
   * bias every thread to the efficiency cluster regardless of QoS. */
  static inline void task_set_foreground_role(void) {
    struct task_category_policy policy;
    policy.role = TASK_FOREGROUND_APPLICATION;
    (void)task_policy_set(mach_task_self(),
                          TASK_CATEGORY_POLICY,
                          (task_policy_t)&policy,
                          TASK_CATEGORY_POLICY_COUNT);
  }

  /* Explicitly clear any inherited Darwin background/throttled state that
   * would otherwise pin every thread of this task to E-cores. */
  static inline void task_clear_darwin_background(void) {
    /* PRIO_DARWIN_PROCESS / PRIO_DARWIN_BG are the documented knobs for this. */
#ifdef PRIO_DARWIN_PROCESS
    (void)setpriority(PRIO_DARWIN_PROCESS, 0, 0);
#endif
#ifdef PRIO_DARWIN_THREAD
    (void)setpriority(PRIO_DARWIN_THREAD, 0, 0);
#endif
  }

  /* One-shot startup hook for macOS processes: raise process role to
   * foreground, clear any inherited darwin-bg bit, and hint the caller
   * thread toward P-cores. Safe to call from main() before any capture
   * threads are created. */
  static inline void macos_process_prefer_p_cores(void) {
    task_set_foreground_role();
    task_clear_darwin_background();
    /* Caller thread (typically main) hint: user-interactive QoS biases
     * launched children/workers toward the performance cluster on M-series. */
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    thrd_set_precedence_current_thread(63);
  }

  /* Walk every thread currently in this task and force it off the timeshare
   * class with a USER_INTERACTIVE QoS override. This is the hammer we use to
   * catch threads that were spawned inside third-party libraries (libusb's
   * USB event thread, libuvc's transfer worker, raylib/Metal render helpers,
   * GCD workqueue threads, etc.) and that never route through our own
   * thrd_create_with_priority() helper. Without this, those threads remain
   * timeshare-class and the Apple Silicon CLPC scheduler migrates them onto
   * the efficiency cluster, pegging the E-cores and starving the P-core
   * capture pipeline.
   *
   * Safe to call repeatedly; new threads that appear after each call (for
   * example when hsdaoh_start_stream() spawns its transport thread) are
   * caught on the next call.
   *
   * QoS overrides are tracked per pthread and reused across sweeps so runtime
   * maintenance calls do not accumulate duplicate override tokens. */
  static inline void macos_promote_all_task_threads(void) {
    /* Track QoS overrides by pthread identity so this function can be called
     * repeatedly (runtime maintenance sweeps) without leaking a new override
     * token on every pass. */
    enum { MISRC_QOS_OVERRIDE_MAX = 1024 };
    typedef struct {
      pthread_t thread;
      pthread_override_t override_token;
    } misrc_qos_override_entry_t;
    static misrc_qos_override_entry_t s_qos_overrides[MISRC_QOS_OVERRIDE_MAX];
    static size_t s_qos_override_count = 0;
    static int s_qos_override_capacity_warned = 0;

    /* Reclaim entries for threads that no longer exist (pthread IDs may be reused). */
    for (size_t i = 0; i < s_qos_override_count;) {
      int alive_rc = pthread_kill(s_qos_overrides[i].thread, 0);
      if (alive_rc == ESRCH) {
        if (s_qos_overrides[i].override_token) {
          (void)pthread_override_qos_class_end_np(s_qos_overrides[i].override_token);
        }
        s_qos_overrides[i] = s_qos_overrides[s_qos_override_count - 1];
        s_qos_override_count--;
        continue;
      }
      i++;
    }
    thread_act_array_t threads = NULL;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) {
      return;
    }
    for (mach_msg_type_number_t i = 0; i < count; i++) {
      thread_act_t t = threads[i];

      /* 1) Move thread out of timeshare class. On Apple Silicon this alone
       *    stops the scheduler from migrating the thread to E-cores under
       *    low-utilisation heuristics. */
      thread_extended_policy_data_t ep;
      ep.timeshare = 0;
      (void)thread_policy_set(t,
                              THREAD_EXTENDED_POLICY,
                              (thread_policy_t)&ep,
                              THREAD_EXTENDED_POLICY_COUNT);

      /* 2) Raise precedence to match our promoted workers. */
      thread_precedence_policy_data_t pp;
      pp.importance = 63;
      (void)thread_policy_set(t,
                              THREAD_PRECEDENCE_POLICY,
                              (thread_policy_t)&pp,
                              THREAD_PRECEDENCE_POLICY_COUNT);

      /* 3) Apply an asymmetric USER_INTERACTIVE QoS override to the thread
       *    via the pthread port, if we can resolve one. This is the knob
       *    that biases external-library threads onto the P-cluster. */
      pthread_t pth = pthread_from_mach_thread_np(t);
      if (pth != NULL) {
        int already_overridden = 0;
        for (size_t j = 0; j < s_qos_override_count; j++) {
          if (pthread_equal(s_qos_overrides[j].thread, pth)) {
            already_overridden = 1;
            break;
          }
        }
        if (!already_overridden) {
          pthread_override_t override_token =
              pthread_override_qos_class_start_np(pth,
                                                  QOS_CLASS_USER_INTERACTIVE,
                                                  0);
          if (override_token) {
            if (s_qos_override_count < MISRC_QOS_OVERRIDE_MAX) {
              s_qos_overrides[s_qos_override_count].thread = pth;
              s_qos_overrides[s_qos_override_count].override_token = override_token;
              s_qos_override_count++;
            } else {
              /* Table full; avoid leaking this token. */
              (void)pthread_override_qos_class_end_np(override_token);
              if (!s_qos_override_capacity_warned) {
                s_qos_override_capacity_warned = 1;
                fprintf(stderr,
                        "[THREAD] macOS QoS override table full; skipping additional overrides\n");
              }
            }
          }
        }
      }

      (void)mach_port_deallocate(mach_task_self(), t);
    }
    (void)vm_deallocate(mach_task_self(),
                        (vm_address_t)threads,
                        count * sizeof(thread_act_t));
  }
#if defined(__arm64__) || defined(__aarch64__)
  static inline void thrd_set_time_constraint_current_thread(void) {
    static int warned_once = 0;
    thread_t thread = mach_thread_self();
    if (thread == MACH_PORT_NULL) {
      return;
    }

    mach_timebase_info_data_t timebase;
    kern_return_t tb_rc = mach_timebase_info(&timebase);
    if (tb_rc != KERN_SUCCESS || timebase.numer == 0) {
      if (!warned_once) {
        warned_once = 1;
        fprintf(stderr,
                "[THREAD] macOS time-constraint setup failed (timebase_rc=%d)\n",
                (int)tb_rc);
      }
      (void)mach_port_deallocate(mach_task_self(), thread);
      return;
    }

    const uint64_t period_ns = 1000000ULL;
    const uint64_t computation_ns = 250000ULL;
    const uint64_t constraint_ns = 900000ULL;

    uint64_t period_abs = (period_ns * (uint64_t)timebase.denom) / (uint64_t)timebase.numer;
    uint64_t computation_abs = (computation_ns * (uint64_t)timebase.denom) / (uint64_t)timebase.numer;
    uint64_t constraint_abs = (constraint_ns * (uint64_t)timebase.denom) / (uint64_t)timebase.numer;
    if (period_abs == 0) period_abs = 1;
    if (computation_abs == 0) computation_abs = 1;
    if (constraint_abs < computation_abs) constraint_abs = computation_abs;

    thread_time_constraint_policy_data_t tc_policy;
    tc_policy.period = (uint32_t)period_abs;
    tc_policy.computation = (uint32_t)computation_abs;
    tc_policy.constraint = (uint32_t)constraint_abs;
    tc_policy.preemptible = 1;
    kern_return_t tc_rc = thread_policy_set(thread,
                                            THREAD_TIME_CONSTRAINT_POLICY,
                                            (thread_policy_t)&tc_policy,
                                            THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    if (tc_rc != KERN_SUCCESS && !warned_once) {
      warned_once = 1;
      fprintf(stderr,
              "[THREAD] macOS time-constraint request failed (kr=%d)\n",
              (int)tc_rc);
    }

    (void)mach_port_deallocate(mach_task_self(), thread);
  }
#endif
#endif

  /* Set thread priority for current thread with realtime->nice fallback (best-effort). */
  static inline void thrd_set_priority(int priority) {
#if defined(__APPLE__)
    /* macOS: use per-thread QoS classes as the primary priority control. */
    qos_class_t qos = QOS_CLASS_DEFAULT;
    int relpri = 0;
    integer_t precedence = 0;
#if defined(__arm64__) || defined(__aarch64__)
    if (priority >= THRD_PRIORITY_ABOVE) {
      qos = QOS_CLASS_USER_INTERACTIVE;
      if (priority >= THRD_PRIORITY_CRITICAL) {
        relpri = 0;
        precedence = 63;
      } else if (priority >= THRD_PRIORITY_HIGH) {
        relpri = 0;
        precedence = 63;
      } else {
        relpri = 0;
        precedence = 47;
      }
    }
#else
    if (priority >= THRD_PRIORITY_CRITICAL) {
      qos = QOS_CLASS_USER_INTERACTIVE;
      relpri = 0;
      precedence = 63;
    } else if (priority >= THRD_PRIORITY_HIGH) {
      qos = QOS_CLASS_USER_INTERACTIVE;
      relpri = -4;
      precedence = 47;
    } else if (priority >= THRD_PRIORITY_ABOVE) {
      qos = QOS_CLASS_USER_INITIATED;
      relpri = 0;
      precedence = 31;
    }
#endif
    int qos_rc = pthread_set_qos_class_self_np(qos, relpri);
    thrd_set_precedence_current_thread(precedence);
#if defined(__arm64__) || defined(__aarch64__)
    /* On Apple Silicon, move capture-critical threads out of the timeshare
     * class so the CLPC scheduler stops migrating them onto the E-cluster
     * when instantaneous utilisation looks low (USB callback threads spend
     * most wall time blocked on the transport). Apply for ABOVE and up. */
    if (priority >= THRD_PRIORITY_ABOVE) {
      thrd_set_non_timeshare_current_thread();
    }
    if (priority >= THRD_PRIORITY_CRITICAL && qos_rc == 0) {
      thrd_set_time_constraint_current_thread();
    }
#endif
    if (qos_rc == 0) return;
    if (priority >= THRD_PRIORITY_ABOVE) {
      thrd_log_priority_failure_once("Thread QoS", priority, qos_rc, 0);
    }
#endif
#if MISRC_THRD_CORE_SET_AFFINITY
    /* Linux: the capture hot path (USB callback, ringbuffer writer, parser)
     * keeps to the core set - on big.LITTLE that is the big cluster, which
     * energy-aware schedulers would otherwise leave for the little one (the
     * failure the Apple Silicon branch solves with non-timeshare classes).
     * sched_setaffinity needs no privileges, unlike the RT attempt below.
     * Where the set is not process-wide (low-power systems), the UI thread
     * stays free: it renders, it is not on the hot path. */
    if (priority >= THRD_PRIORITY_ABOVE) {
      cpu_set_t core_mask;
      const thrd_core_policy_t *policy = thrd_core_policy();
      if (thrd_capture_core_mask(&core_mask) > 0 &&
          (policy->process_wide || !thrd_on_ui_thread())) {
        (void)sched_setaffinity(0, sizeof(core_mask), &core_mask);
      }
    }
#endif
    int rt_err = 0;
    int nice_err = 0;
    int nice_target = thrd_priority_to_nice_target(priority);

    if (priority >= THRD_PRIORITY_HIGH) {
      rt_err = thrd_try_realtime(priority);
      if (rt_err == 0) return;
    }

    if (thrd_set_nice_target(nice_target) == 0) {
      return;
    }

    nice_err = (errno != 0) ? errno : EINVAL;
#if MISRC_THRD_RTKIT
    /* A desktop user may not lower a nice level (RLIMIT_NICE 0, no
     * CAP_SYS_NICE): ask rtkit, the desktop's priority broker, so the
     * capture threads are not left at nice 0 against every other program.
     * It answers on its own thread; the caller - a USB callback included -
     * never waits on it. Not for misrc_gui's UI thread: capture start calls
     * this there for the threads a device library creates, which rtkit's
     * SCHED_RESET_ON_FORK starts at nice 0 anyway, and a render loop at
     * nice -15 would compete with the capture threads. */
    if ((nice_err == EPERM || nice_err == EACCES) && nice_target < 0 &&
        !thrd_on_ui_thread() && misrc_thrd_rtkit_raise != NULL &&
        misrc_thrd_rtkit_raise(thrd_current_tid(), nice_target) == 0) {
      return;
    }
#endif
    if (priority >= THRD_PRIORITY_ABOVE) {
      thrd_log_priority_failure_once("Thread", priority, rt_err, nice_err);
    }
  }

  /* Process priority constants */
  #define PROC_PRIORITY_NORMAL      0
  #define PROC_PRIORITY_ABOVE       1
  #define PROC_PRIORITY_HIGH        2
  #define PROC_PRIORITY_CRITICAL    3

  /* Set process priority with realtime->nice fallback (best-effort). */
  static inline void proc_set_priority(int priority) {
    int rt_err = 0;
    int nice_err = 0;
#if defined(__APPLE__)
    qos_class_t qos = QOS_CLASS_DEFAULT;
    int relpri = 0;
    integer_t caller_precedence = 0;
#if defined(__arm64__) || defined(__aarch64__)
    if (priority >= PROC_PRIORITY_ABOVE) {
      qos = QOS_CLASS_USER_INTERACTIVE;
      if (priority >= PROC_PRIORITY_CRITICAL) {
        relpri = 0;
        caller_precedence = 63;
      } else if (priority >= PROC_PRIORITY_HIGH) {
        relpri = 0;
        caller_precedence = 63;
      } else {
        relpri = 0;
        caller_precedence = 63;
      }
    }
#else
    if (priority >= PROC_PRIORITY_CRITICAL) {
      qos = QOS_CLASS_USER_INTERACTIVE;
      relpri = 0;
      caller_precedence = 63;
    } else if (priority >= PROC_PRIORITY_HIGH) {
      qos = QOS_CLASS_USER_INTERACTIVE;
      relpri = -4;
      caller_precedence = 47;
    } else if (priority >= PROC_PRIORITY_ABOVE) {
      qos = QOS_CLASS_USER_INITIATED;
      relpri = 0;
      caller_precedence = 31;
    }
#endif
    int qos_rc = pthread_set_qos_class_self_np(qos, relpri);
    thrd_set_precedence_current_thread(caller_precedence);
#if defined(__arm64__) || defined(__aarch64__)
    if (priority >= PROC_PRIORITY_ABOVE) {
      /* Mark the caller thread non-timeshare before the time-constraint
       * attempt; this alone is enough to bias onto the P-cluster on M-series. */
      thrd_set_non_timeshare_current_thread();
    }
    if (priority >= PROC_PRIORITY_ABOVE && qos_rc == 0) {
      thrd_set_time_constraint_current_thread();
    }
#endif
    if (qos_rc == 0) return;
    if (priority >= PROC_PRIORITY_ABOVE) {
      thrd_log_priority_failure_once("Process QoS", priority, qos_rc, 0);
    }
#endif

#if defined(__linux__) && defined(SCHED_FIFO) && defined(SCHED_RR)
    if (priority >= PROC_PRIORITY_HIGH) {
      int policy = (priority >= PROC_PRIORITY_CRITICAL) ? SCHED_FIFO : SCHED_RR;
      int min_prio = sched_get_priority_min(policy);
      int max_prio = sched_get_priority_max(policy);
      if (min_prio >= 0 && max_prio >= min_prio) {
        struct sched_param param;
        param.sched_priority = (priority >= PROC_PRIORITY_CRITICAL)
                               ? max_prio
                               : (min_prio + ((max_prio - min_prio) * 3) / 4);
        if (sched_setscheduler(0, policy, &param) == 0) return;
        rt_err = (errno != 0) ? errno : EINVAL;
      } else {
        rt_err = ENOTSUP;
      }
    }
#endif

    int nice_target = 0;
    if (priority == PROC_PRIORITY_ABOVE) nice_target = -5;
    else if (priority == PROC_PRIORITY_HIGH) nice_target = -10;
    else if (priority >= PROC_PRIORITY_CRITICAL) nice_target = -15;

#if defined(__linux__)
    if (proc_set_nice_all_threads(nice_target) == 0) return;
#else
    if (setpriority(PRIO_PROCESS, 0, nice_target) == 0) return;
#endif
    nice_err = (errno != 0) ? errno : EINVAL;
    if (priority >= PROC_PRIORITY_ABOVE) {
      thrd_log_priority_failure_once("Process", priority, rt_err, nice_err);
    }
  }

  /* Get current time in milliseconds (for timeouts, elapsed time tracking) */
  static inline uint64_t get_time_ms(void) {
#if defined(CLOCK_MONOTONIC)
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
      return (uint64_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
    }
#endif
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)(tv.tv_sec * 1000 + tv.tv_usec / 1000);
  }

  /* Get current time in microseconds (for performance measurements) */
  static inline uint64_t get_time_us(void) {
#if defined(CLOCK_MONOTONIC)
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
      return (uint64_t)(ts.tv_sec * 1000000 + ts.tv_nsec / 1000);
    }
#endif
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)(tv.tv_sec * 1000000 + tv.tv_usec);
  }

#endif

#endif /* MISRC_THREADING_H */
