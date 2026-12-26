# USB Stack

## What is it?

The USB stack is what lets the system use anything plugged into a USB port. FarfaOS 64 has an xHCI (USB 3) host driver that boots from USB sticks and drives keyboards, mice, tablets, hubs and storage, plugged in at any time. This roadmap turns that into a general stack: a USB core layer independent of the host controller, full HID, isochronous transfers, and class drivers for Ethernet, serial and Bluetooth. None of its thirteen sections is complete.

## How does it work?

**Host controllers.** `xhci_init()` in [`xhci.c`](../../src/kernel/drivers/xhci.c) takes the xHCI (USB 3) controllers from the firmware and brings them up, logging `Found xHCI at PCI ...`. `usb_hosts_start()` in [`usb_hc.c`](../../src/kernel/drivers/usb_hc.c) then does the same for the older kinds: [EHCI](../../src/kernel/drivers/ehci.c) (USB 2), [OHCI](../../src/kernel/drivers/ohci.c) and [UHCI](../../src/kernel/drivers/uhci.c) (USB 1), logging `EHCI started at PCI ...`. All share one table of `XHCI_MAX_CONTROLLERS` (16) entries; an older one has `ops` set ([`usb_hc.h`](../../include/kernel/drivers/usb_hc.h)), eight functions for ports, control, bulk and interrupt transfers. An EHCI hands a slow device on a root port to its USB 1 companion, and reaches one behind a high-speed hub through the hub's translator. These controllers address 4 GiB, so data passes through a bounce buffer there.

**Devices.** [`xhci_dev.c`](../../src/kernel/drivers/xhci_dev.c) turns a device on a freshly reset port into an entry of a table of `XHCI_MAX_DEVICES` (64): `usb_device_add()` reads the first 8 bytes of its descriptor, tells the controller the real packet size of its control endpoint, then configures it. A refused request (STALL) is cleared, since many keyboards and mice refuse one. A device with several HID interfaces, like a wireless receiver, gets an entry per interface.

**Ports and hubs.** [`usb_hub.c`](../../src/kernel/drivers/usb_hub.c) runs the `usb` thread, which reads the root ports and asks every hub for its ports four times a second. A connection is debounced, reset and tried three times; a disconnection removes the device and everything behind it. USB 2 and USB 3 hubs work up to five tiers deep. No interrupt is used. `usb_lock()` keeps the thread and disk transfers apart.

**Keyboards and pointers.** A keyboard uses the boot protocol; held keys repeat, the keypad types digits and the Caps Lock lamp follows. A mouse, tablet or touch screen describes its own reports, which [`usb_hid_report.c`](../../src/kernel/drivers/usb_hid_report.c) reads (wheel, 16-bit movements, absolute positions); a mouse whose description cannot be read falls back to the boot protocol. Reports are collected on the system tick; an endpoint that fails is restarted by the thread. [USB HID Boot Protocol](../boot/usb-hid-boot-protocol.md) has the details.

**Mass storage.** [`usb_msc.c`](../../src/kernel/drivers/usb_msc.c) speaks Bulk-Only Transport with reset and retry. A stick registers as a `usbN` block device and its FAT32 or NTFS volumes get drive letters when it is plugged in, and lose them when it is pulled out (`usb_disks_follow()`). "Éjecter" in the explorer closes its volumes and lets it go (`usb_eject()`). It addresses one logical unit. exFAT is not supported.

```mermaid
flowchart LR
    P[PCI scan] --> X[xhci_init, up to 4 controllers]
    X --> E[usb thread: root ports and hubs, 64 devices]
    E --> K[Keyboard: tick poll]
    E --> M[Mouse, tablet: tick poll]
    E --> S[Mass storage: BOT]
    K --> KB[Keyboard layer]
    M --> MS[Mouse state]
    S --> B[blkdev usbN]
```

## What are its interfaces?

| Interface | Purpose |
| --- | --- |
| `xhci_init()`, `xhci_controller_count()`, `xhci_get_controller()` | Controller discovery ([`xhci.h`](../../include/kernel/drivers/xhci.h)) |
| `usb_device_add()`, `usb_device_remove()`, `usb_scan_root()`, `usb_lock()` | Attach, remove, exclude ([`usb_core.h`](../../include/kernel/drivers/usb_core.h)) |
| `xhci_get_device()` | Device table ([`xhci_dev.h`](../../include/kernel/drivers/xhci_dev.h)) |
| `xhci_send_control()`, `xhci_bulk_transfer()`, `xhci_recover_endpoint()` | Control and bulk transfers with recovery |
| `usb_msc_init()`, `usb_msc_read_sectors()`, `usb_msc_write_sectors()` | Mass storage ([`usb_msc.h`](../../include/kernel/drivers/usb_msc.h)) |

## How do I use it?

Plug a USB stick, keyboard, mouse or hub in, at any time. The HID and USB boot tests run in the `storage` category, covering the report decoders and input merging ([`test_usb_hid.c`](../../src/kernel/test/test_usb_hid.c)) and the boot disk report:

```bash
bash scripts/test.sh SUITE=storage
```

The boot log's `[INPUT] Sources:` line shows which of PS/2, USB keyboard, USB mouse and VirtIO input were found.

## What has been tested?

QEMU only: its xHCI and NEC controllers, two controllers at once, EHCI alone and with UHCI or OHCI companions, UHCI and OHCI alone, USB 1.1 hubs two deep, a keyboard, a mouse, a tablet and sticks, plugged and unplugged. USB 3 hubs, high-speed hubs (and so slow devices behind an EHCI's internal hub, the usual case on PCs of 2010 to 2012) and multi-interface receivers follow the specifications but have never met a real device.

## What is not implemented yet?

- **A USB core layer** independent of the host controller, with suspend and resume (USB Core Abstraction Layer).
- **String descriptors** for product and vendor names (USB String Descriptor Retrieval).
- **Isochronous endpoints** for audio and video (Isochronous Endpoint Support).
- **HID beyond keyboards and pointers** (game pads, media keys, precision touchpads) (USB HID Class Driver).
- **PS/2 yielding to USB input** (PS/2 ↔ USB Input Fallback).
- **Multi-LUN mass storage** (USB MSC BOT Completion).
- **Class drivers** for Ethernet (USB CDC-ECM Ethernet), serial (USB CDC-ACM Serial) and Bluetooth (Bluetooth HCI via USB).

## How does it compare with Windows 11 and Linux?

Windows 11 layers `USBXHCI.sys`, the USB hub driver and class drivers such as `USBSTOR.sys`, `BTHUSB.sys` and `usbser.sys` over a common USB driver interface. Linux does the same around `struct usb_hcd` and URBs, with `xhci_hcd`, `ehci_hcd`, `usbhid`, `usb-storage`, `btusb`, `cdc_ether` and `cdc_acm`. FarfaOS 64 has a working xHCI driver with boot input and storage, but no core layer, hubs or class drivers.

## See also

- USB stack roadmap
- [xHCI and USB Boot](../boot/xhci-usb-boot.md)
- [USB HID Boot Protocol](../boot/usb-hid-boot-protocol.md)
- [USB Boot Hardening](../boot/usb-boot-hardening.md)
- [Input System](input-system.md)
- [Storage Controllers and Removable Media](storage-controllers.md)
