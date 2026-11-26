/*
 * StreamPS3 client - streaming session.
 *
 * The only translation unit that includes Limelight.h; it is
 * compiled with the session-1 flags (-DUSE_MBEDTLS, the PS3 compat
 * header force-included, moonlight include paths) so its view of
 * moonlight-common-c matches libstreamps3_proto.a exactly.
 *
 * Flow mirrors moonlight-embedded: gs-side HTTPS calls (serverinfo,
 * applist, launch/resume, cancel) happen in gamestream.c; the RTSP
 * handshake and all stream transport are moonlight-common-c's
 * LiStartConnection(), with this file providing the renderer and
 * listener callbacks. The video renderer is the cellVdec backend
 * in ps3vdec.c.
 *
 * SESSION 4 - two structural corrections over session 3:
 *
 * 1. LiStartConnection() does NOT block until the stream ends.
 *    Session 3 assumed it did (the old session.h comment even said
 *    so); moonlight-common-c's Connection.c proves otherwise: it
 *    runs the stages, fires connectionStarted(), and returns 0.
 *    Session 3 therefore fell straight into teardown and sent
 *    /cancel ~100 ms after establishment, killing a healthy
 *    session (run 2: 18 frames decoded during the cancel race,
 *    then "stream ended"). Now, after LiStartConnection() returns
 *    0, the worker WAITS - polling the termination callback flag
 *    and the user stop flag - for as long as the stream lives,
 *    logging a health line every 5 s. Teardown begins only when
 *    the stream actually ends or the user quits.
 *
 * 2. Teardown cannot wedge the console (Rich was frozen on three
 *    times by this app family). All teardown lives on this worker
 *    thread; the main thread's session_request_stop() only sets a
 *    flag (plus LiInterruptConnection(), a single flag store
 *    inside the library). Every teardown step is preceded by a
 *    log line naming it, and the one unbounded call -
 *    LiStopConnection(), which synchronously joins every
 *    moonlight thread - runs on a scratch thread under a hard
 *    6 s poll bound; if it overruns it is ABANDONED and teardown
 *    continues (process exit reclaims the library state). The
 *    decoder stop is claimed atomically so two callers can never
 *    run it concurrently, and /cancel keeps its 15 s curl bound.
 *
 * SESSION 5 - controller input + the app's public name
 * (PCStream-PS3; the title ID stays STRM00003):
 *
 * 3. Input is live. A dedicated input thread (below) polls the
 *    DualShock 3 on port 0 while the stream is up and forwards
 *    it as Limelight gamepad 0 via LiSendMultiControllerEvent()
 *    - send on change plus a 1 s keepalive. The library's send
 *    path is a bounded queue offer (InputStream.c), never a
 *    blocking wait. The thread is started by the worker after
 *    establishment and stopped as teardown step 1 under a 1 s
 *    poll bound; it also exits on its own the moment any session
 *    flag clears, so it cannot wedge the exit path. CIRCLE is
 *    the game's B button now: the input thread watches for the
 *    START+SELECT+L1+R1 quit combo and reports it through
 *    g_ses_user_quit + session_request_stop(); the PS button
 *    still quits through sysutil, as before.
 *
 * SESSION 6 - audio + audit fixes:
 *
 * 4. Audio is live: the audio renderer below decodes Opus
 *    (libopus 1.5.2 fixed-point from session 1) into a bounded
 *    lock-free jitter ring. Neither side can block; overflow
 *    drops the new frame, underrun pads silence, and every
 *    failure degrades to discard-and-count - aud_init never
 *    returns non-zero, so audio can never take the video
 *    session down with it. Session 6 drained the ring through
 *    SDL's audio callback; session 7 drains it through a
 *    dedicated libaudio output thread instead (see the audio
 *    section) - SDL's callback never fired once on hardware.
 *
 * 5. Audit H1: session_request_stop() sets the flag and calls
 *    LiInterruptConnection() BEFORE logging - the old order put
 *    a mutex-taking log call between the user's quit and the
 *    interrupt. The input thread's quit combo follows the same
 *    flags-first discipline.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#include <sys/thread.h> /* sysThreadCreate / sysThreadExit */
#include <io/pad.h>     /* ioPadGetData / ioPadSetPressMode - input thread */
#include <SDL.h>        /* SDL_Delay / SDL_GetTicks (timer was inited by main) */

#include "Limelight.h"

#include <opus.h>             /* session 6: audio decode (libopus 1.5.2) */
#include <opus_multistream.h>

#include <audio/audio.h>      /* session 7: libaudio port output */
#include <sys/event_queue.h>  /* session 7: port notify queue */

#include "applog.h"
#include "gamestream.h"
#include "ps3vdec.h"
#include "rsxpresent.h" /* session 9: rsxpresent_set_mouse_tag() */
#include "session.h"
#include "settings.h" /* v1.10: fps/bitrate come from settings.txt */

#define HOST_IP   "192.168.1.240"
#define HTTP_PORT 47989

#define STREAM_W   1280
#define STREAM_H   720
/* v1.10 (session 13): the old STREAM_FPS / STREAM_BITRATE_KBPS
 * constants are gone - fps and bitrate are user settings now
 * (settings.txt, chosen in main.c's pre-connect menu):
 * g_settings.fps and g_settings.bitrate_kbps. Resolution
 * stays fixed at 720p: the presenter's video texture and the
 * decoder frame pitch are sized for exactly that. */

#define APP_TITLE "Desktop"

/* Hard bound for the LiStopConnection scratch thread. */
#define STOP_BOUND_MS 6000

/* ------------------------------------------------------------------ */
/* shared session state                                                */
/* ------------------------------------------------------------------ */
volatile int g_ses_phase = SES_IDLE;
volatile int g_ses_done = 0;
volatile int g_ses_streaming = 0;
char g_ses_result[256] = "";

static volatile int g_in_connection = 0;
static volatile int g_stop_requested = 0;
static volatile int g_terminated = 0;      /* cl_terminated() fired */
static volatile int g_terminated_err = 0;

/* Session 8: RTT sampling. LiGetEstimatedRttInfo() is called
 * ONLY on the worker thread (in the stream-wait health loop
 * below), which stores the result into these plain atomics.
 * session_rtt() - called from main's stats print - just reads
 * them. Session 7's terminal event followed a stats print in
 * which main and the worker both called the getter
 * immediately before logging; no moonlight getter gates
 * logging or the display loop any more. */
static volatile uint32_t g_rtt_ms = 0;
static volatile uint32_t g_rtt_var_ms = 0;
static int g_https_port = 47984;

/* Kept at file scope so the strings SERVER_INFORMATION points at
 * outlive LiStartConnection(). */
static gs_serverinfo_t g_info;
static char g_address[] = HOST_IP;
static char g_rtsp_url[512];

static void fail(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    snprintf(g_ses_result, sizeof(buf), "%s", buf);
    app_statusf("FAILED: %s", buf);
    g_ses_phase = SES_FAILED;
}

/* ------------------------------------------------------------------ */
/* audio renderer: Opus decode -> jitter ring -> libaudio port         */
/* (decode + ring from session 6; output stage replaced in session 7)  */
/* ------------------------------------------------------------------ */
/* Path: moonlight's audio thread hands us one Opus packet per
 * decodeAndPlaySample() call (a NULL/0 call is the library's
 * packet-loss placeholder). We decode with libopus 1.5.2
 * fixed-point (session 1's build, multistream API so the
 * negotiated mapping is honored) into 48 kHz stereo s16 PCM and
 * push it into a bounded single-producer/single-consumer byte
 * ring; a dedicated output thread drains the ring into a
 * libaudio port (8 blocks x 256 samples/channel of float32),
 * silence-padding on underrun.
 *
 * Session 7 replaced session 6's SDL output stage because the
 * hardware run indicted it exactly: precisely 68 packets were
 * decoded and queued - 68 x 960 B = 65,280 B, the ring's exact
 * capacity - and then never another, while received/discarded
 * climbed in lockstep and underruns stayed 0. The ring filled
 * completely and never drained: SDL's audio callback never
 * fired once. libaudio is the substrate SDL itself sits on
 * (its backend calls the same audioInit/audioPortOpen family),
 * so this build drives it directly, with our own thread, our
 * own event queue, and per-stage accounting that names any
 * future stall: decode calls (pre-push) vs frames queued vs
 * ring occupancy vs port blocks written.
 *
 * Anti-freeze rules, same contract as the rest of the app:
 *  - neither side of the ring ever blocks: the producer drops
 *    the incoming frame when the ring lacks room (counted as
 *    discarded), the consumer silence-pads when the ring is
 *    short (counted as an underrun). No locks anywhere -
 *    monotonic head/tail counters + barriers, one writer per
 *    counter.
 *  - the output thread never logs (the vdec callback
 *    discipline); it touches only the ring, the port blocks,
 *    and its counters.
 *  - the output thread's only blocking call is
 *    sysEventQueueReceive with a 20 ms timeout, so the stop
 *    flag is always honored within ~25 ms; aud_stop still
 *    bounds its wait for the thread at 1 s and, if that ever
 *    overran, would abandon the port teardown (logged) rather
 *    than wedge the exit path.
 *  - every failure mode degrades to "discard and count", never
 *    to a failed init: moonlight fails the whole connection if
 *    the audio init callback returns non-zero, so aud_init
 *    returns 0 even when the decoder or the port could not be
 *    created - video must never die because audio did.
 * Counters stay honest: received != decoded != discarded. */
#define AUD_RING_BYTES   65536 /* ~341 ms of 48 kHz stereo s16 */
#define AUD_RING_MASK    (AUD_RING_BYTES - 1)
#define AUD_MAX_FRAME_SAMPLES 5760 /* 120 ms @ 48 kHz - Opus maximum */
#define AUD_MAX_CHANNELS 8

static volatile uint32_t g_audio_packets = 0;   /* packets received */
static volatile uint32_t g_audio_bytes = 0;     /* Opus bytes received */
static volatile uint32_t g_audio_dec_calls = 0; /* opus decodes OK, pre-push (s7) */
static volatile uint32_t g_audio_decoded = 0;   /* decoded + queued (incl. PLC) */
static volatile uint32_t g_audio_discarded = 0; /* received but not played */
static volatile uint32_t g_audio_plc = 0;       /* loss-concealed frames */
static volatile uint32_t g_audio_underruns = 0; /* output blocks silence-padded */
static volatile uint32_t g_audio_port_blocks = 0; /* port blocks written (s7) */

static OpusMSDecoder *g_aud_dec = NULL;
static int g_aud_channels = 0;
static int g_aud_rate = 0;
static volatile int g_aud_accepting = 0;
static int g_aud_first_queued = 0;

/* libaudio output state (session 7). The library itself is
 * initialized once per process; the port, its notify queue,
 * and the output thread are per-stream (aud_start/aud_stop). */
static int g_aud_lib_init = 0;
static uint32_t g_aud_port = 0;
static int g_aud_port_open = 0;
static audioPortConfig g_aud_cfg;
static sys_event_queue_t g_aud_queue;
static sys_ipc_key_t g_aud_queue_key = 0;
static int g_aud_queue_ok = 0;
static int g_aud_port_started = 0;
static sys_ppu_thread_t g_aud_thread;
static volatile int g_aud_thread_run = 0;
static volatile int g_aud_thread_done = 1; /* no thread yet = done */
static int g_aud_thread_started = 0;

static uint8_t g_aud_ring[AUD_RING_BYTES];
static volatile uint32_t g_aud_head = 0; /* producer: total bytes written */
static volatile uint32_t g_aud_tail = 0; /* consumer: total bytes read */

/* Decode scratch - only the moonlight audio thread touches it. */
static opus_int16 g_aud_pcm[AUD_MAX_FRAME_SAMPLES * AUD_MAX_CHANNELS];
static opus_int16 g_aud_stereo[AUD_MAX_FRAME_SAMPLES * 2];

/* Pop up to `want` bytes from the ring into `dst`; returns the
 * byte count actually popped. Consumer side only (the output
 * thread) - the exact mirror of aud_ring_push. */
static uint32_t aud_ring_pop(uint8_t *dst, uint32_t want)
{
    uint32_t head, tail, avail, n, off, first;
    __sync_synchronize();
    head = g_aud_head;
    tail = g_aud_tail;
    avail = head - tail;
    n = avail < want ? avail : want;
    if (n > 0) {
        off = tail & AUD_RING_MASK;
        first = AUD_RING_BYTES - off;
        if (first > n) first = n;
        memcpy(dst, g_aud_ring + off, first);
        if (n > first) memcpy(dst + first, g_aud_ring, n - first);
        __sync_synchronize();
        g_aud_tail = tail + n;
    }
    return n;
}

/* One libaudio block: AUDIO_BLOCK_SAMPLES samples per channel
 * of float32, channels interleaved. Filled from the ring
 * (s16 -> float); a short ring leaves the rest silent and
 * counts one underrun for the block. Output thread only. */
#define AUD_BLOCK_FRAMES AUDIO_BLOCK_SAMPLES /* 256 */
static void aud_fill_block(float *dst)
{
    opus_int16 staging[AUD_BLOCK_FRAMES * 2];
    uint32_t want = (uint32_t)sizeof(staging);
    uint32_t got;
    int i;

    memset(staging, 0, sizeof(staging));
    got = aud_ring_pop((uint8_t *)staging, want);
    if (got < want && g_aud_first_queued) g_audio_underruns++;
    for (i = 0; i < AUD_BLOCK_FRAMES * 2; i++)
        dst[i] = (float)staging[i] * (1.0f / 32768.0f);
    g_audio_port_blocks++;
}

/* libaudio output thread (session 7). The port's notify queue
 * posts an event as the hardware consumes blocks; on each
 * event we refill exactly the blocks the hardware has finished
 * with, in order, never overwriting one it has not played yet
 * (a write cursor chasing the port's readIndex). The only
 * blocking call is the queue receive with a 20 ms timeout, so
 * the stop flag lands within ~25 ms. No logging, no locks -
 * the ring, the port blocks, and counters only. */
static void aud_output_thread(void *arg)
{
    float *blocks;
    uint32_t num_blocks, write_idx;
    (void)arg;

    blocks = (float *)(uintptr_t)g_aud_cfg.audioDataStart;
    num_blocks = (uint32_t)g_aud_cfg.numBlocks;
    if (!blocks || num_blocks < 2) { g_aud_thread_done = 1; return; }

    /* NOTE: audioPortConfig.readIndex is an ADDRESS, not the
     * index itself - it points at a u64 in the audio system's
     * memory holding the block currently being read (both SDK
     * audio samples dereference it exactly this way). */
    /* Prime every block except the one the hardware is reading
     * right now, then chase the read index from there. */
    write_idx = (uint32_t)(*(u64 *)(uintptr_t)g_aud_cfg.readIndex);
    {
        uint32_t i;
        for (i = 0; i < num_blocks; i++)
            if (i != write_idx)
                aud_fill_block(blocks + (size_t)i * AUD_BLOCK_FRAMES * 2);
    }

    while (g_aud_thread_run) {
        sys_event_t event;
        app_heartbeat(HB_AUDIO);
        uint32_t ri, guard;
        if (sysEventQueueReceive(g_aud_queue, &event, 20000) != 0)
            continue; /* timeout (or transient error): re-check the flag */
        ri = (uint32_t)(*(u64 *)(uintptr_t)g_aud_cfg.readIndex);
        guard = 0;
        while (write_idx != ri && guard < num_blocks) {
            aud_fill_block(blocks + (size_t)write_idx * AUD_BLOCK_FRAMES * 2);
            write_idx = (write_idx + 1) % num_blocks;
            guard++;
        }
        if (write_idx != ri) write_idx = ri; /* lapped: resync to hardware */
    }
    g_aud_thread_done = 1;
}

/* Push one decoded stereo frame into the ring. Returns 1 when
 * queued, 0 when dropped for lack of room. Producer side only. */
static int aud_ring_push(const uint8_t *pcm, uint32_t bytes)
{
    uint32_t head = g_aud_head;
    uint32_t tail = g_aud_tail;
    uint32_t off, first;
    __sync_synchronize();
    if (bytes > AUD_RING_BYTES - (head - tail)) return 0;
    off = head & AUD_RING_MASK;
    first = AUD_RING_BYTES - off;
    if (first > bytes) first = bytes;
    memcpy(g_aud_ring + off, pcm, first);
    if (bytes > first) memcpy(g_aud_ring, pcm + first, bytes - first);
    __sync_synchronize();
    g_aud_head = head + bytes;
    return 1;
}

static int aud_init(int audioConfiguration, const POPUS_MULTISTREAM_CONFIGURATION opusConfig,
                    void *context, int arFlags)
{
    int err = OPUS_OK;
    (void)audioConfiguration; (void)context; (void)arFlags;

    g_audio_packets = g_audio_bytes = 0;
    g_audio_dec_calls = 0;
    g_audio_decoded = g_audio_discarded = g_audio_plc = g_audio_underruns = 0;
    g_audio_port_blocks = 0;
    g_aud_first_queued = 0;
    g_aud_channels = 0;
    g_aud_rate = 0;

    if (!opusConfig) {
        app_log("audio: renderer init - no Opus config from the library; "
                "audio will be counted and discarded");
        return 0;
    }
    app_logf("audio: renderer init (opus %d Hz, %d channels, %d streams/%d coupled, "
             "%d samples/frame)",
             opusConfig->sampleRate, opusConfig->channelCount,
             opusConfig->streams, opusConfig->coupledStreams,
             opusConfig->samplesPerFrame);

    if (opusConfig->sampleRate != 48000 || opusConfig->channelCount < 1 ||
        opusConfig->channelCount > AUD_MAX_CHANNELS) {
        app_logf("audio: unsupported Opus config (rate=%d channels=%d) - "
                 "audio will be counted and discarded",
                 opusConfig->sampleRate, opusConfig->channelCount);
        return 0;
    }

    g_aud_dec = opus_multistream_decoder_create(opusConfig->sampleRate,
                                                opusConfig->channelCount,
                                                opusConfig->streams,
                                                opusConfig->coupledStreams,
                                                opusConfig->mapping,
                                                &err);
    if (!g_aud_dec || err != OPUS_OK) {
        app_logf("audio: opus_multistream_decoder_create failed (err=%d) - "
                 "audio will be counted and discarded", err);
        g_aud_dec = NULL;
        return 0;
    }
    g_aud_channels = opusConfig->channelCount;
    g_aud_rate = opusConfig->sampleRate;
    app_log("audio: Opus decoder created (libopus fixed-point, multistream)");
    return 0;
}

static void aud_stop(void); /* defined below; aud_start's failure paths use it */

static void aud_start(void)
{
    audioPortParam params;
    int rc;

    g_aud_head = 0;
    g_aud_tail = 0;
    __sync_synchronize();

    if (!g_aud_dec) {
        app_log("audio: stream started (no decoder - discarding)");
        g_aud_accepting = 1;
        return;
    }

    /* libaudio output (session 7): library once per process,
     * then port + notify queue + output thread per stream.
     * Every failure degrades to decode-and-discard, logged -
     * the stream itself never fails over audio. */
    if (!g_aud_lib_init) {
        rc = audioInit();
        if (rc != 0) {
            app_logf("audio: audioInit failed (rc=%d) - audio will be "
                     "decoded, counted, and discarded", rc);
            g_aud_accepting = 1;
            return;
        }
        g_aud_lib_init = 1;
    }

    memset(&params, 0, sizeof(params));
    params.numChannels = AUDIO_PORT_2CH;
    params.numBlocks = AUDIO_BLOCK_8;
    params.attrib = AUDIO_PORT_INITLEVEL; /* SDK audiosync sample's setup */
    params.level = 1.0f;
    rc = audioPortOpen(&params, &g_aud_port);
    if (rc != 0) {
        app_logf("audio: audioPortOpen failed (rc=%d) - audio will be "
                 "decoded, counted, and discarded", rc);
        g_aud_accepting = 1;
        return;
    }
    g_aud_port_open = 1;

    rc = audioGetPortConfig(g_aud_port, &g_aud_cfg);
    if (rc != 0 || g_aud_cfg.audioDataStart == 0 || g_aud_cfg.numBlocks < 2) {
        app_logf("audio: audioGetPortConfig failed (rc=%d) - closing port, "
                 "audio will be decoded, counted, and discarded", rc);
        aud_stop();
        g_aud_accepting = 1;
        return;
    }

    rc = audioCreateNotifyEventQueue(&g_aud_queue, &g_aud_queue_key);
    if (rc != 0) {
        app_logf("audio: audioCreateNotifyEventQueue failed (rc=%d) - "
                 "closing port, audio discarded", rc);
        aud_stop();
        g_aud_accepting = 1;
        return;
    }
    g_aud_queue_ok = 1;
    rc = audioSetNotifyEventQueue(g_aud_queue_key);
    if (rc != 0) {
        app_logf("audio: audioSetNotifyEventQueue failed (rc=%d) - "
                 "closing port, audio discarded", rc);
        aud_stop();
        g_aud_accepting = 1;
        return;
    }
    sysEventQueueDrain(g_aud_queue);

    g_aud_thread_run = 1;
    g_aud_thread_done = 0;
    __sync_synchronize();
    rc = sysThreadCreate(&g_aud_thread, aud_output_thread, NULL,
                         950, 64 * 1024, 0, "stream-audio-out");
    if (rc != 0) {
        app_logf("audio: output thread create failed (rc=%d) - "
                 "closing port, audio discarded", rc);
        g_aud_thread_run = 0;
        g_aud_thread_done = 1;
        aud_stop();
        g_aud_accepting = 1;
        return;
    }
    g_aud_thread_started = 1;

    rc = audioPortStart(g_aud_port);
    if (rc != 0) {
        app_logf("audio: audioPortStart failed (rc=%d) - audio will be "
                 "decoded, counted, and discarded", rc);
        aud_stop();
        g_aud_accepting = 1;
        return;
    }
    g_aud_port_started = 1;

    app_logf("audio: libaudio port %u live (%u blocks x %d samples, "
             "48 kHz stereo float) - playback via output thread",
             g_aud_port, (unsigned)g_aud_cfg.numBlocks, AUD_BLOCK_FRAMES);
    g_aud_accepting = 1;
    __sync_synchronize();
    app_log("audio: stream started (Opus decode -> jitter ring -> libaudio)");
}

static void aud_stop(void)
{
    int abandoned = 0;

    g_aud_accepting = 0;
    __sync_synchronize();

    /* Output thread first: it is the port's only writer. Its
     * blocking call has a 20 ms timeout, so the flag lands
     * almost immediately; the 1 s bound is the freeze-rule net.
     * If it ever overran, the port teardown below would race a
     * live writer - so on overrun we abandon the teardown
     * (logged) and leave the port to die with the process. */
    if (g_aud_thread_started) {
        int waited_ms = 0;
        app_log("audio: stopping output thread");
        g_aud_thread_run = 0;
        __sync_synchronize();
        while (!g_aud_thread_done && waited_ms < 1000) {
            SDL_Delay(5);
            waited_ms += 5;
        }
        if (g_aud_thread_done) {
            app_logf("audio: output thread exited (%d ms)", waited_ms);
            g_aud_thread_started = 0;
        } else {
            app_log("audio: WARNING - output thread did not exit within "
                    "1 s; abandoning port teardown (freeze-rule discipline)");
            abandoned = 1;
        }
    }

    if (!abandoned) {
        if (g_aud_port_started) {
            audioPortStop(g_aud_port);
            g_aud_port_started = 0;
        }
        if (g_aud_queue_ok) {
            audioRemoveNotifyEventQueue(g_aud_queue_key);
            sysEventQueueDestroy(g_aud_queue, 0);
            g_aud_queue_ok = 0;
        }
        if (g_aud_port_open) {
            audioPortClose(g_aud_port);
            g_aud_port_open = 0;
        }
    }
    app_log("audio: stream stopped");
}

static void aud_cleanup(void)
{
    /* aud_stop (via the renderer's stop callback) has normally
     * closed the port already; this is the decoder's turn. */
    if (g_aud_port_open || g_aud_queue_ok || g_aud_thread_started)
        aud_stop();
    if (g_aud_dec) {
        opus_multistream_decoder_destroy(g_aud_dec);
        g_aud_dec = NULL;
    }
    app_logf("audio: cleanup (received %u pkts/%u B, decode calls %u, "
             "decoded+queued %u (%u loss-concealed), discarded %u, "
             "underruns %u, port blocks %u)",
             g_audio_packets, g_audio_bytes, g_audio_dec_calls,
             g_audio_decoded, g_audio_plc, g_audio_discarded,
             g_audio_underruns, g_audio_port_blocks);
}

static void aud_decode(char *sampleData, int sampleLength)
{
    int fs, i;
    uint32_t bytes;
    const uint8_t *pcm_bytes;

    g_audio_packets++;
    if (sampleLength > 0) g_audio_bytes += (uint32_t)sampleLength;

    if (!g_aud_accepting || !g_aud_dec) {
        g_audio_discarded++;
        return;
    }

    if (sampleData == NULL || sampleLength <= 0) {
        /* The library's loss placeholder: conceal with one PLC
         * frame instead of leaving a hole in the ring. */
        fs = opus_multistream_decode(g_aud_dec, NULL, 0, g_aud_pcm,
                                     AUD_MAX_FRAME_SAMPLES, 0);
        if (fs < 0) { g_audio_discarded++; return; }
        g_audio_plc++;
    } else {
        fs = opus_multistream_decode(g_aud_dec,
                                     (const unsigned char *)sampleData,
                                     sampleLength, g_aud_pcm,
                                     AUD_MAX_FRAME_SAMPLES, 0);
        if (fs < 0) {
            g_audio_discarded++;
            if (g_audio_discarded <= 5)
                app_logf("audio: opus decode error %d (packet %u) - discarded", fs,
                         g_audio_packets);
            return;
        }
    }

    /* Session 7 accounting: the decode itself succeeded
     * (PLC included). Counted here, before the ring push, so a
     * stall separates cleanly: dec_calls advancing while
     * decoded stalls = ring full; both stalled = decode died. */
    g_audio_dec_calls++;

    /* Queue as 48 kHz stereo s16. The negotiated config is
     * stereo; for any other mapping, fold down to L/R (channel
     * 0/1 of each frame; mono duplicates) so the output device
     * contract holds. */
    if (g_aud_channels == 2) {
        pcm_bytes = (const uint8_t *)g_aud_pcm;
    } else if (g_aud_channels == 1) {
        for (i = 0; i < fs; i++)
            g_aud_stereo[2 * i] = g_aud_stereo[2 * i + 1] = g_aud_pcm[i];
        pcm_bytes = (const uint8_t *)g_aud_stereo;
    } else {
        for (i = 0; i < fs; i++) {
            g_aud_stereo[2 * i]     = g_aud_pcm[i * g_aud_channels];
            g_aud_stereo[2 * i + 1] = g_aud_pcm[i * g_aud_channels + 1];
        }
        pcm_bytes = (const uint8_t *)g_aud_stereo;
    }
    bytes = (uint32_t)fs * 2 * sizeof(opus_int16);

    if (!aud_ring_push(pcm_bytes, bytes)) {
        /* Ring full: drop the NEW frame (never block, never
         * overwrite what the consumer is reading). */
        g_audio_discarded++;
        return;
    }
    g_audio_decoded++;
    if (!g_aud_first_queued) {
        g_aud_first_queued = 1;
        app_logf("audio: first packet decoded+queued (%d samples/channel, "
                 "%u bytes PCM)", fs, bytes);
    }
}

uint32_t session_audio_packets(void)   { return g_audio_packets; }
uint32_t session_audio_bytes(void)     { return g_audio_bytes; }
uint32_t session_audio_dec_calls(void) { return g_audio_dec_calls; }
uint32_t session_audio_decoded(void)   { return g_audio_decoded; }
uint32_t session_audio_discarded(void) { return g_audio_discarded; }
uint32_t session_audio_underruns(void) { return g_audio_underruns; }
uint32_t session_audio_ring_bytes(void)
{
    __sync_synchronize();
    return g_aud_head - g_aud_tail;
}
uint32_t session_audio_port_blocks(void) { return g_audio_port_blocks; }

/* ------------------------------------------------------------------ */
/* video renderer: cellVdec backend                                    */
/* ------------------------------------------------------------------ */
/* Concatenation scratch for one decode unit. submitDecodeUnit is
 * called from a single moonlight thread at a time, so a static
 * buffer is safe. Sized to the vdec backend's AU slot size. */
#define DU_SCRATCH_SIZE (1024 * 1024) /* session 14: 1 MB - a 1080p IDR at high bitrate exceeds the old 512 KB scratch (matches AU_SLOT_SIZE) */
static uint8_t g_du_scratch[DU_SCRATCH_SIZE];
static uint32_t g_du_oversize = 0;

static int vid_setup(int videoFormat, int width, int height, int redrawRate,
                     void *context, int drFlags)
{
    (void)context; (void)drFlags;
    app_logf("video: setup format=0x%x %dx%d @%d", videoFormat, width, height, redrawRate);
    if (videoFormat != VIDEO_FORMAT_H264) {
        app_log("video: negotiated format is not H.264 - cannot decode");
        return -1;
    }
    return ps3vdec_open(width, height, redrawRate);
}

static void vid_start(void)
{
    app_status("Streaming - PS button, or START+SELECT+L1+R1, to stop");
    app_log("video: stream started");
}

static void vid_stop(void) { app_log("video: stream stopping"); }

static void vid_cleanup(void)
{
    app_log("video: cleanup - stopping decoder");
    ps3vdec_stop();
}

static int vid_submit(PDECODE_UNIT du)
{
    if (du->fullLength > DU_SCRATCH_SIZE) {
        g_du_oversize++;
        if (g_du_oversize <= 5)
            app_logf("video: decode unit frame %d is %d bytes, over the %d-byte AU slot - dropped, IDR requested",
                     du->frameNumber, du->fullLength, DU_SCRATCH_SIZE);
        return DR_NEED_IDR;
    }
    int off = 0;
    PLENTRY e;
    for (e = du->bufferList; e != NULL; e = e->next) {
        memcpy(g_du_scratch + off, e->data, (size_t)e->length);
        off += e->length;
    }
    int rc = ps3vdec_submit(g_du_scratch, off, du->presentationTimeUs, du->frameNumber);
    return rc == 0 ? DR_OK : DR_NEED_IDR;
}

/* ------------------------------------------------------------------ */
/* connection listener                                                 */
/* ------------------------------------------------------------------ */
static void cl_stage_starting(int stage)
{
    app_statusf("Connecting: %s...", LiGetStageName(stage));
    app_logf("conn: stage starting: %s (%d)", LiGetStageName(stage), stage);
}

static void cl_stage_complete(int stage)
{
    app_logf("conn: stage complete: %s (%d)", LiGetStageName(stage), stage);
}

static void cl_stage_failed(int stage, int errorCode)
{
    app_logf("conn: stage FAILED: %s (%d) error=%d", LiGetStageName(stage), stage, errorCode);
    snprintf(g_ses_result, sizeof(g_ses_result), "connection failed at stage %s (error %d)",
             LiGetStageName(stage), errorCode);
}

static void cl_started(void)
{
    g_ses_streaming = 1;
    g_ses_phase = SES_STREAMING;
    app_log("conn: connection established - streaming");
}

static void cl_terminated(int errorCode)
{
    /* Runs on a moonlight thread. Only flags + logging here: the
     * worker's wait loop owns what happens next. */
    g_terminated_err = errorCode;
    __sync_synchronize();
    g_terminated = 1;
    app_logf("conn: connection terminated by host/network, error=%d", errorCode);
    if (errorCode != 0 && g_ses_result[0] == 0)
        snprintf(g_ses_result, sizeof(g_ses_result),
                 "connection terminated (error %d)", errorCode);
}

static void cl_log_message(const char *format, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, format);
    vsnprintf(buf, sizeof(buf), format, ap);
    va_end(ap);
    /* moonlight's messages often carry their own trailing newline */
    size_t n = strlen(buf);
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
    if (n > 0) app_logf("ml: %s", buf);
}

static void cl_status_update(int connectionStatus)
{
    app_logf("conn: status update: %s", connectionStatus == CONN_STATUS_POOR ? "POOR" : "OK");
}

/* ------------------------------------------------------------------ */
/* bounded LiStopConnection                                            */
/* ------------------------------------------------------------------ */
/* LiStopConnection() synchronously stops and joins every moonlight
 * stream thread and runs the control stream's ENet disconnect;
 * against a peer that is already gone those waits are unbounded
 * (run 2's log shows the control thread hitting its disconnect
 * timeout in exactly that state). It therefore runs on a scratch
 * thread and is only waited on with a hard poll bound. If the
 * bound expires the thread is abandoned - the process is on its
 * way out and exit reclaims everything. */
static volatile int g_stop_done = 0;

static void stop_thread_main(void *arg)
{
    (void)arg;
    LiStopConnection();
    __sync_synchronize();
    g_stop_done = 1;
    sysThreadExit(0);
}

static void bounded_stop_connection(void)
{
    sys_ppu_thread_t tid;
    int waited;

    g_stop_done = 0;
    if (sysThreadCreate(&tid, stop_thread_main, NULL, 1000, 512 * 1024, 1,
                        (char *)"stream-stop") != 0) {
        app_log("teardown: could not create the LiStopConnection thread - "
                "skipping it (process exit will reclaim the library state)");
        return;
    }
    for (waited = 0; waited < STOP_BOUND_MS && !g_stop_done; waited += 25)
        SDL_Delay(25);
    if (g_stop_done)
        app_logf("teardown: LiStopConnection finished in ~%d ms", waited);
    else
        app_logf("teardown: LiStopConnection exceeded the %d ms bound - "
                 "ABANDONING it and continuing (process exit will reclaim "
                 "the library state)", STOP_BOUND_MS);
}

/* ------------------------------------------------------------------ */
/* controller input: DualShock 3 (port 0) -> Limelight gamepad 0       */
/* ------------------------------------------------------------------ */
/* Runs on its own thread, started by the worker once the stream
 * is established. Polls ioPad every INPUT_POLL_MS and forwards
 * the mapped state with LiSendMultiControllerEvent() whenever it
 * changes, plus a keepalive resend every INPUT_KEEPALIVE_MS so
 * the host's virtual pad never looks idle.
 *
 * Anti-freeze rules (session 4's contract, extended):
 *  - the only library calls are the controller sends, which are
 *    bounded queue offers inside moonlight-common-c
 *    (InputStream.c) - they cannot block on the network;
 *  - the loop exits on flags alone (run flag, streaming flag,
 *    termination, stop request) within one poll interval;
 *  - teardown stops it as step 1 under a 1 s poll bound and then
 *    ABANDONS it if it ever overran - it holds no lock the
 *    teardown path needs, so even abandoned it can only fade
 *    out on its own flags, and process exit reclaims it;
 *  - on the way out it sends one neutral state, so a button held
 *    at quit time cannot stick down on the host.
 *
 * Session 9 adds mouse mode to this thread (R3 toggles; see
 * the mouse-mode block below). Gamepad mode is byte-for-byte
 * the session-5 behaviour; mouse mode replaces the gamepad
 * sends with mouse/keyboard sends under the same contract.
 */
static volatile int g_input_run = 0;    /* worker sets: keep looping */
static volatile int g_input_exited = 0; /* input thread sets on exit */
volatile int g_ses_user_quit = 0;

#define INPUT_POLL_MS       8
#define INPUT_KEEPALIVE_MS  1000
#define INPUT_STOP_BOUND_MS 1000
#define STICK_DEADZONE      4200 /* of 32767 (~13%) - DS3 centres jitter */

/* DS3 raw axis (0..255, centre ~128) -> Limelight int16.
 * Horizontal maps directly (left -32768 .. right +32767).
 * Vertical is inverted: the DS3 reports up as 0, Limelight
 * wants up as positive. Axial deadzone around centre. */
static int16_t stick_axis(unsigned int raw, int invert)
{
    int v = ((int)raw - 128) << 8; /* -32768 .. +32512 */
    if (invert) v = -v;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    if (v > -STICK_DEADZONE && v < STICK_DEADZONE) v = 0;
    return (int16_t)v;
}

/* Analog trigger byte: the DS3's L2/R2 pressure value when
 * pressure mode is live; a full 255 when only the digital bit
 * is reporting (pressure mode off for this pad). */
static uint8_t trigger_value(unsigned int pressure, int digital)
{
    if (pressure > 255) pressure = 255;
    if (pressure == 0 && digital) return 255;
    return (uint8_t)pressure;
}

/* Every flag this build maps - also handed to the host in the
 * arrival event so it picks the right emulated pad. */
#define PAD_ALL_FLAGS (A_FLAG | B_FLAG | X_FLAG | Y_FLAG | \
                       UP_FLAG | DOWN_FLAG | LEFT_FLAG | RIGHT_FLAG | \
                       LB_FLAG | RB_FLAG | LS_CLK_FLAG | RS_CLK_FLAG | \
                       PLAY_FLAG | BACK_FLAG)

static void map_pad(const padData *p, int *flags, uint8_t *lt, uint8_t *rt,
                    int16_t *lsx, int16_t *lsy, int16_t *rsx, int16_t *rsy)
{
    int f = 0;
    if (p->BTN_CROSS)    f |= A_FLAG;
    if (p->BTN_CIRCLE)   f |= B_FLAG;
    if (p->BTN_SQUARE)   f |= X_FLAG;
    if (p->BTN_TRIANGLE) f |= Y_FLAG;
    if (p->BTN_L1) f |= LB_FLAG;
    if (p->BTN_R1) f |= RB_FLAG;
    if (p->BTN_L3) f |= LS_CLK_FLAG;
    if (p->BTN_R3) f |= RS_CLK_FLAG;
    if (p->BTN_START)  f |= PLAY_FLAG;
    if (p->BTN_SELECT) f |= BACK_FLAG;
    if (p->BTN_UP)    f |= UP_FLAG;
    if (p->BTN_DOWN)  f |= DOWN_FLAG;
    if (p->BTN_LEFT)  f |= LEFT_FLAG;
    if (p->BTN_RIGHT) f |= RIGHT_FLAG;
    *flags = f;
    *lt = trigger_value(p->PRE_L2, p->BTN_L2);
    *rt = trigger_value(p->PRE_R2, p->BTN_R2);
    *lsx = stick_axis(p->ANA_L_H, 0);
    *lsy = stick_axis(p->ANA_L_V, 1);
    *rsx = stick_axis(p->ANA_R_H, 0);
    *rsy = stick_axis(p->ANA_R_V, 1);
}

/* ------------------------------------------------------------------ */
/* session 9: mouse mode                                               */
/* ------------------------------------------------------------------ */
/* R3 toggles the input thread between gamepad events (the
 * session-5 behaviour, the default at stream start) and
 * Moonlight mouse events:
 *
 *   left stick  -> relative cursor motion (quadratic-ish
 *                  acceleration; full tilt crosses a large
 *                  desktop in about a second)
 *   CROSS       -> left mouse button
 *   CIRCLE      -> right mouse button
 *   SQUARE      -> middle mouse button
 *   L2 / R2     -> scroll down / up (repeats while held)
 *   D-pad       -> arrow keys (Win32 VK + MODIFIER_EXTENDED)
 *
 * The presenter shows a small MOUSE tag on the streamed
 * picture while the mode is on (rsxpresent_set_mouse_tag).
 * Mode entry sends one neutral gamepad state first, so no
 * gamepad button can stick on the host; mode exit releases
 * every held mouse button and arrow key before gamepad
 * events resume. The quit combo and the PS button work in
 * both modes - the combo is checked before the mode branch,
 * every poll.
 *
 * All of it obeys the input thread's existing contract: the
 * LiSend* calls are the same bounded queue offers as the
 * gamepad sends, state lives in input-thread-owned volatiles,
 * and the loop still exits on flags alone within one poll.
 */
static volatile int g_mouse_mode = 0;         /* input thread owns */
static volatile uint32_t g_mouse_events = 0;  /* every mouse call queued */
static int g_mouse_first_logged = 0;          /* input thread only */

uint32_t session_mouse_events(void) { return g_mouse_events; }
int session_mouse_mode(void)        { return g_mouse_mode; }

/* Session 12: pad diagnostics for the stats line (input
 * thread writes, main reads - plain volatiles, no locks).
 * In session 11 the R3 toggle never fired with the input
 * code byte-identical to session 9's working build and
 * zero toggle lines in the log: the log could not say
 * whether the pad path delivered anything at all. These
 * counters make one run answer that. */
static volatile int      g_pad_port_stat = -1;   /* latched port, -1 = none */
static volatile uint32_t g_pad_ok_pct_stat = 0;  /* % of polls with real data */
static volatile uint32_t g_r3_transitions_stat = 0;

int session_pad_port(void)            { return g_pad_port_stat; }
uint32_t session_pad_ok_pct(void)     { return g_pad_ok_pct_stat; }
uint32_t session_r3_transitions(void) { return g_r3_transitions_stat; }

#define MOUSE_DEADZONE  10  /* raw stick units (~of 128) per axis */
#define MOUSE_SCROLL_MS 90  /* scroll repeat cadence while held */

/* Win32 VK codes for the arrow keys (Limelight keyboard
 * events take VK codes; arrows are extended keys). */
#define KB_VK_LEFT  0x25
#define KB_VK_UP    0x26
#define KB_VK_RIGHT 0x27
#define KB_VK_DOWN  0x28

static void mouse_note_event(int rc, const char *what)
{
    g_mouse_events++;
    if (!g_mouse_first_logged) {
        g_mouse_first_logged = 1;
        app_logf("input: first mouse event sent (%s, rc=%d)", what, rc);
    }
}

/* Stick deflection (-1..+1) -> pixels per 8 ms poll. Mostly
 * quadratic: a whisper of tilt creeps at ~2 px/poll for fine
 * positioning, full tilt runs at 38 px/poll (~4750 px/s - a
 * 3840-wide desktop crossed in ~0.8 s). */
static float mouse_curve(float v)
{
    float a = v < 0.0f ? -v : v;
    return v * a * 36.0f + v * 2.0f;
}

/* Edge-detected mouse button: sends PRESS/RELEASE only when
 * the desired state differs from what the host was last told. */
static void mouse_button(int down_now, int *sent, int button, const char *what)
{
    if (down_now && !*sent) {
        int rc = LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, button);
        *sent = 1;
        mouse_note_event(rc, what);
    } else if (!down_now && *sent) {
        int rc = LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, button);
        *sent = 0;
        mouse_note_event(rc, what);
    }
}

/* Edge-detected keyboard key (same contract as mouse_button). */
static void mouse_key(int down_now, int *sent, short vk, const char *what)
{
    if (down_now && !*sent) {
        int rc = LiSendKeyboardEvent(vk, KEY_ACTION_DOWN, MODIFIER_EXTENDED);
        *sent = 1;
        mouse_note_event(rc, what);
    } else if (!down_now && *sent) {
        int rc = LiSendKeyboardEvent(vk, KEY_ACTION_UP, MODIFIER_EXTENDED);
        *sent = 0;
        mouse_note_event(rc, what);
    }
}

/* Session 12 diagnostics: pack a pad's digital buttons
 * into one word (own diagnostic layout, one bit per
 * button) so a single log line proves which buttons the
 * pad path actually delivers. */
static uint32_t pad_btn_word(const padData *p)
{
    uint32_t w = 0;
    if (p->BTN_CROSS)    w |= 0x0001;
    if (p->BTN_CIRCLE)   w |= 0x0002;
    if (p->BTN_SQUARE)   w |= 0x0004;
    if (p->BTN_TRIANGLE) w |= 0x0008;
    if (p->BTN_L1)       w |= 0x0010;
    if (p->BTN_R1)       w |= 0x0020;
    if (p->BTN_L3)       w |= 0x0040;
    if (p->BTN_R3)       w |= 0x0080;
    if (p->BTN_START)    w |= 0x0100;
    if (p->BTN_SELECT)   w |= 0x0200;
    if (p->BTN_UP)       w |= 0x0400;
    if (p->BTN_DOWN)     w |= 0x0800;
    if (p->BTN_LEFT)     w |= 0x1000;
    if (p->BTN_RIGHT)    w |= 0x2000;
    if (p->BTN_L2)       w |= 0x4000;
    if (p->BTN_R2)       w |= 0x8000;
    return w;
}

static void input_thread_main(void *arg)
{
    padData pad;
    int announced = 0;
    int have_last = 0;
    int last_flags = 0;
    uint8_t last_lt = 0, last_rt = 0;
    int16_t last_lsx = 0, last_lsy = 0, last_rsx = 0, last_rsy = 0;
    uint32_t last_send = 0;
    /* Session 9: mouse-mode state (this thread only). */
    int m_btn_l = 0, m_btn_r = 0, m_btn_m = 0;   /* host-side button state */
    /* Session 12: pad latch + diagnostics (this thread
     * only, except the g_pad_*_stat mirrors above). */
    int pad_port = -1;          /* latched ioPad port, -1 = none yet */
    uint32_t port_quiet_ms = 0; /* latched port reading len==0 this long */
    uint32_t poll_total = 0, poll_ok_count = 0;
    int prev_pad_ok = -1;
    int prev_raw_r3 = 0;
    uint32_t r3_transitions = 0;
    uint32_t toggle_count = 0;
    uint32_t diag_budget = 60;  /* caps transition/button log lines */
    uint32_t prev_btn_word = 0;
    int have_btn_word = 0;
    uint32_t last_btn_log = 0;
    uint32_t last_summary = 0;
    int m_key_up = 0, m_key_dn = 0, m_key_lf = 0, m_key_rt = 0;
    float m_acc_x = 0.0f, m_acc_y = 0.0f;       /* sub-pixel remainders */
    uint32_t m_last_scroll = 0;
    (void)arg;
    last_summary = SDL_GetTicks();

    /* Pressure mode makes PRE_L2/PRE_R2 report real analog
     * values; the trigger mapping falls back to the digital
     * bits if a pad does not provide them. */
    ioPadSetPressMode(0, PAD_PRESS_MODE_ON);
    app_log("input: thread live - pad latch scans ioPad ports 0-6 for "
            "the first live pad -> gamepad 0, send on change + 1 s "
            "keepalive; R3 toggles mouse mode (session 12: raw R3 "
            "transitions + pad summaries logged)");

    while (g_input_run && g_ses_streaming && !g_terminated && !g_stop_requested) {
        int flags;
        uint8_t lt, rt;
        int16_t lsx, lsy, rsx, rsy;
        int pad_ok;
        padData rawpad;
        int rawpad_rc = -1;
        int raw_r3 = 0;
        const padData *ctl;
        uint32_t now = SDL_GetTicks();
        app_heartbeat(HB_INPUT);

        /* Session 12: read the pad through a port latch.
         * Sessions 5-11 read port 0 only; if the pad ever
         * enumerates on another port (or port 0 reads dead),
         * every button - R3 included - silently never
         * arrives, which is one of the two live explanations
         * for session 11's dead toggle (the code was
         * byte-identical to session 9's working build). The
         * latch scans ports 0-6 for the first one delivering
         * real data and sticks to it while it delivers; a
         * latched port that answers but reports len==0 for
         * 2 s is dropped and the scan resumes.
         * rawpad holds the transport-level read (the report
         * as delivered); pad keeps the historical contract
         * for the gamepad/mouse branches - real data when
         * pad_ok, zeros otherwise (a zeroed pad reads as a
         * hard-left/up stick, so the mouse branch only
         * trusts stick and buttons on real data, exactly as
         * in session 9). */
        {
            padData raw;
            int got = 0;
            memset(&raw, 0, sizeof(raw));
            if (pad_port >= 0) {
                rawpad_rc = ioPadGetData((u32)pad_port, &raw);
                if (rawpad_rc == 0 && raw.len > 0) {
                    got = 1;
                    port_quiet_ms = 0;
                } else if (rawpad_rc == 0) {
                    port_quiet_ms += INPUT_POLL_MS;
                    if (port_quiet_ms >= 2000) {
                        app_logf("input: pad port %d answered but "
                                 "reported no data for 2 s - dropping "
                                 "latch, rescanning", pad_port);
                        pad_port = -1;
                        g_pad_port_stat = -1;
                        port_quiet_ms = 0;
                    }
                } else {
                    pad_port = -1;
                    g_pad_port_stat = -1;
                    port_quiet_ms = 0;
                }
            }
            if (pad_port < 0) {
                int p;
                rawpad_rc = -1;
                for (p = 0; p < 7; p++) {
                    padData probe;
                    memset(&probe, 0, sizeof(probe));
                    if (ioPadGetData((u32)p, &probe) == 0 && probe.len > 0) {
                        pad_port = p;
                        g_pad_port_stat = p;
                        port_quiet_ms = 0;
                        ioPadSetPressMode((u32)p, PAD_PRESS_MODE_ON);
                        raw = probe;
                        rawpad_rc = 0;
                        got = 1;
                        app_logf("input: pad latched on port %d "
                                 "(len=%d) - gamepad 0 source",
                                 p, probe.len);
                        break;
                    }
                }
            }
            rawpad = raw;
            pad_ok = got;
            memset(&pad, 0, sizeof(pad));
            if (pad_ok)
                pad = rawpad;
        }
        poll_total++;
        if (pad_ok) poll_ok_count++;

        /* Session 12 diagnostics + the robust control view.
         * ctl is what the quit combo and the R3 toggle read:
         * the raw report whenever the transport answered
         * (even a len==0 one - its button fields are the
         * driver's own), zeros when it did not answer at
         * all, so a dead transport reads as all-released,
         * never as stuck buttons, and a press can no longer
         * be eaten by the pad_ok zeroing that the gamepad
         * and mouse branches rely on. */
        ctl = (rawpad_rc == 0) ? &rawpad : &pad;
        raw_r3 = ctl->BTN_R3 != 0;
        if (raw_r3 != prev_raw_r3) {
            r3_transitions++;
            g_r3_transitions_stat = r3_transitions;
            if (diag_budget > 0) {
                diag_budget--;
                app_logf("input: raw R3 %d->%d (port=%d rc=%d len=%d "
                         "pad_ok=%d btn=0x%04x)",
                         prev_raw_r3, raw_r3, pad_port, rawpad_rc,
                         (rawpad_rc == 0) ? rawpad.len : -1, pad_ok,
                         pad_btn_word(ctl));
            }
        }
        if (pad_ok) {
            uint32_t bw = pad_btn_word(&rawpad);
            if (!have_btn_word || bw != prev_btn_word) {
                if (have_btn_word && diag_budget > 0 &&
                    now - last_btn_log >= 250) {
                    diag_budget--;
                    last_btn_log = now;
                    app_logf("input: pad buttons -> 0x%04x (port=%d)",
                             bw, pad_port);
                }
                prev_btn_word = bw;
                have_btn_word = 1;
            }
        }
        if ((int)pad_ok != prev_pad_ok) {
            if (prev_pad_ok != -1)
                app_logf("input: pad data %s (port=%d, polls so far "
                         "%u, ok %u)", pad_ok ? "flowing" : "STOPPED",
                         pad_port, poll_total, poll_ok_count);
            prev_pad_ok = pad_ok;
        }

        /* Quit combo: CIRCLE is the game's B button now, so
         * quitting while streaming is START+SELECT+L1+R1 (the
         * PS button also quits, through sysutil). Flag-only:
         * the worker owns teardown, main owns the exit.
         * Session 12: reads ctl (the raw transport view),
         * not the pad_ok-gated struct. */
        if (ctl->BTN_START && ctl->BTN_SELECT && ctl->BTN_L1 && ctl->BTN_R1) {
            /* Flags first, log after (audit H1 discipline): main
             * must see the quit even if this log call stalls. */
            g_ses_user_quit = 1;
            __sync_synchronize();
            session_request_stop();
            app_log("input: quit combo START+SELECT+L1+R1 - requesting stop");
            break;
        }

        if (!announced) {
            int arc = LiSendControllerArrivalEvent(0, 0x1, LI_CTYPE_XBOX,
                                                   PAD_ALL_FLAGS, 0);
            app_logf("input: gamepad 0 arrival announced to host "
                     "(Xbox layout, rc=%d)", arc);
            announced = 1;
        }

        /* Session 9: R3 edge toggles mouse mode. Checked
         * before the mode branch so the press that switches
         * modes is never also delivered as input in either
         * mode. Arrival is announced above, so the neutral
         * gamepad state on entry always has a host-side pad
         * to park.
         * Session 12: the edge is evaluated on the RAW
         * button state (ctl/raw_r3, tracked every poll
         * before any guard) - independent of the mouse
         * branch's pad_ok data guard, which only gates the
         * stick/buttons INSIDE mouse mode, as in session 9. */
        if (raw_r3 && !prev_raw_r3) {
            toggle_count++;
            if (!g_mouse_mode) {
                /* Entering mouse mode: park the gamepad
                 * neutral so no button can stick on the
                 * host, and start from a clean mouse state -
                 * every host-side button/key state from here
                 * corresponds to a real send below. */
                LiSendMultiControllerEvent(0, 0x1, 0, 0, 0, 0, 0, 0, 0);
                m_btn_l = m_btn_r = m_btn_m = 0;
                m_key_up = m_key_dn = m_key_lf = m_key_rt = 0;
                m_acc_x = m_acc_y = 0.0f;
                m_last_scroll = now;
                g_mouse_mode = 1;
                __sync_synchronize();
                rsxpresent_set_mouse_tag(1);
                app_log("input: mouse mode ON (R3) - left stick = cursor, "
                        "CROSS = left click, CIRCLE = right click, "
                        "SQUARE = middle click, L2/R2 = scroll, "
                        "D-pad = arrow keys; R3 returns to gamepad");
            } else {
                /* Leaving: release everything the host still
                 * thinks is held BEFORE gamepad events
                 * resume; have_last=0 forces a fresh gamepad
                 * state on the next poll. */
                mouse_button(0, &m_btn_l, BUTTON_LEFT, "left button");
                mouse_button(0, &m_btn_r, BUTTON_RIGHT, "right button");
                mouse_button(0, &m_btn_m, BUTTON_MIDDLE, "middle button");
                mouse_key(0, &m_key_up, KB_VK_UP, "arrow up");
                mouse_key(0, &m_key_dn, KB_VK_DOWN, "arrow down");
                mouse_key(0, &m_key_lf, KB_VK_LEFT, "arrow left");
                mouse_key(0, &m_key_rt, KB_VK_RIGHT, "arrow right");
                g_mouse_mode = 0;
                __sync_synchronize();
                rsxpresent_set_mouse_tag(0);
                have_last = 0;
                app_log("input: mouse mode OFF (R3) - gamepad mode");
            }
        }
        prev_raw_r3 = raw_r3;

        if (g_mouse_mode) {
            /* ---- mouse branch: mouse events only. No
             * gamepad sends at all while the mode is on -
             * the entry neutral parked the host pad. ---- */
            if (pad_ok) {
                int rawx = (int)pad.ANA_L_H - 128;
                int rawy = (int)pad.ANA_L_V - 128; /* down = +, as on screen */
                int idx = 0, idy = 0;
                if (rawx > MOUSE_DEADZONE || rawx < -MOUSE_DEADZONE) {
                    m_acc_x += mouse_curve(rawx / 128.0f);
                    idx = (int)m_acc_x; /* truncates toward 0 */
                    m_acc_x -= (float)idx;
                } else {
                    m_acc_x = 0.0f;
                }
                if (rawy > MOUSE_DEADZONE || rawy < -MOUSE_DEADZONE) {
                    m_acc_y += mouse_curve(rawy / 128.0f);
                    idy = (int)m_acc_y;
                    m_acc_y -= (float)idy;
                } else {
                    m_acc_y = 0.0f;
                }
                if (idx != 0 || idy != 0) {
                    int rc = LiSendMouseMoveEvent((short)idx, (short)idy);
                    mouse_note_event(rc, "move");
                }
                mouse_button(pad.BTN_CROSS != 0, &m_btn_l,
                             BUTTON_LEFT, "left button");
                mouse_button(pad.BTN_CIRCLE != 0, &m_btn_r,
                             BUTTON_RIGHT, "right button");
                mouse_button(pad.BTN_SQUARE != 0, &m_btn_m,
                             BUTTON_MIDDLE, "middle button");
                mouse_key(pad.BTN_UP != 0, &m_key_up, KB_VK_UP, "arrow up");
                mouse_key(pad.BTN_DOWN != 0, &m_key_dn, KB_VK_DOWN, "arrow down");
                mouse_key(pad.BTN_LEFT != 0, &m_key_lf, KB_VK_LEFT, "arrow left");
                mouse_key(pad.BTN_RIGHT != 0, &m_key_rt, KB_VK_RIGHT, "arrow right");
                /* Scroll: L2 down / R2 up, repeating while
                 * held. Both at once cancels - a resting
                 * grip is not a scroll command. */
                if ((pad.BTN_L2 != 0) != (pad.BTN_R2 != 0) &&
                    now - m_last_scroll >= MOUSE_SCROLL_MS) {
                    int rc = LiSendScrollEvent(pad.BTN_R2 ? 1 : -1);
                    m_last_scroll = now;
                    mouse_note_event(rc, "scroll");
                }
            }
        } else {
            /* ---- gamepad branch: session 5, unchanged ---- */
            map_pad(&pad, &flags, &lt, &rt, &lsx, &lsy, &rsx, &rsy);

            if (!have_last || flags != last_flags || lt != last_lt || rt != last_rt ||
                lsx != last_lsx || lsy != last_lsy || rsx != last_rsx || rsy != last_rsy ||
                now - last_send >= INPUT_KEEPALIVE_MS) {
                int rc = LiSendMultiControllerEvent(0, 0x1, flags, lt, rt,
                                                    lsx, lsy, rsx, rsy);
                if (!have_last)
                    app_logf("input: first gamepad event sent (rc=%d flags=0x%x "
                             "lt=%u rt=%u)", rc, flags, lt, rt);
                last_flags = flags; last_lt = lt; last_rt = rt;
                last_lsx = lsx; last_lsy = lsy; last_rsx = rsx; last_rsy = rsy;
                last_send = now;
                have_last = 1;
            }
        }

        /* Session 12: a slow heartbeat of pad truth - one
         * line per 30 s, so any run's log states whether pad
         * data flowed at all and whether R3 ever
         * transitioned, even if every transition line above
         * was budget-capped. */
        if (now - last_summary >= 30000) {
            last_summary = now;
            g_pad_ok_pct_stat = poll_total ?
                (uint32_t)((100ull * poll_ok_count) / poll_total) : 0;
            app_logf("input: pad summary port=%d polls=%u ok=%u (%u%%) "
                     "r3_transitions=%u toggles=%u mouse_mode=%d",
                     pad_port, poll_total, poll_ok_count,
                     g_pad_ok_pct_stat, r3_transitions, toggle_count,
                     g_mouse_mode);
        }
        SDL_Delay(INPUT_POLL_MS);
    }

    /* Session 9: leaving with mouse mode on - release any
     * held mouse buttons / arrow keys and take the tag off
     * the screen first. Same no-stuck-input contract as the
     * neutral gamepad state below. */
    if (g_mouse_mode) {
        mouse_button(0, &m_btn_l, BUTTON_LEFT, "left button");
        mouse_button(0, &m_btn_r, BUTTON_RIGHT, "right button");
        mouse_button(0, &m_btn_m, BUTTON_MIDDLE, "middle button");
        mouse_key(0, &m_key_up, KB_VK_UP, "arrow up");
        mouse_key(0, &m_key_dn, KB_VK_DOWN, "arrow down");
        mouse_key(0, &m_key_lf, KB_VK_LEFT, "arrow left");
        mouse_key(0, &m_key_rt, KB_VK_RIGHT, "arrow right");
        g_mouse_mode = 0;
        rsxpresent_set_mouse_tag(0);
    }

    /* One neutral state on the way out, so nothing can stick
     * down on the host if we exit mid-press. If the connection
     * is already gone this just returns an error - harmless. */
    if (announced)
        LiSendMultiControllerEvent(0, 0x1, 0, 0, 0, 0, 0, 0, 0);
    app_log("input: thread exiting");
    __sync_synchronize();
    g_input_exited = 1;
    sysThreadExit(0);
}

static int start_input_thread(void)
{
    sys_ppu_thread_t tid;
    g_input_exited = 0;
    /* Session 9: every stream starts in gamepad mode, and the
     * first mouse event of the stream gets its log line. */
    g_mouse_mode = 0;
    g_mouse_first_logged = 0;
    /* Session 12: pad diagnostic mirrors start clean. */
    g_pad_port_stat = -1;
    g_pad_ok_pct_stat = 0;
    g_r3_transitions_stat = 0;
    g_input_run = 1;
    __sync_synchronize();
    if (sysThreadCreate(&tid, input_thread_main, NULL, 1000, 256 * 1024, 1,
                        (char *)"stream-input") != 0) {
        g_input_run = 0;
        return -1;
    }
    return 0;
}

/* Teardown step 1: ask the input thread to stop and wait for it
 * with a hard poll bound. Abandoning is safe: the thread holds
 * no lock the teardown path needs and exits on its own flags. */
static void bounded_stop_input_thread(void)
{
    int waited;
    g_input_run = 0;
    __sync_synchronize();
    for (waited = 0; waited < INPUT_STOP_BOUND_MS && !g_input_exited; waited += 10)
        SDL_Delay(10);
    if (g_input_exited)
        app_logf("teardown: input thread stopped in ~%d ms", waited);
    else
        app_logf("teardown: input thread exceeded the %d ms bound - "
                 "ABANDONING it (it exits on its own flags; process "
                 "exit reclaims it)", INPUT_STOP_BOUND_MS);
}

/* ------------------------------------------------------------------ */
/* session                                                             */
/* ------------------------------------------------------------------ */
/* Stop request from the main thread (PS button / CIRCLE on the
 * menus) or the input thread (quit combo). MUST NEVER BLOCK: it
 * only sets the stop flag and pokes the library's interrupt flag
 * (a single volatile store inside moonlight-common-c, which also
 * unblocks any library-internal wait). All real teardown happens
 * on the worker thread in session_run(). Session 3 called
 * LiStopConnection() from here - one of run 2's wedge suspects. */
void session_request_stop(void)
{
    if (g_stop_requested) return;
    g_stop_requested = 1;
    __sync_synchronize();
    /* Session 6 (audit H1): the interrupt goes out BEFORE any
     * logging. The old order logged first - and app_log() takes
     * the shared log mutex, so a thread wedged inside a log write
     * could park a quit press here, ahead of the interrupt and
     * ahead of main arming its 20 s fast-rescue, leaving only the
     * watchdog's slow 120 s threshold. Flag, interrupt, THEN log:
     * nothing that can block sits between the user's quit and the
     * library being poked. */
    if (g_in_connection) LiInterruptConnection();
    app_log("session: stop requested (flag-only; worker owns teardown)");
}

int session_rtt(uint32_t *rtt, uint32_t *variance)
{
    /* Session 8: reads the worker's atomic sample (see
     * g_rtt_ms above). Never calls into moonlight. */
    if (!g_in_connection) return -1;
    __sync_synchronize();
    *rtt = g_rtt_ms;
    *variance = g_rtt_var_ms;
    return 0;
}

/* v1.10 (session 13): WAKE PC & CONNECT probe for main.c's
 * menu - one HTTPS serverinfo fetch against the host, 1 when
 * Sunshine answered, 0 when it did not. Called from the main
 * thread BEFORE the worker starts, so nothing else is using
 * the HTTP transport yet; the fetch is bounded by
 * gamestream.c's curl timeouts (10 s connect / 20 s total). */
int session_host_reachable(void)
{
    gs_serverinfo_t info;
    char err[128];
    return gs_fetch_serverinfo(HOST_IP, 1, HTTP_PORT, g_https_port,
                               &info, err, sizeof(err)) == 0 ? 1 : 0;
}

void session_run(void)
{
    char err[256];
    app_heartbeat(HB_WORKER); /* session 8: watchdog forensics */
    STREAM_CONFIGURATION sc;
    SERVER_INFORMATION si;
    CONNECTION_LISTENER_CALLBACKS cl;
    DECODER_RENDERER_CALLBACKS dr;
    AUDIO_RENDERER_CALLBACKS ar;
    gs_launch_t launch;
    int appid = -1;
    int launched = 0;
    int conn_attempted = 0;
    int input_started = 0;
    int rc = -1;

    g_ses_result[0] = 0;
    g_terminated = 0;
    g_terminated_err = 0;
    g_stop_requested = 0;
    g_ses_user_quit = 0;

    /* ---- 1. serverinfo over HTTPS (paired channel) ---- */
    g_ses_phase = SES_SERVERINFO;
    app_status("Contacting Sunshine (HTTPS serverinfo)...");
    if (gs_fetch_serverinfo(HOST_IP, 1, HTTP_PORT, g_https_port, &g_info,
                            err, sizeof(err)) != 0) {
        fail("HTTPS serverinfo failed: %s", err);
        goto out;
    }
    g_https_port = g_info.https_port;
    app_logf("serverinfo: hostname=%s appversion=%s GfeVersion=%s state=%s "
             "HttpsPort=%d PairStatus=%d currentgame=%d major=%d ServerCodecModeSupport=0x%x",
             g_info.hostname, g_info.appversion, g_info.gfeversion, g_info.state,
             g_info.https_port, g_info.pair_status, g_info.current_game,
             g_info.major_version, g_info.server_codec_mode_support);
    if (g_info.pair_status != 1) {
        fail("Sunshine reports PairStatus=%d - this PS3 is not paired "
             "(the paired identity lives in this app's own keys folder, "
             "STRM00003/USRDIR/keys; re-pair with the pairing test app if it was wiped)",
             g_info.pair_status);
        goto out;
    }
    if (g_stop_requested) {
        snprintf(g_ses_result, sizeof(g_ses_result), "stopped by user");
        goto out;
    }

    /* ---- 2. applist: find "Desktop" ---- */
    g_ses_phase = SES_APPLIST;
    app_status("Fetching Sunshine app list...");
    {
        static gs_app_t apps[32];
        int count = 0, i;
        if (gs_fetch_applist(HOST_IP, g_https_port, apps, 32, &count,
                             err, sizeof(err)) != 0) {
            fail("applist failed: %s", err);
            goto out;
        }
        for (i = 0; i < count; i++) {
            app_logf("applist: [%d] id=%d title=%s", i, apps[i].id, apps[i].title);
            if (strcmp(apps[i].title, APP_TITLE) == 0) appid = apps[i].id;
        }
        if (appid < 0) {
            fail("no app titled \"%s\" in Sunshine's app list (%d apps)", APP_TITLE, count);
            goto out;
        }
        app_logf("applist: \"%s\" is appid %d", APP_TITLE, appid);
    }
    if (g_stop_requested) {
        snprintf(g_ses_result, sizeof(g_ses_result), "stopped by user");
        goto out;
    }

    /* ---- 3. stream configuration + launch/resume ---- */
    LiInitializeStreamConfiguration(&sc);
    sc.width = stream_width();
    sc.height = stream_height();
    sc.fps = g_settings.fps;
    sc.bitrate = g_settings.bitrate_kbps;
    sc.packetSize = 1024;
    sc.streamingRemotely = STREAM_CFG_AUTO;
    sc.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
    sc.supportedVideoFormats = VIDEO_FORMAT_H264;
    sc.clientRefreshRateX100 = g_settings.fps * 100;
    sc.colorSpace = COLORSPACE_REC_709;
    sc.colorRange = COLOR_RANGE_LIMITED;
    sc.encryptionFlags = ENCFLG_ALL;

    g_ses_phase = SES_LAUNCH;
    app_status(g_info.current_game ? "Resuming Sunshine session..."
                                    : "Launching Desktop on Sunshine...");
    memset(&launch, 0, sizeof(launch));
    if (gs_launch_app(HOST_IP, g_https_port, appid, g_info.current_game,
                      stream_width(), stream_height(), g_settings.fps,
                      SURROUNDAUDIOINFO_FROM_AUDIO_CONFIGURATION(AUDIO_CONFIGURATION_STEREO),
                      LiGetLaunchUrlQueryParameters(),
                      &launch, err, sizeof(err)) != 0) {
        fail("launch failed: %s", err);
        goto out;
    }
    launched = 1;
    memcpy(sc.remoteInputAesKey, launch.rikey, sizeof(sc.remoteInputAesKey));
    memcpy(sc.remoteInputAesIv, launch.aes_iv, sizeof(sc.remoteInputAesIv));
    snprintf(g_rtsp_url, sizeof(g_rtsp_url), "%s", launch.rtsp_url);
    app_logf("launch: gamesession ok, rtsp session url: %s",
             g_rtsp_url[0] ? g_rtsp_url : "(none returned - library default)");
    if (g_stop_requested) {
        snprintf(g_ses_result, sizeof(g_ses_result), "stopped by user");
        goto teardown; /* launched: still owe Sunshine a /cancel */
    }

    /* ---- 4. RTSP handshake + stream establishment ---- */
    LiInitializeServerInformation(&si);
    si.address = g_address;
    si.serverInfoAppVersion = g_info.appversion;
    si.serverInfoGfeVersion = g_info.gfeversion;
    si.rtspSessionUrl = g_rtsp_url[0] ? g_rtsp_url : NULL;
    si.serverCodecModeSupport = g_info.server_codec_mode_support;

    LiInitializeConnectionCallbacks(&cl);
    cl.stageStarting = cl_stage_starting;
    cl.stageComplete = cl_stage_complete;
    cl.stageFailed = cl_stage_failed;
    cl.connectionStarted = cl_started;
    cl.connectionTerminated = cl_terminated;
    cl.logMessage = cl_log_message;
    cl.connectionStatusUpdate = cl_status_update;

    LiInitializeVideoCallbacks(&dr);
    dr.setup = vid_setup;
    dr.start = vid_start;
    dr.stop = vid_stop;
    dr.cleanup = vid_cleanup;
    dr.submitDecodeUnit = vid_submit;
    dr.capabilities = 0;

    LiInitializeAudioCallbacks(&ar);
    ar.init = aud_init;
    ar.start = aud_start;
    ar.stop = aud_stop;
    ar.cleanup = aud_cleanup;
    ar.decodeAndPlaySample = aud_decode;
    /* Truthful: opus_decode handles whatever duration a packet
     * actually carries, so the queue may hand us any length. */
    ar.capabilities = CAPABILITY_SUPPORTS_ARBITRARY_AUDIO_DURATION;

    g_ses_phase = SES_CONNECTING;
    app_status("RTSP handshake with Sunshine...");
    app_logf("session: LiStartConnection %dx%d @%d fps, %d kbps, H.264, stereo Opus audio live, gamepad input live",
             stream_width(), stream_height(), g_settings.fps, g_settings.bitrate_kbps);
    conn_attempted = 1;
    g_in_connection = 1;
    rc = LiStartConnection(&si, &sc, &cl, &dr, &ar, NULL, 0, NULL, 0);
    app_logf("session: LiStartConnection returned %d", rc);

    if (rc != 0) {
        /* On failure the library has already run LiStopConnection()
         * internally (Connection.c Cleanup path) - do NOT call it
         * again in teardown. */
        g_in_connection = 0;
        g_ses_streaming = 0;
        if (g_ses_result[0] == 0)
            snprintf(g_ses_result, sizeof(g_ses_result),
                     "LiStartConnection failed (code %d) - see stage lines above", rc);
        goto teardown;
    }

    /* ---- 4b. input thread: DS3 -> gamepad 0 for the stream's
     * life. Started here (not in a callback) so this worker owns
     * its lifetime; stopped as teardown step 1. ---- */
    if (start_input_thread() == 0) {
        input_started = 1;
    } else {
        app_log("input: WARNING - input thread failed to start; "
                "streaming continues without controller input");
    }

    /* ---- 5. stream wait: the connection now lives on moonlight's
     * threads until the host/network ends it (termination
     * callback) or the user quits (stop flag). Session 3 skipped
     * this wait entirely and cancelled a healthy stream. ---- */
    app_log("session: stream live - worker waiting for termination or stop request");
    {
        uint32_t t0 = SDL_GetTicks();
        uint32_t last_health = t0;
        while (!g_terminated && !g_stop_requested) {
            uint32_t now;
            SDL_Delay(50);
            app_heartbeat(HB_WORKER);
            now = SDL_GetTicks();
            if (now - last_health >= 5000) {
                ps3vdec_stats_t st;
                uint32_t rtt = 0, var = 0;
                last_health = now;
                ps3vdec_get_stats(&st);
                if (LiGetEstimatedRttInfo(&rtt, &var)) {
                    /* Worker-only sampling into the atomics
                     * main's stats print reads (session 8). */
                    g_rtt_ms = rtt;
                    g_rtt_var_ms = var;
                    __sync_synchronize();
                } else rtt = 0;
                app_logf("stream: alive t=%u s submitted=%u audone=%u picout=%u "
                         "retrieved=%u inflight=%u decerr=%u | audio recv=%u decc=%u dec=%u "
                         "disc=%u und=%u ring=%u blk=%u | rtt=%u ms",
                         (unsigned)((now - t0) / 1000),
                         st.submitted, st.audone, st.picout, st.retrieved,
                         st.inflight, st.decode_errors,
                         g_audio_packets, g_audio_dec_calls, g_audio_decoded,
                         g_audio_discarded, g_audio_underruns,
                         session_audio_ring_bytes(), g_audio_port_blocks, rtt);
            }
        }
        app_logf("session: stream wait ended (%s)",
                 g_stop_requested ? "stop requested by user"
                                  : "connection terminated callback fired");
    }
    g_in_connection = 0;
    g_ses_streaming = 0;

    /* ---- 6. teardown (worker thread only, every step bounded
     * and announced in the log before it runs) ---- */
teardown:
    g_ses_phase = SES_ENDING;

    app_log("teardown: step 1/5 - input thread stop (bounded)");
    if (input_started)
        bounded_stop_input_thread();
    else
        app_log("teardown: step 1/5 - skipped: input thread never started");

    app_log("teardown: step 2/5 - LiStopConnection (bounded)");
    if (conn_attempted && rc == 0)
        bounded_stop_connection();
    else if (conn_attempted)
        app_log("teardown: step 2/5 - skipped: LiStartConnection failed and "
                "the library already stopped the connection internally");
    else
        app_log("teardown: step 2/5 - skipped: no connection was attempted");

    app_log("teardown: step 3/5 - decoder stop check");
    if (ps3vdec_is_open()) {
        app_log("teardown: decoder still open (renderer cleanup did not "
                "run it) - stopping it from the worker thread");
        ps3vdec_stop();
    } else {
        app_log("teardown: step 3/5 - decoder already stopped");
    }

    app_log("teardown: step 4/5 - /cancel to Sunshine (best effort)");
    if (launched) {
        app_status("Ending Sunshine session...");
        if (gs_quit_app(HOST_IP, g_https_port, err, sizeof(err)) != 0)
            app_logf("session: /cancel failed (ignored): %s", err);
        else
            app_log("session: /cancel ok - host session ended");
    } else {
        app_log("teardown: step 4/5 - skipped: nothing was launched");
    }

    app_log("teardown: step 5/5 - complete");
    if (g_ses_result[0] == 0)
        snprintf(g_ses_result, sizeof(g_ses_result),
                 g_stop_requested ? "stopped by user" : "stream ended");
    app_statusf("Session over: %s", g_ses_result);
    if (g_ses_phase != SES_FAILED) g_ses_phase = SES_DONE;

out:
    g_ses_done = 1;
}
