/*
 * StreamPS3 client - cellVdec H.264 decoder backend.
 * See ps3vdec.h for the design notes and the iteration history
 * behind every choice made here.
 */
#include "ps3vdec.h"
#include "applog.h"
#include "vdecex.h" /* session 11: Ex open (DeepPlay's low-delay mode) */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h> /* memalign (PSL1GHT does not declare it in stdlib.h) */

#include <ppu-types.h>
#include <sys/spu.h>
#include <sysmodule/sysmodule.h>
#include <codec/vdec.h>
#include <ppu-asm.h> /* __get_opd32 */
#include <sys/systime.h> /* sysGetTimebaseFrequency (session 11 delay stats) */
#include <SDL.h>     /* SDL_Delay (thread-safe) */

/* GR33N's decoder.c defines, verbatim values. */
#define GR33N_PPU_THREAD_PRIO  1000
#define GR33N_SPU_THREAD_PRIO  200
#define GR33N_PPU_STACK_SIZE   (256 * 1024)
#define GR33N_NUM_SPUS         1

/* Iteration 9 ran the test stream at profile_level 42 (High@4.2
 * reservation); 720p60 High from Sunshine fits inside it. */
#define PROFILE_LEVEL 42u

#define CB_ARG_MAGIC 0x5EC0DE42u

/* AU ring: buffers must stay alive until their AUDONE. 8 slots of
 * 512 KB is far beyond the pipeline depth (cmd_depth-1 = 3); the
 * slot count is headroom, the in-flight cap is what matters. */
#define AU_SLOTS     8
#define AU_SLOT_SIZE (1024 * 1024) /* session 14: 1 MB - 1080p IDR frames at 20-40 Mbps exceed the old 512 KB slot */

/* ------------------------------------------------------------------ */
/* state                                                               */
/* ------------------------------------------------------------------ */
static int g_global_ok = 0;
static vdecAttr g_attr; /* mem_size + cmd_depth from QueryAttr */

static volatile int g_open = 0;
static volatile int g_stop_claimed = 0; /* ps3vdec_stop() claim, see below */
static u32 g_handle = 0;
static u8 *g_pool = NULL; /* memalign(128, attr.mem_size), leaked on purpose */
static int g_width = 0, g_height = 0;

/* Picture display ring (session 6 - audit M2 fix). The callback
 * thread publishes decoded pictures into this ring; the main
 * thread acquires the newest published frame for presentation.
 * Each buffer carries an atomic state, claimed with CAS:
 *   FREE      - nobody owns it; the callback may claim it
 *   FILLING   - the callback claimed it and is GetPicture-ing in
 *   READY     - published; the main thread may claim it
 *   DISPLAYING- the main thread claimed it and is reading it
 * The callback only ever writes a buffer it claimed FREE->FILLING,
 * so it can never overwrite the buffer the main thread is
 * uploading from - the iteration-9 double buffer allowed exactly
 * that (picture N+2 landing in the buffer being presented as N).
 * If no buffer is FREE at PICOUT time the picture is drained into
 * g_pic_trash instead: the decoder's queue must always be drained
 * or it stalls, so the display side drops - never the decoder. */
#define PIC_RING 4
#define PIC_FREE       0
#define PIC_FILLING    1
#define PIC_READY      2
#define PIC_DISPLAYING 3
static u8 *g_picbufs[PIC_RING] = { NULL, NULL, NULL, NULL };
static volatile int g_pic_state[PIC_RING];
static volatile u32 g_pic_seq[PIC_RING]; /* publication order */
static u8 *g_pic_trash = NULL;           /* drain target when ring is full */
static int g_disp_held = -1;             /* main thread's claimed slot, -1 = none */
static volatile u32 g_retrieved = 0;
static volatile u32 g_disp_dropped = 0;  /* drained to trash (ring full) */
static volatile u32 g_disp_skipped = 0;  /* published but superseded unshown */
static u32 g_pic_seq_next = 0;           /* callback thread only */

/* callback counters (PRX callback thread writes; no logging there) */
static volatile u32 cb_seq = 0;
static volatile u32 cb_picout = 0;
static volatile u32 cb_audone = 0;
static volatile u32 cb_seqdone = 0;
static volatile u32 cb_error = 0;
static volatile u32 cb_last_error = 0;
static volatile u32 g_picitem_fail = 0;
static volatile u32 g_first_pic_w = 0, g_first_pic_h = 0;

/* Session 11: picture-output delay. ps3vdec_submit stamps
 * each AU's userdata with its submit timebase; the callback
 * differences the stamp at PICOUT. Callback thread is the
 * only writer; ps3vdec_get_stats reads - the same volatile
 * accumulator pattern as the counters above. */
static volatile u64 g_picdelay_sum_ticks = 0;
static volatile u64 g_picdelay_max_ticks = 0;
static volatile u32 g_picdelay_n = 0;
static u64 g_tb_hz = 0; /* set in ps3vdec_global_init */

/* AU ring + in-flight FIFO. The submit thread is the only writer
 * of g_fifo_tail; the callback thread is the only writer of
 * g_fifo_head. A slot is marked used before its FIFO push and
 * cleared by the AUDONE that pops it. */
static u8 *g_ring[AU_SLOTS];
static volatile int g_slot_used[AU_SLOTS];
static int g_fifo[AU_SLOTS];
static volatile int g_fifo_head = 0;
static volatile int g_fifo_tail = 0;
static volatile u32 g_submitted = 0;
static volatile u32 g_drops = 0;
static volatile u32 g_busy_retries = 0;
static volatile u32 g_decode_errors = 0;
static u32 g_max_inflight = 3; /* cmd_depth - 1, set at open */

/* ------------------------------------------------------------------ */
/* callback thread: consume one picture (iteration 9, verbatim shape)  */
/* ------------------------------------------------------------------ */
static void consume_picture(void)
{
    u32 item_addr = 0;
    s32 rc = vdecGetPicItem(g_handle, &item_addr);
    if (rc != 0 || item_addr == 0) {
        g_picitem_fail++;
        return;
    }
    vdecPicture *pic = (vdecPicture *)(uintptr_t)item_addr;
    /* Session 11: this picture's output delay - its first
     * AU's submit timebase rode in userdata[0]. An absurd
     * delta (a wrapped or unstamped sample) is rejected,
     * never averaged in. */
    if (pic->userdata[0] != 0) {
        u64 d = __gettime() - (u64)pic->userdata[0];
        if (d < (1ull << 62)) {
            g_picdelay_sum_ticks += d;
            if (d > g_picdelay_max_ticks) g_picdelay_max_ticks = d;
            g_picdelay_n++;
        }
    }
    if (pic->codec_specific_addr) {
        vdecH264Info *info =
            (vdecH264Info *)(uintptr_t)pic->codec_specific_addr;
        if (g_first_pic_w == 0) {
            g_first_pic_w = info->width;
            g_first_pic_h = info->height;
        }
    }
    vdecPictureFormat fmt;
    fmt.format_type = VDEC_PICFMT_ARGB32;
    fmt.color_matrix = VDEC_COLOR_MATRIX_BT709;
    fmt.alpha = 0xFF;

    /* Claim a FREE ring buffer (single pass, never blocks - this
     * is the PRX callback thread). A claimed buffer is exclusively
     * ours until we publish or release it; the main thread can
     * only read buffers in READY/DISPLAYING state, and a buffer
     * we hold in FILLING is invisible to it. */
    int slot = -1;
    int i;
    for (i = 0; i < PIC_RING; i++) {
        if (__sync_bool_compare_and_swap(&g_pic_state[i], PIC_FREE, PIC_FILLING)) {
            slot = i;
            break;
        }
    }

    if (slot < 0) {
        /* Ring full (display side is behind). Drain the picture
         * into the trash buffer so the decoder never stalls, and
         * count the display-side drop honestly. */
        rc = vdecGetPicture(g_handle, &fmt, g_pic_trash);
        if (rc == 0) g_disp_dropped++;
        g_retrieved++;
        return;
    }

    rc = vdecGetPicture(g_handle, &fmt, g_picbufs[slot]);
    if (rc != 0) {
        /* Nothing was published; hand the buffer straight back. */
        __sync_synchronize();
        g_pic_state[slot] = PIC_FREE;
        g_retrieved++;
        return;
    }

    /* Publish: sequence number first, full barrier, then the
     * state flip - the main thread can never observe READY with
     * stale bytes or a stale sequence. */
    g_pic_seq[slot] = ++g_pic_seq_next;
    __sync_synchronize();
    g_pic_state[slot] = PIC_READY;
    g_retrieved++;
}

static u32 vdec_cb(u32 handle, u32 msgtype, u32 msgdata, u32 arg)
{
    (void)handle; (void)arg;
    cb_seq++;
    switch (msgtype) {
    case VDEC_CALLBACK_PICOUT:
        cb_picout++;
        consume_picture();
        break;
    case VDEC_CALLBACK_AUDONE: {
        cb_audone++;
        /* Release the oldest in-flight AU's ring slot (FIFO). */
        int head = g_fifo_head;
        if (head != g_fifo_tail) {
            int slot = g_fifo[head];
            g_fifo_head = (head + 1) % AU_SLOTS;
            __sync_synchronize();
            g_slot_used[slot] = 0;
        }
        break;
    }
    case VDEC_CALLBACK_SEQDONE:
        cb_seqdone++;
        break;
    case VDEC_CALLBACK_ERROR:
        cb_error++;
        cb_last_error = msgdata;
        break;
    default:
        break;
    }
    return 0;
}

/* GR33N's helper pattern: the closure fn is the 32-bit OPD inside
 * the function's 64-bit descriptor, via PSL1GHT's own macro. */
static u32 opd32_of(const void *fn)
{
    return (u32)__get_opd32(fn);
}

/* ------------------------------------------------------------------ */
/* global bring-up                                                     */
/* ------------------------------------------------------------------ */
int ps3vdec_global_init(void)
{
    if (g_global_ok) return 0;

    g_tb_hz = sysGetTimebaseFrequency();
    if (!g_tb_hz) g_tb_hz = 79800000ull;

    /* Iteration 7's variable, kept: reserve one raw SPU. */
    s32 src = sysSpuInitialize(6, 1);
    app_logf("vdec: sysSpuInitialize(6, 1) rc=0x%08x", (u32)src);

    /* GR33N decInit(): cellVdec is split into the core module and
     * one module per codec; BOTH must be loaded before touching
     * anything ("AQUI ESTABA EL CUELGUE" - the hang was here).
     * SYSMODULE_ERR_DUPLICATE is not a failure. */
    s32 rc = sysModuleLoad(SYSMODULE_VDEC);
    app_logf("vdec: sysModuleLoad(SYSMODULE_VDEC=0x05) rc=0x%08x%s",
             (u32)rc,
             (rc == 0 || (u32)rc == SYSMODULE_ERR_DUPLICATE) ? " (ok)" : " (NOT ok)");
    rc = sysModuleLoad(SYSMODULE_VDEC_H264);
    app_logf("vdec: sysModuleLoad(SYSMODULE_VDEC_H264=0x25) rc=0x%08x%s",
             (u32)rc,
             (rc == 0 || (u32)rc == SYSMODULE_ERR_DUPLICATE) ? " (ok)" : " (NOT ok)");

    vdecType type;
    type.codec_type = VDEC_CODEC_TYPE_H264;
    type.profile_level = PROFILE_LEVEL;
    memset(&g_attr, 0, sizeof(g_attr));
    rc = vdecQueryAttr(&type, &g_attr);
    app_logf("vdec: QueryAttr(H264, profile_level=%u) rc=0x%08x mem_size=%u cmd_depth=%u",
             PROFILE_LEVEL, (u32)rc, g_attr.mem_size, g_attr.cmd_depth);
    if (rc != 0) return -1;

    int i;
    for (i = 0; i < AU_SLOTS; i++) {
        g_ring[i] = (u8 *)memalign(128, AU_SLOT_SIZE);
        if (!g_ring[i]) {
            app_log("vdec: AU ring allocation failed");
            return -1;
        }
        g_slot_used[i] = 0;
    }

    g_global_ok = 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* open / submit / stop                                                */
/* ------------------------------------------------------------------ */
int ps3vdec_open(int width, int height, int fps)
{
    if (!g_global_ok) {
        app_log("vdec: open called before global init");
        return -1;
    }
    if (g_open) {
        app_log("vdec: open called while already open");
        return -1;
    }

    g_width = width;
    g_height = height;

    /* Session 11: DeepPlay's low-delay Ex configuration,
     * queried FIRST - if the Ex attr answers, its mem_size
     * sizes the pool and vdecOpenEx gets the first attempt
     * below. The levers, per the official H.264 specific
     * info: deblocking filter OFF (the "fast decoding" half
     * of DeepPlay's recipe) and a fixed 4 decoded frame
     * buffers (the shallow queue behind its no-reorder,
     * low-delay output). profileLevel stays 42, the
     * reservation iteration 9 proved. */
    vdecAvcSpecificInfo avc_info;
    memset(&avc_info, 0, sizeof(avc_info));
    avc_info.this_size = sizeof(avc_info);
    avc_info.max_decoded_frame_width = (u16)width;
    avc_info.max_decoded_frame_height = (u16)height;
    avc_info.disable_deblocking_filter = 1;
    avc_info.number_of_decoded_frame_buffer = 4;

    vdecTypeEx type_ex;
    memset(&type_ex, 0, sizeof(type_ex));
    type_ex.codec_type = VDEC_CODEC_TYPE_H264;
    type_ex.profile_level = PROFILE_LEVEL;
    type_ex.codec_specific_info = (u32)(uintptr_t)&avc_info;

    vdecAttr attr_ex;
    memset(&attr_ex, 0, sizeof(attr_ex));
    s32 rc_exq = vdecQueryAttrEx(&type_ex, &attr_ex);
    int ex_ok = (rc_exq == 0 && attr_ex.mem_size > 0);
    app_logf("vdec: QueryAttrEx(H264, profile_level=%u, deblock off, fb=4) "
             "rc=0x%08x mem_size=%u cmd_depth=%u%s",
             PROFILE_LEVEL, (u32)rc_exq, attr_ex.mem_size, attr_ex.cmd_depth,
             ex_ok ? "" : " - Ex query failed, classic path only");

    /* GR33N: pool is memalign(128, attr.mem_size) from the heap.
     * Deliberately never freed: vdecClose is never called, so the
     * PRX may still reference it; process exit reclaims it.
     * Session 11: sized by the Ex attr when the Ex query
     * answered (the fallback block below reuses or replaces
     * it if the Ex open itself fails). */
    g_pool = (u8 *)memalign(128, ex_ok ? attr_ex.mem_size : g_attr.mem_size);
    if (!g_pool) {
        app_log("vdec: decoder pool allocation failed");
        return -1;
    }

    {
        int i, alloc_fail = 0;
        for (i = 0; i < PIC_RING; i++) {
            g_picbufs[i] = (u8 *)memalign(128, (size_t)width * height * 4);
            if (!g_picbufs[i]) alloc_fail = 1;
        }
        g_pic_trash = (u8 *)memalign(128, (size_t)width * height * 4);
        if (!g_pic_trash) alloc_fail = 1;
        if (alloc_fail) {
            app_log("vdec: picture buffer allocation failed");
            return -1;
        }
    }

    /* reset per-session state */
    g_stop_claimed = 0;
    cb_seq = cb_picout = cb_audone = cb_seqdone = cb_error = 0;
    cb_last_error = 0;
    g_picitem_fail = 0;
    g_retrieved = 0;
    g_disp_dropped = 0;
    g_disp_skipped = 0;
    g_pic_seq_next = 0;
    g_disp_held = -1;
    {
        int i;
        for (i = 0; i < PIC_RING; i++) {
            g_pic_state[i] = PIC_FREE;
            g_pic_seq[i] = 0;
        }
    }
    g_first_pic_w = g_first_pic_h = 0;
    g_fifo_head = g_fifo_tail = 0;
    g_submitted = 0;
    g_drops = 0;
    g_busy_retries = 0;
    g_decode_errors = 0;
    g_picdelay_sum_ticks = 0;
    g_picdelay_max_ticks = 0;
    g_picdelay_n = 0;
    {
        int i;
        for (i = 0; i < AU_SLOTS; i++) g_slot_used[i] = 0;
    }
    g_max_inflight = g_attr.cmd_depth > 1 ? g_attr.cmd_depth - 1 : 1;
    if (g_max_inflight > AU_SLOTS) g_max_inflight = AU_SLOTS;

    /* The iteration-9 fix: closure via __get_opd32. The raw OPD64
     * address reads as code address 0 to the PRX and no callback
     * is ever delivered. The Ex open takes the same closure -
     * CellVdecCb is layout-identical to vdecClosure. */
    vdecClosure closure;
    closure.fn = opd32_of(vdec_cb);
    closure.arg = CB_ARG_MAGIC;

    u32 handle = 0;
    s32 rc = 0;
    int ex_mode = 0;

    /* Session 11: the low-delay Ex open gets the FIRST
     * attempt. On success the stream runs DeepPlay's mode;
     * on ANY failure the classic open below runs exactly as
     * it always has - the fallback is sacred, never removed,
     * never altered. */
    if (ex_ok) {
        vdecResourceEx res_ex;
        memset(&res_ex, 0, sizeof(res_ex));
        res_ex.mem_addr = (u32)(uintptr_t)g_pool;
        res_ex.mem_size = attr_ex.mem_size;
        res_ex.ppu_thread_prio = GR33N_PPU_THREAD_PRIO;
        res_ex.ppu_thread_stack_size = GR33N_PPU_STACK_SIZE;
        res_ex.spu_thread_prio = GR33N_SPU_THREAD_PRIO;
        res_ex.num_spus = GR33N_NUM_SPUS;
        res_ex.spurs_resource_addr = 0; /* raw SPUs, no SPURS */

        rc = vdecOpenEx(&type_ex, &res_ex, &closure, &handle);
        app_logf("vdec: vdecOpenEx(%dx%d @%d, pool=%p mem_size=%u) rc=0x%08x handle=0x%08x",
                 width, height, fps, (void *)g_pool, res_ex.mem_size,
                 (u32)rc, handle);
        if (rc == 0) {
            ex_mode = 1;
            g_max_inflight = attr_ex.cmd_depth > 1 ? attr_ex.cmd_depth - 1 : 1;
            if (g_max_inflight > AU_SLOTS) g_max_inflight = AU_SLOTS;
            app_logf("vdec: low-delay Ex mode (no-reorder output, deblocking "
                     "filter off, %u decoded frame buffers, max_inflight=%u)",
                     (unsigned)avc_info.number_of_decoded_frame_buffer,
                     g_max_inflight);
        } else {
            app_logf("vdec: vdecOpenEx failed rc=0x%08x - classic open next",
                     (u32)rc);
            handle = 0;
            /* The Ex-sized pool was never handed to a live
             * decoder. Reuse it for the classic open if it
             * covers the classic requirement; if it is the
             * smaller one, free it (safe - nothing references
             * it) and allocate the classic size. */
            if (attr_ex.mem_size < g_attr.mem_size) {
                free(g_pool);
                g_pool = (u8 *)memalign(128, g_attr.mem_size);
                if (!g_pool) {
                    app_log("vdec: decoder pool allocation failed (classic fallback)");
                    return -1;
                }
            }
        }
    }

    if (!ex_mode) {
        app_log("vdec: classic mode (fallback)");

        vdecConfig config;
        memset(&config, 0, sizeof(config));
        config.mem_addr = (u32)(uintptr_t)g_pool;
        config.mem_size = g_attr.mem_size;
        config.ppu_thread_prio = GR33N_PPU_THREAD_PRIO;
        config.ppu_thread_stack_size = GR33N_PPU_STACK_SIZE;
        config.spu_thread_prio = GR33N_SPU_THREAD_PRIO;
        config.num_spus = GR33N_NUM_SPUS;

        vdecType type;
        type.codec_type = VDEC_CODEC_TYPE_H264;
        type.profile_level = PROFILE_LEVEL;

        rc = vdecOpen(&type, &config, &closure, &handle);
        app_logf("vdec: vdecOpen(%dx%d @%d, pool=%p mem_size=%u, max_inflight=%u) rc=0x%08x handle=0x%08x",
                 width, height, fps, (void *)g_pool, config.mem_size,
                 g_max_inflight, (u32)rc, handle);
        if (rc != 0) return -1;
    }
    g_handle = handle;

    rc = vdecStartSequence(handle);
    app_logf("vdec: vdecStartSequence rc=0x%08x", (u32)rc);
    if (rc != 0) {
        g_handle = 0;
        return -1;
    }

    g_open = 1;
    return 0;
}

int ps3vdec_is_open(void)
{
    return g_open;
}

static u32 inflight_count(void)
{
    return g_submitted - cb_audone;
}

int ps3vdec_submit(const void *au, int len, uint64_t pts_us, int frame_number)
{
    if (!g_open) return -1;
    if (len <= 0 || len > AU_SLOT_SIZE) {
        g_drops++;
        if (g_drops <= 10 || (g_drops % 100) == 0)
            app_logf("vdec: dropping frame %d: AU size %d exceeds slot %d",
                     frame_number, len, AU_SLOT_SIZE);
        return -1;
    }

    /* Wait for pipeline capacity: a free ring slot AND fewer than
     * cmd_depth-1 AUs in flight. Bounded - a decoder stall turns
     * into drops + IDR requests, not a wedged receive path. */
    int slot = -1;
    int waited;
    for (waited = 0; waited < 100; waited++) {
        if (inflight_count() < g_max_inflight) {
            int i;
            for (i = 0; i < AU_SLOTS; i++) {
                if (!g_slot_used[i]) { slot = i; break; }
            }
            if (slot >= 0) break;
        }
        SDL_Delay(1);
    }
    if (slot < 0) {
        g_drops++;
        if (g_drops <= 10 || (g_drops % 100) == 0)
            app_logf("vdec: dropping frame %d: pipeline full (inflight=%u) after 100 ms",
                     frame_number, inflight_count());
        return -1;
    }

    memcpy(g_ring[slot], au, (size_t)len);

    vdecAU auinfo;
    memset(&auinfo, 0, sizeof(auinfo));
    auinfo.packet_addr = (u32)(uintptr_t)g_ring[slot];
    auinfo.packet_size = (u32)len;
    /* Timestamp assignment copied field-for-field from iteration
     * 9 (microseconds, split by field name low/hi). */
    auinfo.pts.low = (u32)(pts_us & 0xffffffffu);
    auinfo.pts.hi  = (u32)(pts_us >> 32);
    auinfo.dts = auinfo.pts;
    /* Session 11: userdata carries the submit timebase for
     * the picture-output delay stats (it held the ring slot
     * index before; nothing ever read it). Stamped at
     * DecodeAu time, just below. */
    auinfo.userdata = 0;

    /* Mark + enqueue BEFORE DecodeAu: an AUDONE for an earlier AU
     * can only pop the FIFO head, and this AU's own AUDONE must
     * always find its slot recorded. */
    g_slot_used[slot] = 1;
    g_fifo[g_fifo_tail] = slot;
    __sync_synchronize();
    g_fifo_tail = (g_fifo_tail + 1) % AU_SLOTS;

    auinfo.userdata = __gettime(); /* session 11: PICOUT delay stamp */

    s32 rc = 0;
    int attempt;
    for (attempt = 0; attempt < 4; attempt++) {
        rc = vdecDecodeAu(g_handle, VDEC_DECODER_MODE_NORMAL, &auinfo);
        if (rc == 0) break;
        if ((u32)rc == VDEC_ERROR_BUSY) {
            g_busy_retries++;
            SDL_Delay(5);
            continue;
        }
        break;
    }
    if (rc != 0) {
        /* Not accepted: no AUDONE will come for it. Unwind the
         * FIFO tail (the callback can only pop the head, and this
         * entry is the tail). */
        g_fifo_tail = (g_fifo_tail + AU_SLOTS - 1) % AU_SLOTS;
        __sync_synchronize();
        g_slot_used[slot] = 0;
        g_decode_errors++;
        g_drops++;
        app_logf("vdec: vdecDecodeAu frame %d rc=0x%08x after %d attempt(s) - dropped",
                 frame_number, (u32)rc, attempt + 1);
        return -1;
    }

    g_submitted++;
    return 0;
}

/* Session 4: ps3vdec_stop() can now be reached from two places -
 * moonlight's renderer cleanup (during LiStopConnection) and the
 * session worker's teardown check. The atomic claim on
 * g_stop_claimed guarantees only one of them ever runs the
 * EndSequence sequence; a second caller returns immediately
 * instead of racing the first. */
void ps3vdec_stop(void)
{
    if (__sync_lock_test_and_set(&g_stop_claimed, 1)) {
        app_log("vdec: stop already claimed by another caller - skipping duplicate");
        return;
    }
    if (!g_open) return;
    g_open = 0;

    /* Iteration 9's orderly path: EndSequence, bounded SEQDONE
     * wait, and NO vdecClose (iteration 2 hung inside it on this
     * console; process exit reclaims the decoder and its pool). */
    s32 rc = vdecEndSequence(g_handle);
    app_logf("vdec: vdecEndSequence rc=0x%08x", (u32)rc);
    int waited;
    for (waited = 0; waited < 2000 && cb_seqdone == 0; waited++)
        SDL_Delay(1);
    app_logf("vdec: SEQDONE %s after %d ms (submitted=%u audone=%u picout=%u retrieved=%u errors=%u last_error=0x%08x)",
             cb_seqdone ? "received" : "NOT received within cap",
             waited, g_submitted, cb_audone, cb_picout, g_retrieved,
             cb_error, cb_last_error);
    app_log("vdec: session stopped (vdecClose deliberately not called - see ps3vdec.h)");
    g_handle = 0;
}

/* ------------------------------------------------------------------ */
/* display hand-off (session 6) + stats                                */
/* ------------------------------------------------------------------ */
/* Main thread only. Claims the newest READY buffer as DISPLAYING
 * and returns its pixels; every older READY buffer is released
 * unshown (counted disp_skipped - latest frame wins). The claim
 * is a CAS, so a buffer the callback is FILLING or has just
 * re-claimed can never be handed out, and the read barrier after
 * the claim pairs with the callback's publish barrier: the bytes
 * observed are exactly the published picture's. */
const void *ps3vdec_display_acquire(void)
{
    int best = -1;
    u32 best_seq = 0;
    int i;

    if (g_disp_held >= 0) return NULL; /* one frame at a time */

    __sync_synchronize();
    for (i = 0; i < PIC_RING; i++) {
        if (g_pic_state[i] == PIC_READY && (best < 0 || g_pic_seq[i] > best_seq)) {
            best = i;
            best_seq = g_pic_seq[i];
        }
    }
    if (best < 0) return NULL;

    /* Release every older published frame unshown - it is stale
     * the moment a newer one exists. The seq guard matters: a
     * frame published after the scan above (seq > best_seq) is
     * newer than the one being claimed and must survive to the
     * next acquire, not be freed here. (A READY buffer's seq is
     * stable - the callback can only republish a buffer it has
     * claimed from FREE - so the comparison is exact.) */
    for (i = 0; i < PIC_RING; i++) {
        if (i != best && g_pic_state[i] == PIC_READY &&
            g_pic_seq[i] < best_seq &&
            __sync_bool_compare_and_swap(&g_pic_state[i], PIC_READY, PIC_FREE)) {
            g_disp_skipped++;
        }
    }

    if (!__sync_bool_compare_and_swap(&g_pic_state[best], PIC_READY, PIC_DISPLAYING))
        return NULL; /* lost a race with the callback's bookkeeping - retry next loop */
    __sync_synchronize();
    g_disp_held = best;
    return g_picbufs[best];
}

void ps3vdec_display_release(void)
{
    int slot = g_disp_held;
    if (slot < 0) return;
    g_disp_held = -1;
    __sync_synchronize();
    g_pic_state[slot] = PIC_FREE;
}

void ps3vdec_get_stats(ps3vdec_stats_t *out)
{
    out->submitted = g_submitted;
    out->audone = cb_audone;
    out->picout = cb_picout;
    out->retrieved = g_retrieved;
    out->drops = g_drops;
    out->busy_retries = g_busy_retries;
    out->decode_errors = g_decode_errors;
    out->picitem_fail = g_picitem_fail;
    out->disp_dropped = g_disp_dropped;
    out->disp_skipped = g_disp_skipped;
    out->inflight = inflight_count();
    out->cmd_depth = g_attr.cmd_depth;
    out->pic_width = g_first_pic_w;
    out->pic_height = g_first_pic_h;
    out->pic_delay_avg_us = 0;
    out->pic_delay_max_us = 0;
    if (g_tb_hz && g_picdelay_n > 0) {
        out->pic_delay_avg_us = (uint32_t)(
            (g_picdelay_sum_ticks / g_picdelay_n) * 1000000ull / g_tb_hz);
        out->pic_delay_max_us = (uint32_t)(
            g_picdelay_max_ticks * 1000000ull / g_tb_hz);
    }
}
