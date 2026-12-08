#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the production macOS rate-click handler without a window or hardware."""
import pathlib
import subprocess
import tempfile

root = pathlib.Path(__file__).resolve().parents[1]
source = (root / 'misrc_gui/ui/gui_ui.c').read_text()
start = source.index('static void gui_ui_cxadc_macos_cycle_rate(')
opening = source.index('{', start)
end, depth = opening + 1, 1
while depth:
    depth += (source[end] == '{') - (source[end] == '}')
    end += 1
function = source[start:end]
# The actual shared rate-box handler must route clicks to this implementation.
route = source[source.index('static void gui_ui_cxadc_cycle_rate('):]
assert 'gui_ui_cxadc_macos_cycle_rate(app, card_idx);' in route.split('#endif', 1)[0]
fixture = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef struct {
    bool enable_resample_a, enable_resample_b;
    float resample_rate_a, resample_rate_b;
    unsigned rf_bits_a, rf_bits_b;
} settings_t;
typedef struct { bool is_recording; settings_t settings; } gui_app_t;
static unsigned saves;
static uint32_t native_rate = 40000000;
static bool finalizing;
static char last_status[200];
static uint32_t gui_cxadc_macos_rate(void) { return native_rate; }
static bool gui_record_is_finalizing(void) { return finalizing; }
static void gui_settings_save(settings_t *settings) { (void)settings; ++saves; }
static void gui_app_set_status(gui_app_t *app, const char *text) {
    (void)app; snprintf(last_status, sizeof(last_status), "%s", text);
}
static void gui_ui_warn_low_rate(gui_app_t *app, float rate) { (void)app; (void)rate; }
'''
checks = r'''
int main(void) {
    gui_app_t app = {.settings = {.resample_rate_a = 40000, .resample_rate_b = 40000,
                                 .rf_bits_a = 8, .rf_bits_b = 8}};
    const float expected[] = {28000, 24000, 20000, 10000, 40000};
    for (unsigned i = 0; i < 5; ++i) {
        gui_ui_cxadc_macos_cycle_rate(&app, 0);
        assert(app.settings.resample_rate_a == expected[i]);
        assert(app.settings.enable_resample_a == (i != 4));
        assert(app.settings.resample_rate_b == 40000 && !app.settings.enable_resample_b);
        assert(app.settings.rf_bits_a == 8 && app.settings.rf_bits_b == 8);
        assert(native_rate == 40000000);
    }
    // Enabling resampling at the current 40 MSPS display still cycles properly.
    app.settings.enable_resample_b = true;
    for (unsigned i = 0; i < 4; ++i) gui_ui_cxadc_macos_cycle_rate(&app, 1);
    assert(app.settings.resample_rate_b == 10000 && app.settings.enable_resample_b);
    assert(app.settings.resample_rate_a == 40000 && !app.settings.enable_resample_a);
    assert(strstr(last_status, "native input remains 40 MSPS"));
    unsigned before = saves;
    app.is_recording = true;
    gui_ui_cxadc_macos_cycle_rate(&app, 1);
    assert(app.settings.resample_rate_b == 10000 && saves == before);
    app.is_recording = false; finalizing = true;
    gui_ui_cxadc_macos_cycle_rate(&app, 1);
    assert(app.settings.resample_rate_b == 10000 && saves == before);
    finalizing = false;
    gui_ui_cxadc_macos_cycle_rate(NULL, 0);
    gui_ui_cxadc_macos_cycle_rate(&app, -1);
    gui_ui_cxadc_macos_cycle_rate(&app, 2);
    assert(saves == before);
    native_rate = 28636363;
    app.settings.enable_resample_a = false;
    gui_ui_cxadc_macos_cycle_rate(&app, 0);
    assert(app.settings.resample_rate_a == 28000 && app.settings.enable_resample_a);
    app.settings.resample_rate_a = 10000;
    gui_ui_cxadc_macos_cycle_rate(&app, 0);
    assert(!app.settings.enable_resample_a);
    assert(app.settings.resample_rate_a < 28637 && app.settings.resample_rate_a > 28636);
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='cxadc-rate-ui-') as directory:
    p = pathlib.Path(directory)
    (p / 'test.c').write_text(fixture + function + checks)
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    str(p / 'test.c'), '-o', str(p / 'test')], check=True)
    subprocess.run([str(p / 'test')], check=True)
print('native macOS rate-click controls: PASS')
