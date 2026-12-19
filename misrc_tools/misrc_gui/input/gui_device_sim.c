/*
 * MISRC GUI - simulated capture devices (--simulate-device), see gui_device_sim.h.
 *
 * Magewell: an implementation of the mwadc C API (third_party/mwadc/ffi/include/mwadc.h)
 * that generates frames and line-in audio in software, plus the Win32 calls gui_mwadc.c
 * makes, for non-Windows builds. The real backend code runs on top of it: settings to
 * config keys, arming, the hsdaoh packing into BUF_CAPTURE_RF, the RF-locked line-in,
 * live level updates, frame-loss reporting.
 *
 * What the simulated card does, so a capture looks like one:
 *  - list / open / arm / start / stop / restore with the real call order and rules (a live
 *    re-arm may change only the front end; re-locking takes ~1.5 s, opening ~0.3 s);
 *  - stream geometry, field layout and formats as mwadc reports them (Y16, RG10, RGB24);
 *  - frames paced in real time at most, and never lost: the frame thread waits while MISRC's
 *    pipeline is behind (gui_sim_pacer_t, gui_simulated.h) and the time base slips instead;
 *    only +drops loses frames (one about every 10 s, reported as gap_frames like the card);
 *  - each ADC sees two tones plus noise; the analog gain, input offset, centre and CP gain
 *    act on it with the formulas in gui_mwadc.h, so the level controls move the trace;
 *  - line-in: 1 kHz left / 440 Hz right, RF-locked positions, never ahead of the RF.
 */

#include "gui_device_sim.h"
#include "gui_simulated.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <time.h>

#if defined(ENABLE_MWADC) && !defined(_WIN32)
#define GUI_DEVICE_SIM_MWADC 1
#endif
#if defined(__linux__) && !defined(__ANDROID__)
#define GUI_DEVICE_SIM_CXADC 1
#endif

// CXADC: implemented at the end of this file (Linux only).
static int s_cx_count;
static bool sim_cxadc_add(char *mods, char *err, size_t err_len);

// Stand-ins and clockgen audio (all platforms; the clockgen audio is consulted by
// the Linux ALSA code only, so the clockgen kinds are Linux-only).
#define SIM_STANDIN_MAX 8
static gui_sim_standin_t s_standins[SIM_STANDIN_MAX];
static int s_standin_count;
static bool s_clockgen[GUI_SIM_CLOCKGEN_COUNT];

static bool standin_add(gui_sim_standin_t k, char *err, size_t err_len) {
    for (int i = 0; i < s_standin_count; i++)
        if (s_standins[i] == k) return true; // one of each
    if (s_standin_count >= SIM_STANDIN_MAX) {
        snprintf(err, err_len, "too many simulated devices");
        return false;
    }
    s_standins[s_standin_count++] = k;
    return true;
}

int gui_device_sim_standins(gui_sim_standin_t *out, int max) {
    int n = 0;
    for (int i = 0; i < s_standin_count && n < max; i++) out[n++] = s_standins[i];
    return n;
}

bool gui_device_sim_clockgen_present(gui_sim_clockgen_t kind) {
    return kind >= 0 && kind < GUI_SIM_CLOCKGEN_COUNT && s_clockgen[kind];
}

// The stand-in and clockgen kinds; *handled false when kind is not one of them.
static bool sim_standin_kind(const char *kind, char *mods, char *err, size_t err_len, bool *handled) {
    static const struct { const char *name; int standin; int clockgen; } k[] = {
        { "misrc", GUI_SIM_STANDIN_MISRC, -1 },  { "hsdaoh", GUI_SIM_STANDIN_MISRC, -1 },
        { "fx3", GUI_SIM_STANDIN_FX3, -1 },      { "ddd", GUI_SIM_STANDIN_DDD, -1 },
        { "rtlsdr", GUI_SIM_STANDIN_RTLSDR, -1 },
        { "misrc-clockgen", GUI_SIM_STANDIN_MISRC, GUI_SIM_CLOCKGEN_MISRC },
        { "ddd-clockgen", GUI_SIM_STANDIN_DDD, GUI_SIM_CLOCKGEN_DDD },
        { "cxadc-clockgen", -1, GUI_SIM_CLOCKGEN_CXADC },
    };
    *handled = false;
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        if (strcmp(kind, k[i].name) != 0) continue;
        *handled = true;
#if !defined(__linux__) || defined(__ANDROID__)
        if (k[i].clockgen >= 0) {
            snprintf(err, err_len, "--simulate-device %s: the clockgen audio simulation is built into "
                     "Linux desktop builds only", kind);
            return false;
        }
#endif
#if !defined(ENABLE_FX3)
        if (k[i].standin == GUI_SIM_STANDIN_FX3) {
            snprintf(err, err_len, "--simulate-device fx3: this build has no FX3ADC support");
            return false;
        }
#endif
#if !defined(ENABLE_DDD)
        if (k[i].standin == GUI_SIM_STANDIN_DDD) {
            snprintf(err, err_len, "--simulate-device %s: this build has no DdD support", kind);
            return false;
        }
#endif
#if !defined(ENABLE_RTLSDR)
        if (k[i].standin == GUI_SIM_STANDIN_RTLSDR) {
            snprintf(err, err_len, "--simulate-device rtlsdr: this build has no RTL-SDR support");
            return false;
        }
#endif
        if (k[i].clockgen == GUI_SIM_CLOCKGEN_CXADC) {
            // two cards (the CXADC Clockgen entry needs both), each with the modifiers
            char m2[96];
            snprintf(m2, sizeof(m2), "%s", mods ? mods : "");
            while (s_cx_count < 2) {
                char m[96];
                snprintf(m, sizeof(m), "%s", m2);
                if (!sim_cxadc_add(m[0] ? m : NULL, err, err_len)) return false;
            }
        } else if (mods && *mods) {
            snprintf(err, err_len, "--simulate-device %s takes no modifiers (the tape and system follow "
                     "--gen-system / --gen-format)", kind);
            return false;
        }
        if (k[i].standin >= 0 && !standin_add((gui_sim_standin_t)k[i].standin, err, err_len)) return false;
        if (k[i].clockgen >= 0) s_clockgen[k[i].clockgen] = true;
        if (err_len) err[0] = 0;
        return true;
    }
    return false;
}

// Clockgen audio stream ------------------------------------------------------

// Locked to the synthetic RF (gui_simulated_rf_clock), as a clockgen's audio shares the ADC
// clock: frames come due as RF samples are produced, so the audio follows the RF when the
// lossless pacing slows it, and a reader that falls behind gets the whole backlog later.
struct gui_sim_audio {
    unsigned rate, channels, bytes;
    uint32_t epoch, rf_rate;        // RF clock the positions below refer to
    uint64_t rf_base, due_base;     // RF sample and audio frame of the lock point
    uint64_t delivered;
    double ph_l, ph_r, ph_hs, fields;
};
static double s_audio_fields = 59.94;
// The open stream's delivered position on the RF clock (gui_device_sim_audio_lag_ms).
static atomic_bool s_audio_open;
static atomic_bool s_audio_reading; // the reader has taken frames (a backend may open the card
                                    // well before its read loop starts, e.g. after a sync-start)
static atomic_uint_fast32_t s_audio_epoch;
static atomic_uint_fast64_t s_audio_rf_pos;

void gui_device_sim_audio_set_field_rate(double fields_per_s) {
    if (fields_per_s > 1.0) s_audio_fields = fields_per_s;
}

// Audio frames due by now: nothing before an RF clock runs; a new RF stream (epoch) locks
// its sample 0 to the frames delivered so far.
static uint64_t audio_due(gui_sim_audio_t *a) {
    uint32_t rf_rate, epoch;
    uint64_t rf;
    gui_simulated_rf_clock(&rf_rate, &rf, &epoch);
    if (!rf_rate) return a->delivered;
    if (epoch != a->epoch) {
        a->epoch = epoch;
        a->rf_base = 0;
        a->due_base = a->delivered;
    }
    a->rf_rate = rf_rate;
    if (rf < a->rf_base) return a->delivered;
    return a->due_base + (uint64_t)((double)(rf - a->rf_base) * a->rate / rf_rate);
}

unsigned gui_device_sim_audio_lag_ms(void) {
    if (!atomic_load(&s_audio_open) || !atomic_load(&s_audio_reading)) return 0;
    uint32_t rf_rate, epoch;
    uint64_t rf;
    gui_simulated_rf_clock(&rf_rate, &rf, &epoch);
    if (!rf_rate || epoch != (uint32_t)atomic_load(&s_audio_epoch)) return 0;
    const uint64_t pos = atomic_load(&s_audio_rf_pos);
    return rf > pos ? (unsigned)((rf - pos) * 1000u / rf_rate) : 0;
}

gui_sim_audio_t *gui_device_sim_audio_open(gui_sim_clockgen_t kind, unsigned rate_hz,
                                           unsigned channels, unsigned sample_bytes) {
    if (!gui_device_sim_clockgen_present(kind) || rate_hz == 0 || channels == 0 ||
        sample_bytes < 2 || sample_bytes > 4)
        return NULL;
    gui_sim_audio_t *a = calloc(1, sizeof(*a));
    if (!a) return NULL;
    a->rate = rate_hz;
    a->channels = channels;
    a->bytes = sample_bytes;
    a->fields = s_audio_fields;
    // Lock to the RF stream running now, if any: audio starts at its current sample.
    uint32_t rf_rate;
    gui_simulated_rf_clock(&rf_rate, &a->rf_base, &a->epoch);
    a->rf_rate = rf_rate;
    atomic_store(&s_audio_epoch, a->epoch);
    atomic_store(&s_audio_rf_pos, a->rf_base);
    atomic_store(&s_audio_reading, false);
    atomic_store(&s_audio_open, true);
    return a;
}

long gui_device_sim_audio_read(gui_sim_audio_t *a, void *buf, unsigned long max_frames) {
    if (!a || !buf) return -1;
    const uint64_t due = audio_due(a);
    if (due <= a->delivered) return 0;
    unsigned long n = (unsigned long)(due - a->delivered);
    if (n > max_frames) n = max_frames;
    const double two_pi = 6.283185307179586, amp = 0.25; // -12 dBFS
    uint8_t *p = buf;
    for (unsigned long f = 0; f < n; f++) {
        a->ph_l += two_pi * 1000.0 / a->rate;
        a->ph_r += two_pi * 440.0 / a->rate;
        a->ph_hs += a->fields / 2.0 / a->rate; // one cycle per two fields
        if (a->ph_l > two_pi) a->ph_l -= two_pi;
        if (a->ph_r > two_pi) a->ph_r -= two_pi;
        if (a->ph_hs >= 1.0) a->ph_hs -= 1.0;
        for (unsigned c = 0; c < a->channels; c++) {
            double v = c == 0 ? amp * sin(a->ph_l) : c == 1 ? amp * sin(a->ph_r)
                     : c == 2 ? (a->ph_hs < 0.5 ? 0.5 : -0.5) : 0.0;
            int32_t s32 = (int32_t)lrint(v * 2147483647.0);
            if (a->bytes == 4) {
                memcpy(p, &s32, 4); // little-endian hosts
            } else if (a->bytes == 3) {
                int32_t s24 = s32 >> 8;
                p[0] = (uint8_t)(s24 & 0xFF);
                p[1] = (uint8_t)((s24 >> 8) & 0xFF);
                p[2] = (uint8_t)((s24 >> 16) & 0xFF);
            } else {
                int16_t s16 = (int16_t)(s32 >> 16);
                memcpy(p, &s16, 2);
            }
            p += a->bytes;
        }
    }
    a->delivered += n;
    if (a->rf_rate) {
        atomic_store(&s_audio_rf_pos, a->rf_base + (uint64_t)((double)(a->delivered - a->due_base) *
                                                              a->rf_rate / a->rate));
        atomic_store(&s_audio_epoch, a->epoch);
        atomic_store(&s_audio_reading, true);
    }
    return (long)n;
}

void gui_device_sim_audio_close(gui_sim_audio_t *a) {
    if (a) atomic_store(&s_audio_open, false);
    free(a);
}
static void sim_cxadc_start(void);

void gui_device_sim_start(void) {
    sim_cxadc_start();
}

//-----------------------------------------------------------------------------
// Device list (all platforms)
//-----------------------------------------------------------------------------

typedef enum {
    SIM_MW_HDMI,
    SIM_MW_DVI,
    SIM_MW_AIO,
    SIM_MW_DUAL_DVI,
    SIM_MW_NOSDK,
} sim_mw_kind_t;

typedef struct {
    sim_mw_kind_t kind;
    bool drops;
    bool armfail;
    int board; // rotary switch
} sim_mw_card_t;

#define SIM_MW_MAX 8
static sim_mw_card_t s_mw_cards[SIM_MW_MAX];
static int s_mw_count;
static bool s_mw_nosdk; // a magewell-nosdk card: the SDK runtime is "missing" for all of them

static const struct {
    const char *name;
    sim_mw_kind_t kind;
} s_kinds[] = {
    { "magewell", SIM_MW_HDMI },
    { "magewell-hdmi", SIM_MW_HDMI },
    { "magewell-dvi", SIM_MW_DVI },
    { "magewell-aio", SIM_MW_AIO },
    { "magewell-dual-dvi", SIM_MW_DUAL_DVI },
    { "magewell-nosdk", SIM_MW_NOSDK },
};

const char *gui_device_sim_kinds_help(void) {
    return "  magewell, magewell-hdmi  Magewell Pro Capture HDMI (component/CVBS/S-video, line-in)\n"
           "  magewell-dvi             Pro Capture DVI (VGA jacks, line-in)\n"
           "  magewell-aio             Pro Capture AIO (every jack, line-in)\n"
           "  magewell-dual-dvi        Pro Capture Dual DVI (two channels, no line-in)\n"
           "  magewell-nosdk           card present, Magewell runtime not installed\n"
           "  modifiers: +drops (a lost frame about every 10 s), +armfail (arming fails)\n"
           "  cxadc                    CX2388x card on /dev/cxadcN carrying Test Gen tape RF (Linux)\n"
           "  cxadc modifiers: +pal|+ntsc, +vhs|+svhs|+betamax|+video8|+hi8, +40m (40 MHz\n"
           "                   crystal mod); default NTSC VHS on a stock 28.6 MHz crystal\n"
           "  cxadc-clockgen           two cxadc cards + CXADC ADC ClockGen audio (Linux; cxadc modifiers)\n"
           "  misrc, hsdaoh            MISRC on hsdaoh, Mode MISRC / HSDAOH (stand-in)\n"
           "  misrc-clockgen           misrc + MISRC Clockgen audio (Linux)\n"
           "  fx3                      FX3ADC (stand-in)\n"
           "  ddd                      Domesday Duplicator (stand-in)\n"
           "  ddd-clockgen             ddd + Clockgen Lite audio (Linux)\n"
           "  rtlsdr                   RTL-SDR, an FM station at the tuned frequency (stand-in)\n"
           "  stand-ins feed Test Gen tape RF (--gen-system / --gen-format), not the USB backend\n";
}

bool gui_device_sim_any(void) {
    return s_mw_count > 0 || s_cx_count > 0 || s_standin_count > 0;
}

bool gui_device_sim_add(const char *spec, char *err, size_t err_len) {
    char buf[96];
    if (!spec || !*spec || strlen(spec) >= sizeof(buf)) {
        snprintf(err, err_len, "--simulate-device needs a kind:\n%s", gui_device_sim_kinds_help());
        return false;
    }
    snprintf(buf, sizeof(buf), "%s", spec);
    for (char *p = buf; *p; p++)
        if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    char *mods = strchr(buf, '+');
    if (mods) *mods++ = 0;
    if (strcmp(buf, "cxadc") == 0) return sim_cxadc_add(mods, err, err_len);
    bool standin_handled = false;
    bool standin_ok = sim_standin_kind(buf, mods, err, err_len, &standin_handled);
    if (standin_handled) return standin_ok;
    int k = -1;
    for (size_t i = 0; i < sizeof(s_kinds) / sizeof(s_kinds[0]); i++)
        if (strcmp(buf, s_kinds[i].name) == 0) k = (int)i;
    if (k < 0) {
        snprintf(err, err_len, "unknown --simulate-device kind '%s'; kinds:\n%s", buf, gui_device_sim_kinds_help());
        return false;
    }
    sim_mw_card_t card = { .kind = s_kinds[k].kind };
    while (mods && *mods) {
        char *next = strchr(mods, '+');
        if (next) *next++ = 0;
        if (strcmp(mods, "drops") == 0) card.drops = true;
        else if (strcmp(mods, "armfail") == 0) card.armfail = true;
        else {
            snprintf(err, err_len, "unknown --simulate-device modifier '+%s' (+drops, +armfail)", mods);
            return false;
        }
        mods = next;
    }
#ifndef GUI_DEVICE_SIM_MWADC
    (void)card;
    snprintf(err, err_len,
             "--simulate-device %s: the Magewell simulation is built into Linux and macOS desktop "
             "builds only (Windows loads the real mwadc_ffi.dll)", spec);
    return false;
#else
    if (s_mw_count >= SIM_MW_MAX) {
        snprintf(err, err_len, "at most %d simulated Magewell cards", SIM_MW_MAX);
        return false;
    }
    card.board = s_mw_count;
    if (card.kind == SIM_MW_NOSDK) s_mw_nosdk = true;
    s_mw_cards[s_mw_count++] = card;
    if (err_len) err[0] = 0;
    return true;
#endif
}

#ifdef GUI_DEVICE_SIM_MWADC

#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <time.h>
#include <wchar.h>

#include "../../../third_party/mwadc/ffi/include/mwadc.h"
#include "gui_mwadc.h"

//-----------------------------------------------------------------------------
// Helpers
//-----------------------------------------------------------------------------

static _Thread_local char s_err[256];
static mwadc_log_fn s_log_fn;
static void *s_log_user;
static int s_log_min = MWADC_LOG_INFO;

static int set_err(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_err, sizeof(s_err), fmt, ap);
    va_end(ap);
    return -1;
}

static void sim_log(int level, const char *fmt, ...) {
    if (level < s_log_min) return;
    char line[256] = "simulated card: ";
    const size_t n = strlen(line);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof(line) - n, fmt, ap);
    va_end(ap);
    if (s_log_fn) s_log_fn(s_log_user, level, line);
    else fprintf(stderr, "[mwadc-sim] %s\n", line);
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void sleep_ns(uint64_t ns) {
    struct timespec ts = { (time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull) };
    while (nanosleep(&ts, &ts) != 0) {}
}

static const sim_mw_card_t *card_at(int board) {
    for (int i = 0; i < s_mw_count; i++)
        if (s_mw_cards[i].board == board) return &s_mw_cards[i];
    return NULL;
}

static const char *product_of(sim_mw_kind_t k) {
    switch (k) {
    case SIM_MW_DVI: return "Pro Capture DVI";
    case SIM_MW_AIO: return "Pro Capture AIO";
    case SIM_MW_DUAL_DVI: return "Pro Capture Dual DVI";
    default: return "Pro Capture HDMI";
    }
}

static uint16_t product_id_of(sim_mw_kind_t k) {
    switch (k) {
    case SIM_MW_DVI: return 0x103;
    case SIM_MW_AIO: return 0x102;
    case SIM_MW_DUAL_DVI: return 0x107;
    default: return 0x104;
    }
}

//-----------------------------------------------------------------------------
// Configuration
//-----------------------------------------------------------------------------

static const char *const s_pins[] = { "composite", "component-y", "component-pb", "component-pr",
                                      "svideo-y", "svideo-c", "vga-g", "vga-r", "vga-b" };
#define SIM_PIN_COUNT (int)(sizeof(s_pins) / sizeof(s_pins[0]))

struct mwadc_config {
    int pin[3];          // index into s_pins + 1, 0 = off
    double rate_hz;
    int format;          // MWADC_FORMAT_*
    int lines;
    bool aa_on;
    int aa_bw;
    int afe_gain;
    int input_offset;
    double gain[3];
    double centre[3];    // ADC code at output code 512
};

static int pin_of(const char *v) {
    if (strcmp(v, "off") == 0) return 0;
    for (int i = 0; i < SIM_PIN_COUNT; i++)
        if (strcmp(v, s_pins[i]) == 0) return i + 1;
    return -1;
}

static bool parse_num(const char *v, double *out) {
    char *end;
    double d = strtod(v, &end);
    if (end == v || *end) return false;
    *out = d;
    return true;
}

static mwadc_config *sim_config_new(void) {
    mwadc_config *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->pin[0] = pin_of("component-y");
    c->pin[1] = pin_of("component-pr");
    c->pin[2] = pin_of("component-pb");
    c->rate_hz = 40e6;
    c->format = MWADC_FORMAT_RGB10;
    c->lines = 512;
    c->aa_bw = 145;
    c->afe_gain = 31;
    c->input_offset = 120;
    c->gain[0] = 1.0;
    c->gain[1] = c->gain[2] = 0.5;
    c->centre[0] = c->centre[1] = c->centre[2] = 512.0;
    return c;
}

static void sim_config_free(mwadc_config *c) {
    free(c);
}

static int sim_config_set(mwadc_config *c, const char *key, const char *v) {
    if (!c || !key || !v) return set_err("config, key or value is NULL");
    double d;
    if (strncmp(key, "adc", 3) == 0 && key[3] >= '0' && key[3] <= '2' && !key[4]) {
        int p = pin_of(v);
        if (p < 0) return set_err("unknown input '%s' for %s", v, key);
        c->pin[key[3] - '0'] = p;
    } else if (strcmp(key, "rate") == 0) {
        if (!parse_num(v, &d) || d <= 0) return set_err("bad rate '%s'", v);
        c->rate_hz = d;
    } else if (strcmp(key, "format") == 0) {
        if (strcmp(v, "y16") == 0) c->format = MWADC_FORMAT_Y16;
        else if (strcmp(v, "rgb10") == 0) c->format = MWADC_FORMAT_RGB10;
        else if (strcmp(v, "rgb24") == 0) c->format = MWADC_FORMAT_RGB24;
        else return set_err("unknown format '%s'", v);
    } else if (strcmp(key, "lines") == 0) {
        if (!parse_num(v, &d) || d < 2 || d > 2048) return set_err("lines %s must be 2..2048", v);
        c->lines = (int)d;
    } else if (strcmp(key, "aa") == 0) {
        if (strcmp(v, "on") == 0) c->aa_on = true;
        else if (strcmp(v, "off") == 0) c->aa_on = false;
        else return set_err("aa must be on or off");
    } else if (strcmp(key, "aa_bw") == 0) {
        if (!parse_num(v, &d) || d < 10 || d > 145) return set_err("aa_bw %s must be 10..145", v);
        c->aa_bw = (int)d;
    } else if (strcmp(key, "afe_gain") == 0) {
        if (!parse_num(v, &d) || d < 0 || d > 31) return set_err("afe_gain %s must be 0..31", v);
        c->afe_gain = (int)d;
    } else if (strcmp(key, "input_offset") == 0) {
        if (!parse_num(v, &d)) return set_err("bad input_offset '%s'", v);
        c->input_offset = (int)d;
    } else if (strncmp(key, "gain", 4) == 0 && key[4] >= '0' && key[4] <= '2' && !key[5]) {
        if (!parse_num(v, &d) || d < 0 || d > 3.997) return set_err("%s %s must be 0..3.996", key, v);
        c->gain[key[4] - '0'] = d;
    } else if (strncmp(key, "centre", 6) == 0 && key[6] >= '0' && key[6] <= '2' && !key[7]) {
        if (strcmp(v, "auto") == 0) d = 512.0;
        else if (!parse_num(v, &d) || d < 0 || d > 1023.75) return set_err("%s %s must be 0..1023.75 or auto", key, v);
        c->centre[key[6] - '0'] = d;
    } else {
        return set_err("unknown option '%s'", key);
    }
    return 0;
}

static const uint32_t s_aa_steps[] = { 10, 16, 27, 41, 59, 91, 145 };

// What arming `c` sets up (mwadc fill_info): geometry, field layout, front end.
static int describe(const mwadc_config *c, mwadc_stream_info *info) {
    static const struct { uint32_t lsb, bits; } y16[3] = { { 6, 10 }, { 0, 0 }, { 0, 0 } },
                                                rg10[3] = { { 10, 10 }, { 0, 10 }, { 20, 10 } },
                                                rgb24[3] = { { 8, 8 }, { 0, 8 }, { 16, 8 } };
    const double max = c->format == MWADC_FORMAT_Y16 ? 160e6 : c->format == MWADC_FORMAT_RGB24 ? 120e6 : 100e6;
    if (c->rate_hz < 12.825e6 || c->rate_hz > max)
        return set_err("%.3f MSPS is outside 12.825..%.0f MSPS for this format", c->rate_hz / 1e6, max / 1e6);
    if (!c->pin[0] && !c->pin[1] && !c->pin[2]) return set_err("every ADC is off");
    if (c->format == MWADC_FORMAT_Y16 && (!c->pin[0] || c->pin[1] || c->pin[2]))
        return set_err("y16 carries ADC0 only: set adc1 and adc2 off");
    memset(info, 0, sizeof(*info));
    uint32_t cx = 2048; // widest line within the CP's 10..110 kHz line rate
    while (cx > 64 && c->rate_hz / cx < 10e3) cx /= 2;
    const uint32_t bps = c->format == MWADC_FORMAT_Y16 ? 2 : c->format == MWADC_FORMAT_RGB24 ? 3 : 4;
    info->format = (uint32_t)c->format;
    info->bytes_per_sample = bps;
    info->cx = cx;
    info->cy = (uint32_t)c->lines;
    info->stride = (cx * bps + 3) & ~3u;
    info->frame_bytes = info->stride * info->cy;
    info->sample_rate_hz = c->rate_hz;
    uint32_t aa = s_aa_steps[6];
    for (int i = 0; i < 7; i++)
        if ((int)s_aa_steps[i] >= c->aa_bw) { aa = s_aa_steps[i]; break; }
    info->aa_mhz = aa;
    for (int adc = 0; adc < 3; adc++) {
        const uint32_t lsb = c->format == MWADC_FORMAT_Y16 ? y16[adc].lsb : c->format == MWADC_FORMAT_RGB24 ? rgb24[adc].lsb : rg10[adc].lsb;
        const uint32_t bits = c->format == MWADC_FORMAT_Y16 ? y16[adc].bits : c->format == MWADC_FORMAT_RGB24 ? rgb24[adc].bits : rg10[adc].bits;
        if (!c->pin[adc] || !bits) continue;
        mwadc_field *f = &info->field[adc];
        f->pin = (uint32_t)c->pin[adc];
        f->lsb = lsb;
        f->bits = bits;
        f->step = bits < 10 ? 1u << (10 - bits) : adc == 0 ? 1 : 2;
        f->gain = (uint16_t)lround(c->gain[adc] * 256.0);
        f->centre = (uint16_t)lround(c->centre[adc] * 4.0);
        if (c->aa_on) info->aa_enable |= 1u << adc;
    }
    return 0;
}

//-----------------------------------------------------------------------------
// Device
//-----------------------------------------------------------------------------

struct mwadc_device {
    sim_mw_card_t card;
    int channel;
    pthread_mutex_t mu;      // cfg / info / armed
    bool armed;
    mwadc_config cfg;
    mwadc_stream_info info;
    // Frame stream
    pthread_t thr;
    bool thr_live;
    atomic_bool stop_req;
    atomic_bool streaming;
    mwadc_frame_fn fn;
    void *user;
    uint32_t pool;                    // frame buffers (mwadc_start)
    atomic_uint_fast64_t rf_timeline; // RF samples of this stream, skipped frames included
    atomic_uint stream_gen;           // bumped per stream: line-in segments restart at 0
    double stream_rate_hz;
    // Line-in
    pthread_t athr;
    bool athr_live;
    atomic_bool audio_on;
    mwadc_audio_fn afn;
    void *auser;
    uint32_t aflags;
    uint64_t t_open_ns;
};

static mwadc_device *sim_open(const char *sdk, int board, int channel, int sdk_index) {
    (void)sdk;
    if (s_mw_nosdk) {
        set_err("LibMWCapture.dll not found (simulated: magewell-nosdk)");
        return NULL;
    }
    const sim_mw_card_t *card = board >= 0 ? card_at(board) : (sdk_index >= 0 ? card_at(sdk_index) : (s_mw_count == 1 ? &s_mw_cards[0] : NULL));
    if (!card || channel < 0 || channel > (card->kind == SIM_MW_DUAL_DVI ? 1 : 0)) {
        set_err("no simulated card on board %d channel %d", board, channel);
        return NULL;
    }
    mwadc_device *d = calloc(1, sizeof(*d));
    if (!d) {
        set_err("out of memory");
        return NULL;
    }
    d->card = *card;
    d->channel = channel;
    pthread_mutex_init(&d->mu, NULL);
    d->t_open_ns = now_ns();
    sleep_ns(300000000ull); // the SDK takes a moment to open a card
    sim_log(MWADC_LOG_INFO, "opened %s (board %d channel %d)", product_of(card->kind), card->board, channel);
    return d;
}

static int sim_arm(mwadc_device *d, const mwadc_config *c, mwadc_stream_info *out) {
    if (!d || !c) return set_err("device or config is NULL");
    mwadc_stream_info info;
    if (describe(c, &info) < 0) return -1;
    if (d->card.armfail) {
        sleep_ns(1000000000ull);
        return set_err("simulated arm failure: the ADV7842 did not lock (+armfail)");
    }
    pthread_mutex_lock(&d->mu);
    const bool same = d->armed && memcmp(d->cfg.pin, c->pin, sizeof(c->pin)) == 0 && d->cfg.rate_hz == c->rate_hz &&
                      d->cfg.format == c->format && d->cfg.lines == c->lines;
    if (!same && atomic_load(&d->streaming)) {
        pthread_mutex_unlock(&d->mu);
        return set_err("stop the stream before changing the clock, geometry or inputs");
    }
    pthread_mutex_unlock(&d->mu);
    if (!same) {
        sim_log(MWADC_LOG_INFO, "locking %.3f MSPS, %ux%u", info.sample_rate_hz / 1e6, info.cx, info.cy);
        sleep_ns(1500000000ull); // re-locking the card takes seconds
    }
    pthread_mutex_lock(&d->mu);
    d->cfg = *c;
    d->info = info;
    d->armed = true;
    pthread_mutex_unlock(&d->mu);
    if (out) *out = info;
    if (same) sim_log(MWADC_LOG_DEBUG, "front end updated");
    return 0;
}

// Each ADC's input over one frame, in 1/32 ADC codes at the nominal level (AFE gain 31, swell 1):
// two tones with whole cycles per frame (so frames join without a step) plus noise. Built once per
// stream; each frame maps it through a per-frame table (front end, swell), so a frame costs a table
// lookup per sample and the simulation keeps up at 160 MSPS.
#define TAPE_SCALE 32.0
static int16_t *build_tape(int adc, uint64_t spf) {
    int16_t *t = malloc(spf * sizeof(int16_t));
    if (!t) return NULL;
    // ADC0 about rate/40 (1 MHz at 40 MSPS), ADC1 1.5x, ADC2 2.5x; a small tone near rate/7.3.
    const double c1 = round(spf / 40.0 * (adc == 0 ? 1.0 : adc == 1 ? 1.5 : 2.5));
    const double c2 = round(spf / 7.3);
    uint32_t noise = 0x9E3779B9u ^ (uint32_t)(adc * 0x85EBCA6Bu);
    for (uint64_t i = 0; i < spf; i++) {
        noise ^= noise << 13;
        noise ^= noise >> 17;
        noise ^= noise << 5;
        const double x = (double)i / (double)spf;
        const double v = 330.0 * sin(2.0 * M_PI * c1 * x) + 45.0 * sin(2.0 * M_PI * c2 * x) +
                         (double)(noise & 3) - 1.5;
        t[i] = (int16_t)lrint(v * TAPE_SCALE);
    }
    return t;
}

static void *frame_thread(void *arg) {
    mwadc_device *d = arg;
    pthread_mutex_lock(&d->mu);
    const mwadc_stream_info geo = d->info;
    pthread_mutex_unlock(&d->mu);
    const uint64_t spf = (uint64_t)geo.cx * geo.cy;
    const uint64_t frame_ns = (uint64_t)(spf / geo.sample_rate_hz * 1e9);
    uint8_t *buf = malloc(geo.frame_bytes);
    int16_t *tape[3] = { NULL, NULL, NULL };
    int16_t *lut[3] = { NULL, NULL, NULL }; // tape value + 32768 -> output code
    bool ok = buf != NULL;
    for (int a = 0; a < 3 && ok; a++) {
        if (!geo.field[a].bits) continue;
        tape[a] = build_tape(a, spf);
        lut[a] = malloc(65536 * sizeof(int16_t));
        ok = tape[a] && lut[a];
    }
    if (!ok) {
        sim_log(MWADC_LOG_ERROR, "no memory for a frame");
        goto done;
    }
    // Lossless: before each frame the thread waits while MISRC's pipeline is behind, and a
    // frame that is late (throttled, or slow to build) slips the time base instead of being
    // skipped. Only +drops loses frames.
    gui_sim_pacer_t pacer;
    gui_sim_pacer_init(&pacer, d->channel ? "magewell-ch2" : "magewell", (uint32_t)geo.sample_rate_hz,
                       d->channel == 0);
    const uint64_t drop_every = d->card.drops ? (uint64_t)(10e9 / (double)frame_ns) + 1 : 0;
    uint64_t seq = 0;
    const uint64_t t0 = now_ns();
    uint64_t deadline = t0 + frame_ns;
    while (!atomic_load(&d->stop_req)) {
        // The frame is complete once its period has passed.
        for (uint64_t t = now_ns(); t < deadline && !atomic_load(&d->stop_req); t = now_ns()) {
            const uint64_t left = deadline - t;
            sleep_ns(left > 20000000ull ? 20000000ull : left);
        }
        while (!atomic_load(&d->stop_req) &&
               !gui_sim_pacer_room(&pacer, gui_simulated_bound_app(), spf * sizeof(uint32_t))) {
        }
        if (atomic_load(&d->stop_req)) break;
        uint32_t gap = 0;
        const uint64_t t = now_ns();
        if (t > deadline + frame_ns) deadline = t; // behind: the time base slips
        if (drop_every && seq && (seq + gap) % drop_every == 0) gap++;
        if (gap) {
            atomic_fetch_add(&d->rf_timeline, spf * gap);
            seq += gap;
            deadline += frame_ns * gap;
        }
        // Front end as armed now (live re-arms change it between frames).
        pthread_mutex_lock(&d->mu);
        const mwadc_stream_info fe = d->info;
        const int afe = d->cfg.afe_gain, in_off = d->cfg.input_offset;
        pthread_mutex_unlock(&d->mu);
        // Slow swell so the meters move: 4 s period.
        const double k = gui_mwadc_afe_sensitivity(afe) *
                         (0.8 + 0.2 * sin(2.0 * M_PI * (double)(deadline - t0) / 4e9)) / TAPE_SCALE;
        const double dc = 512.0 + (in_off - 120);
        for (int a = 0; a < 3; a++) {
            if (!lut[a]) continue;
            // CP: out = clamp(512 + slope * (adc - C/4)); ADC1/ADC2 even codes up to 1022.
            const double slope = (a == 0 ? 1.0 : 2.0) * fe.field[a].gain / 256.0;
            const double c4 = fe.field[a].centre / 4.0;
            const long top = a == 0 ? 1023 : 1022;
            for (int v = 0; v < 65536; v++) {
                long code = lround(dc + k * (v - 32768));
                if (code < 2) code = 2; // ADC rails at ~2 and ~1023
                if (code > 1023) code = 1023;
                long o = lround(512.0 + slope * ((double)code - c4));
                if (o < 0) o = 0;
                if (o > top) o = top;
                if (a) o &= ~1L;
                lut[a][v] = (int16_t)o;
            }
        }
        uint64_t i = 0;
        for (uint32_t y = 0; y < geo.cy; y++) {
            uint8_t *row = buf + (size_t)y * geo.stride;
            if (geo.format == MWADC_FORMAT_Y16) {
                for (uint32_t x = 0; x < geo.cx; x++, i++) {
                    const uint16_t w = (uint16_t)(lut[0][tape[0][i] + 32768] << 6);
                    memcpy(row + x * 2, &w, 2);
                }
                continue;
            }
            for (uint32_t x = 0; x < geo.cx; x++, i++) {
                const int o0 = lut[0] ? lut[0][tape[0][i] + 32768] : 0;
                const int o1 = lut[1] ? lut[1][tape[1][i] + 32768] : 0;
                const int o2 = lut[2] ? lut[2][tape[2][i] + 32768] : 0;
                if (geo.format == MWADC_FORMAT_RGB24) {
                    row[x * 3 + 0] = (uint8_t)(o1 >> 2);
                    row[x * 3 + 1] = (uint8_t)(o0 >> 2);
                    row[x * 3 + 2] = (uint8_t)(o2 >> 2);
                } else {
                    const uint32_t w = (uint32_t)o0 << 10 | (uint32_t)o1 | (uint32_t)o2 << 20;
                    memcpy(row + x * 4, &w, 4);
                }
            }
        }
        const uint64_t start = deadline - frame_ns - t0;
        mwadc_frame f = {
            .data = buf,
            .bytes = geo.frame_bytes,
            .gap_frames = gap,
            .seq = seq,
            .start_100ns = (int64_t)(start / 100),
            .torn = 0,
            .read_us = (uint32_t)((now_ns() - t) / 1000),
        };
        d->fn(d->user, &f);
        atomic_fetch_add(&d->rf_timeline, spf);
        (void)gui_sim_pacer_advance(&pacer, spf); // the deadline paces; this counts and logs
        seq++;
        deadline += frame_ns;
    }
done:
    for (int a = 0; a < 3; a++) {
        free(tape[a]);
        free(lut[a]);
    }
    free(buf);
    return NULL;
}

static int sim_start(mwadc_device *d, uint32_t pool, mwadc_frame_fn fn, void *user) {
    if (!d || !fn) return set_err("device or callback is NULL");
    pthread_mutex_lock(&d->mu);
    const bool armed = d->armed;
    const double rate = d->info.sample_rate_hz;
    pthread_mutex_unlock(&d->mu);
    if (!armed) return set_err("the card is not armed");
    if (d->thr_live) return set_err("already streaming");
    d->fn = fn;
    d->user = user;
    d->pool = pool;
    d->stream_rate_hz = rate;
    atomic_store(&d->rf_timeline, 0);
    atomic_fetch_add(&d->stream_gen, 1);
    atomic_store(&d->stop_req, false);
    atomic_store(&d->streaming, true);
    if (pthread_create(&d->thr, NULL, frame_thread, d) != 0) {
        atomic_store(&d->streaming, false);
        return set_err("could not start the frame thread");
    }
    d->thr_live = true;
    sim_log(MWADC_LOG_INFO, "streaming");
    return 0;
}

static int sim_stop(mwadc_device *d) {
    if (!d) return set_err("device is NULL");
    if (!d->thr_live) return 0;
    atomic_store(&d->stop_req, true);
    pthread_join(d->thr, NULL);
    d->thr_live = false;
    atomic_store(&d->streaming, false);
    sim_log(MWADC_LOG_INFO, "stream stopped");
    return 0;
}

static int sim_restore(mwadc_device *d) {
    if (!d) return set_err("device is NULL");
    sim_stop(d);
    pthread_mutex_lock(&d->mu);
    d->armed = false;
    pthread_mutex_unlock(&d->mu);
    return 0;
}

// Line-in: 48 kHz stereo, 24 bits left-justified in int32. RF-locked: blocks follow the RF timeline
// of the running stream and never run ahead of it; nothing arrives without a stream.
static void *audio_thread(void *arg) {
    mwadc_device *d = arg;
    enum { BLOCK = 192 };
    int32_t samples[BLOCK * 2];
    unsigned gen = 0;
    uint64_t pos = 0, seq = 0;
    bool first = true;
    double phl = 0, phr = 0;
    const uint64_t t0 = now_ns();
    while (atomic_load(&d->audio_on)) {
        sleep_ns(4000000ull);
        uint64_t target;
        double rf_rate = 0;
        if (d->aflags & MWADC_AUDIO_LOCK_RF) {
            if (!atomic_load(&d->streaming)) continue;
            const unsigned g = atomic_load(&d->stream_gen);
            if (g != gen) { // a new stream: a new segment from RF sample 0
                gen = g;
                pos = 0;
                first = true;
            }
            rf_rate = d->stream_rate_hz;
            target = (uint64_t)((double)atomic_load(&d->rf_timeline) * 48000.0 / rf_rate);
        } else {
            target = (now_ns() - t0) * 48 / 1000000ull;
        }
        while (pos < target && atomic_load(&d->audio_on)) {
            const uint32_t n = target - pos < BLOCK ? (uint32_t)(target - pos) : BLOCK;
            for (uint32_t i = 0; i < n; i++) {
                samples[i * 2] = (int32_t)lrint(sin(phl) * 0.25 * 8388607.0) * 256;     // -12 dBFS 1 kHz
                samples[i * 2 + 1] = (int32_t)lrint(sin(phr) * 0.125 * 8388607.0) * 256; // -18 dBFS 440 Hz
                phl += 2.0 * M_PI * 1000.0 / 48000.0;
                phr += 2.0 * M_PI * 440.0 / 48000.0;
                if (phl > 2.0 * M_PI) phl -= 2.0 * M_PI;
                if (phr > 2.0 * M_PI) phr -= 2.0 * M_PI;
            }
            mwadc_audio_block b = {
                .samples = samples,
                .frames = n,
                .seq = seq++,
                .timestamp_100ns = (int64_t)(pos * 10000000ull / 48000ull),
                .locked = (d->aflags & MWADC_AUDIO_LOCK_RF) ? 1u : 0u,
                .segment = first ? MWADC_AUDIO_SEGMENT_FIRST : 0u,
                .position = pos,
                .rf_rate_hz = rf_rate,
            };
            first = false;
            d->afn(d->auser, &b);
            pos += n;
        }
    }
    return NULL;
}

static int sim_audio_start(mwadc_device *d, uint32_t flags, mwadc_audio_fn fn, void *user, mwadc_audio_info *info) {
    if (!d || !fn) return set_err("device or callback is NULL");
    if (d->card.kind == SIM_MW_DUAL_DVI) return set_err("this card has no line-in");
    if (d->athr_live) return set_err("the line-in is already running");
    d->afn = fn;
    d->auser = user;
    d->aflags = flags;
    atomic_store(&d->audio_on, true);
    if (pthread_create(&d->athr, NULL, audio_thread, d) != 0) {
        atomic_store(&d->audio_on, false);
        return set_err("could not start the audio thread");
    }
    d->athr_live = true;
    if (info) *info = (mwadc_audio_info){ 48000, 24, 2, 1, 0x400 };
    return 0;
}

static int sim_audio_stop(mwadc_device *d) {
    if (!d) return set_err("device is NULL");
    if (!d->athr_live) return 0;
    atomic_store(&d->audio_on, false);
    pthread_join(d->athr, NULL);
    d->athr_live = false;
    return 0;
}

static void sim_close(mwadc_device *d) {
    if (!d) return;
    sim_stop(d);
    sim_audio_stop(d);
    pthread_mutex_destroy(&d->mu);
    sim_log(MWADC_LOG_INFO, "closed (back to normal video use)");
    free(d);
}

static int sim_temperature(mwadc_device *d, double *celsius) {
    if (!d || !celsius) return set_err("device or output is NULL");
    const double t = (double)(now_ns() - d->t_open_ns) / 1e9;
    *celsius = round((80.0 + 1.5 * sin(t / 20.0)) * 10.0) / 10.0;
    return 0;
}

static int sim_list(const char *sdk, mwadc_device_info *out, int max) {
    (void)sdk;
    if (s_mw_nosdk) return set_err("LibMWCapture.dll not found (simulated: magewell-nosdk)");
    int n = 0;
    for (int i = 0; i < s_mw_count; i++) {
        const sim_mw_card_t *c = &s_mw_cards[i];
        const int channels = c->kind == SIM_MW_DUAL_DVI ? 2 : 1;
        for (int ch = 0; ch < channels && n < max; ch++, n++) {
            mwadc_device_info *o = &out[n];
            memset(o, 0, sizeof(*o));
            o->index = n;
            o->board = (uint8_t)c->board;
            o->channel = (uint8_t)ch;
            o->product_id = product_id_of(c->kind);
            snprintf(o->serial, sizeof(o->serial), "SIM%04d", c->board);
            snprintf(o->product, sizeof(o->product), "%s", product_of(c->kind));
            snprintf(o->name, sizeof(o->name), "%s (simulated)%s", product_of(c->kind), ch ? " Ch 1" : "");
            o->line_in = c->kind != SIM_MW_DUAL_DVI;
        }
    }
    return n;
}

static double sim_link_load(uint32_t format, double rate_hz) {
    const double bps = format == MWADC_FORMAT_Y16 ? 2 : format == MWADC_FORMAT_RGB24 ? 3 : format == MWADC_FORMAT_RGB10 ? 4 : 0;
    if (!bps) return -1.0;
    const double per_byte = bps / 411e6, per_sample = 1.0 / 186e6;
    return rate_hz * (per_byte > per_sample ? per_byte : per_sample);
}

static uint32_t sim_api_version(void) { return MWADC_API_VERSION; }
static const char *sim_version(void) { return "simulated (MISRC --simulate-device)"; }
static const char *sim_last_error(void) { return s_err; }
static void sim_set_log(mwadc_log_fn fn, void *user, int min_level) {
    s_log_fn = fn;
    s_log_user = user;
    s_log_min = min_level;
}

//-----------------------------------------------------------------------------
// cfgmgr32 (pci_find_card in gui_mwadc.c): the magewell-nosdk card on the PCI bus
//-----------------------------------------------------------------------------

static size_t nosdk_ids(char *out, size_t n) {
    size_t used = 0;
    for (int i = 0; i < s_mw_count; i++) {
        if (s_mw_cards[i].kind != SIM_MW_NOSDK) continue;
        char id[96];
        const int len = snprintf(id, sizeof(id), "PCI\\VEN_1CD7&DEV_0004&SUBSYS_00000000&REV_00\\SIM%04d", s_mw_cards[i].board);
        if (out && used + (size_t)len + 1 < n) memcpy(out + used, id, (size_t)len + 1);
        used += (size_t)len + 1;
    }
    if (out && used < n) out[used] = 0;
    return used + 1;
}

static unsigned long sim_cm_list_size(unsigned long *len, const char *filter, unsigned long flags) {
    (void)filter;
    (void)flags;
    *len = (unsigned long)nosdk_ids(NULL, 0);
    return 0;
}

static unsigned long sim_cm_list(const char *filter, char *buf, unsigned long len, unsigned long flags) {
    (void)filter;
    (void)flags;
    nosdk_ids(buf, len);
    return 0;
}

//-----------------------------------------------------------------------------
// Win32 calls declared by gui_mwadc.c (compiled through gui_mwadc_posix.c)
//-----------------------------------------------------------------------------

static int s_ffi_handle, s_cfgmgr_handle;

void *LoadLibraryW(const wchar_t *name);
void *GetProcAddress(void *module, const char *name);
void AcquireSRWLockExclusive(void *lock);
void ReleaseSRWLockExclusive(void *lock);
unsigned char TryAcquireSRWLockExclusive(void *lock);

void *LoadLibraryW(const wchar_t *name) {
    if (!name || s_mw_count == 0) return NULL; // no simulated Magewell card: nothing to load
    if (wcscmp(name, L"mwadc_ffi.dll") == 0) return &s_ffi_handle;
    if (wcscmp(name, L"cfgmgr32.dll") == 0) return &s_cfgmgr_handle;
    return NULL;
}

#define SIM_FN(sym, fn) { sym, (void (*)(void))(fn) }
static const struct {
    const char *name;
    void (*fn)(void);
} s_ffi_syms[] = {
    SIM_FN("mwadc_api_version", sim_api_version),
    SIM_FN("mwadc_version", sim_version),
    SIM_FN("mwadc_last_error", sim_last_error),
    SIM_FN("mwadc_set_log", sim_set_log),
    SIM_FN("mwadc_list", sim_list),
    SIM_FN("mwadc_config_new", sim_config_new),
    SIM_FN("mwadc_config_free", sim_config_free),
    SIM_FN("mwadc_config_set", sim_config_set),
    SIM_FN("mwadc_open", sim_open),
    SIM_FN("mwadc_close", sim_close),
    SIM_FN("mwadc_arm", sim_arm),
    SIM_FN("mwadc_start", sim_start),
    SIM_FN("mwadc_stop", sim_stop),
    SIM_FN("mwadc_restore", sim_restore),
    SIM_FN("mwadc_audio_start", sim_audio_start),
    SIM_FN("mwadc_audio_stop", sim_audio_stop),
    SIM_FN("mwadc_link_load", sim_link_load),
    SIM_FN("mwadc_temperature", sim_temperature),
}, s_cfgmgr_syms[] = {
    SIM_FN("CM_Get_Device_ID_List_SizeA", sim_cm_list_size),
    SIM_FN("CM_Get_Device_ID_ListA", sim_cm_list),
};
#undef SIM_FN

void *GetProcAddress(void *module, const char *name) {
    void (*fn)(void) = NULL;
    if (module == &s_ffi_handle) {
        for (size_t i = 0; i < sizeof(s_ffi_syms) / sizeof(s_ffi_syms[0]); i++)
            if (strcmp(name, s_ffi_syms[i].name) == 0) fn = s_ffi_syms[i].fn;
    } else if (module == &s_cfgmgr_handle) {
        for (size_t i = 0; i < sizeof(s_cfgmgr_syms) / sizeof(s_cfgmgr_syms[0]); i++)
            if (strcmp(name, s_cfgmgr_syms[i].name) == 0) fn = s_cfgmgr_syms[i].fn;
    }
    void *p = NULL;
    memcpy(&p, &fn, sizeof(p)); // the caller memcpy's it back into a typed pointer
    return p;
}

// SRW locks: a pointer-sized, zero-initialised word (gui_mwadc.c's `static void *s_lock`).
void AcquireSRWLockExclusive(void *lock) {
    _Atomic(uintptr_t) *w = lock;
    for (unsigned spin = 0;; spin++) {
        uintptr_t expected = 0;
        if (atomic_compare_exchange_weak(w, &expected, 1)) return;
        if (spin > 64) sleep_ns(50000ull);
    }
}

void ReleaseSRWLockExclusive(void *lock) {
    _Atomic(uintptr_t) *w = lock;
    atomic_store(w, 0);
}

unsigned char TryAcquireSRWLockExclusive(void *lock) {
    _Atomic(uintptr_t) *w = lock;
    uintptr_t expected = 0;
    return atomic_compare_exchange_strong(w, &expected, 1) ? 1 : 0;
}

#endif /* GUI_DEVICE_SIM_MWADC */

//-----------------------------------------------------------------------------
// CXADC (Linux): a CX2388x card the real backend reads through its usual paths
//-----------------------------------------------------------------------------
//
// gui_cxadc.c reads /dev/cxadcN and /sys/class/cxadc/cxadcN/device/parameters/*.
// The simulation builds the same layout in a scratch directory (a FIFO for each
// device node, plain files for the parameters) and points the backend at it with
// gui_cxadc_set_path_root, so detection, the rate probe, 8/10-bit, gain and
// capture all run the backend's own code. A writer thread per card feeds the
// FIFO with Test Gen tape RF (gui_testgen_rf_frame) paced at the card's rate:
//  - rate from crystal / tenxfsc / tenbit as the driver produces it;
//  - tenbit: 16-bit little-endian words, else unsigned 8-bit;
//  - level and sixdb scale the signal, center_offset shifts it, read live;
//  - lossless capture: while MISRC's pipeline is behind (gui_sim_pacer_t, gui_simulated.h)
//    the cards' shared clock stops, so both streams slip together and the two-card
//    alignment holds; nothing is dropped and nothing bursts afterwards;
//  - a reader that stops reading a card altogether (the backend's rate probe and two-card
//    sync-start read one card at a time) falls behind the free-running card and, past
//    250 ms, loses whole 2 MiB releases as the driver's ring overwrites them: the probe and
//    sync-start measure that live edge. Logged under MISRC_DEBUG; never seen during capture;
//  - card 0 leads: its sample clock drives the simulated clockgen audio.

#ifndef GUI_DEVICE_SIM_CXADC

static void sim_cxadc_start(void) {}

static bool sim_cxadc_add(char *mods, char *err, size_t err_len) {
    (void)mods;
    snprintf(err, err_len, "--simulate-device cxadc: the CXADC simulation is built into Linux desktop builds only");
    return false;
}

#else

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "gui_cxadc.h"
#include "../core/gui_app.h"
#include "../signal/gui_testgen.h"
#include "../../common/misrc_debug.h"

typedef struct {
    int idx;
    gui_testgen_system_t system;
    gui_testgen_format_t format;
    int crystal_hz;
} sim_cx_card_t;

static sim_cx_card_t s_cx_cards[CXADC_MAX_CARDS];
static char s_cx_root[200];

static const char *const s_cx_params[] = { "tenbit", "level", "sixdb", "center_offset", "tenxfsc", "crystal" };

static void cx_path(char *out, size_t n, int idx, const char *param) {
    if (param)
        snprintf(out, n, "%s/sys/class/cxadc/cxadc%d/device/parameters/%s", s_cx_root, idx, param);
    else
        snprintf(out, n, "%s/dev/cxadc%d", s_cx_root, idx);
}

static int cx_param(int idx, const char *param, int fallback) {
    char path[320];
    cx_path(path, sizeof(path), idx, param);
    FILE *f = fopen(path, "r");
    if (!f) return fallback;
    int v = fallback;
    if (fscanf(f, "%d", &v) != 1) v = fallback;
    fclose(f);
    return v;
}

static bool cx_write_param(int idx, const char *param, int v) {
    char path[320];
    cx_path(path, sizeof(path), idx, param);
    FILE *f = fopen(path, "w");
    if (!f) return false;
    fprintf(f, "%d\n", v);
    return fclose(f) == 0;
}

static void cx_cleanup(void) {
    char path[320];
    for (int i = 0; i < s_cx_count; i++) {
        cx_path(path, sizeof(path), i, NULL);
        unlink(path);
        for (size_t p = 0; p < sizeof(s_cx_params) / sizeof(s_cx_params[0]); p++) {
            cx_path(path, sizeof(path), i, s_cx_params[p]);
            unlink(path);
        }
        static const char *const dirs[] = { "/device/parameters", "/device", "" };
        for (size_t d = 0; d < 3; d++) {
            snprintf(path, sizeof(path), "%s/sys/class/cxadc/cxadc%d%s", s_cx_root, i, dirs[d]);
            rmdir(path);
        }
    }
    static const char *const dirs[] = { "/sys/class/cxadc", "/sys/class", "/sys", "/dev", "" };
    for (size_t d = 0; d < 5; d++) {
        snprintf(path, sizeof(path), "%s%s", s_cx_root, dirs[d]);
        rmdir(path);
    }
}

// The driver's output rate in samples/s (gui_cxadc_get_sample_rate_hz's model of it).
static uint32_t cx_rate(int crystal, int tenxfsc, bool tenbit) {
    if (crystal <= 0) crystal = 28636363;
    if (tenxfsc == 2 || tenxfsc == 3) return tenbit ? 20000000u : 40000000u;
    if (tenxfsc == 1) return tenbit ? (uint32_t)crystal * 5u / 8u : (uint32_t)crystal;
    return tenbit ? (uint32_t)crystal / 2u : (uint32_t)crystal;
}

static uint64_t cx_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

// The cards' shared clock: wall time minus the time MISRC's pipeline held the stream. The
// hold is one interval for all cards (whichever writer sees the pipeline busy starts it,
// whichever sees it free ends it), so the cards stay on one timeline.
static atomic_uint_fast64_t s_cx_slip_ns, s_cx_busy_since_ns;

static uint64_t cx_clock_ns(uint64_t now) {
    const uint64_t since = atomic_load(&s_cx_busy_since_ns);
    uint64_t v = now - atomic_load(&s_cx_slip_ns);
    if (since && now > since) v -= now - since;
    return v;
}

static void cx_clock_hold(bool busy, uint64_t now) {
    if (busy) {
        uint_fast64_t idle = 0;
        atomic_compare_exchange_strong(&s_cx_busy_since_ns, &idle, now);
        return;
    }
    const uint64_t since = atomic_exchange(&s_cx_busy_since_ns, 0);
    if (since && now > since) atomic_fetch_add(&s_cx_slip_ns, now - since);
}

static void *cx_writer(void *arg) {
    const sim_cx_card_t *card = arg;
    char fifo[320];
    cx_path(fifo, sizeof(fifo), card->idx, NULL);
    int16_t *loop = NULL;
    size_t loop_len = 0, pos = 0;
    uint32_t loop_rate = 0;
    uint8_t *chunk = malloc(65536);
    if (!chunk) return NULL;
    for (;;) {
        int fd = open(fifo, O_WRONLY); // blocks until the backend opens the card
        if (fd < 0) {
            if (errno != EINTR) usleep(100000);
            continue;
        }
        const bool tenbit = cx_param(card->idx, "tenbit", 0) != 0;
        const uint32_t rate = cx_rate(cx_param(card->idx, "crystal", card->crystal_hz),
                                      cx_param(card->idx, "tenxfsc", 0), tenbit);
        if (rate != loop_rate) {
            // a seamless colour-frame loop of tape RF at the card's rate
            free(loop);
            const size_t spf = gui_testgen_frame_samples(card->system, rate);
            const int frames = gui_testgen_loop_frames(card->system);
            loop_len = spf * (size_t)frames;
            loop = malloc(loop_len * sizeof(int16_t));
            if (!loop) {
                close(fd);
                break;
            }
            for (int f = 0; f < frames; f++)
                gui_testgen_rf_frame(card->system, card->format, loop + (size_t)f * spf, spf, rate, (uint32_t)f);
            loop_rate = rate;
            pos = 0;
        }
#ifdef F_SETPIPE_SZ
        (void)fcntl(fd, F_SETPIPE_SZ, 1024 * 1024); // fewer wakeups; best effort
#endif
        const size_t bps = tenbit ? 2 : 1;
        const double byte_rate = (double)rate * (double)bps;
        // The driver releases DMA pages to readers in 512-page (2 MiB) steps;
        // release the stream the same way so the rate probe and the two-card
        // sync-start (gui_cxadc.c) find real boundary crossings.
        const uint64_t release = 2u * 1024u * 1024u;
        char name[16];
        snprintf(name, sizeof(name), "cxadc%d", card->idx);
        gui_sim_pacer_t pacer;
        gui_sim_pacer_init(&pacer, name, rate, card->idx == 0);
        const uint64_t t0 = cx_clock_ns(cx_now_ns());
        uint64_t sent = 0, next_param_ns = 0;
        double gain = 1.0;
        int offset = 0;
        for (;;) {
            const uint64_t now = cx_now_ns();
            if (now >= next_param_ns) {
                // level 0..31 (driver default 16) about 0.75 dB a step; sixdb adds 6 dB
                const int level = cx_param(card->idx, "level", 16);
                const int sixdb = cx_param(card->idx, "sixdb", 1);
                gain = 0.42 * pow(10.0, (level - 16) * 0.75 / 20.0) * (sixdb ? 2.0 : 1.0);
                offset = cx_param(card->idx, "center_offset", 0);
                next_param_ns = now + 200000000ull;
            }
            // A hold ends when the pipeline has room again; with the clock stopped no
            // data comes due, so the check cannot wait for the next write.
            if (atomic_load(&s_cx_busy_since_ns))
                cx_clock_hold(gui_simulated_downstream_busy(gui_simulated_bound_app(), 0) != NULL, now);
            const uint64_t clock = cx_clock_ns(now);
            uint64_t due = clock > t0 ? (uint64_t)((double)(clock - t0) * 1e-9 * byte_rate) : 0;
            due -= due % release;
            if (due > sent + (uint64_t)(byte_rate * 0.25) + release) {
                // the reader stopped reading this card: the ring overwrote the
                // backlog; drop whole releases so its position stays on the 2 MiB grid
                const uint64_t lost = ((due - sent) / release - 1) * release;
                sent += lost;
                gui_app_t *app = gui_simulated_bound_app();
                if (misrc_debug_enabled())
                    fprintf(stderr, "[SIM] cxadc%d: reader away, driver ring overwrote %.1f MiB (%s)\n",
                            card->idx, lost / 1048576.0, app && app->is_capturing ? "capturing" : "not capturing");
            }
            if (due <= sent) {
                usleep(1000);
                continue;
            }
            size_t want = (size_t)(due - sent);
            if (want > 65536) want = 65536;
            want -= want % bps;
            if (want == 0) {
                usleep(1000);
                continue;
            }
            const bool room = gui_sim_pacer_room(&pacer, gui_simulated_bound_app(), want / bps * sizeof(uint32_t));
            cx_clock_hold(!room, now);
            if (!room) continue;
            for (size_t i = 0; i < want; i += bps) {
                double v = loop[pos] * gain;
                if (++pos == loop_len) pos = 0;
                if (tenbit) {
                    // the driver's 10-bit words, read back as ((raw - 32768) >> 4)
                    long w = lrint(v) + 32768 + offset * 64;
                    if (w < 0) w = 0;
                    if (w > 65535) w = 65535;
                    chunk[i] = (uint8_t)(w & 0xFF);
                    chunk[i + 1] = (uint8_t)(w >> 8);
                } else {
                    long b = lrint(v / 256.0) + 128 + offset / 4;
                    if (b < 0) b = 0;
                    if (b > 255) b = 255;
                    chunk[i] = (uint8_t)b;
                }
            }
            size_t off = 0;
            while (off < want) {
                ssize_t w = write(fd, chunk + off, want - off);
                if (w < 0 && errno == EINTR) continue;
                if (w <= 0) break;
                off += (size_t)w;
            }
            if (off < want) break; // the backend closed the card
            sent += want;
            (void)gui_sim_pacer_advance(&pacer, want / bps); // the release grid paces; this counts
        }
        close(fd);
    }
    free(chunk);
    free(loop);
    return NULL;
}

static bool sim_cxadc_add(char *mods, char *err, size_t err_len) {
    if (s_cx_count >= CXADC_MAX_CARDS) {
        snprintf(err, err_len, "at most %d simulated CXADC cards (the GUI drives cxadc0 and cxadc1)", CXADC_MAX_CARDS);
        return false;
    }
    sim_cx_card_t card = { .idx = s_cx_count, .system = GUI_TESTGEN_NTSC,
                           .format = GUI_TESTGEN_FORMAT_VHS, .crystal_hz = 28636363 };
    static const struct { const char *name; int system, format; } s_mods[] = {
        { "pal", GUI_TESTGEN_PAL, -1 },  { "ntsc", GUI_TESTGEN_NTSC, -1 },
        { "vhs", -1, GUI_TESTGEN_FORMAT_VHS },  { "svhs", -1, GUI_TESTGEN_FORMAT_SVHS },
        { "betamax", -1, GUI_TESTGEN_FORMAT_BETAMAX }, { "video8", -1, GUI_TESTGEN_FORMAT_VIDEO8 },
        { "hi8", -1, GUI_TESTGEN_FORMAT_HI8 },
    };
    while (mods && *mods) {
        char *next = strchr(mods, '+');
        if (next) *next++ = 0;
        bool known = false;
        for (size_t i = 0; i < sizeof(s_mods) / sizeof(s_mods[0]); i++) {
            if (strcmp(mods, s_mods[i].name) != 0) continue;
            if (s_mods[i].system >= 0) card.system = (gui_testgen_system_t)s_mods[i].system;
            if (s_mods[i].format >= 0) card.format = (gui_testgen_format_t)s_mods[i].format;
            known = true;
        }
        if (strcmp(mods, "40m") == 0) {
            card.crystal_hz = 40000000;
            known = true;
        }
        if (!known) {
            snprintf(err, err_len,
                     "unknown --simulate-device cxadc modifier '+%s' (+pal, +ntsc, +vhs, +svhs, +betamax, "
                     "+video8, +hi8, +40m)", mods);
            return false;
        }
        mods = next;
    }

    char path[320];
    if (s_cx_count == 0) {
        const char *tmp = getenv("TMPDIR");
        snprintf(s_cx_root, sizeof(s_cx_root), "%s/misrc-sim-cxadc-XXXXXX", tmp && *tmp ? tmp : "/tmp");
        if (!mkdtemp(s_cx_root)) {
            snprintf(err, err_len, "--simulate-device cxadc: cannot make a scratch directory: %s", strerror(errno));
            return false;
        }
        static const char *const dirs[] = { "/dev", "/sys", "/sys/class", "/sys/class/cxadc" };
        for (size_t d = 0; d < 4; d++) {
            snprintf(path, sizeof(path), "%s%s", s_cx_root, dirs[d]);
            mkdir(path, 0700);
        }
        signal(SIGPIPE, SIG_IGN); // a closed card is a write error, not a signal
        gui_cxadc_set_path_root(s_cx_root);
    }
    static const char *const dirs[] = { "", "/device", "/device/parameters" };
    for (size_t d = 0; d < 3; d++) {
        snprintf(path, sizeof(path), "%s/sys/class/cxadc/cxadc%d%s", s_cx_root, card.idx, dirs[d]);
        mkdir(path, 0700);
    }
    // the driver's defaults
    const int values[] = { 0, 16, 1, 0, 0, card.crystal_hz };
    for (size_t p = 0; p < sizeof(s_cx_params) / sizeof(s_cx_params[0]); p++) {
        if (!cx_write_param(card.idx, s_cx_params[p], values[p])) {
            snprintf(err, err_len, "--simulate-device cxadc: cannot write %s: %s", s_cx_params[p], strerror(errno));
            return false;
        }
    }
    cx_path(path, sizeof(path), card.idx, NULL);
    if (mkfifo(path, 0600) != 0) {
        snprintf(err, err_len, "--simulate-device cxadc: cannot make %s: %s", path, strerror(errno));
        return false;
    }
    s_cx_cards[card.idx] = card;
    s_cx_count++;
    if (err_len) err[0] = 0;
    return true;
}

// The card threads start here, not in sim_cxadc_add: the GUI forks its GPU-rescue
// supervisor after parsing arguments, and threads do not survive a fork.
static void sim_cxadc_start(void) {
    static bool started;
    if (started || s_cx_count == 0) return;
    started = true;
    atexit(cx_cleanup);
    for (int i = 0; i < s_cx_count; i++) {
        pthread_t th;
        if (pthread_create(&th, NULL, cx_writer, &s_cx_cards[i]) != 0) {
            fprintf(stderr, "[SIM] cxadc%d: cannot start the card thread\n", i);
            continue;
        }
        pthread_detach(th);
    }
}

#endif /* GUI_DEVICE_SIM_CXADC */
