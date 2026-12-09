/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#include "private/headunit_h264.h"

#include <string.h>

static size_t
find_start(const uint8_t *b, size_t from, size_t len)
{
    for (size_t i = from; i + 3 <= len; i++) {
        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1)
            return i;
    }

    return SIZE_MAX;
}

/* start of a NAL, including a leading zero byte (4-byte start code) */
static size_t
nal_begin(const uint8_t *b, size_t sc)
{
    return (sc > 0 && b[sc - 1] == 0) ? sc - 1 : sc;
}

/* copy the SPS and PPS NALs out of an access unit */
size_t
headunit_h264_extract_config(const uint8_t *d, size_t len, uint8_t *out, size_t outcap)
{
    size_t n = 0, s = find_start(d, 0, len);

    while (s != SIZE_MAX) {
        size_t s1 = find_start(d, s + 3, len);
        size_t b = nal_begin(d, s);
        size_t e = (s1 == SIZE_MAX) ? len : nal_begin(d, s1);
        int type = (s + 3 < len) ? (d[s + 3] & 0x1f) : 0;

        if ((type == 7 || type == 8) && n + (e - b) <= outcap) {
            memcpy(out + n, d + b, e - b);
            n += e - b;
        }

        s = s1;
    }

    return n;
}

static uint32_t
nal_flags(const uint8_t *data, size_t len)
{
    uint32_t flags = 0;
    size_t start = find_start(data, 0, len);

    while (start != SIZE_MAX && start + 3 < len) {
        flags |= UINT32_C(1) << (data[start + 3] & 31);
        start = find_start(data, start + 1, len);
    }

    return flags;
}

int
headunit_h264_has_idr(const uint8_t *data, size_t len)
{
    return (nal_flags(data, len) & (UINT32_C(1) << 5)) != 0;
}

int
headunit_h264_has_decoder_config(const uint8_t *data, size_t len)
{
    const uint32_t config = (UINT32_C(1) << 7) | (UINT32_C(1) << 8);
    return (nal_flags(data, len) & config) == config;
}

int
headunit_h264_has_idr_with_config(const uint8_t *data, size_t len)
{
    const uint32_t required = (UINT32_C(1) << 5) | (UINT32_C(1) << 7) | (UINT32_C(1) << 8);
    return (nal_flags(data, len) & required) == required;
}
