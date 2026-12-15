/*
 * MISRC GUI - stand-in devices for --simulate-device, see gui_device_sim_standin.h.
 */
#include "gui_device_sim_standin.h"
#include "gui_device_sim.h"
#include "gui_simulated.h"
#include "gui_cxadc.h"
#ifdef ENABLE_DDD
#include "gui_ddd_clockgen.h"
#endif
#include "../output/gui_audio.h"
#include "../visualization/gui_oscilloscope.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

static bool s_active;
static bool s_cx_audio, s_ddd_audio;

static device_info_t *standin_slot(gui_app_t *app, const char *name, const char *serial, device_type_t type) {
    if (app->device_count >= MAX_DEVICES) return NULL;
    device_info_t *d = &app->devices[app->device_count++];
    memset(d, 0, sizeof(*d));
    snprintf(d->name, sizeof(d->name), "%s", name);
    snprintf(d->serial, sizeof(d->serial), "%s", serial);
    d->type = type;
    d->index = -1;
    d->sim_standin = true;
    return d;
}

void gui_device_sim_standin_enumerate(gui_app_t *app) {
    gui_sim_standin_t k[8];
    const int n = gui_device_sim_standins(k, 8);
    for (int i = 0; i < n; i++) {
        switch (k[i]) {
        case GUI_SIM_STANDIN_MISRC:
            standin_slot(app, "MISRC (simulated)", "SIMDEV-MISRC", DEVICE_TYPE_HSDAOH);
            break;
#ifdef ENABLE_FX3
        case GUI_SIM_STANDIN_FX3:
            standin_slot(app, "[FX3] FX3ADC (simulated)", "SIMDEV-FX3", DEVICE_TYPE_FX3);
            break;
#endif
#ifdef ENABLE_DDD
        case GUI_SIM_STANDIN_DDD: {
            device_info_t *d = standin_slot(app, "[DdD] Domesday Duplicator (simulated)", "SIMDEV-DDD", DEVICE_TYPE_DDD);
            if (d) {
                d->ddd_profile = DDD_DEVICE_LEGACY;
                d->ddd_vendor_id = 0x1D50;
                d->ddd_product_id = 0x603B;
                d->ddd_bcd_device = 0x0300;
                snprintf(d->ddd_usb_path, sizeof(d->ddd_usb_path), "sim");
                d->ddd_capture_supported = true;
            }
            if (d && gui_device_sim_clockgen_present(GUI_SIM_CLOCKGEN_DDD)) {
                // The "[DdD] Clockgen" entry, as gui_app_enumerate_devices adds for a real DdD.
                device_info_t base = *d;
                device_info_t *c = standin_slot(app, "[DdD] Clockgen (simulated)", DDD_CLOCKGEN_MARKER_SERIAL, DEVICE_TYPE_DDD);
                if (c) {
                    snprintf(base.name, sizeof(base.name), "%s", c->name);
                    snprintf(base.serial, sizeof(base.serial), "%s", c->serial);
                    *c = base;
                    c->ddd_clockgen = true;
                }
            }
            break;
        }
#endif
#ifdef ENABLE_RTLSDR
        case GUI_SIM_STANDIN_RTLSDR:
            standin_slot(app, "[RTL-SDR] Generic RTL2832U (simulated)", "SIMDEV-RTLSDR", DEVICE_TYPE_RTLSDR);
            break;
#endif
        default:
            break;
        }
    }
}

bool gui_device_sim_standin_active(void) {
    return s_active;
}

int gui_device_sim_standin_start(gui_app_t *app, device_info_t *dev) {
    gui_sim_feed_t feed = GUI_SIM_FEED_TESTGEN;
    uint32_t rate = SIM_SAMPLE_RATE;
    bool cx_audio = false, ddd_audio = false;
    switch (dev->type) {
    case DEVICE_TYPE_HSDAOH:
        app->capture_backend_upstream = false;
        app->capture_has_channel_b = true;
        break;
    case DEVICE_TYPE_MISRC_CLOCKGEN: // gui_app_start_capture applied the clockgen profile
        cx_audio = true;
        break;
#ifdef ENABLE_FX3
    case DEVICE_TYPE_FX3:
        feed = GUI_SIM_FEED_RF_A10;
        app->capture_backend_upstream = false;
        app->capture_has_channel_b = false;
        break;
#endif
#ifdef ENABLE_DDD
    case DEVICE_TYPE_DDD:
        feed = GUI_SIM_FEED_RF_A10;
        app->capture_backend_upstream = false;
        app->capture_has_channel_b = false;
        ddd_audio = gui_ddd_clockgen_device_mode(dev);
        break;
#endif
    case DEVICE_TYPE_RTLSDR:
        feed = GUI_SIM_FEED_IQ;
        rate = app->settings.rtlsdr_sample_rate_hz ? app->settings.rtlsdr_sample_rate_hz : 2400000u;
        app->capture_backend_upstream = false;
        app->capture_has_channel_b = true;
        break;
    default:
        gui_app_set_status(app, "This simulated device has no stand-in capture");
        return -1;
    }
    fprintf(stderr, "[SIM] stand-in capture: %s (%s feed, %u S/s)\n", dev->name,
            feed == GUI_SIM_FEED_IQ ? "I/Q" : feed == GUI_SIM_FEED_RF_A10 ? "10-bit RF on A" : "CVBS + RF",
            rate);
    gui_device_sim_audio_set_field_rate(app->settings.video_system == 1 ? 59.94 : 50.0);
    int r = gui_simulated_start_feed(app, feed, rate);
    if (r != 0) return r;
    s_active = true;
    if (feed == GUI_SIM_FEED_TESTGEN) gui_waveform_apply_generator_defaults(app);
    app->capture_start_time = gui_runtime_time();
    app->reconnect_pending = false;
    app->reconnect_attempts = 0;
    {
        time_t t = time(NULL);
        struct tm tmv;
#if defined(_WIN32) || defined(_WIN64)
        localtime_s(&tmv, &t);
#else
        localtime_r(&t, &tmv);
#endif
        snprintf(app->capture_timestamp, sizeof(app->capture_timestamp), "%04d.%02d.%02d_%02d.%02d.%02d",
                 tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    }
    char msg[128];
    snprintf(msg, sizeof(msg), "Simulated capture running: %s", dev->name);
    // The clockgen audio runs the real backend path on the simulated card.
    s_cx_audio = s_ddd_audio = false;
    if (cx_audio) {
        if (gui_cxadc_start_clockgen_audio(app, true) == 0) {
            s_cx_audio = true;
            (void)gui_audio_start(app, &app->buffers);
        } else {
            snprintf(msg, sizeof(msg), "Simulated %s running (clockgen audio unavailable)", dev->name);
        }
    }
#ifdef ENABLE_DDD
    if (ddd_audio) {
        if (gui_ddd_clockgen_start(app) == 0) {
            s_ddd_audio = true;
            (void)gui_audio_start(app, &app->buffers);
        } else {
            snprintf(msg, sizeof(msg), "Simulated %s running (clockgen audio unavailable)", dev->name);
        }
    }
#else
    (void)ddd_audio;
#endif
    gui_app_set_status(app, msg);
    return 0;
}

void gui_device_sim_standin_stop(gui_app_t *app) {
    if (!s_active) return;
    s_active = false;
    gui_simulated_stop(app); // is_capturing = false: the clockgen audio loops end
    if (s_cx_audio) gui_cxadc_stop_clockgen_audio();
#ifdef ENABLE_DDD
    if (s_ddd_audio) gui_ddd_clockgen_stop(app);
#endif
    if (s_cx_audio || s_ddd_audio) gui_audio_stop(app);
    s_cx_audio = s_ddd_audio = false;
    app->capture_timestamp[0] = '\0';
}
