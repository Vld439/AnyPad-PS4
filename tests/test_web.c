/* The web page's server against stand-in pads: the state it reports, what it
 * refuses, and the two things it can change (PS on a pad, stopping). */
#include "../src/web.h"
#include "../src/log.h"
#include "../src/util.h"

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

/* A port per run, so two runs at once do not collide. */
static int g_port;
static web_t *g_web;

/* Slot 3: a USB pad holding cross with the left stick pushed right. Slot 0:
 * a network client at rest. The others: nothing. */
static int fake_pad_get(int slot, char *label, size_t max, pad_state *st)
{
    if (slot != 0 && slot != 3) return 0;
    pad_state_reset(st);
    if (slot == 3) {
        snprintf(label, max, "Switch \"Pro\"");   /* a quote must not break the JSON */
        st->buttons = PAD_CROSS;
        st->lx = 255;
    } else {
        snprintf(label, max, "network");
    }
    return 1;
}

static int g_clients = 1;
static int fake_net_clients(void) { return g_clients; }

static int g_bt;
static int fake_bt_test(int strong, int weak, int r, int g, int b, long ms)
{
    return g_bt && strong == 120 && weak == 40 && r == 1 && g == 2 && b == 3 && ms == 750;
}

static int fake_bt_get(void) { return g_bt; }
static int fake_bt_set(int on) { g_bt = on ? 1 : 0; return 1; }
static const char *g_fam = "sony";
static const char *fake_bt_family_get(void) { return g_fam; }
static int fake_bt_family_set(const char *name)
{
    if (strcmp(name, "sony") != 0 && strcmp(name, "switch") != 0) return 0;
    g_fam = strcmp(name, "switch") == 0 ? "switch" : "sony";
    return 1;
}

static int g_ps_calls, g_ps_slot = -1;
static int fake_press_ps(int slot)
{
    g_ps_calls++;
    g_ps_slot = slot;
    return slot == 0 || slot == 3;
}

static int g_disc_calls, g_disc_slot = -1;
static int fake_disconnect(int slot)
{
    g_disc_calls++;
    g_disc_slot = slot;
    return slot == 0 || slot == 3;
}

static int g_off_on;
static int fake_off_get(int idx, char *label, size_t lmax,
                        char *transport, size_t tmax,
                        uint16_t *vid, uint16_t *pid)
{
    if (!g_off_on) return 0;
    if (idx == 0) {
        snprintf(label, lmax, "Xbox \"360\"");
        snprintf(transport, tmax, "usb");
        *vid = 0x3537;
        *pid = 0x1098;
        return 1;
    }
    if (idx == 1) {
        snprintf(label, lmax, "DualSense (Bluetooth)");
        snprintf(transport, tmax, "bt");
        *vid = 0;
        *pid = 0;
        return 1;
    }
    return 0;
}

/* Sends a raw request and serves it; returns the response (status line on). */
static int request(const char *raw, char *out, int max)
{
    struct sockaddr_in sin;
    int fd = socket(AF_INET, SOCK_STREAM, 0), n = 0, i;

    memset(&sin, 0, sizeof sin);
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)g_port);
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&sin, sizeof sin) != 0) {
        close(fd);
        return -1;
    }
    send(fd, raw, strlen(raw), 0);
    for (i = 0; i < 400; i++) {             /* the server runs in this thread */
        ssize_t k;
        web_poll(g_web);
        k = recv(fd, out + n, (size_t)(max - 1 - n), MSG_DONTWAIT);
        if (k > 0) n += (int)k;
        else if (k == 0) break;
        usleep(1000);
    }
    out[n] = '\0';
    close(fd);
    return n;
}

static int call(const char *method, const char *path, char *out, int max)
{
    char raw[512];
    snprintf(raw, sizeof raw, "%s %s HTTP/1.1\r\nHost: 192.168.1.50:8095\r\nX-AnyPad: 1\r\n\r\n", method, path);
    return request(raw, out, max);
}

int main(void)
{
    static char out[70000];
    volatile int stop = 0;
    web_cfg wc;

    signal(SIGPIPE, SIG_IGN);
    g_port = 20000 + (int)(getpid() % 20000);
    memset(&wc, 0, sizeof wc);
    wc.stop = &stop;
    wc.log_path = "build/test_web.log";
    wc.version = "9.9.9-test";
    wc.lang = "es";
    wc.net_url = "http://192.168.1.50:8096/";
    wc.net_clients = fake_net_clients;
    wc.pad_get = fake_pad_get;
    wc.off_get = fake_off_get;
    wc.press_ps = fake_press_ps;
    wc.disconnect = fake_disconnect;
    wc.bt_get = fake_bt_get;
    wc.bt_test = fake_bt_test;
    wc.bt_set = fake_bt_set;
    wc.bt_family_get = fake_bt_family_get;
    wc.bt_family_set = fake_bt_family_set;
    log_open(wc.log_path);
    g_web = web_start(&wc, g_port);
    CHECK(g_web != NULL);
    if (!g_web) return 1;
    CHECK(web_alive(g_web, g_port) == 1);
    CHECK(web_alive(g_web, g_port + 1) == 0);           /* nobody listens there */

    printf("the page\n");
    CHECK(call("GET", "/", out, sizeof out) > 0);
    CHECK(strstr(out, "HTTP/1.1 200") == out);
    CHECK(strstr(out, "AnyPad PS4") != NULL);
    CHECK(strstr(out, "/api/disconnect?slot=") != NULL);
    CHECK(strstr(out, "offwrap") != NULL && strstr(out, "renderOff") != NULL);
    CHECK(strstr(out, "/api/pair") == NULL);         /* no pairing left on the page */

    printf("state: version, network controller, live pads and standby off pads\n");
    call("GET", "/api/state", out, sizeof out);
    CHECK(strstr(out, "\"version\":\"9.9.9-test\"") != NULL);
    CHECK(strstr(out, "\"bt\":0") != NULL);
    CHECK(strstr(out, "\"net\":{\"url\":\"http://192.168.1.50:8096/\",\"clients\":1}") != NULL);
    CHECK(strstr(out, "{\"slot\":1,\"label\":\"network\"") != NULL);
    CHECK(strstr(out, "{\"slot\":4,\"label\":\"Switch Pro\",\"lx\":255,") != NULL);
    CHECK(strstr(out, "\"buttons\":[\"cross\"]") != NULL);
    CHECK(strstr(out, "\"off\":[]") != NULL);
    CHECK(strstr(out, "\"slot\":2") == NULL && strstr(out, "\"slot\":3") == NULL);
    CHECK(strstr(out, "bluetooth") == NULL && strstr(out, "paired") == NULL);
    g_off_on = 1;
    call("GET", "/api/state", out, sizeof out);
    CHECK(strstr(out, "\"off\":[{\"label\":\"Xbox 360\",\"transport\":\"usb\",\"vid\":\"3537\",\"pid\":\"1098\"},{\"label\":\"DualSense (Bluetooth)\",\"transport\":\"bt\"}]") != NULL);
    g_off_on = 0;
    g_clients = 0;
    call("GET", "/api/state", out, sizeof out);
    CHECK(strstr(out, "\"clients\":0") != NULL);
    CHECK(strstr(out, "\"off\":[]") != NULL);

    printf("what is refused\n");
    request("POST /api/ps?slot=1 HTTP/1.1\r\nHost: 192.168.1.50:8095\r\n\r\n", out, sizeof out);
    CHECK(strstr(out, "403") != NULL && g_ps_calls == 0);           /* no X-AnyPad: another site */
    request("POST /api/disconnect?slot=4 HTTP/1.1\r\nHost: localhost:8095\r\n\r\n", out, sizeof out);
    CHECK(strstr(out, "403") != NULL && g_disc_calls == 0);         /* no X-AnyPad */
    request("GET /api/state HTTP/1.1\r\nHost: evil.example:8095\r\nX-AnyPad: 1\r\n\r\n", out, sizeof out);
    CHECK(strstr(out, "400") != NULL);                               /* a name, not an address */
    call("POST", "/api/pair", out, sizeof out);
    CHECK(strstr(out, "404") != NULL);                               /* gone with Bluetooth */
    call("POST", "/api/ps?slot=9", out, sizeof out);
    CHECK(strstr(out, "400") != NULL && g_ps_calls == 0);

    printf("PS on a pad (1-based on the wire, 0-based inside)\n");
    call("POST", "/api/ps?slot=4", out, sizeof out);
    CHECK(strstr(out, "200") != NULL && g_ps_calls == 1 && g_ps_slot == 3);
    call("POST", "/api/ps?slot=2", out, sizeof out);
    CHECK(strstr(out, "404") != NULL && g_ps_slot == 1);            /* no pad there */

    printf("disconnect on a pad (1-based on the wire, 0-based inside, logged)\n");
    {
        unsigned long seq = log_seq();
        char lines[2048];

        call("POST", "/api/disconnect?slot=0", out, sizeof out);
        CHECK(strstr(out, "400") != NULL && g_disc_calls == 0);
        call("POST", "/api/disconnect?slot=5", out, sizeof out);
        CHECK(strstr(out, "400") != NULL && g_disc_calls == 0);
        call("POST", "/api/disconnect?slot=abc", out, sizeof out);
        CHECK(strstr(out, "400") != NULL && g_disc_calls == 0);
        call("POST", "/api/disconnect?slot=1x", out, sizeof out);
        CHECK(strstr(out, "400") != NULL && g_disc_calls == 0);

        call("POST", "/api/disconnect?slot=4", out, sizeof out);
        CHECK(strstr(out, "200") != NULL && strstr(out, "\"slot\":4") != NULL);
        CHECK(g_disc_calls == 1 && g_disc_slot == 3);

        call("POST", "/api/disconnect?slot=2", out, sizeof out);
        CHECK(strstr(out, "404") != NULL && g_disc_calls == 2 && g_disc_slot == 1);

        log_since(seq, lines, sizeof lines);
        CHECK(strstr(lines, "web: disconnect slot 4 (internal 3) -> ok") != NULL);
        CHECK(strstr(lines, "web: disconnect slot 2 (internal 1) -> no active pad") != NULL);
        CHECK(strstr(lines, "web: disconnect rejected: invalid slot") != NULL);
    }

    printf("console Bluetooth: the option in the state and its switch\n");
    CHECK(g_bt == 0);
    call("POST", "/api/bt?on=1", out, sizeof out);
    CHECK(strstr(out, "200") != NULL && g_bt == 1);
    call("GET", "/api/state", out, sizeof out);
    CHECK(strstr(out, "\"bt\":1") != NULL);
    call("POST", "/api/bt/test?strong=120&weak=40&r=1&g=2&b=3&ms=750", out, sizeof out);
    CHECK(strstr(out, "200") != NULL && strstr(out, "\"pads\":1") != NULL);
    call("POST", "/api/bt?on=0", out, sizeof out);
    CHECK(strstr(out, "200") != NULL && g_bt == 0);
    call("POST", "/api/bt?on=1&family=switch", out, sizeof out);
    CHECK(strstr(out, "200") != NULL && g_bt == 1 && strcmp(g_fam, "switch") == 0);
    request("GET /api/state HTTP/1.1\r\nHost: 192.168.1.50:8095\r\n\r\n", out, sizeof out);
    CHECK(strstr(out, "\"btfamily\":\"switch\"") != NULL);
    call("POST", "/api/bt?on=1&family=nope", out, sizeof out);
    CHECK(strstr(out, "400") != NULL && strcmp(g_fam, "switch") == 0);
    call("POST", "/api/bt?on=0", out, sizeof out);
    CHECK(strstr(out, "200") != NULL && g_bt == 0);
    call("POST", "/api/bt?on=1", out, sizeof out);
    CHECK(strstr(out, "200") != NULL && g_bt == 1);         /* no family: left as it was */
    request("POST /api/bt?on=1 HTTP/1.1\r\nHost: 192.168.1.50:8095\r\n\r\n", out, sizeof out);
    CHECK(strstr(out, "403") != NULL && g_bt == 1);         /* without X-AnyPad */

    printf("stop\n");    CHECK(stop == 0);
    call("POST", "/api/stop", out, sizeof out);
    CHECK(strstr(out, "200") != NULL && stop == 1);

    web_stop(g_web);

    printf("its port taken by another program: tried again quietly, said once\n");
    {
        struct sockaddr_in sin;
        int other = socket(AF_INET, SOCK_STREAM, 0), k;
        unsigned long seq;
        char lines[2048];

        int on = 1;

        setsockopt(other, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);   /* the test's own TIME_WAITs */
        memset(&sin, 0, sizeof sin);
        sin.sin_family = AF_INET;
        sin.sin_port = htons((uint16_t)g_port);
        sin.sin_addr.s_addr = htonl(INADDR_ANY);
        CHECK(bind(other, (struct sockaddr *)&sin, sizeof sin) == 0 && listen(other, 1) == 0);
        seq = log_seq();
        for (k = 0; k < 3; k++) CHECK(web_start(&wc, g_port) == NULL);
        CHECK(log_seq() == seq + 1);
        log_since(seq, lines, sizeof lines);
        CHECK(strstr(lines, "not available") != NULL);
        close(other);
        seq = log_seq();
        g_web = web_start(&wc, g_port);
        CHECK(g_web != NULL);
        log_since(seq, lines, sizeof lines);
        CHECK(log_seq() == seq + 1 && strstr(lines, "free again") != NULL);
        web_stop(g_web);
    }
    log_close();
    printf(g_fail ? "test_web: %d FAILED\n" : "test_web: all passed\n", g_fail);
    return g_fail != 0;
}
