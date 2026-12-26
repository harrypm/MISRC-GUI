/*
 * MISRC - hsdaoh-rp2350 GUI - Capture Integration
 * NEW-n-improved with extra sparkles
 * Uses the same ringbuffer and extraction pattern as misrc_capture.c
 */

#include <stdarg.h>
#include <stdatomic.h>
#if defined(__linux__) && !defined(__ANDROID__)
#include <time.h>
#endif
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif

#include "gui_capture.h"
#include "../core/gui_app.h"
#include "../visualization/gui_text.h"
#include "../output/gui_record.h"
#include "../processing/gui_extract.h"
#include "../visualization/gui_oscilloscope.h"
#include "../visualization/gui_phosphor_rt.h"
#include "../visualization/gui_fft.h"
#include "gui_simulated.h"
#include "gui_device_sim_standin.h"
#include "gui_hsdaoh_field.h"
#include "gui_playback.h"
#include "gui_cxadc.h"
#include "gui_cxadc_macos.h"
#ifdef ENABLE_FX3
#include "gui_fx3.h"
#endif
#ifdef ENABLE_DDD
#include "gui_ddd.h"
#include "gui_ddd_v1.h"
#include "gui_ddd_clockgen.h"
#endif
#include "../visualization/gui_panel.h"
#include "../visualization/panel_interface.h"
#include "../visualization/gui_histogram_panel.h"
#include "../visualization/gui_vectorscope_panel.h"
#include "../visualization/gui_wfm_panel.h"
#include "../visualization/gui_hifi_panel.h"
#include "../visualization/gui_spectrogram.h"
#include "../signal/gui_cvbs.h"
#include "../signal/gui_demod.h"
#include "../signal/gui_testgen.h"
#ifdef ENABLE_MWADC
#include "gui_mwadc.h"
#endif
#ifdef ENABLE_RTLSDR
#include "gui_rtlsdr.h"
#ifdef __ANDROID__
#include "android_rtlsdr_usb.h"
#endif
#endif
#ifdef __ANDROID__
#include <pthread.h>
#include "../ui/gui_ui.h"

extern int android_usb_has_fd(void);
extern void android_usb_clear_fd(void);
extern int android_permission_pending(void);
extern int android_poll_usb_permission_result(int *granted);
extern int android_request_usb_permission_async(void);
static void android_poll_capture_transition(gui_app_t *app);
#endif
#include "../processing/gui_display_thread.h"
#include "../output/gui_audio.h"
#include "../net/gui_net.h"
#include "../net/gui_monitor_local_save.h"
#include "../net/gui_monitor_transport.h"
#include "../net/gui_monitor_audio.h"
#include "../net/gui_remote_display.h"
#include <hsdaoh.h>
#include "../../common/hsdaoh_compat.h"
#if defined(_WIN32)
#define Rectangle Win32_Rectangle
#define CloseWindow Win32_CloseWindow
#define ShowCursor Win32_ShowCursor
#endif
#include "../../misrc_capture/simple_capture/simple_capture.h"
#if defined(_WIN32)
#undef ShowCursor
#undef CloseWindow
#undef Rectangle
#endif

// Runtime-selectable backends need both parser and upstream paths compiled.
#include <hsdaoh_raw.h>
#include "../../common/frame_parser.h"

#include "../../common/extract.h"
#include "../../common/ringbuffer.h"
#include "../../common/rb_event.h"
#include "../../common/threading.h"
// #include "../../common/frame_parser.h"
#include "../../common/device_enum.h"
#include "../../common/buffer_manager.h"
#include "../../common/misrc_debug.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include <math.h>
#include <time.h>
#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#endif

// Define M_PI if not available (Windows compatibility)
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// Buffer sizes (platform-agnostic byte sizing)
#define BUFFER_READ_SIZE 65536
#define BUFFER_TOTAL_SIZE ((size_t)256 * 1024 * 1024)  // 256MB capture ringbuffer
#define BUFFER_AUDIO_TOTAL_SIZE ((size_t)256 * 1024 * 1024)
#define DEFAULT_AUDIO_SAMPLE_RATE 78125U

// Note: All capture buffers now managed by buffer manager (BUF_CAPTURE_RF, BUF_CAPTURE_AUDIO)
// Capture handler context (parser/raw backend).
static capture_handler_ctx_t s_capture_handler;

// --- Upstream dual-ADC Channel B pairing state ---
// hsdaoh delivers stream_id=0 (Ch A) and stream_id=1 (Ch B) as separate
// callbacks for dual-ADC hardware (PIO_12BIT_DUAL / PIO_DUALCHAN_12BIT /
// FPGA_12BIT_DUAL). We buffer whichever arrives first and merge when the
// matching frame arrives, packing into the uint32_t format the extraction
// layer expects: bits[11:0]=A, bits[31:20]=B.
// For single-ADC hardware, stream_id=1 never arrives and this buffer stays
// unused - the existing A-only packing path runs unchanged.
#define UPSTREAM_CHB_MAX_SAMPLES (1920 * 1080)  // max frame payload
static uint16_t *s_upstream_chb_buf = NULL;     // allocated on first stream_id=1
static size_t    s_upstream_chb_count = 0;      // samples buffered
static bool      s_upstream_chb_ready = false;  // true = buffer holds valid B frame
static uint16_t  s_upstream_chb_mask = 0x0FFF;  // field mask of the buffered A (gui_hsdaoh_field.h)
static bool      s_upstream_dual_detected = false; // latched on first stream_id=1

#define UPSTREAM_AUDIO_QUEUE_DEPTH 8
#define UPSTREAM_AUDIO_STEREO_MAX_BYTES ((1920 * 3) / 2)

typedef struct {
    uint8_t data[UPSTREAM_AUDIO_STEREO_MAX_BYTES];
    size_t len;
} upstream_audio_block_t;

typedef struct {
    upstream_audio_block_t blocks[UPSTREAM_AUDIO_QUEUE_DEPTH];
    size_t head;
    size_t tail;
    size_t count;
} upstream_audio_queue_t;

static upstream_audio_queue_t s_upstream_audio1_queue;
static upstream_audio_queue_t s_upstream_audio2_queue;

static void gui_capture_reset_upstream_audio_queues(void)
{
    memset(&s_upstream_audio1_queue, 0, sizeof(s_upstream_audio1_queue));
    memset(&s_upstream_audio2_queue, 0, sizeof(s_upstream_audio2_queue));
}

static bool gui_capture_queue_upstream_audio(upstream_audio_queue_t *queue,
                                             const uint8_t *data,
                                             size_t len)
{
    if (!queue || !data || len == 0 || len > UPSTREAM_AUDIO_STEREO_MAX_BYTES ||
        queue->count >= UPSTREAM_AUDIO_QUEUE_DEPTH) {
        return false;
    }

    upstream_audio_block_t *block = &queue->blocks[queue->head];
    memcpy(block->data, data, len);
    block->len = len;
    queue->head = (queue->head + 1) % UPSTREAM_AUDIO_QUEUE_DEPTH;
    queue->count++;
    return true;
}

static upstream_audio_block_t *gui_capture_peek_upstream_audio(upstream_audio_queue_t *queue)
{
    if (!queue || queue->count == 0) return NULL;
    return &queue->blocks[queue->tail];
}

static void gui_capture_pop_upstream_audio(upstream_audio_queue_t *queue)
{
    if (!queue || queue->count == 0) return;
    queue->tail = (queue->tail + 1) % UPSTREAM_AUDIO_QUEUE_DEPTH;
    queue->count--;
}

#if defined(__APPLE__)
static IOPMAssertionID s_idle_sleep_assertion_id = kIOPMNullAssertionID;
static IOPMAssertionID s_display_sleep_assertion_id = kIOPMNullAssertionID;

static void gui_capture_hold_power_assertions(void)
{
    if (s_idle_sleep_assertion_id == kIOPMNullAssertionID) {
        IOReturn r = IOPMAssertionCreateWithName(kIOPMAssertionTypeNoIdleSleep,
                                                 kIOPMAssertionLevelOn,
                                                 CFSTR("MISRC GUI active capture"),
                                                 &s_idle_sleep_assertion_id);
        if (r != kIOReturnSuccess) {
            fprintf(stderr, "[GUI] Failed to create NoIdleSleep assertion: 0x%x\n", r);
            s_idle_sleep_assertion_id = kIOPMNullAssertionID;
        }
    }
    if (s_display_sleep_assertion_id == kIOPMNullAssertionID) {
        IOReturn r = IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleDisplaySleep,
                                                 kIOPMAssertionLevelOn,
                                                 CFSTR("MISRC GUI active capture"),
                                                 &s_display_sleep_assertion_id);
        if (r != kIOReturnSuccess) {
            fprintf(stderr, "[GUI] Failed to create display-sleep assertion: 0x%x\n", r);
            s_display_sleep_assertion_id = kIOPMNullAssertionID;
        }
    }
}

static void gui_capture_release_power_assertions(void)
{
    if (s_idle_sleep_assertion_id != kIOPMNullAssertionID) {
        IOPMAssertionRelease(s_idle_sleep_assertion_id);
        s_idle_sleep_assertion_id = kIOPMNullAssertionID;
    }
    if (s_display_sleep_assertion_id != kIOPMNullAssertionID) {
        IOPMAssertionRelease(s_display_sleep_assertion_id);
        s_display_sleep_assertion_id = kIOPMNullAssertionID;
    }
}
#else
static void gui_capture_hold_power_assertions(void) {}
static void gui_capture_release_power_assertions(void) {}
#endif

// Message callback for hsdaoh
// Enable with hsdaoh change to support callbacks
static void gui_hsdaoh_cache_message(gui_app_t *app, enum hsdaoh_msg_level level, const char *msg)
{
    // try-lock: never block the hsdaoh thread
    if (atomic_flag_test_and_set(&app->hs_msg_lock)) {
        return; // drop if UI is copying at the same time
    }

    strncpy(app->hs_msg_buf, msg, sizeof(app->hs_msg_buf) - 1);
    app->hs_msg_buf[sizeof(app->hs_msg_buf) - 1] = '\0';
    atomic_store(&app->hs_msg_level, (int)level);
    atomic_store(&app->hs_msg_pending, true);

    atomic_flag_clear(&app->hs_msg_lock);
}


static bool gui_message_is_data_damaging(enum hsdaoh_msg_level level, const char *message)
{
    if (!message || !message[0]) {
        return false;
    }

    if (level == HSDAOH_ERROR || level == HSDAOH_CRITICAL) {
        return true;
    }

    if (level != HSDAOH_WARNING) {
        return false;
    }

    return strstr(message, "Lost sync to HDMI input stream") != NULL ||
           strstr(message, "Missed at least one frame") != NULL ||
           strstr(message, "frame errors") != NULL ||
           strstr(message, "Buffer dropped due to overrun") != NULL ||
           strstr(message, "corrupted frame") != NULL ||
           strstr(message, "corrupted frames") != NULL;
}

static void gui_message_callback(void *ctx, enum hsdaoh_msg_level level, const char *format, ...) {
    gui_app_t *app = (gui_app_t *)ctx;
    if (!app) return;

    char buffer[512];
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    const char *level_str = "INFO";
    if (level == HSDAOH_WARNING) level_str = "WARN";
    else if (level == HSDAOH_ERROR) level_str = "ERROR";
    else if (level == HSDAOH_CRITICAL) level_str = "CRITICAL";
    bool level_is_error = (level == HSDAOH_ERROR || level == HSDAOH_CRITICAL);

    if (!app->is_capturing) {
        if (level_is_error || misrc_debug_enabled()) {
            fprintf(stderr, "[%s] %s", level_str, buffer);
        }
        return;
    }

    if (gui_message_is_data_damaging(level, buffer)) {
        gui_record_log_capture_event(app, level_str, buffer, GUI_ERROR_CLASS_SYSTEM, 1);
    }
    
    if (app->capture_backend_upstream) {
        /* Upstream backend: translate messages into counters and cache for UI poll. */
        if (strstr(buffer, "Lost sync to HDMI input stream")) {
            atomic_store(&app->stream_synced, false);
        } else if (strstr(buffer, "Synchronized to HDMI input stream")) {
            atomic_store(&app->stream_synced, true);
        } else if (strstr(buffer, "Missed at least one frame")) {
            if (atomic_load(&app->stream_synced))
                atomic_fetch_add(&app->missed_frame_count, 1);
        } else if (strstr(buffer, "frame errors")) {
            if (!level_is_error) {
                int n = 0;
                if (sscanf(buffer, "%d frame errors", &n) == 1 && n > 0)
                    gui_app_count_parser_errors(app, (uint32_t)n);
                else
                    gui_app_count_parser_errors(app, 1);
            }
        } else if (strstr(buffer, "Buffer dropped due to overrun")) {
            atomic_fetch_add(&app->rb_drop_count, 1);
        }
        gui_hsdaoh_cache_message(app, level, buffer);
    } else {
        /* Raw/parser backend: keep status updates for severe errors only. */
        if (level_is_error) {
            gui_app_set_status(app, buffer);
        }
    }

    if (level_is_error || misrc_debug_enabled()) {
        fprintf(stderr, "[%s] %s", level_str, buffer);
    }
}

// RF sample alignment diagnostics for the capture summary (callback thread
// writes, summary reads after the stream has stopped).
static uint32_t s_capture_realigned_frames = 0;
static uint32_t s_capture_odd_clean_frames = 0;
static uint32_t s_capture_last_wait_count = 0;
static uint32_t s_capture_last_drop_count = 0;
static uint32_t s_capture_last_logged_drop_total = 0;
static uint32_t s_capture_missed_streak = 0;
static bool s_capture_missed_burst_reported = false;
static uint64_t s_capture_prev_callback_time_ms = 0;
static uint64_t s_diag_last_emit_ms = 0;
static uint32_t s_diag_last_frame_count = 0;
static uint32_t s_diag_last_error_count = 0;
static uint32_t s_diag_last_parser_error_count = 0;
static uint32_t s_diag_last_system_error_count = 0;
static uint32_t s_diag_last_missed_count = 0;
static uint32_t s_diag_last_wait_count = 0;
static uint32_t s_diag_last_drop_count = 0;
#if defined(_MSC_VER) && !defined(__clang__)
#define MISRC_THREAD_LOCAL __declspec(thread)
#else
#define MISRC_THREAD_LOCAL _Thread_local
#endif
// Callback-gap monitoring for optional dropout-stop behavior.
static const uint64_t s_capture_gap_resync_threshold_ms = 1000;
static const uint32_t s_capture_missed_streak_report_threshold = 3;
static const backpressure_policy_t s_capture_rf_write_policy = {
    // Allow short transient extraction stalls without declaring capture drops.
    .max_wait_attempts = 1000,
    .wait_timeout_ms = 1,
    .log_first_wait = true,
    .log_drops = true,
};
static const backpressure_policy_t s_capture_audio_write_policy = {
    .max_wait_attempts = 8,
    .wait_timeout_ms = 1,
    .log_first_wait = true,
    .log_drops = true,
};

static inline uint32_t gui_capture_normalize_sample_rate_hz(uint32_t raw_srate)
{
    if (raw_srate == 0) return 0;

    /* hsdaoh can report RF sample-rate in kHz (e.g. 40000 for 40 MSPS)
     * while other paths report Hz (e.g. 40000000). Normalize to Hz. */
    uint64_t hz = raw_srate;
    if (raw_srate <= 100000U) {
        hz = (uint64_t)raw_srate * 1000ULL;
    }

    /* Reject obviously corrupted values so UI/status does not latch garbage. */
    if (hz < 1000000ULL || hz > 200000000ULL) {
        return 0;
    }

    return (uint32_t)hz;
}

#ifdef ENABLE_DDD
static uint32_t gui_capture_ddd_resample_setting_khz(const gui_app_t *app)
{
    float rate_khz;
    if (!app) return 0;
    rate_khz = app->settings.resample_rate_a;
    if (!isfinite(rate_khz) || rate_khz <= 0.0f ||
        rate_khz > (float)ddd_sample_rate_khz(
            DDD_DECIMATION_FULL_RATE) + 0.5f) {
        return 0;
    }
    return (uint32_t)lroundf(rate_khz);
}
#endif

static inline void gui_capture_update_backpressure_counters(gui_app_t *app)
{
    if (!app) return;

    uint32_t waits = atomic_load(&app->buffers.stats[BUF_CAPTURE_RF].write_waits);
    uint32_t drops = atomic_load(&app->buffers.stats[BUF_CAPTURE_RF].write_drops);

    if (waits > s_capture_last_wait_count) {
        atomic_fetch_add(&app->rb_wait_count, waits - s_capture_last_wait_count);
    }
    if (drops > s_capture_last_drop_count) {
        atomic_fetch_add(&app->rb_drop_count, drops - s_capture_last_drop_count);
    }

    s_capture_last_wait_count = waits;
    s_capture_last_drop_count = drops;
}

void gui_capture_request_dropout_stop(gui_app_t *app, gui_dropout_reason_t reason)
{
    if (!app) return;
    gui_record_mark_source_loss();
    if (!app->settings.stop_on_dropout) return;
    atomic_store(&app->dropout_stop_reason, (uint32_t)reason);
    atomic_store(&app->dropout_stop_requested, true);
}

// Generic SDR live-retune dispatch. Device-agnostic: callers (Demod panel,
// Settings UI) call this without knowing which SDR backend is active.
// Dispatches to the active SDR backend's set-frequency and persists the value.
// Returns 0 on success, -1 if no SDR backend is active/not capturing-relevant.
int gui_app_set_sdr_frequency(gui_app_t *app, uint64_t hz)
{
    if (!app || hz == 0) return -1;
#if defined(__ANDROID__)
    if (gui_app_capture_busy() || gui_net_capture_controls_locked(app)) return -1;
#endif
#ifdef ENABLE_RTLSDR
    // Today the only SDR backend is RTL-SDR. When a second SDR backend is
    // added, dispatch on the selected device type here (and move the settings
    // field to a generic sdr_freq_hz if appropriate).
    if (app->selected_device >= 0 && app->selected_device < app->device_count &&
        app->devices[app->selected_device].type == DEVICE_TYPE_RTLSDR) {
        return gui_rtlsdr_set_frequency(app, hz);
    }
#endif
    (void)hz;
    return -1;
}

static bool gui_app_sdr_selected(const gui_app_t *app) {
#ifdef ENABLE_RTLSDR
    return app && app->selected_device >= 0 && app->selected_device < app->device_count &&
           app->devices[app->selected_device].type == DEVICE_TYPE_RTLSDR;
#else
    (void)app;
    return false;
#endif
}

int gui_app_sdr_retune_live(gui_app_t *app, uint64_t hz)
{
#ifdef ENABLE_RTLSDR
    if (gui_app_sdr_selected(app)) return gui_rtlsdr_retune_live(app, hz);
#endif
    (void)app;
    (void)hz;
    return -1;
}

int gui_app_sdr_gain_step(gui_app_t *app, int dir)
{
#ifdef ENABLE_RTLSDR
    if (gui_app_sdr_selected(app)) return gui_rtlsdr_gain_step(app, dir);
#endif
    (void)app;
    (void)dir;
    return -1;
}

int gui_app_set_sdr_rate(gui_app_t *app, uint32_t hz)
{
    if (!gui_app_sdr_selected(app) || hz == 0) return -1;
    if (app->is_recording) {
        gui_app_set_status(app, "Stop recording before changing the SDR rate");
        return -1;
    }
    if (app->settings.rtlsdr_sample_rate_hz == hz) return 0;
    app->settings.rtlsdr_sample_rate_hz = hz;
    gui_settings_save(&app->settings);
    char msg[64];
#if defined(__ANDROID__)
    snprintf(msg, sizeof(msg), "SDR rate %.3f MSPS: reconnect to apply", hz / 1e6);
#else
    if (app->is_capturing) {
        gui_app_stop_capture(app);
        (void)gui_app_start_capture(app);
    }
    snprintf(msg, sizeof(msg), hz > 2560000U ? "SDR rate %.3f MSPS - above 2.56 may drop samples (watch Missed)"
                                             : "SDR rate %.3f MSPS", hz / 1e6);
#endif
    gui_app_set_status(app, msg);
    return 0;
}

int gui_app_sdr_set_agc(gui_app_t *app, bool on)
{
#ifdef ENABLE_RTLSDR
    if (gui_app_sdr_selected(app)) return gui_rtlsdr_set_agc(app, on);
#endif
    (void)app;
    (void)on;
    return -1;
}

static inline void gui_capture_promote_callback_priority_once(void)
{
    static MISRC_THREAD_LOCAL bool s_capture_callback_thread_priority_set = false;
    if (!s_capture_callback_thread_priority_set) {
        /* Callback thread is the capture-ingest hot path. */
        thrd_set_priority(THRD_PRIORITY_CRITICAL);
        s_capture_callback_thread_priority_set = true;
    }
}
static inline void gui_capture_reset_realtime_diag_state(void)
{
    s_diag_last_emit_ms = 0;
    s_diag_last_frame_count = 0;
    s_diag_last_error_count = 0;
    s_diag_last_parser_error_count = 0;
    s_diag_last_system_error_count = 0;
    s_diag_last_missed_count = 0;
    s_diag_last_wait_count = 0;
    s_diag_last_drop_count = 0;
}

static void gui_capture_emit_realtime_diag(gui_app_t *app, uint64_t now_ms)
{
    if (!app) return;
    if (!app->is_capturing) {
        gui_capture_reset_realtime_diag_state();
        return;
    }

    uint32_t frame_count = atomic_load(&app->frame_count);
    uint32_t error_count = atomic_load(&app->error_count);
    uint32_t parser_error_count = atomic_load(&app->parser_error_count);
    uint32_t system_error_count = atomic_load(&app->system_error_count);
    uint32_t missed_count = atomic_load(&app->missed_frame_count);
    uint32_t wait_count = atomic_load(&app->rb_wait_count);
    uint32_t drop_count = atomic_load(&app->rb_drop_count);
    uint32_t sample_rate = atomic_load(&app->sample_rate);
    bool synced = atomic_load(&app->stream_synced);
    uint64_t last_cb_ms = atomic_load(&app->last_callback_time_ms);
    uint64_t callback_age_ms = (now_ms >= last_cb_ms) ? (now_ms - last_cb_ms) : 0;

    if (s_diag_last_emit_ms == 0 || now_ms < s_diag_last_emit_ms) {
        s_diag_last_emit_ms = now_ms;
        s_diag_last_frame_count = frame_count;
        s_diag_last_error_count = error_count;
        s_diag_last_parser_error_count = parser_error_count;
        s_diag_last_system_error_count = system_error_count;
        s_diag_last_missed_count = missed_count;
        s_diag_last_wait_count = wait_count;
        s_diag_last_drop_count = drop_count;
        return;
    }

    uint64_t elapsed_ms = now_ms - s_diag_last_emit_ms;
    if (elapsed_ms < 1000) {
        return;
    }

    uint32_t frame_delta = frame_count - s_diag_last_frame_count;
    uint32_t error_delta = error_count - s_diag_last_error_count;
    uint32_t parser_error_delta = parser_error_count - s_diag_last_parser_error_count;
    uint32_t system_error_delta = system_error_count - s_diag_last_system_error_count;
    uint32_t missed_delta = missed_count - s_diag_last_missed_count;
    uint32_t wait_delta = wait_count - s_diag_last_wait_count;
    uint32_t drop_delta = drop_count - s_diag_last_drop_count;
    double fps = (elapsed_ms > 0) ? ((double)frame_delta * 1000.0 / (double)elapsed_ms) : 0.0;

    fprintf(stderr,
            "[DIAG] sync=%s srate=%uHz fps=%.1f frame=+%u err=+%u parser=+%u system=+%u missed=+%u wait=+%u drop=+%u cb_age=%" PRIu64 "ms totals(f=%u,e=%u,p=%u,s=%u,m=%u,w=%u,d=%u)\n",
            synced ? "OK" : "NO",
            sample_rate,
            fps,
            frame_delta,
            error_delta,
            parser_error_delta,
            system_error_delta,
            missed_delta,
            wait_delta,
            drop_delta,
            callback_age_ms,
            frame_count,
            error_count,
            parser_error_count,
            system_error_count,
            missed_count,
            wait_count,
            drop_count);

    s_diag_last_emit_ms = now_ms;
    s_diag_last_frame_count = frame_count;
    s_diag_last_error_count = error_count;
    s_diag_last_parser_error_count = parser_error_count;
    s_diag_last_system_error_count = system_error_count;
    s_diag_last_missed_count = missed_count;
    s_diag_last_wait_count = wait_count;
    s_diag_last_drop_count = drop_count;
}

static void gui_capture_apply_cxadc_profile(gui_app_t *app, int card_count)
{
    if (!app) return;
    if (card_count < 1) card_count = 1;
    if (card_count > 2) card_count = 2;
#if defined(__APPLE__)
    gui_cxadc_macos_profile(card_count==2);
#endif

    bool changed = false;
    const bool tenbit_mode_a = app->settings.cxadc_tenbit_mode_card[0];
    const bool tenbit_mode_b = app->settings.cxadc_tenbit_mode_card[(card_count > 1) ? 1 : 0];
    const uint8_t cxadc_rf_bits_a = tenbit_mode_a ? 16 : 8;
    const uint8_t cxadc_rf_bits_b = tenbit_mode_b ? 16 : 8;
    // Hardware rate for the card's tenbit mode. Clockgen mod (card_count > 1)
    // drives 40/20 MSPS; stock single card runs at 28.6/14.3 MSPS (or the
    // sysfs-detected rate). 10-bit uses the hardware 10-bit rate, not SW
    // resampling, by default (the user can long-press the rate box to enable
    // software resampling in the UI).
    float cxadc_base_rate_a_khz, cxadc_base_rate_b_khz;
    if (card_count > 1) {
        cxadc_base_rate_a_khz = tenbit_mode_a ? 20000.0f : 40000.0f;
        cxadc_base_rate_b_khz = tenbit_mode_b ? 20000.0f : 40000.0f;
    } else {
        uint32_t hz_a = 0, hz_b = 0;
        if (!gui_cxadc_get_effective_rate_hz(0, tenbit_mode_a, &hz_a) || hz_a == 0)
            hz_a = tenbit_mode_a ? 14318181U : 28636363U;
        if (!gui_cxadc_get_effective_rate_hz(1, tenbit_mode_b, &hz_b) || hz_b == 0)
            hz_b = tenbit_mode_b ? 14318181U : 28636363U;
        cxadc_base_rate_a_khz = (float)hz_a / 1000.0f;
        cxadc_base_rate_b_khz = (float)hz_b / 1000.0f;
    }

    // Fixed RF assumptions for CXADC mode depend on driver tenbit mode.
    if (app->settings.rf_bits_a != cxadc_rf_bits_a) {
        app->settings.rf_bits_a = cxadc_rf_bits_a;
        changed = true;
    }
    if (app->settings.rf_bits_b != cxadc_rf_bits_b) {
        app->settings.rf_bits_b = cxadc_rf_bits_b;
        changed = true;
    }
    // In HW mode (resample off), sync the rate to the HW rate.
    // In SW mode (resample on), leave the user's downsample target.
    if (!app->settings.enable_resample_a) {
        if (fabsf(app->settings.resample_rate_a - cxadc_base_rate_a_khz) > 0.5f) {
            app->settings.resample_rate_a = cxadc_base_rate_a_khz;
            changed = true;
        }
    }
    if (!app->settings.enable_resample_b) {
        if (fabsf(app->settings.resample_rate_b - cxadc_base_rate_b_khz) > 0.5f) {
            app->settings.resample_rate_b = cxadc_base_rate_b_khz;
            changed = true;
        }
    }

    // Keep user-selected RF A toggle in CXADC mode.
    // Only clamp RF-B capture when there is no second CXADC card source.
    if (card_count < 2 && app->settings.capture_b) {
        app->settings.capture_b = false;
        changed = true;
    }

    // Card mapping is fixed: card 0 -> Channel A, card 1 -> Channel B.
    if (app->user_capture_mode_misrc) {
        app->user_capture_mode_misrc = false;
        changed = true;
    }
    if (!app->is_recording && app->capture_mode_runtime_misrc) {
        app->capture_mode_runtime_misrc = false;
        changed = true;
    }

    // 3-channel clockgen mapping defaults (CH1/CH2/CH3=headswitch).
    static const char *audio_labels[4] = { "audio1", "audio2", "headswitch", "" };
    for (int i = 0; i < 4; i++) {
        if (strcmp(app->settings.audio_1ch_labels[i], audio_labels[i]) != 0) {
            snprintf(app->settings.audio_1ch_labels[i],
                     sizeof(app->settings.audio_1ch_labels[i]),
                     "%s",
                     audio_labels[i]);
            changed = true;
        }
    }

    if (!app->settings.audio_output_tags[1][0]) {
        snprintf(app->settings.audio_output_tags[1],
                 sizeof(app->settings.audio_output_tags[1]),
                 "%s",
                 "audio12");
        changed = true;
    }
    if (!app->settings.audio_output_tags[2][0]) {
        snprintf(app->settings.audio_output_tags[2],
                 sizeof(app->settings.audio_output_tags[2]),
                 "%s",
                 "headswitch");
        changed = true;
    }

    if (card_count > 1) {
        if (!app->settings.enable_audio_2ch_12) {
            app->settings.enable_audio_2ch_12 = true;
            changed = true;
        }
        if (!app->settings.enable_audio_1ch[2]) {
            app->settings.enable_audio_1ch[2] = true;
            changed = true;
        }
    }

    if (changed) {
        gui_settings_save(&app->settings);
    }
}

// Apply the MISRC Clockgen capture profile. Unlike the CXADC profile this does
// NOT touch CXADC PCI-card concepts (tenbit, 40 MSPS RF base rate, DC offset,
// card_count clamping) — the MISRC v1.5 clockgen is a pure USB-audio device and
// the clockgen audio feed (2ch + headswitch) is the sole source. Only the
// 3-channel clockgen audio mapping/labels are set, mirroring the clockgen
// audio layout shared with CXADC Clockgen.
static void gui_capture_apply_misrc_clockgen_profile(gui_app_t *app)
{
    if (!app) return;
    bool changed = false;

    // 3-channel clockgen mapping: CH1/CH2 = audio pair, CH3 = headswitch.
    static const char *audio_labels[4] = { "audio1", "audio2", "headswitch", "" };
    for (int i = 0; i < 4; i++) {
        if (strcmp(app->settings.audio_1ch_labels[i], audio_labels[i]) != 0) {
            snprintf(app->settings.audio_1ch_labels[i],
                     sizeof(app->settings.audio_1ch_labels[i]),
                     "%s", audio_labels[i]);
            changed = true;
        }
    }
    if (!app->settings.audio_output_tags[1][0]) {
        snprintf(app->settings.audio_output_tags[1],
                 sizeof(app->settings.audio_output_tags[1]), "%s", "audio12");
        changed = true;
    }
    if (!app->settings.audio_output_tags[2][0]) {
        snprintf(app->settings.audio_output_tags[2],
                 sizeof(app->settings.audio_output_tags[2]), "%s", "headswitch");
        changed = true;
    }
    // Clockgen exposes the audio pair (CH1/2) + headswitch (CH3).
    if (!app->settings.enable_audio_2ch_12) {
        app->settings.enable_audio_2ch_12 = true;
        changed = true;
    }
    if (!app->settings.enable_audio_1ch[2]) {
        app->settings.enable_audio_1ch[2] = true;
        changed = true;
    }
    // RF A+B comes from the hsdaoh device (raw-parser backend), so keep channel
    // B capture enabled (do NOT force it off — that was the audio-only model).
    if (!app->settings.capture_a) {
        app->settings.capture_a = true;
        changed = true;
    }
    if (!app->settings.capture_b) {
        app->settings.capture_b = true;
        changed = true;
    }
    // MISRC mode is not the hsdaoh A/B swap concept; leave it off so the
    // capture mode toggle does not fight the clockgen audio mapping.
    if (app->user_capture_mode_misrc) {
        app->user_capture_mode_misrc = false;
        changed = true;
    }
    if (!app->is_recording && app->capture_mode_runtime_misrc) {
        app->capture_mode_runtime_misrc = false;
        changed = true;
    }
    if (changed) {
        gui_settings_save(&app->settings);
    }
}

/*-----------------------------------------------------------------------------
 * GUI-Specific Capture Handler Callbacks
 *-----------------------------------------------------------------------------*/
static void gui_sync_event_cb(void *user_ctx, frame_sync_result_t result,
                               const metadata_t *meta, bool was_synced)
{
    (void)meta;
    gui_app_t *app = (gui_app_t *)user_ctx;

    switch (result) {
        case FRAME_SYNC_LOST:
            atomic_fetch_add(&app->rf_stream_epoch, 1);
            if (was_synced && misrc_debug_enabled()) {
                fprintf(stderr, "[CB] Lost sync to HDMI input stream\n");
            }
            atomic_store(&app->stream_synced, false);
            if (was_synced) {
                gui_record_mark_source_loss();
                gui_record_log_capture_event(app, "ERROR", "Lost sync to HDMI input stream",
                                             GUI_ERROR_CLASS_SYSTEM, 1);
            }
            s_capture_missed_streak = 0;
            s_capture_missed_burst_reported = false;
            break;
        case FRAME_SYNC_MISSED:
            gui_record_mark_source_loss();
            atomic_fetch_add(&app->rf_stream_epoch, 1);
            if (misrc_debug_enabled()) {
                // Match CLI usefulness: include framecounter. Note expected counter isn't directly
                // available here because frame_process() already updated last_frame_cnt.
                if (meta) {
                    fprintf(stderr, "[CB] Missed at least one frame, fcnt %u\n", (unsigned)meta->framecounter);
                } else {
                    fprintf(stderr, "[CB] Missed frame(s)\n");
                }
            }
            s_capture_missed_streak++;
            if (s_capture_missed_streak >= s_capture_missed_streak_report_threshold &&
                !s_capture_missed_burst_reported) {
                atomic_fetch_add(&app->missed_frame_count, 1);
                s_capture_missed_burst_reported = true;
                // Log as ERROR (not WARN) so the burst increments
                // system_error_count + error_count via gui_record_log_capture_event.
                // Report-and-continue: the stop request goes through the
                // stop_on_dropout toggle, so users who disabled stop-on-dropout
                // keep capturing while the errors stream into the log.
                gui_record_log_capture_event(app, "ERROR", "Persistent missed-frame burst detected",
                                             GUI_ERROR_CLASS_SYSTEM, 1);
                gui_capture_request_dropout_stop(app, GUI_DROPOUT_MISSED_FRAME);
            }
            break;
        case FRAME_SYNC_ACQUIRED:
            if (misrc_debug_enabled()) {
                fprintf(stderr, "[CB] Synchronized to HDMI input stream\n");
            }
            atomic_store(&app->stream_synced, true);
            s_capture_missed_streak = 0;
            s_capture_missed_burst_reported = false;
            break;
        case FRAME_SYNC_DUPLICATE:
            s_capture_missed_streak = 0;
            s_capture_missed_burst_reported = false;
            break;
        case FRAME_SYNC_OK:
            s_capture_missed_streak = 0;
            s_capture_missed_burst_reported = false;
            break;
    }
}

static void gui_capture_configure_handler(gui_app_t *app, bool reset_parser_state)
{
    /*
     * Parser/reconnect ownership contract:
     * - capture_handler_init() (parser/sync reset) is allowed only at capture
     *   lifecycle boundaries, never from callback error paths.
     * - Authorized reset sites:
     *   1) gui_app_init() for initial baseline
     *   2) gui_app_start_capture() only after stream startup succeeds
     *   3) gui_app_stop_capture() when a session ends (including reconnect teardown)
     *
     * This keeps parser state transitions deterministic across auto-reconnect.
     */
    if (reset_parser_state) {
        capture_handler_init(&s_capture_handler);
    }

    // Ringbuffers are managed by buffer manager in GUI path.
    s_capture_handler.rb_rf = NULL;
    s_capture_handler.rb_audio = NULL;

    // Keep RF/audio capture enabled by default for monitoring/extraction continuity.
    atomic_store(&s_capture_handler.capture_rf, true);
    atomic_store(&s_capture_handler.capture_audio, true);

    s_capture_handler.sync_event_cb = gui_sync_event_cb;
    s_capture_handler.user_ctx = app;
}


/*-----------------------------------------------------------------------------
 * Main Capture Callback
 *-----------------------------------------------------------------------------*/

// Main capture callback - writes raw data to ringbuffer (like reference implementation)
void gui_capture_callback(void *data_info_ptr) {
    if (!data_info_ptr) return;
    hsdaoh_data_info_t *data_info = (hsdaoh_data_info_t *)data_info_ptr;
    if (!data_info->ctx) return;
    gui_app_t *app = (gui_app_t *)data_info->ctx;
    gui_capture_promote_callback_priority_once();

    if (atomic_load(&do_exit)) return;
    if (!app) return;
    if (!data_info->buf) return;
    if (!app->is_capturing) return;
    // Any callback activity means the capture path is still alive.
    uint64_t now_ms = get_time_ms();
    atomic_store(&app->last_callback_time_ms, now_ms);
    if (s_capture_prev_callback_time_ms != 0) {
        uint64_t elapsed = now_ms - s_capture_prev_callback_time_ms;
        if (now_ms < s_capture_prev_callback_time_ms) {
            elapsed = (UINT64_MAX - s_capture_prev_callback_time_ms) + now_ms + 1;
        }
        if (elapsed > s_capture_gap_resync_threshold_ms) {
            if (app->settings.stop_on_dropout) {
                char gap_msg[160];
                snprintf(gap_msg, sizeof(gap_msg),
                         "Capture callback gap detected: %" PRIu64 " ms (dropout stop requested)",
                         elapsed);
                gui_record_log_capture_event(app, "ERROR", gap_msg, GUI_ERROR_CLASS_SYSTEM, 1);
                gui_capture_request_dropout_stop(app, GUI_DROPOUT_CALLBACK_GAP);
                s_capture_prev_callback_time_ms = now_ms;
                return;
            }
            if (misrc_debug_enabled()) {
                fprintf(stderr,
                        "[CB] Callback gap %" PRIu64 "ms detected\n",
                        elapsed);
            }
        }
    }
    s_capture_prev_callback_time_ms = now_ms;
    if (data_info->width == 0 || data_info->height == 0) return;

    if (data_info->device_error) {
        // Do not force parser sync-state mutation here; parser resets belong to
        // capture lifecycle boundaries (start/stop), not callback error handling.
        atomic_store(&app->stream_synced, false);
        capture_handler_reset_audio_sync(&s_capture_handler);
        s_capture_missed_streak = 0;
        s_capture_missed_burst_reported = false;
        gui_record_log_capture_event(app, "ERROR", "Capture callback reported device_error",
                                     GUI_ERROR_CLASS_SYSTEM, 1);
        gui_capture_request_dropout_stop(app, GUI_DROPOUT_DEVICE_ERROR);
        return;
    }

    // Extract metadata from frame
    metadata_t meta;
    hsdaoh_extract_metadata(data_info->buf, &meta, data_info->width);

    bool was_synced = s_capture_handler.frame_state.sync.stream_synced;

    // Process frame using shared parser
    frame_process_result_t result = frame_process(&s_capture_handler.frame_state,
                                                   data_info->buf,
                                                   data_info->width,
                                                   data_info->height,
                                                   &meta, 4);

    // Handle sync state changes using shared handler
    if (!capture_handler_process_sync_event(&s_capture_handler, result.sync_result,
                                             &meta, was_synced)) {
        return;  // LOST or DUPLICATE - stop processing
    }

    // Don't process until synced
    if (!s_capture_handler.frame_state.sync.stream_synced) {
        return;
    }


    atomic_fetch_add(&app->frame_count, 1);

    // Handle errors
    if (result.error_count > 0 && result.report_errors) {
        char err_msg[128];
        snprintf(err_msg, sizeof(err_msg), "Frame parser error burst: %d errors in callback frame", result.error_count);
        gui_record_log_capture_event(app, "ERROR", err_msg, GUI_ERROR_CLASS_PARSER, (uint32_t)result.error_count);
        if (misrc_debug_enabled()) {
            fprintf(stderr, "[CB] %d frame errors, %u frames since last error\n",
                    result.error_count, s_capture_handler.frame_state.frames_since_error);
        }
        // Frame-error bursts report-and-continue: errors are logged and
        // counted, and the stop request honors the stop_on_dropout toggle
        // so users who disabled stop-on-dropout keep capturing.
        // Tolerated CRC-only frames (report_errors == false) are still not
        // counted/dropped, per the MISRC frame-mode tolerated-frame rule.
        gui_capture_request_dropout_stop(app, GUI_DROPOUT_FRAME_ERROR);
        return;  // Discard frame with errors
    }

    // Don't process if no payload
    if (!result.valid || result.stream0_bytes == 0) {
        return;
    }

    // Update sample rate only from valid payload frames.
    if (meta.stream_info[0].srate > 0) {
        uint32_t sample_rate_hz = gui_capture_normalize_sample_rate_hz(meta.stream_info[0].srate);
        if (sample_rate_hz > 0) {
            atomic_store(&app->sample_rate, sample_rate_hz);
        }
    }

    uint8_t *buf_out = NULL;
    uint8_t *buf_out_audio = NULL;

    // Write to capture ringbuffer via buffer manager
    // Buffer manager handles backpressure according to default policy for BUF_CAPTURE_RF
    buf_out = bufmgr_write_begin(&app->buffers, BUF_CAPTURE_RF, result.stream0_bytes, &s_capture_rf_write_policy);
    gui_capture_update_backpressure_counters(app);
    if (!buf_out) {
        // This callback discards both RF and its accompanying audio.
        gui_record_mark_source_loss();
        uint32_t total_drops = atomic_load(&app->rb_drop_count);
        uint32_t delta_drops = (total_drops > s_capture_last_logged_drop_total)
                                 ? (total_drops - s_capture_last_logged_drop_total)
                                 : 1;
        s_capture_last_logged_drop_total = total_drops;
        uint32_t current_frame = atomic_load(&app->frame_count);
        char drop_msg[192];
        snprintf(drop_msg, sizeof(drop_msg),
                 "Capture RF backpressure drop: +%u (total=%u) frame=%u",
                 delta_drops, total_drops, current_frame);
        gui_record_log_capture_event(app, "ERROR", drop_msg, GUI_ERROR_CLASS_SYSTEM, delta_drops);
        if (misrc_debug_enabled()) {
            fprintf(stderr, "[CB] %s\n", drop_msg);
        }
        if (app->settings.stop_on_dropout) {
            gui_capture_request_dropout_stop(app, GUI_DROPOUT_BACKPRESSURE);
        }
        return;
    }

    // If audio capture enabled, reserve space in audio buffer via buffer manager
    if (atomic_load(&s_capture_handler.capture_audio) && result.stream1_bytes > 0) {
        buf_out_audio = bufmgr_write_begin(&app->buffers, BUF_CAPTURE_AUDIO, result.stream1_bytes, &s_capture_audio_write_policy);
        // buf_out_audio may be NULL if buffer full
    }

    // Copy payloads (RF + optional audio) with shared audio sync filtering
    frame_copy_payloads_cb(data_info->buf, data_info->width, data_info->height,
                           &meta, buf_out, buf_out_audio,
                           capture_handler_audio_filter, &s_capture_handler);

    // A frame the capture device tore under USB back-pressure passes the
    // parser's error tolerance but can hold an odd number of 16-bit words,
    // which would leave every later A/B sample built from the wrong word pair.
    size_t rf_bytes = frame_realign_stream0_samples(buf_out, &result);
    if (rf_bytes != result.stream0_bytes) {
        s_capture_realigned_frames++;
        if (misrc_debug_enabled()) {
            fprintf(stderr, "[CB] Realigned RF samples in damaged frame, fcnt %u\n",
                    (unsigned)meta.framecounter);
        }
    } else if (rf_bytes % sizeof(uint32_t) != 0) {
        // Undamaged frames are expected to carry whole samples and are never
        // modified; count the exceptions so a capture log can show them.
        s_capture_odd_clean_frames++;
        if (s_capture_odd_clean_frames <= 5 && misrc_debug_enabled()) {
            fprintf(stderr, "[CB] Undamaged frame with a partial RF sample, fcnt %u (%zu bytes)\n",
                    (unsigned)meta.framecounter, rf_bytes);
        }
    }

    bufmgr_write_end(&app->buffers, BUF_CAPTURE_RF, rf_bytes);
    if (buf_out_audio) {
        bufmgr_write_end(&app->buffers, BUF_CAPTURE_AUDIO, result.stream1_bytes);
    }

    // Signal that new data is available (data events are managed by buffer manager)
    bufmgr_signal_data(&app->buffers, BUF_CAPTURE_RF);

    // Server-mode data tap: fan out raw RF (+ audio) to any connected clients.
    // No-op (cheap early-out) when not running the network server or no clients.
    gui_net_tap_rf(app, buf_out, rf_bytes);
    if (buf_out_audio) {
        gui_net_tap_audio(app, buf_out_audio, result.stream1_bytes);
    }
}

static void gui_simple_capture_callback(sc_data_info_t *sc_data_info)
{
    if (!sc_data_info) {
        return;
    }

    hsdaoh_data_info_t hs_data_info;
    memset(&hs_data_info, 0, sizeof(hs_data_info));
    hs_data_info.ctx = sc_data_info->ctx;
    hs_data_info.buf = (unsigned char *)sc_data_info->data;
    hs_data_info.width = sc_data_info->width;
    hs_data_info.height = sc_data_info->height;
    hs_data_info.len = sc_data_info->len;

    gui_capture_callback(&hs_data_info);
}

/*-----------------------------------------------------------------------------
 * Upstream helpers (rp2350 / upstream path)
 *-----------------------------------------------------------------------------*/
static bool s_upstream_first_data_logged = false;

static inline void gui_upstream_mark_synced(gui_app_t *app)
{
    atomic_store(&app->stream_synced, true);
    if (!s_upstream_first_data_logged) {
        s_upstream_first_data_logged = true;
        fprintf(stderr, "[CB] Upstream stream active (%s)\n",
                s_upstream_dual_detected ? "dual-ADC" : "single-ADC");
    }
}


/* glfwGetTime() requires GLFW initialization. The headless server never
 * creates a window, so use CLOCK_MONOTONIC only for that launch mode. */
static atomic_bool s_headless_runtime = ATOMIC_VAR_INIT(false);
void gui_runtime_set_headless(bool enabled) { atomic_store(&s_headless_runtime, enabled); }
double gui_runtime_time(void) {
#if defined(__linux__) && !defined(__ANDROID__)
    if (atomic_load(&s_headless_runtime)) {
        struct timespec ts;
        if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
            return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
    }
#endif
    return GetTime();
}

// Initialize application
void gui_app_init(gui_app_t *app) {
#ifdef __ANDROID__
    atomic_init(&app->is_capturing, false);
#endif
    // Initialize panel registry and register all panel types
    // This must happen before any panel state is created
    if (!app->headless_server) {
        panel_registry_init();
        gui_waveform_panel_register();
        gui_fft_panel_register();
        gui_cvbs_panel_register();
        gui_histogram_panel_register();
        gui_spectrograph_panel_register();   // Spectro (Waterfall merged in: Dir Vertical)
        gui_demod_panel_register();
        gui_vectorscope_panel_register();
        gui_wfm_panel_register();
        gui_hifi_panel_register();
    }

    // Initialize per-channel display buffers
    memset(app->display_samples_a, 0, sizeof(app->display_samples_a));
    memset(app->display_samples_b, 0, sizeof(app->display_samples_b));
    app->display_samples_available_a = 0;
    app->display_samples_available_b = 0;

    // Initialize simulated device state
    app->sim_thread = NULL;
    atomic_store(&app->sim_running, false);

    // Initialize RF transport diagnostics before UI and network worker access.
    atomic_store(&app->net_rf_server_stream_drops, 0);
    atomic_store(&app->net_rf_client_interruptions, 0);
    atomic_store(&app->net_audio_server_stream_drops, 0);
    atomic_store(&app->net_audio_client_interruptions, 0);
    atomic_store(&app->net_audio_server_queue_bytes, 0);
    atomic_store(&app->net_rf_server_queue_bytes, 0);
    atomic_store(&app->net_rf_client_stream_live, false);
    atomic_store(&app->net_rf_server_backlog_bytes, 0);
    atomic_store(&app->net_rf_server_spool_bytes, 0);
    atomic_store(&app->net_rf_server_spool_fault, 0);
    atomic_store(&app->net_rf_server_last_drop, 0);
    atomic_store(&app->net_rf_client_behind_bytes, 0);
    atomic_store(&app->net_rf_client_rate_bytes, 0);
    atomic_store(&app->net_rf_client_draining, false);

    // Initialize playback device state
    atomic_store(&app->playback_running, false);

#ifdef ENABLE_FX3
    // Initialize FX3 device state
    app->fx3_dev = NULL;
    app->fx3_thread = NULL;
    atomic_store(&app->fx3_running, false);
#endif

#ifdef ENABLE_DDD
    // Initialize DdD device state
    app->ddd_dev = NULL;
    app->ddd_thread = NULL;
    atomic_store(&app->ddd_running, false);
#endif

    app->vu_a.level_pos = 0;
    app->vu_a.level_neg = 0;
    app->vu_a.peak_pos = 0;
    app->vu_a.peak_neg = 0;
    app->vu_a.peak_hold_time_pos = 0;
    app->vu_a.peak_hold_time_neg = 0;

    app->vu_b.level_pos = 0;
    app->vu_b.level_neg = 0;
    app->vu_b.peak_pos = 0;
    app->vu_b.peak_neg = 0;
    app->vu_b.peak_hold_time_pos = 0;
    app->vu_b.peak_hold_time_neg = 0;
    app->user_capture_mode_misrc = app->settings.misrc_mode;
    app->capture_mode_runtime_misrc = app->user_capture_mode_misrc;
    app->capture_backend_upstream = false;
    app->capture_has_channel_b = true;
    app->settings.misrc_mode = app->user_capture_mode_misrc;

    strcpy(app->status_message, "Initializing...");

    for (int i = 0; i < 4; i++) {
        atomic_store(&app->audio_peak[i], 0);
    }
    // Support hsdaoh-rp2350 error/stats handling
    atomic_store(&app->hs_msg_pending, false);
    atomic_store(&app->hs_msg_level, (int)HSDAOH_INFO);
    atomic_flag_clear(&app->hs_msg_lock);
    app->hs_msg_buf[0] = '\0';
    app->hs_ui_last_poll_ms = 0;

    // Initialize sample rate to default (will be updated when device connects)
    atomic_store(&app->sample_rate, DEFAULT_SAMPLE_RATE);
    atomic_store(&app->rf_source_rate_hz[0], 0);
    atomic_store(&app->rf_source_rate_hz[1], 0);
    atomic_store(&app->rf_preview_input_supported, true);
    atomic_store(&app->audio_sample_rate, DEFAULT_AUDIO_SAMPLE_RATE);
    atomic_store(&app->dropout_stop_requested, false);
    atomic_store(&app->dropout_stop_reason, GUI_DROPOUT_NONE);
    app->low_signal_time = 0.0f;
    app->low_signal_armed = false;
    TraceLog(LOG_INFO, "APP INIT: sample_rate set to %u", DEFAULT_SAMPLE_RATE);

    // Initialize trigger state for channel A
    app->trigger_a.enabled = false;
    app->trigger_a.level = 0;
    app->trigger_a.zoom_scale = ZOOM_SCALE_DEFAULT;
    app->trigger_a.trigger_display_pos = -1;
    atomic_store(&app->trigger_a.display_width, DISPLAY_BUFFER_SIZE);  // Will be updated by renderer
    app->trigger_a.scope_mode = SCOPE_MODE_PHOSPHOR;  // Phosphor mode by default
    app->trigger_a.trigger_mode = TRIGGER_MODE_RISING;  // Rising edge by default
    app->trigger_a.trigger_source = TRIGGER_SOURCE_CH1;
    app->trigger_a.phosphor_color = PHOSPHOR_COLOR_HEATMAP;  // Opacity mode by default

    // Initialize trigger state for channel B
    app->trigger_b.enabled = false;
    app->trigger_b.level = 0;
    app->trigger_b.zoom_scale = ZOOM_SCALE_DEFAULT;
    app->trigger_b.trigger_display_pos = -1;
    atomic_store(&app->trigger_b.display_width, DISPLAY_BUFFER_SIZE);  // Will be updated by renderer
    app->trigger_b.scope_mode = SCOPE_MODE_PHOSPHOR;  // Phosphor mode by default
    app->trigger_b.trigger_mode = TRIGGER_MODE_RISING;  // Rising edge by default
    app->trigger_b.trigger_source = TRIGGER_SOURCE_CH2;
    app->trigger_b.phosphor_color = PHOSPHOR_COLOR_HEATMAP;  // Opacity mode by default

    // Initialize phosphor display state
    if (!app->headless_server) app->phosphor_a = (phosphor_rt_t *)calloc(1, sizeof(phosphor_rt_t));
    if (!app->headless_server) app->phosphor_b = (phosphor_rt_t *)calloc(1, sizeof(phosphor_rt_t));

    // Set phosphor config (render textures are created lazily on first use)
    if (app->phosphor_a) {
        app->phosphor_a->config.decay_rate = SCOPE_DECAY_RATE;
        app->phosphor_a->config.hit_increment = SCOPE_HIT_INCREMENT;
        app->phosphor_a->config.bloom_intensity = SCOPE_BLOOM;
        memcpy(app->phosphor_a->config.channel_color, PHOSPHOR_CHANNEL_COLOR_A, sizeof(float) * 3);
    }
    if (app->phosphor_b) {
        app->phosphor_b->config.decay_rate = SCOPE_DECAY_RATE;
        app->phosphor_b->config.hit_increment = SCOPE_HIT_INCREMENT;
        app->phosphor_b->config.bloom_intensity = SCOPE_BLOOM;
        memcpy(app->phosphor_b->config.channel_color, PHOSPHOR_CHANNEL_COLOR_B, sizeof(float) * 3);
    }

    // Initialize panel configuration lock (must be clear before use)
    atomic_flag_clear(&app->panel_config_lock);

    // Initialize panel configuration (new panel abstraction system)
    app->panel_config_a.split = true;
    app->panel_config_a.left_view = PANEL_VIEW_WAVEFORM;
    app->panel_config_a.right_view = PANEL_VIEW_FFT;
    if (!app->headless_server) app->panel_config_a.left_state = panel_create_view_state(PANEL_VIEW_WAVEFORM);
    if (!app->headless_server) app->panel_config_a.right_state = panel_create_view_state(PANEL_VIEW_FFT);

    app->panel_config_b.split = true;
    app->panel_config_b.left_view = PANEL_VIEW_WAVEFORM;
    app->panel_config_b.right_view = PANEL_VIEW_FFT;
    if (!app->headless_server) app->panel_config_b.left_state = panel_create_view_state(PANEL_VIEW_WAVEFORM);
    if (!app->headless_server) app->panel_config_b.right_state = panel_create_view_state(PANEL_VIEW_FFT);
    // Quad bottom row (off by default; states made when Layout: Quad is picked).
    for (int ch = 0; ch < 2; ++ch) {
        channel_panel_config_t *c = ch ? &app->panel_config_b : &app->panel_config_a;
        c->quad = false;
        c->whole = false;
        c->bottom_view[0] = PANEL_VIEW_SPECTROGRAPH;
        c->bottom_view[1] = PANEL_VIEW_HISTOGRAM;
        c->bottom_state[0] = c->bottom_state[1] = NULL;
        c->bottom_cached_state[0] = c->bottom_cached_state[1] = NULL;
        c->bottom_cached_view[0] = c->bottom_cached_view[1] = PANEL_VIEW_COUNT;
    }

    // Note: All buffers (BUF_CAPTURE_RF, BUF_CAPTURE_AUDIO, etc.) are initialized
    // by buffer manager automatically on first use

    // Initialize parser/capture-handler baseline once at app init.
    gui_capture_configure_handler(app, true);


    // Initialize centralized buffer manager with the configured RAM budget
    // (1-16 GB, default 4 GB). Per-buffer sizes are derived from the budget;
    // record buffers stay lazy and keep their rb_init fallback chain.
    if (bufmgr_init_for_budget(&app->buffers, app->settings.memory_budget_gb) != 0) {
        fprintf(stderr, "Failed to initialize buffer manager (budget=%u GB)\n",
                (unsigned)app->settings.memory_budget_gb);
    }

    gui_extract_prepare_stream(app);

    // Initialize display thread (allocated, started on capture start)
    if (!app->headless_server) app->display_thread = (display_thread_t *)calloc(1, sizeof(display_thread_t));
    if (app->display_thread) {
        if (gui_display_thread_init(app->display_thread) != 0) {
            fprintf(stderr, "Failed to initialize display thread state\n");
            free(app->display_thread);
            app->display_thread = NULL;
        }
    }

    // Server/Client networking: init globals (WSAStartup/SIGPIPE). Stock
    // loadup is always Local (net_mode is a per-session setting, NOT resumed
    // from saved settings) so a restart never auto-resumes a server/client
    // state that may be stale or broken. The user re-enables Server/Client
    // from the info page each session.
    // Net control atomics are zero-init by the {0} app initializer; explicit
    // stores here keep intent clear.
    atomic_store(&app->net_cmd_start, false);
    atomic_store(&app->net_cmd_stop, false);
    atomic_store(&app->net_cmd_record_on, false);
    atomic_store(&app->net_cmd_record_off, false);
    atomic_store(&app->net_cmd_select_device, false);
    atomic_store(&app->net_cmd_device_index, 0);
    atomic_store(&app->net_cmd_monitor_select_device, false);
    atomic_store(&app->net_cmd_monitor_device_index, -1);
    atomic_store(&app->net_cmd_monitor_record, 0);
    atomic_store(&app->net_connected, false);
    atomic_store(&app->net_error, false);
    atomic_store(&app->net_reenumerate_pending, false);
#ifdef __ANDROID__
    atomic_init(&app->net_device_catalogue_generation, 0u);
#endif
    gui_net_init_globals();
    // Stop callout: tell the other capture apps on this machine when a
    // recording stops (and hear theirs). 127.0.0.1 only; a no-op on Android
    // and in the browser build.
    gui_stop_callout_app_start();
    // Stock loadup is always Local (net_mode is a per-session setting, NOT
    // resumed from saved settings) so a restart never auto-resumes a
    // server/client state that may be stale or broken. The user re-enables
    // Server/Client from the info page each session.
    // EXCEPTION: when launched with --config <path> (automated testing),
    // respect the config's net_mode instead of forcing Local.
    if (!gui_settings_override_active() && !app->headless_server) {
        app->settings.net_mode = GUI_NET_MODE_LOCAL;
        gui_settings_save(&app->settings);
    }
    // If the loaded config requests Server or Client mode (e.g. via --config
    // for automated testing), start that mode now. Normal stock loadup is Local
    // (handled above) so this is a no-op for the default case.
    if (app->settings.net_mode != GUI_NET_MODE_LOCAL) {
        (void)gui_net_apply_mode(app);
    }

    // Set app for text rendering
    gui_text_set_app(app);
}

// Cleanup application
void gui_app_cleanup(gui_app_t *app) {
#ifdef __ANDROID__
    gui_app_finish_capture_transitions(app);
#endif
    // The private loader owns its paths and readers and cleans up when I/O returns.
    gui_playback_finish_start(app);

    // Local Save sends its last writes, closes and COMMIT on the server connection.
    // Keep that connection alive until the recording finalizer has finished.
    if (gui_monitor_local_save_recording()) {
        if (app->is_recording) gui_app_stop_recording_for(app, GUI_STOP_REASON_EXIT);
        gui_record_wait_for_finalize();
    }

    gui_net_stop(app);
    // After every recording stop above, so a stop (reason exit) still goes out.
    gui_stop_callout_app_shutdown();
    gui_net_cleanup_globals();

    if (app->is_capturing) {
        gui_app_stop_capture(app);
    }
#ifdef ENABLE_MWADC
    // A Magewell start still in progress at exit: stop it (puts the card back to normal video use).
    gui_mwadc_release();
#endif
#ifdef ENABLE_DDD
    // Safety net: ensure the DdD Clockgen Lite ALSA audio device is always
    // closed on app exit, even if capture was already stopped (the normal
    // stop path in gui_app_stop_capture calls gui_ddd_clockgen_stop, but a
    // race or a non-capturing exit could leave the PCM1802 ALSA handle open,
    // holding the audio device so the whole system needs a restart).
    // gui_ddd_clockgen_stop is a no-op if the thread is already stopped + pcm
    // is already closed, so calling it unconditionally is safe.
    gui_ddd_clockgen_stop(app);
#endif
    // Safety net: ensure the CXADC clockgen audio device (ALSA on Linux,
    // WASAPI on Windows) is always closed on app exit. The CXADC and
    // MISRC Clockgen paths both use the same s_cxadc static context, and
    // gui_cxadc_stop / gui_cxadc_stop_clockgen_audio are no-ops if the
    // threads are already stopped and the pcm/WASAPI handle is already closed.
    // Without this, a race or non-capturing exit could leave the ALSA/WASAPI
    // audio handle open, holding the clockgen audio device so the whole
    // system needs a restart.
    gui_cxadc_stop(app);
    gui_cxadc_stop_clockgen_audio();

    // Free upstream dual-ADC pairing buffer
    if (s_upstream_chb_buf) {
        free(s_upstream_chb_buf);
        s_upstream_chb_buf = NULL;
    }

    // Note: All buffers now managed by buffer manager (cleanup via bufmgr_cleanup)

    // Cleanup extraction subsystem
    gui_extract_cleanup();

    // Cleanup phosphor buffers and textures
    if (app->phosphor_a) {
        phosphor_rt_cleanup(app->phosphor_a);
        free(app->phosphor_a);
        app->phosphor_a = NULL;
    }
    if (app->phosphor_b) {
        phosphor_rt_cleanup(app->phosphor_b);
        free(app->phosphor_b);
        app->phosphor_b = NULL;
    }

    // Note: CVBS decoders are now owned by panel state (left_state/right_state)
    // and cleaned up via panel_config_cleanup() below

    // Cleanup panel configurations (includes FFT, CVBS, histogram, waveform state)
    // Per-panel resamplers are cleaned up by vtable destroy() functions
    panel_config_cleanup(&app->panel_config_a);
    panel_config_cleanup(&app->panel_config_b);

    // Cleanup oscilloscope static resources
    if (!app->headless_server) gui_oscilloscope_cleanup();

    // Cleanup display thread
    if (app->display_thread) {
        gui_display_thread_cleanup(app->display_thread);
        free(app->display_thread);
        app->display_thread = NULL;
    }

    // Wait for any in-flight recording finalize to complete before freeing the
    // ringbuffers it is still draining. gui_record_stop() spawns finalization
    // on a background thread to keep the UI responsive; if the app exits (or
    // capture is torn down) while that thread is still joining the writer
    // threads, bufmgr_cleanup would free BUF_RECORD_A/B out from under them —
    // a use-after-free that truncates/corrupts the capture file. gui_record_cleanup
    // blocks until the finalize thread is done, so the buffers stay valid for
    // the writer threads to drain first.
    gui_record_cleanup();

    // Cleanup buffer manager
    bufmgr_cleanup(&app->buffers);
}

// Enumerate available capture devices
void gui_app_enumerate_devices(gui_app_t *app) {
    if (!app || gui_playback_is_starting(app)) return;
#ifdef __ANDROID__
    if (app->is_capturing || gui_app_capture_busy() || gui_net_transition_busy()) return;
    atomic_fetch_add(&app->net_device_catalogue_generation, 1u);
#endif
    app->device_count = 0;
    for (int i = 0; i < MAX_DEVICES; i++) app->devices[i].sim_standin = false;
    // Use shared device enumeration (hsdaoh + simple_capture + optionally FX3)
    misrc_device_list_t devices;
    misrc_device_list_init(&devices);
#if defined(ENABLE_DDD)
    int count = misrc_device_enumerate_ddd(&devices, true, app->settings.discover_simple_capture, true);
#elif defined(ENABLE_FX3)
    int count = misrc_device_enumerate_fx3(&devices, true, app->settings.discover_simple_capture, true);
#else
    int count = misrc_device_enumerate(&devices, true, app->settings.discover_simple_capture);
#endif

    if (count < 0) {
        gui_app_set_status(app, "Device enumeration failed");
        misrc_device_list_free(&devices);
#ifdef __ANDROID__
        atomic_fetch_add(&app->net_device_catalogue_generation, 1u);
#endif
        return;
    }

    fprintf(stderr, "[GUI] enumerate_devices: found %d\n", count); //debugging

#ifdef ENABLE_DDD
    bool ddd_device_added = false;
    int first_ddd_src_index = -1;
    device_info_t first_ddd_device = {0};
#endif

    // Copy devices to GUI format
    for (size_t i = 0; i < devices.count && app->device_count < MAX_DEVICES; i++) {
        misrc_device_info_t *src = &devices.devices[i];
        device_info_t *dst = &app->devices[app->device_count];

        // Format name with type prefix for simple_capture devices
        if (src->type == MISRC_DEVICE_TYPE_SIMPLE_CAPTURE) {
            snprintf(dst->name, sizeof(dst->name), "[%s] %s",
                     device_get_simple_capture_short_name(), src->name);
            dst->type = DEVICE_TYPE_SIMPLE_CAPTURE;
            dst->index = -1;
            // Store device_id in serial field for simple_capture
            snprintf(dst->serial, sizeof(dst->serial), "%s", src->device_id);
        }
#ifdef ENABLE_FX3
        else if (src->type == MISRC_DEVICE_TYPE_FX3) {
            snprintf(dst->name, sizeof(dst->name), "[FX3] %s", src->name);
            dst->type = DEVICE_TYPE_FX3;
            dst->index = src->index;
            snprintf(dst->serial, sizeof(dst->serial), "%s", src->device_id);
        }
#endif
#ifdef ENABLE_DDD
        else if (src->type == MISRC_DEVICE_TYPE_DDD) {
            snprintf(dst->name, sizeof(dst->name), "[DdD] %s", src->name);
            dst->type = DEVICE_TYPE_DDD;
            dst->index = src->index;
            snprintf(dst->serial, sizeof(dst->serial), "%s", src->device_id);
            dst->ddd_profile = src->ddd_profile;
            dst->ddd_vendor_id = src->ddd_vendor_id;
            dst->ddd_product_id = src->ddd_product_id;
            dst->ddd_bcd_device = src->ddd_bcd_device;
            snprintf(dst->ddd_usb_path, sizeof(dst->ddd_usb_path), "%s",
                     src->ddd_usb_path);
            dst->ddd_capture_supported = src->ddd_capture_supported;
            dst->ddd_clockgen = false;
            // Preserve the legacy Clockgen RF path when legacy and protocol-v1
            // devices coexist. Protocol-v1 remains available when it is the
            // only supported DdD profile.
            if (ddd_clockgen_candidate_is_preferred(
                    ddd_device_added,
                    first_ddd_device.ddd_profile,
                    src->ddd_profile,
                    src->ddd_capture_supported)) {
                ddd_device_added = true;
                first_ddd_src_index = src->index;
                first_ddd_device = *dst;
            }
        }
#endif
        else {
#if defined(__ANDROID__)
            /* The patched Android hsdaoh_get_device_count() unconditionally
             * reports 1 device (rootless libusb cannot enumerate
             * /dev/bus/usb), which put a phantom "MS2130" in the list even
             * with nothing plugged in — shifting selection and breaking the
             * Test Signal device. Only list the hsdaoh entry when Java
             * reports a capture candidate is physically attached. */
            extern int android_usb_device_present(void);
            if (!android_usb_device_present()) {
                continue;
            }
#endif
            snprintf(dst->name, sizeof(dst->name), "%s", src->name);
            dst->type = DEVICE_TYPE_HSDAOH;
            dst->index = src->index;
            dst->serial[0] = '\0';
        }

        app->device_count++;
    }

#ifdef ENABLE_DDD
    gui_ddd_v1_observe_enumeration(&devices);
#endif
    misrc_device_list_free(&devices);

    int cxadc_card_count = gui_cxadc_detect_cards();

    // Startup rate probe: measure each present card's true feed rate once
    // per session (short timed blocking read). sysfs crystal/tenxfsc can be
    // stale on hardware-modded cards (e.g. a 40 MHz mod still reporting the
    // stock 28.636 MHz crystal), which capped the rate readout and the
    // resample options at 28.6; the measured rate corrects that before the
    // user ever starts a capture. Skipped while a CXADC capture is running
    // and via MISRC_GUI_NO_CXADC_RATE_PROBE=1 (it briefly reads the cards).
    if (cxadc_card_count > 0) {
        (void)gui_cxadc_probe_card_rates(cxadc_card_count,
                                          app->settings.cxadc_tenbit_mode_card);
    }

#ifdef ENABLE_DDD
    // Add the synthetic "[DdD] Clockgen" entry when a DdD device is present,
    // a Clockgen Lite audio device is detected, and no CXADC RF cards are
    // found (CXADC already has its own Clockgen mode). Reuses DEVICE_TYPE_DDD
    // for the RF path; the marker serial distinguishes it from the plain DdD
    // entry so the start/stop/reconnect/label paths can detect it.
    if (ddd_device_added && cxadc_card_count == 0 &&
        gui_ddd_clockgen_detect() && app->device_count < MAX_DEVICES) {
        device_info_t *dst = &app->devices[app->device_count];
        snprintf(dst->name, sizeof(dst->name), "[DdD] Clockgen");
        snprintf(dst->serial, sizeof(dst->serial), "%s", DDD_CLOCKGEN_MARKER_SERIAL);
        dst->type = DEVICE_TYPE_DDD;
        dst->index = first_ddd_src_index;
        dst->ddd_profile = first_ddd_device.ddd_profile;
        dst->ddd_vendor_id = first_ddd_device.ddd_vendor_id;
        dst->ddd_product_id = first_ddd_device.ddd_product_id;
        dst->ddd_bcd_device = first_ddd_device.ddd_bcd_device;
        snprintf(dst->ddd_usb_path, sizeof(dst->ddd_usb_path), "%s",
                 first_ddd_device.ddd_usb_path);
        dst->ddd_capture_supported = first_ddd_device.ddd_capture_supported;
        dst->ddd_clockgen = true;
        app->device_count++;
    }
#endif

    // --simulate-device stand-ins (MISRC, FX3ADC, DdD + DdD Clockgen, RTL-SDR),
    // before the clockgen entries: MISRC Clockgen finds its MISRC among them.
    gui_device_sim_standin_enumerate(app);

    // Add CXADC / MISRC Clockgen mode options.
    // CXADC mode requires cxadcN RF card nodes. MISRC Clockgen is a first-class
    // device type (pure USB-audio clockgen; MISRC v1.5 + shared-clock clockgen)
    // surfaced when its USB-audio capture endpoint is detected, independent of
    // CXADC cards. On two-CXADC-card hosts both the CXADC Clockgen and the
    // MISRC Clockgen entries are offered (the clockgen drives either backend).
    bool misrc_clockgen_audio_present = gui_cxadc_detect_misrc_clockgen_audio();

#if defined(__APPLE__)
    for(int i=0;i<cxadc_card_count && app->device_count<MAX_DEVICES;i++) {
        device_info_t *dst=&app->devices[app->device_count++];
        snprintf(dst->name,sizeof(dst->name),"[CXADC] %s",gui_cxadc_macos_name(i));
        snprintf(dst->serial,sizeof(dst->serial),"CXADC_MACOS_%d_%llx",i,
                 (unsigned long long)gui_cxadc_macos_registry_id(i));
        dst->type=DEVICE_TYPE_CXADC;dst->index=1;
    }
    if(cxadc_card_count>=2 && gui_cxadc_macos_clockgen_available() && app->device_count<MAX_DEVICES) {
        device_info_t *dst=&app->devices[app->device_count++];
        snprintf(dst->name,sizeof(dst->name),"[CXADC] CXADC Clockgen");
        snprintf(dst->serial,sizeof(dst->serial),"CXADC_MACOS_PAIR_%llx_%llx",
            (unsigned long long)gui_cxadc_macos_registry_id(0),(unsigned long long)gui_cxadc_macos_registry_id(1));
        dst->type=DEVICE_TYPE_CXADC;dst->index=2;
    }
#else
    if (cxadc_card_count > 1) {
        if (app->device_count < MAX_DEVICES) {
            device_info_t *dst = &app->devices[app->device_count];
            snprintf(dst->name, sizeof(dst->name), "[CXADC] CXADC Clockgen");
            snprintf(dst->serial, sizeof(dst->serial), "%s", CXADC_MARKER_SERIAL_2CARD_CX_CLOCKGEN);
            dst->type = DEVICE_TYPE_CXADC;
            dst->index = 2;
            app->device_count++;
        }
    } else if (cxadc_card_count == 1 && app->device_count < MAX_DEVICES) {
        device_info_t *dst = &app->devices[app->device_count];
        snprintf(dst->name, sizeof(dst->name), "[CXADC] CXADC");
        snprintf(dst->serial, sizeof(dst->serial), "%s", CXADC_MARKER_SERIAL_1CARD);
        dst->type = DEVICE_TYPE_CXADC;
        dst->index = 1;
        app->device_count++;
    }

#endif

    // MISRC Clockgen entry: own device type, own marker serial. Offered whenever
    // the MISRC clockgen USB-audio endpoint is present (audio-only rigs have 0
    // CXADC cards; two-card rigs also offer it alongside CXADC Clockgen).
    if (misrc_clockgen_audio_present && app->device_count < MAX_DEVICES) {
        device_info_t *dst = &app->devices[app->device_count];
        snprintf(dst->name, sizeof(dst->name), "[MISRC] Clockgen");
        snprintf(dst->serial, sizeof(dst->serial), "%s", MISRC_CLOCKGEN_MARKER_SERIAL);
        dst->type = DEVICE_TYPE_MISRC_CLOCKGEN;
        dst->index = 0;  // 0 RF cards; clockgen USB-audio feed is the sole source
        app->device_count++;
    }
    // Add RTL-SDR devices (only when librtlsdr is compiled in).
#ifdef ENABLE_RTLSDR
    {
        rtlsdr_device_info_t rtls[8];
        int rtlsdr_count = gui_rtlsdr_enumerate(rtls, 8);
        for (int i = 0; i < rtlsdr_count && app->device_count < MAX_DEVICES; i++) {
            device_info_t *dst = &app->devices[app->device_count];
            snprintf(dst->name, sizeof(dst->name), "[RTL-SDR] %s", rtls[i].name);
            snprintf(dst->serial, sizeof(dst->serial), "%s", rtls[i].serial);
            dst->type = DEVICE_TYPE_RTLSDR;
            dst->index = rtls[i].index;
            dst->rtlsdr_blog_v4 = rtls[i].blog_v4;
            app->device_count++;
        }
    }
#endif

    // Magewell Pro Capture raw-ADC cards (only when mwadc_ffi.dll is present).
#ifdef ENABLE_MWADC
    {
        mwadc_gui_device_t mws[4];
        int mw_count = gui_mwadc_enumerate(mws, 4);
        for (int i = 0; i < mw_count && app->device_count < MAX_DEVICES; i++) {
            device_info_t *dst = &app->devices[app->device_count];
            snprintf(dst->name, sizeof(dst->name), "[Magewell] %s", mws[i].name);
            snprintf(dst->serial, sizeof(dst->serial), "%s", mws[i].serial);
            dst->type = DEVICE_TYPE_MWADC;
            dst->index = mws[i].board;
            app->device_count++;
        }
        // A Magewell card is on the PCI bus but the SDK runtime is missing: list it with board -1;
        // selecting it or starting a capture shows the install dialog (gui_mwadc_show_sdk_missing).
        if (gui_mwadc_sdk_missing() && app->device_count < MAX_DEVICES) {
            device_info_t *dst = &app->devices[app->device_count];
            snprintf(dst->name, sizeof(dst->name), "[Magewell] %s: MWCaptureRT not installed",
                     gui_mwadc_missing_card());
            snprintf(dst->serial, sizeof(dst->serial), "MWADC_NOSDK");
            dst->type = DEVICE_TYPE_MWADC;
            dst->index = -1;
            app->device_count++;
        }
    }
#endif

    if (app->device_count < MAX_DEVICES) {
        device_info_t *dst = &app->devices[app->device_count];
        snprintf(dst->name, sizeof(dst->name), "[Simulated] Test Signal");
        snprintf(dst->serial, sizeof(dst->serial), "SIM001");
        dst->type = DEVICE_TYPE_SIMULATED;
        dst->index = -1;
        app->device_count++;
    }

    // Add playback device option
    if (app->device_count < MAX_DEVICES) {
        device_info_t *dst = &app->devices[app->device_count];
        snprintf(dst->name, sizeof(dst->name), "[Playback] FLAC Files");
        snprintf(dst->serial, sizeof(dst->serial), "PLAYBACK");
        dst->type = DEVICE_TYPE_PLAYBACK;
        dst->index = -1;
        app->device_count++;
    }

    if (app->device_count == 0) {
        gui_app_set_status(app, "No capture devices found");
    } else {
        if (app->selected_device < 0 || app->selected_device >= app->device_count) {
            app->selected_device = 0;
        }
        char msg[128];
        snprintf(msg, sizeof(msg), "Found %d device(s)", app->device_count);
        gui_app_set_status(app, msg);
    }
#ifdef __ANDROID__
    atomic_fetch_add(&app->net_device_catalogue_generation, 1u);
#endif
}

static void gui_capture_flush_upstream_audio_pairs(gui_app_t *app)
{
    while (s_upstream_audio1_queue.count > 0 && s_upstream_audio2_queue.count > 0) {
        upstream_audio_block_t *audio1 = gui_capture_peek_upstream_audio(&s_upstream_audio1_queue);
        upstream_audio_block_t *audio2 = gui_capture_peek_upstream_audio(&s_upstream_audio2_queue);
        size_t frames1 = audio1->len / 6;
        size_t frames2 = audio2->len / 6;

        if (frames1 != frames2) {
            fprintf(stderr, "[AUDIO] PCM1802 block mismatch: #1=%zu frames #2=%zu frames\n",
                    frames1, frames2);
            gui_capture_reset_upstream_audio_queues();
            return;
        }

        size_t interleaved_len = frames1 * 12;
        uint8_t *out = bufmgr_write_begin(&app->buffers, BUF_CAPTURE_AUDIO, interleaved_len,
                                          &s_capture_audio_write_policy);
        if (out) {
            for (size_t i = 0; i < frames1; i++) {
                memcpy(out + i*12, audio1->data + i*6, 6);
                memcpy(out + i*12 + 6, audio2->data + i*6, 6);
            }
            bufmgr_write_end(&app->buffers, BUF_CAPTURE_AUDIO, interleaved_len);
            bufmgr_signal_data(&app->buffers, BUF_CAPTURE_AUDIO);
            gui_monitor_audio_server_tap(app,out,interleaved_len);
        }

        gui_capture_pop_upstream_audio(&s_upstream_audio1_queue);
        gui_capture_pop_upstream_audio(&s_upstream_audio2_queue);
    }
}

// Upstream mode callback - writes raw data to ringbuffer (like reference implementation)
// Supports both single-ADC (stream_id=0 only) and dual-ADC hardware
// (stream_id=0 + stream_id=1 paired into packed AB format).
static void gui_capture_upstream_callback(hsdaoh_data_info_t *data_info) //
{
    if (!data_info || !data_info->ctx) return;
    gui_capture_promote_callback_priority_once();

    gui_app_t *app = (gui_app_t *)data_info->ctx;
    if (!app || !app->is_capturing || !data_info->buf || data_info->len == 0) return;

    atomic_store(&app->last_callback_time_ms, get_time_ms());

    // --- Stream ID 1: Channel B RF (dual-ADC hardware only) ---
    // The format converter delivers stream_id=0 (A) THEN stream_id=1 (B) back-
    // to-back from the same frame. So when stream_id=1 arrives, the A data from
    // stream_id=0 is already buffered. Merge and write the packed AB frame now.
    if (data_info->stream_id == 1) {
        const uint16_t *samples_b = (const uint16_t *)data_info->buf;
        size_t b_count = data_info->len / sizeof(uint16_t);

        // First-time detection of dual-ADC hardware
        if (!s_upstream_dual_detected) {
            s_upstream_dual_detected = true;
            app->capture_has_channel_b = true;
            fprintf(stderr, "[CB] Dual-ADC hardware detected (stream_id=1 received)\n");
        }

        // If we have buffered A data, merge and write
        if (s_upstream_chb_ready && s_upstream_chb_buf) {
            size_t a_count = s_upstream_chb_count;
            size_t sample_count = (a_count > b_count) ? a_count : b_count;
            size_t packed_bytes = sample_count * sizeof(uint32_t);

            uint8_t *out = bufmgr_write_begin(&app->buffers, BUF_CAPTURE_RF, packed_bytes, &s_capture_rf_write_policy);
            gui_capture_update_backpressure_counters(app);
            if (!out) {
                uint32_t total_drops = atomic_load(&app->rb_drop_count);
                uint32_t delta_drops = (total_drops > s_capture_last_logged_drop_total)
                                         ? (total_drops - s_capture_last_logged_drop_total)
                                         : 1;
                s_capture_last_logged_drop_total = total_drops;
                uint32_t current_frame = atomic_load(&app->frame_count);
                char drop_msg[192];
                snprintf(drop_msg, sizeof(drop_msg),
                         "Capture RF backpressure drop: +%u (total=%u) frame=%u",
                         delta_drops, total_drops, current_frame);
                gui_record_log_capture_event(app, "ERROR", drop_msg, GUI_ERROR_CLASS_SYSTEM, delta_drops);
                if (misrc_debug_enabled()) {
                    fprintf(stderr, "[CB] %s\n", drop_msg);
                }
                if (app->settings.stop_on_dropout) {
                    gui_capture_request_dropout_stop(app, GUI_DROPOUT_BACKPRESSURE);
                }
                s_upstream_chb_ready = false;
                return;
            }

            uint32_t *packed = (uint32_t *)out;
            // bits[11:0] = A, bits[31:20] = B (matches MISRC extract masks),
            // each stored as 2047 - sample like every other backend.
            const uint16_t mask_a = s_upstream_chb_mask;
            const uint16_t mask_b = gui_hsdaoh_field_mask(data_info->is_signed);
            for (size_t i = 0; i < sample_count; i++) {
                uint32_t a = (i < a_count) ? gui_hsdaoh_field(s_upstream_chb_buf[i], mask_a) : 0;
                uint32_t b = (i < b_count) ? gui_hsdaoh_field(samples_b[i], mask_b) : 0;
                packed[i] = a | (b << 20);
            }

            bufmgr_write_end(&app->buffers, BUF_CAPTURE_RF, packed_bytes);
            bufmgr_signal_data(&app->buffers, BUF_CAPTURE_RF);
            atomic_fetch_add(&app->frame_count, 1);
            s_upstream_chb_ready = false;
        }
        // If no A buffered (shouldn't happen normally), discard this B
        return;
    }

    // --- Stream ID 0: Channel A RF (always present) ---
    if (data_info->stream_id == 0) {
        gui_upstream_mark_synced(app);
        const uint16_t *samples = (const uint16_t *)data_info->buf;
        size_t sample_count = data_info->len / sizeof(uint16_t);

        // If dual-ADC detected, buffer A and wait for stream_id=1 (B)
        if (s_upstream_dual_detected) {
            if (!s_upstream_chb_buf) {
                s_upstream_chb_buf = (uint16_t *)malloc(UPSTREAM_CHB_MAX_SAMPLES * sizeof(uint16_t));
                if (!s_upstream_chb_buf) {
                    fprintf(stderr, "[CB] Failed to allocate Channel A pairing buffer\n");
                    return;
                }
            }
            if (sample_count > UPSTREAM_CHB_MAX_SAMPLES) {
                fprintf(stderr, "[CB] WARNING: A sample count %zu exceeds pairing buffer max %d, truncating\n",
                        sample_count, UPSTREAM_CHB_MAX_SAMPLES);
                sample_count = UPSTREAM_CHB_MAX_SAMPLES;
            }
            memcpy(s_upstream_chb_buf, samples, sample_count * sizeof(uint16_t));
            s_upstream_chb_count = sample_count;
            s_upstream_chb_mask = gui_hsdaoh_field_mask(data_info->is_signed);
            s_upstream_chb_ready = true;

            if (data_info->srate > 0) {
                uint32_t sample_rate_hz = gui_capture_normalize_sample_rate_hz(data_info->srate);
                if (sample_rate_hz > 0) {
                    atomic_store(&app->sample_rate, sample_rate_hz);
                }
            }
            return;
        }

        if (data_info->srate > 0) {
            uint32_t source_hz = gui_capture_normalize_sample_rate_hz(data_info->srate);
            if (source_hz) atomic_store(&app->sample_rate, source_hz);
        }
        // Single-ADC: write A-only immediately (no B expected)
        size_t packed_bytes = sample_count * sizeof(uint32_t);
        uint8_t *out = bufmgr_write_begin(&app->buffers, BUF_CAPTURE_RF, packed_bytes, &s_capture_rf_write_policy);
        gui_capture_update_backpressure_counters(app);
        if (!out) {
            uint32_t total_drops = atomic_load(&app->rb_drop_count);
            uint32_t delta_drops = (total_drops > s_capture_last_logged_drop_total)
                                     ? (total_drops - s_capture_last_logged_drop_total)
                                     : 1;
            s_capture_last_logged_drop_total = total_drops;
            uint32_t current_frame = atomic_load(&app->frame_count);
            char drop_msg[192];
            snprintf(drop_msg, sizeof(drop_msg),
                     "Capture RF backpressure drop: +%u (total=%u) frame=%u",
                     delta_drops, total_drops, current_frame);
            gui_record_log_capture_event(app, "ERROR", drop_msg, GUI_ERROR_CLASS_SYSTEM, delta_drops);
            if (misrc_debug_enabled()) {
                fprintf(stderr, "[CB] %s\n", drop_msg);
            }
            if (app->settings.stop_on_dropout) {
                gui_capture_request_dropout_stop(app, GUI_DROPOUT_BACKPRESSURE);
            }
            return;
        }

        uint32_t *packed = (uint32_t *)out;
        // Stored as 2047 - sample like every other backend (gui_hsdaoh_field.h).
        const uint16_t mask = gui_hsdaoh_field_mask(data_info->is_signed);
        for (size_t i = 0; i < sample_count; i++) {
            packed[i] = gui_hsdaoh_field(samples[i], mask);
        }

        bufmgr_write_end(&app->buffers, BUF_CAPTURE_RF, packed_bytes);
        bufmgr_signal_data(&app->buffers, BUF_CAPTURE_RF);

        if (data_info->srate > 0) {
            uint32_t sample_rate_hz = gui_capture_normalize_sample_rate_hz(data_info->srate);
            if (sample_rate_hz > 0) {
                atomic_store(&app->sample_rate, sample_rate_hz);
            }
        }

        atomic_fetch_add(&app->frame_count, 1);
        return;
    }

    // --- Stream ID 2: PCM1802 Audio #1 (always present when audio hardware exists) ---
    if (data_info->stream_id == 2) {
        if (data_info->len < 6 || (data_info->len % 6) != 0) {
            fprintf(stderr, "[AUDIO] Invalid PCM1802 #1 block length: %zu bytes\n", data_info->len);
            return;
        }

        if (s_upstream_dual_detected) {
            if (!gui_capture_queue_upstream_audio(&s_upstream_audio1_queue,
                                                  data_info->buf, data_info->len)) {
                fprintf(stderr, "[AUDIO] PCM1802 #1 pairing queue overflow or invalid block\n");
                gui_capture_reset_upstream_audio_queues();
                return;
            }
            gui_capture_flush_upstream_audio_pairs(app);
        } else {
            size_t frames = data_info->len / 6;
            if (frames > SIZE_MAX / 12) {
                fprintf(stderr, "[AUDIO] Frame count overflow\n");
                return;
            }

            size_t padded_len = frames * 12;
            uint8_t *out = bufmgr_write_begin(&app->buffers, BUF_CAPTURE_AUDIO, padded_len,
                                              &s_capture_audio_write_policy);
            if (!out) return;

            memset(out, 0, padded_len);
            const uint8_t *src = data_info->buf;
            for (size_t i = 0; i < frames; i++) {
                memcpy(out + i*12, src + i*6, 6);
            }

            bufmgr_write_end(&app->buffers, BUF_CAPTURE_AUDIO, padded_len);
            bufmgr_signal_data(&app->buffers, BUF_CAPTURE_AUDIO);
            gui_monitor_audio_server_tap(app,out,padded_len);
        }
        
        if (data_info->srate > 0) {
            static int rate_logged = 0;
            if (!rate_logged) {
                fprintf(stderr, "[AUDIO] PCM1802 #1 sample rate: %u Hz\n", data_info->srate);
                rate_logged = 1;
            }
        }
        
        return;
    }

    // --- Stream ID 3: PCM1802 Audio #2 (dual PCM1802 hardware only) ---
    if (data_info->stream_id == 3) {
        if (!s_upstream_dual_detected) return;

        if (data_info->len < 6 || (data_info->len % 6) != 0) {
            fprintf(stderr, "[AUDIO] Invalid PCM1802 #2 block length: %zu bytes\n", data_info->len);
            return;
        }

        if (!gui_capture_queue_upstream_audio(&s_upstream_audio2_queue,
                                              data_info->buf, data_info->len)) {
            fprintf(stderr, "[AUDIO] PCM1802 #2 pairing queue overflow or invalid block\n");
            gui_capture_reset_upstream_audio_queues();
            return;
        }
        gui_capture_flush_upstream_audio_pairs(app);

        if (data_info->srate > 0) {
            static int rate_logged_3 = 0;
            if (!rate_logged_3) {
                fprintf(stderr, "[AUDIO] PCM1802 #2 sample rate: %u Hz\n", data_info->srate);
                rate_logged_3 = 1;
            }
        }

        return;
    }

}


// Start capture (+60ln from orig adding upstream callbk)
int gui_app_start_capture(gui_app_t *app) {
    fprintf(stderr, "[GUI] gui_app_start_capture called\n");

    if (!app || gui_playback_is_starting(app)) {
        return -1;
    }
#ifdef ENABLE_MWADC
    if (gui_mwadc_is_starting()) return 0; // the card is still connecting
#endif
#ifdef __ANDROID__
    if (gui_net_capture_controls_locked(app)) return -1;
#endif
    /* M-Server owns the local capture hardware and publishes extracted samples
     * through the independent monitor preview transport. M-Client must not
     * open hardware: queue a command for the verified M-Server instead.
     * Keep Harry's existing Local/Server/Client paths unchanged. */
    if (app->settings.net_mode == GUI_NET_MODE_MONITOR_CLIENT) {
        if (!gui_net_client_request_start(app)) {
            gui_net_set_status(app, "Check the server device list and select a device before starting capture");
            return -1;
        }
        gui_net_set_status(app, "Monitor & Remote: requested capture start on Server");
        return 0;
    }

    // Client mode (network slave): forward the request to the server instead
    // of opening local hardware. The worker thread drains the flag and sends
    // GET /start; the client ingest then mirrors the server's capture state.
    if (gui_net_is_client(app)) {
        gui_net_client_request_start(app);
        gui_net_set_status(app, "Requested capture start on server");
        return 0;
    }

    if (app->is_capturing) {
        fprintf(stderr, "[GUI] Already capturing\n");
        return 0;
    }

    if (app->device_count == 0) {
        fprintf(stderr, "[GUI] No devices available\n");
        gui_app_set_status(app, "No devices available");
        return -1;
    }

    device_info_t *dev = &app->devices[app->selected_device];
#ifdef __ANDROID__
    /* Do not carry the previous device's pending stop into a new backend. */
    atomic_store(&app->dropout_stop_reason, GUI_DROPOUT_NONE);
    atomic_store(&app->dropout_stop_requested, false);
#endif
    // FLAC preparation commits and resets its stream only after it succeeds.
    if (dev->type != DEVICE_TYPE_PLAYBACK) gui_extract_prepare_stream(app);
    bool use_upstream_backend = (dev->type == DEVICE_TYPE_HSDAOH) && (!app->user_capture_mode_misrc);
    fprintf(stderr, "[GUI] Selected device: %s (type %d, index %d)\n", dev->name, dev->type, dev->index);

    // MISRC Clockgen combines the hsdaoh raw-parser RF feed (A+B from the MISRC
    // v1.5a) with the clockgen USB-audio feed (2ch + headswitch). It falls
    // through to the hsdaoh open path below for RF, using the hsdaoh device's
    // index (not the synthetic MISRC Clockgen entry's index), then starts the
    // clockgen audio thread in parallel after the hsdaoh stream is up.
    int hsdaoh_open_index = dev->index;
    bool is_misrc_clockgen_mode = (dev->type == DEVICE_TYPE_MISRC_CLOCKGEN);
    if (is_misrc_clockgen_mode) {
        // Locate the hsdaoh device (MISRC v1.5a) to open for the A+B RF feed.
        int hs_idx = -1;
        for (int i = 0; i < app->device_count; i++) {
            if (app->devices[i].type == DEVICE_TYPE_HSDAOH) {
                hs_idx = i;
                break;
            }
        }
        // --simulate-device misrc-clockgen: its simulated MISRC, even with a real one attached.
        for (int i = 0; i < app->device_count; i++) {
            if (app->devices[i].type == DEVICE_TYPE_HSDAOH && app->devices[i].sim_standin) {
                hs_idx = i;
                break;
            }
        }
        if (hs_idx < 0) {
            fprintf(stderr, "[GUI] MISRC Clockgen: no hsdaoh (MISRC v1.5a) device found for RF feed\n");
            gui_app_set_status(app, "MISRC Clockgen needs a connected MISRC v1.5a device");
            return -1;
        }
        hsdaoh_open_index = app->devices[hs_idx].index;
        gui_capture_apply_misrc_clockgen_profile(app);
        // RF A+B comes from the hsdaoh device (raw-parser); clockgen provides audio.
        app->capture_backend_upstream = false;
        app->capture_has_channel_b = true;
        // --simulate-device misrc-clockgen: the MISRC is a stand-in.
        if (app->devices[hs_idx].sim_standin) return gui_device_sim_standin_start(app, dev);
        // Do NOT return: fall through to the common init + hsdaoh open path.
    }

    // --simulate-device stand-ins: the device's type, the Test Gen generator's samples.
    if (dev->sim_standin) return gui_device_sim_standin_start(app, dev);

    // Handle simulated device separately
    if (dev->type == DEVICE_TYPE_SIMULATED) {
        int sim_rc = gui_simulated_start(app);
        if (sim_rc == 0) {
            gui_capture_hold_power_assertions();
            // Default the waveform monitors to the generator's channel
            // mapping (CH1 CVBS / CH2 FM RF) without overwriting any
            // user signal-type selections.
            gui_waveform_apply_generator_defaults(app);
        }
        return sim_rc;
    }

    // Handle playback device
    if (dev->type == DEVICE_TYPE_PLAYBACK) {
        const char *file_a = app->settings.playback_file_a[0] ? app->settings.playback_file_a : NULL;
        const char *file_b = app->settings.playback_file_b[0] ? app->settings.playback_file_b : NULL;
        if (!file_a && !file_b) {
            gui_app_set_status(app, "No playback files selected");
            return -1;
        }
        return gui_playback_start_async(app, file_a, file_b);
    }

    if (dev->type == DEVICE_TYPE_CXADC) {
        int cxadc_cards = dev->index;
        if (cxadc_cards < 1) cxadc_cards = 1;
        if (cxadc_cards > 2) cxadc_cards = 2;
        // gui_cxadc_start() launches extraction internally; set runtime
        // capability flags first so extraction selects the correct A/B path.
        app->capture_backend_upstream = false;
        app->capture_has_channel_b = (cxadc_cards > 1);
        gui_capture_apply_cxadc_profile(app, cxadc_cards);
        int cxadc_rc = gui_cxadc_start(app, cxadc_cards, false);
        if (cxadc_rc == 0) {
            bool prev_runtime_mode = app->capture_mode_runtime_misrc;
            app->capture_mode_runtime_misrc = app->user_capture_mode_misrc;
            TraceLog(LOG_INFO,
                     "MODE TRACE: source=gui_app_start_capture_cxadc latch_runtime old=%s new=%s user=%s",
                     prev_runtime_mode ? "MISRC" : "HSDAOH",
                     app->capture_mode_runtime_misrc ? "MISRC" : "HSDAOH",
                     app->user_capture_mode_misrc ? "MISRC" : "HSDAOH");
            app->capture_start_time = gui_runtime_time();
            app->reconnect_pending = false;
            app->reconnect_attempts = 0;
            {
                time_t t = time(NULL);
                struct tm tmv;
#if defined(_WIN32) || defined(_WIN64)
                localtime_s(&tmv, &t);
#else
                localtime_r(&t, &tmv);
#endif
                snprintf(app->capture_timestamp, sizeof(app->capture_timestamp), "%04d.%02d.%02d_%02d.%02d.%02d",
                         (tmv.tm_year + 1900),
                         tmv.tm_mon + 1,
                         tmv.tm_mday,
                         tmv.tm_hour,
                         tmv.tm_min,
                         tmv.tm_sec);
            }
            gui_capture_hold_power_assertions();
        }
        return cxadc_rc;
    }

#ifdef ENABLE_FX3
    // Handle FX3 device
    if (dev->type == DEVICE_TYPE_FX3) {
        proc_set_priority(PROC_PRIORITY_ABOVE);
        thrd_set_priority(THRD_PRIORITY_CRITICAL);
        // gui_fx3_start() launches extraction internally; declare A-only mode
        // before startup so channel mapping is correct from first frame.
        app->capture_backend_upstream = false;
        app->capture_has_channel_b = false;
        // Open FX3 device first
        int r = gui_fx3_open(app, dev->index);
        if (r < 0) {
            gui_app_set_status(app, "Failed to open FX3ADC device");
            proc_set_priority(PROC_PRIORITY_NORMAL);
            return -1;
        }
        int fx3_rc = gui_fx3_start(app);
        if (fx3_rc == 0) {
            // Set capture-start time + timestamp + clear reconnect state so the
            // auto-reconnect watchdog (misrc_gui.c) does not immediately fire.
            // FX3 (fx3usbadc) does not deliver data until the 0x91 start command
            // is sent (done inside gui_fx3_start), so the 5s grace period must
            // begin here, not at app init. Without this, capture_start_time stays
            // 0 and the watchdog reaps the session within 2s -> connect loop.
            app->capture_start_time = gui_runtime_time();
            app->reconnect_pending = false;
            app->reconnect_attempts = 0;
            {
                time_t t = time(NULL);
                struct tm tmv;
#if defined(_WIN32) || defined(_WIN64)
                localtime_s(&tmv, &t);
#else
                localtime_r(&t, &tmv);
#endif
                snprintf(app->capture_timestamp, sizeof(app->capture_timestamp), "%04d.%02d.%02d_%02d.%02d.%02d",
                         (tmv.tm_year + 1900), (tmv.tm_mon + 1), (tmv.tm_mday),
                         (tmv.tm_hour), (tmv.tm_min), (tmv.tm_sec));
            }
            gui_capture_hold_power_assertions();
        } else {
            proc_set_priority(PROC_PRIORITY_NORMAL);
        }
        return fx3_rc;
    }
#endif

#ifdef ENABLE_MWADC
    // Magewell raw ADC: two of the card's ADCs -> channels A/B.
    if (dev->type == DEVICE_TYPE_MWADC) {
        proc_set_priority(PROC_PRIORITY_ABOVE);
        // The card arms on a worker; gui_app_poll_capture_start() finishes the start.
        int mw_rc = gui_mwadc_start(app, dev->index);
        if (mw_rc != 0) proc_set_priority(PROC_PRIORITY_NORMAL);
        return mw_rc;
    }
#endif

#ifdef ENABLE_RTLSDR
    // Handle RTL-SDR device (raw I/Q packed into the A/B capture pipeline).
    if (dev->type == DEVICE_TYPE_RTLSDR) {
        proc_set_priority(PROC_PRIORITY_ABOVE);
        thrd_set_priority(THRD_PRIORITY_CRITICAL);
        // I -> channel A, Q -> channel B: both channels active.
        app->capture_backend_upstream = false;
        app->capture_has_channel_b = true;
        // Open + apply settings (freq/gain/rate/agc/offset) first.
        int r = gui_rtlsdr_open(app, dev->index);
        if (r < 0) {
            gui_app_set_status(app, r == GUI_RTLSDR_VGA_FAILED
                ? "Failed to set Blog V4 manual VGA" : "Failed to open RTL-SDR device");
            proc_set_priority(PROC_PRIORITY_NORMAL);
            return -1;
        }
        int rtl_rc = gui_rtlsdr_start(app);
        if (rtl_rc == 0) {
            app->capture_start_time = gui_runtime_time();
            app->reconnect_pending = false;
            app->reconnect_attempts = 0;
            {
                time_t t = time(NULL);
                struct tm tmv;
#if defined(_WIN32) || defined(_WIN64)
                localtime_s(&tmv, &t);
#else
                localtime_r(&t, &tmv);
#endif
                snprintf(app->capture_timestamp, sizeof(app->capture_timestamp), "%04d.%02d.%02d_%02d.%02d.%02d",
                         (tmv.tm_year + 1900), (tmv.tm_mon + 1), (tmv.tm_mday),
                         (tmv.tm_hour), (tmv.tm_min), (tmv.tm_sec));
            }
            gui_capture_hold_power_assertions();
        } else {
#ifdef __ANDROID__
            gui_rtlsdr_close(app);
#endif
            proc_set_priority(PROC_PRIORITY_NORMAL);
        }
        return rtl_rc;
    }
#endif

#ifdef ENABLE_DDD
    // Handle DdD device
    if (dev->type == DEVICE_TYPE_DDD) {
        ddd_v1_rate_plan_t v1_rate_plan = {0};
        proc_set_priority(PROC_PRIORITY_ABOVE);
        thrd_set_priority(THRD_PRIORITY_CRITICAL);
        // gui_ddd_start() launches extraction internally; declare A-only mode
        // before startup so channel mapping is correct from first frame.
        app->capture_backend_upstream = false;
        app->capture_has_channel_b = false;
        if (!dev->ddd_capture_supported) {
            gui_app_set_status(app, "Selected DdD firmware is unsupported");
            proc_set_priority(PROC_PRIORITY_NORMAL);
            return -1;
        }
        if (dev->ddd_profile == DDD_DEVICE_PROTOCOL_V1) {
            uint32_t output_rate_khz =
                ddd_v1_effective_output_rate_khz(
                    app->settings.enable_resample_a,
                    gui_capture_ddd_resample_setting_khz(app),
                    app->settings.ddd_decimation);
            if (!ddd_v1_plan_output_rate_khz(
                    output_rate_khz, &v1_rate_plan)) {
                gui_app_set_status(app, "Invalid DdD RF rate settings");
                proc_set_priority(PROC_PRIORITY_NORMAL);
                return -1;
            }
        }
        // Legacy and firmware 3.1 deliberately use separate backends. Only
        // the firmware-3.1 profile sees B5/B7/B8 or the async queue.
        int r = dev->ddd_profile == DDD_DEVICE_PROTOCOL_V1
            ? gui_ddd_v1_open(app, dev->ddd_usb_path)
            : gui_ddd_open(app, dev->index);
        if (r < 0) {
            if (dev->ddd_profile != DDD_DEVICE_PROTOCOL_V1) {
                gui_app_set_status(app, "Failed to open DdD device");
            }
            proc_set_priority(PROC_PRIORITY_NORMAL);
            return -1;
        }
        int ddd_rc = dev->ddd_profile == DDD_DEVICE_PROTOCOL_V1
            ? gui_ddd_v1_start(app, v1_rate_plan.decimation_factor,
                               gui_ddd_get_test_mode())
            : gui_ddd_start(app);
        if (ddd_rc == 0) {
            // Same watchdog fix as FX3: capture_start_time must be set here or
            // the auto-reconnect watchdog fires within 2s (DdD streams
            // immediately on bulk submit, but the grace baseline still matters).
            app->capture_start_time = gui_runtime_time();
            app->reconnect_pending = false;
            app->reconnect_attempts = 0;
            {
                time_t t = time(NULL);
                struct tm tmv;
#if defined(_WIN32) || defined(_WIN64)
                localtime_s(&tmv, &t);
#else
                localtime_r(&t, &tmv);
#endif
                snprintf(app->capture_timestamp, sizeof(app->capture_timestamp), "%04d.%02d.%02d_%02d.%02d.%02d",
                         (tmv.tm_year + 1900), (tmv.tm_mon + 1), (tmv.tm_mday),
                         (tmv.tm_hour), (tmv.tm_min), (tmv.tm_sec));
            }
            gui_capture_hold_power_assertions();

            // If this is the "[DdD] Clockgen" variant, start the Clockgen Lite
            // audio capture in parallel with the DdD RF capture (the in-process
            // equivalent of ddd-capture-toolkit's simultaneous
            // DomesdayDuplicator + sox|flac start). Both threads feed the GUI
            // record pipeline so RF and audio are captured in sync. On audio
            // open failure, continue RF-only with a warning.
            if (gui_ddd_clockgen_device_mode(dev)) {
                int cg_rc = gui_ddd_clockgen_start(app);
                if (cg_rc == 0) {
                    (void)gui_audio_start(app, &app->buffers);
                    gui_app_set_status(app, "DdD Clockgen capture running");
                } else {
                    gui_record_log_capture_event(app, "WARN",
                        "DdD Clockgen audio device unavailable; continuing RF-only",
                        GUI_ERROR_CLASS_NONE, 0);
                    gui_app_set_status(app, "DdD capture running (clockgen audio unavailable)");
                }
            }
        } else {
            proc_set_priority(PROC_PRIORITY_NORMAL);
        }
        return ddd_rc;
    }
#endif

    // Ensure capture buffer is initialized via buffer manager
    if (bufmgr_ensure_init(&app->buffers, BUF_CAPTURE_RF) != 0) {
        fprintf(stderr, "[GUI] Failed to initialize capture ringbuffer\n");
        gui_app_set_status(app, "Failed to initialize capture buffer");
        return -1;
    }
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
    atomic_store(&app->sample_rate, DEFAULT_SAMPLE_RATE);
    atomic_store(&app->rf_source_rate_hz[0], 0);
    atomic_store(&app->rf_source_rate_hz[1], 0);
    atomic_store(&app->rf_preview_input_supported, true);
    atomic_store(&app->audio_sample_rate, DEFAULT_AUDIO_SAMPLE_RATE);
    atomic_store(&app->last_callback_time_ms, get_time_ms());
    atomic_store(&app->dropout_stop_requested, false);
    atomic_store(&app->dropout_stop_reason, GUI_DROPOUT_NONE);
    app->low_signal_time = 0.0f;
    app->low_signal_armed = false;
    gui_record_reset_stats(app);
    s_capture_last_wait_count = 0;
    s_capture_last_drop_count = 0;
    s_capture_last_logged_drop_total = 0;
    s_capture_missed_streak = 0;
    s_capture_missed_burst_reported = false;
    s_capture_prev_callback_time_ms = 0;
    // Reset upstream dual-ADC pairing state for a fresh capture session.
    s_upstream_chb_ready = false;
    s_upstream_chb_count = 0;
    s_upstream_dual_detected = false;
    gui_capture_reset_upstream_audio_queues();
    s_upstream_first_data_logged = false;

    // Reset display buffers (per-channel)
    app->display_samples_available_a = 0;
    app->display_samples_available_b = 0;

    // Parser state is reset only after the stream starts successfully.
    s_capture_realigned_frames = 0;
    s_capture_odd_clean_frames = 0;
 
// Open device
    int r = -1;
    app->hs_dev = NULL;
    app->sc_dev = NULL;

    if (dev->type == DEVICE_TYPE_SIMPLE_CAPTURE) {
        fprintf(stderr, "[GUI] Opening %s device %s...\n", sc_get_impl_name(), dev->serial);
        proc_set_priority(PROC_PRIORITY_ABOVE);
        thrd_set_priority(THRD_PRIORITY_CRITICAL);
        r = sc_start_capture(dev->serial, 1920, 1080, SC_CODEC_YUYV, 60, 1,
                             gui_simple_capture_callback, app, &app->sc_dev);
        if (r < 0 || !app->sc_dev) {
            fprintf(stderr, "[GUI] sc_start_capture failed: %d\n", r);
            gui_app_set_status(app, "Failed to open simple-capture device");
            app->sc_dev = NULL;
            proc_set_priority(PROC_PRIORITY_NORMAL);
            return -1;
        }
        app->capture_backend_upstream = false;
        app->capture_has_channel_b = true;
    } else {
#if defined(_WIN32)
        /* Windows hsdaoh RP2350 fix: route the MS2130 VIDEO STREAM through the
         * Media Foundation (simple_capture) backend — the kernel usbvideo.sys
         * path that works for FPGA-based MISRC — instead of libuvc (userspace
         * WinUSB/libusbK), which produces black frames because the MS2130's
         * HDMI receiver doesn't recover the RP2350's TMDS data through the
         * libuvc userspace negotiation.
         *
         * The HID transparent-mode CONTROL still uses hsdaoh_open on MI_04
         * (libusbK) below — the MS2130 still gets configured for passthrough.
         * Only the video stream is rerouted to MF. This mirrors the MISRC
         * mentality: kernel UVC driver for video, libusb for HID control. */
        fprintf(stderr, "[GUI] Windows: trying Media Foundation (kernel usbvideo) for hsdaoh video stream...\n");
        {
            sc_capture_dev_t *sc_devs = NULL;
            size_t sc_count = sc_get_devices(&sc_devs);
            const char *mf_device_id = NULL;
            /* Match the MS2130 by name ("MS2130" / "USB3.0 UHD") */
            for (size_t i = 0; i < sc_count; i++) {
                if (strstr(sc_devs[i].name, "MS2130") || strstr(sc_devs[i].name, "USB3.0") ||
                    strstr(sc_devs[i].name, "UHD") || strstr(sc_devs[i].name, "2130")) {
                    mf_device_id = sc_devs[i].device_id;
                    fprintf(stderr, "[GUI] Windows: found MS2130 via MF: %s (%s)\n",
                            sc_devs[i].name, sc_devs[i].device_id);
                    break;
                }
            }
            if (mf_device_id) {
                proc_set_priority(PROC_PRIORITY_ABOVE);
                thrd_set_priority(THRD_PRIORITY_CRITICAL);
                r = sc_start_capture(mf_device_id, 1920, 1080, SC_CODEC_YUYV, 60, 1,
                                     gui_simple_capture_callback, app, &app->sc_dev);
                if (r == 0 && app->sc_dev) {
                    fprintf(stderr, "[GUI] Windows: MF backend capture started (kernel usbvideo path)\n");
                    app->capture_backend_upstream = false;
                    app->capture_has_channel_b = true;
                    /* Still open hsdaoh for HID transparent-mode control on MI_04,
                     * then jump past the libuvc video-start. */
                    goto windows_mf_open_hid;
                }
                fprintf(stderr, "[GUI] Windows: MF sc_start_capture failed (%d), falling back to libuvc\n", r);
                app->sc_dev = NULL;
                proc_set_priority(PROC_PRIORITY_NORMAL);
            } else {
                fprintf(stderr, "[GUI] Windows: no MS2130 found via MF (it may be on libusbK); falling back to libuvc\n");
            }
        }
#endif /* _WIN32 */
        fprintf(stderr, "[GUI] Opening hsdaoh device (backend=%s)...\n",
                use_upstream_backend ? "upstream" : "raw-parser");
#if !defined(__ANDROID__)
        /* Desktop: elevate process/thread priority for low-latency capture.
         * On Android, proc_set_priority() iterates /proc/self/task and calls
         * setpriority() on EVERY thread (including the render thread), and
         * thrd_set_priority(CRITICAL) attempts SCHED_FIFO realtime scheduling.
         * Android's watchdog can ANR/kill apps that abuse realtime scheduling
         * or process-wide nice changes, which looks like a UI lockup. The OS
         * already drives USB callbacks with appropriate priority on Android, so
         * skip the desktop priority elevation here. */
        proc_set_priority(PROC_PRIORITY_ABOVE);
        thrd_set_priority(THRD_PRIORITY_CRITICAL);
#endif
#if defined(__ANDROID__)
        /* Android: libusb cannot open /dev/bus/usb/* without root. The USB
         * Host permission dialog + fd handoff is driven ASYNCHRONOUSLY by the
         * render thread (android_request_usb_permission_async + per-frame
         * poll in gui_handle_interactions) so the render loop never blocks
         * across the system dialog Activity transition (which would kill EGL
         * on resume). By the time we get here, the fd must already be granted;
         * if not, the async connect flow hasn't completed — bail and let it
         * finish on a future frame. */
        extern int android_usb_has_fd(void);
        extern void android_usb_clear_fd(void);
        if (!android_usb_has_fd()) {
            fprintf(stderr, "[GUI] Android connect: no USB fd yet (permission pending)\n");
            gui_app_set_status(app, "Waiting for USB permission...");
            proc_set_priority(PROC_PRIORITY_NORMAL);
            return -3;
        }
#endif
        // MISRC Clockgen overrides the hsdaoh open index to the MISRC v1.5a
        // device (found above), since the selected entry is the synthetic
        // MISRC Clockgen entry, not the hsdaoh device itself.
        r = hsdaoh_open(&app->hs_dev, hsdaoh_open_index);
        if (r < 0 || !app->hs_dev) {
            fprintf(stderr, "[GUI] hsdaoh_open failed: %d\n", r);
#if defined(__ANDROID__)
            android_usb_clear_fd();
#endif
            if (r == -3) {
#if defined(__ANDROID__)
                gui_app_set_status(app, "USB permission denied or device not granted");
#else
                gui_app_set_status(app, "Permission denied opening MS2130 via libusb; run misrc_gui with sudo");
#endif
                proc_set_priority(PROC_PRIORITY_NORMAL);
                return -3;
            } else {
#if defined(__ANDROID__)
                char usb_open_msg[96];
                snprintf(usb_open_msg, sizeof(usb_open_msg), "USB open failed (code %d)", r);
                gui_app_set_status(app, usb_open_msg);
#else
                gui_app_set_status(app, "Failed to open device");
#endif
            }
            app->hs_dev = NULL;
            proc_set_priority(PROC_PRIORITY_NORMAL);
            return -1;
        }

        hsdaoh_set_msg_callback(app->hs_dev, gui_message_callback, app);
        if (!use_upstream_backend) {
            hsdaoh_raw_callback(app->hs_dev, true);
        }

        fprintf(stderr, "[GUI] Starting stream...\n");

        hsdaoh_read_cb_t stream_cb = use_upstream_backend
                         ? (hsdaoh_read_cb_t)gui_capture_upstream_callback
                         : (hsdaoh_read_cb_t)gui_capture_callback;
#if defined(_WIN32)
        if (app->sc_dev) {
            /* Windows MF path already started the video stream above; skip the
             * libuvc hsdaoh_start_stream and go straight to the connected
             * state. hs_dev is open for HID transparent-mode control only. */
            fprintf(stderr, "[GUI] Windows: skipping libuvc video start (MF backend active)\n");
            goto windows_mf_connected;
        }
#endif
        r = MISRC_HSDAOH_START_STREAM(app->hs_dev, stream_cb, app);

        if (r < 0) {
            fprintf(stderr, "[GUI] hsdaoh_start_stream failed: %d\n", r);
            gui_app_set_status(app, "Failed to start stream");
            hsdaoh_close(app->hs_dev);
            app->hs_dev = NULL;
#if defined(__ANDROID__)
            android_usb_clear_fd();
#endif
            proc_set_priority(PROC_PRIORITY_NORMAL);
            return -1;
        }

        app->capture_backend_upstream = use_upstream_backend;
        app->capture_has_channel_b = !use_upstream_backend;
        fprintf(stderr, "[GUI] Connected: %s (index=%d) backend=%s channels=%s\n",
                dev->name, dev->index,
                use_upstream_backend ? "upstream" : "raw-parser",
                use_upstream_backend ? "A (B auto-detect)" : "A+B");
    }

#if defined(_WIN32)
windows_mf_connected:
windows_mf_open_hid:
    /* Windows: MF video backend is active (or hsdaoh HID open completed).
     * Both labels land here to skip the libuvc video-start path. */
#endif

    // Capture lifecycle boundary: keep parser setup/reset work after stream
    // startup succeeds, not on pre-open or failed-start paths.
    if (!app->capture_backend_upstream) {
        gui_capture_configure_handler(app, true);
    }

        bool prev_runtime_mode = app->capture_mode_runtime_misrc;
        app->capture_mode_runtime_misrc = app->user_capture_mode_misrc;
        TraceLog(LOG_INFO,
                 "MODE TRACE: source=gui_app_start_capture latch_runtime old=%s new=%s user=%s",
                 prev_runtime_mode ? "MISRC" : "HSDAOH",
                 app->capture_mode_runtime_misrc ? "MISRC" : "HSDAOH",
                 app->user_capture_mode_misrc ? "MISRC" : "HSDAOH");
        // Reset heartbeat baseline so the 2-second device-timeout in the main
        // loop starts from *now* (after the potentially slow hsdaoh_open /
        // start_stream sequence), not from the earlier stats-reset timestamp.
        // Without this, a first-connect USB claim that takes >2 s causes an
        // immediate false timeout -> disconnect -> reconnect cycle.
        atomic_store(&app->last_callback_time_ms, get_time_ms());
        app->is_capturing = true;
        app->capture_start_time = gui_runtime_time();
        app->reconnect_pending = false;
        app->reconnect_attempts = 0;

#if defined(__APPLE__)
    /* hsdaoh_start_stream() / sc_start_capture() have now spawned their
     * internal libusb/libuvc transport threads. Walk the task one more time
     * and force every thread (ours + third-party) off the timeshare class so
     * CLPC stops parking them on the E-cluster. */
    macos_promote_all_task_threads();
#endif

    // Capture-start timestamp (used for auto naming if enabled)
    {
        time_t t = time(NULL);
        struct tm tmv;
#if defined(_WIN32) || defined(_WIN64)
        localtime_s(&tmv, &t);
#else
        localtime_r(&t, &tmv);
#endif
        snprintf(app->capture_timestamp, sizeof(app->capture_timestamp), "%04d.%02d.%02d_%02d.%02d.%02d",
                 (tmv.tm_year + 1900),
                 tmv.tm_mon + 1,
                 tmv.tm_mday,
                 tmv.tm_hour,
                 tmv.tm_min,
                 tmv.tm_sec);
    }

    // Start audio thread for monitoring/draining (keeps audio always-on during capture).
    // gui_audio_start() will only open/write files when app->is_recording is true.
    (void)gui_audio_start(app, &app->buffers);

    // Start the extraction thread - runs continuously from capture start
    r = gui_extract_start(app);
    if (r < 0) {
        fprintf(stderr, "[GUI] Failed to start extraction thread\n");
        gui_app_set_status(app, "Failed to start extraction");
        if (app->hs_dev) {
            hsdaoh_stop_stream(app->hs_dev);
            hsdaoh_close(app->hs_dev);
            app->hs_dev = NULL;
        }
        if (app->sc_dev) {
            sc_stop_capture(app->sc_dev);
            app->sc_dev = NULL;
        }
        app->is_capturing = false;
        proc_set_priority(PROC_PRIORITY_NORMAL);
        return -1;
    }

    // Start the display thread - processes BUF_DISPLAY for oscilloscope/CVBS
    if (app->display_thread) {
        r = gui_display_thread_start(app->display_thread, app, &app->buffers);
        if (r < 0) {
            fprintf(stderr, "[GUI] Failed to start display thread (non-fatal)\n");
            // Non-fatal - display will use legacy path
        }
    }
    gui_capture_hold_power_assertions();

#if defined(__APPLE__)
    /* Final sweep: catch any late-created dispatch/workqueue/Metal helper
     * threads that spun up during extraction/display thread init. */
    macos_promote_all_task_threads();
#endif

    // MISRC Clockgen: the hsdaoh RF feed (A+B) is now running via the path
    // above. Start the clockgen USB-audio thread in parallel for the 2ch +
    // headswitch feed (BUF_CAPTURE_AUDIO). gui_audio_start (the monitor/writer
    // thread) was already started above and consumes BUF_CAPTURE_AUDIO. On
    // audio open failure, continue RF-only with a warning (mirrors DdD
    // Clockgen behavior).
    if (is_misrc_clockgen_mode) {
        int cg_rc = gui_cxadc_start_clockgen_audio(app, true);
        if (cg_rc == 0) {
            gui_app_set_status(app, "MISRC Clockgen capture running");
        } else {
            fprintf(stderr, "[GUI] MISRC Clockgen audio unavailable; continuing RF-only\n");
            gui_app_set_status(app, "MISRC capture running (clockgen audio unavailable)");
        }
    } else {
        gui_app_set_status(app, "Capturing...");
    }

    return 0;
}

void gui_app_poll_capture_start(gui_app_t *app) {
    if (!app) return;
#ifdef ENABLE_MWADC
    {
        int mw = gui_mwadc_poll_start(app);
        if (mw > 0) {
            app->capture_start_time = gui_runtime_time();
            app->reconnect_pending = false;
            app->reconnect_attempts = 0;
            {
                time_t t = time(NULL);
                struct tm tmv;
#ifdef _WIN32
                localtime_s(&tmv, &t);
#else
                localtime_r(&t, &tmv); // --simulate-device magewell on Linux / macOS
#endif
                snprintf(app->capture_timestamp, sizeof(app->capture_timestamp), "%04d.%02d.%02d_%02d.%02d.%02d",
                         (tmv.tm_year + 1900), (tmv.tm_mon + 1), (tmv.tm_mday),
                         (tmv.tm_hour), (tmv.tm_min), (tmv.tm_sec));
            }
            gui_capture_hold_power_assertions();
            // Line-in -> BUF_CAPTURE_AUDIO: the monitor/meters/WAV thread, as for DdD Clockgen.
            if (gui_mwadc_line_audio_running()) (void)gui_audio_start(app, &app->buffers);
        } else if (mw < 0) {
            proc_set_priority(PROC_PRIORITY_NORMAL);
        }
    }
#endif
#ifdef __ANDROID__
    android_poll_capture_transition(app);
#endif
    if (gui_playback_poll_start(app) == 1) {
        gui_capture_hold_power_assertions();
        app->reconnect_pending = false;
        app->reconnect_attempts = 0;
    }
}

#if defined(__ANDROID__)
/* The main thread owns the worker handle, permission intent and device
 * selection. A worker finishes before another can use or release app state. */
static pthread_t s_capture_worker;
static bool s_capture_worker_joinable;
static atomic_bool s_capture_worker_running;
static bool s_cancel_usb_start;
static bool s_stop_after_worker;
static int s_remote_mode_after_stop = -1;
static const char *s_capture_stop_status;
static int s_switch_selection = -1;
static bool s_switch_persist;
static bool s_switch_restart;
static device_info_t s_switch_device;
#ifdef ENABLE_RTLSDR
static android_rtlsdr_usb_identity_t s_connected_rtlsdr = {.usb = {.id = -1}};
static char s_rtlsdr_reconnect_serial[ANDROID_RTL_USB_SERIAL_SIZE];

bool gui_app_rtlsdr_reconnect_identity(int device_id, android_rtlsdr_usb_identity_t *identity)
{
    if (device_id != s_connected_rtlsdr.usb.id) return false;
    *identity = s_connected_rtlsdr;
    return true;
}
#endif

static bool android_capture_usb_pending(void)
{
#ifdef ENABLE_RTLSDR
    if (android_rtlsdr_permission_pending()) return true;
#endif
    return android_permission_pending() != 0;
}

bool gui_app_capture_busy(void)
{
    return atomic_load(&s_capture_worker_running) || s_stop_after_worker ||
           s_switch_selection >= 0 || s_remote_mode_after_stop >= 0 ||
           android_capture_usb_pending();
}

static bool android_capture_uses_remote(const gui_app_t *app)
{
    return app->settings.net_mode == GUI_NET_MODE_CLIENT ||
           app->settings.net_mode == GUI_NET_MODE_MONITOR_CLIENT;
}

static const device_info_t *android_capture_selected(const gui_app_t *app)
{
    if (app->selected_device < 0 || app->selected_device >= app->device_count) {
        return NULL;
    }
    return &app->devices[app->selected_device];
}

static bool android_capture_uses_hsdaoh(const device_info_t *device)
{
    return device && (device->type == DEVICE_TYPE_HSDAOH ||
                      device->type == DEVICE_TYPE_MISRC_CLOCKGEN);
}

static void android_join_capture_worker(void)
{
    if (!s_capture_worker_joinable) return;
    pthread_join(s_capture_worker, NULL);
    s_capture_worker_joinable = false;
}

void gui_app_finish_capture_transitions(gui_app_t *app)
{
    s_cancel_usb_start = true;
    s_stop_after_worker = false;
    s_switch_selection = -1;
    s_remote_mode_after_stop = -1;
#ifdef ENABLE_RTLSDR
    s_connected_rtlsdr.usb.id = -1;
    s_rtlsdr_reconnect_serial[0] = '\0';
#endif
    android_join_capture_worker();

    /* An exiting RF Client transition may still own the ingest/display
     * teardown. Join it before touching recording or capture resources. */
    gui_net_join_transition();
    atomic_store(&app->net_reenumerate_pending, false);
    gui_record_cancel_capture_confirmation(app);
    if (app->is_recording) gui_app_stop_recording_for(app, GUI_STOP_REASON_EXIT);
#ifdef ENABLE_RTLSDR
    /* Exit stops the backend that owns the USB handle even if the UI
     * selection or network mode no longer describes that backend. */
    gui_rtlsdr_stop(app);
#endif
}

static void *capture_start_thread(void *arg)
{
    if (gui_app_start_capture(arg) != 0) {
        fprintf(stderr, "[GUI] Android async capture start failed\n");
    }
    atomic_store(&s_capture_worker_running, false);
    return NULL;
}

static void *capture_stop_thread(void *arg)
{
    gui_app_t *app = arg;
    gui_app_stop_capture(app);
    /* Callback producers for this device have stopped. Discard late old-source
     * requests before the main thread is allowed to select a new device. */
    atomic_store(&app->dropout_stop_reason, GUI_DROPOUT_NONE);
    atomic_store(&app->dropout_stop_requested, false);
    if (s_capture_stop_status) gui_app_set_status(app, s_capture_stop_status);
    atomic_store(&s_capture_worker_running, false);
    return NULL;
}

static bool android_spawn_capture_worker(gui_app_t *app,
                                         void *(*run)(void *), const char *status)
{
    if (atomic_load(&s_capture_worker_running)) return false;
    android_join_capture_worker();
    gui_app_set_status(app, status);
    atomic_store(&s_capture_worker_running, true);
    if (pthread_create(&s_capture_worker, NULL, run, app) != 0) {
        atomic_store(&s_capture_worker_running, false);
        gui_app_set_status(app, "Could not start the Android capture worker");
        return false;
    }
    s_capture_worker_joinable = true;
    return true;
}

static void android_start_capture_async(gui_app_t *app, const char *expected_serial)
{
#ifndef ENABLE_RTLSDR
    (void)expected_serial;
#endif
    if (!app || gui_playback_is_starting(app) || gui_app_capture_busy() ||
        gui_net_capture_controls_locked(app)) return;
    if (android_capture_uses_remote(app)) {
        if (gui_net_is_client(app)) (void)gui_app_start_capture(app);
        return;
    }
    if (app->is_capturing) return;
    const device_info_t *device = android_capture_selected(app);
    if (!device) {
        gui_app_set_status(app, "No capture device selected");
        return;
    }
    if (device->type == DEVICE_TYPE_PLAYBACK) {
        (void)gui_app_start_capture(app);
        return;
    }
    s_cancel_usb_start = false;
#ifdef ENABLE_RTLSDR
    if (device->type == DEVICE_TYPE_RTLSDR) {
        bool requested = android_rtlsdr_request_permission(device->index);
        snprintf(s_rtlsdr_reconnect_serial, sizeof(s_rtlsdr_reconnect_serial),
                 "%s", requested && expected_serial ? expected_serial : "");
        gui_app_set_status(app, requested ? "Requesting RTL-SDR USB permission..."
                                          : "RTL-SDR USB permission request failed to start");
        return;
    }
#endif
    if (android_capture_uses_hsdaoh(device) && !android_usb_has_fd()) {
        android_usb_clear_fd();
        bool requested = android_request_usb_permission_async() != 0;
        gui_app_set_status(app, requested ? "Requesting USB permission..."
                                          : "USB permission request failed to start");
        return;
    }
    (void)android_spawn_capture_worker(app, capture_start_thread, "Starting capture...");
}

void gui_app_start_capture_async(gui_app_t *app)
{
    android_start_capture_async(app, NULL);
}

#ifdef ENABLE_RTLSDR
void gui_app_start_rtlsdr_reconnect_async(gui_app_t *app, const char *expected_serial)
{
    if (app && !android_capture_uses_remote(app)) {
        android_start_capture_async(app, expected_serial);
    }
}
#endif

static void android_stop_capture_async(gui_app_t *app, const char *status, bool keep_selection)
{
    if (!app || gui_net_capture_controls_locked(app)) return;
    s_cancel_usb_start = true;
    if (!keep_selection) s_switch_selection = -1;
    s_switch_restart = false;
    app->reconnect_pending = false;
    app->reconnect_attempts = 0;
    if (!android_capture_uses_remote(app)) gui_record_cancel_capture_confirmation(app);
    if (atomic_load(&s_capture_worker_running)) {
        s_stop_after_worker = true;
        return;
    }
    if (android_capture_uses_remote(app)) {
        if (gui_net_is_client(app)) gui_app_stop_capture(app);
    } else if (gui_playback_is_starting(app) || gui_playback_is_running(app)) {
        gui_app_stop_capture(app);
        if (status) gui_app_set_status(app, status);
    } else if (app->is_capturing) {
        /* Recording control belongs to the main thread. Complete its stop
         * handoff before the capture worker can start tearing the backend down. */
        if (app->is_recording) gui_app_stop_recording_for(app, GUI_STOP_REASON_CAPTURE);
        s_capture_stop_status = status;
        (void)android_spawn_capture_worker(app, capture_stop_thread,
                                          status ? status : "Stopping capture...");
    }
}

static void android_stop_local_capture_async(gui_app_t *app, const char *status)
{
    if (app && app->settings.net_mode == GUI_NET_MODE_SERVER && !gui_net_capture_controls_locked(app))
        gui_net_cancel_pending_server_start();
    android_stop_capture_async(app, status, false);
}

void gui_app_stop_capture_async(gui_app_t *app)
{
    android_stop_local_capture_async(app, NULL);
}

void gui_app_stop_server_capture_async(gui_app_t *app)
{
    android_stop_capture_async(app, NULL, true);
}

void gui_app_stop_capture_on_dropout_async(gui_app_t *app, const char *status)
{
    /* The status is a static reason string, valid through worker teardown. */
    android_stop_local_capture_async(app, status);
}

bool gui_app_defer_remote_mode(gui_app_t *app, int mode)
{
    if ((mode != GUI_NET_MODE_CLIENT && mode != GUI_NET_MODE_MONITOR_CLIENT) ||
        android_capture_uses_remote(app)) return false;

    if (app->is_recording || gui_record_is_finalizing()) {
        gui_app_set_status(app, "Stop recording before switching to a remote mode");
        return true;
    }

    app->reconnect_pending = false;
    app->reconnect_attempts = 0;
    if (!app->is_capturing) {
        gui_record_cancel_capture_confirmation(app);
        return false;
    }

    /* The old mode and device selection are still needed by local Stop.
     * Leave both intact until the worker releases the backend. */
    gui_app_stop_capture_async(app);
    s_remote_mode_after_stop = mode;
    return true;
}

static void android_select_capture_device(gui_app_t *app, int selection, bool persist)
{
    app->selected_device = selection;
    app->reconnect_pending = false;
    app->reconnect_attempts = 0;
    gui_ui_sync_capture_mode_state(app);
    if (persist) {
        app->settings.device_index = selection;
        gui_settings_save(&app->settings);
    }
}

void gui_app_select_capture_device_async(gui_app_t *app, int selection, bool persist, bool restart)
{
    if (!app || android_capture_uses_remote(app) ||
        selection < 0 || selection >= app->device_count ||
        selection == app->selected_device) return;
    if (gui_app_capture_busy() || gui_net_capture_controls_locked(app) ||
        gui_playback_is_starting(app)) {
        gui_app_set_status(app, "Device selection is locked while capture changes");
        return;
    }
    if (app->is_recording || gui_record_is_finalizing()) {
        gui_app_set_status(app, "Stop recording before changing device");
        return;
    }
    if (!app->is_capturing) {
        android_select_capture_device(app, selection, persist);
        return;
    }

    /* Retain the old selection until its backend has finished stopping.
     * USB refresh and other device switches are deferred during this interval. */
    android_stop_capture_async(app, NULL, false);
    s_switch_selection = selection;
    s_switch_persist = persist;
    s_switch_restart = restart;
    s_switch_device = app->devices[selection];
}

static void android_poll_capture_transition(gui_app_t *app)
{
    if (atomic_load(&s_capture_worker_running)) return;
    android_join_capture_worker();
    /* Permission results and queued capture actions are consumed once. */
    if (gui_net_transition_busy()) return;
    if (s_stop_after_worker) {
        s_stop_after_worker = false;
        if (app->is_capturing) {
            android_stop_capture_async(app, NULL, s_switch_selection >= 0);
            return;
        }
    }
    if (s_remote_mode_after_stop >= 0) {
        int mode = s_remote_mode_after_stop;
        s_remote_mode_after_stop = -1;
        if (!app->is_capturing) gui_ui_net_mode_apply(app, mode);
        return;
    }
    if (s_switch_selection >= 0) {
        int selection = s_switch_selection;
        s_switch_selection = -1;
        if (!app->is_capturing && !android_capture_uses_remote(app) &&
            selection < app->device_count) {
            const device_info_t *device = &app->devices[selection];
            if (device->type == s_switch_device.type && device->index == s_switch_device.index &&
                strcmp(device->name, s_switch_device.name) == 0 &&
                strcmp(device->serial, s_switch_device.serial) == 0) {
                android_select_capture_device(app, selection, s_switch_persist);
                if (s_switch_restart) gui_app_start_capture_async(app);
            } else {
                gui_app_set_status(app, "Selected capture device changed before reconnect");
            }
        }
    }

    int granted;
    const device_info_t *selected = android_capture_selected(app);
    bool can_start = !atomic_load(&s_capture_worker_running) && !app->is_capturing &&
        !gui_playback_is_starting(app) && !android_capture_uses_remote(app) &&
        !gui_net_capture_controls_locked(app) && !s_cancel_usb_start;
#ifdef ENABLE_RTLSDR
    android_rtlsdr_usb_identity_t identity;
    if (android_rtlsdr_poll_permission(&identity, &granted) && can_start &&
        selected && selected->type == DEVICE_TYPE_RTLSDR && selected->index == identity.usb.id) {
        if (granted && (!s_rtlsdr_reconnect_serial[0] ||
                        strcmp(s_rtlsdr_reconnect_serial, identity.serial) == 0)) {
            android_rtlsdr_set_open_identity(&identity);
            if (android_spawn_capture_worker(app, capture_start_thread, "Starting RTL-SDR capture...")) {
                s_connected_rtlsdr = identity;
            }
        } else {
            app->reconnect_pending = false;
            app->reconnect_attempts = 0;
            gui_app_set_status(app, granted
                ? "RTL-SDR identity changed. Select a device and connect manually."
                : "RTL-SDR USB permission denied or device disconnected");
        }
    }
#endif
    if (android_poll_usb_permission_result(&granted) && can_start &&
        android_capture_uses_hsdaoh(selected)) {
        if (granted && android_usb_has_fd()) {
            (void)android_spawn_capture_worker(app, capture_start_thread, "Starting capture...");
        } else {
            app->reconnect_pending = false;
            app->reconnect_attempts = 0;
            gui_app_set_status(app, "USB permission denied or no USB capture device found");
        }
    }
}
#endif

static void gui_app_stop_capture_impl(gui_app_t *app) {
    if (!app) return;
#ifdef __ANDROID__
    if (gui_net_capture_controls_locked(app)) return;
#endif
    if (gui_playback_is_starting(app)) {
        gui_playback_cancel_start(app);
        app->reconnect_pending = false;
        app->reconnect_attempts = 0;
        return;
    }

    // Client mode: forward stop to the server. The client ingest stops itself
    // when the server reports idle, so we do not tear down locally here.
    if (gui_net_is_client(app)) {
        gui_net_client_request_stop(app);
        gui_net_set_status(app, "Requested capture stop on server");
        return;
    }

    if (!app->is_capturing) {
        return;
    }

    // Return process scheduling to default once capture mode ends.
    proc_set_priority(PROC_PRIORITY_NORMAL);

    if (app->is_recording) {
        gui_app_stop_recording_for(app, GUI_STOP_REASON_CAPTURE);
    }
    gui_capture_release_power_assertions();

    // Check if this is a simulated, playback, or FX3 capture
    device_info_t *dev = &app->devices[app->selected_device];
    if (gui_device_sim_standin_active()) {   // --simulate-device stand-in
        gui_device_sim_standin_stop(app);
        gui_app_clear_display(app);
        return;
    }
    if (dev->type == DEVICE_TYPE_SIMULATED) {
        gui_simulated_stop(app);
        gui_app_clear_display(app);
        return;
    }
    if (dev->type == DEVICE_TYPE_PLAYBACK) {
        gui_playback_stop(app);
        gui_app_clear_display(app);
        return;
    }
    if (dev->type == DEVICE_TYPE_MISRC_CLOCKGEN) {
        // Stop the clockgen audio thread + close the audio device first. The
        // hsdaoh RF stream + shared extraction/display/audio-monitor threads
        // are stopped by the common path below (do NOT return early).
        gui_cxadc_stop_clockgen_audio();
    }
    if (dev->type == DEVICE_TYPE_CXADC) {
        gui_cxadc_stop(app);
        app->capture_timestamp[0] = '\0';
        gui_app_clear_display(app);
        return;
    }
#ifdef ENABLE_FX3
    if (dev->type == DEVICE_TYPE_FX3) {
        gui_fx3_stop(app);
        gui_app_clear_display(app);
        return;
    }
#endif
#ifdef ENABLE_MWADC
    if (dev->type == DEVICE_TYPE_MWADC) {
        gui_mwadc_stop(app);
        // Line-in stopped above; the audio thread drains the ring and closes the WAVs (no-op if not started).
        gui_audio_stop(app);
        gui_app_clear_display(app);
        return;
    }
#endif
#ifdef ENABLE_RTLSDR
    if (dev->type == DEVICE_TYPE_RTLSDR) {
        gui_rtlsdr_stop(app);
        gui_app_clear_display(app);
        return;
    }
#endif
#ifdef ENABLE_DDD
    if (dev->type == DEVICE_TYPE_DDD) {
        bool was_clockgen = gui_ddd_clockgen_device_mode(dev);
        if (gui_ddd_v1_is_active() ||
            dev->ddd_profile == DDD_DEVICE_PROTOCOL_V1) {
            gui_ddd_v1_stop(app);
        } else {
            gui_ddd_stop(app);
        }
        if (was_clockgen) {
            // Stop the Clockgen Lite audio capture that ran in parallel with
            // the DdD RF capture. gui_ddd_stop already set is_capturing=false,
            // so the audio thread's loop has exited; join + close ALSA here.
            gui_ddd_clockgen_stop(app);
            // The DdD RF stop path (gui_ddd_stop) does not call gui_audio_stop
            // (the generic stop below is unreachable due to this early return),
            // so stop the audio monitor/writer thread here for the clockgen variant.
            gui_audio_stop(app);
        }
        gui_app_clear_display(app);
        return;
    }
#endif

    // Set is_capturing to false BEFORE stopping extraction thread
    // The extraction thread checks this flag to know when to exit
    app->is_capturing = false;
    app->capture_timestamp[0] = '\0';

    // Stop display thread first (it reads from BUF_DISPLAY written by extraction)
    if (app->display_thread) {
        gui_display_thread_stop(app->display_thread);
    }

    // Stop audio monitoring thread
    gui_audio_stop(app);

    // Stop extraction thread before closing device
    gui_extract_stop();

    if (app->hs_dev) {
        hsdaoh_stop_stream(app->hs_dev);
        hsdaoh_close(app->hs_dev);
        app->hs_dev = NULL;
#if defined(__ANDROID__)
        {
            extern void android_usb_clear_fd(void);
            android_usb_clear_fd();
        }
#endif
    }
    if (app->sc_dev) {
        sc_stop_capture(app->sc_dev);
        app->sc_dev = NULL;
    }

    atomic_store(&app->stream_synced, false);
    atomic_store(&app->dropout_stop_requested, false);
    atomic_store(&app->dropout_stop_reason, GUI_DROPOUT_NONE);
    app->low_signal_time = 0.0f;
    app->low_signal_armed = false;
    s_capture_missed_streak = 0;
    s_capture_missed_burst_reported = false;
    s_capture_prev_callback_time_ms = 0;
    s_capture_last_logged_drop_total = 0;
    // Reset upstream dual-ADC pairing state so reconnects start clean.
    s_upstream_chb_ready = false;
    s_upstream_chb_count = 0;
    s_upstream_dual_detected = false;
    gui_capture_reset_upstream_audio_queues();
    s_upstream_first_data_logged = false;
    // Capture lifecycle boundary: keep parser teardown/reset work in stop
    // cleanup so reconnects begin from a clean baseline.
    if (!app->capture_backend_upstream) {
        gui_capture_configure_handler(app, true);
    }
    app->capture_backend_upstream = false;
    app->capture_has_channel_b = true;

    // Print capture summary with backpressure stats
    uint32_t frames = atomic_load(&app->frame_count);
    uint32_t missed = atomic_load(&app->missed_frame_count);
    uint32_t errors_total = atomic_load(&app->error_count);
    uint32_t parser_errors = atomic_load(&app->parser_error_count);
    uint32_t system_errors = atomic_load(&app->system_error_count);
    uint32_t waits = atomic_load(&app->rb_wait_count);
    uint32_t drops = atomic_load(&app->rb_drop_count);
    fprintf(stderr, "[GUI] Capture stopped: %u frames, %u missed, %u errors (parser=%u, system=%u), %u waits, %u drops\n",
            frames, missed, errors_total, parser_errors, system_errors, waits, drops);
    if (s_capture_realigned_frames || s_capture_odd_clean_frames || misrc_debug_enabled()) {
        fprintf(stderr, "[GUI] RF sample alignment: %u damaged frames realigned, %u undamaged frames with a partial sample\n",
                s_capture_realigned_frames, s_capture_odd_clean_frames);
    }

    // Clear display to show "No Signal"
    gui_app_clear_display(app);

    gui_app_set_status(app, "Capture stopped");
}

// Note: Audio buffer now accessed via app->buffers (buffer_manager)
// Use BUF_CAPTURE_AUDIO with bufmgr_read_begin/bufmgr_read_end

void gui_app_stop_capture(gui_app_t *app) {
    if (!app) return;
    bool was_capturing = app->is_capturing;
    gui_app_stop_capture_impl(app);
    if (was_capturing && !app->is_capturing) gui_net_end_capture(app);
}

// Recording wrappers - delegate to gui_record module
int gui_app_start_recording(gui_app_t *app) {
#ifdef __ANDROID__
    if (gui_app_capture_busy() || gui_net_capture_controls_locked(app)) {
        gui_app_set_status(app, "Wait for capture to finish changing before recording");
        return RECORD_ERROR;
    }
#endif
    // Client mode: record locally to the client's set storage directory.
    // The client receives RF+audio from the server via the network pump
    // threads, so local recording works the same as a local capture. Do NOT
    // forward record-on to the remote server - the client records to its
    // own output_path, not the server's.
    return gui_record_start(app);
}

void gui_app_stop_recording(gui_app_t *app) {
    // Client mode: stop local recording (not the remote server's).
    gui_record_stop(app);
}

void gui_app_stop_recording_for(gui_app_t *app, gui_stop_reason_t reason) {
    gui_record_stop_for(app, reason);
}

// --- Level autostop helpers (device-aware level scaling) ---
// Resolve the active capture backend's device type from the selected device.
// Returns DEVICE_TYPE_HSDAOH when no device is selected (safe default that
// matches the 12-bit/2048 container used by the common hsdaoh path).
static device_type_t gui_capture_active_device_type(const gui_app_t *app)
{
    if (!app) return DEVICE_TYPE_HSDAOH;
    if (app->selected_device < 0 || app->selected_device >= app->device_count) {
        return DEVICE_TYPE_HSDAOH;
    }
    return app->devices[app->selected_device].type;
}

// Peak full-scale counts for the active capture mode.
// - hsdaoh / cxadc (8-bit + tenbit) / FX3 / simulated / rtlsdr / simple_capture
//   all normalize peaks into the 12-bit signed container (max magnitude 2048).
// - DdD stores native 10-bit magnitude (max 512) directly into the peak
//   atomics (gui_ddd.c), so its full scale is 512.
// - playback normalizes EVERY FLAC bit depth (8/12/16-bit) back into the
//   12-bit container on decode (see gui_playback.c write callbacks), so its
//   full scale is 2048 like the live MISRC paths.
uint16_t gui_app_level_autostop_full_scale(const gui_app_t *app)
{
    if (!app) return 2048;
    device_type_t t = gui_capture_active_device_type(app);
#ifdef ENABLE_DDD
    if (t == DEVICE_TYPE_DDD) return 512;
#endif
    (void)t;
    return 2048;
}

// Per-backend default ADC full-scale Vpp (user-verified):
//   hsdaoh (MISRC v1.5/2.5): selectable 1 or 2 Vpp via hardware jumper (def 2)
//   CXADC: 2 Vpp
//   DdD: 2 Vpp (TI ADS825 10-bit ADC, 2 Vpp input range — DdD Hardware Guide)
//   FX3ADC: 1 Vpp
//   others (simulated/rtlsdr/simple_capture): 2 Vpp (non-voltage backends;
//     the mV readout is hidden in the UI for these)
float gui_app_level_autostop_default_vpp(const gui_app_t *app)
{
    if (!app) return 2.0f;
    device_type_t t = gui_capture_active_device_type(app);
#ifdef ENABLE_FX3
    if (t == DEVICE_TYPE_FX3) return 1.0f;
#endif
    // hsdaoh default is 2.0; the actual hardware jumper (1 or 2) is remembered
    // in settings.level_autostop_vpp_hsdaoh and applied by the UI on device
    // change, so this default is only used before the user ever toggles it.
    return 2.0f;
}

// Effective ADC full-scale Vpp for the mV readout. Derived from the waveform
// scale mode (mV w/2Vpp -> 2.0, mV w/1Vpp -> 1.0); for the 0.X level modes
// the stored level_autostop_vpp is used (re-defaulted per backend on device
// change). Clamped to a sane positive minimum.
float gui_app_level_autostop_vpp(const gui_app_t *app)
{
    if (!app) return 2.0f;
    int mode = app->settings.waveform_scale_mode;
    if (mode == 3) return 1.0f;   // 1Vpp
    if (mode == 4) return 2.0f;   // 2Vpp
    float v = app->settings.level_autostop_vpp;
    if (!(v > 0.1f)) v = 2.0f;  // clamp sane positive minimum (also catches NaN)
    return v;
}

// Helper to update one direction of VU meter (pos or neg)
static void update_vu_direction(float *level, float *peak, float *peak_hold_time,
                                 float target, float dt) {
    // Fast attack, slow release
    // After a long frame, release only as far as the target.
    if (target > *level || dt >= VU_RELEASE_TIME) {
        *level = target;
    } else {
        *level += (target - *level) * dt / VU_RELEASE_TIME;
    }

    // Peak hold
    if (target > *peak) {
        *peak = target;
        *peak_hold_time = 0;
    } else {
        *peak_hold_time += dt;
        if (*peak_hold_time > PEAK_HOLD_DURATION) {
            *peak -= dt * PEAK_DECAY_RATE;
            if (*peak < 0) *peak = 0;
        }
    }
}

// Update VU meters - tracks positive and negative separately for AC signals
void gui_app_update_vu_meters(gui_app_t *app, float dt) {
    // Get current peak values (separate pos/neg)
    uint16_t peak_a_pos = atomic_load(&app->peak_a_pos);
    uint16_t peak_a_neg = atomic_load(&app->peak_a_neg);
    uint16_t peak_b_pos = atomic_load(&app->peak_b_pos);
    uint16_t peak_b_neg = atomic_load(&app->peak_b_neg);

    /* Monitor & Remote receives no raw RF samples. The preview already
     * carries the server's bipolar 12-bit peaks; use them instead of the
     * local (always zero) extraction atomics. Preserve normal VU smoothing,
     * peak hold and normalization below. If disconnected or capture is idle,
     * the preview mailbox is invalid and the levels decay back to zero. */
    if (app->settings.net_mode == GUI_NET_MODE_MONITOR_CLIENT) {
        uint16_t remote_peaks[2][2] = {{0}};
        if (gui_monitor_client_connected()) {
            (void)gui_rd_client_peaks(remote_peaks);
        }
        peak_a_pos = remote_peaks[0][0];
        peak_a_neg = remote_peaks[0][1];
        peak_b_pos = remote_peaks[1][0];
        peak_b_neg = remote_peaks[1][1];
    }

    // Convert to normalized levels (0-1), using 2048 as full scale
    float level_a_pos = (float)peak_a_pos / 2048.0f;
    float level_a_neg = (float)peak_a_neg / 2048.0f;
    float level_b_pos = (float)peak_b_pos / 2048.0f;
    float level_b_neg = (float)peak_b_neg / 2048.0f;

    // Clamp to 1.0
    if (level_a_pos > 1.0f) level_a_pos = 1.0f;
    if (level_a_neg > 1.0f) level_a_neg = 1.0f;
    if (level_b_pos > 1.0f) level_b_pos = 1.0f;
    if (level_b_neg > 1.0f) level_b_neg = 1.0f;

    // Update channel A (positive and negative separately)
    update_vu_direction(&app->vu_a.level_pos, &app->vu_a.peak_pos,
                        &app->vu_a.peak_hold_time_pos, level_a_pos, dt);
    update_vu_direction(&app->vu_a.level_neg, &app->vu_a.peak_neg,
                        &app->vu_a.peak_hold_time_neg, level_a_neg, dt);

    // Update channel B (positive and negative separately)
    update_vu_direction(&app->vu_b.level_pos, &app->vu_b.peak_pos,
                        &app->vu_b.peak_hold_time_pos, level_b_pos, dt);
    update_vu_direction(&app->vu_b.level_neg, &app->vu_b.peak_neg,
                        &app->vu_b.peak_hold_time_neg, level_b_neg, dt);
}

// Clear display buffer and reset VU meters (called when device disconnects)
void gui_app_clear_display(gui_app_t *app) {
    // Clear display samples (per-channel)
    memset(app->display_samples_a, 0, sizeof(app->display_samples_a));
    memset(app->display_samples_b, 0, sizeof(app->display_samples_b));
    app->display_samples_available_a = 0;
    app->display_samples_available_b = 0;

    // Reset VU meters
    app->vu_a.level_pos = 0;
    app->vu_a.level_neg = 0;
    app->vu_a.peak_pos = 0;
    app->vu_a.peak_neg = 0;
    app->vu_a.peak_hold_time_pos = 0;
    app->vu_a.peak_hold_time_neg = 0;

    app->vu_b.level_pos = 0;
    app->vu_b.level_neg = 0;
    app->vu_b.peak_pos = 0;
    app->vu_b.peak_neg = 0;
    app->vu_b.peak_hold_time_pos = 0;
    app->vu_b.peak_hold_time_neg = 0;

    // Reset peak values
    atomic_store(&app->peak_a_pos, 0);
    atomic_store(&app->peak_a_neg, 0);
    atomic_store(&app->peak_b_pos, 0);
    atomic_store(&app->peak_b_neg, 0);

    // Reset stream sync status
    atomic_store(&app->stream_synced, false);
}

/* Prevent GUI lock with hsdaoh error handling added */
    void gui_app_set_status(gui_app_t *app, const char *message)
    {
        strncpy(app->status_message, message,
                sizeof(app->status_message) - 1);
        app->status_message[sizeof(app->status_message) - 1] = '\0';
        app->status_message_time = gui_runtime_time();
    }
void gui_capture_poll_hsdaoh_status(gui_app_t *app)
{
    if (!app) return;

    uint64_t now = get_time_ms();
    if (app->capture_backend_upstream) {
        gui_capture_emit_realtime_diag(app, now);
    }

    // Poll rate: 2 seconds (non-realtime, as requested)
    if (app->hs_ui_last_poll_ms != 0 && (now - app->hs_ui_last_poll_ms) < 2000) {
        return;
    }
    app->hs_ui_last_poll_ms = now;

    if (!atomic_load(&app->hs_msg_pending)) {
        return;
    }

    char local[512];

    // Copy cached message (try-lock; if locked, skip this poll tick)
    if (atomic_flag_test_and_set(&app->hs_msg_lock)) {
        return;
    }
    strncpy(local, app->hs_msg_buf, sizeof(local) - 1);
    local[sizeof(local) - 1] = '\0';
    atomic_store(&app->hs_msg_pending, false);
    atomic_flag_clear(&app->hs_msg_lock);

    // UI thread updates GUI-visible text
    if (local[0] != '\0') {
        gui_app_set_status(app, local);
    }
}

// Check if device has timed out (no callbacks for too long)
bool gui_capture_device_timeout(gui_app_t *app, uint32_t timeout_ms) {
    if (!app->is_capturing) return false;

    // File playback may intentionally produce no callbacks while paused or at
    // EOF. Consult its active context, not the device currently selected by UI.
    if (gui_playback_is_running(app)) return false;

    uint64_t last_cb = atomic_load(&app->last_callback_time_ms);
    uint64_t now = get_time_ms();
    // If time moved backwards (e.g., non-monotonic fallback), reset baseline.
    // This avoids treating a backward jump as a giant timeout.
    if (now < last_cb) {
        atomic_store(&app->last_callback_time_ms, now);
        return false;
    }

    return (now - last_cb) > timeout_ms;
}
