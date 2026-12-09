/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#ifndef AA_FRAME_H
#define AA_FRAME_H

#include <stddef.h>
#include <stdint.h>

/** Frame flags (byte 1 of the header). */
#define AA_FLAG_FIRST 0x01
#define AA_FLAG_LAST 0x02 /* FIRST|LAST = complete message in one frame */
#define AA_FLAG_CONTROL 0x04
#define AA_FLAG_ENCRYPTED 0x08

/*
 * Maximum payload the encoder will put in one frame.
 * The decoder accepts anything the 16-bit length field can express.
 */
#define AA_MAX_FRAME_PAYLOAD 0x4000

typedef struct {
    uint8_t channel;
    uint8_t flags;
    uint32_t total_size;    /**< valid only if FIRST set and LAST clear */
    const uint8_t *payload; /**< valid only during the callback */
    size_t payload_len;
} aa_frame;

typedef void (*aa_frame_cb)(const aa_frame *f, void *user);

typedef struct aa_decoder aa_decoder;

/**
 * Allocate an incremental frame decoder.
 *
 * @return Decoder, or NULL on allocation failure
 */
aa_decoder *
aa_decoder_new(void);

/**
 * Release an incremental frame decoder.
 *
 * @param d Decoder
 */
void
aa_decoder_free(aa_decoder *d);

/**
 * Reset the decoder to its initial framing state.
 *
 * @param d Decoder
 */
void
aa_decoder_reset(aa_decoder *d);

/**
 * Feed arbitrary transport bytes to the decoder.
 *
 * @param d Decoder
 * @param data Input bytes
 * @param len Input size
 * @param cb Callback for completed frames
 * @param user Callback userdata
 */
void
aa_decoder_feed(aa_decoder *d, const uint8_t *data, size_t len, aa_frame_cb cb, void *user);

/**
 * Write one frame.
 *
 * @param out Output buffer
 * @param out_cap Output capacity
 * @param channel Channel identifier
 * @param flags Frame flags
 * @param total_size Reassembled message size
 * @param payload Frame payload
 * @param payload_len Payload length
 * @return Bytes written or 0 for insufficient capacity or payload longer than 65535 bytes
 */
size_t
aa_encode_frame(uint8_t *out,
                size_t out_cap,
                uint8_t channel,
                uint8_t flags,
                uint32_t total_size,
                const uint8_t *payload,
                size_t payload_len);

/**
 * Calculate the number of chunks of AA_MAX_FRAME_PAYLOAD.
 *
 * @param msg_len Message length
 * @return Number of chunks
 */
size_t
aa_chunk_count(size_t msg_len);

/**
 * Determine framing flags for a chunk.
 *
 * @param idx Zero-based chunk index
 * @param count Total chunk count
 * @param base_flags Flags common to all chunks
 * @return Flags for this chunk
 */
uint8_t
aa_chunk_flags(size_t idx, size_t count, uint8_t base_flags);

#endif
