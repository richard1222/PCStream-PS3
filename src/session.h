/*
 * StreamPS3 client - streaming session (worker-thread side).
 *
 * session_run() executes the whole session on the calling thread:
 * HTTPS serverinfo -> applist -> launch/resume "Desktop" ->
 * LiStartConnection() -> stream wait -> bounded teardown.
 *
 * LiStartConnection() returns as soon as the connection is
 * ESTABLISHED (moonlight-common-c Connection.c: stages, then
 * connectionStarted(), then return) - it does NOT block until the
 * stream ends. Session 3 assumed it blocked and cancelled a
 * healthy stream ~100 ms in. Session 4's worker waits after
 * establishment, polling the termination callback and the stop
 * flag, and only then tears down.
 *
 * session_request_stop() is the main thread's way to end the
 * session early (PS button, or CIRCLE on the non-streaming
 * screens). It NEVER blocks and never calls into the library's
 * stop path: it sets a flag (plus the library's interrupt flag).
 * All teardown - input thread stop, LiStopConnection (bounded,
 * on a scratch thread), decoder stop, /cancel - runs on the
 * worker thread.
 *
 * Session 5: controller input is LIVE - a dedicated input thread
 * polls the DualShock 3 on port 0 while streaming and forwards
 * it as Limelight gamepad 0 (see session.c). While streaming,
 * CIRCLE belongs to the game (B button); quitting is the PS
 * button or the START+SELECT+L1+R1 combo, which the input
 * thread detects and reports via g_ses_user_quit.
 *
 * Session 6: audio is LIVE - Opus packets are decoded (libopus
 * fixed-point) into a bounded jitter ring drained by SDL audio
 * (see session.c); every audio failure degrades to discard-and-
 * count, never to a failed session. session_request_stop() now
 * pokes LiInterruptConnection() BEFORE logging anything (audit
 * H1: a log call must never sit between a quit and the
 * interrupt).
 *
 * Session 7: the ring's consumer changed. SDL's audio callback
 * never fired once in session 6's hardware run - the ring
 * filled to exactly capacity (68 packets x 960 B) and never
 * drained - so a dedicated output thread now drains the ring
 * into a libaudio port directly (see session.c). Decode, the
 * ring, and the degrade-to-discard contract are unchanged.
 *
 * Session 9: mouse mode. R3 toggles the input thread between
 * gamepad events (the default, exactly as session 5) and
 * Moonlight mouse events - left stick drives the cursor,
 * CROSS/CIRCLE/SQUARE are the mouse buttons, L2/R2 scroll,
 * D-pad sends arrow keys. The presenter draws a small MOUSE
 * tag on the streamed picture while the mode is on (see
 * rsxpresent.h). Quit gestures work in both modes.
 */
#ifndef SESSION_H
#define SESSION_H

#include <stdint.h>

/* Session phases, for the status screen in main.c. */
enum {
    SES_IDLE = 0,
    SES_SERVERINFO,
    SES_APPLIST,
    SES_LAUNCH,
    SES_CONNECTING,
    SES_STREAMING,
    SES_ENDING,
    SES_DONE,
    SES_FAILED
};

extern volatile int g_ses_phase;
extern volatile int g_ses_done;      /* worker finished, any outcome */
extern volatile int g_ses_streaming; /* connection established */
extern volatile int g_ses_user_quit; /* input thread saw the quit combo */
extern char g_ses_result[256];       /* final outcome / failure reason */

/* Blocking; run on the worker thread only. */
void session_run(void);

/* Callable from any thread: ask the session to end early.
 * Flag-only - never blocks, never tears down. */
void session_request_stop(void);

/* v1.10 (session 13): one HTTPS serverinfo probe against the
 * host - 1 when Sunshine answered, 0 when it did not. Used by
 * main.c's WAKE PC & CONNECT menu flow before the worker
 * starts; a single bounded fetch (gamestream.c's curl
 * timeouts), never a loop. */
int session_host_reachable(void);

/* Audio counters (sessions 6-7: real Opus playback).
 * packets/bytes are what the host sent; dec_calls are
 * successful Opus decodes including loss-concealed frames,
 * counted BEFORE the ring push (session 7: comparing dec_calls
 * with decoded separates "decode died" from "ring full");
 * decoded were decoded and queued for playback; discarded were
 * received but not played (no decoder, ring full, decode
 * error); underruns are output blocks that had to be
 * silence-padded after audio had started flowing; ring_bytes
 * is the live ring occupancy; port_blocks counts the libaudio
 * port blocks the output thread has written. Together they
 * name the stalled stage - decode vs ring vs port - in one
 * stats line. */
uint32_t session_audio_packets(void);
uint32_t session_audio_bytes(void);
uint32_t session_audio_dec_calls(void);
uint32_t session_audio_decoded(void);
uint32_t session_audio_discarded(void);
uint32_t session_audio_underruns(void);
uint32_t session_audio_ring_bytes(void);
uint32_t session_audio_port_blocks(void);

/* Mouse mode (session 9): the input thread's R3-toggled
 * mouse emulation. events counts every mouse API call the
 * input thread has queued (moves, button edges, scrolls,
 * arrow keys); mode is 1 while mouse mode is active. Both
 * read input-thread-owned volatiles - safe from any thread,
 * like the audio counters above. */
uint32_t session_mouse_events(void);
int session_mouse_mode(void);

/* Session 12: pad-path diagnostics for the stats line -
 * the latched ioPad port (-1 = none), the percentage of
 * input-thread polls that carried real pad data, and the
 * number of raw R3 bit transitions the thread has seen.
 * Together they distinguish "pad data never arrived" from
 * "arrived but the toggle ate it" in a single run. */
int session_pad_port(void);
uint32_t session_pad_ok_pct(void);
uint32_t session_r3_transitions(void);

/* ENet RTT estimate while connected. Returns 0 on success.
 * Session 8: reads the worker thread's lock-free atomic
 * sample - never calls LiGetEstimatedRttInfo() itself, so it
 * is safe on logging/display paths from any thread. */
int session_rtt(uint32_t *rtt, uint32_t *variance);

#endif
