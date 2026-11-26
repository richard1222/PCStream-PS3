/*
 * StreamPS3 pairing test - persistent client identity.
 *
 * Holds the GameStream client identity in a key directory under the
 * app's USRDIR: a 16-hex-char uniqueid (uniqueid.dat) and a self-signed
 * RSA-2048 client certificate + key (client.pem / client.key),
 * generated with mbedtls 2.28 x509write on first run and reloaded on
 * later runs. Sunshine authorizes the exact certificate bytes, so the
 * pair must be stable across runs - never regenerate when a loadable
 * pair already exists.
 */
#ifndef CERTSTORE_H
#define CERTSTORE_H

#include <stddef.h>
#include <stdint.h>
#include <mbedtls/pk.h>

#define CERTSTORE_UNIQUEID_CHARS 16

typedef struct {
    char unique_id[CERTSTORE_UNIQUEID_CHARS + 1];
    char cert_path[512];
    char key_path[512];
    char *cert_hex;                 /* hex of the exact PEM file bytes */
    uint8_t cert_sig[512];          /* raw signature bytes of our cert */
    size_t cert_sig_len;
    mbedtls_pk_context pk;          /* client private key */
    int ready;
} certstore_t;

extern certstore_t g_certstore;

/* log_fn may be NULL. Returns 0 on success. */
int certstore_init(const char *keydir, void (*log_fn)(const char *line));

/* mbedtls RNG callback backed by the PSA shim's random source. */
int certstore_rng(void *ctx, unsigned char *out, size_t len);

#endif

/* Extract the raw signature bytes from a DER certificate (used for
 * both our own cert and the server's). Returns 0 on success. */
int gs_cert_signature_from_der(const uint8_t *der, size_t der_len,
                               uint8_t *sig, size_t sig_cap, size_t *sig_len);
