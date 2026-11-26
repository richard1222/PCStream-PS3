/*
 * StreamPS3 pairing test - GameStream server-info + pairing layer.
 *
 * A from-scratch port of moonlight-embedded's libgamestream protocol
 * surface (serverinfo + the 4-phase pair handshake) with the OpenSSL
 * internals replaced by mbedtls 2.28 / the M1 PSA shim:
 *   - transport: libcurl (portlibs build, mbedtls TLS backend),
 *     client-certificate auth for the HTTPS endpoints;
 *   - AES-128-ECB challenge/response: PSA shim (gs_crypto.c);
 *   - SHA-256: mbedtls classic; RSA sign/verify: mbedtls_pk;
 *   - client identity: certstore.c.
 *
 * Sunshine notes (verified against LizardByte/Sunshine master,
 * src/nvhttp.cpp + src/crypto.cpp, 2026-11-16):
 *   - Phase 1 (phrase=getservercert) is ASYNCHRONOUS: Sunshine holds
 *     the HTTP response open until the user submits the PIN in the
 *     web UI, then answers with plaincert. Callers must use a long
 *     timeout for phase 1 and treat it as "waiting for the user".
 *   - AES key = first 16 bytes of SHA256(salt || pin-ascii).
 *   - Phase order is enforced server-side per uniqueid session.
 *   - Phase 4 (phrase=pairchallenge) runs over HTTPS and only
 *     succeeds if the TLS client certificate was authorized by the
 *     earlier phases.
 */
#ifndef GAMESTREAM_H
#define GAMESTREAM_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int  status_code;          /* XML root status_code */
    char hostname[128];
    char appversion[64];
    char gfeversion[64];
    char state[96];
    int  https_port;           /* from HttpsPort, default 47984 */
    int  pair_status;
    int  current_game;
    int  major_version;        /* atoi(appversion) */
    int  server_codec_mode_support; /* ServerCodecModeSupport bitmask */
} gs_serverinfo_t;

/* One-time init; needs certstore ready (cert/key file paths). */
int gs_http_init(void);

/*
 * Fetch /serverinfo. use_https != 0 uses https_port (client-cert TLS),
 * otherwise http_port. Returns 0 and fills *out on success.
 */
int gs_fetch_serverinfo(const char *host, int use_https, int http_port, int https_port,
                        gs_serverinfo_t *out, char *err, size_t errcap);

/*
 * Run the full pairing handshake against an unpaired Sunshine.
 * pin = the 4 ASCII digits shown to the user. phase1_timeout_s bounds
 * the wait for the user to submit the PIN in the Sunshine web UI.
 * progress (optional) is called with human-readable step lines.
 * Returns 0 on success; err receives a short reason on failure.
 */
int gs_pair(const char *host, int http_port, int https_port, const char *pin,
            long phase1_timeout_s, void (*progress)(const char *line),
            char *err, size_t errcap);

/* Best-effort /unpair (not used automatically; exposed for tooling). */
int gs_unpair(const char *host, int http_port);

/* ------------------------------------------------------------------ */
/* app list + session management (client build)                        */
/* ------------------------------------------------------------------ */
typedef struct {
    int  id;
    char title[128];
} gs_app_t;

/* Fetch /applist over HTTPS. Returns 0 and up to max_apps entries. */
int gs_fetch_applist(const char *host, int https_port, gs_app_t *apps, int max_apps,
                     int *count, char *err, size_t errcap);

typedef struct {
    char     rtsp_url[512]; /* sessionUrl0 from the launch response (may be empty) */
    uint8_t  rikey[16];     /* remote input AES key (raw bytes for the stream config) */
    uint8_t  aes_iv[16];    /* remote input AES IV (first 4 bytes random, rest zero) */
    uint32_t rikeyid;       /* the exact integer sent in the launch URL */
    int      gamesession;   /* parsed gamesession/resume value */
} gs_launch_t;

/*
 * Launch (or, when current_game != 0, resume) an app on the host -
 * moonlight-embedded gs_start_app semantics. Generates the rikey /
 * rikeyid pair and returns everything the stream configuration
 * needs. extra_params is appended verbatim to the query string
 * (pass LiGetLaunchUrlQueryParameters()).
 */
int gs_launch_app(const char *host, int https_port, int appid, int current_game,
                  int width, int height, int fps, int surround_info,
                  const char *extra_params, gs_launch_t *out,
                  char *err, size_t errcap);

/* End the running app/session on the host (/cancel). */
int gs_quit_app(const char *host, int https_port, char *err, size_t errcap);

#endif
