/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#define _POSIX_C_SOURCE 200809L

#include "private/headunit_transport_usb.h"

#include "headunit.h"

#include "aa/aoap.h"
#include "aa/aa_utils.h"

#include <glib.h>

#define AOAP_REQ_SEND_STRING 52
#define AOAP_REQ_START 53
#define CTRL_TIMEOUT_MS 1000

#define RT_OUT (LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE)

const aoap_ids AOAP_ANDROID_AUTO_IDS = {
    .manufacturer = "Android",
    .model = "Android Auto",
    .description = "Android Auto",
    .version = "1.0",
    .uri = "https://developer.android.com/auto",
    .serial = "HU-AAAAAA001"
};

static const aoap_opts defaults = {
    .vid_filter = 0,
    .switch_timeout_ms = 5000,
    .no_reset = 0
};

static int
open_accessory(libusb_context *ctx, libusb_device_handle **out, int *open_err)
{
    libusb_device **list;
    ssize_t n = libusb_get_device_list(ctx, &list);
    int found = 0;

    *open_err = 0;
    if (n < 0) {
        *open_err = (int)n;
        return -1;
    }

    for (ssize_t i = 0; i < n && !found; i++) {
        struct libusb_device_descriptor d;
        if (libusb_get_device_descriptor(list[i], &d) != 0)
            continue;
        if (!aa_is_accessory_device(d.idVendor, d.idProduct))
            continue;

        int rc = libusb_open(list[i], out);
        if (rc == 0)
            found = 1;
        else
            *open_err = rc; /* e.g. LIBUSB_ERROR_ACCESS before udev settles */
    }

    libusb_free_device_list(list, 1);
    return found ? 0 : -1;
}

static int
switch_to_accessory(libusb_context *ctx, const aoap_ids *ids, const aoap_opts *o)
{
    libusb_device **list;
    ssize_t n = libusb_get_device_list(ctx, &list);
    int switched = 0;
    if (n < 0)
        return 0;

    for (ssize_t i = 0; i < n && !switched; i++) {
        struct libusb_device_descriptor d;
        libusb_device_handle *h;

        if (libusb_get_device_descriptor(list[i], &d) != 0)
            continue;
        if (o->vid_filter && d.idVendor != o->vid_filter)
            continue;
        if (aa_is_accessory_device(d.idVendor, d.idProduct))
            continue;
        if (libusb_open(list[i], &h) != 0)
            continue; /* no permission */

        int version = aa_get_accessory_protocol(h, CTRL_TIMEOUT_MS);
        if (version < 1) {
            libusb_close(h);
            continue;
        }

        g_debug("%04x:%04x speaks AOAP v%d, switching", d.idVendor, d.idProduct, version);

        const char *strs[6] = { ids->manufacturer, ids->model, ids->description, ids->version, ids->uri, ids->serial };
        int ok = 1;
        int rc;
        for (int s = 0; s < 6 && ok; s++) {
            rc = libusb_control_transfer(h,
                                         RT_OUT,
                                         AOAP_REQ_SEND_STRING,
                                         0,
                                         (uint16_t)s,
                                         (unsigned char *)strs[s],
                                         (uint16_t)(strlen(strs[s]) + 1),
                                         CTRL_TIMEOUT_MS);

            if (rc < 0) {
                g_warning("AOAP: send string %d failed: %s", s, libusb_error_name(rc));
                ok = 0;
            }
        }
        if (ok) {
            rc = libusb_control_transfer(h, RT_OUT, AOAP_REQ_START, 0, 0, NULL, 0, CTRL_TIMEOUT_MS);
            if (rc < 0) {
                g_warning("AOAP: start failed: %s", libusb_error_name(rc));
                ok = 0;
            }
        }
        libusb_close(h);
        switched = ok;
    }
    libusb_free_device_list(list, 1);
    return switched;
}

static int
wait_for_accessory(libusb_context *ctx, const aoap_ids *ids, const aoap_opts *o, int timeout_ms, libusb_device_handle **h)
{
    int waited = 0, switched = 0, open_err = 0;

    for (;;) {
        if (open_accessory(ctx, h, &open_err) == 0) {
            g_debug("AOAP: accessory device ready after ~%d ms", waited);
            return HEADUNIT_OK;
        }

        if (!switched && (waited % 500) == 0 && switch_to_accessory(ctx, ids, o))
            switched = 1;

        if (waited >= timeout_ms) {
            if (open_err)
                g_warning("AOAP: accessory device appeared but open failed: %s", libusb_error_name(open_err));
            else if (!switched)
                g_warning("AOAP: no device answered AOAP");
            return switched ? AOAP_ERR_SWITCH_TIMEOUT : AOAP_ERR_NO_DEVICE;
        }

        g_usleep(100 * 1000);
        waited += 100;
    }
}

static int
is_accessory_interface(const struct libusb_interface_descriptor *interface)
{
    return interface->bInterfaceClass == 0xFF && interface->bInterfaceSubClass != 0x42;
}

static int
claim_accessory(libusb_device_handle *h, int *iface, uint8_t *ep_in, uint8_t *ep_out)
{
    struct libusb_config_descriptor *cfg;
    int result = AOAP_ERR_NO_INTERFACE;

    if (libusb_get_active_config_descriptor(libusb_get_device(h), &cfg) != 0)
        return HEADUNIT_ERR_IO;

    for (int i = 0; i < cfg->bNumInterfaces; i++) {
        const struct libusb_interface *itf = &cfg->interface[i];
        if (itf->num_altsetting < 1)
            continue;

        const struct libusb_interface_descriptor *a = &itf->altsetting[0];
        if (!is_accessory_interface(a))
            continue;

        uint8_t in = 0, out = 0;
        for (int e = 0; e < a->bNumEndpoints; e++) {
            const struct libusb_endpoint_descriptor *ep = &a->endpoint[e];
            if ((ep->bmAttributes & 0x03) != LIBUSB_TRANSFER_TYPE_BULK)
                continue;

            if (ep->bEndpointAddress & 0x80)
                in = ep->bEndpointAddress;
            else
                out = ep->bEndpointAddress;
        }

        if (!in || !out)
            continue;

        libusb_set_auto_detach_kernel_driver(h, 1);
        int rc = libusb_claim_interface(h, a->bInterfaceNumber);
        if (rc != 0) {
            g_warning("AOAP: claim interface %d failed: %s", a->bInterfaceNumber, libusb_error_name(rc));
            result = HEADUNIT_ERR_IO;
            break;
        }

        libusb_clear_halt(h, in);
        libusb_clear_halt(h, out);
        *iface = a->bInterfaceNumber;
        *ep_in = in;
        *ep_out = out;
        g_debug("AOAP: claimed interface %d (IN 0x%02x, OUT 0x%02x)", *iface, in, out);
        result = HEADUNIT_OK;
        break;
    }

    libusb_free_config_descriptor(cfg);
    return result;
}

int
aoap_open(libusb_context *ctx, const aoap_ids *ids, const aoap_opts *opts, headunit_transport **out)
{
    const aoap_opts *o = opts ? opts : &defaults;
    int timeout = o->switch_timeout_ms > 0 ? o->switch_timeout_ms : 5000;
    libusb_device_handle *h = NULL;
    int open_err = 0;
    int rc;

    if (open_accessory(ctx, &h, &open_err) == 0) {
        if (o->no_reset) {
            g_debug("device already in accessory mode (not resetting)");
        } else {
            g_debug("device already in accessory mode: resetting it to drop any old session");
            rc = libusb_reset_device(h);
            /* NOT_FOUND just means it re-enumerated, which is what we want. */
            if (rc != 0 && rc != LIBUSB_ERROR_NOT_FOUND)
                g_warning("AOAP: reset returned %s (continuing)", libusb_error_name(rc));
            libusb_close(h);
            h = NULL;
            g_usleep(1500 * 1000);
        }
    }

    if (!h) {
        rc = wait_for_accessory(ctx, ids, o, timeout, &h);
        if (rc != HEADUNIT_OK)
            return rc;
    }

    int iface;
    uint8_t ep_in, ep_out;
    rc = claim_accessory(h, &iface, &ep_in, &ep_out);
    if (rc != HEADUNIT_OK) {
        libusb_close(h);
        return rc;
    }

    *out = headunit_transport_usb_new(h, iface, ep_in, ep_out);
    if (!*out) {
        libusb_release_interface(h, iface);
        libusb_close(h);
        return HEADUNIT_ERR_NOMEM;
    }

    return HEADUNIT_OK;
}
