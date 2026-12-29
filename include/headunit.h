/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#ifndef HEADUNIT_H
#define HEADUNIT_H

#include <stddef.h>
#include <stdint.h>

#define HEADUNIT_OK 0
#define HEADUNIT_ERR_IO (-1)
#define HEADUNIT_ERR_PROTO (-2)
#define HEADUNIT_ERR_STATE (-3)
#define HEADUNIT_ERR_NOMEM (-4)
#define HEADUNIT_ERR_AGAIN (-5)
#define HEADUNIT_ERR_INVALID (-6)

typedef enum {
    HEADUNIT_VIDEO_H264 = 1
} headunit_video_codec;

typedef struct {
    uint32_t top;
    uint32_t bottom;
    uint32_t left;
    uint32_t right;
} headunit_insets;

typedef enum {
    HEADUNIT_TOUCH_SOURCE_AUTO,
    HEADUNIT_TOUCH_SOURCE_VISIBLE,
    HEADUNIT_TOUCH_SOURCE_PANEL,
    HEADUNIT_TOUCH_SOURCE_FRAME
} headunit_touch_source;

typedef struct {
    int override_margins;
    headunit_insets margins;
    headunit_touch_source touch_source;
} headunit_screen_adjust;

typedef struct {
    headunit_video_codec codec;
    uint16_t width, height;
    uint8_t fps;
    uint32_t dpi;
    headunit_insets margins;
    headunit_insets content_insets;
    headunit_insets stable_content_insets;
    uint32_t display_id;
} headunit_video_config;

typedef struct {
    void *ctx;
    int (*configure)(void *ctx, const headunit_video_config *cfg);
    int (*push)(void *ctx, const uint8_t *data, size_t len, uint64_t pts_us);
    void (*stop)(void *ctx);
} headunit_video_sink;

typedef enum {
    HEADUNIT_DEVICE_NONE,
    HEADUNIT_DEVICE_ANDROID,
    HEADUNIT_DEVICE_APPLE
} headunit_device_kind;

typedef struct {
    headunit_device_kind kind;
    uint16_t vid, pid;
    int already_accessory;
} headunit_device_info;

typedef enum {
    HEADUNIT_AUDIO_MEDIA,
    HEADUNIT_AUDIO_SPEECH,
    HEADUNIT_AUDIO_SYSTEM,
    HEADUNIT_AUDIO_KIND_COUNT
} headunit_audio_kind;

typedef enum {
    HEADUNIT_AUDIO_PCM_S16 = 1,
    HEADUNIT_AUDIO_AAC_LC = 2,
    HEADUNIT_AUDIO_AAC_LC_ADTS = 4
} headunit_audio_codec;

typedef struct {
    headunit_audio_codec codec;
    uint32_t sample_rate;
    uint8_t channels;
} headunit_audio_config;

typedef struct {
    void *ctx;
    int (*configure)(void *ctx, const headunit_audio_config *cfg);
    int (*push)(void *ctx, const uint8_t *data, size_t len, uint64_t pts_us);
    void (*stop)(void *ctx);
} headunit_audio_sink;

typedef enum {
    HEADUNIT_TOUCH_DOWN,
    HEADUNIT_TOUCH_MOVE,
    HEADUNIT_TOUCH_UP
} headunit_touch_action;

typedef struct {
    headunit_touch_action action;
    uint8_t pointer_id;
    uint16_t x, y; /**< in video-config pixel coordinates */
} headunit_touch_event;

typedef struct {
    uint32_t keycode; /**< Android keycode space */
    int down;
    uint32_t metastate;
    int longpress;
} headunit_key_event;

typedef struct {
    uint32_t keycode;
    int32_t value;
    int relative;
} headunit_axis_event;

typedef enum {
    HEADUNIT_SENSOR_NIGHT_MODE,
    HEADUNIT_SENSOR_DRIVING_STATUS,
    HEADUNIT_SENSOR_LOCATION
} headunit_sensor_kind;

typedef struct {
    headunit_sensor_kind kind;
    union {
        int night;
        uint32_t driving_status; /**< bitmask, protocol-defined */
        struct {
            int32_t lat_e7, lon_e7;
        } location;
    } v;
} headunit_sensor_event;

typedef struct {
    int level; /**< percent, -1 if unavailable */
    int range_km; /**< -1 if unavailable */
    int low;
    int electric;
} headunit_energy_status;

typedef enum {
    HEADUNIT_SERVICE_BLUETOOTH,
    HEADUNIT_SERVICE_MEDIA_PLAYBACK,
    HEADUNIT_SERVICE_PHONE_STATUS,
    HEADUNIT_SERVICE_NAVIGATION,
    HEADUNIT_SERVICE_MICROPHONE,
    HEADUNIT_SERVICE_COUNT
} headunit_service;

typedef struct {
    int state;
    const char *source;
    unsigned position_seconds;
    int shuffle;
    int repeat;
    int repeat_one;
} headunit_playback_status;

typedef struct {
    const char *title;
    const char *artist;
    const char *album;
    const char *playlist;
    unsigned duration_seconds;
    const uint8_t *art;
    size_t art_len; /**< PNG, at most 256x256 */
} headunit_playback_metadata;

typedef struct {
    int state;
    unsigned duration_seconds;
    const char *number;
    const char *name;
    const char *number_type;
    const uint8_t *thumbnail;
    size_t thumbnail_len;
} headunit_call;

typedef struct {
    int minimum_interval_ms;
    int image;
    int image_width;
    int image_height;
    int image_depth;
} headunit_navigation_config;

typedef struct {
    int shape;
    int highlighted;
} headunit_lane_direction;

typedef struct {
    const headunit_lane_direction *directions;
    size_t n_directions;
} headunit_navigation_lane;

typedef struct {
    int maneuver;
    int roundabout_exit;
    int angle;
    const char *road;
    const char *cue;
    const headunit_navigation_lane *lanes;
    size_t n_lanes;
} headunit_navigation_step;

typedef struct {
    int meters, units;
    const char *display_value;
    int seconds;
} headunit_navigation_distance;

typedef struct {
    const headunit_navigation_step *steps;
    size_t n_steps;
    const char *destination;
    const char *current_road;
    headunit_navigation_distance next;
    headunit_navigation_distance remaining;
    int legacy_side;
    int legacy_event;
    int legacy_display_distance_e3;
    const uint8_t *legacy_image;
    size_t legacy_image_len;
} headunit_navigation_update;

typedef struct {
    int distance_meters;
    int arrival_energy_wh;
    int seconds;
} headunit_energy_forecast;

typedef struct headunit_context HeadunitContext;

typedef enum {
    HEADUNIT_ROLE_RECEIVER,
    HEADUNIT_ROLE_PHONE
} headunit_role;

typedef enum {
    HEADUNIT_STATE_IDLE,
    HEADUNIT_STATE_CONNECTING,
    HEADUNIT_STATE_ACTIVE,
    HEADUNIT_STATE_CLOSED,
    HEADUNIT_STATE_FAILED
} headunit_state;

typedef struct {
    char ip[256];
    uint16_t port;
    char ssid[33];
    char password[65];
    char bssid[18];
    int security_mode;
    int access_point_type;
} headunit_wireless_info;

typedef struct {
    const char *uuid; /**< stable per installation */
    const char *serial;
    const char *bluetooth_name;
    const char *bluetooth_address;
} headunit_wireless_identity;

typedef struct {
    headunit_role role;
    const char *cert_path;
    const char *key_path;
    const char *ca_path;          /**< NULL uses the system trust store */
    int insecure_accept_any_cert;
    const char *name;
    unsigned video_height; /**< receiver: 480, 720 (default), 1080 */
    int enable_audio;      /**< phone: send 48 kHz S16LE stereo */
    int push_video_focus;
    uint32_t driving_status; /**< receiver: protocol bitmask, supplied by host */
    int night_mode;
    const char *bluetooth_address; /**< phone Bluetooth address, NULL disables pairing */
    int enable_guidance;
    int enable_aac;
    int voice_key_microphone; /**< automatic microphone toggling */
    unsigned handshake_timeout_ms; /**< zero uses the default timeout */
} headunit_options;

typedef struct {
    void *userdata;
    headunit_video_sink video;                            /**< receiver */
    headunit_audio_sink audio[HEADUNIT_AUDIO_KIND_COUNT]; /**< receiver */
    void (*state)(void *, headunit_state);
    void (*touch)(void *, const headunit_touch_event *);
    void (*key)(void *, const headunit_key_event *);
    void (*video_ready)(void *, const headunit_video_config *); /**< phone */
    void (*audio_ready)(void *, const headunit_audio_config *); /**< phone */
    void (*keyframe)(void *);                                   /**< request IDR with SPS/PPS */
    void (*authentication_failed)(void *, int status);
    void (*video_stopped)(void *);
    void (*video_layout)(void *, const headunit_video_config *);
    void (*screen_reported)(void *, const headunit_video_config *, unsigned touch_width, unsigned touch_height);
    void (*car_identified)(void *, const char *make, const char *model,
                           const char *headunit_make, const char *headunit_model);
    void (*video_focus)(void *, int mode);
    void (*axis)(void *, const headunit_axis_event *);
    void (*sensor)(void *, const headunit_sensor_event *);
    void (*energy_source)(void *, int electric, int combustion);
    void (*energy)(void *, const headunit_energy_status *);
    void (*service)(void *, headunit_service, int available);
    void (*bluetooth_pairing)(void *, int status, int already_paired, const char *address);
    void (*bluetooth_authentication)(void *, const char *data, int method);
    void (*media_input)(void *, int action);
    void (*phone_input)(void *, int action, const char *number, const char *name);
    void (*navigation_config)(void *, const headunit_navigation_config *);
    void (*navigation_focus)(void *, int active);
    void (*microphone_configure)(void *, const headunit_audio_config *);
    void (*microphone_data)(void *, const uint8_t *, size_t, uint64_t pts_us);
    void (*microphone_stopped)(void *);
    void (*audio_stream_ready)(void *, headunit_audio_kind, const headunit_audio_config *);
    void (*audio_stream_stopped)(void *, headunit_audio_kind);
    void (*audio_gain)(void *, headunit_audio_kind, double gain);
    void (*guidance_available)(void *, int available);
} headunit_callbacks;

/**
 * Allocate a single-use session context.
 *
 * @param options Session configuration
 * @param callbacks Optional application callbacks
 * @return A context, or NULL on failure
 */
HeadunitContext *
headunit_init(const headunit_options *options, const headunit_callbacks *callbacks);

/**
 * Attach an existing descriptor before running the session.
 *
 * @param ctx Session context
 * @param fd Connected stream socket or configured accessory device
 * @param threaded_reader Nonzero for blocking accessory devices
 * @return HEADUNIT_OK or a negative error code
 */
int
headunit_connect_fd(HeadunitContext *ctx, int fd, int threaded_reader);

/**
 * Connect to a TCP endpoint and attach its socket.
 *
 * @param ctx Session context
 * @param host Remote hostname or address
 * @param port Remote TCP port
 * @param timeout_ms Connection timeout in milliseconds
 * @return HEADUNIT_OK or a negative error code
 */
int
headunit_connect_tcp(HeadunitContext *ctx, const char *host, int port, int timeout_ms);

/**
 * Accept a TCP connection and attach its socket.
 *
 * @param ctx Session context
 * @param port Local TCP port
 * @param timeout_ms Accept timeout in milliseconds
 * @param any_addr Nonzero to bind all interfaces or zero for loopback
 * @return HEADUNIT_OK or a negative error code
 */
int
headunit_listen_tcp(HeadunitContext *ctx, int port, int timeout_ms, int any_addr);

/**
 * Scan the USB host bus
 *
 * @param vid Vendor filter, or zero for any vendor
 * @param info Output device information
 * @return 1 if found, 0 if none, or a negative error
 */
int
headunit_detect_usb(uint16_t vid, headunit_device_info *info);

/**
 * Attach an external Android phone via USB host AOAP (receiver only).
 *
 * @param ctx Session context
 * @param vid Vendor filter, or zero for any vendor
 * @param timeout_ms Accessory re-enumeration timeout in milliseconds
 * @param no_reset Nonzero to skip resetting an existing accessory
 * @return HEADUNIT_OK or a negative error code
 */
int
headunit_connect_usb(HeadunitContext *ctx, uint16_t vid, int timeout_ms, int no_reset);

/**
 * Negotiate wireless Android Auto over an existing RFCOMM socket.
 *
 * @param fd Connected RFCOMM socket
 * @param timeout_ms Negotiation I/O timeout in milliseconds
 * @param info Output Wi-Fi credentials and TCP endpoint
 * @return HEADUNIT_OK or a negative error code
 */
int
headunit_wireless_negotiate(int fd, int timeout_ms, headunit_wireless_info *info);

/**
 * Negotiate WPP with a stable phone identity.
 *
 * @param fd Connected RFCOMM socket
 * @param timeout_ms Negotiation deadline
 * @param identity Phone identity
 * @param info Output access point and endpoint
 * @return HEADUNIT_OK or a negative error code
 */
int
headunit_wireless_negotiate_full(int fd, int timeout_ms, const headunit_wireless_identity *identity,
                                 headunit_wireless_info *info);

/**
 * Report the result of joining the car's Wi-Fi network over RFCOMM.
 *
 * @param fd Connected RFCOMM socket
 * @param status WPP status (zero on success)
 * @param timeout_ms I/O deadline
 * @return HEADUNIT_OK or a negative error code
 */
int
headunit_wireless_connect_status(int fd, int status, int timeout_ms);

/**
 * Send a keepalive and handle incoming WPP pings.
 *
 * @param fd Connected RFCOMM socket
 * @param timeout_ms I/O and polling deadline
 * @return HEADUNIT_OK or a negative error code
 */
int
headunit_wireless_keepalive(int fd, int timeout_ms);

/**
 * Run the session until stop, disconnect or error.
 *
 * @param ctx Session context with an attached transport
 * @return HEADUNIT_OK or a negative error code
 */
int
headunit_run(HeadunitContext *ctx);

/**
 * Request session termination from any thread.
 *
 * @param ctx Session context
 */
void
headunit_stop(HeadunitContext *ctx);

/**
 * Release the session and owned resources after all callers have joined.
 *
 * @param ctx Session context, or NULL
 */
void
headunit_cleanup(HeadunitContext *ctx);

/**
 * Read the current session state.
 *
 * @param ctx Session context
 * @return Current state, or HEADUNIT_STATE_FAILED for NULL
 */
headunit_state
headunit_get_state(const HeadunitContext *ctx);

/**
 * Queue a complete Annex B H.264 access unit after video_ready.
 *
 * @param ctx Phone-role session context
 * @param data Encoded access unit
 * @param len Length in bytes
 * @return HEADUNIT_OK, HEADUNIT_ERR_AGAIN if not queued, or another negative error
 */
int
headunit_send_video(HeadunitContext *ctx, const uint8_t *data, size_t len);

/**
 * Override screen margins and the touch coordinate source.
 *
 * @param ctx Phone-role session
 * @param adjust Adjustment, or NULL to restore the head unit's layout
 * @return HEADUNIT_OK or a negative error code
 */
int
headunit_set_screen_adjust(HeadunitContext *ctx, const headunit_screen_adjust *adjust);

/**
 * Queue PCM audio after audio_ready.
 *
 * @param ctx Phone-role session context
 * @param data PCM samples
 * @param len Length in bytes
 * @return HEADUNIT_OK, HEADUNIT_ERR_AGAIN if not queued, or another negative error
 */
int
headunit_send_audio(HeadunitContext *ctx, const uint8_t *data, size_t len);

/**
 * Queue audio for a negotiated phone-side stream.
 * @param ctx Phone-role session
 * @param kind Media or speech (navigation guidance)
 * @param data PCM samples or a raw AAC access unit for a negotiated AAC stream
 * @param len Number of bytes
 * @return HEADUNIT_OK or a negative error code
 */
int
headunit_send_audio_kind(HeadunitContext *ctx, headunit_audio_kind kind,
                         const uint8_t *data, size_t len);

/**
 * Queue a touch event for the connected phone.
 *
 * @param ctx Receiver-role session context
 * @param event Touch event to copy
 * @return HEADUNIT_OK or a negative error code
 */
int
headunit_send_touch(HeadunitContext *ctx, const headunit_touch_event *event);

/**
 * Queue a key event for the connected phone.
 *
 * @param ctx Receiver-role session context
 * @param event Key event to copy
 * @return HEADUNIT_OK or a negative error code
 */
int
headunit_send_key(HeadunitContext *ctx, const headunit_key_event *event);

/**
 * Queue a Bluetooth authentication result after the car supplies its passkey.
 *
 * @param ctx Phone-role session
 * @param match Nonzero if the pairing data agrees with the local Bluetooth stack
 * @return HEADUNIT_OK or a negative error code
 */
int
headunit_bluetooth_authenticate(HeadunitContext *ctx, int match);

/**
 * Queue playback state or metadata on the vehicle media status service.
 *
 * @param ctx Phone-role session
 * @param status Current playback state
 * @return HEADUNIT_OK or a negative error code
 */
int
headunit_update_playback(HeadunitContext *ctx, const headunit_playback_status *status);

/**
 * Update media playback metadata on the head unit.
 *
 * @param ctx Headunit context
 * @param metadata Current playback metadata
 * @return HEADUNIT_OK on success, or an error code on failure
 */
int
headunit_update_metadata(HeadunitContext *ctx, const headunit_playback_metadata *metadata);

/**
 * Queue the current call list.
 *
 * @param ctx Phone-role session
 * @param calls Array of calls, or NULL when count is zero
 * @param count Number of calls
 * @param signal_strength Signal strength, or -1 if unknown
 * @return HEADUNIT_OK or a negative error code
 */
int
headunit_update_calls(HeadunitContext *ctx, const headunit_call *calls, size_t count, int signal_strength);

/**
 * Open or close the vehicle microphone.
 *
 * @param ctx Phone-role session
 * @param open Nonzero to open the microphone
 * @return HEADUNIT_OK or a negative error code
 */
int
headunit_set_microphone(HeadunitContext *ctx, int open);

/**
 * Set navigation status.
 *
 * @param ctx Phone-role session
 * @param status Navigation state
 * @return HEADUNIT_OK or a negative error code
 */
int
headunit_set_navigation_status(HeadunitContext *ctx, int status);

/**
 * Queue turn-by-turn guidance for the head unit's native cluster.
 *
 * @param ctx Phone-role session
 * @param update Current steps and distances, copied before returning
 * @return HEADUNIT_OK or a negative error code
 */
int
headunit_update_navigation(HeadunitContext *ctx, const headunit_navigation_update *update);

/**
 * Send an electric vehicle battery energy forecas in (absolute Wh.
 *
 * @param ctx Phone-role session
 * @param next_stop Forecast at destination
 * @param empty Forecast at empty battery
 * @return HEADUNIT_OK or a negative error code
 */
int
headunit_update_energy_forecast(HeadunitContext *ctx, const headunit_energy_forecast *next_stop,
                                const headunit_energy_forecast *empty);

#endif
