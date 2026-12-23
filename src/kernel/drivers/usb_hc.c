/* ============================================================================
 * usb_hc.c -- finds and starts the EHCI, UHCI and OHCI controllers
 * ============================================================================ */

#include "kernel/drivers/usb_hc.h"
#include "kernel/drivers/pci.h"
#include "kernel/drivers/usb_legacy.h"
#include "kernel/klog.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "libc/string.h"

uint64_t usb_low_pages(uint32_t pages)
{
    uint64_t phys = pmm_alloc_contiguous_in(0x1000, USB_LOW_LIMIT, pages);

    if (phys) memset((void *)mm_phys_to_hhdm(phys), 0, (size_t)pages * 4096u);
    else klog(LOG_ERROR, "usb", "No memory below 4 GiB for a USB controller");
    return phys;
}

uint32_t usb_int_slot(struct xhci_controller *hc)
{
    uint32_t load[USB_INT_SLOTS] = { 0 }, best = 0;

    for (int i = 0; i < XHCI_MAX_DEVICES; i++) {
        struct xhci_device *d = xhci_get_device_entry(i);
        if (d->owner == hc && d->hw_phys) load[d->hw_slot % USB_INT_SLOTS]++;
    }
    for (uint32_t i = 1; i < USB_INT_SLOTS; i++)
        if (load[i] < load[best]) best = i;
    return best;
}

/* Memory BAR0 for EHCI and OHCI, I/O BAR4 for UHCI. */
static int map_registers(struct xhci_controller *hc, usb_legacy_class_t kind)
{
    uint8_t b = hc->pci_bus, d = hc->pci_dev, f = hc->pci_func;
    uint32_t bar = pci_read32(b, d, f, kind == USB_LEGACY_UHCI ? PCI_BAR4 : PCI_BAR0);
    uint16_t cmd = pci_read16(b, d, f, PCI_COMMAND);

    cmd |= PCI_CMD_BUS_MASTER | PCI_CMD_INT_DISABLE | (kind == USB_LEGACY_UHCI ? PCI_CMD_IO_SPACE : PCI_CMD_MEM_SPACE);
    if (kind == USB_LEGACY_UHCI) {
        if (!(bar & 1) || (bar & 0xFFE0u) == 0) return -1;
        hc->io_base = (uint16_t)(bar & 0xFFE0u);
        hc->mmio_phys = 0;
    } else {
        uint64_t phys = bar & 0xFFFFFFF0u;
        if (bar & 1) return -1;
        if (((bar >> 1) & 3) == 2) phys |= (uint64_t)pci_read32(b, d, f, PCI_BAR1) << 32;
        if (!phys) return -1;
        hc->mmio_phys = phys;
        hc->mmio_size = 0x1000;
        hc->mmio_base = (volatile uint8_t *)vmm_map_mmio_uc(phys & ~0xFFFull, 0x2000);
        if (!hc->mmio_base) return -1;
        hc->mmio_base += phys & 0xFFF;
    }
    pci_write16(b, d, f, PCI_COMMAND, cmd);
    return 0;
}

static int start_one(uint8_t bus, uint8_t dev, uint8_t func, usb_legacy_class_t kind)
{
    struct xhci_controller *hc = usb_controller_reserve();
    int r = -1;

    if (!hc) {
        klog(LOG_WARN, "usb", "Too many USB controllers: %s ignored", usb_legacy_class_name(kind));
        return 0;
    }
    hc->pci_bus = bus; hc->pci_dev = dev; hc->pci_func = func;
    if (map_registers(hc, kind) == 0 && (hc->bounce_phys = usb_low_pages(USB_BOUNCE_SIZE / 4096u)) != 0) {
        hc->bounce = (uint8_t *)mm_phys_to_hhdm(hc->bounce_phys);
        r = kind == USB_LEGACY_EHCI ? ehci_start(hc) : kind == USB_LEGACY_UHCI ? uhci_start(hc) : ohci_start(hc);
    }
    if (r != 0) {
        /* Its memory stays reserved: a controller that did not stop may still
         * write there. */
        klog(LOG_ERROR, "usb", "%s at PCI %u:%u.%u did not start", usb_legacy_class_name(kind), (uint64_t)bus,
             (uint64_t)dev, (uint64_t)func);
        return 0;
    }
    hc->hid_intr_active = 1;
    hc->active = 1;
    usb_controller_commit();
    klog(LOG_INFO, "usb", "%s started at PCI %u:%u.%u, %u ports", hc->ops->name, (uint64_t)bus, (uint64_t)dev,
         (uint64_t)func, (uint64_t)hc->max_ports);
    return 1;
}

int usb_hosts_start(void)
{
    static const usb_legacy_class_t order[3] = { USB_LEGACY_EHCI, USB_LEGACY_OHCI, USB_LEGACY_UHCI };
    int first = xhci_controller_count(), n = 0;

    for (int k = 0; k < 3; k++) {
        uint8_t b, d, f;
        for (uint32_t i = 0; usb_legacy_at(order[k], i, &b, &d, &f); i++) n += start_one(b, d, f, order[k]);
    }
    if (!n) return 0;
    usb_delay_ms(150);                                     /* every port at once: power, then debounce */
    for (int i = 0; i < n; i++) (void)usb_scan_root(xhci_get_controller_mut(first + i), 2);
    return n;
}
