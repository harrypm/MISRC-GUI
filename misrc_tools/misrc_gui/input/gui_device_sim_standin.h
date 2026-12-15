/*
 * MISRC GUI - stand-in devices for --simulate-device (see gui_device_sim.h).
 *
 * A stand-in is listed under its device type (MISRC/HSDAOH, FX3ADC, DdD, RTL-SDR, and the
 * MISRC / DdD Clockgen modes), so its Mode label, settings rows, capture start/stop and
 * recording are the GUI's own, and its samples come from the Test Gen generator
 * (gui_simulated_start_feed) instead of the device's USB backend. The clockgen modes also
 * start the real clockgen audio path on a simulated card.
 */
#ifndef GUI_DEVICE_SIM_STANDIN_H
#define GUI_DEVICE_SIM_STANDIN_H

#include <stdbool.h>
#include "../core/gui_app.h"

// Append the --simulate-device stand-ins to app->devices (gui_app_enumerate_devices).
void gui_device_sim_standin_enumerate(gui_app_t *app);

// Start dev (a stand-in, or the MISRC Clockgen entry whose MISRC is one). 0 on success.
int gui_device_sim_standin_start(gui_app_t *app, device_info_t *dev);

// True while a stand-in capture runs; gui_app_stop_capture then calls ..._stop.
bool gui_device_sim_standin_active(void);
void gui_device_sim_standin_stop(gui_app_t *app);

#endif
