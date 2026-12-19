/*
 * MISRC GUI - simulated capture devices (--simulate-device)
 *
 * Lists a device that is not attached, so its UX (device list, settings,
 * capture start / stop, levels, error paths) can be checked without the
 * hardware. A simulated device produces synthetic samples through the
 * device's real backend code, not a GUI-side stand-in.
 *
 * Kinds (repeat the flag for more than one device):
 *   magewell, magewell-hdmi   Magewell Pro Capture HDMI (component / CVBS / S-video, line-in)
 *   magewell-dvi              Pro Capture DVI (VGA jacks, line-in)
 *   magewell-aio              Pro Capture AIO (every jack, line-in)
 *   magewell-dual-dvi         Pro Capture Dual DVI (two channels, VGA, no line-in)
 *   magewell-nosdk            a card whose Magewell runtime is not installed (install dialog)
 *   cxadc                     a CX2388x card on /dev/cxadcN carrying Test Gen tape RF (Linux;
 *                             +pal/+ntsc, +vhs/+svhs/+betamax/+video8/+hi8, +40m crystal mod)
 *   cxadc-clockgen            two cxadc cards + the CXADC ADC ClockGen USB audio (Linux; cxadc modifiers)
 *   misrc, hsdaoh             a MISRC on hsdaoh (Mode MISRC / HSDAOH)               stand-in
 *   misrc-clockgen            misrc + the MISRC Clockgen USB audio (Linux)          stand-in + real audio path
 *   fx3                       an FX3ADC                                             stand-in
 *   ddd                       a Domesday Duplicator                                 stand-in
 *   ddd-clockgen              ddd + the Clockgen Lite USB audio (Linux)             stand-in + real audio path
 *   rtlsdr                    an RTL-SDR (an FM station at the tuned frequency)     stand-in
 *
 * A stand-in lists the device under its own type (Mode label, settings rows, capture start/stop,
 * recording) and feeds the capture pipeline from the Test Gen generator (gui_simulated.c) instead
 * of the device's USB backend, which is not exercised. The clockgen USB audio of the CXADC,
 * MISRC and DdD clockgens runs the backends' own ALSA paths (gui_cxadc.c, gui_ddd_clockgen.c) on
 * a simulated card: detection by name, the open (ALSA's null PCM underneath), the read loop on
 * paced synthetic audio (1 kHz left, 440 Hz right, head switch at the field rate), close.
 * Modifiers, appended with '+':
 *   +drops     the card loses one frame about every 10 s (frame-loss UX)
 *   +armfail   arming fails (error UX)
 *
 * The Magewell simulation needs ENABLE_MWADC on a non-Windows desktop build:
 * there gui_mwadc.c (mirrored unmodified from github.com/JonasCz/mwadc) is
 * compiled through gui_mwadc_posix.c, and this file stands in for the Win32
 * calls it makes and for mwadc_ffi.dll.
 */

#ifndef GUI_DEVICE_SIM_H
#define GUI_DEVICE_SIM_H

#include <stdbool.h>
#include <stddef.h>

// Add a simulated device from a --simulate-device argument. False with a
// message in err when the kind is unknown or not built into this binary.
bool gui_device_sim_add(const char *spec, char *err, size_t err_len);

// Start the simulated devices' feeder threads (the CXADC card FIFOs). Call
// once, after the GPU-rescue fork in main(): threads do not survive a fork.
void gui_device_sim_start(void);

// Stand-in devices to list, in the order they were added; returns the count.
typedef enum {
    GUI_SIM_STANDIN_MISRC,   // MISRC on hsdaoh (DEVICE_TYPE_HSDAOH)
    GUI_SIM_STANDIN_FX3,     // FX3ADC (DEVICE_TYPE_FX3)
    GUI_SIM_STANDIN_DDD,     // Domesday Duplicator (DEVICE_TYPE_DDD)
    GUI_SIM_STANDIN_RTLSDR,  // RTL-SDR (DEVICE_TYPE_RTLSDR)
} gui_sim_standin_t;
int gui_device_sim_standins(gui_sim_standin_t *out, int max);

// Simulated clockgen USB-audio cards, consulted by the backends' ALSA code.
typedef enum {
    GUI_SIM_CLOCKGEN_CXADC,  // "CXADC ADC ClockGen" (CXADC Clockgen mode)
    GUI_SIM_CLOCKGEN_MISRC,  // "MISRC Clockgen" (MISRC Clockgen mode)
    GUI_SIM_CLOCKGEN_DDD,    // Clockgen Lite at 78125 Hz (DdD Clockgen mode)
    GUI_SIM_CLOCKGEN_COUNT
} gui_sim_clockgen_t;
bool gui_device_sim_clockgen_present(gui_sim_clockgen_t kind);

// A simulated clockgen capture stream: interleaved frames of `channels` samples of
// `sample_bytes` (2 = s16le, 3 = s24_3le, 4 = s32le) at rate_hz, locked to the synthetic RF
// stream's sample clock (gui_simulated_rf_clock) as a clockgen shares the ADC clock; nothing
// is due before an RF stream runs, and nothing is ever discarded. Channel 0 1 kHz, channel 1
// 440 Hz (-12 dBFS); a third channel is the head switch, a square wave at the field rate.
// read returns the frames written (0 = none due yet, like -EAGAIN).
typedef struct gui_sim_audio gui_sim_audio_t;
gui_sim_audio_t *gui_device_sim_audio_open(gui_sim_clockgen_t kind, unsigned rate_hz,
                                           unsigned channels, unsigned sample_bytes);
long gui_device_sim_audio_read(gui_sim_audio_t *a, void *buf, unsigned long max_frames);
void gui_device_sim_audio_close(gui_sim_audio_t *a);
// Head-switch field rate for streams opened after this (default 59.94, NTSC).
void gui_device_sim_audio_set_field_rate(double fields_per_s);
// How far the open stream's reader trails the RF clock, in ms (0 without a stream): the
// synthetic RF producers wait above 250 ms (gui_simulated_downstream_busy).
unsigned gui_device_sim_audio_lag_ms(void);

// True once any simulated device was added.
bool gui_device_sim_any(void);

// One line per kind, for --help and error messages.
const char *gui_device_sim_kinds_help(void);

#endif /* GUI_DEVICE_SIM_H */
