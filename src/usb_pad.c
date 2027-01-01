/* Controllers on the console's own USB ports.
 *
 * The device's descriptors say which interface is a controller and how it
 * talks:
 *   Xbox 360 (XInput)  class ff/5d/01  reports 00 14 ..., sent unasked
 *   Xbox One (GIP)     class ff/47/d0  silent until told to power on
 *   HID                class 03        a profile by vid:pid, or the generic
 *                                      one if the report descriptor shows a
 *                                      gamepad (a keyboard interface does not)
 * A system driver holding the interface is detached first: that is what
 * makes the console see a GIP pad as a headset or a pad as a keyboard.
 *
 * The PS4 has no ugen nodes: the pads are reached through libSceUsbd (libusb
 * under another name), read by one thread per pad whose reports the main
 * loop parses.
 *
 * The virtual pad is only asked for after the first report has been read,
 * so a controller that never speaks does not leave the console asking who
 * is using a pad that cannot answer.
 *
 * USB pads take the virtual pad slots from the top (3, 2, ...), network
 * clients from the bottom. */
#include "usb_pad.h"
#include "log.h"
#include "profiles.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <pthread.h>

#define MAX_USB_DEVS 4
#define MAX_SEEN 16
#define USB_SCAN_INTERVAL_MS 1000
#define GAMESIR_VID      0x3537
#define GAMESIR_IDLE_PID 0x2106
#define WAKE_TRIES 5
#define WAKE_EVERY_MS 1000
#define RX_LOG_MAX 25
#define TRIGGER_PRESS 0x20
#define SETTLE_MS 1500               /* the console's own events after the driver is taken */
#define MAP_DIR "/data/anypad/maps"
#define REPORT_MAX 80             /* a DualShock 4 output report is 78 */
#define QUEUE_LEN 16

enum { KIND_NONE, KIND_X360, KIND_GIP, KIND_HID };
enum { PROBE_RETRY = -1, PROBE_IGNORE = 0, PROBE_OK = 1 };
static const char *const k_kind[] = { "?", "Xbox 360", "Xbox One (GIP)", "HID" };

typedef struct {
    int iface, kind;
    uint8_t ep_in, ep_out;
    uint8_t cls, sub, proto;
} usb_iface;

typedef struct usbd_dev usbd_dev;
typedef struct usbd_handle usbd_handle;

typedef struct {
    char path[32];                  /* usb:bus.address */
    char key[48];                   /* usb:bus.address:vid:pid (catches same-addr mode switches) */
    uint16_t vid, pid;
    int kind, iface, uhid;
    uint32_t claimed_mask;          /* interfaces actually claimed on d->h */
    uint32_t guard_mask;            /* interfaces that must stay detached from kernel drivers (e.g. ukbd) */
    const pad_profile *profile;
    union { unsigned char bytes[PROFILE_CTX_MAX]; uint64_t align; } pctx;
    pad_state st;
    int slot, active, announced, got_input;
    volatile int turned_off;        /* disconnected by console/menu; awaits PS/Home tap or replug */
    int led_off;                    /* sent X360 LED off on disconnect; restore on reconnect */
    int ps_latch;                   /* wait for PS release before accepting wake tap */
    long ps_down_at;                /* ms when fresh PS press began while turned_off */
    int nova_sleep_active, nova_retries;
    uint8_t nova_config;            /* original configuration during config0 */
    long nova_hold_until;           /* quiescent receiver, no reader or claims */
    long nova_due;                  /* nonblocking sleep experiment recovery */
    long opened_at;
    long attach_retry_at;           /* rate-limit slot reservation retry when all slots are full */
    uint8_t ep_in, ep_out;
    uint8_t gip_seq;
    int wake_tries;
    long next_wake;
    int hs_step, init_step, init_rounds, init_done, full;   /* HID profiles' wake-up */
    int rx_logged, errors;
    usbd_handle *h;
    pthread_t thread;
    int thread_on;
    volatile int quit, gone;
    pthread_mutex_t lock;
    pad_output out_want, out_last;  /* what the console asked, and what went out */
    int out_dirty;
    long out_ms;
    uint8_t q[QUEUE_LEN][REPORT_MAX];
    int qlen[QUEUE_LEN];
    int qhead, qcount;
} usb_dev_t;

static int nova_receiver(const usb_dev_t *d)
{
    return d->vid == GAMESIR_VID && d->pid == 0x1098 && d->kind == KIND_X360;
}

struct usb_pad_mgr_s {
    usb_dev_t devs[MAX_USB_DEVS];
    char seen[MAX_SEEN][48];        /* devices looked at and left alone (usb:bus.addr:vid:pid) */
    usb_pad_feed_fn on_feed;
    usb_pad_attach_fn on_attach;
    usb_pad_detach_fn on_detach;
    char nova_watch_path[32];       /* correlate idle even if the reader exits first */
    long nova_watch_start;
    long last_scan;
    int wake_reset_state;           /* 0=off, 1=armed, 2=reset next scan, 3=done */
};

static int out_send_rc(usb_dev_t *d, const uint8_t *p, int len, int *rc_out);
static int out_send(usb_dev_t *d, const uint8_t *p, int len);
static void x360_set_led(usb_dev_t *d, uint8_t cmd, const char *why);
static int hid_report_desc(usb_dev_t *d, int iface, uint8_t *buf, int max);
static void ensure_detached(usb_dev_t *d, const char *when);

static uint8_t stick16(int16_t v) { return (uint8_t)(((int)v + 32768) >> 8); }
static uint8_t stick16_inv(int16_t v) { return (uint8_t)((32767 - (int)v) >> 8); }

static uint32_t trigger_bits(uint8_t l2, uint8_t r2)
{
    return (l2 > TRIGGER_PRESS ? PAD_L2 : 0) | (r2 > TRIGGER_PRESS ? PAD_R2 : 0);
}

/* ---- descriptors ---------------------------------------------------------- */

/* The interfaces that may be a controller, alternate setting 0, with their
 * interrupt endpoints. */
static int read_ifaces(const uint8_t *cfg, int len, usb_iface *out, int max)
{
    int off = 0, n = 0, cur = -1;

    while (off + 2 <= len) {
        const uint8_t *d = cfg + off;
        int dl = d[0];

        if (dl < 2 || off + dl > len) break;
        if (d[1] == 0x04 && dl >= 9) {
            int kind = KIND_NONE;

            cur = -1;
            if (d[3] == 0) {
                if (d[5] == 0xFF && d[6] == 0x5D && d[7] == 0x01) kind = KIND_X360;
                else if (d[5] == 0xFF && d[6] == 0x47 && d[7] == 0xD0) kind = KIND_GIP;
                else if (d[5] == 0x03) kind = KIND_HID;
            }
            if (kind != KIND_NONE && n < max) {
                memset(&out[n], 0, sizeof out[n]);
                out[n].iface = d[2];
                out[n].kind = kind;
                out[n].cls = d[5];
                out[n].sub = d[6];
                out[n].proto = d[7];
                cur = n++;
            }
        } else if (d[1] == 0x05 && dl >= 7 && cur >= 0 && (d[3] & 3) == 3) {
            if (d[2] & 0x80) {
                if (!out[cur].ep_in) out[cur].ep_in = d[2];
            } else if (!out[cur].ep_out) {
                out[cur].ep_out = d[2];
            }
        }
        off += dl;
    }
    return n;
}

/* The interfaces and their classes, for the log. */
static void log_ifaces(const char *path, const uint8_t *cfg, int len)
{
    char line[200];
    int off = 0, used;

    used = snprintf(line, sizeof line, "usb_pad: %s interfaces:", path);
    while (off + 2 <= len && used < (int)sizeof line - 24) {
        const uint8_t *d = cfg + off;

        if (d[0] < 2 || off + d[0] > len) break;
        if (d[1] == 0x04 && d[0] >= 9)
            used += snprintf(line + used, sizeof line - (size_t)used, " %d.%d=%02x/%02x/%02x",
                             d[2], d[3], d[5], d[6], d[7]);
        off += d[0];
    }
    log_line("%s", line);
}

/* Picks the controller interface: XInput or GIP first, then HID with a
 * profile, then HID whose report descriptor is a gamepad. */
static int choose_iface(usb_dev_t *d, const usb_iface *ifs, int nifs)
{
    static uint8_t desc[1024];
    int pass, i;

    for (pass = 0; pass < 2; pass++)
        for (i = 0; i < nifs; i++) {
            const usb_iface *f = &ifs[i];
            int len;

            if (!f->ep_in) continue;
            if (pass == 0 && f->kind != KIND_X360 && f->kind != KIND_GIP) continue;
            if (pass == 1 && f->kind != KIND_HID) continue;
            if (f->kind == KIND_HID) {
                d->profile = profile_find(d->vid, d->pid);
                if (d->profile) {
                    if (d->profile->setup) d->profile->setup(d->pctx.bytes, d->vid, d->pid);
                } else {
                    len = hid_report_desc(d, f->iface, desc, sizeof desc);
                    if (len <= 0) {
                        log_line("usb_pad: %s: interface %d: no report descriptor (%d)", d->path, f->iface, len);
                        continue;
                    }
                    if (!generic_setup(d->pctx.bytes, desc, len, d->vid, d->pid, MAP_DIR)) {
                        log_line("usb_pad: %s: interface %d is HID but not a gamepad", d->path, f->iface);
                        continue;
                    }
                    d->profile = &generic_profile;
                }
            }
            d->kind = f->kind;
            d->iface = f->iface;
            d->ep_in = f->ep_in;
            d->ep_out = f->ep_out;
            return 1;
        }
    return 0;
}

/* ---- wake-up -------------------------------------------------------------- */

/* A Nintendo pad on USB first wants its own handshake (as hid-nintendo
 * does: handshake, 3 Mbit, handshake, no USB timeout), or it drops off the
 * bus within a second; then the profile's own wake-up. */
static const uint8_t k_switch_usb[4][2] = { { 0x80, 0x02 }, { 0x80, 0x03 }, { 0x80, 0x02 }, { 0x80, 0x04 } };

static void hid_wake(usb_dev_t *d, long now)
{
    uint8_t buf[REPORT_MAX];
    pad_output o;
    int n;

    if (d->vid == 0x057E && d->hs_step < 4) {
        memset(buf, 0, sizeof buf);
        memcpy(buf, k_switch_usb[d->hs_step], 2);
        out_send(d, buf, sizeof buf);
        d->hs_step++;
        d->next_wake = now + 100;
        return;
    }
    /* A Switch keeps sending rumble to its pads; Switch-mode clones (the
     * GameSir G8 Plus) drop off the bus after 10-25 s without it. */
    if (d->vid == 0x057E && d->init_done) {
        static const uint8_t idle[8] = { 0x00, 0x01, 0x40, 0x40, 0x00, 0x01, 0x40, 0x40 };

        memset(buf, 0, sizeof buf);
        buf[0] = 0x10;
        buf[1] = (uint8_t)(d->gip_seq++ & 0x0F);
        memcpy(buf + 2, idle, sizeof idle);
        out_send(d, buf, sizeof buf);
        d->next_wake = now + 500;
        return;
    }
    if (!d->profile->init_report || d->init_done) return;
    memset(&o, 0, sizeof o);
    o.player = (uint8_t)(d->slot >= 0 ? MAX_PADS - d->slot : 1);
    memset(buf, 0, sizeof buf);
    n = d->profile->init_report(d->pctx.bytes, d->init_step, &o, buf, sizeof buf);
    if (n > 0) {
        out_send(d, buf, d->vid == 0x057E ? (int)sizeof buf : n);
        d->init_step++;
        d->next_wake = now + 50;
        return;
    }
    d->init_rounds++;
    if (!d->profile->needs_full || d->full || d->init_rounds >= WAKE_TRIES) {
        d->init_done = 1;
        log_line("usb_pad: %s: wake-up done (%d round(s), full report %s)", d->path, d->init_rounds,
                 d->full ? "seen" : "not seen");
        return;
    }
    d->init_step = 0;
    d->next_wake = now + WAKE_EVERY_MS;
}

/* GIP pads send nothing until powered on; a 360 pad only gets its player
 * light; HID profiles get their wake-up sequence. */
static void wake(usb_dev_t *d, long now)
{
    if (d->turned_off) return;
    if (now < d->next_wake) return;
    if (d->kind == KIND_HID && d->profile) {
        hid_wake(d, now);
        return;
    }
    if (d->got_input || d->wake_tries >= WAKE_TRIES) return;
    if (d->kind == KIND_GIP) {
        uint8_t on[5] = { 0x05, 0x20, 0x00, 0x01, 0x00 };

        on[2] = d->gip_seq++;
        if (!out_send(d, on, sizeof on)) return;
        log_line("usb_pad: %s: power-on sent (%d)", d->path, d->wake_tries + 1);
    } else if (d->kind == KIND_X360) {
        int s = d->slot >= 0 ? d->slot : (MAX_PADS - 1);

        x360_set_led(d, (uint8_t)(0x06 + s % 4), "init");
        d->wake_tries = WAKE_TRIES;
        return;
    } else {
        return;
    }
    d->wake_tries++;
    d->next_wake = now + WAKE_EVERY_MS;
}

/* ---- reports -------------------------------------------------------------- */

static int parse_x360(const uint8_t *r, int n, pad_state *st)
{
    uint32_t b = 0;

    if (n < 14 || r[0] != 0x00 || r[1] < 0x14) return PARSE_NONE;
    if (r[2] & 0x01) b |= PAD_UP;
    if (r[2] & 0x02) b |= PAD_DOWN;
    if (r[2] & 0x04) b |= PAD_LEFT;
    if (r[2] & 0x08) b |= PAD_RIGHT;
    if (r[2] & 0x10) b |= PAD_OPTIONS;      /* Start */
    if (r[2] & 0x20) b |= PAD_TOUCHPAD;     /* Back */
    if (r[2] & 0x40) b |= PAD_L3;
    if (r[2] & 0x80) b |= PAD_R3;
    if (r[3] & 0x01) b |= PAD_L1;
    if (r[3] & 0x02) b |= PAD_R1;
    if (r[3] & 0x04) b |= PAD_PS;           /* Guide */
    if (r[3] & 0x10) b |= PAD_CROSS;
    if (r[3] & 0x20) b |= PAD_CIRCLE;
    if (r[3] & 0x40) b |= PAD_SQUARE;
    if (r[3] & 0x80) b |= PAD_TRIANGLE;
    st->l2 = r[4];
    st->r2 = r[5];
    st->lx = stick16(les16(r + 6));
    st->ly = stick16_inv(les16(r + 8));
    st->rx = stick16(les16(r + 10));
    st->ry = stick16_inv(les16(r + 12));
    st->buttons = b | trigger_bits(st->l2, st->r2);
    return PARSE_OK;
}

/* GIP: 0x20 is the input report, 0x07 the Xbox button, which wants an
 * acknowledgement when the header asks for one. */
static int parse_gip(usb_dev_t *d, const uint8_t *r, int n, pad_state *st)
{
    uint32_t b = 0;

    if (r[0] == 0x07 && n >= 5) {
        if ((r[1] & 0x30) == 0x30) {
            uint8_t ack[13] = { 0x01, 0x20, 0x00, 0x09, 0x00, 0x07, 0x20, 0x02 };

            ack[2] = r[2];
            out_send(d, ack, sizeof ack);
        }
        st->buttons = (st->buttons & ~(uint32_t)PAD_PS) | (r[4] & 1 ? PAD_PS : 0);
        return PARSE_OK;
    }
    if (r[0] != 0x20 || n < 18) return PARSE_NONE;
    if (r[4] & 0x04) b |= PAD_OPTIONS;      /* Menu */
    if (r[4] & 0x08) b |= PAD_TOUCHPAD;     /* View */
    if (r[4] & 0x10) b |= PAD_CROSS;
    if (r[4] & 0x20) b |= PAD_CIRCLE;
    if (r[4] & 0x40) b |= PAD_SQUARE;
    if (r[4] & 0x80) b |= PAD_TRIANGLE;
    if (r[5] & 0x01) b |= PAD_UP;
    if (r[5] & 0x02) b |= PAD_DOWN;
    if (r[5] & 0x04) b |= PAD_LEFT;
    if (r[5] & 0x08) b |= PAD_RIGHT;
    if (r[5] & 0x10) b |= PAD_L1;
    if (r[5] & 0x20) b |= PAD_R1;
    if (r[5] & 0x40) b |= PAD_L3;
    if (r[5] & 0x80) b |= PAD_R3;
    st->l2 = (uint8_t)((le16(r + 6) & 0x3FF) >> 2);
    st->r2 = (uint8_t)((le16(r + 8) & 0x3FF) >> 2);
    st->lx = stick16(les16(r + 10));
    st->ly = stick16_inv(les16(r + 12));
    st->rx = stick16(les16(r + 14));
    st->ry = stick16_inv(les16(r + 16));
    st->buttons = b | (st->buttons & PAD_PS) | trigger_bits(st->l2, st->r2);
    return PARSE_OK;
}

static void handle(usb_pad_mgr_t *mgr, usb_dev_t *d, const uint8_t *r, int n)
{
    pad_state st = d->st;
    int res = PARSE_NONE;

    if (d->rx_logged < RX_LOG_MAX) {
        char hex[3 * 32 + 1];
        int i, k = n < 32 ? n : 32;

        for (i = 0; i < k; i++) snprintf(hex + 3 * i, 4, "%02x ", r[i]);
        hex[3 * k] = '\0';
        log_line("usb_pad: %s rx[%d]: %s", d->path, n, hex);
        d->rx_logged++;
    }

    if (d->kind == KIND_X360) res = parse_x360(r, n, &st);
    else if (d->kind == KIND_GIP) res = parse_gip(d, r, n, &st);
    else if (d->profile) res = d->profile->parse(d->pctx.bytes, r, n, &st);
    if (res == PARSE_NONE) return;
    if (res == PARSE_FULL) d->full = 1;

    d->got_input = 1;
    if (d->turned_off) {
        long now = now_ms();

        d->st = st;
        if (d->ps_latch) {
            if (!(st.buttons & PAD_PS)) d->ps_latch = 0;
            return;
        }
        if (st.buttons & PAD_PS) {
            if (!d->ps_down_at) d->ps_down_at = now;
            return;
        }
        if (!d->ps_down_at) return;
        {
            long held = now - d->ps_down_at;
            d->ps_down_at = 0;
            if (held >= 1500) {
                log_line("usb_pad: %s: long PS/Home hold (%ld ms) while disconnected, staying off",
                         d->path, held);
                return;
            }
            d->turned_off = 0;
            if (!strcmp(mgr->nova_watch_path, d->path)) mgr->nova_watch_path[0] = 0;
            log_line("usb_pad: %s: PS/Home pressed (%ld ms) while disconnected; reconnecting",
                     d->path, held);
        }
    }
    d->st = st;
    if (!d->announced) {
        long now = now_ms();
        int pref = MAX_PADS - 1 - (int)(d - mgr->devs);
        int slot = pref;

        if (now - d->opened_at < SETTLE_MS) return;
        if (d->attach_retry_at && now < d->attach_retry_at) return;
        /* Re-verify no kernel driver (e.g. ukbd) attached during SETTLE_MS. */
        ensure_detached(d, "pre-attach");
        if (mgr->on_attach)
            slot = mgr->on_attach(pref, nova_receiver(d) ? "GameSir Nova 2 Lite" :
                                  d->profile ? d->profile->name : k_kind[d->kind]);
        if (slot < 0) {
            d->attach_retry_at = now + 1000;
            return;
        }
        d->slot = slot;
        d->announced = 1;
        d->attach_retry_at = 0;
        if (d->kind == KIND_X360 && d->led_off) {
            x360_set_led(d, (uint8_t)(0x06 + d->slot % 4), "reconnect");
            d->led_off = 0;
        }
        log_line("usb_pad: %s speaks, virtual pad on slot %d", d->path, d->slot);
    }
    if (mgr->on_feed && d->slot >= 0) mgr->on_feed(d->slot, &d->st);
}

/* ---- the device table ----------------------------------------------------- */

static int seen(usb_pad_mgr_t *mgr, const char *key)
{
    int i;

    for (i = 0; i < MAX_SEEN; i++)
        if (strcmp(mgr->seen[i], key) == 0) return 1;
    return 0;
}

static void mark_seen(usb_pad_mgr_t *mgr, const char *key)
{
    int i;

    if (seen(mgr, key)) return;
    for (i = 0; i < MAX_SEEN; i++)
        if (!mgr->seen[i][0]) {
            snprintf(mgr->seen[i], sizeof mgr->seen[i], "%s", key);
            return;
        }
}

/* A free entry for `key`, or NULL if it (or its physical bus.addr) is already
 * open or there is no room. */
static usb_dev_t *new_dev(usb_pad_mgr_t *mgr, const char *path, const char *key)
{
    usb_dev_t *d = NULL;
    int i;

    if (seen(mgr, key)) return NULL;
    for (i = 0; i < MAX_USB_DEVS; i++)
        if (mgr->devs[i].active &&
            (strcmp(mgr->devs[i].key, key) == 0 || strcmp(mgr->devs[i].path, path) == 0))
            return NULL;
    for (i = 0; i < MAX_USB_DEVS && !d; i++)
        if (!mgr->devs[i].active) d = &mgr->devs[i];
    if (!d) return NULL;

    memset(d, 0, sizeof *d);
    snprintf(d->path, sizeof d->path, "%s", path);
    snprintf(d->key, sizeof d->key, "%s", key);
    d->opened_at = now_ms();
    d->slot = -1;                   /* assigned by on_attach() once the pad speaks */
    pad_state_reset(&d->st);
    return d;
}

static void log_taken(const usb_dev_t *d)
{
    log_line("usb_pad: %s (%04x:%04x): %s, interface %d, in %#x out %#x, profile %s, slot pending",
             d->path, d->vid, d->pid, k_kind[d->kind], d->iface, d->ep_in, d->ep_out,
             d->profile ? d->profile->name : "-");
}

static void dev_close(usb_dev_t *d);

static void drop(usb_pad_mgr_t *mgr, usb_dev_t *d, const char *why)
{
    int slot = d->slot;
    int announced = d->announced;

    log_line("usb_pad: %s %s", d->path, why);
    if (d->nova_hold_until)
        log_line("nova: %s disappeared during hold, discarding old handle", d->path);
    dev_close(d);
    d->active = 0;
    d->announced = 0;
    d->turned_off = 0;
    d->led_off = 0;
    d->ps_latch = 0;
    d->ps_down_at = 0;
    d->slot = -1;
    if (announced && slot >= 0 && mgr->on_detach) mgr->on_detach(slot);
}

/* ---- PS4: libSceUsbd ------------------------------------------------------ */

#define USBD_ERR(r, code) ((r) == -(code) || \
                           ((((uint32_t)(r) & 0xFFFFFF00u) == 0x80240000u) && ((r) & 0xFF) == (code)))
#define USBD_NO_DEVICE 4
#define USBD_TIMEOUT   7
/* Short, so the reader loop comes back often enough to send what the console
 * asks of the pad (rumble) without waiting up to a tenth of a second. */
#define READ_TIMEOUT_MS 12

static struct {
    int ok;
    int (*init)(void);
    long (*get_list)(usbd_dev ***list);
    void (*free_list)(usbd_dev **list, int unref);
    int (*get_desc)(usbd_dev *dev, void *desc);
    uint8_t (*bus)(usbd_dev *dev);
    uint8_t (*addr)(usbd_dev *dev);
    int (*open)(usbd_dev *dev, usbd_handle **h);
    void (*close)(usbd_handle *h);
    int (*reset)(usbd_handle *h);
    int (*driver_active)(usbd_handle *h, int iface);
    int (*detach)(usbd_handle *h, int iface);
    int (*claim)(usbd_handle *h, int iface);
    int (*release)(usbd_handle *h, int iface);
    int (*intr)(usbd_handle *h, unsigned char ep, unsigned char *data, int len, int *done, unsigned int timeout);
    int (*ctrl)(usbd_handle *h, uint8_t type, uint8_t req, uint16_t value, uint16_t index,
                unsigned char *data, uint16_t len, unsigned int timeout);
} U;

/* Imported, so that the payload loader resolves them before main() and the
 * fork: in the forked process the system's module table is not ours. */
int sceUsbdInit(void);
long sceUsbdGetDeviceList(usbd_dev ***list);
void sceUsbdFreeDeviceList(usbd_dev **list, int unref);
int sceUsbdGetDeviceDescriptor(usbd_dev *dev, void *desc);
uint8_t sceUsbdGetBusNumber(usbd_dev *dev);
uint8_t sceUsbdGetDeviceAddress(usbd_dev *dev);
int sceUsbdOpen(usbd_dev *dev, usbd_handle **h);
void sceUsbdClose(usbd_handle *h);
int sceUsbdResetDevice(usbd_handle *h) __attribute__((weak));
int sceUsbdKernelDriverActive(usbd_handle *h, int iface);
int sceUsbdDetachKernelDriver(usbd_handle *h, int iface);
int sceUsbdClaimInterface(usbd_handle *h, int iface);
int sceUsbdReleaseInterface(usbd_handle *h, int iface);
int sceUsbdInterruptTransfer(usbd_handle *h, unsigned char ep, unsigned char *data, int len, int *done,
                             unsigned int timeout);
int sceUsbdControlTransfer(usbd_handle *h, uint8_t type, uint8_t req, uint16_t value, uint16_t index,
                           unsigned char *data, uint16_t len, unsigned int timeout);

static int usbd_load(void)
{
    int r;

    if (U.ok) return 1;
    U.init = sceUsbdInit;
    U.get_list = sceUsbdGetDeviceList;
    U.free_list = sceUsbdFreeDeviceList;
    U.get_desc = sceUsbdGetDeviceDescriptor;
    U.bus = sceUsbdGetBusNumber;
    U.addr = sceUsbdGetDeviceAddress;
    U.open = sceUsbdOpen;
    U.close = sceUsbdClose;
    U.reset = sceUsbdResetDevice;
    U.driver_active = sceUsbdKernelDriverActive;
    U.detach = sceUsbdDetachKernelDriver;
    U.claim = sceUsbdClaimInterface;
    U.release = sceUsbdReleaseInterface;
    U.intr = sceUsbdInterruptTransfer;
    U.ctrl = sceUsbdControlTransfer;
    r = U.init();
    log_line("usb_pad: sceUsbdInit %#x", (unsigned)r);
    if (r < 0) return 0;
    U.ok = 1;
    return 1;
}

static int out_send_rc(usb_dev_t *d, const uint8_t *p, int len, int *rc_out)
{
    uint8_t buf[REPORT_MAX];
    int done = 0, r;

    if (rc_out) *rc_out = -1;
    if (len <= 0 || len > (int)sizeof buf) return 0;
    memcpy(buf, p, (size_t)len);
    if (d->profile && d->profile->out_control)          /* HID SET_REPORT, output, its report id */
        r = U.ctrl(d->h, 0x21, 0x09, (uint16_t)(0x0200 | buf[0]), (uint16_t)d->iface, buf, (uint16_t)len, 200);
    else if (!d->ep_out)
        return 0;
    else
        r = U.intr(d->h, d->ep_out, buf, len, &done, 200);
    if (rc_out) *rc_out = r;
    if (r < 0 && d->errors++ < 5) log_line("usb_pad: %s: send %#x", d->path, (unsigned)r);
    return r >= 0;
}

static int out_send(usb_dev_t *d, const uint8_t *p, int len)
{
    return out_send_rc(d, p, len, NULL);
}

/* Volatile wired Xbox 360 LED command (Linux xpad.c xpad_send_led_command:
 * 0x00 = all off, 0x06..0x09 = player 1..4 on). Never writes flash. */
static void x360_set_led(usb_dev_t *d, uint8_t cmd, const char *why)
{
    uint8_t led[3] = { 0x01, 0x03, cmd };
    int rc = 0;

    if (d->kind != KIND_X360 || !d->ep_out || !d->h) return;
    out_send_rc(d, led, (int)sizeof led, &rc);
    log_line("usb_pad: %s (%04x:%04x): x360 led %#x (%s) rc=%#x",
             d->path, d->vid, d->pid, (unsigned)cmd, why, (unsigned)rc);
}

static int hid_report_desc(usb_dev_t *d, int iface, uint8_t *buf, int max)
{
    return U.ctrl(d->h, 0x81, 0x06, 0x2200, (uint16_t)iface, buf, (uint16_t)max, 500);
}

/* Sends what the console asked of the pad through its profile's output report:
 * rumble, and the light bar where the pad has one. Called from the reader
 * thread, which is also the one that takes the IN endpoint. */
static void out_flush(usb_dev_t *d, long now)
{
    pad_output o;
    uint8_t buf[REPORT_MAX];
    int n;

    if (!d->profile || !d->profile->build_output) return;
    pthread_mutex_lock(&d->lock);
    if (!d->out_dirty) {
        pthread_mutex_unlock(&d->lock);
        return;
    }
    o = d->out_want;
    d->out_dirty = 0;
    pthread_mutex_unlock(&d->lock);

    n = d->profile->build_output(d->pctx.bytes, &o, buf, sizeof buf);
    if (n <= 0) return;
    out_send(d, buf, n);
    pthread_mutex_lock(&d->lock);
    d->out_last = o;
    d->out_ms = now;
    pthread_mutex_unlock(&d->lock);
}

/* One per pad: reads (and powers on a GIP pad) and leaves the reports for
 * the main loop. */
static void *reader(void *arg)
{
    usb_dev_t *d = arg;
    uint8_t buf[REPORT_MAX];
    int fails = 0;

    while (!d->quit) {
        int done = 0, r;

        wake(d, now_ms());
        out_flush(d, now_ms());
        r = U.intr(d->h, d->ep_in, buf, sizeof buf, &done, READ_TIMEOUT_MS);
        if (done > 0) {
            pthread_mutex_lock(&d->lock);
            if (d->qcount < QUEUE_LEN) {
                int k = (d->qhead + d->qcount) % QUEUE_LEN;

                memcpy(d->q[k], buf, (size_t)done);
                d->qlen[k] = done;
                d->qcount++;
            }
            pthread_mutex_unlock(&d->lock);
            fails = 0;
            continue;
        }
        if (r >= 0 || USBD_ERR(r, USBD_TIMEOUT)) continue;
        if (USBD_ERR(r, USBD_NO_DEVICE) || ++fails > 50) {
            log_line("usb_pad: %s: read %#x, giving up", d->path, (unsigned)r);
            d->gone = 1;
            break;
        }
        if (fails <= 3) log_line("usb_pad: %s: read %#x", d->path, (unsigned)r);
        usleep(20000);
    }
    return NULL;
}

static void dev_close(usb_dev_t *d)
{
    int i;

    if (d->thread_on) {
        d->quit = 1;
        pthread_join(d->thread, NULL);
        d->thread_on = 0;
        pthread_mutex_destroy(&d->lock);
    }
    if (d->h) {
        for (i = 0; i < 32; i++)
            if (d->claimed_mask & (1u << i))
                U.release(d->h, i);
        d->claimed_mask = 0;
        U.close(d->h);
    }
    d->guard_mask = 0;
    d->h = NULL;
}

static void dev_note_claimed(usb_dev_t *d, int iface)
{
    if (iface >= 0 && iface < 32)
        d->claimed_mask |= (1u << iface);
}

static void dev_note_guarded(usb_dev_t *d, int iface)
{
    if (iface >= 0 && iface < 32)
        d->guard_mask |= (1u << iface);
}

/* Unconditionally detaches any kernel driver (ukbd/ums/uaudio) and claims
 * `iface`. On FreeBSD/Orbis ugen, USB_IFACE_DRIVER_DETACH also pins
 * parent_iface_index to self even when no driver is attached yet, closing the
 * race where ukbd binds to interface 1 (03/01/01) right after
 * sceUsbdKernelDriverActive() returned 0 and sceUsbdClaimInterface() only set
 * a userland bitmask. */
static int detach_and_claim(usb_dev_t *d, int iface, const char *role)
{
    int active, dr, cr;

    active = U.driver_active(d->h, iface);
    dr = U.detach(d->h, iface);
    cr = U.claim(d->h, iface);
    dev_note_guarded(d, iface);
    if (cr >= 0) dev_note_claimed(d, iface);
    log_line("usb_pad: %s: %s interface %d: active=%d detach=%#x claim=%#x",
             d->path, role, iface, active, (unsigned)dr, (unsigned)cr);
    return cr;
}

/* Re-checks guarded interfaces on an active pad and evicts any kernel driver
 * (e.g. ukbd on a GameSir composite dongle) that attached late or survived a
 * transient detach error. */
static void ensure_detached(usb_dev_t *d, const char *when)
{
    int i;

    if (!d->h || !d->guard_mask) return;
    for (i = 0; i < 32; i++) {
        if (!(d->guard_mask & (1u << i))) continue;
        if (U.driver_active(d->h, i) == 1) {
            int dr = U.detach(d->h, i);
            log_line("usb_pad: %s: kernel driver active on guarded interface %d (%s), detached=%#x",
                     d->path, i, when, (unsigned)dr);
        }
    }
}

#include "nova_probe.inc"

/* Opens `dev`, finds its controller interface and starts reading it.
 * Returns PROBE_OK (active), PROBE_IGNORE (confirmed non-controller), or
 * PROBE_RETRY (transient open/descriptor/claim error: try again next scan). */
static int probe_usbd(usb_dev_t *d, usbd_dev *dev)
{
    static uint8_t cfg[1024];
    usb_iface ifs[16];
    int r, len, nifs;

    /* Sony's pads are the console's (it keeps their data endpoints), except
     * the DualShock 3, which the PS4 does not take. */
    if (d->vid == 0x054C && d->pid != 0x0268) {
        log_line("usb_pad: %s (%04x:%04x): Sony pad, left to the console", d->path, d->vid, d->pid);
        return PROBE_IGNORE;
    }
    if ((r = U.open(dev, &d->h)) < 0) {
        log_line("usb_pad: %s (%04x:%04x): cannot open: %#x (will retry)", d->path, d->vid, d->pid, (unsigned)r);
        d->h = NULL;
        return PROBE_RETRY;
    }
    len = U.ctrl(d->h, 0x80, 0x06, 0x0200, 0, cfg, sizeof cfg, 500);
    if (len <= 0) {
        log_line("usb_pad: %s (%04x:%04x): no configuration descriptor: %#x (will retry)", d->path, d->vid, d->pid, (unsigned)len);
        dev_close(d);
        return PROBE_RETRY;
    }
    log_ifaces(d->path, cfg, len);
    nifs = read_ifaces(cfg, len, ifs, 16);
    if (!choose_iface(d, ifs, nifs)) {
        log_line("usb_pad: %s (%04x:%04x): no controller interface, left alone", d->path, d->vid, d->pid);
        dev_close(d);
        return PROBE_IGNORE;
    }
    /* Claim the validated controller interface first; only once it succeeds do
     * we detach companion audio/HID/keyboard interfaces (so real standalone
     * keyboards or headsets are never disturbed). */
    if ((r = detach_and_claim(d, d->iface, "controller")) < 0) {
        log_line("usb_pad: %s: interface %d not claimed: %#x (will retry)", d->path, d->iface, (unsigned)r);
        dev_close(d);
        return PROBE_RETRY;
    }
    /* A licensed pad (GameSir Kaleid Flux) also has USB audio interfaces: left
     * alone, the console takes them for a headset and routes sound there,
     * silencing the TV. Detach and claim them so no sound is sent to the pad. */
    {
        int off = 0;

        while (off + 2 <= len) {
            const uint8_t *dsc = cfg + off;

            if (dsc[0] < 2 || off + dsc[0] > len) break;
            if (dsc[1] == 0x04 && dsc[0] >= 9 && dsc[3] == 0 && dsc[5] == 0x01 && dsc[2] != d->iface)
                detach_and_claim(d, dsc[2], "audio");
            off += dsc[0];
        }
    }
    /* Companion HID interfaces on a validated controller (e.g. GameSir 3537:1098
     * exposes 1.0=03/01/01 boot keyboard + 2.0=03/00/00 vendor HID alongside
     * 0.0=ff/5d/01 X360): detach and claim immediately (before the optional
     * 0x03EE string probe) so Orbis ukbd never injects arrow keys alongside
     * the virtual pad's D-pad. For KIND_HID pads, also suppress any companion
     * HID keyboard interface (03/xx/01). */
    {
        int k;

        for (k = 0; k < nifs; k++) {
            if (ifs[k].kind != KIND_HID || ifs[k].iface == d->iface) continue;
            if (d->kind == KIND_HID && ifs[k].proto != 0x01) continue;
            detach_and_claim(d, ifs[k].iface,
                             ifs[k].proto == 0x01 ? "extra HID keyboard" : "extra HID");
        }
    }
    /* Windows asks every new device for the Microsoft OS string (0xEE); pads
     * that pick their mode by the host take that as a PC and stay in their
     * Xbox mode. The answer is not needed. */
    if (d->kind != KIND_HID) {
        uint8_t os[18];

        r = U.ctrl(d->h, 0x80, 0x06, 0x03EE, 0, os, sizeof os, 500);
        log_line("usb_pad: %s: Microsoft OS string asked: %d", d->path, r);
    }
    /* A pad silent until asked for a feature report (the DualShock 3: 0xF2):
     * HID GET_REPORT on the control channel. */
    if (d->profile && d->profile->wake_feature) {
        uint8_t feat[64];

        r = U.ctrl(d->h, 0xA1, 0x01, (uint16_t)(0x0300 | d->profile->wake_feature), (uint16_t)d->iface,
                   feat, 17, 500);
        log_line("usb_pad: %s: feature report %#x asked: %d", d->path, d->profile->wake_feature, r);
    }
    if (nova_receiver(d)) nova_restore(d);
    pthread_mutex_init(&d->lock, NULL);
    if (pthread_create(&d->thread, NULL, reader, d) != 0) {
        log_line("usb_pad: %s: no reader thread", d->path);
        pthread_mutex_destroy(&d->lock);
        dev_close(d);
        return PROBE_RETRY;
    }
    d->thread_on = 1;
    return PROBE_OK;
}

typedef struct {
    usbd_dev *dev;
    char      path[32];
    char      key[48];
    uint16_t  vid, pid;
} scan_item_t;

static void scan_usb(usb_pad_mgr_t *mgr)
{
    scan_item_t items[32];
    usbd_dev **list = NULL;
    long n, i;
    int k, nitems = 0;

    if (!U.ok) return;
    n = U.get_list(&list);
    if (n < 0) {
        log_line("usb_pad: device list %#lx", (unsigned long)n);
        return;
    }

    /* Pass 1: snapshot every non-hub device by bus.addr:vid:pid so same-address
     * mode switches (e.g. GameSir 3537:2106 -> 3537:1098 on usb:0.2 within
     * < 1 s) immediately invalidate old seen/active entries before probing. */
    for (i = 0; i < n && nitems < 32; i++) {
        uint8_t dd[64];
        scan_item_t *it;

        memset(dd, 0, sizeof dd);
        if (U.get_desc(list[i], dd) < 0) continue;
        if (dd[4] == 0x09) continue;                /* hub */
        uint8_t bus = U.bus(list[i]), addr = U.addr(list[i]);
        it = &items[nitems++];
        it->dev = list[i];
        it->vid = le16(dd + 8);
        it->pid = le16(dd + 10);
        snprintf(it->path, sizeof it->path, "usb:%u.%u", bus, addr);
        snprintf(it->key, sizeof it->key, "usb:%u.%u:%04x:%04x", bus, addr, it->vid, it->pid);
    }

    /* Purge disappeared or re-enumerated devices before opening new ones. */
    for (i = 0; i < MAX_SEEN; i++) {
        int there = 0;

        if (!mgr->seen[i][0]) continue;
        for (k = 0; k < nitems && !there; k++)
            there = strcmp(items[k].key, mgr->seen[i]) == 0;
        if (!there) mgr->seen[i][0] = '\0';
    }
    for (i = 0; i < MAX_USB_DEVS; i++) {
        usb_dev_t *d = &mgr->devs[i];
        int there = 0;

        if (!d->active) continue;
        for (k = 0; k < nitems && !there; k++)
            there = strcmp(items[k].key, d->key) == 0;
        if (d->nova_hold_until) {
            /* A scan may omit an unconfigured receiver. Keep the original
             * handle until the deadline unless we see a replacement PID. */
            if (there) continue;
            for (k = 0; k < nitems; ++k)
                if (!strcmp(items[k].path, d->path)) break;
            if (k == nitems) continue;
        }
        if (!there) drop(mgr, d, "disconnected");
        else ensure_detached(d, "poll");
    }

    /* The XInput reader may have received NO_DEVICE before this scan.
     * Correlate by address only within the timer window, never by PID alone. */
    if (mgr->nova_watch_path[0]) {
        long elapsed = now_ms() - mgr->nova_watch_start;
        if (elapsed > NOVA_WAIT_MS) mgr->nova_watch_path[0] = 0;
        for (k = 0; mgr->nova_watch_path[0] && k < nitems; ++k) {
            if (strcmp(items[k].path, mgr->nova_watch_path)) continue;
            if (items[k].vid == GAMESIR_VID && items[k].pid == GAMESIR_IDLE_PID) {
                log_line("nova: %s idle 2106 observed after %ld ms", items[k].path, elapsed);
                mgr->nova_watch_path[0] = 0;
            }
        }
    }

    /* Pass 2: probe any new bus.addr:vid:pid. */
    for (k = 0; k < nitems; k++) {
        const scan_item_t *it = &items[k];
        usb_dev_t *d;
        int pr;

        if (it->vid == GAMESIR_VID && it->pid == GAMESIR_IDLE_PID) {
            if (seen(mgr, it->key)) continue;
            if (mgr->wake_reset_state == 1) {
                log_line("usb_pad: %s (3537:2106): GameSir idle/boot receiver after wake; will port-reset once if still idle",
                         it->path);
                mgr->wake_reset_state = 2;
                continue;
            }
            if (mgr->wake_reset_state == 2) {
                usbd_handle *rh = NULL;
                int rr = U.open(it->dev, &rh);
                if (rr >= 0 && rh) {
                    rr = U.reset ? U.reset(rh) : -1;
                    log_line("usb_pad: %s (3537:2106): post-wake USB port reset rc=%#x",
                             it->path, (unsigned)rr);
                    U.close(rh);
                } else {
                    log_line("usb_pad: %s (3537:2106): post-wake reset open failed %#x",
                             it->path, (unsigned)rr);
                }
                mgr->wake_reset_state = 3;          /* strictly at most once per wake */
                continue;
            }
            log_line("usb_pad: %s (3537:2106): GameSir idle/boot receiver (waiting for gamepad link)",
                     it->path);
            mark_seen(mgr, it->key);
            continue;
        }

        if (!(d = new_dev(mgr, it->path, it->key))) continue;
        d->vid = it->vid;
        d->pid = it->pid;
        pr = probe_usbd(d, it->dev);
        if (pr == PROBE_OK) {
            d->active = 1;
            log_taken(d);
            if (!strcmp(mgr->nova_watch_path, d->path)) mgr->nova_watch_path[0] = 0;
            if (d->vid == GAMESIR_VID && mgr->wake_reset_state)
                mgr->wake_reset_state = 3;
        } else if (pr == PROBE_IGNORE) {
            mark_seen(mgr, it->key);
        }
    }
    U.free_list(list, 1);
}

static void poll_dev(usb_pad_mgr_t *mgr, usb_dev_t *d, long now)
{
    uint8_t buf[REPORT_MAX];

    if (d->nova_hold_until && now >= d->nova_hold_until) nova_reconfigure(d);
    /* A hold or failed restart has no live queue mutex. */
    if (!d->thread_on) return;
    for (;;) {
        int n = 0;

        pthread_mutex_lock(&d->lock);
        if (d->qcount > 0) {
            n = d->qlen[d->qhead];
            memcpy(buf, d->q[d->qhead], (size_t)n);
            d->qhead = (d->qhead + 1) % QUEUE_LEN;
            d->qcount--;
        }
        pthread_mutex_unlock(&d->lock);
        if (n <= 0) break;
        handle(mgr, d, buf, n);
    }
    if (d->gone) drop(mgr, d, "stopped answering");
    else if (d->nova_due && (now >= d->nova_due || (d->nova_sleep_active && !d->turned_off))) {
        if (!strcmp(mgr->nova_watch_path, d->path)) mgr->nova_watch_path[0] = 0;
        nova_restore(d);
    }
}

static void backend_init(void)
{
    if (!usbd_load()) log_line("usb_pad: libSceUsbd not available, no USB pads");
}


/* ---- the manager ---------------------------------------------------------- */

static usb_pad_mgr_t *usb_pad_init_impl(usb_pad_feed_fn on_feed,
                                        usb_pad_attach_fn on_attach,
                                        usb_pad_detach_fn on_detach,
                                        int is_resume)
{
    usb_pad_mgr_t *mgr = calloc(1, sizeof(*mgr));

    if (!mgr) return NULL;
    backend_init();
    mgr->on_feed = on_feed;
    mgr->on_attach = on_attach;
    mgr->on_detach = on_detach;
    mgr->wake_reset_state = is_resume ? 1 : 0;
    mgr->last_scan = now_ms();
    scan_usb(mgr);
    return mgr;
}

usb_pad_mgr_t *usb_pad_init(usb_pad_feed_fn on_feed,
                             usb_pad_attach_fn on_attach,
                             usb_pad_detach_fn on_detach)
{
    return usb_pad_init_impl(on_feed, on_attach, on_detach, 0);
}

usb_pad_mgr_t *usb_pad_init_wake(usb_pad_feed_fn on_feed,
                                  usb_pad_attach_fn on_attach,
                                  usb_pad_detach_fn on_detach)
{
    return usb_pad_init_impl(on_feed, on_attach, on_detach, 1);
}

void usb_pad_poll(usb_pad_mgr_t *mgr, long now)
{
    int i;

    if (!mgr) return;
    if (now - mgr->last_scan >= USB_SCAN_INTERVAL_MS) {
        mgr->last_scan = now;
        scan_usb(mgr);
    }
    for (i = 0; i < MAX_USB_DEVS; i++)
        if (mgr->devs[i].active) poll_dev(mgr, &mgr->devs[i], now);
}

usb_disconnect_result usb_pad_disconnect_slot(usb_pad_mgr_t *mgr, int slot)
{
    int i;

    if (!mgr || slot < 0 || slot >= MAX_PADS) return USB_DISCONNECT_NONE;
    for (i = 0; i < MAX_USB_DEVS; i++) {
        usb_dev_t *d = &mgr->devs[i];
        pad_output zero;

        if (!d->active || !d->announced || d->slot != slot) continue;
        memset(&zero, 0, sizeof zero);
        usb_pad_output(mgr, slot, &zero);
        if (d->kind == KIND_X360) {
            x360_set_led(d, 0x00, "disconnect");
            d->led_off = 1;
        }
        d->turned_off = 1;
        d->ps_latch = (d->st.buttons & PAD_PS) != 0;
        d->ps_down_at = 0;
        d->announced = 0;
        d->slot = -1;
        /* The Nova speaks wired XInput. Keep the handle and keyboard guard
         * alive. A USB reset can re-enumerate it and lose turned_off. */
        int nova = nova_receiver(d);
        log_line("usb_pad: %s (%04x:%04x): slot %d disconnected; waiting for PS/Home tap or replug",
                 d->path, d->vid, d->pid, slot);
        if (mgr->on_detach) mgr->on_detach(slot);
        if (nova) {
            long started = now_ms();
            nova_probe(d);
            if (d->nova_sleep_active || d->nova_hold_until) {
                mgr->nova_watch_start = started;
                snprintf(mgr->nova_watch_path, sizeof mgr->nova_watch_path, "%s", d->path);
            }
            if (d->nova_sleep_active) return USB_DISCONNECT_NOVA_SLEEP;
        }
        return nova ? USB_DISCONNECT_NOVA : USB_DISCONNECT_GENERIC;
    }
    return USB_DISCONNECT_NONE;
}

int usb_pad_get_off(const usb_pad_mgr_t *mgr, int idx, char *label, size_t max,
                    uint16_t *vid, uint16_t *pid)
{
    int i, found = 0;

    if (!mgr || idx < 0) return 0;
    for (i = 0; i < MAX_USB_DEVS; i++) {
        const usb_dev_t *d = &mgr->devs[i];
        const char *name;

        if (!d->active || !d->turned_off) continue;
        if (found++ != idx) continue;
        name = nova_receiver(d) ? "GameSir Nova 2 Lite"
               : (d->profile ? d->profile->name : k_kind[d->kind]);
        if (label && max > 0) snprintf(label, max, "%s", name);
        if (vid) *vid = d->vid;
        if (pid) *pid = d->pid;
        return 1;
    }
    return 0;
}

void usb_pad_close(usb_pad_mgr_t *mgr)
{
    int i;

    if (!mgr) return;
    for (i = 0; i < MAX_USB_DEVS; i++) {
        usb_dev_t *d = &mgr->devs[i];
        if (!d->active) continue;
        /* Restore before a clean exit while the same receiver is reachable. */
        if (d->nova_hold_until) nova_reconfigure(d);
        if (d->nova_due && !d->gone) nova_restore(d);
        drop(mgr, d, "closed");
    }
    free(mgr);
}

/* What the console asks of the pad in `slot`: passed to its profile's output
 * report, which the reader thread sends. A pad whose rumble stops by itself
 * gets it again every rumble_refresh_ms while the motors are on. Returns 1 if
 * a pad took it. */
int usb_pad_output(usb_pad_mgr_t *mgr, int slot, const pad_output *out)
{
    int i;
    long now = now_ms();

    if (!mgr || !out) return 0;
    for (i = 0; i < MAX_USB_DEVS; i++) {
        usb_dev_t *d = &mgr->devs[i];
        int due;

        if (!d->h || !d->active || d->slot != slot) continue;
        if (!d->profile || !d->profile->build_output) return 0;
        pthread_mutex_lock(&d->lock);
        due = d->out_dirty || memcmp(&d->out_last, out, sizeof *out) != 0 ||
              ((out->strong || out->weak) && d->profile->rumble_refresh_ms > 0 &&
               now - d->out_ms >= d->profile->rumble_refresh_ms);
        if (due) {
            d->out_want = *out;
            d->out_dirty = 1;
        }
        pthread_mutex_unlock(&d->lock);
        return due ? 1 : 0;
    }
    return 0;
}
