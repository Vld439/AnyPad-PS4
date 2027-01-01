/* Power / Rest Mode state machine transitions:
 *   - legacy REST_MODE_EXIT
 *   - normal survive-and-reinit (single cycle, fast net, offline timeout,
 *     flicker/UNKNOWN immunity, abort back to rest during WAIT_NET,
 *     multi-cycle endurance, freeze-gap fallback + touch suppression)
 *   - Phase 0 REST_MODE_PROBE (park without re-init, multi-cycle wake reports)
 */
#include "../src/rest_sm.h"

#include <stdio.h>
#include <string.h>

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static void test_legacy_exit_mode(void)
{
    rest_sm_t sm;

    printf("rest_sm: legacy exit mode\n");
    rest_sm_init(&sm, REST_MODE_EXIT, 1000);
    CHECK(sm.phase == REST_PHASE_RUNNING);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 1, 1200) == REST_ACT_NONE);
    CHECK(rest_sm_step(&sm, POWER_UNKNOWN, 1, 1400) == REST_ACT_NONE);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 1, 30000) == REST_ACT_NONE); /* no freeze-gap exit */
    CHECK(rest_sm_step(&sm, POWER_GOING_TO_REST, 1, 30200) == REST_ACT_EXIT);
    CHECK(sm.phase == REST_PHASE_EXITING);
    CHECK(rest_sm_step(&sm, POWER_IN_REST, 0, 30400) == REST_ACT_NONE);

    rest_sm_init(&sm, REST_MODE_EXIT, 0);
    CHECK(rest_sm_step(&sm, POWER_IN_REST, 0, 200) == REST_ACT_EXIT);
}

static void test_survive_normal_cycle(void)
{
    rest_sm_t sm;

    printf("rest_sm: survive single cycle (500 -> 300 -> 1000, silent park + net + reinit)\n");
    rest_sm_init(&sm, REST_MODE_SURVIVE, 1000);
    CHECK(rest_sm_disk_silent(&sm) == 0);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 1, 1200) == REST_ACT_NONE);
    CHECK(rest_sm_step(&sm, POWER_UNKNOWN, 1, 1400) == REST_ACT_NONE);
    CHECK(sm.phase == REST_PHASE_RUNNING && rest_sm_disk_silent(&sm) == 0);

    /* Real Orbis Rest Mode order: 1000 (WORKING) -> 500 (MAIN_ON_STANDBY) -> 300 (SUSPEND_ON_GOING) */
    CHECK(rest_sm_step(&sm, POWER_IN_REST, 1, 1600) == REST_ACT_TEARDOWN);
    CHECK(sm.phase == REST_PHASE_PARKED && rest_sm_disk_silent(&sm) == 1);
    CHECK(rest_sm_step(&sm, POWER_IN_REST, 0, 2100) == REST_ACT_NONE);
    CHECK(rest_sm_step(&sm, POWER_GOING_TO_REST, 0, 2600) == REST_ACT_NONE);
    CHECK(rest_sm_disk_silent(&sm) == 1);

    /* Wake: POWER_WORKING begins at t=10000, needs REST_WAKE_SETTLE_MS (2000 ms) */
    CHECK(rest_sm_step(&sm, POWER_WORKING, 0, 10000) == REST_ACT_NONE);
    CHECK(sm.phase == REST_PHASE_PARKED && rest_sm_disk_silent(&sm) == 1);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 0, 11500) == REST_ACT_NONE);
    CHECK(sm.phase == REST_PHASE_PARKED && rest_sm_disk_silent(&sm) == 1);

    /* Settled at t=12000, but network not ready yet -> WAIT_NET (still disk-silent) */
    CHECK(rest_sm_step(&sm, POWER_WORKING, 0, 12000) == REST_ACT_NONE);
    CHECK(sm.phase == REST_PHASE_WAIT_NET && rest_sm_disk_silent(&sm) == 1);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 0, 13000) == REST_ACT_NONE);
    CHECK(sm.phase == REST_PHASE_WAIT_NET && rest_sm_disk_silent(&sm) == 1);

    /* Network arrives at t=13500 -> REINIT and back to RUNNING (disk active) */
    CHECK(rest_sm_step(&sm, POWER_WORKING, 1, 13500) == REST_ACT_REINIT);
    CHECK(sm.phase == REST_PHASE_RUNNING && rest_sm_disk_silent(&sm) == 0);
    CHECK(sm.cycles == 1);
}

static void test_survive_fast_network_and_offline_timeout(void)
{
    rest_sm_t sm;

    printf("rest_sm: fast network skips WAIT_NET; offline console times out cleanly\n");
    /* Fast network already up when settle completes */
    rest_sm_init(&sm, REST_MODE_SURVIVE, 0);
    CHECK(rest_sm_step(&sm, POWER_IN_REST, 0, 500) == REST_ACT_TEARDOWN);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 1, 1000) == REST_ACT_NONE);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 1, 1000 + REST_WAKE_SETTLE_MS - 1) == REST_ACT_NONE);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 1, 1000 + REST_WAKE_SETTLE_MS) == REST_ACT_REINIT);
    CHECK(sm.phase == REST_PHASE_RUNNING && sm.cycles == 1);

    /* Offline console: network never comes up -> proceeds after REST_NET_TIMEOUT_MS */
    CHECK(rest_sm_step(&sm, POWER_GOING_TO_REST, 0, 5000) == REST_ACT_TEARDOWN);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 0, 6000) == REST_ACT_NONE);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 0, 6000 + REST_WAKE_SETTLE_MS) == REST_ACT_NONE);
    CHECK(sm.phase == REST_PHASE_WAIT_NET);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 0, 6000 + REST_WAKE_SETTLE_MS + REST_NET_TIMEOUT_MS - 1) == REST_ACT_NONE);
    CHECK(sm.phase == REST_PHASE_WAIT_NET);
    /* POWER_UNKNOWN holds off offline re-init until WORKING returns */
    CHECK(rest_sm_step(&sm, POWER_UNKNOWN, 0, 6000 + REST_WAKE_SETTLE_MS + REST_NET_TIMEOUT_MS + 500) == REST_ACT_NONE);
    CHECK(sm.phase == REST_PHASE_WAIT_NET);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 0, 6000 + REST_WAKE_SETTLE_MS + REST_NET_TIMEOUT_MS + 1000) == REST_ACT_REINIT);
    CHECK(sm.phase == REST_PHASE_RUNNING && sm.cycles == 2);
}

static void test_flicker_and_abort_during_wait_net(void)
{
    rest_sm_t sm;

    printf("rest_sm: glitch/flicker immunity and return-to-rest during WAIT_NET\n");
    rest_sm_init(&sm, REST_MODE_SURVIVE, 100);
    CHECK(rest_sm_step(&sm, POWER_GOING_TO_REST, 1, 300) == REST_ACT_TEARDOWN);

    /* Brief WORKING flicker (1 s) then back to IN_REST must reset settle timer */
    CHECK(rest_sm_step(&sm, POWER_WORKING, 1, 1000) == REST_ACT_NONE);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 1, 2000) == REST_ACT_NONE);
    CHECK(rest_sm_step(&sm, POWER_IN_REST, 0, 2500) == REST_ACT_NONE);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 1, 3000) == REST_ACT_NONE);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 1, 4500) == REST_ACT_NONE); /* only 1.5 s since 3000 */
    CHECK(sm.phase == REST_PHASE_PARKED);
    /* UNKNOWN resets settle timer too */
    CHECK(rest_sm_step(&sm, POWER_UNKNOWN, 1, 4600) == REST_ACT_NONE);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 0, 5000) == REST_ACT_NONE);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 0, 7000) == REST_ACT_NONE);
    CHECK(sm.phase == REST_PHASE_WAIT_NET);

    /* Console goes back to Rest Mode during WAIT_NET -> PARKED with NO extra teardown */
    CHECK(rest_sm_step(&sm, POWER_GOING_TO_REST, 0, 8000) == REST_ACT_NONE);
    CHECK(sm.phase == REST_PHASE_PARKED);
    CHECK(sm.cycles == 0);
}

static void test_multi_cycle_and_freeze_gap(void)
{
    rest_sm_t sm;
    long t = 1000;
    int i;

    printf("rest_sm: 10 consecutive cycles and freeze-gap fallback\n");
    rest_sm_init(&sm, REST_MODE_SURVIVE, t);
    for (i = 1; i <= 10; i++) {
        t += 500;
        CHECK(rest_sm_step(&sm, POWER_IN_REST, 1, t) == REST_ACT_TEARDOWN);
        t += 1000;
        CHECK(rest_sm_step(&sm, POWER_GOING_TO_REST, 0, t) == REST_ACT_NONE);
        t += 5000;
        CHECK(rest_sm_step(&sm, POWER_WORKING, 0, t) == REST_ACT_NONE);
        t += REST_WAKE_SETTLE_MS;
        CHECK(rest_sm_step(&sm, POWER_WORKING, 0, t) == REST_ACT_NONE);
        CHECK(sm.phase == REST_PHASE_WAIT_NET);
        t += 1000;
        CHECK(rest_sm_step(&sm, POWER_WORKING, 1, t) == REST_ACT_REINIT);
        CHECK(sm.phase == REST_PHASE_RUNNING && sm.cycles == i);
        rest_sm_touch(&sm, t + 5000); /* slow init does not trigger freeze gap */
        t += 5200;
        CHECK(rest_sm_step(&sm, POWER_WORKING, 1, t) == REST_ACT_NONE);
    }

    /* Sudden >=15 s monotonic jump in RUNNING -> freeze-gap teardown + settle + reinit */
    t += REST_FREEZE_GAP_MS;
    CHECK(rest_sm_step(&sm, POWER_WORKING, 1, t) == REST_ACT_TEARDOWN);
    CHECK(sm.phase == REST_PHASE_PARKED);
    t += REST_WAKE_SETTLE_MS;
    CHECK(rest_sm_step(&sm, POWER_WORKING, 1, t) == REST_ACT_REINIT);
    CHECK(sm.phase == REST_PHASE_RUNNING && sm.cycles == 11);
}

static void test_phase0_probe_mode(void)
{
    rest_sm_t sm;

    printf("rest_sm: Phase 0 probe mode silent-parks and wakes cleanly across multiple cycles\n");
    rest_sm_init(&sm, REST_MODE_PROBE, 0);
    CHECK(rest_sm_disk_silent(&sm) == 0);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 1, 200) == REST_ACT_NONE);
    CHECK(rest_sm_step(&sm, POWER_IN_REST, 1, 400) == REST_ACT_TEARDOWN);
    CHECK(sm.phase == REST_PHASE_PARKED && rest_sm_disk_silent(&sm) == 1);
    CHECK(rest_sm_step(&sm, POWER_GOING_TO_REST, 0, 1000) == REST_ACT_NONE);
    CHECK(rest_sm_disk_silent(&sm) == 1);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 1, 5000) == REST_ACT_NONE);
    CHECK(rest_sm_disk_silent(&sm) == 1);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 1, 5000 + REST_WAKE_SETTLE_MS) == REST_ACT_PROBE_WAKE);
    CHECK(sm.phase == REST_PHASE_PARKED && sm.cycles == 1 && rest_sm_disk_silent(&sm) == 0);
    /* Stays parked & awake (disk logging/stop flag active) and does NOT repeat wake or re-init */
    CHECK(rest_sm_step(&sm, POWER_WORKING, 1, 9000) == REST_ACT_NONE);
    CHECK(sm.phase == REST_PHASE_PARKED && sm.cycles == 1 && rest_sm_disk_silent(&sm) == 0);
    /* Second rest/wake cycle emits REST_ACT_PROBE_SLEEP to re-enter silent park */
    CHECK(rest_sm_step(&sm, POWER_IN_REST, 0, 12000) == REST_ACT_PROBE_SLEEP);
    CHECK(sm.phase == REST_PHASE_PARKED && rest_sm_disk_silent(&sm) == 1);
    CHECK(rest_sm_step(&sm, POWER_GOING_TO_REST, 0, 13000) == REST_ACT_NONE);
    CHECK(rest_sm_disk_silent(&sm) == 1);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 0, 20000) == REST_ACT_NONE);
    CHECK(rest_sm_step(&sm, POWER_WORKING, 0, 20000 + REST_WAKE_SETTLE_MS) == REST_ACT_PROBE_WAKE);
    CHECK(sm.phase == REST_PHASE_PARKED && sm.cycles == 2 && rest_sm_disk_silent(&sm) == 0);

    /* Name helpers */
    CHECK(strcmp(rest_phase_name(REST_PHASE_RUNNING), "RUNNING") == 0);
    CHECK(strcmp(rest_phase_name(REST_PHASE_PARKED), "PARKED") == 0);
    CHECK(strcmp(rest_phase_name(REST_PHASE_WAIT_NET), "WAIT_NET") == 0);
    CHECK(strcmp(rest_power_name(POWER_WORKING), "WORKING") == 0);
    CHECK(strcmp(rest_power_name(POWER_GOING_TO_REST), "SUSPEND_ON_GOING") == 0);
    CHECK(strcmp(rest_power_name(POWER_IN_REST), "MAIN_ON_STANDBY") == 0);
    CHECK(strcmp(rest_power_name(POWER_UNKNOWN), "UNKNOWN") == 0);
}

static void test_wake_toast(void)
{
    wake_toast_t wt;

    printf("rest_sm: wake_toast waits for signed-in user + ShellUI settle and retries on error\n");
    wake_toast_arm(&wt, 1000);
    CHECK(wt.armed == 1);
    /* No signed-in user yet -> never fires */
    CHECK(wake_toast_poll(&wt, 0, 1000) == 0);
    CHECK(wake_toast_poll(&wt, 0, 10000) == 0);

    /* User signs in at t=12000 -> waits WAKE_TOAST_SETTLE_MS (2500 ms) */
    CHECK(wake_toast_poll(&wt, 1, 12000) == 0);
    CHECK(wake_toast_poll(&wt, 1, 12000 + WAKE_TOAST_SETTLE_MS - 1) == 0);

    /* User signs out before settle finishes -> timer resets */
    CHECK(wake_toast_poll(&wt, 0, 14000) == 0);
    CHECK(wake_toast_poll(&wt, 1, 15000) == 0);
    CHECK(wake_toast_poll(&wt, 1, 15000 + WAKE_TOAST_SETTLE_MS - 1) == 0);
    CHECK(wake_toast_poll(&wt, 1, 15000 + WAKE_TOAST_SETTLE_MS) == 1);

    /* Non-zero notify rc -> retries after WAKE_TOAST_RETRY_MS up to WAKE_TOAST_MAX_TRIES */
    wake_toast_result(&wt, -1, 17500);
    CHECK(wt.armed == 1 && wt.tries == 1);
    CHECK(wake_toast_poll(&wt, 1, 17500 + WAKE_TOAST_RETRY_MS - 1) == 0);
    CHECK(wake_toast_poll(&wt, 1, 17500 + WAKE_TOAST_RETRY_MS) == 1);

    /* Success (rc == 0) disarms cleanly */
    wake_toast_result(&wt, 0, 19500);
    CHECK(wt.armed == 0);
    CHECK(wake_toast_poll(&wt, 1, 25000) == 0);

    /* Bounded max tries: stops after WAKE_TOAST_MAX_TRIES consecutive failures */
    wake_toast_arm(&wt, 30000);
    CHECK(wake_toast_poll(&wt, 1, 30000) == 0);
    CHECK(wake_toast_poll(&wt, 1, 30000 + WAKE_TOAST_SETTLE_MS) == 1);
    wake_toast_result(&wt, -1, 32500);
    wake_toast_result(&wt, -1, 34500);
    wake_toast_result(&wt, -1, 36500);
    CHECK(wt.armed == 1 && wt.tries == 3);
    wake_toast_result(&wt, -1, 38500);
    CHECK(wt.armed == 0 && wt.tries == WAKE_TOAST_MAX_TRIES);

    /* Cancel disarms immediately (e.g. entering rest mode again before sign-in) */
    wake_toast_arm(&wt, 40000);
    wake_toast_cancel(&wt);
    CHECK(wt.armed == 0 && wake_toast_poll(&wt, 1, 50000) == 0);
}

int main(void)
{
    test_legacy_exit_mode();
    test_survive_normal_cycle();
    test_survive_fast_network_and_offline_timeout();
    test_flicker_and_abort_during_wait_net();
    test_multi_cycle_and_freeze_gap();
    test_phase0_probe_mode();
    test_wake_toast();
    printf(g_fail ? "test_rest_sm: %d FAILED\n" : "all rest_sm checks passed\n", g_fail);
    return g_fail != 0;
}
