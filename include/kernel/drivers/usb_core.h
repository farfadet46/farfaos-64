/* ============================================================================
 * usb_core.h -- where USB devices are attached: root ports and hubs
 *
 * xhci_dev.c turns a freshly reset port into a device (usb_device_add) and
 * takes one away (usb_device_remove). usb_hub.c decides when: at boot, then
 * from the "usb" thread, which watches the root ports and every hub.
 *
 * One lock covers the command ring, the shared event ring and every control
 * and bulk transfer: usb_lock(). Disk I/O and the thread take it; the boot
 * path runs before there is anyone to exclude. Keyboard and mouse reports use
 * their own event ring and need no lock.
 * ============================================================================ */

#pragma once

#include "kernel/drivers/xhci.h"
#include "kernel/drivers/xhci_dev.h"

#define USB_MAX_HUB_DEPTH 5u            /* tiers a route string can name */
#define USB_HUB_PORTS_MAX 15u           /* ports a route string can name */

/* A port with a device on it, already reset. */
struct usb_where {
    uint8_t  root_port;                 /* 1-based */
    uint8_t  speed;                     /* USB_SPEED_* */
    uint8_t  depth;                     /* hubs between the root port and it */
    uint8_t  hub_port;                  /* port of `hub`, 0 on a root port */
    uint32_t route;                     /* xHCI route string */
    uint8_t  tt_slot, tt_port;          /* the high-speed hub that translates */
    struct xhci_device *hub;            /* NULL on a root port */
};

/* Pure: the place of a device of speed `speed` on port `port` of `hub`.
 * 0, or -1 when the tier or the port cannot be expressed. */
int usb_where_below(const struct xhci_device *hub, uint8_t port, uint8_t speed, struct usb_where *w);

struct xhci_device *usb_device_add(struct xhci_controller *hc, const struct usb_where *w);
void usb_device_remove(struct xhci_device *dev);      /* and everything behind it */
/* Tell the controller that a device is a hub. */
int  usb_hub_configure_slot(struct xhci_controller *hc, struct xhci_device *dev);
/* A hub just enumerated: power its ports, attach what is there. */
int  usb_hub_start(struct xhci_controller *hc, struct xhci_device *dev);

void usb_lock(void);
void usb_unlock(void);
void usb_delay_ms(uint32_t ms);         /* sleeps when it can */
uint64_t usb_now_us(void);              /* 0 when there is no clock yet */
void usb_wait_step(void);               /* one step of a polling loop */

/* Attach what is on the root ports. Returns the number of devices added.
 * at_boot: 1 waits for the ports to settle, 2 when they already have, 0 from
 * the thread. */
int  usb_scan_root(struct xhci_controller *hc, int at_boot);
/* The PC started from USB storage that is not there yet: wait for it. */
void usb_wait_boot_disk(void);
void usb_start_thread(void);
/* Register the disks that came, mount their volumes, drop those that left
 * (src/kernel/main/blkdev_adapters.c). From the thread, without the lock. */
void usb_disks_follow(void);
/* Whether a drive letter is on a USB stick that may be ejected. */
int  usb_can_eject(char letter);
/* Ask the thread to write everything out and let the stick go. */
void usb_eject(char letter);
/* 0 while it works; 1: it may be pulled out; -1: something could not be
 * written, and it stays. */
int  usb_eject_result(void);
