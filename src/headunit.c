/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#define _POSIX_C_SOURCE 200809L

#include "private/headunit_internal.h"
#include "private/headunit_transport_fd.h"
#include "private/headunit_usb_detection.h"
#include "private/headunit_h264.h"

#include "aa/aoap.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int
is_valid_role(headunit_role role)
{
    return role == HEADUNIT_ROLE_RECEIVER || role == HEADUNIT_ROLE_PHONE;
}

static int
is_valid_video_height(unsigned height)
{
    return height == 0 || height == 480 || height == 720 || height == 1080;
}

static int
is_valid_options(const headunit_options *options)
{
    return options && options->cert_path && options->key_path &&
           is_valid_role(options->role) && is_valid_video_height(options->video_height);
}

static int
has_copied_options(const HeadunitContext *ctx, const headunit_options *options)
{
    return ctx->options.cert_path && ctx->options.key_path && ctx->options.name &&
           (!options->ca_path || ctx->options.ca_path);
}

static int
is_valid_tcp_endpoint(int port, int timeout_ms)
{
    return port >= 1 && port <= 65535 && timeout_ms >= 0;
}

static int
is_active_session(const HeadunitContext *ctx)
{
    return headunit_get_state(ctx) == HEADUNIT_STATE_ACTIVE && !atomic_load(&ctx->stop);
}

static int
is_valid_media(const HeadunitContext *ctx, const uint8_t *data, size_t len, int video)
{
    if (!ctx || ctx->options.role != HEADUNIT_ROLE_PHONE || !data || !len)
        return 0;

    if (video)
        return len <= HEADUNIT_MAX_MESSAGE - 10;

    return len <= 65536 && ctx->options.enable_audio;
}

static int
is_media_queue_full(const headunit_queue *q, int video)
{
    return q->head - q->tail >= (video ? 8u : HEADUNIT_QUEUE_CAP);
}

static int
needs_video_config(const HeadunitContext *ctx, int video, int idr_with_config)
{
    return video && ctx->need_idr && !idr_with_config;
}

static void
free_queue(headunit_queue *q)
{
    while (q->head != q->tail) {
        headunit_packet *p = q->items[q->tail++ % HEADUNIT_QUEUE_CAP];
        free(p->data);
        free(p);
    }
}

HeadunitContext *
headunit_init(const headunit_options *options, const headunit_callbacks *callbacks)
{
    if (!is_valid_options(options))
        return NULL;

    HeadunitContext *ctx = calloc(1, sizeof *ctx);
    if (!ctx)
        return NULL;

    if (pthread_mutex_init(&ctx->mutex, NULL)) {
        free(ctx);
        return NULL;
    }

    atomic_init(&ctx->state, HEADUNIT_STATE_IDLE);
    atomic_init(&ctx->started, 0);
    atomic_init(&ctx->stop, 0);
    atomic_init(&ctx->video_ready, 0);
    atomic_init(&ctx->audio_ready, 0);
    atomic_init(&ctx->guidance_ready, 0);
    atomic_init(&ctx->screen_changed, 0);
    atomic_init(&ctx->services, 0);
    atomic_init(&ctx->protocol_version, 0);
    ctx->options = *options;
    ctx->options.cert_path = strdup(options->cert_path);
    ctx->options.key_path = strdup(options->key_path);
    ctx->options.ca_path = options->ca_path ? strdup(options->ca_path) : NULL;
    ctx->options.name = strdup(options->name ? options->name : "Linux");
    ctx->options.bluetooth_address = options->bluetooth_address ? strdup(options->bluetooth_address) : NULL;
    if (!has_copied_options(ctx, options)) {
        headunit_cleanup(ctx);
        return NULL;
    }

    if (!ctx->options.video_height)
        ctx->options.video_height = 720;
    if (!ctx->options.handshake_timeout_ms)
        ctx->options.handshake_timeout_ms = 15000;
    if (callbacks)
        ctx->callbacks = *callbacks;

    ctx->need_idr = 1;
    return ctx;
}

static int
can_attach(HeadunitContext *ctx)
{
    return ctx && !ctx->transport && !atomic_load(&ctx->started) && !atomic_load(&ctx->stop);
}

int
headunit_connect_fd(HeadunitContext *ctx, int fd, int threaded_reader)
{
    if (!can_attach(ctx) || fd < 0)
        return HEADUNIT_ERR_INVALID;

    ctx->transport = headunit_transport_fd_new(fd, 1, !!threaded_reader, "fd");
    return ctx->transport ? HEADUNIT_OK : HEADUNIT_ERR_NOMEM;
}

int
headunit_connect_tcp(HeadunitContext *ctx, const char *host, int port, int timeout_ms)
{
    if (!can_attach(ctx) || !host || !is_valid_tcp_endpoint(port, timeout_ms))
        return HEADUNIT_ERR_INVALID;

    int fd = headunit_tcp_connect_socket(host, port, timeout_ms);
    if (fd < 0)
        return HEADUNIT_ERR_IO;

    int rc = headunit_connect_fd(ctx, fd, 0);
    if (rc != HEADUNIT_OK)
        close(fd);

    return rc;
}

int
headunit_listen_tcp(HeadunitContext *ctx, int port, int timeout_ms, int any_addr)
{
    if (!can_attach(ctx) || !is_valid_tcp_endpoint(port, timeout_ms))
        return HEADUNIT_ERR_INVALID;

    int fd = headunit_tcp_accept_socket(port, timeout_ms, any_addr);
    if (fd < 0)
        return HEADUNIT_ERR_IO;

    int rc = headunit_connect_fd(ctx, fd, 0);
    if (rc != HEADUNIT_OK)
        close(fd);

    return rc;
}

int
headunit_detect_usb(uint16_t vid, headunit_device_info *info)
{
    if (!info)
        return HEADUNIT_ERR_INVALID;

    memset(info, 0, sizeof *info);
    libusb_context *usb = NULL;
    if (libusb_init(&usb))
        return HEADUNIT_ERR_IO;

    headunit_detected_phone found = { 0 };

    int rc = headunit_usb_detect_phone(usb, vid, &found);
    libusb_exit(usb);
    if (rc > 0) {
        info->kind = (headunit_device_kind)found.kind;
        info->vid = found.vid;
        info->pid = found.pid;
        info->already_accessory = found.already_accessory;
    }

    return rc;
}

int
headunit_connect_usb(HeadunitContext *ctx, uint16_t vid, int timeout_ms, int no_reset)
{
    if (!can_attach(ctx) || ctx->options.role != HEADUNIT_ROLE_RECEIVER || timeout_ms <= 0)
        return HEADUNIT_ERR_INVALID;
    if (libusb_init(&ctx->usb))
        return HEADUNIT_ERR_IO;

    aoap_opts opts = {
        .vid_filter = vid,
        .switch_timeout_ms = timeout_ms,
        .no_reset = no_reset
    };

    int rc = aoap_open(ctx->usb, &AOAP_ANDROID_AUTO_IDS, &opts, &ctx->transport);
    if (rc != HEADUNIT_OK) {
        libusb_exit(ctx->usb);
        ctx->usb = NULL;
    }

    return rc;
}

void
headunit_set_state(HeadunitContext *ctx, headunit_state state)
{
    atomic_store(&ctx->state, state);
    if (ctx->callbacks.state)
        ctx->callbacks.state(ctx->callbacks.userdata, state);
}

headunit_state
headunit_get_state(const HeadunitContext *ctx)
{
    return ctx ? atomic_load(&ctx->state) : HEADUNIT_STATE_FAILED;
}

int
headunit_run(HeadunitContext *ctx)
{
    if (!ctx || !ctx->transport || atomic_exchange(&ctx->started, 1))
        return HEADUNIT_ERR_STATE;

    if (atomic_load(&ctx->stop)) {
        headunit_set_state(ctx, HEADUNIT_STATE_CLOSED);
        return HEADUNIT_OK;
    }

    headunit_set_state(ctx, HEADUNIT_STATE_CONNECTING);
    aa_tls_opts opts = {
        .cert_path = ctx->options.cert_path,
        .key_path = ctx->options.key_path,
        .ca_path = ctx->options.ca_path,
        .insecure_accept_any_cert = ctx->options.insecure_accept_any_cert,
        .is_server = ctx->options.role == HEADUNIT_ROLE_PHONE
    };

    aa_tls *tls = aa_tls_new(&opts);
    int rc = !tls ? HEADUNIT_ERR_PROTO : opts.is_server ? aa_phone_run(ctx, tls) : aa_receiver_run(ctx, tls);
    aa_tls_free(tls);

    ctx->transport->ops->close(ctx->transport);
    ctx->transport->ops->destroy(ctx->transport);
    ctx->transport = NULL;
    headunit_set_state(ctx, rc == HEADUNIT_OK ? HEADUNIT_STATE_CLOSED : HEADUNIT_STATE_FAILED);
    return rc;
}

void
headunit_stop(HeadunitContext *ctx)
{
    if (ctx)
        atomic_store(&ctx->stop, 1);
}

void
headunit_cleanup(HeadunitContext *ctx)
{
    if (!ctx)
        return;

    if (ctx->transport) {
        ctx->transport->ops->close(ctx->transport);
        ctx->transport->ops->destroy(ctx->transport);
    }

    if (ctx->usb)
        libusb_exit(ctx->usb);

    free_queue(&ctx->video);
    free_queue(&ctx->audio);
    free_queue(&ctx->guidance);
    free_queue(&ctx->commands);
    pthread_mutex_destroy(&ctx->mutex);
    free((void *)ctx->options.cert_path);
    free((void *)ctx->options.key_path);
    free((void *)ctx->options.ca_path);
    free((void *)ctx->options.name);
    free((void *)ctx->options.bluetooth_address);
    free(ctx);
}

static int
submit_media(HeadunitContext *ctx, const uint8_t *data, size_t len, int video)
{
    if (!is_valid_media(ctx, data, len, video))
        return HEADUNIT_ERR_INVALID;
    if (!is_active_session(ctx))
        return HEADUNIT_ERR_STATE;
    if (!atomic_load(video ? &ctx->video_ready : &ctx->audio_ready))
        return HEADUNIT_ERR_AGAIN;

    int idr_with_config = video && headunit_h264_has_idr_with_config(data, len);

    headunit_queue *q = video ? &ctx->video : &ctx->audio;
    pthread_mutex_lock(&ctx->mutex);
    if (is_media_queue_full(q, video) || needs_video_config(ctx, video, idr_with_config)) {
        pthread_mutex_unlock(&ctx->mutex);
        return HEADUNIT_ERR_AGAIN;
    }

    headunit_packet *p = malloc(sizeof *p);
    if (!p || !(p->data = malloc(len))) {
        free(p);
        pthread_mutex_unlock(&ctx->mutex);
        return HEADUNIT_ERR_NOMEM;
    }

    memcpy(p->data, data, len);
    p->len = len;
    q->items[q->head++ % HEADUNIT_QUEUE_CAP] = p;
    if (video)
        ctx->need_idr = 0;
    pthread_mutex_unlock(&ctx->mutex);

    return HEADUNIT_OK;
}

int
headunit_send_video(HeadunitContext *ctx, const uint8_t *data, size_t len)
{
    return submit_media(ctx, data, len, 1);
}

int
headunit_send_audio(HeadunitContext *ctx, const uint8_t *data, size_t len)
{
    return submit_media(ctx, data, len, 0);
}

headunit_packet *
headunit_pop_media(HeadunitContext *ctx, int video)
{
    headunit_queue *q = video ? &ctx->video : &ctx->audio;
    pthread_mutex_lock(&ctx->mutex);
    headunit_packet *p = q->head != q->tail ? q->items[q->tail++ % HEADUNIT_QUEUE_CAP] : NULL;
    pthread_mutex_unlock(&ctx->mutex);
    return p;
}

void
headunit_reset_video(HeadunitContext *ctx)
{
    pthread_mutex_lock(&ctx->mutex);
    free_queue(&ctx->video);
    ctx->need_idr = 1;
    pthread_mutex_unlock(&ctx->mutex);
}

static int
submit_input(HeadunitContext *ctx, const headunit_input_event *ev)
{
    if (!ctx || ctx->options.role != HEADUNIT_ROLE_RECEIVER)
        return HEADUNIT_ERR_INVALID;
    if (!is_active_session(ctx))
        return HEADUNIT_ERR_STATE;

    pthread_mutex_lock(&ctx->mutex);
    if (ctx->input_head - ctx->input_tail >= HEADUNIT_INPUT_CAP) {
        pthread_mutex_unlock(&ctx->mutex);
        return HEADUNIT_ERR_AGAIN;
    }

    ctx->input[ctx->input_head++ % HEADUNIT_INPUT_CAP] = *ev;
    pthread_mutex_unlock(&ctx->mutex);
    return HEADUNIT_OK;
}

int
headunit_send_touch(HeadunitContext *ctx, const headunit_touch_event *event)
{
    if (!event || (unsigned)event->action > HEADUNIT_TOUCH_UP)
        return HEADUNIT_ERR_INVALID;

    headunit_input_event ev = {
        .touch = *event
    };

    return submit_input(ctx, &ev);
}

int
headunit_send_key(HeadunitContext *ctx, const headunit_key_event *event)
{
    if (!event)
        return HEADUNIT_ERR_INVALID;

    headunit_input_event ev = {
        .is_key = 1,
        .key = *event
    };

    return submit_input(ctx, &ev);
}

int
headunit_pop_input(HeadunitContext *ctx, headunit_input_event *event)
{
    pthread_mutex_lock(&ctx->mutex);
    int found = ctx->input_head != ctx->input_tail;
    if (found)
        *event = ctx->input[ctx->input_tail++ % HEADUNIT_INPUT_CAP];
    pthread_mutex_unlock(&ctx->mutex);
    return found;
}

int
headunit_queue_service(HeadunitContext *ctx, headunit_service service, uint16_t id,
                       const uint8_t *data, size_t len)
{
    if (!ctx || (unsigned)service >= HEADUNIT_SERVICE_COUNT || len > HEADUNIT_MAX_MESSAGE ||
        (len && !data) || ctx->options.role != HEADUNIT_ROLE_PHONE)
        return HEADUNIT_ERR_INVALID;
    if (!is_active_session(ctx) || !(atomic_load(&ctx->services) & (1u << service)))
        return HEADUNIT_ERR_STATE;

    pthread_mutex_lock(&ctx->mutex);
    headunit_queue *q = &ctx->commands;
    if (is_media_queue_full(q, 0)) {
        pthread_mutex_unlock(&ctx->mutex);
        return HEADUNIT_ERR_AGAIN;
    }

    headunit_packet *p = calloc(1, sizeof *p);
    if (!p || !(p->data = malloc(len ? len : 1))) {
        free(p);
        pthread_mutex_unlock(&ctx->mutex);
        return HEADUNIT_ERR_NOMEM;
    }

    if (len)
        memcpy(p->data, data, len);

    p->len = len;
    p->id = id;
    p->service = service;
    q->items[q->head++ % HEADUNIT_QUEUE_CAP] = p;
    pthread_mutex_unlock(&ctx->mutex);
    return HEADUNIT_OK;
}

headunit_packet *
headunit_pop_command(HeadunitContext *ctx)
{
    pthread_mutex_lock(&ctx->mutex);
    headunit_queue *q = &ctx->commands;
    headunit_packet *p = q->head != q->tail ? q->items[q->tail++ % HEADUNIT_QUEUE_CAP] : NULL;
    pthread_mutex_unlock(&ctx->mutex);
    return p;
}


int
headunit_send_audio_kind(HeadunitContext *ctx, headunit_audio_kind kind,
                         const uint8_t *data, size_t len)
{
    if (kind == HEADUNIT_AUDIO_MEDIA)
        return headunit_send_audio(ctx, data, len);

    if (!ctx || kind != HEADUNIT_AUDIO_SPEECH || !data || !len || len > 65536 ||
        len % 2 || ctx->options.role != HEADUNIT_ROLE_PHONE || !ctx->options.enable_guidance)
        return HEADUNIT_ERR_INVALID;

    if (!is_active_session(ctx) || !atomic_load(&ctx->guidance_ready))
        return HEADUNIT_ERR_AGAIN;

    pthread_mutex_lock(&ctx->mutex);
    headunit_queue *q = &ctx->guidance;
    if (is_media_queue_full(q, 0)) {
        pthread_mutex_unlock(&ctx->mutex);
        return HEADUNIT_ERR_AGAIN;
    }

    headunit_packet *p = malloc(sizeof *p);
    if (!p || !(p->data = malloc(len))) {
        free(p);
        pthread_mutex_unlock(&ctx->mutex);
        return HEADUNIT_ERR_NOMEM;
    }

    memcpy(p->data, data, len);
    p->len = len;
    q->items[q->head++ % HEADUNIT_QUEUE_CAP] = p;
    pthread_mutex_unlock(&ctx->mutex);

    return HEADUNIT_OK;
}

headunit_packet *
headunit_pop_guidance(HeadunitContext *ctx)
{
    pthread_mutex_lock(&ctx->mutex);
    headunit_queue *q = &ctx->guidance;
    headunit_packet *p = q->head != q->tail ? q->items[q->tail++ % HEADUNIT_QUEUE_CAP] : NULL;
    pthread_mutex_unlock(&ctx->mutex);
    return p;
}

void
headunit_reset_audio(HeadunitContext *ctx, headunit_audio_kind kind)
{
    pthread_mutex_lock(&ctx->mutex);
    free_queue(kind == HEADUNIT_AUDIO_SPEECH ? &ctx->guidance : &ctx->audio);
    pthread_mutex_unlock(&ctx->mutex);
}


int
headunit_set_screen_adjust(HeadunitContext *ctx, const headunit_screen_adjust *adjust)
{
    if (!ctx || ctx->options.role != HEADUNIT_ROLE_PHONE ||
        (adjust && (unsigned)adjust->touch_source > HEADUNIT_TOUCH_SOURCE_FRAME))
        return HEADUNIT_ERR_INVALID;

    pthread_mutex_lock(&ctx->mutex);
    ctx->screen_adjust = adjust ? *adjust : (headunit_screen_adjust){ 0 };
    atomic_store(&ctx->screen_changed, 1);
    pthread_mutex_unlock(&ctx->mutex);
    return HEADUNIT_OK;
}
