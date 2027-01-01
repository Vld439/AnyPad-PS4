/* AnyPad PS4 -- other controllers on the PlayStation 4.
 *
 * Pads from other consoles and brands appear to games as DualShock 4
 * controllers. Two ways in:
 *
 *   usb_pad.c   pads on the console's USB ports (Xbox 360, Xbox One, HID)
 *   netpad.c    a phone or PC on the local network reading a pad (paired
 *               to it by Bluetooth, or plugged into it) and sending it here
 *   profiles.c  each controller's reports
 *   ps4_vpad.c  the virtual DualShock 4 each pad drives
 *   web.c       the menu: a page on port 8095
 *
 * The console's own Bluetooth radio and Sony's own pads are the system's:
 * AnyPad does not touch them.
 *
 * Stability comes first. It only touches what it created: its own virtual
 * pads, the USB interfaces it claimed, its own files under /data/anypad.
 * When something it depends on fails, it says so (log, notification, the
 * menu) and stays out of the way instead of retrying forever.
 *
 * The menu is started first, before anything that can fail, so that it is
 * there to explain a failure. It is a web page: from a phone or a PC at the
 * address the start-up notification gives, or on the console from the
 * media row.
 *
 * Stopping: the menu's button, or create /data/anypad/stop. It releases its
 * pads, removes its virtual pads, puts back its credentials, and exits. It
 * does the same by itself when the console starts going to rest mode (read
 * from SceSystemStateMgrInfo), so nothing of it is left half-way across a
 * sleep.
 */
#include "lock.h"
#include "log.h"
#include "netinfo.h"
#include "netpad.h"
#include "ps4_apps.h"
#include "ps4_power.h"
#include "ps4_sysinfo.h"
#include "ps4_ui.h"
#include "rest_sm.h"
#include "bt_pad.h"
#include "bt_proto.h"
#include "ps4_vpad.h"
#include "usb_pad.h"
#include "util.h"
#include "version.h"
#include "web.h"

#include <sys/stat.h>
#include <sys/syscall.h>

#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define STATE_DIR       "/data/anypad"
#define LOG_PATH        STATE_DIR "/anypad.log"
#define LOCK_PATH       STATE_DIR "/anypad.lock"
#define STOP_FLAG       STATE_DIR "/stop"
#define NO_ICON_FLAG    STATE_DIR "/no_icon"        /* do not put AnyPad in the media row */
#define VPAD_TEST_FLAG  STATE_DIR "/vpad_test"      /* one idle virtual pad on slot 0, to test them alone */
#define RM_ICON_FLAG    STATE_DIR "/remove_icon"    /* take it out, once */
#define BT_FLAG         STATE_DIR "/bt"             /* pads over the console's Bluetooth, opt-in */
#define REST_PROBE_FLAG STATE_DIR "/rest_probe"     /* Phase 0: park without re-init, log heartbeats */
#define REST_PROBE_LOG  STATE_DIR "/rest_probe.log" /* fsync'd Phase 0 survival probe log */
#define REST_EXIT_FLAG  STATE_DIR "/rest_exit"      /* legacy: exit process on rest mode */

/* Findable in the binary: strings AnyPad-PS4-*.elf | grep anypad-version */
/* The commit the ELF was built from, written by tools/build-elf-ps4-docker.sh. */
#if defined(__has_include)
#if __has_include("build_id.h")
#include "build_id.h"
#endif
#endif
#ifndef ANYPAD_BUILD_ID
#define ANYPAD_BUILD_ID "unknown"
#endif

static const char g_version_tag[] __attribute__((used)) = "anypad-version " ANYPAD_VERSION;

static volatile sig_atomic_t g_stop;
static volatile int g_web_stop;         /* the menu's stop button */

static web_t *g_web;
static usb_pad_mgr_t *g_usb_pads;
static bt_pad_mgr_t *g_bt_pads;         /* only while the Bluetooth option is on */
static int g_vpad_test;                 /* VPAD_TEST_FLAG was there */
static int g_vpad_ok;                   /* virtual pads are possible */
static char g_net_url[64];              /* the network controller's page, for the menu */
static int g_net_up;                    /* the network controller is being served */

/* The console's language decides the texts: Spanish, or English for any other. */
static int g_spanish = 1;
#define TR(es, en) (g_spanish ? (es) : (en))

/* ---- virtual pads follow the controllers ---------------------------------- */

static void on_usb_feed(int slot, const pad_state *st)
{
    if (vpad_live(slot)) vpad_update(slot, st);
}

static int on_usb_attach(int preferred_slot, const char *name)
{
    int slot = -1, s;

    if (preferred_slot >= 0 && preferred_slot < MAX_PADS && vpad_add(preferred_slot)) {
        slot = preferred_slot;
    } else {
        for (s = MAX_PADS - 1; s >= 0; s--) {
            if (vpad_add(s)) {
                slot = s;
                break;
            }
        }
    }
    if (slot < 0) {
        log_line("usb_pad: cannot attach %s: every virtual pad slot is in use", name);
        return -1;
    }
    vpad_label(slot, name);
    log_line("usb_pad: attached %s to slot %d%s", name, slot,
             slot != preferred_slot ? " (preferred slot busy)" : "");
    return slot;
}

static void on_usb_detach(int slot)
{
    log_line("usb_pad: detached slot %d", slot);
    vpad_remove(slot);
}

/* ---- Bluetooth (opt-in) ---------------------------------------------------- */

/* The pad's slot was reserved by bt_pad itself (vpad_add); here it only gets
 * its name, as the USB path labels a pad it reserved. */
static void on_bt_attach(int slot, const char *name)
{
    log_line("bt_pad: attached %s to slot %d", name, slot);
    vpad_label(slot, name);
}

static void on_bt_detach(int slot)
{
    log_line("bt_pad: detached slot %d", slot);
    vpad_remove(slot);
}

/* ---- what the console asks of each pad ------------------------------------- */

/* Rumble and light bar: the virtual pad is asked every few ms and the answer is
 * passed to whichever pad drives that slot, USB or Bluetooth. The Bluetooth
 * side is sent only when it changes (it has its own heartbeat); the USB side
 * decides for itself, because some pads need their rumble repeated. */
#define REMOTE_EVERY_MS 10

static pad_output sent[MAX_PADS];

static void remote_output(long now)
{
    static long last;
    int slot;

    if (now - last < REMOTE_EVERY_MS) return;
    last = now;
    for (slot = 0; slot < MAX_PADS; slot++) {
        pad_output out;
        int changed;

        memset(&out, 0, sizeof out);
        if (!vpad_live(slot) || !vpad_remote(slot, &out)) {
            memset(&sent[slot], 0, sizeof sent[slot]);
            continue;
        }
        changed = memcmp(&sent[slot], &out, sizeof out) != 0;
        sent[slot] = out;
        if (g_usb_pads) usb_pad_output(g_usb_pads, slot, &out);
        if (changed && g_bt_pads) bt_pad_output(g_bt_pads, slot, &out);
    }
}

/* Starts or stops the module to match the flag the menu writes. The kernel
 * patch and the driver registrations live only while it runs. A failed start
 * is tried again in a while, not every second (bt_pad_init logs why). */
#define BT_RETRY_MS 10000

/* The family of pads to ask the driver for: the flag file's own line, or the
 * default one when it says nothing (the menu just creates it empty). The name
 * is kept in g_bt_family for the page. */
static char g_bt_family[16] = "sony";
static long g_bt_next_try;
static int g_bt_said;

static void bt_reset_backoff(void)
{
    g_bt_next_try = 0;
    g_bt_said = 0;
}

static const bt_family *bt_family_wanted(void)
{
    static const bt_family *said_unknown;
    char name[24] = "";
    const bt_family *fam;
    FILE *f = fopen(BT_FLAG, "r");

    if (f) {
        if (!fgets(name, sizeof name, f)) name[0] = '\0';
        fclose(f);
        name[strcspn(name, "\r\n")] = '\0';
    }
    fam = bt_family_find(name);
    if (fam || !name[0]) fam = fam ? fam : bt_family_default();
    else {
        /* A name this build does not know: say it once, use the default. */
        if (said_unknown != bt_family_default()) {
            said_unknown = bt_family_default();
            log_line("bt_pad: unknown family \"%s\", using %s", name, bt_family_default()->name);
        }
        fam = bt_family_default();
    }
    snprintf(g_bt_family, sizeof g_bt_family, "%s", fam->name);
    return fam;
}

static void bt_apply(void)
{
    long now = now_ms();
    int want = access(BT_FLAG, F_OK) == 0;

    if (!want) {
        g_bt_next_try = 0;
        g_bt_said = 0;
        if (g_bt_pads) {
            bt_pad_close(g_bt_pads);
            g_bt_pads = NULL;
            log_line("bt_pad: off");
        }
        return;
    }
    /* Another family was picked: stop the one running and start the new one. */
    {
        const bt_family *fam = bt_family_wanted();

        if (g_bt_pads && strcmp(bt_pad_family(g_bt_pads), fam->name) != 0) {
            bt_pad_close(g_bt_pads);
            g_bt_pads = NULL;
            log_line("bt_pad: family %s, starting over", fam->name);
        }
        if (g_bt_pads || now < g_bt_next_try) return;

        g_bt_pads = bt_pad_init(fam, on_usb_feed, on_bt_attach, on_bt_detach);
    }
    if (g_bt_pads) {
        log_line("bt_pad: on");
        return;
    }
    g_bt_next_try = now + BT_RETRY_MS;
    if (!g_bt_said) {
        g_bt_said = 1;
        notify(TR("AnyPad PS4: no se pudo abrir el Bluetooth.\nVer el log",
                  "AnyPad PS4: could not start Bluetooth.\nSee the log"));
    }
}

/* The menu's option. The flag is what the module follows, so the change
 * happens in the main loop like any other. */
static int web_bt_get(void)
{
    return g_bt_pads != NULL;
}

static const char *web_bt_family_get(void)
{
    return g_bt_family;
}

static int web_bt_family_set(const char *name)
{
    FILE *f;

    if (!bt_family_find(name)) return 0;
    /* A name only means something while the option is on; the file is what
     * the main loop reads, so write it there. */
    if (access(BT_FLAG, F_OK) != 0) return 1;
    f = fopen(BT_FLAG, "w");
    if (!f) return 0;
    fprintf(f, "%s\n", name);
    fclose(f);
    return 1;
}

/* The menu's test: buzz and light the Bluetooth pads for a moment. */
static int web_bt_test(int strong, int weak, int r, int g, int b, long ms)
{
    pad_output o;

    if (!g_bt_pads) return 0;
    o.strong = (uint8_t)(strong < 0 ? 0 : strong > 255 ? 255 : strong);
    o.weak = (uint8_t)(weak < 0 ? 0 : weak > 255 ? 255 : weak);
    o.r = (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r);
    o.g = (uint8_t)(g < 0 ? 0 : g > 255 ? 255 : g);
    o.b = (uint8_t)(b < 0 ? 0 : b > 255 ? 255 : b);
    o.player = 0;
    return bt_pad_test(g_bt_pads, &o, ms);
}

static int web_bt_set(int on)
{
    if (on) {
        FILE *f = fopen(BT_FLAG, "w");
        if (!f) return 0;
        fclose(f);
    } else {
        unlink(BT_FLAG);
    }
    return 1;
}

static int disconnect_slot(int slot, const char *source);

/* The menu's PS button: the same as holding PS on that pad. */
#define PS_HOLD_MS 700
static int web_press_ps(int slot)
{
    return g_vpad_ok && vpad_press_ps(slot, PS_HOLD_MS);
}

static int web_disconnect(int slot)
{
    return disconnect_slot(slot, "web menu");
}

static int web_off_get(int idx, char *label, size_t lmax,
                       char *transport, size_t tmax,
                       uint16_t *vid, uint16_t *pid)
{
    int u = 0;

    if (idx < 0) return 0;
    if (vid) *vid = 0;
    if (pid) *pid = 0;
    if (g_usb_pads) {
        if (usb_pad_get_off(g_usb_pads, idx, label, lmax, vid, pid)) {
            if (transport && tmax > 0) snprintf(transport, tmax, "usb");
            return 1;
        }
        while (usb_pad_get_off(g_usb_pads, u, NULL, 0, NULL, NULL)) u++;
    }
    if (g_bt_pads && bt_pad_get_off(g_bt_pads, idx - u, label, lmax)) {
        if (transport && tmax > 0) snprintf(transport, tmax, "bt");
        return 1;
    }
    return 0;
}

/* Stopping must never hang: if the goodbye takes too long, leave at once;
 * the kernel frees what is left. */
#define T_STOP_MAX_S 10
static void on_stop_timeout(int sig)
{
    (void)sig;
    _exit(0);
}

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void check_flags(long now, int running)
{
    static long last_second;

    if (now / 1000 == last_second) return;
    last_second = now / 1000;
    if (access(STOP_FLAG, F_OK) == 0) {
        unlink(STOP_FLAG);
        g_stop = 1;
    }
    lock_keepalive();                   /* "still here", so a second copy keeps off */
    if (running && g_vpad_ok) bt_apply(); /* the menu's Bluetooth option, when it changes */
}

/* Unified controller disconnect used by BOTH the PS4's native "Turn Off
 * Device" menu (detected via klog/InsertData in ps4_vpad.c) and the Web UI
 * POST /api/disconnect?slot=N button. Cleans up rumble, detaches the owning
 * transport cleanly, removes the virtual DS4, logs the outcome, and notifies. */
static int disconnect_slot(int slot, const char *source)
{
    char label[40] = "";
    const char *transport = NULL;
    const char *name;
    int had_vpad;
    usb_disconnect_result usb = USB_DISCONNECT_NONE;

    if (!g_vpad_ok || slot < 0 || slot >= MAX_PADS) {
        log_line("disconnect (%s): invalid slot %d (vpad_ok=%d)", source, slot, g_vpad_ok);
        return 0;
    }
    had_vpad = vpad_get(slot, label, sizeof label, NULL);
    memset(&sent[slot], 0, sizeof sent[slot]);

    if (g_usb_pads) usb = usb_pad_disconnect_slot(g_usb_pads, slot);
    if (usb) {
        transport = "usb";
    } else if (g_bt_pads && bt_pad_disconnect_slot(g_bt_pads, slot)) {
        transport = "bt";
    } else if (netpad_disconnect_slot(slot)) {
        transport = "netpad";
        vpad_remove(slot);
    } else if (had_vpad) {
        transport = "vpad";
        vpad_remove(slot);
    } else {
        log_line("disconnect (%s): slot %d (P%d) has no active controller", source, slot, slot + 1);
        return 0;
    }

    name = label[0] ? label : TR("Mando", "Controller");
    log_line("disconnect (%s): slot %d (P%d, '%s', transport=%s) -> ok",
             source, slot, slot + 1, name, transport);
    if (usb == USB_DISCONNECT_NOVA_SLEEP) {
        notify(TR("GameSir: se apagará en unos 60 s sin actividad.\nToca Home para reconectar.",
                  "GameSir: Powering off in ~60s if idle.\nTap Home to reconnect."));
    } else if (usb == USB_DISCONNECT_NOVA) {
        notify(TR("AnyPad PS4: DS4 virtual desconectado\nGameSir puede seguir enlazado.\nHome: toque para reconectar, 5 s para apagar.",
                  "AnyPad PS4: Virtual DS4 disconnected\nGameSir may stay linked.\nTap Home to reconnect or hold 5 s to power off."));
    } else if (usb) {
        notify(TR("AnyPad PS4: %s desconectado\nManten Home 5s para apagarlo, o pulsa Home para reconectar",
                  "AnyPad PS4: %s disconnected\nHold Home 5s to power off, or tap Home to reconnect"), name);
    } else if (strcmp(transport, "bt") == 0) {
        notify(TR("AnyPad PS4: %s desconectado\nManten PS/Home para apagarlo, o pulsa PS/Home para reconectar",
                  "AnyPad PS4: %s disconnected\nHold PS/Home to power off, or tap PS/Home to reconnect"), name);
    } else {
        notify(TR("AnyPad PS4: %s desconectado",
                  "AnyPad PS4: %s disconnected"), name);
    }
    return 1;
}

/* ---- Phase 0 Rest Mode survival probe (/data/anypad/rest_probe) ----------- */

#define PROBE_HEARTBEAT_MS 2000
#define SILENT_MEM_MAX     32

typedef struct {
    long         mono_ms;
    long         wall_s;
    int          ps;
    unsigned     raw_ps;
    rest_phase_t phase;
} silent_rec_t;

static unsigned long g_probe_seq;
static long g_probe_last_mono;
static long g_probe_last_wall;
static long g_probe_next_beat;
static int g_probe_last_ps = -1;
static int g_probe_last_phase = -1;

/* Pure-RAM state capture while parked in Rest Mode: zero disk I/O, zero open
 * /data FDs while the console transitions 500 -> 300 -> S3 -> 1000. Flushed
 * to disk only after POWER_WORKING stabilizes on wake. */
static int g_silent_park;
static silent_rec_t g_mem_recs[SILENT_MEM_MAX];
static int g_mem_count;
static int g_mem_overflow;
static unsigned long g_mem_ticks;
static int g_mem_last_ps = -1;
static unsigned g_mem_last_raw = 0xFFFFu;
static int g_mem_last_phase = -1;
static long g_sleep_mono_ms;
static long g_sleep_wall_s;
static long g_sleep_boot_s;

/* Appends one line to REST_PROBE_LOG and fsyncs it immediately so pre-suspend
 * and post-wake records are never lost to stdio buffering. Never called while
 * g_silent_park is set. */
static void probe_log_raw(const char *line)
{
    int fd = open(REST_PROBE_LOG, O_WRONLY | O_CREAT | O_APPEND, 0644);
    size_t len;

    if (fd < 0) return;
    len = strlen(line);
    if (write(fd, line, len) == (ssize_t)len) (void)fsync(fd);
    close(fd);
}

static void probe_event(const char *tag, long now, int ps, unsigned raw_ps,
                        rest_phase_t phase, const char *extra)
{
    char buf[384];
    long wall = (long)time(NULL);
    long boot = lock_boot_time();
    long dt_mono = g_probe_seq ? now - g_probe_last_mono : 0;
    long dt_wall = g_probe_seq ? wall - g_probe_last_wall : 0;

    snprintf(buf, sizeof buf,
             "%s seq=%lu pid=%d mono_ms=%ld dt_mono=%ld wall_s=%ld dt_wall=%ld boot_s=%ld ps=%d(%s) raw=%u phase=%s%s%s\n",
             tag, g_probe_seq++, (int)getpid(), now, dt_mono, wall, dt_wall, boot,
             ps, rest_power_name(ps), raw_ps, rest_phase_name(phase),
             extra && extra[0] ? " " : "", extra ? extra : "");
    g_probe_last_mono = now;
    g_probe_last_wall = wall;
    probe_log_raw(buf);
}

static void probe_tick(long now, int ps, unsigned raw_ps, rest_phase_t phase)
{
    if (g_silent_park) return;
    if (ps != g_probe_last_ps || (int)phase != g_probe_last_phase || now >= g_probe_next_beat) {
        g_probe_last_ps = ps;
        g_probe_last_phase = (int)phase;
        g_probe_next_beat = now + PROBE_HEARTBEAT_MS;
        probe_event("BEAT", now, ps, raw_ps, phase, "");
    }
}

static void silent_mem_record(long now, int ps, unsigned raw_ps, rest_phase_t phase)
{
    g_mem_ticks++;
    if (ps == g_mem_last_ps && raw_ps == g_mem_last_raw && (int)phase == g_mem_last_phase)
        return;
    g_mem_last_ps = ps;
    g_mem_last_raw = raw_ps;
    g_mem_last_phase = (int)phase;
    if (g_mem_count < SILENT_MEM_MAX) {
        silent_rec_t *r = &g_mem_recs[g_mem_count++];
        r->mono_ms = now;
        r->wall_s = (long)time(NULL);
        r->ps = ps;
        r->raw_ps = raw_ps;
        r->phase = phase;
    } else {
        g_mem_overflow++;
    }
}

static void enter_silent_park(long now, int ps, unsigned raw_ps,
                              rest_phase_t phase, rest_mode_t rmode)
{
    g_sleep_mono_ms = now;
    g_sleep_wall_s = (long)time(NULL);
    g_sleep_boot_s = lock_boot_time();
    g_mem_count = 0;
    g_mem_overflow = 0;
    g_mem_ticks = 0;
    g_mem_last_ps = ps;
    g_mem_last_raw = raw_ps;
    g_mem_last_phase = (int)phase;

    log_line("rest: entering zero-IO silent park (pid %d, boot %ld)", (int)getpid(), g_sleep_boot_s);
    if (rmode == REST_MODE_PROBE)
        probe_event("PARK_SILENT", now, ps, raw_ps, phase, "");

    /* Release every /data file descriptor and kernel event-flag handle before
     * SUSPEND_ON_GOING (300) so /user/data can quiesce cleanly into S3. */
    log_close();
    lock_suspend();
    power_close();
    g_silent_park = 1;
}

static void leave_silent_park(rest_mode_t rmode)
{
    int i;

    if (!g_silent_park) return;
    g_silent_park = 0;
    log_open(LOG_PATH);
    log_line("rest: left silent park (ticks=%lu, transitions=%d, overflow=%d, sleep_mono=%ld ms, sleep_wall=%ld s, boot=%ld->%ld)",
             g_mem_ticks, g_mem_count, g_mem_overflow,
             now_ms() - g_sleep_mono_ms, (long)time(NULL) - g_sleep_wall_s,
             g_sleep_boot_s, lock_boot_time());
    for (i = 0; i < g_mem_count; i++) {
        const silent_rec_t *r = &g_mem_recs[i];
        log_line("rest: silent transition[%d] mono=%ld wall=%ld ps=%d(%s) raw=%u phase=%s",
                 i, r->mono_ms, r->wall_s, r->ps, rest_power_name(r->ps),
                 r->raw_ps, rest_phase_name(r->phase));
        if (rmode == REST_MODE_PROBE) {
            char line[320];
            snprintf(line, sizeof line,
                     "MEM_STATE idx=%d pid=%d mono_ms=%ld wall_s=%ld ps=%d(%s) raw=%u phase=%s\n",
                     i, (int)getpid(), r->mono_ms, r->wall_s, r->ps,
                     rest_power_name(r->ps), r->raw_ps, rest_phase_name(r->phase));
            probe_log_raw(line);
        }
    }
}

/* ---- subsystem lifecycle (initial startup, Rest Mode teardown, resume) ---- */

static int g_wait_user_pads;            /* deferring vpad/usb/bt/netpad until sign-in */
static int g_wait_user_resume;          /* 1 when deferred start follows Rest Mode wake */
static int g_wait_user_cycle;           /* wake cycle number for logging */
static long g_last_user_poll;           /* rate-limit user/toast check to 500 ms */
static wake_toast_t g_wake_toast;       /* post-wake toast deferred until user + ShellUI ready */
static char g_wake_toast_msg[256];

static void wake_toast_schedule(long now, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(g_wake_toast_msg, sizeof g_wake_toast_msg, fmt, ap);
    va_end(ap);
    wake_toast_arm(&g_wake_toast, now);
    g_last_user_poll = 0;
}

static void pad_subsystems_start(int is_resume)
{
    /* Without virtual pads there is nothing to connect controllers to. */
    g_vpad_ok = vpad_init();
    if (!g_vpad_ok) {
        notify(TR("AnyPad PS4: no se pueden crear mandos virtuales.\nVer el log",
                  "AnyPad PS4: cannot create virtual controllers.\nSee the log"));
        return;
    }
    g_usb_pads = is_resume
        ? usb_pad_init_wake(on_usb_feed, on_usb_attach, on_usb_detach)
        : usb_pad_init(on_usb_feed, on_usb_attach, on_usb_detach);
    bt_apply();                         /* opt-in: only if /data/anypad/bt is there */
    /* Controllers over the network (a phone/PC as the pad, the way
     * Control4Free does it): its own port and thread, feeding the same
     * virtual pads. Gives wireless pads without the console's own radio. */
    g_net_up = netpad_start(NETPAD_PORT);
    if (g_net_up && !is_resume)
        notify(TR("AnyPad PS4: mando por red en %s (abre en PS4 o movil)",
                  "AnyPad PS4: network controller at %s (open on PS4 or phone)"), g_net_url);
    if (access(VPAD_TEST_FLAG, F_OK) == 0) {
        log_line("vpad test: one idle virtual pad on slot 0");
        if (vpad_add(0)) vpad_label(0, "test");
        g_vpad_test = 1;
    }
}

static void subsystems_teardown(void)
{
    g_wait_user_pads = 0;
    g_wait_user_resume = 0;
    wake_toast_cancel(&g_wake_toast);
    if (g_bt_pads) {                    /* gives the links back and restores the allowlist */
        bt_pad_close(g_bt_pads);
        g_bt_pads = NULL;
    }
    if (g_usb_pads) {
        usb_pad_close(g_usb_pads);
        g_usb_pads = NULL;
    }
    netpad_stop();                      /* drops network clients before their pads go */
    g_net_up = 0;
    if (g_web) {
        web_stop(g_web);
        g_web = NULL;
    }
    vpad_shutdown();                    /* removes vpads, closes klog fds, restores credentials, resets user cache */
    g_vpad_ok = 0;
    g_vpad_test = 0;
    memset(sent, 0, sizeof sent);
    bt_reset_backoff();
}

static void subsystems_start(const web_cfg *wc, char ip[16], char url[64],
                             int is_resume, int cycle, rest_mode_t rmode)
{
    int32_t user;

    /* The menu first: it is what explains everything that follows. Always
     * creates a fresh listening socket from scratch (never reuses stale FDs). */
    local_ip(ip);
    snprintf(g_net_url, sizeof g_net_url, "https://%s:%d/", ip, NETPAD_PORT);
    g_web = web_start(wc, WEB_PORT);

    snprintf(url, 64, "http://%s:%d/", ip, WEB_PORT);
    if (!is_resume) {
        const char *tag = rmode == REST_MODE_PROBE ? " [Phase0 PROBE]" : "";
        if (g_web)
            notify(TR("AnyPad PS4 %s%s\nMenu: %s\nCuando la consola pregunte quien usa un mando, elige tu usuario",
                      "AnyPad PS4 %s%s\nMenu: %s\nWhen the console asks who is using a controller, choose your user"),
                   ANYPAD_VERSION, tag, url);
        else
            notify(TR("AnyPad PS4 %s%s\nNo se pudo abrir la pagina del menu: puerto %d ocupado. Si otro payload de mandos sigue en marcha, paralo desde su menu",
                      "AnyPad PS4 %s%s\nCould not open the menu page: port %d in use. If another controller payload is still running, stop it from its menu"),
                   ANYPAD_VERSION, tag, WEB_PORT);

        sysinfo_log();

        /* The entry in the media row that opens the menu in the browser. Done
         * before the credentials are raised for the pads, as Payload Manager does
         * it with its own; /data/anypad/no_icon skips it, remove_icon undoes it. */
        if (access(RM_ICON_FLAG, F_OK) == 0) {
            apps_remove_launcher();
            unlink(RM_ICON_FLAG);
        } else if (access(NO_ICON_FLAG, F_OK) != 0) {
            apps_install_launcher();
        }
    } else {
        /* Defer post-wake toast until a user is signed in and ShellUI/XMB settles
         * so notifications are not lost on the lock/wake screen. */
        if (g_web)
            wake_toast_schedule(now_ms(),
                                TR("AnyPad PS4 %s (reanudado #%d)\nMenu: %s",
                                   "AnyPad PS4 %s (resumed #%d)\nMenu: %s"),
                                ANYPAD_VERSION, cycle, url);
        else
            wake_toast_schedule(now_ms(),
                                TR("AnyPad PS4 %s (reanudado #%d)\nNo se pudo abrir la pagina del menu: puerto %d ocupado",
                                   "AnyPad PS4 %s (resumed #%d)\nCould not open the menu page: port %d in use"),
                                ANYPAD_VERSION, cycle, WEB_PORT);
    }

    /* Never bind vpad_init() to 0xffffffff (no signed-in user): after Rest Mode
     * wake (or early AutoRun) wait until a foreground/initial user signs in. */
    user = vpad_probe_user();
    if (user == -1) {
        g_wait_user_pads = 1;
        g_wait_user_resume = is_resume;
        g_wait_user_cycle = cycle;
        g_last_user_poll = 0;
        log_line("rest: no signed-in user yet (0xffffffff, cycle #%d); deferring vpad/controllers until sign-in",
                 cycle);
        return;
    }
    g_wait_user_pads = 0;
    pad_subsystems_start(is_resume);
}

int main(void)
{
    web_cfg wc;
    rest_sm_t rest_sm;
    rest_mode_t rest_mode;
    char ip[16], url[64];
    const char *why = "stop requested";
    long last_power = 0, last_net = 0;
    int last_ps = POWER_UNKNOWN;
    unsigned last_raw_ps = 0xFFFFu;
    int suppress_stop_notify = 0;
    int lang;

    mkdir(STATE_DIR, 0755);
    log_open(LOG_PATH);
    log_line("AnyPad PS4 %s (build %s, pid %d)", ANYPAD_VERSION, ANYPAD_BUILD_ID, (int)getpid());
    (void)g_version_tag;
    lang = ui_console_language();
    g_spanish = ui_language_is_spanish(lang);           /* notifications: Spanish, or English */

    if (!lock_take(LOCK_PATH)) {
        log_line("another instance is running");
        notify(TR("AnyPad PS4: ya esta en marcha", "AnyPad PS4: already running"));
        log_close();
        return 1;
    }
    unlink(STOP_FLAG);                  /* an old request is not for us */
    syscall(SYS_thr_set_name, -1, "anypad");    /* how others find us */
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGPIPE, SIG_IGN);           /* a browser closing early */

    if (access(REST_PROBE_FLAG, F_OK) == 0) {
        rest_mode = REST_MODE_PROBE;
        log_line("rest: Phase 0 survival probe enabled (%s -> %s)", REST_PROBE_FLAG, REST_PROBE_LOG);
    } else if (access(REST_EXIT_FLAG, F_OK) == 0) {
        rest_mode = REST_MODE_EXIT;
        log_line("rest: legacy exit-on-rest mode enabled (%s)", REST_EXIT_FLAG);
    } else {
        rest_mode = REST_MODE_SURVIVE;
        log_line("rest: survive-and-reinit mode active");
    }

    memset(&wc, 0, sizeof wc);
    wc.stop = &g_web_stop;
    wc.log_path = LOG_PATH;
    wc.version = ANYPAD_VERSION;
    wc.lang = ui_language_tag(lang);
    wc.net_url = g_net_url;
    wc.net_clients = netpad_clients;
    wc.pad_get = vpad_get;
    wc.off_get = web_off_get;
    wc.press_ps = web_press_ps;
    wc.disconnect = web_disconnect;
    wc.bt_get = web_bt_get;
    wc.bt_set = web_bt_set;
    wc.bt_family_get = web_bt_family_get;
    wc.bt_family_set = web_bt_family_set;
    wc.bt_test = web_bt_test;

    subsystems_start(&wc, ip, url, 0, 0, rest_mode);

    last_ps = power_state_raw(&last_raw_ps);
    last_power = last_net = now_ms();
    rest_sm_init(&rest_sm, rest_mode, last_power);
    if (rest_mode == REST_MODE_PROBE) {
        char info[64];
        snprintf(info, sizeof info, "ver=%s build=%s", ANYPAD_VERSION, ANYPAD_BUILD_ID);
        probe_event("START", last_power, last_ps, last_raw_ps, rest_sm.phase, info);
        g_probe_last_ps = last_ps;
        g_probe_last_phase = (int)rest_sm.phase;
        g_probe_next_beat = last_power + PROBE_HEARTBEAT_MS;
    }

    while (!g_stop && !g_web_stop) {
        long now;
        rest_action_t act = REST_ACT_NONE;

        if (rest_sm.phase == REST_PHASE_RUNNING) {
            usleep(4000);
            now = now_ms();
            web_poll(g_web);
            if (g_vpad_ok) {
                int s;
                vpad_poll(now);
                for (s = 0; s < MAX_PADS; s++)
                    if (vpad_sys_off(s))
                        disconnect_slot(s, "console Turn Off Device");
                remote_output(now);
                if (g_usb_pads) usb_pad_poll(g_usb_pads, now);
                if (g_bt_pads) bt_pad_poll(g_bt_pads, now);
                if (g_vpad_test && vpad_live(0)) {
                    pad_state idle;

                    pad_state_reset(&idle);
                    vpad_update(0, &idle);
                }
            }

            /* The pages follow the network, as Payload Manager's does: every 5 s the
             * console's address is looked at, and the menu and the network
             * controller are served again if the address changed, the network was
             * lost, or a listener died (pulling the cable or changing the DNS
             * leaves it dead with the process alive). */
            if (now - last_net >= 5000) {
                char nip[16];
                int changed, net_dead, have_ip;

                last_net = now;
                have_ip = local_ip(nip);
                changed = strcmp(nip, ip) != 0;
                if (changed) {
                    log_line("network: address changed");
                    snprintf(ip, sizeof ip, "%s", nip);
                    snprintf(g_net_url, sizeof g_net_url, "https://%s:%d/", ip, NETPAD_PORT);
                }
                if (changed || !g_web || !web_alive(g_web, WEB_PORT)) {
                    if (g_web && !changed) log_line("network: the menu stopped answering; serving it again");
                    if (g_web) web_stop(g_web);
                    g_web = web_start(&wc, WEB_PORT);
                }
                /* Its clients went with the old address: they open the new one. */
                net_dead = g_vpad_ok && !netpad_alive();
                if (g_vpad_ok && (changed || net_dead)) {
                    /* Only if it was up: one that never started (its port taken)
                     * is tried again quietly. */
                    if (net_dead && !changed && g_net_up)
                        log_line("network: the network controller stopped answering; serving it again");
                    netpad_stop();
                    g_net_up = netpad_start(NETPAD_PORT);
                }
                if (changed && g_web && have_ip)
                    notify(TR("AnyPad PS4: nueva direccion\nMenu: http://%s:%d/\nMando por red: %s",
                              "AnyPad PS4: new address\nMenu: http://%s:%d/\nNetwork controller: %s"), nip, WEB_PORT, g_net_url);
            }

            if (now - last_power >= 200) {
                last_power = now;
                last_ps = power_state_raw(&last_raw_ps);
                act = rest_sm_step(&rest_sm, last_ps, 1, now);
            }
        } else {
            /* Parked across Rest Mode or waiting for network after wake.
             * While g_silent_park is set, perform ZERO /data filesystem I/O
             * (no log writes, no lock utimes/stat, no stop-flag access) and
             * zero sockets until POWER_WORKING settles, so /user/data and
             * SceSysCore can quiesce cleanly into S3 (solid orange). */
            int net_ready = 0;

            if (g_silent_park && last_ps != POWER_WORKING && rest_sm.phase == REST_PHASE_PARKED)
                sleep(1);
            else
                usleep(500000);
            now = now_ms();
            last_power = now;
            last_ps = power_state_raw(&last_raw_ps);
            if (g_silent_park)
                power_close();
            if (rest_mode == REST_MODE_SURVIVE &&
                (rest_sm.phase == REST_PHASE_WAIT_NET ||
                 (rest_sm.phase == REST_PHASE_PARKED && last_ps == POWER_WORKING &&
                  rest_sm.working_seen && now - rest_sm.working_since_ms >= REST_WAKE_SETTLE_MS))) {
                char nip[16];
                net_ready = local_ip(nip);
            }
            act = rest_sm_step(&rest_sm, last_ps, net_ready, now);
            if (g_silent_park)
                silent_mem_record(now, last_ps, last_raw_ps, rest_sm.phase);
        }

        if (act == REST_ACT_EXIT) {
            why = "rest mode";
            notify(TR("AnyPad PS4: parado por el modo reposo.\nLanzalo de nuevo al despertar",
                      "AnyPad PS4: stopped by rest mode.\nRun it again after waking up"));
            break;
        } else if (act == REST_ACT_TEARDOWN) {
            log_line("rest: entering rest mode (state %s, raw %u); tearing down subsystems",
                     rest_power_name(last_ps), last_raw_ps);
            if (rest_mode == REST_MODE_PROBE)
                probe_event("TEARDOWN_BEGIN", now, last_ps, last_raw_ps, rest_sm.phase, "");
            subsystems_teardown();
            now = now_ms();
            rest_sm_touch(&rest_sm, now);
            log_line("rest: teardown complete; process parked (pid %d)", (int)getpid());
            if (rest_mode == REST_MODE_PROBE)
                probe_event("TEARDOWN_DONE", now, last_ps, last_raw_ps, rest_sm.phase, "");
            enter_silent_park(now, last_ps, last_raw_ps, rest_sm.phase, rest_mode);
        } else if (act == REST_ACT_PROBE_SLEEP) {
            wake_toast_cancel(&g_wake_toast);
            log_line("rest_probe: entering rest mode again (state %s, raw %u); going disk-silent",
                     rest_power_name(last_ps), last_raw_ps);
            enter_silent_park(now, last_ps, last_raw_ps, rest_sm.phase, rest_mode);
        } else if (act == REST_ACT_REINIT) {
            leave_silent_park(rest_mode);
            log_line("rest: wake cycle #%d (pid %d, boot %ld); refreshing lock and re-initializing",
                     rest_sm.cycles, (int)getpid(), lock_boot_time());
            if (!lock_refresh()) {
                why = "another instance took over after wake";
                log_line("rest: %s; exiting cleanly", why);
                suppress_stop_notify = 1;
                g_stop = 1;
                break;
            }
            subsystems_start(&wc, ip, url, 1, rest_sm.cycles, rest_mode);
            now = now_ms();
            last_net = last_power = now;
            rest_sm_touch(&rest_sm, now);
            log_line("rest: wake cycle #%d status (wait_user %d, vpad %d, usb %d, bt %d, web %d, netpad %d)",
                     rest_sm.cycles, g_wait_user_pads,
                     g_vpad_ok, g_usb_pads != NULL, g_bt_pads != NULL, g_web != NULL, g_net_up);
        } else if (act == REST_ACT_PROBE_WAKE) {
            char extra[160];
            long sleep_mono = now - g_sleep_mono_ms;
            long sleep_wall = (long)time(NULL) - g_sleep_wall_s;
            long boot_after = lock_boot_time();

            leave_silent_park(rest_mode);
            snprintf(extra, sizeof extra,
                     "cycle=%d ticks=%lu sleep_mono=%ld sleep_wall=%ld boot_before=%ld boot_after=%ld",
                     rest_sm.cycles, g_mem_ticks, sleep_mono, sleep_wall,
                     g_sleep_boot_s, boot_after);
            probe_event("WAKE_DETECTED", now, last_ps, last_raw_ps, rest_sm.phase, extra);
            g_probe_last_ps = last_ps;
            g_probe_last_phase = (int)rest_sm.phase;
            g_probe_next_beat = now + PROBE_HEARTBEAT_MS;
            log_line("rest_probe: SURVIVED rest mode (cycle #%d, pid %d, %s)",
                     rest_sm.cycles, (int)getpid(), extra);
            if (!lock_refresh()) {
                why = "another instance took over after wake";
                log_line("rest_probe: %s; exiting cleanly", why);
                suppress_stop_notify = 1;
                g_stop = 1;
                break;
            }
            wake_toast_schedule(now,
                                "AnyPad Phase0 PROBE: SURVIVED rest mode (#%d, pid %d)\nCheck /data/anypad/rest_probe.log",
                                rest_sm.cycles, (int)getpid());
        }

        if (!g_silent_park) {
            if ((g_wait_user_pads || g_wake_toast.armed) && now - g_last_user_poll >= 500) {
                int32_t u = vpad_probe_user();
                int user_ready = (u != -1);

                g_last_user_poll = now;
                if (g_wait_user_pads && user_ready && rest_sm.phase == REST_PHASE_RUNNING) {
                    log_line("rest: signed-in user ready (cycle #%d); starting vpad/controllers",
                             g_wait_user_cycle);
                    g_wait_user_pads = 0;
                    pad_subsystems_start(g_wait_user_resume);
                    now = now_ms();
                    rest_sm_touch(&rest_sm, now);
                    log_line("rest: post-signin ready (cycle #%d, vpad %d, usb %d, bt %d, web %d, netpad %d)",
                             g_wait_user_cycle,
                             g_vpad_ok, g_usb_pads != NULL, g_bt_pads != NULL,
                             g_web != NULL, g_net_up);
                }
                if (wake_toast_poll(&g_wake_toast, user_ready, now)) {
                    int rc = notify("%s", g_wake_toast_msg);
                    wake_toast_result(&g_wake_toast, rc, now);
                    if (rest_mode == REST_MODE_PROBE) {
                        char extra[96];
                        snprintf(extra, sizeof extra, "rc=0x%x tries=%d",
                                 (unsigned)rc, g_wake_toast.tries);
                        probe_event("TOAST", now, last_ps, last_raw_ps, rest_sm.phase, extra);
                    }
                }
            }
            if (rest_mode == REST_MODE_PROBE)
                probe_tick(now, last_ps, last_raw_ps, rest_sm.phase);
            check_flags(now, rest_sm.phase == REST_PHASE_RUNNING);
        }
    }
    leave_silent_park(rest_mode);
    if (g_web_stop) why = "stop from the menu";
    else if (g_stop && strcmp(why, "stop requested") == 0) why = "stop requested (flag or signal)";

    if (rest_mode == REST_MODE_PROBE) {
        char extra[96];
        snprintf(extra, sizeof extra, "reason=%s", why);
        probe_event("STOP", now_ms(), last_ps, last_raw_ps, rest_sm.phase, extra);
    }

    log_line("stopping: %s", why);
    signal(SIGALRM, on_stop_timeout);
    alarm(T_STOP_MAX_S);
    subsystems_teardown();
    power_close();
    lock_release();
    if (!suppress_stop_notify)
        notify(TR("AnyPad PS4: parado", "AnyPad PS4: stopped"));
    log_line("stopped");
    log_close();
    return 0;
}
