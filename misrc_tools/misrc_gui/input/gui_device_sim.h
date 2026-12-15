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

// True once any simulated device was added.
bool gui_device_sim_any(void);

// One line per kind, for --help and error messages.
const char *gui_device_sim_kinds_help(void);

#endif /* GUI_DEVICE_SIM_H */
