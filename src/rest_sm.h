/* Rest-mode power state machine for AnyPad PS4.
 *
 * Pure, host-testable state machine decoupled from Orbis syscalls so every
 * suspend/resume transition, debounce window, network timeout, freeze-gap
 * fallback and Phase 0 probe behavior can be unit-tested on the host.
 */
#ifndef ANYPAD_REST_SM_H
#define ANYPAD_REST_SM_H

#include "ps4_power.h"

/* Rest-mode handling policy chosen at startup via flag files in /data/anypad/. */
typedef enum {
    REST_MODE_SURVIVE = 0,   /* default: tear down, park, wait for wake + net, re-init */
    REST_MODE_EXIT    = 1,   /* /data/anypad/rest_exit: legacy exit on rest mode */
    REST_MODE_PROBE   = 2,   /* /data/anypad/rest_probe: Phase 0 survival probe (no re-init) */
} rest_mode_t;

/* Lifecycle phase of the rest-mode state machine. */
typedef enum {
    REST_PHASE_RUNNING  = 0, /* normal active operation */
    REST_PHASE_PARKED   = 1, /* torn down, polling power_state at low CPU */
    REST_PHASE_WAIT_NET = 2, /* POWER_WORKING settled, waiting for network or timeout */
    REST_PHASE_EXITING  = 3, /* REST_MODE_EXIT triggered */
} rest_phase_t;

/* Action returned by rest_sm_step() for the main loop to perform. */
typedef enum {
    REST_ACT_NONE        = 0,
    REST_ACT_EXIT        = 1, /* REST_MODE_EXIT: leave the main loop and exit */
    REST_ACT_TEARDOWN    = 2, /* tear down BT/USB/netpad/web/vpad and enter silent park */
    REST_ACT_REINIT      = 3, /* wake settled + net ready/timeout: reopen log/lock & re-init */
    REST_ACT_PROBE_WAKE  = 4, /* REST_MODE_PROBE: wake confirmed (reopen log/lock, flush RAM log) */
    REST_ACT_PROBE_SLEEP = 5, /* REST_MODE_PROBE: re-entering rest mode on cycle 2+ (go disk-silent) */
} rest_action_t;

/* Timing thresholds (ms). */
#define REST_WAKE_SETTLE_MS  2000   /* continuous POWER_WORKING required after wake */
#define REST_NET_TIMEOUT_MS 15000   /* max wait for non-loopback IP before offline re-init */
#define REST_FREEZE_GAP_MS  15000   /* monotonic jump in RUNNING implying missed suspend */

typedef struct {
    rest_mode_t  mode;
    rest_phase_t phase;
    long         last_tick_ms;      /* last monotonic ms seen in RUNNING */
    int          has_tick;          /* last_tick_ms is initialized */
    long         working_since_ms;  /* start of continuous POWER_WORKING while PARKED */
    int          working_seen;      /* working_since_ms is active */
    long         wait_net_since_ms; /* when REST_PHASE_WAIT_NET began */
    int          cycles;            /* completed wake cycles (or probe wakes) */
    int          probe_woke;        /* REST_MODE_PROBE: wake already reported for this sleep */
} rest_sm_t;

void          rest_sm_init(rest_sm_t *sm, rest_mode_t mode, long now_ms);
void          rest_sm_touch(rest_sm_t *sm, long now_ms);
rest_action_t rest_sm_step(rest_sm_t *sm, int pstate, int net_ready, long now_ms);
/* Returns 1 while the process must perform ZERO /data filesystem I/O (parked
 * for Rest Mode or waiting for post-wake network), 0 when awake and active. */
int           rest_sm_disk_silent(const rest_sm_t *sm);
const char   *rest_phase_name(rest_phase_t phase);
const char   *rest_power_name(int pstate);

/* Post-wake notification deferral: waits for a signed-in foreground/initial
 * user plus WAKE_TOAST_SETTLE_MS so SceShellUI/XMB is ready to display toasts,
 * and retries boundedly if sceKernelSendNotificationRequest returns non-zero. */
#define WAKE_TOAST_SETTLE_MS  2500
#define WAKE_TOAST_RETRY_MS   2000
#define WAKE_TOAST_MAX_TRIES     4

typedef struct {
    int  armed;          /* toast waiting to be delivered */
    int  user_seen;      /* signed-in user detected; settle timer active */
    int  tries;          /* failed notify() attempts so far */
    long ready_at_ms;    /* earliest monotonic ms to call notify() */
} wake_toast_t;

void wake_toast_arm(wake_toast_t *wt, long now_ms);
void wake_toast_cancel(wake_toast_t *wt);
int  wake_toast_poll(wake_toast_t *wt, int user_ready, long now_ms);
void wake_toast_result(wake_toast_t *wt, int rc, long now_ms);

#endif
