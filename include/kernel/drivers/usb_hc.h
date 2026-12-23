/* ============================================================================
 * usb_hc.h -- the older USB host controllers: EHCI (USB 2), UHCI, OHCI (USB 1)
 *
 * They live in the same table as the xHCI ones, with `ops` set. Everything
 * above (enumeration, hubs, keyboards, mice, storage) is shared; only what is
 * in struct usb_host_ops differs. All of it is polled: no interrupt is used.
 *
 * These controllers reach only the first 4 GiB of memory, so their schedules
 * and a bounce buffer are allocated there (usb_low_pages). One control or bulk
 * transfer runs at a time, under usb_lock().
 * ============================================================================ */

#pragma once

#include "kernel/drivers/usb_core.h"

#define USB_LOW_LIMIT   0xFFFFF000ull
#define USB_BOUNCE_SIZE 65536u
#define USB_INT_SLOTS   8u              /* an interrupt endpoint is asked every 8 ms */

struct usb_host_ops {
    const char *name;
    /* A root port as xHCI would show it: XHCI_PORTSC_CCS and _CSC. */
    uint32_t (*port)(struct xhci_controller *hc, uint32_t port);
    void     (*port_ack)(struct xhci_controller *hc, uint32_t port);
    uint8_t  (*port_reset)(struct xhci_controller *hc, uint32_t port);     /* USB_SPEED_*, 0: none */
    /* Completion codes are those of xHCI; 0xFF is a timeout. */
    uint8_t  (*control)(struct xhci_controller *hc, struct xhci_device *dev, const uint8_t setup[8], void *data,
                        uint32_t len, int dir_in);
    uint8_t  (*bulk)(struct xhci_controller *hc, struct xhci_device *dev, void *buf, uint32_t len, int dir_in,
                     uint32_t *moved);
    /* Interrupt-IN: arm asks for one report (the first call, from a thread,
     * sets the endpoint up); poll returns 0 while there is none. arm and poll
     * run from the tick. */
    int      (*int_arm)(struct xhci_controller *hc, struct xhci_device *dev);
    uint8_t  (*int_poll)(struct xhci_controller *hc, struct xhci_device *dev, uint32_t *actual);
    void     (*int_stop)(struct xhci_controller *hc, struct xhci_device *dev);
};

int ehci_start(struct xhci_controller *hc);
int uhci_start(struct xhci_controller *hc);
int ohci_start(struct xhci_controller *hc);

/* Start every controller of these kinds, the USB 2 ones first (they hand slow
 * devices to their USB 1 companions). Returns how many run. */
int usb_hosts_start(void);

/* Zeroed pages below 4 GiB; 0 when there are none. */
uint64_t usb_low_pages(uint32_t pages);
/* The slot, out of USB_INT_SLOTS, with the fewest interrupt endpoints. */
uint32_t usb_int_slot(struct xhci_controller *hc);

/* A new entry of the controller table, not yet counted; NULL when it is full. */
struct xhci_controller *usb_controller_reserve(void);
void usb_controller_commit(void);
