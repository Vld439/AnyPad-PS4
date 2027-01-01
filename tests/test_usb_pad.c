/* USB controller discovery, mode-switch tracking, transient retries, and
 * bounded post-wake port reset for GameSir Nova Lite 2 (3537:2106 -> 3537:1098).
 * Compiled on the host against stand-ins for libSceUsbd. */
#include "../src/usb_pad.h"
#include "../src/log.h"
#include "../src/util.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

typedef struct {
    int present;
    uint8_t bus, addr;
    uint16_t vid, pid;
    uint8_t dev_class;
    int is_x360_composite;      /* 0.0=ff/5d/01 X360, 1.0=03/01/01 kbd, 2.0=03/00/00 vendor */
    int is_standalone_kbd;      /* 0.0=03/01/01 boot keyboard only (non-gamepad) */
    int kernel_drv_mask;        /* bitmask of interfaces held by kernel driver */
    int fail_open_times;        /* transient sceUsbdOpen failures remaining */
    int reset_switches_to_1098; /* when sceUsbdResetDevice called, morph into 3537:1098 */
    volatile int force_no_dev;  /* return 0x80240004 on next interrupt read */
    volatile int fake_guide;    /* set Xbox Guide (PAD_PS) bit in X360 report */
} fake_dev_t;

static fake_dev_t g_bus_devs[4];
static int g_init_calls;
static int g_reset_calls;
static int g_detached_mask;
static int g_detach_calls[32];
static int g_claimed_mask;
static int g_released_mask;
static int g_unclaimed_release;
static pthread_mutex_t g_led_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint8_t g_led_cmds[16][3];
static int g_led_count;

static void led_reset(void)
{
    pthread_mutex_lock(&g_led_mtx);
    memset(g_led_cmds, 0, sizeof g_led_cmds);
    g_led_count = 0;
    pthread_mutex_unlock(&g_led_mtx);
}

static int led_count(void)
{
    int n;

    pthread_mutex_lock(&g_led_mtx);
    n = g_led_count;
    pthread_mutex_unlock(&g_led_mtx);
    return n;
}

static int led_cmd_is(int idx, uint8_t b0, uint8_t b1, uint8_t b2)
{
    int ok = 0;

    pthread_mutex_lock(&g_led_mtx);
    if (idx >= 0 && idx < g_led_count && idx < 16)
        ok = g_led_cmds[idx][0] == b0 && g_led_cmds[idx][1] == b1 && g_led_cmds[idx][2] == b2;
    pthread_mutex_unlock(&g_led_mtx);
    return ok;
}

static int g_slot_taken[MAX_PADS];
static int g_feed_slots[MAX_PADS];
static int g_detach_slots[MAX_PADS];
static int g_bad_slot_calls;
static int g_attach_count;
static int g_detach_count;
static int g_feed_count;
static int g_last_slot = -1;
static char g_last_name[32];

/* 3537:1098 descriptors captured on PS4. Replies are simulated. */
static const uint8_t nova_config_capture[] = {
    0x09, 0x02, 0x69, 0x00, 0x03, 0x01, 0x00, 0x80, 0x32, 0x09, 0x04, 0x00,
    0x00, 0x02, 0xff, 0x5d, 0x01, 0x00, 0x10, 0x21, 0x10, 0x01, 0x01, 0x24,
    0x81, 0x14, 0x03, 0x00, 0x03, 0x13, 0x02, 0x00, 0x03, 0x00, 0x07, 0x05,
    0x81, 0x03, 0x20, 0x00, 0x01, 0x07, 0x05, 0x02, 0x03, 0x20, 0x00, 0x08,
    0x09, 0x04, 0x01, 0x00, 0x01, 0x03, 0x01, 0x01, 0x00, 0x09, 0x21, 0x11,
    0x01, 0x00, 0x01, 0x22, 0x56, 0x00, 0x07, 0x05, 0x82, 0x03, 0x10, 0x00,
    0x08, 0x09, 0x04, 0x02, 0x00, 0x02, 0x03, 0x00, 0x00, 0x00, 0x09, 0x21,
    0x11, 0x01, 0x00, 0x01, 0x22, 0x1d, 0x00, 0x07, 0x05, 0x83, 0x03, 0x40,
    0x00, 0x01, 0x07, 0x05, 0x03, 0x03, 0x40, 0x00, 0x08,
};
static const uint8_t nova_report_capture[] = {
    0x06, 0x7a, 0xff, 0x09, 0x01, 0xa1, 0x01, 0x09, 0x02, 0xa1, 0x00, 0x09,
    0x03, 0x15, 0x00, 0x25, 0xff, 0x75, 0x08, 0x95, 0x40, 0x81, 0x02, 0x09,
    0x05, 0x91, 0x02, 0xc0, 0xc0,
};

static struct {
    int minutes, sets, stop, reads, pending, f4, lost_ack, bad_sum, bad_desc;
    int identity, x360w, fail_restore, config, config_changes, wake, wake_changes, intr_out;
    int capture, captured_tx, stall_config, config_reads;
    uint8_t reply[64];
} nova;

static const uint8_t vendor_desc[] = {
    6,0x7a,0xff,9,1,0xa1,1, 9,3,0x15,0,0x25,255,0x75,8,0x95,64,0x81,2,9,4,0x91,2,0xc0
};

static void vendor_write(uint8_t *b, int len)
{
    uint8_t *r = nova.reply;
    CHECK(len == 64);
    memcpy(r,b,64);
    nova.pending = nova.f4 = 1;
    nova.reads++;
    for (int i = 6; i < 64; ++i) CHECK(!b[i]);
    if (b[0] == 1) {
        CHECK(b[1] == 1);
        r[1] = nova.identity;
        r[10] = 0x28;
        r[16] = 4;
        r[17] = 2;
    } else if (b[0] == 0xf5) {
        CHECK(b[2] == 6);
        if (b[1] == 1) {
            CHECK(!access("nova_restore",F_OK));
            CHECK((b[3] == 1 || b[3] == 10) && b[4] == 1 && b[5] == (uint8_t)(0xfd+b[3]));
            nova.sets++;
            nova.minutes = b[3];
            if (nova.lost_ack) nova.pending = 0;
        } else {
            CHECK(!memcmp(b,"\xf5\x00\x06\x00\x00\xfb",6));
            r[3] = nova.minutes;
            r[4] = 1;
            r[5] = (uint8_t)(0xfc+nova.minutes+nova.bad_sum);
        }
    } else if (b[0] == 0xf3) {
        CHECK(!memcmp(b,"\xf3\x01\x05\x00\xf9",5));
        nova.stop++;
    } else {
        CHECK(!memcmp(b,"\x26\x01\x06\x00\x00\x2d",6));
        nova.pending = -1;
    }
}

/* Stand-in libSceUsbd symbols imported by src/usb_pad.c. */
int sceUsbdInit(void)
{
    g_init_calls++;
    return 0;
}

long sceUsbdGetDeviceList(void ***list)
{
    void **arr = calloc(4, sizeof(void *));
    long n = 0;
    int i;

    for (i = 0; i < 4; i++)
        if (g_bus_devs[i].present)
            arr[n++] = &g_bus_devs[i];
    *list = arr;
    return n;
}

void sceUsbdFreeDeviceList(void **list, int unref)
{
    (void)unref;
    free(list);
}

int sceUsbdGetDeviceDescriptor(void *dev, void *desc)
{
    fake_dev_t *f = dev;
    uint8_t *dd = desc;

    memset(dd, 0, 18);
    dd[0] = 18;
    dd[1] = 1;
    dd[4] = f->dev_class;
    dd[8] = (uint8_t)(f->vid & 0xFF);
    dd[9] = (uint8_t)(f->vid >> 8);
    dd[10] = (uint8_t)(f->pid & 0xFF);
    dd[11] = (uint8_t)(f->pid >> 8);
    return 0;
}

uint8_t sceUsbdGetBusNumber(void *dev) { return ((fake_dev_t *)dev)->bus; }
uint8_t sceUsbdGetDeviceAddress(void *dev) { return ((fake_dev_t *)dev)->addr; }

int sceUsbdOpen(void *dev, void **h)
{
    fake_dev_t *f = dev;

    if (f->fail_open_times > 0) {
        f->fail_open_times--;
        return -1;
    }
    *h = dev;
    return 0;
}

void sceUsbdClose(void *h) { (void)h; }

int sceUsbdResetDevice(void *h)
{
    fake_dev_t *f = h;

    g_reset_calls++;
    if (f->reset_switches_to_1098) {
        f->pid = 0x1098;
        f->is_x360_composite = 1;
        f->kernel_drv_mask = (1 << 1) | (1 << 2);
        f->reset_switches_to_1098 = 0;
    }
    return 0;
}

int sceUsbdKernelDriverActive(void *h, int iface)
{
    fake_dev_t *f = h;
    return (f->kernel_drv_mask & (1 << iface)) ? 1 : 0;
}

int sceUsbdDetachKernelDriver(void *h, int iface)
{
    fake_dev_t *f = h;
    if (iface >= 0 && iface < 32) {
        f->kernel_drv_mask &= ~(1 << iface);
        g_detached_mask |= (1 << iface);
        g_detach_calls[iface]++;
    }
    return 0;
}

int sceUsbdClaimInterface(void *h, int iface)
{
    (void)h;
    g_claimed_mask |= (1 << iface);
    return 0;
}

int sceUsbdReleaseInterface(void *h, int iface)
{
    (void)h;
    if (!(g_claimed_mask & (1 << iface)))
        g_unclaimed_release++;
    g_released_mask |= (1 << iface);
    return 0;
}

int sceUsbdInterruptTransfer(void *h, unsigned char ep, unsigned char *data, int len,
                             int *done, unsigned int timeout)
{
    fake_dev_t *f = h;

    if (ep == 0x83) {
        *done = 0;
        if (!nova.pending) return -7;
        if (nova.pending < 0) { nova.pending = 0; return (int)0x80240009u; }
        *done = 64;
        if (nova.f4) {
            nova.f4 = 0;
            data[0] = 0xf4;
        } else {
            memcpy(data,nova.reply,64);
            nova.pending = 0;
        }
        return 0;
    }
    if (ep == 3) {
        static const uint8_t queries[][64] = {
            {0xf5, 0, 6, 0, 0, 0xfb}, {1, 1}, {0x26, 1, 6, 0, 0, 0x2d}
        };
        CHECK(nova.capture && len == 64);
        if (nova.captured_tx < 3) CHECK(!memcmp(data, queries[nova.captured_tx], 64));
        nova.captured_tx++;
        vendor_write(data, len);
        *done = len;
        return 0;
    }
    if (ep == 4) {
        CHECK(nova.intr_out);
        vendor_write(data,len);
        *done = len;
        return 0;
    }
    if (ep == 2 && len == 8) {
        CHECK(data[1] == 8 && !data[3] && !data[4]);
        *done = 8;
        return 0;
    }
    if (ep == 2 && len == 12) {
        CHECK(!memcmp(data,"\x00\x00\x08\xc0",4));
        for (int i=4; i<12; ++i) CHECK(!data[i]);
        nova.x360w++;
        *done = len;
        return 0;
    }
    if (ep == 2 && len == 3) {
        pthread_mutex_lock(&g_led_mtx);
        if (g_led_count < 16) memcpy(g_led_cmds[g_led_count], data, 3);
        g_led_count++;
        pthread_mutex_unlock(&g_led_mtx);
        *done = 3;
        return 0;
    }
    (void)timeout;
    if (f->force_no_dev) {
        *done = 0;
        return (int)0x80240004u;                /* SCE_USBD_ERROR_NO_DEVICE */
    }
    if (f->present && f->is_x360_composite && len >= 20) {
        memset(data, 0, 20);
        data[0] = 0x00;
        data[1] = 0x14;
        data[2] = 0x08;                         /* D-pad right */
        data[3] = (uint8_t)(0x10 | (f->fake_guide ? 0x04 : 0x00));
        *done = 20;
        usleep(5000);
        return 0;
    }
    *done = 0;
    usleep(5000);
    return -7;                                  /* USBD_TIMEOUT */
}

int sceUsbdControlTransfer(void *h, uint8_t type, uint8_t req, uint16_t value, uint16_t index,
                           unsigned char *data, uint16_t len, unsigned int timeout)
{
    fake_dev_t *f = h;

    if (type == 0x21 && req == 9) {
        CHECK(!nova.intr_out && index == 2 && value == 0x0200);
        vendor_write(data,len);
        return len;
    }
    if (type == 0x80 && req == 8) {
        if (f->force_no_dev) return -4;
        nova.config_reads++;
        data[0] = nova.config;
        return 1;
    }
    if (type == 0 && req == 9 && !value && nova.stall_config) return -9;
    if (type == 0 && req == 9 && value && nova.fail_restore) return -9;
    if (type == 0 && req == 9) { nova.config = value; nova.config_changes++; return 0; }
    if (type == 0x80 && req == 0) { data[0] = nova.wake; data[1] = 0; return 2; }
    if (type == 0 && (req == 1 || req == 3)) {
        CHECK(value == 1);
        nova.wake = req == 3 ? 2 : 0;
        nova.wake_changes++;
        return 0;
    }
    if (type == 0x81 && value == 0x2200 && index == 2 && f->is_x360_composite) {
        if (nova.capture) {
            if (len != sizeof nova_report_capture) return -1;
            memcpy(data, nova_report_capture, len);
            switch (nova.bad_desc) {
            case 1: data[10] = 1; break;      /* nested Application */
            case 2: data[27] = 0x08; break;   /* missing inner End Collection */
            case 3: data[11] = 0x85; break;   /* Report ID */
            case 4: data[20] = 63; break;     /* wrong byte count */
            case 5: data[28] = 0x08; break;   /* missing outer End Collection */
            }
            return len;
        }
        CHECK(len >= sizeof vendor_desc);
        memcpy(data,vendor_desc,sizeof vendor_desc);
        if (nova.bad_desc) data[1] = 0x79;
        return sizeof vendor_desc;
    }
    (void)timeout;
    /* GET_DESCRIPTOR Configuration (0x0200) */
    if (type == 0x80 && req == 0x06 && value == 0x0200) {
        if (f->is_x360_composite) {
            if (nova.capture) {
                if (len < sizeof nova_config_capture) return -1;
                memcpy(data, nova_config_capture, sizeof nova_config_capture);
                return sizeof nova_config_capture;
            }
            /* Config + if0(ff/5d/01 + ep 0x81/0x02) + if1(03/01/01 kbd + ep 0x82) + if2(03/00/00 + ep 0x83) */
            static const uint8_t cfg[] = {
                9, 0x02, 64, 0, 3, 1, 0, 0x80, 50,
                9, 0x04, 0, 0, 2, 0xFF, 0x5D, 0x01, 0,
                7, 0x05, 0x81, 0x03, 32, 0, 1,
                7, 0x05, 0x02, 0x03, 32, 0, 8,
                9, 0x04, 1, 0, 1, 0x03, 0x01, 0x01, 0,
                7, 0x05, 0x82, 0x03, 8, 0, 8,
                9, 0x04, 2, 0, 1, 0x03, 0x00, 0x00, 0,
                7, 0x05, 0x83, 0x03, 64, 0, 8,
            };
            if (len < sizeof cfg) return -1;
            memcpy(data, cfg, sizeof cfg);
            uint8_t hid[] = {9,0x21,0x11,1,0,1,0x22,sizeof vendor_desc,0};
            memcpy(data+57,hid,9);
            memcpy(data+66,cfg+57,7);
            data[7] |= 0x20;
            data[2] = 73;
            if (nova.intr_out) {
                uint8_t out[] = {7,5,4,3,64,0,8};
                memcpy(data+73,out,7);
                data[52] = 2;
                data[2] = 80;
            }
            return data[2];
        } else if (f->is_standalone_kbd) {
            /* Standalone USB boot keyboard: 0.0=03/01/01 only (must NEVER be detached!) */
            static const uint8_t cfg[] = {
                9, 0x02, 25, 0, 1, 1, 0, 0x80, 50,
                9, 0x04, 0, 0, 1, 0x03, 0x01, 0x01, 0,
                7, 0x05, 0x81, 0x03, 8, 0, 8,
            };
            if (len < sizeof cfg) return -1;
            memcpy(data, cfg, sizeof cfg);
            return (int)sizeof cfg;
        } else {
            /* Single non-gamepad HID interface 0.0=03/00/00 (vendor 0xFF7A) */
            static const uint8_t cfg[] = {
                9, 0x02, 25, 0, 1, 1, 0, 0x80, 50,
                9, 0x04, 0, 0, 1, 0x03, 0x00, 0x00, 0,
                7, 0x05, 0x81, 0x03, 64, 0, 8,
            };
            if (len < sizeof cfg) return -1;
            memcpy(data, cfg, sizeof cfg);
            return (int)sizeof cfg;
        }
    }
    /* GET_DESCRIPTOR HID report (0x2200) */
    if (type == 0x81 && req == 0x06 && value == 0x2200) {
        if (f->is_standalone_kbd) {
            /* Standard Boot Keyboard report descriptor (Usage Page Generic Desktop, Usage Keyboard) */
            static const uint8_t kdesc[] = {
                0x05, 0x01, 0x09, 0x06, 0xa1, 0x01,
                0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01,
                0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
                0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65, 0x05, 0x07,
                0x19, 0x00, 0x29, 0x65, 0x81, 0x00,
                0xc0
            };
            if (len < sizeof kdesc) return -1;
            memcpy(data, kdesc, sizeof kdesc);
            return (int)sizeof kdesc;
        }
        static const uint8_t rdesc[] = {
            0x06, 0x7a, 0xff, 0x09, 0x01, 0xa1, 0x01,
            0x09, 0x03, 0x15, 0x00, 0x25, 0xff, 0x75, 0x08, 0x95, 0x40, 0x81, 0x02,
            0xc0
        };
        if (len < sizeof rdesc) return -1;
        memcpy(data, rdesc, sizeof rdesc);
        return (int)sizeof rdesc;
    }
    /* Microsoft OS string (0x03EE) */
    if (type == 0x80 && req == 0x06 && value == 0x03EE)
        return 0;
    return -1;
}

static void on_feed(int slot, const pad_state *st)
{
    (void)st;
    if (slot < 0 || slot >= MAX_PADS) {
        g_bad_slot_calls++;
        return;
    }
    g_feed_slots[slot]++;
    g_feed_count++;
}

static int on_attach(int preferred_slot, const char *name)
{
    int slot = -1, s;

    if (preferred_slot >= 0 && preferred_slot < MAX_PADS && !g_slot_taken[preferred_slot]) {
        slot = preferred_slot;
    } else {
        for (s = MAX_PADS - 1; s >= 0; s--) {
            if (!g_slot_taken[s]) {
                slot = s;
                break;
            }
        }
    }
    if (slot < 0) return -1;
    g_slot_taken[slot] = 1;
    g_attach_count++;
    g_last_slot = slot;
    snprintf(g_last_name, sizeof g_last_name, "%s", name ? name : "");
    return slot;
}

static void on_detach(int slot)
{
    if (slot < 0 || slot >= MAX_PADS) {
        g_bad_slot_calls++;
        return;
    }
    g_slot_taken[slot] = 0;
    g_detach_slots[slot]++;
    g_detach_count++;
}

static void reset_env(void)
{
    memset(g_bus_devs, 0, sizeof g_bus_devs);
    memset(g_detach_calls, 0, sizeof g_detach_calls);
    memset(g_slot_taken, 0, sizeof g_slot_taken);
    memset(g_feed_slots, 0, sizeof g_feed_slots);
    memset(g_detach_slots, 0, sizeof g_detach_slots);
    g_bad_slot_calls = 0;
    g_reset_calls = 0;
    g_detached_mask = 0;
    g_claimed_mask = 0;
    g_released_mask = 0;
    g_unclaimed_release = 0;
    g_attach_count = 0;
    g_detach_count = 0;
    g_feed_count = 0;
    g_last_slot = -1;
    g_last_name[0] = '\0';
    led_reset();
}

static void arm(const char *s)
{
    FILE *f = fopen("nova_probe","w");
    if (!f) abort();
    fprintf(f,"%s\n",s);
    fclose(f);
}

static void check_mode(usb_pad_mgr_t *mgr, const char *mode, usb_disconnect_result expected)
{
    int before = g_attach_count;
    if (mode) arm(mode);
    CHECK(usb_pad_disconnect_slot(mgr,3) == expected);
    CHECK(access("nova_probe",F_OK) != 0);
    usleep(50000);
    usb_pad_poll(mgr,now_ms());
    CHECK(g_attach_count == before && !g_slot_taken[3]);
}

static void run_mode(usb_pad_mgr_t *mgr, const char *mode)
{
    check_mode(mgr, mode, USB_DISCONNECT_NOVA);
}

static void home(usb_pad_mgr_t *mgr)
{
    g_bus_devs[0].fake_guide = 1;
    usleep(60000);
    usb_pad_poll(mgr,now_ms());
    g_bus_devs[0].fake_guide = 0;
    usleep(60000);
    usb_pad_poll(mgr,now_ms());
    CHECK(g_slot_taken[3]);
}

static void test_ps4_capture(void)
{
    printf("usb_pad: replay PS4 Nova nested FF7A collection on OUT 03 / IN 83\n");
    reset_env();
    memset(&nova, 0, sizeof nova);
    nova.capture = 1;
    nova.minutes = 10;
    g_bus_devs[0] = (fake_dev_t){.present=1,.addr=2,.vid=0x3537,.pid=0x1098,.is_x360_composite=1};
    usb_pad_mgr_t *mgr = usb_pad_init(on_feed, on_attach, on_detach);
    usleep(1600000);
    usb_pad_poll(mgr, now_ms());
    for (nova.bad_desc = 1; nova.bad_desc <= 5; ++nova.bad_desc) {
        run_mode(mgr, "read");
        CHECK(!nova.reads && !nova.captured_tx);
        home(mgr);
    }
    nova.bad_desc = 0;
    run_mode(mgr, "read");
    CHECK(nova.captured_tx == 3 && nova.reads == 3 && !nova.pending);
    CHECK(!nova.sets && !nova.stop && !g_reset_calls && !g_released_mask);
    home(mgr);
    run_mode(mgr, "wake-clear");
    CHECK(!nova.wake_changes); /* captured bmAttributes 0x80 */
    home(mgr);
    run_mode(mgr, "virtual");
    home(mgr);
    run_mode(mgr, "sleep1-config0-this-is-an-invalid-long-mode");
    CHECK(nova.reads == 3 && !nova.sets);
    home(mgr);
    /* Missing flag selects sleep1. Neither fast action runs by default. */
    check_mode(mgr, NULL, USB_DISCONNECT_NOVA_SLEEP);
    CHECK(nova.minutes == 1 && nova.stop == 1 && nova.sets == 1);
    CHECK(!nova.x360w && !nova.config_changes && !g_released_mask);
    nova.bad_sum = 1;
    home(mgr);
    CHECK(nova.minutes == 1 && !access("nova_restore", F_OK));
    usb_pad_poll(mgr, now_ms() + 4000);
    CHECK(nova.minutes == 1 && !access("nova_restore", F_OK));
    nova.bad_sum = 0;
    usb_pad_poll(mgr, now_ms() + 17000);
    CHECK(nova.minutes == 10 && access("nova_restore", F_OK));

    nova.config = 1;
    nova.bad_sum = 1;
    run_mode(mgr, "sleep1-config0");
    CHECK(!nova.config_changes && nova.minutes == 10);
    home(mgr);
    nova.bad_sum = 0;
    check_mode(mgr, "sleep1-config0", USB_DISCONNECT_NOVA_SLEEP);
    CHECK(nova.config_changes == 2 && nova.config == 1 && nova.minutes == 1);
    home(mgr);
    CHECK(nova.minutes == 10 && access("nova_restore", F_OK));
    check_mode(mgr, "sleep1-x360w", USB_DISCONNECT_NOVA_SLEEP);
    CHECK(nova.x360w == 1 && nova.minutes == 1);
    usb_pad_close(mgr);
    CHECK(nova.minutes == 10 && access("nova_restore", F_OK));
    memset(&nova, 0, sizeof nova);
}

static usb_pad_mgr_t *hold_fixture(void)
{
    reset_env();
    memset(&nova, 0, sizeof nova);
    nova.config = 1;
    nova.minutes = 10;
    nova.identity = 42;
    nova.intr_out = 1;
    g_bus_devs[0] = (fake_dev_t){.present=1,.addr=2,.vid=0x3537,.pid=0x1098,.is_x360_composite=1};
    usb_pad_mgr_t *mgr = usb_pad_init(on_feed, on_attach, on_detach);
    usleep(1600000);
    usb_pad_poll(mgr, now_ms());
    CHECK(g_slot_taken[3]);
    return mgr;
}

static void test_timed_hold(void)
{
    printf("usb_pad: timed config0, no polling during hold, recovery and PID change\n");
    usb_pad_mgr_t *mgr = hold_fixture();
    run_mode(mgr, "config0-6s"); /* no arbitrary durations */
    CHECK(nova.config_changes == 0 && !nova.reads);
    home(mgr);
    nova.stall_config = 1;
    run_mode(mgr, "config0-5s");
    CHECK(nova.config == 1 && nova.config_changes == 1); /* immediate restore */
    home(mgr);
    nova.stall_config = 0;
    long start = now_ms();
    run_mode(mgr, "config0-5s");
    CHECK(now_ms() - start < 1000);
    CHECK(nova.config == 0 && nova.config_changes == 2 && !nova.reads);
    int reads = nova.config_reads, feeds = g_feed_count;
    g_bus_devs[0].present = 0; /* a transient omission while unconfigured */
    while (now_ms() - start < 4700) {
        if (now_ms() - start > 2000) g_bus_devs[0].present = 1;
        usb_pad_poll(mgr, now_ms());
        usleep(20000);
    }
    CHECK(nova.config == 0 && reads == nova.config_reads && feeds == g_feed_count);
    CHECK(usb_pad_get_off(mgr, 0, NULL, 0, NULL, NULL));
    g_bus_devs[0].fake_guide = 1;
    while (!nova.config && now_ms() - start < 6500) {
        usb_pad_poll(mgr, now_ms());
        usleep(10000);
    }
    CHECK(now_ms() - start >= 5000 && nova.config == 1 && nova.config_changes == 3);
    CHECK(nova.config_reads == reads + 2 && !g_slot_taken[3]);
    usleep(60000);
    usb_pad_poll(mgr, now_ms());
    g_bus_devs[0].fake_guide = 0;
    usleep(60000);
    usb_pad_poll(mgr, now_ms());
    CHECK(!g_slot_taken[3]); /* stale hold must not look like a tap */
    home(mgr);
    run_mode(mgr, "config0-5s");
    g_bus_devs[0].present = 0;
    g_bus_devs[0].force_no_dev = 1;
    usb_pad_poll(mgr, now_ms() + 5500);
    CHECK(nova.config_changes == 4 && nova.config == 0); /* no write to a gone handle */
    usb_pad_close(mgr);
}

static void test_combined_hold(void)
{
    usb_pad_mgr_t *mgr = hold_fixture();
    nova.bad_sum = 1;
    run_mode(mgr, "sleep1-config0-5s");
    CHECK(!nova.sets && !nova.config_changes);
    home(mgr);
    nova.bad_sum = 0;
    check_mode(mgr, "sleep1-config0-5s", USB_DISCONNECT_NOVA_SLEEP);
    CHECK(nova.config == 0 && nova.minutes == 1 && nova.stop == 1);
    usb_pad_close(mgr); /* shutdown interrupts the hold */
    CHECK(nova.config == 1 && nova.minutes == 10 && access("nova_restore", F_OK));

    mgr = hold_fixture();
    check_mode(mgr, "sleep1-config0-5s", USB_DISCONNECT_NOVA_SLEEP);
    unsigned long seq = log_seq();
    int changes = nova.config_changes;
    g_bus_devs[0].pid = 0x2106;
    g_bus_devs[0].is_x360_composite = 0;
    usb_pad_poll(mgr, now_ms() + 1200);
    char lines[2048];
    log_since(seq, lines, sizeof lines);
    CHECK(strstr(lines, "idle 2106 observed after") != NULL);
    CHECK(nova.config_changes == changes && nova.minutes == 1 && !access("nova_restore", F_OK));
    CHECK(!usb_pad_get_off(mgr, 0, NULL, 0, NULL, NULL) && g_detach_count == 1);
    g_bus_devs[0].pid = 0x1098;
    g_bus_devs[0].is_x360_composite = 1;
    nova.config = 1;
    usb_pad_poll(mgr, now_ms() + 2600);
    CHECK(nova.minutes == 10 && access("nova_restore", F_OK));
    usleep(1600000);
    usb_pad_poll(mgr, now_ms() + 6000);
    CHECK(g_attach_count == 2 && g_slot_taken[3] && nova.config_changes == changes);
    usb_pad_close(mgr);
    CHECK(!g_reset_calls && !g_unclaimed_release);
    memset(&nova, 0, sizeof nova);
}

static void test_probes(void)
{
    printf("usb_pad: one-shot Nova probes, descriptor gates and persistent rollback\n");
    reset_env();
    g_bus_devs[0] = (fake_dev_t){.present=1,.addr=2,.vid=0x3537,.pid=0x1098,.is_x360_composite=1};
    nova.minutes = 10;
    nova.config = 1;
    nova.wake = 2;
    nova.identity = 42;
    usb_pad_mgr_t *mgr = usb_pad_init(on_feed,on_attach,on_detach);
    usleep(1600000);
    usb_pad_poll(mgr,now_ms());
    CHECK(nova.reads == 0);
    run_mode(mgr,"invalid");
    home(mgr);
    nova.bad_desc = 1;
    run_mode(mgr,"sleep1");
    CHECK(!nova.reads);
    home(mgr);
    nova.bad_desc = 0;
    run_mode(mgr,"read");
    CHECK(nova.reads == 3 && !nova.stop && !nova.sets);
    home(mgr);
    nova.intr_out = 1;
    nova.bad_sum = 1;
    run_mode(mgr,"sleep1");
    CHECK(!nova.sets && nova.reads == 5);
    home(mgr);
    nova.bad_sum = 0;
    nova.minutes = 1;
    run_mode(mgr,"sleep1");
    CHECK(!nova.sets);
    home(mgr);
    nova.minutes = 10;
    nova.lost_ack = 1;
    check_mode(mgr,"sleep1", USB_DISCONNECT_NOVA_SLEEP);
    CHECK(nova.sets == 1 && nova.minutes == 1 && nova.stop == 1);
    usb_pad_poll(mgr,now_ms()+81000);
    CHECK(nova.sets == 2 && nova.minutes == 10 && access("nova_restore",F_OK));
    home(mgr);
    run_mode(mgr,"x360w");
    CHECK(nova.x360w == 1);
    home(mgr);
    run_mode(mgr,"wake-clear");
    CHECK(nova.wake_changes == 2 && nova.wake == 2);
    home(mgr);
    run_mode(mgr,"config0");
    CHECK(nova.config_changes == 2 && nova.config == 1 && g_released_mask == 7);
    home(mgr);
    check_mode(mgr,NULL, USB_DISCONNECT_NOVA_SLEEP);
    CHECK(nova.minutes == 1 && !access("nova_restore",F_OK));
    g_bus_devs[0].force_no_dev = 1;
    usleep(50000);
    usb_pad_poll(mgr,now_ms());
    usb_pad_close(mgr);
    g_bus_devs[0].force_no_dev = 0;
    nova.identity++;
    mgr = usb_pad_init(on_feed,on_attach,on_detach);
    CHECK(nova.minutes == 1 && nova.sets == 3 && !access("nova_restore",F_OK));
    usb_pad_close(mgr);
    nova.identity--;
    mgr = usb_pad_init(on_feed,on_attach,on_detach);
    CHECK(nova.minutes == 10 && nova.sets == 4 && access("nova_restore",F_OK));
    usleep(1600000);
    usb_pad_poll(mgr,now_ms());
    nova.fail_restore = 1;
    run_mode(mgr,"config0");
    int attached = g_attach_count;
    usb_pad_poll(mgr,now_ms()+3000);
    CHECK(nova.config == 0 && g_attach_count == attached && !g_slot_taken[3]);
    usb_pad_close(mgr);
    CHECK(!g_reset_calls && !g_bad_slot_calls);
}

int main(void)
{
    usb_pad_mgr_t *mgr;
    long t;
    char dir[] = "/tmp/anypad-nova-XXXXXX";
    if (!mkdtemp(dir) || chdir(dir)) return 1;

    printf("usb_pad: same-address mode switch (3537:2106 -> 3537:1098 on usb:0.2)\n");
    reset_env();
    g_bus_devs[0].present = 1;
    g_bus_devs[0].bus = 0;
    g_bus_devs[0].addr = 2;
    g_bus_devs[0].vid = 0x3537;
    g_bus_devs[0].pid = 0x2106;
    /* Also a Sony DS4 and a non-gamepad vendor HID device: must never be reset or claimed */
    g_bus_devs[1].present = 1;
    g_bus_devs[1].bus = 0;
    g_bus_devs[1].addr = 3;
    g_bus_devs[1].vid = 0x054C;
    g_bus_devs[1].pid = 0x09CC;
    g_bus_devs[2].present = 1;
    g_bus_devs[2].bus = 0;
    g_bus_devs[2].addr = 4;
    g_bus_devs[2].vid = 0x1234;
    g_bus_devs[2].pid = 0x5678;

    mgr = usb_pad_init(on_feed, on_attach, on_detach);
    CHECK(mgr != NULL);
    CHECK(g_init_calls == 1);
    CHECK(g_reset_calls == 0);                  /* cold boot does not reset */
    CHECK(g_claimed_mask == 0);
    CHECK(g_unclaimed_release == 0);            /* never release unclaimed ifaces */

    /* Controller links on the EXACT SAME bus.addr usb:0.2 without disappearing! */
    g_bus_devs[0].pid = 0x1098;
    g_bus_devs[0].is_x360_composite = 1;
    g_bus_devs[0].kernel_drv_mask = (1 << 1) | (1 << 2);

    t = now_ms() + 1200;
    usb_pad_poll(mgr, t);                       /* triggers scan_usb */
    CHECK((g_detached_mask & (1 << 1)) != 0);   /* keyboard interface detached */
    CHECK((g_claimed_mask & ((1 << 0) | (1 << 1) | (1 << 2))) == 0x7);
    /* Let reader thread queue an X360 report, then wait past SETTLE_MS */
    usleep(30000);
    usb_pad_poll(mgr, now_ms());
    usleep(1600000);
    usb_pad_poll(mgr, now_ms());
    CHECK(g_attach_count == 1 && g_last_slot == 3 && strcmp(g_last_name, "GameSir Nova 2 Lite") == 0);
    CHECK(g_feed_count > 0);

    /* Mode switch back to idle 3537:2106 on same usb:0.2 -> clean drop + release all 3 ifaces */
    g_bus_devs[0].pid = 0x2106;
    g_bus_devs[0].is_x360_composite = 0;
    usb_pad_poll(mgr, now_ms() + 1200);
    CHECK(g_detach_count == 1);
    CHECK((g_released_mask & 0x7) == 0x7);
    CHECK(g_unclaimed_release == 0);
    usb_pad_close(mgr);

    printf("usb_pad: post-wake bounded sceUsbdResetDevice on stuck 3537:2106\n");
    reset_env();
    g_bus_devs[0].present = 1;
    g_bus_devs[0].bus = 0;
    g_bus_devs[0].addr = 2;
    g_bus_devs[0].vid = 0x3537;
    g_bus_devs[0].pid = 0x2106;
    g_bus_devs[0].reset_switches_to_1098 = 1;

    mgr = usb_pad_init_wake(on_feed, on_attach, on_detach);
    CHECK(mgr != NULL);
    CHECK(g_init_calls == 1);                   /* U.ok prevents duplicate sceUsbdInit */
    CHECK(g_reset_calls == 0);                  /* scan 0 waits 1 scan before resetting */
    t = now_ms() + 1200;
    usb_pad_poll(mgr, t);                       /* scan 1: issues single port reset */
    CHECK(g_reset_calls == 1);
    t += 1200;
    usb_pad_poll(mgr, t);                       /* scan 2: sees 3537:1098 after reset! */
    CHECK((g_claimed_mask & 0x7) == 0x7);
    CHECK(g_reset_calls == 1);                  /* never resets again */
    usb_pad_close(mgr);

    printf("usb_pad: post-wake 3537:2106 resets at most once when pad stays off, still catches later link\n");
    reset_env();
    g_bus_devs[0].present = 1;
    g_bus_devs[0].bus = 0;
    g_bus_devs[0].addr = 2;
    g_bus_devs[0].vid = 0x3537;
    g_bus_devs[0].pid = 0x2106;
    g_bus_devs[0].reset_switches_to_1098 = 0;   /* pad is genuinely off */

    mgr = usb_pad_init_wake(on_feed, on_attach, on_detach);
    t = now_ms() + 1200;
    usb_pad_poll(mgr, t);                       /* scan 1: single reset */
    CHECK(g_reset_calls == 1);
    t += 1200;
    usb_pad_poll(mgr, t);                       /* scan 2: still 2106 -> marked seen */
    t += 1200;
    usb_pad_poll(mgr, t);                       /* scan 3: must NOT reset again */
    CHECK(g_reset_calls == 1);
    /* User turns on controller later -> 2106 morphs to 1098 on usb:0.2 */
    g_bus_devs[0].pid = 0x1098;
    g_bus_devs[0].is_x360_composite = 1;
    t += 1200;
    usb_pad_poll(mgr, t);
    CHECK((g_claimed_mask & 0x7) == 0x7);
    usb_pad_close(mgr);

    printf("usb_pad: transient open failure is retried (not permanently blacklisted)\n");
    reset_env();
    g_bus_devs[0].present = 1;
    g_bus_devs[0].bus = 0;
    g_bus_devs[0].addr = 2;
    g_bus_devs[0].vid = 0x3537;
    g_bus_devs[0].pid = 0x1098;
    g_bus_devs[0].is_x360_composite = 1;
    g_bus_devs[0].fail_open_times = 1;

    mgr = usb_pad_init(on_feed, on_attach, on_detach);
    CHECK(g_claimed_mask == 0);                 /* scan 0 failed open transiently */
    usb_pad_poll(mgr, now_ms() + 1200);         /* scan 1 retries and succeeds */
    CHECK((g_claimed_mask & 0x7) == 0x7);
    usb_pad_close(mgr);

    printf("usb_pad: BT/USB slot-3 collision falls back to slot 2 (zero dual-feed, zero stolen detach)\n");
    reset_env();
    g_slot_taken[3] = 1;                        /* BT pad already owns slot 3 (e.g. 23 s away grace) */
    g_bus_devs[0].present = 1;
    g_bus_devs[0].bus = 0;
    g_bus_devs[0].addr = 2;
    g_bus_devs[0].vid = 0x3537;
    g_bus_devs[0].pid = 0x1098;
    g_bus_devs[0].is_x360_composite = 1;
    g_bus_devs[0].kernel_drv_mask = (1 << 1);

    mgr = usb_pad_init(on_feed, on_attach, on_detach);
    usleep(30000);
    usb_pad_poll(mgr, now_ms());
    usleep(1600000);
    usb_pad_poll(mgr, now_ms());
    CHECK(g_attach_count == 1 && g_last_slot == 2); /* fell back to slot 2! */
    CHECK(g_feed_slots[3] == 0 && g_feed_slots[2] > 0);
    CHECK(g_slot_taken[3] == 1 && g_slot_taken[2] == 1);
    /* BT away timer expires and releases slot 3; USB stays alive on slot 2 */
    g_slot_taken[3] = 0;
    usleep(30000);
    usb_pad_poll(mgr, now_ms());
    CHECK(g_feed_slots[3] == 0 && g_feed_slots[2] > 1);
    /* Closing USB detaches ONLY slot 2, never touching slot 3 */
    usb_pad_close(mgr);
    CHECK(g_detach_slots[2] == 1 && g_detach_slots[3] == 0);
    CHECK(g_bad_slot_calls == 0);

    printf("usb_pad: all slots full retries cleanly without feeding or detaching slot -1\n");
    reset_env();
    g_slot_taken[0] = g_slot_taken[1] = g_slot_taken[2] = g_slot_taken[3] = 1;
    g_bus_devs[0].present = 1;
    g_bus_devs[0].bus = 0;
    g_bus_devs[0].addr = 2;
    g_bus_devs[0].vid = 0x3537;
    g_bus_devs[0].pid = 0x1098;
    g_bus_devs[0].is_x360_composite = 1;

    mgr = usb_pad_init(on_feed, on_attach, on_detach);
    usleep(1600000);
    usb_pad_poll(mgr, now_ms());
    CHECK(g_attach_count == 0 && g_feed_count == 0 && g_bad_slot_calls == 0);
    /* Slot 1 frees up -> after 1 s attach retry backoff, USB acquires slot 1 */
    g_slot_taken[1] = 0;
    usleep(1100000);
    usb_pad_poll(mgr, now_ms());
    CHECK(g_attach_count == 1 && g_last_slot == 1);
    CHECK(g_feed_slots[1] > 0 && g_bad_slot_calls == 0);
    usb_pad_close(mgr);
    CHECK(g_detach_slots[1] == 1 && g_bad_slot_calls == 0);

    printf("usb_pad: unconditional ukbd detach closes enumeration race + evicts late ukbd attach\n");
    reset_env();
    /* Standalone USB keyboard on usb:0.5 must NEVER be detached (OneFamily #119) */
    g_bus_devs[1].present = 1;
    g_bus_devs[1].bus = 0;
    g_bus_devs[1].addr = 5;
    g_bus_devs[1].vid = 0x1038;
    g_bus_devs[1].pid = 0x161C;
    g_bus_devs[1].is_standalone_kbd = 1;
    g_bus_devs[1].kernel_drv_mask = (1 << 0);
    /* GameSir 3537:1098 enumerates BEFORE ukbd attaches (kernel_drv_mask == 0!) */
    g_bus_devs[0].present = 1;
    g_bus_devs[0].bus = 0;
    g_bus_devs[0].addr = 2;
    g_bus_devs[0].vid = 0x3537;
    g_bus_devs[0].pid = 0x1098;
    g_bus_devs[0].is_x360_composite = 1;
    g_bus_devs[0].kernel_drv_mask = 0;          /* simulates ukbd not yet attached at open */

    mgr = usb_pad_init(on_feed, on_attach, on_detach);
    /* Standalone keyboard stayed untouched */
    CHECK((g_bus_devs[1].kernel_drv_mask & 1) == 1);
    /* GameSir if0/if1/if2 ALL received unconditional sceUsbdDetachKernelDriver to pin parent_iface */
    CHECK(g_detach_calls[0] == 1 && g_detach_calls[1] == 1 && g_detach_calls[2] == 1);
    /* Simulate ukbd sneaking onto if1 during SETTLE_MS -> pre-attach guard evicts it */
    g_bus_devs[0].kernel_drv_mask |= (1 << 1);
    usleep(1600000);
    usb_pad_poll(mgr, now_ms());
    CHECK(g_attach_count == 1 && g_detach_calls[1] == 2);
    CHECK((g_bus_devs[0].kernel_drv_mask & (1 << 1)) == 0);
    /* Simulate ukbd re-attaching later while active -> 1 s scan_usb guard evicts it */
    g_bus_devs[0].kernel_drv_mask |= (1 << 1);
    usb_pad_poll(mgr, now_ms() + 1200);
    CHECK(g_detach_calls[1] == 3);
    CHECK((g_bus_devs[0].kernel_drv_mask & (1 << 1)) == 0);

    printf("usb_pad: disconnect (0x80240004) -> idle 3537:2106 -> reconnect 3537:1098 stays clean\n");
    g_bus_devs[0].force_no_dev = 1;             /* triggers reader 0x80240004 -> d->gone */
    usleep(40000);
    usb_pad_poll(mgr, now_ms());                /* drops active pad & detaches slot */
    CHECK(g_detach_count == 1 && g_slot_taken[3] == 0);
    /* Dongle falls back to idle 3537:2106 */
    g_bus_devs[0].force_no_dev = 0;
    g_bus_devs[0].pid = 0x2106;
    g_bus_devs[0].is_x360_composite = 0;
    usb_pad_poll(mgr, now_ms() + 2500);
    /* First reconnect in Green mode with ukbd race (kernel_drv_mask == 0) */
    g_bus_devs[0].pid = 0x1098;
    g_bus_devs[0].is_x360_composite = 1;
    g_bus_devs[0].kernel_drv_mask = 0;
    usb_pad_poll(mgr, now_ms() + 3700);
    CHECK(g_detach_calls[1] == 4);              /* keyboard interface unconditionally detached on reconnect */
    usleep(1600000);
    usb_pad_poll(mgr, now_ms() + 5400);
    CHECK(g_attach_count == 2 && g_last_slot == 3);
    CHECK(g_bad_slot_calls == 0);
    usb_pad_close(mgr);

    printf("usb_pad: per-slot disconnect sends X360 LED off, exposes standby off-state, wakes on short PS tap only\n");
    reset_env();
    g_bus_devs[0].present = 1;
    g_bus_devs[0].bus = 0;
    g_bus_devs[0].addr = 2;
    g_bus_devs[0].vid = 0x3537;
    g_bus_devs[0].pid = 0x1098;
    g_bus_devs[0].is_x360_composite = 1;

    mgr = usb_pad_init(on_feed, on_attach, on_detach);
    usleep(1600000);
    usb_pad_poll(mgr, now_ms());
    CHECK(g_attach_count == 1 && g_last_slot == 3 && g_slot_taken[3] == 1);
    CHECK(led_count() == 1 && led_cmd_is(0, 0x01, 0x03, 0x09));
    CHECK(usb_pad_get_off(mgr, 0, NULL, 0, NULL, NULL) == 0);

    /* Disconnect wrong/empty slot fails cleanly */
    CHECK(usb_pad_disconnect_slot(mgr, 0) == 0);
    CHECK(usb_pad_disconnect_slot(mgr, -1) == 0 && usb_pad_disconnect_slot(mgr, MAX_PADS) == 0);
    /* Disconnect live slot 3 -> volatile X360 LED OFF + standby off-state populated */
    CHECK(usb_pad_disconnect_slot(mgr, 3) == USB_DISCONNECT_NOVA);
    CHECK(usb_pad_disconnect_slot(mgr, 3) == 0);          /* already disconnected */
    CHECK(g_detach_count == 1 && g_slot_taken[3] == 0);
    CHECK(g_reset_calls == 0 && g_released_mask == 0);
    CHECK(led_count() == 2 && led_cmd_is(1, 0x01, 0x03, 0x00));
    {
        char off_lbl[32] = "";
        uint16_t off_vid = 0, off_pid = 0;
        CHECK(usb_pad_get_off(mgr, 0, off_lbl, sizeof off_lbl, &off_vid, &off_pid) == 1);
        CHECK(strcmp(off_lbl, "GameSir Nova 2 Lite") == 0);
        CHECK(off_vid == 0x3537 && off_pid == 0x1098);
        CHECK(usb_pad_get_off(mgr, 1, off_lbl, sizeof off_lbl, &off_vid, &off_pid) == 0);
    }
    /* Normal button/D-pad traffic while disconnected must NOT feed or auto-reattach;
     * and ukbd guard remains active (handle stays open). */
    {
        int feeds_before = g_feed_count;
        g_bus_devs[0].kernel_drv_mask |= (1 << 1);
        usleep(50000);
        usb_pad_poll(mgr, now_ms() + 1200);
        CHECK(g_feed_count == feeds_before);
        CHECK(g_attach_count == 1 && g_slot_taken[3] == 0);
        CHECK((g_bus_devs[0].kernel_drv_mask & (1 << 1)) == 0);  /* ukbd still evicted */
    }
    /* Long PS/Home hold (>= 1500 ms, e.g. powering off GameSir) must NOT reconnect */
    g_bus_devs[0].fake_guide = 1;
    usleep(40000);
    usb_pad_poll(mgr, now_ms());
    usleep(1550000);
    usb_pad_poll(mgr, now_ms());                /* drain queued guide-down reports */
    g_bus_devs[0].fake_guide = 0;
    usleep(40000);
    usb_pad_poll(mgr, now_ms());
    CHECK(g_attach_count == 1 && g_slot_taken[3] == 0);
    CHECK(usb_pad_get_off(mgr, 0, NULL, 0, NULL, NULL) == 1);
    CHECK(led_count() == 2);                    /* stays dark while off */
    /* Short PS/Home tap (< 1500 ms) cleanly reconnects and restores player LED */
    g_bus_devs[0].fake_guide = 1;
    usleep(40000);
    usb_pad_poll(mgr, now_ms());
    usleep(120000);
    usb_pad_poll(mgr, now_ms());                /* drain queued guide-down reports */
    g_bus_devs[0].fake_guide = 0;
    usleep(40000);
    usb_pad_poll(mgr, now_ms());
    CHECK(g_attach_count == 2 && g_last_slot == 3 && g_slot_taken[3] == 1);
    CHECK(g_reset_calls == 0 && g_released_mask == 0);
    CHECK(led_count() == 3 && led_cmd_is(2, 0x01, 0x03, 0x09));
    CHECK(usb_pad_get_off(mgr, 0, NULL, 0, NULL, NULL) == 0);
    /* Disconnect again, then physical 0x80240004 power-off clears standby off-state without double-detach */
    CHECK(usb_pad_disconnect_slot(mgr, 3) == USB_DISCONNECT_NOVA);
    CHECK(g_detach_count == 2 && g_slot_taken[3] == 0);
    CHECK(led_count() == 4 && led_cmd_is(3, 0x01, 0x03, 0x00));
    CHECK(usb_pad_get_off(mgr, 0, NULL, 0, NULL, NULL) == 1);
    g_bus_devs[0].force_no_dev = 1;
    usleep(40000);
    usb_pad_poll(mgr, now_ms());
    CHECK(g_detach_count == 2 && g_bad_slot_calls == 0);
    CHECK(usb_pad_get_off(mgr, 0, NULL, 0, NULL, NULL) == 0);
    usb_pad_close(mgr);

    printf("usb_pad: wired Nova uses generic disconnect with X360 LED off and standby off-state\n");
    reset_env();
    g_bus_devs[0].present = 1;
    g_bus_devs[0].addr = 2;
    g_bus_devs[0].vid = 0x3537;
    g_bus_devs[0].pid = 0x100f;
    g_bus_devs[0].is_x360_composite = 1;
    mgr = usb_pad_init(on_feed, on_attach, on_detach);
    usleep(1600000);
    usb_pad_poll(mgr, now_ms());
    CHECK(g_attach_count == 1 && strcmp(g_last_name, "Xbox 360") == 0);
    CHECK(led_count() == 1 && led_cmd_is(0, 0x01, 0x03, 0x09));
    CHECK(usb_pad_disconnect_slot(mgr, 3) == USB_DISCONNECT_GENERIC);
    CHECK(g_reset_calls == 0 && g_detach_count == 1);
    CHECK(led_count() == 2 && led_cmd_is(1, 0x01, 0x03, 0x00));
    {
        char off_lbl[32] = "";
        uint16_t off_vid = 0, off_pid = 0;
        CHECK(usb_pad_get_off(mgr, 0, off_lbl, sizeof off_lbl, &off_vid, &off_pid) == 1);
        CHECK(strcmp(off_lbl, "Xbox 360") == 0 && off_vid == 0x3537 && off_pid == 0x100f);
    }
    usb_pad_close(mgr);

    test_ps4_capture();
    test_probes();
    test_timed_hold();
    test_combined_hold();
    CHECK(chdir("/") == 0 && rmdir(dir) == 0);
    printf(g_fail ? "test_usb_pad: %d FAILED\n" : "all usb_pad checks passed\n", g_fail);
    return g_fail != 0;
}
