/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#include "aa/aa_tls.h"
#include "headunit.h"

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <glib.h>

struct aa_tls {
    SSL_CTX *ctx;
    SSL *ssl;
    BIO *rbio, *wbio;
};

static void
report(const char *what)
{
    unsigned long error;
    char description[256];
    GString *message = g_string_new(what);

    while ((error = ERR_get_error()) != 0) {
        ERR_error_string_n(error, description, sizeof description);
        g_string_append_printf(message, ": %s", description);
    }

    g_warning("TLS: %s", message->str);
    g_string_free(message, TRUE);
}

static int
accept_any(int preverify_ok, X509_STORE_CTX *ctx)
{
    (void)preverify_ok;
    (void)ctx;
    return 1;
}

aa_tls *
aa_tls_new(const aa_tls_opts *o)
{
    aa_tls *t = calloc(1, sizeof *t);
    if (!t)
        return NULL;

    t->ctx = SSL_CTX_new(o->is_server ? TLS_server_method() : TLS_client_method());
    if (!t->ctx)
        goto fail;

    SSL_CTX_set_min_proto_version(t->ctx, TLS1_2_VERSION);
    SSL_CTX_set_max_proto_version(t->ctx, TLS1_2_VERSION);

    if (o->insecure_accept_any_cert)
        SSL_CTX_set_security_level(t->ctx, 0);

    if (o->cert_path && o->key_path) {
        if (SSL_CTX_use_certificate_chain_file(t->ctx, o->cert_path) != 1) {
            report("loading cert failed");
            goto fail;
        }

        if (SSL_CTX_use_PrivateKey_file(t->ctx, o->key_path, SSL_FILETYPE_PEM) != 1) {
            report("loading key failed");
            goto fail;
        }

        if (SSL_CTX_check_private_key(t->ctx) != 1) {
            report("cert and key do not match");
            goto fail;
        }
    }

    if (o->insecure_accept_any_cert) {
        SSL_CTX_set_verify(t->ctx, o->is_server ? SSL_VERIFY_PEER : SSL_VERIFY_NONE, o->is_server ? accept_any : NULL);
    } else {
        if (o->ca_path ? SSL_CTX_load_verify_locations(t->ctx, o->ca_path, NULL) != 1
                       : SSL_CTX_set_default_verify_paths(t->ctx) != 1)
            goto fail;
        SSL_CTX_set_verify(t->ctx, SSL_VERIFY_PEER | (o->is_server ? SSL_VERIFY_FAIL_IF_NO_PEER_CERT : 0), NULL);
    }

    t->ssl = SSL_new(t->ctx);
    t->rbio = BIO_new(BIO_s_mem());
    t->wbio = BIO_new(BIO_s_mem());
    if (!t->ssl || !t->rbio || !t->wbio) {
        BIO_free(t->rbio);
        BIO_free(t->wbio);
        t->rbio = t->wbio = NULL;
        goto fail;
    }

    SSL_set_bio(t->ssl, t->rbio, t->wbio);
    if (o->is_server)
        SSL_set_accept_state(t->ssl);
    else
        SSL_set_connect_state(t->ssl);

    return t;
fail:
    aa_tls_free(t);
    return NULL;
}

void
aa_tls_free(aa_tls *t)
{
    if (!t)
        return;
    if (t->ssl)
        SSL_free(t->ssl);
    if (t->ctx)
        SSL_CTX_free(t->ctx);
    free(t);
}

static int
drain(BIO *b, uint8_t *out, size_t cap, size_t *len)
{
    size_t pend = BIO_ctrl_pending(b);
    *len = 0;
    if (pend == 0)
        return HEADUNIT_OK;
    if (pend > cap)
        return HEADUNIT_ERR_NOMEM;

    int n = BIO_read(b, out, (int)pend);
    if (n != (int)pend)
        return HEADUNIT_ERR_IO;

    *len = pend;
    return HEADUNIT_OK;
}

int
aa_tls_handshake(aa_tls *t, const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap, size_t *out_len)
{
    *out_len = 0;
    if (in_len && BIO_write(t->rbio, in, (int)in_len) != (int)in_len)
        return HEADUNIT_ERR_NOMEM;

    int rc = SSL_do_handshake(t->ssl);
    int err = (rc == 1) ? SSL_ERROR_NONE : SSL_get_error(t->ssl, rc);

    int d = drain(t->wbio, out, out_cap, out_len);
    if (d != HEADUNIT_OK)
        return d;

    if (rc == 1)
        return 1;
    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
        return 0;

    report("handshake failed");
    return HEADUNIT_ERR_PROTO;
}

int
aa_tls_encrypt(aa_tls *t, const uint8_t *plain, size_t n, uint8_t *out, size_t out_cap, size_t *out_len)
{
    *out_len = 0;
    if (SSL_write(t->ssl, plain, (int)n) != (int)n) {
        report("SSL_write failed");
        return HEADUNIT_ERR_PROTO;
    }

    return drain(t->wbio, out, out_cap, out_len);
}

int
aa_tls_decrypt(aa_tls *t, const uint8_t *in, size_t n, uint8_t *out, size_t out_cap, size_t *out_len)
{
    size_t total = 0;
    *out_len = 0;

    if (n && BIO_write(t->rbio, in, (int)n) != (int)n)
        return HEADUNIT_ERR_NOMEM;

    for (;;) {
        if (total == out_cap)
            return HEADUNIT_ERR_NOMEM;

        int r = SSL_read(t->ssl, out + total, (int)(out_cap - total));
        if (r > 0) {
            total += (size_t)r;
            continue;
        }

        int err = SSL_get_error(t->ssl, r);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_ZERO_RETURN)
            break;

        report("SSL_read failed");
        return HEADUNIT_ERR_PROTO;
    }

    *out_len = total;
    return HEADUNIT_OK;
}
