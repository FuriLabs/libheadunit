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

int
headunit_wireless_negotiate(int fd, int timeout_ms, headunit_wireless_info *info)
{
    if (fd < 0 || timeout_ms <= 0 || !info)
        return HEADUNIT_ERR_INVALID;

    memset(info, 0, sizeof *info);
    headunit_wireless_info result = { 0 };
    int64_t deadline = (g_get_monotonic_time() / 1000) + timeout_ms;
    int version_sent = 0, requested = 0, have_endpoint = 0, have_credentials = 0;
    int rc = HEADUNIT_ERR_IO;

    uint8_t *body = malloc(UINT16_MAX);
    if (!body)
        return HEADUNIT_ERR_NOMEM;

    while (!have_endpoint || !have_credentials) {
        uint8_t header[4];
        rc = transfer(fd, header, sizeof header, 0, deadline);
        if (rc != HEADUNIT_OK)
            goto out;

        size_t len = aa_read_be16(header);
        unsigned type = aa_read_be16(header + 2);
        rc = transfer(fd, body, len, 0, deadline);
        if (rc != HEADUNIT_OK)
            goto out;

        if (type == 4 && !version_sent) {
            rc = send_message(fd, 5, body, len, deadline);
            if (rc != HEADUNIT_OK)
                goto out;
            version_sent = 1;
        } else if (type == 1) {
            Aa__WirelessEndpoint *p = aa__wireless_endpoint__unpack(NULL, len, body);
            if (!is_valid_endpoint(p, &result)) {
                if (p)
                    aa__wireless_endpoint__free_unpacked(p, NULL);
                rc = HEADUNIT_ERR_PROTO;
                goto out;
            }

            strcpy(result.ip, p->ip);
            result.port = (uint16_t)p->port;
            aa__wireless_endpoint__free_unpacked(p, NULL);
            have_endpoint = 1;
            if (!requested) {
                rc = send_message(fd, 2, NULL, 0, deadline);
                if (rc != HEADUNIT_OK)
                    goto out;

                requested = 1;
            }
        } else if (type == 3) {
            Aa__WirelessCredentials *p = aa__wireless_credentials__unpack(NULL, len, body);
            if (!is_valid_credentials(p, &result)) {
                if (p)
                    aa__wireless_credentials__free_unpacked(p, NULL);
                rc = HEADUNIT_ERR_PROTO;
                goto out;
            }

            strcpy(result.ssid, p->ssid);
            strcpy(result.password, p->password);
            OPENSSL_cleanse(p->password, strlen(p->password));
            aa__wireless_credentials__free_unpacked(p, NULL);
            have_credentials = 1;
        }
    }

    Aa__WirelessStatus status = AA__WIRELESS_STATUS__INIT;
    status.ip = result.ip;
    status.port = result.port;
    status.status = 0;
    size_t len = aa__wireless_status__pack(&status, body);

    rc = send_message(fd, 7, body, len, deadline);
    if (rc == HEADUNIT_OK)
        *info = result;
out:
    OPENSSL_cleanse(body, UINT16_MAX);
    OPENSSL_cleanse(&result, sizeof result);
    free(body);
    return rc;
}
