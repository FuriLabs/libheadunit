/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#include "private/headunit_internal.h"

#include "aa/aa_utils.h"
#include "aa_control.pb-c.h"

#include <glib.h>

#define AOAP_REQ_GET_PROTOCOL 51
#define AOAP_GOOGLE_VID 0x18d1
#define AOAP_PID_MIN 0x2d00
#define AOAP_PID_MAX 0x2d05

#define CHUNK 16000 /* plaintext bytes per frame when a message is fragmented */

int
aa_is_first_fragment(uint8_t flags)
{
    return (flags & (AA_FLAG_FIRST | AA_FLAG_LAST)) == AA_FLAG_FIRST;
}

int
aa_is_message(const aa_frame *frame, uint16_t id, size_t min_len)
{
    return frame->payload_len >= min_len && aa_read_be16(frame->payload) == id;
}

uint16_t
aa_read_be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

uint32_t
aa_read_be32(const uint8_t *data)
{
    return ((uint32_t)aa_read_be16(data) << 16) | aa_read_be16(data + 2);
}

uint64_t
aa_read_be64(const uint8_t *data)
{
    return ((uint64_t)aa_read_be32(data) << 32) | aa_read_be32(data + 4);
}

void
aa_write_be16(uint8_t *data, uint16_t value)
{
    data[0] = (uint8_t)(value >> 8);
    data[1] = (uint8_t)value;
}

void
aa_write_be32(uint8_t *data, uint32_t value)
{
    aa_write_be16(data, (uint16_t)(value >> 16));
    aa_write_be16(data + 2, (uint16_t)value);
}

void
aa_write_be64(uint8_t *data, uint64_t value)
{
    aa_write_be32(data, (uint32_t)(value >> 32));
    aa_write_be32(data + 4, (uint32_t)value);
}

int
aa_is_accessory_device(uint16_t vid, uint16_t pid)
{
    return vid == AOAP_GOOGLE_VID && pid >= AOAP_PID_MIN && pid <= AOAP_PID_MAX;
}

int
aa_get_accessory_protocol(libusb_device_handle *handle, unsigned int timeout_ms)
{
    uint8_t version[2];
    int rc = libusb_control_transfer(handle,
                                     LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
                                     AOAP_REQ_GET_PROTOCOL, 0, 0, version, sizeof version, timeout_ms);

    return rc == (int)sizeof version ? version[0] | (version[1] << 8) : 0;
}

int
aa_probe_accessory(libusb_device *device, unsigned int timeout_ms)
{
    libusb_device_handle *handle;

    if (libusb_open(device, &handle) != 0)
        return 0;

    int supported = aa_get_accessory_protocol(handle, timeout_ms) >= 1;
    libusb_close(handle);
    return supported;
}

void
aa_hexdump(const char *indent, const uint8_t *b, size_t n, size_t max)
{
    GString *line = g_string_new(indent);

    for (size_t i = 0; i < n && i < max; i++)
        g_string_append_printf(line, "%02x ", b[i]);
    if (n > max)
        g_string_append_printf(line, "... (+%zu)", n - max);

    g_debug("%s", line->str);
    g_string_free(line, TRUE);
}

static int
write_frame(headunit_transport *transport, uint8_t *buf, size_t cap, uint8_t channel,
            uint8_t flags, uint32_t total_size, const uint8_t *payload, size_t len, int timeout_ms)
{
    size_t written = aa_encode_frame(buf, cap, channel, flags, total_size, payload, len);
    return (written && transport->ops->write(transport, buf, written, timeout_ms) == (int)written) ? 0 : -1;
}

int
aa_send_plain_frame(headunit_transport *transport, uint8_t channel, uint8_t flags,
                    const uint8_t *payload, size_t n, aa_send_mode mode)
{
    uint8_t buf[8 + AA_MAX_FRAME_PAYLOAD];
    uint8_t fl = (uint8_t)(flags | AA_FLAG_FIRST | AA_FLAG_LAST);

    if (mode == AA_SEND_SINGLE) {
        if (n > AA_MAX_FRAME_PAYLOAD) {
            g_warning("message too large for a single frame (%zu)", n);
            return -1;
        }

        g_debug("-> ch=%u flags=0x%02x len=%zu", channel, fl, n);
    }

    return write_frame(transport, buf, sizeof buf, channel, fl, 0, payload, n, 2000);
}

int
aa_send_single_message(headunit_transport *transport, aa_tls *tls,
                       uint8_t channel,
                       uint8_t flags,
                       uint16_t msg_id,
                       const uint8_t *body,
                       size_t body_len,
                       int encrypt)
{
    uint8_t plain[AA_MAX_FRAME_PAYLOAD];
    uint8_t cipher[AA_MAX_FRAME_PAYLOAD];
    size_t clen = 0;

    if (2 + body_len + 64 > sizeof plain) { /* leave room for TLS overhead */
        g_warning("message too large (%zu)", body_len);
        return -1;
    }

    aa_write_be16(plain, msg_id);
    if (body_len)
        memcpy(plain + 2, body, body_len);

    if (!encrypt)
        return aa_send_plain_frame(transport, channel, flags, plain, 2 + body_len, AA_SEND_SINGLE);

    if (aa_tls_encrypt(tls, plain, 2 + body_len, cipher, sizeof cipher, &clen) != HEADUNIT_OK)
        return -1;

    g_debug("   (msg 0x%04x, %zu body bytes, encrypted)", msg_id, body_len);
    return aa_send_plain_frame(transport, channel, (uint8_t)(flags | AA_FLAG_ENCRYPTED), cipher, clen, AA_SEND_SINGLE);
}

int
aa_send_fragmented_message(headunit_transport *transport, aa_tls *tls, uint8_t ch, uint8_t flags, const uint8_t *msg, size_t len)
{
    uint8_t cipher[CHUNK + 512];
    uint8_t frame[8 + CHUNK + 512];
    size_t sent = 0;

    if (ch == CH_CONTROL && len > CHUNK)
        return -1;

    while (1) {
        size_t n = MIN(len - sent, CHUNK);
        size_t clen = 0;
        uint8_t fl = (uint8_t)(flags | AA_FLAG_ENCRYPTED);
        size_t header = !sent && n < len ? 8 : 4;

        /*
         * USB transfers with a length is a multiple of 512 bytes might need a
         * zero length packet to signal completion. Reduce the payload by one byte
         * if the frame including the header and 29-byte TLS overhead ends on
         * the boundary.
         */
        if (ch != CH_CONTROL && n > 1 && (header + n + 29) % 512 == 0)
            n--;

        if (aa_tls_encrypt(tls, msg + sent, n, cipher, sizeof cipher, &clen) != HEADUNIT_OK)
            return -1;

        if (!sent)
            fl |= AA_FLAG_FIRST;
        if (sent + n == len)
            fl |= AA_FLAG_LAST;

        if (clen + (aa_is_first_fragment(fl) ? 8 : 4) > 16128)
            return -1;
        if (write_frame(transport, frame, sizeof frame, ch, fl, (uint32_t)len, cipher, clen, 5000) != 0)
            return -1;

        sent += n;
        if (sent >= len)
            break;
    }

    return 0;
}

int
aa_send_protobuf(headunit_transport *transport, aa_tls *tls, uint8_t channel,
                 uint8_t flags, uint16_t id, const ProtobufCMessage *m, aa_send_mode mode)
{
    size_t n = protobuf_c_message_get_packed_size(m);

    if (mode == AA_SEND_SINGLE) {
        uint8_t out[256];
        if (n > sizeof out)
            return -1;

        protobuf_c_message_pack(m, out);
        return aa_send_single_message(transport, tls, channel, flags, id, out, n, 1);
    }

    uint8_t *buf = malloc(2 + n);
    int rc;

    if (!buf)
        return -1;

    aa_write_be16(buf, id);
    protobuf_c_message_pack(m, buf + 2);
    g_debug("-> ch=%u msg 0x%04x (%zu body bytes)", channel, id, n);
    rc = aa_send_fragmented_message(transport, tls, channel, flags, buf, 2 + n);
    free(buf);
    return rc;
}

int
aa_send_handshake(headunit_transport *transport, aa_tls *tls, const uint8_t *data,
                  size_t n, aa_send_mode mode)
{
    if (mode == AA_SEND_SINGLE)
        return aa_send_single_message(transport, tls, CH_CONTROL, 0, MSG_SSL_HANDSHAKE, data, n, 0);

    uint8_t msg[2 + AA_MAX_FRAME_PAYLOAD];
    if (n + 2 > sizeof msg)
        return -1;

    aa_write_be16(msg, MSG_SSL_HANDSHAKE);
    memcpy(msg + 2, data, n);
    return aa_send_plain_frame(transport, CH_CONTROL, 0, msg, n + 2, mode);
}

static int
reasm_append(aa_reassembly *r, const uint8_t *d, size_t n)
{
    if (n > HEADUNIT_MAX_MESSAGE - r->len)
        return -1;

    if (r->len + n > r->cap) {
        size_t nc = r->cap ? r->cap : 4096;
        while (nc < r->len + n)
            nc *= 2;

        uint8_t *nb = realloc(r->buf, nc);
        if (!nb)
            return -1;

        r->buf = nb;
        r->cap = nc;
    }

    memcpy(r->buf + r->len, d, n);
    r->len += n;
    return 0;
}

aa_reassembly_result
aa_reassembly_feed(aa_tls *tls, const aa_frame *frame, aa_reassembly *r, size_t *plain_len)
{
    uint8_t plain[0x10000];
    *plain_len = 0;

    if (aa_tls_decrypt(tls, frame->payload, frame->payload_len, plain, sizeof plain, plain_len) != HEADUNIT_OK)
        return AA_REASSEMBLY_DECRYPT_FAILED;

    if (frame->flags & AA_FLAG_FIRST) {
        r->len = 0;
        r->expected = aa_is_first_fragment(frame->flags) ? frame->total_size : 0;
    }

    if (!(frame->flags & AA_FLAG_FIRST) && !r->len)
        return AA_REASSEMBLY_APPEND_FAILED;
    if (*plain_len && reasm_append(r, plain, *plain_len) != 0)
        return AA_REASSEMBLY_APPEND_FAILED;
    if (r->expected && (r->len > r->expected ||
        ((frame->flags & AA_FLAG_LAST) && r->len != r->expected)))
        return AA_REASSEMBLY_APPEND_FAILED;

    return AA_REASSEMBLY_OK;
}

void
aa_reassembly_reset(aa_reassembly *r)
{
    r->len = 0;
    r->expected = 0;
}

void
aa_reassembly_clear(aa_reassembly *r, size_t count)
{
    for (size_t i = 0; i < count; i++)
        free(r[i].buf);
}

int
aa_start_handshake(headunit_transport *transport, aa_tls *tls)
{
    uint8_t out[AA_MAX_FRAME_PAYLOAD];
    size_t out_len = 0;
    int rc = aa_tls_handshake(tls, NULL, 0, out, sizeof out, &out_len);

    if (rc < 0)
        return -1;

    return aa_send_handshake(transport, tls, out, out_len, AA_SEND_SINGLE);
}

int
aa_process_handshake(headunit_transport *transport, aa_tls *tls, const aa_frame *frame,
                     aa_send_mode mode, const char **error)
{
    uint8_t out[AA_MAX_FRAME_PAYLOAD];
    size_t out_len = 0;

    if (!aa_is_message(frame, MSG_SSL_HANDSHAKE, 2)) {
        *error = mode == AA_SEND_SINGLE ? "expected SSL_HANDSHAKE message" : "expected SSL_HANDSHAKE";
        return -1;
    }

    int rc = aa_tls_handshake(tls, frame->payload + 2, frame->payload_len - 2,
                              out, sizeof out, &out_len);
    if (rc < 0) {
        *error = "TLS handshake failed";
        return -1;
    }

    if (out_len && aa_send_handshake(transport, tls, out, out_len, mode) != 0) {
        *error = "send failed";
        return -1;
    }

    if (rc == 1)
        g_debug("TLS handshake complete");

    return rc;
}

const char *
aa_receive_error(aa_receive_result result)
{
    switch (result) {
    case AA_RECEIVE_INVALID_CHANNEL:
        return "unsupported channel";
    case AA_RECEIVE_DECRYPT_FAILED:
        return "decrypt failed";
    case AA_RECEIVE_APPEND_FAILED:
        return "out of memory";
    default:
        return NULL;
    }
}

aa_receive_result
aa_receive_message(aa_tls *tls, const aa_frame *frame, aa_reassembly *reassembly,
                   size_t count, aa_message *message, size_t *plain_len)
{
    *plain_len = 0;
    if (frame->channel >= count)
        return AA_RECEIVE_INVALID_CHANNEL;
    if (!(frame->flags & AA_FLAG_ENCRYPTED))
        return AA_RECEIVE_PLAIN;

    aa_reassembly *r = &reassembly[frame->channel];
    aa_reassembly_result result = aa_reassembly_feed(tls, frame, r, plain_len);
    if (result == AA_REASSEMBLY_DECRYPT_FAILED)
        return AA_RECEIVE_DECRYPT_FAILED;
    if (result == AA_REASSEMBLY_APPEND_FAILED)
        return AA_RECEIVE_APPEND_FAILED;
    if (!(frame->flags & AA_FLAG_LAST))
        return AA_RECEIVE_INCOMPLETE;
    if (r->len < 2)
        return AA_RECEIVE_SHORT;

    message->channel = frame->channel;
    message->flags = (uint8_t)(frame->flags & AA_FLAG_CONTROL);
    message->id = aa_read_be16(r->buf);
    message->body = r->buf + 2;
    message->len = r->len - 2;
    return AA_RECEIVE_COMPLETE;
}

int
aa_send_shutdown_request(headunit_transport *transport, aa_tls *tls, aa_send_mode mode)
{
    Aa__ShutdownRequest request = AA__SHUTDOWN_REQUEST__INIT;
    request.has_reason = 1;
    request.reason = 1;
    return aa_send_protobuf(transport, tls, CH_CONTROL, 0, MSG_SHUTDOWN_REQUEST, &request.base, mode);
}

int
aa_send_shutdown_response(headunit_transport *transport, aa_tls *tls, uint8_t flags, aa_send_mode mode)
{
    Aa__ShutdownResponse response = AA__SHUTDOWN_RESPONSE__INIT;
    return aa_send_protobuf(transport, tls, CH_CONTROL, flags, MSG_SHUTDOWN_RESPONSE, &response.base, mode);
}

void
aa_wait_shutdown(headunit_transport *transport, aa_decoder *decoder, aa_frame_cb callback,
                 void *userdata, const int *done, unsigned int attempts, int timeout_ms)
{
    uint8_t buf[4096];

    for (unsigned int i = 0; i < attempts && !*done; i++) {
        int r = transport->ops->read(transport, buf, sizeof buf, timeout_ms);
        if (r < 0)
            break;
        if (r > 0)
            aa_decoder_feed(decoder, buf, (size_t)r, callback, userdata);
    }
}

int
aa_send_media(headunit_transport *transport, aa_tls *tls, uint8_t channel, uint16_t id,
              uint64_t timestamp, const uint8_t *data, size_t len)
{
    size_t header_len = id == MSG_AV_MEDIA_TS ? 10 : 2;
    uint8_t small[10 + 3840];
    uint8_t *msg = small;
    int rc;

    if (id != MSG_AV_MEDIA_TS && id != MSG_AV_MEDIA)
        return -1;
    if (len > HEADUNIT_MAX_MESSAGE - header_len)
        return -1;
    if (header_len + len > sizeof small) {
        msg = malloc(header_len + len);
        if (!msg)
            return -1;
    }

    aa_write_be16(msg, id);
    if (id == MSG_AV_MEDIA_TS)
        aa_write_be64(msg + 2, timestamp);
    if (len)
        memcpy(msg + header_len, data, len);

    rc = aa_send_fragmented_message(transport, tls, channel, 0, msg, header_len + len);
    if (msg != small)
        free(msg);

    return rc;
}

int
aa_parse_media(uint16_t id, const uint8_t *body, size_t len, uint64_t *timestamp,
               const uint8_t **data, size_t *data_len)
{
    *timestamp = 0;
    if (id == MSG_AV_MEDIA_TS) {
        if (len < 8)
            return -1;
        *timestamp = aa_read_be64(body);
        body += 8;
        len -= 8;
    } else if (id != MSG_AV_MEDIA) {
        return -1;
    }

    *data = body;
    *data_len = len;
    return 0;
}

int
aa_send_av_start(headunit_transport *transport, aa_tls *tls, uint8_t channel,
                 int32_t session, uint32_t config, aa_send_mode mode)
{
    Aa__AvStartIndication start = AA__AV_START_INDICATION__INIT;
    start.has_session = 1;
    start.session = session;
    start.has_config = 1;
    start.config = config;
    return aa_send_protobuf(transport, tls, channel, 0, MSG_AV_START, &start.base, mode);
}

int
aa_send_audio_focus(headunit_transport *transport, aa_tls *tls, int focus_type, aa_send_mode mode)
{
    Aa__AudioFocusRequest request = AA__AUDIO_FOCUS_REQUEST__INIT;
    request.has_focus_type = 1;
    request.focus_type = focus_type;
    return aa_send_protobuf(transport, tls, CH_CONTROL, 0, MSG_AUDIO_FOCUS_REQUEST, &request.base, mode);
}

int
aa_read_varint(const uint8_t *b, size_t len, size_t *i, uint64_t *v)
{
    int shift = 0;

    *v = 0;
    while (*i < len && shift < 64) {
        uint8_t c = b[(*i)++];
        *v |= (uint64_t)(c & 0x7f) << shift;
        if (!(c & 0x80))
            return 1;
        shift += 7;
    }

    return 0;
}
