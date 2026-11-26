#include "gamestream.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>

#include <curl/curl.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/pk.h>

#include "certstore.h"
#include "gs_crypto.h"

#define GS_DEVICE_NAME "StreamPS3"

/* ------------------------------------------------------------------ */
/* logging (main installs a thread-safe sink)                          */
/* ------------------------------------------------------------------ */
extern void gs_app_log(const char *line);
static void (*g_progress)(const char *line);
static void step(const char *line) {
    gs_app_log(line);
    if (g_progress) g_progress(line);
}

/* ------------------------------------------------------------------ */
/* HTTP via libcurl (mbedtls backend)                                  */
/* ------------------------------------------------------------------ */
static CURL *g_curl;

typedef struct {
    char *buf;
    size_t len;
    long http_code;
    CURLcode curl_code;
} http_resp_t;

static size_t write_cb(void *contents, size_t size, size_t nmemb, void *userp) {
    http_resp_t *r = (http_resp_t *)userp;
    size_t n = size * nmemb;
    char *nb = realloc(r->buf, r->len + n + 1);
    if (!nb) return 0;
    r->buf = nb;
    memcpy(r->buf + r->len, contents, n);
    r->len += n;
    r->buf[r->len] = 0;
    return n;
}

int gs_http_init(void) {
    if (g_curl) return 0;
    curl_global_init(CURL_GLOBAL_DEFAULT);
    g_curl = curl_easy_init();
    if (!g_curl) return -1;
    curl_easy_setopt(g_curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(g_curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(g_curl, CURLOPT_SSLCERTTYPE, "PEM");
    curl_easy_setopt(g_curl, CURLOPT_SSLCERT, g_certstore.cert_path);
    curl_easy_setopt(g_curl, CURLOPT_SSLKEYTYPE, "PEM");
    curl_easy_setopt(g_curl, CURLOPT_SSLKEY, g_certstore.key_path);
    curl_easy_setopt(g_curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(g_curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(g_curl, CURLOPT_CONNECTTIMEOUT, 10L);
    return 0;
}

/* URL for the log with secret-bearing values redacted. */
static void log_url(const char *url) {
    static const char *secret_params[] = {
        "clientcert=", "clientchallenge=", "serverchallengeresp=", "clientpairingsecret=", "rikey="
    };
    char buf[1024];
    size_t i;
    snprintf(buf, sizeof(buf), "GET %s", url);
    for (i = 0; i < sizeof(secret_params) / sizeof(secret_params[0]); i++) {
        char *p = strstr(buf, secret_params[i]);
        if (p) {
            char *v = p + strlen(secret_params[i]);
            char *e = strchr(v, '&');
            size_t vlen = e ? (size_t)(e - v) : strlen(v);
            char note[48];
            snprintf(note, sizeof(note), "<%lu hex chars>", (unsigned long)vlen);
            memmove(v + strlen(note), v + vlen, strlen(v + vlen) + 1);
            memcpy(v, note, strlen(note));
        }
    }
    gs_app_log(buf);
}

static int http_get(const char *url, long timeout_s, http_resp_t *resp) {
    memset(resp, 0, sizeof(*resp));
    if (!g_curl) {
        /* Iteration-2 hardening: run 1's retry path could reach the
         * worker without gs_http_init() ever having run (it was gated
         * on identity success), and curl_easy_setopt(NULL, ...) is
         * undefined behavior that wedged the whole process. Fail the
         * request cleanly instead. */
        gs_app_log("http: no curl handle (gs_http_init not run) - request aborted");
        resp->curl_code = CURLE_FAILED_INIT;
        return -1;
    }
    log_url(url);
    curl_easy_setopt(g_curl, CURLOPT_URL, url);
    curl_easy_setopt(g_curl, CURLOPT_TIMEOUT, timeout_s);
    curl_easy_setopt(g_curl, CURLOPT_WRITEDATA, resp);
    resp->curl_code = curl_easy_perform(g_curl);
    curl_easy_getinfo(g_curl, CURLINFO_RESPONSE_CODE, &resp->http_code);
    if (resp->curl_code != CURLE_OK) {
        char msg[192];
        snprintf(msg, sizeof(msg), "http: curl error %d (%s), http_code=%ld",
                 (int)resp->curl_code, curl_easy_strerror(resp->curl_code), resp->http_code);
        gs_app_log(msg);
        return -1;
    }
    {
        char msg[96];
        snprintf(msg, sizeof(msg), "http: HTTP %ld, %lu bytes",
                 resp->http_code, (unsigned long)resp->len);
        gs_app_log(msg);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* minimal XML extraction (GameStream responses are flat)              */
/* ------------------------------------------------------------------ */
static int xml_status_code(const char *xml) {
    const char *p = strstr(xml, "status_code=\"");
    if (!p) return -1;
    return atoi(p + strlen("status_code=\""));
}

static int xml_get(const char *xml, const char *tag, char *out, size_t cap) {
    char open[64], close[64];
    const char *s, *e;
    size_t n;
    snprintf(open, sizeof(open), "<%s>", tag);
    snprintf(close, sizeof(close), "</%s>", tag);
    s = strstr(xml, open);
    if (!s) return -1;
    s += strlen(open);
    e = strstr(s, close);
    if (!e) return -1;
    n = (size_t)(e - s);
    if (n >= cap) n = cap - 1;
    memcpy(out, s, n);
    out[n] = 0;
    return 0;
}

/* ------------------------------------------------------------------ */
/* uuid                                                                */
/* ------------------------------------------------------------------ */
static void make_uuid(char out[37]) {
    uint8_t b[16];
    gs_random_bytes(b, sizeof(b));
    b[6] = (uint8_t)((b[6] & 0x0F) | 0x40);
    b[8] = (uint8_t)((b[8] & 0x3F) | 0x80);
    snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
             b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

/* ------------------------------------------------------------------ */
/* serverinfo                                                          */
/* ------------------------------------------------------------------ */
int gs_fetch_serverinfo(const char *host, int use_https, int http_port, int https_port,
                        gs_serverinfo_t *out, char *err, size_t errcap) {
    char uuid[37];
    char url[1024];
    http_resp_t resp;
    char tmp[256];
    int rc = -1;

    memset(out, 0, sizeof(*out));
    out->https_port = 47984;
    make_uuid(uuid);
    snprintf(url, sizeof(url), "%s://%s:%d/serverinfo?uniqueid=%s&uuid=%s",
             use_https ? "https" : "http", host,
             use_https ? https_port : http_port, g_certstore.unique_id, uuid);
    if (http_get(url, 20, &resp) != 0) {
        snprintf(err, errcap, "serverinfo request failed");
        goto done;
    }
    if (!resp.buf) { snprintf(err, errcap, "serverinfo: empty response"); goto done; }
    out->status_code = xml_status_code(resp.buf);
    if (out->status_code != 200) {
        snprintf(err, errcap, "serverinfo status_code=%d", out->status_code);
        goto done;
    }
    xml_get(resp.buf, "hostname", out->hostname, sizeof(out->hostname));
    xml_get(resp.buf, "appversion", out->appversion, sizeof(out->appversion));
    xml_get(resp.buf, "GfeVersion", out->gfeversion, sizeof(out->gfeversion));
    xml_get(resp.buf, "state", out->state, sizeof(out->state));
    if (xml_get(resp.buf, "HttpsPort", tmp, sizeof(tmp)) == 0) out->https_port = atoi(tmp);
    if (xml_get(resp.buf, "PairStatus", tmp, sizeof(tmp)) == 0) out->pair_status = atoi(tmp);
    if (xml_get(resp.buf, "currentgame", tmp, sizeof(tmp)) == 0) out->current_game = atoi(tmp);
    if (xml_get(resp.buf, "ServerCodecModeSupport", tmp, sizeof(tmp)) == 0) out->server_codec_mode_support = atoi(tmp);
    out->major_version = atoi(out->appversion);
    rc = 0;
  done:
    free(resp.buf);
    return rc;
}

/* ------------------------------------------------------------------ */
/* pairing                                                             */
/* ------------------------------------------------------------------ */
static int check_paired_ok(http_resp_t *resp, const char *phase, char *err, size_t errcap) {
    char paired[16];
    int sc;
    if (!resp->buf) { snprintf(err, errcap, "%s: empty response", phase); return -1; }
    sc = xml_status_code(resp->buf);
    if (xml_get(resp->buf, "paired", paired, sizeof(paired)) != 0) {
        snprintf(err, errcap, "%s: no <paired> in response (status_code=%d)", phase, sc);
        return -1;
    }
    if (strcmp(paired, "1") != 0) {
        char sm[128] = "";
        const char *p = strstr(resp->buf, "status_message=\"");
        if (p) {
            const char *e = strchr(p + 16, '"');
            if (e && (size_t)(e - (p + 16)) < sizeof(sm)) {
                memcpy(sm, p + 16, (size_t)(e - (p + 16)));
                sm[e - (p + 16)] = 0;
            }
        }
        snprintf(err, errcap, "%s: paired=0 status_code=%d %s", phase, sc, sm);
        return -1;
    }
    return 0;
}

/* Extract a hex element and decode it. Returns byte count or -1. */
static int xml_get_hex(const char *xml, const char *tag, uint8_t *out, size_t cap) {
    static char hexbuf[16384];
    if (xml_get(xml, tag, hexbuf, sizeof(hexbuf)) != 0) return -1;
    return gs_hex_to_bytes(hexbuf, strlen(hexbuf), out, cap);
}

int gs_pair(const char *host, int http_port, int https_port, const char *pin,
            long phase1_timeout_s, void (*progress)(const char *line),
            char *err, size_t errcap) {
    char uuid[37];
    char url[16384];
    http_resp_t resp;
    int rc = -1;

    uint8_t salt[16];
    char salt_hex[33];
    uint8_t plaincert[8192];
    int plaincert_len;
    mbedtls_x509_crt server_crt;
    uint8_t server_sig[512];
    size_t server_sig_len = 0;
    uint8_t aes_key_full[32];
    const uint8_t *aes_key;
    uint8_t challenge[16], challenge_enc[16];
    char challenge_hex[33];
    uint8_t cr_dec[64];
    int cr_len;
    const uint8_t *server_challenge;
    uint8_t client_secret[16];
    uint8_t hash_in[16 + 512 + 16];
    uint8_t hash[32], hash_enc[32];
    char hash_hex[65];
    uint8_t pairing_secret[1024];
    int pairing_secret_len;
    uint8_t sig[512];
    size_t sig_len = 0;
    uint8_t client_pairing_secret[16 + 512];
    char client_pairing_secret_hex[(16 + 512) * 2 + 1];

    g_progress = progress;
    memset(&resp, 0, sizeof(resp));
    mbedtls_x509_crt_init(&server_crt);

    /* ---- Phase 1: getservercert (blocks until PIN submitted) ---- */
    step("pair phase 1: getservercert (waiting for PIN entry in Sunshine web UI)...");
    if (gs_random_bytes(salt, sizeof(salt)) != 0) {
        snprintf(err, errcap, "random source failed");
        goto done;
    }
    gs_bytes_to_hex(salt, sizeof(salt), salt_hex);
    make_uuid(uuid);
    snprintf(url, sizeof(url),
             "http://%s:%d/pair?uniqueid=%s&uuid=%s&devicename=%s&updateState=1"
             "&phrase=getservercert&salt=%s&clientcert=%s",
             host, http_port, g_certstore.unique_id, uuid, GS_DEVICE_NAME,
             salt_hex, g_certstore.cert_hex);
    if (http_get(url, phase1_timeout_s, &resp) != 0) {
        snprintf(err, errcap, "phase 1 request failed (timeout or network)");
        goto done;
    }
    if (check_paired_ok(&resp, "phase 1", err, errcap) != 0) goto done;
    plaincert_len = xml_get_hex(resp.buf, "plaincert", plaincert, sizeof(plaincert) - 1);
    if (plaincert_len <= 0) {
        snprintf(err, errcap, "phase 1: no plaincert in response");
        goto done;
    }
    plaincert[plaincert_len] = 0;
    if (mbedtls_x509_crt_parse(&server_crt, plaincert, (size_t)plaincert_len + 1) != 0) {
        snprintf(err, errcap, "phase 1: server certificate did not parse");
        goto done;
    }
    /* server cert signature bytes, via our DER walker on the raw cert */
    {
        if (gs_cert_signature_from_der(server_crt.raw.p, server_crt.raw.len,
                                       server_sig, sizeof(server_sig), &server_sig_len) != 0) {
            snprintf(err, errcap, "phase 1: could not extract server cert signature");
            goto done;
        }
    }
    step("pair phase 1 OK: server certificate received");

    /* AES key = SHA256(salt || pin)[0..16) */
    {
        uint8_t salt_pin[16 + 4];
        memcpy(salt_pin, salt, 16);
        memcpy(salt_pin + 16, pin, 4);
        gs_sha256(salt_pin, sizeof(salt_pin), aes_key_full);
        aes_key = aes_key_full;
    }

    /* ---- Phase 2: clientchallenge ---- */
    step("pair phase 2: clientchallenge...");
    if (gs_random_bytes(challenge, sizeof(challenge)) != 0) {
        snprintf(err, errcap, "random source failed");
        goto done;
    }
    if (gs_aes128_ecb_encrypt(aes_key, challenge, 16, challenge_enc) != 0) {
        snprintf(err, errcap, "phase 2: AES encrypt failed");
        goto done;
    }
    gs_bytes_to_hex(challenge_enc, 16, challenge_hex);
    make_uuid(uuid);
    snprintf(url, sizeof(url),
             "http://%s:%d/pair?uniqueid=%s&uuid=%s&devicename=%s&updateState=1&clientchallenge=%s",
             host, http_port, g_certstore.unique_id, uuid, GS_DEVICE_NAME, challenge_hex);
    free(resp.buf); memset(&resp, 0, sizeof(resp));
    if (http_get(url, 30, &resp) != 0) {
        snprintf(err, errcap, "phase 2 request failed");
        goto done;
    }
    if (check_paired_ok(&resp, "phase 2", err, errcap) != 0) goto done;
    cr_len = xml_get_hex(resp.buf, "challengeresponse", cr_dec, sizeof(cr_dec));
    if (cr_len < 48) {
        snprintf(err, errcap, "phase 2: challengeresponse too short (%d bytes)", cr_len);
        goto done;
    }
    if (gs_aes128_ecb_decrypt(aes_key, cr_dec, (size_t)(cr_len / 16 * 16), cr_dec) != 0) {
        snprintf(err, errcap, "phase 2: AES decrypt failed");
        goto done;
    }
    server_challenge = cr_dec + 32; /* hash(32) || server challenge(16) */
    step("pair phase 2 OK: server challenge received");

    /* ---- Phase 3: serverchallengeresp ---- */
    step("pair phase 3: serverchallengeresp...");
    if (gs_random_bytes(client_secret, sizeof(client_secret)) != 0) {
        snprintf(err, errcap, "random source failed");
        goto done;
    }
    memcpy(hash_in, server_challenge, 16);
    memcpy(hash_in + 16, g_certstore.cert_sig, g_certstore.cert_sig_len);
    memcpy(hash_in + 16 + g_certstore.cert_sig_len, client_secret, 16);
    gs_sha256(hash_in, 16 + g_certstore.cert_sig_len + 16, hash);
    if (gs_aes128_ecb_encrypt(aes_key, hash, 32, hash_enc) != 0) {
        snprintf(err, errcap, "phase 3: AES encrypt failed");
        goto done;
    }
    gs_bytes_to_hex(hash_enc, 32, hash_hex);
    make_uuid(uuid);
    snprintf(url, sizeof(url),
             "http://%s:%d/pair?uniqueid=%s&uuid=%s&devicename=%s&updateState=1&serverchallengeresp=%s",
             host, http_port, g_certstore.unique_id, uuid, GS_DEVICE_NAME, hash_hex);
    free(resp.buf); memset(&resp, 0, sizeof(resp));
    if (http_get(url, 30, &resp) != 0) {
        snprintf(err, errcap, "phase 3 request failed");
        goto done;
    }
    if (check_paired_ok(&resp, "phase 3", err, errcap) != 0) goto done;
    pairing_secret_len = xml_get_hex(resp.buf, "pairingsecret", pairing_secret, sizeof(pairing_secret));
    if (pairing_secret_len <= 16) {
        snprintf(err, errcap, "phase 3: pairingsecret too short (%d)", pairing_secret_len);
        goto done;
    }
    /* Verify server signature over its 16-byte secret (anti-MITM). */
    gs_sha256(pairing_secret, 16, hash);
    if (mbedtls_pk_verify(&server_crt.pk, MBEDTLS_MD_SHA256, hash, 32,
                          pairing_secret + 16, (size_t)(pairing_secret_len - 16)) != 0) {
        snprintf(err, errcap, "phase 3: server signature verification FAILED (possible MITM)");
        goto done;
    }
    (void)server_sig; (void)server_sig_len; /* extracted for completeness/logging */
    step("pair phase 3 OK: server signature verified");

    /* ---- Phase 4a: clientpairingsecret (HTTP) ---- */
    step("pair phase 4: clientpairingsecret...");
    gs_sha256(client_secret, sizeof(client_secret), hash);
    sig_len = 0;
    if (mbedtls_pk_sign(&g_certstore.pk, MBEDTLS_MD_SHA256, hash, 32,
                        sig, &sig_len, certstore_rng, NULL) != 0 || sig_len == 0) {
        snprintf(err, errcap, "phase 4: signing client secret failed");
        goto done;
    }
    memcpy(client_pairing_secret, client_secret, 16);
    memcpy(client_pairing_secret + 16, sig, sig_len);
    gs_bytes_to_hex(client_pairing_secret, 16 + sig_len, client_pairing_secret_hex);
    make_uuid(uuid);
    snprintf(url, sizeof(url),
             "http://%s:%d/pair?uniqueid=%s&uuid=%s&devicename=%s&updateState=1&clientpairingsecret=%s",
             host, http_port, g_certstore.unique_id, uuid, GS_DEVICE_NAME,
             client_pairing_secret_hex);
    free(resp.buf); memset(&resp, 0, sizeof(resp));
    if (http_get(url, 30, &resp) != 0) {
        snprintf(err, errcap, "phase 4 request failed");
        goto done;
    }
    if (check_paired_ok(&resp, "phase 4", err, errcap) != 0) goto done;
    step("pair phase 4 OK: client authorized by Sunshine");

    /* ---- Phase 4b: pairchallenge over HTTPS (client-cert check) ---- */
    step("pair phase 5: pairchallenge over HTTPS...");
    make_uuid(uuid);
    snprintf(url, sizeof(url),
             "https://%s:%d/pair?uniqueid=%s&uuid=%s&devicename=%s&updateState=1&phrase=pairchallenge",
             host, https_port, g_certstore.unique_id, uuid, GS_DEVICE_NAME);
    free(resp.buf); memset(&resp, 0, sizeof(resp));
    if (http_get(url, 30, &resp) != 0) {
        snprintf(err, errcap, "phase 5 (HTTPS pairchallenge) request failed");
        goto done;
    }
    if (check_paired_ok(&resp, "phase 5", err, errcap) != 0) goto done;
    step("pair phase 5 OK: HTTPS client certificate accepted");
    rc = 0;

  done:
    free(resp.buf);
    mbedtls_x509_crt_free(&server_crt);
    g_progress = NULL;
    return rc;
}

int gs_unpair(const char *host, int http_port) {
    char uuid[37];
    char url[1024];
    http_resp_t resp;
    int rc;
    make_uuid(uuid);
    snprintf(url, sizeof(url), "http://%s:%d/unpair?uniqueid=%s&uuid=%s",
             host, http_port, g_certstore.unique_id, uuid);
    rc = http_get(url, 15, &resp);
    free(resp.buf);
    return rc;
}

/* ------------------------------------------------------------------ */
/* app list                                                            */
/* ------------------------------------------------------------------ */
int gs_fetch_applist(const char *host, int https_port, gs_app_t *apps, int max_apps,
                     int *count, char *err, size_t errcap) {
    char uuid[37];
    char url[1024];
    http_resp_t resp;
    int rc = -1;
    int n = 0;

    *count = 0;
    memset(&resp, 0, sizeof(resp));
    make_uuid(uuid);
    snprintf(url, sizeof(url), "https://%s:%d/applist?uniqueid=%s&uuid=%s",
             host, https_port, g_certstore.unique_id, uuid);
    if (http_get(url, 20, &resp) != 0) {
        snprintf(err, errcap, "applist request failed");
        goto done;
    }
    if (!resp.buf) { snprintf(err, errcap, "applist: empty response"); goto done; }
    if (xml_status_code(resp.buf) != 200) {
        snprintf(err, errcap, "applist status_code=%d", xml_status_code(resp.buf));
        goto done;
    }
    {
        const char *p = resp.buf;
        while (n < max_apps && (p = strstr(p, "<App>")) != NULL) {
            const char *e = strstr(p, "</App>");
            char idbuf[32], titlebuf[128];
            size_t blen;
            char *block;
            if (!e) break;
            blen = (size_t)(e - p) + strlen("</App>");
            block = (char *)malloc(blen + 1);
            if (!block) break;
            memcpy(block, p, blen);
            block[blen] = 0;
            if (xml_get(block, "ID", idbuf, sizeof(idbuf)) == 0 &&
                xml_get(block, "AppTitle", titlebuf, sizeof(titlebuf)) == 0) {
                apps[n].id = atoi(idbuf);
                snprintf(apps[n].title, sizeof(apps[n].title), "%s", titlebuf);
                n++;
            }
            free(block);
            p = e + strlen("</App>");
        }
    }
    *count = n;
    rc = 0;
  done:
    free(resp.buf);
    return rc;
}

/* ------------------------------------------------------------------ */
/* launch / resume / cancel - moonlight-embedded gs_start_app and    */
/* gs_quit_app semantics, re-implemented on this file's transport.   */
/* ------------------------------------------------------------------ */
int gs_launch_app(const char *host, int https_port, int appid, int current_game,
                  int width, int height, int fps, int surround_info,
                  const char *extra_params, gs_launch_t *out,
                  char *err, size_t errcap) {
    uint8_t iv_seed[4];
    uint32_t v, rikeyid_net;
    char rikey_hex[33];
    char uuid[37];
    char url[2048];
    http_resp_t resp;
    char tmp[1024];
    int rc = -1;

    memset(out, 0, sizeof(*out));
    memset(&resp, 0, sizeof(resp));

    /* rikey + rikeyid, byte-for-byte the moonlight-embedded way:
     * the AES key is 16 random bytes (hex in the URL, raw bytes
     * for the stream config); the IV is 4 random bytes followed
     * by zeros, and rikeyid is those 4 bytes read as a u32 and
     * byte-swapped to network order, printed as a signed decimal.
     * Session 6 (audit M3): the RNG results are CHECKED - the old
     * code ignored them, so a failed random source would have
     * launched with uninitialized stack bytes as the stream's
     * AES key/IV and failed later, elsewhere, with no log line
     * pointing at the cause. Fail the launch here, loudly. */
    if (gs_random_bytes(out->rikey, sizeof(out->rikey)) != 0 ||
        gs_random_bytes(iv_seed, sizeof(iv_seed)) != 0) {
        gs_app_log("launch: gs_random_bytes FAILED for rikey/IV - "
                   "aborting launch (random source failure)");
        snprintf(err, errcap, "random source failed while preparing launch keys");
        return -1;
    }
    memcpy(out->aes_iv, iv_seed, sizeof(iv_seed));
    memcpy(&v, iv_seed, sizeof(v));
    rikeyid_net = htonl(v);
    out->rikeyid = rikeyid_net;
    gs_bytes_to_hex(out->rikey, sizeof(out->rikey), rikey_hex);

    make_uuid(uuid);
    snprintf(url, sizeof(url),
             "https://%s:%d/%s?uniqueid=%s&uuid=%s&appid=%d&mode=%dx%dx%d"
             "&additionalStates=1&sops=%d&rikey=%s&rikeyid=%d"
             "&localAudioPlayMode=%d&surroundAudioInfo=%d"
             "&remoteControllersBitmap=%d&gcmap=%d%s",
             host, https_port, current_game ? "resume" : "launch",
             g_certstore.unique_id, uuid, appid, width, height, fps,
             1 /* sops */, rikey_hex, (int)rikeyid_net,
             0 /* localAudioPlayMode: stream the audio to the client */,
             surround_info,
             0 /* remoteControllersBitmap: no input in this slice */,
             0 /* gcmap */,
             extra_params ? extra_params : "");
    if (http_get(url, 30, &resp) != 0) {
        snprintf(err, errcap, "%s request failed", current_game ? "resume" : "launch");
        goto done;
    }
    if (!resp.buf) { snprintf(err, errcap, "launch: empty response"); goto done; }
    if (xml_status_code(resp.buf) != 200) {
        snprintf(err, errcap, "launch status_code=%d", xml_status_code(resp.buf));
        goto done;
    }
    if (xml_get(resp.buf, "gamesession", tmp, sizeof(tmp)) != 0 &&
        xml_get(resp.buf, "resume", tmp, sizeof(tmp)) != 0) {
        snprintf(err, errcap, "launch: no gamesession in the response");
        goto done;
    }
    if (strcmp(tmp, "0") == 0) {
        snprintf(err, errcap, "launch refused by host (gamesession=0)");
        goto done;
    }
    out->gamesession = atoi(tmp);
    (void)xml_get(resp.buf, "sessionUrl0", out->rtsp_url, sizeof(out->rtsp_url));
    rc = 0;
  done:
    free(resp.buf);
    return rc;
}

int gs_quit_app(const char *host, int https_port, char *err, size_t errcap) {
    char uuid[37];
    char url[1024];
    http_resp_t resp;
    char tmp[64];
    int rc = -1;

    memset(&resp, 0, sizeof(resp));
    make_uuid(uuid);
    snprintf(url, sizeof(url), "https://%s:%d/cancel?uniqueid=%s&uuid=%s",
             host, https_port, g_certstore.unique_id, uuid);
    if (http_get(url, 15, &resp) != 0) {
        snprintf(err, errcap, "cancel request failed");
        goto done;
    }
    if (!resp.buf) { snprintf(err, errcap, "cancel: empty response"); goto done; }
    if (xml_get(resp.buf, "cancel", tmp, sizeof(tmp)) == 0 && strcmp(tmp, "0") == 0) {
        snprintf(err, errcap, "cancel refused by host (cancel=0)");
        goto done;
    }
    rc = 0;
  done:
    free(resp.buf);
    return rc;
}
