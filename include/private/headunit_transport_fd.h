/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#ifndef HEADUNIT_TRANSPORT_FD_H
#define HEADUNIT_TRANSPORT_FD_H

#include "private/headunit_transport.h"

/**
 * Wrap a POSIX descriptor as a byte-stream transport.
 *
 * @param fd Open descriptor
 * @param owns_fd Nonzero to close fd on destruction
 * @param threaded Nonzero for a blocking reader thread, zero for poll
 * @param name Transport name used for logging
 * @return New transport, or NULL on failure
 */
headunit_transport *
headunit_transport_fd_new(int fd, int owns_fd, int threaded, const char *name);

/**
 * Open a device node read/write.
 *
 * @param path Device node path
 * @return File descriptor, or -1 on failure
 */
int
headunit_fd_open_device(const char *path);

/**
 * Connect a TCP socket.
 *
 * @param host Remote hostname or IP address
 * @param port Remote port
 * @param timeout_ms Connect timeout in milliseconds
 * @return Connected descriptor, or -1 on failure
 */
int
headunit_tcp_connect_socket(const char *host, int port, int timeout_ms);

/**
 * Listen for and accept one TCP connection.
 *
 * @param port Local port
 * @param timeout_ms Accept timeout in milliseconds
 * @param any_addr Nonzero for all interfaces, zero for loopback
 * @return Connected descriptor, or -1 on failure
 */
int
headunit_tcp_accept_socket(int port, int timeout_ms, int any_addr);

#endif
