/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#ifndef AA_AOAP_H
#define AA_AOAP_H

#include "private/headunit_transport.h"

#define AOAP_ERR_NO_DEVICE (-100)      /* nothing answered AOAP / accessory found */
#define AOAP_ERR_SWITCH_TIMEOUT (-101) /* switched, but never re-enumerated */
#define AOAP_ERR_NO_INTERFACE (-102)   /* accessory device has no usable bulk pair */

typedef struct {
    const char *manufacturer;
    const char *model;
    const char *description;
    const char *version;
    const char *uri;
    const char *serial;
} aoap_ids;

extern const aoap_ids AOAP_ANDROID_AUTO_IDS;

typedef struct {
    uint16_t vid_filter;   /**< 0 = probe every device we can open */
    int switch_timeout_ms; /**< how long to wait for the device (default 5000) */
    int no_reset;          /**< 1 = do not reset a device already in accessory mode */
} aoap_opts;

/**
 * Find a phone, switch it to accessory mode if needed and claim its USB interface.
 *
 * @param ctx Optional libusb context
 * @param ids Accessory identity strings
 * @param opts Optional negotiation options
 * @param out Output USB transport
 * @return 0 on success or a negative error
 */
int
aoap_open(libusb_context *ctx, const aoap_ids *ids, const aoap_opts *opts, headunit_transport **out);

#endif
