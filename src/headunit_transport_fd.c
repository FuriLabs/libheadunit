/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#define _POSIX_C_SOURCE 200809L

#include "private/headunit_transport_fd.h"
#include "headunit.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SLICE_MS 100
#define RING_SIZE 65536

typedef struct {
    int fd, owns, threaded;
    atomic_int closed;
    pthread_t thr;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint8_t ring[RING_SIZE];
    size_t len;
    int eof;
} fd_transport_data;

static int
is_waiting_for_data(const fd_transport_data *p)
{
    return p->len == 0 && !p->eof && !atomic_load(&p->closed);
}

static int
is_retryable_error(int error)
{
    return error == EINTR || error == EAGAIN;
}

static int
next_slice(int timeout_ms, int waited)
{
    int slice = SLICE_MS;
    if (timeout_ms >= 0) {
        int left = timeout_ms - waited;
        if (left < 1)
            left = 1;
        if (left < slice)
            slice = left;
    }
    return slice;
}

static int
expired(int timeout_ms, int waited)
{
    return timeout_ms >= 0 && waited >= timeout_ms;
}

static void *
reader_main(void *arg)
{
    fd_transport_data *p = arg;
    uint8_t tmp[16384];
    int old;

    for (;;) {
        pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, &old);
        ssize_t n = read(p->fd, tmp, sizeof tmp);
        pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old);

        pthread_mutex_lock(&p->mu);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                pthread_mutex_unlock(&p->mu);
                continue;
            }

            p->eof = 1;
            pthread_cond_broadcast(&p->cv);
            pthread_mutex_unlock(&p->mu);
            return NULL;
        }

        size_t off = 0;
        while (off < (size_t)n) {
            while (p->len == sizeof p->ring && !atomic_load(&p->closed))
                pthread_cond_wait(&p->cv, &p->mu);

            if (atomic_load(&p->closed)) {
                pthread_mutex_unlock(&p->mu);
                return NULL;
            }

            size_t room = sizeof p->ring - p->len;
            size_t take = (size_t)n - off;
            if (take > room)
                take = room;
            memcpy(p->ring + p->len, tmp + off, take);
            p->len += take;
            off += take;
            pthread_cond_broadcast(&p->cv);
        }

        pthread_mutex_unlock(&p->mu);
    }
}

static int
read_threaded(fd_transport_data *p, uint8_t *buf, size_t cap, int timeout_ms)
{
    int rc;

    pthread_mutex_lock(&p->mu);
    if (is_waiting_for_data(p)) {
        if (timeout_ms < 0) {
            while (is_waiting_for_data(p))
                pthread_cond_wait(&p->cv, &p->mu);
        } else {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += timeout_ms / 1000;
            ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }

            while (is_waiting_for_data(p)) {
                if (pthread_cond_timedwait(&p->cv, &p->mu, &ts) == ETIMEDOUT)
                    break;
            }
        }
    }

    if (p->len > 0) {
        size_t n = p->len < cap ? p->len : cap;
        memcpy(buf, p->ring, n);
        memmove(p->ring, p->ring + n, p->len - n);
        p->len -= n;
        pthread_cond_broadcast(&p->cv);
        rc = (int)n;
    } else if (p->eof || atomic_load(&p->closed)) {
        rc = HEADUNIT_ERR_IO;
    } else {
        rc = 0;
    }

    pthread_mutex_unlock(&p->mu);
    return rc;
}

static int
read_poll(fd_transport_data *p, uint8_t *buf, size_t cap, int timeout_ms)
{
    int waited = 0;

    for (;;) {
        if (atomic_load(&p->closed))
            return HEADUNIT_ERR_IO;

        int slice = next_slice(timeout_ms, waited);
        struct pollfd pfd = {
            .fd = p->fd,
            .events = POLLIN,
            .revents = 0
        };
        int rc = poll(&pfd, 1, slice);

        if (rc < 0) {
            if (errno == EINTR)
                continue;
            return HEADUNIT_ERR_IO;
        }

        if (rc > 0) {
            if (pfd.revents & POLLIN) {
                ssize_t n = read(p->fd, buf, cap);
                if (n > 0)
                    return (int)n;
                if (n == 0)
                    return HEADUNIT_ERR_IO; /* EOF */
                if (!is_retryable_error(errno))
                    return HEADUNIT_ERR_IO;
            } else if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                return HEADUNIT_ERR_IO;
            }
        }

        waited += slice;
        if (expired(timeout_ms, waited))
            return 0;
    }
}

static int
fd_read(headunit_transport *t, uint8_t *buf, size_t cap, int timeout_ms)
{
    fd_transport_data *p = t->priv;
    if (cap == 0)
        return 0;
    return p->threaded ? read_threaded(p, buf, cap, timeout_ms) : read_poll(p, buf, cap, timeout_ms);
}

static int
fd_write(headunit_transport *t, const uint8_t *buf, size_t len, int timeout_ms)
{
    fd_transport_data *p = t->priv;
    size_t done = 0;
    int waited = 0;

    while (done < len) {
        if (atomic_load(&p->closed))
            return HEADUNIT_ERR_IO;

        if (!p->threaded) {
            int slice = next_slice(timeout_ms, waited);
            struct pollfd pfd = {
                .fd = p->fd,
                .events = POLLOUT,
                .revents = 0
            };

            int rc = poll(&pfd, 1, slice);
            if (rc < 0) {
                if (errno == EINTR)
                    continue;
                return HEADUNIT_ERR_IO;
            }

            if (rc == 0) {
                waited += slice;
                if (expired(timeout_ms, waited))
                    return done == 0 ? 0 : HEADUNIT_ERR_IO;
                continue;
            }

            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
                return HEADUNIT_ERR_IO;
        }

        ssize_t n = p->threaded ? write(p->fd, buf + done, len - done)
                                : send(p->fd, buf + done, len - done, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) {
            if (p->threaded && (size_t)n != len)
                return HEADUNIT_ERR_IO; /* do not split an AAP frame */
            done += (size_t)n;
        } else if (n == 0 || (n < 0 && !is_retryable_error(errno))) {
            return HEADUNIT_ERR_IO;
        }
    }

    return (int)len;
}

static void
fd_close(headunit_transport *t)
{
    fd_transport_data *p = t->priv;
    atomic_store(&p->closed, 1);
    if (p->threaded) {
        pthread_mutex_lock(&p->mu);
        pthread_cond_broadcast(&p->cv);
        pthread_mutex_unlock(&p->mu);
    }
    shutdown(p->fd, SHUT_RDWR); /* sockets only */
}

static void
fd_destroy(headunit_transport *t)
{
    fd_transport_data *p = t->priv;

    atomic_store(&p->closed, 1);
    if (p->threaded) {
        pthread_mutex_lock(&p->mu);
        pthread_cond_broadcast(&p->cv);
        pthread_mutex_unlock(&p->mu);
        pthread_cancel(p->thr); /* it only blocks in read() */
        pthread_join(p->thr, NULL);
        pthread_mutex_destroy(&p->mu);
        pthread_cond_destroy(&p->cv);
    }

    if (p->owns)
        close(p->fd);
    free(p);
    free(t);
}

static const headunit_transport_ops fd_ops = {
    .read = fd_read,
    .write = fd_write,
    .close = fd_close,
    .destroy = fd_destroy
};

headunit_transport *
headunit_transport_fd_new(int fd, int owns_fd, int threaded, const char *name)
{
    headunit_transport *t = calloc(1, sizeof *t);
    fd_transport_data *p = calloc(1, sizeof *p);

    if (!t || !p) {
        free(t);
        free(p);
        return NULL;
    }

    p->fd = fd;
    p->owns = owns_fd;
    p->threaded = threaded;
    atomic_init(&p->closed, 0);

    if (threaded) {
        pthread_mutex_init(&p->mu, NULL);
        pthread_cond_init(&p->cv, NULL);
        if (pthread_create(&p->thr, NULL, reader_main, p) != 0) {
            pthread_mutex_destroy(&p->mu);
            pthread_cond_destroy(&p->cv);
            free(t);
            free(p);
            return NULL;
        }
    }

    t->ops = &fd_ops;
    t->priv = p;
    t->name = name ? name : "fd";
    return t;
}

int
headunit_fd_open_device(const char *path)
{
    return open(path, O_RDWR);
}

static void
set_nodelay(int fd)
{
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    int idle = 5, interval = 2, probes = 5, timeout = 15000;
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle);
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof interval);
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &probes, sizeof probes);
    setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &timeout, sizeof timeout);
}

int
headunit_tcp_connect_socket(const char *host, int port, int timeout_ms)
{
    struct addrinfo hints, *res, *ai;
    char portstr[16];
    int fd = -1;

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(portstr, sizeof portstr, "%d", port);
    if (getaddrinfo(host, portstr, &hints, &res) != 0)
        return -1;

    for (ai = res; ai; ai = ai->ai_next) {
        int s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s < 0)
            continue;

        int fl = fcntl(s, F_GETFL, 0);
        fcntl(s, F_SETFL, fl | O_NONBLOCK);
        int rc = connect(s, ai->ai_addr, ai->ai_addrlen);
        if (rc < 0 && errno == EINPROGRESS) {
            struct pollfd pfd = {
                .fd = s,
                .events = POLLOUT,
                .revents = 0
            };
            if (poll(&pfd, 1, timeout_ms) == 1) {
                int err = 0;
                socklen_t el = sizeof err;
                getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &el);
                rc = err ? -1 : 0;
            } else {
                rc = -1;
            }
        }

        if (rc == 0) {
            fcntl(s, F_SETFL, fl);
            set_nodelay(s);
            fd = s;
            break;
        }

        close(s);
    }

    freeaddrinfo(res);
    return fd;
}

int
headunit_tcp_accept_socket(int port, int timeout_ms, int any_addr)
{
    struct sockaddr_in a;
    int one = 1;
    int fd = -1;
    int ls = socket(AF_INET, SOCK_STREAM, 0);

    if (ls < 0)
        return -1;

    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(any_addr ? INADDR_ANY : INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)port);
    if (bind(ls, (struct sockaddr *)&a, sizeof a) < 0 || listen(ls, 1) < 0) {
        close(ls);
        return -1;
    }

    struct pollfd pfd = {
        .fd = ls,
        .events = POLLIN,
        .revents = 0
    };
    if (poll(&pfd, 1, timeout_ms) == 1)
        fd = accept(ls, NULL, NULL);
    close(ls);
    if (fd >= 0)
        set_nodelay(fd);

    return fd;
}
