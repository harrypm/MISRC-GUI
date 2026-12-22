#include "../input/gui_cxadc_macos.h"
/*
 * MISRC GUI - Graphical Capture Interface
 *
 * Real-time waveform display and capture control using raylib + Clay UI
 *
 * Copyright (C) 2023-2026 Harry Munday, AlessandroAU, Stefan O, Vrunk11, machcnz
 * Licensed under GNU GPL v3 or later
 */

// Window title the native window is created with. On X11 this becomes the
// WM_CLASS class, which the desktop matches against StartupWMClass in the
// launcher, so it must stay version-independent. See the InitWindow() call.
#define MISRC_WINDOW_CLASS_TITLE "MISRC Capture"

// Clay UI library (header-only, implementation here)
#define CLAY_IMPLEMENTATION
#include "../ui/clay.h"

#include "raylib.h"
#include "rlgl.h"              // rlDrawRenderBatchActive (the modal frame flush)
#include "gui_win32_modal.h"   // Windows modal move/size render driver (no-op elsewhere)
#include "../assets/inter_font_data.h"
#include "../assets/misrc_icon_png_data.h"
#include "../assets/space_mono_font_data.h"

#if defined(__linux__) && !defined(__ANDROID__)
#include <stdio.h>             // fprintf (GPU rescue supervisor)
#include <sys/wait.h>          // waitpid (GPU rescue supervisor)
#include <time.h>              // nanosleep (GPU rescue supervisor)
#include <unistd.h>            // fork, execv (GPU rescue supervisor)
#include <errno.h>             // EINTR (GPU rescue supervisor)
#include <signal.h>            // signal forwarding (GPU rescue supervisor)

/* libX11 is linked on Linux; declared here because <X11/Xlib.h> clashes
 * with raylib's names (Font, Rectangle, ...). */
extern void *XOpenDisplay(const char *display_name);
extern int XCloseDisplay(void *display);

/* The supervisor's running child, for forwarding termination signals. */
static volatile pid_t s_rescue_child = 0;

static void rescue_forward_signal(int sig)
{
    if (s_rescue_child > 0) kill(s_rescue_child, sig);
}
#endif
#include "gui_app.h"
#include "gui_debug.h"     // --debug, --debug-log
#include "gui_updater.h"
#if !defined(__ANDROID__)
#include "../../misrc_capture/misrc_capture_cli.h"
#endif
#include "../ui/gui_ui.h"
#if defined(__ANDROID__)
#define GUI_ANDROID_VIEWPORT_IMPLEMENTATION
#include "gui_android_viewport.h"
#endif
#include "../input/gui_playback.h"
#include "../visualization/gui_text.h"
#include "../visualization/gui_wfm_panel.h"
#include "../visualization/gui_histogram_panel.h"   // --histogram
#include "../signal/gui_demod.h"   // --radio
#include "../visualization/gui_vectorscope_panel.h"
#include "../visualization/gui_hifi_panel.h"
#include "../visualization/gui_popout.h"
#include "../processing/gui_hifi34.h"
#include "../input/gui_source_meta.h"
#include "../signal/gui_rf_scopes.h"
#include "../visualization/gui_spectrogram.h"
#include "../signal/gui_cvbs.h"   // gui_video_panel_sync_source (field step)
#include "../input/gui_cut_markers.h"   // --markers preset
#include "../visualization/gui_oscilloscope.h"   // --wave
#include "../input/gui_capture.h"
#include "../input/gui_device_sim.h"   // --simulate-device
#include "../input/gui_simulated.h"    // gui_simulated_bind_app
#if defined(_WIN32) && defined(ENABLE_MWADC)
#include "../input/gui_mwadc_bundle.h"  // mwadc_ffi.dll inside MISRC.exe
#endif
#ifdef ENABLE_MWADC
#include "../input/gui_mwadc.h"
#include "../ui/gui_ui_mwadc.h"
#endif
#include "../processing/gui_extract.h"
#include "../signal/gui_cvbs.h"
#include "../visualization/gui_panel.h"
#include "../ui/gui_dropdown.h"
#include "../ui/gui_popup.h"
#include "../output/gui_record.h"
#include "../output/gui_audio.h"
#include "../net/gui_net.h"
#include "../net/gui_monitor_audio.h"
#include "../net/gui_monitor_transport.h"
#include "../../common/threading.h"
#include "../../common/utf8_argv.h"
#include "version.h"
#include "gui_font.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <ctype.h>
#include <limits.h>

/* Stop callout: another capture app on this machine stopped its recording.
 * With "Follow external stop" on, this recording stops too (reason
 * external). A stop while not recording is only noted for the timer window. */
static void misrc_poll_stop_callout(gui_app_t *app) {
    char who[GUI_STOP_CALLOUT_WORD], why[GUI_STOP_CALLOUT_WORD];
    if (!gui_stop_callout_app_take_stop(who, why)) return;
    bool follow = app->settings.stop_callout_follow && app->is_recording;
    gui_stop_callout_app_set_last(who, why, follow);
    fprintf(stderr, "[STOP-CALLOUT] %s stopped (reason %s)%s\n", who, why,
            follow ? ": stopping recording" : (app->is_recording ? ": not followed (Follow external stop is off)" : ""));
    if (!follow) return;
    char msg[160];
    snprintf(msg, sizeof(msg), "Stop callout: %s stopped (reason %s); stopping recording", who, why);
    gui_record_log_capture_event(app, "INFO", msg, GUI_ERROR_CLASS_NONE, 0);
    gui_app_stop_recording_for(app, GUI_STOP_REASON_EXTERNAL);
    snprintf(msg, sizeof(msg), "Recording stopped with %s (%s)", who, why);
    gui_app_set_status(app, msg);
}

#if defined(__linux__) && !defined(__ANDROID__)
#include <signal.h>
#endif
#if defined(__APPLE__)
#include <unistd.h>
#include <spawn.h>
#include <sys/wait.h>
#include <mach-o/dyld.h>
extern char **environ;
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOGDI
#define NOGDI
#endif
#ifndef NOUSER
#define NOUSER
#endif
#include <windows.h>
#endif

#ifndef MIRSC_TOOLS_VERSION
#define MIRSC_TOOLS_VERSION "dev"
#endif

// Global exit flag (shared with capture thread)
volatile atomic_int do_exit = 0;

// Font array for Clay
// Index 0: Inter (general UI), Index 1: Space Mono (monospace sections)
#define FONT_COUNT 2
#define UI_FONT_ATLAS_SIZE 64
static Font fonts[FONT_COUNT];

// --debug / --debug-log (core/gui_debug.h): set once at the top of main().
static bool s_debug_mode = false;

// Clay error handler
void clay_error_handler(Clay_ErrorData error) {
    fprintf(stderr, "Clay Error: %s\n", error.errorText.chars);
}
static void print_usage(const char *program_name) {
    fprintf(stdout,
            "MISRC GUI %s\n"
            "Usage:\n"
            "  %s [--help] [--version] [--smoke-test] [--debug] [--debug-log <file>] [--debug-view]\n"
            "     [--config <path>] [--auto-connect]\n"
            "     [--select-device <index-or-name>] [--simulate-device <kind>]\n"
            "     [--auto-capture] [--auto-record <seconds>]\n"
            "     [--check-update] [--update-dry-run] [--install-update [--yes]]\n"
            "     [--update-manifest <url-or-path>]\n"
            "\n"
            "Headless update mode (the same pipeline as the in-app updater;\n"
            "prints key: value lines for humans and automated tests):\n"
            "--check-update  fetch the update manifest + latest release tag, print\n"
            "                them and exit 0 (prints update_available true/false).\n"
            "--update-dry-run  also resolve this platform's asset URL, the running\n"
            "                executable, the updates dir and the archive path; no\n"
            "                download, nothing is replaced.\n"
            "--install-update  perform the confirmed self-update: download, archive\n"
            "                the old binary by rename (never deleted), install the\n"
            "                new one in place. Requires --yes (the CLI confirmation).\n"
            "--update-manifest <url-or-path>  use this manifest source instead of the\n"
            "                compiled-in raw URL: an https URL, http://127.0.0.1 (loopback\n"
            "                only, for automated tests), or a local file path.\n"
            "--yes           explicit confirmation for --install-update.\n"
            "\n"
            "No arguments launch the GUI.\n"
            "--debug    debug mode: every verbose log and trace of the program, raylib's\n"
            "           log and, on Windows, a console window to show them. Starts with\n"
            "           the version, the system and the settings file in use.\n"
            "           Guide: docs/DEBUGGING.md\n"
            "--debug-log <file>  debug mode with all of that written to <file> instead\n"
            "           (started empty on each run). The way to keep the output on\n"
            "           macOS, where the program restarts itself with administrator\n"
            "           rights, and from a Windows shortcut.\n"
            "--debug-view  raylib's log and the Windows console only (older, narrower).\n"
            "--config <path> loads settings from <path> instead of the default\n"
            "           location (useful for automated GUI testing).\n"
            "--select-device <sel> pick the capture device at launch: a\n"
            "           device-list index, or a case-insensitive name substring\n"
            "           (first match). Exits 1 if nothing matches. Needed for\n"
            "           automated runs: startup otherwise prefers hsdaoh > MISRC\n"
            "           Clockgen > CXADC.\n"
            "--simulate-device <kind>[+drops][+armfail] list a device that is not\n"
            "           attached, to check its UX without the hardware. It runs the\n"
            "           device's real backend on synthetic samples. Repeatable.\n"
            "           Linux and macOS builds. Kinds: magewell (= magewell-hdmi),\n"
            "           magewell-dvi, magewell-aio, magewell-dual-dvi, magewell-nosdk.\n"
            "           +drops loses a frame about every 10 s; +armfail fails arming.\n"
            "           cxadc (Linux): a CX2388x card on /dev/cxadcN carrying Test Gen\n"
            "           tape RF; +pal|+ntsc, +vhs|+svhs|+betamax|+video8|+hi8, +40m\n"
            "           (40 MHz crystal mod). Default NTSC VHS, 28.6 MHz crystal.\n"
            "           cxadc-clockgen (Linux): two cxadc cards + simulated CXADC ADC\n"
            "           ClockGen audio (cxadc modifiers apply).\n"
            "           Stand-ins, listed under the real type and Mode but fed by Test\n"
            "           Gen, not the USB backend: misrc (= hsdaoh), fx3, ddd, rtlsdr;\n"
            "           misrc-clockgen and ddd-clockgen (Linux) add the clockgen audio\n"
            "           through the real ALSA backend code on a simulated card.\n"
            "--gen-system <system> preload the Test Gen system: pal|ntsc|secam|\n"
            "           mesecam (or 0-3). Mirrors the waveform Gen button; the\n"
            "           decoders follow at startup (MESECAM: composite decodes\n"
            "           SECAM, RF preview starts MESECAM).\n"
            "--gen-format <format> preload the Test Gen tape format: vhs|svhs|\n"
            "           betamax|video8|hi8 (or 0-4). Mirrors the Fmt button on\n"
            "           FM RF waveform panels (the RF modulation family).\n"
            "--panel-view <a|b>:<v>[,<v>[,<v>,<v>]] set a channel's panel view(s) at\n"
            "           launch: waveform|fft|video|hifi|vector|wfm|histogram|spectro|radio\n"
            "           (waterfall = spectro with Dir Vertical). One view = single\n"
            "           panel, two = split, four = quad (2x2: left, right, bottom-left,\n"
            "           bottom-right); four + ',full' = Quad Full (the grid over both\n"
            "           channel rows). Repeatable for both channels.\n"
            "--wfm <key=value,...> launch state of WFM (waveform monitor) panels:\n"
            "           channel=y|yc|c, range=active|frame, units=ire|mv,\n"
            "           phosphor=on|off, intensity=0.1..10, system=auto|pal|ntsc|\n"
            "           secam (any subset; defaults y, active, ire, off, 3.0, auto).\n"
            "--histogram <key=value,...> launch state of Histogram panels:\n"
            "           mode=amplitude|parade (Parade = R / G / B raster of the\n"
            "           channel's Video panel picture), channel=rgb|r|g|b|w\n"
            "           (w = luma), area=active|full, range=8|10 (8-bit 0..255 /\n"
            "           10-bit 0..1023 scale), bins=64..4096 (any subset;\n"
            "           defaults parade, rgb, active, 8, 4096).\n"
            "--popout <a|b>:<left|right|bottom-left|bottom-right>[,...] open those\n"
            "           panels in pop-out windows (bottom-* = the Quad bottom row)\n"
            "           (own window per panel, any screen, F11 = fullscreen).\n"
            "--hifi <key=value,...> Hi-Fi audio decode on CH3/4 + HiFi panels:\n"
            "           decode=off|auto|pal|ntsc|beta|8mm-pal|8mm-ntsc (the Decoder\n"
            "           button; off default),\n"
            "           src=auto|a|b (RF channel; auto = carrier probe),\n"
            "           fmt=auto|pal|ntsc|beta|8mm-pal|8mm-ntsc (auto = VHS PAL / NTSC\n"
            "           carrier pair; 8mm = Video8 / Hi8 AFM in the video RF),\n"
            "           span=10|20|50|100|250|500|1000|2000 (HiFi panel ms).\n"
            "--vector <key=value,...> launch state of Vector (vectorscope) panels:\n"
            "           mode=standard|advanced, lines=active|whole|burst|porch\n"
            "           (porch: SECAM's burst window), field=active|whole,\n"
            "           graticule=75|100|both|off,\n"
            "           plot=points|density, colour=mono|multi|blend, trace=on|off,\n"
            "           intensity=1..10, system=auto|pal|ntsc|secam (any subset;\n"
            "           defaults standard, whole, active, 75, points, mono, on, 3,\n"
            "           auto; lines/field apply to the Advanced mode).\n"
            "--spectro <key=value,...> launch state of Spectro panels:\n"
            "           dir=horizontal|vertical (readout direction: time across,\n"
            "           newest right / time down, newest top - the former\n"
            "           Waterfall), palette=phosphor|heat, span=1field|1frame|\n"
            "           2frames|3frames|5frames|10frames|25frames|1s|3s|10s|30s|60s\n"
            "           (the paused window; any subset; defaults horizontal,\n"
            "           heat, 1frame).\n"
            "--video-frame active|full  launch Frame of Video panels (default full)\n"
            "--titlebar app|system      Windows title bar: app colours (default) or system dark\n"
            "--radio <key=value,...> Radio panel: tune=<Hz> (tuning line: offset\n"
            "           from the I/Q centre, or the frequency on a real input; k / M\n"
            "           suffixes), input=auto|iq|real (auto: I/Q on an SDR, else\n"
            "           the panel's channel as a real signal), region=auto|eu|us|jp\n"
            "           (WFM de-emphasis 50 / 75 us + AM 9 / 10 kHz raster; saved),\n"
            "           range=1..6 (real input: RF zone, e.g. 5 = 80-100 MHz at 40 MSPS;\n"
            "           tune=95.2M picks it by itself), zoom=1|2|4|8|16|32 (spectrum\n"
            "           zoom around the tuning line; Ctrl + wheel; Shift = 100 Hz steps),\n"
            "           mode=wfm|nfm|am|usb|lsb, bw=auto|<Hz>, sql=off|<dBFS -100..-1>,\n"
            "           vol=0..2, out=12|34, and on an SDR: freq=<tuned MHz|Hz>,\n"
            "           band=fm|air|2m|marine|70cm|pmr, gain=auto|<dB>, agc=on|off,\n"
            "           rate=0.25M|1.024M|1.2M|1.536M|2.0M|2.048M|2.4M|2.56M|2.88M|3.2M\n"
            "           (above 2.56M many RTL-SDRs drop samples; all saved),\n"
            "           sweep=off|<lo>-<hi> (SDR wide view by retuning, e.g. 80M-100M)\n"
            "--rtl-layout on|off  first capture on an RTL-SDR sets CH1 to a single\n"
            "           Radio panel (default on)\n"
            "--name-hints on|off  player mode: a playback file's name picks its\n"
            "           channel's Video decoder (cvbs / rf, fm, vhs, beta, ld,\n"
            "           video8 / 8mm, hi8) and\n"
            "           TV system (pal / ntsc / secam / mesecam) on open (default on)\n"
            "--video <key=value,...> decoder mode of Video panels: decoder=cvbs|rf,\n"
            "           system=pal|ntsc|secam|mesecam, format=vhs|betamax|laserdisc|\n"
            "           video8|hi8|8mm (RF Preview; 8mm keeps its preset); overrides\n"
            "           the saved panel setup\n"
            "--video-fields frame|split|field  launch field view of Video panels\n"
            "           (Frame = woven frame, Split = the two fields stacked,\n"
            "           Field = the newest field stretched; the View button).\n"
            "--wave <key=value,...>  launch state of Waveform panels: zoom=<1..128>\n"
            "           (samples per pixel), lock=line|hs (paused player-mode Lock).\n"
            "--seek [a:|b:]<time>  player mode: move the playhead to <time> once\n"
            "           playback runs; <time> = hh:mm:ss[.fff], mm:ss or seconds\n"
            "           (the playback row's timecode). a: / b: = that channel only,\n"
            "           else every playing channel. With --auto-pause 0 it opens\n"
            "           paused there.\n"
            "--auto-pause <seconds>  pause playback once, that long after it starts\n"
            "           (the transport Pause; for paused-view automation).\n"
            "--markers <a|b>:in=<samples>,out=<samples>,menu=open|closed\n"
            "           cut markers (FLAC-Chop IN / OUT) for the first file that\n"
            "           channel plays, in real RF samples, and / or open its\n"
            "           marker menu (any subset). In the GUI: the [ | ] button\n"
            "           beside Play / Loop, or I / O at the playhead. Its Copy\n"
            "           FLAC-Chop command starts with FLAC-Chop's own path, found\n"
            "           where its releases install it (settings key flac_chop_path\n"
            "           overrides that).\n"
            "--auto-capture starts capture unattended ~1 s after launch (Local mode;\n"
            "           no --config required).\n"
            "--auto-record <seconds> runs a full unattended record cycle: start\n"
            "           capture, settle 2 s, record <seconds> seconds, wait for the\n"
            "           output file finalize, stop capture, exit 0 (exit 1 on\n"
            "           failure). Set overwrite_files true (or timestamped\n"
            "           auto-names) in the config so the overwrite confirmation\n"
            "           popup cannot stall the run. Progress is logged with\n"
            "           [AUTO] prefixes on stderr.\n"
#ifdef ENABLE_MWADC
            "mwadc_* config keys preload the Magewell settings dialog (levels:\n"
            "           mwadc_afe_gain, mwadc_offset0..2, mwadc_gain0..2).\n"
#endif
            "\n"
            "Positional playback files (no flag needed):\n"
            "  %s <rf-file> [<file2> ...]   loads playback files at launch through\n"
            "           the same content-classifying pipeline as drag-and-drop\n"
            "           (RF files -> channel A by default, audio-rate file -> the\n"
            "           monitor source) and starts playback. Works on every\n"
            "           platform - including macOS while elevated, where Finder\n"
            "           drag-and-drop cannot land in the root-owned window.\n"
            "\n"
            "Headless network server (Linux):\n"
            "  --headless-server [--config <path>] [--select-device <selector>]\n"
            "       One headless Server: legacy RF streams and MISRC-M/2 monitor\n"
            "       status/control/preview on the same TCP port.\n"
            "\n"
            "Headless CLI capture mode:\n"
            "  Pass any capture option (e.g. --device-list, -a FILE) to run this\n"
            "  binary as the full misrc_capture CLI without opening a window.\n"
            "  --device-list / --devices  list available capture devices and exit.\n"
            "\n",
            MIRSC_TOOLS_VERSION,
            program_name ? program_name : "misrc_gui",
            program_name ? program_name : "misrc_gui");
#if !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)
    /* Append the full misrc_capture CLI option list (single source of truth). */
    misrc_capture_print_usage();
#else
    fprintf(stdout, "(Headless CLI capture mode is not available in the Android or browser build.)\n");
#endif
}
// Headless update CLI (--check-update / --update-dry-run / --install-update):
// the same gui_updater pipeline the GUI's Releases Page / Install buttons use,
// runnable without a window and assertable by automated tests (the update_cli
// meson test drives all modes against a local test server; see
// misrc_tools/test/update_cli_test.py).
typedef enum {
    GUI_UPDATE_CLI_NONE = 0,
    GUI_UPDATE_CLI_CHECK,
    GUI_UPDATE_CLI_DRY_RUN,
    GUI_UPDATE_CLI_INSTALL,
} gui_update_cli_mode_t;

static int gui_run_update_cli(gui_update_cli_mode_t mode, const char *manifest_source, bool confirmed)
{
    const char *mode_name = (mode == GUI_UPDATE_CLI_CHECK) ? "check"
                          : (mode == GUI_UPDATE_CLI_DRY_RUN) ? "dry-run"
                          : "install";
    printf("update_mode: %s\n", mode_name);
    const char *source = (manifest_source && manifest_source[0]) ? manifest_source
                                                                 : GUI_UPDATER_MANIFEST_URL;
    printf("manifest_source: %s\n", source);

    gui_updater_manifest_t manifest;
    char manifest_error[GUI_UPDATER_ERROR_MAX] = {0};
    if (!gui_updater_load_manifest_from(source, &manifest,
                                        manifest_error, sizeof(manifest_error))) {
        printf("manifest: failed\n");
        printf("manifest_error: %s\n", manifest_error[0] ? manifest_error : "unknown error");
        return 1;
    }
    printf("manifest: ok\n");

    char latest_tag[GUI_UPDATER_TAG_MAX] = {0};
    char tag_error[GUI_UPDATER_ERROR_MAX] = {0};
    if (!gui_updater_fetch_latest_release_tag(manifest.tag_lookup_url,
                                              latest_tag, sizeof(latest_tag),
                                              tag_error, sizeof(tag_error))) {
        printf("tag_lookup: failed\n");
        printf("tag_error: %s\n", tag_error[0] ? tag_error : "unknown error");
        return 1;
    }
    printf("latest: %s\n", latest_tag);
    printf("current: %s\n", MIRSC_TOOLS_VERSION);
    /* Dev/unversioned builds are never comparable with a release tag: the
     * compare returns 0 (never "older"), and the flag below tells scripts
     * why no update is claimed for this binary. */
    bool current_comparable = gui_updater_version_is_comparable(MIRSC_TOOLS_VERSION);
    printf("current_comparable: %s\n", current_comparable ? "true" : "false");
    int cmp = gui_updater_compare_versions(MIRSC_TOOLS_VERSION, latest_tag);
    printf("update_available: %s\n", (cmp < 0 && current_comparable) ? "true" : "false");

    if (mode == GUI_UPDATE_CLI_CHECK) {
        return 0;
    }

    char asset_url[GUI_UPDATER_URL_MAX] = {0};
    char asset_name[192] = {0};
    if (!gui_updater_build_asset_url(&manifest, latest_tag,
                                    asset_url, sizeof(asset_url),
                                    asset_name, sizeof(asset_name))) {
        printf("asset_url: failed (no asset mapping for this platform)\n");
        return 1;
    }
    printf("asset_url: %s\n", asset_url);

    if (mode == GUI_UPDATE_CLI_DRY_RUN) {
        char exe_path[GUI_UPDATER_PATH_MAX];
        char updates_dir[GUI_UPDATER_PATH_MAX];
        char archive_path[GUI_UPDATER_PATH_MAX];
        bool exe_ok = gui_updater_get_executable_path(exe_path, sizeof(exe_path));
        bool dir_ok = exe_ok && gui_updater_get_updates_dir(updates_dir, sizeof(updates_dir));
        printf("exe_path: %s\n", exe_ok ? exe_path : "unresolved");
        printf("updates_dir: %s\n", dir_ok ? updates_dir : "unresolved");
        if (exe_ok && gui_updater_build_archive_path(exe_path, MIRSC_TOOLS_VERSION,
                                                    archive_path, sizeof(archive_path))) {
            printf("archive_path: %s\n", archive_path);
        } else {
            printf("archive_path: unresolved\n");
        }
        return (exe_ok && dir_ok) ? 0 : 1;
    }

    // --install-update: the explicit CLI invocation + --yes is the user
    // confirmation (the GUI equivalent is the two-click Install confirm).
    if (!confirmed) {
        fprintf(stderr, "--install-update requires --yes (explicit confirmation; the old version is archived, not deleted)\n");
        return 1;
    }
    char install_status[GUI_UPDATER_STATUS_MAX] = {0};
    char archive_path[GUI_UPDATER_PATH_MAX] = {0};
    bool install_ok = gui_updater_install_asset(asset_url, asset_name, MIRSC_TOOLS_VERSION,
                                                install_status, sizeof(install_status),
                                                archive_path, sizeof(archive_path));
    printf("install: %s\n", install_ok ? "ok" : "failed");
    printf("install_status: %s\n", install_status[0] ? install_status : "-");
    printf("archive: %s\n", archive_path[0] ? archive_path : "-");
    return install_ok ? 0 : 1;
}

#if !defined(__ANDROID__)   // only the desktop reconnect path asks
static bool gui_status_is_permission_denied(const gui_app_t *app) {
    if (!app) return false;
    return strstr(app->status_message, "Permission denied") != NULL ||
           strstr(app->status_message, "permission denied") != NULL ||
           strstr(app->status_message, "device not granted") != NULL ||
           strstr(app->status_message, "USB open failed") != NULL;
}
#endif

static bool gui_primary_modifier_down(void)
{
    bool down = IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL);
#if defined(__APPLE__)
    down = down || IsKeyDown(KEY_LEFT_SUPER) || IsKeyDown(KEY_RIGHT_SUPER);
#endif
    return down;
}
static const char *gui_dropout_reason_status(gui_dropout_reason_t reason) {
    switch (reason) {
        case GUI_DROPOUT_MISSED_FRAME:
            return "Capture stopped: dropout (missed frames)";
        case GUI_DROPOUT_FRAME_ERROR:
            return "Capture stopped: dropout (frame errors)";
        case GUI_DROPOUT_ERROR_BURST:
            return "Capture stopped: dropout (error burst)";
        case GUI_DROPOUT_CALLBACK_GAP:
            return "Capture stopped: dropout (callback gap)";
        case GUI_DROPOUT_DEVICE_ERROR:
            return "Capture stopped: dropout (device error)";
        case GUI_DROPOUT_BACKPRESSURE:
            return "Capture stopped: dropout (backpressure drops)";
        case GUI_DROPOUT_DISK_SPACE:
            return gui_record_disk_guard_note() ? gui_record_disk_guard_note()
                                                : "Capture stopped: low disk space (dynamic guard)";
        case GUI_DROPOUT_LOW_SIGNAL:
            return "Recording stopped: sustained low/no signal (tape end)";
        case GUI_DROPOUT_NONE:
        default:
            return "Capture stopped: dropout detected";
    }
}
// --auto-record <seconds> unattended record cycle phases (local automated
// load/capture testing; see the state machine in the main loop).
typedef enum {
    AUTO_REC_IDLE = 0,      // no --auto-record: normal interactive session
    AUTO_REC_WAIT_CAPTURE,  // armed, waiting for capture to start
    AUTO_REC_SETTLE,        // capture running, 2 s settle before recording
    AUTO_REC_RECORDING,     // recording until the deadline
    AUTO_REC_FINALIZING,    // recording stopped, waiting for the file finalize
} auto_rec_phase_t;

typedef struct {
    bool valid;
    device_type_t type;
    int index;
    char name[64];
    char serial[64];
#ifdef ENABLE_DDD
    ddd_device_profile_t ddd_profile;
    char ddd_usb_path[DDD_STABLE_ID_MAX];
#endif
#if defined(__ANDROID__) && defined(ENABLE_RTLSDR)
    android_rtlsdr_usb_identity_t rtl_identity;
#endif
} gui_reconnect_target_t;
#if defined(__ANDROID__) && defined(ENABLE_RTLSDR)
enum { GUI_RECONNECT_CONFIRM_RTL = -2 };
#endif
// Portable case-insensitive substring search (POSIX strcasestr is not
// available on every target; keeps the binary dependency-light).
static const char *gui_strcasestr_local(const char *haystack, const char *needle) {
    if (!haystack || !needle) return NULL;
    if (!needle[0]) return haystack;
    for (const char *h = haystack; *h; h++) {
        const char *hi = h;
        const char *ni = needle;
        while (*hi && *ni &&
               tolower((unsigned char)*hi) == tolower((unsigned char)*ni)) {
            hi++;
            ni++;
        }
        if (!*ni) return h;
    }
    return NULL;
}

static int gui_find_first_device_of_type(const gui_app_t *app, device_type_t type) {
    if (!app) return -1;
    for (int i = 0; i < app->device_count; i++) {
        if (app->devices[i].type == type) {
            return i;
        }
    }
    return -1;
}
static void gui_set_reconnect_target_from_selected(const gui_app_t *app, gui_reconnect_target_t *target) {
    if (!target) return;
    target->valid = false;
    target->type = DEVICE_TYPE_HSDAOH;
    target->index = -1;
    target->name[0] = '\0';
    target->serial[0] = '\0';
#if defined(__ANDROID__) && defined(ENABLE_RTLSDR)
    target->rtl_identity = (android_rtlsdr_usb_identity_t){.usb = {.id = -1}};
#endif
#ifdef ENABLE_DDD
    target->ddd_profile = DDD_DEVICE_NOT_DDD;
    target->ddd_usb_path[0] = '\0';
#endif
    if (!app) return;
    if (app->selected_device < 0 || app->selected_device >= app->device_count) return;
    const device_info_t *dev = &app->devices[app->selected_device];
    target->valid = true;
    target->type = dev->type;
    target->index = dev->index;
    snprintf(target->name, sizeof(target->name), "%s", dev->name);
    snprintf(target->serial, sizeof(target->serial), "%s", dev->serial);
#if defined(__ANDROID__) && defined(ENABLE_RTLSDR)
    if (dev->type == DEVICE_TYPE_RTLSDR) {
        (void)gui_app_rtlsdr_reconnect_identity(dev->index, &target->rtl_identity);
    }
#endif
#ifdef ENABLE_DDD
    if (dev->type == DEVICE_TYPE_DDD) {
        target->ddd_profile = dev->ddd_profile;
        snprintf(target->ddd_usb_path, sizeof(target->ddd_usb_path), "%s",
                 dev->ddd_usb_path);
    }
#endif
}
#if defined(__ANDROID__) && defined(ENABLE_RTLSDR)
static int gui_find_android_rtl_reconnect_device(const gui_app_t *app,
                                                const gui_reconnect_target_t *target)
{
    android_rtlsdr_usb_device_t attached[ANDROID_RTL_USB_MAX_DEVICES];
    int count = android_rtlsdr_list_usb_devices(attached, ANDROID_RTL_USB_MAX_DEVICES);
    const android_rtlsdr_usb_identity_t *identity = &target->rtl_identity;
    int candidate = -1;
    unsigned matches = 0;
    for (int i = 0; i < app->device_count; ++i) {
        const device_info_t *device = &app->devices[i];
        if (device->type != DEVICE_TYPE_RTLSDR) continue;
        for (int j = 0; j < count; ++j) {
            if (attached[j].id != device->index) continue;
            bool same_model = identity->usb.id >= 0 &&
                              attached[j].vid == identity->usb.vid &&
                              attached[j].pid == identity->usb.pid;
            if (device->index == target->index && strcmp(device->name, target->name) == 0 &&
                (identity->usb.id < 0 || same_model)) return i;
            if (same_model) {
                candidate = i;
                ++matches;
            }
            break;
        }
    }
    if (!matches) return -1;

    /* getDeviceId() is attachment-scoped. A single candidate can request
     * permission so its serial can be verified before opening its descriptor. */
    const char *serial = identity->serial;
    while (*serial == '0') ++serial;
    if (matches != 1 || !*serial || strcmp(serial, "1") == 0) {
        return GUI_RECONNECT_CONFIRM_RTL;
    }
    return candidate;
}
#endif

static int gui_find_reconnect_device(const gui_app_t *app, const gui_reconnect_target_t *target) {
    if (!app || !target || !target->valid) return -1;
#if defined(__ANDROID__) && defined(ENABLE_RTLSDR)
    if (target->type == DEVICE_TYPE_RTLSDR) return gui_find_android_rtl_reconnect_device(app, target);
#endif
    int fallback_same_type = -1;
    for (int i = 0; i < app->device_count; i++) {
        const device_info_t *dev = &app->devices[i];
        if (dev->type != target->type) {
            continue;
        }
        if (fallback_same_type < 0) {
            fallback_same_type = i;
        }
        if (target->type == DEVICE_TYPE_HSDAOH) {
            if (target->name[0] && strcmp(dev->name, target->name) == 0) {
                return i;
            }
            if (target->index >= 0 && dev->index == target->index) {
                return i;
            }
        } else if (target->type == DEVICE_TYPE_SIMPLE_CAPTURE) {
            if (target->serial[0] && strcmp(dev->serial, target->serial) == 0) {
                return i;
            }
            if (target->name[0] && strcmp(dev->name, target->name) == 0) {
                return i;
            }
        } else if (target->type == DEVICE_TYPE_CXADC) {
#if defined(__APPLE__)
            // Native entries share index=1 (capture card count) and may share
            // names. Never let those fallbacks select a different physical card.
            if (strncmp(target->serial, "CXADC_MACOS_", 12) == 0) {
                if (strcmp(dev->serial, target->serial) == 0) return i;
                continue;
            }
#endif
            // Multiple synthetic CXADC entries can exist (e.g. CXADC Clockgen).
            // Match by marker serial/name first so reconnect preserves the
            // selected variant. (MISRC Clockgen now has its own device type.)
            if (target->serial[0] && strcmp(dev->serial, target->serial) == 0) {
                return i;
            }
            if (target->name[0] && strcmp(dev->name, target->name) == 0) {
                return i;
            }
            if (target->index >= 0 && dev->index == target->index) {
                return i;
            }
        } else if (target->type == DEVICE_TYPE_MISRC_CLOCKGEN) {
            // MISRC Clockgen is a single synthetic entry; match by marker
            // serial/name so reconnect stays on it across re-enumeration.
            if (target->serial[0] && strcmp(dev->serial, target->serial) == 0) {
                return i;
            }
            if (target->name[0] && strcmp(dev->name, target->name) == 0) {
                return i;
            }
        }
#ifdef ENABLE_DDD
        else if (target->type == DEVICE_TYPE_DDD) {
            // The name keeps the synthetic Clockgen variant separate. A
            // protocol-v1 device must also retain its exact USB topology path;
            // never switch to another same-name DdD during auto-reconnect.
            if (!target->name[0] || strcmp(dev->name, target->name) != 0 ||
                dev->ddd_profile != target->ddd_profile) {
                continue;
            }
            if (!ddd_profile_requires_usb_path(target->ddd_profile) ||
                ddd_reconnect_path_matches(
                    target->ddd_profile, target->ddd_usb_path,
                    dev->ddd_profile, dev->ddd_usb_path)) {
                return i;
            }
        }
#endif
#ifdef ENABLE_MWADC
        else if (target->type == DEVICE_TYPE_MWADC) {
            // Magewell entries are distinct cards (and a Dual DVI's two
            // channels are two entries): gui_mwadc_enumerate gives each a
            // unique serial (MWADC_<serial>, _CH1 for channel 1). The generic
            // first-of-type fallback below switched channel 1 to channel 0.
            if (target->serial[0] && strcmp(dev->serial, target->serial) == 0) {
                return i;
            }
        }
#endif
        else {
            return i;
        }
    }
#ifdef ENABLE_DDD
    // DdD profiles are not interchangeable. If the selected profile/path is
    // absent, wait for it instead of falling back to another DdD device.
    if (target->type == DEVICE_TYPE_DDD) return -1;
#endif
#if defined(__APPLE__)
    if (target->type == DEVICE_TYPE_CXADC &&
        strncmp(target->serial, "CXADC_MACOS_", 12) == 0) return -1;
#endif
#ifdef ENABLE_MWADC
    // Never capture from a different Magewell card than the one selected.
    if (target->type == DEVICE_TYPE_MWADC) return -1;
#endif
    return fallback_same_type;
}

#if defined(__APPLE__)
// Debug mode: printed just before the administrator restart, which gives the
// restarted program no terminal.
static const char *s_macos_relaunch_note = NULL;

static bool gui_append_text(char *dst, size_t dst_cap, size_t *len, const char *src)
{
    if (!dst || !len || !src || dst_cap == 0) return false;
    while (*src) {
        if ((*len + 1) >= dst_cap) {
            return false;
        }
        dst[(*len)++] = *src++;
    }
    dst[*len] = '\0';
    return true;
}

static bool gui_append_shell_quoted_arg(char *dst, size_t dst_cap, size_t *len, const char *arg)
{
    if (!dst || !len || !arg) return false;
    if (!gui_append_text(dst, dst_cap, len, "'")) return false;
    for (const char *p = arg; *p; ++p) {
        if (*p == '\'') {
            if (!gui_append_text(dst, dst_cap, len, "'\\''")) return false;
        } else {
            char ch[2] = { *p, '\0' };
            if (!gui_append_text(dst, dst_cap, len, ch)) return false;
        }
    }
    return gui_append_text(dst, dst_cap, len, "'");
}

static bool gui_get_executable_path(const char *argv0, char *out, size_t out_cap)
{
    if (!out || out_cap == 0) return false;
    out[0] = '\0';

    uint32_t n = (uint32_t)out_cap;
    if (_NSGetExecutablePath(out, &n) == 0) {
        char resolved[PATH_MAX];
        if (realpath(out, resolved)) {
            snprintf(out, out_cap, "%s", resolved);
        }
        return true;
    }

    if (argv0 && realpath(argv0, out)) {
        return true;
    }
    if (argv0 && argv0[0] != '\0') {
        snprintf(out, out_cap, "%s", argv0);
        return true;
    }
    return false;
}

static bool gui_build_elevated_command(int argc, char **argv, char *out, size_t out_cap)
{
    if (!argv || !out || out_cap == 0) return false;
    out[0] = '\0';
    size_t len = 0;

    char exe_path[PATH_MAX];
    if (!gui_get_executable_path(argv[0], exe_path, sizeof(exe_path))) {
        return false;
    }

    if (!gui_append_text(out, out_cap, &len, "MISRC_GUI_ELEVATED=1 ")) return false;
    if (!gui_append_shell_quoted_arg(out, out_cap, &len, exe_path)) return false;

    for (int i = 1; i < argc; i++) {
        if (!gui_append_text(out, out_cap, &len, " ")) return false;
        if (!gui_append_shell_quoted_arg(out, out_cap, &len, argv[i])) return false;
    }

    return true;
    return true;
}

/* Preserve legacy USB-device elevation when explicitly selecting that backend. */
static bool gui_macos_native_driver_launch(int argc, char **argv)
{
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--select-device") == 0 && i + 1 < argc) {
            const char *selector = argv[i + 1];
            bool cxadc = false;
            for (const char *p = selector; *p; ++p)
                if (strncasecmp(p, "CXADC", 5) == 0) { cxadc = true; break; }
            if (!cxadc) return false;
        }
    }
    return gui_cxadc_macos_driver_available();
}

static int gui_macos_relaunch_as_admin_if_needed(int argc, char **argv)
{
    if (getenv("MISRC_GUI_NO_ADMIN") || geteuid() == 0 ||
        gui_macos_native_driver_launch(argc, argv)) {
        return 0;
    }

    const char *already_elevated = getenv("MISRC_GUI_ELEVATED");
    if (already_elevated && strcmp(already_elevated, "1") == 0) {
        return -1;
    }

    char command[4096];
    if (!gui_build_elevated_command(argc, argv, command, sizeof(command))) {
        return -1;
    }

    char *const osascript_argv[] = {
        "osascript",
        "-e", "on run argv",
        "-e", "do shell script (item 1 of argv) with administrator privileges",
        "-e", "end run",
        command,
        NULL
    };

    if (s_macos_relaunch_note) fputs(s_macos_relaunch_note, stderr);
    pid_t pid = 0;
    int spawn_rc = posix_spawn(&pid, "/usr/bin/osascript", NULL, NULL, osascript_argv, environ);
    if (spawn_rc != 0) {
        return -1;
    }

    (void)pid;
    return 1;
}
#endif
#if defined(_WIN32)
// True when the stream was given a file or a pipe at launch: a shell
// redirection, a terminal that works through pipes (MSYS2), a test harness.
static bool gui_std_stream_redirected(DWORD which) {
    const HANDLE handle = GetStdHandle(which);
    if (handle == NULL || handle == INVALID_HANDLE_VALUE) return false;
    const DWORD type = GetFileType(handle);
    return type == FILE_TYPE_DISK || type == FILE_TYPE_PIPE;
}

// A stream that already has a file or a pipe keeps it: a console taking its
// place left "MISRC.exe --debug-view > log.txt" with an empty file, and
// showed nothing in terminals that work through pipes.
static void gui_enable_debug_console(void) {
    const bool out_redirected = gui_std_stream_redirected(STD_OUTPUT_HANDLE);
    const bool err_redirected = gui_std_stream_redirected(STD_ERROR_HANDLE);
    if (out_redirected && err_redirected) return;
    if (AttachConsole(ATTACH_PARENT_PROCESS) || AllocConsole()) {
        FILE *stream = out_redirected ? stdout : freopen("CONOUT$", "w", stdout);
        (void)stream;
        stream = err_redirected ? stderr : freopen("CONOUT$", "w", stderr);
        (void)stream;
        stream = freopen("CONIN$", "r", stdin);
        (void)stream;
    }
}
#endif

// --gen-system / --gen-format value parsing (hard rule
// dev/gui_automation_flags_rules.md: every user-interactable GUI element
// carries an automation trigger). Accepts names (case-insensitive) or the
// raw numeric value; -1 = unknown, so main() can fail fast with the exact
// accepted list.
static int gui_parse_gen_system(const char *text)
{
    char lower[16];
    size_t n = 0;
    if (!text || !text[0]) return -1;
    for (; text[n] && n < sizeof(lower) - 1; n++) {
        lower[n] = (char)tolower((unsigned char)text[n]);
    }
    lower[n] = '\0';
    if (strcmp(lower, "pal") == 0     || strcmp(lower, "0") == 0) return 0;
    if (strcmp(lower, "ntsc") == 0    || strcmp(lower, "1") == 0) return 1;
    if (strcmp(lower, "secam") == 0   || strcmp(lower, "2") == 0) return 2;
    if (strcmp(lower, "mesecam") == 0 || strcmp(lower, "3") == 0) return 3;
    return -1;
}

static int gui_parse_gen_format(const char *text)
{
    char lower[16];
    size_t n = 0;
    if (!text || !text[0]) return -1;
    for (; text[n] && n < sizeof(lower) - 1; n++) {
        lower[n] = (char)tolower((unsigned char)text[n]);
    }
    lower[n] = '\0';
    if (strcmp(lower, "vhs") == 0     || strcmp(lower, "0") == 0) return 0;
    if (strcmp(lower, "svhs") == 0    || strcmp(lower, "s-vhs") == 0 ||
        strcmp(lower, "1") == 0) return 1;
    if (strcmp(lower, "betamax") == 0 || strcmp(lower, "beta") == 0 ||
        strcmp(lower, "2") == 0) return 2;
    if (strcmp(lower, "video8") == 0  || strcmp(lower, "8mm") == 0 ||
        strcmp(lower, "3") == 0) return 3;
    if (strcmp(lower, "hi8") == 0     || strcmp(lower, "4") == 0) return 4;
    return -1;
}

// Shared Clay layout build (the main loop + the Windows modal frames).
// Extracted so the modal-loop render driver renders the SAME layout the
// main loop renders, from one source of truth.
// Windows title bar: --titlebar app|system overrides the saved setting
// (settings.titlebar_app, Settings panel "Title bar" toggle). -1 = unset.
static int s_titlebar_arg = -1;

static Clay_RenderCommandArray app_build_render_commands(gui_app_t *app)
{
    Clay_BeginLayout();
    gui_hifi34_update(app);   // before the routes: it may own the CH3/4 monitor source
    gui_video_update_rf_routes(app);
    gui_render_layout(app);
    Clay_RenderCommandArray commands = Clay_EndLayout();
    gui_ui_publish_caption_layout();   // Windows title bar hit test
    return commands;
}

// One render-only frame driven from INSIDE the Windows modal move/size loop
// (WM_TIMER in the subclassed window proc; see gui_win32_modal.c). The
// panels' data threads keep running during the drag, so re-rendering the
// current state keeps the scopes (and the audio monitor) alive. This frame
// must NEVER poll events and must not run the normal frame tail: a nested
// PeekMessage inside DefWindowProc's modal loop is reentrancy, and the
// timer already paces (no FPS wait). The flush + swap below is exactly the
// normal tail's core minus its polling.
static void app_modal_frame(void *ctx)
{
    gui_app_t *app = (gui_app_t *)ctx;

    // Keep the audio monitor fed while the main loop is blocked
    gui_audio_update_playback(app);

    // Fresh layout dimensions (the window size changes live during a
    // resize; raylib's WindowSizeCallback already ran SetupViewport on this
    // thread, so frames render at the live size).
    Clay_SetLayoutDimensions((Clay_Dimensions){
        (float)gui_ui_get_layout_width(), (float)gui_ui_get_layout_height() });

    Clay_RenderCommandArray render_commands = app_build_render_commands(app);

    // Pop-out windows keep drawing while the main window or a pop-out is
    // dragged (render-only inside the modal loop; harrypm 2026-11-26).
    gui_popout_frame(app);

    BeginDrawing();
    ClearBackground(COLOR_BG);
    Clay_Raylib_Render(render_commands, fonts);
    gui_popout_draw_fullscreen(app);
    rlDrawRenderBatchActive();
    SwapScreenBuffer();
}

#if defined(__linux__) && !defined(__ANDROID__)
static volatile sig_atomic_t s_headless_stop = 0;
static void gui_headless_signal(int signo) { (void)signo; s_headless_stop = 1; }

/* One headless listener serves both RF and MISRC-M/2 monitor clients. */

static int gui_run_role_headless_server(const char *config_path,
                                        const char *selector, bool debug_view) {
    s_headless_stop = 0;
    gui_runtime_set_headless(true);
    SetTraceLogLevel(debug_view ? LOG_INFO : LOG_WARNING);
    if (config_path) {
        FILE *f = fopen(config_path, "rb");
        if (!f) {
            fprintf(stderr, "[HEADLESS] Can't read configuration: %s\n", config_path);
            gui_runtime_set_headless(false);
            return 1;
        }
        fclose(f);
    }
    gui_app_t app = {0};
    app.headless_server = true;
    gui_settings_set_override_path(config_path);
    gui_settings_load(&app.settings);
    if (s_debug_mode) fprintf(stderr, "[DEBUG] settings file: %s\n", gui_settings_file_path());
    app.settings.net_mode = GUI_NET_MODE_SERVER;
    app.settings.capture_limit_seconds = 0;
    gui_app_init(&app);
    if (!gui_net_active(&app)) {
        fprintf(stderr, "[HEADLESS] Couldn't start unified server on %u\n",
                (unsigned)app.settings.net_server_port);
        gui_app_cleanup(&app);
        gui_runtime_set_headless(false);
        return 1;
    }
    struct sigaction sa = {0};
    sa.sa_handler = gui_headless_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    fprintf(stderr, "[HEADLESS] Server listening on TCP %u (RF + MISRC-M/2)\n",
            (unsigned)app.settings.net_server_port);
    bool started_once = false;
    double next_probe = gui_runtime_time();
    while (!s_headless_stop && !atomic_load(&do_exit)) {
        gui_record_check_popup(&app);
        gui_net_poll_commands(&app);
        misrc_poll_stop_callout(&app);
        if (app.is_capturing) started_once = true;
        gui_app_poll_capture_start(&app);
        gui_capture_poll_hsdaoh_status(&app);
        gui_app_update_vu_meters(&app, 0.05f);
        /* First-start only; a remote /stop must not auto-restart capture. */
        double now = gui_runtime_time();
        if (!started_once && now >= next_probe) {
            gui_app_enumerate_devices(&app);
            int idx = -1;
            if (selector && *selector) {
                char *end = NULL;
                long parsed = strtol(selector, &end, 10);
                if (end != selector && *end == '\0') {
                    if (parsed >= 0 && parsed < app.device_count) idx = (int)parsed;
                } else {
                    for (int i = 0; i < app.device_count; i++) {
                        if (gui_strcasestr_local(app.devices[i].name, selector)) { idx = i; break; }
                    }
                }
            } else {
                const device_type_t types[] = {DEVICE_TYPE_HSDAOH, DEVICE_TYPE_MISRC_CLOCKGEN,
                                               DEVICE_TYPE_CXADC, DEVICE_TYPE_SIMPLE_CAPTURE};
                for (size_t j = 0; j < sizeof(types)/sizeof(types[0]); j++) {
                    idx = gui_find_first_device_of_type(&app, types[j]);
                    if (idx >= 0) break;
                }
            }
            if (idx >= 0) {
                app.selected_device = idx;
                if (gui_app_start_capture(&app) == 0) {
                    started_once = true;
                    fprintf(stderr, "[HEADLESS] Capture started: %s\n", app.devices[idx].name);
                }
            }
            next_probe = now + 3.0;
        }
        thrd_sleep_ms(50);
    }
    fprintf(stderr, "[HEADLESS] Stopping unified server\n");
    if (app.is_recording) gui_app_stop_recording_for(&app, GUI_STOP_REASON_EXIT);
    if (app.is_capturing) gui_app_stop_capture(&app);
    gui_app_cleanup(&app);
    gui_runtime_set_headless(false);
    return 0;
}
#endif

// --panel-view <a|b>:<left>[,<right>] (see print_usage). View names are the
// view picker's names, lower case ("video", "vector", ...). Unknown values
// print the accepted names and fail (hard rule: flags fail fast + log).
// Playback field step (harrypm 2026-11-19: "add arrow keys to move by field
// on a tap and slow frame advance on hold"): Left / Right move every playing
// channel's playhead one FIELD a tap; held (after 0.4 s) they advance a FRAME
// every 150 ms. Playing playback pauses on the first press. The field length
// follows channel A's Video panel system (625 / 525), else the Video System
// setting. Stands down while an editor owns the keyboard.
#define FIELD_STEP_HOLD_DELAY_S 0.40
#define FIELD_STEP_HOLD_PERIOD_S 0.15

static double gui_field_step_seconds(const gui_app_t *app) {
    int lines = app->settings.video_system == 1 ? 525 : 625;
    const channel_panel_config_t *cfg = &app->panel_config_a;
    const void *video = panel_find_view_state(cfg, PANEL_VIEW_CVBS);
    if (video) (void)gui_video_panel_sync_source(video, NULL, &lines);
    return lines == 525 ? 1001.0 / 60000.0 : 1.0 / 50.0;
}

// Fields one tap moves (harrypm 2026-12-04: "1 frames 2 parts 1 field 1
// part" - at the Spectro's 1-frame span a tap took two presses to move the
// Spectro and the video): a Spectro at a frame span makes a tap one frame,
// at the 1-field span one field. Channel A's panels first, then B; no
// Spectro (or a span in seconds) keeps the signed-off field tap.
static int gui_field_step_tap_fields(const gui_app_t *app) {
    const channel_panel_config_t *cfgs[2] = { &app->panel_config_a, &app->panel_config_b };
    for (int c = 0; c < 2; c++) {
        const channel_panel_config_t *cfg = cfgs[c];
        const void *spectro[PANEL_SLOT_MAX] = { NULL };
        for (int s = 0; s < panel_slot_count(cfg); s++)
            if (panel_slot_view(cfg, s) == PANEL_VIEW_SPECTROGRAPH) spectro[s] = panel_slot_state(cfg, s);
        for (int s = 0; s < PANEL_SLOT_MAX; s++) {
            const int fields = spectro[s] ? gui_spectrogram_step_fields(spectro[s]) : 0;
            if (fields > 0) return fields;
        }
    }
    return 1;
}

static void gui_field_step(gui_app_t *app, int fields) {
    const double field_s = gui_field_step_seconds(app);
    for (int ch = 0; ch < 2; ch++) {
        playback_file_info_t info = {0};
        if (!gui_playback_get_selected_file_info(app, ch, &info) || !(info.real_sample_rate_hz > 0.0) ||
            info.total_samples == 0) continue;
        const double pos = (double)gui_playback_get_cue_samples_channel(app, ch);
        double next = pos + (double)fields * field_s * info.real_sample_rate_hz;
        if (next < 0.0) next = 0.0;
        if (next > (double)(info.total_samples - 1)) next = (double)(info.total_samples - 1);
        gui_playback_step_sample_channel(app, ch, (uint64_t)(next + 0.5));
    }
}

// Steps asked for (keys, MISRC_DEBUG_FIELD_STEP) but not yet started: a step
// starts only once the previous one has landed and been on screen for a
// frame, so quick taps add up to one jump instead of piling lead-ins on the
// decoders (harrypm 2026-12-04: step back on the RF Preview was not clean).
static int s_field_step_queued = 0;
static bool s_field_step_landed = true;

static void gui_field_step_keys(gui_app_t *app) {
    static int held_dir = 0;
    static double next_at = 0.0;
    const bool playback_dev = app->selected_device >= 0 && app->selected_device < app->device_count &&
                              app->devices[app->selected_device].type == DEVICE_TYPE_PLAYBACK;
    if (!playback_dev || !app->is_capturing || !gui_playback_is_running(app) ||
        app->settings_panel_open || gui_ui_keyboard_captured()) {
        held_dir = 0;
        return;
    }
    const bool right = IsKeyDown(KEY_RIGHT), left = IsKeyDown(KEY_LEFT);
    const int dir = right == left ? 0 : (right ? 1 : -1);
    const double now = GetTime();
    if ((IsKeyPressed(KEY_RIGHT) || IsKeyPressed(KEY_LEFT)) && dir != 0) {
        if (gui_playback_get_state(app) == PLAYBACK_STATE_PLAYING) gui_playback_pause(app);
        const int tap = gui_field_step_tap_fields(app);
        s_field_step_queued += dir * tap;
        held_dir = dir;
        next_at = now + FIELD_STEP_HOLD_DELAY_S;
        if (tap == 2) {
            gui_app_set_status(app, dir > 0 ? "Frame +1 (hold: frame advance)" : "Frame -1 (hold: frame back)");
        } else {
            gui_app_set_status(app, dir > 0 ? "Field +1 (hold: frame advance)" : "Field -1 (hold: frame back)");
        }
        return;
    }
    if (dir == 0 || dir != held_dir) {
        held_dir = 0;
        return;
    }
    // Held: the next frame, once nothing else is waiting to start.
    if (now >= next_at && s_field_step_queued == 0) {
        s_field_step_queued = 2 * dir;
        next_at = now + FIELD_STEP_HOLD_PERIOD_S;
    }
}

// Starts the queued step once the last one has landed on screen (a step-back
// lead-in holds the Video panel; see gui_playback.c).
static void gui_field_step_pump(gui_app_t *app) {
    if (!app->is_capturing || !gui_playback_is_running(app)) {
        s_field_step_queued = 0;
        s_field_step_landed = true;
        return;
    }
    // In flight: a channel still holds its picture for the step's lead-in,
    // unless its RF Preview already shows the playhead from its kept frames.
    for (int ch = 0; ch < 2; ch++) {
        if (gui_playback_display_hold_channel(app, ch) &&
            !gui_video_rf_step_shown(ch, gui_playback_get_cue_samples_channel(app, ch))) {
            s_field_step_landed = false;
            return;
        }
    }
    if (s_field_step_queued != 0 && s_field_step_landed) {
        gui_field_step(app, s_field_step_queued);
        s_field_step_queued = 0;
        s_field_step_landed = false;
    } else {
        s_field_step_landed = true;   // this frame shows the landed picture
    }
}

// Player mode: the first time a channel opens a playback file, its Video
// panels take the decoder / TV system the file name implies (harrypm
// 2026-11-26; gui_video_name_hint). A changed path counts as a new open;
// replays, loops and seeks of the same file keep the user's choice.
static void gui_playback_name_hints(gui_app_t *app) {
    static char last[2][sizeof(app->settings.playback_file_a)];
    const bool playback_dev = app->selected_device >= 0 && app->selected_device < app->device_count &&
                              app->devices[app->selected_device].type == DEVICE_TYPE_PLAYBACK;
    if (!playback_dev || !app->is_capturing || !gui_playback_is_running(app)) return;
    for (int ch = 0; ch < 2; ch++) {
        const char *path = ch ? app->settings.playback_file_b : app->settings.playback_file_a;
        if (!path[0] || strcmp(path, last[ch]) == 0) continue;
        snprintf(last[ch], sizeof(last[ch]), "%s", path);
        char summary[64];
        if (gui_video_apply_name_hints(app, ch, path, summary, sizeof(summary))) {
            char msg[128];
            snprintf(msg, sizeof(msg), "CH%c Video: %s (from the file name)", ch ? 'B' : 'A', summary);
            gui_app_set_status(app, msg);
            fprintf(stderr, "[AUTO] name hint: channel %c -> %s\n", ch ? 'B' : 'A', summary);
        }
    }
}

// RTL-SDR stock layout (harrypm 2026-11-27: "channel 1 should be single
// with view set to radio for stock mode with an RTLSDR enabled"): the first
// capture on an RTL-SDR after another device (or at launch) sets CH1 to a
// single Radio panel. Later reconnects keep whatever the user picked.
static bool s_rtl_layout_enabled = true;   // --rtl-layout on|off
static void gui_rtl_default_layout(gui_app_t *app) {
    static bool was_rtl = false;
    if (!app->is_capturing) return;
    const bool rtl = app->selected_device >= 0 && app->selected_device < app->device_count &&
                     app->devices[app->selected_device].type == DEVICE_TYPE_RTLSDR;
    if (rtl && !was_rtl && s_rtl_layout_enabled && panel_view_type_available(PANEL_VIEW_DEMOD)) {
        gui_panel_config_lock(app);
        panel_config_set_split(&app->panel_config_a, false);
        panel_config_set_left_view(&app->panel_config_a, PANEL_VIEW_DEMOD);
        atomic_flag_clear(&app->panel_config_lock);
        fprintf(stderr, "[AUTO] RTL-SDR layout: CH1 single Radio\n");
    }
    was_rtl = rtl;
}

// Test Gen feed (the Test Signal device and the MISRC / MISRC Clockgen
// stand-ins): CH1 carries CVBS and CH2 tape FM RF, so every capture start
// from such a source puts CH1's Video panels on the CVBS decoder and CH2's
// on RF Preview, in the Gen system and tape format (harrypm 2026-12-21:
// "it should not start both channels CVBS in test mode as we know RF A is
// CVBS and RF B is FM RF"). A channel with no Video panel yet gets it when
// one appears during that capture. --video decoder= beats it.
static void gui_testgen_default_decoders(gui_app_t *app) {
    static bool was_capturing = false, pending[2] = { false, false };
    const bool capturing = app->is_capturing;
    const bool started = capturing && !was_capturing;
    was_capturing = capturing;
    if (!capturing) { pending[0] = pending[1] = false; return; }
    const device_info_t *dev = app->selected_device >= 0 && app->selected_device < app->device_count
                                   ? &app->devices[app->selected_device] : NULL;
    const bool tg = dev && (dev->type == DEVICE_TYPE_SIMULATED ||
                            (dev->sim_standin && (dev->type == DEVICE_TYPE_HSDAOH ||
                                                  dev->type == DEVICE_TYPE_MISRC_CLOCKGEN)));
    if (!tg) { pending[0] = pending[1] = false; return; }
    if (started && !gui_video_launch_decoder_given()) pending[0] = pending[1] = true;
    for (int ch = 0; ch < 2; ch++) {
        if (pending[ch] && gui_video_testgen_rf(app, ch, app->settings.video_system,
                                                app->settings.gen_tape_format, false) > 0)
            pending[ch] = false;
    }
}

static bool gui_apply_panel_view_spec(gui_app_t *app, const char *arg, const char *source);

// Diagnostics: MISRC_DEBUG_VIEW_SWITCH=<a|b>:<view>[,<view>]@<seconds>
// applies a panel-view change mid-run (automated checks of what a panel
// does when it is switched away, e.g. the Radio releasing its feed).
static void gui_debug_view_switch(gui_app_t *app) {
    static int state = 0;   // 0 unparsed, 1 armed, 2 done / off
    static char spec[64];
    static double at = 0.0;
    if (state == 2) return;
    if (state == 0) {
        const char *env = getenv("MISRC_DEBUG_VIEW_SWITCH");
        const char *amp = env ? strchr(env, '@') : NULL;
        if (!env || !amp || (size_t)(amp - env) >= sizeof(spec)) { state = 2; return; }
        memcpy(spec, env, (size_t)(amp - env));
        spec[amp - env] = 0;
        at = GetTime() + atof(amp + 1);
        state = 1;
    }
    if (GetTime() < at) return;
    state = 2;
    gui_panel_config_lock(app);
    (void)gui_apply_panel_view_spec(app, spec, "MISRC_DEBUG_VIEW_SWITCH");
    atomic_flag_clear(&app->panel_config_lock);
}

// Diagnostics: MISRC_DEBUG_CHANNEL_PAUSE=<a|b>@<start s>:<period s>[x<count>]
// toggles one channel's Play/Pause (same call as its timeline button) on a
// timer, for automated checks of per-channel transport (2026-11-28 crash).
static void gui_debug_channel_pause(gui_app_t *app) {
    static int state = 0;   // 0 unparsed, 1 armed, 2 off
    static int ch = 0, left = 0;
    static double next = 0.0, period = 1.0;
    if (state == 2) return;
    if (state == 0) {
        const char *env = getenv("MISRC_DEBUG_CHANNEL_PAUSE");
        char c = 0; double start = 0.0; int count = 20;
        if (!env || sscanf(env, "%c@%lf:%lfx%d", &c, &start, &period, &count) < 3 ||
            (c != 'a' && c != 'b') || period <= 0.0) { state = 2; return; }
        ch = c == 'b'; left = count; next = GetTime() + start; state = 1;
    }
    if (GetTime() < next) return;
    next += period;
    if (!app->is_capturing || !gui_playback_is_running(app)) return;
    const bool was = gui_playback_is_channel_paused(app, ch);
    gui_playback_toggle_pause_channel(app, ch);
    fprintf(stderr, "[DEBUG] channel %c %s (%d left)\n", ch ? 'B' : 'A',
            was ? "resumed" : "paused", left - 1);
    if (--left <= 0) state = 2;
}

// Diagnostics: MISRC_DEBUG_FIELD_STEP=<fields>@<start s>:<period s>[x<count>]
// steps the playhead the way the Left / Right keys do (negative = back), on
// a timer, for automated checks of paused stepping. With MISRC_STEP_TRACE=1
// the RF Preview panel logs each step's hold and the frame it lands on.
static void gui_debug_field_step(gui_app_t *app) {
    static int state = 0;   // 0 unparsed, 1 armed, 2 off
    static int fields = 0, left = 0;
    static double next = 0.0, period = 1.0;
    if (state == 2) return;
    if (state == 0) {
        const char *env = getenv("MISRC_DEBUG_FIELD_STEP");
        double start = 0.0; int count = 10;
        if (!env || sscanf(env, "%d@%lf:%lfx%d", &fields, &start, &period, &count) < 3 ||
            fields == 0 || period <= 0.0) { state = 2; return; }
        left = count; next = GetTime() + start; state = 1;
    }
    if (GetTime() < next) return;
    next += period;
    if (!app->is_capturing || !gui_playback_is_running(app)) return;
    if (gui_playback_get_state(app) == PLAYBACK_STATE_PLAYING) gui_playback_pause(app);
    s_field_step_queued += fields;
    fprintf(stderr, "[DEBUG] field step %+d (%d left)\n", fields, left - 1);
    if (--left <= 0) state = 2;
}

// Cut markers from the keyboard: I / O set IN / OUT at the playhead of every
// channel with a running playback file (the marker menu's Set IN / Set OUT).
// Same gate as the field-step arrows; Ctrl / Cmd chords are left alone.
static void gui_cut_marker_keys(gui_app_t *app) {
    const bool playback_dev = app->selected_device >= 0 && app->selected_device < app->device_count &&
                              app->devices[app->selected_device].type == DEVICE_TYPE_PLAYBACK;
    if (!playback_dev || !app->is_capturing || !gui_playback_is_running(app) ||
        app->settings_panel_open || gui_ui_keyboard_captured()) return;
    if (IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL) ||
        IsKeyDown(KEY_LEFT_SUPER) || IsKeyDown(KEY_RIGHT_SUPER)) return;
    const bool set_in = IsKeyPressed(KEY_I), set_out = IsKeyPressed(KEY_O);
    if (set_in == set_out) return;
    for (int ch = 0; ch < 2; ch++) {
        const char *path = ch ? app->settings.playback_file_b : app->settings.playback_file_a;
        if (!path[0]) continue;
        (void)gui_ui_cut_marker_action(app, ch, set_in ? GUI_CUT_ACTION_SET_IN : GUI_CUT_ACTION_SET_OUT);
    }
}

// --seek [a:|b:]<time> (harrypm 2026-12-04: "do we have a CLI time pos in
// player? if not add a load command"): the playhead goes to <time> once the
// playback is running, on channel A, B or every playing channel (mask 1/2/3).
static double s_seek_arg_s = -1.0;
static int s_seek_arg_mask = 0;

static bool gui_parse_seek_arg(const char *arg) {
    int mask = 3;
    const char *p = arg ? arg : "";
    if ((p[0] == 'a' || p[0] == 'A' || p[0] == 'b' || p[0] == 'B') && p[1] == ':') {
        mask = (p[0] == 'a' || p[0] == 'A') ? 1 : 2;
        p += 2;
    }
    // [[hh:]mm:]ss[.fff]: up to three fields, the last may have a fraction.
    double parts[3] = {0};
    int n = 0;
    while (*p && n < 3) {
        char *end = NULL;
        const double v = strtod(p, &end);
        if (end == p || !(v >= 0.0)) break;
        parts[n++] = v;
        p = end;
        if (*p == ':') p++;
        else break;
    }
    bool ok = n > 0 && *p == '\0';
    for (int k = 0; ok && k < n - 1; k++) ok = parts[k] == floor(parts[k]);   // only the seconds field has a fraction
    for (int k = 1; ok && k < n; k++) ok = parts[k] < 60.0;                     // mm / ss below 60 after the first
    if (!ok) {
        fprintf(stderr, "--seek requires [a:|b:]<time>, time = hh:mm:ss[.fff], mm:ss[.fff] or seconds "
                        "(e.g. 01:41:33, b:12:05.5, 6093)\n");
        return false;
    }
    double secs = 0.0;
    for (int k = 0; k < n; k++) secs = secs * 60.0 + parts[k];
    s_seek_arg_s = secs;
    s_seek_arg_mask = mask;
    fprintf(stderr, "[AUTO] --seek: %s to %.3f s once playback runs\n",
            mask == 3 ? "every playing channel" : mask == 1 ? "channel A" : "channel B", secs);
    return true;
}

// Applies --seek once every channel it names has its file open.
static void gui_apply_seek_arg(gui_app_t *app) {
    if (s_seek_arg_s < 0.0 || !app->is_capturing || !gui_playback_is_running(app)) return;
    playback_file_info_t info[2];
    memset(info, 0, sizeof(info));
    bool have[2] = {false, false};
    for (int ch = 0; ch < 2; ch++) {
        const char *path = ch ? app->settings.playback_file_b : app->settings.playback_file_a;
        if (!(s_seek_arg_mask & (1 << ch)) || !path[0]) continue;
        have[ch] = gui_playback_get_selected_file_info(app, ch, &info[ch]) &&
                   info[ch].real_sample_rate_hz > 0.0 && info[ch].total_samples > 0;
        if (!have[ch]) return;   // not open yet: try again next frame
    }
    for (int ch = 0; ch < 2; ch++) {
        if (!have[ch]) continue;
        double sample = s_seek_arg_s * info[ch].real_sample_rate_hz;
        if (sample > (double)(info[ch].total_samples - 1)) {
            fprintf(stderr, "[AUTO] --seek: %.3f s is past the end of channel %c's file (%.3f s); "
                            "seeking to its end\n", s_seek_arg_s, ch ? 'B' : 'A',
                    (double)info[ch].total_samples / info[ch].real_sample_rate_hz);
            sample = (double)(info[ch].total_samples - 1);
        }
        gui_playback_seek_sample_channel(app, ch, (uint64_t)(sample + 0.5));
        fprintf(stderr, "[AUTO] --seek: channel %c -> sample %llu (%.3f s)\n", ch ? 'B' : 'A',
                (unsigned long long)(sample + 0.5), sample / info[ch].real_sample_rate_hz);
    }
    s_seek_arg_s = -1.0;
}

// --markers <a|b>:in=<samples>,out=<samples>,menu=open|closed (any subset):
// launch cut markers for the first file the channel plays, and / or open its
// marker menu (hard rule dev/gui_automation_flags_rules.md).
static bool gui_parse_markers_arg(const char *arg) {
    uint64_t in = UINT64_MAX, out = UINT64_MAX;
    bool menu = false;
    int ch = 0;
    const char *p = arg;
    if (!arg || !(tolower((unsigned char)arg[0]) == 'a' || tolower((unsigned char)arg[0]) == 'b') ||
        arg[1] != ':' || !arg[2]) goto bad;
    ch = tolower((unsigned char)arg[0]) == 'b';
    p = arg + 2;
    while (*p) {
        const char *end = strchr(p, ',');
        const size_t len = end ? (size_t)(end - p) : strlen(p);
        char kv[64];
        if (len == 0 || len >= sizeof(kv)) goto bad;
        memcpy(kv, p, len);
        kv[len] = '\0';
        char *eq = strchr(kv, '=');
        if (!eq) goto bad;
        *eq = '\0';
        const char *v = eq + 1;
        if (strcmp(kv, "in") == 0 || strcmp(kv, "out") == 0) {
            char *e = NULL;
            if (!isdigit((unsigned char)v[0])) goto bad;
            const unsigned long long n = strtoull(v, &e, 10);
            if (!e || *e || n == ULLONG_MAX) goto bad;
            if (kv[0] == 'i') in = (uint64_t)n; else out = (uint64_t)n;
        } else if (strcmp(kv, "menu") == 0) {
            if (strcmp(v, "open") == 0) menu = true;
            else if (strcmp(v, "closed") == 0) menu = false;
            else goto bad;
        } else {
            goto bad;
        }
        p = end ? end + 1 : p + len;
    }
    if (in != UINT64_MAX && out != UINT64_MAX && out <= in) {
        fprintf(stderr, "--markers: out must be after in (got '%s')\n", arg);
        return false;
    }
    if (in != UINT64_MAX || out != UINT64_MAX) gui_cut_marks_preset(ch, in, out);
    if (menu) gui_ui_open_cut_marker_menu(ch);
    {
        char ib[24] = "unset", ob[24] = "unset";
        if (in != UINT64_MAX) snprintf(ib, sizeof(ib), "%llu", (unsigned long long)in);
        if (out != UINT64_MAX) snprintf(ob, sizeof(ob), "%llu", (unsigned long long)out);
        fprintf(stderr, "[AUTO] --markers: channel %c IN %s OUT %s (samples), menu %s\n",
                ch ? 'B' : 'A', ib, ob, menu ? "open" : "closed");
    }
    return true;
bad:
    fprintf(stderr, "--markers: expected <a|b>:in=<samples>,out=<samples>,menu=open|closed "
                    "(any subset) (got '%s')\n", arg ? arg : "");
    return false;
}

// "waterfall" (the merged Waterfall view, 2026-11-18) is accepted as Spectro
// with Dir: Vertical; *vertical reports it.
static int gui_parse_panel_view_name(const char *name, size_t len, bool *vertical) {
    *vertical = false;
    // Renamed views (2026-11-26): saved settings and flags keep working.
    static const struct { const char *old; panel_view_type_t view; } legacy_names[] = {
        { "demod", PANEL_VIEW_DEMOD },          // now "Radio"
    };
    for (size_t li = 0; li < sizeof(legacy_names) / sizeof(legacy_names[0]); li++) {
        const char *o = legacy_names[li].old;
        if (strlen(o) != len) continue;
        size_t k = 0;
        while (k < len && tolower((unsigned char)name[k]) == o[k]) k++;
        if (k == len && panel_view_type_available(legacy_names[li].view)) return (int)legacy_names[li].view;
    }
    static const char legacy[] = "waterfall";
    if (len == sizeof(legacy) - 1 && panel_view_type_available(PANEL_VIEW_SPECTROGRAPH)) {
        size_t k = 0;
        while (k < len && tolower((unsigned char)name[k]) == legacy[k]) k++;
        if (k == len) {
            *vertical = true;
            return PANEL_VIEW_SPECTROGRAPH;
        }
    }
    for (int vt = 0; vt < PANEL_VIEW_COUNT; vt++) {
        const char *known = panel_view_type_name((panel_view_type_t)vt);
        if (strlen(known) != len) continue;
        size_t k = 0;
        while (k < len && tolower((unsigned char)name[k]) == tolower((unsigned char)known[k])) k++;
        if (k == len && panel_view_type_available((panel_view_type_t)vt)) return vt;
    }
    return -1;
}

static bool gui_apply_panel_view_spec(gui_app_t *app, const char *arg, const char *source);

static bool gui_apply_panel_view_arg(gui_app_t *app, const char *arg) {
    return gui_apply_panel_view_spec(app, arg, "--panel-view");
}

static bool gui_apply_panel_view_spec(gui_app_t *app, const char *arg, const char *source) {
    /* One view = Single, two = Split, four = Quad (2x2: left, right,
     * bottom-left, bottom-right; harrypm 2026-12-07). */
    const char *usage = "--panel-view: expected <a|b>:<view>[,<view>] (Split) or "
                        "<a|b>:<view>,<view>,<view>,<view>[,full] (Quad / Quad Full) with views "
                        "waveform|fft|video|hifi|vector|wfm|histogram|spectro|radio "
                        "(waterfall = spectro, Dir Vertical)";
    char ch = arg ? (char)tolower((unsigned char)arg[0]) : 0;
    if ((ch != 'a' && ch != 'b') || arg[1] != ':') {
        fprintf(stderr, "%s (got '%s')\n", usage, arg ? arg : "");
        return false;
    }
    int views[PANEL_SLOT_MAX]; bool vert[PANEL_SLOT_MAX] = { false };
    int n = 0;
    bool full = false;   /* trailing ",full" after four views = Quad Full */
    for (const char *at = arg + 2; ; ) {
        const char *comma = strchr(at, ',');
        size_t len = comma ? (size_t)(comma - at) : strlen(at);
        if (n == PANEL_SLOT_MAX && !comma && len == 4 && strncmp(at, "full", 4) == 0) { full = true; break; }
        if (n == PANEL_SLOT_MAX) { n = -1; break; }
        views[n] = gui_parse_panel_view_name(at, len, &vert[n]);
        if (views[n] < 0) { n = -1; break; }
        n++;
        if (!comma) break;
        at = comma + 1;
    }
    if (n != 1 && n != 2 && n != 4) {
        fprintf(stderr, "%s (got '%s')\n", usage, arg);
        return false;
    }
    channel_panel_config_t *config = (ch == 'a') ? &app->panel_config_a : &app->panel_config_b;
    panel_config_set_layout(config, n == 4 ? (full ? 3 : 2) : n == 2 ? 1 : 0);
    char desc[160]; size_t dl = 0; desc[0] = '\0';
    for (int s = 0; s < n; ++s) {
        panel_config_set_slot_view(config, s, (panel_view_type_t)views[s]);
        if (vert[s] && panel_slot_state(config, s))
            gui_spectrogram_set_vertical(panel_slot_state(config, s), true);
        int w = snprintf(desc + dl, sizeof(desc) - dl, "%s%s%s", s ? " | " : "",
                         panel_view_type_name((panel_view_type_t)views[s]), vert[s] ? " (Dir Vertical)" : "");
        if (w > 0 && (size_t)w < sizeof(desc) - dl) dl += (size_t)w;
    }
    fprintf(stderr, "[AUTO] %s: channel %c %s%s\n", source, ch == 'a' ? 'A' : 'B', desc,
            full ? " (Quad Full)" : "");
    return true;
}

// Saved panel setup (settings panel_view_* / video_decoder_*; harrypm
// 2026-11-19: keep the per-channel monitoring config across launches).

static void gui_panel_settings_capture(gui_app_t *app) {
    for (int ch = 0; ch < 2; ch++) {
        const channel_panel_config_t *cfg = ch ? &app->panel_config_b : &app->panel_config_a;
        char *views = ch ? app->settings.panel_view_b : app->settings.panel_view_a;
        char *decs = ch ? app->settings.video_decoder_b : app->settings.video_decoder_a;
        const size_t vsz = sizeof(app->settings.panel_view_a), dsz = sizeof(app->settings.video_decoder_a);
        gui_panel_config_lock(app);
        const int n = panel_slot_count(cfg);   /* 1 / 2 / 4: Single / Split / Quad */
        panel_view_type_t v[PANEL_SLOT_MAX];
        char d[PANEL_SLOT_MAX][48];
        for (int s = 0; s < n; ++s) {
            v[s] = panel_slot_view(cfg, s);
            d[s][0] = '\0';
            if (v[s] == PANEL_VIEW_CVBS && panel_slot_state(cfg, s))
                gui_video_panel_describe(panel_slot_state(cfg, s), d[s], sizeof(d[s]));
            if (!d[s][0]) snprintf(d[s], sizeof(d[s]), "-");
        }
        atomic_flag_clear(&app->panel_config_lock);
        size_t vl = 0, dl = 0;
        const bool full = cfg->quad && cfg->whole;   /* Quad Full: trailing ",full" */
        views[0] = decs[0] = '\0';
        for (int s = 0; s < n; ++s) {
            int w = snprintf(views + vl, vsz - vl, "%s%s", s ? "," : "", panel_view_type_name(v[s]));
            if (w > 0 && (size_t)w < vsz - vl) vl += (size_t)w;
            w = snprintf(decs + dl, dsz - dl, "%s%s", s ? "," : "", d[s]);
            if (w > 0 && (size_t)w < dsz - dl) dl += (size_t)w;
        }
        if (full && vl + 5 < vsz) snprintf(views + vl, vsz - vl, ",full");
    }
}

static void gui_panel_settings_apply_decoder(void *state, const char *key, size_t len) {
    if (len == 0 || (len == 1 && key[0] == '-')) return;
    (void)gui_video_panel_restore(state, key, len);
    gui_video_panel_apply_launch(state);   // --video wins over the saved setup
}

static void gui_panel_settings_apply(gui_app_t *app) {
    for (int ch = 0; ch < 2; ch++) {
        const char *views = ch ? app->settings.panel_view_b : app->settings.panel_view_a;
        const char *decs = ch ? app->settings.video_decoder_b : app->settings.video_decoder_a;
        if (!views[0]) continue;
        char spec[80];   /* "a:" + up to four view names */
        snprintf(spec, sizeof(spec), "%c:%s", ch ? 'b' : 'a', views);
        if (!gui_apply_panel_view_spec(app, spec, "saved panels")) continue;   // stale names: keep defaults
        channel_panel_config_t *cfg = ch ? &app->panel_config_b : &app->panel_config_a;
        const char *at = decs;
        for (int s = 0; s < panel_slot_count(cfg) && at; ++s) {
            const char *comma = strchr(at, ',');
            const size_t len = comma ? (size_t)(comma - at) : strlen(at);
            if (panel_slot_view(cfg, s) == PANEL_VIEW_CVBS && panel_slot_state(cfg, s))
                gui_panel_settings_apply_decoder(panel_slot_state(cfg, s), at, len);
            at = comma ? comma + 1 : NULL;
        }
        fprintf(stderr, "[AUTO] saved panels: channel %c video decoders %s\n", ch ? 'B' : 'A',
                decs[0] ? decs : "(none)");
    }
}

int main(int argc, char **argv) {
    if (!file_init_utf8_argv(&argc, &argv)) return 1;
    /* --debug / --debug-log <file>, wherever they stand on the command line:
     * set up before anything else runs. Each source file keeps its first
     * misrc_debug_enabled() answer, and the log file has to be in place
     * before the first line is printed. */
    gui_debug_args_t debug_args;
    bool debug_log_open = false;
    static char debug_log_path[FILE_PATH_MAX];
    gui_debug_scan_args(argc, argv, &debug_args);
    if (debug_args.enabled) {
        char debug_log_error[FILE_PATH_MAX + 128] = "";
        const bool debug_continues = gui_debug_run_continues();
        s_debug_mode = true;
        gui_debug_enable_env();
        if (debug_args.log_path) {
            if (gui_debug_log_absolute(debug_args.log_path, debug_log_path, sizeof(debug_log_path))) {
#if !defined(_WIN32)
                /* The absolute path takes the argument's place: an instance
                 * the program restarts (macOS administrator rights) begins
                 * in another folder. Not on Windows: nothing restarts there,
                 * and utf8_argv.c frees every argument at exit. */
                argv[debug_args.log_arg_index] = debug_log_path;
#endif
                debug_log_open = gui_debug_log_open(debug_log_path, debug_continues,
                                                    debug_log_error, sizeof(debug_log_error));
            } else {
                snprintf(debug_log_error, sizeof(debug_log_error), "the file name is too long");
            }
        }
#if defined(_WIN32)
        if (!debug_log_open) gui_enable_debug_console();
#endif
        if (debug_args.log_path && !debug_log_open) {
            fprintf(stderr, "misrc_gui: --debug-log: %s; the debug output stays here\n", debug_log_error);
        }
        gui_debug_print_header(MIRSC_TOOLS_VERSION, argc, argv,
                               debug_log_open ? debug_log_path : NULL, debug_continues);
    }
#if MISRC_THRD_CORE_SET_AFFINITY
    {
        /* MISRC's own cores (common/threading.h): set before any thread
         * exists, so every one - capture, writers, preview, render -
         * inherits it. Low-power systems keep every core instead.
         * MISRC_CPU_CORES=<n> sizes it, 0 turns it off. */
        char core_set[640];
        thrd_set_main_is_ui();
        (void)thrd_apply_process_core_set(core_set, sizeof(core_set));
        fprintf(stderr, "[THREAD] %s\n", core_set);
    }
#endif
    bool debug_view = false;
    bool show_help = false;
    bool show_version = false;
    bool smoke_test = false;
    bool auto_connect = false;
    bool headless_server = false;
    bool has_capture_arg = false;
    const char *config_path = NULL;  /* --config <path> override */
    const char *select_device_arg = NULL;  /* --select-device <index-or-name> */
    int hifi_src_arg = -1, hifi_fmt_arg = -1, hifi_on_arg = -1;   /* --hifi (applied after settings load) */
    const char *gen_system_arg = NULL;    /* --gen-system <pal|ntsc|secam|mesecam|0-3> */
    const char *gen_format_arg = NULL;    /* --gen-format <vhs|svhs|betamax|video8|hi8|0-4> */
    const char *panel_view_args[2] = {0}; /* --panel-view <a|b>:<left>[,<right>] */
    int panel_view_arg_count = 0;
    bool auto_capture = false;             /* --auto-capture */
    double auto_pause_s = -1.0;            /* --auto-pause <seconds> */
    double auto_step_at = -1.0;            /* MISRC_DEBUG_AUTOSTEP schedule */
    bool auto_record_given = false;        /* --auto-record <seconds> seen */
    int auto_record_seconds = 0;           /* --auto-record seconds */
    gui_update_cli_mode_t update_cli_mode = GUI_UPDATE_CLI_NONE; /* headless update CLI */
    bool update_cli_mode_error = false;   /* more than one update mode flag given */
    const char *update_manifest_source = NULL;  /* --update-manifest <url-or-path> */
    bool update_cli_yes = false;                 /* --install-update confirmation */
    // Positional playback files (see print_usage): bare paths with no capture
    // flags seen, collected for the launch-time drop-pipeline load.
    const char *positional_files[8] = {0};
    int positional_file_count = 0;
    // First pass: classify args. Any arg that isn't a pure GUI flag is treated
    // as a capture arg and routes the process into headless CLI capture mode
    // (the full misrc_capture CLI), so the GUI binary doubles as the CLI tool
    // when invoked from a terminal with capture options. EXCEPTION: a bare
    // path (not a flag, no capture flag seen) is a positional playback file.
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if ((strcmp(a, "--help") == 0) || (strcmp(a, "-h") == 0)) {
            show_help = true;
            continue;
        }
        if (strcmp(a, "--version") == 0) {
            show_version = true;
            continue;
        }
        if (strcmp(a, "--smoke-test") == 0) {
            smoke_test = true;
            continue;
        }
        if (strcmp(a, "--headless-server") == 0) {
            headless_server = true;
            continue;
        }
        if (strcmp(a, "--auto-connect") == 0) {
            auto_connect = true;
            continue;
        }
        if (strcmp(argv[i], "--debug-view") == 0) {
            debug_view = true;
            continue;
        }
        if (strcmp(a, "--debug") == 0) {
            // Full debug mode, set up at the top of main(). A GUI flag: it
            // must not route into the capture CLI. Includes --debug-view.
            debug_view = true;
            continue;
        }
        if (strcmp(a, "--debug-log") == 0) {
            // --debug-log <file>: debug mode with the output in <file>.
            // Consumes the next arg (same test as the scan at the top).
            if (i + 1 >= argc || !gui_debug_log_value_ok(argv[i + 1])) {
                fprintf(stderr, "--debug-log requires a <file> value\n");
                return 1;
            }
            i++;
            debug_view = true;
            continue;
        }
        if (strcmp(a, "--config") == 0) {
            // --config <path>: load settings from <path> instead of the
            // platform default. Consumes the next arg. Recognized as a GUI
            // flag so it is NOT treated as a capture arg (which would route
            // the process into headless CLI capture mode).
            if (i + 1 < argc) {
                config_path = argv[++i];
            }
            continue;
        }
        if (strcmp(a, "--select-device") == 0) {
            // --select-device <index-or-name>: explicit device selection for
            // automated runs. Consumes the next arg.
            if (i + 1 < argc) {
                select_device_arg = argv[++i];
            }
            continue;
        }
        if (strcmp(a, "--simulate-device") == 0) {
            // --simulate-device <kind>[+mod...]: list a device that is not
            // attached, to check its UX without the hardware
            // (input/gui_device_sim.h). Repeatable. Must run before the first
            // device enumeration, which this loop does. Fail fast on a bad kind.
            char sim_err[640];
            if (i + 1 >= argc) {
                fprintf(stderr, "--simulate-device needs a kind:\n%s", gui_device_sim_kinds_help());
                return 1;
            }
            if (!gui_device_sim_add(argv[++i], sim_err, sizeof(sim_err))) {
                fprintf(stderr, "%s\n", sim_err);
                return 1;
            }
            fprintf(stderr, "[SIM] simulated device: %s\n", argv[i]);
            continue;
        }
        if (strcmp(a, "--gen-system") == 0) {
            // --gen-system <pal|ntsc|secam|mesecam|0-3>: preload the Test Gen
            // system (hard rule dev/gui_automation_flags_rules.md). Consumes
            // the next arg; validated after the settings load, fail fast.
            if (i + 1 < argc) {
                gen_system_arg = argv[++i];
            } else {
                fprintf(stderr, "--gen-system requires a <pal|ntsc|secam|mesecam|0-3> value\n");
                return 1;
            }
            continue;
        }
        if (strcmp(a, "--gen-format") == 0) {
            // --gen-format <vhs|svhs|betamax|video8|hi8|0-4>: preload the
            // Test Gen tape format (RF modulation family). Same pattern.
            if (i + 1 < argc) {
                gen_format_arg = argv[++i];
            } else {
                fprintf(stderr, "--gen-format requires a <vhs|svhs|betamax|video8|hi8|0-4> value\n");
                return 1;
            }
            continue;
        }
        if (strcmp(a, "--panel-view") == 0) {
            // --panel-view <a|b>:<left>[,<right>]: preset a channel's panel
            // view(s) (hard rule dev/gui_automation_flags_rules.md).
            // Validated after app init, fail fast.
            if (i + 1 < argc && panel_view_arg_count < 2) {
                panel_view_args[panel_view_arg_count++] = argv[++i];
            } else {
                fprintf(stderr, "--panel-view requires <a|b>:<v>[,<v>[,<v>,<v>]] (at most twice)\n");
                return 1;
            }
            continue;
        }
        if (strcmp(a, "--wfm") == 0) {
            // --wfm <key=value,...>: launch state of new WFM panels (hard rule
            // dev/gui_automation_flags_rules.md). Validated here, fail fast;
            // applied before --panel-view creates any panel.
            if (i + 1 >= argc) {
                fprintf(stderr, "--wfm requires <key=value,...>\n");
                return 1;
            }
            if (!gui_wfm_panel_apply_launch_arg(argv[++i])) return 1;
            continue;
        }
        if (strcmp(a, "--histogram") == 0) {
            // --histogram <key=value,...>: launch state of new Histogram
            // panels incl. the Parade mode (hard rule
            // dev/gui_automation_flags_rules.md).
            if (i + 1 >= argc) {
                fprintf(stderr, "--histogram requires <key=value,...>\n");
                return 1;
            }
            if (!gui_histogram_panel_apply_launch_arg(argv[++i])) return 1;
            continue;
        }
        if (strcmp(a, "--popout") == 0) {
            // --popout <a|b>:<left|right>[,...]: open pop-out panel windows
            // at launch (hard rule dev/gui_automation_flags_rules.md).
            if (i + 1 >= argc) {
                fprintf(stderr, "--popout requires <a|b>:<left|right|bottom-left|bottom-right>[,...]\n");
                return 1;
            }
            if (!gui_popout_apply_launch_arg(argv[++i])) return 1;
            continue;
        }
        if (strcmp(a, "--hifi") == 0) {
            // --hifi <key=value,...>: Hi-Fi on CH3/4 source / format
            // (settings, applied after the settings load) and the HiFi
            // panel span (hard rule dev/gui_automation_flags_rules.md).
            if (i + 1 >= argc) {
                fprintf(stderr, "--hifi requires <key=value,...>\n");
                return 1;
            }
            if (!gui_hifi_panel_apply_launch_arg(argv[++i], &hifi_src_arg, &hifi_fmt_arg, &hifi_on_arg)) return 1;
            continue;
        }
        if (strcmp(a, "--vector") == 0) {
            // --vector <key=value,...>: launch state of new vectorscope
            // panels (hard rule dev/gui_automation_flags_rules.md).
            // Validated here, fail fast; applied before --panel-view
            // creates any panel.
            if (i + 1 >= argc) {
                fprintf(stderr, "--vector requires <key=value,...>\n");
                return 1;
            }
            if (!gui_vectorscope_panel_apply_launch_arg(argv[++i])) return 1;
            continue;
        }
        if (strcmp(a, "--titlebar") == 0) {
            // --titlebar app|system: Windows caption drawn by the app in its
            // own colours (default) or the system dark caption.
            if (i + 1 >= argc || (strcmp(argv[i + 1], "app") && strcmp(argv[i + 1], "system"))) {
                fprintf(stderr, "--titlebar requires app|system\n");
                return 1;
            }
            s_titlebar_arg = strcmp(argv[++i], "app") == 0;
            fprintf(stderr, "[AUTO] --titlebar: %s\n", s_titlebar_arg ? "app" : "system");
            continue;
        }
        if (strcmp(a, "--video-frame") == 0) {
            // --video-frame active|full: Frame of new Video panels (default Full).
            if (i + 1 >= argc) {
                fprintf(stderr, "--video-frame requires active|full\n");
                return 1;
            }
            if (!gui_video_apply_frame_arg(argv[++i])) return 1;
            continue;
        }
        if (strcmp(a, "--radio") == 0) {
            // --radio tune=<Hz>: Radio panel tuning line (offset from the
            // I/Q centre; hard rule dev/gui_automation_flags_rules.md).
            if (i + 1 >= argc) {
                fprintf(stderr, "--radio requires <key=value,...>\n");
                return 1;
            }
            if (!gui_demod_apply_launch_arg(argv[++i])) return 1;
            continue;
        }
        if (strcmp(a, "--rtl-layout") == 0) {
            // --rtl-layout on|off: CH1 single Radio on an RTL-SDR (default on).
            if (i + 1 >= argc || (strcmp(argv[i + 1], "on") != 0 && strcmp(argv[i + 1], "off") != 0)) {
                fprintf(stderr, "--rtl-layout requires on|off\n");
                return 1;
            }
            s_rtl_layout_enabled = strcmp(argv[++i], "on") == 0;
            fprintf(stderr, "[AUTO] --rtl-layout: %s\n", s_rtl_layout_enabled ? "on" : "off");
            continue;
        }
        if (strcmp(a, "--name-hints") == 0) {
            // --name-hints on|off: player-mode decoder / TV system from the
            // playback file name (default on).
            if (i + 1 >= argc) {
                fprintf(stderr, "--name-hints requires on|off\n");
                return 1;
            }
            if (!gui_video_apply_name_hints_arg(argv[++i])) return 1;
            continue;
        }
        if (strcmp(a, "--video") == 0) {
            // --video decoder=cvbs|rf,system=..,format=..: decoder mode of new
            // Video panels (hard rule dev/gui_automation_flags_rules.md).
            if (i + 1 >= argc) {
                fprintf(stderr, "--video requires <key=value,...>\n");
                return 1;
            }
            if (!gui_video_apply_decoder_arg(argv[++i])) return 1;
            continue;
        }
        if (strcmp(a, "--video-fields") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "--video-fields requires frame|split|field\n");
                return 1;
            }
            if (!gui_video_apply_field_view_arg(argv[++i])) return 1;
            continue;
        }
        if (strcmp(a, "--wave") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "--wave requires key=value[,...]\n");
                return 1;
            }
            if (!gui_waveform_apply_launch_arg(argv[++i])) return 1;
            continue;
        }
        if (strcmp(a, "--markers") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "--markers requires <a|b>:in=<samples>,out=<samples>,menu=open|closed\n");
                return 1;
            }
            if (!gui_parse_markers_arg(argv[++i])) return 1;
            continue;
        }
        if (strcmp(a, "--spectro") == 0) {
            // --spectro <key=value,...>: launch state of new Spectro panels
            // (hard rule dev/gui_automation_flags_rules.md). Validated here,
            // fail fast; applied before --panel-view creates any panel.
            if (i + 1 >= argc) {
                fprintf(stderr, "--spectro requires <key=value,...>\n");
                return 1;
            }
            if (!gui_spectrogram_apply_launch_arg(argv[++i])) return 1;
            continue;
        }
        if (strcmp(a, "--auto-capture") == 0) {
            auto_capture = true;
            continue;
        }
        if (strcmp(a, "--seek") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "--seek requires [a:|b:]<time> (hh:mm:ss[.fff], mm:ss or seconds)\n");
                return 1;
            }
            if (!gui_parse_seek_arg(argv[++i])) return 1;
            continue;
        }
        if (strcmp(a, "--auto-pause") == 0) {
            // --auto-pause <seconds>: pause playback once, that long after it
            // starts (the Pause control's launch state; automated paused-view
            // checks - dev/gui_automation_flags_rules.md).
            char *end = NULL;
            if (i + 1 >= argc || (auto_pause_s = strtod(argv[i + 1], &end), !end || *end) ||
                !(auto_pause_s >= 0.0) || auto_pause_s > 3600.0) {
                fprintf(stderr, "--auto-pause requires <seconds> (0..3600)\n");
                return 1;
            }
            i++;
            fprintf(stderr, "[AUTO] --auto-pause: %.2f s after playback starts\n", auto_pause_s);
            continue;
        }
        if (strcmp(a, "--auto-record") == 0) {
            // --auto-record <seconds>: unattended record cycle. Consumes the
            // next arg.
            if (i + 1 < argc) {
                auto_record_given = true;
                auto_record_seconds = atoi(argv[++i]);
            }
            continue;
        }
        if (strcmp(a, "--check-update") == 0 ||
            strcmp(a, "--update-dry-run") == 0 ||
            strcmp(a, "--install-update") == 0) {
            // Headless update mode flags (GUI flags: must NOT route into the
            // capture CLI). At most one mode per invocation.
            gui_update_cli_mode_t wanted =
                (strcmp(a, "--check-update") == 0) ? GUI_UPDATE_CLI_CHECK
                : (strcmp(a, "--update-dry-run") == 0) ? GUI_UPDATE_CLI_DRY_RUN
                : GUI_UPDATE_CLI_INSTALL;
            if (update_cli_mode != GUI_UPDATE_CLI_NONE) {
                update_cli_mode_error = true;
            }
            update_cli_mode = wanted;
            continue;
        }
        if (strcmp(a, "--update-manifest") == 0) {
            // --update-manifest <url-or-path>: manifest source override for
            // diagnostics/automated tests. Consumes the next arg.
            if (i + 1 < argc) {
                update_manifest_source = argv[++i];
            } else {
                fprintf(stderr, "--update-manifest requires a <url-or-path> value\n");
                return 1;
            }
            continue;
        }
        if (strcmp(a, "--yes") == 0) {
            update_cli_yes = true;
            continue;
        }
        if (a[0] != '\0' && a[0] != '-' && !has_capture_arg) {
            // Bare path with no capture flag seen: a positional playback file
            // (misrc_gui <file> [...] / Finder "Open With"). Capture-flag
            // values never land here (their flags set has_capture_arg first),
            // so the headless CLI routing is unchanged.
            if (positional_file_count <
                (int)(sizeof(positional_files) / sizeof(positional_files[0]))) {
                positional_files[positional_file_count++] = a;
            } else {
                fprintf(stderr, "Too many positional files (max %d); ignoring: %s\n",
                        (int)(sizeof(positional_files) / sizeof(positional_files[0])), a);
            }
            continue;
        }
        has_capture_arg = true;
    }
#if !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)
    // Headless CLI capture mode: run as the full misrc_capture CLI (no window).
    // misrc_capture_main handles --device-list/--devices, -a/-b/-r/-x, -f, -n/-t,
    // resample/audio opts, and prints full CLI usage on an incomplete combo.
    if (has_capture_arg && !headless_server) {
        if (s_debug_mode) {
            // The debug mode is already set up; the capture CLI does not
            // know its two flags, so it gets the command line without them.
            int capture_argc = 0;
            char **capture_argv = gui_debug_strip_args(argc, argv, &capture_argc);
            if (capture_argv) {
                const int capture_rc = misrc_capture_main(capture_argc, capture_argv);
                free(capture_argv);
                return capture_rc;
            }
        }
        return misrc_capture_main(argc, argv);
    }
#endif
    if (show_help) {
        print_usage(argv[0]);
        return 0;
    }
    if (show_version) {
        fprintf(stdout, "%s\n", MIRSC_TOOLS_VERSION);
        return 0;
    }
    if (smoke_test) {
#if defined(_WIN32) && defined(ENABLE_MWADC)
        // The bundled Magewell driver DLL extracts, loads and has the
        // expected API (CI sets MISRC_SMOKE_REQUIRE_MWADC=1).
        return gui_mwadc_bundle_smoke_test();
#else
        return 0;
#endif
    }
    if (update_cli_mode != GUI_UPDATE_CLI_NONE || update_cli_mode_error) {
        // Headless update mode: fully windowless, before settings/elevation.
        if (update_cli_mode_error) {
            fprintf(stderr, "pass at most one of --check-update/--update-dry-run/--install-update\n");
            return 1;
        }
        return gui_run_update_cli(update_cli_mode, update_manifest_source, update_cli_yes);
    }
    if (headless_server) {
        if (has_capture_arg || auto_connect || auto_capture || auto_record_given ||
            update_cli_mode != GUI_UPDATE_CLI_NONE) {
            fprintf(stderr, "Headless server flags cannot be combined with capture/update/auto flags\n");
            return 2;
        }
#if defined(__linux__) && !defined(__ANDROID__)
        return gui_run_role_headless_server(config_path, select_device_arg, debug_view);
#else
        fprintf(stderr, "Headless server currently supported on Linux only\n");
        return 2;
#endif
    }
    if (auto_record_given && auto_record_seconds < 1) {
        fprintf(stderr, "--auto-record requires a positive <seconds> value\n");
        return 1;
    }
    if (auto_connect && !config_path) {
        // --auto-connect requires --config so the net_mode/host are known.
        // Without a config the stock loadup is Local and there is nothing to
        // auto-connect to.
        fprintf(stderr, "--auto-connect requires --config <path> (need a server/client config)\n");
        return 1;
    }
#if defined(__APPLE__)
    if (s_debug_mode) {
        s_macos_relaunch_note = debug_log_open
            ? "[DEBUG] restarting with administrator rights; the log continues in the same file\n"
            : "[DEBUG] restarting with administrator rights. macOS gives the restarted program no "
              "terminal, so its output is lost: add --debug-log <file> to keep it\n";
    }
    int elevate_rc = gui_macos_relaunch_as_admin_if_needed(argc, argv);
    if (elevate_rc > 0) {
        return 0;
    }
    if (elevate_rc < 0) {
        fprintf(stderr, "Administrator permissions are required for MS2130 hsdaoh/libusb capture.\n");
        return 1;
    }
    /* On macOS (especially Apple Silicon), mark the process as a foreground
     * application and clear any inherited darwin-background throttling bit.
     * When misrc_gui is launched via osascript "do shell script ... with
     * administrator privileges", the child process often inherits a task
     * role that biases every thread to the efficiency cluster regardless of
     * thread-level QoS. This call fixes that before any capture threads
     * are created. */
    macos_process_prefer_p_cores();
#endif

#if defined(_WIN32)
    // --debug-view alone. The debug mode chose its output at the top of
    // main(): a console here would take it back from the log file.
    if (debug_view && !s_debug_mode) {
        gui_enable_debug_console();
    }
#endif
    // Initialize application state
    gui_app_t app = {0};
    app.fonts = fonts;
    gui_reconnect_target_t reconnect_target = {0};

    // Initialize sample rate early (before any capture/rendering can occur)
    atomic_store(&app.sample_rate, DEFAULT_SAMPLE_RATE);

    // Load persistent settings (includes desktop path defaults). If --config
    // <path> was passed, load from that file instead of the platform default
    // so automated tests can launch the GUI with a pre-written config.
    gui_settings_set_override_path(config_path);
    gui_settings_load(&app.settings);
    if (s_debug_mode) fprintf(stderr, "[DEBUG] settings file: %s\n", gui_settings_file_path());
#if defined(__ANDROID__)
    // Render the existing UI without layout zoom on Android. The touch
    // viewport scales the whole frame, including its outer borders.
    app.settings.ui_scale_percent = GUI_UI_SCALE_DEFAULT_PERCENT;
#endif
    gui_ui_set_scale_percent(app.settings.ui_scale_percent);
    // --gen-system / --gen-format launch overrides (hard rule
    // dev/gui_automation_flags_rules.md: every GUI element carries an
    // automation trigger). Applied AFTER the settings load so a flag beats
    // both the defaults and any --config values; the startup push below and
    // the simulated capture thread both read the final values. Note: a
    // session that saves settings persists the overridden values.
    if (gen_system_arg) {
        int gen_sys = gui_parse_gen_system(gen_system_arg);
        if (gen_sys < 0) {
            fprintf(stderr,
                    "--gen-system: unknown system '%s' (pal|ntsc|secam|mesecam or 0-3)\n",
                    gen_system_arg);
            return 1;
        }
        app.settings.video_system = gen_sys;
        fprintf(stderr, "[AUTO] --gen-system: %s\n",
                gen_sys == 3 ? "MESECAM" :
                gen_sys == 2 ? "SECAM" :
                gen_sys == 1 ? "NTSC" : "PAL");
    }
    if (gen_format_arg) {
        int gen_fmt = gui_parse_gen_format(gen_format_arg);
        if (gen_fmt < 0) {
            fprintf(stderr,
                    "--gen-format: unknown format '%s' (vhs|svhs|betamax|video8|hi8 or 0-4)\n",
                    gen_format_arg);
            return 1;
        }
        app.settings.gen_tape_format = gen_fmt;
        fprintf(stderr, "[AUTO] --gen-format: %s\n",
                gen_fmt == 4 ? "Hi8" :
                gen_fmt == 3 ? "Video8" :
                gen_fmt == 2 ? "Betamax" :
                gen_fmt == 1 ? "S-VHS" : "VHS");
    }
    // Push the persisted CVBS System selection (0=PAL/1=NTSC/2=SECAM/
    // 3=MESECAM) into the video panel decoders: every created panel starts
    // in the user's last-selected system instead of hardcoded PAL
    // (MESECAM: composite decoders start in SECAM, RF preview in MESECAM).
    gui_cvbs_set_default_system(app.settings.video_system);
    if (hifi_src_arg >= 0) app.settings.hifi34_source = hifi_src_arg;
    if (hifi_fmt_arg >= 0) app.settings.hifi34_format = hifi_fmt_arg;
    if (hifi_on_arg >= 0) app.settings.hifi34_enabled = hifi_on_arg != 0;
    gui_demod_apply_launch_settings(&app);   // --radio settings keys (before any capture opens)
    // 50 ohm CVBS mode only on a DdD source (device or DdD file), and the
    // Hi-Fi on CH3/4 decoder's RF tap / monitor hooks.
    gui_cvbs_set_ddd_query(gui_source_is_ddd);
    gui_hifi34_init(&app);
    gui_playback_set_decode_busy_query(gui_video_rf_decode_busy);
    gui_playback_set_step_ahead_query(gui_video_rf_step_ahead);
    gui_playback_set_rf_preview_query(gui_video_rf_preview_shown);
    gui_video_set_rf_scope_provider(gui_rf_scopes_sink);   // Vector / WFM on RF Preview output
    gui_popout_restore(&app);   // queues saved pop-outs; opened on the first frame

    // Capture limit should not persist across relaunches.
    app.settings.capture_limit_seconds = 0;

#if defined(__linux__) && !defined(__ANDROID__)
    /* raylib 5.5 carries on after GLFW fails to reach the X server and
     * crashes in GL setup, so check the display first and say why. */
    {
        void *probe_display = XOpenDisplay(NULL);
        if (!probe_display) {
            const char *display_env = getenv("DISPLAY");
            fprintf(stderr, "misrc_gui: cannot open the X display %s%s%s: the GUI needs an X server "
                            "or Xwayland\n",
                    display_env ? "\"" : "(DISPLAY is not set)",
                    display_env ? display_env : "", display_env ? "\"" : "");
            return 1;
        }
        XCloseDisplay(probe_display);
    }

    /* GPU rescue: several ARM SBC GPU drivers (Panfrost/Mali, Pi-class V3D)
     * cannot provide the desktop OpenGL context raylib requests, and raylib
     * 5.5 dies inside InitWindow() on GLFW error 65543 (GLXBadFBConfig)
     * before control returns, so the failure cannot be detected after the
     * call. Supervise the first attempt in a forked child instead: if it
     * exits nonzero within the grace window, re-exec once with llvmpipe
     * software rendering and MSAA disabled (see window_flags below). The
     * MISRC_GL_RESCUE_ACTIVE env guard prevents retry loops. Once the child
     * survives early init, the supervisor stays as an idle parent until the
     * child ends and exits with its status, so whatever started the program
     * (a terminal, a script, a launcher, a test harness) still sees it run
     * for its whole life and gets its real exit code. */
    if (getenv("DISPLAY") != NULL && getenv("MISRC_GL_RESCUE_ACTIVE") == NULL)
    {
        pid_t rescue_child = fork();
        if (rescue_child > 0)
        {
            int rescue_status = 0;
            bool rescue_dead = false;
            for (int rescue_waited_ms = 0; rescue_waited_ms < 2000; rescue_waited_ms += 50)
            {
                if (waitpid(rescue_child, &rescue_status, WNOHANG) == rescue_child)
                {
                    rescue_dead = true;
                    break;
                }
                const struct timespec rescue_nap = { .tv_sec = 0, .tv_nsec = 50000000 };
                nanosleep(&rescue_nap, NULL);
            }
            if (rescue_dead && rescue_status != 0)
            {
                fprintf(stderr, "misrc_gui: hardware OpenGL unavailable - retrying with software rendering\n");
                setenv("MISRC_GL_RESCUE_ACTIVE", "1", 1);
                setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
                execv("/proc/self/exe", argv);
                fprintf(stderr, "misrc_gui: GPU rescue re-exec failed\n");
                _exit(127);
            }
            if (!rescue_dead)
            {
                /* Termination requests sent to this pid reach the window
                 * process. Ctrl+C in a terminal already signals the whole
                 * process group, so the child gets SIGINT/SIGQUIT directly. */
                s_rescue_child = rescue_child;
                signal(SIGTERM, rescue_forward_signal);
                signal(SIGHUP, rescue_forward_signal);
                signal(SIGINT, SIG_IGN);
                signal(SIGQUIT, SIG_IGN);
                for (;;)
                {
                    pid_t got = waitpid(rescue_child, &rescue_status, 0);
                    if (got == rescue_child) break;
                    if (got < 0 && errno != EINTR) _exit(1);
                }
            }
            if (WIFSIGNALED(rescue_status)) _exit(128 + WTERMSIG(rescue_status));
            _exit(WIFEXITED(rescue_status) ? WEXITSTATUS(rescue_status) : 1);
        }
        /* Child (or failed fork) falls through to the real init below. */
    }
#endif
    // --simulate-device feeder threads: after the fork above, which keeps
    // only the calling thread.
    gui_device_sim_start();
    gui_simulated_bind_app(&app);   // the simulated devices' lossless pacing reads its pipeline

    // Initialize raylib window
    unsigned int window_flags = FLAG_WINDOW_RESIZABLE | FLAG_VSYNC_HINT;
#if defined(__linux__) && !defined(__ANDROID__)
    if (getenv("MISRC_GL_RESCUE_ACTIVE") == NULL)
#endif
        window_flags |= FLAG_MSAA_4X_HINT;
#if defined(_WIN32)
    // Created hidden, shown once the caption is themed (no light flash).
    window_flags |= FLAG_WINDOW_HIDDEN;
#endif
    SetConfigFlags(window_flags);
    // Keep defaults usable while fitting common laptop screens.
    const int default_window_width = 1425;
    const int default_window_height = 720;
    // Allow quarter-screen tiling and compact desktop snapping on common displays.
    const int min_window_width = 640;
    const int min_window_height = 360;
    char window_title[128];
    snprintf(window_title, sizeof(window_title), "MISRC Capture %s", MIRSC_TOOLS_VERSION);
#if defined(__linux__) && !defined(__ANDROID__)
    /* X11 window identity for launcher/taskbar matching. GLFW (raylib) sets
     * WM_CLASS = { RESOURCE_NAME env (else the title), the title } when the
     * native window is created, so the class used to be the versioned title
     * ("MISRC Capture v1.2.2") and changed every release, which left the
     * desktop launcher's StartupWMClass stale after every update. Pin the
     * instance name here (AppRun exports the same value) and create the window
     * with the fixed title below; the versioned title is applied afterwards and
     * only changes the title bar. Must match StartupWMClass in
     * assets/appimage/misrc_gui.desktop and AppRun (checked by ci_guard_tests). */
    setenv("RESOURCE_NAME", "misrc_gui", 0);
#endif
    InitWindow(default_window_width, default_window_height, MISRC_WINDOW_CLASS_TITLE);
    SetWindowTitle(window_title);
    Image app_icon = LoadImageFromMemory(".png", misrc_icon_png_data, misrc_icon_png_data_size);
    if (app_icon.data != NULL) {
        SetWindowIcon(app_icon);
        gui_popout_set_icon(app_icon);   // pop-out windows: same icon
#if defined(_WIN32)
        gui_ui_set_window_caption(window_title, LoadTextureFromImage(app_icon));
#endif
        UnloadImage(app_icon);
    }
#if defined(_WIN32)
    gui_win32_window_theme(GetWindowHandle());
    // Subclass now (idempotent; the modal frame callback is set later) so
    // the app-drawn caption is in place before the first show.
    (void)gui_win32_modal_install();
    if (s_titlebar_arg >= 0) app.settings.titlebar_app = s_titlebar_arg != 0;
    gui_win32_caption_enable(app.settings.titlebar_app);
    ClearWindowState(FLAG_WINDOW_HIDDEN);
#endif
    SetWindowMinSize(min_window_width, min_window_height);
    SetTraceLogLevel(debug_view ? LOG_INFO : LOG_WARNING);
    SetTargetFPS(60);
    SetExitKey(0);  // Disable escape key auto-close

    // Load embedded Inter font directly from memory (Apache 2.0 licensed)
    // Font data is ~342KB and embedded as a C array for complete portability
    int inter_codepoints[257];
    for (int i = 0; i < 256; i++) inter_codepoints[i] = i + 32;
    inter_codepoints[256] = 0x03A9;  // Ω, CVBS 50-ohm control
    fonts[0] = LoadFontFromMemory(".ttf", inter_font_data, inter_font_data_size,
                                  UI_FONT_ATLAS_SIZE, inter_codepoints, 257);
    if (fonts[0].texture.id == 0) {
        fprintf(stderr, "Error: Failed to load embedded Inter font data\n");
        CloseWindow();
        return 1;
    }
    SetTextureFilter(fonts[0].texture, TEXTURE_FILTER_BILINEAR);

    // Load embedded Space Mono font directly from memory (SIL Open Font License)
    // Font data is embedded as a C array for complete portability
    fonts[1] = LoadFontFromMemory(".ttf", space_mono_font_data, space_mono_font_data_size,
                                  UI_FONT_ATLAS_SIZE, NULL, 256);
    if (fonts[1].texture.id == 0) {
        fprintf(stderr, "Error: Failed to load embedded Space Mono font data\n");
        CloseWindow();
        return 1;
    }
    SetTextureFilter(fonts[1].texture, TEXTURE_FILTER_BILINEAR);

    // Initialize Clay
    uint64_t clay_memory_size = Clay_MinMemorySize();
    void *clay_memory = malloc(clay_memory_size);
    if (!clay_memory) {
        fprintf(stderr, "Failed to allocate Clay memory\n");
        CloseWindow();
        return 1;
    }

    Clay_Arena clay_arena = Clay_CreateArenaWithCapacityAndMemory(clay_memory_size, clay_memory);
    Clay_Initialize(clay_arena,
                    (Clay_Dimensions){ (float)gui_ui_get_layout_width(),
                                       (float)gui_ui_get_layout_height() },
                    (Clay_ErrorHandler){
                        .errorHandlerFunction = clay_error_handler,
                        .userData = NULL,
                    });
    Clay_SetMeasureTextFunction(Raylib_MeasureText, fonts);

    // Initialize application
    gui_app_init(&app);

    // Saved per-channel panel setup, then the --panel-view launch overrides
    // (after gui_app_init built the default panels; before the first frame
    // renders or processes them).
    gui_panel_settings_apply(&app);
    for (int pv = 0; pv < panel_view_arg_count; pv++) {
        if (!gui_apply_panel_view_arg(&app, panel_view_args[pv])) return 1;
    }

    // Set app for text rendering font access
    gui_text_set_app(&app);

#if defined(__APPLE__)
    /* raylib/Metal/dispatch workqueues have now created their internal
     * helper threads. Walk the whole task and force every one of them off
     * the timeshare class with a USER_INTERACTIVE QoS override so the
     * Apple Silicon CLPC scheduler stops migrating them onto the E-cluster. */
    macos_promote_all_task_threads();
#endif

    // Enumerate available devices
#if defined(_WIN32) && defined(ENABLE_MWADC)
    // Load the mwadc_ffi.dll carried inside MISRC.exe before the first
    // enumeration asks for it by name (input/gui_mwadc_bundle.h).
    (void)gui_mwadc_bundle_preload();
#endif
    gui_app_enumerate_devices(&app);
    {
        int hs_idx = gui_find_first_device_of_type(&app, DEVICE_TYPE_HSDAOH);
        if (hs_idx >= 0) {
            app.selected_device = hs_idx;
        } else {
            int misrc_cg_idx = gui_find_first_device_of_type(&app, DEVICE_TYPE_MISRC_CLOCKGEN);
            if (misrc_cg_idx >= 0) {
                app.selected_device = misrc_cg_idx;
            } else {
                int cxadc_idx = gui_find_first_device_of_type(&app, DEVICE_TYPE_CXADC);
                if (cxadc_idx >= 0) {
                    app.selected_device = cxadc_idx;
                }
            }
        }
    }

    // Positional file arguments (misrc_gui <file> [...] / Finder "Open
    // With"): route through the same content-classifying drop pipeline as
    // drag-and-drop. Zone defaults to channel A (no panel bounds are rendered
    // yet, so the drop-zone picker resolves to A). Unlike drag-and-drop this
    // also works on macOS while elevated (root windows never receive Finder
    // drops; the elevated relaunch forwards argv, so the file argument
    // survives it).
    if (positional_file_count > 0) {
        (void)gui_playback_handle_dropped_files(&app,
            (const char *const *)positional_files,
            (size_t)positional_file_count, 0.0f, 0.0f);
    }

    // Enable auto-reconnect by default
    app.auto_reconnect_enabled = true;

    // --auto-connect: when launched with a server/client config, trigger the
    // full connection chain without human intervention. Server mode
    // auto-starts capture so RF data flows to clients; Client mode
    // auto-connects to the configured server (the worker already starts
    // from gui_app_init when a host is set, but set the status so the
    // user knows the connection is automatic, not waiting for a click).
    if (auto_connect) {
        if (app.settings.net_mode == GUI_NET_MODE_SERVER) {
            // Server: auto-start capture after a short delay so devices
            // have time to enumerate. The reconnect logic in the main
            // loop will pick this up and start capture.
            app.reconnect_pending = true;
            app.reconnect_attempt_time = GetTime() + 1.0;  // 1s grace
            app.reconnect_attempts = 0;
            gui_set_reconnect_target_from_selected(&app, &reconnect_target);
            gui_app_set_status(&app, "Auto-connect: starting server capture...");
            fprintf(stderr, "[GUI] --auto-connect: server mode, auto-starting capture\n");
        } else if (app.settings.net_mode == GUI_NET_MODE_CLIENT) {
            // Client: the worker already started from gui_app_init.
            // Just confirm the connection is automatic.
            gui_app_set_status(&app, "Auto-connect: client connecting to server...");
            fprintf(stderr, "[GUI] --auto-connect: client mode, auto-connecting to %s:%u\n",
                    app.settings.net_client_host, (unsigned)app.settings.net_client_port);
        } else {
            fprintf(stderr, "[GUI] --auto-connect: net_mode is Local, nothing to auto-connect to\n");
        }
    } else if (app.device_count > 0) {
        int hs_idx = gui_find_first_device_of_type(&app, DEVICE_TYPE_HSDAOH);
        if (hs_idx >= 0) {
            app.selected_device = hs_idx;
            gui_set_reconnect_target_from_selected(&app, &reconnect_target);
            gui_app_set_status(&app, "Ready. Click Connect to start capture.");
        } else {
            int misrc_cg_idx = gui_find_first_device_of_type(&app, DEVICE_TYPE_MISRC_CLOCKGEN);
            if (misrc_cg_idx >= 0) {
                app.selected_device = misrc_cg_idx;
                gui_set_reconnect_target_from_selected(&app, &reconnect_target);
                gui_app_set_status(&app, "Ready. Click Connect to start capture.");
            } else {
                int cxadc_idx = gui_find_first_device_of_type(&app, DEVICE_TYPE_CXADC);
                if (cxadc_idx >= 0) {
                    app.selected_device = cxadc_idx;
                    gui_set_reconnect_target_from_selected(&app, &reconnect_target);
                    gui_app_set_status(&app, "Ready. Click Connect to start capture.");
                } else {
                    int sc_idx = gui_find_first_device_of_type(&app, DEVICE_TYPE_SIMPLE_CAPTURE);
                    if (sc_idx >= 0) {
                        app.selected_device = sc_idx;
                        gui_set_reconnect_target_from_selected(&app, &reconnect_target);
                        gui_app_set_status(&app, "Ready. Click Connect to start capture.");
                    } else {
                        gui_app_set_status(&app, "No hsdaoh/CXADC devices found. Select device and click Connect.");
                    }
                }
            }
        }
    } else {
        gui_app_set_status(&app, "No devices found. Connect a device and retry.");
    }

    // --select-device <index-or-name>: explicit device selection for automated
    // runs (startup otherwise prefers hsdaoh > MISRC Clockgen > CXADC).
    // Accepts a device-list index or a case-insensitive name substring
    // (first match). Fails fast so scripts get a clear error.
    if (select_device_arg) {
        int sel = -1;
        char *endp = NULL;
        long idx = strtol(select_device_arg, &endp, 10);
        if (endp && endp != select_device_arg && *endp == '\0') {
            if (idx >= 0 && idx < app.device_count) {
                sel = (int)idx;
            }
        } else {
            for (int i = 0; i < app.device_count; i++) {
                if (gui_strcasestr_local(app.devices[i].name, select_device_arg)) {
                    sel = i;
                    break;
                }
            }
        }
        if (sel < 0) {
            fprintf(stderr,
                    "[AUTO] --select-device: no device matches '%s' (%d device(s) enumerated)\n",
                    select_device_arg, app.device_count);
            CloseWindow();
            return 1;
        }
        app.selected_device = sel;
        fprintf(stderr, "[AUTO] --select-device: %d: %s\n", sel, app.devices[sel].name);
    }

    // --auto-capture / --auto-record: unattended local capture start. Uses the
    // same reconnect-pending mechanism as --auto-connect in server mode: the
    // main loop's reconnect logic starts capture ~1 s after launch (giving
    // enumeration a stable window first). Local mode, no --config required.
    if ((auto_capture || auto_record_seconds > 0) && !auto_connect &&
        app.device_count > 0) {
        app.reconnect_pending = true;
        app.reconnect_attempt_time = GetTime() + 1.0;  // 1 s grace
        app.reconnect_attempts = 0;
        gui_set_reconnect_target_from_selected(&app, &reconnect_target);
        gui_app_set_status(&app, "Auto-capture: starting capture...");
        fprintf(stderr, "[AUTO] auto-capture armed (device %d: %s)\n",
                app.selected_device, app.devices[app.selected_device].name);
    }
    int last_layout_width = -1;
    int last_layout_height = -1;
    bool recording_fps_throttle = false;
    // --auto-record state (phases above). auto_rec_failed drives the exit
    // code so scripts can detect a failed cycle without parsing logs.
    auto_rec_phase_t auto_rec_phase =
        (auto_record_seconds > 0) ? AUTO_REC_WAIT_CAPTURE : AUTO_REC_IDLE;
    double auto_rec_phase_start = GetTime();
    double auto_rec_deadline = 0.0;
    bool auto_rec_failed = false;
    // One-time startup warning: if FLAC threads is 0 (auto, e.g. loaded from
    // saved settings), warn once on launch so the user knows auto may under-use
    // cores. The FlacThreadsMinus handler only fires on the 1->0 click
    // transition, so a session that starts at 0 would never warn without this.
    bool flac_threads_zero_warned = false;
    // Same pattern for FLAC level 1-3: warn once on launch if the loaded
    // settings have a low compression level.
    bool flac_level_low_warned = false;
    gui_ui_zoom_state_t ui_zoom_state = {0};
    bool ui_scale_save_pending = false;
    double ui_scale_save_deadline = 0.0;
#if defined(__APPLE__) && (defined(__arm64__) || defined(__aarch64__))
    double last_thread_promotion_time = 0.0;
    const double thread_promotion_interval_s = 0.25;
#endif

    // Windows modal move/size render driver: keeps the window rendering
    // while the user drags/resizes it (no-op on Linux/macOS - no modal loop
    // there; see gui_win32_modal.c). Registered after the app exists; the
    // frame callback renders only (never polls events).
    gui_win32_modal_set_frame(app_modal_frame, &app);
    if (!gui_win32_modal_install()) {
        fprintf(stderr, "[WIN32] modal move/size render driver unavailable\n");
    }

    // Snap-maximize verification: the system can apply a Win11 snap layout
    // slightly AFTER the drag release, overwriting the MaximizeWindow() that
    // answered a throw. The main loop re-checks shortly after and re-applies
    // the maximize if the window ended up un-maximized (a half/quarter snap)
    // instead. Two retries at 250 ms spacing.
    int snap_maximize_retries = 0;
    double snap_maximize_verify_s = 0.0;

    // Main loop
    while (!WindowShouldClose() && !atomic_load(&do_exit)) {
        bool was_capturing = app.is_capturing;
        gui_app_poll_capture_start(&app);
        if (app.is_recording) {
            if (!recording_fps_throttle) {
                SetTargetFPS(30);
                recording_fps_throttle = true;
            }
        } else if (recording_fps_throttle) {
            SetTargetFPS(60);
            recording_fps_throttle = false;
        }
        float dt = GetFrameTime();
        Vector2 wheel_delta = GetMouseWheelMoveV();
        bool primary_modifier_down = gui_primary_modifier_down();
        gui_ui_zoom_result_t ui_zoom_result =
            gui_ui_zoom_process(&ui_zoom_state,
                                app.settings.ui_scale_percent,
                                primary_modifier_down,
                                wheel_delta.x,
                                wheel_delta.y);

        bool zoom_reset_pressed = primary_modifier_down &&
            (IsKeyPressed(KEY_ZERO) || IsKeyPressed(KEY_KP_0));
        bool zoom_in_pressed = primary_modifier_down &&
            (IsKeyPressed(KEY_EQUAL) || IsKeyPressed(KEY_KP_ADD));
        bool zoom_out_pressed = primary_modifier_down &&
            (IsKeyPressed(KEY_MINUS) || IsKeyPressed(KEY_KP_SUBTRACT));
        bool keyboard_step_pressed = zoom_in_pressed != zoom_out_pressed;
        bool keyboard_zoom_pressed = zoom_reset_pressed || keyboard_step_pressed;
        bool show_ui_scale_hud =
            ui_zoom_result.step_attempted || keyboard_zoom_pressed;

        if (keyboard_zoom_pressed) {
            ui_zoom_state.wheel_remainder = 0.0f;
            if (zoom_reset_pressed) {
                ui_zoom_result.percent = GUI_UI_SCALE_DEFAULT_PERCENT;
            } else {
                int direction = zoom_in_pressed ? 1 : -1;
                ui_zoom_result.percent =
                    gui_ui_scale_step_percent(app.settings.ui_scale_percent,
                                              direction);
            }
        }

        ui_zoom_result.changed =
            ui_zoom_result.percent != app.settings.ui_scale_percent;

        if (ui_zoom_result.changed) {
            app.settings.ui_scale_percent = ui_zoom_result.percent;
            gui_ui_set_scale_percent(ui_zoom_result.percent);
            last_layout_width = -1;
            last_layout_height = -1;
            ui_scale_save_pending = true;
            ui_scale_save_deadline = GetTime() + 0.4;
        }

        if (show_ui_scale_hud) {
            gui_ui_show_scale_hud(ui_zoom_result.percent);
        }

        if (ui_scale_save_pending && GetTime() >= ui_scale_save_deadline) {
            gui_settings_save(&app.settings);
            ui_scale_save_pending = false;
        }

        // Drag-and-drop onto the channel panels: load playback files (RF per
        // channel zone by the drop point + audio-rate files as the monitor
        // source) and start playback. raylib delivers UTF-8 paths; the drop
        // point comes from the logical pointer wrapper (never a second
        // GetMousePosition call - UI scale integration contract).
        if (IsFileDropped()) {
            FilePathList dropped_files = LoadDroppedFiles();
            /* Diagnostic: exactly one line when the platform DELIVERS a drop.
             * A macOS/Linux run that sees no line means the windowing layer
             * never delivered the event (platform issue); a line plus a
             * status/reject message means the handler ran and refused the
             * file(s) (app issue). See dev/playback_drag_drop_audio.md. */
            fprintf(stderr, "[PLAYBACK] Drop delivered: %d file(s)\n",
                    (int)dropped_files.count);
            if (dropped_files.count > 0 && dropped_files.paths) {
                Vector2 drop_point = gui_ui_get_mouse_position();
                gui_playback_handle_dropped_files(&app,
                    (const char *const *)dropped_files.paths,
                    (size_t)dropped_files.count,
                    drop_point.x, drop_point.y);
            }
            UnloadDroppedFiles(dropped_files);
        }
#if defined(__APPLE__)
        /* macOS elevated (root) processes do not receive Finder drag-and-drop
         * (the WindowServer refuses cross-session drag delivery), and this app
         * always relaunches elevated for MS2130 hsdaoh/libusb capture. Tell
         * playback users once where the working entry points are instead of a
         * silent no-op drop. */
        {
            static bool s_macos_drop_hint_shown = false;
            if (!s_macos_drop_hint_shown && geteuid() == 0 &&
                app.selected_device >= 0 && app.selected_device < app.device_count &&
                app.devices[app.selected_device].type == DEVICE_TYPE_PLAYBACK) {
                s_macos_drop_hint_shown = true;
                gui_app_set_status(&app,
                    "macOS elevated: drag-and-drop is unavailable - use Browse or: misrc_gui <file>");
            }
        }
#endif
#if defined(__APPLE__) && (defined(__arm64__) || defined(__aarch64__))
        if (app.is_capturing) {
            double now = GetTime();
            if ((now - last_thread_promotion_time) >= thread_promotion_interval_s) {
                /* Catch late-spawned libusb/dispatch/Metal helper threads that
                 * appear after capture has already started. */
                macos_promote_all_task_threads();
                last_thread_promotion_time = now;
            }
        } else {
            last_thread_promotion_time = 0.0;
        }
#endif
        int current_layout_width = gui_ui_get_layout_width();
        int current_layout_height = gui_ui_get_layout_height();
        if (current_layout_width != last_layout_width || current_layout_height != last_layout_height) {
            Clay_SetLayoutDimensions((Clay_Dimensions){
                (float)current_layout_width, (float)current_layout_height
            });
            last_layout_width = current_layout_width;
            last_layout_height = current_layout_height;
        }

        // One-time startup warning: if FLAC threads is 0 (auto), warn once.
        // Uses a local bool so it fires only once per session, on the first
        // frame where no other popup is open.
        if (!flac_threads_zero_warned && !gui_popup_is_open()) {
            flac_threads_zero_warned = true;
            // Suppress when FLAC is turned off: the encoder thread setting is
            // meaningless (no FLAC writer runs), so a startup popup is noise.
            if (app.settings.use_flac && app.settings.flac_threads == 0) {
                gui_popup_info("FLAC threads set to auto (0)",
                    "FLAC encoder threads is 0 (auto).\n\n"
                    "Auto may not use all available CPU cores efficiently.\n"
                    "For best encode throughput on multi-core systems, set an\n"
                    "explicit thread count (e.g. 4, 6, or 8) in Settings.\n\n"
                    "You can raise it with the + button.");
            }
        }
        // One-time startup warning: if FLAC level is 1-3 (low compression),
        // warn once. Same pattern as the threads=0 check above.
        if (!flac_level_low_warned && !gui_popup_is_open()) {
            flac_level_low_warned = true;
            // Suppress when FLAC is turned off (same reason as the threads=0
            // warning above): the compression level has no effect with no
            // FLAC encoder running.
            if (app.settings.use_flac && app.settings.flac_level >= 1 && app.settings.flac_level <= 3) {
                gui_popup_info("FLAC level is low (1-3)",
                    "FLAC compression level is in the 1-3 range.\n\n"
                    "Levels 6-8 are recommended for archival RF capture\n"
                    "(best compression ratio, smallest files).\n\n"
                    "Only use level 1-3 if you have explicit resource\n"
                    "constraints (slow CPU, single-core, limited I/O).\n\n"
                    "You can raise it with the + button in Settings.");
            }
        }

        // Fullscreen toggle: F11 (cross-platform) and Alt+Enter (fallback
        // where F11 is reserved by the system, e.g. macOS Show Desktop).
        // BORDERLESS windowed fullscreen: ToggleFullscreen() switches the
        // monitor's video mode to the WINDOW's size - a non-native resolution
        // the GPU driver then rescales, which glitched the user's driver at
        // the system level (user report 2026-11-03). ToggleBorderlessWindowed()
        // keeps the desktop's native video mode and simply makes the window
        // undecorated at monitor size - a true borderless fullscreen with no
        // display mode change. Window DRAG gestures never enter this path:
        // throw-at-top maximizes normally and hold-at-top halves (the snap
        // intents consumed below).
        if (IsKeyPressed(KEY_F11) ||
            (IsKeyPressed(KEY_ENTER) &&
             (IsKeyDown(KEY_LEFT_ALT) || IsKeyDown(KEY_RIGHT_ALT)))) {
            ToggleBorderlessWindowed();
            gui_app_set_status(&app, IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE)
                ? "Fullscreen (F11 / Alt+Enter to exit)"
                : "Windowed");
        }
        // Windows drag-to-top snap intents, classified in the win32 modal
        // subclass by how long the drag dwelled at the monitor's top edge
        // (user request 2026-11-03):
        //   QUICK THROW at the top edge -> MaximizeWindow(): a normal
        //     maximized window - NOT borderless - which also overrides any
        //     Win11 snap-layout arrangement a fast gesture landed in (the
        //     round-7 "goes half mode" symptom).
        //   HOLD at the top edge (>= 400 ms) -> the window snaps to the
        //     TOP HALF of the monitor's work area.
        // F11 / Alt+Enter above remains the borderless fullscreen toggle.
        // No-op requests on non-Windows platforms.
        {
            // Diagnostics in the STATUS BAR (always visible): the console
            // attach behind --debug-view did not surface output in the
            // user's terminal (2026-11-03), so every drag release also
            // reports its classification inputs + verdict here.
            char drag_summary[96];
            if (gui_win32_modal_take_drag_summary(drag_summary,
                                                   sizeof(drag_summary))) {
                gui_app_set_status(&app, drag_summary);
            }
        }
        if (gui_win32_modal_take_maximize_request()) {
            MaximizeWindow();
            snap_maximize_retries = 2;
            snap_maximize_verify_s = GetTime() + 0.25;
        }
        if (gui_win32_modal_take_top_half_request()) {
            gui_win32_modal_apply_top_half();
        }
        if (snap_maximize_retries > 0 && GetTime() >= snap_maximize_verify_s) {
            snap_maximize_retries--;
            snap_maximize_verify_s = GetTime() + 0.25;
            if (!IsWindowMaximized() &&
                !IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE)) {
                fprintf(stderr,
                        "[WIN32] snap: maximize lost to a late system snap - "
                        "re-applying (%d retries left)\n",
                        snap_maximize_retries);
                MaximizeWindow();
            } else {
                snap_maximize_retries = 0;
            }
        }

        // Handle keyboard shortcuts
        // Popup gets priority for keyboard input
        if (gui_popup_is_open()) {
            if (IsKeyPressed(KEY_ESCAPE)) {
                gui_popup_dismiss();
            } else if (IsKeyPressed(KEY_ENTER) || IsKeyPressed(KEY_KP_ENTER)) {
                // Enter confirms (equivalent to clicking Yes/OK)
                // This is handled by simulating a click - we'll let the popup handle it
                // For now, ESC dismisses and the popup buttons handle confirmation
            }
        } else {
            if (IsKeyPressed(KEY_ESCAPE)) {
                if (app.settings_panel_open) {
                    app.settings_panel_open = false;
                } else {
                    gui_dropdown_close_all();
                }
            }

            gui_step_sync_begin_frame(&app.step_sync);
            gui_field_step_keys(&app);
            gui_debug_field_step(&app);
            gui_field_step_pump(&app);
            // Diagnostics only (no GUI control): MISRC_DEBUG_AUTOSTEP=<n> steps
            // forward one field per second n times after --auto-pause, as the
            // Right arrow does - for paused-view jump traces without input.
            {
                static int steps_left = -1;
                if (steps_left < 0) {
                    const char *ev = getenv("MISRC_DEBUG_AUTOSTEP");
                    steps_left = ev ? atoi(ev) : 0;
                }
                if (steps_left > 0 && auto_step_at > 0.0 && GetTime() >= auto_step_at) {
                    gui_field_step(&app, 1);
                    fprintf(stderr, "[TRACE] autostep: field +1 (%d left)\n", steps_left - 1);
                    steps_left--;
                    auto_step_at = GetTime() + 1.0;
                }
            }
            if (auto_pause_s >= 0.0) {
                static double playing_since = -1.0;
                if (gui_playback_is_running(&app) && gui_playback_get_state(&app) == PLAYBACK_STATE_PLAYING) {
                    if (playing_since < 0.0) playing_since = GetTime();
                    if (GetTime() - playing_since >= auto_pause_s) {
                        gui_playback_pause(&app);
                        fprintf(stderr, "[AUTO] --auto-pause: playback paused\n");
                        auto_pause_s = -1.0;
                        auto_step_at = GetTime() + 2.0;   // MISRC_DEBUG_AUTOSTEP (diagnostics)
                    }
                }
            }
            gui_apply_seek_arg(&app);
            gui_cut_marker_keys(&app);
            gui_playback_name_hints(&app);
            gui_rtl_default_layout(&app);
            gui_testgen_default_decoders(&app);
            gui_debug_view_switch(&app);
            gui_debug_channel_pause(&app);

            if (IsKeyPressed(KEY_SPACE) && !app.settings_panel_open) {
                // Space = play/pause (DAW-style). In playback mode it toggles
                // pause; for live capture devices (no pause concept for a
                // live feed) it starts/stops the capture as before, still
                // refusing to disconnect mid-recording (tearing capture down
                // races the async record finalize and can corrupt the file).
                bool playback_dev =
                    app.selected_device >= 0 &&
                    app.selected_device < app.device_count &&
                    app.devices[app.selected_device].type == DEVICE_TYPE_PLAYBACK;
                if (gui_playback_is_starting(&app)) {
                    gui_app_stop_capture(&app);
                } else if (playback_dev && app.is_capturing && gui_playback_is_running(&app)) {
                    gui_playback_toggle_pause(&app);
                    gui_app_set_status(&app,
                        gui_playback_get_state(&app) == PLAYBACK_STATE_PAUSED
                            ? "Playback paused (space)"
                            : "Playback playing (space)");
                } else if (app.is_capturing) {
                    if (app.is_recording) {
                        gui_app_set_status(&app, "Stop recording before disconnecting (protects the capture file)");
                    } else {
#ifdef __ANDROID__
                        gui_app_stop_capture_async(&app);
#else
                        gui_app_stop_capture(&app);
#endif
                    }
                } else {
#ifdef __ANDROID__
                    gui_app_start_capture_async(&app);
#else
                    gui_app_start_capture(&app);
#endif
                }
            }

            if (IsKeyPressed(KEY_R) && app.is_capturing && !app.settings_panel_open) {
                if (app.is_recording) {
                    gui_app_stop_recording(&app);
                } else {
                    gui_app_start_recording(&app);
                }
            }
        }

        // --auto-record unattended record cycle (phases above). Progress is
        // logged with [AUTO] prefixes so scripts can verify each step; a
        // failure sets auto_rec_failed and finishes the cycle (nonzero exit).
        if (auto_rec_phase != AUTO_REC_IDLE) {
            double auto_now = GetTime();
            if (auto_rec_phase == AUTO_REC_WAIT_CAPTURE) {
                if (app.is_capturing) {
                    auto_rec_phase = AUTO_REC_SETTLE;
                    auto_rec_phase_start = auto_now;
                    fprintf(stderr, "[AUTO] capture running; settling 2 s before recording\n");
                } else if (auto_now - auto_rec_phase_start > 30.0) {
                    fprintf(stderr, "[AUTO] ERROR: capture did not start within 30 s\n");
                    auto_rec_failed = true;
                    auto_rec_phase = AUTO_REC_FINALIZING;
                }
            } else if (auto_rec_phase == AUTO_REC_SETTLE) {
                if (!app.is_capturing) {
                    auto_rec_phase = AUTO_REC_WAIT_CAPTURE;
                    auto_rec_phase_start = auto_now;
                } else if (auto_now - auto_rec_phase_start >= 2.0) {
                    int rec_rc = gui_app_start_recording(&app);
                    if (rec_rc == RECORD_OK) {
                        auto_rec_phase = AUTO_REC_RECORDING;
                        auto_rec_deadline = auto_now + (double)auto_record_seconds;
                        fprintf(stderr, "[AUTO] recording started (%d s)\n", auto_record_seconds);
                    } else {
                        if (rec_rc == RECORD_PENDING) {
                            fprintf(stderr,
                                    "[AUTO] ERROR: recording blocked by the overwrite confirmation popup; "
                                    "set overwrite_files true (or timestamped auto-names) in the config\n");
                        } else {
                            fprintf(stderr, "[AUTO] ERROR: start recording failed (rc=%d)\n", rec_rc);
                        }
                        auto_rec_failed = true;
                        auto_rec_phase = AUTO_REC_FINALIZING;
                    }
                }
            } else if (auto_rec_phase == AUTO_REC_RECORDING) {
                if (!app.is_recording) {
                    // say why: an unattended run has no status bar to read it from
                    const char *why = gui_record_disk_guard_note();
                    fprintf(stderr, "[AUTO] ERROR: recording stopped before the requested duration (%s%s)\n",
                            why ? "" : "last status: ",
                            why ? why : (app.status_message[0] ? app.status_message : "none"));
                    auto_rec_failed = true;
                    auto_rec_phase = AUTO_REC_FINALIZING;
                } else if (auto_now >= auto_rec_deadline) {
                    gui_app_stop_recording_for(&app, GUI_STOP_REASON_TIMER);
                    fprintf(stderr, "[AUTO] recording stopped after %d s\n", auto_record_seconds);
                    auto_rec_phase = AUTO_REC_FINALIZING;
                }
            } else if (auto_rec_phase == AUTO_REC_FINALIZING) {
                if (!app.is_recording && !gui_record_is_finalizing()) {
                    if (gui_record_last_stop_failed()) {
                        fprintf(stderr, "[AUTO] ERROR: recording finalization failed\n");
                        auto_rec_failed = true;
                    }
                    if (app.is_capturing) {
                        gui_app_stop_capture(&app);
                        fprintf(stderr, "[AUTO] capture stopped\n");
                    }
#if defined(__APPLE__)
                    if (gui_cxadc_macos_failed()) auto_rec_failed = true;
#endif
                    fprintf(stderr, "[AUTO] record cycle complete%s; exiting\n",
                            auto_rec_failed ? " (with errors)" : "");
                    atomic_store(&do_exit, 1);
                    auto_rec_phase = AUTO_REC_IDLE;
                }
            }
        }

        // Apply Android gestures before Clay hit testing. Only a verified
        // single tap triggers controls; a pan/pinch must never click them.
#if defined(__ANDROID__)
        gui_android_viewport_update();
#endif
        gui_ui_debug_caption_click_begin();   // MISRC_DEBUG_CAPTION_CLICK
        // Update Clay mouse state
        Vector2 mouse_pos = gui_ui_get_mouse_position();
        Clay_SetPointerState((Clay_Vector2){ mouse_pos.x, mouse_pos.y },
#if defined(__ANDROID__)
                             gui_android_viewport_click_pressed(MOUSE_LEFT_BUTTON));
#else
                             IsMouseButtonDown(MOUSE_LEFT_BUTTON));
#endif
        bool drag_scroll = true;
#ifdef ENABLE_MWADC
        // Dragging a Magewell level slider must not also drag-scroll the settings panel.
        if (gui_ui_mwadc_blocks_drag_scroll(&app)) drag_scroll = false;
#endif
        // The wheel over a CXADC DC:/Gain: row steps the value
        // (gui_handle_interactions), it does not scroll the sidebar.
        const bool wheel_to_cxadc = gui_ui_cxadc_wheel_hover(&app);
        Clay_UpdateScrollContainers(drag_scroll, (Clay_Vector2){
            wheel_to_cxadc ? 0.0f : ui_zoom_result.passthrough_x * 20.0f,
            wheel_to_cxadc ? 0.0f : ui_zoom_result.passthrough_y * 20.0f
        }, dt);

        // Server/Client networking: execute queued control commands on the
        // main thread (server), and apply mirrored peer state (client). Both
        // are no-ops when net_mode == Local.
        gui_net_poll_commands(&app);
        gui_net_poll_mirror(&app);
        misrc_poll_stop_callout(&app);
        // A queued remote Record Off can cancel an unconsumed overwrite result.
        gui_record_check_popup(&app);
#ifndef __ANDROID__
        // Android completes this handoff inside gui_net_poll_mirror.
        if (atomic_exchange(&app.net_reenumerate_pending, false)) {
            gui_app_enumerate_devices(&app);
        }
#endif

        // stop-on-dropout requests are posted from capture callbacks and consumed here.
        if (
#ifdef __ANDROID__
            !gui_app_capture_busy() && !gui_net_capture_controls_locked(&app) &&
#endif
            app.is_capturing && atomic_exchange(&app.dropout_stop_requested, false)) {
            gui_dropout_reason_t reason =
                (gui_dropout_reason_t)atomic_exchange(&app.dropout_stop_reason, GUI_DROPOUT_NONE);
            // The recording stops inside the capture stop: say why there.
            gui_record_set_next_stop_reason(reason == GUI_DROPOUT_DISK_SPACE ? GUI_STOP_REASON_DISK
                                                                             : GUI_STOP_REASON_DROPOUT);
#ifdef __ANDROID__
            gui_app_stop_capture_on_dropout_async(&app, gui_dropout_reason_status(reason));
#else
            gui_app_stop_capture(&app);
            app.reconnect_pending = false;
            app.reconnect_attempts = 0;
            gui_app_set_status(&app, gui_dropout_reason_status(reason));
#endif
            continue;
        }

        // Level autostop: stop RECORDING (not capture) when the RF signal level
        // stays below a configurable normalized level (0.1-0.8) for a
        // configurable duration (tape-end detection). The device stays connected
        // and streaming so the user can start a new recording without
        // reconnecting — unlike the digital-dropout path above, which tears down
        // capture because the stream itself is broken. Gated only by
        // level_autostop_enabled.
        //
        // The threshold is a normalized 0.X magnitude applied to the larger of
        // channel A's positive/negative peak. Peak atomics are NOT on a common
        // scale across backends (12-bit/2048 container for most, 512 for DdD,
        // 128 for 8-bit playback), so the comparison uses the device-aware peak
        // full-scale from gui_app_level_autostop_full_scale(). This is the
        // bit-depth offset correction: 0.4 means 0.4 of the active backend's
        // full scale regardless of 12/10/8-bit depth.
        if (app.is_capturing && app.is_recording && app.settings.level_autostop_enabled) {
            // Parse the configured level (normalized 0.1-0.8) and sustain duration (seconds).
            float level = (float)atof(app.settings.level_autostop_level_str);
            float sustain_s = (float)atof(app.settings.level_autostop_duration_str);
            if (level < 0.1f)      level = 0.1f;
            if (level > 0.8f)      level = 0.8f;
            if (sustain_s < 0.1f)  sustain_s = 0.1f;

            // Peak is stored as unsigned magnitude (0..full_scale). Use the larger of
            // pos/neg on the trigger channel (A/B box, harrypm 2026-11-30: "A/B box to
            // select channel for trigger targeting for auto level trigger stop").
            const bool trig_b = app.settings.level_autostop_channel == 1;
            uint16_t peak_pos = (uint16_t)atomic_load(trig_b ? &app.peak_b_pos : &app.peak_a_pos);
            uint16_t peak_neg = (uint16_t)atomic_load(trig_b ? &app.peak_b_neg : &app.peak_a_neg);
            uint16_t peak = (peak_pos > peak_neg) ? peak_pos : peak_neg;

            // Threshold counts = level * active backend's peak full scale.
            // (e.g. 0.4 * 2048 = 819 for hsdaoh, 0.4 * 512 = 205 for DdD,
            //  0.4 * 128 = 51 for 8-bit playback.)
            float peak_full_scale_f = (float)gui_app_level_autostop_full_scale(&app);
            uint16_t threshold = (uint16_t)(level * peak_full_scale_f);
            if (threshold < 1) threshold = 1;

            if (!app.low_signal_armed) {
                // Arm once a real signal level is seen above the threshold.
                if (peak >= threshold) {
                    app.low_signal_armed = true;
                    app.low_signal_time = 0.0f;
                }
            } else {
                if (peak < threshold) {
                    app.low_signal_time += dt;
                    if (app.low_signal_time >= sustain_s) {
                        // Stop recording only — keep the capture/device
                        // connection alive (tape end != device disconnect).
                        // Reset low_signal state so a future recording re-arms
                        // only after a real signal is seen again.
                        gui_record_log_capture_event(&app, "INFO",
                            trig_b ? "Level autostop: sustained low signal on CH B (tape end); stopping recording"
                                   : "Level autostop: sustained low signal on CH A (tape end); stopping recording",
                            GUI_ERROR_CLASS_NONE, 0);
                        gui_app_stop_recording_for(&app, GUI_STOP_REASON_LEVEL);
                        app.low_signal_time = 0.0f;
                        app.low_signal_armed = false;
                        gui_app_set_status(&app, gui_dropout_reason_status(GUI_DROPOUT_LOW_SIGNAL));
                        continue;
                    }
                } else {
                    // Signal recovered - reset timer but stay armed.
                    app.low_signal_time = 0.0f;
                }
            }
        }

        // Auto-reconnect logic
        if (app.auto_reconnect_enabled) {
            double now = GetTime();

            // Detect connection loss via callback timeout (no data for 2+ seconds).
            // Keep parser-state ownership scoped to capture lifecycle boundaries
            // in gui_capture.c (stop/start paths), not timeout polling logic here.
            // Grace period: suppress timeout for the first 5 seconds after capture
            // starts so the MS2130 has time to complete its initial HDMI/USB sync
            // and deliver the first data callback (first-connect on Windows can
            // take 3-4 seconds before any data arrives).
            // Client ingest mode is excluded: its data source is the network pump,
            // not a local hsdaoh device, so the hsdaoh-callback watchdog does not
            // apply (and must not tear down the ingest or re-enumerate devices).
            if (app.is_capturing && !gui_net_is_client(&app) && (now - app.capture_start_time) > 5.0
                && gui_capture_device_timeout(&app, 2000)) {
                // Device was disconnected unexpectedly - clean up properly
                fprintf(stderr, "[GUI] Device timeout detected, disconnecting...\n");
#if defined(__ANDROID__)
                /* Async stop: hsdaoh_stop_stream/close on the wrapped Android
                 * fd can hang joining libusb/libuvc threads. Blocking here on
                 * the render thread was the post-connect freeze: watchdog
                 * fired ~7s after connect (5s grace + 2s no-data) and stalled
                 * the UI inside stop_capture. Only fire once per episode
                 * (gui_app_capture_busy gate). */
                if (!gui_app_capture_busy()) {
                    gui_set_reconnect_target_from_selected(&app, &reconnect_target);
                    gui_app_stop_capture_async(&app);
                    gui_app_clear_display(&app);
                    app.reconnect_pending = true;
                    app.reconnect_attempt_time = now;
                    app.reconnect_attempts = 0;
                    gui_app_set_status(&app, "Connection lost (no data). Reconnecting...");
                }
#else
                gui_set_reconnect_target_from_selected(&app, &reconnect_target);
                gui_app_stop_capture(&app);
                gui_app_clear_display(&app);
                app.reconnect_pending = true;
                app.reconnect_attempt_time = now;
                app.reconnect_attempts = 0;
                gui_app_set_status(&app, "Connection lost. Reconnecting...");
#endif
            }

            // Attempt reconnection if pending
            if (app.reconnect_pending && !app.is_capturing &&
#ifdef __ANDROID__
                app.settings.net_mode != GUI_NET_MODE_CLIENT &&
                app.settings.net_mode != GUI_NET_MODE_MONITOR_CLIENT &&
                !gui_net_capture_controls_locked(&app) &&
#endif
                !gui_playback_is_starting(&app)) {
#if defined(__ANDROID__)
                if (gui_app_capture_busy()) {
                    /* wait for the async permission poll / in-flight start-stop
                     * worker to finish before attempting reconnect */
                } else
#endif
                {
                double retry_delay = (app.reconnect_attempts < 3) ? 1.0 : 3.0;  // 1s for first 3, then 3s
                if (now - app.reconnect_attempt_time >= retry_delay) {
                    app.reconnect_attempt_time = now;
                    app.reconnect_attempts++;

                    // Re-enumerate devices in case device was reconnected
                    gui_app_enumerate_devices(&app);

                    if (app.device_count > 0) {
                        if (reconnect_target.valid) {
                            int reconnect_dev = gui_find_reconnect_device(&app, &reconnect_target);
#if defined(__ANDROID__) && defined(ENABLE_RTLSDR)
                            if (reconnect_dev == GUI_RECONNECT_CONFIRM_RTL) {
                                app.reconnect_pending = false;
                                app.reconnect_attempts = 0;
                                gui_app_set_status(&app,
                                    "RTL-SDR identity is ambiguous. Select a device and connect manually.");
                                continue;
                            }
#endif
                            if (reconnect_dev < 0) {
                                if (reconnect_target.type == DEVICE_TYPE_HSDAOH) {
                                    char status_waiting[128];
                                    snprintf(status_waiting, sizeof(status_waiting),
                                             "Waiting for MS2130 hsdaoh device (attempt %d)", app.reconnect_attempts);
                                    gui_app_set_status(&app, status_waiting);
                                } else {
                                    char status_waiting[128];
                                    snprintf(status_waiting, sizeof(status_waiting),
                                             "Waiting for selected device (attempt %d)", app.reconnect_attempts);
                                    gui_app_set_status(&app, status_waiting);
                                }
                                continue;
                            }
                            app.selected_device = reconnect_dev;
                        }
                        char status_buf[128];
                        snprintf(status_buf, sizeof(status_buf), "Reconnecting (attempt %d)...", app.reconnect_attempts);
                        gui_app_set_status(&app, status_buf);
#if defined(__ANDROID__)
#ifdef ENABLE_RTLSDR
                        if (reconnect_target.valid && reconnect_target.type == DEVICE_TYPE_RTLSDR) {
                            gui_app_start_rtlsdr_reconnect_async(&app, reconnect_target.rtl_identity.serial);
                        } else
#endif
                        gui_app_start_capture_async(&app);
#else
                        int reconnect_rc = gui_app_start_capture(&app);
                        if (reconnect_rc == 0 && !gui_playback_is_starting(&app)) {
                            gui_set_reconnect_target_from_selected(&app, &reconnect_target);
                            app.reconnect_pending = false;
                            app.reconnect_attempts = 0;
                            gui_app_set_status(&app, "Reconnected");
                        } else if (reconnect_rc == -3 || gui_status_is_permission_denied(&app)) {
                            app.reconnect_pending = false;
                        }
#endif
                    } else {
                        char status_buf_no_dev[128];
                        snprintf(status_buf_no_dev, sizeof(status_buf_no_dev), "No device found (attempt %d)", app.reconnect_attempts);
                        gui_app_set_status(&app, status_buf_no_dev);
                    }
                }
                }
            }
        }

        // Update VU meters
        gui_app_update_vu_meters(&app, dt);

        // Monitor & Remote Opus audio is a separate client-owned output.
        // Release it before the legacy Local/Client audio pump starts.
        gui_monitor_audio_client_update(&app);
        // Diagnostics only (no GUI control): MISRC_DEBUG_RECONNECT=<n> runs the
        // Connect button's Disconnect / Connect n times (stop, 1.5 s, start,
        // 4 s) from 8 s after launch, for traces of capture restarts.
        {
            static int reconnects_left = -1;
            static double reconnect_at = 0.0;
            if (reconnects_left < 0) {
                const char *ev = getenv("MISRC_DEBUG_RECONNECT");
                reconnects_left = ev ? atoi(ev) : 0;
                reconnect_at = GetTime() + 8.0;
            }
            if (reconnects_left > 0 && GetTime() >= reconnect_at) {
                if (app.is_capturing) {
                    fprintf(stderr, "[TRACE] reconnect: Disconnect\n");
                    gui_app_stop_capture(&app);
                    const char *gap = getenv("MISRC_DEBUG_RECONNECT_GAP");   // seconds, default 1.5
                    reconnect_at = GetTime() + (gap ? atof(gap) : 1.5);
                } else {
                    fprintf(stderr, "[TRACE] reconnect: Connect (%d left)\n", reconnects_left - 1);
                    (void)gui_app_start_capture(&app);
                    reconnects_left--;
                    reconnect_at = GetTime() + 4.0;
                }
            }
        }
        // Diagnostics only: MISRC_DEBUG_DEVSWAP=<n> switches the device n times
        // between the selected one and Simulated every 4 s, exactly as the
        // device dropdown does (stop + start in the same frame).
        {
            static int swaps_left = -1;
            static double swap_at = 0.0;
            static int home_device = -1;
            if (swaps_left < 0) {
                const char *ev = getenv("MISRC_DEBUG_DEVSWAP");
                swaps_left = ev ? atoi(ev) : 0;
                swap_at = GetTime() + 10.0;
            }
            if (swaps_left > 0 && app.is_capturing && GetTime() >= swap_at) {
                int sim = -1;
                for (int d = 0; d < app.device_count; d++)
                    if (app.devices[d].type == DEVICE_TYPE_SIMULATED) sim = d;
                if (home_device < 0) home_device = app.selected_device;
                const int next = app.selected_device == sim ? home_device : sim;
                if (sim >= 0 && next >= 0) {
                    fprintf(stderr, "[TRACE] devswap: %s -> %s (%d left)\n",
                            app.devices[app.selected_device].name, app.devices[next].name, swaps_left - 1);
                    gui_app_stop_capture(&app);
                    app.selected_device = next;
                    gui_ui_sync_capture_mode_state(&app);
                    app.reconnect_pending = false;
                    app.reconnect_attempts = 0;
                    (void)gui_app_start_capture(&app);
                }
                swaps_left--;
                swap_at = GetTime() + 4.0;
            }
        }
        // Pump audio playback monitoring (system output)
        gui_audio_update_playback(&app);

        // Note: Display processing now handled by display thread via panel_process_all()
        // Each panel type (waveform, histogram, FFT) receives raw samples via vtable->process()

        // Build UI layout
        Clay_RenderCommandArray render_commands = app_build_render_commands(&app);

        // Handle Clay interactions
        gui_handle_interactions(&app);
        gui_ui_debug_caption_click_end();
        gui_ui_sync_android_keyboard_state();
        if (!was_capturing && app.is_capturing) {
            gui_set_reconnect_target_from_selected(&app, &reconnect_target);
        }

        // Handle panel scroll events (e.g., waveform/FFT zoom)
        float wheel = fabsf(ui_zoom_result.passthrough_x) >
                              fabsf(ui_zoom_result.passthrough_y)
                          ? ui_zoom_result.passthrough_x
                          : ui_zoom_result.passthrough_y;
        if (wheel != 0.0f) {
            panel_handle_all_scrolls(&app, wheel);
        }

        // Pop-out panel windows: input, render to texture, present (before the
        // main frame; each pop-out swaps without waiting for vsync).
        gui_popout_frame(&app);

        // Render
        BeginDrawing();
#if defined(__ANDROID__)
        const bool android_canvas_active = gui_android_viewport_begin_canvas();
#endif
        ClearBackground(COLOR_BG);

        // Render Clay UI (custom elements are handled via CLAY_RENDER_COMMAND_TYPE_CUSTOM)
        Clay_Raylib_Render(render_commands, fonts);
        // Full-screen panel (mobile / no pop-out windows) over the whole UI.
        gui_popout_draw_fullscreen(&app);

        // Draw FPS in debug mode
        #ifdef DEBUG
        DrawFPS(10, 10);
        #endif

#if defined(__APPLE__)
        gui_cxadc_macos_ui_draw(&app);
#endif
#if defined(__ANDROID__)
        gui_android_viewport_present_canvas(android_canvas_active);
#endif
        EndDrawing();
        if (app.settings.net_mode == GUI_NET_MODE_MONITOR_CLIENT)
            gui_monitor_client_device_frame_rendered();
    }

    // Restore the original window proc (Windows modal move/size driver)
    gui_win32_modal_shutdown();

    // Cleanup
#ifdef __ANDROID__
    gui_app_finish_capture_transitions(&app);
#endif
    if (app.is_recording) {
        gui_app_stop_recording_for(&app, GUI_STOP_REASON_EXIT);
    }
    if (app.is_capturing
#ifdef __ANDROID__
        && !gui_net_is_client(&app)
#endif
    ) {
        gui_app_stop_capture(&app);
    }

    // Save settings before cleanup (with the live per-channel panel setup)
    gui_panel_settings_capture(&app);
    gui_popout_capture_settings(&app);   // open pop-outs + window geometry
    gui_settings_save(&app.settings);
    // Raylib output must be destroyed on the GUI thread before net cleanup.
    gui_monitor_audio_client_update(NULL);
    gui_hifi34_shutdown();
    gui_popout_shutdown();
    
    gui_app_cleanup(&app);
    free(clay_memory);

    // Unload fonts if we loaded TTFs (not the default font)
    gui_font_unload();
    if (fonts[0].texture.id != 0 && fonts[0].texture.id != GetFontDefault().texture.id) {
        UnloadFont(fonts[0]);
    }
    if (fonts[1].texture.id != 0 && fonts[1].texture.id != GetFontDefault().texture.id) {
        UnloadFont(fonts[1]);
    }

#if defined(__ANDROID__)
    gui_android_viewport_shutdown();
#endif
    CloseWindow();

    // Nonzero exit when the unattended --auto-record cycle failed (0 for
    // normal interactive exits and successful cycles).
    if (auto_record_seconds > 0 &&
        (auto_rec_phase != AUTO_REC_IDLE || gui_record_last_stop_failed())) auto_rec_failed = true;
#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
    // A blocked playback reader can hold a stdio lock after CloseWindow().
    // Skip C runtime teardown if a loader is still running.
    if (gui_playback_has_load_workers()) _Exit(auto_rec_failed ? 1 : 0);
#endif
    return auto_rec_failed ? 1 : 0;
}
