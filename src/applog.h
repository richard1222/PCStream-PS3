/*
 * StreamPS3 client - shared logging / status plumbing.
 *
 * Implemented in main.c.
 *
 * Session 8 logging contract: the logger can NEVER seize the
 * process. log_raw() takes the log mutex with sysMutexTryLock
 * only - if another thread is inside a write (or wedged inside
 * one), the caller DROPS the line, bumps a counter, and moves
 * on. No thread's progress ever waits on another thread's log
 * call. Session 7's terminal event - every thread's logging
 * ceasing simultaneously for ~20 s after a stats print - is
 * the failure this design removes. The vdec PRX callback
 * thread still never logs (iteration 9's rule); it only
 * touches counters.
 *
 * Session 8 heartbeats: each long-lived thread bumps its own
 * lock-free counter; the watchdog samples them and, on any
 * rescue, writes every counter's last value plus which ones
 * were stale into its private log - the next stall names its
 * thread in one run.
 */
#ifndef APPLOG_H
#define APPLOG_H

#include <stdint.h>

/* Append one line to stream-client.log (non-blocking, see above). */
void app_log(const char *line);
void app_logf(const char *fmt, ...);

/* Log a line and also show it on the status screen. */
void app_status(const char *line);
void app_statusf(const char *fmt, ...);

/* Lines dropped because the log mutex was contended at trylock
 * time. Rides the stats line and the watchdog rescue line. */
uint32_t app_log_dropped(void);

/* Per-thread heartbeat counters (lock-free, one writer each). */
enum {
    HB_MAIN = 0,   /* main / display loop */
    HB_WORKER,     /* session worker (session_run) */
    HB_INPUT,      /* input thread */
    HB_AUDIO,      /* libaudio output thread */
    HB_COUNT
};
extern volatile uint32_t g_thread_heartbeats[HB_COUNT];
void app_heartbeat(int id);

#endif
