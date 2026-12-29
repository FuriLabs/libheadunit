/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#include "private/headunit_internal.h"
#include "private/headunit_transport_fd.h"

#include "headunit.h"

#include "aa/aoap.h"
#include "aa/aa_frame.h"
#include "aa/aa_utils.h"
#include "aa/aa_tls.h"
#include "aa_control.pb-c.h"

#include <glib.h>

/* Channels advertised by the receiver. */
#define CH_INPUT 1
#define CH_SENSOR 2
#define CH_VIDEO 3
#define CH_MEDIA_AUDIO 4
#define CH_SPEECH_AUDIO 5
#define CH_SYSTEM_AUDIO 6
#define CH_MIC 7

typedef enum {
    S_VERSION,
    S_HANDSHAKE,
    S_RUN,
    S_FAILED
} sess_state;

typedef struct {
    HeadunitContext *ctx;
    headunit_transport *t;
    aa_tls *tls;
    sess_state st;
    int done;   /* shutdown exchanged, stop the loop */
    unsigned frag_logged;
    aa_reassembly reasm[16];
    int32_t av_session[16];
    unsigned long media_count[16];
    int push_focus;        /* send an unrequested video focus if the phone never asks */
    time_t video_setup_at; /* when the video channel was set up, 0 if not yet */
    int focus_seen;        /* the phone sent a video focus request */
    int focus_pushed;      /* we already sent the unrequested indication */
} receiver_session;

static const uint8_t auth_complete[] = { 0x08, 0x00 }; /* AuthCompleteIndication status=0 */

static const uint8_t version_request[] = { 0, 1, 0, 1, 0, 1 };

static const struct {
    uint32_t rate;
    uint8_t channels;
} g_audio[HEADUNIT_AUDIO_KIND_COUNT] = {
    [HEADUNIT_AUDIO_MEDIA] = {
        .rate = 48000,
        .channels = 2
    },
    [HEADUNIT_AUDIO_SPEECH] = {
        .rate = 16000,
        .channels = 1
    },
    [HEADUNIT_AUDIO_SYSTEM] = {
        .rate = 16000,
        .channels = 1
    },
};

static int
get_audio_config(headunit_audio_kind kind, headunit_audio_config *cfg)
{
    if ((unsigned)kind >= HEADUNIT_AUDIO_KIND_COUNT)
        return -1;
    cfg->codec = HEADUNIT_AUDIO_PCM_S16;
    cfg->sample_rate = g_audio[kind].rate;
    cfg->channels = g_audio[kind].channels;
    return 0;
}

static void
get_video_size(unsigned height, int *w, int *h)
{
    *h = (int)height;
    *w = height == 480 ? 800 : height == 1080 ? 1920 : 1280;
}

static void
init_audio(Aa__AvChannel *av,
           Aa__AudioConfig *cfg,
           Aa__AudioConfig **cfgs,
           Aa__AudioType type,
           uint32_t rate,
           uint32_t channels)
{
    aa__audio_config__init(cfg);
    cfg->has_sample_rate = 1;
    cfg->has_bit_depth = 1;
    cfg->has_channel_count = 1;
    cfg->sample_rate = rate;
    cfg->bit_depth = 16;
    cfg->channel_count = channels;
    cfgs[0] = cfg;

    aa__av_channel__init(av);
    av->has_stream_type = 1;
    av->stream_type = AA__STREAM_TYPE__STREAM_AUDIO;
    av->has_audio_type = 1;
    av->audio_type = type;
    av->n_audio_configs = 1;
    av->audio_configs = cfgs;
}

static uint8_t *
build_discovery_response(const headunit_options *opts, size_t *len)
{
    int w, h;
    get_video_size(opts->video_height, &w, &h);
    int res = h == 480    ? AA__VIDEO_RESOLUTION__RES_480P
              : h == 1080 ? AA__VIDEO_RESOLUTION__RES_1080P
                          : AA__VIDEO_RESOLUTION__RES_720P;
    /* driving status and night mode. */
    Aa__Sensor sensor_driving = AA__SENSOR__INIT;
    Aa__Sensor sensor_night = AA__SENSOR__INIT;
    sensor_driving.type = AA__SENSOR_TYPE__SENSOR_DRIVING_STATUS;
    sensor_night.type = AA__SENSOR_TYPE__SENSOR_NIGHT_DATA;
    Aa__Sensor *sensors[] = { &sensor_driving, &sensor_night };

    Aa__SensorChannel sensor_ch = AA__SENSOR_CHANNEL__INIT;
    sensor_ch.n_sensors = 2;
    sensor_ch.sensors = sensors;

    /* 720p30 */
    Aa__VideoConfig vcfg = AA__VIDEO_CONFIG__INIT;
    vcfg.has_resolution = 1;
    vcfg.has_frame_rate = 1;
    vcfg.has_dpi = 1;
    vcfg.has_margin_width = 1;
    vcfg.has_margin_height = 1;
    vcfg.resolution = res;
    vcfg.dpi = (uint32_t)(160 * h / 720); /* scales so UI size stays similar */
    vcfg.frame_rate = AA__VIDEO_FPS__FPS_30;
    vcfg.margin_width = 0;
    vcfg.margin_height = 0;
    Aa__VideoConfig *vcfgs[] = { &vcfg };

    Aa__AvChannel av_ch = AA__AV_CHANNEL__INIT;
    av_ch.has_stream_type = 1;
    av_ch.stream_type = AA__STREAM_TYPE__STREAM_VIDEO;
    av_ch.n_video_configs = 1;
    av_ch.video_configs = vcfgs;

    /* media 48k stereo, speech and system 16k mono. */
    Aa__AvChannel media_av, speech_av, system_av;
    Aa__AudioConfig media_cfg, speech_cfg, system_cfg;
    Aa__AudioConfig *media_cfgs[1], *speech_cfgs[1], *system_cfgs[1];

    init_audio(&media_av,
               &media_cfg,
               media_cfgs,
               AA__AUDIO_TYPE__AUDIO_MEDIA,
               g_audio[HEADUNIT_AUDIO_MEDIA].rate,
               g_audio[HEADUNIT_AUDIO_MEDIA].channels);
    init_audio(&speech_av,
               &speech_cfg,
               speech_cfgs,
               AA__AUDIO_TYPE__AUDIO_SPEECH,
               g_audio[HEADUNIT_AUDIO_SPEECH].rate,
               g_audio[HEADUNIT_AUDIO_SPEECH].channels);
    init_audio(&system_av,
               &system_cfg,
               system_cfgs,
               AA__AUDIO_TYPE__AUDIO_SYSTEM,
               g_audio[HEADUNIT_AUDIO_SYSTEM].rate,
               g_audio[HEADUNIT_AUDIO_SYSTEM].channels);

    /* touchscreen 1280x720 plus a few Android keycodes. */
    Aa__TouchConfig touch = AA__TOUCH_CONFIG__INIT;
    touch.width = (uint32_t)w;
    touch.height = (uint32_t)h;
    uint32_t keycodes[] = { 3, 4, 19, 20, 21, 22, 23, 66 }; /* home back dpad enter */

    Aa__InputChannel input_ch = AA__INPUT_CHANNEL__INIT;
    input_ch.n_supported_keycodes = sizeof keycodes / sizeof keycodes[0];
    input_ch.supported_keycodes = keycodes;
    input_ch.touch_screen_config = &touch;

    /* Descriptors. */
    Aa__ChannelDescriptor d_input = AA__CHANNEL_DESCRIPTOR__INIT;
    Aa__ChannelDescriptor d_sensor = AA__CHANNEL_DESCRIPTOR__INIT;
    Aa__ChannelDescriptor d_video = AA__CHANNEL_DESCRIPTOR__INIT;
    Aa__ChannelDescriptor d_media = AA__CHANNEL_DESCRIPTOR__INIT;
    Aa__ChannelDescriptor d_speech = AA__CHANNEL_DESCRIPTOR__INIT;
    Aa__ChannelDescriptor d_system = AA__CHANNEL_DESCRIPTOR__INIT;
    d_input.channel_id = CH_INPUT;
    d_input.input_channel = &input_ch;
    d_sensor.channel_id = CH_SENSOR;
    d_sensor.sensor_channel = &sensor_ch;
    d_video.channel_id = CH_VIDEO;
    d_video.av_channel = &av_ch;
    d_media.channel_id = CH_MEDIA_AUDIO;
    d_media.av_channel = &media_av;
    d_speech.channel_id = CH_SPEECH_AUDIO;
    d_speech.av_channel = &speech_av;
    d_system.channel_id = CH_SYSTEM_AUDIO;
    d_system.av_channel = &system_av;
    Aa__ChannelDescriptor *descs[] = { &d_input, &d_sensor, &d_video, &d_media, &d_speech, &d_system };

    Aa__ServiceDiscoveryResponse resp = AA__SERVICE_DISCOVERY_RESPONSE__INIT;
    resp.n_channels = sizeof descs / sizeof descs[0];
    resp.channels = descs;
    resp.head_unit_name = (char *)opts->name;
    resp.car_model = "Universal";
    resp.car_year = "2026";
    resp.car_serial = "0001";
    resp.has_driver_position = 1;
    resp.has_can_play_native_media_during_vr = 1;
    resp.driver_position = 1;
    resp.headunit_manufacturer = "Generic";
    resp.headunit_model = "libheadunit";
    resp.sw_build = "1";
    resp.sw_version = "0.1";
    resp.can_play_native_media_during_vr = 0;

    size_t n = aa__service_discovery_response__get_packed_size(&resp);
    uint8_t *body = malloc(n);
    if (!body)
        return NULL;
    aa__service_discovery_response__pack(&resp, body);
    *len = n;
    return body;
}

static int
is_media_message(uint8_t channel, uint16_t id)
{
    return channel >= CH_VIDEO && channel <= CH_SYSTEM_AUDIO &&
           (id == MSG_AV_MEDIA_TS || id == MSG_AV_MEDIA);
}

static int
should_push_video_focus(const receiver_session *s)
{
    return s->push_focus && s->video_setup_at && !s->focus_seen && !s->focus_pushed;
}

static int
is_session_finished(const receiver_session *s)
{
    return s->st == S_FAILED || s->done;
}

static void
fail(receiver_session *s, const char *why)
{
    g_warning("%s", why);
    s->st = S_FAILED;
}

/* Pack a protobuf-c message and send it encrypted. */
static int
send_pb(receiver_session *s, uint8_t channel, uint8_t flags, uint16_t id, const ProtobufCMessage *m)
{
    return aa_send_protobuf(s->t, s->tls, channel, flags, id, m, AA_SEND_SINGLE);
}

static void
handle_service_discovery_request(receiver_session *s, uint8_t flags, const uint8_t *body, size_t len)
{
    Aa__ServiceDiscoveryRequest *rq = aa__service_discovery_request__unpack(NULL, len, body);
    if (!rq) {
        fail(s, "could not parse ServiceDiscoveryRequest");
        return;
    }

    g_debug("Phone: label=\"%s\" device=\"%s\"",
            rq->label_text ? rq->label_text : "",
            rq->device_name ? rq->device_name : "");
    aa__service_discovery_request__free_unpacked(rq, NULL);

    size_t blen = 0;
    uint8_t *resp = build_discovery_response(&s->ctx->options, &blen);
    if (!resp || aa_send_single_message(s->t, s->tls, CH_CONTROL, flags, MSG_SERVICE_DISCOVERY_RESP, resp, blen, 1) != 0)
        fail(s, "could not send ServiceDiscoveryResponse");
    free(resp);
}

static void
handle_channel_open(receiver_session *s, uint8_t channel, uint8_t flags, const uint8_t *body, size_t len)
{
    Aa__ChannelOpenRequest *rq = aa__channel_open_request__unpack(NULL, len, body);
    if (rq) {
        g_debug("   channel open request: priority=%d channel_id=%d (frame ch=%u)",
                rq->has_priority ? rq->priority : -1,
                rq->has_channel_id ? rq->channel_id : -1,
                channel);
        aa__channel_open_request__free_unpacked(rq, NULL);
    } else {
        g_debug("   channel open request (unparsed) on ch=%u", channel);
    }

    Aa__ChannelOpenResponse resp = AA__CHANNEL_OPEN_RESPONSE__INIT;
    resp.status = 0;
    if (send_pb(s, channel, flags, MSG_CHANNEL_OPEN_RESPONSE, &resp.base) != 0)
        fail(s, "could not send ChannelOpenResponse");
}

static void
handle_ping(receiver_session *s, uint8_t channel, uint8_t flags, const uint8_t *body, size_t len)
{
    Aa__PingRequest *rq = aa__ping_request__unpack(NULL, len, body);
    Aa__PingResponse resp = AA__PING_RESPONSE__INIT;

    resp.timestamp = (rq && rq->has_timestamp) ? rq->timestamp : 0;
    if (rq && rq->has_data) {
        resp.has_data = 1;
        resp.data = rq->data;
    }

    if (send_pb(s, channel, flags, MSG_PING_RESPONSE, &resp.base) != 0)
        fail(s, "could not send PingResponse");
    if (rq)
        aa__ping_request__free_unpacked(rq, NULL);
}

static void
handle_audio_focus(receiver_session *s, uint8_t flags, const uint8_t *body, size_t len)
{
    Aa__AudioFocusRequest *rq = aa__audio_focus_request__unpack(NULL, len, body);
    int type = (rq && rq->has_focus_type) ? rq->focus_type : 0;
    if (rq)
        aa__audio_focus_request__free_unpacked(rq, NULL);

    Aa__AudioFocusResponse resp = AA__AUDIO_FOCUS_RESPONSE__INIT;
    resp.focus_state = (type == 4) ? 3 : 1; /* release -> loss, otherwise gain */
    g_debug("   audio focus request type=%d -> state %d", type, resp.focus_state);
    if (send_pb(s, CH_CONTROL, flags, MSG_AUDIO_FOCUS_RESPONSE, &resp.base) != 0)
        fail(s, "could not send AudioFocusResponse");
}

static void
handle_nav_focus(receiver_session *s, uint8_t flags, const uint8_t *body, size_t len)
{
    Aa__NavigationFocusRequest *rq = aa__navigation_focus_request__unpack(NULL, len, body);
    int type = (rq && rq->has_focus_type) ? (int)rq->focus_type : -1;
    if (rq)
        aa__navigation_focus_request__free_unpacked(rq, NULL);

    Aa__NavigationFocusResponse resp = AA__NAVIGATION_FOCUS_RESPONSE__INIT;
    resp.focus_type = 2;
    g_debug("   navigation focus request type=%d -> 2", type);
    if (send_pb(s, CH_CONTROL, flags, MSG_NAV_FOCUS_RESPONSE, &resp.base) != 0)
        fail(s, "could not send NavigationFocusResponse");
}

static void
handle_shutdown_request(receiver_session *s, uint8_t flags)
{
    g_debug("Shutdown request from phone");
    if (aa_send_shutdown_response(s->t, s->tls, flags, AA_SEND_SINGLE) != 0)
        fail(s, "could not send ShutdownResponse");
    s->done = 1;
}

static void
handle_key_binding(receiver_session *s, uint8_t flags, const uint8_t *body, size_t len)
{
    Aa__KeyBindingRequest *rq = aa__key_binding_request__unpack(NULL, len, body);
    if (rq) {
        g_debug("   key binding request: %zu keycodes", rq->n_keycodes);
        aa__key_binding_request__free_unpacked(rq, NULL);
    } else {
        g_debug("   key binding request (unparsed)");
    }

    Aa__KeyBindingResponse resp = AA__KEY_BINDING_RESPONSE__INIT;
    resp.status = 0;
    if (send_pb(s, CH_INPUT, flags, MSG_KEY_BINDING_RESPONSE, &resp.base) != 0)
        fail(s, "could not send KeyBindingResponse");
}

static void
send_sensor_event(receiver_session *s, int type)
{
    Aa__SensorEventIndication ev = AA__SENSOR_EVENT_INDICATION__INIT;
    Aa__NightMode nm = AA__NIGHT_MODE__INIT;
    Aa__DrivingStatus ds = AA__DRIVING_STATUS__INIT;
    Aa__NightMode *nms[1] = { &nm };
    Aa__DrivingStatus *dss[1] = { &ds };

    nm.is_night = !!s->ctx->options.night_mode;
    ds.status = (int32_t)s->ctx->options.driving_status;
    if (type == SENSOR_NIGHT) {
        ev.n_night_mode = 1;
        ev.night_mode = nms;
    } else if (type == SENSOR_DRIVING) {
        ev.n_driving_status = 1;
        ev.driving_status = dss;
    } else {
        return;
    }

    if (send_pb(s, CH_SENSOR, 0, MSG_SENSOR_EVENT, &ev.base) != 0)
        fail(s, "could not send SensorEventIndication");
}

static void
handle_sensor_start(receiver_session *s, uint8_t flags, const uint8_t *body, size_t len)
{
    Aa__SensorStartRequest *rq = aa__sensor_start_request__unpack(NULL, len, body);
    int type = (rq && rq->has_sensor_type) ? rq->sensor_type : -1;
    if (rq)
        aa__sensor_start_request__free_unpacked(rq, NULL);

    g_debug("   sensor start request: type=%d", type);

    Aa__SensorStartResponse resp = AA__SENSOR_START_RESPONSE__INIT;
    resp.status = 0;
    if (send_pb(s, CH_SENSOR, flags, MSG_SENSOR_START_RESPONSE, &resp.base) != 0) {
        fail(s, "could not send SensorStartResponse");
        return;
    }

    send_sensor_event(s, type);
}

/*
 * A car Android Auto already knows may restore a "start in the car's own UI"
 * focus mode and then wait for the head unit to ask for projection, like a
 * driver tapping the Android Auto icon. Tell the phone the head unit is now
 * showing its projection.
 */
static void
push_video_focus(receiver_session *s)
{
    Aa__VideoFocusIndication ind = AA__VIDEO_FOCUS_INDICATION__INIT;
    ind.focus_mode = 1;
    ind.has_unrequested = 1;
    ind.unrequested = 1;
    g_debug("no video focus request from the phone, sending an unrequested focus indication");
    s->focus_pushed = 1;
    if (send_pb(s, CH_VIDEO, 0, MSG_VIDEO_FOCUS_INDICATION, &ind.base) != 0)
        fail(s, "could not send VideoFocusIndication");
}

static int
audio_kind(uint8_t ch)
{
    switch (ch) {
    case CH_MEDIA_AUDIO:
        return HEADUNIT_AUDIO_MEDIA;
    case CH_SPEECH_AUDIO:
        return HEADUNIT_AUDIO_SPEECH;
    case CH_SYSTEM_AUDIO:
        return HEADUNIT_AUDIO_SYSTEM;
    default:
        return -1;
    }
}

static void
send_input(receiver_session *s, const headunit_input_event *ev)
{
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);

    Aa__InputReport rep = AA__INPUT_REPORT__INIT;
    rep.timestamp = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;

    Aa__TouchPointer ptr = AA__TOUCH_POINTER__INIT;
    Aa__TouchPointer *ptrs[1] = { &ptr };
    Aa__TouchEvent te = AA__TOUCH_EVENT__INIT;
    Aa__KeyInfo key = AA__KEY_INFO__INIT;
    Aa__KeyInfo *keys[1] = { &key };
    Aa__KeyReport kr = AA__KEY_REPORT__INIT;

    if (!ev->is_key) {
        ptr.x = ev->touch.x;
        ptr.y = ev->touch.y;
        ptr.pointer_id = ev->touch.pointer_id;
        te.n_pointers = 1;
        te.pointers = ptrs;
        te.has_action_index = 1;
        te.action_index = 0;
        te.action = ev->touch.action == HEADUNIT_TOUCH_DOWN ? AA__POINTER_ACTION__PTR_DOWN
                    : ev->touch.action == HEADUNIT_TOUCH_UP ? AA__POINTER_ACTION__PTR_UP
                                                            : AA__POINTER_ACTION__PTR_MOVE;
        rep.touch = &te;
    } else {
        key.keycode = ev->key.keycode;
        key.down = ev->key.down ? 1 : 0;
        key.has_metastate = 1;
        key.has_longpress = 1;
        key.metastate = ev->key.metastate;
        key.longpress = !!ev->key.longpress;
        kr.n_keys = 1;
        kr.keys = keys;
        rep.key = &kr;
    }

    if (send_pb(s, CH_INPUT, 0, MSG_INPUT_EVENT, &rep.base) != 0)
        fail(s, "could not send input event");
}

static void
drain_input(receiver_session *s)
{
    headunit_input_event ev;
    int live = (s->st == S_RUN && s->video_setup_at); /* not before the session is up */
    while (live && s->st == S_RUN && headunit_pop_input(s->ctx, &ev))
        send_input(s, &ev);
}

static void
handle_media(receiver_session *s, uint8_t ch, uint16_t id, const uint8_t *body, size_t blen)
{
    const uint8_t *data;
    size_t dlen;
    uint64_t pts;
    unsigned long n;

    if (aa_parse_media(id, body, blen, &pts, &data, &dlen) != 0)
        return;

    n = ++s->media_count[ch & 15];
    if (n <= 3 || n % 100 == 0)
        g_debug("   media ch=%u msg=0x%04x %zu bytes (#%lu)", ch, id, dlen, n);

    if (ch == CH_VIDEO) {
        if (s->ctx->callbacks.video.push &&
            s->ctx->callbacks.video.push(s->ctx->callbacks.video.ctx, data, dlen, pts) < 0) {
            fail(s, "video sink failed");
            return;
        }
    } else if (id == MSG_AV_MEDIA_TS) { /* PCM data only */
        int k = audio_kind(ch);
        if (k >= 0 && s->ctx->callbacks.audio[k].push &&
            s->ctx->callbacks.audio[k].push(s->ctx->callbacks.audio[k].ctx, data, dlen, pts) < 0) {
            fail(s, "audio sink failed");
            return;
        }
    }

    Aa__AvMediaAck ack = AA__AV_MEDIA_ACK__INIT;
    ack.session = s->av_session[ch & 15];
    ack.has_value = 1;
    ack.value = 1;
    if (send_pb(s, ch, 0, MSG_AV_MEDIA_ACK, &ack.base) != 0)
        fail(s, "could not send media ack");
}

static void
handle_av(receiver_session *s, uint8_t ch, uint8_t flags, uint16_t id, const uint8_t *body, size_t blen)
{
    switch (id) {
    case MSG_AV_SETUP_REQUEST: {
        Aa__AvSetupRequest *rq = aa__av_setup_request__unpack(NULL, blen, body);
        g_debug("   AV setup request on ch=%u: value=%d", ch, (rq && rq->has_value) ? (int)rq->value : -1);
        if (rq)
            aa__av_setup_request__free_unpacked(rq, NULL);

        uint32_t cfgs[1] = { 0 };
        Aa__AvSetupResponse resp = AA__AV_SETUP_RESPONSE__INIT;
        resp.media_status = 2;
        resp.has_max_unacked = 1;
        resp.max_unacked = (ch == CH_VIDEO) ? 1 : 4;
        resp.n_configs = 1;
        resp.configs = cfgs;
        if (send_pb(s, ch, flags, MSG_AV_SETUP_RESPONSE, &resp.base) != 0)
            fail(s, "could not send AvSetupResponse");

        if (ch == CH_VIDEO) {
            s->video_setup_at = time(NULL);
            if (s->ctx->callbacks.video.configure) {
                int vw, vh;
                get_video_size(s->ctx->options.video_height, &vw, &vh);
                headunit_video_config vc = {
                    .codec = HEADUNIT_VIDEO_H264,
                    .width = (uint16_t)vw,
                    .height = (uint16_t)vh,
                    .fps = 30
                };

                if (s->ctx->callbacks.video.configure(s->ctx->callbacks.video.ctx, &vc) < 0)
                    fail(s, "video configuration failed");
            }
        } else {
            int k = audio_kind(ch);
            if (k >= 0 && s->ctx->callbacks.audio[k].configure) {
                headunit_audio_config ac;
                get_audio_config((headunit_audio_kind)k, &ac);
                if (s->ctx->callbacks.audio[k].configure(s->ctx->callbacks.audio[k].ctx, &ac) < 0)
                    fail(s, "audio configuration failed");
            } else if (k >= 0) {
                g_debug("   no audio sink registered for ch=%u", ch);
            }
        }

        break;
    }
    case MSG_AV_START: {
        Aa__AvStartIndication *st = aa__av_start_indication__unpack(NULL, blen, body);
        if (st) {
            g_debug("   AV start on ch=%u: session=%d config=%u",
                    ch,
                    st->has_session ? st->session : -1,
                    st->has_config ? st->config : 0);
            if (st->has_session)
                s->av_session[ch & 15] = st->session;
            aa__av_start_indication__free_unpacked(st, NULL);
        } else {
            aa_hexdump("   AV start (unparsed): ", body, blen, 32);
        }
        break;
    }
    case MSG_AV_STOP:
        g_debug("   AV stop on ch=%u", ch);
        break;
    case MSG_VIDEO_FOCUS_REQUEST: {
        Aa__VideoFocusRequest *rq = aa__video_focus_request__unpack(NULL, blen, body);
        g_debug("   video focus request: mode=%d reason=%d",
                (rq && rq->has_focus_mode) ? rq->focus_mode : -1,
                (rq && rq->has_focus_reason) ? rq->focus_reason : -1);

        if (rq)
            aa__video_focus_request__free_unpacked(rq, NULL);

        s->focus_seen = 1;

        Aa__VideoFocusIndication resp = AA__VIDEO_FOCUS_INDICATION__INIT;
        resp.focus_mode = 1;
        resp.has_unrequested = 1;
        resp.unrequested = 0;
        if (send_pb(s, ch, flags, MSG_VIDEO_FOCUS_INDICATION, &resp.base) != 0)
            fail(s, "could not send VideoFocusIndication");
        break;
    }
    case MSG_AV_MEDIA_TS:
    case MSG_AV_MEDIA:
        handle_media(s, ch, id, body, blen);
        break;
    default:
        aa_hexdump("   ", body, blen, 96);
        break;
    }
}

static void
dispatch(receiver_session *s, uint8_t ch, uint8_t flags, uint16_t id, const uint8_t *body, size_t blen)
{
    if (ch == CH_CONTROL) {
        switch (id) {
        case MSG_SERVICE_DISCOVERY_REQUEST:
            handle_service_discovery_request(s, flags, body, blen);
            break;
        case MSG_PING_REQUEST:
            handle_ping(s, ch, flags, body, blen);
            break;
        case MSG_NAV_FOCUS_REQUEST:
            handle_nav_focus(s, flags, body, blen);
            break;
        case MSG_SHUTDOWN_REQUEST:
            handle_shutdown_request(s, flags);
            break;
        case MSG_SHUTDOWN_RESPONSE:
            g_debug("   shutdown response from phone");
            s->done = 1;
            break;
        case MSG_AUDIO_FOCUS_REQUEST:
            handle_audio_focus(s, flags, body, blen);
            break;
        default:
            aa_hexdump("   ", body, blen, 96);
            break;
        }
        return;
    }

    if (id == MSG_CHANNEL_OPEN_REQUEST) {
        handle_channel_open(s, ch, flags, body, blen);
        return;
    }

    switch (ch) {
    case CH_INPUT:
        if (id == MSG_KEY_BINDING_REQUEST)
            handle_key_binding(s, flags, body, blen);
        else
            aa_hexdump("   ", body, blen, 96);
        break;
    case CH_SENSOR:
        if (id == MSG_SENSOR_START_REQUEST)
            handle_sensor_start(s, flags, body, blen);
        else
            aa_hexdump("   ", body, blen, 96);
        break;
    case CH_VIDEO:
    case CH_MEDIA_AUDIO:
    case CH_SPEECH_AUDIO:
    case CH_SYSTEM_AUDIO:
        handle_av(s, ch, flags, id, body, blen);
        break;
    default:
        aa_hexdump("   ", body, blen, 96);
        break;
    }
}

static void
on_frame(const aa_frame *f, void *u)
{
    receiver_session *s = u;
    const uint8_t *p = f->payload;

    if (is_session_finished(s))
        return;

    if (s->st != S_RUN) {
        if (aa_is_first_fragment(f->flags))
            g_debug("<- ch=%u flags=0x%02x len=%zu total=%u", f->channel, f->flags, f->payload_len, f->total_size);
        else
            g_debug("<- ch=%u flags=0x%02x len=%zu", f->channel, f->flags, f->payload_len);

        if (f->channel != CH_CONTROL) {
            aa_hexdump("   (unexpected channel) ", p, f->payload_len, 32);
            return;
        }
    }

    switch (s->st) {
    case S_VERSION: {
        if (!aa_is_message(f, MSG_VERSION_RESPONSE, 8)) {
            fail(s, "expected VERSION_RESPONSE");
            return;
        }

        g_debug("   version %u.%u status=%u", aa_read_be16(p + 2), aa_read_be16(p + 4), aa_read_be16(p + 6));
        if (aa_read_be16(p + 6) != 0) {
            fail(s, "version rejected");
            return;
        }

        if (aa_start_handshake(s->t, s->tls) != 0) {
            fail(s, "could not start TLS handshake");
            return;
        }

        s->st = S_HANDSHAKE;
        break;
    }
    case S_HANDSHAKE: {
        const char *error;
        int rc = aa_process_handshake(s->t, s->tls, f, AA_SEND_SINGLE, &error);
        if (rc < 0) {
            fail(s, error);
            return;
        }

        if (rc == 1) {
            if (aa_send_single_message(s->t, s->tls, CH_CONTROL, 0, MSG_AUTH_COMPLETE, auth_complete, sizeof auth_complete, 0) != 0) {
                fail(s, "send failed");
                return;
            }

            s->st = S_RUN;
            headunit_set_state(s->ctx, HEADUNIT_STATE_ACTIVE);
        }
        break;
    }
    case S_RUN: {
        aa_message message;
        size_t plain_len;
        aa_receive_result result = aa_receive_message(s->tls, f, s->reasm, 16, &message, &plain_len);

        const char *error = aa_receive_error(result);
        if (error) {
            fail(s, error);
            return;
        }

        if (result == AA_RECEIVE_PLAIN) {
            g_debug("<- ch=%u flags=0x%02x len=%zu (plain)", f->channel, f->flags, f->payload_len);
            aa_hexdump("   plain: ", p, f->payload_len, 64);
            break;
        }

        aa_reassembly *r = &s->reasm[f->channel];
        if (result == AA_RECEIVE_INCOMPLETE) { /* more fragments to come */
            if (s->frag_logged < 12) {
                s->frag_logged++;
                g_debug("<- ch=%u flags=0x%02x len=%zu fragment: decrypted %zu, so far %zu, total_size=%u",
                        f->channel,
                        f->flags,
                        f->payload_len,
                        plain_len,
                        r->len,
                        r->expected);
            }
            break;
        }

        if (result == AA_RECEIVE_SHORT) {
            g_debug("<- ch=%u flags=0x%02x: message too short (%zu bytes)", f->channel, f->flags, r->len);
            aa_reassembly_reset(r);
            break;
        }

        uint16_t id = message.id;
        const uint8_t *body = message.body;
        size_t blen = message.len;
        uint8_t reply_flags = message.flags;
        int media = is_media_message(f->channel, id);

        if (!media) {
            g_debug("<- ch=%u flags=0x%02x len=%zu", f->channel, f->flags, f->payload_len);
            g_debug("   decrypted: msg id 0x%04x, body %zu bytes", id, blen);
        }

        if (r->expected && s->frag_logged < 12) {
            s->frag_logged++;
            g_debug("   reassembled %zu plaintext bytes (first frame said total_size=%u)", r->len, r->expected);
        }

        dispatch(s, f->channel, reply_flags, id, body, blen);
        aa_reassembly_reset(r);
        break;
    }
    default:
        break;
    }
}

int
aa_receiver_run(HeadunitContext *ctx, aa_tls *tls)
{
    receiver_session s = {
        .ctx = ctx,
        .t = ctx->transport,
        .tls = tls,
        .st = S_VERSION,
        .push_focus = ctx->options.push_video_focus
    };
    uint8_t buf[4096];
    aa_decoder *d = aa_decoder_new();
    int lost = 0;

    if (!d)
        return HEADUNIT_ERR_NOMEM;

    if (aa_send_plain_frame(s.t, CH_CONTROL, 0, version_request, sizeof version_request, AA_SEND_SINGLE) != 0)
        s.st = S_FAILED;

    while (!is_session_finished(&s) && !atomic_load(&ctx->stop)) {
        if (should_push_video_focus(&s))
            push_video_focus(&s);

        drain_input(&s);
        if (s.st == S_FAILED)
            break;

        int r = s.t->ops->read(s.t, buf, sizeof buf, 10);
        if (r < 0) {
            lost = 1;
            break;
        }

        if (r > 0)
            aa_decoder_feed(d, buf, (size_t)r, on_frame, &s);
    }

    if (s.st == S_RUN && !s.done && !lost) {
        if (aa_send_shutdown_request(s.t, s.tls, AA_SEND_SINGLE) == 0)
            aa_wait_shutdown(s.t, d, on_frame, &s, &s.done, 20, 100);
    }

    if (ctx->callbacks.video.stop)
        ctx->callbacks.video.stop(ctx->callbacks.video.ctx);

    for (int k = 0; k < HEADUNIT_AUDIO_KIND_COUNT; k++) {
        if (ctx->callbacks.audio[k].stop)
            ctx->callbacks.audio[k].stop(ctx->callbacks.audio[k].ctx);
    }

    aa_reassembly_clear(s.reasm, 16);

    aa_decoder_free(d);
    if (atomic_load(&ctx->stop))
        return HEADUNIT_OK;

    return s.st == S_FAILED ? HEADUNIT_ERR_PROTO : lost ? HEADUNIT_ERR_IO : HEADUNIT_OK;
}
