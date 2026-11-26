/*
 * StreamPS3 pairing test - small crypto helpers for the GameStream
 * pairing layer. AES operations run on the M1 session-1 PSA shim
 * (psa/crypto.h over mbedtls 2.28); hashes use mbedtls classic APIs;
 * RSA/X.509 live in certstore.c / gamestream.c.
 */
#ifndef GS_CRYPTO_H
#define GS_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

int  gs_crypto_init(void); /* psa_crypto_init(), idempotent; 0 = ok */
int  gs_random_bytes(uint8_t *out, size_t len);

/* One-shot hashes (mbedtls classic). */
void gs_sha256(const void *data, size_t len, uint8_t out[32]);
void gs_sha1(const void *data, size_t len, uint8_t out[20]);

/*
 * AES-128 ECB encrypt/decrypt (len must be a multiple of 16).
 * Implemented block-by-block over the PSA CBC-NO_PADDING cipher with a
 * zero IV: a single CBC block with IV=0 is exactly an ECB block, and
 * chaining is reset per block, so multi-block input is true ECB.
 * Returns 0 on success.
 */
int gs_aes128_ecb_encrypt(const uint8_t key[16], const uint8_t *in, size_t len, uint8_t *out);
int gs_aes128_ecb_decrypt(const uint8_t key[16], const uint8_t *in, size_t len, uint8_t *out);

void gs_bytes_to_hex(const uint8_t *in, size_t len, char *out); /* out >= 2*len+1 */
/* Parse exactly len hex chars into out (cap bytes). Returns byte count or -1. */
int  gs_hex_to_bytes(const char *in, size_t hex_len, uint8_t *out, size_t out_cap);

#endif
