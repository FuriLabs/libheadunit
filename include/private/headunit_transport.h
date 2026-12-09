/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#ifndef HEADUNIT_TRANSPORT_H
#define HEADUNIT_TRANSPORT_H

#include <stddef.h>
#include <stdint.h>

typedef struct headunit_transport headunit_transport;

/* read/write return: >0 bytes transferred, 0 on timeout, <0 on error. */
typedef struct {
    int (*read)(headunit_transport *t, uint8_t *buf, size_t cap, int timeout_ms);
    int (*write)(headunit_transport *t, const uint8_t *buf, size_t len, int timeout_ms);
    void (*close)(headunit_transport *t); /**< must unblock pending read/write */
    void (*destroy)(headunit_transport *t);
} headunit_transport_ops;

struct headunit_transport {
    const headunit_transport_ops *ops;
    void *priv;
    const char *name; /**< "usb", "tcp", ... for logging */
};

#endif
