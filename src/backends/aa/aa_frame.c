/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#include "aa/aa_frame.h"
#include "aa/aa_utils.h"

#include <stdlib.h>
#include <string.h>

enum {
    ST_HEADER,
    ST_PAYLOAD
};

struct aa_decoder {
    int st;
    uint8_t hdr[8];
    size_t hdr_have, hdr_need;
    uint8_t channel, flags;
    uint32_t total_size;
    size_t pay_have, pay_len;
    uint8_t payload[0xFFFF];
};

void
aa_decoder_reset(aa_decoder *d)
{
    d->st = ST_HEADER;
    d->hdr_have = 0;
    d->hdr_need = 4;
    d->pay_have = d->pay_len = 0;
    d->total_size = 0;
}

aa_decoder *
aa_decoder_new(void)
{
    aa_decoder *d = calloc(1, sizeof *d);
    if (d)
        aa_decoder_reset(d);
    return d;
}

void
aa_decoder_free(aa_decoder *d)
{
    free(d);
}

static void
emit(aa_decoder *d, aa_frame_cb cb, void *user)
{
    aa_frame f;
    f.channel = d->channel;
    f.flags = d->flags;
    f.total_size = d->total_size;
    f.payload = d->payload;
    f.payload_len = d->pay_len;
    aa_decoder_reset(d);
    cb(&f, user);
}

void
aa_decoder_feed(aa_decoder *d, const uint8_t *data, size_t len, aa_frame_cb cb, void *user)
{
    while (len) {
        size_t take;

        if (d->st == ST_HEADER) {
            take = d->hdr_need - d->hdr_have;
            if (take > len)
                take = len;
            memcpy(d->hdr + d->hdr_have, data, take);
            d->hdr_have += take;
            data += take;
            len -= take;

            if (d->hdr_have == 4 && d->hdr_need == 4) {
                d->channel = d->hdr[0];
                d->flags = d->hdr[1];
                d->pay_len = aa_read_be16(d->hdr + 2);
                if (aa_is_first_fragment(d->flags))
                    d->hdr_need = 8; /* extended header: total size */
            }

            if (d->hdr_have == d->hdr_need) {
                d->total_size = (d->hdr_need == 8) ? aa_read_be32(d->hdr + 4) : 0;
                d->st = ST_PAYLOAD;
                d->pay_have = 0;
                if (d->pay_len == 0)
                    emit(d, cb, user);
            }

            continue;
        }

        take = d->pay_len - d->pay_have;
        if (take > len)
            take = len;

        memcpy(d->payload + d->pay_have, data, take);
        d->pay_have += take;
        data += take;
        len -= take;
        if (d->pay_have == d->pay_len)
            emit(d, cb, user);
    }
}

size_t
aa_encode_frame(uint8_t *out,
                size_t out_cap,
                uint8_t channel,
                uint8_t flags,
                uint32_t total_size,
                const uint8_t *payload,
                size_t payload_len)
{
    int ext = aa_is_first_fragment(flags);
    size_t hdr = ext ? 8 : 4;

    if (payload_len > 0xFFFF || out_cap < hdr + payload_len)
        return 0;

    out[0] = channel;
    out[1] = flags;
    aa_write_be16(out + 2, (uint16_t)payload_len);

    if (ext)
        aa_write_be32(out + 4, total_size);

    if (payload_len)
        memcpy(out + hdr, payload, payload_len);

    return hdr + payload_len;
}

size_t
aa_chunk_count(size_t msg_len)
{
    if (msg_len == 0)
        return 1;
    return (msg_len + AA_MAX_FRAME_PAYLOAD - 1) / AA_MAX_FRAME_PAYLOAD;
}

uint8_t
aa_chunk_flags(size_t idx, size_t count, uint8_t base_flags)
{
    uint8_t f = base_flags & (AA_FLAG_CONTROL | AA_FLAG_ENCRYPTED);
    if (idx == 0)
        f |= AA_FLAG_FIRST;
    if (idx == count - 1)
        f |= AA_FLAG_LAST;
    return f;
}
