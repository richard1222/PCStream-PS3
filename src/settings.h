/*
 * PCStream-PS3 v1.10 (session 13) - user settings.
 *
 * Persisted as plain key=value lines in USRDIR/settings.txt -
 * the same folder as the log, the paired keys and the font
 * (main.c's APP_DIR). Loaded once at boot; the pre-connect
 * menu saves on EVERY change, so a pick is never lost to a
 * power cut or a hard exit.
 *
 * A missing or corrupt file is not an error: the defaults are
 * exactly the values v1.00 compiled in (60 fps, 20000 kbps),
 * so a fresh install behaves like the old build until the
 * user changes something. The MAC default is Rich's host PC
 * (the Sunshine box at 192.168.1.240) - it is the Wake-on-LAN
 * target, editable in the file if the PC ever changes.
 */
#ifndef SETTINGS_H
#define SETTINGS_H

typedef struct {
    int  fps;          /* 30 or 60 (default 60) */
    int  bitrate_kbps; /* one of g_settings_bitrates (default 20000) */
    char mac[18];      /* "74:56:3C:9C:E3:1C" - WoL target */
    int  res1080;      /* 0 = 1280x720 (default, v1.00 behavior), 1 = 1920x1080 */
} settings_t;

extern settings_t g_settings;
extern const int g_settings_bitrates[];
extern const int g_settings_bitrate_count;

/* Load settings.txt over the defaults; logs what it found. */
void settings_load(void);

/* Write the current values back to settings.txt. */
void settings_save(void);

/* Index of the current bitrate in g_settings_bitrates. */
int  settings_bitrate_index(void);

/* Move the bitrate one step (dir = +1/-1, wraps); caller saves. */
void settings_cycle_bitrate(int dir);

/* The stream dimensions implied by res1080. ONE source of truth:
 * session.c requests exactly these from Sunshine and main.c
 * presents exactly these, so the two can never disagree. */
int  stream_width(void);
int  stream_height(void);

#endif
