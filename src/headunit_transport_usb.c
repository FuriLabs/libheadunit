/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#include "private/headunit_transport_usb.h"
#include "headunit.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define RBUF_SIZE 16384 /* multiple of every bulk max-packet size (512/1024) */
#define SLICE_MS 100    /* max time we sit inside libusb before re-checking */

typedef struct {
    libusb_device_handle *h;
    int iface;
    uint8_t ep_in, ep_out;
    atomic_int closed;
    uint8_t rbuf[RBUF_SIZE];
    size_t rpos, rlen;
} usb_transport_data;

static int
next_slice(int timeout_ms, int waited)
{
    int slice = SLICE_MS;
    if (timeout_ms >= 0) {
        int left = timeout_ms - waited;
        if (left < 1)
            left = 1;
        if (left < slice)
            slice = left;
    }

    return slice;
}

static int
expired(int timeout_ms, int waited)
{
    return timeout_ms >= 0 && waited >= timeout_ms;
}

static int
usb_read(headunit_transport *t, uint8_t *buf, size_t cap, int timeout_ms)
{
    usb_transport_data *p = t->priv;
    int waited = 0;

    if (cap == 0)
        return 0;

    for (;;) {
        size_t n;

        if (p->rpos < p->rlen) {
            n = p->rlen - p->rpos;
            if (n > cap)
                n = cap;
            memcpy(buf, p->rbuf + p->rpos, n);
            p->rpos += n;
            return (int)n;
        }

        if (atomic_load(&p->closed))
            return HEADUNIT_ERR_IO;

        int slice = next_slice(timeout_ms, waited);
        int got = 0;
        int rc = libusb_bulk_transfer(p->h, p->ep_in, p->rbuf, RBUF_SIZE, &got, (unsigned)slice);
        if (got > 0) {
            p->rpos = 0;
            p->rlen = (size_t)got;
            continue;
        }

        if (rc == LIBUSB_ERROR_TIMEOUT || rc == 0) {
            waited += slice;
            if (expired(timeout_ms, waited))
                return 0;
            continue;
        }

        return HEADUNIT_ERR_IO;
    }
}

static int
usb_write(headunit_transport *t, const uint8_t *buf, size_t len, int timeout_ms)
{
    usb_transport_data *p = t->priv;
    size_t done = 0;
    int waited = 0;

    while (done < len) {
        if (atomic_load(&p->closed))
            return HEADUNIT_ERR_IO;

        size_t chunk = len - done;
        if (chunk > RBUF_SIZE)
            chunk = RBUF_SIZE;

        int slice = next_slice(timeout_ms, waited);
        int got = 0;
        int rc = libusb_bulk_transfer(p->h, p->ep_out, (unsigned char *)(buf + done), (int)chunk, &got, (unsigned)slice);
        if (got > 0)
            done += (size_t)got;
        if (rc == 0)
            continue;

        if (rc == LIBUSB_ERROR_TIMEOUT) {
            waited += slice;
            if (expired(timeout_ms, waited))
                return done == 0 ? 0 : HEADUNIT_ERR_IO; /* partial = stream corrupt */
            continue;
        }

        return HEADUNIT_ERR_IO;
    }

    return (int)len;
}

static void
usb_close(headunit_transport *t)
{
    usb_transport_data *p = t->priv;
    atomic_store(&p->closed, 1);
}

static void
usb_destroy(headunit_transport *t)
{
    usb_transport_data *p = t->priv;
    if (!p)
        return;
    libusb_release_interface(p->h, p->iface);
    libusb_close(p->h);
    free(p);
    free(t);
}

static const headunit_transport_ops usb_ops = {
    .read = usb_read,
    .write = usb_write,
    .close = usb_close,
    .destroy = usb_destroy
};

headunit_transport *
headunit_transport_usb_new(libusb_device_handle *h, int iface, uint8_t ep_in, uint8_t ep_out)
{
    headunit_transport *t = calloc(1, sizeof *t);
    usb_transport_data *p = calloc(1, sizeof *p);
    if (!t || !p) {
        free(t);
        free(p);
        return NULL;
    }
    p->h = h;
    p->iface = iface;
    p->ep_in = ep_in;
    p->ep_out = ep_out;
    atomic_init(&p->closed, 0);

    t->ops = &usb_ops;
    t->priv = p;
    t->name = "usb";
    return t;
}
