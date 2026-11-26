#include "certstore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <errno.h>

#include <mbedtls/x509_crt.h>
#include <mbedtls/rsa.h>
#include <mbedtls/bignum.h>

#include "gs_crypto.h"

certstore_t g_certstore;

static void (*g_log)(const char *line);
static void logmsg(const char *s) { if (g_log) g_log(s); }

int certstore_rng(void *ctx, unsigned char *out, size_t len) {
    (void)ctx;
    return gs_random_bytes(out, len) == 0 ? 0 : -1;
}

/* ---- tiny DER walker: extract signatureValue bytes from a cert ---- */
static int der_read_len(const uint8_t *p, const uint8_t *end, size_t *len, const uint8_t **next) {
    size_t l;
    if (p >= end) return -1;
    l = *p++;
    if (l & 0x80) {
        int n = (int)(l & 0x7F), i;
        if (n < 1 || n > 3 || p + n > end) return -1;
        l = 0;
        for (i = 0; i < n; i++) l = (l << 8) | *p++;
    }
    if (p + (ptrdiff_t)l > end) return -1;
    *len = l;
    *next = p;
    return 0;
}

/* cert_der -> raw signature bytes (BIT STRING contents minus the
 * leading "unused bits" byte). Returns 0 on success. */
int gs_cert_signature_from_der(const uint8_t *der, size_t der_len,
                                   uint8_t *sig, size_t sig_cap, size_t *sig_len) {
    const uint8_t *p = der, *end = der + der_len, *body;
    size_t len;
    int i;
    /* Certificate SEQUENCE */
    if (p >= end || *p++ != 0x30) return -1;
    if (der_read_len(p, end, &len, &body) != 0) return -1;
    p = body; end = body + len;
    /* skip tbsCertificate SEQUENCE and signatureAlgorithm SEQUENCE */
    for (i = 0; i < 2; i++) {
        const uint8_t *content;
        if (p >= end || *p++ != 0x30) return -1;
        if (der_read_len(p, end, &len, &content) != 0) return -1;
        p = content + len;
    }
    /* signatureValue BIT STRING */
    if (p >= end || *p++ != 0x03) return -1;
    if (der_read_len(p, end, &len, &body) != 0) return -1;
    if (len < 1 || body[0] != 0) return -1;
    if (len - 1 > sig_cap) return -1;
    memcpy(sig, body + 1, len - 1);
    *sig_len = len - 1;
    return 0;
}

static int read_file(const char *path, uint8_t **out, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    long sz;
    uint8_t *buf;
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > (1 << 20)) { fclose(f); return -1; }
    buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return -1; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return -1; }
    fclose(f);
    buf[sz] = 0;
    *out = buf;
    *out_len = (size_t)sz;
    return 0;
}

/* Session 6 (audit H2): writes are atomic - data lands in
 * "<path>.tmp" first and is renamed over the final path, so a
 * power loss or freeze mid-save can never leave a truncated
 * identity file behind (the old direct write manufactured exactly
 * the corrupt file that used to trigger a silent regeneration). */
static int write_file(const char *path, const uint8_t *data, size_t len) {
    char tmp[600];
    FILE *f;
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    f = fopen(tmp, "wb");
    if (!f) return -1;
    if (len && fwrite(data, 1, len, f) != len) { fclose(f); remove(tmp); return -1; }
    if (fclose(f) != 0) { remove(tmp); return -1; }
    if (rename(tmp, path) != 0) { remove(tmp); return -1; }
    return 0;
}

static int file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

/* Preserve a corrupt identity file instead of overwriting it:
 * rename to "<path>.corrupt" and log loudly. The bytes stay on
 * disk for inspection/recovery; nothing is destroyed. */
static void backup_corrupt(const char *path) {
    char dst[600];
    char msg[640];
    if (!file_exists(path)) return;
    snprintf(dst, sizeof(dst), "%s.corrupt", path);
    remove(dst); /* an older backup must not block the rename */
    if (rename(path, dst) == 0)
        snprintf(msg, sizeof(msg),
                 "certstore: preserved corrupt file as %s (NOT overwritten)", dst);
    else
        snprintf(msg, sizeof(msg),
                 "certstore: WARNING - could not rename corrupt %s aside; "
                 "leaving it untouched", path);
    logmsg(msg);
}

/* Parse cert PEM (in memory), fill cert_sig from its DER form. */
static int fill_from_cert_pem(const uint8_t *pem, size_t pem_len) {
    mbedtls_x509_crt crt;
    int rc = -1;
    mbedtls_x509_crt_init(&crt);
    if (mbedtls_x509_crt_parse(&crt, pem, pem_len + 1) != 0) goto out;
    if (gs_cert_signature_from_der(crt.raw.p, crt.raw.len,
                                g_certstore.cert_sig, sizeof(g_certstore.cert_sig),
                                &g_certstore.cert_sig_len) != 0) goto out;
    rc = 0;
  out:
    mbedtls_x509_crt_free(&crt);
    return rc;
}

static int try_load_existing(void) {
    uint8_t *pem = NULL;
    size_t pem_len = 0;
    char msg[160];
    int rc;

    /* This is a from-disk reload by definition: drop any in-memory key
     * first. Run 1's failure was exactly this - generate_and_save()
     * called us with the just-generated key still in g_certstore.pk,
     * and mbedtls_pk_parse_keyfile() into a populated context fails
     * with MBEDTLS_ERR_PK_BAD_INPUT_DATA (-0x3e80), which the caller
     * then reported as "certificate generation failed" even though
     * the files on disk were valid. */
    mbedtls_pk_free(&g_certstore.pk);
    mbedtls_pk_init(&g_certstore.pk);
    free(g_certstore.cert_hex);
    g_certstore.cert_hex = NULL;
    g_certstore.cert_sig_len = 0;

    rc = mbedtls_pk_parse_keyfile(&g_certstore.pk, g_certstore.key_path, NULL);
    if (rc != 0) {
        snprintf(msg, sizeof(msg), "certstore: load key file: FAIL (-0x%04x)", (unsigned)-rc);
        logmsg(msg);
        return -1;
    }
    logmsg("certstore: load key file: OK");

    if (read_file(g_certstore.cert_path, &pem, &pem_len) != 0) {
        logmsg("certstore: read cert file: FAIL");
        return -1;
    }
    snprintf(msg, sizeof(msg), "certstore: read cert file: OK (%lu bytes)",
             (unsigned long)pem_len);
    logmsg(msg);

    if (fill_from_cert_pem(pem, pem_len) != 0) {
        free(pem);
        logmsg("certstore: parse cert + extract signature: FAIL");
        return -1;
    }
    snprintf(msg, sizeof(msg), "certstore: parse cert + extract signature: OK (sig %lu bytes)",
             (unsigned long)g_certstore.cert_sig_len);
    logmsg(msg);

    g_certstore.cert_hex = malloc(pem_len * 2 + 1);
    if (!g_certstore.cert_hex) { free(pem); return -1; }
    gs_bytes_to_hex(pem, pem_len, g_certstore.cert_hex);
    free(pem);
    return 0;
}

static int generate_and_save(void) {
    mbedtls_x509write_cert crt;
    mbedtls_mpi serial;
    uint8_t serial_bytes[8];
    uint8_t pem_buf[4096];
    int ret;
    char msg[128];

    logmsg("certstore: generating RSA-2048 client certificate (first run)...");
    mbedtls_pk_free(&g_certstore.pk);
    mbedtls_pk_init(&g_certstore.pk);
    if (mbedtls_pk_setup(&g_certstore.pk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) != 0)
        return -1;
    ret = mbedtls_rsa_gen_key(mbedtls_pk_rsa(g_certstore.pk), certstore_rng, NULL, 2048, 65537);
    if (ret != 0) {
        snprintf(msg, sizeof(msg), "certstore: rsa_gen_key failed (-0x%04x)", (unsigned)-ret);
        logmsg(msg);
        return -1;
    }

    mbedtls_x509write_crt_init(&crt);
    mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
    if (gs_random_bytes(serial_bytes, sizeof(serial_bytes)) != 0) return -1;
    serial_bytes[0] &= 0x7F;
    if (serial_bytes[0] == 0) serial_bytes[0] = 0x2A;
    mbedtls_mpi_init(&serial);
    mbedtls_mpi_read_binary(&serial, serial_bytes, sizeof(serial_bytes));
    mbedtls_x509write_crt_set_serial(&crt, &serial);
    mbedtls_mpi_free(&serial);
    mbedtls_x509write_crt_set_validity(&crt, "20200101000000", "20450101000000");
    mbedtls_x509write_crt_set_issuer_name(&crt, "CN=NVIDIA GameStream Client");
    mbedtls_x509write_crt_set_subject_name(&crt, "CN=NVIDIA GameStream Client");
    mbedtls_x509write_crt_set_subject_key(&crt, &g_certstore.pk);
    mbedtls_x509write_crt_set_issuer_key(&crt, &g_certstore.pk);
    mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_basic_constraints(&crt, 0, -1);
    mbedtls_x509write_crt_set_key_usage(&crt, MBEDTLS_X509_KU_DIGITAL_SIGNATURE |
                                              MBEDTLS_X509_KU_KEY_ENCIPHERMENT);
    mbedtls_x509write_crt_set_subject_key_identifier(&crt);

    ret = mbedtls_x509write_crt_pem(&crt, pem_buf, sizeof(pem_buf), certstore_rng, NULL);
    mbedtls_x509write_crt_free(&crt);
    if (ret < 0) {
        snprintf(msg, sizeof(msg), "certstore: x509write_crt_pem failed (-0x%04x)", (unsigned)-ret);
        logmsg(msg);
        return -1;
    }
    if (write_file(g_certstore.cert_path, pem_buf, strlen((const char *)pem_buf)) != 0)
        return -1;

    ret = mbedtls_pk_write_key_pem(&g_certstore.pk, pem_buf, sizeof(pem_buf));
    if (ret != 0) return -1;
    if (write_file(g_certstore.key_path, pem_buf, strlen((const char *)pem_buf)) != 0)
        return -1;

    logmsg("certstore: certificate + key saved");
    return try_load_existing(); /* re-read from disk so state == on-disk truth */
}

static int load_or_make_unique_id(const char *keydir) {
    char path[512];
    uint8_t raw[8];
    FILE *f;
    snprintf(path, sizeof(path), "%s/uniqueid.dat", keydir);
    f = fopen(path, "r");
    if (f) {
        size_t n = fread(g_certstore.unique_id, 1, CERTSTORE_UNIQUEID_CHARS, f);
        fclose(f);
        if (n == CERTSTORE_UNIQUEID_CHARS) {
            /* Validate + normalize (audit L3): the loaded value is
             * part of the paired identity - 16 hex chars, sent to
             * Sunshine uppercase. Anything else is corruption,
             * not a value to silently send or silently replace. */
            int i, ok = 1;
            g_certstore.unique_id[CERTSTORE_UNIQUEID_CHARS] = 0;
            for (i = 0; i < CERTSTORE_UNIQUEID_CHARS; i++) {
                char c = g_certstore.unique_id[i];
                if (c >= 'a' && c <= 'f')
                    g_certstore.unique_id[i] = (char)(c - 'a' + 'A');
                else if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F')))
                    ok = 0;
            }
            if (ok) {
                logmsg("certstore: load uniqueid: OK (from file)");
                return 0;
            }
            logmsg("certstore: uniqueid.dat exists but is not 16 hex chars - "
                   "treating as CORRUPT identity data");
        } else {
            logmsg("certstore: uniqueid.dat exists but is the wrong length - "
                   "treating as CORRUPT identity data");
        }
        /* Session 6 (audit H2): an existing-but-invalid uniqueid
         * is never silently regenerated - a fresh uniqueid would
         * unpair this client from Sunshine just as surely as a
         * fresh certificate. Preserve the file and fail loudly. */
        backup_corrupt(path);
        return -1;
    }
    /* Genuinely absent: first run - generate and save atomically. */
    if (gs_random_bytes(raw, sizeof(raw)) != 0) {
        logmsg("certstore: load uniqueid: FAIL (random source)");
        return -1;
    }
    gs_bytes_to_hex(raw, sizeof(raw), g_certstore.unique_id);
    /* Sunshine/GFE uniqueids are uppercase hex by convention */
    {
        int i;
        for (i = 0; g_certstore.unique_id[i]; i++) {
            char c = g_certstore.unique_id[i];
            if (c >= 'a' && c <= 'f') g_certstore.unique_id[i] = (char)(c - 'a' + 'A');
        }
    }
    if (write_file(path, (const uint8_t *)g_certstore.unique_id,
                   CERTSTORE_UNIQUEID_CHARS) != 0) {
        logmsg("certstore: save uniqueid: FAIL (cannot write file)");
        return -1;
    }
    logmsg("certstore: load uniqueid: OK (generated + saved)");
    return 0;
}

int certstore_init(const char *keydir, void (*log_fn)(const char *line)) {
    g_log = log_fn;
    memset(&g_certstore, 0, sizeof(g_certstore));
    mbedtls_pk_init(&g_certstore.pk);
    mkdir(keydir, 0777);
    snprintf(g_certstore.cert_path, sizeof(g_certstore.cert_path), "%s/client.pem", keydir);
    snprintf(g_certstore.key_path, sizeof(g_certstore.key_path), "%s/client.key", keydir);

    if (load_or_make_unique_id(keydir) != 0) {
        logmsg("certstore: uniqueid failed");
        return -1;
    }

    /* Session 6 (audit H2): distinguish ABSENT identity files
     * (first run - generation is correct) from EXISTING files
     * that fail to load (corruption - generation would silently
     * destroy the Sunshine pairing, the session-3 deleted-folder
     * outcome through another door). Corrupt files are renamed
     * to *.corrupt, logged loudly, and boot FAILS; the identity
     * is never overwritten. Deleting the *.corrupt files (or the
     * damaged originals) by hand is the deliberate way to force
     * a fresh, re-pairable identity. */
    {
        int have_pem = file_exists(g_certstore.cert_path);
        int have_key = file_exists(g_certstore.key_path);
        if (have_pem && have_key) {
            if (try_load_existing() == 0) {
                logmsg("certstore: loaded existing client certificate");
                g_certstore.ready = 1;
                return 0;
            }
            logmsg("certstore: EXISTING identity files failed to load - "
                   "they are corrupt or truncated. Preserving them as "
                   "*.corrupt and REFUSING to generate a replacement: "
                   "a fresh identity is not paired with Sunshine.");
            backup_corrupt(g_certstore.cert_path);
            backup_corrupt(g_certstore.key_path);
            return -1;
        }
        if (have_pem || have_key) {
            logmsg("certstore: only ONE of client.pem/client.key exists - "
                   "a partial identity is corrupt by definition. "
                   "Preserving it as *.corrupt and refusing to boot "
                   "on a mismatched pair.");
            backup_corrupt(g_certstore.cert_path);
            backup_corrupt(g_certstore.key_path);
            return -1;
        }
        /* Neither file exists: genuine first run. (If *.corrupt
         * backups are present, a previous identity was preserved
         * there - say so, because what follows is a NEW identity
         * that will need pairing.) */
        {
            char cpath[600];
            snprintf(cpath, sizeof(cpath), "%s.corrupt", g_certstore.cert_path);
            if (file_exists(cpath))
                logmsg("certstore: NOTE - a preserved *.corrupt identity "
                       "exists in this folder; generating a NEW identity "
                       "(it will need pairing with Sunshine)");
        }
        mbedtls_pk_free(&g_certstore.pk);
        mbedtls_pk_init(&g_certstore.pk);
        free(g_certstore.cert_hex);
        g_certstore.cert_hex = NULL;
        if (generate_and_save() != 0) {
            logmsg("certstore: certificate generation failed");
            return -1;
        }
    }
    g_certstore.ready = 1;
    return 0;
}
