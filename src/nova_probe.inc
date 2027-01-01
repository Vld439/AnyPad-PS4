/* Private to usb_pad.c. Verified sleep by default, one-shot experiments
 * only after virtual removal. See NOVA-PROBES.md for wire evidence. */
#ifndef NOVA_DIR
#define NOVA_DIR "/data/anypad"
#endif
#define NOVA_WAIT_MS 80000
#define NOVA_FLAG NOVA_DIR "/nova_probe"
#define NOVA_RESTORE NOVA_DIR "/nova_restore"

typedef struct {
    uint8_t in, out, config, attributes;
    int report_len, trace;
} nova_link;

static void nova_raw(const char *what, const uint8_t *p, int n)
{
    char hex[129];
    for (int off = 0; off < n; off += 64) {
        int len = n - off > 64 ? 64 : n - off;
        for (int i = 0; i < len; ++i)
            snprintf(hex + 2 * i, 3, "%02x", p[off + i]);
        log_line("nova: %s +%d %s", what, off, hex);
    }
}

static int nova_result(const char *what, int rc, int done, int expected)
{
    const char *status = USBD_ERR(rc, USBD_TIMEOUT)     ? "timeout"
                         : USBD_ERR(rc, 9)              ? "STALL"
                         : USBD_ERR(rc, USBD_NO_DEVICE) ? "gone"
                         : rc < 0                       ? "error"
                         : done != expected             ? "short"
                                                        : "ok";
    log_line("nova: %s %s rc=%#x bytes=%d/%d", what, status, (unsigned)rc, done, expected);
    return rc >= 0 && done == expected;
}

/* One FF7A Application, with either direct reports or one Physical child
 * wrapping both reports (3537:1098). Collections do not add report IDs. */
static int nova_report(const uint8_t *p, int n)
{
    unsigned size = 0, count = 0, page = 0;
    int depth = 0, physical = 0, in = 0, out = 0;
    for (int i = 0; i < n;) {
        unsigned tag = p[i++], len = tag & 3, v = 0;
        if (len == 3) len = 4;
        if (tag == 0xfe || i + (int)len > n) return 0;
        for (unsigned k = 0; k < len; ++k)
            v |= (unsigned)p[i++] << (8 * k);
        switch (tag & 0xfc) {
        case 0x04:
            page = v;
            break;
        case 0x74:
            size = v;
            break;
        case 0x94:
            count = v;
            break;
        case 0x84:
        case 0xa4:
        case 0xb4:
            return 0;
        case 0xa0:
            if (tag != 0xa1 || page != 0xff7a) return 0;
            if (depth == 0 && v == 1) {
                depth = 1;
            } else if (depth == 1 && v == 0 && !physical && !in && !out) {
                physical = 1;
                depth = 2;
            } else {
                return 0;
            }
            break;
        case 0x80:
        case 0x90:
            if (depth != 1 + physical || page != 0xff7a || size != 8 || count != 64 ||
                !len || (v & 1))
                return 0;
            if ((tag & 0xfc) == 0x80)
                in++;
            else
                out++;
            break;
        case 0xc0:
            if (tag != 0xc0 || !depth || in != 1 || out != 1) return 0;
            if (--depth == 0) return i == n;
            break;
        }
    }
    return 0;
}

static int nova_validate(usb_dev_t *d, nova_link *l)
{
    uint8_t b[1024];
    int n, iface = -1, endpoints = 0;
    uint32_t used = 0;
    static const uint8_t classes[][3] = {{255, 93, 1}, {3, 1, 1}, {3, 0, 0}};
    if (!nova_receiver(d) || d->iface || d->gone || d->claimed_mask != 7) return 0;
    n = U.ctrl(d->h, 0x80, 6, 0x0200, 0, b, sizeof b, 150);
    if (n < 0) return nova_result("config descriptor", n, n, 9);
    if (n < 9 || n > (int)sizeof b || b[0] != 9 || b[1] != 2 || n != b[2] + 256 * b[3] || b[4] != 3 || !b[5])
        return 0;
    if (l->trace) nova_raw("config", b, n);
    l->config = b[5];
    l->attributes = b[7];
    for (int i = 9; i < n;) {
        uint8_t *p = b + i;
        if (n - i < 2 || p[0] < 2 || p[0] > n - i) return 0;
        if (p[1] == 4) {
            if (++iface > 2 || p[0] < 9 || p[2] != iface || p[3] || memcmp(p + 5, classes[iface], 3))
                return 0;
            if (iface == 2) endpoints = p[4];
        } else if (iface == 2 && p[1] == 0x21) {
            if (p[0] < 9 || p[5] != 1 || p[6] != 0x22) return 0;
            l->report_len = p[7] + 256 * p[8];
        } else if (p[1] == 5) {
            if (iface < 0 || p[0] < 7 || (p[3] & 3) != 3 || !(p[2] & 15) || (p[2] & 0x70)) return 0;
            uint32_t bit = 1u << ((p[2] & 15) + ((p[2] & 128) ? 16 : 0));
            if (used & bit) return 0;
            used |= bit;
            if (iface == 0 && p[2] != d->ep_in && p[2] != d->ep_out) return 0;
            if (iface == 2) {
                uint8_t *ep = p[2] & 128 ? &l->in : &l->out;
                if (*ep || p[4] != 64 || p[5]) return 0;
                *ep = p[2];
                endpoints--;
            }
        }
        i += p[0];
    }
    if (!d->ep_out || d->ep_out > 15 || !(used & (1u << d->ep_out)) || !l->in || endpoints ||
        !l->report_len || l->report_len > (int)sizeof b)
        return 0;
    n = hid_report_desc(d, 2, b, l->report_len);
    if (!nova_result("if02 descriptor", n, n, l->report_len)) return 0;
    if (l->trace) nova_raw("report", b, n);
    if (!nova_report(b, n)) {
        log_line("nova: if02 report rejected, expected unnumbered FF7A 64B input/output");
        return 0;
    }
    log_line("nova: FF7A unnumbered 64B if02 in=%#x out=%#x (0=EP0)", l->in, l->out);
    return 1;
}

static int nova_out(usb_dev_t *d, uint8_t ep, uint8_t *buf, int len)
{
    int done = 0, r;
    nova_raw("tx", buf, len);
    if (!ep) {
        r = U.ctrl(d->h, 0x21, 9, 0x0200, 2, buf, len, 100);
        return nova_result("SET_REPORT", r, r, len);
    }
    r = U.intr(d->h, ep, buf, len, &done, 100);
    return nova_result("interrupt OUT", r, done, len);
}

/* Bounded drain and reply loop. Never reuse a stale packet as a setting. */
static int nova_exchange(usb_dev_t *d, const nova_link *l, const uint8_t *request, int len, uint8_t *reply)
{
    uint8_t tx[64] = {0};
    int done, rc;
    memcpy(tx, request, len);
    for (int i = 0;; ++i) {
        done = 0;
        rc = U.intr(d->h, l->in, reply, 64, &done, 1);
        if (USBD_ERR(rc, USBD_TIMEOUT) && !done) break;
        if (rc < 0 || done != 64) return nova_result("drain", rc, done, 64);
        if (i == 7) {
            log_line("nova: drain busy, skipped");
            return 0;
        }
    }
    if (!nova_out(d, l->out, tx, 64)) return 0;
    long end = now_ms() + 200;
    for (int i = 0; i < 32; ++i) {
        long left = end - now_ms();
        if (left <= 0) break;
        done = 0;
        rc = U.intr(d->h, l->in, reply, 64, &done, (unsigned)left);
        if (rc < 0 || done != 64) return nova_result("interrupt IN", rc, done, 64);
        if (reply[0] == 0xf4) continue;
        log_line("nova: rx after %d discarded F4", i);
        return 1;
    }
    log_line("nova: timeout or F4 limit");
    return 0;
}

static const uint8_t nova_get[] = {0xf5, 0, 6, 0, 0, 0xfb};
static const uint8_t nova_info[] = {1, 1};
static const uint8_t nova_general[] = {0x26, 1, 6, 0, 0, 0x2d};
static const uint8_t nova_stop[] = {0xf3, 1, 5, 0, 0xf9};

static int nova_minutes(usb_dev_t *d, const nova_link *l)
{
    uint8_t b[64];
    if (!nova_exchange(d, l, nova_get, sizeof nova_get, b) || b[0] != 0xf5 || b[1] || b[2] != 6 ||
        b[4] != 1 || (b[3] != 1 && b[3] != 10))
        return -1;
    /* Fresh frame, or echoed query with a whole-report checksum. */
    for (int i = 6; i < 63; ++i)
        if (b[i]) return -1;
    uint8_t sum = (uint8_t)(0xfb + b[3] + 1);
    if ((b[5] == sum && !b[63]) || (b[5] == 0xfb && b[63] == (uint8_t)(sum + b[5]))) return b[3];
    return -1;
}

static int nova_identity(usb_dev_t *d, const nova_link *l, uint8_t *id)
{
    uint8_t b[64];
    if (!nova_exchange(d, l, nova_info, sizeof nova_info, b)) return 0;
    uint8_t *p = b + (b[0] == 0xc9);
    if (p[17] != 2 || !(p[10] | p[11]) || !memcmp(p, "\0\0\0\0\0\0", 6) ||
        !memcmp(p, "\xff\xff\xff\xff\xff\xff", 6))
        return 0;
    memcpy(id, p, 6);
    return 1;
}

static int nova_set(usb_dev_t *d, const nova_link *l, int minutes)
{
    uint8_t b[64], set[] = {0xf5, 1, 6, minutes, 1, (uint8_t)(0xfd + minutes)};
    if (minutes != 1 && minutes != 10) return 0;
    /* An ACK may be lost. Only a subsequent GET establishes the result. */
    nova_exchange(d, l, set, sizeof set, b);
    int actual = nova_minutes(d, l);
    log_line("nova: requested %d min, readback=%d (-1 unknown)", minutes, actual);
    return actual == minutes;
}

static void nova_restore(usb_dev_t *d)
{
    nova_link l = {0};
    uint8_t record[11], id[6];
    d->nova_sleep_active = 0;
    d->nova_due = 0;
    int fd = open(NOVA_RESTORE, O_RDONLY);
    if (fd < 0 && errno == ENOENT) return;
    int n = -1;
    if (fd >= 0) {
        n = read(fd, record, sizeof record);
        close(fd);
    }
    if (n == 10 && !memcmp(record, "N10:", 4) && nova_validate(d, &l) && nova_identity(d, &l, id) &&
        !memcmp(id, record + 4, 6)) {
        int m = nova_minutes(d, &l);
        if ((m == 10 || (m == 1 && nova_set(d, &l, 10))) && !unlink(NOVA_RESTORE)) {
            d->nova_retries = 0;
            log_line("nova: verified 10 min, recovery record cleared");
            return;
        }
    }
    /* A receiver can enumerate before the vendor channel is ready. Recheck
     * identity and current minutes on every attempt, including after Home. */
    if (d->nova_retries < 2 && !d->gone) {
        long delay = d->nova_retries++ ? 12000 : 3000;
        d->nova_due = now_ms() + delay;
        log_line("nova: recovery pending, retry in %ld ms", delay);
    } else {
        log_line("nova: recovery pending, reconnect the same controller and verify 10 min");
    }
}

static void nova_sleep(usb_dev_t *d, const nova_link *l)
{
    uint8_t record[10] = {'N', '1', '0', ':'}, b[64], id[6];
    if (!nova_identity(d, l, record + 4) || nova_minutes(d, l) != 10 || !nova_identity(d, l, id) ||
        memcmp(id, record + 4, 6) || nova_minutes(d, l) != 10) {
        log_line("nova: sleep refused, need stable ID and two valid enabled 10 min replies");
        return;
    }
    int fd = open(NOVA_RESTORE, O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (fd < 0) {
        log_line("nova: cannot reserve recovery record");
        return;
    }
    int saved = write(fd, record, sizeof record) == sizeof record && !fsync(fd);
    if (close(fd) || !saved) {
        unlink(NOVA_RESTORE);
        log_line("nova: recovery save failed, no change");
        return;
    }
    d->nova_retries = 0;
    if (!nova_set(d, l, 1)) {
        nova_restore(d);
        return;
    }
    nova_exchange(d, l, nova_stop, sizeof nova_stop, b);
    uint8_t zero[8] = {0, 8};
    if (d->ep_out) nova_out(d, d->ep_out, zero, 8);
    d->nova_sleep_active = 1;
    d->nova_due = now_ms() + NOVA_WAIT_MS;
    log_line("nova: 1 min verified, watching for 2106, recovery in 80 s or on reconnect");
}

static int nova_control(usb_dev_t *d, const char *op, uint8_t type, uint8_t req, uint16_t value, uint8_t *b,
                        int n)
{
    int rc = U.ctrl(d->h, type, req, value, 0, b, n, 150);
    if (rc == n && n) nova_raw(op, b, n);
    return nova_result(op, rc, rc, n);
}

static void nova_wakeup(usb_dev_t *d, const nova_link *l)
{
    uint8_t b[2];
    if (!(l->attributes & 0x20) || !nova_control(d, "GET_STATUS", 0x80, 0, 0, b, 2) || !(b[0] & 2)) {
        log_line("nova: remote wake unavailable or already clear, skipped");
        return;
    }
    nova_control(d, "CLEAR remote wake", 0, 1, 1, NULL, 0);
    nova_control(d, "GET_STATUS", 0x80, 0, 0, b, 2);
    usleep(250000);
    nova_control(d, "restore remote wake", 0, 3, 1, NULL, 0);
    if (!nova_control(d, "GET_STATUS", 0x80, 0, 0, b, 2) || !(b[0] & 2))
        log_line("nova: remote wake restore unverified, replug receiver");
}

/* A joined reader has an empty queue and no live mutex. A device that
 * disappears during the hold can therefore be dropped without an EP0
 * write to a stale handle. Only the main loop resumes this receiver. */
#define NOVA_HOLD_MS 5000

static void nova_reconfigure(usb_dev_t *d)
{
    int ok = !d->gone;
    uint8_t cfg;
    if (d->nova_hold_until) {
        long elapsed = now_ms() - (d->nova_hold_until - NOVA_HOLD_MS);
        d->nova_hold_until = 0;
        /* A Home hold started during the gap has no trustworthy press time. */
        d->ps_latch = 1;
        int rc = U.ctrl(d->h, 0x80, 8, 0, 0, &cfg, 1, 150);
        int zero = nova_result("GET_CONFIGURATION end", rc, rc, 1) && cfg == 0;
        if (USBD_ERR(rc, USBD_NO_DEVICE)) {
            d->gone = 1;
            log_line("nova: receiver gone after %ld ms, skipping stale configuration write", elapsed);
            return;
        }
        log_line("nova: hold ended after %ld ms, configuration zero %s", elapsed,
                 zero ? "confirmed" : "unconfirmed");
    }
    if (d->nova_config) {
        uint8_t original = d->nova_config;
        d->nova_config = 0;
        nova_control(d, "restore configuration", 0, 9, original, NULL, 0);
        ok = nova_control(d, "GET_CONFIGURATION", 0x80, 8, 0, &cfg, 1) && cfg == original;
    }
    for (int i = 0; i < 3; ++i)
        if (!(d->claimed_mask & (1u << i)) && detach_and_claim(d, i, "nova recovery") < 0) ok = 0;
    ensure_detached(d, "nova recovery");
    d->quit = 0;
    if (ok && pthread_mutex_init(&d->lock, NULL) == 0) {
        if (pthread_create(&d->thread, NULL, reader, d) == 0) {
            d->thread_on = 1;
            log_line("nova: reader restarted, still suppressed");
            return;
        }
        pthread_mutex_destroy(&d->lock);
    }
    log_line("nova: recovery failed, holding guard until PID change or replug");
    d->gone = 1;
}

static void nova_unconfigure(usb_dev_t *d, const nova_link *l, int long_hold)
{
    uint8_t cfg;
    if (!nova_control(d, "GET_CONFIGURATION", 0x80, 8, 0, &cfg, 1) || cfg != l->config) return;
    d->quit = 1;
    pthread_join(d->thread, NULL);
    d->thread_on = 0;
    pthread_mutex_destroy(&d->lock);
    d->qhead = d->qcount = 0;
    for (int i = 2; i >= 0; --i) {
        int rc = U.release(d->h, i);
        log_line("nova: release if%d rc=%#x", i, (unsigned)rc);
        if (rc < 0) break;
        d->claimed_mask &= ~(1u << i);
    }
    if (!d->claimed_mask && !d->gone) {
        /* Even a lost SET acknowledgement can mean the device changed. */
        d->nova_config = l->config;
        int sent = nova_control(d, "SET_CONFIGURATION(0)", 0, 9, 0, NULL, 0);
        int zero = nova_control(d, "GET_CONFIGURATION", 0x80, 8, 0, &cfg, 1) && cfg == 0;
        if (sent && zero) {
            if (long_hold) {
                d->nova_hold_until = now_ms() + NOVA_HOLD_MS;
                log_line("nova: configuration zero confirmed, holding %d ms, Home paused", NOVA_HOLD_MS);
                return;
            }
            log_line("nova: configuration zero confirmed, observing for 250 ms");
            usleep(250000);
        } else {
            log_line("nova: configuration zero unconfirmed, restoring immediately");
        }
    }
    nova_reconfigure(d);
}

/* Only a missing flag selects the default. An unreadable, malformed or
 * unconsumed flag must never turn a diagnostic request into a timer write. */
static int nova_mode(char *mode, size_t cap)
{
    int fd = open(NOVA_FLAG, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        if (errno != ENOENT) return 0;
        snprintf(mode, cap, "sleep1");
        log_line("nova: default sleep1");
        return 1;
    }
    int n = read(fd, mode, cap);
    close(fd);
    if (unlink(NOVA_FLAG)) {
        log_line("nova: flag not consumed, skipped");
        return 0;
    }
    if (n <= 0 || n >= (int)cap || memchr(mode, 0, n)) return 0;
    if (mode[n - 1] == '\n') mode[--n] = 0;
    if (n && mode[n - 1] == '\r') mode[--n] = 0;
    return 2;
}

static void nova_probe(usb_dev_t *d)
{
    char mode[32] = {0};
    nova_link l = {0};
    uint8_t b[64];
    int source = nova_mode(mode, sizeof mode);
    if (!source) {
        log_line("nova: unreadable or malformed mode, skipped");
        return;
    }
    int long_hold = !strcmp(mode, "sleep1-config0-5s") || !strcmp(mode, "config0-5s");
    int combo_config = !strcmp(mode, "sleep1-config0") || !strcmp(mode, "sleep1-config0-5s");
    int combo_x360 = !strcmp(mode, "sleep1-x360w");
    int sleep = !strcmp(mode, "sleep1") || combo_config || combo_x360;
    if (!sleep && !long_hold && strcmp(mode, "read") && strcmp(mode, "x360w") &&
        strcmp(mode, "wake-clear") && strcmp(mode, "config0") && strcmp(mode, "virtual")) {
        log_line("nova: invalid or unreadable mode, skipped");
        return;
    }
    if (source == 2) log_line("nova: %s one-shot %s", d->path, mode);
    l.trace = !strcmp(mode, "read");
    if (access(NOVA_RESTORE, F_OK) == 0) {
        log_line("nova: recovery takes priority, skipping experiment");
        nova_restore(d);
        return;
    }
    if (!strcmp(mode, "virtual")) return;
    if (!nova_validate(d, &l)) {
        log_line("nova: descriptor/claim mismatch, skipped");
        return;
    }
    if (!strcmp(mode, "read")) {
        int m = nova_minutes(d, &l);
        log_line("nova: F5 enabled minutes=%d (-1 unknown)", m);
        nova_exchange(d, &l, nova_info, sizeof nova_info, b);
        nova_exchange(d, &l, nova_general, sizeof nova_general, b);
        log_line("nova: 14 device control skipped, no verified GET");
        return;
    }
    if (sleep) {
        nova_sleep(d, &l);
        if (!d->nova_sleep_active || d->gone) return;
    }
    /* Experimental actions are never inferred from an F5 failure. */
    if (combo_x360 || !strcmp(mode, "x360w")) {
        uint8_t off[12] = {0, 0, 8, 0xc0}, zero[8] = {0, 8};
        nova_out(d, d->ep_out, off, sizeof off);
        nova_out(d, d->ep_out, zero, sizeof zero);
    } else if (!strcmp(mode, "wake-clear")) {
        nova_wakeup(d, &l);
    } else if (combo_config || long_hold || !strcmp(mode, "config0")) {
        nova_unconfigure(d, &l, long_hold);
    }
}
