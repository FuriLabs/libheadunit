/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#define _POSIX_C_SOURCE 200809L

#include "private/headunit_internal.h"
#include "private/headunit_h264.h"
#include "private/headunit_transport_fd.h"

#include "headunit.h"

#include "aa/aa_frame.h"
#include "aa/aa_utils.h"
#include "aa/aa_tls.h"
#include "aa_control.pb-c.h"

#include <glib.h>

enum {
    P_VERSION,
    P_HANDSHAKE,
    P_AUTH,
    P_RUN,
    P_FAILED
};

typedef enum {
    K_NONE,
    K_INPUT,
    K_SENSOR,
    K_VIDEO,
    K_AUDIO_OUT,
    K_SERVICE
} ch_kind;

typedef struct {
    int ch;
    int ready;
    int started;
    int session;
    unsigned max_unacked;
    unsigned unacked;
    unsigned index;
    headunit_audio_config config;
    headunit_audio_config modes[32];
    size_t n_modes;
} phone_audio;

typedef struct {
    HeadunitContext *ctx;
    headunit_transport *t;
    aa_tls *tls;
    int st, done;
    uint16_t major;
    uint16_t minor;
    uint64_t handshake_activity;
    aa_reassembly reasm[256];

    /* what the head unit advertised */
    ch_kind kind[256];
    uint8_t order[256];
    size_t n_order;
    uint32_t keycodes[64];
    size_t n_keycodes;
    int sensors[16];
    size_t n_sensors;
    int electric;
    int combustion;
    int video_ch;
    headunit_video_config video_modes[64];
    size_t n_video_modes;
    unsigned video_index;
    int32_t video_session;
    int ever_focused;
    uint32_t touch_width;
    uint32_t touch_height;
    int discovery_seen;
    int media_ch;
    uint8_t service_ch[HEADUNIT_SERVICE_COUNT];
    headunit_service services[256];
    char *car_address;
    int pairing_method;
    int auth_pending;
    headunit_navigation_config navigation;
    headunit_audio_config mic_config;
    int mic_requested;
    int mic_active;
    int mic_session;
    uint64_t mic_deadline;
    int navigation_active;

    /* video session state */
    int video_ready;
    int focus_granted;
    int streaming;
    unsigned max_unacked, unacked;
    unsigned long frames_sent;
    uint64_t stream_start_us;
    uint64_t last_send_us;

    int config_sent;
    headunit_packet *live_pending;
    headunit_video_config video_config;
    phone_audio aud;
    phone_audio guidance;
    int media_focus;
    int guidance_focus;
    int guidance_prompt;
    uint64_t last_guidance;
    headunit_packet *guidance_pending;
    const char *name;
} phone_session;

static int
is_available_channel(const phone_session *p, uint32_t id)
{
    return id != 0 && id < 256 && p->kind[id] == K_NONE;
}

static int
read_audio_modes(phone_audio *audio, unsigned id, const Aa__AvChannel *av, int allow_aac)
{
    int codec = av->stream_type;
    if (codec != HEADUNIT_AUDIO_PCM_S16 &&
        (!allow_aac || (codec != HEADUNIT_AUDIO_AAC_LC && codec != HEADUNIT_AUDIO_AAC_LC_ADTS)))
        return 0;

    if (audio->ch && (audio->config.codec == HEADUNIT_AUDIO_PCM_S16 || codec != HEADUNIT_AUDIO_PCM_S16))
        return 0;

    audio->n_modes = MIN(av->n_audio_configs, G_N_ELEMENTS(audio->modes));
    for (size_t i = 0; i < audio->n_modes; i++) {
        Aa__AudioConfig *config = av->audio_configs[i];
        if (config->bit_depth != 16 || !config->sample_rate ||
            !config->channel_count || config->channel_count > 2)
            continue;

        audio->modes[i] = (headunit_audio_config) {
            .codec = codec,
            .sample_rate = config->sample_rate,
            .channels = config->channel_count
        };
    }

    for (size_t i = 0; i < audio->n_modes; i++) {
        if (audio->modes[i].sample_rate) {
            audio->ch = id;
            audio->index = i;
            audio->config = audio->modes[i];
            return 1;
        }
    }
    return 0;
}

static int
is_channel_enabled(const phone_session *p, unsigned ch)
{
    if (p->kind[ch] == K_AUDIO_OUT)
        return (int)ch == p->aud.ch || (int)ch == p->guidance.ch;

    return 1;
}

static int
can_start_video(const phone_session *p)
{
    return !p->streaming && p->video_ready && p->video_ch > 0;
}

static int
can_send_video(const phone_session *p)
{
    return p->streaming == 1 && p->focus_granted &&
           (p->major >= 6 || p->unacked < p->max_unacked);
}

static int
is_frequent_message(const phone_session *p, uint8_t ch, uint16_t id)
{
    ch_kind kind = p->kind[ch];

    if (id == MSG_AV_MEDIA_ACK && (kind == K_VIDEO || kind == K_AUDIO_OUT))
        return 1;

    return kind == K_INPUT && id == MSG_INPUT_EVENT;
}

static int
is_session_finished(const phone_session *p)
{
    return p->st == P_FAILED || p->done;
}

static void
fail(phone_session *p, const char *why)
{
    g_warning("%s", why);
    p->st = P_FAILED;
}

static int
send_pb(phone_session *p, uint8_t ch, uint8_t flags, uint16_t id, const ProtobufCMessage *m)
{
    return aa_send_protobuf(p->t, p->tls, ch, flags, id, m, AA_SEND_FRAGMENTED);
}

static int
send_sdr_request(phone_session *p)
{
    Aa__ServiceDiscoveryRequest rq = AA__SERVICE_DISCOVERY_REQUEST__INIT;

    rq.label_text = "Android";
    rq.device_name = (char *)p->name;
    return send_pb(p, 0, 0, MSG_SERVICE_DISCOVERY_REQUEST, &rq.base);
}

static int
send_channel_open(phone_session *p, uint8_t ch)
{
    Aa__ChannelOpenRequest rq = AA__CHANNEL_OPEN_REQUEST__INIT;
    rq.has_priority = 1;
    rq.priority = 0;
    rq.has_channel_id = 1;
    rq.channel_id = ch;
    return send_pb(p, ch, AA_FLAG_CONTROL, MSG_CHANNEL_OPEN_REQUEST, &rq.base);
}

static void
open_service(phone_session *p, uint8_t ch)
{
    headunit_service service = p->services[ch];
    if (service == HEADUNIT_SERVICE_BLUETOOTH) {
        Aa__BluetoothPairingRequest rq = AA__BLUETOOTH_PAIRING_REQUEST__INIT;
        rq.phone_address = (char *)p->ctx->options.bluetooth_address;
        rq.has_pairing_method = 1;
        rq.pairing_method = p->pairing_method;
        if (send_pb(p, ch, 0, 0x8001, &rq.base) != 0) {
            fail(p, "could not request Bluetooth pairing");
            return;
        }
    }

    atomic_fetch_or(&p->ctx->services, 1u << service);
    if (service == HEADUNIT_SERVICE_NAVIGATION) {
        p->navigation_active = 1;
        if (p->ctx->callbacks.navigation_config)
            p->ctx->callbacks.navigation_config(p->ctx->callbacks.userdata, &p->navigation);
    }

    if (p->ctx->callbacks.service)
        p->ctx->callbacks.service(p->ctx->callbacks.userdata, service, 1);
}

static ch_kind
register_service(phone_session *p, unsigned id, headunit_service service)
{
    if (p->service_ch[service])
        return K_NONE;
    p->service_ch[service] = id;
    p->services[id] = service;
    return K_SERVICE;
}

static void
channel_opened(phone_session *p, uint8_t ch)
{
    switch (p->kind[ch]) {
    case K_INPUT: {
        static uint32_t defaults[] = {
            3, 4, 5, 6, 19, 20, 21, 22, 23, 24, 25, 79, 82, 84,
            85, 86, 87, 88, 89, 90, 91, 126, 127, 164, 219, 231,
            65536, 65537, 65538, 65539, 65540
        };
        Aa__KeyBindingRequest rq = AA__KEY_BINDING_REQUEST__INIT;
        rq.n_keycodes = p->n_keycodes ? p->n_keycodes : G_N_ELEMENTS(defaults);
        rq.keycodes = p->n_keycodes ? p->keycodes : defaults;
        send_pb(p, ch, 0, MSG_KEY_BINDING_REQUEST, &rq.base);
        break;
    }
    case K_SENSOR:
        for (size_t i = 0; i < p->n_sensors; i++) {
            if (p->sensors[i] != SENSOR_NIGHT && p->sensors[i] != SENSOR_DRIVING && p->sensors[i] != 6)
                continue;
            Aa__SensorStartRequest rq = AA__SENSOR_START_REQUEST__INIT;
            rq.has_sensor_type = 1;
            rq.sensor_type = p->sensors[i];
            rq.has_refresh_interval = 1;
            rq.refresh_interval = 0;
            send_pb(p, ch, 0, MSG_SENSOR_START_REQUEST, &rq.base);
        }
        break;
    case K_SERVICE:
        open_service(p, ch);
        break;
    case K_VIDEO:
    case K_AUDIO_OUT: {
        Aa__AvSetupRequest rq = AA__AV_SETUP_REQUEST__INIT;
        rq.has_value = 1;
        rq.value = p->kind[ch] == K_VIDEO ? 3 :
                   ch == p->aud.ch ? p->aud.config.codec : p->guidance.config.codec;
        send_pb(p, ch, 0, MSG_AV_SETUP_REQUEST, &rq.base);
        break;
    }
    default:
        break;
    }
}

/*
 * Real head units (and Google's DHU) leave out fields that our schema marks required,
 * and protobuf-c then refuses the whole message. If the first unpack fails, add the
 * missing top-level required fields (2..11) with default values and try again.
 */
static Aa__ServiceDiscoveryResponse *
sdr_unpack_lenient(const uint8_t *body, size_t len)
{
    Aa__ServiceDiscoveryResponse *r = aa__service_discovery_response__unpack(NULL, len, body);
    unsigned long seen = 0;
    size_t i = 0, n;
    uint8_t *buf;

    if (r)
        return r;

    while (i < len) { /* walk the top-level fields */
        uint64_t key, v;
        unsigned field, wire;

        if (!aa_read_varint(body, len, &i, &key))
            return NULL;

        field = (unsigned)(key >> 3);
        wire = (unsigned)(key & 7);
        if (field < 32)
            seen |= 1ul << field;

        if (wire == 0) {
            if (!aa_read_varint(body, len, &i, &v))
                return NULL;
        } else if (wire == 2) {
            if (!aa_read_varint(body, len, &i, &v) || v > len - i)
                return NULL;
            i += (size_t)v;
        } else if (wire == 5 && len - i >= 4) {
            i += 4;
        } else if (wire == 1 && len - i >= 8) {
            i += 8;
        } else {
            return NULL;
        }
    }

    buf = malloc(len + 32);
    if (!buf)
        return NULL;

    memcpy(buf, body, len);
    n = len;
    for (unsigned f = 2; f <= 11; f++) {
        if (seen & (1ul << f))
            continue;
        buf[n++] = (uint8_t)((f << 3) | ((f == 6 || f == 11) ? 0 : 2)); /* bool or string */
        buf[n++] = 0;                                                   /* false or "" */
        g_debug("Head unit left out ServiceDiscoveryResponse field %u, using a default", f);
    }

    r = aa__service_discovery_response__unpack(NULL, n, buf);
    free(buf);
    return r;
}

static headunit_insets
get_insets(const Aa__Insets *insets)
{
    if (!insets)
        return (headunit_insets){ 0 };

    return (headunit_insets){ insets->top, insets->bottom, insets->left, insets->right };
}

static void
apply_ui_config(headunit_video_config *config, const Aa__UiConfig *ui)
{
    if (!ui)
        return;

    if (ui->margins)
        config->margins = get_insets(ui->margins);

    config->content_insets = get_insets(ui->content_insets);
    config->stable_content_insets = get_insets(ui->stable_content_insets);
    if ((uint64_t)config->margins.left + config->margins.right >= config->width ||
        (uint64_t)config->margins.top + config->margins.bottom >= config->height)
        config->margins = (headunit_insets){ 0 };
}

static void
read_video_modes(phone_session *p, const Aa__AvChannel *av)
{
    static const uint16_t sizes[][2] = {
        { 0, 0 },
        { 800, 480 },
        { 1280, 720 },
        { 1920, 1080 },
        { 2560, 1440 },
        { 3840, 2160 },
        { 720, 1280 },
        { 1080, 1920 },
        { 1440, 2560 },
        { 2160, 3840 }
    };

    p->n_video_modes = MIN(av->n_video_configs, G_N_ELEMENTS(p->video_modes));
    for (size_t i = 0; i < p->n_video_modes; i++) {
        const Aa__VideoConfig *v = av->video_configs[i];
        if ((unsigned)v->resolution >= G_N_ELEMENTS(sizes))
            continue;

        headunit_video_config *c = &p->video_modes[i];
        c->codec = HEADUNIT_VIDEO_H264;
        c->width = sizes[v->resolution][0];
        c->height = sizes[v->resolution][1];
        if (c->width > 1920 || c->height > 1920 ||
            (v->has_video_codec_type && v->video_codec_type != 3)) {
            c->width = c->height = 0;
            continue;
        }

        c->fps = v->frame_rate == AA__VIDEO_FPS__FPS_60 ? 60 : 30;
        c->dpi = v->dpi;
        c->display_id = av->display_id;
        c->margins.left = v->margin_width / 2;
        c->margins.right = v->margin_width - c->margins.left;
        c->margins.top = v->margin_height / 2;
        c->margins.bottom = v->margin_height - c->margins.top;
        if (v->margin_width >= c->width || v->margin_height >= c->height)
            c->margins = (headunit_insets){ 0 };
        apply_ui_config(c, v->ui_config);
    }
}

static int
choose_video_mode(phone_session *p, const Aa__AvSetupResponse *r)
{
    if (!p->n_video_modes)
        return -1;

    for (size_t i = 0; i < (r->n_configs ? r->n_configs : p->n_video_modes); i++) {
        unsigned idx = r->n_configs ? r->configs[i] : i;
        if (idx >= p->n_video_modes || !p->video_modes[idx].width)
            continue;

        p->video_index = idx;
        p->video_config = p->video_modes[idx];
        return 0;
    }

    return -1;
}

static void
handle_sdr_response(phone_session *p, const uint8_t *body, size_t len)
{
    if (p->discovery_seen) {
        fail(p, "duplicate service discovery");
        return;
    }

    p->discovery_seen = 1;
    Aa__ServiceDiscoveryResponse *r = sdr_unpack_lenient(body, len);

    if (!r) {
        aa_hexdump("SDR body: ", body, len, 64);
        fail(p, "could not parse ServiceDiscoveryResponse");
        return;
    }

    g_debug("Head unit: name=\"%s\" manufacturer=\"%s\" model=\"%s\", %zu channels",
            r->head_unit_name ? r->head_unit_name : "",
            r->headunit_manufacturer ? r->headunit_manufacturer : "",
            r->headunit_model ? r->headunit_model : "",
            r->n_channels);

    for (size_t i = 0; i < r->n_channels; i++) {
        Aa__ChannelDescriptor *d = r->channels[i];
        uint32_t id = d->channel_id;
        ch_kind k = K_NONE;

        if (!is_available_channel(p, id))
            continue;

        if (d->sensor_channel) {
            k = K_SENSOR;
            for (size_t j = 0; j < d->sensor_channel->n_sensors && p->n_sensors < 16; j++)
                p->sensors[p->n_sensors++] = (int)d->sensor_channel->sensors[j]->type;

            for (size_t j = 0; j < d->sensor_channel->n_supported_fuel_types; j++) {
                int type = d->sensor_channel->supported_fuel_types[j];
                if (type == 10)
                    p->electric = 1;
                else if ((type >= 1 && type <= 9) || type == 11)
                    p->combustion = 1;
            }

            if (p->ctx->callbacks.energy_source)
                p->ctx->callbacks.energy_source(p->ctx->callbacks.userdata, p->electric, p->combustion);
        } else if (d->av_channel) {
            k = d->av_channel->n_video_configs ? K_VIDEO : K_AUDIO_OUT;
            if (k == K_AUDIO_OUT) {
                if (d->av_channel->audio_type == AA__AUDIO_TYPE__AUDIO_MEDIA && p->ctx->options.enable_audio)
                    read_audio_modes(&p->aud, id, d->av_channel, p->ctx->options.enable_aac);
                else if (d->av_channel->audio_type == AA__AUDIO_TYPE__AUDIO_SPEECH && p->ctx->options.enable_guidance)
                    read_audio_modes(&p->guidance, id, d->av_channel, 0);
            }

            if (k == K_VIDEO) {
                if (p->video_ch > 0 || d->av_channel->display_type != 0)
                    continue;
                p->video_ch = (int)id;
                read_video_modes(p, d->av_channel);
            }
        } else if (d->input_channel) {
            k = K_INPUT;
            if (d->input_channel->touch_screen_config) {
                p->touch_width = d->input_channel->touch_screen_config->width;
                p->touch_height = d->input_channel->touch_screen_config->height;
            }
            for (size_t j = 0; j < d->input_channel->n_supported_keycodes && p->n_keycodes < 64; j++)
                p->keycodes[p->n_keycodes++] = d->input_channel->supported_keycodes[j];
        } else if (d->av_input_channel && p->ctx->callbacks.microphone_data) {
            k = register_service(p, id, HEADUNIT_SERVICE_MICROPHONE);
            if (k != K_NONE) {
                const Aa__AudioConfig *ac = d->av_input_channel->audio_config;
                p->mic_config = (headunit_audio_config){
                    .codec = HEADUNIT_AUDIO_PCM_S16,
                    .sample_rate = ac ? ac->sample_rate : 16000,
                    .channels = ac ? ac->channel_count : 1
                };
            }
        } else if (d->bluetooth_service && p->ctx->options.bluetooth_address) {
            k = register_service(p, id, HEADUNIT_SERVICE_BLUETOOTH);
            if (k != K_NONE) {
                const Aa__BluetoothService *bt = d->bluetooth_service;
                p->car_address = g_strdup(bt->car_address);
                p->pairing_method = bt->n_pairing_methods ? bt->pairing_methods[0] : 2;
                for (size_t j = 0; j < bt->n_pairing_methods; j++) {
                    if (bt->pairing_methods[j] == 2) {
                        p->pairing_method = 2;
                        break;
                    }

                    if (bt->pairing_methods[j] == 4)
                        p->pairing_method = 4;
                }
            }
        } else if (d->navigation_service) {
            k = register_service(p, id, HEADUNIT_SERVICE_NAVIGATION);
            if (k != K_NONE) {
                const Aa__NavigationService *nav = d->navigation_service;
                p->navigation.minimum_interval_ms = nav->minimum_interval_ms;
                p->navigation.image = nav->type == 1;
                if (nav->image_options) {
                    p->navigation.image_width = nav->image_options->width;
                    p->navigation.image_height = nav->image_options->height;
                    p->navigation.image_depth = nav->image_options->colour_depth;
                }
            }
        } else if (d->media_playback_service) {
            k = register_service(p, id, HEADUNIT_SERVICE_MEDIA_PLAYBACK);
        } else if (d->phone_status_service) {
            k = register_service(p, id, HEADUNIT_SERVICE_PHONE_STATUS);
        } else {
            g_debug("   unused service on channel %u: radio=%d browser=%d vendor=%d notification=%d wifi=%d",
                    id, d->has_radio_service, d->has_media_browser_service, d->has_vendor_extension_service,
                    d->has_notification_service, d->has_wifi_projection_service);
        }

        if (k != K_NONE) {
            p->kind[id] = k;
            p->order[p->n_order++] = (uint8_t)id;
            g_debug("   channel %u: kind %d", id, (int)k);
        }
    }
    aa__service_discovery_response__free_unpacked(r, NULL);
    if (p->video_ch <= 0) {
        fail(p, "no video channel");
        return;
    }

    if (aa_send_audio_focus(p->t, p->tls, 4, AA_SEND_FRAGMENTED) != 0) {
        fail(p, "audio focus request failed");
        return;
    }
    headunit_set_state(p->ctx, HEADUNIT_STATE_ACTIVE);
    for (size_t i = 0; i < p->n_order; i++) {
        unsigned ch = p->order[i];
        if (!is_channel_enabled(p, ch))
            continue;

        if (send_channel_open(p, ch) != 0) {
            fail(p, "channel open request failed");
            return;
        }
    }
}

static void
maybe_start_stream(phone_session *p)
{
    if (!can_start_video(p))
        return;

    if (aa_send_av_start(p->t, p->tls, (uint8_t)p->video_ch, ++p->video_session, p->video_index, AA_SEND_FRAGMENTED) != 0) {
        fail(p, "could not send AV start");
        return;
    }

    p->streaming = 1;
    p->unacked = 0;
    p->config_sent = 0;
    p->stream_start_us = g_get_monotonic_time();
}

static void
reset_video(phone_session *p)
{
    atomic_store(&p->ctx->video_ready, 0);
    headunit_reset_video(p->ctx);
    if (p->live_pending) {
        free(p->live_pending->data);
        free(p->live_pending);
        p->live_pending = NULL;
    }
    p->config_sent = 0;
}

static void
apply_video_focus(phone_session *p, int mode)
{
    int granted = mode == 1 || mode == 4;
    int previous = p->focus_granted;
    p->focus_granted = granted;
    if (p->ctx->callbacks.video_focus)
        p->ctx->callbacks.video_focus(p->ctx->callbacks.userdata, mode);

    if (!granted) {
        reset_video(p);
        if (previous && p->ctx->callbacks.video_stopped)
            p->ctx->callbacks.video_stopped(p->ctx->callbacks.userdata);

        if (mode == 2 && p->streaming) {
            Aa__ShutdownResponse stop = AA__SHUTDOWN_RESPONSE__INIT;
            if (send_pb(p, p->video_ch, 0, MSG_AV_STOP, &stop.base) != 0)
                fail(p, "could not stop video");
            p->streaming = 0;
        }
        return;
    }

    if (!p->video_ready)
        return;

    maybe_start_stream(p);
    if (p->st == P_FAILED || previous)
        return;

    reset_video(p);
    p->ever_focused = 1;
    atomic_store(&p->ctx->video_ready, 1);
    if (p->ctx->callbacks.video_ready)
        p->ctx->callbacks.video_ready(p->ctx->callbacks.userdata, &p->video_config);
    if (p->ctx->callbacks.keyframe)
        p->ctx->callbacks.keyframe(p->ctx->callbacks.userdata);
}

static void
request_video_focus(phone_session *p)
{
    Aa__VideoFocusRequest rq = AA__VIDEO_FOCUS_REQUEST__INIT;
    rq.has_focus_mode = 1;
    rq.focus_mode = 1;
    rq.has_focus_reason = 1;
    rq.focus_reason = 0;
    if (send_pb(p, p->video_ch, 0, MSG_VIDEO_FOCUS_REQUEST, &rq.base) != 0)
        fail(p, "could not request video focus");
}

static void
pump_live(phone_session *p)
{
    uint64_t t;
    headunit_packet *a;
    int rc;

    if (!can_send_video(p))
        return;
    if (!p->live_pending)
        p->live_pending = headunit_pop_media(p->ctx, 1);

    a = p->live_pending;
    if (!a)
        return;

    if (!p->config_sent) { /* first, the SPS/PPS as the codec config message */
        uint8_t *cfg = malloc(a->len);
        if (!cfg) {
            fail(p, "out of memory");
            return;
        }

        size_t n = headunit_h264_extract_config(a->data, a->len, cfg, a->len);

        p->config_sent = 1;
        if (n) {
            int result = aa_send_media(p->t, p->tls, (uint8_t)p->video_ch, MSG_AV_MEDIA, 0, cfg, n);
            free(cfg);
            if (result != 0) {
                fail(p, "could not send codec config");
                return;
            }

            if (p->major < 6)
                p->unacked++;
            return; /* the first frame goes out once this is acked */
        }
        free(cfg);
    }
    p->live_pending = NULL;
    t = g_get_monotonic_time() - p->stream_start_us;
    rc = aa_send_media(p->t, p->tls, (uint8_t)p->video_ch, MSG_AV_MEDIA_TS, t, a->data, a->len);
    free(a->data);
    free(a);
    if (rc != 0) {
        fail(p, "could not send video frame");
        return;
    }

    if (p->major < 6)
        p->unacked++;
    p->last_send_us = g_get_monotonic_time();
    if (++p->frames_sent % 100 == 0)
        g_debug("   sent %lu video frames", p->frames_sent);
}

static int
aac_frequency_index(unsigned rate)
{
    static const unsigned rates[] = {
        96000,
        88200,
        64000,
        48000,
        44100,
        32000,
        24000,
        22050,
        16000,
        12000,
        11025,
        8000,
        7350
    };

    for (size_t i = 0; i < G_N_ELEMENTS(rates); i++)
        if (rates[i] == rate)
            return i;
    return -1;
}

static void
audio_start(phone_session *p, phone_audio *audio)
{
    if (audio->started)
        return;

    if (aa_send_av_start(p->t, p->tls, audio->ch, ++audio->session, audio->index, AA_SEND_FRAGMENTED) != 0) {
        fail(p, "could not send audio start");
        return;
    }

    if (audio->config.codec == HEADUNIT_AUDIO_AAC_LC) {
        int index = aac_frequency_index(audio->config.sample_rate);
        if (index < 0) {
            fail(p, "unsupported AAC sample rate");
            return;
        }

        uint8_t config[] = {
            (uint8_t)((2 << 3) | (index >> 1)),
            (uint8_t)((index << 7) | (audio->config.channels << 3))
        };

        if (aa_send_media(p->t, p->tls, audio->ch, MSG_AV_MEDIA, 0, config, sizeof config) != 0) {
            fail(p, "could not send AAC configuration");
            return;
        }
    }

    audio->started = 1;
    audio->unacked = 0;
}

static void
audio_stop(phone_session *p, phone_audio *audio)
{
    if (!audio->started)
        return;

    Aa__ShutdownResponse stop = AA__SHUTDOWN_RESPONSE__INIT;
    if (send_pb(p, audio->ch, 0, MSG_AV_STOP, &stop.base) != 0)
        fail(p, "could not stop audio");

    audio->started = 0;
    audio->unacked = 0;
}

static void
apply_audio_focus(phone_session *p, int state)
{
    if (p->guidance_prompt && (state == 2 || state == 4 || state == 7 || state == 3)) {
        p->guidance_focus = 1;
    } else {
        p->media_focus = state == 1 || state == 2 || state == 4 || state == 6;
        p->guidance_focus = p->media_focus || state == 7;
    }

    if (!p->media_focus && p->aud.started) {
        audio_stop(p, &p->aud);
        headunit_reset_audio(p->ctx, HEADUNIT_AUDIO_MEDIA);
        if (p->ctx->callbacks.audio_stream_stopped)
            p->ctx->callbacks.audio_stream_stopped(p->ctx->callbacks.userdata, HEADUNIT_AUDIO_MEDIA);
    }

    if (p->media_focus && p->aud.ready && !p->aud.started) {
        audio_start(p, &p->aud);
        if (p->ctx->callbacks.audio_stream_ready)
            p->ctx->callbacks.audio_stream_ready(p->ctx->callbacks.userdata, HEADUNIT_AUDIO_MEDIA, &p->aud.config);
        if (p->ctx->callbacks.audio_ready)
            p->ctx->callbacks.audio_ready(p->ctx->callbacks.userdata, &p->aud.config);
    }

    if (!p->guidance_focus)
        audio_stop(p, &p->guidance);
}

static void
audio_msg(phone_session *p, uint8_t ch, uint16_t id, const uint8_t *body, size_t blen)
{
    phone_audio *audio = ch == p->aud.ch ? &p->aud : &p->guidance;
    if (id == MSG_AV_SETUP_RESPONSE) {
        Aa__AvSetupResponse *r = aa__av_setup_response__unpack(NULL, blen, body);
        if (!r)
            return;
        if (r->media_status == 2) {
            audio->max_unacked = MAX(1u, r->max_unacked);
            for (size_t i = 0; i < r->n_configs; i++) {
                unsigned idx = r->configs[i];
                if (idx < audio->n_modes && audio->modes[idx].sample_rate) {
                    audio->index = idx;
                    audio->config = audio->modes[idx];
                    break;
                }
            }

            audio->ready = 1;
            if (audio == &p->aud) {
                atomic_store(&p->ctx->audio_ready, 1);
                aa_send_audio_focus(p->t, p->tls, 1, AA_SEND_FRAGMENTED);
                if (p->media_focus)
                    apply_audio_focus(p, 1);
            } else {
                atomic_store(&p->ctx->guidance_ready, 1);
                if (p->ctx->callbacks.audio_stream_ready)
                    p->ctx->callbacks.audio_stream_ready(p->ctx->callbacks.userdata, HEADUNIT_AUDIO_SPEECH, &audio->config);
            }
        }

        aa__av_setup_response__free_unpacked(r, NULL);
    } else if (id == MSG_AV_MEDIA_ACK) {
        Aa__AvMediaAck *ack = aa__av_media_ack__unpack(NULL, blen, body);
        if (ack) {
            if (ack->session == audio->session)
                audio->unacked -= MIN(audio->unacked, MAX(1u, ack->value));
            aa__av_media_ack__free_unpacked(ack, NULL);
        }
    }
}

static int
audio_window(phone_session *p, phone_audio *audio)
{
    return p->major >= 5 || audio->unacked < audio->max_unacked;
}

static void
free_packet(headunit_packet *packet)
{
    if (packet) {
        free(packet->data);
        free(packet);
    }
}

static void
send_audio_packet(phone_session *p, phone_audio *audio, headunit_packet *packet, int duck)
{
    uint8_t *data = packet->data;
    size_t len = packet->len;
    uint8_t *adts = NULL;
    if (audio->config.codec == HEADUNIT_AUDIO_PCM_S16) {
        if (len % (audio->config.channels * 2))
            return;

        if (duck) {
            for (size_t i = 0; i + 1 < len; i += 2) {
                int16_t sample = (int16_t)(data[i] | (data[i + 1] << 8));
                sample /= 5;
                data[i] = (uint8_t)sample;
                data[i + 1] = (uint16_t)sample >> 8;
            }
        }
    } else if (audio->config.codec == HEADUNIT_AUDIO_AAC_LC_ADTS) {
        int index = aac_frequency_index(audio->config.sample_rate);
        if (index < 0 || len > 8184)
            return;

        adts = malloc(len + 7);
        if (!adts) {
            fail(p, "out of memory");
            return;
        }

        unsigned size = len + 7, channels = audio->config.channels;
        adts[0] = 0xff;
        adts[1] = 0xf1;
        adts[2] = 0x40 | (index << 2) | (channels >> 2);
        adts[3] = ((channels & 3) << 6) | (size >> 11);
        adts[4] = size >> 3;
        adts[5] = ((size & 7) << 5) | 0x1f;
        adts[6] = 0xfc;
        memcpy(adts + 7, data, len);
        data = adts;
        len = size;
    }

    if (aa_send_media(p->t, p->tls, audio->ch, MSG_AV_MEDIA_TS, g_get_monotonic_time(), data, len) != 0)
        fail(p, "could not send audio");
    else if (p->major < 5)
        audio->unacked++;
    free(adts);
}

static int
guidance_sound(const headunit_packet *packet)
{
    for (size_t i = 0; i + 1 < packet->len; i += 2) {
        int16_t sample = (int16_t)(packet->data[i] | (packet->data[i + 1] << 8));
        if (sample > 8 || sample < -8)
            return 1;
    }
    return 0;
}

static void
pump_guidance(phone_session *p)
{
    if (!p->guidance.ready)
        return;

    uint64_t now = g_get_monotonic_time();
    if (!p->guidance_pending)
        p->guidance_pending = headunit_pop_guidance(p->ctx);

    headunit_packet *packet = p->guidance_pending;
    if (packet && guidance_sound(packet)) {
        if (!p->guidance_prompt) {
            p->guidance_prompt = 1;
            p->guidance_focus = 0;
            aa_send_audio_focus(p->t, p->tls, 3, AA_SEND_FRAGMENTED);
            if (p->ctx->callbacks.audio_gain)
                p->ctx->callbacks.audio_gain(p->ctx->callbacks.userdata, HEADUNIT_AUDIO_MEDIA, 0.2);
        }

        if (!p->last_guidance)
            p->last_guidance = now;
    }

    if (packet && (!p->guidance_prompt || (p->guidance_focus && audio_window(p, &p->guidance)))) {
        if (p->guidance_prompt) {
            audio_start(p, &p->guidance);
            if (guidance_sound(packet))
                p->last_guidance = now;
            if (p->guidance.started)
                send_audio_packet(p, &p->guidance, packet, 0);
        }

        free_packet(packet);
        p->guidance_pending = NULL;
    }

    if (p->guidance_prompt && now - p->last_guidance > 3000000) {
        audio_stop(p, &p->guidance);
        free_packet(p->guidance_pending);
        p->guidance_pending = NULL;
        headunit_reset_audio(p->ctx, HEADUNIT_AUDIO_SPEECH);
        p->guidance_prompt = p->guidance_focus = 0;
        p->last_guidance = 0;
        aa_send_audio_focus(p->t, p->tls, p->media_focus ? 1 : 4, AA_SEND_FRAGMENTED);
        if (p->ctx->callbacks.audio_gain)
            p->ctx->callbacks.audio_gain(p->ctx->callbacks.userdata, HEADUNIT_AUDIO_MEDIA, 1.0);
    }
}

static void
pump_audio(phone_session *p)
{
    pump_guidance(p);
    if (!p->aud.started || !p->media_focus)
        return;

    for (int k = 0; k < 4 && audio_window(p, &p->aud); k++) {
        headunit_packet *packet = headunit_pop_media(p->ctx, 0);
        if (!packet)
            break;

        send_audio_packet(p, &p->aud, packet, p->guidance.started);
        free_packet(packet);
        if (is_session_finished(p))
            break;
    }
}

static uint16_t
map_axis(uint32_t value, uint32_t panel, unsigned frame, unsigned start, unsigned end)
{
    unsigned visible = frame - start - end;
    /* Some cars advertise frame dimensions but report only visible-area pixels. */
    if (!panel || panel == frame || value >= panel)
        panel = visible;
    if (!panel || !visible)
        return 0;

    return MIN((uint64_t)value * visible / panel + start, frame - end - 1);
}

static void
report_axes(phone_session *p, const Aa__AxisReport *report, int relative)
{
    if (!report || !p->ctx->callbacks.axis)
        return;

    for (size_t i = 0; i < report->n_data; i++) {
        headunit_axis_event ev = {
            .keycode = report->data[i]->keycode,
            .value = report->data[i]->value,
            .relative = relative
        };
        p->ctx->callbacks.axis(p->ctx->callbacks.userdata, &ev);
    }
}

static void
handle_sensors(phone_session *p, const uint8_t *body, size_t len)
{
    Aa__SensorEventIndication *r = aa__sensor_event_indication__unpack(NULL, len, body);
    if (!r)
        return;

    headunit_sensor_event ev = { 0 };
    if (p->ctx->callbacks.sensor && r->n_night_mode) {
        ev.kind = HEADUNIT_SENSOR_NIGHT_MODE;
        ev.v.night = r->night_mode[r->n_night_mode - 1]->is_night;
        p->ctx->callbacks.sensor(p->ctx->callbacks.userdata, &ev);
    }

    if (p->ctx->callbacks.sensor && r->n_driving_status) {
        ev.kind = HEADUNIT_SENSOR_DRIVING_STATUS;
        ev.v.driving_status = r->driving_status[r->n_driving_status - 1]->status;
        p->ctx->callbacks.sensor(p->ctx->callbacks.userdata, &ev);
    }

    if (p->ctx->callbacks.energy && r->n_fuel) {
        Aa__FuelData *f = r->fuel[r->n_fuel - 1];
        headunit_energy_status energy = {
            .level = f->has_fuel_level ? f->fuel_level : -1,
            .range_km = f->has_range ? f->range : -1,
            .low = f->low_fuel_warning,
            .electric = p->electric && !p->combustion
        };
        p->ctx->callbacks.energy(p->ctx->callbacks.userdata, &energy);
    }

    aa__sensor_event_indication__free_unpacked(r, NULL);
}

static void
log_input(phone_session *p, const uint8_t *body, size_t blen)
{
    Aa__InputReport *r = aa__input_report__unpack(NULL, blen, body);
    if (!r)
        return;

    if (r->touch && r->touch->n_pointers && p->ctx->callbacks.touch && p->focus_granted) {
        unsigned idx = MIN(r->touch->action_index, r->touch->n_pointers - 1);
        const Aa__TouchPointer *pt = r->touch->pointers[idx];
        const headunit_video_config *c = &p->video_config;
        headunit_touch_event ev = {
            .action = r->touch->action == AA__POINTER_ACTION__PTR_DOWN ? HEADUNIT_TOUCH_DOWN
                      : r->touch->action == AA__POINTER_ACTION__PTR_UP ? HEADUNIT_TOUCH_UP
                      : HEADUNIT_TOUCH_MOVE,
            .pointer_id = pt->pointer_id,
            .x = map_axis(pt->x, p->touch_width, c->width, c->margins.left, c->margins.right),
            .y = map_axis(pt->y, p->touch_height, c->height, c->margins.top, c->margins.bottom)
        };
        p->ctx->callbacks.touch(p->ctx->callbacks.userdata, &ev);
    }

    if (r->key && p->ctx->callbacks.key) {
        for (size_t i = 0; i < r->key->n_keys; i++) {
            const Aa__KeyInfo *k = r->key->keys[i];
            headunit_key_event ev = {
                .keycode = k->keycode,
                .down = k->down,
                .metastate = k->metastate,
                .longpress = k->longpress
            };
            p->ctx->callbacks.key(p->ctx->callbacks.userdata, &ev);
        }
    }

    report_axes(p, r->absolute, 0);
    report_axes(p, r->relative, 1);
    aa__input_report__free_unpacked(r, NULL);
}

static void
handle_video_msg(phone_session *p, uint16_t id, const uint8_t *body, size_t blen)
{
    switch (id) {
    case MSG_AV_SETUP_RESPONSE: {
        Aa__AvSetupResponse *r = aa__av_setup_response__unpack(NULL, blen, body);
        if (!r || r->media_status != 2 || choose_video_mode(p, r) != 0) {
            if (r)
                aa__av_setup_response__free_unpacked(r, NULL);
            fail(p, "video setup rejected");
            return;
        }

        p->max_unacked = r->max_unacked ? r->max_unacked : 1;
        g_debug("   video setup response: status=%d max_unacked=%u", r ? r->media_status : -1, p->max_unacked);
        if (r)
            aa__av_setup_response__free_unpacked(r, NULL);

        p->video_ready = 1;

        /* Some head units require a started stream before granting focus. */
        int early_focus = p->focus_granted;
        p->focus_granted = 0;
        maybe_start_stream(p);
        request_video_focus(p);
        if (early_focus)
            apply_video_focus(p, 1);
        break;
    }
    case MSG_VIDEO_FOCUS_INDICATION: {
        Aa__VideoFocusIndication *r = aa__video_focus_indication__unpack(NULL, blen, body);
        g_debug("   video focus indication: mode=%d unrequested=%d",
                r ? r->focus_mode : -1,
                r ? (int)r->unrequested : -1);
        if (r) {
            apply_video_focus(p, r->focus_mode);
            aa__video_focus_indication__free_unpacked(r, NULL);
        }
        break;
    }
    case MSG_VIDEO_FOCUS_REQUEST: {
        Aa__VideoFocusRequest *r = aa__video_focus_request__unpack(NULL, blen, body);
        if (r) {
            Aa__VideoFocusIndication resp = AA__VIDEO_FOCUS_INDICATION__INIT;
            resp.focus_mode = r->focus_mode;
            resp.unrequested = 0;
            send_pb(p, p->video_ch, 0, MSG_VIDEO_FOCUS_INDICATION, &resp.base);
            apply_video_focus(p, r->focus_mode);
            aa__video_focus_request__free_unpacked(r, NULL);
        }
        break;
    }
    case MSG_VIDEO_UI_CONFIG_REQUEST: {
        Aa__UpdateUiConfig *r = aa__update_ui_config__unpack(NULL, blen, body);
        if (r) {
            apply_ui_config(&p->video_config, r->ui_config);
            send_pb(p, p->video_ch, 0, MSG_VIDEO_UI_CONFIG_RESPONSE, &r->base);
            if (p->ctx->callbacks.video_layout)
                p->ctx->callbacks.video_layout(p->ctx->callbacks.userdata, &p->video_config);
            aa__update_ui_config__free_unpacked(r, NULL);
        }
        break;
    }
    case MSG_AV_MEDIA_ACK: {
        Aa__AvMediaAck *ack = aa__av_media_ack__unpack(NULL, blen, body);
        if (ack && ack->session == p->video_session)
            p->unacked -= MIN(p->unacked, MAX(1u, ack->value));
        if (ack)
            aa__av_media_ack__free_unpacked(ack, NULL);
        break;
    }
    default:
        aa_hexdump("   video: ", body, blen, 32);
        break;
    }
}

static void
stop_microphone(phone_session *p)
{
    if (p->mic_active && p->ctx->callbacks.microphone_stopped)
        p->ctx->callbacks.microphone_stopped(p->ctx->callbacks.userdata);
    p->mic_active = p->mic_requested = 0;
    p->mic_deadline = 0;
}

static void
handle_service(phone_session *p, uint8_t ch, uint16_t id, const uint8_t *body, size_t len)
{
    switch (p->services[ch]) {
    case HEADUNIT_SERVICE_BLUETOOTH:
        if (id == 0x8002) {
            Aa__BluetoothPairingResponse *r = aa__bluetooth_pairing_response__unpack(NULL, len, body);
            if (r) {
                if (p->ctx->callbacks.bluetooth_pairing)
                    p->ctx->callbacks.bluetooth_pairing(p->ctx->callbacks.userdata, r->status,
                                                        r->already_paired, p->car_address);
                if (r->status == 0 && !p->ever_focused && p->video_ready)
                    request_video_focus(p);
                aa__bluetooth_pairing_response__free_unpacked(r, NULL);
            }
        } else if (id == 0x8003) {
            Aa__BluetoothAuthenticationData *r = aa__bluetooth_authentication_data__unpack(NULL, len, body);
            if (r) {
                p->auth_pending = 1;
                if (p->ctx->callbacks.bluetooth_authentication)
                    p->ctx->callbacks.bluetooth_authentication(p->ctx->callbacks.userdata, r->auth_data, r->pairing_method);
                aa__bluetooth_authentication_data__free_unpacked(r, NULL);
            }
        }
        break;
    case HEADUNIT_SERVICE_MEDIA_PLAYBACK:
        if (id == 0x8002) {
            Aa__ServiceInput *r = aa__service_input__unpack(NULL, len, body);
            if (r) {
                if (p->ctx->callbacks.media_input)
                    p->ctx->callbacks.media_input(p->ctx->callbacks.userdata, r->action);
                aa__service_input__free_unpacked(r, NULL);
            }
        }
        break;
    case HEADUNIT_SERVICE_PHONE_STATUS:
        if (id == 0x8002) {
            Aa__PhoneStatusInput *r = aa__phone_status_input__unpack(NULL, len, body);
            if (r) {
                if (r->input && p->ctx->callbacks.phone_input)
                    p->ctx->callbacks.phone_input(p->ctx->callbacks.userdata, r->input->action, r->number, r->caller_id);
                aa__phone_status_input__free_unpacked(r, NULL);
            }
        }
        break;
    case HEADUNIT_SERVICE_NAVIGATION:
        if (id == 0x8001 || id == 0x8002) {
            p->navigation_active = id == 0x8001;
            if (p->ctx->callbacks.navigation_focus)
                p->ctx->callbacks.navigation_focus(p->ctx->callbacks.userdata, p->navigation_active);
        }
        break;
    case HEADUNIT_SERVICE_MICROPHONE:
        if (id == 0x8006) {
            Aa__MicrophoneResponse *r = aa__microphone_response__unpack(NULL, len, body);
            if (r) {
                if (r->status == 0 && p->mic_requested) {
                    p->mic_active = 1;
                    p->mic_session = r->session;
                    if (p->ctx->callbacks.microphone_configure)
                        p->ctx->callbacks.microphone_configure(p->ctx->callbacks.userdata, &p->mic_config);
                } else {
                    stop_microphone(p);
                }
                aa__microphone_response__free_unpacked(r, NULL);
            }
        } else if (id == MSG_AV_MEDIA_TS && p->mic_active) {
            const uint8_t *data;
            size_t size;
            uint64_t pts;
            if (aa_parse_media(id, body, len, &pts, &data, &size) == 0) {
                if (p->ctx->callbacks.microphone_data)
                    p->ctx->callbacks.microphone_data(p->ctx->callbacks.userdata, data, size, pts);
                Aa__AvMediaAck ack = AA__AV_MEDIA_ACK__INIT;
                ack.session = p->mic_session;
                ack.value = 1;
                if (send_pb(p, ch, 0, MSG_AV_MEDIA_ACK, &ack.base) != 0)
                    fail(p, "could not acknowledge microphone data");
            }
        }
        break;
    default:
        break;
    }
}

static void
pump_commands(phone_session *p)
{
    headunit_packet *packet;
    while ((packet = headunit_pop_command(p->ctx))) {
        unsigned ch = p->service_ch[packet->service];
        int send = ch && (atomic_load(&p->ctx->services) & (1u << packet->service));
        if (packet->service == HEADUNIT_SERVICE_BLUETOOTH && packet->id == 0x8004) {
            send = send && p->auth_pending && (p->major > 1 || (p->major == 1 && p->minor >= 5));
            if (send)
                p->auth_pending = 0;
        }

        if (packet->service == HEADUNIT_SERVICE_MICROPHONE && send) {
            Aa__MicrophoneRequest *rq = aa__microphone_request__unpack(NULL, packet->len, packet->data);
            if (rq) {
                if (rq->open) {
                    send = !p->mic_requested;
                    p->mic_requested = 1;
                    p->mic_deadline = g_get_monotonic_time() + 30000000;
                } else {
                    stop_microphone(p);
                }
                aa__microphone_request__free_unpacked(rq, NULL);
            }
        }

        if (packet->service == HEADUNIT_SERVICE_NAVIGATION && !p->navigation_active)
            send = 0;

        if (send) {
            uint8_t *msg = malloc(packet->len + 2);
            if (!msg) {
                fail(p, "out of memory");
            } else {
                aa_write_be16(msg, packet->id);
                memcpy(msg + 2, packet->data, packet->len);
                if (aa_send_fragmented_message(p->t, p->tls, ch, 0, msg, packet->len + 2) != 0)
                    fail(p, "could not send service message");
                free(msg);
            }
        }

        free(packet->data);
        free(packet);
        if (is_session_finished(p))
            break;
    }

    if (p->mic_requested && p->mic_deadline && (uint64_t)g_get_monotonic_time() >= p->mic_deadline) {
        Aa__MicrophoneRequest rq = AA__MICROPHONE_REQUEST__INIT;
        rq.has_open = 1;
        rq.open = 0;
        send_pb(p, p->service_ch[HEADUNIT_SERVICE_MICROPHONE], 0, 0x8005, &rq.base);
        stop_microphone(p);
    }
}

static void
dispatch(phone_session *p, uint8_t ch, uint16_t id, const uint8_t *body, size_t blen)
{
    if (ch == 0) {
        switch (id) {
        case MSG_SERVICE_DISCOVERY_RESP:
            handle_sdr_response(p, body, blen);
            break;
        case MSG_PING_REQUEST: {
            Aa__PingRequest *rq = aa__ping_request__unpack(NULL, blen, body);
            if (!rq || !rq->has_timestamp) {
                if (rq)
                    aa__ping_request__free_unpacked(rq, NULL);
                fail(p, "invalid PingRequest");
                return;
            }

            Aa__PingResponse resp = AA__PING_RESPONSE__INIT;
            resp.timestamp = rq->timestamp;
            aa__ping_request__free_unpacked(rq, NULL);

            if (send_pb(p, CH_CONTROL, 0, MSG_PING_RESPONSE, &resp.base) != 0)
                fail(p, "could not send PingResponse");
            break;
        }
        case MSG_AUDIO_FOCUS_RESPONSE: {
            Aa__AudioFocusResponse *r = aa__audio_focus_response__unpack(NULL, blen, body);
            if (r) {
                apply_audio_focus(p, r->focus_state);
                aa__audio_focus_response__free_unpacked(r, NULL);
            }
            break;
        }
        case MSG_SHUTDOWN_REQUEST: {
            g_debug("Shutdown request from head unit");
            aa_send_shutdown_response(p->t, p->tls, 0, AA_SEND_FRAGMENTED);
            p->done = 1;
            break;
        }
        case MSG_SHUTDOWN_RESPONSE:
            g_debug("   shutdown response");
            p->done = 1;
            break;
        default:
            aa_hexdump("   control: ", body, blen, 64);
            break;
        }
        return;
    }

    if (id == MSG_CHANNEL_OPEN_RESPONSE) {
        Aa__ChannelOpenResponse *r = aa__channel_open_response__unpack(NULL, blen, body);
        int ok = r && r->status == 0;
        if (r)
            aa__channel_open_response__free_unpacked(r, NULL);
        if (ok)
            channel_opened(p, ch);
        else if (p->kind[ch] == K_VIDEO)
            fail(p, "video channel rejected");
        return;
    }

    switch (p->kind[ch]) {
    case K_VIDEO:
        handle_video_msg(p, id, body, blen);
        break;
    case K_INPUT:
        if (id == MSG_KEY_BINDING_RESPONSE) {
            Aa__KeyBindingResponse *r = aa__key_binding_response__unpack(NULL, blen, body);
            g_debug("   key binding response: %d", r ? r->status : -1);
            if (r)
                aa__key_binding_response__free_unpacked(r, NULL);
        } else if (id == MSG_INPUT_EVENT) {
            log_input(p, body, blen);
        }
        break;
    case K_SENSOR:
        if (id == MSG_SENSOR_START_RESPONSE)
            g_debug("   sensor start response");
        else if (id == MSG_SENSOR_EVENT)
            handle_sensors(p, body, blen);
        break;
    case K_SERVICE:
        handle_service(p, ch, id, body, blen);
        break;
    case K_AUDIO_OUT:
        audio_msg(p, ch, id, body, blen);
        break;
    default:
        aa_hexdump("   other: ", body, blen, 32);
        break;
    }
}

static void
on_frame(const aa_frame *f, void *u)
{
    phone_session *p = u;
    const uint8_t *pl = f->payload;

    if (is_session_finished(p))
        return;

    p->handshake_activity = g_get_monotonic_time();
    switch (p->st) {
    case P_VERSION: {
        if (f->channel != 0 || !aa_is_message(f, MSG_VERSION_REQUEST, 6)) {
            fail(p, "expected VERSION_REQUEST");
            return;
        }

        p->major = aa_read_be16(pl + 2);
        p->minor = aa_read_be16(pl + 4);
        atomic_store(&p->ctx->protocol_version, ((unsigned)p->major << 16) | p->minor);
        int legacy = p->major < 1 || (p->major == 1 && p->minor <= 7);
        uint8_t version_response[8] = { 0 };
        aa_write_be16(version_response, MSG_VERSION_RESPONSE);
        aa_write_be16(version_response + 2, legacy ? 1 : 6);
        aa_write_be16(version_response + 4, legacy ? 7 : 1);
        g_debug("<- version request %u.%u, answering %s",
                p->major, p->minor, legacy ? "1.7" : "6.1");
        if (aa_send_plain_frame(p->t, 0, 0, version_response, sizeof version_response, AA_SEND_FRAGMENTED) != 0) {
            fail(p, "send failed");
            return;
        }

        p->st = P_HANDSHAKE;
        break;
    }
    case P_HANDSHAKE: {
        const char *error;
        int rc = aa_process_handshake(p->t, p->tls, f, AA_SEND_FRAGMENTED, &error);
        if (rc < 0) {
            fail(p, error);
            return;
        }

        if (rc == 1)
            p->st = P_AUTH;

        break;
    }
    case P_AUTH: {
        if (!aa_is_message(f, MSG_AUTH_COMPLETE, 2)) {
            fail(p, "expected AUTH_COMPLETE");
            return;
        }

        Aa__AuthCompleteIndication *auth = aa__auth_complete_indication__unpack(NULL, f->payload_len - 2, pl + 2);
        int status = auth && auth->has_status ? auth->status : HEADUNIT_ERR_PROTO;
        if (auth)
            aa__auth_complete_indication__free_unpacked(auth, NULL);

        if (status != 0) {
            g_warning("head unit rejected authentication: %d", status);
            if (p->ctx->callbacks.authentication_failed)
                p->ctx->callbacks.authentication_failed(p->ctx->callbacks.userdata, status);
            fail(p, "authentication rejected");
            return;
        }

        g_debug("<- auth complete, sending service discovery request");
        if (send_sdr_request(p) != 0) {
            fail(p, "send failed");
            return;
        }

        p->st = P_RUN;
        break;
    }
    case P_RUN: {
        aa_message message;
        size_t plain_len;
        aa_receive_result result = aa_receive_message(p->tls, f, p->reasm, G_N_ELEMENTS(p->reasm), &message, &plain_len);

        const char *error = aa_receive_error(result);
        if (error) {
            fail(p, error);
            return;
        }

        if (result == AA_RECEIVE_PLAIN) {
            aa_hexdump("<- plain frame: ", pl, f->payload_len, 32);
            break;
        }

        aa_reassembly *r = &p->reasm[f->channel];
        if (result == AA_RECEIVE_INCOMPLETE)
            break;

        if (result == AA_RECEIVE_SHORT) {
            aa_reassembly_reset(r);
            break;
        }

        uint16_t id = message.id;
        if (!is_frequent_message(p, f->channel, id))
            g_debug("<- ch=%u msg 0x%04x (%zu body bytes)", message.channel, id, message.len);
        dispatch(p, message.channel, id, message.body, message.len);
        aa_reassembly_reset(r);
        break;
    }
    default:
        break;
    }
}

int
aa_phone_run(HeadunitContext *ctx, aa_tls *tls)
{
    phone_session p = {
        .ctx = ctx,
        .t = ctx->transport,
        .tls = tls,
        .st = P_VERSION,
        .max_unacked = 1,
        .name = ctx->options.name,
        .video_config = {
            .codec = HEADUNIT_VIDEO_H264,
            .width = 1280,
            .height = 720,
            .fps = 30
        }
    };

    uint8_t buf[4096];
    aa_decoder *dec = aa_decoder_new();
    int lost = 0;
    if (!dec)
        return HEADUNIT_ERR_NOMEM;

    p.handshake_activity = g_get_monotonic_time();

    while (!is_session_finished(&p) && !atomic_load(&ctx->stop)) {
        if (!p.discovery_seen && ctx->options.handshake_timeout_ms &&
            g_get_monotonic_time() - p.handshake_activity >
            (uint64_t)ctx->options.handshake_timeout_ms * 1000) {
            fail(&p, "head unit handshake timed out");
            break;
        }

        int r = p.t->ops->read(p.t, buf, sizeof buf, 5);
        if (r < 0) {
            lost = 1;
            break;
        }

        if (r > 0)
            aa_decoder_feed(dec, buf, (size_t)r, on_frame, &p);

        if (!is_session_finished(&p)) {
            pump_live(&p);
            pump_audio(&p);
            pump_commands(&p);
        }
    }

    if (p.st == P_RUN && !p.done && !lost) {
        audio_stop(&p, &p.aud);
        audio_stop(&p, &p.guidance);
        aa_send_audio_focus(p.t, p.tls, 4, AA_SEND_FRAGMENTED);
        if (aa_send_shutdown_request(p.t, p.tls, AA_SEND_FRAGMENTED) == 0)
            aa_wait_shutdown(p.t, dec, on_frame, &p, &p.done, 200, 10);
    }

    free_packet(p.guidance_pending);
    atomic_store(&ctx->guidance_ready, 0);
    stop_microphone(&p);
    unsigned services = atomic_exchange(&ctx->services, 0);
    if (ctx->callbacks.service) {
        for (unsigned i = 0; i < HEADUNIT_SERVICE_COUNT; i++)
            if (services & (1u << i))
                ctx->callbacks.service(ctx->callbacks.userdata, i, 0);
    }

    g_free(p.car_address);
    atomic_store(&ctx->video_ready, 0);
    atomic_store(&ctx->audio_ready, 0);
    aa_decoder_free(dec);
    aa_reassembly_clear(p.reasm, G_N_ELEMENTS(p.reasm));

    if (p.live_pending) {
        free(p.live_pending->data);
        free(p.live_pending);
    }

    if (atomic_load(&ctx->stop))
        return HEADUNIT_OK;

    return p.st == P_FAILED ? HEADUNIT_ERR_PROTO : lost ? HEADUNIT_ERR_IO : HEADUNIT_OK;
}
