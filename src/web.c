#include "web.h"
#include "log.h"
#include "util.h"

#include <sys/socket.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WEB_CLIENTS     8
#define REQ_MAX         8192
#define T_REQUEST       3000    /* ms for a client to send its request */
#define LOG_TAIL        6144

extern const unsigned char web_page_html[];
extern const unsigned int web_page_html_len;

typedef struct {
    int fd;
    int local;                          /* the peer is on the local network */
    long t_start;
    int len;
    char buf[REQ_MAX + 1];
} client;

struct web {
    web_cfg cfg;
    int fd;
    client c[WEB_CLIENTS];
};

static int g_allow_any_peer;            /* tests only */
/* A start that fails (the port taken by another program) is tried again
 * every 5 s: it is said once, and then when it works again. */
static int g_start_failed;

static void web_poll_once(web_t *w, long now);

/* ---- helpers ------------------------------------------------------------- */

static void set_nonblock(int fd)
{
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

/* Sends all of it, giving up on a client too slow to take it. */
static void send_all(int fd, const char *p, size_t n)
{
    long deadline = now_ms() + 1000;

    while (n > 0) {
        ssize_t k = send(fd, p, n, 0);
        if (k > 0) {
            p += k;
            n -= (size_t)k;
        } else if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && now_ms() < deadline) {
            usleep(1000);
        } else {
            return;
        }
    }
}

static void respond(int fd, int code, const char *type, const char *body, size_t len)
{
    char head[256];
    const char *msg = code == 200 ? "OK" : code == 400 ? "Bad Request" : code == 403 ? "Forbidden" : code == 404 ? "Not Found" : code == 429 ? "Too Many Requests" : "Error";
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %u\r\n"
                     "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
                     "Connection: close\r\n\r\n",
                     code, msg, type, (unsigned)len);
    send_all(fd, head, (size_t)n);
    send_all(fd, body, len);
}

static void respond_text(int fd, int code, const char *text)
{
    respond(fd, code, "application/json", text, strlen(text));
}

/* The value of a header, name compared without regard to case. */
static int header(const char *req, const char *name, char *out, size_t max)
{
    size_t nl = strlen(name);
    const char *p = strstr(req, "\r\n");

    while (p && p[2] != '\r') {
        const char *line = p + 2, *end = strstr(line, "\r\n");
        if (!end) return 0;
        if ((size_t)(end - line) > nl && line[nl] == ':' && strncasecmp(line, name, nl) == 0) {
            const char *v = line + nl + 1;
            size_t k = 0;
            while (*v == ' ') v++;
            while (v < end && k + 1 < max) out[k++] = *v++;
            out[k] = '\0';
            return 1;
        }
        p = end;
    }
    return 0;
}

/* A Host that is an IPv4 address (or localhost), with an optional port: not
 * a name. A web page on the Internet cannot make a browser use one to reach
 * the console (DNS rebinding hands the browser the console's address under
 * the attacker's name, and the name is what arrives here). */
static int host_is_literal(const char *h)
{
    unsigned a, b, c, d;
    char tail;
    int n;

    if (strncmp(h, "localhost", 9) == 0 && (h[9] == '\0' || h[9] == ':')) return 1;
    n = sscanf(h, "%3u.%3u.%3u.%3u%c", &a, &b, &c, &d, &tail);
    if (n == 4) return a < 256 && b < 256 && c < 256 && d < 256;
    return n == 5 && tail == ':' && a < 256 && b < 256 && c < 256 && d < 256;
}

/* Loopback or a private range: the page is for the local network only. */
static int peer_is_local(const struct sockaddr_in *sin)
{
    uint32_t a = ntohl(sin->sin_addr.s_addr);

    return (a >> 24) == 127 || (a >> 24) == 10 || (a >> 20) == 0xAC1 ||
           (a >> 16) == 0xC0A8 || (a >> 16) == 0xA9FE;
}

/* ---- API --------------------------------------------------------------------- */

/* Copies `s` into out as JSON string content: quotes, backslashes and
 * control characters are dropped, so nothing can break the document. */
static void json_text(char *out, size_t max, const char *s)
{
    size_t n = 0;

    for (; s && *s && n + 1 < max; s++)
        if ((unsigned char)*s >= 0x20 && *s != '"' && *s != '\\') out[n++] = *s;
    out[n] = '\0';
}

static void api_state(web_t *w, int fd)
{
    static const struct { uint32_t bit; const char *name; } names[] = {
        { PAD_CROSS, "cross" }, { PAD_CIRCLE, "circle" }, { PAD_SQUARE, "square" },
        { PAD_TRIANGLE, "triangle" }, { PAD_L1, "l1" }, { PAD_R1, "r1" }, { PAD_L2, "l2" },
        { PAD_R2, "r2" }, { PAD_L3, "l3" }, { PAD_R3, "r3" }, { PAD_UP, "up" },
        { PAD_DOWN, "down" }, { PAD_LEFT, "left" }, { PAD_RIGHT, "right" },
        { PAD_OPTIONS, "options" }, { PAD_CREATE, "create" }, { PAD_PS, "ps" },
        { PAD_TOUCHPAD, "touchpad" },
    };
    char out[4096], label[40], url[80];
    size_t n = 0;
    int i, first = 1;

#define PUT(...) do { int k_ = snprintf(out + n, sizeof out - n, __VA_ARGS__); \
                      if (k_ > 0) n += (size_t)k_ < sizeof out - n ? (size_t)k_ : sizeof out - n - 1; } while (0)

    json_text(url, sizeof url, w->cfg.net_url);
    PUT("{\"version\":\"%s\",\"lang\":\"%s\",\"bt\":%d,\"btfamily\":\"%s\",\"net\":{\"url\":\"%s\",\"clients\":%d},\"pads\":[",
        w->cfg.version, w->cfg.lang ? w->cfg.lang : "es",
        w->cfg.bt_get ? w->cfg.bt_get() : 0,
        w->cfg.bt_family_get ? w->cfg.bt_family_get() : "",
        url, w->cfg.net_clients ? w->cfg.net_clients() : 0);
    for (i = 0; w->cfg.pad_get && i < MAX_PADS; i++) {
        pad_state st;
        size_t b;
        int fb = 1;
        if (!w->cfg.pad_get(i, label, sizeof label, &st)) continue;
        json_text(label, sizeof label, label);
        PUT("%s{\"slot\":%d,\"label\":\"%s\",\"lx\":%u,\"ly\":%u,\"rx\":%u,\"ry\":%u,\"l2\":%u,\"r2\":%u,\"buttons\":[",
            first ? "" : ",", i + 1, label, st.lx, st.ly, st.rx, st.ry, st.l2, st.r2);
        for (b = 0; b < sizeof names / sizeof names[0]; b++)
            if (st.buttons & names[b].bit) {
                PUT("%s\"%s\"", fb ? "" : ",", names[b].name);
                fb = 0;
            }
        PUT("]}");
        first = 0;
    }
    PUT("],\"off\":[");
    first = 1;
    for (i = 0; w->cfg.off_get && i < MAX_PADS * 2; i++) {
        char tr[16] = "";
        uint16_t vid = 0, pid = 0;

        label[0] = '\0';
        if (!w->cfg.off_get(i, label, sizeof label, tr, sizeof tr, &vid, &pid)) break;
        json_text(label, sizeof label, label);
        json_text(tr, sizeof tr, tr);
        if (vid || pid)
            PUT("%s{\"label\":\"%s\",\"transport\":\"%s\",\"vid\":\"%04x\",\"pid\":\"%04x\"}",
                first ? "" : ",", label, tr, (unsigned)vid, (unsigned)pid);
        else
            PUT("%s{\"label\":\"%s\",\"transport\":\"%s\"}",
                first ? "" : ",", label, tr);
        first = 0;
    }
    PUT("]}");
#undef PUT
    respond(fd, 200, "application/json", out, n);
}

/* The end of the log, as plain text with anything unprintable dropped. */
static void api_log(web_t *w, int fd)
{
    char buf[LOG_TAIL];
    FILE *f = fopen(w->cfg.log_path, "rb");
    size_t n = 0, i;
    long size;

    if (!f) {
        respond(fd, 200, "text/plain; charset=utf-8", "", 0);
        return;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, size > LOG_TAIL ? size - LOG_TAIL : 0, SEEK_SET);
    n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    for (i = 0; i < n; i++)
        if ((unsigned char)buf[i] < 0x20 && buf[i] != '\n') buf[i] = ' ';
    respond(fd, 200, "text/plain; charset=utf-8", buf, n);
}

/* Dialog mode: the log lines written since line `from` (?from=N), with the
 * number to ask from next time on the first row ("#next N"). */
static void api_live(int fd, const char *path)
{
    static char buf[48 * 1024];
    char head[32];
    const char *q = strstr(path, "from=");
    unsigned long from = q ? strtoul(q + 5, NULL, 10) : 0, next;
    int k;

    next = log_since(from, buf + 32, sizeof buf - 32);    /* the lines go after room for the first row */
    k = snprintf(head, sizeof head, "#next %lu\n", next);
    memcpy(buf + 32 - k, head, (size_t)k);
    respond(fd, 200, "text/plain; charset=utf-8", buf + 32 - k, (size_t)k + strlen(buf + 32));
}

/* The value of `name` in the query string, or `def` when it is not there. */
static int query_int(const char *path, const char *name, int def)
{
    size_t len = strlen(name);
    const char *p = strchr(path, '?');

    if (!p) return def;
    p++;
    for (;;) {
        if (strncmp(p, name, len) == 0 && p[len] == '=')
            return atoi(p + len + 1);
        p = strchr(p, '&');
        if (!p) return def;
        p++;
    }
}

static int parse_slot_param(const char *s)
{
    char *end = NULL;
    long v;

    if (!s || !*s || (*s < '0' || *s > '9')) return -1;
    v = strtol(s, &end, 10);
    if (!end || (*end != '\0' && *end != '&')) return -1;
    if (v < 1 || v > MAX_PADS) return -1;
    return (int)v;
}

static void handle(web_t *w, int fd, char *req)
{
    char method[8], path[256], hostname[64], custom[8];

    if (sscanf(req, "%7s %255s", method, path) != 2) {
        respond_text(fd, 400, "{\"error\":\"bad request\"}");
        return;
    }
    if (!header(req, "Host", hostname, sizeof hostname) || !host_is_literal(hostname)) {
        respond_text(fd, 400, "{\"error\":\"host\"}");
        return;
    }
    if (strcmp(method, "GET") == 0 && (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0)) {
        respond(fd, 200, "text/html; charset=utf-8", (const char *)web_page_html, web_page_html_len);
        return;
    }
    if (strncmp(path, "/api/", 5) != 0) {
        respond_text(fd, 404, "{\"error\":\"not found\"}");
        return;
    }

    /* Anything that changes something must carry a header only this page
     * sends: a browser will not add it to a request made by another site
     * without asking us first, and we never agree. */
    if (strcmp(method, "POST") == 0 &&
        (!header(req, "X-AnyPad", custom, sizeof custom) || strcmp(custom, "1") != 0)) {
        respond_text(fd, 403, "{\"error\":\"forbidden\"}");
        return;
    }
    if (strcmp(method, "GET") == 0 && strncmp(path, "/api/live", 9) == 0) {
        api_live(fd, path);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/state") == 0) {
        api_state(w, fd);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/log") == 0) {
        api_log(w, fd);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/devs") == 0) {
        char out[4096] = "{\"devs\":[";
        DIR *d = opendir("/dev");
        int first = 1;
        if (d) {
            struct dirent *de;
            while ((de = readdir(d))) {
                if (!first && strlen(out) < sizeof(out) - 64) strcat(out, ",");
                if (strlen(out) < sizeof(out) - 64) {
                    snprintf(out + strlen(out), sizeof(out) - strlen(out), "\"%s\"", de->d_name);
                    first = 0;
                }
            }
            closedir(d);
        }
        strcat(out, "]}");
        respond_text(fd, 200, out);
    } else if (strcmp(method, "POST") == 0 && strncmp(path, "/api/ps?slot=", 13) == 0) {
        int n = parse_slot_param(path + 13);
        if (n < 1) respond_text(fd, 400, "{\"error\":\"slot\"}");
        else if (!w->cfg.press_ps || !w->cfg.press_ps(n - 1)) respond_text(fd, 404, "{\"error\":\"no pad\"}");
        else respond_text(fd, 200, "{\"ok\":true}");
    } else if (strcmp(method, "POST") == 0 && strncmp(path, "/api/disconnect?slot=", 21) == 0) {
        int n = parse_slot_param(path + 21);
        if (n < 1) {
            log_line("web: disconnect rejected: invalid slot");
            respond_text(fd, 400, "{\"error\":\"slot\"}");
        } else if (!w->cfg.disconnect || !w->cfg.disconnect(n - 1)) {
            log_line("web: disconnect slot %d (internal %d) -> no active pad", n, n - 1);
            respond_text(fd, 404, "{\"error\":\"no pad\"}");
        } else {
            char ok[48];
            snprintf(ok, sizeof ok, "{\"ok\":true,\"slot\":%d}", n);
            log_line("web: disconnect slot %d (internal %d) -> ok", n, n - 1);
            respond_text(fd, 200, ok);
        }
    } else if (strcmp(method, "POST") == 0 && strncmp(path, "/api/bt?on=", 11) == 0) {
        int on = atoi(path + 11) ? 1 : 0;
        /* The family is optional: /api/bt?on=1&family=switch picks the pads,
         * then the option goes on. */
        const char *fam = strstr(path, "&family=");
        if (!w->cfg.bt_set || !w->cfg.bt_set(on)) {
            respond_text(fd, 404, "{\"error\":\"bt\"}");
        } else if (on && fam && w->cfg.bt_family_set && !w->cfg.bt_family_set(fam + 8)) {
            respond_text(fd, 400, "{\"error\":\"family\"}");
        } else {
            respond_text(fd, 200, "{\"ok\":true}");
        }
    } else if (strcmp(method, "POST") == 0 && strncmp(path, "/api/bt/test", 12) == 0) {
        /* The menu's test: /api/bt/test?strong=200&weak=100&r=12&g=23&b=29&ms=800 */
        char body[48];
        int n = 0;

        if (!w->cfg.bt_test) {
            respond_text(fd, 404, "{\"error\":\"bt\"}");
            return;
        }
        n = w->cfg.bt_test(query_int(path, "strong", 0), query_int(path, "weak", 0),
                           query_int(path, "r", 12), query_int(path, "g", 23),
                           query_int(path, "b", 29), query_int(path, "ms", 800));
        if (n > 0) {
            snprintf(body, sizeof body, "{\"ok\":true,\"pads\":%d}", n);
            respond_text(fd, 200, body);
        } else {
            respond_text(fd, 404, "{\"error\":\"no pad\"}");
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/stop") == 0) {
        log_line("web: stop requested");
        *w->cfg.stop = 1;
        respond_text(fd, 200, "{\"ok\":true}");
    } else {
        respond_text(fd, 404, "{\"error\":\"not found\"}");
    }
}

/* ---- serving ------------------------------------------------------------------- */

web_t *web_start(const web_cfg *cfg, int port)
{
    struct sockaddr_in sin;
    web_t *w;
    int one = 1, i;

    w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->cfg = *cfg;
    for (i = 0; i < WEB_CLIENTS; i++) w->c[i].fd = -1;

    w->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (w->fd < 0) {
        free(w);
        return NULL;
    }
    setsockopt(w->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
    setsockopt(w->fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
#endif
    memset(&sin, 0, sizeof sin);
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    sin.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(w->fd, (struct sockaddr *)&sin, sizeof sin) != 0 || listen(w->fd, 4) != 0) {
        if (!g_start_failed)
            log_line("web: port %d not available (errno %d), no web page; trying again quietly", port, errno);
        g_start_failed = 1;
        close(w->fd);
        free(w);
        return NULL;
    }
    set_nonblock(w->fd);
    log_line(g_start_failed ? "web: port %d free again, listening" : "web: listening on port %d", port);
    g_start_failed = 0;
    return w;
}

void web_poll(web_t *w)
{
    if (!w) return;
    web_poll_once(w, now_ms());
}

static void web_poll_once(web_t *w, long now)
{
    int i;

    for (;;) {                          /* new connections */
        struct sockaddr_in peer;
        socklen_t plen = sizeof peer;
        int fd = accept(w->fd, (struct sockaddr *)&peer, &plen), slot = -1;
        if (fd < 0) break;
        if (plen < sizeof peer || (!g_allow_any_peer && !peer_is_local(&peer))) {
            close(fd);                  /* not from the local network */
            continue;
        }
#ifdef SO_NOSIGPIPE
        {
            int one = 1;
            setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
        }
#endif
        set_nonblock(fd);
        for (i = 0; i < WEB_CLIENTS; i++) if (w->c[i].fd < 0) { slot = i; break; }
        if (slot < 0) {
            respond_text(fd, 429, "{\"error\":\"busy\"}");
            close(fd);
            continue;
        }
        w->c[slot].fd = fd;
        w->c[slot].len = 0;
        w->c[slot].t_start = now;
    }

    for (i = 0; i < WEB_CLIENTS; i++) {
        client *c = &w->c[i];
        ssize_t k;

        if (c->fd < 0) continue;
        k = recv(c->fd, c->buf + c->len, (size_t)(REQ_MAX - c->len), 0);
        if (k > 0) c->len += (int)k;
        c->buf[c->len] = '\0';

        if (strstr(c->buf, "\r\n\r\n")) {
            handle(w, c->fd, c->buf);
        } else if (k == 0 || (k < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
            /* the client went away */
        } else if (c->len >= REQ_MAX) {
            respond_text(c->fd, 400, "{\"error\":\"too large\"}");
        } else if (now - c->t_start <= T_REQUEST) {
            continue;                   /* still coming */
        }
        close(c->fd);
        c->fd = -1;
    }
}

int web_alive(const web_t *w, int port)
{
    struct sockaddr_in sin;
    int v = 0, fd, ok;
    socklen_t l = sizeof v;

    if (!w || w->fd < 0) return 0;
    if (getsockopt(w->fd, SOL_SOCKET, SO_ACCEPTCONN, &v, &l) != 0) {
        if (errno == EBADF || errno == ENOTSOCK || errno == EINVAL) return 0;
    } else if (!v) {
        return 0;                       /* answers: not listening */
    }
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 1;                       /* cannot ask: do not call it dead */
    memset(&sin, 0, sizeof sin);
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ok = connect(fd, (struct sockaddr *)&sin, sizeof sin) == 0;
    close(fd);
    return ok;
}

void web_stop(web_t *w)
{
    int i;

    if (!w) return;
    for (i = 0; i < WEB_CLIENTS; i++) if (w->c[i].fd >= 0) close(w->c[i].fd);
    close(w->fd);
    free(w);
}
