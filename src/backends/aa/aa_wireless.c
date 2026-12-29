/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#define _POSIX_C_SOURCE 200809L

#include "headunit.h"

#include "aa/aa_utils.h"
#include "aa_control.pb-c.h"

#include <glib.h>
#include <poll.h>
#include <sys/socket.h>
#include <openssl/crypto.h>

static int
is_valid_endpoint(const Aa__WirelessEndpoint *endpoint, const headunit_wireless_info *result)
{
    return endpoint && endpoint->ip && *endpoint->ip &&
           strlen(endpoint->ip) < sizeof(result->ip) &&
           endpoint->port && endpoint->port <= UINT16_MAX;
}

static int
is_valid_credentials(const Aa__WirelessCredentials *credentials, const headunit_wireless_info *result)
{
    return credentials && credentials->ssid && *credentials->ssid && credentials->password &&
           strlen(credentials->ssid) < sizeof(result->ssid) &&
           strlen(credentials->password) < sizeof(result->password);
}

static int
transfer(int fd, uint8_t *data, size_t len, int writing, int64_t deadline)
{
    while (len) {
        int64_t left = deadline - (g_get_monotonic_time() / 1000);
        if (left <= 0)
            return HEADUNIT_ERR_IO;

        struct pollfd pfd = {
            .fd = fd,
            .events = writing ? POLLOUT : POLLIN
        };
        int rc = poll(&pfd, 1, (int)left);
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc <= 0)
            return HEADUNIT_ERR_IO;

        ssize_t n = writing ? send(fd, data, len, MSG_DONTWAIT | MSG_NOSIGNAL) : recv(fd, data, len, MSG_DONTWAIT);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (n <= 0)
            return HEADUNIT_ERR_IO;

        data += n;
        len -= (size_t)n;
    }

    return HEADUNIT_OK;
}

static int
send_message(int fd, unsigned type, uint8_t *data, size_t len, int64_t deadline)
{
    if (len > UINT16_MAX)
        return HEADUNIT_ERR_INVALID;

    uint8_t header[4];
    aa_write_be16(header, (uint16_t)len);
    aa_write_be16(header + 2, (uint16_t)type);
    int rc = transfer(fd, header, sizeof header, 1, deadline);
    return rc == HEADUNIT_OK ? transfer(fd, data, len, 1, deadline) : rc;
}

static int
send_pb(int fd, unsigned type, const ProtobufCMessage *msg, int64_t deadline)
{
    uint8_t body[1024];
    size_t len = protobuf_c_message_get_packed_size(msg);
    if (len > sizeof body)
        return HEADUNIT_ERR_INVALID;

    protobuf_c_message_pack(msg, body);
    return send_message(fd, type, body, len, deadline);
}

static int
send_ping(int fd, int64_t deadline)
{
    Aa__WirelessPing ping = AA__WIRELESS_PING__INIT;
    ping.has_timestamp_ms = 1;
    ping.timestamp_ms = g_get_real_time() / 1000;
    return send_pb(fd, 8, &ping.base, deadline);
}

static int
read_message(int fd, uint8_t *body, size_t *len, unsigned *type, int64_t deadline)
{
    uint8_t header[4];
    int rc = transfer(fd, header, sizeof header, 0, deadline);
    if (rc != HEADUNIT_OK)
        return rc;

    *len = aa_read_be16(header);
    *type = aa_read_be16(header + 2);
    if (*len > 1024)
        return HEADUNIT_ERR_PROTO;

    return transfer(fd, body, *len, 0, deadline);
}

static int
wait_message(int fd, int timeout_ms)
{
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    int rc;

    while ((rc = poll(&pfd, 1, timeout_ms)) < 0 && errno == EINTR)
        continue;

    if (rc < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)))
        return -1;

    return rc;
}

int
headunit_wireless_negotiate_full(int fd, int timeout_ms, const headunit_wireless_identity *identity,
                                 headunit_wireless_info *info)
{
    if (fd < 0 || timeout_ms <= 0 || !info || !identity || !identity->uuid || !*identity->uuid)
        return HEADUNIT_ERR_INVALID;

    memset(info, 0, sizeof *info);
    headunit_wireless_info result = { 0 };
    int64_t deadline = g_get_monotonic_time() / 1000 + timeout_ms;
    int64_t last_ping = 0, version_at = 0;
    int requested = 0, have_endpoint = 0, have_credentials = 0;
    uint8_t body[1024];
    int rc = HEADUNIT_ERR_IO;

    while (!have_endpoint || !have_credentials) {
        int64_t now = g_get_monotonic_time() / 1000;
        if (now >= deadline)
            goto out;

        if (version_at && now - last_ping >= 1000) {
            rc = send_ping(fd, deadline);
            if (rc != HEADUNIT_OK)
                goto out;
            last_ping = now;
        }

        if (version_at && !requested && now - version_at >= 5000) {
            rc = send_message(fd, 1, NULL, 0, deadline);
            if (rc != HEADUNIT_OK)
                goto out;

            g_usleep(120000);
            rc = send_message(fd, 2, NULL, 0, deadline);
            if (rc != HEADUNIT_OK)
                goto out;

            requested = 1;
        }

        int ready = wait_message(fd, MIN(1000, deadline - now));
        if (ready < 0) {
            rc = HEADUNIT_ERR_IO;
            goto out;
        }

        if (!ready)
            continue;

        unsigned type;
        size_t len;
        rc = read_message(fd, body, &len, &type, deadline);
        if (rc != HEADUNIT_OK)
            goto out;

        if (type == 4) {
            Aa__WirelessVersionRequest *request = aa__wireless_version_request__unpack(NULL, len, body);
            if (!request) {
                rc = HEADUNIT_ERR_PROTO;
                goto out;
            }

            Aa__WirelessDeviceInfo device = AA__WIRELESS_DEVICE_INFO__INIT;
            device.uuid = (char *)identity->uuid;
            device.bluetooth_name = (char *)identity->bluetooth_name;
            device.bluetooth_address = (char *)identity->bluetooth_address;

            Aa__WirelessVersionResponse response = AA__WIRELESS_VERSION_RESPONSE__INIT;
            response.has_major = response.has_minor = response.has_status = response.has_channel_type = 1;
            response.major = request->major;
            response.minor = request->minor;
            response.channel_type = request->channel_type;
            response.serial = (char *)identity->serial;
            response.device = &device;

            rc = send_pb(fd, 5, &response.base, deadline);
            aa__wireless_version_request__free_unpacked(request, NULL);
            if (rc != HEADUNIT_OK)
                goto out;

            version_at = last_ping = g_get_monotonic_time() / 1000;
        } else if (type == 1 || type == 7) {
            Aa__WirelessEndpoint *endpoint = aa__wireless_endpoint__unpack(NULL, len, body);
            if (!is_valid_endpoint(endpoint, &result)) {
                if (endpoint)
                    aa__wireless_endpoint__free_unpacked(endpoint, NULL);
                rc = HEADUNIT_ERR_PROTO;
                goto out;
            }

            strcpy(result.ip, endpoint->ip);
            result.port = (uint16_t)endpoint->port;
            aa__wireless_endpoint__free_unpacked(endpoint, NULL);
            have_endpoint = 1;

            if (type == 1) {
                Aa__WirelessStatus response = AA__WIRELESS_STATUS__INIT;
                response.ip = result.ip;
                response.port = result.port;
                response.status = 0;
                rc = send_pb(fd, 7, &response.base, deadline);
                if (rc != HEADUNIT_OK)
                    goto out;

                g_usleep(120000);
            }

            if (!requested) {
                rc = send_message(fd, 2, NULL, 0, deadline);
                if (rc != HEADUNIT_OK)
                    goto out;
                requested = 1;
            }
        } else if (type == 3) {
            Aa__WirelessCredentials *credentials = aa__wireless_credentials__unpack(NULL, len, body);
            if (!is_valid_credentials(credentials, &result)) {
                if (credentials)
                    aa__wireless_credentials__free_unpacked(credentials, NULL);
                rc = HEADUNIT_ERR_PROTO;
                goto out;
            }

            strcpy(result.ssid, credentials->ssid);
            strcpy(result.password, credentials->password);
            if (credentials->bssid)
                g_strlcpy(result.bssid, credentials->bssid, sizeof result.bssid);

            result.security_mode = credentials->has_security_mode ? credentials->security_mode : 8;
            result.access_point_type = credentials->access_point_type;
            OPENSSL_cleanse(credentials->password, strlen(credentials->password));
            aa__wireless_credentials__free_unpacked(credentials, NULL);
            have_credentials = 1;
        } else if (type == 8) {
            rc = send_message(fd, 9, body, len, deadline);
            if (rc != HEADUNIT_OK)
                goto out;
        } else if (type == 10) {
            rc = HEADUNIT_ERR_PROTO;
            goto out;
        }
    }

    *info = result;
    rc = HEADUNIT_OK;
out:
    if (rc == HEADUNIT_OK && (!have_endpoint || !have_credentials))
        rc = HEADUNIT_ERR_IO;

    OPENSSL_cleanse(body, sizeof body);
    OPENSSL_cleanse(&result, sizeof result);
    return rc;
}

int
headunit_wireless_negotiate(int fd, int timeout_ms, headunit_wireless_info *info)
{
    /* Keep an installation specific identity */
    gchar *machine = NULL;
    if (!g_file_get_contents("/etc/machine-id", &machine, NULL, NULL))
        machine = g_strdup(g_get_host_name());

    gchar *uuid = g_compute_checksum_for_string(G_CHECKSUM_SHA256, machine, -1);
    headunit_wireless_identity identity = {
        .uuid = uuid,
        .serial = uuid,
        .bluetooth_name = g_get_host_name()
    };

    int rc = headunit_wireless_negotiate_full(fd, timeout_ms, &identity, info);

    g_free(uuid);
    g_free(machine);

    return rc;
}

int
headunit_wireless_connect_status(int fd, int status, int timeout_ms)
{
    if (fd < 0 || timeout_ms <= 0)
        return HEADUNIT_ERR_INVALID;

    Aa__WirelessConnectStatus msg = AA__WIRELESS_CONNECT_STATUS__INIT;
    msg.has_status = 1;
    msg.status = status;
    return send_pb(fd, 6, &msg.base, g_get_monotonic_time() / 1000 + timeout_ms);
}

int
headunit_wireless_keepalive(int fd, int timeout_ms)
{
    if (fd < 0 || timeout_ms <= 0)
        return HEADUNIT_ERR_INVALID;

    int64_t deadline = g_get_monotonic_time() / 1000 + timeout_ms;
    int rc = send_ping(fd, deadline);
    if (rc != HEADUNIT_OK)
        return rc;

    uint8_t body[1024];
    while (g_get_monotonic_time() / 1000 < deadline) {
        int ready = wait_message(fd, deadline - g_get_monotonic_time() / 1000);
        if (ready < 0)
            return HEADUNIT_ERR_IO;
        if (!ready)
            break;

        unsigned type;
        size_t len;
        rc = read_message(fd, body, &len, &type, deadline);
        if (rc != HEADUNIT_OK)
            return rc;
        if (type == 10)
            return HEADUNIT_ERR_PROTO;
        if (type == 8 && send_message(fd, 9, body, len, deadline) != HEADUNIT_OK)
            return HEADUNIT_ERR_IO;
    }

    return HEADUNIT_OK;
}
