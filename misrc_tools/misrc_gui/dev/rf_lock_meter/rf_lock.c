/* rf_lock - offline RF Preview lock/robustness meter.
 *
 * Feeds a real RF capture through the GUI's exact path (gui_rf_resampler ->
 * gui_rf_decoder_process, same int16 input as the worker) and reports how
 * well sync and colour hold: frames out vs the capture's length, frames
 * rendered with colour, field rejects by cause and reason, colour losses by
 * reason, and the tape's measured frame period (speed error) from the
 * frame callback's end_sample spacing.
 *
 * usage: rf_lock <capture.flac> <input_rate_hz> <profile> [max_seconds]
 *   profile: pal_vhs ntsc_vhs pal_svhs ntsc_svhs secam_vhs mesecam_vhs
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include "misrc_gui/signal/gui_rf_preview.h"
#include "misrc_gui/signal/gui_rf_resampler.h"

#define MAX_REASONS 32
typedef struct { char text[96]; long count; } reason_t;
typedef struct {
    long frames, colour_frames, v_locked_frames;
    uint64_t prev_end;
    double period_sum, period_sq; long period_n;
    double period_min, period_max;
    int longest_grey_run, grey_run;
    long dump_at; const char *dump_path;   /* RF_DUMP_FRAME / RF_DUMP_PATH: write that frame as PPM */
    /* field-to-field horizontal shift measured from the picture (px) */
    double fs_sum, fs_sq, fs_abs[20000]; long fs_n;
    /* RF_ROW_JITTER=from,count: per-row horizontal wobble over a static
     * scene - each row's shift against the same row of the previous frame */
    uint8_t *prev_rgba; int prev_w, prev_h;
    double row_sq[1200]; long row_n[1200]; int rows_seen;
} meter_t;

/* Shift (px, sub-pixel) of row b against row a over the middle 3/4 of the
 * width, by minimum mean absolute luma difference over +-8 px. Returns 0
 * for rows too flat to measure (no texture to lock onto). */
static int row_shift(const uint8_t *a, const uint8_t *b, int w, double *shift)
{
    enum { R = 8 };
    double sad[2 * R + 1];
    const int x0 = w / 8 + R, x1 = w - w / 8 - R;
    for (int s = -R; s <= R; s++) {
        long acc = 0;
        for (int x = x0; x < x1; x++) {
            const int la = (a[x * 4] * 77 + a[x * 4 + 1] * 150 + a[x * 4 + 2] * 29) >> 8;
            const int lb = (b[(x + s) * 4] * 77 + b[(x + s) * 4 + 1] * 150 + b[(x + s) * 4 + 2] * 29) >> 8;
            acc += la > lb ? la - lb : lb - la;
        }
        sad[s + R] = (double)acc / (x1 - x0);
    }
    int best = 0; double mean = 0.0;
    for (int i = 0; i < 2 * R + 1; i++) { mean += sad[i]; if (sad[i] < sad[best]) best = i; }
    mean /= 2 * R + 1;
    if (mean < 1.0 || (mean - sad[best]) / mean < 0.25 || best == 0 || best == 2 * R) return 0;
    const double l = sad[best - 1], c = sad[best], r = sad[best + 1], den = l - 2.0 * c + r;
    *shift = (best - R) + (den > 0.0 ? 0.5 * (l - r) / den : 0.0);
    return 1;
}

/* Horizontal shift between the two fields of a woven frame: rows 2k and
 * 2k+1 are adjacent picture lines from opposite fields. Sum of absolute
 * luma differences over the middle of each row pair for shifts -12..+12 px,
 * summed over all pairs; the minimum (parabolic sub-pixel) is the shift of
 * field B against field A. Content differs a little between adjacent lines,
 * but symmetrically, so the minimum stays at the true offset. */
static int field_shift(const uint8_t *rgba, int w, int h, double *shift_px)
{
    enum { R = 12 };
    double sad[2 * R + 1] = { 0 };
    const int x0 = w / 8 + R, x1 = w - w / 8 - R;
    if (x1 - x0 < 64 || h < 120) return 0;
    for (int y = h / 10; y + 1 < h - h / 10; y += 2) {
        const uint8_t *a = rgba + (size_t)y * w * 4, *b = rgba + (size_t)(y + 1) * w * 4;
        for (int s = -R; s <= R; s++) {
            long acc = 0;
            for (int x = x0; x < x1; x++) {
                const int la = (a[x * 4] * 77 + a[x * 4 + 1] * 150 + a[x * 4 + 2] * 29) >> 8;
                const int lb = (b[(x + s) * 4] * 77 + b[(x + s) * 4 + 1] * 150 + b[(x + s) * 4 + 2] * 29) >> 8;
                acc += la > lb ? la - lb : lb - la;
            }
            sad[s + R] += (double)acc;
        }
    }
    int best = 0;
    for (int i = 1; i < 2 * R + 1; i++) if (sad[i] < sad[best]) best = i;
    double off = 0.0;
    if (best > 0 && best < 2 * R) {
        const double l = sad[best - 1], c = sad[best], r = sad[best + 1];
        const double den = l - 2.0 * c + r;
        if (den > 0.0) off = 0.5 * (l - r) / den;
    }
    *shift_px = (best - R) + off;
    return best > 0 && best < 2 * R;
}

static reason_t s_rej[MAX_REASONS], s_loss[MAX_REASONS];
static int s_rej_n, s_loss_n;

static void tally(reason_t *list, int *n, const char *text)
{
    for (int i = 0; i < *n; i++) if (!strcmp(list[i].text, text)) { list[i].count++; return; }
    if (*n < MAX_REASONS) { snprintf(list[*n].text, sizeof(list[*n].text), "%s", text); list[(*n)++].count = 1; }
}

static void on_frame(void *ctx, const uint8_t *rgba, int w, int h, uint64_t end_sample,
                     const gui_rf_decode_status_t *st)
{
    meter_t *m = ctx;
    {   /* RF_FRAME_LOG=<path>: one line per frame, its end time in seconds */
        static FILE *fl = NULL; static int fl_init = 0;
        if (!fl_init) { fl_init = 1; const char *p = getenv("RF_FRAME_LOG"); if (p) fl = fopen(p, "w"); }
        if (fl) fprintf(fl, "%.6f\n", (double)end_sample / 20e6);
    }
    if (m->dump_path && m->frames == m->dump_at) {
        FILE *f = fopen(m->dump_path, "wb");
        if (f) {
            fprintf(f, "P6%c%d %d%c255%c", 10, w, h, 10, 10);
            for (int i = 0; i < w * h; i++) fwrite(rgba + (size_t)i * 4, 1, 3, f);
            fclose(f);
        }
    }
    {   /* RF_DUMP_EVERY_S=<s> RF_DUMP_DIR=<dir>: the first frame after each
         * multiple of s seconds, as <dir>/our_t<seconds>.ppm (our_c<centiseconds>
         * for sub-second steps). RF_DUMP_FROM_S=<s>: start there. */
        static double s_next = -1.0; const char *ev = getenv("RF_DUMP_EVERY_S"), *dv = getenv("RF_DUMP_DIR");
        if (ev && dv) {
            const double every = atof(ev), t = (double)end_sample / 20e6;
            if (s_next < 0.0) s_next = getenv("RF_DUMP_FROM_S") ? atof(getenv("RF_DUMP_FROM_S")) : every;
            if (every > 0.0 && t >= s_next) {
                char path[1024];
                if (every < 1.0)
                    snprintf(path, sizeof(path), "%s/our_c%06d.ppm", dv, (int)(s_next * 100.0 + 0.5));
                else
                    snprintf(path, sizeof(path), "%s/our_t%04d.ppm", dv, (int)(s_next + 0.5));
                FILE *f = fopen(path, "wb");
                if (f) {
                    fprintf(f, "P6%c%d %d%c255%c", 10, w, h, 10, 10);
                    for (int i = 0; i < w * h; i++) fwrite(rgba + (size_t)i * 4, 1, 3, f);
                    fclose(f);
                }
                while (s_next <= t) s_next += every;
            }
        }
    }
    {   /* RF_DUMP_TIME=<s> RF_DUMP_PATH=x.ppm: first frame ending at/after s */
        static int s_done; const char *tv = getenv("RF_DUMP_TIME"), *pv = getenv("RF_DUMP_PATH");
        if (tv && pv && !s_done && (double)end_sample / 20e6 >= atof(tv)) {
            FILE *f = fopen(pv, "wb");
            if (f) {
                fprintf(f, "P6%c%d %d%c255%c", 10, w, h, 10, 10);
                for (int i = 0; i < w * h; i++) fwrite(rgba + (size_t)i * 4, 1, 3, f);
                fclose(f);
            }
            s_done = 1;
        }
    }
    if (getenv("RF_FIELD_SHIFT")) {
        double s;
        if (field_shift(rgba, w, h, &s) && m->fs_n < 20000) {
            m->fs_sum += s; m->fs_sq += s * s; m->fs_abs[m->fs_n++] = fabs(s);
        }
    }
    {   /* RF_ROW_JITTER=from,count (frame numbers) */
        static long s_from = -2, s_count;
        if (s_from == -2) {
            const char *v = getenv("RF_ROW_JITTER");
            s_from = -1;
            if (v && sscanf(v, "%ld,%ld", &s_from, &s_count) != 2) s_from = -1;
        }
        if (s_from >= 0 && m->frames >= s_from && m->frames < s_from + s_count && h <= 1200) {
            if (m->prev_rgba && m->prev_w == w && m->prev_h == h) {
                for (int y = h / 10; y < h - h / 10; y++) {
                    double s;
                    if (row_shift(m->prev_rgba + (size_t)y * w * 4, rgba + (size_t)y * w * 4, w, &s)) {
                        m->row_sq[y] += s * s; m->row_n[y]++;
                    }
                }
                m->rows_seen = h;
            }
            if (!m->prev_rgba || m->prev_w != w || m->prev_h != h) {
                free(m->prev_rgba);
                m->prev_rgba = malloc((size_t)w * h * 4);
                m->prev_w = w; m->prev_h = h;
            }
            if (m->prev_rgba) memcpy(m->prev_rgba, rgba, (size_t)w * h * 4);
        }
    }
    m->frames++;
    if (getenv("RF_COLOR_TRACE")) {   /* grey stretches, by playback time */
        static int s_was = 1; static double s_from;
        const double t = (double)end_sample / 20e6;
        if (!st->color_locked && s_was) { s_from = t; s_was = 0; }
        else if (st->color_locked && !s_was) {
            if (t - s_from >= 0.2) printf("grey %6.2f s - %6.2f s (%.2f s)\n", s_from, t, t - s_from);
            s_was = 1;
        }
    }
    if (st->color_locked) { m->colour_frames++; m->grey_run = 0; }
    else if (++m->grey_run > m->longest_grey_run) m->longest_grey_run = m->grey_run;
    if (st->v_locked) m->v_locked_frames++;
    if (m->prev_end && end_sample > m->prev_end) {
        const double p = (double)(end_sample - m->prev_end);   /* 20 MSPS samples */
        if (p > 0.5 * 800000.0 && p < 1.5 * 800000.0) {        /* one frame, PAL or NTSC */
            m->period_sum += p; m->period_sq += p * p; m->period_n++;
            if (m->period_n == 1 || p < m->period_min) m->period_min = p;
            if (m->period_n == 1 || p > m->period_max) m->period_max = p;
        }
    }
    m->prev_end = end_sample;
}

static int profile_of(const char *s)
{
    if (!strcmp(s, "pal_vhs")) return GUI_RF_PROFILE_PAL_VHS;
    if (!strcmp(s, "ntsc_vhs")) return GUI_RF_PROFILE_NTSC_VHS;
    if (!strcmp(s, "pal_svhs")) return GUI_RF_PROFILE_PAL_SVHS;
    if (!strcmp(s, "ntsc_svhs")) return GUI_RF_PROFILE_NTSC_SVHS;
    if (!strcmp(s, "secam_vhs")) return GUI_RF_PROFILE_SECAM_VHS;
    if (!strcmp(s, "mesecam_vhs")) return GUI_RF_PROFILE_MESECAM_VHS;
    return -1;
}

int main(int argc, char **argv)
{
    if (argc < 4) { fprintf(stderr, "usage: rf_lock <flac> <rate_hz> <profile> [max_s]\n"); return 2; }
    const uint32_t rate = (uint32_t)strtoul(argv[2], NULL, 10);
    const int profile = profile_of(argv[3]);
    const double max_s = argc > 4 ? atof(argv[4]) : 1e9;
    if (profile < 0) { fprintf(stderr, "bad profile\n"); return 2; }
    const gui_rf_profile_t prof = (gui_rf_profile_t)profile;
    const int svhs = prof == GUI_RF_PROFILE_PAL_SVHS || prof == GUI_RF_PROFILE_NTSC_SVHS;
    gui_rf_resampler_t *rs = svhs ? gui_rf_resampler_create_ed_beta(rate) : gui_rf_resampler_create(rate);
    gui_rf_decoder_t *dec = gui_rf_decoder_create_profile(prof);
    if (!rs || !dec) { fprintf(stderr, "create failed (rate %u)\n", rate); return 1; }
    /* RF_FULL_FRAME=1: render Full frames (VBI + blanking), as the GUI's Frame: Full */
    if (getenv("RF_FULL_FRAME")) gui_rf_decoder_set_frame_mode(dec, true);

    char cmd[2048];
    /* optional start offset (seconds of capture), argv[5] */
    const double skip_s = argc > 5 ? atof(argv[5]) : 0.0;
    if (skip_s > 0.0)   /* the FLAC header stores the rate / 1000: one real second = 1000 header seconds */
        snprintf(cmd, sizeof(cmd), "ffmpeg -v error -ss %.3f -i \"%s\" -f s16le -ac 1 -",
                 skip_s * 1000.0, argv[1]);
    else
        snprintf(cmd, sizeof(cmd), "ffmpeg -v error -i \"%s\" -f s16le -ac 1 -", argv[1]);
    FILE *in = popen(cmd, "rb");
    if (!in) { perror("popen"); return 1; }

    enum { CHUNK = 1 << 20 };
    int16_t *pcm = malloc(CHUNK * sizeof(int16_t));
    const size_t cap = svhs ? gui_rf_resampler_output_capacity_ed_beta(rate, CHUNK)
                            : gui_rf_resampler_output_capacity(rate, CHUNK);
    float *out = malloc((cap + 16) * sizeof(float));
    meter_t m = { 0 };
    m.dump_path = getenv("RF_DUMP_PATH");
    m.dump_at = getenv("RF_DUMP_FRAME") ? atol(getenv("RF_DUMP_FRAME")) : -1;
    uint64_t in_total = 0, out_total = 0, rej_seen = 0, loss_seen = 0;
    gui_rf_decode_status_t st;
    for (;;) {
        size_t got = fread(pcm, sizeof(int16_t), CHUNK, in);
        if (!got) break;
        in_total += got;
        size_t n = 0;
        if (!gui_rf_resampler_process(rs, pcm, got, out, cap, &n)) { fprintf(stderr, "resampler failed\n"); break; }
        /* feed in GUI-like chunk sizes */
        for (size_t at = 0; at < n; ) {
            size_t c = n - at < 65536 ? n - at : 65536;
            gui_rf_decoder_process(dec, out + at, c, out_total, on_frame, &m);
            out_total += c; at += c;
            gui_rf_decoder_get_status(dec, &st);
            if (st.fields_rejected > rej_seen) { tally(s_rej, &s_rej_n, st.last_reject_reason); rej_seen = st.fields_rejected; }
            if (st.color_losses > loss_seen) { tally(s_loss, &s_loss_n, st.last_color_loss_reason); loss_seen = st.color_losses; }
        }
        if ((double)in_total / rate >= max_s) break;
    }
    pclose(in);
    gui_rf_decoder_get_status(dec, &st);
    const double secs = (double)in_total / rate;
    const int pal = gui_rf_profile_format(prof) == GUI_RF_PAL;
    const double fps = pal ? 25.0 : 30000.0 / 1001.0;
    const double nominal = 20e6 / fps;
    printf("file   %s\nprofile %s  %.2f s  expected ~%.0f frames\n", argv[1], argv[3], secs, secs * fps);
    printf("frames %ld  (%.1f%% of expected)  colour %ld (%.1f%%)  longest grey run %d frames\n",
           m.frames, 100.0 * m.frames / (secs * fps), m.colour_frames,
           m.frames ? 100.0 * m.colour_frames / m.frames : 0.0, m.longest_grey_run);
    printf("fields accepted %llu rejected %llu (cadence %llu parity %llu line-map %llu)  colour losses %llu\n",
           (unsigned long long)st.fields_accepted, (unsigned long long)st.fields_rejected,
           (unsigned long long)st.reject_cadence, (unsigned long long)st.reject_parity,
           (unsigned long long)st.reject_line_map, (unsigned long long)st.color_losses);
    if (m.period_n > 1) {
        const double mean = m.period_sum / m.period_n;
        const double sd = sqrt(fmax(0.0, m.period_sq / m.period_n - mean * mean));
        printf("frame period: mean %.0f (nominal %.0f, %+.3f%%)  sd %.0f  min %+.3f%%  max %+.3f%%  [%ld]\n",
               mean, nominal, 100.0 * (mean / nominal - 1.0), sd,
               100.0 * (m.period_min / nominal - 1.0), 100.0 * (m.period_max / nominal - 1.0), m.period_n);
    }
    if (m.fs_n > 1) {
        const double mean = m.fs_sum / m.fs_n;
        const double sd = sqrt(fmax(0.0, m.fs_sq / m.fs_n - mean * mean));
        for (long i = 1; i < m.fs_n; i++) {   /* insertion sort, small n */
            double v = m.fs_abs[i]; long j = i - 1;
            while (j >= 0 && m.fs_abs[j] > v) { m.fs_abs[j + 1] = m.fs_abs[j]; j--; }
            m.fs_abs[j + 1] = v;
        }
        printf("field shift: mean %+.2f px  sd %.2f px  p95|.| %.2f px  max|.| %.2f px  [%ld frames]\n",
               mean, sd, m.fs_abs[(long)(m.fs_n * 0.95)], m.fs_abs[m.fs_n - 1], m.fs_n);
    }
    if (m.rows_seen) {   /* per-row wobble, in 12 bands from top to bottom */
        const int h = m.rows_seen, y0 = h / 10, y1 = h - h / 10, bands = 12;
        double all_sq = 0.0; long all_n = 0;
        printf("row wobble (frame-to-frame shift RMS, px; /sqrt2 = per-frame jitter):\n");
        for (int b = 0; b < bands; b++) {
            double sq = 0.0; long n = 0;
            for (int y = y0 + (y1 - y0) * b / bands; y < y0 + (y1 - y0) * (b + 1) / bands; y++) { sq += m.row_sq[y]; n += m.row_n[y]; }
            all_sq += sq; all_n += n;
            printf("  rows %3d-%3d: %.3f px  [%ld]\n", y0 + (y1 - y0) * b / bands, y0 + (y1 - y0) * (b + 1) / bands - 1,
                   n ? sqrt(sq / n) : 0.0, n);
        }
        printf("  all rows   : %.3f px  [%ld]\n", all_n ? sqrt(all_sq / all_n) : 0.0, all_n);
    }
    for (int i = 0; i < s_rej_n; i++) printf("  reject  %5ld  %s\n", s_rej[i].count, s_rej[i].text);
    for (int i = 0; i < s_loss_n; i++) printf("  c-loss  %5ld  %s\n", s_loss[i].count, s_loss[i].text);
    gui_rf_decoder_destroy(dec);
    gui_rf_resampler_destroy(rs);
    free(pcm); free(out);
    return 0;
}
