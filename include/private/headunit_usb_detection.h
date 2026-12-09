/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#ifndef HEADUNIT_USB_DETECTION_H
#define HEADUNIT_USB_DETECTION_H

#include <stdint.h>
#include <libusb.h>

typedef enum {
    HEADUNIT_PHONE_NONE = 0,
    HEADUNIT_PHONE_ANDROID, /* AOAP Android Auto */
    HEADUNIT_PHONE_APPLE    /* Apple CarPlay */
} headunit_phone_kind;

typedef struct {
    headunit_phone_kind kind;
    uint16_t vid, pid;
    int already_accessory; /**< Android device already in accessory mode */
} headunit_detected_phone;

/**
 * Scan the USB bus.
 *
 * @param ctx libusb context
 * @param vid_filter Vendor filter, or zero for any vendor
 * @param out Output detected phone
 * @return 1 if found, 0 otherwise
 */
int
headunit_usb_detect_phone(libusb_context *ctx, uint16_t vid_filter, headunit_detected_phone *out);

#endif
