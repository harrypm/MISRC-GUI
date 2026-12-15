/*
 * MISRC GUI - Simulated Device (Test Signal Generator)
 *
 * Provides a simulated capture device for development and testing without
 * hardware. Streams the Test Gen signal through the full capture pipeline
 * (waveform, FFT, Video panel decode, VHS FM preview, recording) like a
 * live capture:
 *
 * - Channel A: hacktv-accurate composite CVBS (PAL/NTSC/SECAM colour bars)
 * - Channel B: VHS-family tape RF (FM luma + color-under QAM, or the
 *   divided-by-four SECAM chroma FM), matching the RF preview decoder
 *   profiles so the VHS FM panel decodes it live
 *
 * Both channels follow app->settings.video_system and hot-swap when it
 * changes (PAL -> NTSC -> SECAM via the Gen box on the waveform panel).
 * Recording support (RAW and FLAC) works like any live capture.
 */

#ifndef GUI_SIMULATED_H
#define GUI_SIMULATED_H

#include <stdbool.h>
#include <stdint.h>

// Forward declaration
typedef struct gui_app gui_app_t;

//-----------------------------------------------------------------------------
// Simulated Device Configuration
//-----------------------------------------------------------------------------

#define SIM_SAMPLE_RATE      40000000    // 40 MSPS - matches real hardware
#define SIM_BUFFER_SIZE      65536       // Samples per batch
#define SIM_UPDATE_INTERVAL_MS  2        // Time between batches

//-----------------------------------------------------------------------------
// Simulated Device API
//-----------------------------------------------------------------------------

// What the generator writes into BUF_CAPTURE_RF.
typedef enum {
    GUI_SIM_FEED_TESTGEN = 0, // CH1 composite CVBS + CH2 tape RF, 12-bit (the Test Gen device, MISRC chain)
    GUI_SIM_FEED_RF_A10,      // tape RF on A only, 10-bit (DdD / FX3ADC stand-ins)
    GUI_SIM_FEED_IQ,          // I on A, Q on B: an FM station (1 kHz tone) at +300 kHz (RTL-SDR stand-in)
} gui_sim_feed_t;

// Start simulated capture
// Returns 0 on success, -1 on error
int gui_simulated_start(gui_app_t *app);

// Start the generator as a stand-in for another device (--simulate-device):
// the given feed at rate_hz, paced to wall-clock time. The Test Gen device
// keeps gui_simulated_start().
int gui_simulated_start_feed(gui_app_t *app, gui_sim_feed_t feed, uint32_t rate_hz);

// Stop simulated capture
void gui_simulated_stop(gui_app_t *app);

// Check if simulated capture is running
bool gui_simulated_is_running(gui_app_t *app);

#endif // GUI_SIMULATED_H
