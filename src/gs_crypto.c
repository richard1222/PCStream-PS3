#include "gs_crypto.h"

#include <string.h>
#include <psa/crypto.h>
#include <mbedtls/sha256.h>
#include <mbedtls/sha1.h>

static int g_psa_ready = 0;

int gs_crypto_init(void) {
    if (g_psa_ready) return 0;
    if (psa_crypto_init() != PSA_SUCCESS) return -1;
    g_psa_ready = 1;
    return 0;
}

int gs_random_bytes(uint8_t *out, size_t len) {
    if (gs_crypto_init() != 0) return -1;
    return psa_generate_random(out, len) == PSA_SUCCESS ? 0 : -1;
}

void gs_sha256(const void *data, size_t len, uint8_t out[32]) {
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts_ret(&ctx, 0);
    if (len) mbedtls_sha256_update_ret(&ctx, (const unsigned char *)data, len);
    mbedtls_sha256_finish_ret(&ctx, out);
    mbedtls_sha256_free(&ctx);
}

void gs_sha1(const void *data, size_t len, uint8_t out[20]) {
    mbedtls_sha1_context ctx;
    mbedtls_sha1_init(&ctx);
    mbedtls_sha1_starts_ret(&ctx);
    if (len) mbedtls_sha1_update_ret(&ctx, (const unsigned char *)data, len);
    mbedtls_sha1_finish_ret(&ctx, out);
    mbedtls_sha1_free(&ctx);
}

static int psa_import_aes128(const uint8_t key[16], psa_algorithm_t alg, psa_key_id_t *out_id) {
    psa_key_attributes_t attr;
    memset(&attr, 0, sizeof(attr));
    psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attr, 128);
    psa_set_key_algorithm(&attr, alg);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
    return psa_import_key(&attr, key, 16, out_id) == PSA_SUCCESS ? 0 : -1;
}

static int ecb_crypt(const uint8_t key[16], const uint8_t *in, size_t len, uint8_t *out, int encrypt) {
    static const uint8_t zero_iv[16] = {0};
    psa_key_id_t key_id = PSA_KEY_ID_NULL;
    size_t off;

    if (len % 16 != 0) return -1;
    if (gs_crypto_init() != 0) return -1;
    if (psa_import_aes128(key, PSA_ALG_CBC_NO_PADDING, &key_id) != 0) return -1;

    for (off = 0; off < len; off += 16) {
        psa_cipher_operation_t op = psa_cipher_operation_init();
        size_t olen = 0, flen = 0;
        psa_status_t st;
        if (encrypt) st = psa_cipher_encrypt_setup(&op, key_id, PSA_ALG_CBC_NO_PADDING);
        else         st = psa_cipher_decrypt_setup(&op, key_id, PSA_ALG_CBC_NO_PADDING);
        if (st != PSA_SUCCESS) goto fail;
        st = psa_cipher_set_iv(&op, zero_iv, 16);
        if (st != PSA_SUCCESS) goto fail;
        st = psa_cipher_update(&op, in + off, 16, out + off, 16, &olen);
        if (st != PSA_SUCCESS || olen != 16) goto fail;
        st = psa_cipher_finish(&op, out + off + 16, 0, &flen);
        if (st != PSA_SUCCESS || flen != 0) goto fail;
        continue;
      fail:
        psa_cipher_abort(&op);
        psa_destroy_key(key_id);
        return -1;
    }
    psa_destroy_key(key_id);
    return 0;
}

int gs_aes128_ecb_encrypt(const uint8_t key[16], const uint8_t *in, size_t len, uint8_t *out) {
    return ecb_crypt(key, in, len, out, 1);
}

int gs_aes128_ecb_decrypt(const uint8_t key[16], const uint8_t *in, size_t len, uint8_t *out) {
    return ecb_crypt(key, in, len, out, 0);
}

void gs_bytes_to_hex(const uint8_t *in, size_t len, char *out) {
    static const char hexd[] = "0123456789abcdef";
    size_t i;
    for (i = 0; i < len; i++) {
        out[i * 2]     = hexd[in[i] >> 4];
        out[i * 2 + 1] = hexd[in[i] & 0xF];
    }
    out[len * 2] = '\0';
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int gs_hex_to_bytes(const char *in, size_t hex_len, uint8_t *out, size_t out_cap) {
    size_t i;
    if (hex_len % 2 != 0) return -1;
    if (hex_len / 2 > out_cap) return -1;
    for (i = 0; i < hex_len / 2; i++) {
        int hi = hexval(in[i * 2]), lo = hexval(in[i * 2 + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return (int)(hex_len / 2);
}
