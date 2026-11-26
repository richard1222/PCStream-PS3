/*
 * PCStream-PS3 - Moonlight/Sunshine streaming client for PS3
 * (M1 session 5, APPID STRM00003 - the title ID deliberately
 * does NOT follow the public name Rich picked in session 5;
 * the paired identity lives under STRM00003's folder).
 * Project codename: StreamPS3.
 *
 * What this build does:
 *   1. loads the paired client identity from THIS app's own keys
 *      folder (STRM00003/USRDIR/keys - the paired set was restored
 *      there in session 4 and verified byte-for-byte), so the
 *      Sunshine pairing from session 2 carries over and no longer
 *      depends on the pairing test app staying installed. The
 *      pairing app's folder (STRM00002/USRDIR/keys) is kept only
 *      as a legacy fallback;
 *   2. fetches Sunshine /serverinfo over HTTPS, finds the
 *      "Desktop" app in /applist, and launches (or resumes) it;
 *   3. runs the session on a worker thread: RTSP handshake via
 *      moonlight-common-c's LiStartConnection(), then the worker
 *      waits for the stream to end while the H.264 video is
 *      decoded by the PS3 hardware decoder (cellVdec, the
 *      iteration-9-proven backend in ps3vdec.c) and presented
 *      at stream rate;
 *   4. presents the stream FULLSCREEN: the decoded 1280x720
 *      frame is drawn as an RSX texture on a fullscreen quad
 *      into a 1920x1080 display buffer and hardware-flipped
 *      (rsxpresent.c - session 7; sessions 4-6 presented via
 *      SDL and the picture covered barely 4/9 of the TV in
 *      session 4, then wedged in SDL's flip wait in session 6);
 *   5. forwards the DualShock 3 to the PC as a virtual gamepad
 *      (session.c's input thread; Sunshine + ViGEmBus host it);
 *   6. plays the stream's audio: Opus decoded by libopus into a
 *      bounded jitter ring drained by a dedicated thread into a
 *      libaudio port (session.c - session 7; session 6 drained
 *      it via SDL's audio callback, which never fired once).
 *
 * Session 6 is the DISPLAY + AUDIO build. Session 5's hardware
 * run proved the decoder flawless and input perfect, but the
 * picture ran at ~15 fps and then froze mid-stream: the display
 * path was the bottleneck and the wedge. Three fixes here:
 *   - the renderer: session 5 forced SDL's SOFTWARE renderer
 *     (iteration 9's choice), so the 720p->1080p scale, the
 *     full-screen clear, and the present all ran on the PPU.
 *     This build enumerates the render drivers, prefers the
 *     accelerated PSL1GHT/RSX driver (GPU scaling), and only
 *     falls back to software if it must; the redundant
 *     RenderClear in the video path is gone either way.
 *   - the frame hand-off: ps3vdec's double buffer let the vdec
 *     callback overwrite the picture being presented (audit
 *     M2). It is now a state-claimed ring - see ps3vdec.h.
 *   - the watchdog watches the PICTURE, not just the UI loop:
 *     while streaming, 20 s without a presented frame (worker
 *     still alive) force-exits via sysProcessExit(3) and logs
 *     to watchdog.log - session 5's frozen picture would have
 *     rescued itself to the XMB instead of needing a power-off.
 *
 * Session 7 is the SDL-REMOVAL build. Session 6's hardware run
 * was the cleanest possible indictment: RSX renderer engaged,
 * present ~15 ms, display matched arrival ~25 fps, ring
 * counters perfectly clean - then presenting froze solid at
 * frame 199 with no error lines, and audio decoded exactly 68
 * packets (68 x 960 B = the 64 KB ring, filled and never
 * drained: SDL's audio callback never fired once), while
 * everything that was NOT SDL (worker, vdec, input, network,
 * RTT 1 ms) ran flawlessly and the watchdog self-rescued at
 * ~t=28 s. Disassembly of the shipped libSDL2.a afterwards
 * showed why video died: PSL1GHT_RenderPresent waits for the
 * flip status in an UNBOUNDED usleep loop. So this build takes
 * SDL out of the media path entirely: video is presented by
 * direct RSX/GCM (rsxpresent.c, GR33N-style, with every wait
 * hard-bounded), audio is output through libaudio by our own
 * thread (session.c), and SDL remains only where it has proven
 * harmless - the static status screens.
 *
 * Session 8 is the OWNERSHIP build. Session 7's hardware run
 * indicted the last shared resource: the presenter borrowed
 * SDL's gcm context, and its present crawled at ~0.93 fps
 * from frame 1 (1074 ms/frame with its bounded waits never
 * firing) before stopping at frame 19; after the final stats
 * print, ALL threads' logging then ceased simultaneously for
 * ~20 s until the watchdog rescue. So: the presenter now
 * creates and owns its RSX context outright (rsxpresent.c -
 * GR33N's architecture, no SDL video anywhere, async flips
 * with a bounded poll, per-segment timing); the logger can
 * never block a thread (sys-mutex trylock, drop-and-count);
 * RTT is sampled by the worker into a plain atomic (no
 * moonlight getter gates logging or the display loop); and
 * the watchdog carries per-thread heartbeat forensics, so
 * the next stall names its thread in the rescue line itself.
 *
 * Session 5 quit gestures: CIRCLE is the game's B button while
 * streaming, so quitting is the PS button, or the combo
 * START+SELECT+L1+R1, which the input thread detects. CIRCLE
 * still quits on the non-streaming status/result screens.
 *
 * Session 4 is the ANTI-FREEZE build (sessions 2-3 wedged this
 * console three times). The exit contract:
 *   - the main thread NEVER calls a blocking library/decoder/
 *     network function: quit (PS button / quit combo / CIRCLE
 *     on the menus) only sets a flag via session_request_stop();
 *     all teardown runs on the worker thread, in bounded steps
 *     (see session.c);
 *   - when the session reaches an end state (done, failed, or
 *     tearing down), the status screen auto-exits after a short
 *     countdown even if nobody presses anything, and even if the
 *     worker is still tearing down;
 *   - the watchdog force-exits via sysProcessExit() and logs
 *     through its OWN raw fd (never the shared log file or its
 *     mutex, which a wedged thread could hold); its threshold
 *     drops from 120 s to 20 s once the session is in an end
 *     state, so a frozen result screen rescues itself fast;
 *   - the final exit is sysProcessExit() directly - no fclose,
 *     no cleanup that a wedged thread could block (every log
 *     line is already fflush'd at write time).
 *
 * Log: /dev_hdd0/game/STRM00003/USRDIR/stream-client.log
 * Watchdog note (if it ever fires): STRM00003/USRDIR/watchdog.log
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <fcntl.h>  /* open() - the watchdog's private log fd */
#include <unistd.h> /* write() */

#include <ppu-types.h>
#include <sysmodule/sysmodule.h>
#include <sysutil/sysutil.h>
#include <sys/process.h>
#include <sys/thread.h>
#include <sys/mutex.h>   /* session 8: trylock logging */
#include <sys/systime.h> /* session 8: app_now_ms / sysUsleep */
#include <io/pad.h>
#include <net/net.h>
#include <net/netctl.h>
#include <SDL.h>

#include "ui.h"
#include "applog.h"
#include "gs_crypto.h"
#include "certstore.h"
#include "gamestream.h"
#include "ps3vdec.h"
#include "rsxpresent.h"
#include "session.h"
#include "settings.h" /* v1.10 (session 13): settings.txt */
#include "wol.h"      /* v1.10 (session 13): Wake-on-LAN */

#define APP_DIR   "/dev_hdd0/game/STRM00003/USRDIR"
#define LOG_PATH  APP_DIR "/stream-client.log"
#define LOG_ALT   "/dev_hdd0/tmp/stream-client.log"
#define FONT_PATH APP_DIR "/fonts/NotoSans-Regular.ttf"

/* Session 4: THIS app's own keys folder is the primary identity
 * store - the paired set (uniqueid 44F0D0D88E5C7C49, the exact
 * certificate Sunshine authorized in session 2) was restored into
 * it from the neptune backup and verified byte-for-byte, after
 * session 3's run 1 proved the old arrangement fragile: the
 * pairing test app's folder had been deleted from the console,
 * taking the only keys copy with it, and the client fell back to
 * a fresh unpaired identity that Sunshine rejected with a 401.
 * The pairing app's folder remains only as a legacy fallback. */
#define KEY_DIR_OWN    APP_DIR "/keys"
#define KEY_DIR_PAIRED "/dev_hdd0/game/STRM00002/USRDIR/keys"

/* The stream is fixed at 1280x720, so the video texture and the
 * decoder frame pitch use STREAM_W/STREAM_H. The WINDOW is a
 * different size: it follows the actual display mode (g_win_w /
 * g_win_h, set in main() before the window is created) so the
 * renderer's full-output copy fills the whole TV. */
#define STREAM_W 1280
#define STREAM_H 720

static int g_win_w = STREAM_W; /* fallback until the mode query runs */
static int g_win_h = STREAM_H;

/* ------------------------------------------------------------------ */
/* logging + status screen lines                                       */
/* ------------------------------------------------------------------ */
static FILE *g_log;

/* Session 8: logging can never seize the process. The old
 * design guarded the log FILE with an SDL mutex taken with a
 * BLOCKING lock - session 7's terminal event (every thread's
 * logging ceasing simultaneously for ~20 s after a stats
 * print) is what a shared-lock seizure looks like. Now the
 * log mutex is an LV2 sys mutex taken with TryLock ONLY: a
 * caller who finds it held drops the line, bumps
 * g_log_dropped, and moves on. A thread wedged inside a
 * write can cost us log lines; it can never again cost us
 * the process. The status-screen lines have their own mutex,
 * also trylock-only, snapshotted by the renderer. */
static sys_mutex_t g_log_mutex;
static int g_log_mutex_ok = 0;
static sys_mutex_t g_status_mutex;
static int g_status_mutex_ok = 0;
static volatile u32 g_log_dropped = 0;
static volatile u32 g_status_dropped = 0;

static char g_status[10][192];
static int g_status_count;
static volatile int g_status_dirty = 1;
static char g_headline[192] = "Starting...";

/* Session 8 heartbeats: one lock-free counter per long-lived
 * thread, bumped by app_heartbeat(); the watchdog samples
 * them for its rescue forensics. */
volatile u32 g_thread_heartbeats[HB_COUNT] = { 0, 0, 0, 0 };

void app_heartbeat(int id) {
    if (id >= 0 && id < HB_COUNT)
        __sync_add_and_fetch(&g_thread_heartbeats[id], 1);
}

uint32_t app_log_dropped(void) { return g_log_dropped; }

static void log_init_mutexes(void) {
    sys_mutex_attr_t attr;
    sysMutexAttrInitialize(attr);
    memcpy(attr.name, "log", 4);
    if (sysMutexCreate(&g_log_mutex, &attr) == 0) g_log_mutex_ok = 1;
    sysMutexAttrInitialize(attr);
    memcpy(attr.name, "status", 7);
    if (sysMutexCreate(&g_status_mutex, &attr) == 0) g_status_mutex_ok = 1;
}

/* Monotonic ms for the UI loop and the watchdog - no SDL
 * timer on any path that matters. */
static u32 app_now_ms(void) {
    u64 sec = 0, nsec = 0;
    if (sysGetCurrentTime(&sec, &nsec) != 0) return 0;
    return (u32)(sec * 1000ull + nsec / 1000000ull);
}

static void log_raw(const char *line) {
    if (g_log_mutex_ok && sysMutexTryLock(g_log_mutex) != 0) {
        /* Contended: drop the line, count it, NEVER wait. */
        __sync_add_and_fetch(&g_log_dropped, 1);
        return;
    }
    if (g_log) { fprintf(g_log, "%s\n", line); fflush(g_log); }
    if (g_log_mutex_ok) sysMutexUnlock(g_log_mutex);
}

void app_log(const char *line) { log_raw(line); }

void app_logf(const char *fmt, ...) {
    char buf[640];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    log_raw(buf);
}

/* sink used by gamestream.c */
void gs_app_log(const char *line) { log_raw(line); }

static void push_status(const char *line) {
    if (g_status_mutex_ok && sysMutexTryLock(g_status_mutex) == 0) {
        if (g_status_count < 10) {
            snprintf(g_status[g_status_count++], 192, "%s", line);
        } else {
            memmove(&g_status[0], &g_status[1], sizeof(g_status[0]) * 9);
            snprintf(g_status[9], 192, "%s", line);
        }
        snprintf(g_headline, sizeof(g_headline), "%s", line);
        sysMutexUnlock(g_status_mutex);
        g_status_dirty = 1;
    } else {
        /* Screen update dropped under contention; the log
         * line below still records what happened. */
        __sync_add_and_fetch(&g_status_dropped, 1);
    }
    log_raw(line);
}

void app_status(const char *line) { push_status(line); }

void app_statusf(const char *fmt, ...) {
    char buf[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    push_status(buf);
}

/* ------------------------------------------------------------------ */
/* state                                                               */
/* ------------------------------------------------------------------ */
static volatile int g_quit = 0;         /* sysutil asked us to exit */
static volatile int g_worker_started = 0;
static volatile int g_worker_done = 0;

static void sys_cb(u64 status, u64 parameter, void *userdata) {
    (void)parameter; (void)userdata;
    if (status == SYSUTIL_EXIT_GAME) g_quit = 1;
}

/* ------------------------------------------------------------------ */
/* worker: the whole streaming session (blocking calls live here)      */
/* ------------------------------------------------------------------ */
static void worker_main(void *arg) {
    (void)arg;
    session_run();
    g_worker_done = 1;
    sysThreadExit(0);
}

static int start_worker(void) {
    sys_ppu_thread_t tid;
    if (sysThreadCreate(&tid, worker_main, NULL, 1000, 4 * 1024 * 1024, 1,
                        (char *)"stream-worker") != 0)
        return -1;
    g_worker_started = 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* watchdog: no UI heartbeat for 120 s, or a 2 h absolute cap,        */
/* force-exits the process so the console comes back on its own.      */
/*                                                                    */
/* Session 4 hardening - sessions 2/3 froze in ways this watchdog     */
/* could not rescue:                                                 */
/*   - it used to fprintf() into the SHARED log FILE*. That takes     */
/*     stdio's per-FILE lock, so a thread wedged inside a log         */
/*     fflush could block the watchdog itself (no WATCHDOG line       */
/*     ever appeared in the frozen runs' logs). It now writes         */
/*     through its own raw fd (open/write - no stdio, no SDL          */
/*     mutex) to a separate watchdog.log, then exits.                 */
/*   - it takes no lock the teardown path can hold: it reads only     */
/*     volatile scalars (heartbeat, fast-rescue flag).                */
/*   - once the session reaches an end state (main sets               */
/*     g_fast_rescue: session done/failed/tearing-down, or boot       */
/*     failure), the stall threshold drops to 20 s - a frozen         */
/*     result screen must never sit for two minutes again.            */
/*   - the 2 h cap is longer than the pairing test's 30 min           */
/*     because a healthy stream may legitimately run for hours;       */
/*     the stall trigger is the real protection.                      */
/*   - session 6: it also watches the presented-frame counter -       */
/*     while streaming (worker alive), 20 s with no new presented     */
/*     frame force-exits via sysProcessExit(3). Session 5's wedge     */
/*     froze the picture while the worker stayed healthy, a state     */
/*     the heartbeat check alone could not see.                       */
/* ------------------------------------------------------------------ */
static volatile int g_fast_rescue = 0;
static int g_wd_fd = -1;

/* Session 6: the presented-frame counter, shared with the
 * watchdog (the presentation block below increments it). The
 * watchdog's display-stall check reads only this volatile -
 * no lock, like everything else it touches. */
static volatile u32 g_wd_displayed = 0;

#define WATCHDOG_LOG_PATH APP_DIR "/watchdog.log"

/* Session 8 rescue forensics: EVERY rescue line carries the
 * per-thread heartbeat counters (main/worker/input/audio),
 * each counter's age in ms, and the list of counters that
 * were stale (>3 s without a bump) - so a stall names its
 * thread in one run instead of the next hypothesis round.
 * Session 10 adds the presenter's current stage (a lock-free
 * volatile read): if main is the stale thread, the stage
 * names the exact present-path call family it died in.
 * Written through the watchdog's own raw fd and composed
 * with snprintf only: no locks, no stdio, nothing a wedged
 * thread can hold. */
static u32 g_wd_hb_last[HB_COUNT];
static u32 g_wd_hb_change[HB_COUNT];

static void watchdog_rescue(int code, const char *reason, u32 now) {
    if (g_wd_fd >= 0) {
        static const char *names[HB_COUNT] = { "main", "worker", "input", "audio" };
        char stale[96];
        int sp = 0;
        int i;
        stale[0] = 0;
        for (i = 0; i < HB_COUNT; i++) {
            if (now - g_wd_hb_change[i] > 3000) {
                int k = snprintf(stale + sp, sizeof(stale) - (size_t)sp,
                                 "%s%s", sp ? "," : "", names[i]);
                if (k > 0) sp += k;
            }
        }
        if (sp == 0) snprintf(stale, sizeof(stale), "none");
        {
            char msg[768];
            int n = snprintf(msg, sizeof(msg),
                             "WATCHDOG: %s - force-exiting via sysProcessExit(%d) | "
                             "presented=%u logdrop=%u statusdrop=%u | "
                             "hb main=%u(age %u ms) worker=%u(age %u ms) "
                             "input=%u(age %u ms) audio=%u(age %u ms) | stale: %s | "
                             "stage: %s\n",
                             reason, code,
                             g_wd_displayed, g_log_dropped, g_status_dropped,
                             g_thread_heartbeats[HB_MAIN], now - g_wd_hb_change[HB_MAIN],
                             g_thread_heartbeats[HB_WORKER], now - g_wd_hb_change[HB_WORKER],
                             g_thread_heartbeats[HB_INPUT], now - g_wd_hb_change[HB_INPUT],
                             g_thread_heartbeats[HB_AUDIO], now - g_wd_hb_change[HB_AUDIO],
                             stale, rsxpresent_stage_name());
            if (n > 0) {
                ssize_t w = write(g_wd_fd, msg, (size_t)n);
                (void)w;
            }
        }
    }
    sysProcessExit(code);
}

static void watchdog_main(void *arg) {
    u32 start = app_now_ms();
    u32 last_change = start;
    int i;
    /* Session 6 display-progress tracking. Session 5's wedge
     * froze the picture ~12 s into the stream while the worker
     * kept logging healthily for another 80 s: the heartbeat
     * watchdog's streaming threshold (120 s) never elapsed
     * before Rich power-cycled, and watchdog.log stayed empty.
     * A streaming picture that stops advancing while the worker
     * is alive is now its own rescue condition - 20 s without a
     * presented frame force-exits, so a frozen picture returns
     * to the XMB on its own instead of needing a power-off. */
    int disp_armed = 0;
    u32 disp_stream_since = 0;
    u32 disp_last_count = 0;
    u32 disp_last_progress = 0;
    (void)arg;
    for (i = 0; i < HB_COUNT; i++) {
        g_wd_hb_last[i] = g_thread_heartbeats[i];
        g_wd_hb_change[i] = start;
    }
    for (;;) {
        u32 now = app_now_ms();
        u32 stall_limit;

        /* Session 8: sample every thread's heartbeat. */
        for (i = 0; i < HB_COUNT; i++) {
            if (g_thread_heartbeats[i] != g_wd_hb_last[i]) {
                g_wd_hb_last[i] = g_thread_heartbeats[i];
                g_wd_hb_change[i] = now;
            }
        }
        if (g_wd_hb_change[HB_MAIN] > last_change)
            last_change = g_wd_hb_change[HB_MAIN];

        if (g_ses_streaming && !g_ses_done && !g_worker_done) {
            if (!disp_armed) {
                disp_armed = 1;
                disp_stream_since = now;
                disp_last_count = g_wd_displayed;
                disp_last_progress = now;
            } else if (g_wd_displayed != disp_last_count) {
                disp_last_count = g_wd_displayed;
                disp_last_progress = now;
            } else if (now - disp_stream_since > 20000 &&
                       now - disp_last_progress > 20000) {
                char reason[160];
                snprintf(reason, sizeof(reason),
                         "display stalled >20 s while streaming "
                         "(presented frames stuck at %u, worker alive)",
                         disp_last_count);
                watchdog_rescue(3, reason, now);
            }
        } else {
            disp_armed = 0;
        }

        stall_limit = g_fast_rescue ? 20000 : 120000;
        if (now - last_change > stall_limit || now - start > 7200000) {
            watchdog_rescue(2,
                            now - start > 7200000
                                ? "absolute 2 h deadline reached"
                                : (g_fast_rescue
                                       ? "UI loop stalled >20 s in a session end state"
                                       : "UI loop stalled >120 s"),
                            now);
        }
        sysUsleep(500000);
    }
}

static void start_watchdog(void) {
    sys_ppu_thread_t tid;
    /* The watchdog's private log: opened once, here, before the
     * thread starts, so the watchdog itself never has to open
     * anything (or take any lock) at rescue time. */
    g_wd_fd = open(WATCHDOG_LOG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (g_wd_fd < 0)
        log_raw("WARNING: watchdog log fd failed to open; watchdog will still force-exit, silently");
    if (sysThreadCreate(&tid, watchdog_main, NULL, 1000, 64 * 1024, 1,
                        (char *)"stream-watchdog") != 0)
        log_raw("WARNING: watchdog thread failed to start");
}

/* ------------------------------------------------------------------ */
/* identity selection                                                  */
/* ------------------------------------------------------------------ */
static int file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f) { fclose(f); return 1; }
    return 0;
}

static int keydir_status(const char *dir, int *pem, int *key, int *uid) {
    char p[256];
    snprintf(p, sizeof(p), "%s/client.pem", dir);
    *pem = file_exists(p);
    snprintf(p, sizeof(p), "%s/client.key", dir);
    *key = file_exists(p);
    snprintf(p, sizeof(p), "%s/uniqueid.dat", dir);
    *uid = file_exists(p);
    return *pem && *key && *uid;
}

static const char *choose_keydir(void) {
    int pem, key, uid;
    /* PRIMARY: this app's own store. It holds the paired identity
     * (restored from the neptune backup in session 4 and verified
     * byte-for-byte after upload). */
    if (keydir_status(KEY_DIR_OWN, &pem, &key, &uid)) {
        app_logf("identity: using this app's own key store %s "
                 "(primary - holds the paired identity)", KEY_DIR_OWN);
        return KEY_DIR_OWN;
    }
    app_logf("identity: own key store %s incomplete (pem=%d key=%d uid=%d)",
             KEY_DIR_OWN, pem, key, uid);
    /* LEGACY FALLBACK: the pairing test app's folder, where the
     * paired identity originally lived. */
    if (keydir_status(KEY_DIR_PAIRED, &pem, &key, &uid)) {
        app_logf("identity: falling back to the legacy pairing-test store %s "
                 "(holds the paired identity)", KEY_DIR_PAIRED);
        return KEY_DIR_PAIRED;
    }
    app_logf("identity: no complete key store found (legacy store pem=%d key=%d "
             "uid=%d) - using %s; a fresh identity generated there is NOT "
             "paired with Sunshine", pem, key, uid, KEY_DIR_OWN);
    return KEY_DIR_OWN;
}

/* ------------------------------------------------------------------ */
/* status screen                                                       */
/* ------------------------------------------------------------------ */
/* Status layout is authored on a 1280x720 grid and scaled to
 * the real window size, so positions and font sizes stay
 * proportional (and readable) at 1080p. */
static int lay_x(int v) { return v * g_win_w / 1280; }
static int lay_y(int v) { return v * g_win_h / 720; }

/* Session 8: the status screen renders through the RSX
 * presenter like everything else. The text lines are first
 * SNAPSHOTTED under the status mutex (trylock - if it is
 * contended we skip this refresh and keep the dirty flag),
 * then drawn lock-free into the offscreen surface; the caller
 * presents the surface's pixels via rsxpresent_present().
 * Returns 1 when the surface was (re)drawn, 0 when the
 * snapshot was deferred. */
static int render_status(SDL_Surface *surf) {
    char lines[10][192];
    char headline[192];
    char result[256];
    int count, phase, i, y;

    if (!g_status_mutex_ok || sysMutexTryLock(g_status_mutex) != 0) {
        __sync_add_and_fetch(&g_status_dropped, 1);
        return 0;
    }
    count = g_status_count;
    for (i = 0; i < count; i++)
        snprintf(lines[i], sizeof(lines[i]), "%s", g_status[i]);
    snprintf(headline, sizeof(headline), "%s", g_headline);
    sysMutexUnlock(g_status_mutex);
    phase = g_ses_phase;
    snprintf(result, sizeof(result), "%s", g_ses_result);

    ui_rect(surf, 0, 0, g_win_w, g_win_h, 0x101018);
    ui_text(surf, lay_x(48), lay_y(36), lay_y(42), 0xC9BFFF, "PCStream-PS3");
    ui_text(surf, lay_x(48), lay_y(92), lay_y(18), 0x9090A8,
            "PC game streaming from Sunshine (192.168.1.240) - video + controller input + audio");
    /* Session 11: Rich's credit line, under the subtitle -
     * smaller and dimmer than the subtitle, footer styling. */
    ui_text(surf, lay_x(48), lay_y(118), lay_y(15), 0x707088, "by Richard (Saber)");
    ui_text(surf, lay_x(48), lay_y(150), lay_y(26), 0xE8E8F0, headline);
    if (phase == SES_DONE || phase == SES_FAILED)
        ui_text(surf, lay_x(48), lay_y(196), lay_y(18), 0xE8E8F0, result);

    y = lay_y(470);
    for (i = 0; i < count; i++) {
        ui_text(surf, lay_x(48), y, lay_y(18), 0xB8B8CC, lines[i]);
        y += lay_y(24);
    }

    ui_text(surf, lay_x(48), lay_y(684), lay_y(18), 0x9090A8,
            "Quit: PS button - START+SELECT+L1+R1 while streaming - CIRCLE on this screen");
    return 1;
}

/* ------------------------------------------------------------------ */
/* v1.10 (session 13): pre-connect menu                                */
/*                                                                     */
/* v1.00 booted straight into the session. The menu is a gate in       */
/* front of that flow and changes nothing downstream: CONNECT          */
/* starts the worker exactly as before, with fps/bitrate now            */
/* coming from settings.txt instead of compiled-in constants.          */
/* It renders through the same status-screen path (offscreen SDL       */
/* surface presented by the RSX presenter) and polls the pad on        */
/* the main thread - no worker, no network calls except the            */
/* bounded serverinfo probe in the wake-and-wait flow. The             */
/* watchdog is already running: this loop bumps HB_MAIN like           */
/* the main UI loop does, and CIRCLE / the PS button leave             */
/* the app, consistent with the other non-streaming screens.           */
/* ------------------------------------------------------------------ */
enum { MI_CONNECT = 0, MI_WAKE_CONNECT, MI_BITRATE, MI_FPS, MI_RESOLUTION, MI_WAKE, MI_COUNT };

#define MB_UP     0x01
#define MB_DOWN   0x02
#define MB_LEFT   0x04
#define MB_RIGHT  0x08
#define MB_CROSS  0x10
#define MB_CIRCLE 0x20

static int menu_pad_bits(void) {
    padData d;
    int b = 0;
    memset(&d, 0, sizeof(d));
    if (ioPadGetData(0, &d) == 0 && d.len > 0) {
        if (d.BTN_UP)    b |= MB_UP;
        if (d.BTN_DOWN)  b |= MB_DOWN;
        if (d.BTN_LEFT)  b |= MB_LEFT;
        if (d.BTN_RIGHT) b |= MB_RIGHT;
        if (d.BTN_CROSS) b |= MB_CROSS;
        if (d.BTN_CIRCLE) b |= MB_CIRCLE;
    }
    return b;
}

static void render_menu(SDL_Surface *surf, int sel, const char *note,
                        int waking, u32 wake_secs) {
    static const char *names[MI_COUNT] = {
        "CONNECT", "WAKE PC & CONNECT", "BITRATE", "FPS", "RESOLUTION", "WAKE PC"
    };
    int i, y;

    ui_rect(surf, 0, 0, g_win_w, g_win_h, 0x101018);
    ui_text(surf, lay_x(48), lay_y(36), lay_y(42), 0xC9BFFF, "PCStream-PS3");
    ui_text(surf, lay_x(48), lay_y(92), lay_y(18), 0x9090A8,
            "PC game streaming from Sunshine (192.168.1.240) - video + controller input + audio");
    ui_text(surf, lay_x(48), lay_y(118), lay_y(15), 0x707088, "by Richard (Saber)");

    if (waking) {
        char buf[96];
        ui_text(surf, lay_x(48), lay_y(150), lay_y(26), 0xE8E8F0, "Waking your PC...");
        snprintf(buf, sizeof(buf), "Waiting for PC... %u s", (unsigned)wake_secs);
        ui_text(surf, lay_x(48), lay_y(216), lay_y(26), 0xB8B8CC, buf);
        ui_text(surf, lay_x(48), lay_y(684), lay_y(18), 0x9090A8, "CIRCLE cancels");
        return;
    }

    ui_text(surf, lay_x(48), lay_y(150), lay_y(26), 0xE8E8F0,
            "v1.10 - choose how to connect");
    y = lay_y(216);
    for (i = 0; i < MI_COUNT; i++) {
        char line[96];
        Uint32 color = (i == sel) ? 0xE8E8F0 : 0x808094;
        if (i == MI_BITRATE)
            snprintf(line, sizeof(line), "BITRATE    %s %d Mbps %s",
                     (i == sel) ? "<" : " ", g_settings.bitrate_kbps / 1000,
                     (i == sel) ? ">" : " ");
        else if (i == MI_FPS)
            snprintf(line, sizeof(line), "FPS    %s %d %s",
                     (i == sel) ? "<" : " ", g_settings.fps,
                     (i == sel) ? ">" : " ");
        else if (i == MI_RESOLUTION)
            snprintf(line, sizeof(line), "RESOLUTION %s %s %s",
                     (i == sel) ? "<" : " ", g_settings.res1080 ? "1080p" : "720p",
                     (i == sel) ? ">" : " ");
        else
            snprintf(line, sizeof(line), "%s", names[i]);
        if (i == sel)
            ui_text(surf, lay_x(48), y, lay_y(26), 0xC9BFFF, ">");
        ui_text(surf, lay_x(84), y, lay_y(26), color, line);
        y += lay_y(48);
    }
    if (note && note[0])
        ui_text(surf, lay_x(48), lay_y(500), lay_y(18), 0xB8B8CC, note);
    ui_text(surf, lay_x(48), lay_y(684), lay_y(18), 0x9090A8,
            "UP/DOWN select - LEFT/RIGHT adjust - X confirm - CIRCLE quit");
}

/* WAKE PC & CONNECT's wait: send the packet, then probe the
 * host with session_host_reachable() until it answers or 90 s
 * pass. Returns 0 when the PC answered (caller connects), 1
 * on cancel/timeout (caller returns to the menu - never a
 * hard failure). CIRCLE cancels; the PS button sets g_quit,
 * which the menu loop turns into an app exit. */
static int menu_wake_and_wait(SDL_Surface *surf) {
    u32 t0 = app_now_ms();
    u32 last_secs = 0xFFFFFFFFu; /* session 13: redraw-on-change */
    int prev = 0;
    wol_send(g_settings.mac);
    app_log("menu: WAKE PC & CONNECT - polling for Sunshine (90 s max)");
    for (;;) {
        u32 secs = (app_now_ms() - t0) / 1000;
        int b, edges;
        app_heartbeat(HB_MAIN);
        sysUtilCheckCallback();
        if (g_quit) return 1;
        b = menu_pad_bits();
        edges = b & ~prev; prev = b;
        if (edges & MB_CIRCLE) {
            app_log("menu: wake wait cancelled by user");
            return 1;
        }
        /* Session 13 (v1.10 fix): redraw only when the
         * displayed second actually changes - the wake wait
         * otherwise re-presents an identical frame on every
         * poll iteration for up to 90 s, pure command-buffer
         * pressure for no visual difference. */
        if (secs != last_secs) {
            render_menu(surf, 0, "", 1, secs);
            /* Session 14: same retry discipline as the menu -
             * only advance last_secs when the present actually
             * queued, so a skipped frame retries on the next
             * poll instead of being dropped silently. */
            if (rsxpresent_present(surf->pixels, g_win_w, g_win_h, surf->pitch))
                last_secs = secs;
        }
        if (secs >= 90) {
            app_log("menu: wake wait timed out after 90 s - PC did not answer");
            return 1;
        }
        if (session_host_reachable()) {
            app_logf("menu: PC answered after %u s - connecting", (unsigned)secs);
            return 0;
        }
        SDL_Delay(500);
    }
}

/* Returns 0 = start the session (CONNECT, or WAKE PC &
 * CONNECT with the PC answering), 1 = quit the app. */
static int run_menu(SDL_Surface *surf) {
    int sel = 0;
    int prev = 0;
    int dirty = 1;
    char note[192] = "";
    app_logf("menu: pre-connect menu up (fps=%d, bitrate=%d kbps, mac=%s)",
             g_settings.fps, g_settings.bitrate_kbps, g_settings.mac);
    for (;;) {
        int b, edges;
        app_heartbeat(HB_MAIN);
        sysUtilCheckCallback();
        if (g_quit) {
            app_log("menu: PS quit from menu");
            return 1;
        }
        b = menu_pad_bits();
        edges = b & ~prev; prev = b;
        if (edges & MB_CIRCLE) {
            app_log("menu: CIRCLE quit from menu");
            return 1;
        }
        if (edges & MB_UP)   { sel = (sel + MI_COUNT - 1) % MI_COUNT; dirty = 1; }
        if (edges & MB_DOWN) { sel = (sel + 1) % MI_COUNT; dirty = 1; }
        if (edges & (MB_LEFT | MB_RIGHT)) {
            int dir = (edges & MB_RIGHT) ? 1 : -1;
            if (sel == MI_BITRATE) {
                settings_cycle_bitrate(dir);
                settings_save();
                dirty = 1;
            } else if (sel == MI_FPS) {
                g_settings.fps = (g_settings.fps == 60) ? 30 : 60;
                settings_save();
                dirty = 1;
            } else if (sel == MI_RESOLUTION) {
                g_settings.res1080 = !g_settings.res1080;
                settings_save();
                dirty = 1;
            }
        }
        if (edges & MB_CROSS) {
            switch (sel) {
            case MI_CONNECT:
                app_log("menu: CONNECT selected");
                return 0;
            case MI_WAKE_CONNECT:
                if (menu_wake_and_wait(surf) == 0) return 0;
                prev = menu_pad_bits(); /* resync: a held CIRCLE that
                                         * cancelled the wait must not
                                         * read as a fresh quit edge */
                snprintf(note, sizeof(note),
                         "PC did not answer - wake it manually, then CONNECT");
                dirty = 1;
                break;
            case MI_BITRATE:
                settings_cycle_bitrate(1);
                settings_save();
                dirty = 1;
                break;
            case MI_FPS:
                g_settings.fps = (g_settings.fps == 60) ? 30 : 60;
                settings_save();
                dirty = 1;
                break;
            case MI_RESOLUTION:
                g_settings.res1080 = !g_settings.res1080;
                settings_save();
                dirty = 1;
                break;
            case MI_WAKE:
                if (wol_send(g_settings.mac) == 0)
                    snprintf(note, sizeof(note),
                             "Wake packet sent to %s - give the PC a moment",
                             g_settings.mac);
                else
                    snprintf(note, sizeof(note), "Wake packet FAILED - see log");
                dirty = 1;
                break;
            }
        }
        if (dirty) {
            render_menu(surf, sel, note, 0, 0);
            /* Session 14 (v1.10 freeze fix): honor the present
             * result. A present can be SKIPPED (flip gate,
             * headroom gate, fence timeout) and return 0; the
             * shipped menu cleared dirty unconditionally, so a
             * skipped FIRST present was never retried and the
             * menu never appeared on a black screen. v1.00's UI
             * loop retries via status_needs_present - do the
             * same here: only clear dirty when the frame was
             * actually queued. */
            if (rsxpresent_present(surf->pixels, g_win_w, g_win_h, surf->pitch))
                dirty = 0;
        }
        SDL_Delay(10);
    }
}

/* ------------------------------------------------------------------ */
int main(int argc, char **argv) {
    SDL_Surface *status_surf = NULL;
    padData pad_data;
    int prev_buttons = 0;
    int boot_failed = 0;
    int presenter_ok = 0;
    int font_ok = 0;
    int status_needs_present = 0;
    int quitting = 0;
    u32 quit_deadline = 0;
    int result_armed = 0;
    u32 result_deadline = 0;
    u32 last_stats = 0;
    rsxpresent_timing_t perf_prev;
    (void)argc; (void)argv;

    memset(&perf_prev, 0, sizeof(perf_prev));
    log_init_mutexes();
    g_log = fopen(LOG_PATH, "w");
    if (!g_log) g_log = fopen(LOG_ALT, "w");
    log_raw("=== PCStream-PS3 client (STRM00003) starting - session 12: repaired librsx commands.o (callback memory clobber) + controlled command-buffer wrap + draw degradation latch; pad port latch + raw R3 diagnostics; session 11 cb-gate fix, flip handler, vdec low-delay Ex; session 10 gates + stage forensics; session 9 mouse mode; session 8 own-context presenter; session 13 v1.10: pre-connect menu (bitrate/fps settings, settings.txt) + Wake-on-LAN ===");

    sysUtilRegisterCallback(0, sys_cb, NULL);
    ioPadInit(7);

    {
        s32 rc1 = sysModuleLoad(SYSMODULE_NET);
        s32 rc2 = netInitialize();
        app_logf("net: sysModuleLoad(NET) rc=0x%08x netInitialize rc=0x%08x",
                 (unsigned)rc1, (unsigned)rc2);
        rc1 = sysModuleLoad(SYSMODULE_NETCTL);
        rc2 = netCtlInit();
        app_logf("net: sysModuleLoad(NETCTL) rc=0x%08x netCtlInit rc=0x%08x",
                 (unsigned)rc1, (unsigned)rc2);
    }

    /* Session 8: SDL_Init gets TIMER ONLY. SDL video is never
     * initialized anywhere in this process - no window, no
     * renderer, no second gcm context, no competing flip
     * queue. SDL survives only as a timer and as the offscreen
     * software-surface text rasterizer for the status screen,
     * whose pixels the RSX presenter displays. (Session 7's
     * SDL audio is likewise still gone - session.c drives a
     * libaudio port directly.) */
    if (SDL_Init(SDL_INIT_TIMER) != 0) {
        app_logf("SDL_Init(TIMER) failed: %s", SDL_GetError());
        sysProcessExit(1);
    }

    /* The presenter owns the RSX from app boot: its own
     * rsxInit context, display buffers 0/1, the only flip
     * queue. Status screens render through it too (below), so
     * there is no hand-off of the display at stream start -
     * the mode SDL used to set is now set by the presenter's
     * blocking videoConfigure, and the window size IS the
     * presenter's display size. */
    presenter_ok = (rsxpresent_init() == 0);
    if (presenter_ok) {
        g_win_w = (int)rsxpresent_display_width();
        g_win_h = (int)rsxpresent_display_height();
    } else {
        app_log("WARNING: RSX presenter failed to initialize - boot failure "
                "(status screen auto-exits; the log has the reason)");
        boot_failed = 1;
    }
    /* v1.10: user settings (fps / bitrate / WoL MAC / resolution).
     * Defaults are the v1.00 compiled-in values until settings.txt
     * says otherwise. Session 14: loaded here, before the display
     * log line, so that line reports the CONFIGURED stream size;
     * the menu and the session worker still see the same values. */
    settings_load();

    app_logf("display: presenter display=%dx%d, video texture %dx%d, "
             "presenting full-screen", g_win_w, g_win_h,
             stream_width(), stream_height());
    status_surf = SDL_CreateRGBSurfaceWithFormat(0, g_win_w, g_win_h, 32,
                                                 SDL_PIXELFORMAT_ARGB8888);
    if (!status_surf)
        log_raw("WARNING: status surface allocation failed; on-screen text "
                "unavailable, log still works");
    font_ok = (ui_font_open(FONT_PATH) == 0);
    if (!font_ok)
        log_raw("WARNING: font failed to load; screen text unavailable, log still works");

    start_watchdog();

    /* Crypto (PSA shim) first: certstore's RNG and the whole
     * GameStream/moonlight crypto stack ride on it. */
    if (gs_crypto_init() != 0) {
        app_status("Crypto init failed - see log");
        boot_failed = 1;
    }

    /* Decoder bring-up (both modules + QueryAttr) before any
     * session work, so a decoder problem is a boot-time failure,
     * not a mid-stream surprise. */
    if (!boot_failed && ps3vdec_global_init() != 0) {
        app_status("Decoder init failed - see log");
        boot_failed = 1;
    }

    /* Identity + HTTP transport. */
    if (!boot_failed) {
        const char *keydir = choose_keydir();
        if (certstore_init(keydir, app_log) != 0) {
            app_status("Client identity failed - see log");
            boot_failed = 1;
        } else {
            app_logf("identity ready: uniqueid %s, cert %lu hex chars, sig %lu bytes",
                     g_certstore.unique_id,
                     (unsigned long)strlen(g_certstore.cert_hex),
                     (unsigned long)g_certstore.cert_sig_len);
            if (gs_http_init() != 0) {
                app_status("HTTP init failed");
                boot_failed = 1;
            }
        }
    }

    if (!boot_failed) {
        /* v1.10: the pre-connect menu gate. Runs only when
         * there is a screen to show it on (presenter + surface
         * + font); without one the app keeps the v1.00 behavior
         * and connects straight away. Quitting from the menu
         * exits the process (no fclose, nothing to tear down
         * yet) - but session 13: FIRST drain any flip the
         * menu queued, through the presenter's own bounded
         * wait. The shipped v1.10 called sysProcessExit()
         * with the menu's first flip (and its frame's draw
         * commands) potentially still in the FIFO, and the
         * console froze on a black screen instead of
         * returning to the XMB; v1.00's exits never had a
         * just-queued flip in flight. The drain is bounded
         * (500 ms) and logged either way, so this path can
         * never become a new hang. */
        /* Session 14 (v1.10 freeze fix): warm-up present.
         * v1.00's first present ran inside the UI loop, which
         * retries a skipped present every ~2 ms until it lands
         * (status_needs_present); the v1.10 menu presented once,
         * cold, at the tightest FIFO headroom of the process's
         * life, and a skip or a stranded first flip froze the
         * console on black. Reproduce v1.00's discipline here,
         * BEFORE the menu: retry the status screen's present
         * for up to ~2 s, then wait for that flip to complete.
         * The menu then opens with the process's first flip
         * OBSERVED landed and nothing dangling for the exit
         * path. If the warm-up never lands it is logged loudly
         * and the menu runs anyway (its presents retry too) -
         * every wait here is bounded, so this can never become
         * a new hang. */
        if (presenter_ok && status_surf && font_ok) {
            u32 warm_t0 = app_now_ms();
            int warm_ok = 0;
            while (app_now_ms() - warm_t0 < 2000) {
                app_heartbeat(HB_MAIN);
                sysUtilCheckCallback();
                if (g_quit) break;
                render_status(status_surf);
                if (rsxpresent_present(status_surf->pixels, g_win_w, g_win_h,
                                       status_surf->pitch)) {
                    warm_ok = 1;
                    break;
                }
                SDL_Delay(2);
            }
            if (warm_ok) {
                int idle = rsxpresent_wait_flip_idle(2000);
                app_logf("menu: warm-up present landed; first flip %s",
                         idle ? "completed" : "not complete after 2000 ms");
            } else if (!g_quit) {
                app_log("menu: WARNING - warm-up present never landed in "
                        "2000 ms; opening the menu anyway (its presents retry)");
            }
        }
        if (presenter_ok && status_surf && font_ok &&
            run_menu(status_surf) != 0) {
            app_log("menu: exited from the pre-connect menu");
            if (presenter_ok) {
                int drained = rsxpresent_wait_flip_idle(500);
                app_logf("menu: pre-exit flip drain %s - exiting",
                         drained ? "complete" : "TIMED OUT (exiting anyway)");
            }
            sysProcessExit(0);
        }
        if (start_worker() != 0) {
            app_status("Could not start the session worker thread");
            boot_failed = 1;
        }
    }
    if (boot_failed)
        app_log("boot failed - status screen auto-exits shortly; CIRCLE/PS quits now");

    last_stats = app_now_ms();

    /* UI loop */
    for (;;) {
        int buttons = 0;
        u32 now = app_now_ms();
        app_heartbeat(HB_MAIN);
        sysUtilCheckCallback();

        memset(&pad_data, 0, sizeof(pad_data));
        if (ioPadGetData(0, &pad_data) == 0 && pad_data.len > 0) {
            if (pad_data.BTN_CIRCLE) buttons |= 1;
        }
        int circle_edge = (buttons & 1) && !(prev_buttons & 1);
        prev_buttons = buttons;

        /* --- quit handling ---
         * session_request_stop() only sets a flag (session 4): the
         * worker owns all teardown. The deadline is generous
         * enough for the worker's bounded teardown (~6 s library
         * stop + 15 s /cancel worst case); if it expires anyway we
         * exit regardless - the exit never waits on teardown.
         * Session 5 gestures: the PS button (sysutil g_quit)
         * always quits; the input thread's START+SELECT+L1+R1
         * combo (g_ses_user_quit) quits from inside the stream;
         * CIRCLE quits only when NOT streaming - in the stream
         * it is the game's B button, forwarded by the input
         * thread, and must never tear the session down. */
        if ((g_quit || g_ses_user_quit || (circle_edge && !g_ses_streaming)) && !quitting) {
            if (g_worker_started && !g_worker_done) {
                /* Arm the end-state machinery BEFORE the stop
                 * request and its log line (audit H1 discipline):
                 * nothing that can stall may sit ahead of the
                 * fast-rescue flag and the quit deadline. */
                quitting = 1;
                g_fast_rescue = 1; /* a quit in progress is an end state too */
                quit_deadline = now + 20000;
                app_log("quit requested - stopping the session");
                session_request_stop();
            } else {
                break;
            }
        }
        if (quitting && (g_worker_done || now > quit_deadline)) {
            if (!g_worker_done)
                app_log("worker did not finish within 20 s of the stop request - exiting anyway");
            break;
        }

        /* --- session end states: auto-exit countdown ---
         * When the session is done, failed, or tearing down (or
         * boot failed), the result screen must not sit forever:
         * arm a countdown after which the app exits on its own.
         * CIRCLE/PS still exits immediately (handled above: the
         * worker is done or stopping). Arming also switches the
         * watchdog to its 20 s fast-rescue threshold, so if THIS
         * loop wedges in an end state the console still comes
         * back quickly. */
        if (!quitting && !result_armed &&
            (g_ses_done || g_ses_phase == SES_ENDING || boot_failed)) {
            u32 span = (!g_ses_done && g_ses_phase == SES_ENDING) ? 30000 : 10000;
            result_armed = 1;
            g_fast_rescue = 1;
            result_deadline = now + span;
            app_logf("main: session end state reached - auto-exit in %u s "
                     "(CIRCLE/PS exits now); watchdog fast-rescue armed",
                     (unsigned)(span / 1000));
        }
        if (result_armed && g_ses_done && result_deadline > now + 10000)
            result_deadline = now + 10000; /* teardown finished: don't linger */
        if (result_armed && now > result_deadline) {
            app_log("main: auto-exit deadline reached - exiting");
            break;
        }

        /* --- periodic stream stats --- */
        if (g_worker_started && now - last_stats >= 5000) {
            ps3vdec_stats_t st;
            uint32_t rtt = 0, var = 0;
            rsxpresent_timing_t rt;
            double fence_ms = 0.0, copy_ms = 0.0, draw_ms = 0.0;
            double flush_ms = 0.0, fpoll_ms = 0.0, fqueue_ms = 0.0;
            double drawtgt_ms = 0.0, drawbind_ms = 0.0, drawemit_ms = 0.0;
            last_stats = now;
            ps3vdec_get_stats(&st);
            rsxpresent_get_timing(&rt);
            /* Per-segment presentation cost since the last stats
             * line, each segment averaged by its own sample
             * count. Session 7's single "present avg" hid a
             * 1074 ms segment behind a 6.4 ms texture number;
             * here every segment of the present path names
             * itself. "texture" keeps its session-6/7 meaning
             * (fence + surface copy) and "present avg" is the
             * sum of all six segments. */
            if (rt.fence_n > perf_prev.fence_n)
                fence_ms = rsxpresent_ticks_ms(rt.fence_ticks - perf_prev.fence_ticks) /
                           (double)(rt.fence_n - perf_prev.fence_n);
            if (rt.copy_n > perf_prev.copy_n)
                copy_ms = rsxpresent_ticks_ms(rt.copy_ticks - perf_prev.copy_ticks) /
                          (double)(rt.copy_n - perf_prev.copy_n);
            if (rt.draw_n > perf_prev.draw_n)
                draw_ms = rsxpresent_ticks_ms(rt.draw_ticks - perf_prev.draw_ticks) /
                          (double)(rt.draw_n - perf_prev.draw_n);
            if (rt.flush_n > perf_prev.flush_n)
                flush_ms = rsxpresent_ticks_ms(rt.flush_ticks - perf_prev.flush_ticks) /
                           (double)(rt.flush_n - perf_prev.flush_n);
            if (rt.flippoll_n > perf_prev.flippoll_n)
                fpoll_ms = rsxpresent_ticks_ms(rt.flippoll_ticks - perf_prev.flippoll_ticks) /
                           (double)(rt.flippoll_n - perf_prev.flippoll_n);
            if (rt.flipqueue_n > perf_prev.flipqueue_n)
                fqueue_ms = rsxpresent_ticks_ms(rt.flipqueue_ticks - perf_prev.flipqueue_ticks) /
                            (double)(rt.flipqueue_n - perf_prev.flipqueue_n);
            /* Session 10: draw sub-stages (inside draw_ms,
             * not added to the present-avg sum again). */
            if (rt.drawtarget_n > perf_prev.drawtarget_n)
                drawtgt_ms = rsxpresent_ticks_ms(rt.drawtarget_ticks - perf_prev.drawtarget_ticks) /
                             (double)(rt.drawtarget_n - perf_prev.drawtarget_n);
            if (rt.drawbind_n > perf_prev.drawbind_n)
                drawbind_ms = rsxpresent_ticks_ms(rt.drawbind_ticks - perf_prev.drawbind_ticks) /
                              (double)(rt.drawbind_n - perf_prev.drawbind_n);
            if (rt.drawemit_n > perf_prev.drawemit_n)
                drawemit_ms = rsxpresent_ticks_ms(rt.drawemit_ticks - perf_prev.drawemit_ticks) /
                              (double)(rt.drawemit_n - perf_prev.drawemit_n);
            perf_prev = rt;
            if (st.submitted > 0 || g_ses_streaming) {
                /* Session 8: session_rtt() reads the worker's
                 * lock-free RTT sample - no moonlight getter
                 * is called on this path any more (the s7
                 * terminal silence followed a stats print that
                 * called LiGetEstimatedRttInfo from two
                 * threads at once). */
                if (session_rtt(&rtt, &var) != 0) { rtt = 0; var = 0; }
                app_logf("stats: decoded submitted=%u audone=%u picout=%u retrieved=%u displayed=%u "
                         "drops=%u busy=%u decerr=%u picitem_fail=%u dispdrop=%u skip=%u inflight=%u pic=%ux%u picdly avg=%uus max=%uus | "
                         "present avg %.2f ms (texture %.2f ms) | "
                         "rsxseg fence=%.2f copy=%.2f draw=%.2f(tgt=%.2f bind=%.2f emit=%.2f) flush=%.2f flippoll=%.2f flipqueue=%.2f | "
                         "audio recv=%u decc=%u dec=%u disc=%u und=%u ring=%u blk=%u | "
                         "rsx fence_to=%u flip_to=%u flipskip=%u stallskip=%u cbskip=%u cbq=%uKB wrap=%u drawslow=%u drawtrip=%u | logdrop=%u | mouse ev=%u mode=%u pad=%d ok=%u%% r3t=%u | rtt=%u ms",
                         st.submitted, st.audone, st.picout, st.retrieved, g_wd_displayed,
                         st.drops, st.busy_retries, st.decode_errors, st.picitem_fail,
                         st.disp_dropped, st.disp_skipped,
                         st.inflight, st.pic_width, st.pic_height,
                         st.pic_delay_avg_us, st.pic_delay_max_us,
                         fence_ms + copy_ms + draw_ms + flush_ms + fpoll_ms + fqueue_ms,
                         fence_ms + copy_ms,
                         fence_ms, copy_ms, draw_ms, drawtgt_ms, drawbind_ms, drawemit_ms,
                         flush_ms, fpoll_ms, fqueue_ms,
                         session_audio_packets(), session_audio_dec_calls(),
                         session_audio_decoded(), session_audio_discarded(),
                         session_audio_underruns(), session_audio_ring_bytes(),
                         session_audio_port_blocks(),
                         rsxpresent_fence_timeouts(), rsxpresent_flip_timeouts(),
                         rsxpresent_flip_pending_skips(), rsxpresent_stall_skips(),
                         rsxpresent_cb_skips(), rsxpresent_cb_backlog() / 1024u,
                         rsxpresent_wrap_count(), rsxpresent_draw_slow_frames(),
                         rsxpresent_draw_tripped(),
                         app_log_dropped(),
                         session_mouse_events(), session_mouse_mode(),
                         session_pad_port(), session_pad_ok_pct(),
                         session_r3_transitions(), rtt);
            }
        }

        /* --- presentation ---
         * Session 8: the presenter's OWN RSX context. The
         * frame comes from ps3vdec's claimed ring (audit M2) -
         * the buffer is exclusively ours between acquire and
         * release - and rsxpresent_present() copies it into
         * the mapped ARGB surface, draws it as a fullscreen
         * quad into our own back display buffer, and queues
         * the flip asynchronously (bounded flip poll, no
         * WaitFlip, no shared context). Only a frame whose
         * flip was actually queued advances g_wd_displayed, so
         * the watchdog's stall rescue sees presenter truth.
         * Status screens take the same path when not
         * streaming: rendered into an offscreen surface and
         * presented as a frame. */
        if (g_ses_streaming) {
            const void *frame = ps3vdec_display_acquire();
            if (frame) {
                int flipped = rsxpresent_present(frame, stream_width(),
                                                 stream_height(),
                                                 stream_width() * 4);
                ps3vdec_display_release();
                if (flipped) {
                    if (g_wd_displayed == 0)
                        app_logf("display: first frame presented full-screen "
                                 "via own-context RSX (display %dx%d)",
                                 g_win_w, g_win_h);
                    g_wd_displayed++;
                }
            }
        } else if (presenter_ok && status_surf) {
            if (g_status_dirty && render_status(status_surf)) {
                g_status_dirty = 0;
                status_needs_present = 1;
            }
            if (status_needs_present &&
                rsxpresent_present(status_surf->pixels, g_win_w, g_win_h,
                                   status_surf->pitch))
                status_needs_present = 0;
        }
        /* While streaming with no new frame, keep the last
         * presented frame on screen (no re-present needed). */

        SDL_Delay(2);
    }

    app_logf("=== PCStream-PS3 client exiting (displayed %u frames) ===", g_wd_displayed);
    /* Direct process exit, deliberately WITHOUT fclose(g_log):
     * every log line is fflush'd at write time, and fclose could
     * block on the log FILE if another thread wedged inside a
     * write - the exit path must depend on nothing (session 4). */
    sysProcessExit(0);
    return 0;
}
