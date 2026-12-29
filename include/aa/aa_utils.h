/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#ifndef AA_UTILS_H
#define AA_UTILS_H

#include "private/headunit_transport.h"
#include "aa/aa_frame.h"
#include "aa/aa_tls.h"

#include <protobuf-c/protobuf-c.h>
#include <libusb.h>

/* control channel */
#define CH_CONTROL 0
#define MSG_VERSION_REQUEST 0x0001
#define MSG_VERSION_RESPONSE 0x0002
#define MSG_SSL_HANDSHAKE 0x0003
#define MSG_AUTH_COMPLETE 0x0004
#define MSG_SERVICE_DISCOVERY_REQUEST 0x0005
#define MSG_SERVICE_DISCOVERY_RESP 0x0006
#define MSG_CHANNEL_OPEN_REQUEST 0x0007
#define MSG_CHANNEL_OPEN_RESPONSE 0x0008
#define MSG_PING_REQUEST 0x000b
#define MSG_PING_RESPONSE 0x000c
#define MSG_NAV_FOCUS_REQUEST 0x000d
#define MSG_NAV_FOCUS_RESPONSE 0x000e
#define MSG_SHUTDOWN_REQUEST 0x000f
#define MSG_SHUTDOWN_RESPONSE 0x0010
#define MSG_AUDIO_FOCUS_REQUEST 0x0012
#define MSG_AUDIO_FOCUS_RESPONSE 0x0013

/* input channel */
#define MSG_INPUT_EVENT 0x8001
#define MSG_KEY_BINDING_REQUEST 0x8002
#define MSG_KEY_BINDING_RESPONSE 0x8003

/* sensor channel */
#define MSG_SENSOR_START_REQUEST 0x8001
#define MSG_SENSOR_START_RESPONSE 0x8002
#define MSG_SENSOR_EVENT 0x8003

/* AV channels */
#define MSG_AV_MEDIA_TS 0x0000
#define MSG_AV_MEDIA 0x0001
#define MSG_AV_SETUP_REQUEST 0x8000
#define MSG_AV_START 0x8001
#define MSG_AV_STOP 0x8002
#define MSG_AV_SETUP_RESPONSE 0x8003
#define MSG_AV_MEDIA_ACK 0x8004
#define MSG_VIDEO_FOCUS_REQUEST 0x8007
#define MSG_VIDEO_FOCUS_INDICATION 0x8008
#define MSG_VIDEO_UI_CONFIG_REQUEST 0x8009
#define MSG_VIDEO_UI_CONFIG_RESPONSE 0x800a

#define SENSOR_NIGHT 10
#define SENSOR_DRIVING 13

/** Transmission policy used by the two AA roles. */
typedef enum {
    AA_SEND_SINGLE,
    AA_SEND_FRAGMENTED
} aa_send_mode;

/** Per-channel buffer for decrypted message fragments. */
typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
    uint32_t expected;
} aa_reassembly;

typedef enum {
    AA_REASSEMBLY_OK,
    AA_REASSEMBLY_DECRYPT_FAILED,
    AA_REASSEMBLY_APPEND_FAILED
} aa_reassembly_result;

/** Decoded message body, borrowed from the channel reassembly buffer. */
typedef struct {
    uint8_t channel;
    uint8_t flags;
    uint16_t id;
    const uint8_t *body;
    size_t len;
} aa_message;

typedef enum {
    AA_RECEIVE_COMPLETE,
    AA_RECEIVE_INCOMPLETE,
    AA_RECEIVE_PLAIN,
    AA_RECEIVE_SHORT,
    AA_RECEIVE_INVALID_CHANNEL,
    AA_RECEIVE_DECRYPT_FAILED,
    AA_RECEIVE_APPEND_FAILED
} aa_receive_result;

/**
 * Check whether a frame is the first fragment of a multi-frame message.
 *
 * @param flags Frame flags
 * @return Nonzero for a first fragment without the last flag
 */
int
aa_is_first_fragment(uint8_t flags);

/**
 * Check whether a frame contains the expected message identifier and length.
 *
 * @param frame Incoming frame
 * @param id Expected message identifier
 * @param min_len Minimum payload length including the identifier (at least 2)
 * @return Nonzero if the payload matches
 */
int
aa_is_message(const aa_frame *frame, uint16_t id, size_t min_len);

/**
 * Read a big-endian 16-bit value.
 *
 * @param data Input buffer containing at least two bytes
 * @return Decoded value
 */
uint16_t
aa_read_be16(const uint8_t *data);

/**
 * Read a big-endian 32-bit value.
 *
 * @param data Input buffer containing at least four bytes
 * @return Decoded value
 */
uint32_t
aa_read_be32(const uint8_t *data);

/**
 * Read a big-endian 64-bit value.
 *
 * @param data Input buffer containing at least eight bytes
 * @return Decoded value
 */
uint64_t
aa_read_be64(const uint8_t *data);

/**
 * Write a big-endian 16-bit value.
 *
 * @param data Output buffer containing at least two bytes
 * @param value Value to encode
 */
void
aa_write_be16(uint8_t *data, uint16_t value);

/**
 * Write a big-endian 32-bit value.
 *
 * @param data Output buffer containing at least four bytes
 * @param value Value to encode
 */
void
aa_write_be32(uint8_t *data, uint32_t value);

/**
 * Write a big-endian 64-bit value.
 *
 * @param data Output buffer containing at least eight bytes
 * @param value Value to encode
 */
void
aa_write_be64(uint8_t *data, uint64_t value);

/**
 * Check whether a USB vendor/product pair identifies an Android accessory.
 *
 * @param vid USB vendor ID
 * @param pid USB product ID
 * @return Nonzero for an Android accessory
 */
int
aa_is_accessory_device(uint16_t vid, uint16_t pid);

/**
 * Query the AOAP version from an open USB device.
 *
 * @param handle Open USB device
 * @param timeout_ms USB control transfer timeout
 * @return Protocol version, or zero if unavailable or unsupported
 */
int
aa_get_accessory_protocol(libusb_device_handle *handle, unsigned int timeout_ms);

/**
 * Open a USB device temporarily and check whether it supports AOAP.
 *
 * @param device USB device
 * @param timeout_ms USB control transfer timeout
 * @return Nonzero if the device reports a supported AOAP version
 */
int
aa_probe_accessory(libusb_device *device, unsigned int timeout_ms);

/**
 * Print a bounded hexadecimal dump.
 *
 * @param indent Log prefix
 * @param data Input bytes
 * @param len Input length
 * @param max Maximum number of bytes to log
 */
void
aa_hexdump(const char *indent, const uint8_t *data, size_t len, size_t max);

/**
 * Send a complete message in one frame without encryption.
 *
 * @param transport Active transport
 * @param channel Channel identifier
 * @param flags Base frame flags
 * @param payload Message bytes
 * @param len Message length
 * @param mode Transmission policy
 * @return 0 on success, -1 on failure
 */
int
aa_send_plain_frame(headunit_transport *transport, uint8_t channel, uint8_t flags,
                    const uint8_t *payload, size_t len, aa_send_mode mode);

/**
 * Send a message ID and body in a single frame.
 *
 * @param transport Active transport
 * @param tls TLS session
 * @param channel Channel identifier
 * @param flags Base frame flags
 * @param id Message identifier
 * @param body Message body
 * @param len Body length
 * @param encrypt Nonzero to encrypt the message
 * @return 0 on success, -1 on failure
 */
int
aa_send_single_message(headunit_transport *transport, aa_tls *tls, uint8_t channel,
                       uint8_t flags, uint16_t id, const uint8_t *body, size_t len, int encrypt);

/**
 * Encrypt and send a message, fragmenting it when necessary.
 *
 * @param transport Active transport
 * @param tls TLS session
 * @param channel Channel identifier
 * @param flags Base frame flags
 * @param msg Complete plaintext message including its ID
 * @param len Message length
 * @return 0 on success, -1 on failure
 */
int
aa_send_fragmented_message(headunit_transport *transport, aa_tls *tls, uint8_t channel,
                           uint8_t flags, const uint8_t *msg, size_t len);

/**
 * Serialize and send an encrypted protobuf message.
 *
 * @param transport Active transport
 * @param tls TLS session
 * @param channel Channel identifier
 * @param flags Base frame flags
 * @param id Message identifier
 * @param message Protobuf message to serialize
 * @param mode Single-frame or fragmented transmission
 * @return 0 on success, -1 on failure
 */
int
aa_send_protobuf(headunit_transport *transport, aa_tls *tls, uint8_t channel,
                 uint8_t flags, uint16_t id, const ProtobufCMessage *message, aa_send_mode mode);

/**
 * Send TLS handshake bytes on the control channel.
 *
 * @param transport Active transport
 * @param tls TLS session
 * @param data Handshake bytes
 * @param len Handshake length
 * @param mode Transmission policy
 * @return 0 on success, -1 on failure
 */
int
aa_send_handshake(headunit_transport *transport, aa_tls *tls, const uint8_t *data,
                  size_t len, aa_send_mode mode);

/**
 * Decrypt an incoming frame and append its plaintext to the channel buffer.
 *
 * @param tls TLS session
 * @param frame Encrypted incoming frame
 * @param reassembly Channel buffer
 * @param plain_len Output decrypted byte count
 * @return Reassembly result
 */
aa_reassembly_result
aa_reassembly_feed(aa_tls *tls, const aa_frame *frame, aa_reassembly *reassembly,
                   size_t *plain_len);

/**
 * Reset a channel buffer without releasing its allocation.
 *
 * @param reassembly Channel buffer
 */
void
aa_reassembly_reset(aa_reassembly *reassembly);

/**
 * Free the allocations held by channel buffers.
 *
 * @param reassembly Array of channel buffers
 * @param count Number of buffers
 */
void
aa_reassembly_clear(aa_reassembly *reassembly, size_t count);

/**
 * Convert a receive failure into diagnostic text.
 *
 * @param result Receive status
 * @return Static error message, or NULL for non-error statuses
 */
const char *
aa_receive_error(aa_receive_result result);

/**
 * Process an incoming TLS handshake frame and send any response bytes.
 *
 * @param transport Active transport
 * @param tls TLS session
 * @param frame Incoming frame
 * @param mode Transmission policy
 * @param error Output error text on failure
 * @return 1 when complete, 0 while negotiating, -1 on failure
 */
int
aa_process_handshake(headunit_transport *transport, aa_tls *tls, const aa_frame *frame,
                     aa_send_mode mode, const char **error);

/**
 * Start the receiver's TLS handshake and send the initial handshake bytes.
 *
 * @param transport Active transport
 * @param tls TLS session
 * @return 0 on success, -1 on failure
 */
int
aa_start_handshake(headunit_transport *transport, aa_tls *tls);

/**
 * Validate, decrypt and reassemble a frame into a message.
 *
 * @param tls TLS session
 * @param frame Incoming frame
 * @param reassembly Array of channel buffers
 * @param count Number of channel buffers
 * @param message Output decoded message
 * @param plain_len Output decrypted byte count for this frame
 * @return Receive status
 */
aa_receive_result
aa_receive_message(aa_tls *tls, const aa_frame *frame, aa_reassembly *reassembly,
                   size_t count, aa_message *message, size_t *plain_len);

/**
 * Send the standard shutdown request.
 *
 * @param transport Active transport
 * @param tls TLS session
 * @param mode Transmission policy
 * @return 0 on success, -1 on failure
 */
int
aa_send_shutdown_request(headunit_transport *transport, aa_tls *tls, aa_send_mode mode);

/**
 * Send a shutdown response.
 *
 * @param transport Active transport
 * @param tls TLS session
 * @param flags Reply flags
 * @param mode Transmission policy
 * @return 0 on success, -1 on failure
 */
int
aa_send_shutdown_response(headunit_transport *transport, aa_tls *tls, uint8_t flags, aa_send_mode mode);

/**
 * Read and dispatch frames while waiting for a shutdown response.
 *
 * @param transport Active transport
 * @param decoder Frame decoder
 * @param callback Frame callback
 * @param userdata Callback data
 * @param done Session shutdown flag, updated by callback on this thread
 * @param attempts Maximum number of reads
 * @param timeout_ms Timeout per read
 */
void
aa_wait_shutdown(headunit_transport *transport, aa_decoder *decoder, aa_frame_cb callback,
                 void *userdata, const int *done, unsigned int attempts, int timeout_ms);

/**
 * Send a media payload with its message ID and optional timestamp.
 *
 * @param transport Active transport
 * @param tls TLS session
 * @param channel Media channel
 * @param id MSG_AV_MEDIA or MSG_AV_MEDIA_TS
 * @param timestamp Media timestamp for MSG_AV_MEDIA_TS
 * @param data Media bytes
 * @param len Media length
 * @return 0 on success, -1 on failure
 */
int
aa_send_media(headunit_transport *transport, aa_tls *tls, uint8_t channel, uint16_t id,
              uint64_t timestamp, const uint8_t *data, size_t len);

/**
 * Decode a media body and optional timestamp without copying its payload.
 *
 * @param id Media message ID
 * @param body Message body
 * @param len Body length
 * @param timestamp Output timestamp (zero for codec configuration)
 * @param data Output borrowed media buffer
 * @param data_len Output media length
 * @return 0 on success, -1 for an invalid media body
 */
int
aa_parse_media(uint16_t id, const uint8_t *body, size_t len, uint64_t *timestamp,
               const uint8_t **data, size_t *data_len);

/**
 * Send an AV start indication.
 *
 * @param transport Active transport
 * @param tls TLS session
 * @param channel Media channel
 * @param session Media session identifier
 * @param config Configuration index
 * @param mode Transmission policy
 * @return 0 on success, -1 on failure
 */
int
aa_send_av_start(headunit_transport *transport, aa_tls *tls, uint8_t channel,
                 int32_t session, uint32_t config, aa_send_mode mode);

/**
 * Send an audio focus request.
 *
 * @param transport Active transport
 * @param tls TLS session
 * @param focus_type Requested focus type
 * @param mode Transmission policy
 * @return 0 on success, -1 on failure
 */
int
aa_send_audio_focus(headunit_transport *transport, aa_tls *tls, int focus_type, aa_send_mode mode);

/**
 * Read a protobuf varint and advance the input offset.
 *
 * @param data Input bytes
 * @param len Input length
 * @param offset In/out input offset
 * @param value Output decoded value
 * @return 1 if complete, 0 if truncated or too long
 */
int
aa_read_varint(const uint8_t *data, size_t len, size_t *offset, uint64_t *value);

#endif
