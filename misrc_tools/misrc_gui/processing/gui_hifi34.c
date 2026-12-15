#include "gui_hifi34.h"

#include "gui_rf_preview_worker.h"
#include "../core/gui_app.h"
#include "../output/gui_audio.h"
#include "../signal/gui_cvbs.h"
#include "../net/gui_net.h"
#include "../../common/threading.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#define HIFI34_RING_FRAMES 131072u            // ~2.7 s of 48 kHz stereo history
#define HIFI34_PROBE_PERIOD_MS 200u           // per channel, while in use
#define HIFI34_SWITCH_MARGIN 0.15f            // a rival must beat the current pick by this
#define HIFI34_SWITCH_HOLD_MS 1000u           // ... for this long
#define HIFI34_REAL_AUDIO_MS 1500u            // device audio this recent = real CH3/4
#define HIFI34_PEAK_STALE_MS 250u

/* Per-channel decode (harrypm 2026-12-12: "the decoder is not channel
 * isolated"). Each RF channel with a HiFi panel (or the forced Source pick)
 * gets its OWN audio-only worker, ring and status; the HiFi panel renders
 * the channel it is opened on. One channel at a time feeds the CH3/4
 * monitor: the forced Source pick, else the better-scoring running decode. */
typedef struct {
    /* Worker audio thread: history ring + peaks (24-bit meter scale). */
    float ring[HIFI34_RING_FRAMES * 2];
    atomic_uint_fast64_t ring_written;
    atomic_uint_fast64_t last_audio_ms;
    atomic_uint_fast32_t peak[2];
    /* Published to the extraction thread under the shared s_readers. */
    _Atomic(gui_rf_preview_worker_t *) worker;
    /* Main thread only. */
    int cur_fmt;                        // -1 = not decoding
    int rival_fmt;                      // hysteresis: rival format within the channel
    uint64_t rival_since_ms;
    bool rate_unsupported;
    gui_hifi34_status_t status;
} hifi34_channel_t;

static hifi34_channel_t s_ch[2];
static atomic_uint s_readers;
static atomic_bool s_want;                    // tap probes / submits only while in use
static atomic_int s_probe_mask;               // bit 0 = RF A, bit 1 = RF B
static atomic_int s_score_x1e4[2][GUI_HIFI_FMT_COUNT];

/* No-panel Auto fallback (the original single-decoder behaviour): with no
 * HiFi panel on either channel, Auto still decodes one best-scoring channel
 * so CH3/4 monitoring works without a panel (capture modes). */
static int s_auto_pick_ch = -1;
static int s_auto_rival_ch = -1;
static uint64_t s_auto_rival_since_ms;

// --- extraction thread only (probe) ---
static float s_ema[2][GUI_HIFI_FMT_COUNT];
static uint64_t s_probe_next_ms[2];

const char *gui_hifi34_source_name(int source) {
    return source == 1 ? "RF A" : source == 2 ? "RF B" : "Auto";
}

const char *gui_hifi34_format_name(int format) {
    switch (format) {
        case 1: return "VHS PAL";
        case 2: return "VHS NTSC";
        case 3: return "Beta";
        case 4: return "8mm PAL";
        case 5: return "8mm NTSC";
        default: return "Auto";
    }
}

static gui_rf_profile_t hifi34_profile(gui_hifi_fmt_t fmt) {
    switch (fmt) {
        case GUI_HIFI_FMT_VHS_PAL: return GUI_RF_PROFILE_PAL_VHS_HIFI;
        case GUI_HIFI_FMT_BETA_NTSC: return GUI_RF_PROFILE_NTSC_BETAMAX_HIFI;
        /* 8mm AFM is decoded by the Video8 profiles' audio path (Hi8 records
         * the same AFM); like Beta Hi-Fi it shares the video RF. */
        case GUI_HIFI_FMT_8MM_PAL: return GUI_RF_PROFILE_PAL_VIDEO8;
        case GUI_HIFI_FMT_8MM_NTSC: return GUI_RF_PROFILE_NTSC_VIDEO8;
        default: return GUI_RF_PROFILE_NTSC_VHS_HIFI;
    }
}

//-----------------------------------------------------------------------------
// Worker audio thread: history ring, per-channel peaks, monitor push
//-----------------------------------------------------------------------------

static int hifi34_channel_of_worker(const void *worker) {
    if (!worker) return -1;
    if (atomic_load(&s_ch[0].worker) == worker) return 0;
    if (atomic_load(&s_ch[1].worker) == worker) return 1;
    return -1;
}

static void hifi34_audio(void *context, const float *stereo, size_t frames, uint64_t end_sample) {
    if (!stereo || !frames) {
        gui_audio_reset_hifi(context);
        return;
    }
    const int ch = hifi34_channel_of_worker(context);
    if (ch < 0) return;   // a stopped/replaced worker's late callback
    hifi34_channel_t *c = &s_ch[ch];
    uint64_t w = atomic_load(&c->ring_written);
    float pl = 0.0f, pr = 0.0f;
    for (size_t i = 0; i < frames; i++) {
        float l = stereo[2 * i], r = stereo[2 * i + 1];
        if (!isfinite(l)) l = 0.0f;
        if (!isfinite(r)) r = 0.0f;
        const size_t slot = (size_t)((w + i) % HIFI34_RING_FRAMES);
        c->ring[2 * slot] = l;
        c->ring[2 * slot + 1] = r;
        if (fabsf(l) > pl) pl = fabsf(l);
        if (fabsf(r) > pr) pr = fabsf(r);
    }
    atomic_store(&c->ring_written, w + frames);
    atomic_store(&c->last_audio_ms, get_time_ms());
    atomic_store(&c->peak[0], (uint32_t)(fminf(pl, 1.0f) * 8388607.0f));
    atomic_store(&c->peak[1], (uint32_t)(fminf(pr, 1.0f) * 8388607.0f));
    // Plays only while this worker is the selected monitor source.
    gui_audio_push_rf_checked(context, stereo, frames, end_sample,
                              gui_rf_preview_worker_audio_is_current);
}

//-----------------------------------------------------------------------------
// Extraction thread: carrier probe + per-channel decoder feed
//-----------------------------------------------------------------------------

static void hifi34_tap(gui_app_t *app, const int16_t *samples_a, const int16_t *samples_b,
                       size_t count_a, size_t count_b, const gui_rf_block_info_t info[2],
                       bool input_supported) {
    (void)app;
    if (!atomic_load(&s_want) || !info) return;
    const int16_t *samples[2] = { samples_a, samples_b };
    const size_t counts[2] = { count_a, count_b };
    const int mask = atomic_load(&s_probe_mask);
    const uint64_t now = get_time_ms();
    for (int ch = 0; ch < 2; ch++) {
        if (!(mask & (1 << ch)) || !samples[ch] || counts[ch] < GUI_HIFI_PROBE_SAMPLES ||
            now < s_probe_next_ms[ch]) continue;
        s_probe_next_ms[ch] = now + HIFI34_PROBE_PERIOD_MS;
        gui_hifi_probe_result_t r;
        if (!gui_hifi_probe_block(samples[ch], counts[ch], (double)info[ch].sample_rate_hz, &r)) continue;
        for (int f = 0; f < GUI_HIFI_FMT_COUNT; f++) {
            // Single blocks dip at dropouts / head switches (measured: a
            // Hi-Fi file's mean 0.86 with a 0.001 minimum): smooth.
            s_ema[ch][f] = 0.7f * s_ema[ch][f] + 0.3f * r.score[f];
            atomic_store(&s_score_x1e4[ch][f], (int)(s_ema[ch][f] * 10000.0f));
        }
    }
    atomic_fetch_add(&s_readers, 1);
    for (int ch = 0; ch < 2; ch++) {
        gui_rf_preview_worker_t *w = atomic_load(&s_ch[ch].worker);
        if (!w) continue;
        if (info[ch].discontinuity && !counts[ch]) gui_rf_preview_worker_reset(w);
        if (input_supported && samples[ch] && counts[ch])
            gui_rf_preview_worker_submit_with_audio_reset(w, samples[ch], counts[ch], &info[ch], NULL);
    }
    atomic_fetch_sub(&s_readers, 1);
}

static gui_rf_preview_worker_t *hifi34_monitor_override(gui_app_t *app) {
    (void)app;
    if (s_ch[0].status.monitored) return atomic_load(&s_ch[0].worker);
    if (s_ch[1].status.monitored) return atomic_load(&s_ch[1].worker);
    return NULL;
}

//-----------------------------------------------------------------------------
// Main thread: per-channel workers
//-----------------------------------------------------------------------------

static void hifi34_stop_channel(int ch) {
    gui_rf_preview_worker_t *w = atomic_exchange(&s_ch[ch].worker, NULL);
    if (!w) return;
    while (atomic_load(&s_readers)) thrd_sleep_ms(1);
    gui_video_forget_rf_audio_source(w);
    gui_rf_preview_worker_set_audio_enabled(w, false);
    gui_rf_preview_worker_destroy(w);
    s_ch[ch].cur_fmt = -1;
}

static bool hifi34_start_channel(int ch, gui_hifi_fmt_t fmt) {
    hifi34_stop_channel(ch);
    gui_rf_preview_worker_t *w = gui_rf_preview_worker_create_profile(hifi34_profile(fmt));
    if (!w) return false;
    gui_rf_preview_worker_set_audio_callback(w, hifi34_audio, w);
    gui_rf_preview_worker_set_audio_enabled(w, true);
    atomic_store(&s_ch[ch].worker, w);
    s_ch[ch].cur_fmt = (int)fmt;
    s_ch[ch].rate_unsupported = false;
    fprintf(stderr, "[HIFI34] decoding RF %c as %s\n", ch ? 'B' : 'A', gui_hifi_fmt_name(fmt));
    return true;
}

// The device streams its own CH3/4 audio: HSDAOH (MISRC V2.5 4-ch audio)
// or CXADC (clockgen CH3 = head switch), while its audio is arriving.
static bool hifi34_real_ch34(gui_app_t *app) {
    if (app->selected_device < 0 || app->selected_device >= app->device_count) return false;
    const device_type_t type = app->devices[app->selected_device].type;
    if (type != DEVICE_TYPE_HSDAOH && type != DEVICE_TYPE_CXADC) return false;
    const uint64_t rx = atomic_load(&app->audio_rx_ms);
    return rx && get_time_ms() - rx < HIFI34_REAL_AUDIO_MS;
}

static void hifi34_allowed_formats(int format, bool fmt_ok[GUI_HIFI_FMT_COUNT]) {
    if (format == 1) fmt_ok[GUI_HIFI_FMT_VHS_PAL] = true;
    else if (format == 2) fmt_ok[GUI_HIFI_FMT_VHS_NTSC] = true;
    else if (format == 3) fmt_ok[GUI_HIFI_FMT_BETA_NTSC] = true;
    else if (format == 4) fmt_ok[GUI_HIFI_FMT_8MM_PAL] = true;
    else if (format == 5) fmt_ok[GUI_HIFI_FMT_8MM_NTSC] = true;
    else fmt_ok[GUI_HIFI_FMT_VHS_PAL] = fmt_ok[GUI_HIFI_FMT_VHS_NTSC] = true;
}

static float hifi34_best_score(const gui_hifi34_status_t *st, int ch,
                               const bool fmt_ok[GUI_HIFI_FMT_COUNT]) {
    float best = -1.0f;
    for (int f = 0; f < GUI_HIFI_FMT_COUNT; f++)
        if (fmt_ok[f] && st->score[ch][f] > best) best = st->score[ch][f];
    return best;
}

void gui_hifi34_init(gui_app_t *app) {
    (void)app;
    for (int ch = 0; ch < 2; ch++) {
        atomic_init(&s_ch[ch].worker, NULL);
        atomic_init(&s_ch[ch].ring_written, 0);
        atomic_init(&s_ch[ch].last_audio_ms, 0);
        atomic_init(&s_ch[ch].peak[0], 0);
        atomic_init(&s_ch[ch].peak[1], 0);
        s_ch[ch].cur_fmt = -1;
        s_ch[ch].rival_fmt = -1;
        s_ch[ch].rate_unsupported = false;
        memset(&s_ch[ch].status, 0, sizeof(s_ch[ch].status));
        s_ch[ch].status.channel = -1;
    }
    gui_video_set_rf_tap(hifi34_tap, hifi34_monitor_override);
}

void gui_hifi34_shutdown(void) {
    atomic_store(&s_want, false);
    hifi34_stop_channel(0);
    hifi34_stop_channel(1);
}

void gui_hifi34_update(gui_app_t *app) {
    if (!app) return;
    gui_hifi34_status_t base = {0};
    base.channel = -1;
    const bool source_running = app->is_capturing && !atomic_load(&app->rf_source_is_rtlsdr) &&
                                app->settings.net_mode != GUI_NET_MODE_MONITOR_CLIENT;
    const bool real_ch34 = hifi34_real_ch34(app);
    const bool ch34_selected = app->settings.audio_monitor_ch34;
    // Decodes only when picked by hand (Decoder button / --hifi decode=):
    // neither the HiFi panel nor the CH3/4 pick starts it (harrypm 2026-11-26).
    const bool wanted_global = source_running && app->settings.hifi34_enabled;

    const int source = app->settings.hifi34_source;
    const int format = app->settings.hifi34_format;
    // Decode candidates: a HiFi panel on the channel (the panel decodes the
    // channel it is opened on, harrypm 2026-12-12), or the forced Source
    // pick. A parked (switched-away) panel does not keep its decode alive.
    bool candidate[2] = {
        panel_has_view(&app->panel_config_a, PANEL_VIEW_HIFI) || source == 1,
        panel_has_view(&app->panel_config_b, PANEL_VIEW_HIFI) || source == 2,
    };
    bool fmt_ok[GUI_HIFI_FMT_COUNT] = {0};
    hifi34_allowed_formats(format, fmt_ok);
    atomic_store(&s_want, wanted_global && (candidate[0] || candidate[1]));
    atomic_store(&s_probe_mask, (candidate[0] ? 1 : 0) | (candidate[1] ? 2 : 0));
    for (int ch = 0; ch < 2; ch++)
        for (int f = 0; f < GUI_HIFI_FMT_COUNT; f++)
            base.score[ch][f] = (float)atomic_load(&s_score_x1e4[ch][f]) / 10000.0f;

    if (!wanted_global) {
        hifi34_stop_channel(0);
        hifi34_stop_channel(1);
        s_auto_pick_ch = -1;
        s_auto_rival_ch = -1;
    } else {
        /* No-panel Auto fallback: keep the original single-decoder behaviour
         * (best-scoring channel, rival hysteresis) so CH3/4 monitoring works
         * with the Decoder enabled but no HiFi panel open. */
        if (!candidate[0] && !candidate[1] && source == 0) {
            int best_ch = -1;
            float best = -1.0f;
            for (int ch = 0; ch < 2; ch++)
                for (int f = 0; f < GUI_HIFI_FMT_COUNT; f++)
                    if (fmt_ok[f] && base.score[ch][f] > best) {
                        best = base.score[ch][f];
                        best_ch = ch;
                    }
            const int want_ch = best >= GUI_HIFI_PROBE_PRESENT ? best_ch : -1;
            const uint64_t now = get_time_ms();
            if (want_ch >= 0 && want_ch != s_auto_pick_ch) {
                bool take = s_auto_pick_ch < 0;
                if (!take) {
                    const float cur = hifi34_best_score(&base, s_auto_pick_ch, fmt_ok);
                    if (best > cur + HIFI34_SWITCH_MARGIN) {
                        if (s_auto_rival_ch != want_ch) {
                            s_auto_rival_ch = want_ch;
                            s_auto_rival_since_ms = now;
                        } else if (now - s_auto_rival_since_ms >= HIFI34_SWITCH_HOLD_MS) {
                            take = true;
                        }
                    } else {
                        s_auto_rival_ch = -1;
                    }
                }
                if (take) {
                    s_auto_pick_ch = want_ch;
                    s_auto_rival_ch = -1;
                }
            }
            if (s_auto_pick_ch >= 0) candidate[s_auto_pick_ch] = true;
        } else {
            s_auto_pick_ch = -1;
            s_auto_rival_ch = -1;
        }

        for (int ch = 0; ch < 2; ch++) {
            hifi34_channel_t *c = &s_ch[ch];
            if (!candidate[ch]) {
                hifi34_stop_channel(ch);
                c->rival_fmt = -1;
                c->rate_unsupported = false;
                continue;
            }
            /* Format pick for THIS channel from the settings and its probe. */
            int best_fmt = -1;
            float best = -1.0f;
            for (int f = 0; f < GUI_HIFI_FMT_COUNT; f++)
                if (fmt_ok[f] && base.score[ch][f] > best) {
                    best = base.score[ch][f];
                    best_fmt = f;
                }
            const bool forced_fmt = format != 0;
            const int want_fmt = (forced_fmt || best >= GUI_HIFI_PROBE_PRESENT) ? best_fmt : -1;
            const uint64_t now = get_time_ms();
            if (want_fmt >= 0 && want_fmt != c->cur_fmt) {
                bool take = c->cur_fmt < 0 || forced_fmt;
                if (!take) {
                    // Hysteresis: a rival format must clearly beat the current
                    // pick on the SAME channel for a while.
                    const float cur = base.score[ch][c->cur_fmt];
                    if (best > cur + HIFI34_SWITCH_MARGIN) {
                        if (c->rival_fmt != want_fmt) {
                            c->rival_fmt = want_fmt;
                            c->rival_since_ms = now;
                        } else if (now - c->rival_since_ms >= HIFI34_SWITCH_HOLD_MS) {
                            take = true;
                        }
                    } else {
                        c->rival_fmt = -1;
                    }
                }
                if (take) {
                    const gui_rf_profile_t profile = hifi34_profile((gui_hifi_fmt_t)want_fmt);
                    const uint32_t rate = (uint32_t)atomic_load(&app->rf_source_rate_hz[ch]);
                    if (rate && !gui_rf_preview_worker_rate_supported(profile, rate)) {
                        hifi34_stop_channel(ch);
                        c->rate_unsupported = true;   // kept until the pick changes / restarts
                    } else {
                        hifi34_start_channel(ch, (gui_hifi_fmt_t)want_fmt);
                    }
                    c->rival_fmt = -1;
                }
            } else if (want_fmt < 0 && c->cur_fmt >= 0) {
                // Carriers gone below the threshold: keep the current pick (a
                // dropout must not stop the decoder); a rival switches it.
            }
        }
    }

    /* Monitor pick (ONE channel feeds CH3/4): the forced Source setting,
     * else the better-scoring running decode (A wins ties). */
    int monitor_ch = -1;
    if (source == 1) monitor_ch = atomic_load(&s_ch[0].worker) ? 0 : -1;
    else if (source == 2) monitor_ch = atomic_load(&s_ch[1].worker) ? 1 : -1;
    else {
        float best = -1.0f;
        for (int ch = 0; ch < 2; ch++) {
            if (!atomic_load(&s_ch[ch].worker)) continue;
            const float s = hifi34_best_score(&base, ch, fmt_ok);
            if (s > best) {
                best = s;
                monitor_ch = ch;
            }
        }
    }
    const bool any_running = atomic_load(&s_ch[0].worker) || atomic_load(&s_ch[1].worker);
    const bool owns_ch34 = any_running && !real_ch34;

    for (int ch = 0; ch < 2; ch++) {
        hifi34_channel_t *c = &s_ch[ch];
        gui_rf_preview_worker_t *w = atomic_load(&c->worker);
        gui_hifi34_status_t *st = &c->status;
        *st = base;
        st->wanted = wanted_global && candidate[ch];
        st->running = w != NULL;
        st->channel = ch;
        st->fmt = c->cur_fmt >= 0 ? (gui_hifi_fmt_t)c->cur_fmt : GUI_HIFI_FMT_VHS_NTSC;
        st->owns_ch34 = owns_ch34;
        st->real_ch34 = real_ch34;
        st->monitor_source = monitor_ch;
        st->monitored = st->running && owns_ch34 && ch34_selected && ch == monitor_ch;
        st->rate_unsupported = c->rate_unsupported;
        if (w) {
            /* Invariant (2026-12-12 monitor-cycle regression): while this
             * worker exists its audio decode stays ENABLED. The routes
             * update disables the OUTGOING monitor source on a change and
             * only re-enables workers in its routes table - this worker is
             * never in it, so a CH1/2 <-> CH3/4 (or Audio Mon) cycle left
             * the decode dead until a full restart. No-op when enabled. */
            gui_rf_preview_worker_set_audio_enabled(w, true);
            gui_rf_preview_stats_t ws;
            gui_rf_preview_worker_get_stats(w, &ws);
            st->locked = ws.hifi.locked;
            st->cpu_percent = ws.cpu_percent;
            static uint32_t s_logged_rate[2];
            if (ws.vhs_hifi_rf_rate_hz && ws.vhs_hifi_rf_rate_hz != s_logged_rate[ch]) {
                s_logged_rate[ch] = ws.vhs_hifi_rf_rate_hz;
                fprintf(stderr, "[HIFI34] RF %c decoder input %.3f MSPS (source %.3f MSPS)\n",
                        ch ? 'B' : 'A', ws.vhs_hifi_rf_rate_hz / 1e6, ws.source_rate_hz / 1e6);
            }
            snprintf(st->reason, sizeof(st->reason), "%s", ws.hifi.reason[0] ? ws.hifi.reason : ws.decode.reason);
        }
    }

    atomic_store(&app->hifi34_owns_ch34, owns_ch34);
    /* CH3/4 meters follow the MONITORED decode; stale or none = silence. */
    {
        const hifi34_channel_t *mon = monitor_ch >= 0 ? &s_ch[monitor_ch] : NULL;
        const uint64_t last = mon ? atomic_load(&mon->last_audio_ms) : 0;
        if (!mon || !last || get_time_ms() - last > HIFI34_PEAK_STALE_MS) {
            atomic_store(&app->hifi34_peak[0], 0);
            atomic_store(&app->hifi34_peak[1], 0);
        } else {
            atomic_store(&app->hifi34_peak[0], atomic_load(&mon->peak[0]));
            atomic_store(&app->hifi34_peak[1], atomic_load(&mon->peak[1]));
        }
    }
}

void gui_hifi34_get_status(gui_hifi34_status_t *status) {
    /* Aggregate view for legacy callers: the monitored channel, else the
     * first running decode, else channel A's state. */
    int ch = s_ch[0].status.monitored ? 0 : s_ch[1].status.monitored ? 1 :
             s_ch[0].status.running ? 0 : s_ch[1].status.running ? 1 : 0;
    if (status) *status = s_ch[ch].status;
}

void gui_hifi34_get_status_channel(int channel, gui_hifi34_status_t *status) {
    if (channel < 0 || channel > 1) channel = 0;
    if (status) *status = s_ch[channel].status;
}

uint64_t gui_hifi34_frames_total(void) {
    return gui_hifi34_frames_total_channel(
        s_ch[0].status.monitored ? 0 : s_ch[1].status.monitored ? 1 :
        s_ch[0].status.running ? 0 : 1);
}

uint64_t gui_hifi34_frames_total_channel(int channel) {
    if (channel < 0 || channel > 1) channel = 0;
    return atomic_load(&s_ch[channel].ring_written);
}

static size_t hifi34_copy_recent(const hifi34_channel_t *c, float *stereo, size_t frames) {
    if (!stereo || !frames) return 0;
    const uint64_t w = atomic_load(&c->ring_written);
    if (frames > HIFI34_RING_FRAMES / 2) frames = HIFI34_RING_FRAMES / 2;   // stay clear of the writer
    if ((uint64_t)frames > w) frames = (size_t)w;
    const uint64_t start = w - frames;
    for (size_t i = 0; i < frames; i++) {
        const size_t slot = (size_t)((start + i) % HIFI34_RING_FRAMES);
        stereo[2 * i] = c->ring[2 * slot];
        stereo[2 * i + 1] = c->ring[2 * slot + 1];
    }
    return frames;
}

size_t gui_hifi34_copy_recent(float *stereo, size_t frames) {
    /* Legacy aggregate: the monitored channel, else the first running one. */
    const int ch = s_ch[0].status.monitored ? 0 : s_ch[1].status.monitored ? 1 :
                   s_ch[0].status.running ? 0 : 1;
    return hifi34_copy_recent(&s_ch[ch], stereo, frames);
}

size_t gui_hifi34_copy_recent_channel(int channel, float *stereo, size_t frames) {
    if (channel < 0 || channel > 1) channel = 0;
    return hifi34_copy_recent(&s_ch[channel], stereo, frames);
}
