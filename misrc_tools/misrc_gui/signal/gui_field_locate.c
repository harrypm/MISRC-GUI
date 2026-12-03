/*
 * MISRC GUI - Field locator. See gui_field_locate.h.
 */
#include "gui_field_locate.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

bool gui_field_locate_begin(gui_field_locate_t *fl, int mode, double rate, int lines_per_frame,
                            uint64_t start, uint64_t expected) {
    if (!fl || rate <= 0.0) return false;
    float *keep = fl->trace;
    size_t keep_cap = fl->trace_cap;
    gui_field_locate_t *keep_alt = fl->alt;
    float *keep_env = fl->env;
    size_t keep_env_cap = fl->env_cap;
    memset(fl, 0, sizeof(*fl));
    fl->trace = keep;
    fl->trace_cap = keep_cap;
    fl->alt = keep_alt;
    fl->env = keep_env;
    fl->env_cap = keep_env_cap;
    fl->auto_mode = mode == GUI_FIELD_LOCATE_AUTO;
    fl->auto_lines = lines_per_frame != 525 && lines_per_frame != 625;
    fl->mode = fl->auto_mode ? GUI_FIELD_LOCATE_FM : mode;
    fl->rate = rate;
    fl->lines_per_frame = lines_per_frame == 525 ? 525 : 625;
    if (fl->auto_mode) {
        if (!fl->alt) fl->alt = (gui_field_locate_t *)calloc(1, sizeof(gui_field_locate_t));
        if (!fl->alt ||
            !gui_field_locate_begin(fl->alt, GUI_FIELD_LOCATE_CVBS, rate, lines_per_frame, start, expected))
            return false;
    }
    fl->start = start;
    fl->decim = (int)floor(rate * 0.25e-6 + 0.5);   // 4 trace points a microsecond
    if (fl->decim < 1) fl->decim = 1;
    size_t need = (size_t)(expected / (uint64_t)fl->decim) + 16;
    if (need > fl->trace_cap) {
        float *t = (float *)realloc(fl->trace, need * sizeof(float));
        if (!t) return false;
        fl->trace = t;
        fl->trace_cap = need;
    }
    return true;
}

static void fl_append(gui_field_locate_t *fl, float v) {
    if (fl->trace_len >= fl->trace_cap) {
        size_t cap = fl->trace_cap ? fl->trace_cap * 2 : 4096;
        float *t = (float *)realloc(fl->trace, cap * sizeof(float));
        if (!t) return;
        fl->trace = t;
        fl->trace_cap = cap;
    }
    fl->trace[fl->trace_len++] = v;
}

void gui_field_locate_push(gui_field_locate_t *fl, const int32_t *x, size_t n) {
    if (!fl || !x || !fl->mode) return;
    if (fl->auto_mode && fl->alt) gui_field_locate_push(fl->alt, x, n);
    if (fl->mode == GUI_FIELD_LOCATE_CVBS) {
        for (size_t i = 0; i < n; i++) {
            fl->acc += (double)x[i];
            if (++fl->acc_n == fl->decim) {
                fl_append(fl, (float)(fl->acc / (double)fl->decim));
                fl->acc = 0.0;
                fl->acc_n = 0;
            }
        }
        fl->pushed += n;
        return;
    }
    // FM: instantaneous frequency from interpolated zero crossings of the
    // DC-removed RF (1 us DC tracker); each half period between crossings
    // gives one estimate, averaged per trace point.
    const double a = 1.0 / (fl->rate * 1.0e-6);
    for (size_t i = 0; i < n; i++) {
        const double t = (double)(fl->pushed + i);
        const double xv = (double)x[i];
        fl->dc += a * (xv - fl->dc);
        const double y = xv - fl->dc;
        fl->env_acc += fabs(y);
        if (fl->have_prev && ((fl->prev_x < 0.0) != (y < 0.0))) {
            const double denom = fl->prev_x - y;
            const double tc = (t - 1.0) + (denom != 0.0 ? fl->prev_x / denom : 0.5);
            if (fl->have_cross) {
                const double h = tc - fl->last_cross;
                if (h > 0.5) {
                    fl->f_acc += fl->rate / (2.0 * h);
                    fl->f_n++;
                }
            }
            fl->last_cross = tc;
            fl->have_cross = true;
        }
        fl->prev_x = y;
        fl->have_prev = true;
        if (++fl->acc_n == fl->decim) {
            const float f = fl->f_n ? (float)(fl->f_acc / (double)fl->f_n) : fl->last_f;
            fl->last_f = f;
            fl_append(fl, f);
            // Envelope point (same index as the trace point).
            if (fl->trace_len > fl->env_cap) {
                size_t cap = fl->trace_cap > fl->trace_len ? fl->trace_cap : fl->trace_len * 2;
                float *e = (float *)realloc(fl->env, cap * sizeof(float));
                if (e) { fl->env = e; fl->env_cap = cap; }
            }
            if (fl->env && fl->trace_len <= fl->env_cap)
                fl->env[fl->trace_len - 1] = (float)(fl->env_acc / (double)fl->decim);
            fl->env_acc = 0.0;
            fl->f_acc = 0.0;
            fl->f_n = 0;
            fl->acc_n = 0;
        }
    }
    fl->pushed += n;
}

static int fl_cmp_float(const void *a, const void *b) {
    const float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}

typedef struct { size_t start, len; } fl_run_t;

static size_t fl_find(gui_field_locate_t *fl, int lines, gui_field_mark_t *marks, size_t max);

// Consecutive field starts one field period apart (within 1%): how well a
// candidate's marks describe a real field sequence.
static int fl_score(const gui_field_locate_t *fl, int lines, const gui_field_mark_t *m, size_t n) {
    const double field = fl->rate / (lines == 525 ? 60000.0 / 1001.0 : 50.0);
    int score = 0;
    for (size_t i = 1; i < n; i++) {
        const double d = (double)(m[i].pos - m[i - 1].pos);
        if (fabs(d - field) < 0.01 * field) score += (m[i].field != 0) ? 3 : 2;
    }
    return score + (n > 0 ? 1 : 0);
}

// Head switches (FM): see gui_field_locate.h. Envelope at 1 us, step =
// |mean(6 us after) - mean(6 us before)| / level; fold over each system's
// frame; accept the system whose strongest phase has a second, strong
// phase half a frame (+-0.15 ms) away. Then every switch in the run is the
// local step peak (+-0.15 ms: wider caught picture steps, measured) at
// those two phases.
static void fl_head_switches(gui_field_locate_t *fl) {
    fl->hs_n = 0;
    fl->hs_lines = 0;
    if (!fl->env || fl->trace_len < 64) return;
    const int per = 4;                                  // trace points per us
    const size_t m = fl->trace_len / per;
    const double us = 1e-6 * fl->rate;                  // samples per us
    // Folding needs repetition: a system is only eligible when the run holds
    // 1.5 of its frames (a single partial pass let the PAL fold win on a
    // 1-frame NTSC window by chance - measured: the shared system flipped to
    // 625 and the Spectro lattice oscillated 103 lines).
    if ((double)m < 50000.0) return;
    float *e = (float *)malloc(m * sizeof(float)), *st = (float *)calloc(m, sizeof(float));
    if (!e || !st) { free(e); free(st); return; }
    for (size_t i = 0; i < m; i++) {
        double s = 0.0;
        for (int k = 0; k < per; k++) s += fl->env[i * per + k];
        e[i] = (float)(s / per);
    }
    const int w = 6;
    for (size_t i = w; i + w < m; i++) {
        double a = 0.0, b = 0.0;
        for (int k = 0; k < w; k++) { a += e[i - 1 - k]; b += e[i + k]; }
        a /= w; b /= w;
        st[i] = (float)(fabs(b - a) / (0.5 * (a + b) + 1e-9));
    }
    double best_score = 0.0;
    int best_lines = 0;
    double best_ph[2] = {0, 0}, best_frame = 0;
    for (int sys = 0; sys < 2; sys++) {
        const int lines = sys ? 525 : 625;
        const double frame_us = lines == 525 ? 1e6 * 1001.0 / 30000.0 : 1e6 / 25.0;
        const size_t P = (size_t)floor(frame_us + 0.5);
        if ((double)m < frame_us * 1.5) continue;
        double *acc = (double *)calloc(P, sizeof(double));
        int *cnt = (int *)calloc(P, sizeof(int));
        if (!acc || !cnt) { free(acc); free(cnt); continue; }
        for (size_t i = w; i + w < m; i++) {
            size_t ph = (size_t)fmod((double)i, frame_us);
            if (ph >= P) ph = P - 1;
            acc[ph] += st[i];
            cnt[ph]++;
        }
        double mean = 0.0;
        for (size_t i = 0; i < P; i++) { acc[i] = cnt[i] ? acc[i] / cnt[i] : 0.0; mean += acc[i]; }
        mean /= (double)P;
        size_t b1 = 0;
        for (size_t i = 0; i < P; i++) if (acc[i] > acc[b1]) b1 = i;
        // The other head: half a frame away (+-1 ms search), must land within 0.15 ms.
        const double want = fmod((double)b1 + frame_us * 0.5, frame_us);
        size_t b2 = (size_t)want % P;
        for (long d = -1000; d <= 1000; d++) {
            const size_t j = (size_t)(((long)want + d + (long)P) % (long)P);
            if (acc[j] > acc[b2]) b2 = j;
        }
        double sep = fabs((double)b2 - want);
        if (sep > frame_us * 0.5) sep = frame_us - sep;
        const double r1 = mean > 0 ? acc[b1] / mean : 0, r2 = mean > 0 ? acc[b2] / mean : 0;
        const double score = (sep < 150.0 && r1 >= 4.0 && r2 >= 3.0) ? r1 + r2 : 0.0;
        if (score > best_score) {
            best_score = score;
            best_lines = lines;
            best_ph[0] = (double)b1;
            best_ph[1] = (double)b2;
            best_frame = frame_us;
        }
        free(acc);
        free(cnt);
    }
    if (best_lines) {
        fl->hs_lines = best_lines;
        // Each occurrence: the local step peak within +-0.5 ms of the phase.
        for (double f0 = 0.0; f0 < (double)m && fl->hs_n < GUI_FIELD_LOCATE_MAX_HS; f0 += best_frame) {
            for (int h = 0; h < 2 && fl->hs_n < GUI_FIELD_LOCATE_MAX_HS; h++) {
                const double c = f0 + best_ph[h];
                if (c - 150.0 < (double)w || c + 150.0 >= (double)(m - w)) continue;
                size_t pk = (size_t)c;
                for (size_t i = (size_t)(c - 150.0); i <= (size_t)(c + 150.0); i++) if (st[i] > st[pk]) pk = i;
                fl->hs_pos[fl->hs_n] = fl->start + (uint64_t)((double)pk * us + 0.5);
                fl->hs_head[fl->hs_n] = h;
                fl->hs_n++;
            }
        }
        // In order of position.
        for (size_t i = 1; i < fl->hs_n; i++) {
            uint64_t p = fl->hs_pos[i];
            int hh = fl->hs_head[i];
            size_t j = i;
            while (j > 0 && fl->hs_pos[j - 1] > p) { fl->hs_pos[j] = fl->hs_pos[j - 1]; fl->hs_head[j] = fl->hs_head[j - 1]; j--; }
            fl->hs_pos[j] = p;
            fl->hs_head[j] = hh;
        }
    }
    free(e);
    free(st);
}

// The marks with the system measured from the train spacing when asked.
// The system: MEASURED when the run allows - the FM head switches, else the
// spacing of two or more V-sync trains - and the caller's lines only a
// hint for a run too short to measure (a 1-field window: one train, no
// head-switch pair). *lines_out is 0 when neither measured nor hinted
// (harrypm 2026-11-19: at a 1-field span the unmeasured default 625 was
// reported as found, the Spectro adopted it, re-requested a PAL-length
// window, measured 525, and flipped back and forth).
static size_t fl_find_system(gui_field_locate_t *fl, gui_field_mark_t *marks, size_t max, int *lines_out,
                             bool *measured_out) {
    const int hint = fl->auto_lines ? 0 : fl->lines_per_frame;
    int lines = fl->hs_lines ? fl->hs_lines : (hint ? hint : 625);
    bool measured = fl->hs_lines != 0;
    size_t n = fl_find(fl, lines, marks, max);
    if (!fl->hs_lines && n >= 2) {
        measured = true;
        // Median spacing of consecutive starts -> field rate -> system.
        double d[64];
        size_t k = 0;
        for (size_t i = 1; i < n && k < 64; i++) d[k++] = (double)(marks[i].pos - marks[i - 1].pos);
        for (size_t i = 1; i < k; i++) {
            double v = d[i];
            size_t j = i;
            while (j > 0 && d[j - 1] > v) { d[j] = d[j - 1]; j--; }
            d[j] = v;
        }
        // The spacing is a whole number of fields: one, or more when a head
        // reads nothing (a clogged head leaves one field start per frame).
        // The system is the one whose field period divides it best.
        const double period_s = d[k / 2] / fl->rate;
        double misfit[2];
        for (int sys = 0; sys < 2; sys++) {
            const double fields = period_s * (sys ? 60000.0 / 1001.0 : 50.0);
            const double whole = floor(fields + 0.5) < 1.0 ? 1.0 : floor(fields + 0.5);
            misfit[sys] = fabs(fields - whole) / whole;
        }
        const int by_spacing = misfit[1] < misfit[0] ? 525 : 625;
        if (by_spacing != lines) {
            lines = by_spacing;
            n = fl_find(fl, lines, marks, max);
        }
    }
    *lines_out = measured ? lines : hint;
    if (measured_out) *measured_out = measured;
    return n;
}

size_t gui_field_locate_finish(gui_field_locate_t *fl, gui_field_mark_t *marks, size_t max) {
    if (!fl || !marks || max == 0) return 0;
    fl->found_mode = 0;
    fl->found_lines = 0;
    fl->found_measured = false;
    if (max > 64) max = 64;
    if (fl->mode == GUI_FIELD_LOCATE_FM) fl_head_switches(fl);
    if (fl->hs_lines) { fl->found_lines = fl->hs_lines; fl->found_measured = true; }
    int lines = fl->lines_per_frame;
    bool meas = false;
    size_t n = fl_find_system(fl, marks, max, &lines, &meas);
    int score = fl_score(fl, lines, marks, n);
    fl->found_mode = n ? fl->mode : 0;
    fl->found_lines = lines;
    fl->found_measured = meas;
    if (fl->auto_mode && fl->alt) {
        gui_field_mark_t m2[64];
        int lines2 = lines;
        bool meas2 = false;
        const size_t n2 = fl_find_system(fl->alt, m2, max, &lines2, &meas2);
        const int score2 = fl_score(fl->alt, lines2, m2, n2);
        if (score2 > score) {
            memcpy(marks, m2, n2 * sizeof(m2[0]));
            n = n2;
            fl->found_mode = n2 ? GUI_FIELD_LOCATE_CVBS : 0;
            fl->found_lines = lines2;
            fl->found_measured = meas2;
        }
    }
    return n;
}

// Field starts by pattern match on the sliced trace.
//
// Real tape RF is not the generator's: dropouts and switching transients put
// the extremes of the demodulated frequency far outside sync tip and peak
// white (several percent of a noisy run lie below the sync tip), and noise
// breaks a broad pulse into several shorter low runs. So:
//   - the slice level is found from the signal's own line structure: the
//     level at which the most H-sync-length low pulses follow each other one
//     line apart;
//   - a field start is where the low time matches the whole vertical-sync
//     train - low in every broad pulse, high in every serration and in the
//     line before and after it - rather than a count of clean pulses. The
//     match places the train; the leading edge of its first pulse, when one
//     is found there, gives the exact start.
static size_t fl_find(gui_field_locate_t *fl, int lines, gui_field_mark_t *marks, size_t max) {
    if (!fl || !fl->trace || fl->trace_len < 64 || !marks || max == 0) return 0;
    const size_t n = fl->trace_len;
    // Centred 1 us moving average (no delay on the edges).
    float *sm = (float *)malloc(n * sizeof(float));
    if (!sm) return 0;
    for (size_t i = 0; i < n; i++) {
        const size_t a = i >= 2 ? i - 2 : 0, b = i + 1 < n ? i + 1 : n - 1;
        double sum = 0.0;
        for (size_t j = a; j <= b; j++) sum += fl->trace[j];
        sm[i] = (float)(sum / (double)(b - a + 1));
    }
    // Line length in trace points.
    const double field_rate = lines == 525 ? 60000.0 / 1001.0 : 50.0;
    const double pts_per_us = fl->rate / (double)fl->decim * 1.0e-6;
    const double line_pts = 2.0 / ((double)lines * field_rate) * fl->rate / (double)fl->decim;
    const double hs_min = 0.055 * line_pts, hs_max = 0.11 * line_pts;   // 3.5 .. 7 us H syncs

    // Slice level. Candidates run from the 1 % point to the median; each is
    // scored by its H-sync-length low runs that start one line (+-2 %) after
    // the previous one. Between sync tip and blanking nearly every line
    // scores; lower, noise shreds the pulses; higher, porch and picture merge
    // into them. The level is the middle of the lowest stretch of candidates
    // within 80 % of the best. Measured on the middle 60 ms of a long run
    // (the levels of a run do not move, and 32 passes over a 25-frame
    // window would cost more than the search itself).
    const size_t level_len = (double)n > 60000.0 * pts_per_us ? (size_t)(60000.0 * pts_per_us) : n;
    const size_t level_from = (n - level_len) / 2, level_to = level_from + level_len;
    size_t ns = n / 8 + 1;
    float *q = (float *)malloc(ns * sizeof(float));
    if (!q) { free(sm); return 0; }
    size_t k = 0;
    for (size_t i = level_from; i < level_to && k < ns; i += 8) q[k++] = sm[i];
    qsort(q, k, sizeof(float), fl_cmp_float);
    const float q_low = q[(size_t)(0.01 * (double)(k - 1))];
    const float q_mid = q[(size_t)(0.50 * (double)(k - 1))];
    free(q);
    if (!(q_mid > q_low)) { free(sm); return 0; }
    enum { FL_LEVELS = 32 };
    int level_score[FL_LEVELS];
    int best_level_score = 0;
    for (int level = 0; level < FL_LEVELS; level++) {
        const float candidate = q_low + ((float)level + 0.5f) / (float)FL_LEVELS * (q_mid - q_low);
        int score = 0;
        double previous = -1.0e30;
        for (size_t i = level_from; i < level_to;) {
            if (sm[i] >= candidate) { i++; continue; }
            const size_t s0 = i;
            while (i < level_to && sm[i] < candidate) i++;
            const double len = (double)(i - s0);
            if (len < hs_min || len > hs_max) continue;
            if (fabs(((double)s0 - previous) - line_pts) < 0.02 * line_pts) score++;
            previous = (double)s0;
        }
        level_score[level] = score;
        if (score > best_level_score) best_level_score = score;
    }
    // A run with picture has an H sync on most lines; a handful is noise.
    if ((double)best_level_score < 0.2 * (double)level_len / line_pts) { free(sm); return 0; }
    int level_first = 0;
    while (level_first < FL_LEVELS && (double)level_score[level_first] < 0.8 * (double)best_level_score) level_first++;
    int level_last = level_first;
    while (level_last + 1 < FL_LEVELS && (double)level_score[level_last + 1] >= 0.8 * (double)best_level_score) level_last++;
    const float thr = q_low + (0.5f * (float)(level_first + level_last) + 0.5f) / (float)FL_LEVELS * (q_mid - q_low);

    // Low time before each point, and the low runs of at least H-sync length
    // (3.5 us): regular H syncs for the parity, long ones for the pulse edge.
    uint32_t *low = (uint32_t *)malloc((n + 1) * sizeof(uint32_t));
    size_t cap = 4096, nr = 0;
    fl_run_t *runs = (fl_run_t *)malloc(cap * sizeof(fl_run_t));
    if (!low || !runs) { free(sm); free(low); free(runs); return 0; }
    low[0] = 0;
    for (size_t i = 0; i < n;) {
        if (sm[i] >= thr) { low[i + 1] = low[i]; i++; continue; }
        const size_t s0 = i;
        while (i < n && sm[i] < thr) { low[i + 1] = low[i] + 1u; i++; }
        if ((double)(i - s0) >= hs_min) {
            if (nr == cap) {
                fl_run_t *grown = (fl_run_t *)realloc(runs, cap * 2 * sizeof(fl_run_t));
                if (!grown) break;
                runs = grown;
                cap *= 2;
            }
            runs[nr].start = s0;
            runs[nr].len = i - s0;
            nr++;
        }
    }
    free(sm);

    // The train: 5 (625) / 6 (525) broad pulses, one every half line, each
    // low for all but the 4.7 us serration.
    const int broads = lines == 525 ? 6 : 5;
    const double half = 0.5 * line_pts;
    const double serration = 4.7 * pts_per_us;
    const double broad = half - serration;
    const double span = (double)broads * half;
    const double guard = line_pts;
    const double ideal = (double)broads * broad;
    size_t nm = 0;
    if (broad > 4.0 && (double)n > span + 2.0 * guard + 2.0) {
        const size_t t_first = (size_t)ceil(guard);
        const size_t t_end = n - (size_t)ceil(span + guard) - 1;
#define FL_LOW(a, b) ((double)(low[(size_t)((b) + 0.5)] - low[(size_t)((a) + 0.5)]))
#define FL_TRAIN_SCORE(out, t0) do { \
            double s_ = 0.0; \
            for (int p_ = 0; p_ < broads; p_++) { \
                const double a_ = (double)(t0) + (double)p_ * half; \
                s_ += FL_LOW(a_, a_ + broad) - FL_LOW(a_ + broad, a_ + half); \
            } \
            s_ -= FL_LOW((double)(t0) - guard, (double)(t0)); \
            s_ -= FL_LOW((double)(t0) + span, (double)(t0) + span + guard); \
            (out) = s_ / ideal; \
        } while (0)
        size_t t = t_first;
        while (t < t_end && nm < max) {
            double score;
            FL_TRAIN_SCORE(score, t);
            if (score < 0.5) { t++; continue; }
            // The best alignment over the next train length: a match half a
            // line early still covers four of the broad pulses and scores
            // above the threshold first, and the true start must be in reach.
            // Sliced pulses are a little shorter than nominal, so the best
            // score holds over a few points: take the middle of them.
            size_t best = t, best_last = t;
            double best_score = score;
            const size_t reach = (size_t)(span + guard);
            const size_t stop = t + reach < t_end ? t + reach : t_end;
            for (size_t u = t + 1; u < stop; u++) {
                FL_TRAIN_SCORE(score, u);
                if (score > best_score + 1e-9) { best_score = score; best = best_last = u; }
                else if (score > best_score - 1e-9) best_last = u;
            }
            double train = 0.5 * ((double)best + (double)best_last);
            // The exact start: the leading edge of a long low run within a
            // serration of the match (the first broad pulse, or what noise
            // left of its beginning).
            double edge_distance = serration;
            const double matched = train;
            for (size_t e = 0; e < nr; e++) {
                const double d = (double)runs[e].start - matched;
                if (d < -serration) continue;
                if (d > serration) break;
                if ((double)runs[e].len >= 0.25 * broad && fabs(d) <= edge_distance) {
                    edge_distance = fabs(d);
                    train = (double)runs[e].start;
                }
            }
            // Parity: regular H syncs vote - on the line grid of the train's
            // start = field 1, half a line off = field 2. Only syncs that
            // share the train's timing may vote: the 12 lines after the
            // vertical interval and the two lines just before it. Further
            // back lies the head switch on a tape, and the lines before it
            // come from the other head, shifted by any fraction of a line
            // (measured: 0.27 line, 7 lines before the train). Dark picture
            // and noise add sync-length pulses at any phase, so a pulse
            // votes only within a tenth of a line of either grid.
            int on_grid = 0, off_grid = 0;
            const double clear_after = span + (double)broads * half;   // broads + post-equalising
            for (size_t h = 0; h < nr; h++) {
                const double d = (double)runs[h].start - train;
                if (d < -4.6 * line_pts) continue;
                if (d > clear_after + 12.0 * line_pts) break;
                if (d > -2.9 * line_pts && d < clear_after) continue;
                if ((double)runs[h].len > hs_max) continue;
                double ph = fmod(d / line_pts, 1.0);
                if (ph < 0.0) ph += 1.0;
                if (fabs(ph - 0.5) < 0.1) off_grid++;
                else if (ph < 0.1 || ph > 0.9) on_grid++;
            }
            const int parity = on_grid > off_grid ? 1 : off_grid > on_grid ? 2 : 0;
            const double b = train - (lines == 525 ? 3.0 * line_pts : 0.0);
            if (b >= 0.0) {
                marks[nm].pos = fl->start + (uint64_t)(b * (double)fl->decim + 0.5);
                marks[nm].field = parity;
                nm++;
            }
            // The next train is most of a field away.
            t = best_last + (size_t)(20.0 * line_pts);
        }
#undef FL_TRAIN_SCORE
#undef FL_LOW
    }
    free(low);
    free(runs);

    // A dropout inside a vertical interval can leave a match half a line off.
    // Drop a start that is off the field grid both its neighbours agree on:
    // a missing mark is filled from the lattice, a wrong one misleads.
    if (nm >= 3) {
        const double field = line_pts * (double)lines * 0.5 * (double)fl->decim;   // samples
        const double tolerance = 0.25 * line_pts * (double)fl->decim;
        size_t kept = 0;
        for (size_t i = 0; i < nm; i++) {
            const size_t p = i == 0 ? 1 : i - 1;
            const size_t n2 = i == 0 ? 2 : (i + 1 < nm ? i + 1 : i - 2);
            double off[3];
            const uint64_t pair[3][2] = {{marks[p].pos, marks[n2].pos}, {marks[i].pos, marks[p].pos},
                                         {marks[i].pos, marks[n2].pos}};
            for (int c = 0; c < 3; c++) {
                const double d = fabs((double)pair[c][0] - (double)pair[c][1]);
                const double whole = floor(d / field + 0.5) < 1.0 ? 1.0 : floor(d / field + 0.5);
                off[c] = fabs(d - whole * field);
            }
            if (off[0] <= tolerance && off[1] > tolerance && off[2] > tolerance) continue;
            marks[kept++] = marks[i];
        }
        nm = kept;
    }
    return nm;
}

void gui_field_locate_free(gui_field_locate_t *fl) {
    if (!fl) return;
    free(fl->trace);
    fl->trace = NULL;
    fl->trace_cap = fl->trace_len = 0;
    free(fl->env);
    fl->env = NULL;
    fl->env_cap = 0;
    if (fl->alt) {
        gui_field_locate_free(fl->alt);
        free(fl->alt);
        fl->alt = NULL;
    }
}
