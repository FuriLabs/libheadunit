/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#include "private/headunit_internal.h"
#include "aa_control.pb-c.h"

#include <glib.h>

static int
queue_pb(HeadunitContext *ctx, headunit_service service, uint16_t id, const ProtobufCMessage *message)
{
    size_t len = protobuf_c_message_get_packed_size(message);
    if (len > HEADUNIT_MAX_MESSAGE)
        return HEADUNIT_ERR_INVALID;

    uint8_t *body = malloc(len ? len : 1);
    if (!body)
        return HEADUNIT_ERR_NOMEM;

    protobuf_c_message_pack(message, body);
    int rc = headunit_queue_service(ctx, service, id, body, len);
    free(body);
    return rc;
}

int
headunit_bluetooth_authenticate(HeadunitContext *ctx, int match)
{
    Aa__BluetoothAuthenticationResult result = AA__BLUETOOTH_AUTHENTICATION_RESULT__INIT;
    result.has_status = 1;
    result.status = match ? 0 : -15;
    return queue_pb(ctx, HEADUNIT_SERVICE_BLUETOOTH, 0x8004, &result.base);
}

int
headunit_update_playback(HeadunitContext *ctx, const headunit_playback_status *status)
{
    if (!status)
        return HEADUNIT_ERR_INVALID;

    Aa__MediaPlaybackStatus msg = AA__MEDIA_PLAYBACK_STATUS__INIT;
    msg.has_state = msg.has_playback_seconds = 1;
    msg.state = status->state;
    msg.media_source = (char *)status->source;
    msg.playback_seconds = status->position_seconds;
    msg.has_shuffle = msg.has_repeat = msg.has_repeat_one = 1;
    msg.shuffle = !!status->shuffle;
    msg.repeat = !!status->repeat;
    msg.repeat_one = !!status->repeat_one;
    return queue_pb(ctx, HEADUNIT_SERVICE_MEDIA_PLAYBACK, 0x8001, &msg.base);
}

int
headunit_update_metadata(HeadunitContext *ctx, const headunit_playback_metadata *metadata)
{
    if (!metadata || (metadata->art_len && !metadata->art) || metadata->art_len > 1024 * 1024)
        return HEADUNIT_ERR_INVALID;

    Aa__MediaPlaybackMetadata msg = AA__MEDIA_PLAYBACK_METADATA__INIT;
    msg.song = (char *)metadata->title;
    msg.artist = (char *)metadata->artist;
    msg.album = (char *)metadata->album;
    msg.playlist = (char *)metadata->playlist;
    msg.has_duration_seconds = 1;
    msg.duration_seconds = metadata->duration_seconds;
    msg.has_album_art = !!metadata->art_len;
    msg.album_art.data = (uint8_t *)metadata->art;
    msg.album_art.len = metadata->art_len;
    return queue_pb(ctx, HEADUNIT_SERVICE_MEDIA_PLAYBACK, 0x8003, &msg.base);
}

int
headunit_update_calls(HeadunitContext *ctx, const headunit_call *calls, size_t count, int signal_strength)
{
    if (count > 32 || (count && !calls))
        return HEADUNIT_ERR_INVALID;

    Aa__PhoneStatus msg = AA__PHONE_STATUS__INIT;
    Aa__PhoneCall entries[32], *ptrs[32];

    for (size_t i = 0; i < count; i++) {
        if (calls[i].thumbnail_len && !calls[i].thumbnail)
            return HEADUNIT_ERR_INVALID;

        aa__phone_call__init(&entries[i]);
        entries[i].has_state = entries[i].has_duration_seconds = 1;
        entries[i].state = calls[i].state;
        entries[i].duration_seconds = calls[i].duration_seconds;
        entries[i].number = (char *)calls[i].number;
        entries[i].caller_id = (char *)calls[i].name;
        entries[i].number_type = (char *)calls[i].number_type;
        entries[i].has_thumbnail = !!calls[i].thumbnail_len;
        entries[i].thumbnail.data = (uint8_t *)calls[i].thumbnail;
        entries[i].thumbnail.len = calls[i].thumbnail_len;
        ptrs[i] = &entries[i];
    }

    msg.n_calls = count;
    msg.calls = ptrs;
    msg.has_signal_strength = signal_strength >= 0;
    msg.signal_strength = signal_strength;
    return queue_pb(ctx, HEADUNIT_SERVICE_PHONE_STATUS, 0x8001, &msg.base);
}

int
headunit_set_microphone(HeadunitContext *ctx, int open)
{
    Aa__MicrophoneRequest msg = AA__MICROPHONE_REQUEST__INIT;
    msg.has_open = msg.has_anc = msg.has_ec = msg.has_max_unacked = 1;
    msg.open = !!open;
    msg.max_unacked = 2;
    return queue_pb(ctx, HEADUNIT_SERVICE_MICROPHONE, 0x8005, &msg.base);
}
