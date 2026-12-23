/* ============================================================================
 * usb_legacy.h -- finds the EHCI, UHCI and OHCI controllers on PCI
 *
 * Classification and places only; usb_hc.c starts them.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

typedef enum {
    USB_LEGACY_NONE = 0,  /* not a USB host controller, or it is xHCI */
    USB_LEGACY_UHCI = 1,  /* PCI prog-if 0x00 -- USB 1.1 (Intel/VIA UHCI) */
    USB_LEGACY_OHCI = 2,  /* PCI prog-if 0x10 -- USB 1.1 (OHCI) */
    USB_LEGACY_EHCI = 3   /* PCI prog-if 0x20 -- USB 2.0 (EHCI) */
} usb_legacy_class_t;

/* PCI prog-if values for the USB controller subclass (class 0x0C, subclass 0x03). */
#define USB_PROGIF_UHCI  0x00u
#define USB_PROGIF_OHCI  0x10u
#define USB_PROGIF_EHCI  0x20u
#define USB_PROGIF_XHCI  0x30u

/* Classify a PCI (class, subclass, prog-if) triple into a legacy USB controller
 * class. Returns USB_LEGACY_NONE for non-USB devices and for xHCI. Pure;
 * exposed for unit tests. */
usb_legacy_class_t usb_legacy_classify(uint8_t cls, uint8_t sub, uint8_t prog_if);

/* Human-readable class name ("UHCI"/"OHCI"/"EHCI"/"none"). Pure. */
const char *usb_legacy_class_name(usb_legacy_class_t c);

/* Scan the PCI bus for legacy USB controllers and record per-class counts. Call
 * once after pci_scan(). Idempotent (a second call is a no-op). */
void usb_legacy_scan(void);

/* Number of detected controllers of a given class (valid after usb_legacy_scan). */
uint32_t usb_legacy_count(usb_legacy_class_t c);

/* Where the n-th (from 0) controller of a class is. 0 when there is none. */
int usb_legacy_at(usb_legacy_class_t c, uint32_t n, uint8_t *bus, uint8_t *dev, uint8_t *func);
