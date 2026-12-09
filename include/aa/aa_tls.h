/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#ifndef AA_TLS_H
#define AA_TLS_H

#include <stddef.h>
#include <stdint.h>

typedef struct aa_tls aa_tls;

typedef struct {
    const char *cert_path;        /**< PEM certificate (chain) we present */
    const char *ca_path;          /**< optional trust anchor */
    const char *key_path;         /**< PEM private key */
    int insecure_accept_any_cert; /**< disable peer certificate verification */
    int is_server;                /**< phone role: TLS server. requests a client certificate */
} aa_tls_opts;

/**
 * Create a TLS session using memory BIOs.
 *
 * @param o TLS options
 * @return TLS session, or NULL on failure
 */
aa_tls *
aa_tls_new(const aa_tls_opts *o);

/**
 * Release a TLS session.
 *
 * @param t TLS session
 */
void
aa_tls_free(aa_tls *t);

/**
 * Advance the TLS handshake.
 *
 * @param t TLS session
 * @param in Received TLS bytes
 * @param in_len Input size
 * @param out Output buffer
 * @param out_cap Output capacity
 * @param out_len Output byte count
 * @return 1 when complete, 0 when more data is needed, or a negative error
 */
int
aa_tls_handshake(aa_tls *t, const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap, size_t *out_len);

/**
 * Encrypt plaintext into TLS record bytes.
 *
 * @param t TLS session
 * @param plain Plaintext bytes
 * @param n Plaintext size
 * @param out Output buffer
 * @param out_cap Output capacity
 * @param out_len Output byte count
 * @return 0 on success or a negative error
 */
int
aa_tls_encrypt(aa_tls *t, const uint8_t *plain, size_t n, uint8_t *out, size_t out_cap, size_t *out_len);

/**
 * Decrypt TLS record bytes in arrival order across all channels.
 *
 * @param t TLS session
 * @param in Encrypted bytes
 * @param n Input size
 * @param out Output buffer
 * @param out_cap Output capacity
 * @param out_len Output byte count
 * @return 0 on success or a negative error
 */
int
aa_tls_decrypt(aa_tls *t, const uint8_t *in, size_t n, uint8_t *out, size_t out_cap, size_t *out_len);

#endif
