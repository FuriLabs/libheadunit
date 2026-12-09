/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#include "private/headunit_usb_detection.h"

#include "aa/aa_utils.h"

#define VID_APPLE 0x05ac
#define VID_LINUX_FOUNDATION 0x1d6b
#define IOS_PID_LOW 0x1290
#define IOS_PID_HIGH 0x12af

static int
is_ios_pid(uint16_t pid)
{
    return pid >= IOS_PID_LOW && pid <= IOS_PID_HIGH;
}

int
headunit_usb_detect_phone(libusb_context *ctx, uint16_t vid_filter, headunit_detected_phone *out)
{
    libusb_device **list;
    ssize_t n = libusb_get_device_list(ctx, &list);
    if (n < 0)
        return -1;

    headunit_detected_phone android = {
        .kind = HEADUNIT_PHONE_NONE,
        .vid = 0,
        .pid = 0,
        .already_accessory = 0
    };

    headunit_detected_phone apple = {
        .kind = HEADUNIT_PHONE_NONE,
        .vid = 0,
        .pid = 0,
        .already_accessory = 0
    };

    for (ssize_t i = 0; i < n; i++) {
        struct libusb_device_descriptor d;

        if (libusb_get_device_descriptor(list[i], &d) != 0)
            continue;
        if (d.bDeviceClass == LIBUSB_CLASS_HUB || d.idVendor == VID_LINUX_FOUNDATION)
            continue;
        if (vid_filter && d.idVendor != vid_filter)
            continue;

        if (aa_is_accessory_device(d.idVendor, d.idProduct)) {
            android.kind = HEADUNIT_PHONE_ANDROID;
            android.vid = d.idVendor;
            android.pid = d.idProduct;
            android.already_accessory = 1;
        } else if (d.idVendor == VID_APPLE) {
            if (!apple.kind && is_ios_pid(d.idProduct)) {
                apple.kind = HEADUNIT_PHONE_APPLE;
                apple.vid = d.idVendor;
                apple.pid = d.idProduct;
            }
        } else if (!android.kind && aa_probe_accessory(list[i], 500)) {
            android.kind = HEADUNIT_PHONE_ANDROID;
            android.vid = d.idVendor;
            android.pid = d.idProduct;
        }
    }

    libusb_free_device_list(list, 1);

    if (android.kind) {
        *out = android;
        return 1;
    }

    if (apple.kind) {
        *out = apple;
        return 1;
    }

    out->kind = HEADUNIT_PHONE_NONE;
    out->vid = out->pid = 0;
    out->already_accessory = 0;
    return 0;
}
