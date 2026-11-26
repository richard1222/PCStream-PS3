/*
 * StreamPS3 client - cellVdec H.264 decoder backend.
 *
 * This is iteration 9's proven harness decoder core, restructured
 * as a reusable backend for the streaming client:
 *   - global bring-up: sysSpuInitialize(6, 1), then BOTH module
 *     loads (SYSMODULE_VDEC core + SYSMODULE_VDEC_H264) - GR33N's
 *     "THE HANG WAS HERE" lesson;
 *   - the callback closure is built with __get_opd32() - the raw
 *     64-bit function pointer reads as code address 0 to the PRX's
 *     32-bit descriptor reader and no callback is ever delivered
 *     (the nine-iteration root cause);
 *   - GR33N's config values (ppu prio 1000, stack 256 KB, spu prio
 *     200, 1 SPU) and a heap pool memalign(128, attr.mem_size);
 *   - pictures are consumed on the PRX callback thread exactly as
 *     iteration 9 did (GetPicItem + GetPicture into CPU ARGB32
 *     buffers). Session 6 replaced iteration 9's double buffer +
 *     frame_ready handshake with a state-claimed ring (see the
 *     display hand-off comment at the bottom of this header):
 *     the callback can never write a buffer the main thread is
 *     presenting from (audit M2).
 *
 * Streaming differences from the harness: access units arrive live
 * from moonlight-common-c and are pipelined through a ring of AU
 * buffers, up to cmd_depth-1 in flight. A ring slot stays allocated
 * to its AU until that AU's AUDONE arrives (AUDONEs complete in
 * submission order, so slots are released FIFO) - the GR33N lesson
 * that an AU buffer must outlive the decoder's read of it.
 *
 * Shutdown deliberately never calls vdecClose: iteration 2 hung
 * inside it on this console, and iteration 9 proved the orderly
 * path - vdecEndSequence + a bounded SEQDONE wait, then process
 * exit reclaims the pool. ps3vdec_stop() follows that path.
 */
#ifndef PS3VDEC_H
#define PS3VDEC_H

#include <stdint.h>

typedef struct {
    uint32_t submitted;     /* AUs accepted by vdecDecodeAu */
    uint32_t audone;        /* AUDONE callbacks seen */
    uint32_t picout;        /* PICOUT callbacks seen */
    uint32_t retrieved;     /* pictures copied out with vdecGetPicture */
    uint32_t drops;         /* decode units dropped before submission */
    uint32_t busy_retries;  /* vdecDecodeAu BUSY retries */
    uint32_t decode_errors; /* hard vdecDecodeAu errors + ERROR callbacks */
    uint32_t picitem_fail;  /* PICOUTs where GetPicItem found nothing */
    uint32_t disp_dropped;  /* pictures drained but never shown: no free
                             * display-ring buffer at PICOUT time */
    uint32_t disp_skipped;  /* published frames released unshown because
                             * a newer frame was displayed instead */
    uint32_t inflight;      /* submitted, AUDONE not yet seen */
    uint32_t cmd_depth;     /* QueryAttr command depth */
    uint32_t pic_width;     /* dimensions from the first picture item */
    uint32_t pic_height;
    /* Session 11: picture-output delay - each AU's submit
     * timebase rides in its userdata and is differenced when
     * its picture comes out (PICOUT). Works in both the
     * low-delay Ex mode and the classic mode, so a run's
     * numbers are directly comparable across modes. */
    uint32_t pic_delay_avg_us;
    uint32_t pic_delay_max_us;
} ps3vdec_stats_t;

/* One-time bring-up (SPU init, both module loads, QueryAttr).
 * Call once from main before any session. Returns 0 on success. */
int ps3vdec_global_init(void);

/* Open the decoder for one stream (called from moonlight's
 * DecoderRendererSetup). Returns 0 on success.
 * Session 11: DeepPlay's low-delay Ex open (vdecOpenEx with
 * an H.264 specific-info block: deblocking filter off, 4
 * decoded frame buffers, no-reorder output) is attempted
 * first; ANY failure falls back to the classic vdecOpen
 * below, byte-for-byte the proven path. The log states
 * which mode engaged ("vdec: low-delay Ex mode" or
 * "vdec: classic mode (fallback)"). */
int ps3vdec_open(int width, int height, int fps);
int ps3vdec_is_open(void);

/*
 * Submit one complete Annex B access unit (the concatenation of a
 * moonlight DECODE_UNIT's buffer entries). Blocks briefly while
 * all pipeline slots are busy. Returns 0 if the decoder accepted
 * the AU, -1 if it was dropped (caller should request an IDR).
 */
int ps3vdec_submit(const void *au, int len, uint64_t pts_us, int frame_number);

/* Orderly stop: EndSequence + bounded SEQDONE wait. Never calls
 * vdecClose (see header comment). Safe when not open. */
void ps3vdec_stop(void);

/*
 * Display hand-off for the main thread (session 6: race-free ring,
 * replacing the iteration-9 double buffer - audit M2).
 *
 * Pictures live in a ring of buffers, each with an atomic state:
 * FREE -> FILLING (vdec callback writing) -> READY (published) ->
 * DISPLAYING (main thread uploading/presenting) -> FREE. The
 * callback only ever writes a buffer it claimed FREE->FILLING, so
 * it can never touch the buffer the main thread is reading; if no
 * buffer is free it drains the picture into a scratch buffer
 * instead (the decoder never stalls) and counts it disp_dropped.
 *
 * ps3vdec_display_acquire() claims the NEWEST published frame
 * (older published frames are released unshown and counted
 * disp_skipped - latest frame wins, latency stays minimal) and
 * returns its ARGB32 pixels (stream width*height*4), or NULL when
 * no new frame is available. The caller owns the buffer until
 * ps3vdec_display_release(). At most one frame is acquired at a
 * time; the acquire/release pair is main-thread only.
 */
const void *ps3vdec_display_acquire(void);
void        ps3vdec_display_release(void);

void ps3vdec_get_stats(ps3vdec_stats_t *out);

#endif
