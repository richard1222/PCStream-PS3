/*
 * PCStream-PS3 v1.10 (session 13) - user settings (see settings.h).
 *
 * File format, one key per line:
 *   fps=60
 *   bitrate_kbps=20000
 *   mac=74:56:3C:9C:E3:1C
 *   resolution=720        (or 1080)
 * Unknown keys are ignored; invalid values fall back to the
 * default for that key only, never to a failed load.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

#include "settings.h"
#include "applog.h"

/* Same USRDIR literal as main.c's APP_DIR - the settings file
 * lives next to stream-client.log and the keys folder. */
#define SETTINGS_PATH "/dev_hdd0/game/STRM00003/USRDIR/settings.txt"

#define DEFAULT_FPS          60
#define DEFAULT_BITRATE_KBPS 20000
#define DEFAULT_MAC          "74:56:3C:9C:E3:1C"
#define DEFAULT_RES1080      0

const int g_settings_bitrates[] = { 10000, 15000, 20000, 30000, 40000 };
const int g_settings_bitrate_count =
    (int)(sizeof(g_settings_bitrates) / sizeof(g_settings_bitrates[0]));

settings_t g_settings = { DEFAULT_FPS, DEFAULT_BITRATE_KBPS, DEFAULT_MAC,
                          DEFAULT_RES1080 };

static int bitrate_valid(int kbps) {
    int i;
    for (i = 0; i < g_settings_bitrate_count; i++)
        if (g_settings_bitrates[i] == kbps) return 1;
    return 0;
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Accept "74:56:3C:9C:E3:1C" or "74-56-3C-9C-E3-1C"; on success
 * write the normalized uppercase colon form into out[18]. */
static int mac_normalize(const char *in, char out[18]) {
    int byte = 0, hi = -1;
    const char *p = in;
    char tmp[18];
    int tp = 0;
    while (*p && byte < 6) {
        int v = hexval(*p);
        if (v >= 0) {
            if (hi < 0) {
                hi = v;
            } else {
                int b = (hi << 4) | v;
                static const char hexd[] = "0123456789ABCDEF";
                if (byte) tmp[tp++] = ':';
                tmp[tp++] = hexd[(b >> 4) & 15];
                tmp[tp++] = hexd[b & 15];
                byte++;
                hi = -1;
            }
            p++;
        } else if (*p == ':' || *p == '-') {
            if (hi >= 0) return 0; /* single nibble before separator */
            p++;
        } else {
            return 0;
        }
    }
    if (byte != 6 || hi >= 0 || *p) return 0;
    tmp[tp] = 0;
    memcpy(out, tmp, (size_t)tp + 1);
    return 1;
}

void settings_load(void) {
    FILE *f;
    char line[128];

    g_settings.fps = DEFAULT_FPS;
    g_settings.bitrate_kbps = DEFAULT_BITRATE_KBPS;
    snprintf(g_settings.mac, sizeof(g_settings.mac), "%s", DEFAULT_MAC);
    g_settings.res1080 = DEFAULT_RES1080;

    f = fopen(SETTINGS_PATH, "rb");
    if (!f) {
        app_logf("settings: no settings.txt - defaults (fps=%d, bitrate=%d kbps, mac=%s, resolution=%d)",
                 g_settings.fps, g_settings.bitrate_kbps, g_settings.mac,
                 g_settings.res1080 ? 1080 : 720);
        return;
    }
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        char *val;
        if (!eq) continue;
        *eq = 0;
        val = eq + 1;
        while (*val && isspace((unsigned char)*val)) val++;
        val[strcspn(val, "\r\n")] = 0;
        if (strcmp(line, "fps") == 0) {
            int v = atoi(val);
            if (v == 30 || v == 60) g_settings.fps = v;
        } else if (strcmp(line, "bitrate_kbps") == 0) {
            int v = atoi(val);
            if (bitrate_valid(v)) g_settings.bitrate_kbps = v;
        } else if (strcmp(line, "mac") == 0) {
            char norm[18];
            if (mac_normalize(val, norm))
                snprintf(g_settings.mac, sizeof(g_settings.mac), "%s", norm);
        } else if (strcmp(line, "resolution") == 0) {
            int v = atoi(val);
            if (v == 1080) g_settings.res1080 = 1;
            else if (v == 720) g_settings.res1080 = 0;
        }
    }
    fclose(f);
    app_logf("settings: loaded fps=%d, bitrate=%d kbps, mac=%s, resolution=%d",
             g_settings.fps, g_settings.bitrate_kbps, g_settings.mac,
             g_settings.res1080 ? 1080 : 720);
}

void settings_save(void) {
    FILE *f = fopen(SETTINGS_PATH, "wb");
    if (!f) {
        app_log("settings: WARNING - could not open settings.txt for writing");
        return;
    }
    fprintf(f, "fps=%d\nbitrate_kbps=%d\nmac=%s\nresolution=%d\n",
            g_settings.fps, g_settings.bitrate_kbps, g_settings.mac,
            g_settings.res1080 ? 1080 : 720);
    fclose(f);
    app_logf("settings: saved fps=%d, bitrate=%d kbps, mac=%s, resolution=%d",
             g_settings.fps, g_settings.bitrate_kbps, g_settings.mac,
             g_settings.res1080 ? 1080 : 720);
}

int stream_width(void)  { return g_settings.res1080 ? 1920 : 1280; }
int stream_height(void) { return g_settings.res1080 ? 1080 : 720; }

int settings_bitrate_index(void) {
    int i;
    for (i = 0; i < g_settings_bitrate_count; i++)
        if (g_settings_bitrates[i] == g_settings.bitrate_kbps) return i;
    return 2; /* the 20000 default's slot */
}

void settings_cycle_bitrate(int dir) {
    int i = settings_bitrate_index();
    i = (i + dir) % g_settings_bitrate_count;
    if (i < 0) i += g_settings_bitrate_count;
    g_settings.bitrate_kbps = g_settings_bitrates[i];
}
