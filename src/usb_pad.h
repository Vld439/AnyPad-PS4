#ifndef ANYPAD_USB_PAD_H
#define ANYPAD_USB_PAD_H

#include "pad.h"

#include <stddef.h>
#include <stdint.h>

typedef struct usb_pad_mgr_s usb_pad_mgr_t;
typedef void (*usb_pad_feed_fn)(int slot, const pad_state *st);
/* Reserves a virtual pad slot for a USB controller that just spoke (trying
 * `preferred_slot` first, then any free slot). Returns 0..MAX_PADS-1, or -1
 * if every slot is currently in use. */
typedef int (*usb_pad_attach_fn)(int preferred_slot, const char *name);
typedef void (*usb_pad_detach_fn)(int slot);

usb_pad_mgr_t *usb_pad_init(usb_pad_feed_fn on_feed,
                             usb_pad_attach_fn on_attach,
                             usb_pad_detach_fn on_detach);
/* Post-Rest-Mode variant: enables a single bounded USB port reset if an idle
 * GameSir receiver (3537:2106) stays stuck after wake. */
usb_pad_mgr_t *usb_pad_init_wake(usb_pad_feed_fn on_feed,
                                  usb_pad_attach_fn on_attach,
                                  usb_pad_detach_fn on_detach);
void usb_pad_poll(usb_pad_mgr_t *mgr, long now);

/* What the console asks of the pad in `slot` (rumble, light bar): sent through
 * the pad's own output report. 1 if a pad took it. */
int usb_pad_output(usb_pad_mgr_t *mgr, int slot, const pad_output *out);

/* Disconnects the USB controller currently driving `slot` (detaches its
 * virtual pad, zeroes rumble, keeps USB handle/ukbd guard active until the
 * user taps PS/Home to reconnect or physically power-cycles/replugs).
 * Nonzero means virtual disconnect. NOVA_SLEEP also confirms the one-minute
 * timer readback. Physical shutdown is asynchronous. */
typedef enum {
    USB_DISCONNECT_NONE,
    USB_DISCONNECT_GENERIC,
    USB_DISCONNECT_NOVA,
    USB_DISCONNECT_NOVA_SLEEP
} usb_disconnect_result;
usb_disconnect_result usb_pad_disconnect_slot(usb_pad_mgr_t *mgr, int slot);

/* Enumerates USB controllers currently soft-disconnected while their USB/RF
 * handle is still open (idx = 0, 1, ...). Returns 1 if found, 0 otherwise. */
int usb_pad_get_off(const usb_pad_mgr_t *mgr, int idx, char *label, size_t max,
                    uint16_t *vid, uint16_t *pid);

void usb_pad_close(usb_pad_mgr_t *mgr);

#endif
