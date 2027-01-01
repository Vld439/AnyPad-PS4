#include "rest_sm.h"

#include <string.h>

void rest_sm_init(rest_sm_t *sm, rest_mode_t mode, long now_ms)
{
    memset(sm, 0, sizeof *sm);
    sm->mode = mode;
    sm->phase = REST_PHASE_RUNNING;
    sm->last_tick_ms = now_ms;
    sm->has_tick = 1;
}

void rest_sm_touch(rest_sm_t *sm, long now_ms)
{
    sm->last_tick_ms = now_ms;
    sm->has_tick = 1;
}

const char *rest_phase_name(rest_phase_t phase)
{
    switch (phase) {
    case REST_PHASE_RUNNING:  return "RUNNING";
    case REST_PHASE_PARKED:   return "PARKED";
    case REST_PHASE_WAIT_NET: return "WAIT_NET";
    case REST_PHASE_EXITING:  return "EXITING";
    default:                  return "UNKNOWN";
    }
}

const char *rest_power_name(int pstate)
{
    switch (pstate) {
    case POWER_WORKING:       return "WORKING";
    case POWER_GOING_TO_REST: return "SUSPEND_ON_GOING";
    case POWER_IN_REST:       return "MAIN_ON_STANDBY";
    default:                  return "UNKNOWN";
    }
}

int rest_sm_disk_silent(const rest_sm_t *sm)
{
    if (sm->phase == REST_PHASE_WAIT_NET) return 1;
    if (sm->phase == REST_PHASE_PARKED)
        return !(sm->mode == REST_MODE_PROBE && sm->probe_woke);
    return 0;
}

rest_action_t rest_sm_step(rest_sm_t *sm, int pstate, int net_ready, long now_ms)
{
    switch (sm->phase) {
    case REST_PHASE_EXITING:
        return REST_ACT_NONE;

    case REST_PHASE_RUNNING:
        if (pstate == POWER_GOING_TO_REST || pstate == POWER_IN_REST) {
            sm->last_tick_ms = now_ms;
            sm->has_tick = 1;
            if (sm->mode == REST_MODE_EXIT) {
                sm->phase = REST_PHASE_EXITING;
                return REST_ACT_EXIT;
            }
            sm->phase = REST_PHASE_PARKED;
            sm->working_seen = 0;
            sm->probe_woke = 0;
            return REST_ACT_TEARDOWN;
        }
        /* Belt-and-suspenders: if the OS froze this process across suspend
         * without us observing 500/300, a >=15 s monotonic jump between
         * running ticks implies we just woke with potentially dead handles. */
        if (sm->mode != REST_MODE_EXIT && sm->has_tick &&
            pstate == POWER_WORKING && now_ms - sm->last_tick_ms >= REST_FREEZE_GAP_MS) {
            sm->last_tick_ms = now_ms;
            sm->phase = REST_PHASE_PARKED;
            sm->working_seen = 1;
            sm->working_since_ms = now_ms;
            sm->probe_woke = 0;
            return REST_ACT_TEARDOWN;
        }
        sm->last_tick_ms = now_ms;
        sm->has_tick = 1;
        return REST_ACT_NONE;

    case REST_PHASE_PARKED:
        sm->last_tick_ms = now_ms;
        sm->has_tick = 1;
        if (pstate != POWER_WORKING) {
            sm->working_seen = 0;
            if (sm->mode == REST_MODE_PROBE && sm->probe_woke &&
                (pstate == POWER_GOING_TO_REST || pstate == POWER_IN_REST)) {
                sm->probe_woke = 0;
                return REST_ACT_PROBE_SLEEP;
            }
            return REST_ACT_NONE;
        }
        if (sm->mode == REST_MODE_PROBE && sm->probe_woke) {
            return REST_ACT_NONE;
        }
        if (!sm->working_seen) {
            sm->working_seen = 1;
            sm->working_since_ms = now_ms;
            return REST_ACT_NONE;
        }
        if (now_ms - sm->working_since_ms < REST_WAKE_SETTLE_MS) {
            return REST_ACT_NONE;
        }
        if (sm->mode == REST_MODE_PROBE) {
            sm->probe_woke = 1;
            sm->cycles++;
            return REST_ACT_PROBE_WAKE;
        }
        sm->working_seen = 0;
        if (net_ready) {
            sm->phase = REST_PHASE_RUNNING;
            sm->cycles++;
            return REST_ACT_REINIT;
        }
        sm->phase = REST_PHASE_WAIT_NET;
        sm->wait_net_since_ms = now_ms;
        return REST_ACT_NONE;

    case REST_PHASE_WAIT_NET:
        sm->last_tick_ms = now_ms;
        sm->has_tick = 1;
        if (pstate == POWER_GOING_TO_REST || pstate == POWER_IN_REST) {
            sm->phase = REST_PHASE_PARKED;
            sm->working_seen = 0;
            return REST_ACT_NONE;
        }
        if (pstate == POWER_WORKING &&
            (net_ready || now_ms - sm->wait_net_since_ms >= REST_NET_TIMEOUT_MS)) {
            sm->phase = REST_PHASE_RUNNING;
            sm->cycles++;
            return REST_ACT_REINIT;
        }
        return REST_ACT_NONE;
    }
    return REST_ACT_NONE;
}

void wake_toast_arm(wake_toast_t *wt, long now_ms)
{
    (void)now_ms;
    memset(wt, 0, sizeof *wt);
    wt->armed = 1;
}

void wake_toast_cancel(wake_toast_t *wt)
{
    memset(wt, 0, sizeof *wt);
}

int wake_toast_poll(wake_toast_t *wt, int user_ready, long now_ms)
{
    if (!wt->armed) return 0;
    if (!user_ready) {
        wt->user_seen = 0;
        return 0;
    }
    if (!wt->user_seen) {
        wt->user_seen = 1;
        wt->ready_at_ms = now_ms + WAKE_TOAST_SETTLE_MS;
        return 0;
    }
    return now_ms >= wt->ready_at_ms;
}

void wake_toast_result(wake_toast_t *wt, int rc, long now_ms)
{
    if (!wt->armed) return;
    if (rc == 0) {
        wt->armed = 0;
        return;
    }
    if (++wt->tries >= WAKE_TOAST_MAX_TRIES) {
        wt->armed = 0;
        return;
    }
    wt->ready_at_ms = now_ms + WAKE_TOAST_RETRY_MS;
}
