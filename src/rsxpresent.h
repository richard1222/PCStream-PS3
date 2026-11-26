/*
 * StreamPS3 client - direct RSX/GCM video presenter (session 8).
 *
 * THE PRESENTER OWNS THE RSX OUTRIGHT. Session 7 borrowed
 * SDL's gcm context and flipped on display buffers 2/3
 * alongside SDL's own 0/1, inserting gcmSetWaitFlip per frame;
 * on hardware it crawled at ~0.93 fps from frame 1 (present
 * avg 1074 ms with the bounded fence/flip waits never firing)
 * and stopped entirely at frame 19. The missing ~1.07 s/frame
 * sat in command emission / flip queueing on the SHARED
 * context - buffer backpressure against SDL's own command
 * stream on a context we did not own.
 *
 * Session 8 follows GR33N's architecture (actuallyniaxx's
 * open-source PSL1GHT xCloud client - the codebase whose
 * decoder.c solved our vdec hang), which a verified read of
 * its source confirmed: it owns its gcmContextData via
 * rsxInit (1 MB command buffer, 32 MB host), links NO SDL at
 * all, double-buffers display buffers 0/1 in RSX local memory
 * under GCM_FLIP_VSYNC with a dummy Z24S8 depth buffer, and
 * textures from a single ARGB surface in gcmMapMainMemory'd
 * main memory. Our decoder already outputs VDEC_PICFMT_ARGB32
 * pictures and session 7 already copied into one mapped
 * surface - that part of the proven path is unchanged. What
 * changes here is ownership and pacing:
 *
 *  - rsxInit is OURS: 2 MB command buffer (generous, so a
 *    frame's emission never waits on command space), 32 MB
 *    mapped host memory, display buffers 0/1 - no other
 *    subsystem creates a context, a window, or a flip queue.
 *  - SDL video is never initialized anywhere in the process.
 *    The presenter inits at app boot, before the worker
 *    starts, and the status screens render through it too
 *    (their ARGB pixels are presented exactly like frames).
 *  - videoConfigure runs with blocking=1 (GR33N's landmine:
 *    non-blocking configure raced a mode change and froze
 *    the console at 1080p), and the actual mode is re-queried
 *    afterwards - buffers are sized to what the firmware
 *    reports, not what we asked for.
 *  - NO gcmSetWaitFlip (or any full-drain wait) in the
 *    per-frame path. GR33N paces with WaitFlip and does not
 *    crawl - ownership, not the wait, was the difference -
 *    but our freeze rules keep the stricter design: flips are
 *    queued asynchronously and completion is tracked via
 *    gcmGetFlipStatus with a bounded poll (<=50 ms); on
 *    timeout the frame is SKIPPED and counted, never waited
 *    out. The single texture surface stays protected by the
 *    bounded backend-label fence (GR33N's label 254 design),
 *    not by any flip wait.
 *  - Per-segment timing inside the present path (fence wait,
 *    surface copy, draw emit, flush, flip poll, flip queue)
 *    accumulates lock-free and rides the stats line, so any
 *    remaining slow segment names itself in one run.
 *
 * Session 10 - the draw stall. Session 8's hardware run was
 * flawless for ~2.5 min (2,820 frames, present avg 6.1 ms,
 * audio perfect) and then the main thread wedged INSIDE the
 * draw segment: one draw call ate ~19.9 s and returned, the
 * next flip was still pending after the 16 ms poll (the log's
 * last line), and a later draw never returned at all - the
 * watchdog rescue named main as the only stale thread. The
 * bounded waits were all innocent; the unguarded act was
 * EMITTING draw commands into a pipeline that had stopped
 * consuming. Session 10 gates emission on pipeline health:
 *
 *  - FLIP GATE: a queued flip gets FLIP_GRACE_MS (33 ms, two
 *    vsync periods) to complete. A flip still pending past
 *    the grace is OVERDUE: present() skips the frame whole -
 *    no fence wait, no copy, no emission - counts it as a
 *    stall skip (stallskip= on the stats line, distinct from
 *    flipskip=), and keeps skipping until the flip lands.
 *    When it lands, presenting resumes by itself and the
 *    recovery is logged with the stall's total duration.
 *    No flip-state surgery is ever attempted; the 20 s
 *    watchdog rescue remains the backstop.
 *  - COMMAND-BUFFER HEADROOM: the RSX control register's own
 *    PUT/GET pair (via gcmGetControlRegister) is read each
 *    present; if the unconsumed backlog exceeds half the
 *    2 MB buffer, the frame is skipped the same way
 *    (cbskip=). A healthy pipeline's backlog is a few KB, so
 *    the threshold sits hundreds of frames away from normal
 *    operation in both directions. (Session 11 fixed the
 *    session-10 read, which mixed the hardware GET against
 *    librsx's software production point - two frames a
 *    constant 4,096 bytes apart - and so computed a
 *    near-full backlog forever and skipped every frame.
 *    The result is now sanity-checked, and the gate cannot
 *    skip before the first successful present.)
 *
 * Session 11 - DeepPlay's flip handler: a gcmSetFlipHandler
 * callback counts flip completions as they happen, and the
 * flip gate's bounded wait observes that counter first,
 * with gcmGetFlipStatus kept as cross-check. The gate's
 * budgets and semantics are unchanged from session 10; if
 * the handler never fired, behavior would be session 10's
 * exactly. The handler itself is two lock-free stores.
 *
 * Session 12 - the command-buffer wrap. Sessions 8 and 11
 * both wedged at exactly presented=2820, inside the draw
 * segment, after a progressive emit slowdown: the first
 * full wrap of the 2 MB command buffer (2,097,152 B /
 * ~743 B per present, after 944 B of init emission, lands
 * at present ~2820 - the arithmetic is in M1-SESSION12.md).
 * librsx's emitters cross that wrap through an asm callback
 * trampoline whose clobber list omits "memory", so a
 * compiled emitter may write part of one emission through
 * the pre-wrap pointer and split it across the boundary -
 * the defect the PPSSPP project proved by disassembly and
 * fixed with a rebuilt commands.o. Three layers here:
 *  - the same repaired commands.o is linked ahead of
 *    librsx (see rsxfix/), removing the split mechanism;
 *  - the presenter performs the wrap ITSELF at a frame
 *    boundary (controlled wrap): when headroom falls below
 *    64 KB with no flip pending, it writes the FIFO jump
 *    back to the buffer base, parks PUT there, confirms
 *    GET arrived (bounded), and only then resets the
 *    production pointer - so no emission ever straddles;
 *  - a draw-path degradation latch: a draw segment over
 *    50 ms on 3 consecutive presents stops emission
 *    entirely (the watchdog then rescues with forensics),
 *    so a degrading draw path is never fed indefinitely.
 *  - DRAW SUB-STAGES: the draw segment's timing is split
 *    (set-target / texture-bind / draw-emit; flush already
 *    has its own segment) and a lock-free "current stage"
 *    variable tracks where the presenter is; the watchdog's
 *    rescue line prints the last stage main entered, so any
 *    future block names the exact call family in one run.
 *
 * Threading: main thread only, like the paths it replaces.
 */
#ifndef RSXPRESENT_H
#define RSXPRESENT_H

#include <stdint.h>

/* Per-segment cumulative timing (timebase ticks) + sample
 * counts, so main's stats can average each segment by its own
 * sample count. All fields monotonic; diff two snapshots. */
typedef struct {
    uint64_t fence_ticks, copy_ticks, draw_ticks;
    uint64_t flush_ticks, flippoll_ticks, flipqueue_ticks;
    /* Session 10: draw sub-stages (their sum is ~draw_ticks). */
    uint64_t drawtarget_ticks, drawbind_ticks, drawemit_ticks;
    uint32_t fence_n, copy_n, draw_n;
    uint32_t flush_n, flippoll_n, flipqueue_n;
    uint32_t drawtarget_n, drawbind_n, drawemit_n;
    uint32_t attempts;  /* present() calls with a valid frame */
    uint32_t queued;    /* calls that queued a flip (= shown) */
} rsxpresent_timing_t;

/* One-time init: create OUR rsx context, configure the video
 * output (blocking), allocate display/depth buffers + the
 * texture surface, load the shaders, build the quad.
 * Returns 0 on success; on failure the presenter stays down
 * and present() returns 0 (frames drain unshown - the
 * watchdog's stall rescue then applies, as designed). */
int rsxpresent_init(void);

uint32_t rsxpresent_display_width(void);
uint32_t rsxpresent_display_height(void);

/* Present one ARGB32 frame (src_pitch bytes per row, >= w*4).
 * Copies the frame into the texture surface, draws it as a
 * fullscreen quad into the back display buffer, and queues a
 * hardware flip asynchronously.
 *
 * Returns 1 when a flip was queued (main counts it as
 * presented for the watchdog), 0 when the frame was skipped
 * (fence or flip poll timed out, flip still pending, the
 * session-10 flip gate holding emission for an overdue flip,
 * the command-buffer headroom gate, or the presenter is
 * down). Never blocks longer than the bounded polls (fence
 * 100 ms, flip poll 16 ms). */
int rsxpresent_present(const void *frame, int w, int h, int src_pitch);

/* Session 13 (v1.10 fix): bounded wait for the presenter's
 * queued flip to complete - the same completion signals
 * segment 1 of present() trusts (the flip handler's counter,
 * with gcmGetFlipStatus as cross-check), polled at 200 us.
 * Returns 1 when no flip is in flight (including when none
 * was ever queued), 0 on timeout. Callers use it before
 * process exit from a state where a flip may be in flight:
 * v1.10's menu quit called sysProcessExit() microseconds
 * after queueing the menu's first flip - with the flip (and
 * possibly the frame's draw commands) still in the FIFO -
 * and the console froze on a black screen instead of
 * returning to the XMB. */
int rsxpresent_wait_flip_idle(uint32_t timeout_ms);

/* Session 9: mouse-mode indicator. The input thread calls
 * this on every mouse-mode toggle - a single volatile store,
 * safe from any thread, no locks. While on, present() blits
 * a small pre-rendered "MOUSE" tag into the top-right corner
 * of the surface right after the frame copy (a few KB of
 * memcpy inside the copy segment; nothing else in the path
 * changes). The tag bitmap is rendered once, in
 * rsxpresent_init(). */
void rsxpresent_set_mouse_tag(int on);

/* Cumulative counters (monotonic, never reset). */
uint32_t rsxpresent_fence_timeouts(void);
uint32_t rsxpresent_flip_timeouts(void);       /* flip poll exceeded its bound */
uint32_t rsxpresent_flip_pending_skips(void);  /* frames skipped for a pending flip */

/* Session 10 gates. stall_skips: frames the flip gate held
 * because the previous flip was overdue (> FLIP_GRACE_MS).
 * cb_skips: frames the headroom gate held for an unconsumed
 * command-buffer backlog over the limit. cb_backlog: the
 * most recently measured backlog in bytes (0 when the
 * control-register read is unavailable or was invalid). */
uint32_t rsxpresent_stall_skips(void);
uint32_t rsxpresent_cb_skips(void);
uint32_t rsxpresent_cb_backlog(void);

/* Session 12: controlled command-buffer wraps performed by
 * the presenter itself (wrap= on the stats line); draw-path
 * degradation accounting - draw_slow counts presents whose
 * draw segment exceeded the warning bound, draw_tripped is
 * 1 once the latch has stopped emission after consecutive
 * hard-bound draws (the stream then ends via the watchdog's
 * display-stall rescue, with stage forensics). */
uint32_t rsxpresent_wrap_count(void);
uint32_t rsxpresent_draw_slow_frames(void);
uint32_t rsxpresent_draw_tripped(void);

/* Session 10 stage forensics: the name of the present-path
 * stage the presenter most recently entered ("idle" when no
 * present is in flight). A single volatile store per stage,
 * read by the watchdog at rescue time - if main ever blocks
 * inside present() again, the rescue line names the exact
 * call family it died in. */
const char *rsxpresent_stage_name(void);

void rsxpresent_get_timing(rsxpresent_timing_t *out);
double rsxpresent_ticks_ms(uint64_t ticks);    /* timebase ticks -> ms */

#endif
