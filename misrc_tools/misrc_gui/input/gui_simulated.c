/*
 * MISRC GUI - synthetic sample sources, see gui_simulated.h.
 *
 * The generator thread streams pre-generated Test Gen frames (or the
 * RTL-SDR stand-in's I/Q station) into BUF_CAPTURE_RF as raw 32-bit
 * capture words. Both tape channels follow app->settings.video_system; a
 * system change regenerates both and restarts both streams together. The
 * tape format (app->settings.gen_tape_format) parameterizes the RF
 * modulation only: a format change regenerates and restarts the RF stream
 * while CH1's composite stream keeps flowing (user request 2026-11-03).
 *
 * The pacer (gui_sim_pacer_t) is shared with the device simulations in
 * gui_device_sim.c: wall-clock pacing at the nominal rate as the upper
 * bound, backpressure from every downstream stage below it, so a synthetic
 * stream never loses a sample anywhere in the pipeline.
 */

#include "gui_simulated.h"
#include "gui_device_sim.h"
#include "../core/gui_app.h"
#include "../processing/gui_extract.h"
#include "../processing/gui_display_thread.h"
#include "../output/gui_record.h"
#include "../signal/gui_cvbs.h"
#include "../signal/gui_demod.h"
#include "../signal/gui_testgen.h"
#include "../../common/buffer_manager.h"
#include "../../common/misrc_debug.h"
#include "../../common/threading.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <stdatomic.h>

//-----------------------------------------------------------------------------
// Raw capture words
//-----------------------------------------------------------------------------

// The raw 32-bit capture format the extraction thread decodes:
//   bits 0-11:  channel A (12-bit, stored as 2047 - sample)
//   bits 12-19: AUX (0 here)
//   bits 20-31: channel B (12-bit, stored as 2047 - sample)
static inline uint32_t encode_raw_sample(int a, int b) {
    if (a > 2047) a = 2047;
    if (a < -2048) a = -2048;
    if (b > 2047) b = 2047;
    if (b < -2048) b = -2048;
    return (uint32_t)((2047 - a) & 0xFFF) | ((uint32_t)((2047 - b) & 0xFFF) << 20);
}

static uint64_t sim_now_ns(void) {
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

//-----------------------------------------------------------------------------
// Downstream backpressure
//-----------------------------------------------------------------------------

static _Atomic(gui_app_t *) s_bound_app;

void gui_simulated_bind_app(gui_app_t *app) {
    atomic_store(&s_bound_app, app);
}

gui_app_t *gui_simulated_bound_app(void) {
    return atomic_load(&s_bound_app);
}

// One extraction block: 65536 samples, 256 KiB of raw words, and the same
// 256 KiB as a BUF_DISPLAY frame (two int16 channels).
#define SIM_BLOCK_BYTES ((size_t)SIM_BUFFER_SIZE * sizeof(uint32_t))
// Raw capture + display blocks queued. LOW: no new batch above it. CEIL:
// a batch may not push the queue past it (a Magewell frame is many blocks
// at once). Both stay under CVBS_SHED_L1_ON (32, gui_cvbs.c), so the
// Video panels never shed picture work for a synthetic source, and far
// under the display thread's backlog cut (DISPLAY_BACKLOG_TRIM, 256).
#define SIM_LOW_QUEUED_BLOCKS  6u
#define SIM_CEIL_QUEUED_BLOCKS 24u
// RF Preview input queue (RF_QUEUE_MAX_US, 200 ms, rejects input).
#define SIM_LOW_PREVIEW_US     40000u
// Radio feed ring (RADIO_RING, 4 Mi samples, drops when full).
#define SIM_LOW_RADIO_SAMPLES  (1u << 20)
// Record FIFOs (the display stride starts at 50 % of 8 GiB) and the spill.
#define SIM_LOW_RECORD_BYTES   ((size_t)64 << 20)
// Clockgen audio FIFO (drops when full) and the simulated card's reader.
#define SIM_LOW_AUDIO_BYTES    ((size_t)16 << 20)
#define SIM_LOW_AUDIO_LAG_MS   250u

static size_t buf_fill(buffer_manager_t *b, buffer_id_t id) {
    return bufmgr_is_initialized(b, id) ? bufmgr_fill_level(b, id) : 0;
}

const char *gui_simulated_downstream_busy(gui_app_t *app, size_t incoming_bytes) {
    if (!app || !app->is_capturing) return NULL;
    buffer_manager_t *b = &app->buffers;

    // Capture ring and, when a display thread drains it, the display FIFO:
    // every raw block becomes one display block.
    size_t queued = buf_fill(b, BUF_CAPTURE_RF);
    display_thread_t *dt = app->display_thread;
    if (dt && atomic_load(&dt->running) && !app->headless_server) queued += buf_fill(b, BUF_DISPLAY);
    const size_t q = queued / SIM_BLOCK_BYTES;
    const size_t in = (incoming_bytes + SIM_BLOCK_BYTES - 1) / SIM_BLOCK_BYTES;
    if (q > SIM_LOW_QUEUED_BLOCKS || (q && q + in > SIM_CEIL_QUEUED_BLOCKS)) return "display";

    uint64_t preview_us = 0;
    gui_video_rf_queue_status(&preview_us, NULL);
    if (preview_us > SIM_LOW_PREVIEW_US) return "rf-preview";

    uint64_t radio = 0;
    gui_demod_feed_status(&radio, NULL);
    if (radio > SIM_LOW_RADIO_SAMPLES) return "radio";

    if (app->is_recording) {
        for (int ch = 0; ch < 2; ch++) {
            if (buf_fill(b, ch ? BUF_RECORD_B : BUF_RECORD_A) > SIM_LOW_RECORD_BYTES ||
                gui_record_spill_backlog_bytes(ch) > 0)
                return "record";
        }
    }

    if (buf_fill(b, BUF_CAPTURE_AUDIO) > SIM_LOW_AUDIO_BYTES) return "audio";
    if (gui_device_sim_audio_lag_ms() > SIM_LOW_AUDIO_LAG_MS) return "clockgen-audio";
    return NULL;
}

//-----------------------------------------------------------------------------
// Pacer
//-----------------------------------------------------------------------------

// A producer this far behind the wall clock (throttled, or a slow batch)
// re-bases the clock instead of bursting to catch up.
#define SIM_REBASE_NS 50000000ull
#define SIM_LOG_NS    2000000000ull

// The master producer's sample clock (gui_simulated_rf_clock).
static atomic_uint_fast32_t s_clock_rate, s_clock_epoch;
static atomic_uint_fast64_t s_clock_samples;

void gui_simulated_rf_clock(uint32_t *rate, uint64_t *samples, uint32_t *epoch) {
    if (epoch) *epoch = (uint32_t)atomic_load(&s_clock_epoch);
    if (rate) *rate = (uint32_t)atomic_load(&s_clock_rate);
    if (samples) *samples = atomic_load(&s_clock_samples);
}

void gui_sim_pacer_init(gui_sim_pacer_t *p, const char *name, uint32_t rate, bool master) {
    memset(p, 0, sizeof(*p));
    p->name = name;
    p->rate = rate ? rate : SIM_SAMPLE_RATE;
    p->master = master;
    p->t0_ns = p->start_ns = p->log_ns = sim_now_ns();
    if (master) {
        atomic_store(&s_clock_samples, 0);
        atomic_store(&s_clock_rate, p->rate);
        atomic_fetch_add(&s_clock_epoch, 1);
    }
}

bool gui_sim_pacer_room(gui_sim_pacer_t *p, gui_app_t *app, size_t incoming_bytes) {
    const char *busy = gui_simulated_downstream_busy(app, incoming_bytes);
    const uint64_t t = sim_now_ns();
    if (!busy) {
        p->busy_since_ns = 0;
        return true;
    }
    if (!p->busy_since_ns) p->busy_since_ns = p->busy_log_ns = t;
    if (t - p->busy_log_ns >= SIM_LOG_NS && misrc_debug_enabled()) {
        // a stage that stops draining holds the stream: say which
        fprintf(stderr, "[SIMPACE] %s held for %.1f s by %s\n", p->name,
                (double)(t - p->busy_since_ns) * 1e-9, busy);
        p->busy_log_ns = t;
    }
    thrd_sleep_ms(1);
    p->throttled_ns += sim_now_ns() - t;
    p->waits++;
    p->last_busy = busy;
    return false;
}

static void pacer_log(gui_sim_pacer_t *p, uint64_t now) {
    gui_app_t *app = gui_simulated_bound_app();
    const double dt = (double)(now - p->log_ns) * 1e-9;
    const double total = (double)(now - p->start_ns) * 1e-9;
    if (!app || dt <= 0.0 || total <= 0.0) return;
    buffer_manager_t *b = &app->buffers;
    display_thread_t *disp = app->display_thread;
    uint64_t preview_lost = 0, radio_dropped = 0;
    gui_video_rf_queue_status(NULL, &preview_lost);
    gui_demod_feed_status(NULL, &radio_dropped);
    fprintf(stderr,
            "[SIMPACE] %s %.2f MSPS (avg %.2f, nominal %.2f) throttled %.0f%%%s%s | "
            "RF drops %u DISP drops %u cuts %llu shed %llu | preview lost %llu | radio dropped %llu | "
            "rec drops %u/%u | audio drops %llu | missed %llu errors %llu\n",
            p->name, (double)(p->produced - p->log_produced) / dt / 1e6,
            (double)p->produced / total / 1e6, p->rate / 1e6,
            (double)(p->throttled_ns - p->log_throttled_ns) * 1e-9 / dt * 100.0,
            p->last_busy ? " by " : "", p->last_busy ? p->last_busy : "",
            (unsigned)atomic_load(&b->stats[BUF_CAPTURE_RF].write_drops),
            (unsigned)atomic_load(&b->stats[BUF_DISPLAY].write_drops),
            (unsigned long long)(disp ? atomic_load(&disp->frames_dropped) : 0),
            (unsigned long long)gui_cvbs_display_shed_frames(),
            (unsigned long long)preview_lost, (unsigned long long)radio_dropped,
            (unsigned)atomic_load(&b->stats[BUF_RECORD_A].write_drops),
            (unsigned)atomic_load(&b->stats[BUF_RECORD_B].write_drops),
            (unsigned long long)atomic_load(&app->rb_drop_count),
            (unsigned long long)atomic_load(&app->missed_frame_count),
            (unsigned long long)atomic_load(&app->error_count));
    p->log_ns = now;
    p->log_produced = p->produced;
    p->log_throttled_ns = p->throttled_ns;
    p->last_busy = NULL;
}

uint64_t gui_sim_pacer_advance(gui_sim_pacer_t *p, uint64_t samples) {
    const uint64_t now = sim_now_ns();
    p->produced += samples;
    p->paced += samples;
    gui_rf_preview_worker_note_lossless_source();
    if (p->master) atomic_fetch_add(&s_clock_samples, samples);
    if (p->master && now - p->log_ns >= SIM_LOG_NS && misrc_debug_enabled()) pacer_log(p, now);
    const uint64_t due = p->t0_ns + (uint64_t)((double)p->paced * 1e9 / (double)p->rate);
    if (due > now) return due - now;
    if (now - due > SIM_REBASE_NS) {
        p->t0_ns = now;
        p->paced = 0;
    }
    return 0;
}

//-----------------------------------------------------------------------------
// Generator thread
//-----------------------------------------------------------------------------

static gui_sim_feed_t s_feed = GUI_SIM_FEED_TESTGEN;
static uint32_t s_rate = SIM_SAMPLE_RATE;

// Pre-generated tape loops, already scaled to the 12-bit capture domain.
// cvbs holds the composite colour-frame sequence (gui_testgen_loop_frames:
// PAL 4 frames, NTSC/SECAM 2) so the subcarrier and the PAL V-switch run
// on across the loop seam; rf holds two frames (SECAM's D'r/D'b cadence
// and ident alternate every frame). Each stream keeps its own position so
// a format change restarts the RF stream alone.
typedef struct {
    int system, format;     // -1: not generated yet
    int16_t *cvbs, *rf;
    size_t cvbs_len, rf_len, frame_samples;
    size_t cvbs_pos, rf_pos;
} sim_tape_t;

// Channel scales. CVBS 2170: measured from the real EBU HackDAC reference
// FLAC (sync tip -0.32, white bar +0.74, chroma peak clipping at +0.99 in
// the 12-bit tool domain). Tape RF 1024 (12-bit feed) - DO NOT CHANGE: the
// RF decode is frequency/envelope based, so the absolute scale is free and
// 1024 keeps the ~0.72-0.87 generator amplitude inside the domain with
// headroom. The 10-bit feed (DdD / FX3ADC) uses about 3/4 of its range
// with the two low bits of the 12-bit container clear.
#define SIM_CVBS_SCALE   2170.0
#define SIM_RF_SCALE     1024.0
#define SIM_RF10_SCALE   1700.0

static void tape_scale(int16_t *v, size_t n, double scale, int mask) {
    for (size_t i = 0; i < n; i++) v[i] = (int16_t)((int)((double)v[i] / 32767.0 * scale) & mask);
}

static void tape_gen_rf(sim_tape_t *t, gui_sim_feed_t feed, uint32_t rate) {
    for (uint32_t f = 0; f < 2; f++)
        gui_testgen_rf_frame((gui_testgen_system_t)t->system, (gui_testgen_format_t)t->format,
                             t->rf + f * t->frame_samples, t->frame_samples, rate, f);
    if (feed == GUI_SIM_FEED_RF_A10) tape_scale(t->rf, t->rf_len, SIM_RF10_SCALE, ~3);
    else tape_scale(t->rf, t->rf_len, SIM_RF_SCALE, ~0);
    t->rf_pos = 0;
}

// Follow the app's system and tape format. A system change regenerates
// both loops and restarts both streams; a format change only the RF.
static void tape_update(sim_tape_t *t, gui_app_t *app, gui_sim_feed_t feed, uint32_t rate) {
    const int system = gui_testgen_clamp_system(app->settings.video_system);
    const int format = gui_testgen_clamp_format(app->settings.gen_tape_format);
    const bool want_cvbs = feed == GUI_SIM_FEED_TESTGEN;
    if (system == t->system && format == t->format) return;
    const char *sys_name = gui_testgen_system_name((gui_testgen_system_t)system);
    const char *fmt_name = gui_testgen_format_name((gui_testgen_format_t)format);
    if (system == t->system) {
        t->format = format;
        if (t->rf_len) tape_gen_rf(t, feed, rate);
        fprintf(stderr, "[SIM] %s %s: CH2 tape RF regenerated, CH1 CVBS continuous\n", sys_name, fmt_name);
        return;
    }
    t->system = system;
    t->format = format;
    const size_t spf = gui_testgen_frame_samples((gui_testgen_system_t)system, rate);
    const int cvbs_frames = gui_testgen_loop_frames((gui_testgen_system_t)system);
    free(t->cvbs);
    free(t->rf);
    t->cvbs = want_cvbs && spf ? malloc((size_t)cvbs_frames * spf * sizeof(int16_t)) : NULL;
    t->rf = spf ? malloc(2 * spf * sizeof(int16_t)) : NULL;
    if (!t->rf || (want_cvbs && !t->cvbs)) {
        // out of memory: stream silence rather than stale geometry
        free(t->cvbs);
        free(t->rf);
        t->cvbs = t->rf = NULL;
        t->cvbs_len = t->rf_len = t->frame_samples = 0;
        return;
    }
    t->frame_samples = spf;
    t->rf_len = 2 * spf;
    t->cvbs_len = want_cvbs ? (size_t)cvbs_frames * spf : 0;
    for (int f = 0; f < (want_cvbs ? cvbs_frames : 0); f++)
        gui_testgen_frame((gui_testgen_system_t)system, t->cvbs + (size_t)f * spf, spf, rate, (uint32_t)f);
    if (want_cvbs) tape_scale(t->cvbs, t->cvbs_len, SIM_CVBS_SCALE, ~0);
    t->cvbs_pos = 0;
    tape_gen_rf(t, feed, rate);
    fprintf(stderr, "[SIM] %s %s: regenerated (%s%zu samples a frame at %.3f MSPS)\n", sys_name, fmt_name,
            want_cvbs ? "CH1 CVBS + CH2 tape RF, " : "tape RF, ", spf, rate / 1e6);
}

static inline int tape_next(const int16_t *loop, size_t len, size_t *pos) {
    if (!len) return 0;
    const int v = loop[*pos];
    if (++*pos == len) *pos = 0;
    return v;
}

// The RTL-SDR stand-in's station: FM, 75 kHz deviation, 1 kHz tone, at
// +300 kHz (the Radio panel's tuned line), a little noise under it.
typedef struct {
    double phase, tone;
    uint32_t noise;
} sim_iq_t;

// One batch of raw words. swap_ab: the extraction thread swaps raw A/B for
// MISRC-mode captures (the display's CH1 is fed from raw slot B), so the
// two-channel feeds write each signal into the raw slot that lands on the
// display channel it belongs to - CH1 CVBS / CH2 tape RF, CH1 I / CH2 Q
// (without it the I/Q station showed at -300 kHz).
static void sim_fill_batch(uint32_t *out, size_t n, gui_sim_feed_t feed, sim_tape_t *t, sim_iq_t *iq,
                     uint32_t rate, bool swap_ab) {
    switch (feed) {
    case GUI_SIM_FEED_IQ: {
        const double two_pi = 6.283185307179586;
        for (size_t i = 0; i < n; i++) {
            iq->tone += two_pi * 1000.0 / (double)rate;
            if (iq->tone > two_pi) iq->tone -= two_pi;
            iq->phase += two_pi * (300000.0 + 75000.0 * sin(iq->tone)) / (double)rate;
            if (iq->phase > two_pi) iq->phase -= two_pi;
            iq->noise ^= iq->noise << 13;
            iq->noise ^= iq->noise >> 17;
            iq->noise ^= iq->noise << 5;
            const int i_s = (int)(900.0 * cos(iq->phase)) + (int)(iq->noise & 63) - 32;
            const int q_s = (int)(900.0 * sin(iq->phase)) + (int)((iq->noise >> 8) & 63) - 32;
            out[i] = swap_ab ? encode_raw_sample(q_s, i_s) : encode_raw_sample(i_s, q_s);
        }
        break;
    }
    case GUI_SIM_FEED_RF_A10: // one ADC, on A
        for (size_t i = 0; i < n; i++) out[i] = encode_raw_sample(tape_next(t->rf, t->rf_len, &t->rf_pos), 0);
        break;
    case GUI_SIM_FEED_TESTGEN:
    default:
        for (size_t i = 0; i < n; i++) {
            const int cvbs = tape_next(t->cvbs, t->cvbs_len, &t->cvbs_pos);
            const int rf = tape_next(t->rf, t->rf_len, &t->rf_pos);
            out[i] = swap_ab ? encode_raw_sample(rf, cvbs) : encode_raw_sample(cvbs, rf);
        }
        break;
    }
}

static int simulated_capture_thread(void *ctx) {
    gui_app_t *app = (gui_app_t *)ctx;
    const gui_sim_feed_t feed = s_feed;
    const uint32_t rate = s_rate;
    const size_t batch_bytes = SIM_BUFFER_SIZE * sizeof(uint32_t);
    uint32_t *batch = malloc(batch_bytes);
    if (!batch) {
        fprintf(stderr, "[SIM] Failed to allocate the batch buffer\n");
        return -1;
    }
    sim_tape_t tape = { .system = -1, .format = -1 };
    sim_iq_t iq = { .noise = 0x2545F491u };
    gui_sim_pacer_t pacer;
    gui_sim_pacer_init(&pacer, "SIM", rate, true);

    fprintf(stderr, "[SIM] Generator started: %s at %.3f MSPS into BUF_CAPTURE_RF (lossless, paced)\n",
            feed == GUI_SIM_FEED_IQ ? "I/Q FM station at +300 kHz"
            : feed == GUI_SIM_FEED_RF_A10 ? "10-bit tape RF on A" : "CH1 CVBS + CH2 tape RF", rate / 1e6);
    atomic_store(&app->stream_synced, true);
    atomic_store(&app->sample_rate, rate);

    ringbuffer_t *ring = &app->buffers.buffers[BUF_CAPTURE_RF];
    while (atomic_load(&app->sim_running)) {
        if (feed != GUI_SIM_FEED_IQ) tape_update(&tape, app, feed, rate);
        // Mirrors gui_extract.c's swap: the recording-time runtime latch and
        // the v1.5/v2.5 wiring override.
        bool swap_ab = app->is_recording ? app->capture_mode_runtime_misrc : app->user_capture_mode_misrc;
        if (swap_ab && app->settings.misrc_v15_v25_ab_swap) swap_ab = false;
        sim_fill_batch(batch, SIM_BUFFER_SIZE, feed, &tape, &iq, rate, swap_ab);

        // Write this batch, however long the pipeline takes to make room:
        // a synthetic source never drops.
        bool written = false;
        while (!written && atomic_load(&app->sim_running)) {
            atomic_store(&app->last_callback_time_ms, get_time_ms());
            if (!gui_sim_pacer_room(&pacer, app, batch_bytes)) continue;
            if (bufmgr_ensure_init(&app->buffers, BUF_CAPTURE_RF) == 0 &&
                ring->buffer_size - bufmgr_fill_level(&app->buffers, BUF_CAPTURE_RF) >= batch_bytes) {
                void *dst = bufmgr_write_begin(&app->buffers, BUF_CAPTURE_RF, batch_bytes, NULL);
                if (dst) {
                    memcpy(dst, batch, batch_bytes);
                    bufmgr_write_end(&app->buffers, BUF_CAPTURE_RF, batch_bytes);
                    written = true;
                    break;
                }
            }
            thrd_sleep_ms(1);
        }
        if (!written) break;
        atomic_store(&app->last_callback_time_ms, get_time_ms());

        for (uint64_t ns = gui_sim_pacer_advance(&pacer, SIM_BUFFER_SIZE);
             ns >= 1000000ull && atomic_load(&app->sim_running); ns -= ns > 20000000ull ? 20000000ull : ns) {
            thrd_sleep_ms((int)((ns > 20000000ull ? 20000000ull : ns) / 1000000ull));
        }
    }

    fprintf(stderr, "[SIM] Generator exiting after %llu samples (%.3f MSPS average)\n",
            (unsigned long long)pacer.produced,
            (double)pacer.produced / ((double)(sim_now_ns() - pacer.start_ns) * 1e-9) / 1e6);
    free(batch);
    free(tape.cvbs);
    free(tape.rf);
    return 0;
}

//-----------------------------------------------------------------------------
// Public API
//-----------------------------------------------------------------------------

static int simulated_start(gui_app_t *app);

int gui_simulated_start(gui_app_t *app) {
    s_feed = GUI_SIM_FEED_TESTGEN;
    s_rate = SIM_SAMPLE_RATE;
    return simulated_start(app);
}

int gui_simulated_start_feed(gui_app_t *app, gui_sim_feed_t feed, uint32_t rate_hz) {
    s_feed = feed;
    s_rate = rate_hz ? rate_hz : SIM_SAMPLE_RATE;
    return simulated_start(app);
}

static int simulated_start(gui_app_t *app) {
    fprintf(stderr, "[SIM] Starting simulated capture\n");
    if (!gui_simulated_bound_app()) gui_simulated_bind_app(app);
    bufmgr_reset_stats(&app->buffers, BUF_COUNT);

    // Reset statistics
    atomic_store(&app->total_samples, 0);
    atomic_store(&app->samples_a, 0);
    atomic_store(&app->samples_b, 0);
    atomic_store(&app->frame_count, 0);
    atomic_store(&app->missed_frame_count, 0);
    atomic_store(&app->error_count, 0);
    atomic_store(&app->parser_error_count, 0);
    atomic_store(&app->system_error_count, 0);
    atomic_store(&app->error_count_a, 0);
    atomic_store(&app->error_count_b, 0);
    atomic_store(&app->clip_count_a_pos, 0);
    atomic_store(&app->clip_count_a_neg, 0);
    atomic_store(&app->clip_count_b_pos, 0);
    atomic_store(&app->clip_count_b_neg, 0);
    atomic_store(&app->rb_wait_count, 0);
    atomic_store(&app->rb_drop_count, 0);
    atomic_store(&app->stream_synced, false);
    atomic_store(&app->sample_rate, s_rate);
    atomic_store(&app->last_callback_time_ms, get_time_ms());

    // Reset display buffers
    app->display_samples_available_a = 0;
    app->display_samples_available_b = 0;

    atomic_store(&app->sim_running, true);
    app->is_capturing = true;

    // Extraction thread: BUF_CAPTURE_RF -> BUF_DISPLAY, statistics, RF
    // Preview / Radio taps and recording.
    int r = gui_extract_start(app);
    if (r < 0) {
        fprintf(stderr, "[SIM] Failed to start extraction thread\n");
        gui_app_set_status(app, "Failed to start extraction");
        atomic_store(&app->sim_running, false);
        app->is_capturing = false;
        return -1;
    }

    // Display thread: BUF_DISPLAY -> oscilloscope / CVBS panels.
    if (app->display_thread) {
        r = gui_display_thread_start(app->display_thread, app, &app->buffers);
        if (r < 0) {
            fprintf(stderr, "[SIM] Failed to start display thread (non-fatal)\n");
        }
    }

    thrd_t thread;
    if (thrd_create(&thread, simulated_capture_thread, app) != thrd_success) {
        fprintf(stderr, "[SIM] Failed to create simulated capture thread\n");
        gui_extract_stop();
        if (app->display_thread) {
            gui_display_thread_stop(app->display_thread);
        }
        atomic_store(&app->sim_running, false);
        app->is_capturing = false;
        return -1;
    }
    app->sim_thread = (void *)(uintptr_t)thread;

    gui_app_set_status(app, "Simulated capture running");

    return 0;
}

void gui_simulated_stop(gui_app_t *app) {
    if (!atomic_load(&app->sim_running)) return;

    fprintf(stderr, "[SIM] Stopping simulated capture\n");

    // is_capturing false first: the extraction thread exits on it.
    app->is_capturing = false;

    atomic_store(&app->sim_running, false);

    // The generator first (it writes BUF_CAPTURE_RF), then the display
    // thread (reads BUF_DISPLAY), then extraction.
    if (app->sim_thread) {
        thrd_t thread = (thrd_t)(uintptr_t)app->sim_thread;
        thrd_join(thread, NULL);
        app->sim_thread = NULL;
    }

    if (app->display_thread) {
        gui_display_thread_stop(app->display_thread);
    }

    gui_extract_stop();

    atomic_store(&app->stream_synced, false);

    gui_app_set_status(app, "Simulated capture stopped");
}

bool gui_simulated_is_running(gui_app_t *app) {
    return atomic_load(&app->sim_running);
}
