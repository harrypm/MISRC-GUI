/*
 * MISRC's core policy (common/threading.h): which CPUs the capture process
 * keeps to, on the CPU layouts it meets.
 *
 * The case behind it (2026-12-04): on an i9-7980XE, Turbo Boost Max 3.0
 * gives cores 8 and 10 a 4.4 GHz max against 4.2 GHz for the other 16. The
 * old big.LITTLE detection ("the CPUs with the highest max clock") took
 * those two for a big cluster and pinned all of MISRC GUI to CPUs
 * 8,10,26,28 - 2 of 18 cores, the two ITMT also steers every other
 * program's busiest threads onto - and the MS2130 dropped frames as soon as
 * vrecord recorded beside it.
 *
 * harrypm 2026-12-04: faster systems use more cores (half the fast
 * cluster, at least 4, no upper limit); ARM64 boards and other low-power
 * systems (not Android) use every core, fast and slow, with the work
 * divided between them.
 */
#include "../common/threading.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "line %d: %s\n", __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

enum { MAX_TEST_CPUS = 128 };

/* Intel-style numbering: core c's threads are CPU c and CPU c + cores. */
static int intel_smt(thrd_cpu_info_t *cpus, int cores, int smt, const long *khz)
{
    int n = 0;
    for (int t = 0; t < smt; t++) {
        for (int c = 0; c < cores; c++) {
            cpus[n].cpu = c + t * cores;
            cpus[n].core = c;
            cpus[n].max_khz = khz ? khz[c] : 0;
            cpus[n].allowed = 1;
            n++;
        }
    }
    return n;
}

/* An SoC without SMT: CPU i is core i; slow cores first, as RK33xx /
 * RK35xx number them. */
static int soc(thrd_cpu_info_t *cpus, int slow, long slow_khz, int fast, long fast_khz)
{
    int n = 0;
    for (int i = 0; i < slow + fast; i++) {
        cpus[n].cpu = i;
        cpus[n].core = i;
        cpus[n].max_khz = i < slow ? slow_khz : fast_khz;
        cpus[n].allowed = 1;
        n++;
    }
    return n;
}

/* Alder Lake / Raptor Lake numbering: P-core c is CPUs 2c and 2c + 1, the
 * E-cores follow, one CPU each. */
static int hybrid(thrd_cpu_info_t *cpus, int p_cores, long p_khz, int e_cores, long e_khz)
{
    int n = 0;
    for (int c = 0; c < p_cores; c++) {
        for (int t = 0; t < 2; t++) {
            cpus[n].cpu = 2 * c + t;
            cpus[n].core = 2 * c;
            cpus[n].max_khz = p_khz;
            cpus[n].allowed = 1;
            n++;
        }
    }
    for (int e = 0; e < e_cores; e++) {
        cpus[n].cpu = 2 * p_cores + e;
        cpus[n].core = 2 * p_cores + e;
        cpus[n].max_khz = e_khz;
        cpus[n].allowed = 1;
        n++;
    }
    return n;
}

static void check_set(const cpu_set_t *set, const int *expected, int count)
{
    CHECK(CPU_COUNT(set) == count);
    for (int i = 0; i < count; i++) {
        CHECK(CPU_ISSET(expected[i], set));
    }
}

static void check_text(const cpu_set_t *set, const char *expected)
{
    char text[256];
    thrd_cpu_set_format(set, text, sizeof(text));
    if (strcmp(text, expected) != 0) {
        fprintf(stderr, "set \"%s\", expected \"%s\"\n", text, expected);
        exit(EXIT_FAILURE);
    }
}

static void test_turbo_boost_max_favoured_cores(void)
{
    /* i9-7980XE: 18 cores x 2 threads, cores 8 and 10 favoured (4.4 GHz) */
    thrd_cpu_info_t cpus[MAX_TEST_CPUS];
    long khz[18];
    cpu_set_t set;
    for (int c = 0; c < 18; c++) khz[c] = 4200000;
    khz[8] = khz[10] = 4400000;
    int n = intel_smt(cpus, 18, 2, khz);

    /* half of 18 cores = 9: the nine highest cores that are neither
     * favoured nor CPU 0's, with their siblings */
    CHECK(thrd_core_set_pick(cpus, n, -1, 0, &set) == 18);
    const int expected[] = {17, 16, 15, 14, 13, 12, 11, 9, 7, 35, 34, 33, 32, 31, 30, 29, 27, 25};
    check_set(&set, expected, 18);
    CHECK(!CPU_ISSET(8, &set) && !CPU_ISSET(10, &set) && !CPU_ISSET(26, &set) && !CPU_ISSET(28, &set));
    CHECK(!CPU_ISSET(0, &set) && !CPU_ISSET(18, &set));
    check_text(&set, "7,9,11-17,25,27,29-35");

    /* a re-exec'd child already inside the set keeps it: nothing to
     * restrict */
    for (int i = 0; i < n; i++) cpus[i].allowed = CPU_ISSET(cpus[i].cpu, &set) ? 1 : 0;
    CHECK(thrd_core_set_pick(cpus, n, -1, 0, &set) == 0);

    /* MISRC_CPU_CORES: 2 cores; 0 = no core set; more than the machine has
     * = every allowed CPU, so no restriction */
    for (int i = 0; i < n; i++) cpus[i].allowed = 1;
    CHECK(thrd_core_set_pick(cpus, n, 2, 0, &set) == 4);
    const int two[] = {17, 16, 35, 34};
    check_set(&set, two, 4);
    CHECK(thrd_core_set_pick(cpus, n, 0, 0, &set) == 0);
    CHECK(thrd_core_set_pick(cpus, n, 64, 0, &set) == 0);

    /* taskset to CPUs 0-3: the user's limit stands */
    for (int i = 0; i < n; i++) cpus[i].allowed = cpus[i].cpu < 4;
    CHECK(thrd_core_set_pick(cpus, n, -1, 0, &set) == 0);

    /* the whole policy: a desktop, process-wide, no FLAC worker spread */
    for (int i = 0; i < n; i++) cpus[i].allowed = 1;
    thrd_core_policy_t policy;
    thrd_core_policy_pick(cpus, n, -1, 1, 0, &policy);
    CHECK(!policy.low_power && policy.process_wide && policy.core_count == 18 && policy.worker_count == 0);
    check_text(&policy.core_mask, "7,9,11-17,25,27,29-35");
    char line[512];
    thrd_core_policy_describe(&policy, line, sizeof(line));
    CHECK(strcmp(line, "Core set: 18 CPUs (7,9,11-17,25,27,29-35)") == 0);

    /* MISRC_CPU_CORES=0: no policy at all */
    thrd_core_policy_pick(cpus, n, 0, 1, 0, &policy);
    CHECK(!policy.process_wide && policy.core_count == 0 && policy.worker_count == 0);
}

static void test_symmetric(void)
{
    thrd_cpu_info_t cpus[MAX_TEST_CPUS];
    long khz[32];
    cpu_set_t set;

    /* 4 cores: the floor of 4 is every core - no restriction */
    for (int c = 0; c < 4; c++) khz[c] = 4000000;
    int n = intel_smt(cpus, 4, 2, khz);
    CHECK(thrd_core_set_pick(cpus, n, -1, 0, &set) == 0);

    /* 6 cores: half is 3, the floor makes it 4 - not CPU 0's */
    for (int c = 0; c < 6; c++) khz[c] = 4000000;
    n = intel_smt(cpus, 6, 2, khz);
    CHECK(thrd_core_set_pick(cpus, n, -1, 0, &set) == 8);
    check_text(&set, "2-5,8-11");

    /* 8 cores x 2: half = 4 cores, the highest four */
    for (int c = 0; c < 8; c++) khz[c] = 4000000;
    n = intel_smt(cpus, 8, 2, khz);
    CHECK(thrd_core_set_pick(cpus, n, -1, 0, &set) == 8);
    const int eight[] = {7, 6, 5, 4, 15, 14, 13, 12};
    check_set(&set, eight, 8);

    /* AMD CPPC preferred cores: a few percent apart, still one cluster.
     * 12 cores at 5.5 / 5.6 / 5.7 GHz -> 6: the three 5.5 GHz cores that
     * are not CPU 0's, then the highest three at 5.6; none at 5.7 */
    for (int c = 0; c < 12; c++) khz[c] = 5500000 + (c % 3) * 100000;
    n = intel_smt(cpus, 12, 2, khz);
    CHECK(thrd_core_set_pick(cpus, n, -1, 0, &set) == 12);
    const int cppc[] = {9, 6, 3, 10, 7, 4, 21, 18, 15, 22, 19, 16};
    check_set(&set, cppc, 12);
    for (int i = 0; i < n; i++) {
        if (CPU_ISSET(cpus[i].cpu, &set)) CHECK(cpus[i].max_khz < 5700000);
    }

    /* 32 cores x 2 (Threadripper): 16 cores, no cap at 8 */
    for (int c = 0; c < 32; c++) khz[c] = 5300000;
    n = intel_smt(cpus, 32, 2, khz);
    CHECK(thrd_core_set_pick(cpus, n, -1, 0, &set) == 32);
    check_text(&set, "16-31,48-63");

    /* no cpufreq at all (VMs): treated as symmetric, 12 cores -> 6 */
    n = intel_smt(cpus, 12, 2, NULL);
    CHECK(thrd_core_set_pick(cpus, n, -1, 0, &set) == 12);
    CHECK(!CPU_ISSET(0, &set) && CPU_ISSET(11, &set) && CPU_ISSET(23, &set));
}

static void test_big_little(void)
{
    thrd_cpu_info_t cpus[MAX_TEST_CPUS];
    cpu_set_t set;

    /* RK3399: CPUs 0-3 A53 1.416 GHz, 4-5 A72 1.8 GHz - the two big cores
     * (fewer than 4 is all the cluster has) */
    int n = soc(cpus, 4, 1416000, 2, 1800000);
    CHECK(thrd_core_set_pick(cpus, n, -1, 0, &set) == 2);
    const int a72[] = {4, 5};
    check_set(&set, a72, 2);
    CHECK(thrd_core_set_pick(cpus, n, -1, 1, &set) == 2);
    check_set(&set, a72, 2);

    /* Alder Lake i9-12900K: P-cores 0-7 (CPUs 2c, 2c+1) at 4.9 GHz with
     * cores 2 and 3 favoured (5.2), E-cores CPUs 16-23 at 3.9 GHz. */
    n = hybrid(cpus, 8, 4900000, 8, 3900000);
    for (int i = 0; i < n; i++) {
        if (cpus[i].core == 4 || cpus[i].core == 6) cpus[i].max_khz = 5200000;
    }
    /* 8 P-cores -> 4, no E-core, not favoured, not CPU 0's */
    CHECK(thrd_core_set_pick(cpus, n, -1, 0, &set) == 8);
    const int pcores[] = {14, 15, 12, 13, 10, 11, 8, 9};
    check_set(&set, pcores, 8);

    /* taskset onto the E-cores only: no big core allowed, keep the limit */
    for (int i = 0; i < n; i++) cpus[i].allowed = cpus[i].cpu >= 16;
    CHECK(thrd_core_set_pick(cpus, n, -1, 0, &set) == 0);
}

static void test_low_power_detection(void)
{
    thrd_cpu_info_t cpus[MAX_TEST_CPUS];
    long khz[18];
    char why[64];

    /* not x86: an ARM64 board, whatever its layout */
    int n = soc(cpus, 0, 0, 4, 2400000);
    CHECK(thrd_low_power_pick(cpus, n, 0, 0, why, sizeof(why)) == 1);
    CHECK(strcmp(why, "not x86") == 0);

    /* x86 with a system battery: laptops, handhelds */
    for (int c = 0; c < 8; c++) khz[c] = 4800000;
    n = intel_smt(cpus, 8, 2, khz);
    CHECK(thrd_low_power_pick(cpus, n, 1, 1, why, sizeof(why)) == 1);
    CHECK(strcmp(why, "battery") == 0);
    /* ... and the same CPU on a desk */
    CHECK(thrd_low_power_pick(cpus, n, 1, 0, why, sizeof(why)) == 0);

    /* i9-7980XE: a desktop */
    for (int c = 0; c < 18; c++) khz[c] = 4200000;
    khz[8] = khz[10] = 4400000;
    n = intel_smt(cpus, 18, 2, khz);
    CHECK(thrd_low_power_pick(cpus, n, 1, 0, why, sizeof(why)) == 0);

    /* i5-1235U mini PC: 2 P-cores (4.4) + 8 E-cores (3.3), no battery */
    n = hybrid(cpus, 2, 4400000, 8, 3300000);
    CHECK(thrd_low_power_pick(cpus, n, 1, 0, why, sizeof(why)) == 1);
    CHECK(strcmp(why, "hybrid CPU, 2 fast cores of 10") == 0);

    /* i5-12600K desktop: 6 P-cores + 4 E-cores - more than 4 fast cores */
    n = hybrid(cpus, 6, 4900000, 4, 3600000);
    CHECK(thrd_low_power_pick(cpus, n, 1, 0, why, sizeof(why)) == 0);

    /* N100: 4 E-cores, symmetric, no battery - a desktop by the test, and
     * the floor of 4 already gives it every core */
    n = soc(cpus, 0, 0, 4, 3400000);
    CHECK(thrd_low_power_pick(cpus, n, 1, 0, why, sizeof(why)) == 0);
    cpu_set_t set;
    CHECK(thrd_core_set_pick(cpus, n, -1, 0, &set) == 0);
}

static void test_low_power_policy(void)
{
    thrd_cpu_info_t cpus[MAX_TEST_CPUS];
    thrd_core_policy_t policy;
    char line[512];

    /* RK3399 (RockPro64): every core; the hot path on the A72 pair, FLAC
     * workers on all six; nothing process-wide */
    int n = soc(cpus, 4, 1416000, 2, 1800000);
    thrd_core_policy_pick(cpus, n, -1, 0, 0, &policy);
    CHECK(policy.low_power && !policy.process_wide);
    CHECK(policy.core_count == 2 && policy.worker_count == 6);
    check_text(&policy.core_mask, "4-5");
    check_text(&policy.worker_mask, "0-5");
    thrd_core_policy_describe(&policy, line, sizeof(line));
    CHECK(strcmp(line, "Low-power system (not x86): every CPU; capture threads on 4-5, "
                       "FLAC workers on 0-5") == 0);

    /* RK3588: A55 0-3 at 1.8 GHz, A76 4-7 at 2.4 / 2.256 GHz - all four
     * A76 are the fast cluster */
    n = soc(cpus, 4, 1800000, 4, 2400000);
    cpus[6].max_khz = cpus[7].max_khz = 2256000;
    thrd_core_policy_pick(cpus, n, -1, 0, 0, &policy);
    CHECK(policy.low_power && !policy.process_wide);
    check_text(&policy.core_mask, "4-7");
    check_text(&policy.worker_mask, "0-7");

    /* Raspberry Pi 5: 4 x A76, symmetric - nothing to pin or spread */
    n = soc(cpus, 0, 0, 4, 2400000);
    thrd_core_policy_pick(cpus, n, -1, 0, 0, &policy);
    CHECK(policy.low_power && !policy.process_wide);
    CHECK(policy.core_count == 0 && policy.worker_count == 0);
    thrd_core_policy_describe(&policy, line, sizeof(line));
    CHECK(strcmp(line, "Low-power system (not x86): every CPU") == 0);

    /* an 8-core laptop: every CPU */
    long khz[8];
    for (int c = 0; c < 8; c++) khz[c] = 4800000;
    n = intel_smt(cpus, 8, 2, khz);
    thrd_core_policy_pick(cpus, n, -1, 1, 1, &policy);
    CHECK(policy.low_power && !policy.process_wide && policy.core_count == 0);

    /* i5-1235U mini PC: the hot path on the two P-cores, FLAC workers on
     * all 12 CPUs */
    n = hybrid(cpus, 2, 4400000, 8, 3300000);
    thrd_core_policy_pick(cpus, n, -1, 1, 0, &policy);
    CHECK(policy.low_power && !policy.process_wide);
    check_text(&policy.core_mask, "0-3");
    check_text(&policy.worker_mask, "0-11");

    /* MISRC_CPU_CORES=1 on the RockPro64: a process-wide set of one core
     * (an A72, not CPU 0's) - the board is still low-power for the output
     * queue */
    n = soc(cpus, 4, 1416000, 2, 1800000);
    thrd_core_policy_pick(cpus, n, 1, 0, 0, &policy);
    CHECK(policy.low_power && policy.process_wide && policy.core_count == 1 && policy.worker_count == 0);
    check_text(&policy.core_mask, "5");

    /* taskset onto the A53s only: no fast core allowed, nothing pinned */
    for (int i = 0; i < n; i++) cpus[i].allowed = cpus[i].cpu < 4;
    thrd_core_policy_pick(cpus, n, -1, 0, 0, &policy);
    CHECK(policy.low_power && policy.core_count == 0 && policy.worker_count == 0);
}

static void test_this_machine(void)
{
    /* the real sysfs reader: every online CPU, a core for each */
    thrd_cpu_info_t *cpus = NULL;
    int n = thrd_core_set_read_cpus(&cpus);
    CHECK(n >= 1 && cpus != NULL);
    for (int i = 0; i < n; i++) {
        CHECK(cpus[i].cpu >= 0 && cpus[i].core >= 0 && cpus[i].core <= cpus[i].cpu);
    }
    free(cpus);

    /* the shared policy, as main() logs it; asked twice, the same answer */
    const thrd_core_policy_t *policy = thrd_core_policy();
    CHECK(policy->ready && policy == thrd_core_policy());
    char line[640];
    thrd_core_policy_describe(policy, line, sizeof(line));
    printf("This machine: %d online CPUs, battery %s. %s\n", n,
           thrd_system_has_battery() ? "yes" : "no", line);
}

int main(void)
{
    test_turbo_boost_max_favoured_cores();
    test_symmetric();
    test_big_little();
    test_low_power_detection();
    test_low_power_policy();
    test_this_machine();
    puts("Core policy: favoured-core turbo bins are not a cluster, half the fast cluster (at least 4, "
         "no cap) on desktops, every core on low-power systems, user limits kept passed");
    return 0;
}
