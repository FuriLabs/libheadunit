/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#ifndef HEADUNIT_INTERNAL_H
#define HEADUNIT_INTERNAL_H

#include "private/headunit_transport.h"
#include "aa/aa_tls.h"
#include "headunit.h"

#include <pthread.h>
#include <stdatomic.h>
#include <libusb.h>

#define HEADUNIT_MAX_MESSAGE (8u * 1024u * 1024u)
#define HEADUNIT_QUEUE_CAP 32
#define HEADUNIT_INPUT_CAP 512

typedef struct {
    uint8_t *data;
    size_t len;
    headunit_service service;
    uint16_t id;
} headunit_packet;

typedef struct {
    int is_key;
    headunit_touch_event touch;
    headunit_key_event key;
} headunit_input_event;

typedef struct {
    headunit_packet *items[HEADUNIT_QUEUE_CAP];
    unsigned head, tail;
} headunit_queue;

struct headunit_context {
    headunit_options options;
    headunit_callbacks callbacks;
    headunit_transport *transport;
    libusb_context *usb;
    atomic_int stop, state, started, video_ready, audio_ready;
    pthread_mutex_t mutex;
    headunit_queue video;
    headunit_queue audio;
    headunit_queue guidance;
    headunit_queue commands;
    atomic_int guidance_ready;
    atomic_uint services;
    atomic_uint protocol_version;
    int need_idr;
    headunit_screen_adjust screen_adjust;
    atomic_int screen_changed;
    headunit_input_event input[HEADUNIT_INPUT_CAP];
    unsigned input_head, input_tail;
};

/**
 * Update session state and notify the state callback.
 *
 * @param ctx Session context
 * @param state New session state
 */
void
headunit_set_state(HeadunitContext *ctx, headunit_state state);

/**
 * Remove the next queued media packet.
 *
 * @param ctx Session context
 * @param video Nonzero for video, zero for audio
 * @return Owned packet, or NULL if empty. Caller frees data and packet
 */
headunit_packet *
headunit_pop_media(HeadunitContext *ctx, int video);

/**
 * Remove the next queued input event.
 *
 * @param ctx Session context
 * @param event Output event
 * @return 1 if an event was removed, 0 otherwise
 */
int
headunit_pop_input(HeadunitContext *ctx, headunit_input_event *event);

/**
 * Clear queued video and require a fresh IDR with SPS/PPS.
 *
 * @param ctx Session context
 */
void
headunit_reset_video(HeadunitContext *ctx);

/**
 * Run the receiver-role protocol state machine.
 *
 * @param ctx Session context
 * @param tls TLS session
 * @return HEADUNIT_OK or a negative error code
 */
int
aa_receiver_run(HeadunitContext *ctx, aa_tls *tls);

/**
 * Run the phone-role protocol state machine.
 *
 * @param ctx Session context
 * @param tls TLS session
 * @return HEADUNIT_OK or a negative error code
 */
int
aa_phone_run(HeadunitContext *ctx, aa_tls *tls);

/**
 * Queue an already serialized optional service message.
 *
 * @param ctx Headunit context
 * @param service Destination service
 * @param id Message identifier
 * @param data Serialized message payload
 * @param len Payload length in bytes
 * @return HEADUNIT_OK on success, or an error code on failure
 */
int
headunit_queue_service(HeadunitContext *ctx, headunit_service service, uint16_t id,
                       const uint8_t *data, size_t len);

/**
 * Remove and return the next packet from the guidance audio queue.
 *
 * @param ctx Headunit context
 * @return Next queued packet, or NULL if the queue is empty
 */
headunit_packet *
headunit_pop_guidance(HeadunitContext *ctx);

/**
 * Reset the audio queue for the specified audio kind.
 *
 * @param ctx Headunit context
 * @param kind Audio kind to reset
 */
void
headunit_reset_audio(HeadunitContext *ctx, headunit_audio_kind kind);

/**
 * Remove and return the next packet from the command queue.
 *
 * @param ctx Headunit context
 * @return Next queued packet, or NULL if the queue is empty
 */
headunit_packet *
headunit_pop_command(HeadunitContext *ctx);

#endif
