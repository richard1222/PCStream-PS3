/*
 * StreamPS3 client - direct RSX/GCM video presenter (session 8).
 * See rsxpresent.h for the design and the session-7 evidence.
 *
 * The presenter owns the RSX outright: its own rsxInit
 * context, its own command buffer, display buffers 0/1, and
 * the only flip queue in the process. No SDL video anywhere.
 *
 * Per present() call (main thread only):
 *   flip poll (bounded) -> surface fence (bounded) -> copy the
 *   ARGB picture into the mapped surface -> emit the
 *   fullscreen-quad draw into the back buffer -> flush ->
 *   queue the flip asynchronously -> swap buffers.
 * Every segment is timed into the cumulative timing struct.
 * Nothing in this file can block longer than FENCE_WAIT_MS /
 * FLIP_POLL_MS, and a timeout skips the frame - the exact
 * opposite of both SDL's unbounded flip wait (session 6) and
 * session 7's shared-context crawl.
 *
 * Session 10: emission is GATED on pipeline health (see
 * rsxpresent.h). Session 8's run presented 2,820 flawless
 * frames and then wedged inside this draw segment after a
 * flip went overdue - the bounded waits were innocent, the
 * unguarded act was emitting into a pipeline that had
 * stopped consuming. The flip gate and the command-buffer
 * headroom gate below run before any emission; the draw
 * segment is split into timed sub-stages and a lock-free
 * stage variable names the presenter's exact location for
 * the watchdog's rescue line.
 *
 * Session 12: the wedge came back in session 11 at the
 * EXACT frame session 8 died on (presented=2820) - the
 * first full wrap of the 2 MB command buffer, crossed
 * through librsx's callback trampoline, whose missing
 * "memory" clobber lets a compiled emitter split one
 * emission across the wrap (mechanism proven by the
 * PPSSPP project's disassembly work; the repaired
 * commands.o is now linked - see rsxfix/). This file adds
 * the other two layers: a CONTROLLED WRAP at a frame
 * boundary (segment 1c - the presenter repositions the
 * FIFO itself, with confirmation, so no emission ever
 * straddles the wrap) and a DRAW DEGRADATION LATCH (a
 * draw segment over DRAW_HARD_MS on DRAW_TRIP_STREAK
 * consecutive presents stops emission; the watchdog's
 * stall rescue then ends the stream with forensics
 * instead of the main thread feeding a dying draw path).
 */
#include "rsxpresent.h"
#include "applog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h> /* memalign */
#include <unistd.h> /* usleep */

#include <ppu-types.h>
#include <ppu-asm.h>        /* __gettime() */
#include <sys/systime.h>    /* sysGetTimebaseFrequency() */
#include <rsx/rsx.h>
#include <rsx/gcm_sys.h>    /* gcmGetControlRegister (session 10) */
#include <sysutil/video.h>

#include "shaders/fullscreen_vpo.h"
#include "shaders/fullscreen_fpo.h"

/* Own-context sizing (GR33N: 1 MB command buffer / 32 MB
 * host; we double the command buffer so a frame's emission
 * never waits on command space). */
#define CB_SIZE    0x200000            /* 2 MB command buffer */
#define HOST_SIZE  (32 * 1024 * 1024)  /* mapped host memory */
#define HOST_ALIGN (1024 * 1024)

#define FB_COUNT 2                     /* display buffers 0/1 - ours */

/* GPU fence labels: 254 guards the texture surface (GR33N's
 * choice), 255 is the boot-time sync label. */
#define LABEL_SURFACE 254
#define LABEL_SYNC    255

/* Hard bounds (freeze rules). */
#define FENCE_WAIT_MS 100
#define FLIP_POLL_MS  16    /* <= 50 per the session-8 spec */

/* Session 10 gates. A healthy vsync flip lands within one
 * 16.7 ms period of being queued; FLIP_GRACE_MS allows two
 * full periods before the flip is declared OVERDUE and
 * emission is gated. The headroom gate trips when the
 * unconsumed command backlog passes half the buffer - a
 * healthy pipeline's backlog is a few KB (one frame's
 * commands), so the limit is hundreds of frames away from
 * normal operation. */
#define FLIP_GRACE_MS     33
#define CB_BACKLOG_LIMIT  (CB_SIZE / 2)

/* Session 12: controlled command-buffer wrap. When the
 * space between the production point and the end of the
 * buffer falls below CB_WRAP_THRESHOLD at a frame boundary
 * (no flip pending - segment 1 has already run), the
 * presenter wraps the buffer itself instead of letting an
 * emitter cross the boundary through the library callback:
 * jump word back to the buffer's io base, PUT parked at
 * the base, GET confirmed there (bounded), production
 * pointer reset. One frame's emission is ~743 B average,
 * ~868 B measured max, under ~4 KB worst case including
 * the program uploads - 64 KB of headroom is 16+ frames of
 * margin, matches the 64 KB segment granularity this
 * library ecosystem already uses, and keeps production
 * out of the cb gate's insane-read band near the top of
 * the buffer. Both waits are hard-bounded; a wrap that
 * cannot be confirmed latches the presenter into
 * skip-everything (the watchdog rescues) rather than
 * emitting into an unconfirmed FIFO position. */
#define CB_WRAP_THRESHOLD (64 * 1024)
#define CB_WRAP_WAIT_MS   100

/* Session 12: draw-path degradation bounds. A healthy
 * draw segment costs ~0.01 ms. DRAW_WARN_MS only buys a
 * log line (the session-11 slowdown would have shown up
 * here ~90 frames before the wedge); DRAW_HARD_MS on
 * DRAW_TRIP_STREAK consecutive presents trips the latch
 * and emission stops - the check runs AFTER a present's
 * draw completes, so it cannot interrupt a single blocked
 * call (nothing inside this process can), but the proven
 * failure shape is a progressive slowdown, and the latch
 * refuses to keep feeding it. */
#define DRAW_WARN_MS   5
#define DRAW_HARD_MS   50
#define DRAW_TRIP_STREAK 3

static gcmContextData *g_ctx = NULL;
static void *g_host_addr = NULL;
static int g_ready = 0;
static u64 g_tb_hz = 0;

static u32 g_disp_w = 0, g_disp_h = 0;
static u32 *g_color_buf[FB_COUNT] = { NULL, NULL };
static u32  g_color_off[FB_COUNT] = { 0, 0 };
static u32  g_color_pitch = 0;
static u32 *g_depth_buf = NULL;
static u32  g_depth_off = 0;
static u32  g_depth_pitch = 0;
static int  g_draw_fb = 0;      /* buffer drawn into next */
static int  g_flip_pending = 0; /* a queued flip not yet seen complete */

/* shaders + quad */
static rsxVertexProgram   *g_vp = NULL;
static rsxFragmentProgram *g_fp = NULL;
static void *g_vp_ucode = NULL;
static void *g_fp_ucode = NULL;
static u32   g_fp_offset = 0;
static rsxProgramAttrib *g_attr_pos = NULL;
static rsxProgramAttrib *g_attr_uv = NULL;
static u8    g_tex_unit = 0;
static f32  *g_quad_pos = NULL;
static f32  *g_quad_uv = NULL;
static u32   g_quad_pos_off = 0;
static u32   g_quad_uv_off = 0;

/* texture surface: the decoded frame (or a status screen),
 * staged where the RSX can sample it. Preferred home is main
 * memory mapped into the RSX io space (cached PPU writes -
 * GR33N measured RSX-local write-combined writes collapsing
 * ~20x); fallback is RSX local memory. Sized for the larger
 * of the stream frame and the display, so status screens at
 * native resolution present through the same surface. */
static u8   *g_surf_pixels = NULL;
static u32   g_surf_offset = 0;
static int   g_surf_main = 0; /* 1 = main memory (CELL), 0 = RSX local */
static u32   g_surf_alloc_w = 0, g_surf_alloc_h = 0, g_surf_pitch = 0;
static u32   g_tex_w = 0, g_tex_h = 0; /* per-present texture dims */
static u32   g_surf_fence = 0;

/* Session 9: the "MOUSE" indicator tag. The bitmap is
 * rendered ONCE at init into plain main memory; present()
 * blits it into the surface corner after the frame copy
 * while g_mouse_tag_on is set (a single volatile store by
 * the input thread - no locks, no allocation, ~13 KB of row
 * memcpys folded into the copy segment's timing). */
static volatile int g_mouse_tag_on = 0;
static u32 *g_tag_pixels = NULL;
static int  g_tag_w = 0, g_tag_h = 0;
#define TAG_SCALE  3
#define TAG_PAD_X  10
#define TAG_PAD_Y  6
#define TAG_MARGIN 12
#define TAG_BG     0xFF181818u
#define TAG_FG     0xFFFFFFFFu

static volatile u32 g_fence_timeouts = 0;
static volatile u32 g_flip_timeouts = 0;
static volatile u32 g_flip_pending_skips = 0;
static rsxpresent_timing_t g_timing;

uint32_t rsxpresent_fence_timeouts(void)     { return g_fence_timeouts; }
uint32_t rsxpresent_flip_timeouts(void)      { return g_flip_timeouts; }
uint32_t rsxpresent_flip_pending_skips(void) { return g_flip_pending_skips; }
uint32_t rsxpresent_display_width(void)      { return g_disp_w; }
uint32_t rsxpresent_display_height(void)     { return g_disp_h; }

/* ------------------------------------------------------------------ */
/* Session 10: emission gates + stage forensics                        */
/* ------------------------------------------------------------------ */
/* Current-stage variable: one volatile store as the presenter
 * enters each stage of present(); the watchdog reads it at
 * rescue time (rsxpresent_stage_name) to name the exact call
 * family a wedged main thread died in. Main thread writes,
 * watchdog reads - no locks, like the heartbeats. */
enum {
    STAGE_IDLE = 0,
    STAGE_GATE,         /* flip gate / poll */
    STAGE_HEADROOM,     /* command-buffer backlog check */
    STAGE_WRAP,         /* session 12: controlled cb wrap */
    STAGE_FENCE,        /* surface fence wait */
    STAGE_COPY,         /* surface copy (+ MOUSE tag) */
    STAGE_DRAW_TARGET,  /* rsxSetSurface */
    STAGE_DRAW_ENV,     /* draw env + clear */
    STAGE_DRAW_PROG,    /* shader program loads */
    STAGE_DRAW_TEX,     /* texture bind */
    STAGE_DRAW_EMIT,    /* attribs + draw + surface label */
    STAGE_FLUSH,        /* rsxFlushBuffer (draw) */
    STAGE_FLIPQ,        /* gcmSetFlip + flush */
    STAGE_DRAWDOWN,     /* session 12: draw latch tripped */
    STAGE_COUNT
};
static volatile u32 g_stage = STAGE_IDLE;
static const char *const g_stage_names[STAGE_COUNT] = {
    "idle", "flip-gate", "cb-headroom", "cb-wrap", "surface-fence", "copy",
    "draw:set-target", "draw:env", "draw:programs",
    "draw:texture-bind", "draw:emit", "flush", "flip-queue",
    "draw-disabled"
};
#define SET_STAGE(s) (g_stage = (u32)(s))

const char *rsxpresent_stage_name(void)
{
    u32 s = g_stage;
    if (s >= STAGE_COUNT) s = STAGE_IDLE;
    return g_stage_names[s];
}

/* Flip-gate state (main thread only, like the rest of the
 * presenter; the counters are volatile for the stats read). */
static u64  g_flip_queued_tb = 0;   /* timebase when the live flip was queued */
static int  g_flip_overdue = 0;     /* the gate is holding emission */
static u64  g_stall_start_tb = 0;   /* timebase when the gate tripped */
static u32  g_stall_frames = 0;     /* frames gated in this stall episode */
static volatile u32 g_stall_skips = 0;
static volatile u32 g_cb_skips = 0;

/* Command-buffer headroom: gcmGetControlRegister() is the
 * LV2 handle to the RSX FIFO control registers. Session 11
 * measures the backlog from the register's OWN pair - PUT
 * (the FIFO write offset) against GET (the hardware
 * consumption offset), one frame of reference. (Session 10
 * mixed GET against librsx's software production point;
 * the two frames sit a constant 4,096 bytes apart on this
 * stack, the distance wrapped to near-full forever, and
 * the gate skipped every present - see cb_backlog_bytes.)
 * If the register block is unavailable or a read is
 * insane, the headroom gate disables itself (g_cb_sane = 0)
 * and the flip gate remains the emission guard. */
static gcmControlRegister *g_ctrl = NULL;
static int  g_cb_sane = 1;
static volatile u32 g_cb_backlog = 0;  /* last measured backlog, bytes */

/* Set when the first present queues a flip successfully.
 * The headroom gate may not skip anything before it: a
 * backlog reading taken before the first emission ever
 * cannot describe a stall. */
static int  g_presented_once = 0;

/* Session 11: DeepPlay's flip handler. gcmSetFlipHandler
 * registers a callback run (from the GCM interrupt thread)
 * each time a queued flip completes - an event source for
 * completion instead of polling alone. The handler body is
 * two lock-free stores and nothing else: no logging, no
 * locks, no allocation. Segment 1 waits on the counter
 * with gcmGetFlipStatus() as cross-check, so if the
 * handler somehow never fires, behavior is session 10's. */
static volatile u32 g_flip_done_count = 0; /* handler-written */
static volatile u64 g_flip_done_tb = 0;    /* handler-written */
static u32 g_flip_base = 0;   /* done_count sampled just before queueing */
static u32 g_flip_target = 0; /* done_count value completing the live flip */

static void rsx_flip_handler(const u32 head)
{
    (void)head;
    g_flip_done_tb = __gettime();
    __sync_synchronize();
    g_flip_done_count++;
}

/* Session 12: controlled-wrap state (main thread only,
 * like the rest of the presenter). g_cb_io_base is the
 * command buffer's io offset (its FIFO address) - the
 * jump target and the PUT/GET park value. librsx's own
 * rsxResetCommandBuffer hardcodes 4096 for exactly this;
 * init verifies it against gcmAddressToOffset(begin) and
 * logs both. g_wrap_failed latches if a wrap's GET
 * confirmation never arrives: production position is then
 * unknown, so the presenter skips everything and lets the
 * watchdog rescue - it never emits on a guess. */
static u32  g_cb_io_base = 0;
static volatile u32 g_wrap_count = 0;
static int  g_wrap_failed = 0;
static u32  g_wrap_drain_skips = 0;

/* Session 12: draw degradation state. Per-present draw
 * times feed a warning log and the trip latch described
 * at the DRAW_* defines. */
static int  g_draw_slow_streak = 0;
static u32  g_draw_warn_count = 0;
static volatile u32 g_draw_slow_frames = 0;
static volatile int g_draw_tripped = 0;

uint32_t rsxpresent_wrap_count(void)      { return g_wrap_count; }
uint32_t rsxpresent_draw_slow_frames(void) { return g_draw_slow_frames; }
uint32_t rsxpresent_draw_tripped(void)    { return g_draw_tripped ? 1u : 0u; }

/* Measured per-frame command footprint (PUT-register delta
 * across one present, max of the first 30) - the empirical
 * half of the headroom audit, logged once when complete. */
static u32 g_frame_cmd_bytes = 0;
static u32 g_fp_samples = 0;

uint32_t rsxpresent_stall_skips(void) { return g_stall_skips; }
uint32_t rsxpresent_cb_skips(void)    { return g_cb_skips; }
uint32_t rsxpresent_cb_backlog(void)  { return g_cb_backlog; }

void rsxpresent_set_mouse_tag(int on) { g_mouse_tag_on = on ? 1 : 0; }

void rsxpresent_get_timing(rsxpresent_timing_t *out)
{
    if (out) *out = g_timing;
}

double rsxpresent_ticks_ms(uint64_t ticks)
{
    if (!g_tb_hz) return 0.0;
    return (double)ticks * 1000.0 / (double)g_tb_hz;
}

static u32 tb_elapsed_ms(u64 t0)
{
    if (!g_tb_hz) return 0;
    return (u32)((__gettime() - t0) * 1000ull / g_tb_hz);
}

/* Unconsumed command-buffer backlog in bytes: the modular
 * distance between the control register's own PUT and GET,
 * both byte offsets within the CB_SIZE buffer, one frame of
 * reference.
 *
 * Session 10 shipped this as (ctx->current - ctx->begin)*4
 * against GET - two different frames. On this stack the
 * hardware offsets run a constant 4,096 bytes ahead of
 * librsx's software offsets, so the mixed distance wrapped
 * to CB_SIZE-4096 = 2,093,056 bytes forever: the gate
 * skipped 100% of presents (cbq=2044KB constant,
 * displayed=0, cbskip 900+) while the boot line showed
 * put == get = 5040 - the actual backlog was 0 all along.
 * Session 11 measures the register's own pair.
 *
 * Returns 0 when the read is unavailable. The RESULT is
 * sanity-checked, not just the inputs: a near-full backlog
 * while the FIFO reads empty (put == get), or before the
 * first successful emission ever, is a contradiction - the
 * read is garbage, not a stall - so the gate self-disables
 * loudly rather than gating on it (the flip gate remains
 * the emission guard either way). */
static u32 cb_backlog_bytes(void)
{
    u32 put, get, backlog;
    if (!g_ctrl) return 0;
    if (!g_cb_sane) return g_cb_backlog;
    put = g_ctrl->put;
    get = g_ctrl->get;
    if (put > CB_SIZE || get > CB_SIZE) {
        g_cb_sane = 0;
        app_logf("rsx: WARNING - control register read out of range "
                 "(put=%u get=%u cb=%u); command-buffer headroom "
                 "gate DISABLED - the flip gate still guards emission",
                 put, get, (u32)CB_SIZE);
        return g_cb_backlog;
    }
    backlog = (put - get + (u32)CB_SIZE) % (u32)CB_SIZE;
    if (backlog > (u32)CB_SIZE - 4096u && (put == get || !g_presented_once)) {
        g_cb_sane = 0;
        app_logf("rsx: WARNING - insane backlog read (%u bytes with "
                 "put=%u get=%u presented=%d); command-buffer headroom "
                 "gate DISABLED - the flip gate still guards emission",
                 backlog, put, get, g_presented_once);
        return g_cb_backlog;
    }
    return backlog;
}

/* Session 12: the same modular PUT/GET distance with NO
 * sanity side effects - the controlled wrap needs the raw
 * drain state, and a wrap must never be the act that trips
 * (or clears) the headroom gate's self-disable. */
static u32 cb_backlog_raw(void)
{
    if (!g_ctrl) return 0;
    return (g_ctrl->put - g_ctrl->get + (u32)CB_SIZE) % (u32)CB_SIZE;
}

/* Session 12: perform the command-buffer wrap HERE, at a
 * frame boundary, instead of letting the next emitter
 * cross it through the library callback. Preconditions
 * (established by present()): no flip is pending, and the
 * headroom between the production point and the end of
 * the buffer is below CB_WRAP_THRESHOLD but still many
 * words - a frame emits under ~4 KB worst case and the
 * check runs every present, so the jump word's own space
 * check inside rsxSetJumpCommand cannot fire its callback
 * either.
 *
 * The sequence mirrors librsx's own rsxResetCommandBuffer
 * (buffer.o, disassembled) with the two things that
 * function leaves to its caller made explicit and every
 * wait bounded:
 *   1. wait (bounded) for the FIFO to drain - backlog 0 -
 *      so nothing unconsumed sits after the jump position;
 *   2. write the jump word at the production point,
 *      targeting the buffer's io base;
 *   3. park PUT at the io base: the RSX, parked at the
 *      jump word, executes it and lands exactly on PUT;
 *   4. wait (bounded) for GET to confirm the io base -
 *      only then is the FIFO's position PROVEN;
 *   5. reset the production pointer to begin.
 * Returns 1 when the wrap is complete (or was not needed
 * because production already sits at begin). Returns 0
 * when the frame must be skipped: drain timeout (retry
 * next present) or confirmation failure (latched - the
 * presenter stops emitting entirely). */
static int cb_wrap_now(u32 headroom)
{
    u64 t0;

    if (!g_ctx->current || g_ctx->current <= g_ctx->begin) {
        /* Already at the base (e.g. a wrap just happened):
         * nothing to reposition. */
        return 1;
    }

    /* 1. drain, bounded */
    t0 = __gettime();
    while (cb_backlog_raw() != 0) {
        if (tb_elapsed_ms(t0) >= CB_WRAP_WAIT_MS) {
            g_wrap_drain_skips++;
            if (g_wrap_drain_skips <= 5 || (g_wrap_drain_skips % 100) == 0)
                app_logf("rsx: controlled wrap deferred - FIFO not "
                         "drained after %d ms (backlog %u bytes) - "
                         "frame skipped (wrapskip #%u)",
                         CB_WRAP_WAIT_MS, cb_backlog_raw(),
                         g_wrap_drain_skips);
            return 0;
        }
        usleep(200);
    }

    /* 2. jump word at the production point */
    rsxSetJumpCommand(g_ctx, g_cb_io_base);

    /* 3. park PUT at the base (hwsync mirrors the
     * library's own reset sequence) */
    __asm__ __volatile__ ("hwsync" ::: "memory");
    g_ctrl->put = g_cb_io_base;

    /* 4. confirm GET, bounded */
    t0 = __gettime();
    while (g_ctrl->get != g_cb_io_base) {
        if (tb_elapsed_ms(t0) >= CB_WRAP_WAIT_MS) {
            g_wrap_failed = 1;
            app_logf("rsx: WARNING - controlled wrap UNCONFIRMED: GET "
                     "stuck at %u, expected %u after %d ms - FIFO "
                     "position unknown; presenter stops emitting "
                     "(watchdog rescue applies)",
                     g_ctrl->get, g_cb_io_base, CB_WRAP_WAIT_MS);
            return 0;
        }
        usleep(200);
    }

    /* 5. reposition production */
    g_ctx->current = g_ctx->begin;
    g_wrap_count++;
    if (g_wrap_count <= 3 || (g_wrap_count % 50) == 0)
        app_logf("rsx: command buffer wrapped under presenter control "
                 "(#%u at presented=%u, headroom was %u bytes) - "
                 "production reset to begin; no emission straddled",
                 g_wrap_count, g_timing.queued, headroom);
    return 1;
}
/* Wait out a video-mode transition, bounded at 2 s. The
 * PSL1GHT state NAMES are unreliable (GR33N's long comment:
 * header says 0=DISABLED, the firmware means ENABLED), so the
 * number is never interpreted - only the two transient values
 * (2 PREPARING per the official SDK, 3 BUSY per the header)
 * are waited on, and the caller proceeds either way. */
static void video_wait_ready(const char *what)
{
    videoState st;
    int i;
    for (i = 0; i < 200; i++) {
        if (videoGetState(VIDEO_PRIMARY, 0, &st) != 0) return;
        if (st.state != 3 && st.state != 2) {
            if (i)
                app_logf("rsx: %s: %d ms in a mode transition (state %u)",
                         what, i * 10, (unsigned)st.state);
            return;
        }
        usleep(10000);
    }
    app_logf("rsx: %s: still transitioning after 2 s (state %u) - proceeding",
             what, (unsigned)st.state);
}

static int init_video_configuration(void)
{
    videoConfiguration config;
    videoState st;
    videoResolution vres;
    s32 res_id = 0;

    /* Stay in the mode the console is already in: no HDMI
     * resync, no mode change for the stream to inherit. */
    if (videoGetState(VIDEO_PRIMARY, 0, &st) == 0 &&
        st.displayMode.resolution != 0 &&
        videoGetResolution((s32)st.displayMode.resolution, &vres) == 0 &&
        vres.width >= 640 && vres.height >= 480) {
        res_id = (s32)st.displayMode.resolution;
    }
    if (res_id == 0) {
        /* Fallbacks, best first, if the current mode cannot
         * be read. */
        static const u32 pref[] = {
            VIDEO_RESOLUTION_1080, VIDEO_RESOLUTION_720,
            VIDEO_RESOLUTION_576, VIDEO_RESOLUTION_480
        };
        unsigned i;
        for (i = 0; i < sizeof(pref) / sizeof(pref[0]); i++) {
            if (videoGetResolutionAvailability(VIDEO_PRIMARY, pref[i],
                                               VIDEO_ASPECT_AUTO, 0) == 1 &&
                videoGetResolution((s32)pref[i], &vres) == 0) {
                res_id = (s32)pref[i];
                break;
            }
        }
    }
    if (res_id == 0) {
        app_log("rsx: no usable display resolution (current mode unreadable, "
                "no fallback available)");
        return -1;
    }

    memset(&config, 0, sizeof(config));
    config.resolution = (u8)res_id;
    config.format     = VIDEO_BUFFER_FORMAT_XRGB;
    config.aspect     = VIDEO_ASPECT_AUTO;
    config.pitch      = (u32)vres.width * 4;

    /* blocking=1 - GR33N's landmine: with 0, videoConfigure
     * returned while the mode change was still in flight and
     * flipping against a half-reconfigured video engine froze
     * the console at 1080p. */
    if (videoConfigure(VIDEO_PRIMARY, &config, NULL, 1) != 0) {
        app_log("rsx: videoConfigure failed");
        return -1;
    }
    video_wait_ready("after videoConfigure");

    /* Re-query the ACTUAL mode and size everything to it, not
     * to what we asked for (GR33N again). */
    if (videoGetState(VIDEO_PRIMARY, 0, &st) != 0 ||
        st.displayMode.resolution == 0 ||
        videoGetResolution((s32)st.displayMode.resolution, &vres) != 0 ||
        vres.width < 640 || vres.height < 480) {
        app_log("rsx: cannot read the configured display mode back");
        return -1;
    }
    g_disp_w = vres.width;
    g_disp_h = vres.height;
    app_logf("rsx: display %ux%u (resolution id %u, configured blocking)",
             g_disp_w, g_disp_h, (unsigned)st.displayMode.resolution);
    return 0;
}

/* Bounded RSX-idle at boot: GR33N waits on this label
 * unbounded; ours gives up loudly after 1 s and lets the
 * per-frame bounds + watchdog arbitrate. */
static void wait_rsx_idle_bounded(void)
{
    vu32 *label = (vu32 *)gcmGetLabelAddress(LABEL_SYNC);
    u64 t0;
    rsxSetWriteBackendLabel(g_ctx, LABEL_SYNC, 1);
    rsxFlushBuffer(g_ctx);
    t0 = __gettime();
    while (*label != 1) {
        if (tb_elapsed_ms(t0) >= 1000) {
            app_log("rsx: WARNING - RSX idle label not seen within 1 s at "
                    "boot; continuing (per-frame bounds apply)");
            return;
        }
        usleep(30);
    }
}

/* ------------------------------------------------------------------ */
/* draw setup (GR33N's setRenderTarget / setDrawEnv / texture bind)    */
/* ------------------------------------------------------------------ */
static void set_render_target(int fb)
{
    gcmSurface sf;

    sf.colorFormat      = GCM_SURFACE_X8R8G8B8;
    sf.colorTarget      = GCM_SURFACE_TARGET_0;
    sf.colorLocation[0] = GCM_LOCATION_RSX;
    sf.colorOffset[0]   = g_color_off[fb];
    sf.colorPitch[0]    = g_color_pitch;
    sf.colorLocation[1] = GCM_LOCATION_RSX;
    sf.colorLocation[2] = GCM_LOCATION_RSX;
    sf.colorLocation[3] = GCM_LOCATION_RSX;
    sf.colorOffset[1]   = 0;
    sf.colorOffset[2]   = 0;
    sf.colorOffset[3]   = 0;
    sf.colorPitch[1]    = 64;
    sf.colorPitch[2]    = 64;
    sf.colorPitch[3]    = 64;
    sf.depthFormat      = GCM_SURFACE_ZETA_Z24S8;
    sf.depthLocation    = GCM_LOCATION_RSX;
    sf.depthOffset      = g_depth_off;
    sf.depthPitch       = g_depth_pitch;
    sf.type             = GCM_SURFACE_TYPE_LINEAR;
    sf.antiAlias        = GCM_SURFACE_CENTER_1;
    sf.width            = (u16)g_disp_w;
    sf.height           = (u16)g_disp_h;
    sf.x                = 0;
    sf.y                = 0;

    rsxSetSurface(g_ctx, &sf);
}

static void set_draw_env(void)
{
    f32 scale[4], offset[4];

    rsxSetColorMask(g_ctx, GCM_COLOR_MASK_B | GCM_COLOR_MASK_G |
                           GCM_COLOR_MASK_R | GCM_COLOR_MASK_A);
    rsxSetColorMaskMrt(g_ctx, 0);

    /* Negative Y scale: clip +1 lands at the top of the screen. */
    scale[0]  = (f32)g_disp_w *  0.5f;
    scale[1]  = (f32)g_disp_h * -0.5f;
    scale[2]  = 0.5f;
    scale[3]  = 0.0f;
    offset[0] = (f32)g_disp_w * 0.5f;
    offset[1] = (f32)g_disp_h * 0.5f;
    offset[2] = 0.5f;
    offset[3] = 0.0f;

    rsxSetViewport(g_ctx, 0, 0, (u16)g_disp_w, (u16)g_disp_h,
                   0.0f, 1.0f, scale, offset);
    rsxSetScissor(g_ctx, 0, 0, (u16)g_disp_w, (u16)g_disp_h);

    rsxSetDepthTestEnable(g_ctx, GCM_FALSE);
    rsxSetDepthWriteEnable(g_ctx, GCM_FALSE);
    rsxSetCullFaceEnable(g_ctx, GCM_FALSE);
    rsxSetBlendEnable(g_ctx, GCM_FALSE);
    rsxSetShadeModel(g_ctx, GCM_SHADE_MODEL_SMOOTH);
    rsxSetFrontFace(g_ctx, GCM_FRONTFACE_CCW);
    rsxSetUserClipPlaneControl(g_ctx,
        GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE,
        GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE,
        GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE);
}

static void bind_surface_texture(void)
{
    gcmTexture tex;

    rsxInvalidateTextureCache(g_ctx, GCM_INVALIDATE_TEXTURE);

    tex.format    = GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN;
    tex.mipmap    = 1;
    tex.dimension = GCM_TEXTURE_DIMS_2D;
    tex.cubemap   = GCM_FALSE;
    tex.remap     = ((GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_B_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_R_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_A_SHIFT));
    tex.width     = (u16)g_tex_w;
    tex.height    = (u16)g_tex_h;
    tex.depth     = 1;
    tex.location  = g_surf_main ? GCM_LOCATION_CELL : GCM_LOCATION_RSX;
    tex.pitch     = g_surf_pitch;
    tex.offset    = g_surf_offset;

    rsxLoadTexture(g_ctx, g_tex_unit, &tex);
    rsxTextureControl(g_ctx, g_tex_unit, GCM_TRUE, 0 << 8, 12 << 8,
                      GCM_TEXTURE_MAX_ANISO_1);
    rsxTextureFilter(g_ctx, g_tex_unit, 0,
                     GCM_TEXTURE_LINEAR, GCM_TEXTURE_LINEAR,
                     GCM_TEXTURE_CONVOLUTION_QUINCUNX);
    rsxTextureWrapMode(g_ctx, g_tex_unit,
                       GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE,
                       GCM_TEXTURE_CLAMP_TO_EDGE, 0, GCM_TEXTURE_ZFUNC_LESS, 0);
}

/* ------------------------------------------------------------------ */
/* init pieces                                                         */
/* ------------------------------------------------------------------ */
static int init_shaders(void)
{
    void *ucode = NULL;
    u32 ucode_size = 0;

    g_vp = (rsxVertexProgram *)fullscreen_vpo;
    g_fp = (rsxFragmentProgram *)fullscreen_fpo;

    /* Vertex ucode is consumed from main memory; fragment ucode
     * must live in RSX local memory, so it is copied there. */
    rsxVertexProgramGetUCode(g_vp, &g_vp_ucode, &ucode_size);

    rsxFragmentProgramGetUCode(g_fp, &ucode, &ucode_size);
    g_fp_ucode = rsxMemalign(64, ucode_size);
    if (!g_fp_ucode) {
        app_log("rsx: no RSX memory for the fragment program ucode");
        return -1;
    }
    memcpy(g_fp_ucode, ucode, ucode_size);
    rsxAddressToOffset(g_fp_ucode, &g_fp_offset);

    g_attr_pos = rsxVertexProgramGetAttrib(g_vp, "position");
    g_attr_uv  = rsxVertexProgramGetAttrib(g_vp, "texcoord");
    if (!g_attr_pos || !g_attr_uv) {
        app_logf("rsx: vertex attribs missing (position=%p texcoord=%p)",
                 (void *)g_attr_pos, (void *)g_attr_uv);
        return -1;
    }

    {
        rsxProgramAttrib *unit = rsxFragmentProgramGetAttrib(g_fp, "srcTex");
        if (unit) {
            g_tex_unit = (u8)unit->index;
        } else {
            /* One texture only - unit 0 is the sane default,
             * and starting with a warning beats not starting. */
            g_tex_unit = 0;
            app_log("rsx: WARNING - 'srcTex' not found in fragment program, "
                    "using texture unit 0");
        }
    }
    return 0;
}

static int init_quad(void)
{
    /* Triangle strip: TL, TR, BL, BR. Clip space has +Y up;
     * the texture has V=0 at the top. */
    static const f32 pos[4 * 3] = {
        -1.0f,  1.0f, 0.0f,
         1.0f,  1.0f, 0.0f,
        -1.0f, -1.0f, 0.0f,
         1.0f, -1.0f, 0.0f
    };
    static const f32 uv[4 * 2] = {
        0.0f, 0.0f,
        1.0f, 0.0f,
        0.0f, 1.0f,
        1.0f, 1.0f
    };

    g_quad_pos = (f32 *)rsxMemalign(128, sizeof(pos));
    g_quad_uv  = (f32 *)rsxMemalign(128, sizeof(uv));
    if (!g_quad_pos || !g_quad_uv) {
        app_log("rsx: no RSX memory for the fullscreen quad");
        return -1;
    }
    memcpy(g_quad_pos, pos, sizeof(pos));
    memcpy(g_quad_uv, uv, sizeof(uv));
    rsxAddressToOffset(g_quad_pos, &g_quad_pos_off);
    rsxAddressToOffset(g_quad_uv, &g_quad_uv_off);
    return 0;
}

static int init_surface(void)
{
    u32 bytes;

    /* The surface must hold the largest thing ever presented:
     * the stream frame (up to 1920x1080 since session 14) or a
     * status screen at the display's native size, whichever is
     * bigger. The 1920x1080 floor is unconditional: with a
     * 720p display mode, a 1080p stream frame would otherwise
     * exceed the surface and present() would reject every
     * frame (black screen on a healthy stream). */
    g_surf_alloc_w = g_disp_w > 1920 ? g_disp_w : 1920;
    g_surf_alloc_h = g_disp_h > 1080 ? g_disp_h : 1080;
    g_surf_pitch = g_surf_alloc_w * 4u;
    bytes = g_surf_pitch * g_surf_alloc_h;

    /* gcmMapMainMemory wants 1 MB alignment and a 1 MB-multiple
     * size. Cached main-memory writes are the fast path for a
     * surface the PPU fills every frame (GR33N's measurements);
     * RSX local memory is the fallback, not the plan. */
    {
        u32 mapped = (bytes + (1024u * 1024u) - 1u) & ~((1024u * 1024u) - 1u);
        void *p = memalign(1024 * 1024, mapped);
        if (p && gcmMapMainMemory(p, mapped, &g_surf_offset) == 0) {
            g_surf_pixels = (u8 *)p;
            g_surf_main = 1;
        } else {
            if (p) free(p);
            g_surf_pixels = (u8 *)rsxMemalign(128, bytes);
            if (!g_surf_pixels) {
                app_logf("rsx: no memory for the texture surface (%u bytes)", bytes);
                return -1;
            }
            rsxAddressToOffset(g_surf_pixels, &g_surf_offset);
            g_surf_main = 0;
        }
    }

    memset(g_surf_pixels, 0, bytes);

    /* Fence starts satisfied: the first present waits for
     * nobody. */
    g_surf_fence = 0;
    *(vu32 *)gcmGetLabelAddress(LABEL_SURFACE) = g_surf_fence;

    app_logf("rsx: texture surface %ux%u (%u KB) in %s memory, offset 0x%x",
             g_surf_alloc_w, g_surf_alloc_h, bytes / 1024,
             g_surf_main ? "main (mapped)" : "RSX local", g_surf_offset);
    return 0;
}

/* Render the "MOUSE" tag once: a tiny built-in 5x7 font,
 * scaled x3, white on near-black. Self-contained on purpose -
 * the presenter must not grow a dependency on the FreeType
 * status-screen rasterizer for a 5-letter overlay. Failure
 * just means no tag (logged); presenting is unaffected. */
static void build_mouse_tag(void)
{
    /* Glyphs for M, O, U, S, E - 7 rows of 5 bits, MSB left. */
    static const u8 font[5][7] = {
        { 0x11, 0x1B, 0x15, 0x11, 0x11, 0x11, 0x11 }, /* M */
        { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E }, /* O */
        { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E }, /* U */
        { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E }, /* S */
        { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F }  /* E */
    };
    const int advance = 5 * TAG_SCALE + TAG_SCALE; /* glyph + 1 cell gap */
    int i, r, c, x, y;

    g_tag_w = 5 * advance - TAG_SCALE + 2 * TAG_PAD_X;
    g_tag_h = 7 * TAG_SCALE + 2 * TAG_PAD_Y;
    g_tag_pixels = (u32 *)malloc((size_t)g_tag_w * (size_t)g_tag_h * 4u);
    if (!g_tag_pixels) {
        app_log("rsx: WARNING - no memory for the MOUSE tag; indicator off");
        g_tag_w = g_tag_h = 0;
        return;
    }
    for (i = 0; i < g_tag_w * g_tag_h; i++)
        g_tag_pixels[i] = TAG_BG;
    for (i = 0; i < 5; i++) {
        int gx = TAG_PAD_X + i * advance;
        for (r = 0; r < 7; r++)
            for (c = 0; c < 5; c++)
                if (font[i][r] & (0x10 >> c))
                    for (y = 0; y < TAG_SCALE; y++)
                        for (x = 0; x < TAG_SCALE; x++)
                            g_tag_pixels[(TAG_PAD_Y + r * TAG_SCALE + y) * g_tag_w +
                                         gx + c * TAG_SCALE + x] = TAG_FG;
    }
    app_logf("rsx: MOUSE tag pre-rendered (%dx%d)", g_tag_w, g_tag_h);
}

/* ------------------------------------------------------------------ */
/* public API                                                          */
/* ------------------------------------------------------------------ */
int rsxpresent_init(void)
{
    int i;

    if (g_ready) return 0;

    g_tb_hz = sysGetTimebaseFrequency();
    if (!g_tb_hz) g_tb_hz = 79800000ull;

    /* OWN the context: rsxInit with our command buffer and
     * mapped host memory. Nothing else in the process creates
     * one - SDL video is never initialized. */
    g_host_addr = memalign(HOST_ALIGN, HOST_SIZE);
    if (!g_host_addr) {
        app_log("rsx: no main memory for the RSX host buffer (32 MB)");
        return -1;
    }
    if (rsxInit(&g_ctx, CB_SIZE, HOST_SIZE, g_host_addr) != 0 || !g_ctx) {
        app_log("rsx: rsxInit failed - presenter down");
        return -1;
    }
    app_logf("rsx: own gcm context created (command buffer %u KB, host %u MB)",
             CB_SIZE / 1024, HOST_SIZE / (1024 * 1024));

    if (init_video_configuration() != 0) return -1;
    wait_rsx_idle_bounded();

    /* Session 10: cache the RSX FIFO control registers for
     * the headroom gate. Unavailable is not fatal - the gate
     * self-disables and the flip gate still guards emission. */
    g_ctrl = gcmGetControlRegister();
    if (g_ctrl) {
        g_cb_backlog = cb_backlog_bytes();
        app_logf("rsx: control register live (put=%u get=%u backlog=%u bytes) - "
                 "command-buffer headroom gate %s (limit %u KB)",
                 g_ctrl->put, g_ctrl->get, g_cb_backlog,
                 g_cb_sane ? "armed" : "DISABLED (insane read)",
                 (u32)CB_BACKLOG_LIMIT / 1024u);
    } else {
        app_log("rsx: WARNING - gcmGetControlRegister returned NULL; "
                "command-buffer headroom gate disabled (flip gate active)");
    }

    /* Session 12: the command buffer's io base - the FIFO
     * offset of g_ctx->begin, and the controlled wrap's
     * jump/park value. librsx's rsxResetCommandBuffer
     * hardcodes 4096 (the first 4 KB of the io area is the
     * driver's control page; session 10's evidence showed
     * the hardware offsets running exactly 4,096 ahead of
     * the software ones). Verify rather than assume: ask
     * the address translator, fall back to the library's
     * own constant, and log what was found. If the control
     * register is unavailable the wrap cannot confirm
     * itself, so it stays off and the repaired library
     * callback carries any wrap instead. */
    {
        u32 off = 0;
        if (gcmAddressToOffset(g_ctx->begin, &off) == 0 && off != 0)
            g_cb_io_base = off;
        else
            g_cb_io_base = 4096;
        app_logf("rsx: command buffer io base = %u bytes (%s) - "
                 "controlled wrap %s (threshold %u KB headroom)",
                 g_cb_io_base,
                 (off != 0 && off == g_cb_io_base) ?
                     "gcmAddressToOffset(begin)" : "library constant",
                 g_ctrl ? "armed" : "OFF (no control register)",
                 (u32)CB_WRAP_THRESHOLD / 1024u);
    }

    gcmSetFlipMode(GCM_FLIP_VSYNC);

    /* Session 11: DeepPlay's flip handler - a completion
     * callback instead of polling alone (see the state block
     * above rsx_flip_handler). Segment 1 waits on its
     * counter with the flip status as cross-check. */
    gcmSetFlipHandler(rsx_flip_handler);
    app_log("rsx: flip handler registered (gcmSetFlipHandler) - segment 1 "
            "waits on its completion counter, gcmGetFlipStatus cross-check");

    g_color_pitch = g_disp_w * 4;
    for (i = 0; i < FB_COUNT; i++) {
        g_color_buf[i] = (u32 *)rsxMemalign(64, (size_t)g_disp_h * g_color_pitch);
        if (!g_color_buf[i]) {
            app_logf("rsx: no RSX memory for display buffer %d (%ux%u)", i,
                     g_disp_w, g_disp_h);
            return -1;
        }
        memset(g_color_buf[i], 0, (size_t)g_disp_h * g_color_pitch);
        rsxAddressToOffset(g_color_buf[i], &g_color_off[i]);
        gcmSetDisplayBuffer((u8)i, g_color_off[i], g_color_pitch,
                            g_disp_w, g_disp_h);
    }

    /* No depth testing is ever done, but gcmSurface demands a
     * valid zeta. Z24S8 at pitch width*4 (pitch must be a
     * multiple of 64; width*2 for Z16 would break at SD widths). */
    g_depth_pitch = g_disp_w * 4;
    g_depth_buf = (u32 *)rsxMemalign(64, (size_t)g_disp_h * g_depth_pitch);
    if (!g_depth_buf) {
        app_log("rsx: no RSX memory for the depth buffer");
        return -1;
    }
    rsxAddressToOffset(g_depth_buf, &g_depth_off);

    if (init_shaders() != 0) return -1;
    if (init_quad() != 0) return -1;
    if (init_surface() != 0) return -1;
    build_mouse_tag();

    g_draw_fb = 0;
    g_flip_pending = 0;
    set_render_target(g_draw_fb);
    g_ready = 1;
    app_log("rsx: presenter ready - OWN context, display buffers 0/1, "
            "async flips, no SDL video anywhere in the process");
    return 0;
}

int rsxpresent_present(const void *frame, int w, int h, int src_pitch)
{
    u64 t_seg, t_now, t_sub;
    u64 d_tgt0 = 0, d_bind0 = 0, d_emit0 = 0, t_draw0 = 0;
    u32 put_before = 0;
    int fp_measure = 0;
    int y;

    if (!g_ready || !frame) return 0;
    if (w <= 0 || h <= 0 || w > (int)g_surf_alloc_w || h > (int)g_surf_alloc_h ||
        src_pitch < w * 4)
        return 0;

    g_timing.attempts++;

    /* Session 12: latched-off states. Once the draw
     * degradation latch has tripped, or a controlled wrap
     * has failed its confirmation, the presenter emits
     * NOTHING ever again - presented stalls and the
     * watchdog's display-stall rescue ends the stream with
     * the stage below in its line. Feeding either state
     * more commands is how session 8/11 wedged. */
    if (g_draw_tripped) {
        SET_STAGE(STAGE_DRAWDOWN);
        return 0;
    }
    if (g_wrap_failed) {
        SET_STAGE(STAGE_WRAP);
        return 0;
    }

    /* --- segment 1: FLIP GATE (session 10). The previous
     * flip gets a bounded poll (FLIP_POLL_MS) as in session
     * 8 - but it also gets a total budget: FLIP_GRACE_MS
     * from the moment it was queued. A flip still pending
     * past the grace is OVERDUE, and from that moment this
     * presenter emits NOTHING - no fence wait, no copy, no
     * draw - until the flip lands. Session 8's wedge was
     * emission into a pipeline that had stopped consuming;
     * the gate makes that state unreachable: while a flip
     * is overdue, every present is a cheap status read and
     * a counted stall skip. If the flip eventually lands,
     * presenting resumes on its own and the recovery is
     * logged with the stall's total duration. No flip-state
     * surgery is ever attempted.
     * Session 11: completion is now ALSO observed on the
     * flip handler's counter (DeepPlay's mechanism) - the
     * wait loop below checks the counter first and the
     * flip status second, as cross-check. The budgets and
     * the gate semantics are exactly session 10's. --- */
    SET_STAGE(STAGE_GATE);
    t_seg = __gettime();
    if (g_flip_pending) {
        for (;;) {
            /* Session 11: completion is observed on the flip
             * handler's counter first (the event source),
             * with the session-8/10 flip-status read as
             * cross-check - either one reporting completion
             * ends the wait. The budgets below are unchanged:
             * FLIP_POLL_MS of patience, FLIP_GRACE_MS of total
             * grace, then the gate holds all emission. */
            if (g_flip_done_count >= g_flip_target) break;
            if (gcmGetFlipStatus() == 0) break;  /* flip completed */
            if (tb_elapsed_ms(g_flip_queued_tb) >= FLIP_GRACE_MS) {
                /* OVERDUE: gate all emission. */
                if (!g_flip_overdue) {
                    g_flip_overdue = 1;
                    g_stall_start_tb = __gettime();
                    g_stall_frames = 0;
                    app_logf("rsx: flip OVERDUE (pending %u ms, grace %d ms) - "
                             "gating ALL emission until it completes",
                             tb_elapsed_ms(g_flip_queued_tb), FLIP_GRACE_MS);
                }
                g_stall_frames++;
                g_stall_skips++;
                t_now = __gettime();
                g_timing.flippoll_ticks += t_now - t_seg;
                g_timing.flippoll_n++;
                SET_STAGE(STAGE_IDLE);
                return 0;
            }
            if (tb_elapsed_ms(t_seg) >= FLIP_POLL_MS) {
                /* Within grace, out of poll patience: the
                 * session-8 skip, unchanged. */
                g_flip_timeouts++;
                g_flip_pending_skips++;
                t_now = __gettime();
                g_timing.flippoll_ticks += t_now - t_seg;
                g_timing.flippoll_n++;
                if (g_flip_pending_skips <= 5 ||
                    (g_flip_pending_skips % 100) == 0)
                    app_logf("rsx: flip still pending after %d ms - frame "
                             "skipped (#%u)", FLIP_POLL_MS,
                             g_flip_pending_skips);
                SET_STAGE(STAGE_IDLE);
                return 0;
            }
            usleep(200);
        }
        /* The flip completed. If the gate was holding, the
         * stall is over - say so, with its full duration. */
        if (g_flip_overdue) {
            app_logf("rsx: flip completed - stall ENDED (flip pending %u ms "
                     "total, %u frames gated over %u ms) - presenting resumes",
                     tb_elapsed_ms(g_flip_queued_tb), g_stall_frames,
                     tb_elapsed_ms(g_stall_start_tb));
            g_flip_overdue = 0;
            g_stall_frames = 0;
        }
        g_flip_pending = 0;
    }
    t_now = __gettime();
    g_timing.flippoll_ticks += t_now - t_seg;
    g_timing.flippoll_n++;
    t_seg = t_now;

    /* --- segment 1b: COMMAND-BUFFER HEADROOM GATE
     * (session 10). The flip gate watches the display
     * pipeline; this one watches the command pipeline
     * itself. If the RSX has fallen more than half the
     * 2 MB buffer behind our production point, it has
     * stopped consuming - skip the frame rather than emit
     * into the stall (emission is the act that blocked in
     * session 8). One register read; not separately timed. --- */
    SET_STAGE(STAGE_HEADROOM);
    g_cb_backlog = cb_backlog_bytes();
    if (g_cb_sane && g_presented_once && g_cb_backlog > CB_BACKLOG_LIMIT) {
        g_cb_skips++;
        if (g_cb_skips <= 5 || (g_cb_skips % 100) == 0)
            app_logf("rsx: command-buffer backlog %u KB over the %u KB "
                     "limit - frame skipped, no emission (cbskip #%u)",
                     g_cb_backlog / 1024u, (u32)CB_BACKLOG_LIMIT / 1024u,
                     g_cb_skips);
        SET_STAGE(STAGE_IDLE);
        return 0;
    }

    /* --- segment 1c: CONTROLLED COMMAND-BUFFER WRAP
     * (session 12). Segment 1 guarantees no flip is
     * pending here. If production is running out of
     * buffer, wrap NOW - between frames, drained and
     * confirmed - instead of letting the next segment's
     * first big emission cross the end through the
     * library callback (the session 8/11 wedge point,
     * presented=2820 both times). With the wrap done
     * here, every emission of this present has at least
     * CB_WRAP_THRESHOLD - (one frame) of room: nothing
     * straddles, ever. Without a control register the
     * wrap cannot confirm itself, so it is skipped and
     * the repaired commands.o (rsxfix/) carries the
     * library's own wrap path. --- */
    SET_STAGE(STAGE_WRAP);
    if (g_ctrl && g_ctx->begin && g_ctx->end && g_ctx->current) {
        u32 headroom = (u32)(g_ctx->end - g_ctx->current) * 4u;
        /* Session 13 (v1.10 fix): one-time first-present
         * forensics. v1.10's first-ever present (the menu's)
         * found only 27,596 bytes of headroom - production
         * was already near the buffer end before a single
         * frame had completed, which no init emission
         * accounts for. Record the raw state so the next
         * occurrence is diagnosable from the log alone. */
        if (!g_presented_once) {
            static int state_logged = 0;
            if (!state_logged) {
                state_logged = 1;
                app_logf("rsx: first present state: begin->current=%u "
                         "bytes, current->end=%u bytes, put=%u get=%u",
                         (u32)(g_ctx->current - g_ctx->begin) * 4u,
                         headroom, g_ctrl->put, g_ctrl->get);
            }
        }
        if (headroom < (u32)CB_WRAP_THRESHOLD) {
            /* Session 13 (v1.10 fix): NEVER perform the
             * controlled wrap before the first flip has
             * completed. The wrap rewrites the FIFO's PUT/GET
             * position (jump word + PUT parked at the io
             * base); doing that to a pipeline that has not
             * yet proven it can land a flip is how v1.10's
             * menu frame was lost - the wrap fired at
             * presented=0, the frame's flip never became
             * visible, and the console sat on the black,
             * never-flipped display buffer. One frame needs
             * under ~4 KB worst case, so any headroom that
             * reaches this check still fits the frame; if it
             * ever did not, the repaired library callback
             * (the session-12-proven path) carries the
             * crossing instead. Once a flip has completed,
             * the wrap runs exactly as session 12 designed. */
            if (!g_presented_once) {
                static int defer_logged = 0;
                if (!defer_logged) {
                    defer_logged = 1;
                    app_logf("rsx: controlled wrap DEFERRED until after "
                             "the first completed flip (headroom %u "
                             "bytes at presented=0)", headroom);
                }
            } else if (!cb_wrap_now(headroom)) {
                SET_STAGE(STAGE_IDLE);
                return 0;
            }
        }
    }

    /* --- segment 2: surface fence. Never overwrite the
     * surface while the RSX is still sampling it for the
     * previous frame (GR33N's label-254 design, bounded). --- */
    SET_STAGE(STAGE_FENCE);
    t_seg = __gettime();
    {
        vu32 *label = (vu32 *)gcmGetLabelAddress(LABEL_SURFACE);
        while (*label != g_surf_fence) {
            if (tb_elapsed_ms(t_seg) >= FENCE_WAIT_MS) {
                g_fence_timeouts++;
                t_now = __gettime();
                g_timing.fence_ticks += t_now - t_seg;
                g_timing.fence_n++;
                if (g_fence_timeouts <= 5 || (g_fence_timeouts % 100) == 0)
                    app_logf("rsx: surface fence timeout #%u (label=%u "
                             "fence=%u) - frame skipped",
                             g_fence_timeouts, (unsigned)*label, g_surf_fence);
                SET_STAGE(STAGE_IDLE);
                return 0;
            }
            usleep(200);
        }
    }
    t_now = __gettime();
    g_timing.fence_ticks += t_now - t_seg;
    g_timing.fence_n++;
    t_seg = t_now;

    /* --- segment 3: copy the picture into the surface
     * (row-wise: the surface pitch can exceed the frame's
     * when a native-res status screen shares the surface). --- */
    SET_STAGE(STAGE_COPY);
    if (src_pitch == (int)g_surf_pitch && w * 4 == src_pitch) {
        memcpy(g_surf_pixels, frame, (size_t)src_pitch * (size_t)h);
    } else {
        const u8 *src = (const u8 *)frame;
        for (y = 0; y < h; y++)
            memcpy(g_surf_pixels + (size_t)y * g_surf_pitch,
                   src + (size_t)y * (size_t)src_pitch, (size_t)w * 4u);
    }
    g_tex_w = (u32)w;
    g_tex_h = (u32)h;

    /* Session 9: mouse-mode tag, top-right corner of the
     * frame just copied. Pre-rendered at init; this is
     * g_tag_w*4 bytes per row for g_tag_h rows (~13 KB),
     * counted inside the copy segment like the copy itself.
     * Only ever on while streaming (the input thread owns
     * the flag and clears it on exit), so status screens
     * never wear it. */
    if (g_mouse_tag_on && g_tag_pixels &&
        w >= g_tag_w + TAG_MARGIN && h >= g_tag_h + TAG_MARGIN) {
        int x0 = w - g_tag_w - TAG_MARGIN;
        int ty;
        for (ty = 0; ty < g_tag_h; ty++)
            memcpy(g_surf_pixels + (size_t)(TAG_MARGIN + ty) * g_surf_pitch +
                   (size_t)x0 * 4u,
                   g_tag_pixels + (size_t)ty * (size_t)g_tag_w,
                   (size_t)g_tag_w * 4u);
    }
    t_now = __gettime();
    g_timing.copy_ticks += t_now - t_seg;
    g_timing.copy_n++;
    t_seg = t_now;

    /* Session 10 footprint audit: sample the PUT register
     * before this frame's emission; segment 6's flush delta
     * against it is the frame's true command footprint. */
    if (g_ctrl && g_fp_samples < 30) {
        put_before = g_ctrl->put;
        fp_measure = 1;
    }

    /* --- segment 4: draw emit - the fullscreen quad into the
     * back buffer. This segment (plus flush) is where session
     * 7's missing ~1.07 s/frame lived on the shared context
     * and where session 8's main thread finally wedged.
     * Session 10 splits it into timed sub-stages (set-target /
     * texture-bind / draw-emit) and walks the stage variable
     * through every call family, so a block here ever again
     * names itself in the watchdog's rescue line. --- */
    /* Session 12: snapshot the draw counters at segment
     * entry - the degradation latch below works on THIS
     * present's draw cost, not the cumulative averages. */
    d_tgt0 = g_timing.drawtarget_ticks;
    d_bind0 = g_timing.drawbind_ticks;
    d_emit0 = g_timing.drawemit_ticks;
    t_draw0 = t_seg;

    SET_STAGE(STAGE_DRAW_TARGET);
    t_sub = __gettime();
    set_render_target(g_draw_fb);
    t_now = __gettime();
    g_timing.drawtarget_ticks += t_now - t_sub;
    g_timing.drawtarget_n++;

    SET_STAGE(STAGE_DRAW_ENV);
    t_sub = t_now;
    set_draw_env();

    rsxSetClearColor(g_ctx, 0x00000000);
    rsxSetClearDepthStencil(g_ctx, 0xffffffff);
    rsxClearSurface(g_ctx, GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B |
                           GCM_CLEAR_A | GCM_CLEAR_Z | GCM_CLEAR_S);
    t_now = __gettime();
    g_timing.drawemit_ticks += t_now - t_sub;

    SET_STAGE(STAGE_DRAW_PROG);
    t_sub = t_now;
    rsxLoadVertexProgram(g_ctx, g_vp, g_vp_ucode);
    rsxLoadFragmentProgramLocation(g_ctx, g_fp, g_fp_offset, GCM_LOCATION_RSX);
    t_now = __gettime();
    g_timing.drawemit_ticks += t_now - t_sub;

    SET_STAGE(STAGE_DRAW_TEX);
    t_sub = t_now;
    bind_surface_texture();
    t_now = __gettime();
    g_timing.drawbind_ticks += t_now - t_sub;
    g_timing.drawbind_n++;

    SET_STAGE(STAGE_DRAW_EMIT);
    t_sub = t_now;
    rsxBindVertexArrayAttrib(g_ctx, g_attr_pos->index, 0, g_quad_pos_off,
                             sizeof(f32) * 3, 3, GCM_VERTEX_DATA_TYPE_F32,
                             GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(g_ctx, g_attr_uv->index, 0, g_quad_uv_off,
                             sizeof(f32) * 2, 2, GCM_VERTEX_DATA_TYPE_F32,
                             GCM_LOCATION_RSX);

    rsxDrawVertexArray(g_ctx, GCM_TYPE_TRIANGLE_STRIP, 0, 4);
    rsxInvalidateVertexCache(g_ctx);

    /* Fence: when the RSX passes this label write, it has
     * finished reading the surface for THIS frame, and the
     * next present may overwrite it. */
    ++g_surf_fence;
    rsxSetWriteBackendLabel(g_ctx, LABEL_SURFACE, g_surf_fence);

    t_now = __gettime();
    g_timing.drawemit_ticks += t_now - t_sub;
    g_timing.drawemit_n++;
    g_timing.draw_ticks += t_now - t_seg;
    g_timing.draw_n++;

    /* Session 12: draw degradation accounting. This
     * present's draw cost against the warn/hard bounds
     * (see the DRAW_* defines). A single blocked call
     * cannot be interrupted from inside - but the proven
     * failure shape is progressive (session 11: emit
     * averaged 221 ms across its final interval before
     * the hard wedge), and DRAW_TRIP_STREAK consecutive
     * hard-bound draws trip the latch: this frame still
     * completes normally, and every later present returns
     * at the top without emitting. */
    {
        double draw_ms = rsxpresent_ticks_ms(t_now - t_draw0);
        if (draw_ms > DRAW_WARN_MS) {
            g_draw_slow_frames++;
            g_draw_warn_count++;
            if (g_draw_warn_count <= 5 || (g_draw_warn_count % 100) == 0)
                app_logf("rsx: WARNING - slow draw: %.2f ms "
                         "(tgt=%.2f bind=%.2f emit=%.2f) at presented=%u "
                         "(slow #%u)",
                         draw_ms,
                         rsxpresent_ticks_ms(g_timing.drawtarget_ticks - d_tgt0),
                         rsxpresent_ticks_ms(g_timing.drawbind_ticks - d_bind0),
                         rsxpresent_ticks_ms(g_timing.drawemit_ticks - d_emit0),
                         g_timing.queued, g_draw_warn_count);
        }
        if (draw_ms > DRAW_HARD_MS) {
            g_draw_slow_streak++;
            if (g_draw_slow_streak >= DRAW_TRIP_STREAK && !g_draw_tripped) {
                g_draw_tripped = 1;
                app_logf("rsx: DRAW PATH DEGRADED - %d consecutive "
                         "presents over %d ms in draw (last %.2f ms: "
                         "tgt=%.2f bind=%.2f emit=%.2f) - presenter "
                         "STOPS emitting; watchdog stall rescue will "
                         "end the stream with this stage on record",
                         g_draw_slow_streak, DRAW_HARD_MS, draw_ms,
                         rsxpresent_ticks_ms(g_timing.drawtarget_ticks - d_tgt0),
                         rsxpresent_ticks_ms(g_timing.drawbind_ticks - d_bind0),
                         rsxpresent_ticks_ms(g_timing.drawemit_ticks - d_emit0));
            }
        } else {
            g_draw_slow_streak = 0;
        }
    }
    t_seg = t_now;

    /* --- segment 5: flush the draw commands. --- */
    SET_STAGE(STAGE_FLUSH);
    rsxFlushBuffer(g_ctx);
    t_now = __gettime();
    g_timing.flush_ticks += t_now - t_seg;
    g_timing.flush_n++;
    t_seg = t_now;

    /* --- segment 6: queue the flip ASYNCHRONOUSLY and swap.
     * Completion is observed at the next present's flip gate,
     * never waited on here. The queue time is stamped: the
     * gate's grace budget runs from this moment. --- */
    SET_STAGE(STAGE_FLIPQ);
    /* Session 11: sample the handler counter BEFORE
     * queueing - the live flip completes when the counter
     * reaches base+1. Sampling after the queue could race a
     * fast vsync and set the target one flip too far. */
    g_flip_base = g_flip_done_count;
    gcmResetFlipStatus();
    if (gcmSetFlip(g_ctx, (u8)g_draw_fb) != 0) {
        app_logf("rsx: gcmSetFlip(buffer %d) failed - frame not shown",
                 g_draw_fb);
        g_timing.flipqueue_ticks += __gettime() - t_seg;
        g_timing.flipqueue_n++;
        SET_STAGE(STAGE_IDLE);
        return 0;
    }
    rsxFlushBuffer(g_ctx);
    g_flip_pending = 1;
    g_flip_target = g_flip_base + 1;
    g_presented_once = 1;
    g_flip_queued_tb = __gettime();
    g_draw_fb ^= 1;
    t_now = __gettime();
    g_timing.flipqueue_ticks += t_now - t_seg;
    g_timing.flipqueue_n++;

    /* Footprint audit, completing the segment-4 sample: the
     * PUT delta across this present is what one frame costs
     * the command buffer. Implausible deltas (a segment wrap
     * mid-frame) are discarded, not averaged in. */
    if (fp_measure) {
        u32 delta = (g_ctrl->put - put_before + (u32)CB_SIZE) % (u32)CB_SIZE;
        if (delta > 0 && delta <= 65536u) {
            if (delta > g_frame_cmd_bytes) g_frame_cmd_bytes = delta;
            if (++g_fp_samples == 30)
                app_logf("rsx: command footprint of one present ~%u bytes "
                         "(PUT delta, max of 30) - the %u KB buffer holds "
                         "~%u frames of commands",
                         g_frame_cmd_bytes, (u32)CB_SIZE / 1024u,
                         (u32)CB_SIZE / (g_frame_cmd_bytes ? g_frame_cmd_bytes : 1));
        }
    }

    g_timing.queued++;
    SET_STAGE(STAGE_IDLE);
    return 1;
}

/* Session 13 (v1.10 fix): bounded flip-idle wait for exit
 * paths - see the declaration in rsxpresent.h. Polls the
 * same two completion signals segment 1 of present()
 * trusts, so "idle" here means exactly what the flip gate
 * would conclude at the next present. On completion it
 * clears the pending state (and any overdue latch, whose
 * reason just ended); on timeout it leaves the state
 * untouched and reports 0 - the caller decides how to
 * proceed, and the watchdog remains the backstop. */
int rsxpresent_wait_flip_idle(u32 timeout_ms)
{
    u64 t0;
    if (!g_ready) return 1;
    if (!g_flip_pending) return 1;
    t0 = __gettime();
    for (;;) {
        if (g_flip_done_count >= g_flip_target) break;
        if (gcmGetFlipStatus() == 0) break;  /* flip completed */
        if (tb_elapsed_ms(t0) >= timeout_ms) {
            app_logf("rsx: flip-idle wait TIMED OUT after %u ms "
                     "(flip target %u, handler count %u) - a flip "
                     "is still in flight", timeout_ms,
                     g_flip_target, g_flip_done_count);
            return 0;
        }
        usleep(200);
    }
    g_flip_pending = 0;
    g_flip_overdue = 0;
    app_logf("rsx: flip-idle wait complete in %u ms - no flip in flight",
             tb_elapsed_ms(t0));
    return 1;
}
