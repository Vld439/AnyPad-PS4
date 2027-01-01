#include "ps4_vpad.h"
#include "log.h"
#include "util.h"

#include <sys/socket.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ---- ScePadData ------------------------------------------------------------
 *
 * As PS4 software sees it: 120 bytes, with acceleration before angular
 * velocity. */

typedef struct {
    uint16_t x, y;
    uint8_t  id;
    uint8_t  reserved[3];
} ScePadTouch;

typedef struct {
    uint8_t  touchNum;
    uint8_t  reserved[3];
    uint32_t reserved2;
    ScePadTouch touch[2];
} ScePadTouchData;

typedef struct {
    uint32_t buttons;
    uint8_t  lx, ly, rx, ry;
    uint8_t  l2, r2;
    uint8_t  padding[2];
    float    orientation[4];        /* x, y, z, w */
    float    acceleration[3];       /* g */
    float    angularVelocity[3];    /* rad/s */
    ScePadTouchData touchData;
    uint8_t  connected;
    uint64_t timestamp;             /* microseconds */
    uint8_t  extensionUnitData[16];
    uint8_t  connectedCount;
    uint8_t  reserved[2];
    uint8_t  deviceUniqueDataLen;
    uint8_t  deviceUniqueData[12];
} ScePadData;

_Static_assert(sizeof(ScePadData) == 120, "ScePadData must be 120 bytes");
_Static_assert(offsetof(ScePadData, touchData) == 52, "touch data offset");
_Static_assert(offsetof(ScePadData, timestamp) == 80, "timestamp offset");

/* ---- system interfaces --------------------------------------------------- */

int32_t sceUserServiceInitialize(void *params);
int32_t sceUserServiceGetInitialUser(int32_t *user);
int32_t sceUserServiceGetForegroundUser(int32_t *user);
int32_t sceUserServiceGetLoginUserIdList(int32_t list[4]);
int32_t scePadInit(void);
int32_t scePadSetProcessPrivilege(int32_t privilege);
int32_t scePadVirtualDeviceAddDevice(void *param, int32_t deviceType);
int32_t scePadVirtualDeviceInsertData(int32_t handle, const void *data);
/* What the console wants of a virtual pad: [3] strong motor, [4] weak motor,
 * [5..7] light bar RGB, in a 128-byte buffer (OneFamily's layout, from their
 * daemon's vpad.c). */
int32_t scePadVirtualDeviceGetRemoteSetting(int32_t handle, void *setting);
int32_t scePadVirtualDeviceDeleteDevice(int32_t handle);

/* From the payload SDK (ps4/kernel.h). */
uint64_t kernel_get_ucred_authid(pid_t pid);
int32_t  kernel_set_ucred_authid(pid_t pid, uint64_t authid);
int32_t  kernel_get_ucred_caps(pid_t pid, uint8_t caps[16]);
int32_t  kernel_set_ucred_caps(pid_t pid, const uint8_t caps[16]);

typedef struct {
    char reserved[45];
    char message[3075];
} notify_request;

int sceKernelSendNotificationRequest(int, notify_request *, size_t, int);

/* ---- state ------------------------------------------------------------------ */

#define T_IDENTIFY     10000    /* AddDevice to its DEVICE_ADDED line, at most */
#define T_AMBIGUITY      300    /* after a match, watch for a second one */
/* Between the end of one identification and the next AddDevice. Asked for
 * a few ms after the previous pad, a device was made but its DEVICE_ADDED
 * line never came (the ids skipped one: 8, 9 missing, a): asked again, the
 * first stayed on the console as a pad nobody drives, and the console waited
 * on it to say who is using it. Asked 2 s apart, every line came. */
#define T_SETTLE        2500
#define LINE_MAX_LEN    1024

enum { VP_FREE, VP_QUEUED, VP_WAIT_USER, VP_PENDING, VP_READY, VP_FAILED };

typedef struct {
    int st;
    int remove_when_found;      /* removed while being identified */
    int wait_user_logged;       /* waiting-for-sign-in logged once for this slot */
    int sys_off;                /* console requested Turn Off / removed this vpad */
    int insert_errs;            /* consecutive scePadVirtualDeviceInsertData errors */
    int32_t handle;
    uint64_t dev;
    pad_state last;             /* the pad's latest state, resent while PS is held from the menu */
    char label[40];             /* what drives it, for the menu ("Switch Pro", "red") */
    long ps_until;              /* ms; PS is added to the frames until then (0: not held) */
    int ps_active;              /* a frame with PS went out and the release is still to be sent */
    int retries;                /* asked again after no device came */
    int said_remote;            /* the console's first rumble was logged */
    long retry_at;              /* ms; not before then */
} vslot;

static int g_ready;                         /* vpad_init succeeded */
static int32_t g_user = -1;
static int g_user_svc_inited;
static long g_last_user_poll;
static int32_t g_users_logged[6] = { -2, -2, -2, -2, -2, -2 };
static vslot g_slot[MAX_PADS];
static pthread_mutex_t g_slot_mtx = PTHREAD_MUTEX_INITIALIZER;
static void ps_tick(long now);

/* The identification under way: one at a time, so a DEVICE_ADDED line can
 * only belong to the device just asked for. */
static int g_pending = -1;
static long g_t_add, g_t_match, g_next_add;
static int g_matches;
static uint64_t g_match_dev;
static int g_log_fd = -1, g_log_is_dev;
static int g_log_fd2 = -1;   /* /dev/klog, only when the server sends nothing */
static long g_t_open;
static long g_klog_retry_at;
static int g_klog_fail_logged;
static int g_other_disc_logged;
static int g_log_got;
static char g_line[LINE_MAX_LEN];
static size_t g_line_len;

/* Raw sensor counts to physical units, uncalibrated: Sony pads report
 * 8192 counts per g and 1024 per degree per second. */
#define ACCEL_PER_G      8192.0f
#define GYRO_PER_DEG_S   1024.0f
#define DEG_TO_RAD       0.01745329252f

int notify(const char *fmt, ...)
{
    notify_request req;
    va_list ap;
    int r;

    memset(&req, 0, sizeof req);
    va_start(ap, fmt);
    vsnprintf(req.message, sizeof req.message, fmt, ap);
    va_end(ap);
    r = sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
    log_line("notify: rc=%#x", (unsigned)r);
    return r;
}

/* ---- the kernel log ----------------------------------------------------------
 *
 * The device a virtual DualShock 4 becomes is only told in the kernel log,
 * and the console's native "Turn Off Device" menu disconnects a virtual pad
 * by logging sceMbusDisconnectDevice( 0x<DeviceId> ) / DEVICE_REMOVED (there
 * is no physical Bluetooth link for the console to drop).
 *
 * The log has one kernel reader, which usually belongs to the HEN's log
 * server (TCP 3232). So:
 *   - TCP localhost:3232 is used whenever available, kept open while any
 *     virtual pad is pending or live so console Turn Off events are caught;
 *   - /dev/klog is only opened during an active identification when the
 *     server is absent or silent, and closed immediately after identification
 *     so AnyPad never holds /dev/klog exclusively while idle or running. */

static void log_source_drain_fd(int fd)
{
    char buf[2048];
    long total = 0;

    while (fd >= 0 && total < 256L * 1024L) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n <= 0) break;
        total += (long)n;
    }
    g_line_len = 0;
}

static int log_source_open_tcp(void)
{
    struct sockaddr_in sin;
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    if (fd < 0) return -1;
    memset(&sin, 0, sizeof sin);
    sin.sin_family = AF_INET;
    sin.sin_port = htons(3232);
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&sin, sizeof sin) == 0) {
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
        g_log_is_dev = 0;
        g_t_open = now_ms();
        g_log_got = 0;
        g_klog_fail_logged = 0;
        log_source_drain_fd(fd);
        return fd;
    }
    close(fd);
    return -1;
}

static int log_source_open(void)
{
    int fd;

    g_t_open = now_ms();
    g_log_got = 0;
    g_log_fd2 = -1;

    fd = log_source_open_tcp();
    if (fd >= 0) return fd;

    fd = open("/dev/klog", O_RDONLY | O_NONBLOCK);
    if (fd >= 0) {
        g_log_is_dev = 1;
        g_line_len = 0;
        return fd;
    }
    log_line("vpad: no kernel log (no server on 3232, /dev/klog errno %d)", errno);
    return -1;
}

static void log_source_close_dev2(void)
{
    if (g_log_fd2 >= 0) {
        close(g_log_fd2);
        g_log_fd2 = -1;
    }
}

static void log_source_close(void)
{
    if (g_log_fd >= 0) close(g_log_fd);
    if (g_log_fd2 >= 0) close(g_log_fd2);
    g_log_fd = g_log_fd2 = -1;
    g_log_is_dev = 0;
    g_line_len = 0;
}

static int any_slot_watching(void)
{
    int i, watching = 0;

    pthread_mutex_lock(&g_slot_mtx);
    for (i = 0; i < MAX_PADS; i++)
        if (g_slot[i].st == VP_READY || g_slot[i].st == VP_PENDING) {
            watching = 1;
            break;
        }
    pthread_mutex_unlock(&g_slot_mtx);
    return watching;
}

static uint64_t hex_after(const char *s, const char *key)
{
    const char *p = strstr(s, key);
    uint64_t v = 0;
    int digits = 0;

    if (!p) return 0;
    p += strlen(key);
    while (*p == ':' || *p == '=' || *p == ' ') p++;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    while (isxdigit((unsigned char)*p) && digits++ < 16) {
        char c = *p++;
        v = v << 4 | (uint64_t)(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10);
    }
    return v;
}

/* Parses an exact 0x<hex> value (1..16 hex digits, non-zero) starting at *pp
 * and advances *pp past the hex digits. Returns 1 on valid non-zero value. */
static int parse_hex_token(const char **pp, uint64_t *out)
{
    const char *p = *pp;
    uint64_t v = 0;
    int digits = 0;

    if (p[0] != '0' || (p[1] != 'x' && p[1] != 'X')) return 0;
    p += 2;
    if (!isxdigit((unsigned char)*p)) return 0;
    while (isxdigit((unsigned char)*p)) {
        char c = *p++;
        if (++digits > 16) return 0;
        v = (v << 4) | (uint64_t)(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10);
    }
    if (v == 0) return 0;
    *pp = p;
    *out = v;
    return 1;
}

static int parse_call_arg_hex(const char *line, const char *fn_open, uint64_t *out_dev)
{
    const char *p = strstr(line, fn_open);
    uint64_t v = 0;

    if (!p) return 0;
    p += strlen(fn_open);
    while (*p == ' ' || *p == '\t') p++;
    if (!parse_hex_token(&p, &v)) return 0;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != ')') return 0;
    *out_dev = v;
    return 1;
}

static int is_own_log_line(const char *line)
{
    return strstr(line, "klog[slot") != NULL ||
           strstr(line, "klog:") != NULL ||
           strstr(line, "vpad:") != NULL ||
           strstr(line, "console requested disconnect") != NULL ||
           strstr(line, "console removed virtual pad") != NULL;
}

int vpad_klog_parse_disconnect(const char *line, uint64_t *out_dev)
{
    static const char *const calls[] = {
        "sceMbusDisconnectDevice(",
        "sceHidControlDisconnectDevice(",
        "scePadDisconnectDevice(",
    };
    const char *p;
    uint64_t dev = 0;
    size_t i;

    if (out_dev) *out_dev = 0;
    if (!line || !line[0] || is_own_log_line(line)) return 0;

    for (i = 0; i < sizeof calls / sizeof calls[0]; i++) {
        if (parse_call_arg_hex(line, calls[i], &dev)) {
            if (out_dev) *out_dev = dev;
            return 1;
        }
    }
    if (strstr(line, "SCE_MBUS_EVENT_DEVICE_REMOVED")) {
        p = strstr(line, "DeviceId");
        if (p) {
            p += 8;
            while (*p == ':' || *p == '=' || *p == ' ') p++;
            if (parse_hex_token(&p, &dev) && !isalnum((unsigned char)*p)) {
                if (out_dev) *out_dev = dev;
                return 2;
            }
        }
    }
    return 0;
}

/* Watches kernel-log lines for console-initiated disconnects ("Turn Off
 * Device" -> sceMbusDisconnectDevice / SCE_MBUS_EVENT_DEVICE_REMOVED) on
 * our live virtual pads. Ignores unrelated/physical controllers. */
static void on_klog_line(const char *line)
{
    uint64_t disc_dev = 0;
    int kind = vpad_klog_parse_disconnect(line, &disc_dev);
    int matched_slot = -1, already_off = 0;
    int i;

    if (!kind) return;

    pthread_mutex_lock(&g_slot_mtx);
    for (i = 0; i < MAX_PADS; i++) {
        vslot *v = &g_slot[i];
        if (v->st != VP_READY || !v->dev) continue;
        if (disc_dev == v->dev) {
            matched_slot = i;
            already_off = v->sys_off;
            v->sys_off = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_slot_mtx);

    if (matched_slot >= 0) {
        if (!already_off)
            log_line("slot %d: %s", matched_slot,
                     kind == 1 ? "console requested disconnect" : "console removed virtual pad");
    } else if (g_other_disc_logged < 16) {
        g_other_disc_logged++;
        log_line("klog: disconnect event (kind=%d) for non-AnyPad device (ignored)", kind);
    }
}

/* A virtual DualShock 4 appearing:
 *   #LOGIN MGR# Receive Event : SCE_MBUS_EVENT_DEVICE_ADDED [DeviceId:0x1d0304][type:1][subType:2]
 * A headset comes as [type:2][subType:10]. A real pad plugged in meanwhile
 * looks the same: that case is left alone as ambiguous. */
static uint64_t virtual_device_in(const char *line)
{
    if (!strstr(line, "DEVICE_ADDED")) return 0;
    if (!strstr(line, "[type:1]")) return 0;
    /* A pad on the console's own ports re-registers with the low byte 0
     * (0x30300, 0x90300); the virtual ones never have it (0x1d0304, 0xd030c). */
    if ((hex_after(line, "DeviceId") & 0xFF) == 0) return 0;
    return hex_after(line, "DeviceId");
}

/* The bytes of a read: lines are cut and looked at. */
static void log_feed(const char *buf, ssize_t n)
{
    ssize_t i;

    for (i = 0; i < n; i++) {
        uint64_t dev;
        if (buf[i] == '\r') continue;
        if (buf[i] != '\n' && g_line_len < sizeof g_line - 1) {
            g_line[g_line_len++] = buf[i];
            continue;
        }
        g_line[g_line_len] = '\0';
        g_line_len = 0;
        on_klog_line(g_line);
        dev = virtual_device_in(g_line);
        if (!dev || g_pending < 0) continue;
        if (g_matches == 0) {
            g_match_dev = dev;
            g_t_match = now_ms();
        }
        if (g_matches == 0 || dev != g_match_dev) g_matches++;
    }
}

/* Reads what the log has, a bounded amount per call. A HEN's log server takes
 * the connection and hands out nothing when another payload got the log first
 * (PS4Mount keeps it): if no line comes in a second and a half, the device is
 * opened too, for this identification only, and both are read. */
static void log_source_read(long now)
{
    char buf[1024];
    int rounds, k;

    if (g_log_fd2 < 0 && g_matches == 0 && g_pending >= 0 && now - g_t_add > 1000) {
        /* the server hands out its lines to one reader (PS4Mount keeps it): the
         * line of the device just added never came, so the device is read too,
         * for the rest of this identification */
        g_log_fd2 = open("/dev/klog", O_RDONLY | O_NONBLOCK);
        if (g_log_fd2 >= 0) {
            g_log_is_dev = 1;
            log_line("vpad: no device line from the log server, /dev/klog read too");
        }
    }
    for (k = 0; k < 2; k++) {
        int fd = k ? g_log_fd2 : g_log_fd;
        if (fd < 0) continue;
        for (rounds = 0; rounds < 8; rounds++) {
            ssize_t n = read(fd, buf, sizeof buf);
            if (n > 0) {
                g_log_got += (int)n;
                log_feed(buf, n);
                continue;
            }
            if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                int err = (n < 0) ? errno : 0;
                if (k == 0) {
                    if (!g_klog_fail_logged) {
                        log_line("vpad: kernel log stream closed (n=%zd, errno=%d), will reconnect", n, err);
                        g_klog_fail_logged = 1;
                    }
                    close(g_log_fd);
                    g_log_fd = -1;
                    g_log_is_dev = 0;
                    g_line_len = 0;
                    g_klog_retry_at = now + 5000;
                } else {
                    log_source_close_dev2();
                }
            }
            break;
        }
    }
}

/* ---- users and privileges ---------------------------------------------------- */

/* A signed-in user, preferring the initial one (who owns the console), then
 * the foreground one. -1 if nobody is signed in: the console then has nobody
 * to give a new pad to, so none is made. */
static int32_t main_user(void)
{
    int32_t login[4] = { -1, -1, -1, -1 }, init = -1, fore = -1, seen[6];
    int i;

    if (sceUserServiceGetLoginUserIdList(login) != 0) login[0] = login[1] = login[2] = login[3] = -1;
    if (sceUserServiceGetInitialUser(&init) != 0) init = -1;
    if (sceUserServiceGetForegroundUser(&fore) != 0) fore = -1;

    memcpy(seen, login, sizeof login);
    seen[4] = init;
    seen[5] = fore;
    if (memcmp(seen, g_users_logged, sizeof seen) != 0) {       /* log it when it changes */
        memcpy(g_users_logged, seen, sizeof seen);
        log_line("users: sign-in state changed");
    }
    for (i = 0; i < 4; i++) if (init != -1 && login[i] == init) return init;
    for (i = 0; i < 4; i++) if (fore != -1 && login[i] == fore) return fore;
    for (i = 0; i < 4; i++) if (login[i] != -1 && login[i] != 0) return login[i];
    return -1;
}

int32_t vpad_probe_user(void)
{
    int32_t u;

    if (!g_user_svc_inited) {
        int32_t r = sceUserServiceInitialize(NULL);
        g_user_svc_inited = 1;
        if (r != 0)
            log_line("vpad: sceUserServiceInitialize %#x (already initialised is fine)", (unsigned)r);
    }
    u = main_user();
    if (u != -1) {
        if (g_user != u && g_ready)
            log_line("vpad: main user resolved");
        g_user = u;
    }
    return u;
}

int32_t vpad_current_user(void)
{
    return g_user;
}

/* System-service credentials: MBus refuses a plain payload. Every step is
 * checked and read back; on any failure the original credentials are put
 * back and virtual pads stay off. */
static uint64_t g_orig_authid;
static uint8_t g_orig_caps[16];
static int g_have_orig;
static int g_raised;

/* Sets credentials and reads them back. Returns 0 if they did not stick. */
static int set_creds(uint64_t authid, const uint8_t caps[16])
{
    pid_t me = getpid();
    uint8_t now_caps[16];

    return kernel_set_ucred_authid(me, authid) == 0 && kernel_set_ucred_caps(me, caps) == 0 &&
           kernel_get_ucred_authid(me) == authid && kernel_get_ucred_caps(me, now_caps) == 0 &&
           memcmp(now_caps, caps, 16) == 0;
}

static int elevate(void)
{
    static const uint8_t caps[16] = {
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    };
    pid_t me = getpid();

    if (!g_have_orig) {
        g_orig_authid = kernel_get_ucred_authid(me);
        if (!g_orig_authid || kernel_get_ucred_caps(me, g_orig_caps) != 0) {
            log_line("vpad: cannot read our credentials");
            return 0;
        }
        g_have_orig = 1;
    }
    if (!set_creds(0x3800000000010003ull, caps)) {
        log_line("vpad: credentials not raised; putting the old ones back");
        set_creds(g_orig_authid, g_orig_caps);
        g_raised = 0;
        return 0;
    }
    g_raised = 1;
    return 1;
}

int vpad_creds_restore(void)
{
    if (!g_have_orig || !g_raised) return 1;
    if (!set_creds(g_orig_authid, g_orig_caps)) {
        log_line("vpad: could not put the original credentials back");
        return 0;
    }
    g_raised = 0;
    log_line("vpad: original credentials restored");
    return 1;
}

int vpad_creds_raise(void)
{
    return g_raised || elevate();
}

int vpad_init(void)
{
    int32_t r;

    if (!elevate()) return 0;
    if ((r = sceUserServiceInitialize(NULL)) != 0)
        log_line("vpad: sceUserServiceInitialize %#x (already initialised is fine)", (unsigned)r);
    g_user_svc_inited = 1;

    /* scePadInit first: scePadSetProcessPrivilege before it answers
     * 0x80920005, "not initialised". The privilege call is not checked as a
     * precondition: the virtual device calls report their own errors. */
    if ((r = scePadInit()) != 0) {
        log_line("vpad: scePadInit failed: %#x", (unsigned)r);
        /* It may refuse the raised authid: try again as the payload. */
        log_line("vpad: our authid was %#llx; trying scePadInit with it", (unsigned long long)g_orig_authid);
        if (!vpad_creds_restore() || (r = scePadInit()) != 0) {
            log_line("vpad: scePadInit failed again: %#x", (unsigned)r);
            return 0;
        }
        log_line("vpad: scePadInit works with the original credentials");
    }
    if ((r = scePadSetProcessPrivilege(1)) != 0)
        log_line("vpad: scePadSetProcessPrivilege answered %#x, carrying on", (unsigned)r);
    g_user = main_user();
    g_last_user_poll = 0;
    log_line("vpad: signed in=%d", g_user != -1);
    g_ready = 1;
    return 1;
}

/* ---- virtual pads ----------------------------------------------------------- */

int vpad_add(int slot)
{
    int ok = 0;

    if (slot < 0 || slot >= MAX_PADS) return 0;
    pthread_mutex_lock(&g_slot_mtx);
    if (g_ready && g_slot[slot].st == VP_FREE) {
        memset(&g_slot[slot], 0, sizeof g_slot[slot]);
        g_slot[slot].st = VP_QUEUED;
        g_slot[slot].handle = -1;
        ok = 1;
    }
    pthread_mutex_unlock(&g_slot_mtx);
    return ok;
}

void vpad_label(int slot, const char *label)
{
    if (slot < 0 || slot >= MAX_PADS) return;
    pthread_mutex_lock(&g_slot_mtx);
    snprintf(g_slot[slot].label, sizeof g_slot[slot].label, "%s", label ? label : "");
    pthread_mutex_unlock(&g_slot_mtx);
}

int vpad_get(int slot, char *label, size_t max, pad_state *st)
{
    int live = 0;

    if (slot < 0 || slot >= MAX_PADS) return 0;
    pthread_mutex_lock(&g_slot_mtx);
    if (g_slot[slot].st == VP_READY) {
        if (label && max) snprintf(label, max, "%s", g_slot[slot].label);
        if (st) *st = g_slot[slot].last;
        live = 1;
    }
    pthread_mutex_unlock(&g_slot_mtx);
    return live;
}

/* The PS4 takes device type 1 for a DualShock 4 (found by trying 0..3 on
 * firmware 13.52: 0 is refused, 1-3 all answer 0x803b0006 yet add a pad;
 * only 1 has been seen bound and fed). */
#define PS4_DEVICE_TYPE 1

static int32_t add_device(int32_t param[8])
{
    int i;
    int32_t r;

    for (i = 0; i < 8; i++) param[i] = (int32_t)0xDEADBEEF;
    param[0] = 32;
    param[1] = 1;
    r = scePadVirtualDeviceAddDevice(param, PS4_DEVICE_TYPE);
    log_line("vpad: AddDevice type %d: %#x", PS4_DEVICE_TYPE, (unsigned)r);
    return r;
}

static void start_identification(int slot, long now)
{
    int32_t param[8];
    int32_t r;

    g_user = main_user();                       /* always check live signed-in user */
    if (g_user == -1) {
        int do_log = 0;

        pthread_mutex_lock(&g_slot_mtx);
        if (g_slot[slot].st == VP_QUEUED || g_slot[slot].st == VP_WAIT_USER) {
            if (!g_slot[slot].wait_user_logged) {
                g_slot[slot].wait_user_logged = 1;
                do_log = 1;
            }
            g_slot[slot].st = VP_WAIT_USER;
            g_slot[slot].retry_at = now + 1000;
        }
        pthread_mutex_unlock(&g_slot_mtx);
        if (do_log) log_line("slot %d: nobody signed in, waiting for sign-in", slot);
        return;
    }
    pthread_mutex_lock(&g_slot_mtx);
    if (g_slot[slot].st != VP_QUEUED && g_slot[slot].st != VP_WAIT_USER) {
        pthread_mutex_unlock(&g_slot_mtx);
        return;
    }
    g_slot[slot].wait_user_logged = 0;
    pthread_mutex_unlock(&g_slot_mtx);
    if (!vpad_creds_raise()) {
        pthread_mutex_lock(&g_slot_mtx);
        if (g_slot[slot].st != VP_FREE) g_slot[slot].st = VP_FAILED;
        pthread_mutex_unlock(&g_slot_mtx);
        return;
    }
    if (g_log_fd >= 0 && !g_log_is_dev) {
        log_source_read(now);           /* reuse live TCP klog watcher; drain old lines */
    }
    if (g_log_fd < 0) {
        g_log_fd = log_source_open();
        if (g_log_fd < 0) {
            pthread_mutex_lock(&g_slot_mtx);
            if (g_slot[slot].st != VP_FREE) g_slot[slot].st = VP_FAILED;
            pthread_mutex_unlock(&g_slot_mtx);
            return;
        }
        log_source_read(now);           /* what came before is not ours */
    }
    g_matches = 0;
    g_match_dev = 0;

    /* Mark VP_PENDING before AddDevice so a concurrent vpad_remove() sets
     * remove_when_found instead of clearing the slot under AddDevice. */
    pthread_mutex_lock(&g_slot_mtx);
    if (g_slot[slot].st == VP_FREE) {
        pthread_mutex_unlock(&g_slot_mtx);
        if (g_log_is_dev || !any_slot_watching()) log_source_close();
        return;
    }
    g_slot[slot].st = VP_PENDING;
    pthread_mutex_unlock(&g_slot_mtx);

    /* The parameter block: size 32, user 1, the rest marked so that a call
     * writing into it shows in the log. */
    r = add_device(param);
    log_line("slot %d: AddDevice %#x, block %08x %08x %08x %08x %08x %08x", slot, (unsigned)r,
             (unsigned)param[2], (unsigned)param[3], (unsigned)param[4], (unsigned)param[5],
             (unsigned)param[6], (unsigned)param[7]);
    g_pending = slot;
    g_t_add = now_ms();
}

static void delete_device_clean(int slot, int32_t handle)
{
    ScePadData neutral;
    struct timespec ts;
    int32_t dr;

    /* Flush one neutral frame so SceShellCore never latches a held button
     * (e.g. PS or Cross when pressing Turn Off Device). */
    memset(&neutral, 0, sizeof neutral);
    neutral.lx = neutral.ly = neutral.rx = neutral.ry = 128;
    neutral.orientation[3] = 1.0f;
    neutral.acceleration[1] = -1.0f;
    neutral.connected = 1;
    neutral.connectedCount = 1;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    neutral.timestamp = (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
    (void)scePadVirtualDeviceInsertData(handle, &neutral);

    dr = scePadVirtualDeviceDeleteDevice(handle);
    if (dr != 0) {
        usleep(20000);
        dr = scePadVirtualDeviceDeleteDevice(handle);
    }
    log_line("slot %d: virtual DualShock 4 removed (handle %#x, rc %#x)", slot, (unsigned)handle, (unsigned)dr);
}

static void finish_identification(long now)
{
    vslot *v = &g_slot[g_pending];
    int slot = g_pending;
    int removed = 0;
    int32_t handle;

    if (g_matches == 0 && now - g_t_add < T_IDENTIFY) return;
    if (g_matches == 1 && now - g_t_match < T_AMBIGUITY && now - g_t_add < T_IDENTIFY) return;

    g_pending = -1;
    g_next_add = now + T_SETTLE;
    /* Always release /dev/klog immediately; keep TCP localhost:3232 open while
     * any virtual pad is live so console Turn Off events are detected. */
    log_source_close_dev2();
    if (g_log_is_dev) log_source_close();

    if (g_matches != 1) {
        int retries = 0;

        pthread_mutex_lock(&g_slot_mtx);
        if (v->remove_when_found) {
            memset(v, 0, sizeof *v);
            removed = 1;
        } else {
            v->st = VP_FAILED;
            /* No line in T_IDENTIFY: most likely no device. Asked again once
             * only: if a device was made after all and its line lost, every new
             * try leaves one more pad on the console that nobody drives. */
            if (g_matches == 0 && v->retries < 1) {
                v->retries++;
                v->retry_at = now + 2000;
                v->st = VP_QUEUED;
                retries = v->retries;
            }
        }
        pthread_mutex_unlock(&g_slot_mtx);
        if (!any_slot_watching() && g_log_fd >= 0) log_source_close();
        if (removed) {
            log_line("slot %d: identification abandoned (%d candidates): its pad left meanwhile", slot, g_matches);
            return;
        }
        /* Unknown or ambiguous: nothing is bound, inserted into or deleted. */
        log_line("slot %d: virtual pad not identified (%d candidates), left alone", slot, g_matches);
        if (retries > 0)
            log_line("slot %d: asking again in 2 s (%d)", slot, retries);
        return;
    }

    handle = (int32_t)(g_match_dev & 0xFFFFFFFFu);
    pthread_mutex_lock(&g_slot_mtx);
    if (v->remove_when_found) {
        memset(v, 0, sizeof *v);
        removed = 1;
    } else {
        v->dev = g_match_dev;
        v->handle = handle;
        v->st = VP_READY;
    }
    pthread_mutex_unlock(&g_slot_mtx);
    if (removed) {
        if (!any_slot_watching() && g_log_fd >= 0) log_source_close();
        delete_device_clean(slot, handle);
        log_line("slot %d: device %#llx removed: its pad left meanwhile", slot,
                 (unsigned long long)g_match_dev);
        return;
    }
    /* Not bound to a user: sceMbusBindDeviceWithUserId faults on the PS4.
     * The console gives the pad an owner itself (or asks who is using it,
     * which the pad can answer). */
    log_line("slot %d: device %#llx ready, owner left to the console", slot, (unsigned long long)g_match_dev);
}

void vpad_poll(long now)
{
    int i, pick = -1;

    if (!g_ready) return;
    ps_tick(now);
    if (g_user == -1 && now - g_last_user_poll >= 1000) {
        int32_t u;
        g_last_user_poll = now;
        u = main_user();
        if (u != -1) {
            g_user = u;
            log_line("vpad: main user signed in");
        }
    }
    if (g_pending >= 0) {
        log_source_read(now);
        finish_identification(now);
        return;
    }
    if (any_slot_watching()) {
        if (g_log_fd >= 0 && !g_log_is_dev) {
            log_source_read(now);
        } else if (g_log_fd < 0 && now >= g_klog_retry_at) {
            g_log_fd = log_source_open_tcp();
            if (g_log_fd < 0)
                g_klog_retry_at = now + 5000;
            else
                log_line("vpad: klog watcher connected (localhost:3232)");
        }
    } else if (g_log_fd >= 0) {
        log_source_close();
    }
    if (now < g_next_add) return;
    pthread_mutex_lock(&g_slot_mtx);
    for (i = 0; i < MAX_PADS; i++) {
        if ((g_slot[i].st == VP_QUEUED && now >= g_slot[i].retry_at) ||
            (g_slot[i].st == VP_WAIT_USER && (g_user != -1 || now >= g_slot[i].retry_at))) {
            pick = i;
            break;
        }
    }
    pthread_mutex_unlock(&g_slot_mtx);
    if (pick >= 0) start_identification(pick, now);
}

int vpad_live(int slot)
{
    int live;

    if (slot < 0 || slot >= MAX_PADS) return 0;
    pthread_mutex_lock(&g_slot_mtx);
    live = g_slot[slot].st == VP_READY && !g_slot[slot].sys_off;
    pthread_mutex_unlock(&g_slot_mtx);
    return live;
}

int vpad_sys_off(int slot)
{
    int off;

    if (slot < 0 || slot >= MAX_PADS) return 0;
    pthread_mutex_lock(&g_slot_mtx);
    off = g_slot[slot].st == VP_READY && g_slot[slot].sys_off;
    pthread_mutex_unlock(&g_slot_mtx);
    return off;
}

/* One frame to the virtual pad: the pad's state, with PS added while the menu
 * is "holding" it. */
static void send_frame(int slot, const pad_state *st)
{
    ScePadData d;
    struct timespec ts;
    int32_t handle = -1;
    int live = 0, ps_held = 0, i;

    if (slot < 0 || slot >= MAX_PADS) return;
    pthread_mutex_lock(&g_slot_mtx);
    if (g_slot[slot].st == VP_READY && !g_slot[slot].sys_off) {
        live = 1;
        handle = g_slot[slot].handle;
        ps_held = g_slot[slot].ps_until != 0;
    }
    pthread_mutex_unlock(&g_slot_mtx);
    if (!live) return;

    memset(&d, 0, sizeof d);
    d.buttons = st->buttons | (ps_held ? PAD_PS : 0);
    d.lx = st->lx;
    d.ly = st->ly;
    d.rx = st->rx;
    d.ry = st->ry;
    d.l2 = st->l2;
    d.r2 = st->r2;
    d.orientation[3] = 1.0f;
    if (st->has_motion) {
        for (i = 0; i < 3; i++) {
            d.acceleration[i] = st->accel[i] / ACCEL_PER_G;
            d.angularVelocity[i] = st->gyro[i] / GYRO_PER_DEG_S * DEG_TO_RAD;
        }
    } else {
        d.acceleration[1] = -1.0f;      /* at rest, held level */
    }
    if (st->has_touch) {
        for (i = 0; i < 2; i++) {
            ScePadTouch *t = &d.touchData.touch[d.touchData.touchNum];
            if (!st->touch[i].down) continue;
            t->x = st->touch[i].x;
            t->y = st->touch[i].y;
            t->id = st->touch[i].id;
            d.touchData.touchNum++;
        }
    }
    d.connected = 1;
    d.connectedCount = 1;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    d.timestamp = (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;

    int32_t ret = scePadVirtualDeviceInsertData(handle, &d);
    if (ret == 0) {
        pthread_mutex_lock(&g_slot_mtx);
        if (g_slot[slot].st == VP_READY && g_slot[slot].handle == handle)
            g_slot[slot].insert_errs = 0;
        pthread_mutex_unlock(&g_slot_mtx);
    } else {
        int errs = 0, tripped = 0;
        pthread_mutex_lock(&g_slot_mtx);
        if (g_slot[slot].st == VP_READY && g_slot[slot].handle == handle) {
            errs = ++g_slot[slot].insert_errs;
            if (errs >= 5 && !g_slot[slot].sys_off) {
                g_slot[slot].sys_off = 1;
                tripped = 1;
            }
        }
        pthread_mutex_unlock(&g_slot_mtx);
        if (errs == 1 || errs % 250 == 0)
            log_line("slot %d: insertData failed %#x (handle %#x, errs=%d)",
                     slot, (unsigned)ret, (unsigned)handle, errs);
        if (tripped)
            log_line("slot %d: virtual pad refused input %d times (%#x), marking disconnected",
                     slot, errs, (unsigned)ret);
    }
}

int vpad_remote(int slot, pad_output *out)
{
    uint8_t set[128];
    int32_t r;

    if (!out || slot < 0 || slot >= MAX_PADS) return 0;
    pthread_mutex_lock(&g_slot_mtx);
    if (g_slot[slot].st != VP_READY || g_slot[slot].sys_off) {
        pthread_mutex_unlock(&g_slot_mtx);
        return 0;
    }
    memset(set, 0, sizeof set);
    r = scePadVirtualDeviceGetRemoteSetting(g_slot[slot].handle, set);
    if (r != 0) {
        pthread_mutex_unlock(&g_slot_mtx);
        return 0;
    }
    out->strong = set[3];
    out->weak = set[4];
    out->r = set[5];
    out->g = set[6];
    out->b = set[7];
    /* One line the first time the console says something, to see the layout
     * and that the call works on this firmware. */
    if ((out->strong || out->weak || out->r || out->g || out->b) && !g_slot[slot].said_remote) {
        g_slot[slot].said_remote = 1;
        log_line("slot %d: console asks rumble %u/%u light %u,%u,%u (raw %02X %02X %02X %02X %02X %02X %02X %02X)",
                 slot, out->strong, out->weak, out->r, out->g, out->b,
                 set[0], set[1], set[2], set[3], set[4], set[5], set[6], set[7]);
    }
    pthread_mutex_unlock(&g_slot_mtx);
    return 1;
}

void vpad_update(int slot, const pad_state *st)
{
    int live = 0;

    if (slot < 0 || slot >= MAX_PADS || !st) return;
    pthread_mutex_lock(&g_slot_mtx);
    if (g_slot[slot].st == VP_READY && !g_slot[slot].sys_off) {
        g_slot[slot].last = *st;
        live = 1;
    }
    pthread_mutex_unlock(&g_slot_mtx);
    if (live) send_frame(slot, st);
}

/* Holds PS on a virtual pad for `ms`, as pressing the PS button on the pad
 * would: the console hands the pad over to its user, or opens its menu. */
int vpad_press_ps(int slot, int ms)
{
    pad_state last;
    int live = 0;

    if (slot < 0 || slot >= MAX_PADS || ms <= 0) return 0;
    pthread_mutex_lock(&g_slot_mtx);
    if (g_slot[slot].st == VP_READY && !g_slot[slot].sys_off) {
        g_slot[slot].ps_until = now_ms() + ms;
        g_slot[slot].ps_active = 1;
        last = g_slot[slot].last;
        live = 1;
    }
    pthread_mutex_unlock(&g_slot_mtx);
    if (!live) return 0;
    log_line("slot %d: PS pressed from the menu (%d ms)", slot, ms);
    send_frame(slot, &last);
    return 1;
}

/* Keeps the PS frames going (the pad may be silent) and ends the press. */
static void ps_tick(long now)
{
    int i;

    for (i = 0; i < MAX_PADS; i++) {
        pad_state last;
        int send = 0;

        pthread_mutex_lock(&g_slot_mtx);
        if (g_slot[i].ps_active && g_slot[i].st == VP_READY && !g_slot[i].sys_off) {
            if (g_slot[i].ps_until && now >= g_slot[i].ps_until)
                g_slot[i].ps_until = 0;       /* released */
            last = g_slot[i].last;
            send = 1;
            if (!g_slot[i].ps_until) g_slot[i].ps_active = 0;
        }
        pthread_mutex_unlock(&g_slot_mtx);
        if (send) send_frame(i, &last);
    }
}

/* Removes only what this instance created and identified. */
void vpad_remove(int slot)
{
    int32_t del_handle = -1;
    int do_delete = 0;

    if (slot < 0 || slot >= MAX_PADS) return;
    pthread_mutex_lock(&g_slot_mtx);
    {
        vslot *v = &g_slot[slot];
        switch (v->st) {
        case VP_READY:
            del_handle = v->handle;
            do_delete = 1;
            memset(v, 0, sizeof *v);
            break;
        case VP_PENDING:
            v->remove_when_found = 1;       /* finish_identification deletes it */
            break;
        default:
            memset(v, 0, sizeof *v);
            break;
        }
    }
    pthread_mutex_unlock(&g_slot_mtx);
    if (do_delete)
        delete_device_clean(slot, del_handle);
    if (g_pending < 0 && !any_slot_watching() && g_log_fd >= 0)
        log_source_close();
}

void vpad_shutdown(void)
{
    int32_t del_handles[MAX_PADS];
    int del_mask = 0;
    int i;

    log_source_close();
    g_pending = -1;
    g_matches = 0;
    g_match_dev = 0;
    g_next_add = 0;
    g_klog_retry_at = 0;
    g_klog_fail_logged = 0;
    g_other_disc_logged = 0;
    pthread_mutex_lock(&g_slot_mtx);
    g_ready = 0;
    for (i = 0; i < MAX_PADS; i++) {
        vslot *v = &g_slot[i];
        if (v->st == VP_READY) {
            del_handles[i] = v->handle;
            del_mask |= (1 << i);
        }
        memset(v, 0, sizeof *v);
    }
    pthread_mutex_unlock(&g_slot_mtx);
    for (i = 0; i < MAX_PADS; i++) {
        if (del_mask & (1 << i))
            delete_device_clean(i, del_handles[i]);
    }
    g_user = -1;
    g_user_svc_inited = 0;
    g_last_user_poll = 0;
    for (i = 0; i < 6; i++) g_users_logged[i] = -2;
    vpad_creds_restore();
}
