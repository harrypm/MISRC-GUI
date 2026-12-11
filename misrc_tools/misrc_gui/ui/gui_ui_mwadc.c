/*
 * MISRC GUI - Magewell raw-ADC settings dialog (inputs, sample rate, front end, level sliders),
 * its click / drag handling, and the capture settings it constrains (RF B, resampling).
 *
 * Maintained in the mwadc repository (https://github.com/JonasCz/mwadc, misrc-gui/)
 * and copied here by its scripts/build-all.ps1: make changes there.
 */

#include "gui_ui_mwadc.h"

#include "gui_dropdown.h"
#include "gui_popup.h"
#include "gui_ui_scale.h"
#include "../input/gui_mwadc.h"
#include <clay.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

// Same small helpers as gui_ui.c (static there).
static inline Clay_Color to_clay_color(Color c) {
    return (Clay_Color){ c.r, c.g, c.b, c.a };
}

static Clay_String make_string(const char *str) {
    return (Clay_String){ .isStaticallyAllocated = false, .length = (int32_t)strlen(str), .chars = str };
}

static Color ui_disabled_color(Color c) {
    // Dim and slightly transparent.
    return (Color){ (unsigned char)(c.r * 0.55f), (unsigned char)(c.g * 0.55f), (unsigned char)(c.b * 0.55f), (unsigned char)(c.a * 0.80f) };
}

// Help texts and group titles: the GUI's normal text colour (COLOR_TEXT_DIM is hard to read for
// the long descriptions here).
#define MW_TEXT_HELP COLOR_TEXT

// True while a Magewell card is the selected device.
bool gui_ui_selected_device_is_mwadc(const gui_app_t *app)
{
    if (!app) return false;
    if (app->selected_device < 0 || app->selected_device >= app->device_count) return false;
    return app->devices[app->selected_device].type == DEVICE_TYPE_MWADC;
}

bool gui_ui_mwadc_channel_b_on(const gui_app_t *app)
{
    return gui_mwadc_channel_adc(app, 1) >= 0;
}

//-----------------------------------------------------------------------------
// State
//-----------------------------------------------------------------------------

static bool s_dialog_open = false;
// Rate option waiting for the "turn off resampling" confirmation, -1 = none.
static int s_rate_confirm = -1;
// Levels tab: 0 = CH A, 1 = CH B (shown as A while B is off).
static int s_level_tab = 0;

static int s_mw_drag = -1;              // slider being dragged, -1 = none
static bool s_mw_apply_pending = false; // level change not yet sent to the card
static double s_mw_last_apply = 0.0;

void gui_ui_mwadc_open_dialog(void)
{
    gui_dropdown_close_all();
    s_dialog_open = true;
}

bool gui_ui_mwadc_dialog_is_open(void) { return s_dialog_open; }

// Inputs and sample rate re-lock the card, which it cannot do while streaming: they can only be
// changed while disconnected. Everything else applies live.
static bool mw_relock_locked(const gui_app_t *app)
{
    return app->is_capturing || gui_mwadc_is_starting();
}

//-----------------------------------------------------------------------------
// Rows
//-----------------------------------------------------------------------------

// Magewell rows: a fixed-width control on the left, the setting's name and a short
// always-visible description on the right (the GUI has no tooltip widget).
#define MW_CONTROL_W 200.0f // fits "Component Pb (-> ADC2)"
#define MW_DIALOG_W 680       // one column: inputs and front end, then the levels
#define MW_DIALOG_W2 1180     // two columns side by side, when the window has room for it
#define MW_DIALOG_W2_MIN 1080 // narrower than this: one column (scrolls)
#define MW_DIALOG_MAX_H 860
// Above the settings panel (z 0), below gui_popup dialogs (z 1000).
#define MW_Z 900

static void render_mwadc_text_column(int uid, const char *label, const char *help, bool disabled)
{
    CLAY(CLAY_IDI("MwadcText", uid), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) }, .layoutDirection = CLAY_TOP_TO_BOTTOM, .childGap = 1 } }) {
        CLAY_TEXT(make_string(label), CLAY_TEXT_CONFIG({ .fontSize = FONT_SIZE_NORMAL, .textColor = to_clay_color(disabled ? ui_disabled_color(COLOR_TEXT) : COLOR_TEXT) }));
        CLAY_TEXT(make_string(help), CLAY_TEXT_CONFIG({ .fontSize = FONT_SIZE_STATS, .textColor = to_clay_color(disabled ? ui_disabled_color(MW_TEXT_HELP) : MW_TEXT_HELP) }));
    }
}

// A row whose control opens a menu (render_mwadc_menu): the value and a "v" marker.
static void render_mwadc_dropdown_row(int n, const char *button_text, bool open, bool disabled, const char *label,
                                      const char *help)
{
    const Color bg = disabled ? ui_disabled_color(COLOR_BUTTON) : open ? COLOR_BUTTON_ACTIVE : COLOR_BUTTON;
    const Color fg = disabled ? ui_disabled_color(COLOR_TEXT) : COLOR_TEXT;
    CLAY(CLAY_IDI("MwadcRow", n), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) }, .layoutDirection = CLAY_LEFT_TO_RIGHT, .childAlignment = { .y = CLAY_ALIGN_Y_TOP }, .childGap = 10 } }) {
        CLAY(CLAY_IDI("MwadcButton", n), { .layout = { .sizing = { CLAY_SIZING_FIXED(MW_CONTROL_W), CLAY_SIZING_FIXED(28) }, .childAlignment = { .x = CLAY_ALIGN_X_LEFT, .y = CLAY_ALIGN_Y_CENTER }, .padding = { 8, 8, 0, 0 }, .childGap = 6 }, .backgroundColor = to_clay_color(bg), .cornerRadius = CLAY_CORNER_RADIUS(4) }) {
            CLAY_TEXT(make_string(button_text), CLAY_TEXT_CONFIG({ .fontSize = FONT_SIZE_NORMAL, .textColor = to_clay_color(fg), .wrapMode = CLAY_TEXT_WRAP_NONE }));
            CLAY(CLAY_IDI("MwadcBtnGap", n), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) } } }) {}
            if (!disabled)
                CLAY_TEXT(CLAY_STRING("v"), CLAY_TEXT_CONFIG({ .fontSize = FONT_SIZE_STATS, .textColor = to_clay_color(MW_TEXT_HELP) }));
        }
        render_mwadc_text_column(n, label, help, disabled);
    }
}

static void render_mwadc_group(const char *title)
{
    CLAY_TEXT(make_string(title), CLAY_TEXT_CONFIG({ .fontSize = FONT_SIZE_STATS, .textColor = to_clay_color(MW_TEXT_HELP) }));
}

enum { MW_ROW_IN_A, MW_ROW_IN_B, MW_ROW_RATE, MW_ROW_AA, MW_ROW_INOFF, MW_ROW_COUNT };

static bool mw_row_relocks(int row) { return row == MW_ROW_IN_A || row == MW_ROW_IN_B || row == MW_ROW_RATE; }

// Level sliders, in the order the card applies them (gui_mwadc.h): analog gain (shared), then
// offset and digital gain per channel's ADC.
enum { MW_SL_AFE, MW_SL_OFF_A, MW_SL_GAIN_A, MW_SL_OFF_B, MW_SL_GAIN_B, MW_SL_COUNT };

// Menus: one gui_dropdown id, indexed by row.
#define MW_DROPDOWN "Mwadc"
#define MW_MENU_W 270.0f
#define MW_RATE_MENU_W 380.0f // fits "120.000 MSPS  10-bit  (117% PCIe b/w) - B off, A on ADC0"
#define MW_LINK_SHOWN 75       // rate menu: show the link share from this many percent on
#define MW_MENU_ROW_H 22.0f

//-----------------------------------------------------------------------------
// Level sliders
//-----------------------------------------------------------------------------

// Valid range [lo, hi] and current value of a slider; false when the slider does not exist
// (channel off).
static bool gui_ui_mwadc_slider(const gui_app_t *app, int id, int *adc, int *lo, int *hi, int *val)
{
    if (id == MW_SL_AFE) {
        *adc = -1;
        *lo = 0;
        *hi = 31;
        *val = gui_mwadc_afe_gain_of(app);
        return true;
    }
    const int ch = id >= MW_SL_OFF_B ? 1 : 0;
    const bool is_gain = id == MW_SL_GAIN_A || id == MW_SL_GAIN_B;
    *adc = gui_mwadc_channel_adc(app, ch);
    if (*adc < 0) return false;
    if (is_gain) {
        *lo = gui_mwadc_gain_min(*adc);
        *hi = GUI_MWADC_GAIN_MAX;
        *val = gui_mwadc_gain_of(app, *adc);
    } else {
        *lo = GUI_MWADC_OFFSET_MIN;
        *hi = GUI_MWADC_OFFSET_MAX;
        *val = gui_mwadc_offset_of(app, *adc);
    }
    return true;
}

// Default value of a slider (its reset button).
static int gui_ui_mwadc_slider_default(const gui_app_t *app, int id)
{
    if (id == MW_SL_AFE) return 31;
    const int adc = gui_mwadc_channel_adc(app, id >= MW_SL_OFF_B ? 1 : 0);
    if (adc < 0) return 0;
    return (id == MW_SL_GAIN_A || id == MW_SL_GAIN_B) ? gui_mwadc_default_gain(adc) : 0;
}

// Set a slider's value (clamped). Returns true when it changed.
static bool gui_ui_mwadc_slider_set(gui_app_t *app, int id, int v)
{
    int adc, lo, hi, cur;
    if (!gui_ui_mwadc_slider(app, id, &adc, &lo, &hi, &cur)) return false;
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    gui_settings_t *s = &app->settings;
    if (id == MW_SL_AFE) {
        if (s->mwadc_afe_gain == v) return false;
        s->mwadc_afe_gain = v;
    } else if (id == MW_SL_GAIN_A || id == MW_SL_GAIN_B) {
        if (s->mwadc_gain[adc] == v) return false;
        s->mwadc_gain[adc] = v;
    } else {
        if (s->mwadc_offset[adc] == v) return false;
        s->mwadc_offset[adc] = v;
    }
    return true;
}

// Send pending level changes to the card (live while capturing), at most every 50 ms unless forced.
static void gui_ui_mwadc_apply_levels(gui_app_t *app, bool force)
{
    if (!s_mw_apply_pending) return;
    const double now = GetTime();
    if (!force && now - s_mw_last_apply < 0.05) return;
    s_mw_apply_pending = false;
    s_mw_last_apply = now;
    if (app->is_capturing) gui_mwadc_apply_settings(app);
}

static bool gui_ui_mwadc_slider_from_mouse(gui_app_t *app, int id)
{
    Clay_ElementData track = Clay_GetElementData(CLAY_IDI("MwadcTrack", id));
    int adc, lo, hi, cur;
    if (!track.found || track.boundingBox.width <= 1.0f || !gui_ui_mwadc_slider(app, id, &adc, &lo, &hi, &cur))
        return false;
    // Same mapping as the knob (render_mwadc_slider): its centre spans the track minus its width.
    const float span = track.boundingBox.width > 8.0f ? track.boundingBox.width - 8.0f : track.boundingBox.width;
    float t = (gui_ui_get_mouse_position().x - track.boundingBox.x - 4.0f) / span;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    return gui_ui_mwadc_slider_set(app, id, lo + (int)lround((double)t * (hi - lo)));
}

static void render_mwadc_slider(gui_app_t *app, int id, const char *label, const char *value_text,
                                const char *readout, bool readout_warn, const char *help)
{
    int adc, lo, hi, val;
    if (!gui_ui_mwadc_slider(app, id, &adc, &lo, &hi, &val)) return;
    const float frac = (float)(val - lo) / (hi > lo ? (float)(hi - lo) : 1.0f);
    Clay_ElementData prev = Clay_GetElementData(CLAY_IDI("MwadcTrack", id));
    const float track_w = prev.found ? prev.boundingBox.width : 0.0f;
    const float knob_w = 8.0f;
    const bool dragging = s_mw_drag == id;
    const bool at_default = val == gui_ui_mwadc_slider_default(app, id);
    CLAY(CLAY_IDI("MwadcSlider", id), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) }, .layoutDirection = CLAY_TOP_TO_BOTTOM, .childGap = 3 } }) {
        CLAY(CLAY_IDI("MwadcSlHead", id), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) }, .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = 8 } }) {
            CLAY(CLAY_IDI("MwadcSlLabel", id), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) } } }) {
                CLAY_TEXT(make_string(label), CLAY_TEXT_CONFIG({ .fontSize = FONT_SIZE_NORMAL, .textColor = to_clay_color(COLOR_TEXT) }));
            }
            CLAY_TEXT(make_string(value_text), CLAY_TEXT_CONFIG({ .fontSize = FONT_SIZE_NORMAL, .fontId = 1, .textColor = to_clay_color(COLOR_TEXT), .wrapMode = CLAY_TEXT_WRAP_NONE }));
        }
        CLAY(CLAY_IDI("MwadcSlRow", id), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(22) }, .layoutDirection = CLAY_LEFT_TO_RIGHT, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER }, .childGap = 6 } }) {
            CLAY(CLAY_IDI("MwadcMinus", id), { .layout = { .sizing = { CLAY_SIZING_FIXED(22), CLAY_SIZING_FIXED(22) }, .childAlignment = { .x = CLAY_ALIGN_X_CENTER, .y = CLAY_ALIGN_Y_CENTER } }, .backgroundColor = to_clay_color(COLOR_BUTTON), .cornerRadius = CLAY_CORNER_RADIUS(4) }) {
                CLAY_TEXT(CLAY_STRING("-"), CLAY_TEXT_CONFIG({ .fontSize = FONT_SIZE_NORMAL, .textColor = to_clay_color(COLOR_TEXT) }));
            }
            // Fill | knob | rest, all in the layout flow (no floating elements: those escape the
            // dialog's scroll clip and show below the fold).
            CLAY(CLAY_IDI("MwadcTrack", id), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(18) }, .layoutDirection = CLAY_LEFT_TO_RIGHT, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
                const float w = track_w > knob_w ? track_w - knob_w : 0.0f;
                const Color empty = { 25, 25, 30, 255 };
                // A signed range (the offsets) fills from 0, the centre; the others from the left.
                const float f0 = lo < 0 && hi > 0 ? (float)(0 - lo) / (float)(hi - lo) : 0.0f;
                const float a = frac < f0 ? frac : f0, b = frac < f0 ? f0 : frac; // filled span [a, b]
                if (w * a >= 1.0f)
                    CLAY(CLAY_IDI("MwadcRestL", id), { .layout = { .sizing = { CLAY_SIZING_FIXED(w * a), CLAY_SIZING_FIXED(12) } }, .backgroundColor = to_clay_color(empty) }) {}
                if (frac >= f0 && w * (b - a) >= 1.0f)
                    CLAY(CLAY_IDI("MwadcFill", id), { .layout = { .sizing = { CLAY_SIZING_FIXED(w * (b - a)), CLAY_SIZING_FIXED(12) } }, .backgroundColor = to_clay_color(COLOR_BUTTON_ACTIVE) }) {}
                if (track_w > knob_w) {
                    CLAY(CLAY_IDI("MwadcKnob", id), {
                        .layout = { .sizing = { CLAY_SIZING_FIXED(knob_w), CLAY_SIZING_FIXED(18) } },
                        .backgroundColor = to_clay_color(dragging ? COLOR_METER_YELLOW : COLOR_TEXT),
                        .cornerRadius = CLAY_CORNER_RADIUS(3)
                    }) {}
                }
                if (frac < f0 && w * (b - a) >= 1.0f)
                    CLAY(CLAY_IDI("MwadcFill", id), { .layout = { .sizing = { CLAY_SIZING_FIXED(w * (b - a)), CLAY_SIZING_FIXED(12) } }, .backgroundColor = to_clay_color(COLOR_BUTTON_ACTIVE) }) {}
                CLAY(CLAY_IDI("MwadcRest", id), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(12) } }, .backgroundColor = to_clay_color(empty) }) {}
            }
            CLAY(CLAY_IDI("MwadcPlus", id), { .layout = { .sizing = { CLAY_SIZING_FIXED(22), CLAY_SIZING_FIXED(22) }, .childAlignment = { .x = CLAY_ALIGN_X_CENTER, .y = CLAY_ALIGN_Y_CENTER } }, .backgroundColor = to_clay_color(COLOR_BUTTON), .cornerRadius = CLAY_CORNER_RADIUS(4) }) {
                CLAY_TEXT(CLAY_STRING("+"), CLAY_TEXT_CONFIG({ .fontSize = FONT_SIZE_NORMAL, .textColor = to_clay_color(COLOR_TEXT) }));
            }
            // Reset to the default (dimmed while already there).
            CLAY(CLAY_IDI("MwadcReset", id), { .layout = { .sizing = { CLAY_SIZING_FIXED(22), CLAY_SIZING_FIXED(22) }, .childAlignment = { .x = CLAY_ALIGN_X_CENTER, .y = CLAY_ALIGN_Y_CENTER } }, .backgroundColor = to_clay_color(at_default ? ui_disabled_color(COLOR_BUTTON) : COLOR_BUTTON), .cornerRadius = CLAY_CORNER_RADIUS(4) }) {
                CLAY_TEXT(CLAY_STRING("\xE2\x8E\x8C") /* U+238C undo symbol */, CLAY_TEXT_CONFIG({ .fontSize = FONT_SIZE_NORMAL, .textColor = to_clay_color(at_default ? ui_disabled_color(COLOR_TEXT) : COLOR_TEXT) }));
            }
        }
        if (readout && readout[0])
            CLAY_TEXT(make_string(readout), CLAY_TEXT_CONFIG({ .fontSize = FONT_SIZE_STATS, .textColor = to_clay_color(readout_warn ? COLOR_METER_YELLOW : COLOR_TEXT) }));
        CLAY_TEXT(make_string(help), CLAY_TEXT_CONFIG({ .fontSize = FONT_SIZE_STATS, .textColor = to_clay_color(MW_TEXT_HELP) }));
    }
}

// CH A / CH B tabs over the per-channel levels: always shown, B disabled while it is off.
// Clay has no tab widget: the look comes from per-side borders. The selected tab is open at the
// bottom and has the dialog's background, so it flows into the bordered body below
// (render_mwadc_levels); the other tabs are recessed. The body has a full, rounded border; under
// the selected tab a 1 px floating patch in the background colour hides the body's top line.
#define MW_TAB_LINE (Color){ 110, 110, 125, 255 }
#define MW_TAB_IDLE (Color){ 30, 30, 36, 255 }

static void render_mwadc_level_tabs(const gui_app_t *app, int tab)
{
    static char lbl[2][32];
    const Clay_Color line = to_clay_color(MW_TAB_LINE);
    CLAY(CLAY_ID("MwadcTabs"), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) }, .layoutDirection = CLAY_LEFT_TO_RIGHT, .childAlignment = { .y = CLAY_ALIGN_Y_BOTTOM } } }) {
        // Room for the body's rounded top-left corner before the first tab.
        CLAY(CLAY_ID("MwadcTabLead"), { .layout = { .sizing = { CLAY_SIZING_FIXED(8), CLAY_SIZING_FIXED(30) } } }) {}
        for (int ch = 0; ch < 2; ch++) {
            const int adc = gui_mwadc_channel_adc(app, ch);
            if (adc >= 0) snprintf(lbl[ch], sizeof(lbl[ch]), "CH %c (ADC%d)", ch ? 'B' : 'A', adc);
            else snprintf(lbl[ch], sizeof(lbl[ch]), "CH %c (off)", ch ? 'B' : 'A');
            const bool on = adc >= 0, sel = ch == tab;
            const Clay_ElementId id = CLAY_IDI("MwadcTab", ch);
            const Color bg = sel ? COLOR_PANEL_BG : (on && Clay_PointerOver(id)) ? COLOR_BUTTON : MW_TAB_IDLE;
            const Color fg = !on ? ui_disabled_color(COLOR_TEXT) : COLOR_TEXT;
            if (ch)
                CLAY(CLAY_ID("MwadcTabGap"), { .layout = { .sizing = { CLAY_SIZING_FIXED(3), CLAY_SIZING_FIXED(30) } } }) {}
            CLAY(id, {
                .layout = { .sizing = { CLAY_SIZING_FIXED(150), CLAY_SIZING_FIXED(sel ? 30 : 27) }, .childAlignment = { .x = CLAY_ALIGN_X_CENTER, .y = CLAY_ALIGN_Y_CENTER } },
                .backgroundColor = to_clay_color(bg),
                .cornerRadius = { 5, 5, 0, 0 },
                .border = { .color = line, .width = { .left = 1, .right = 1, .top = 1 } }
            }) {
                CLAY_TEXT(make_string(lbl[ch]), CLAY_TEXT_CONFIG({ .fontSize = FONT_SIZE_NORMAL, .textColor = to_clay_color(fg), .wrapMode = CLAY_TEXT_WRAP_NONE }));
                // Opens the selected tab into the body: covers the body's top line between its sides.
                if (sel)
                    CLAY(CLAY_ID("MwadcTabJoin"), {
                        .layout = { .sizing = { CLAY_SIZING_FIXED(148), CLAY_SIZING_FIXED(1) } },
                        .floating = { .attachTo = CLAY_ATTACH_TO_PARENT, .offset = { 1, 0 }, .zIndex = MW_Z + 1,
                                      .clipTo = CLAY_CLIP_TO_ATTACHED_PARENT, .pointerCaptureMode = CLAY_POINTER_CAPTURE_MODE_PASSTHROUGH,
                                      .attachPoints = { .element = CLAY_ATTACH_POINT_LEFT_TOP, .parent = CLAY_ATTACH_POINT_LEFT_BOTTOM } },
                        .backgroundColor = to_clay_color(COLOR_PANEL_BG)
                    }) {}
            }
        }
        CLAY(CLAY_ID("MwadcTabFill"), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(30) } } }) {}
    }
}

static int mw_level_tab(const gui_app_t *app)
{
    return s_level_tab == 1 && gui_mwadc_channel_adc(app, 1) >= 0 ? 1 : 0;
}

static void render_mwadc_levels(gui_app_t *app)
{
    static char afe_val[48], afe_ro[96];
    static char gain_val[32], gain_ro[96], gain_help[420], off_val[32], off_ro[128];
    const int afe = gui_mwadc_afe_gain_of(app);
    // Relative to 31 (the default, most sensitive): the formula's absolute value there is 0.999.
    const double sens = gui_mwadc_afe_sensitivity(afe) / gui_mwadc_afe_sensitivity(31);
    snprintf(afe_val, sizeof(afe_val), "%d (0x%02X)", afe, afe);
    snprintf(afe_ro, sizeof(afe_ro), "sensitivity x%.3f (%.1f dB), input range x%.2f%s", sens,
             afe == 31 ? 0.0 : 20.0 * log10(sens), 1.0 / sens,
             afe == 31 ? " (normal, most sensitive)" : afe == 0 ? " (widest)" : "");

    render_mwadc_group("LEVELS (in signal order: input offset -> analog gain -> ADC -> digital offset -> digital gain)");

    render_mwadc_slider(app, MW_SL_AFE, "1. Analog gain (all channels)", afe_val, afe_ro, false,
        "Before the ADCs, shared by all inputs. It only attenuates: 31 (the default) is the most sensitive "
        "setting. Lower values widen the input range (up to ~1.9x at 0) for signals that would otherwise clip "
        "the ADC, but also raise the noise floor. Use this only if you cannot attenuate the signal before the "
        "input, keep it at 31 otherwise.");

    const int ch = mw_level_tab(app);
    const int adc = gui_mwadc_channel_adc(app, ch); // >= 0: the tab falls back to A, which always has an input
    if (adc < 0) return;
    const int g = gui_mwadc_gain_of(app, adc), c = gui_mwadc_centre_of(app, adc);
    double lo, hi, span, code_bits, enob, rail_lo, rail_hi;
    gui_mwadc_adc_window(adc, g, c, &lo, &hi);
    // The ADC's own range: the window at the minimum gain, centred.
    gui_mwadc_adc_window(adc, gui_mwadc_gain_min(adc), 2048, &rail_lo, &rail_hi);
    gui_mwadc_effective_bits(adc, g, c, gui_mwadc_link_bits(app), &span, &code_bits, &enob);
    const bool cut_lo = lo > rail_lo + 0.5, cut_hi = hi < rail_hi - 0.5;

    const int o = gui_mwadc_offset_of(app, adc);
    snprintf(off_val, sizeof(off_val), "%+.2f", o / 4.0);
    if (cut_lo && cut_hi)
        snprintf(off_ro, sizeof(off_ro), "Output shows ADC codes %.0f..%.0f: codes below and above are cut off", lo, hi);
    else if (cut_lo || cut_hi)
        snprintf(off_ro, sizeof(off_ro), "Output shows ADC codes %.0f..%.0f: codes %s %.0f are cut off", lo, hi,
                 cut_lo ? "below" : "above", cut_lo ? lo : hi);
    else
        snprintf(off_ro, sizeof(off_ro), "Output shows ADC codes %.0f..%.0f", lo, hi);
    snprintf(gain_val, sizeof(gain_val), "x%.4f (0x%03X)", g / 256.0, g);
    snprintf(gain_ro, sizeof(gain_ro), "Effective %.1f bits based on current settings", enob);
    snprintf(gain_help, sizeof(gain_help),
             "Zooms in on the ADC range around the output's middle: on the ADC's 12-bit data, before the driver's cut to "
             "10 bits, so it has access to a small amount of extra resolution. Use only if you don't have enough "
             "analog gain or amplification before the Magewell's input, leave it on x%.1f (the minimum) otherwise.",
             gui_mwadc_gain_min(adc) / 256.0);

    // Tabs and body without a gap, so the selected tab joins the body.
    CLAY(CLAY_ID("MwadcTabbed"), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) }, .layoutDirection = CLAY_TOP_TO_BOTTOM } }) {
        render_mwadc_level_tabs(app, ch);
        // The tab body: a full rounded border (the selected tab's patch opens its top under the tab).
        CLAY(CLAY_ID("MwadcTabBody"), {
            .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) }, .layoutDirection = CLAY_TOP_TO_BOTTOM, .padding = { 10, 10, 8, 10 }, .childGap = 6 },
            .cornerRadius = CLAY_CORNER_RADIUS(5),
            .border = { .color = to_clay_color(MW_TAB_LINE), .width = { .left = 1, .right = 1, .top = 1, .bottom = 1 } }
        }) {
            render_mwadc_slider(app, ch ? MW_SL_OFF_B : MW_SL_OFF_A, "2. Digital offset", off_val, off_ro, cut_lo || cut_hi,
                "Value to add / subtract from the ADC's output. This is only useful if you need to remove more DC "
                "offset than the analog input offset allows, or if using a digital gain value above 1x, where it "
                "can be used to centre the signal prior to gain.");
            render_mwadc_slider(app, ch ? MW_SL_GAIN_B : MW_SL_GAIN_A, "3. Digital gain", gain_val, gain_ro, false, gain_help);
        }
    }
}

//-----------------------------------------------------------------------------
// Menus (inputs, rate, low-pass, input offset)
//-----------------------------------------------------------------------------

// The k-th input the selected card has (its menu lists only those), or -1.
static int mw_card_input(const gui_app_t *app, int k)
{
    for (int i = 0; i < gui_mwadc_input_count; i++)
        if (gui_mwadc_input_on_card(app, i) && k-- == 0) return i;
    return -1;
}

static int mw_card_input_count(const gui_app_t *app)
{
    int n = 0;
    for (int i = 0; i < gui_mwadc_input_count; i++) n += gui_mwadc_input_on_card(app, i);
    return n;
}

static int mw_menu_open_row(void)
{
    for (int row = 0; row < MW_ROW_COUNT; row++)
        if (gui_dropdown_is_open(MW_DROPDOWN, (uint32_t)row)) return row;
    return -1;
}

// Rate menu rows: index of the i-th rate option offered for the current inputs (the 8-bit ones
// only with two channels), -1 past the end; or the count with i < 0.
static int mw_rate_row(const gui_app_t *app, int i)
{
    int n = 0;
    for (int k = 0; k < gui_mwadc_rate_option_count; k++) {
        if (!gui_mwadc_rate_option_shown(app, k)) continue;
        if (n == i) return k;
        n++;
    }
    return i < 0 ? n : -1;
}

static int mw_menu_count(const gui_app_t *app, int row)
{
    if (row == MW_ROW_IN_A) return mw_card_input_count(app);
    if (row == MW_ROW_IN_B) return mw_card_input_count(app) + 1; // option 0 = Off
    if (row == MW_ROW_RATE) return mw_rate_row(app, -1);
    if (row == MW_ROW_INOFF) return gui_mwadc_input_offset_choice_count;
    return gui_mwadc_aa_choice_count;
}

// Settings value of option i, and the current one.
static int mw_menu_value(const gui_app_t *app, int row, int i)
{
    if (row == MW_ROW_IN_A) return mw_card_input(app, i);
    if (row == MW_ROW_IN_B) return i == 0 ? -1 : mw_card_input(app, i - 1);
    if (row == MW_ROW_RATE) return mw_rate_row(app, i); // a gui_mwadc_rate_options index
    if (row == MW_ROW_INOFF) return gui_mwadc_input_offset_choices[i];
    return gui_mwadc_aa_choices[i];
}

static int mw_menu_current(const gui_app_t *app, int row)
{
    int ia, ib;
    gui_mwadc_effective_inputs(app, &ia, &ib);
    if (row == MW_ROW_RATE) return gui_mwadc_rate_option_current(app);
    if (row == MW_ROW_INOFF) return gui_mwadc_input_offset_of(app);
    return row == MW_ROW_IN_A ? ia : row == MW_ROW_IN_B ? ib : app->settings.mwadc_aa_mhz;
}

// Label of option i; false when it cannot be chosen (an input on the other channel's ADC, a rate
// these inputs cannot sustain).
static bool mw_menu_label(const gui_app_t *app, int row, int i, char *dst, size_t n)
{
    const int v = mw_menu_value(app, row, i);
    if (row == MW_ROW_RATE) {
        // "<rate> <bits>", plus "(<share of the card's PCIe link>)" from MW_LINK_SHOWN on: near 100%
        // the card has little headroom to catch up after the system holds the capture up (mwadc
        // docs/11 §4). Lower shares are left out, to keep the list short.
        const gui_mwadc_rate_option_t *o = &gui_mwadc_rate_options[v];
        const bool ok = gui_mwadc_rate_option_usable(app, v);
        const int pct = (int)(gui_mwadc_rate_option_link_load(app, v) * 100.0 + 0.5);
        char bw[24] = "";
        if (pct >= MW_LINK_SHOWN) snprintf(bw, sizeof(bw), "  (%d%% PCIe b/w)", pct);
        snprintf(dst, n, "%.3f MSPS  %d-bit%s%s", o->hz / 1e6, o->bits, bw, ok ? "" : " - B off, A on ADC0");
        return ok;
    }
    if (row == MW_ROW_INOFF) {
        snprintf(dst, n, v ? "%+d" : "0", v);
        return true;
    }
    if (row == MW_ROW_AA) {
        if (v > 0) snprintf(dst, n, "%d MHz", v);
        else snprintf(dst, n, "Off");
        return true;
    }
    if (v < 0) {
        snprintf(dst, n, "Off");
        return true;
    }
    int ia, ib;
    gui_mwadc_effective_inputs(app, &ia, &ib);
    const int other = row == MW_ROW_IN_A ? ib : ia;
    const bool used = gui_mwadc_inputs_clash(other, v); // same ADC or same jack as the other channel
    if (used) snprintf(dst, n, "%s - CH %c", gui_mwadc_inputs[v].label, row == MW_ROW_IN_A ? 'B' : 'A');
    else snprintf(dst, n, "%s", gui_mwadc_inputs[v].label);
    return !used;
}

// The open menu, below its button (above it when there is no room), over the dialog.
static void render_mwadc_menu(const gui_app_t *app, int row)
{
    const Clay_ElementData btn = Clay_GetElementData(CLAY_IDI("MwadcButton", row));
    if (!btn.found) return;
    const int count = mw_menu_count(app, row);
    const float h = count * MW_MENU_ROW_H + 4.0f;
    const float mw_w = row == MW_ROW_RATE ? MW_RATE_MENU_W : MW_MENU_W;
    const float lw = (float)gui_ui_get_layout_width(), lh = (float)gui_ui_get_layout_height();
    float x = btn.boundingBox.x, y = btn.boundingBox.y + btn.boundingBox.height + 2.0f;
    if (y + h > lh - 4.0f) y = btn.boundingBox.y - h - 2.0f;
    if (y < 4.0f) y = 4.0f;
    if (x + mw_w > lw - 4.0f) x = lw - 4.0f - mw_w;
    if (x < 4.0f) x = 4.0f;
    const int cur = mw_menu_current(app, row);
    static char labels[16][64];
    CLAY(CLAY_ID("MwadcMenu"), {
        .layout = { .sizing = { CLAY_SIZING_FIXED(mw_w), CLAY_SIZING_FIXED(h) }, .layoutDirection = CLAY_TOP_TO_BOTTOM, .padding = { 0, 0, 2, 2 } },
        .floating = { .attachTo = CLAY_ATTACH_TO_ROOT, .offset = { x, y }, .zIndex = MW_Z + 2, .clipTo = CLAY_CLIP_TO_NONE,
                      .attachPoints = { .element = CLAY_ATTACH_POINT_LEFT_TOP, .parent = CLAY_ATTACH_POINT_LEFT_TOP } },
        .backgroundColor = to_clay_color(COLOR_PANEL_BG),
        .border = { .color = to_clay_color(COLOR_BUTTON_HOVER), .width = CLAY_BORDER_OUTSIDE(1) },
        .cornerRadius = CLAY_CORNER_RADIUS(3)
    }) {
        for (int i = 0; i < count && i < 16; i++) {
            const bool enabled = mw_menu_label(app, row, i, labels[i], sizeof(labels[i]));
            const Clay_ElementId id = CLAY_IDI("MwadcOpt", i);
            const bool selected = mw_menu_value(app, row, i) == cur;
            CLAY(id, { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(MW_MENU_ROW_H) }, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER }, .padding = { 8, 8, 0, 0 } },
                       .backgroundColor = to_clay_color(gui_dropdown_option_color(selected, enabled && Clay_PointerOver(id))) }) {
                CLAY_TEXT(make_string(labels[i]), CLAY_TEXT_CONFIG({ .fontSize = FONT_SIZE_DROPDOWN_OPT, .textColor = to_clay_color(enabled ? COLOR_TEXT : ui_disabled_color(MW_TEXT_HELP)), .wrapMode = CLAY_TEXT_WRAP_NONE }));
            }
        }
    }
}

// "40", "28.6": MSPS from kHz, without a trailing ".0".
static void mw_fmt_msps(char *dst, size_t n, double khz)
{
    snprintf(dst, n, "%.1f", khz / 1000.0);
    const size_t len = strlen(dst);
    if (len > 2 && strcmp(dst + len - 2, ".0") == 0) dst[len - 2] = 0;
}

// Channels (bit 0 = A, bit 1 = B) whose resampling would no longer go below `rate_khz`.
static unsigned mw_resample_conflicts(const gui_app_t *app, double rate_khz)
{
    const gui_settings_t *s = &app->settings;
    unsigned m = 0;
    if (s->enable_resample_a && s->resample_rate_a >= rate_khz - 0.5) m |= 1u;
    if (s->enable_resample_b && s->capture_b && gui_ui_mwadc_channel_b_on(app) && s->resample_rate_b >= rate_khz - 0.5)
        m |= 2u;
    return m;
}

static void mw_set_rate_option(gui_app_t *app, int v)
{
    app->settings.mwadc_rate_hz = gui_mwadc_rate_options[v].hz;
    app->settings.mwadc_bits = gui_mwadc_rate_options[v].bits;
    gui_settings_save(&app->settings);
}

// A rate at or below an enabled resample target turns that resampling off: ask first.
static bool mw_confirm_rate(gui_app_t *app, int v)
{
    const double khz = gui_mwadc_rate_options[v].hz / 1000.0;
    const unsigned m = mw_resample_conflicts(app, khz);
    if (!m) return false;
    const gui_settings_t *s = &app->settings;
    char to[32], ra[12], rb[12], rate[12], msg[256];
    mw_fmt_msps(ra, sizeof(ra), s->resample_rate_a);
    mw_fmt_msps(rb, sizeof(rb), s->resample_rate_b);
    mw_fmt_msps(rate, sizeof(rate), khz);
    if (m == 3u && strcmp(ra, rb) != 0) snprintf(to, sizeof(to), "%s / %s MSPS", ra, rb);
    else snprintf(to, sizeof(to), "%s MSPS", m & 1u ? ra : rb);
    snprintf(msg, sizeof(msg), "Resampling to %s is on, setting %s MSPS here will turn off resampling.", to, rate);
    s_rate_confirm = v;
    gui_popup_confirm("Turn off resampling?", msg, "OK", "Cancel", &s_rate_confirm);
    return true;
}

// The confirmation's answer: OK sets the rate and turns the conflicting resampling off.
static void mw_poll_rate_confirm(gui_app_t *app)
{
    if (s_rate_confirm < 0 || gui_popup_is_open()) return;
    const int v = s_rate_confirm;
    s_rate_confirm = -1;
    if (gui_popup_get_user_data() != &s_rate_confirm || gui_popup_get_result() != POPUP_RESULT_YES) return;
    if (mw_relock_locked(app) || !gui_ui_selected_device_is_mwadc(app)) return; // connected meanwhile
    const unsigned m = mw_resample_conflicts(app, gui_mwadc_rate_options[v].hz / 1000.0);
    if (m & 1u) app->settings.enable_resample_a = false;
    if (m & 2u) app->settings.enable_resample_b = false;
    mw_set_rate_option(app, v);
}

// A menu option was chosen: save it; the front end (low-pass, input offset) applies live.
static void mw_menu_choose(gui_app_t *app, int row, int i)
{
    gui_settings_t *s = &app->settings;
    const int v = mw_menu_value(app, row, i);
    if (v == mw_menu_current(app, row)) return;
    if (row == MW_ROW_RATE) {
        if (!mw_confirm_rate(app, v)) mw_set_rate_option(app, v);
        return;
    }
    if (row == MW_ROW_IN_A) s->mwadc_input_a = v;
    else if (row == MW_ROW_IN_B) s->mwadc_input_b = v;
    else if (row == MW_ROW_INOFF) s->mwadc_input_offset = v;
    else s->mwadc_aa_mhz = v;
    gui_settings_save(s);
    if (app->is_capturing && !mw_row_relocks(row)) gui_mwadc_apply_settings(app);
}

//-----------------------------------------------------------------------------
// Dialog
//-----------------------------------------------------------------------------

void gui_ui_mwadc_render_dialog(gui_app_t *app)
{
    if (!s_dialog_open || !gui_ui_selected_device_is_mwadc(app)) return;
    const gui_settings_t *s = &app->settings;
    static char in_a[32], in_b[32], aa[24], rate[32], inoff[16];
    int ia, ib;
    gui_mwadc_effective_inputs(app, &ia, &ib);
    snprintf(in_a, sizeof(in_a), "%s", gui_mwadc_inputs[ia].label);
    snprintf(in_b, sizeof(in_b), "%s", ib >= 0 ? gui_mwadc_inputs[ib].label : "Off");
    if (s->mwadc_aa_mhz > 0) snprintf(aa, sizeof(aa), "%d MHz", s->mwadc_aa_mhz);
    else snprintf(aa, sizeof(aa), "Off");
    const int io = gui_mwadc_input_offset_of(app);
    snprintf(inoff, sizeof(inoff), io ? "%+d" : "0", io);
    snprintf(rate, sizeof(rate), "%.3f MSPS %d-bit", gui_mwadc_effective_rate(app) / 1e6, gui_mwadc_link_bits(app));
    const bool locked = mw_relock_locked(app);
    const int open = mw_menu_open_row();
    // Two columns (inputs and front end | levels) when they fit, else one column that scrolls.
    const int w2 = gui_ui_modal_max_extent(gui_ui_get_layout_width(), MW_DIALOG_W2);
    const bool two_col = w2 >= MW_DIALOG_W2_MIN;
    const int w = two_col ? w2 : gui_ui_modal_max_extent(gui_ui_get_layout_width(), MW_DIALOG_W);
    const int max_h = gui_ui_modal_max_extent(gui_ui_get_layout_height(), MW_DIALOG_MAX_H);

    CLAY(CLAY_ID("MwadcBackdrop"), {
        .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0) } },
        .floating = { .attachTo = CLAY_ATTACH_TO_ROOT, .zIndex = MW_Z,
                      .attachPoints = { .element = CLAY_ATTACH_POINT_LEFT_TOP, .parent = CLAY_ATTACH_POINT_LEFT_TOP } },
        .backgroundColor = (Clay_Color){ 0, 0, 0, 140 }
    }) {}

    CLAY(CLAY_ID("MwadcDialog"), {
        .layout = { .sizing = { CLAY_SIZING_FIXED(w), CLAY_SIZING_FIT(.max = max_h) }, .layoutDirection = CLAY_TOP_TO_BOTTOM,
                    .padding = { 16, 16, 16, 16 }, .childGap = 12 },
        .floating = { .attachTo = CLAY_ATTACH_TO_ROOT, .zIndex = MW_Z + 1,
                      .attachPoints = { .element = CLAY_ATTACH_POINT_CENTER_CENTER, .parent = CLAY_ATTACH_POINT_CENTER_CENTER } },
        .backgroundColor = to_clay_color(COLOR_PANEL_BG),
        .cornerRadius = CLAY_CORNER_RADIUS(8)
    }) {
        // Header: title centred, a 28 px placeholder balancing the close button (as the GUI's other windows).
        CLAY(CLAY_ID("MwadcHeader"), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) }, .layoutDirection = CLAY_LEFT_TO_RIGHT, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER }, .childGap = 8 } }) {
            CLAY(CLAY_ID("MwadcHeaderBalance"), { .layout = { .sizing = { CLAY_SIZING_FIXED(28), CLAY_SIZING_FIXED(28) } } }) {}
            CLAY(CLAY_ID("MwadcHeaderSpacerL"), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0) } } }) {}
            CLAY_TEXT(CLAY_STRING("Magewell Settings"), CLAY_TEXT_CONFIG({ .fontSize = FONT_SIZE_TITLE, .textColor = to_clay_color(COLOR_TEXT) }));
            CLAY(CLAY_ID("MwadcHeaderSpacerR"), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0) } } }) {}
            CLAY(CLAY_ID("MwadcCloseButton"), { .layout = { .sizing = { CLAY_SIZING_FIXED(28), CLAY_SIZING_FIXED(28) }, .childAlignment = { .x = CLAY_ALIGN_X_CENTER, .y = CLAY_ALIGN_Y_CENTER } }, .backgroundColor = to_clay_color(COLOR_BUTTON), .cornerRadius = CLAY_CORNER_RADIUS(4) }) {
                CLAY_TEXT(CLAY_STRING("X"), CLAY_TEXT_CONFIG({ .fontSize = FONT_SIZE_NORMAL, .textColor = to_clay_color(COLOR_TEXT) }));
            }
        }

        CLAY(CLAY_ID("MwadcScroll"), {
            .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0) }, .layoutDirection = CLAY_TOP_TO_BOTTOM, .childGap = 6, .padding = { 0, 8, 0, 4 } },
            .clip = { .vertical = true, .childOffset = Clay_GetScrollOffset() }
        }) {
            CLAY(CLAY_ID("MwadcColumns"), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) }, .layoutDirection = two_col ? CLAY_LEFT_TO_RIGHT : CLAY_TOP_TO_BOTTOM, .childGap = two_col ? 24 : 6 } }) {
                CLAY(CLAY_ID("MwadcColLeft"), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) }, .layoutDirection = CLAY_TOP_TO_BOTTOM, .childGap = 6 } }) {
                    render_mwadc_group("INPUTS");
                    if (locked)
                        CLAY_TEXT(CLAY_STRING("Disconnect to change the inputs or the sample rate. The other settings apply live."),
                                  CLAY_TEXT_CONFIG({ .fontSize = FONT_SIZE_STATS, .textColor = to_clay_color(COLOR_METER_YELLOW) }));
                    render_mwadc_dropdown_row(MW_ROW_IN_A, in_a, open == MW_ROW_IN_A, locked, "Channel A",
                                              "ADC0 (Y, CVBS, S-Y) has 10 bits; ADC1/ADC2 have 9.");
                    render_mwadc_dropdown_row(MW_ROW_IN_B, in_b, open == MW_ROW_IN_B, locked, "Channel B",
                                              "2nd ADC channel. 3 channel capture is available with mwadc CLI");
                    render_mwadc_dropdown_row(MW_ROW_RATE, rate, open == MW_ROW_RATE, locked, "Sample rate",
                                              "Up to 100 MSPS with two channels (120 MSPS at 8 bits), 160 MSPS with one. "
                                              "Values which are close to saturating PCIe bandwidth may be less reliable.");

                    render_mwadc_group("ANALOG FRONT END");
                    render_mwadc_dropdown_row(MW_ROW_AA, aa, open == MW_ROW_AA, false, "Low-pass",
                                              "Analog low-pass before the ADCs, shared for all ADCs. Weak, and introduces a "
                                              "small amount of noise: an external LPF is recommended instead.");
                    render_mwadc_dropdown_row(MW_ROW_INOFF, inoff, open == MW_ROW_INOFF, false, "Input offset",
                                              "Analog DC shift before the ADCs, in ADC codes, shared for all ADCs. +120 (the "
                                              "default) puts an idle input near the middle of the ADC range; lower it if your "
                                              "signal clips at the top.");
                }
                CLAY(CLAY_ID("MwadcColRight"), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) }, .layoutDirection = CLAY_TOP_TO_BOTTOM, .childGap = 6 } }) {
                    render_mwadc_levels(app);
                }
            }
        }
    }
    if (open >= 0) render_mwadc_menu(app, open);
}

//-----------------------------------------------------------------------------
// Links from the capture settings
//-----------------------------------------------------------------------------

#define MW_LINK_COUNT 4

void gui_ui_mwadc_render_settings_link(int n, const char *before, const char *after)
{
    static char b[MW_LINK_COUNT][96], a[MW_LINK_COUNT][96];
    if (n < 0 || n >= MW_LINK_COUNT) return;
    snprintf(b[n], sizeof(b[n]), "%s", before ? before : "");
    snprintf(a[n], sizeof(a[n]), "%s", after ? after : "");
    const Clay_ElementId link = CLAY_IDI("MwadcLink", n);
    const Color fg = MW_TEXT_HELP;
    const Color link_fg = Clay_PointerOver(link) ? COLOR_TEXT : fg;
    CLAY(CLAY_IDI("MwadcLinkRow", n), { .layout = { .sizing = { CLAY_SIZING_FIT(0), CLAY_SIZING_FIT(0) }, .layoutDirection = CLAY_LEFT_TO_RIGHT, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
        if (b[n][0]) CLAY_TEXT(make_string(b[n]), CLAY_TEXT_CONFIG({ .fontSize = FONT_SIZE_STATS, .textColor = to_clay_color(fg), .wrapMode = CLAY_TEXT_WRAP_NONE }));
        // Clay text has no underline: a 1 px bar under the words.
        CLAY(link, { .layout = { .sizing = { CLAY_SIZING_FIT(0), CLAY_SIZING_FIT(0) }, .layoutDirection = CLAY_TOP_TO_BOTTOM } }) {
            CLAY_TEXT(CLAY_STRING("Magewell settings"), CLAY_TEXT_CONFIG({ .fontSize = FONT_SIZE_STATS, .textColor = to_clay_color(link_fg), .wrapMode = CLAY_TEXT_WRAP_NONE }));
            CLAY(CLAY_IDI("MwadcLinkLine", n), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1) } }, .backgroundColor = to_clay_color(link_fg) }) {}
        }
        if (a[n][0]) CLAY_TEXT(make_string(a[n]), CLAY_TEXT_CONFIG({ .fontSize = FONT_SIZE_STATS, .textColor = to_clay_color(fg), .wrapMode = CLAY_TEXT_WRAP_NONE }));
    }
}

//-----------------------------------------------------------------------------
// Resampling (capture settings) below the card's rate
//-----------------------------------------------------------------------------

// Resample targets offered with a Magewell card (kHz): those below its sample rate.
static const float s_mw_resample_khz[] = { 5000.0f, 10000.0f, 20000.0f, 28636.36f, 35795.45f, 40000.0f, 50000.0f, 80000.0f };
#define MW_RESAMPLE_COUNT ((int)(sizeof(s_mw_resample_khz) / sizeof(s_mw_resample_khz[0])))

float gui_ui_mwadc_rate_khz(const gui_app_t *app)
{
    return (float)(gui_mwadc_effective_rate(app) / 1000.0);
}

static bool mw_resample_ok(float khz, float rate_khz) { return khz < rate_khz - 0.5f; }

float gui_ui_mwadc_next_resample_khz(const gui_app_t *app, float current_khz)
{
    const float rate = gui_ui_mwadc_rate_khz(app);
    int n = 0, cur = -1;
    while (n < MW_RESAMPLE_COUNT && mw_resample_ok(s_mw_resample_khz[n], rate)) {
        if (fabsf(current_khz - s_mw_resample_khz[n]) < 1.0f) cur = n;
        n++;
    }
    if (n == 0) return s_mw_resample_khz[0];
    return s_mw_resample_khz[cur < 0 ? 0 : (cur + 1) % n];
}

// Highest preset below the card's rate.
static float mw_resample_below(float rate_khz)
{
    float best = s_mw_resample_khz[0];
    for (int i = 0; i < MW_RESAMPLE_COUNT; i++)
        if (mw_resample_ok(s_mw_resample_khz[i], rate_khz)) best = s_mw_resample_khz[i];
    return best;
}

// A resample rate at or above the card's rate would not resample at all (and the file name would
// still carry it): lower it to the highest preset below. Not while recording (the files are named).
static void mw_sync_linked_settings(gui_app_t *app)
{
    if (app->is_recording) return;
    gui_settings_t *s = &app->settings;
    const float rate = gui_ui_mwadc_rate_khz(app);
    bool changed = false;
    if (s->enable_resample_a && !mw_resample_ok(s->resample_rate_a, rate)) {
        s->resample_rate_a = mw_resample_below(rate);
        changed = true;
    }
    if (s->enable_resample_b && !mw_resample_ok(s->resample_rate_b, rate)) {
        s->resample_rate_b = mw_resample_below(rate);
        changed = true;
    }
    if (changed) gui_settings_save(s);
}

//-----------------------------------------------------------------------------
// Per frame and input
//-----------------------------------------------------------------------------

// True while a level slider is being dragged, or the mouse is pressed on one this frame: the main
// loop then turns off drag scrolling, so dragging a slider does not also scroll.
// Call after Clay_SetPointerState (it hit-tests against the previous frame's layout).
bool gui_ui_mwadc_blocks_drag_scroll(const gui_app_t *app)
{
    if (s_mw_drag >= 0) return true;
    if (!s_dialog_open || !IsMouseButtonPressed(MOUSE_LEFT_BUTTON) || !gui_ui_selected_device_is_mwadc(app)) return false;
    for (int id = 0; id < MW_SL_COUNT; id++)
        if (Clay_PointerOver(CLAY_IDI("MwadcTrack", id))) return true;
    return false;
}

static void mw_close_dialog(gui_app_t *app)
{
    gui_dropdown_close_all();
    s_dialog_open = false;
    gui_settings_save(&app->settings);
}

void gui_ui_mwadc_tick(gui_app_t *app)
{
    const bool mw = gui_ui_selected_device_is_mwadc(app);
    mw_poll_rate_confirm(app);
    const int open = mw_menu_open_row();
    // Escape belongs to the confirmation popup while it is up.
    const bool esc = IsKeyPressed(KEY_ESCAPE) && s_rate_confirm < 0 && !gui_popup_is_open();
    if (s_dialog_open && (!mw || esc)) {
        if (open >= 0 && mw) gui_dropdown_close_all(); // Escape closes the menu first
        else mw_close_dialog(app);
    } else if (open >= 0 && (!s_dialog_open || (mw_row_relocks(open) && mw_relock_locked(app)))) {
        gui_dropdown_close_all();
    }
    if (mw) mw_sync_linked_settings(app);
    if (s_mw_drag >= 0) {
        if (!IsMouseButtonDown(MOUSE_LEFT_BUTTON) || !s_dialog_open) {
            s_mw_drag = -1;
            gui_settings_save(&app->settings);
            gui_ui_mwadc_apply_levels(app, true);
            return;
        }
        if (gui_ui_mwadc_slider_from_mouse(app, s_mw_drag)) s_mw_apply_pending = true;
    }
    gui_ui_mwadc_apply_levels(app, s_mw_drag < 0);
}

// Click inside the open dialog (it takes every click).
static void mw_dialog_click(gui_app_t *app)
{
    // An open menu: an option chooses it, any other click closes the menu (and still acts).
    const int open = mw_menu_open_row();
    if (open >= 0) {
        for (int i = 0; i < mw_menu_count(app, open); i++) {
            if (!Clay_PointerOver(CLAY_IDI("MwadcOpt", i))) continue;
            char label[64];
            if (!mw_menu_label(app, open, i, label, sizeof(label))) return; // greyed out
            gui_dropdown_close_all();
            mw_menu_choose(app, open, i);
            return;
        }
        gui_dropdown_close_all();
        if (Clay_PointerOver(CLAY_ID("MwadcMenu")) || Clay_PointerOver(CLAY_IDI("MwadcButton", open))) return;
    }
    if (Clay_PointerOver(CLAY_ID("MwadcCloseButton")) || !Clay_PointerOver(CLAY_ID("MwadcDialog"))) {
        mw_close_dialog(app);
        return;
    }
    for (int row = 0; row < MW_ROW_COUNT; row++) {
        if (!Clay_PointerOver(CLAY_IDI("MwadcButton", row))) continue;
        if (mw_row_relocks(row) && mw_relock_locked(app))
            gui_app_set_status(app, "Disconnect to change the Magewell inputs or sample rate");
        else
            gui_dropdown_toggle(MW_DROPDOWN, (uint32_t)row);
        return;
    }
    for (int ch = 0; ch < 2; ch++) {
        if (!Clay_PointerOver(CLAY_IDI("MwadcTab", ch))) continue;
        if (gui_mwadc_channel_adc(app, ch) < 0) gui_app_set_status(app, "Channel B is off: select a Channel B input first");
        else s_level_tab = ch;
        return;
    }
    // Level sliders: [-]/[+] = one raw step (shift: 16), the track starts a drag
    // (gui_ui_mwadc_tick follows it, applies live and saves on release).
    const int step = (IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT)) ? 16 : 1;
    for (int id = 0; id < MW_SL_COUNT; id++) {
        int adc, lo, hi, val;
        if (!gui_ui_mwadc_slider(app, id, &adc, &lo, &hi, &val)) continue;
        bool changed;
        if (Clay_PointerOver(CLAY_IDI("MwadcReset", id))) changed = gui_ui_mwadc_slider_set(app, id, gui_ui_mwadc_slider_default(app, id));
        else if (Clay_PointerOver(CLAY_IDI("MwadcMinus", id))) changed = gui_ui_mwadc_slider_set(app, id, val - step);
        else if (Clay_PointerOver(CLAY_IDI("MwadcPlus", id))) changed = gui_ui_mwadc_slider_set(app, id, val + step);
        else if (Clay_PointerOver(CLAY_IDI("MwadcTrack", id))) {
            s_mw_drag = id;
            if (gui_ui_mwadc_slider_from_mouse(app, id)) s_mw_apply_pending = true;
            gui_ui_mwadc_apply_levels(app, true);
            return;
        } else continue;
        if (changed) {
            gui_settings_save(&app->settings);
            if (app->is_capturing) gui_mwadc_apply_settings(app);
        }
        return;
    }
}

bool gui_ui_mwadc_handle_click(gui_app_t *app)
{
    if (!gui_ui_selected_device_is_mwadc(app)) return false;
    if (s_dialog_open) {
        mw_dialog_click(app);
        return true;
    }
    if (!app->settings_panel_open) return false; // the links are in the capture settings
    for (int n = 0; n < MW_LINK_COUNT; n++) {
        if (Clay_PointerOver(CLAY_IDI("MwadcLink", n))) {
            gui_ui_mwadc_open_dialog();
            return true;
        }
    }
    return false;
}
