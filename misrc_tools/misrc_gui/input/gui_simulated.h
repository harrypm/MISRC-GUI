/*
 * MISRC GUI - synthetic sample sources (Test Gen device and the
 * --simulate-device stand-ins)
 *
 * gui_simulated_start / gui_simulated_start_feed run a generator thread
 * that writes raw 32-bit capture words into BUF_CAPTURE_RF, so the full
 * pipeline runs as for a live capture (extraction, waveform, FFT, Video
 * and RF Preview panels, Radio, recording):
 *
 *   GUI_SIM_FEED_TESTGEN  display CH1 composite CVBS (hacktv-accurate
 *                         colour bars), CH2 VHS-family tape RF (FM luma +
 *                         colour-under, or the SECAM chroma FM). Follows
 *                         app->settings.video_system (both channels) and
 *                         gen_tape_format (CH2 only; CH1 stays continuous).
 *   GUI_SIM_FEED_RF_A10   tape RF on A only, 10-bit (DdD / FX3ADC).
 *   GUI_SIM_FEED_IQ       I/Q: an FM station at +300 kHz (RTL-SDR).
 *
 * Synthetic sources never lose data. Every producer (this generator, the
 * simulated CXADC card FIFOs and the simulated Magewell card in
 * gui_device_sim.c) paces with a gui_sim_pacer_t: the nominal rate against
 * the wall clock is the upper bound, and before each batch the producer
 * waits while any consumer downstream of BUF_CAPTURE_RF is above its
 * low-water mark (gui_simulated_downstream_busy). The stream may run
 * slower than the wall clock; after a throttle the clock re-bases instead
 * of bursting to catch up. Real devices are unaffected.
 */

#ifndef GUI_SIMULATED_H
#define GUI_SIMULATED_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Forward declaration
typedef struct gui_app gui_app_t;

//-----------------------------------------------------------------------------
// Configuration
//-----------------------------------------------------------------------------

#define SIM_SAMPLE_RATE      40000000    // 40 MSPS - matches real hardware
#define SIM_BUFFER_SIZE      65536       // Samples per batch (one extraction block)

//-----------------------------------------------------------------------------
// Generator API
//-----------------------------------------------------------------------------

// What the generator writes into BUF_CAPTURE_RF.
typedef enum {
    GUI_SIM_FEED_TESTGEN = 0, // CH1 composite CVBS + CH2 tape RF, 12-bit (the Test Gen device, MISRC chain)
    GUI_SIM_FEED_RF_A10,      // tape RF on A only, 10-bit (DdD / FX3ADC stand-ins)
    GUI_SIM_FEED_IQ,          // I on A, Q on B: an FM station (1 kHz tone) at +300 kHz (RTL-SDR stand-in)
} gui_sim_feed_t;

// The Test Gen device: GUI_SIM_FEED_TESTGEN at SIM_SAMPLE_RATE.
// Returns 0 on success, -1 on error.
int gui_simulated_start(gui_app_t *app);

// A stand-in for another device (--simulate-device): the given feed at rate_hz.
int gui_simulated_start_feed(gui_app_t *app, gui_sim_feed_t feed, uint32_t rate_hz);

void gui_simulated_stop(gui_app_t *app);
bool gui_simulated_is_running(gui_app_t *app);

//-----------------------------------------------------------------------------
// Lossless pacing for every synthetic producer
//-----------------------------------------------------------------------------

// The app whose pipeline the device simulations feed (gui_device_sim.c has
// no app of its own). Call once at startup.
void gui_simulated_bind_app(gui_app_t *app);
gui_app_t *gui_simulated_bound_app(void);

// NULL when the pipeline can take `incoming_bytes` more raw capture bytes
// (4 per sample) without any stage losing data; otherwise a short name of
// the stage above its low-water mark. Never busy while not capturing.
const char *gui_simulated_downstream_busy(gui_app_t *app, size_t incoming_bytes);

typedef struct {
    const char *name;        // log prefix, e.g. "SIM", "cxadc0"
    uint32_t rate;           // nominal samples/s
    bool master;             // the pipeline's lead producer: publishes the sample clock
                             // (gui_simulated_rf_clock) and, under MISRC_DEBUG, a
                             // [SIMPACE] line of rate and loss counters every 2 s
    uint64_t t0_ns, paced;   // wall-clock base and samples paced since it
    uint64_t start_ns, produced, throttled_ns, waits;
    uint64_t log_ns, log_produced, log_throttled_ns;
    uint64_t busy_since_ns, busy_log_ns;
    const char *last_busy;
} gui_sim_pacer_t;

void gui_sim_pacer_init(gui_sim_pacer_t *p, const char *name, uint32_t rate, bool master);
// Backpressure, before writing a batch of `incoming_bytes` raw capture
// bytes: true when the pipeline has room; otherwise sleeps about 1 ms and
// returns false (the caller checks its stop flag and asks again).
bool gui_sim_pacer_room(gui_sim_pacer_t *p, gui_app_t *app, size_t incoming_bytes);
// After writing `samples`: the nanoseconds to sleep before the next batch
// to stay at or below the nominal rate (0 = none). A producer behind the
// clock (throttled) re-bases it instead of bursting.
uint64_t gui_sim_pacer_advance(gui_sim_pacer_t *p, uint64_t samples);

// The master pacer's sample clock: its rate (0 = none started yet), the
// samples produced since it started, and an epoch that changes at each
// start. The simulated clockgen audio follows it, locked to the RF.
void gui_simulated_rf_clock(uint32_t *rate, uint64_t *samples, uint32_t *epoch);

#endif // GUI_SIMULATED_H
