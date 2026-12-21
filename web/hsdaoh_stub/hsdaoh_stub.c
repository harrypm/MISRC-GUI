/*
 * hsdaoh stub for the browser (simulator only) build.
 *
 * A web page has no libusb and no access to the MS213x capture sticks, so
 * this stub gives the vendored hsdaoh API (third_party/hsdaoh/include, which
 * is libusb-free) with zero devices: every open/start fails and the device
 * list never offers an MS2130. gui_capture.c compiles unchanged against it.
 * Same approach as the iOS port (branch IOS-Support, ios/hsdaoh_stub).
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include <hsdaoh.h>
#include <hsdaoh_raw.h>
#include <stddef.h>

uint32_t hsdaoh_get_device_count(void) { return 0; }

const char *hsdaoh_get_device_name(uint32_t index) { (void)index; return NULL; }

int hsdaoh_get_device_usb_strings(uint32_t index, char *manufact, char *product, char *serial)
{
    (void)index; (void)manufact; (void)product; (void)serial;
    return -1;
}

int hsdaoh_get_index_by_serial(const char *serial) { (void)serial; return -2; }

int hsdaoh_open(hsdaoh_dev_t **dev, uint32_t index)
{
    (void)index;
    if (dev) *dev = NULL;
    return -1;
}

int hsdaoh_close(hsdaoh_dev_t *dev) { (void)dev; return -1; }

int hsdaoh_get_usb_strings(hsdaoh_dev_t *dev, char *manufact, char *product, char *serial)
{
    (void)dev; (void)manufact; (void)product; (void)serial;
    return -1;
}

void hsdaoh_set_msg_callback(hsdaoh_dev_t *dev, hsdaoh_message_cb_t cb, void *ctx)
{
    (void)dev; (void)cb; (void)ctx;
}

int hsdaoh_start_stream(hsdaoh_dev_t *dev, hsdaoh_read_cb_t cb, void *ctx, unsigned int buf_num)
{
    (void)dev; (void)cb; (void)ctx; (void)buf_num;
    return -1;
}

int hsdaoh_stop_stream(hsdaoh_dev_t *dev) { (void)dev; return -1; }

int hsdaoh_write_edid_cmd_data(hsdaoh_dev_t *dev, uint8_t *data, uint8_t len)
{
    (void)dev; (void)data; (void)len;
    return -1;
}

int hsdaoh_check_idle_cnt(uint16_t *idle_cnt, uint16_t *buf, size_t length)
{
    (void)idle_cnt; (void)buf; (void)length;
    return -1;
}

void hsdaoh_raw_callback(hsdaoh_dev_t *dev, bool raw_cb) { (void)dev; (void)raw_cb; }
