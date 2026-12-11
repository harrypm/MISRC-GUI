#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the actual startup routing helper without hardware or elevation."""
import pathlib
import subprocess
import tempfile
root = pathlib.Path(__file__).resolve().parents[1]
source = (root / 'misrc_gui/core/misrc_gui.c').read_text()
start = source.index('static bool gui_macos_native_driver_launch(')
end = source.index('static int gui_macos_relaunch_as_admin_if_needed(', start)
fixture = r'''#include <assert.h>
#include <stdbool.h>
#include <string.h>
#include <strings.h>
static bool attached;
static bool gui_cxadc_macos_driver_available(void) { return attached; }
'''
checks = r'''
int main(void) {
 char *plain[] = {"MISRC"};
 char *native[] = {"MISRC", "--select-device", "[CXADC] CXADC Clockgen"};
 char *usb[] = {"MISRC", "--select-device", "MS2130"};
 char *number[] = {"MISRC", "--select-device", "0"};
 assert(!gui_macos_native_driver_launch(1, plain));
 assert(!gui_macos_native_driver_launch(3, native));
 attached = true;
 assert(gui_macos_native_driver_launch(1, plain));
 assert(gui_macos_native_driver_launch(3, native));
 assert(!gui_macos_native_driver_launch(3, usb));
 assert(!gui_macos_native_driver_launch(3, number));
 return 0;
}
'''
assert 'gui_macos_native_driver_launch(argc, argv)' in source[end:]
with tempfile.TemporaryDirectory() as temp:
    c = pathlib.Path(temp) / 'launch.c'
    exe = pathlib.Path(temp) / 'launch'
    c.write_text(fixture + source[start:end] + checks)
    subprocess.run(['cc', '-Wall', '-Wextra', '-Werror', str(c), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
