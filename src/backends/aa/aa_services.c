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

static int
modern_navigation(HeadunitContext *ctx)
{
    return ctx && atomic_load(&ctx->protocol_version) >= 0x00010006;
}

int
headunit_set_navigation_status(HeadunitContext *ctx, int status)
{
    if (status < 0 || status > 3)
        return HEADUNIT_ERR_INVALID;

    if (status == 3 && !modern_navigation(ctx))
        status = 1;

    if (status == 2 && modern_navigation(ctx)) {
        Aa__NavigationState state = AA__NAVIGATION_STATE__INIT;
        Aa__NavigationCurrentPosition position = AA__NAVIGATION_CURRENT_POSITION__INIT;
        int rc = queue_pb(ctx, HEADUNIT_SERVICE_NAVIGATION, 0x8006, &state.base);
        if (rc != HEADUNIT_OK)
            return rc;

        rc = queue_pb(ctx, HEADUNIT_SERVICE_NAVIGATION, 0x8007, &position.base);
        if (rc != HEADUNIT_OK)
            return rc;
    }

    Aa__NavigationStatus msg = AA__NAVIGATION_STATUS__INIT;
    msg.has_status = 1;
    msg.status = status;
    return queue_pb(ctx, HEADUNIT_SERVICE_NAVIGATION, 0x8003, &msg.base);
}

static int
send_legacy_navigation(HeadunitContext *ctx, const headunit_navigation_update *update)
{
    Aa__NavigationNextTurn turn = AA__NAVIGATION_NEXT_TURN__INIT;
    Aa__NavigationNextTurnDistance distance = AA__NAVIGATION_NEXT_TURN_DISTANCE__INIT;
    if (update->n_steps) {
        turn.road = (char *)update->steps[0].road;
        turn.has_turn_number = turn.has_turn_angle = 1;
        turn.turn_number = update->steps[0].roundabout_exit;
        turn.turn_angle = update->steps[0].angle;
    }

    turn.has_turn_side = turn.has_event = 1;
    turn.turn_side = update->legacy_side;
    turn.event = update->legacy_event;
    turn.has_image = !!update->legacy_image_len;
    turn.image.data = (uint8_t *)update->legacy_image;
    turn.image.len = update->legacy_image_len;

    distance.has_meters = distance.has_time_to_turn_seconds = 1;
    distance.has_display_distance_e3 = distance.has_display_unit = 1;
    distance.meters = update->next.meters;
    distance.time_to_turn_seconds = update->next.seconds;
    distance.display_distance_e3 = update->legacy_display_distance_e3;
    distance.display_unit = update->next.units;

    int rc = queue_pb(ctx, HEADUNIT_SERVICE_NAVIGATION, 0x8004, &turn.base);
    if (rc != HEADUNIT_OK)
        return rc;
    return queue_pb(ctx, HEADUNIT_SERVICE_NAVIGATION, 0x8005, &distance.base);
}

static void
set_distance(Aa__NavigationDistance *distance, const headunit_navigation_distance *value)
{
    aa__navigation_distance__init(distance);
    distance->has_meters = distance->has_display_units = 1;
    distance->meters = value->meters;
    distance->display_units = value->units;
    distance->display_value = (char *)value->display_value;
}

int
headunit_update_navigation(HeadunitContext *ctx, const headunit_navigation_update *update)
{
    if (!update || (update->n_steps && !update->steps) ||
        (update->legacy_image_len && !update->legacy_image))
        return HEADUNIT_ERR_INVALID;

    if (!modern_navigation(ctx))
        return send_legacy_navigation(ctx, update);

    Aa__NavigationState state = AA__NAVIGATION_STATE__INIT;
    Aa__NavigationStep steps[3], *step_ptrs[3];
    Aa__NavigationManeuver maneuvers[3];
    Aa__NavigationRoad roads[3];
    Aa__NavigationCue cues[3];
    char *cue_ptrs[3];
    Aa__NavigationLane lanes[3][16], *lane_ptrs[3][16];
    Aa__NavigationLaneDirection directions[3][16][16], *direction_ptrs[3][16][16];
    state.n_steps = MIN(update->n_steps, 3);
    state.steps = step_ptrs;

    for (size_t i = 0; i < state.n_steps; i++) {
        const headunit_navigation_step *step = &update->steps[i];
        aa__navigation_step__init(&steps[i]);
        aa__navigation_maneuver__init(&maneuvers[i]);
        aa__navigation_road__init(&roads[i]);
        aa__navigation_cue__init(&cues[i]);

        maneuvers[i].has_type = maneuvers[i].has_roundabout_exit_number = maneuvers[i].has_angle = 1;
        maneuvers[i].type = step->maneuver;
        maneuvers[i].roundabout_exit_number = step->roundabout_exit;
        maneuvers[i].angle = step->angle;

        roads[i].name = (char *)step->road;
        steps[i].maneuver = &maneuvers[i];
        steps[i].road = &roads[i];
        if (step->cue) {
            cue_ptrs[i] = (char *)step->cue;
            cues[i].n_alternate_text = 1;
            cues[i].alternate_text = &cue_ptrs[i];
            steps[i].cue = &cues[i];
        }

        if (step->n_lanes && !step->lanes)
            return HEADUNIT_ERR_INVALID;

        steps[i].n_lanes = MIN(step->n_lanes, 16);
        steps[i].lanes = lane_ptrs[i];
        for (size_t j = 0; j < steps[i].n_lanes; j++) {
            const headunit_navigation_lane *lane = &step->lanes[j];
            if (lane->n_directions && !lane->directions)
                return HEADUNIT_ERR_INVALID;

            aa__navigation_lane__init(&lanes[i][j]);
            lanes[i][j].n_directions = MIN(lane->n_directions, 16);
            lanes[i][j].directions = direction_ptrs[i][j];
            for (size_t k = 0; k < lanes[i][j].n_directions; k++) {
                Aa__NavigationLaneDirection *direction = &directions[i][j][k];
                aa__navigation_lane_direction__init(direction);
                direction->has_shape = direction->has_highlighted = 1;
                direction->shape = lane->directions[k].shape;
                direction->highlighted = !!lane->directions[k].highlighted;
                direction_ptrs[i][j][k] = direction;
            }

            lane_ptrs[i][j] = &lanes[i][j];
        }
        step_ptrs[i] = &steps[i];
    }

    Aa__NavigationDestination destination = AA__NAVIGATION_DESTINATION__INIT;
    Aa__NavigationDestination *destinations[] = { &destination };
    if (update->destination) {
        destination.address = (char *)update->destination;
        state.n_destinations = 1;
        state.destinations = destinations;
    }

    int rc = queue_pb(ctx, HEADUNIT_SERVICE_NAVIGATION, 0x8006, &state.base);
    if (rc != HEADUNIT_OK)
        return rc;

    Aa__NavigationDistance next, remaining;
    set_distance(&next, &update->next);
    set_distance(&remaining, &update->remaining);

    Aa__NavigationStepDistance step_distance = AA__NAVIGATION_STEP_DISTANCE__INIT;
    step_distance.distance = &next;
    step_distance.has_time_to_step_seconds = 1;
    step_distance.time_to_step_seconds = update->next.seconds;

    Aa__NavigationDestinationDistance destination_distance = AA__NAVIGATION_DESTINATION_DISTANCE__INIT;
    destination_distance.distance = &remaining;
    destination_distance.has_time_to_arrival_seconds = 1;
    destination_distance.time_to_arrival_seconds = update->remaining.seconds;
    Aa__NavigationDestinationDistance *distances[] = { &destination_distance };

    Aa__NavigationRoad road = AA__NAVIGATION_ROAD__INIT;
    road.name = (char *)update->current_road;

    Aa__NavigationCurrentPosition position = AA__NAVIGATION_CURRENT_POSITION__INIT;
    position.step_distance = &step_distance;
    position.n_destination_distances = 1;
    position.destination_distances = distances;
    position.current_road = &road;

    return queue_pb(ctx, HEADUNIT_SERVICE_NAVIGATION, 0x8007, &position.base);
}

static void
set_energy(Aa__EnergyAtDistance *dst, const headunit_energy_forecast *src)
{
    aa__energy_at_distance__init(dst);
    dst->has_distance_meters = dst->has_arrival_battery_energy_wh = dst->has_time_to_arrival_seconds = 1;
    dst->distance_meters = src->distance_meters;
    dst->arrival_battery_energy_wh = src->arrival_energy_wh;
    dst->time_to_arrival_seconds = src->seconds;
}

int
headunit_update_energy_forecast(HeadunitContext *ctx, const headunit_energy_forecast *next_stop,
                                const headunit_energy_forecast *empty)
{
    if (!ctx || !next_stop || !empty)
        return HEADUNIT_ERR_INVALID;
    if (atomic_load(&ctx->protocol_version) < 0x00050001)
        return HEADUNIT_ERR_STATE;

    Aa__EnergyAtDistance next, end;
    set_energy(&next, next_stop);
    set_energy(&end, empty);
    Aa__VehicleEnergyForecast forecast = AA__VEHICLE_ENERGY_FORECAST__INIT;
    forecast.energy_at_next_stop = &next;
    forecast.distance_to_empty = &end;
    Aa__NavigationEnergyForecast msg = AA__NAVIGATION_ENERGY_FORECAST__INIT;
    size_t len = aa__vehicle_energy_forecast__get_packed_size(&forecast);
    uint8_t body[128];
    if (len > sizeof body)
        return HEADUNIT_ERR_INVALID;

    aa__vehicle_energy_forecast__pack(&forecast, body);
    msg.has_forecast = 1;
    msg.forecast.data = body;
    msg.forecast.len = len;
    return queue_pb(ctx, HEADUNIT_SERVICE_NAVIGATION, 0x8008, &msg.base);
}
