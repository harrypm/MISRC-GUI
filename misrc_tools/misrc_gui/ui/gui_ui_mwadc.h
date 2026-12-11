/*
 * MISRC GUI - Magewell raw-ADC settings dialog (gui_ui_mwadc.c).
 *
 * Maintained in the mwadc repository (https://github.com/JonasCz/mwadc, misrc-gui/)
 * and copied here by its scripts/build-all.ps1: make changes there.
 */

#ifndef GUI_UI_MWADC_H
#define GUI_UI_MWADC_H

#include <stdbool.h>

#include "gui_ui.h"

// True while a Magewell card is the selected device.
bool gui_ui_selected_device_is_mwadc(const gui_app_t *app);
// True when channel B of the selected Magewell card has an input (channel A always has one).
// Capture RF B only applies then.
bool gui_ui_mwadc_channel_b_on(const gui_app_t *app);

// The "Magewell settings" dialog (inputs, sample rate, front end, levels). Opened from the
// toolbar button and from the links in the capture settings; usable while capturing and
// recording (inputs and sample rate are disabled then, the rest applies live).
void gui_ui_mwadc_open_dialog(void);
bool gui_ui_mwadc_dialog_is_open(void);
// Draws the dialog when open (call with the other overlays, after the settings panel).
void gui_ui_mwadc_render_dialog(gui_app_t *app);

// Inline text with an underlined "Magewell settings" link that opens the dialog:
// `before` + link + `after` (copied, so they may be temporary). n: 0..3, one per place it is shown.
void gui_ui_mwadc_render_settings_link(int n, const char *before, const char *after);

// Resampling must stay below the card's sample rate (kHz, as the resample settings).
float gui_ui_mwadc_rate_khz(const gui_app_t *app);
// The resample rate after `current_khz` in the Magewell preset cycle (all below the card's rate).
float gui_ui_mwadc_next_resample_khz(const gui_app_t *app, float current_khz);

// Per frame (selected card or not): Escape, keeps linked capture settings valid (resample rates
// below the card's rate), follows a level-slider drag and applies changes live (throttled).
void gui_ui_mwadc_tick(gui_app_t *app);
// True while a level slider is pressed or dragged: the main loop disables drag scrolling then.
bool gui_ui_mwadc_blocks_drag_scroll(const gui_app_t *app);
// A mouse press: while the dialog is open it takes every click (modal); otherwise only the
// "Magewell settings" links. True when the click was consumed.
bool gui_ui_mwadc_handle_click(gui_app_t *app);

#endif /* GUI_UI_MWADC_H */
