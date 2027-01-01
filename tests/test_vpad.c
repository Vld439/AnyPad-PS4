/* vpad_init and the slots against stand-ins for the console's libraries, to
 * check the order of the libScePad calls, what is fatal, and how slots are
 * taken (the network clients rely on that to find a free one). Compiled on
 * the host from the console source itself. */
#include "../src/ps4_vpad.h"


#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

/* What the stand-ins were asked, in order. */
static char g_calls[64];
static int g_inited, g_priv_result_after_init, g_init_result, g_adds;
static uint64_t g_authid = 0x4800000000000001ull;
static uint8_t g_caps[16];

static void note(char c) { size_t n = strlen(g_calls); if (n < sizeof g_calls - 1) g_calls[n] = c; }

#define SCE_PAD_ERROR_NOT_INITIALIZED ((int32_t)0x80920005)

int32_t sceUserServiceInitialize(void *p) { (void)p; note('u'); return 0; }
static int32_t g_login[4] = { 0x10000000, -1, -1, -1 };
int32_t sceUserServiceGetInitialUser(int32_t *u) { *u = 0x10000000; return 0; }
int32_t sceUserServiceGetForegroundUser(int32_t *u) { *u = 0x10000000; return 0; }
int32_t sceUserServiceGetLoginUserIdList(int32_t list[4]) { memcpy(list, g_login, sizeof g_login); return 0; }
int32_t scePadInit(void) { note('I'); if (g_init_result == 0) g_inited = 1; return g_init_result; }
int32_t scePadSetProcessPrivilege(int32_t v)
{
    (void)v;
    note('P');
    return g_inited ? g_priv_result_after_init : SCE_PAD_ERROR_NOT_INITIALIZED;
}
int32_t scePadVirtualDeviceAddDevice(void *p, int32_t t) { (void)p; (void)t; g_adds++; return 0; }
int32_t scePadVirtualDeviceInsertData(int32_t h, const void *d) { (void)h; (void)d; return 0; }
int32_t scePadVirtualDeviceGetRemoteSetting(int32_t h, void *s)
{
    (void)h;
    memset(s, 0, 128);
    return 0;
}
int32_t scePadVirtualDeviceDeleteDevice(int32_t h) { (void)h; return 0; }
uint64_t kernel_get_ucred_authid(pid_t pid) { (void)pid; return g_authid; }
int32_t kernel_set_ucred_authid(pid_t pid, uint64_t a) { (void)pid; g_authid = a; return 0; }
int32_t kernel_get_ucred_caps(pid_t pid, uint8_t c[16]) { (void)pid; memcpy(c, g_caps, 16); return 0; }
int32_t kernel_set_ucred_caps(pid_t pid, const uint8_t c[16]) { (void)pid; memcpy(g_caps, c, 16); return 0; }
static int g_notify_rc;
int sceKernelSendNotificationRequest(int a, void *r, size_t n, int b) { (void)a; (void)r; (void)n; (void)b; return g_notify_rc; }

static void reset(int init_result, int priv_after_init)
{
    memset(g_calls, 0, sizeof g_calls);
    g_inited = 0;
    g_init_result = init_result;
    g_priv_result_after_init = priv_after_init;
}

int main(void)
{
    char label[40];
    pad_state st;
    int s;

    printf("slots: nothing is taken before vpad_init\n");
    CHECK(vpad_add(0) == 0);

    printf("vpad_init: libScePad is initialised before its privilege is set\n");
    reset(0, 0);
    CHECK(vpad_init() == 1);
    CHECK(strstr(g_calls, "IP") != NULL);               /* init, then privilege */
    CHECK(strchr(g_calls, 'P') > strchr(g_calls, 'I'));

    printf("a privilege answer that is not 0 is a warning, as in the references\n");
    reset(0, SCE_PAD_ERROR_NOT_INITIALIZED);
    CHECK(vpad_init() == 1);

    printf("a failing scePadInit is fatal (also with the original credentials), and the privilege is never set\n");
    reset((int32_t)0x80920001, 0);
    CHECK(vpad_init() == 0);
    CHECK(strchr(g_calls, 'P') == NULL);
    CHECK(strstr(g_calls, "II") != NULL);               /* tried again as the payload */

    printf("the original credentials can be put back and raised again\n");
    reset(0, 0);
    CHECK(vpad_init() == 1);
    CHECK(g_authid == 0x3800000000010003ull);               /* raised */
    CHECK(vpad_creds_restore() == 1);
    CHECK(g_authid == 0x4800000000000001ull && g_caps[0] == 0x00);   /* as found at the start */
    CHECK(vpad_creds_restore() == 1);                       /* twice is harmless */
    CHECK(vpad_creds_raise() == 1);
    CHECK(g_authid == 0x3800000000010003ull);

    printf("slots: a slot asked for is taken until removed; the lowest free one is found\n");
    CHECK(vpad_add(0) == 1);
    CHECK(vpad_add(0) == 0);                                /* taken */
    vpad_label(0, "network");
    for (s = 0; s < MAX_PADS && !vpad_add(s); s++) {}        /* as netpad looks for one */
    CHECK(s == 1);
    CHECK(vpad_add(MAX_PADS) == 0 && vpad_add(-1) == 0);
    CHECK(vpad_get(0, label, sizeof label, &st) == 0);       /* asked for, not live yet */
    CHECK(vpad_press_ps(0, 700) == 0);                      /* nothing to press on */
    vpad_remove(0);
    vpad_remove(1);
    CHECK(vpad_add(0) == 1);                                /* free again */
    vpad_remove(0);

    printf("slots: nobody signed in keeps slot reserved in VP_WAIT_USER until removed\n");
    g_login[0] = -1;
    g_adds = 0;
    CHECK(vpad_add(2) == 1);
    vpad_poll(1000);
    CHECK(g_adds == 0);
    CHECK(vpad_live(2) == 0);
    CHECK(vpad_add(2) == 0);                                /* still owned while waiting for sign-in */
    vpad_remove(2);
    CHECK(vpad_add(2) == 1);                                /* free again after explicit remove */
    vpad_remove(2);
    g_login[0] = 0x10000000;

    printf("slots: top-down reservation separates BT on slot 3 and USB on slot 2\n");
    CHECK(vpad_add(3) == 1);                                /* BT takes slot 3 */
    CHECK(vpad_add(3) == 0);                                /* USB cannot steal slot 3 */
    for (s = MAX_PADS - 1; s >= 0 && !vpad_add(s); s--) {}  /* USB fallback finds slot 2 */
    CHECK(s == 2);
    vpad_remove(3);                                         /* BT away timeout only frees slot 3 */
    CHECK(vpad_add(2) == 0);                                /* USB slot 2 still owned */
    CHECK(vpad_add(3) == 1);                                /* slot 3 free again */
    vpad_remove(3);
    vpad_remove(2);

    printf("rest mode: vpad_shutdown clears slots, restores creds, and allows clean vpad_init again\n");
    reset(0, 0);
    CHECK(vpad_init() == 1);
    CHECK(vpad_add(0) == 1);
    vpad_shutdown();
    CHECK(g_authid == 0x4800000000000001ull);               /* credentials restored */
    CHECK(vpad_add(0) == 0);                                /* disabled until vpad_init */
    CHECK(vpad_current_user() == -1);
    reset(0, 0);
    CHECK(vpad_init() == 1);                                /* clean re-init after wake */
    CHECK(g_authid == 0x3800000000010003ull);
    CHECK(vpad_add(0) == 1);
    vpad_shutdown();

    printf("rest mode: vpad_probe_user detects sign-in and vpad_poll resolves 0xffffffff automatically\n");
    g_login[0] = -1;
    CHECK(vpad_probe_user() == -1);
    CHECK(vpad_current_user() == -1);
    reset(0, 0);
    CHECK(vpad_init() == 1);
    CHECK(vpad_current_user() == -1);
    CHECK(vpad_add(3) == 1);
    vpad_poll(1000);                                        /* nobody signed in -> VP_WAIT_USER */
    CHECK(vpad_current_user() == -1);
    g_login[0] = 42;                                /* user signs in later */
    CHECK(vpad_probe_user() == 42);
    CHECK(vpad_current_user() == 42);
    /* Also verify vpad_poll resolves g_user without external vpad_probe_user */
    vpad_shutdown();
    g_login[0] = -1;
    reset(0, 0);
    CHECK(vpad_init() == 1);
    CHECK(vpad_current_user() == -1);
    g_login[0] = 42;
    vpad_poll(500);
    vpad_poll(2000);                                        /* >= 1000 ms -> resolves user */
    CHECK(vpad_current_user() == 42);
    vpad_shutdown();
    g_login[0] = 0x10000000;

    printf("notify: returns and logs sceKernelSendNotificationRequest status\n");
    g_notify_rc = 0;
    CHECK(notify("hello\nworld") == 0);
    g_notify_rc = -1;
    CHECK(notify("retry me") == -1);
    g_notify_rc = 0;

    printf("klog disconnect parser: Turn Off Device and DEVICE_REMOVED formats\n");
    {
        uint64_t dev = 0;
        const char *bad[] = {
            NULL,
            "",
            "sceMbusDisconnectDevice(",
            "sceMbusDisconnectDevice(0x)",
            "sceMbusDisconnectDevice(0x0)",
            "sceMbusDisconnectDevice(0x-7030d)",
            "sceMbusDisconnectDevice(0x7030dz)",
            "sceMbusDisconnectDevice(0x7030d",
            "sceMbusDisconnectDevice(0x1000000000007030d)",
            "klog[slot 3]: #LOGIN MGR# : DisconnectDevice : sceMbusDisconnectDevice( 0x6030d )",
            "klog: sceMbusDisconnectDevice( 0x6030d )",
            "vpad: sceMbusDisconnectDevice( 0x6030d )",
            "SCE_MBUS_EVENT_DEVICE_REMOVED [DeviceId:0x0]",
            "SCE_MBUS_EVENT_DEVICE_ADDED [DeviceId:0x1d0304][type:1][subType:2]",
        };
        size_t i;

        CHECK(vpad_klog_parse_disconnect("#LOGIN MGR# : \\mbus_if.cpp(225) : DisconnectDevice : sceMbusDisconnectDevice( 0x6030d )", &dev) == 1);
        CHECK(dev == 0x6030dull);
        CHECK(vpad_klog_parse_disconnect("sceMbusDisconnectDevice(0x00000000001D0304)", &dev) == 1);
        CHECK(dev == 0x1d0304ull);
        CHECK(vpad_klog_parse_disconnect("sceHidControlDisconnectDevice( 0x7030d )", &dev) == 1);
        CHECK(dev == 0x7030dull);
        CHECK(vpad_klog_parse_disconnect("scePadDisconnectDevice(0x7030d)", &dev) == 1);
        CHECK(dev == 0x7030dull);
        CHECK(vpad_klog_parse_disconnect("#LOGIN MGR# Receive Event : SCE_MBUS_EVENT_DEVICE_REMOVED [DeviceId:0x1d0304][type:1]", &dev) == 2);
        CHECK(dev == 0x1d0304ull);
        /* Different device id (no prefix collision with 0x7030d) */
        CHECK(vpad_klog_parse_disconnect("sceMbusDisconnectDevice(0x7030d0)", &dev) == 1 && dev == 0x7030d0ull);
        for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
            dev = 0xdeadbeefull;
            CHECK(vpad_klog_parse_disconnect(bad[i], &dev) == 0 && dev == 0);
        }
        CHECK(vpad_sys_off(-1) == 0 && vpad_sys_off(0) == 0 && vpad_sys_off(MAX_PADS) == 0);
    }

    printf(g_fail ? "%d check(s) failed\n" : "all vpad checks passed\n", g_fail);
    return g_fail != 0;
}
