/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#ifndef HEADUNIT_TRANSPORT_USB_H
#define HEADUNIT_TRANSPORT_USB_H

#include "private/headunit_transport.h"

#include <libusb.h>

/**
 * Wrap an already-claimed USB interface.
 *
 * @param h Open USB device handle
 * @param iface Claimed interface number
 * @param ep_in Bulk IN endpoint
 * @param ep_out Bulk OUT endpoint
 * @return New transport, or NULL on failure
 */
headunit_transport *
headunit_transport_usb_new(libusb_device_handle *h, int iface, uint8_t ep_in, uint8_t ep_out);

#endif
