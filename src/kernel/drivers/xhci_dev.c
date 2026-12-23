/* ============================================================================
 * xhci_dev.c -- USB device enumeration for xHCI
 *
 * Turns a device on a freshly reset port into an entry of devices[] (usb_hub.c
 * watches the ports and resets them):
 *   3. Enable Slot -- Command TRB type 9
 *   4. Build Input Context -- Slot Context + EP0 Context
 *   5. Address Device -- Command TRB type 11
 *   6. GET_DESCRIPTOR (Device) -- 18-byte device descriptor
 *   7. GET_DESCRIPTOR (Configuration) -- two-stage: 9B header + full
 *   8. SET_CONFIGURATION
 *   9. Configure Endpoint -- Command TRB type 12
 *
 * Reference: xHCI spec 1.2 §4.3, USB 2.0 spec §9.1 (Device Enumeration)
 * ============================================================================ */

#include "kernel/drivers/xhci_dev.h"
#include "kernel/drivers/xhci.h"
#include "kernel/drivers/xhci_ring.h"
#include "kernel/drivers/usb_core.h"
#include "kernel/drivers/usb_hc.h"
#include "kernel/drivers/framebuffer.h"
#include "libc/string.h"
#include "kernel/drivers/usb_msc.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "kernel/mm/kimage.h"   /* mm_virt_to_dma */
#include "kernel/klog.h"
#include "kernel/timer.h"
#include "kernel/drivers/keyboard.h"
#include "kernel/drivers/mouse.h"
#include "kernel/sched/spinlock.h"

/* ---- Static state -------------------------------------------------------- */

static struct xhci_device devices[XHCI_MAX_DEVICES];

/* HID report polling -- defined later but armed from xhci_enumerate_device
 * (after the device is published active, so the poller never races a still-
 * inactive device). */
static int  xhci_hid_queue_report(struct xhci_controller *hc,
                                  struct xhci_device *dev);
static int  xhci_hid_start_polling(void);

/* Debug: tracks how far USB enumeration got (readable from diagnostic splash)
 * 0=no device, 1=CCS detected, 2=port reset, 3=slot enabled, 4=addressed,
 * 5=descriptor, 6=configured, 7=MSC identified, 8=MSC init done */
static int g_usb_enum_stage = 0;
static int g_usb_ccs_count = 0;

int xhci_get_enum_stage(void) { return g_usb_enum_stage; }
int xhci_get_ccs_count(void)  { return g_usb_ccs_count; }

/* ---- MMIO / memory helpers ----------------------------------------------- */

static inline void dev_write32(volatile uint8_t *base, uint32_t offset,
                               uint32_t value)
{
    *(volatile uint32_t *)(base + offset) = value;
}

static void dev_zero(void *dst, uint64_t bytes)
{
    uint8_t *p = (uint8_t *)dst;
    uint64_t i;
    for (i = 0; i < bytes; i++)
        p[i] = 0;
}

static void dev_copy(void *dst, const void *src, uint64_t bytes)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    uint64_t i;
    for (i = 0; i < bytes; i++)
        d[i] = s[i];
}

/* Forward declaration: context entry size (32 or 64 bytes per CSZ); used by the
 * endpoint-state reader before its definition further down. */
static uint32_t ctx_size(struct xhci_controller *hc);

/* Forward declaration: abort a timed-out endpoint (Stop Endpoint + Set TR
 * Dequeue) -- used by xhci_bulk_transfer_cc's timeout path before its
 * definition alongside the other recovery helpers. */
static int xhci_abort_endpoint(struct xhci_controller *hc, struct xhci_device *dev,
                               uint32_t dci, struct xhci_ring *ring);
static uint8_t xhci_ep_state(struct xhci_controller *hc, struct xhci_device *dev, uint32_t dci);
static int xhci_reset_endpoint(struct xhci_controller *hc, uint8_t slot_id, uint32_t dci);
static int xhci_set_tr_dequeue(struct xhci_controller *hc, uint8_t slot_id, uint32_t dci,
                               struct xhci_ring *ring);
static int hid_dma_ready(struct xhci_controller *hc, struct xhci_device *dev);
static void hid_other_functions(struct xhci_controller *hc, struct xhci_device *dev);

/* Simple microsecond-granularity busy wait */
static void dev_delay_us(uint32_t us)
{
    uint32_t i;
    uint64_t start = usb_now_us();
    if (start) {
        while (usb_now_us() - start < us) __asm__ volatile("pause");
        return;
    }
    for (i = 0; i < us; i++)
        __asm__ volatile("outb %%al, $0x80" ::: "memory");
}

/* A bound for a polling loop: real time when there is a clock, else a count
 * of 10 us steps. */
struct deadline { uint64_t end; uint32_t steps; };

static struct deadline deadline_in(uint32_t ms)
{
    uint64_t now = usb_now_us();
    struct deadline d = { now ? now + (uint64_t)ms * 1000u : 0, ms * 100u };
    return d;
}

static int deadline_passed(struct deadline *d)
{
    if (d->end) return usb_now_us() >= d->end;
    if (d->steps == 0) return 1;
    d->steps--;
    return 0;
}

/* ---- Ring doorbell helpers ----------------------------------------------- */

static void dev_ring_doorbell(struct xhci_controller *hc, uint32_t slot_id,
                              uint32_t target)
{
    /* Doorbell array: hc->db_base + slot_id*4.
     * Slot 0 = Host Controller Command.  Slots 1..MaxSlots = device doorbells.
     * Target: 0 = reserved, 1 = EP0, 2 = EP1-OUT, 3 = EP1-IN, etc. */
    dev_write32(hc->db_base, slot_id * 4, target);
}

/* ---- Command helpers ----------------------------------------------------- */

/* Wait for a Command Completion Event (TRB type 33).
 * Returns completion code.  Sets *out_slot_id if non-NULL. */
static uint8_t xhci_wait_command(struct xhci_controller *hc,
                                 uint8_t *out_slot_id)
{
    struct xhci_trb evt;
    /* Address Device waits for the device itself: xHCI 4.6.5 lets it be slow. */
    struct deadline d = deadline_in(2000);

    do {
        while (xhci_event_poll(hc, &evt)) {
            uint32_t trb_type = (evt.control & XHCI_TRB_TYPE_MASK) >> XHCI_TRB_TYPE_SHIFT;
            if (trb_type == XHCI_TRB_CMD_COMPLETE) {
                if (out_slot_id)
                    *out_slot_id = (evt.control >> XHCI_TRB_SLOT_SHIFT) & 0xFF;
                return (evt.status >> XHCI_TRB_CC_SHIFT) & 0xFF;
            }
            /* Port status changes are read from the ports themselves. */
        }
        usb_wait_step();
    } while (!deadline_passed(&d));

    klog(LOG_ERROR, "usb", "Command timed out waiting for completion");
    return 0xFF; /* Timeout sentinel */
}

/* Wait for a Transfer Event (TRB type 32) of `slot`, bounded by `timeout_ms`
 * (xHCI has no hardware transfer timeout). Returns the completion code, or
 * 0xFF on timeout. Sets *out_bytes if non-NULL (the residual: bytes NOT
 * transferred, status bits 23:0). */
static uint8_t xhci_wait_transfer(struct xhci_controller *hc, uint8_t slot,
                                  uint32_t *out_bytes, uint32_t timeout_ms)
{
    struct xhci_trb evt;
    struct deadline d = deadline_in(timeout_ms);

    do {
        while (xhci_event_poll(hc, &evt)) {
            uint32_t trb_type = (evt.control & XHCI_TRB_TYPE_MASK) >> XHCI_TRB_TYPE_SHIFT;
            if (trb_type == XHCI_TRB_TRANSFER_EVT &&
                ((evt.control >> XHCI_TRB_SLOT_SHIFT) & 0xFF) == slot) {
                if (out_bytes)
                    *out_bytes = evt.status & 0xFFFFFF; /* bits 23:0 */
                return (evt.status >> XHCI_TRB_CC_SHIFT) & 0xFF;
            }
        }
        usb_wait_step();
    } while (!deadline_passed(&d));

    klog(LOG_WARN, "usb", "Transfer timed out waiting for completion");
    return 0xFF;
}

/* ---- EP0 Transfer Ring management ---------------------------------------- */

/* Initialize a Transfer Ring for EP0.
 * Returns 0 on success, -1 on failure. */
static int ep0_ring_init(struct xhci_ring *ring)
{
    uintptr_t phys;
    struct xhci_trb *link;
    uint32_t ring_bytes = XHCI_RING_SIZE * sizeof(struct xhci_trb);

    phys = pmm_alloc_contiguous(1);
    if (phys == 0) {
        klog(LOG_ERROR, "usb", "Failed to allocate EP0 Transfer Ring");
        return -1;
    }

    ring->trbs    = (struct xhci_trb *)mm_phys_to_hhdm(phys);
    ring->phys    = phys;
    ring->size    = XHCI_RING_SIZE;
    ring->enqueue = 0;
    ring->dequeue = 0;
    ring->cycle   = 1;

    dev_zero(ring->trbs, ring_bytes);

    /* Link TRB at last slot -- wraps back to start, toggles cycle */
    link = &ring->trbs[XHCI_RING_SIZE - 1];
    link->parameter = ring->phys;
    link->status    = 0;
    link->control   = (XHCI_TRB_LINK << XHCI_TRB_TYPE_SHIFT)
                    | XHCI_TRB_TOGGLE_CYCLE
                    | XHCI_TRB_CYCLE;

    return 0;
}

/* Free a Transfer Ring allocated by ep0_ring_init (single contiguous page). */
static void ep0_ring_free(struct xhci_ring *ring)
{
    if (ring->phys) {
        pmm_free_frame(ring->phys);
        ring->phys = 0;
        ring->trbs = 0;
    }
}

/* Enqueue a TRB on a Transfer Ring (no doorbell -- caller must ring it). */
static int ep0_ring_enqueue(struct xhci_ring *ring, struct xhci_trb *trb)
{
    struct xhci_trb *dest;
    uint32_t next;

    if (ring->enqueue >= ring->size - 1) {
        klog(LOG_ERROR, "usb", "EP0 Transfer Ring overflow");
        return -1;
    }

    dest = &ring->trbs[ring->enqueue];
    dest->parameter = trb->parameter;
    dest->status    = trb->status;
    dest->control   = (trb->control & ~XHCI_TRB_CYCLE)
                    | (ring->cycle ? XHCI_TRB_CYCLE : 0);

    next = ring->enqueue + 1;
    if (next >= ring->size - 1) {
        /* Reached Link TRB -- update its cycle bit and wrap */
        struct xhci_trb *link = &ring->trbs[ring->size - 1];
        link->control = (link->control & ~XHCI_TRB_CYCLE)
                      | (ring->cycle ? XHCI_TRB_CYCLE : 0);
        ring->cycle ^= 1;
        next = 0;
    }
    ring->enqueue = next;

    /* Memory barrier -- ensure TRB is visible before doorbell */
    __asm__ volatile("mfence" ::: "memory");

    return 0;
}

/* ---- Control transfer ---------------------------------------------------- */

/* Perform a control transfer on EP0 of the given slot.
 * setup[8] contains the 8-byte USB Setup Packet.
 * data/data_len: optional data phase buffer (NULL/0 for no-data transfers).
 * dir_in: 1 for device-to-host (IN), 0 for host-to-device (OUT).
 *
 * Returns 0 on success, -1 on failure. */
static int xhci_control_transfer(struct xhci_controller *hc,
                                 struct xhci_device *dev,
                                 const uint8_t setup[8],
                                 void *data, uint32_t data_len,
                                 int dir_in)
{
    if (hc->ops) {
        uint8_t r = hc->ops->control(hc, dev, setup, data, data ? data_len : 0, dir_in);
        if (r == XHCI_TRB_CC_SUCCESS) return 0;
        klog(LOG_DEBUG, "usb", "Control transfer failed (address %u, request %02x %02x, cc=%u)",
             (uint64_t)dev->slot_id, (uint64_t)setup[0], (uint64_t)setup[1], (uint64_t)r);
        return -1;
    }

    struct xhci_trb trb;
    struct xhci_ring *ring = &dev->ep0_ring;
    uint8_t cc;
    int has_data = (data != NULL && data_len > 0);
    uint64_t data_bus = has_data ? mm_virt_to_dma_span_dir(data, data_len, dir_in) : 0;

    /* Refused before any TRB is queued, so a bad buffer leaves the ring clean. */
    if (has_data && data_bus == MM_DMA_INVALID) {
        klog(LOG_ERROR, "xhci", "control transfer: buffer %p has no bus address", data);
        return -1;
    }

    /* ---- Setup Stage TRB (type 2) ---- */
    /* Parameter = 8-byte setup packet (Immediate Data) */
    dev_copy(&trb.parameter, setup, 8);
    trb.status  = 8;  /* TRB Transfer Length = 8 */
    trb.control = (XHCI_TRB_SETUP_STAGE << XHCI_TRB_TYPE_SHIFT)
                | XHCI_TRB_IDT;  /* Immediate Data -- setup bytes inline */
    if (has_data)
        trb.control |= (dir_in ? XHCI_TRB_TRT_IN : XHCI_TRB_TRT_OUT);
    else
        trb.control |= XHCI_TRB_TRT_NO_DATA;

    if (ep0_ring_enqueue(ring, &trb) != 0)
        return -1;

    /* ---- Data Stage TRB (type 3) -- optional ---- */
    if (has_data) {
        trb.parameter = data_bus;  /* DMA buffer address */
        trb.status    = data_len;
        trb.control   = (XHCI_TRB_DATA_STAGE << XHCI_TRB_TYPE_SHIFT);
        if (dir_in)
            trb.control |= XHCI_TRB_DIR_IN;
        /* No IOC on data stage -- wait for status stage */
        if (ep0_ring_enqueue(ring, &trb) != 0)
            return -1;
    }

    /* ---- Status Stage TRB (type 4) ---- */
    trb.parameter = 0;
    trb.status    = 0;
    trb.control   = (XHCI_TRB_STATUS_STAGE << XHCI_TRB_TYPE_SHIFT)
                  | XHCI_TRB_IOC;   /* Interrupt on completion */
    /* Opposite to the data stage, and IN when there is none (USB 2.0 8.5.3) */
    if (!has_data || !dir_in)
        trb.control |= XHCI_TRB_DIR_IN;

    if (ep0_ring_enqueue(ring, &trb) != 0)
        return -1;

    /* Ring doorbell: Doorbell[slot_id] = 1 (DCI for EP0) */
    dev_ring_doorbell(hc, dev->slot_id, 1);

    cc = xhci_wait_transfer(hc, dev->slot_id, NULL, 1000);
    if (cc != XHCI_TRB_CC_SUCCESS && cc != XHCI_TRB_CC_SHORT_PKT) {
        klog(LOG_DEBUG, "usb",
             "Control transfer failed (slot %u, request %02x %02x, cc=%u)",
             (uint64_t)dev->slot_id, (uint64_t)setup[0], (uint64_t)setup[1], (uint64_t)cc);
        /* A refused request (STALL) halts the control pipe on the host side:
         * without this every later request would fail too. */
        if (cc == 0xFF)
            (void)xhci_abort_endpoint(hc, dev, 1, ring);
        else if (xhci_ep_state(hc, dev, 1) == XHCI_EP_STATE_HALTED &&
                 xhci_reset_endpoint(hc, dev->slot_id, 1) == 0)
            (void)xhci_set_tr_dequeue(hc, dev->slot_id, 1, ring);
        return -1;
    }

    return 0;
}

/* ---- Bulk transfer ------------------------------------------------------- */

/* Perform a bulk transfer on a non-EP0 endpoint, returning the raw xHCI
 * Transfer Event completion code (XHCI_TRB_CC_*) so the BOT transport layer can
 * tell a recoverable endpoint halt apart from success. dir_in: 1 = bulk IN,
 * 0 = bulk OUT. Returns XHCI_TRB_CC_SUCCESS on full success, the failing CC on
 * a transport error, or 0xFF on a wait timeout. Performs NO recovery. */
uint8_t xhci_bulk_transfer_cc(struct xhci_controller *hc,
                              struct xhci_device *dev,
                              struct xhci_ring *ring,
                              void *buf, uint32_t len, int dir_in,
                              uint32_t *xfer_out)
{
    /* xHCI 4.11.7.1: a Normal TRB data buffer must fit in 64 KiB AND must not
     * cross a 64 KiB physical-address boundary. The caller's buffer has no
     * alignment guarantee, so split the request into per-TRB fragments bounded
     * by the next 64 KiB boundary, transferring and waiting on each in turn.
     * A bulk endpoint streams the bytes contiguously regardless of how many
     * TRBs carry them, so this is transparent to the BOT data phase and avoids
     * chained-TD Link-TRB handling. */
    if (hc->ops) {
        uint32_t moved = 0;
        uint8_t r = hc->ops->bulk(hc, dev, buf, len, dir_in, &moved);
        if (xfer_out) *xfer_out = moved;
        if (r != XHCI_TRB_CC_SUCCESS && r != XHCI_TRB_CC_SHORT_PKT)
            klog(LOG_WARN, "usb", "Bulk %s failed (address %u, cc=%u)", dir_in ? "IN" : "OUT",
                 (uint64_t)dev->slot_id, (uint64_t)r);
        return r;
    }

    const uint32_t BOUNDARY = 0x10000u;   /* 64 KiB */
    uint64_t bus = len ? mm_virt_to_dma_span_dir(buf, len, dir_in) : 0;
    uintptr_t bus_addr = (uintptr_t)bus;      /* bus address: the 64 KiB rule is physical */
    uint32_t remaining = len;
    uint32_t transferred = 0;             /* host-observed bytes moved so far */
    uint32_t dci;

    if (xfer_out)
        *xfer_out = 0;
    if (bus == MM_DMA_INVALID) {
        klog(LOG_ERROR, "xhci", "bulk transfer: buffer %p has no bus address", buf);
        return -1;
    }

    if (dir_in)
        dci = XHCI_DCI(dev->bulk_in_ep, 1);
    else
        dci = XHCI_DCI(dev->bulk_out_ep, 0);

    do {
        struct xhci_trb trb;
        uint8_t cc;
        uint32_t residual = 0;
        uint32_t to_boundary = BOUNDARY - (uint32_t)(bus_addr & (BOUNDARY - 1));
        uint32_t frag = remaining < to_boundary ? remaining : to_boundary;

        trb.parameter = (uint64_t)bus_addr;
        trb.status    = frag;        /* 0 only when len==0: a valid zero-length TRB */
        trb.control   = (XHCI_TRB_NORMAL << XHCI_TRB_TYPE_SHIFT) | XHCI_TRB_IOC;

        if (ep0_ring_enqueue(ring, &trb) != 0)
            return 0xFF;             /* ring full -- treat as a transport failure */

        dev_write32(hc->db_base, dev->slot_id * 4, dci);

        cc = xhci_wait_transfer(hc, dev->slot_id, &residual, USB_BULK_TIMEOUT_MS);
        if (cc == 0xFF) {
            /* No transfer event within the budget: the endpoint is Running but
             * stuck on a never-completing TRB (device gone / wedged). Abort it
             * (Stop Endpoint + Set TR Dequeue) so the ring is re-armed, then
             * report the timeout so the BOT layer can BOT-reset and retry. */
            klog(LOG_ERROR, "usb", "Bulk %s timeout (slot %u, EP dci %u, %u ms)",
                 dir_in ? "IN" : "OUT", (uint64_t)dev->slot_id, (uint64_t)dci,
                 (uint64_t)USB_BULK_TIMEOUT_MS);
            /* If the abort fails, Stop Endpoint or Set TR Dequeue did not
             * re-arm the ring: the stale TRB is still owned by the endpoint, so
             * a later retry could enqueue behind it and a late completion could
             * be misattributed. Log it loudly -- a forced slot-level reset
             * fallback for this case is owned by the recovery-hardening work. */
            if (xhci_abort_endpoint(hc, dev, dci, ring) != 0)
                klog(LOG_ERROR, "usb",
                     "Bulk timeout abort FAILED (slot %u dci %u) -- endpoint tainted",
                     (uint64_t)dev->slot_id, (uint64_t)dci);
            return 0xFF;
        }
        if (cc != XHCI_TRB_CC_SUCCESS && cc != XHCI_TRB_CC_SHORT_PKT) {
            klog(LOG_ERROR, "usb", "Bulk %s failed (slot %u, cc=%u)",
                 dir_in ? "IN" : "OUT", (uint64_t)dev->slot_id, (uint64_t)cc);
            return cc;               /* report the failing CC for recovery */
        }

        /* Host-observed bytes for this fragment = requested - residual. */
        transferred += (residual <= frag) ? (frag - residual) : 0;
        if (xfer_out)
            *xfer_out = transferred;

        /* A SHORT_PKT terminates the transfer: the device sent less than asked
         * and has moved on (to the CSW). Issuing another IN TD would DMA the
         * CSW bytes into this buffer and desync the pipe, so STOP here and let
         * the caller compare transferred vs requested. */
        if (cc == XHCI_TRB_CC_SHORT_PKT)
            return XHCI_TRB_CC_SHORT_PKT;

        bus_addr      += frag;
        remaining -= frag;
    } while (remaining > 0);

    return XHCI_TRB_CC_SUCCESS;
}

/* 0/-1 wrapper preserving the public bulk-transfer contract for enumeration
 * callers that do not need completion-code detail. */
int xhci_bulk_transfer(struct xhci_controller *hc,
                       struct xhci_device *dev,
                       struct xhci_ring *ring,
                       void *buf, uint32_t len, int dir_in)
{
    uint8_t cc = xhci_bulk_transfer_cc(hc, dev, ring, buf, len, dir_in, NULL);
    return (cc == XHCI_TRB_CC_SUCCESS || cc == XHCI_TRB_CC_SHORT_PKT) ? 0 : -1;
}

/* ---- Transport error recovery (stall/halt) ------------------------------- */

/* Non-recovery control (EP0) transfer wrapper -- the primitive used by stall
 * recovery and BOT reset. Kept distinct from xhci_control_transfer only to
 * make the no-recovery contract explicit at the call site; recovery is driven
 * by the BOT transport layer, never auto-run inside EP0 (which would recurse
 * through CLEAR_FEATURE). */
int xhci_send_control(struct xhci_controller *hc, struct xhci_device *dev,
                      const uint8_t setup[8], void *data, uint32_t data_len,
                      int dir_in)
{
    return xhci_control_transfer(hc, dev, setup, data, data_len, dir_in);
}

/* Read the raw output endpoint context EP State (0-7) for `dci`. The Output
 * Device Context is identity-mapped at dev->output_ctx_phys; the controller
 * writes EP state there. Returns XHCI_EP_STATE_DISABLED (0) if there is no
 * context. */
static uint8_t xhci_ep_state(struct xhci_controller *hc, struct xhci_device *dev,
                             uint32_t dci)
{
    struct xhci_ep_ctx *ep;

    if (hc->ops || !dev->output_ctx_phys || dci == 0 || dci > 31)
        return XHCI_EP_STATE_DISABLED;
    ep = (struct xhci_ep_ctx *)
         mm_phys_to_hhdm(dev->output_ctx_phys + (uint64_t)dci * ctx_size(hc));
    return (uint8_t)(ep->field0 & XHCI_EP_STATE_MASK);
}

/* Return 1 if the endpoint's output context EP State is Halted, else 0. */
int xhci_endpoint_is_halted(struct xhci_controller *hc, struct xhci_device *dev,
                            uint32_t dci)
{
    return xhci_ep_state(hc, dev, dci) == XHCI_EP_STATE_HALTED;
}

/* CLEAR_FEATURE(ENDPOINT_HALT) to `ep_addr` (USB endpoint address with the
 * direction bit, e.g. 0x82). No-recovery. Returns 0 on success, -1 on failure. */
int xhci_clear_endpoint_halt(struct xhci_controller *hc, struct xhci_device *dev,
                             uint8_t ep_addr)
{
    uint8_t setup[8];
    setup[0] = 0x02;  /* bmRequestType: Host-to-Device, Standard, Endpoint */
    setup[1] = 0x01;  /* bRequest = CLEAR_FEATURE */
    setup[2] = 0x00;  /* wValue = ENDPOINT_HALT (feature selector 0) */
    setup[3] = 0x00;
    setup[4] = ep_addr;  /* wIndex = endpoint address (with dir bit) */
    setup[5] = 0x00;
    setup[6] = 0x00;  /* wLength = 0 */
    setup[7] = 0x00;
    return xhci_send_control(hc, dev, setup, NULL, 0, 0);
}

/* Issue a Reset Endpoint command (Halted -> Stopped on the host side). */
static int xhci_reset_endpoint(struct xhci_controller *hc, uint8_t slot_id,
                               uint32_t dci)
{
    struct xhci_trb cmd;
    uint8_t cc;

    dev_zero(&cmd, sizeof(cmd));
    cmd.control = (XHCI_TRB_RESET_EP << XHCI_TRB_TYPE_SHIFT)
                | ((dci & 0x1Fu) << 16)            /* Endpoint ID (bits 20:16) */
                | ((uint32_t)slot_id << XHCI_TRB_SLOT_SHIFT);
    if (xhci_cmd_submit(hc, &cmd) != 0)
        return -1;
    cc = xhci_wait_command(hc, NULL);
    if (cc != XHCI_TRB_CC_SUCCESS) {
        klog(LOG_ERROR, "usb", "Reset Endpoint failed (slot %u, dci %u, cc=%u)",
             (uint64_t)slot_id, (uint64_t)dci, (uint64_t)cc);
        return -1;
    }
    return 0;
}

/* Issue a Set TR Dequeue Pointer command pointing the endpoint's dequeue at the
 * ring's current enqueue slot (past the failed TRB), with the producer cycle as
 * the Dequeue Cycle State. Valid for the one-TRB-at-a-time synchronous transfer
 * model: the failed TRB is the single in-flight TRB, so the next free slot is
 * the correct resume point. Requires the endpoint be Stopped (post Reset EP). */
static int xhci_set_tr_dequeue(struct xhci_controller *hc, uint8_t slot_id,
                               uint32_t dci, struct xhci_ring *ring)
{
    struct xhci_trb cmd;
    uint64_t dq;
    uint8_t cc;

    dq = ring->phys + (uint64_t)ring->enqueue * sizeof(struct xhci_trb);
    dq |= (ring->cycle ? 1u : 0u);                 /* Dequeue Cycle State (bit 0) */

    dev_zero(&cmd, sizeof(cmd));
    cmd.parameter = dq;
    cmd.control   = (XHCI_TRB_SET_TR_DEQUEUE << XHCI_TRB_TYPE_SHIFT)
                  | ((dci & 0x1Fu) << 16)
                  | ((uint32_t)slot_id << XHCI_TRB_SLOT_SHIFT);
    if (xhci_cmd_submit(hc, &cmd) != 0)
        return -1;
    cc = xhci_wait_command(hc, NULL);
    if (cc != XHCI_TRB_CC_SUCCESS) {
        klog(LOG_ERROR, "usb", "Set TR Dequeue failed (slot %u, dci %u, cc=%u)",
             (uint64_t)slot_id, (uint64_t)dci, (uint64_t)cc);
        return -1;
    }
    /* Sync the software dequeue index to the controller's new resume point. */
    ring->dequeue = ring->enqueue;
    return 0;
}

/* Issue a Stop Endpoint command (Running -> Stopped) to abort the TRB the
 * endpoint is stuck on (a timed-out transfer to a wedged/absent device). */
static int xhci_stop_endpoint(struct xhci_controller *hc, uint8_t slot_id,
                              uint32_t dci)
{
    struct xhci_trb cmd;
    uint8_t cc;

    dev_zero(&cmd, sizeof(cmd));
    cmd.control = (XHCI_TRB_STOP_EP << XHCI_TRB_TYPE_SHIFT)
                | ((dci & 0x1Fu) << 16)
                | ((uint32_t)slot_id << XHCI_TRB_SLOT_SHIFT);
    if (xhci_cmd_submit(hc, &cmd) != 0)
        return -1;
    cc = xhci_wait_command(hc, NULL);
    if (cc != XHCI_TRB_CC_SUCCESS) {
        klog(LOG_ERROR, "usb", "Stop Endpoint failed (slot %u, dci %u, cc=%u)",
             (uint64_t)slot_id, (uint64_t)dci, (uint64_t)cc);
        return -1;
    }
    return 0;
}

/* Abort a timed-out endpoint: Stop Endpoint (Running -> Stopped), drain the
 * aborted TD's stale Transfer Event so it cannot be mistaken for the next
 * transfer's completion, then Set TR Dequeue to re-arm the ring past it.
 * Leaves the endpoint Stopped and ready for the next doorbell. */
static int xhci_abort_endpoint(struct xhci_controller *hc, struct xhci_device *dev,
                               uint32_t dci, struct xhci_ring *ring)
{
    uint32_t drain = 20000;   /* ~20 ms best-effort wait for the STOPPED event */

    if (xhci_stop_endpoint(hc, dev->slot_id, dci) != 0)
        return -1;
    /* The Stop Endpoint posts a Transfer Event (CC in the STOPPED family) for
     * the aborted TD on THIS slot; consume specifically that event so the next
     * xhci_wait_transfer cannot see it as a spurious completion. Match the
     * STOPPED CC + slot (a non-STOPPED transfer event would belong to a
     * different in-flight transfer -- precise event-TRB-pointer correlation
     * across the shared event ring is owned by the command-ring/transfer
     * serialization work). */
    int stopped_seen = 0;
    while (drain > 0) {
        struct xhci_trb evt;
        if (xhci_event_poll(hc, &evt)) {
            uint32_t t = (evt.control & XHCI_TRB_TYPE_MASK) >> XHCI_TRB_TYPE_SHIFT;
            uint8_t cc = (evt.status >> XHCI_TRB_CC_SHIFT) & 0xFF;
            uint8_t slot = (evt.control >> XHCI_TRB_SLOT_SHIFT) & 0xFF;
            if (t == XHCI_TRB_TRANSFER_EVT && slot == dev->slot_id &&
                (cc == XHCI_TRB_CC_STOPPED || cc == XHCI_TRB_CC_STOPPED_LEN_INV ||
                 cc == XHCI_TRB_CC_STOPPED_SHORT)) {
                stopped_seen = 1;
                break;
            }
            /* non-matching event consumed -- fall through to the delay so a
             * noisy shared event ring cannot exhaust the wall-clock window. */
        }
        /* Every iteration (matching-miss, non-matching event, or no event)
         * costs ~10us, so `drain` is a real ~20ms wall-clock bound, not just an
         * iteration count. */
        dev_delay_us(10);
        drain -= 10;
    }
    if (!stopped_seen)
        klog(LOG_WARN, "usb", "EP abort: STOPPED event not observed (slot %u dci %u)",
             (uint64_t)dev->slot_id, (uint64_t)dci);
    /* Set TR Dequeue re-arms the ring past the aborted TD regardless; precise
     * stale-event correlation across the shared event ring is owned by the
     * command-ring/transfer serialization work. */
    return xhci_set_tr_dequeue(hc, dev->slot_id, dci, ring);
}

/* Recover an endpoint to a usable (Running-capable) state, doing only the steps
 * the current EP State requires so the host ring is never left Stopped/un-armed:
 *   - CLEAR_FEATURE(ENDPOINT_HALT) on the device always (resets the data toggle;
 *     harmless on a Running endpoint).
 *   - Reset Endpoint only when Halted (Halted -> Stopped). Issuing it on a
 *     Stopped/Running endpoint would Context-State error.
 *   - Set TR Dequeue when Halted or Stopped (re-arm the ring past the failed
 *     TRB); a Running endpoint needs no host-side dequeue change.
 * Error/Disabled states cannot be recovered here -> failure. Returns 0/-1. */
int xhci_recover_endpoint(struct xhci_controller *hc, struct xhci_device *dev,
                          uint32_t dci, uint8_t ep_addr, struct xhci_ring *ring)
{
    uint8_t state;

    /* Recovery only applies to real non-EP0 endpoints (DCI 2..31). DCI 0/1
     * are the slot context / EP0 -- never a bulk pipe (defense-in-depth against
     * a malformed endpoint descriptor that slipped a zero endpoint number). */
    if (dci < 2 || dci > 31)
        return -1;

    if (hc->ops) {
        if (ring != &dev->bulk_in_ring && ring != &dev->bulk_out_ring) {
            struct xhci_device *f = (struct xhci_device *)((uintptr_t)ring - __builtin_offsetof(struct xhci_device,
                                                                                                  int_in_ring));
            hc->ops->int_stop(hc, f);                      /* the next report sets it up again */
        } else {
            dev->hw_toggle[(ep_addr & USB_EP_DIR_IN) ? 1 : 0] = 0;
        }
        return xhci_clear_endpoint_halt(hc, dev, ep_addr);
    }
    state = xhci_ep_state(hc, dev, dci);
    if (state != XHCI_EP_STATE_HALTED && state != XHCI_EP_STATE_STOPPED &&
        state != XHCI_EP_STATE_RUNNING) {
        klog(LOG_ERROR, "usb", "EP%u in unrecoverable state %u (slot=%u)",
             (uint64_t)dci, (uint64_t)state, (uint64_t)dev->slot_id);
        return -1;
    }
    if (xhci_clear_endpoint_halt(hc, dev, ep_addr) != 0)
        return -1;
    if (state == XHCI_EP_STATE_HALTED) {
        if (xhci_reset_endpoint(hc, dev->slot_id, dci) != 0)
            return -1;
    }
    if (state == XHCI_EP_STATE_HALTED || state == XHCI_EP_STATE_STOPPED) {
        if (xhci_set_tr_dequeue(hc, dev->slot_id, dci, ring) != 0)
            return -1;
    }
    klog(LOG_WARN, "usb", "EP%u recovered (state %u, slot=%u)",
         (uint64_t)dci, (uint64_t)state, (uint64_t)dev->slot_id);
    return 0;
}

/* ---- Port speed to max packet size -------------------------------------- */

static uint16_t speed_to_max_packet(uint8_t speed)
{
    switch (speed) {
    case USB_SPEED_LOW:   return 8;
    case USB_SPEED_FULL:  return 8;    /* Start with 8, update after GET_DESCRIPTOR */
    case USB_SPEED_HIGH:  return 64;
    case USB_SPEED_SUPER: return 512;
    case USB_SPEED_SUPER_PLUS: return 512;  /* SuperSpeedPlus uses the SS 512-byte EP0 */
    default:              return 64;
    }
}

/* ---- Context size helper ------------------------------------------------- */

/* Context struct size: 32 bytes if CSZ=0, 64 bytes if CSZ=1 */
static uint32_t ctx_size(struct xhci_controller *hc)
{
    return hc->csz ? 64 : 32;
}

/* ---- Device enumeration -------------------------------------------------- */

/* HID probe counters; their contract is at xhci_hid_probe_counts() below. */
static uint32_t s_hid_attempts;
static uint32_t s_hid_usable;

/* Serialises every change to a device's hid_usable_counted together with
 * s_hid_usable and the polling check that decides it. Enumeration and the BSP
 * tick poller (ISR context) both reach it, so it is IRQ-safe; it is a leaf
 * lock, held only for a few loads and stores. */
static spinlock_t s_hid_count_lock = SPINLOCK_INIT;

/* Drop a device from the usable count if it is in it. Caller holds the lock. */
static void hid_uncount_locked(struct xhci_device *dev)
{
    if (dev->hid_usable_counted) {
        dev->hid_usable_counted = 0;
        __atomic_fetch_sub(&s_hid_usable, 1u, __ATOMIC_RELAXED);
    }
}

/* One descriptor or status read through the device's own page. Returns the
 * page, or NULL. */
static const uint8_t *dev_read(struct xhci_controller *hc, struct xhci_device *dev, uint8_t type, uint8_t req,
                               uint16_t value, uint16_t index, uint16_t len)
{
    uint8_t *buf = (uint8_t *)mm_phys_to_hhdm(dev->buf_phys);
    uint8_t setup[8] = { type, req, (uint8_t)value, (uint8_t)(value >> 8), (uint8_t)index, (uint8_t)(index >> 8),
                         (uint8_t)len, (uint8_t)(len >> 8) };

    if (!dev->buf_phys || len > 4096) return NULL;
    dev_zero(buf, len);
    return xhci_control_transfer(hc, dev, setup, buf, len, 1) == 0 ? buf : NULL;
}

/* The fields of a slot context that place a device in the tree. */
static void fill_slot_ctx(struct xhci_slot_ctx *s, const struct xhci_device *dev, uint32_t entries)
{
    if (entries < dev->max_dci) entries = dev->max_dci;
    s->field0 = XHCI_SCTX_ROUTE(dev->route) | XHCI_SCTX_SPEED(dev->speed) | XHCI_SCTX_ENTRIES(entries)
              | (dev->is_hub ? XHCI_SCTX_HUB : 0);
    s->field1 = XHCI_SCTX_ROOT_PORT(dev->port) | XHCI_SCTX_NUM_PORTS(dev->is_hub ? dev->hub_ports : 0);
    s->field2 = XHCI_SCTX_TT_SLOT(dev->tt_slot) | XHCI_SCTX_TT_PORT(dev->tt_port)
              | XHCI_SCTX_TTT(dev->is_hub && dev->speed == USB_SPEED_HIGH ? dev->hub_think : 0);
    s->field3 = 0;
}

/* Run a command whose parameter is the device's input context. */
static uint8_t slot_command(struct xhci_controller *hc, struct xhci_device *dev, uint32_t type)
{
    struct xhci_trb cmd;

    dev_zero(&cmd, sizeof(cmd));
    cmd.parameter = dev->input_ctx_phys;
    cmd.control = (type << XHCI_TRB_TYPE_SHIFT) | ((uint32_t)dev->slot_id << XHCI_TRB_SLOT_SHIFT);
    if (type == XHCI_TRB_DISABLE_SLOT) cmd.parameter = 0;
    if (xhci_cmd_submit(hc, &cmd) != 0) return 0xFF;
    return xhci_wait_command(hc, NULL);
}

static struct xhci_input_ctrl_ctx *input_begin(struct xhci_controller *hc, struct xhci_device *dev, uint32_t add)
{
    struct xhci_input_ctrl_ctx *in = (struct xhci_input_ctrl_ctx *)mm_phys_to_hhdm(dev->input_ctx_phys);

    dev_zero(in, 33 * ctx_size(hc));
    in->add_flags = add;
    return in;
}

int usb_hub_configure_slot(struct xhci_controller *hc, struct xhci_device *dev)
{
    if (hc->ops) return 0;
    uint8_t *in = (uint8_t *)input_begin(hc, dev, XHCI_INPUT_ADD_SLOT);

    fill_slot_ctx((struct xhci_slot_ctx *)(in + ctx_size(hc)), dev, 1);
    return slot_command(hc, dev, XHCI_TRB_CONFIG_EP) == XHCI_TRB_CC_SUCCESS ? 0 : -1;
}

/* Tell the controller the real packet size of the control endpoint. A full
 * speed device may answer in packets of 64 bytes where 8 were assumed, which
 * real controllers report as babble. */
static int set_ep0_packet(struct xhci_controller *hc, struct xhci_device *dev, uint32_t size)
{
    if (hc->ops) return 0;                                 /* read from max_packet_size each time */
    uint8_t *in = (uint8_t *)input_begin(hc, dev, XHCI_INPUT_ADD_EP0);
    struct xhci_ep_ctx *ep = (struct xhci_ep_ctx *)(in + 2 * ctx_size(hc));

    ep->field1 = XHCI_EPCTX_CERR(3) | XHCI_EPCTX_TYPE(XHCI_EP_TYPE_CONTROL_BI) | XHCI_EPCTX_MAXPKT(size);
    ep->field4 = XHCI_EPCTX_AVG_TRB_LEN(8);
    return slot_command(hc, dev, XHCI_TRB_EVAL_CTX) == XHCI_TRB_CC_SUCCESS ? 0 : -1;
}

static void free_run(uint64_t phys, uint32_t bytes)
{
    if (!phys) return;
    for (uint32_t i = 0; i < (bytes + 0xFFF) / 0x1000; i++) pmm_free_frame(phys + (uint64_t)i * 0x1000);
}

/* Give the slot back, then its memory; if the controller does not answer it may
 * still write there, and the memory is left alone. */
static void device_free(struct xhci_device *dev)
{
    struct xhci_controller *hc = dev->owner;
    uint32_t csz = ctx_size(hc);
    int quiet;

    if (hc->ops) {
        for (int i = 0; i < XHCI_MAX_DEVICES; i++) {
            struct xhci_device *f = &devices[i];
            if (f != dev && f->func_of != (uint8_t)(xhci_device_index(dev) + 1)) continue;
            hc->ops->int_stop(hc, f);
            free_run(f->int_in_report_phys, 0x1000);
            f->int_in_report = NULL;
            f->int_in_report_phys = 0;
            f->func_of = 0;
        }
        free_run(dev->buf_phys, 0x1000);
        dev->buf_phys = 0;
        dev->slot_id = 0;
        return;
    }
    quiet = dev->slot_id == 0 || slot_command(hc, dev, XHCI_TRB_DISABLE_SLOT) != 0xFF;

    if (quiet) {
        if (dev->slot_id) hc->dcbaa[dev->slot_id] = 0;
        ep0_ring_free(&dev->ep0_ring);
        ep0_ring_free(&dev->bulk_in_ring);
        ep0_ring_free(&dev->bulk_out_ring);
        ep0_ring_free(&dev->int_in_ring);
        free_run(dev->int_in_report_phys, 0x1000);
        free_run(dev->buf_phys, 0x1000);
        free_run(dev->output_ctx_phys, 32 * csz);
        free_run(dev->input_ctx_phys, 33 * csz);
        for (int i = 0; i < XHCI_MAX_DEVICES; i++) {
            struct xhci_device *f = &devices[i];
            if (f->func_of != (uint8_t)(xhci_device_index(dev) + 1)) continue;
            ep0_ring_free(&f->int_in_ring);
            free_run(f->int_in_report_phys, 0x1000);
            f->int_in_report = NULL;
            f->int_in_report_phys = 0;
            f->func_of = 0;
        }
    }
    dev->int_in_report = NULL;
    dev->slot_id = 0;
}

/* Entries that a disk of the block layer names by index are not given to
 * another device: its reads would land on the wrong medium. */
static uint8_t s_retired[XHCI_MAX_DEVICES];

static struct xhci_device *device_entry(void)
{
    for (int i = 0; i < XHCI_MAX_DEVICES; i++) {
        struct xhci_device *dev = &devices[i];
        uint64_t flags;
        if (dev->active || dev->func_of || s_retired[i]) continue;
        /* zeroing the struct must not leak a previous device's usable count */
        spin_lock_irqsave(&s_hid_count_lock, &flags);
        hid_uncount_locked(dev);
        spin_unlock_irqrestore(&s_hid_count_lock, flags);
        dev_zero(dev, sizeof *dev);
        return dev;
    }
    klog(LOG_ERROR, "usb", "No free device tracking slots");
    return NULL;
}

void usb_device_remove(struct xhci_device *dev)
{
    int idx = xhci_device_index(dev);

    if (idx < 0 || !dev->active || dev->func_of) return;
    for (int i = 0; i < XHCI_MAX_DEVICES; i++)            /* first what is behind it */
        if (devices[i].active && !devices[i].func_of && devices[i].hub == (uint8_t)(idx + 1))
            usb_device_remove(&devices[i]);
    klog(LOG_INFO, "usb", "Device %04x:%04x removed from port %u",
         (uint64_t)dev->vendor_id, (uint64_t)dev->product_id, (uint64_t)dev->port);
    for (int i = 0; i < XHCI_MAX_DEVICES; i++) {
        struct xhci_device *f = &devices[i];
        if (f != dev && f->func_of != (uint8_t)(idx + 1)) continue;
        if (f->is_hid) xhci_hid_stop_polling(f);
        f->rep_key = 0;
        f->active = 0;
    }
    if (dev->is_msc) s_retired[idx] = 1;
    device_free(dev);
}

/* A report can arrive from here on. */
static void hid_go_live(struct xhci_controller *hc, struct xhci_device *dev)
{
    if (!dev->is_hid || !dev->int_in_report) return;
    /* The poller is confirmed before the first TRB is queued, so no report
     * completes without a reader, and int_in_polling is set before the
     * doorbell, so a poller already running does not drop the first one. */
    if (xhci_hid_start_polling() != 0) return;
    dev->int_in_polling = 1;
    if (xhci_hid_queue_report(hc, dev) != 0) dev->int_in_polling = 0;
    else xhci_hid_mark_usable(dev);
}

/* A USB address for a device of an older controller, which answers at 0. */
static int device_address(struct xhci_controller *hc, struct xhci_device *dev)
{
    uint8_t setup[8] = { 0x00, 0x05, 1, 0, 0, 0, 0, 0 };   /* SET_ADDRESS */
    int used;

    do {
        used = 0;
        for (int i = 0; i < XHCI_MAX_DEVICES; i++)
            if ((devices[i].active || devices[i].func_of) && devices[i].owner == hc && devices[i].slot_id == setup[2])
                used = 1;
        if (used) setup[2]++;
    } while (used && setup[2] < 127);
    dev->max_packet_size = dev->speed == USB_SPEED_HIGH ? 64 : 8;
    dev->buf_phys = pmm_alloc_contiguous(1);
    if (used || !dev->buf_phys || xhci_control_transfer(hc, dev, setup, NULL, 0, 0) != 0) return -1;
    dev->slot_id = setup[2];
    dev->max_dci = 1;
    return 0;
}

/* The device is on a port that was just reset. */
static int device_bring_up(struct xhci_controller *hc, struct xhci_device *dev)
{
    struct xhci_trb cmd;
    uint32_t csz = ctx_size(hc);
    uint8_t cc, slot_id = 0;
    uint16_t max_pkt = speed_to_max_packet(dev->speed);
    const uint8_t *b;

    if (hc->ops) {
        if (device_address(hc, dev) != 0) return -1;
        slot_id = dev->slot_id;
        goto addressed;
    }
    dev_zero(&cmd, sizeof(cmd));
    cmd.control = (XHCI_TRB_ENABLE_SLOT << XHCI_TRB_TYPE_SHIFT);
    if (xhci_cmd_submit(hc, &cmd) != 0) return -1;
    cc = xhci_wait_command(hc, &slot_id);
    if (cc != XHCI_TRB_CC_SUCCESS || slot_id == 0) {
        klog(LOG_ERROR, "usb", "Enable Slot failed (cc=%u)", (uint64_t)cc);
        return -1;
    }
    dev->slot_id = slot_id;
    g_usb_enum_stage = 3;

    dev->output_ctx_phys = pmm_alloc_contiguous((32 * csz + 0xFFF) / 0x1000);
    dev->input_ctx_phys = pmm_alloc_contiguous((33 * csz + 0xFFF) / 0x1000);
    dev->buf_phys = pmm_alloc_contiguous(1);
    if (!dev->output_ctx_phys || !dev->input_ctx_phys || !dev->buf_phys || ep0_ring_init(&dev->ep0_ring) != 0) {
        klog(LOG_ERROR, "usb", "No memory for a device");
        return -1;
    }
    dev_zero((void *)mm_phys_to_hhdm(dev->output_ctx_phys), 32 * csz);
    hc->dcbaa[slot_id] = dev->output_ctx_phys;

    {
        uint8_t *in = (uint8_t *)input_begin(hc, dev, XHCI_INPUT_ADD_SLOT | XHCI_INPUT_ADD_EP0);
        struct xhci_ep_ctx *ep = (struct xhci_ep_ctx *)(in + 2 * csz);

        fill_slot_ctx((struct xhci_slot_ctx *)(in + csz), dev, 1);
        ep->field1 = XHCI_EPCTX_CERR(3) | XHCI_EPCTX_TYPE(XHCI_EP_TYPE_CONTROL_BI) | XHCI_EPCTX_MAXPKT(max_pkt);
        ep->tr_dequeue = dev->ep0_ring.phys | 1;           /* DCS = 1 */
        ep->field4 = XHCI_EPCTX_AVG_TRB_LEN(8);
    }
    cc = slot_command(hc, dev, XHCI_TRB_ADDRESS_DEV);
    if (cc != XHCI_TRB_CC_SUCCESS) {
        klog(LOG_WARN, "usb", "Address Device failed (slot %u, cc=%u)", (uint64_t)slot_id, (uint64_t)cc);
        return -1;
    }
    dev->max_dci = 1;
    dev->max_packet_size = (uint8_t)(max_pkt > 255 ? 255 : max_pkt);
addressed:
    g_usb_enum_stage = 4;
    usb_delay_ms(10);                                      /* recovery: 2 ms at least, USB 2.0 9.2.6.3 */

    /* The first 8 bytes fit any packet size and give the real one. */
    b = dev_read(hc, dev, 0x80, USB_REQ_GET_DESCRIPTOR, USB_DESC_DEVICE << 8, 0, 8);
    if (!b) return -1;
    if (dev->speed != USB_SPEED_SUPER && dev->speed != USB_SPEED_SUPER_PLUS) {
        uint8_t real = b[7];
        if (real != 8 && real != 16 && real != 32 && real != 64) {
            klog(LOG_WARN, "usb", "Slot %u: packet size %u refused", (uint64_t)slot_id, (uint64_t)real);
            return -1;
        }
        if (real != max_pkt && set_ep0_packet(hc, dev, real) != 0) return -1;
        dev->max_packet_size = real;
    }

    b = dev_read(hc, dev, 0x80, USB_REQ_GET_DESCRIPTOR, USB_DESC_DEVICE << 8, 0, 18);
    if (!b) return -1;
    {
        const struct usb_device_descriptor *d = (const struct usb_device_descriptor *)b;
        dev->vendor_id = d->idVendor;
        dev->product_id = d->idProduct;
        dev->bcd_usb = d->bcdUSB;
        dev->num_configurations = d->bNumConfigurations;
        dev->dev_class = d->bDeviceClass;
        dev->dev_protocol = d->bDeviceProtocol;
    }
    g_usb_enum_stage = 5;
    klog(LOG_INFO, "usb", "Device descriptor: USB %x.%02x, VID=%04x PID=%04x, MaxPkt0=%u, %u configs",
         (uint64_t)(dev->bcd_usb >> 8), (uint64_t)(dev->bcd_usb & 0xFF), (uint64_t)dev->vendor_id,
         (uint64_t)dev->product_id, (uint64_t)dev->max_packet_size, (uint64_t)dev->num_configurations);

    b = dev_read(hc, dev, 0x80, USB_REQ_GET_DESCRIPTOR, USB_DESC_CONFIGURATION << 8, 0, 9);
    if (!b) return -1;
    {
        uint32_t total = ((const struct usb_config_descriptor *)b)->wTotalLength;
        if (total < 9) return -1;
        if (total > XHCI_CONFIG_BUF_MAX) total = XHCI_CONFIG_BUF_MAX;
        b = dev_read(hc, dev, 0x80, USB_REQ_GET_DESCRIPTOR, USB_DESC_CONFIGURATION << 8, 0, (uint16_t)total);
        if (!b) return -1;
        dev_copy(dev->config_data, b, total);
        dev->config_len = (uint16_t)total;
        dev->config_buf = dev->config_data;
        dev->config_value = ((const struct usb_config_descriptor *)b)->bConfigurationValue;
    }
    {
        uint8_t setup[8] = { 0x00, USB_REQ_SET_CONFIG, dev->config_value, 0, 0, 0, 0, 0 };
        if (xhci_control_transfer(hc, dev, setup, NULL, 0, 0) != 0) {
            klog(LOG_WARN, "usb", "SET_CONFIGURATION failed (slot %u)", (uint64_t)slot_id);
            /* xhci_hid_identify never runs on this path: counted here, or a
             * keyboard that failed would read as no keyboard at all. */
            if (xhci_config_has_hid_boot(dev->config_data, dev->config_len))
                __atomic_fetch_add(&s_hid_attempts, 1u, __ATOMIC_RELAXED);
            return -1;
        }
    }
    g_usb_enum_stage = 6;
    return 0;
}

struct xhci_device *usb_device_add(struct xhci_controller *hc, const struct usb_where *w)
{
    struct xhci_device *dev = device_entry();

    if (!dev) return NULL;
    dev->owner = hc;                                       /* slot IDs are per controller */
    dev->port = w->root_port;
    dev->speed = w->speed;
    dev->route = w->route;
    dev->depth = w->depth;
    dev->hub = w->hub ? (uint8_t)(xhci_device_index(w->hub) + 1) : 0;
    dev->hub_port = w->hub_port;
    dev->tt_slot = w->tt_slot;
    dev->tt_port = w->tt_port;
    g_usb_enum_stage = 2;
    if (device_bring_up(hc, dev) != 0) {
        device_free(dev);
        return NULL;
    }

    if (dev->dev_class == USB_CLASS_HUB) {
        dev->is_hub = 1;
    } else {
        xhci_msc_identify(hc, dev);
        if (dev->is_msc) {
            g_usb_enum_stage = 7;
            dev->max_dci = (uint8_t)(XHCI_DCI(dev->bulk_in_ep, 1) > XHCI_DCI(dev->bulk_out_ep, 0)
                                     ? XHCI_DCI(dev->bulk_in_ep, 1) : XHCI_DCI(dev->bulk_out_ep, 0));
            if (usb_msc_init(hc, dev) == 0) g_usb_enum_stage = 8;
        } else {
            xhci_hid_identify(hc, dev);
        }
    }

    dev->active = 1;
    klog(LOG_INFO, "usb", "Device %04x:%04x enumerated on port %u%s (slot %u)%s%s%s",
         (uint64_t)dev->vendor_id, (uint64_t)dev->product_id, (uint64_t)dev->port, w->hub ? " behind a hub" : "",
         (uint64_t)dev->slot_id, dev->is_msc ? " [MSC]" : "", dev->is_hub ? " [hub]" : "",
         dev->is_hid ? (dev->hid_proto == USB_PROTO_HID_KEYBOARD ? " [HID kbd]" : " [HID mouse]") : "");
    hid_go_live(hc, dev);
    if (!dev->is_hub && !dev->is_msc) hid_other_functions(hc, dev);
    if (dev->is_hub && usb_hub_start(hc, dev) != 0)
        klog(LOG_WARN, "usb", "Hub %04x:%04x did not start", (uint64_t)dev->vendor_id, (uint64_t)dev->product_id);
    return dev;
}

/* ---- MSC Identification & Endpoint Configuration ----------------------- */

int xhci_msc_identify(struct xhci_controller *hc, struct xhci_device *dev)
{
    const uint8_t *buf = dev->config_data;
    uint16_t len = dev->config_len;
    uint16_t offset = 0;
    int found_msc = 0;
    int found_bulk_in = 0;
    int found_bulk_out = 0;
    uint8_t current_iface_class = 0;
    uint8_t current_iface_sub   = 0;
    uint8_t current_iface_proto = 0;
    uint8_t current_iface_num   = 0;

    dev->is_msc = 0;

    /* Walk the config descriptor tree linearly (bLength/bDescriptorType) */
    while (offset + 2 <= len) {
        uint8_t desc_len  = buf[offset];
        uint8_t desc_type = buf[offset + 1];

        /* Safety: descriptor length must be >= 2 to avoid infinite loop */
        if (desc_len < 2)
            break;
        /* Don't read past end of buffer */
        if (offset + desc_len > len)
            break;

        if (desc_type == USB_DESC_INTERFACE && desc_len >= 9) {
            /* Parse Interface Descriptor */
            const struct usb_interface_descriptor *iface =
                (const struct usb_interface_descriptor *)(buf + offset);

            current_iface_class = iface->bInterfaceClass;
            current_iface_sub   = iface->bInterfaceSubClass;
            current_iface_proto = iface->bInterfaceProtocol;
            current_iface_num   = iface->bInterfaceNumber;

            /* Check for MSC BOT triple */
            if (current_iface_class == USB_CLASS_MASS_STORAGE &&
                current_iface_sub   == USB_SUBCLASS_SCSI &&
                current_iface_proto == USB_PROTO_BOT) {
                found_msc = 1;
                dev->msc_iface = current_iface_num;
                /* Reset endpoint search for this interface */
                found_bulk_in  = 0;
                found_bulk_out = 0;
            } else {
                /* Not MSC -- if we already found one, stop looking
                 * (next interface descriptor means end of previous) */
                if (found_msc && found_bulk_in && found_bulk_out)
                    break;
                if (found_msc) {
                    /* MSC interface without both endpoints -- bogus device */
                    found_msc = 0;
                }
            }
        } else if (desc_type == USB_DESC_ENDPOINT && desc_len >= 7 && found_msc) {
            /* Parse Endpoint Descriptor (only if inside an MSC interface) */
            const struct usb_endpoint_descriptor *ep =
                (const struct usb_endpoint_descriptor *)(buf + offset);

            uint8_t xfer_type = ep->bmAttributes & USB_EP_ATTR_TYPE_MASK;

            /* Only care about Bulk endpoints for BOT */
            if (xfer_type == USB_EP_ATTR_BULK) {
                uint8_t ep_num = ep->bEndpointAddress & USB_EP_NUM_MASK;
                uint8_t is_in  = (ep->bEndpointAddress & USB_EP_DIR_IN) ? 1 : 0;

                /* A BOT bulk endpoint must be a real non-EP0 endpoint (1..15)
                 * with a non-zero max packet size. Endpoint 0 maps to DCI 0/1
                 * and would collide with the slot context / EP0 during
                 * Configure Endpoint and stall recovery -- reject a malformed
                 * descriptor rather than corrupting the input context. */
                if (ep_num == 0 || ep->wMaxPacketSize == 0) {
                    klog(LOG_WARN, "usb",
                         "MSC: ignoring invalid bulk EP (num=%u, maxpkt=%u)",
                         (uint64_t)ep_num, (uint64_t)ep->wMaxPacketSize);
                } else if (is_in && !found_bulk_in) {
                    dev->bulk_in_addr    = ep->bEndpointAddress;
                    dev->bulk_in_ep      = ep_num;
                    dev->bulk_in_max_pkt = ep->wMaxPacketSize & 0x07FF;
                    found_bulk_in = 1;
                } else if (!is_in && !found_bulk_out) {
                    dev->bulk_out_addr    = ep->bEndpointAddress;
                    dev->bulk_out_ep      = ep_num;
                    dev->bulk_out_max_pkt = ep->wMaxPacketSize & 0x07FF;
                    found_bulk_out = 1;
                }
            }
            /* Ignore interrupt endpoints (xfer_type != BULK) -- per BOT spec */
        }

        offset += desc_len;
    }

    /* Verify we found the MSC BOT triple with both required endpoints */
    if (!found_msc || !found_bulk_in || !found_bulk_out) {
        klog(LOG_DEBUG, "usb",
             "Slot %u: no MSC BOT interface found (msc=%d, in=%d, out=%d)",
             (uint64_t)dev->slot_id, (uint64_t)found_msc,
             (uint64_t)found_bulk_in, (uint64_t)found_bulk_out);
        return -1;
    }

    klog(LOG_INFO, "usb-msc",
         "BOT interface %u: Bulk-IN EP%u (pkt=%u), Bulk-OUT EP%u (pkt=%u)",
         (uint64_t)dev->msc_iface,
         (uint64_t)dev->bulk_in_ep, (uint64_t)dev->bulk_in_max_pkt,
         (uint64_t)dev->bulk_out_ep, (uint64_t)dev->bulk_out_max_pkt);

    if (hc->ops) {
        dev->hw_toggle[0] = dev->hw_toggle[1] = 0;
        dev->is_msc = 1;
        return 0;
    }

    /* ---- Allocate Transfer Rings for Bulk endpoints ---- */
    if (ep0_ring_init(&dev->bulk_in_ring) != 0) {
        klog(LOG_ERROR, "usb-msc", "Failed to allocate Bulk-IN Transfer Ring");
        return -1;
    }
    if (ep0_ring_init(&dev->bulk_out_ring) != 0) {
        klog(LOG_ERROR, "usb-msc", "Failed to allocate Bulk-OUT Transfer Ring");
        ep0_ring_free(&dev->bulk_in_ring);   /* don't leak the IN ring */
        return -1;
    }

    /* ---- Rebuild Input Context with Bulk endpoints ---- */
    {
        uint32_t csz = ctx_size(hc);
        uint8_t *input_ctx = (uint8_t *)mm_phys_to_hhdm(dev->input_ctx_phys);
        struct xhci_input_ctrl_ctx *ctrl;
        struct xhci_slot_ctx *slot_ctx;
        struct xhci_ep_ctx *ep_in_ctx;
        struct xhci_ep_ctx *ep_out_ctx;
        uint32_t dci_in  = XHCI_DCI(dev->bulk_in_ep, 1);   /* Bulk-IN DCI */
        uint32_t dci_out = XHCI_DCI(dev->bulk_out_ep, 0);   /* Bulk-OUT DCI */
        uint32_t max_dci = (dci_in > dci_out) ? dci_in : dci_out;
        struct xhci_trb cmd;
        uint8_t cc;

        /* Zero the Input Context first */
        dev_zero(input_ctx, 33 * csz);

        /* Input Control Context: add Slot + Bulk-IN + Bulk-OUT */
        ctrl = (struct xhci_input_ctrl_ctx *)input_ctx;
        ctrl->add_flags = XHCI_INPUT_ADD_SLOT
                        | (1u << dci_in)
                        | (1u << dci_out);
        ctrl->drop_flags = 0;

        /* Slot Context: update Context Entries to include highest DCI */
        slot_ctx = (struct xhci_slot_ctx *)(input_ctx + 1 * csz);
        fill_slot_ctx(slot_ctx, dev, max_dci);

        /* Bulk-IN Endpoint Context */
        ep_in_ctx = (struct xhci_ep_ctx *)(input_ctx + (dci_in + 1) * csz);
        ep_in_ctx->field0 = 0;
        ep_in_ctx->field1 = XHCI_EPCTX_CERR(3)
                          | XHCI_EPCTX_TYPE(XHCI_EP_TYPE_BULK_IN)
                          | XHCI_EPCTX_MAXPKT(dev->bulk_in_max_pkt);
        ep_in_ctx->tr_dequeue = dev->bulk_in_ring.phys | 1; /* DCS = 1 */
        ep_in_ctx->field4 = XHCI_EPCTX_AVG_TRB_LEN(1024);

        /* Bulk-OUT Endpoint Context */
        ep_out_ctx = (struct xhci_ep_ctx *)(input_ctx + (dci_out + 1) * csz);
        ep_out_ctx->field0 = 0;
        ep_out_ctx->field1 = XHCI_EPCTX_CERR(3)
                           | XHCI_EPCTX_TYPE(XHCI_EP_TYPE_BULK_OUT)
                           | XHCI_EPCTX_MAXPKT(dev->bulk_out_max_pkt);
        ep_out_ctx->tr_dequeue = dev->bulk_out_ring.phys | 1; /* DCS = 1 */
        ep_out_ctx->field4 = XHCI_EPCTX_AVG_TRB_LEN(1024);

        /* Submit Configure Endpoint Command (TRB type 12) */
        dev_zero(&cmd, sizeof(cmd));
        cmd.parameter = dev->input_ctx_phys;
        cmd.control   = (XHCI_TRB_CONFIG_EP << XHCI_TRB_TYPE_SHIFT)
                      | ((uint32_t)dev->slot_id << XHCI_TRB_SLOT_SHIFT);

        if (xhci_cmd_submit(hc, &cmd) != 0) {
            klog(LOG_ERROR, "usb-msc",
                 "Failed to submit Configure Endpoint command");
            /* Command never reached hardware -- both rings are safe to free. */
            ep0_ring_free(&dev->bulk_in_ring);
            ep0_ring_free(&dev->bulk_out_ring);
            return -1;
        }

        cc = xhci_wait_command(hc, NULL);
        if (cc != XHCI_TRB_CC_SUCCESS) {
            klog(LOG_ERROR, "usb-msc",
                 "Configure Endpoint failed (slot %u, cc=%u)",
                 (uint64_t)dev->slot_id, (uint64_t)cc);
            /* Definite error -> reclaim; timeout (0xFF) may still publish the
             * TR dequeue pointers, so quarantine then (same rule as HID). */
            if (cc != 0xFF) {
                ep0_ring_free(&dev->bulk_in_ring);
                ep0_ring_free(&dev->bulk_out_ring);
            }
            return -1;
        }
    }

    dev->is_msc = 1;
    klog(LOG_INFO, "usb-msc",
         "BOT device ready: Bulk-IN EP%u, Bulk-OUT EP%u, MaxPkt=%u",
         (uint64_t)dev->bulk_in_ep, (uint64_t)dev->bulk_out_ep,
         (uint64_t)dev->bulk_in_max_pkt);

    return 0;
}

/* ---- HID Interrupt Transfer Polling ----------------------------------- */

/* Queue a Normal TRB on the HID Interrupt-IN ring pointing at the device's
 * report DMA buffer, with the Interrupter Target field set to 1 so its
 * completion lands on the dedicated HID event ring, then ring the endpoint
 * doorbell. Returns 0 on success. */
static uint32_t hid_len(const struct xhci_device *dev)
{
    return dev->int_in_len ? dev->int_in_len : dev->int_in_max_pkt;
}

static int xhci_hid_queue_report(struct xhci_controller *hc,
                                 struct xhci_device *dev)
{
    struct xhci_trb trb;
    uint32_t dci = XHCI_DCI(dev->int_in_ep, 1);

    if (dev->int_in_report_phys == 0)
        return -1;

    /* Zero the report buffer before each transfer so a short packet cannot
     * leave stale key bytes that the parser would read as still-held keys. */
    if (dev->int_in_report)
        dev_zero(dev->int_in_report, hid_len(dev));
    if (hc->ops)
        return hc->ops->int_arm(hc, dev);

    dev_zero(&trb, sizeof(trb));
    trb.parameter = dev->int_in_report_phys;
    /* status: TRB Transfer Length (16:0) | Interrupter Target (31:22) = IR1. */
    trb.status    = hid_len(dev) | (1u << 22);
    trb.control   = (XHCI_TRB_NORMAL << XHCI_TRB_TYPE_SHIFT) | XHCI_TRB_IOC;

    if (ep0_ring_enqueue(&dev->int_in_ring, &trb) != 0)
        return -1;
    dev_write32(hc->db_base, dev->slot_id * 4, dci);
    return 0;
}

/* Find an active device by owning controller + slot id. Slot IDs are scoped
 * per controller, so both must match (and the endpoint: a receiver has a
 * keyboard and a mouse in one slot) or a multi-controller system could
 * resolve an event to the wrong device's transfer ring / report buffer. */
static struct xhci_device *hid_dev_by_slot(struct xhci_controller *hc, uint8_t slot, uint32_t dci)
{
    int i;
    for (i = 0; i < XHCI_MAX_DEVICES; i++)
        if (devices[i].active && devices[i].owner == hc &&
            devices[i].slot_id == slot && devices[i].is_hid &&
            XHCI_DCI(devices[i].int_in_ep, 1) == dci)
            return &devices[i];
    return (struct xhci_device *)0;
}

/* Parse a boot-protocol keyboard report (8 bytes): emit each newly-pressed key
 * (in this report's key slots 2..7 but not the previous report) via
 * keyboard_inject_hid_key. Reports whose key array signals error/rollover
 * (usage 0x01-0x03, set when >6 keys are held) are ignored and do NOT advance
 * the previous-report state, so they cannot look like an all-keys-released
 * event. Runs in the BSP tick-ISR context; keyboard_inject_hid_key is ISR-safe. */
#define HID_REPEAT_DELAY_US 500000u
#define HID_REPEAT_EVERY_US  33000u

static void xhci_hid_parse_keyboard(struct xhci_device *dev)
{
    const uint8_t *r = dev->int_in_report;
    uint8_t modifiers = r[0];
    int i, j;

    for (i = 2; i < 8; i++)
        if (r[i] >= 0x01 && r[i] <= 0x03)
            return;   /* rollover/error -- ignore, keep prev report */

    for (i = 2; i < 8; i++) {
        uint8_t key = r[i];
        int was_held = 0;
        if (key == 0)
            continue;
        for (j = 2; j < 8; j++)
            if (dev->hid_prev_report[j] == key) { was_held = 1; break; }
        if (!was_held) {
            keyboard_inject_hid_key(key, modifiers);
            dev->rep_key = key;
            dev->rep_at = usb_now_us() + HID_REPEAT_DELAY_US;
        }
    }
    dev->rep_mod = modifiers;
    for (i = 2; i < 8 && r[i] != dev->rep_key; i++) { }
    if (i == 8) dev->rep_key = 0;                        /* released */
    keyboard_hid_modifiers(dev->hid_prev_report[0], modifiers);

    for (i = 0; i < 8; i++)
        dev->hid_prev_report[i] = r[i];
}

/* Decode a boot-protocol mouse report into screen-oriented relative deltas and
 * the three boot buttons. Report layout: [buttons, dx, dy] (+ optional wheel).
 * buttons bit0=left/bit1=right/bit2=middle map 1:1 to MOUSE_BTN_*; dx/dy are
 * signed 8-bit relative movement. Pure (no MMIO/state) so it is unit-testable
 * without live hardware -- the wheel byte and any trailing bytes are ignored
 * (boot protocol is movement + buttons only; scroll is report-protocol work). */
void xhci_hid_decode_mouse(const uint8_t *report, int32_t *dx, int32_t *dy,
                           uint8_t *buttons)
{
    *buttons = report[0] & 0x07;
    *dx = (int32_t)(int8_t)report[1];
    *dy = (int32_t)(int8_t)report[2];
}

/* Parse a boot-protocol mouse report and apply it to the shared cursor state.
 * Runs in the BSP tick-ISR context; mouse_update_relative is ISR-safe (irqsave
 * lock). The compositor consumes the result via mouse_get_state on the
 * relative-source path -- when an absolute source (VirtIO tablet / VBox) is
 * present the compositor overrides this; merging those is input-coexistence
 * work in a later section. */
_Static_assert(XHCI_MAX_DEVICES <= MOUSE_USB_SOURCE_COUNT,
               "every xhci_device_index() needs a mouse button slot");

static void xhci_hid_parse_mouse(struct xhci_device *dev, uint32_t len)
{
    int32_t dx, dy;
    uint8_t buttons;
    if (dev->pointer.valid) {
        struct hid_pointer_event e;
        if (!hid_pointer_decode(&dev->pointer, dev->int_in_report, len, &e)) return;
        dx = e.x; dy = e.y;
        if (dev->pointer.absolute) {
            struct mouse_state at = mouse_get_state();
            dx = (int32_t)((int64_t)e.x * (int32_t)fb_get_width() / 32768) - at.x;
            dy = (int32_t)((int64_t)e.y * (int32_t)fb_get_height() / 32768) - at.y;
        }
        if (e.wheel) mouse_wheel_add(-e.wheel);
        (void)mouse_update_relative(xhci_device_index(dev), dx, dy, e.buttons);
        return;
    }
    xhci_hid_decode_mouse(dev->int_in_report, &dx, &dy, &buttons);
    /* Cannot fail: dev comes from devices[], and the assert above bounds it. */
    (void)mouse_update_relative(xhci_device_index(dev), dx, dy, buttons);
}

/* Stop polling a device whose endpoint failed. A mouse also gives up its held
 * buttons: its slot is cleared by no one else, and no further report will come. */
void xhci_hid_mark_usable(struct xhci_device *dev)
{
    uint64_t flags;

    if (!dev)
        return;
    /* The polling check is repeated UNDER the lock: a stop that ran between
     * the caller's check and here has already cleared int_in_polling, and the
     * device must then not be counted. */
    spin_lock_irqsave(&s_hid_count_lock, &flags);
    if (dev->int_in_polling && !dev->hid_usable_counted) {
        dev->hid_usable_counted = 1;
        __atomic_fetch_add(&s_hid_usable, 1u, __ATOMIC_RELAXED);
    }
    spin_unlock_irqrestore(&s_hid_count_lock, flags);
}

void xhci_hid_stop_polling(struct xhci_device *dev)
{
    uint64_t flags;

    /* Clearing polling and leaving the usable count happen as one step, so a
     * concurrent mark either sees polling already off or is undone here. */
    spin_lock_irqsave(&s_hid_count_lock, &flags);
    dev->int_in_polling = 0;
    hid_uncount_locked(dev);
    spin_unlock_irqrestore(&s_hid_count_lock, flags);
    if (dev->hid_proto == USB_PROTO_HID_MOUSE)
        (void)mouse_usb_source_release(xhci_device_index(dev));
}

/* A report request ended: use what came, and ask for the next one. */
static void hid_completed(struct xhci_controller *hc, struct xhci_device *dev, uint8_t cc, uint32_t actual)
{
    /* After an error, asking again would go on forever on a dead endpoint:
     * stop, and let the thread (xhci_hid_service) restart it. No klog in the
     * tick. */
    if (cc != XHCI_TRB_CC_SUCCESS && cc != XHCI_TRB_CC_SHORT_PKT) {
        hc->hid_ep_errors++;
        xhci_hid_stop_polling(dev);
        dev->rep_key = 0;
        dev->hid_failed = 1;
        return;
    }
    dev->hid_failures = 0;
    hc->hid_reports++;

    /* A report shorter than the boot protocol's is malformed: the zeroes after
     * it would read as released keys. Parsed before the next request, which
     * zeroes the buffer. */
    if (actual >= (dev->hid_proto == USB_PROTO_HID_KEYBOARD ? 8u : 3u)) {
        if (dev->hid_proto == USB_PROTO_HID_KEYBOARD) xhci_hid_parse_keyboard(dev);
        else if (dev->hid_proto == USB_PROTO_HID_MOUSE) xhci_hid_parse_mouse(dev, actual);
    }
    if (xhci_hid_queue_report(hc, dev) != 0) {
        hc->hid_requeue_fails++;
        xhci_hid_stop_polling(dev);
    }
}

/* Tick-mux callback (~10 ms): drain the dedicated HID event ring, deliver each
 * report into the device's report buffer, and re-queue a TRB for continuous
 * polling. Runs in BSP timer-ISR context, so it does NO per-report serial
 * logging (a per-byte UART busy-wait under a spinlock would stretch the tick)
 * and bounds its work with a per-tick event budget. The report bytes are left
 * in dev->int_in_report for the keyboard/mouse driver sections to parse. */
void xhci_hid_poll(void)
{
    int ci, n = xhci_controller_count();
    uint32_t budget = 32;   /* max events processed per tick, all controllers */
    uint64_t now = usb_now_us();

    /* A USB keyboard does not repeat a held key; the host does. */
    for (int i = 0; i < XHCI_MAX_DEVICES; i++) {
        struct xhci_device *k = &devices[i];
        if (k->active && k->int_in_polling && k->rep_key && now >= k->rep_at) {
            k->rep_at = now + HID_REPEAT_EVERY_US;
            keyboard_repeat_hid_key(k->rep_key, k->rep_mod);
        }
    }

    for (ci = 0; ci < n && budget > 0; ci++) {
        struct xhci_controller *hc = xhci_get_controller_mut(ci);
        struct xhci_trb evt;
        if (!hc || !hc->active || !hc->hid_intr_active || hc->ops)
            continue;
        while (budget > 0 && xhci_hid_event_poll(hc, &evt)) {
            uint32_t type = (evt.control & XHCI_TRB_TYPE_MASK)
                          >> XHCI_TRB_TYPE_SHIFT;
            uint8_t  slot = (uint8_t)((evt.control >> XHCI_TRB_SLOT_SHIFT) & 0xFF);
            struct xhci_device *dev;

            budget--;
            if (type != XHCI_TRB_TRANSFER_EVT)
                continue;
            dev = hid_dev_by_slot(hc, slot, (evt.control >> 16) & 0x1Fu);
            if (!dev || !dev->is_hid || !dev->int_in_report || !dev->int_in_polling)
                continue;

            hid_completed(hc, dev, (uint8_t)((evt.status >> XHCI_TRB_CC_SHIFT) & 0xFF),
                          (evt.status & 0x00FFFFFFu) <= hid_len(dev) ? hid_len(dev) - (evt.status & 0x00FFFFFFu) : 0);
        }
    }

    for (int i = 0; i < XHCI_MAX_DEVICES; i++) {           /* the older controllers */
        struct xhci_device *dev = &devices[i];
        uint32_t actual = 0;
        uint8_t cc;
        if (!dev->active || !dev->is_hid || !dev->int_in_polling || !dev->int_in_report || !dev->owner->ops) continue;
        cc = dev->owner->ops->int_poll(dev->owner, dev, &actual);
        if (cc) hid_completed(dev->owner, dev, cc, actual);
    }
}

/* Register the HID report poller on the multi-subscriber tick (once). The tick
 * runs at ~100 Hz, so every_n_ticks = 1 gives ~10 ms polling. Returns 0 if the
 * poller is live (already registered counts as success), -1 if registration
 * was refused (subscriber table full / AP caller) so the caller can roll back
 * int_in_polling rather than leave a report TRB with no consumer. */
static int xhci_hid_start_polling(void)
{
    static uint8_t registered;
    if (registered)
        return 0;
    if (timer_add_tick_subscriber(xhci_hid_poll, 1) != 0)
        return -1;
    registered = 1;
    return 0;
}

/* ---- HID Identification & Interrupt Endpoint Configuration ------------- */

/* Convert an endpoint descriptor bInterval to the xHCI EP-context Interval
 * field. The Interval field expresses the polling period as 125us * 2^Interval
 * (xHCI 6.2.3.6 Table 6-12), but bInterval itself is encoded differently by
 * device speed:
 *   - High/SuperSpeed interrupt: bInterval is a microframe exponent already,
 *     so the period is 2^(bInterval-1) microframes -> Interval = bInterval-1.
 *   - Full/Low speed interrupt: bInterval is a frame count (1ms = 8 microframes
 *     = 2^3 * 125us) -> Interval = floor(log2(bInterval)) + 3.
 * Exposed (non-static) so the encoding can be unit-tested without hardware. */
uint8_t xhci_hid_interval_encode(uint8_t speed, uint8_t b_interval)
{
    if (b_interval < 1)
        b_interval = 1;

    if (speed == USB_SPEED_HIGH || speed == USB_SPEED_SUPER ||
        speed == USB_SPEED_SUPER_PLUS) {
        if (b_interval > 16)
            b_interval = 16;
        return (uint8_t)(b_interval - 1);   /* 0..15 */
    }

    /* Full/Low speed: floor(log2(bInterval)) + 3, clamped to [3,15]. */
    {
        uint8_t log2 = 0;
        uint32_t v = b_interval;
        uint32_t field;
        while (v > 1) { v >>= 1; log2++; }
        field = (uint32_t)log2 + 3;
        if (field > 15)
            field = 15;
        return (uint8_t)field;
    }
}

/* HID probe accounting for the boot load-status log.
 *
 * `dev->is_hid` is set on the LAST line of a successful probe, so scanning the
 * device table for it can only ever count successes -- a keyboard whose
 * endpoint ring allocation or Configure-Endpoint command failed is
 * indistinguishable from a machine with no USB keyboard at all. These two
 * counters are taken on either side of that gap: attempts once the descriptor
 * walk has confirmed a HID boot interface, usable once the device is live.
 *
 * `attempts` is CUMULATIVE across the controller's lifetime (a hot-plug
 * re-probe adds to it); `usable` is the CURRENT polling population, which
 * falls again when a device stops polling or its slot is reused. The pair is
 * meaningful as a boot snapshot, not as a cumulative success rate. The boot record is taken in the
 * deferred input step, immediately after boot enumeration, which is the window
 * where the pair describes exactly the boot-time probe. The counters are
 * declared above xhci_enumerate_device, which also updates them. */

void xhci_hid_probe_counts(uint32_t *attempted, uint32_t *usable)
{
    /* Usable is loaded FIRST. A device's attempt is counted before it can be
     * marked usable, so with a hot-plug enumeration racing this read the
     * usable-then-attempts order can only over-count attempts, never report
     * usable > attempted (which would read a failed probe as LOADED). The
     * acquire keeps the second load after the first on every architecture. */
    uint32_t u = __atomic_load_n(&s_hid_usable, __ATOMIC_ACQUIRE);
    uint32_t a = __atomic_load_n(&s_hid_attempts, __ATOMIC_RELAXED);

    if (attempted)
        *attempted = a;
    if (usable)
        *usable = u;
}

int xhci_config_has_hid_boot(const uint8_t *cfg, uint16_t len)
{
    uint32_t offset = 0;

    if (!cfg)
        return 0;
    while (offset + 2u <= len) {
        uint8_t desc_len  = cfg[offset];
        uint8_t desc_type = cfg[offset + 1];

        if (desc_len < 2 || offset + desc_len > len)
            break;
        if (desc_type == USB_DESC_INTERFACE && desc_len >= 9) {
            const struct usb_interface_descriptor *iface =
                (const struct usb_interface_descriptor *)(cfg + offset);

            if (iface->bInterfaceClass    == USB_CLASS_HID &&
                iface->bInterfaceSubClass == USB_SUBCLASS_HID_BOOT &&
                (iface->bInterfaceProtocol == USB_PROTO_HID_KEYBOARD ||
                 iface->bInterfaceProtocol == USB_PROTO_HID_MOUSE))
                return 1;
        }
        offset += desc_len;
    }
    return 0;
}

/* xhci_hid_identify's body, counting a recognised HID boot interface into
 * `attempts`. Production passes the live counter; the test entry point passes
 * a private one, so a fixture can never touch boot accounting. */
static int hid_dma_ready(struct xhci_controller *hc, struct xhci_device *dev)
{
    if (!hc->hid_intr_active) return -1;
    dev->int_in_report_phys = hc->ops ? usb_low_pages(1) : pmm_alloc_contiguous(1);
    if (dev->int_in_report_phys == 0) return -1;
    dev->int_in_report = (uint8_t *)mm_phys_to_hhdm(dev->int_in_report_phys);
    dev_zero(dev->int_in_report, 0x1000);
    return 0;
}

/* The device entry that owns the slot of `dev` (itself unless it is one of
 * several functions). */
static struct xhci_device *slot_owner(struct xhci_device *dev)
{
    return dev->func_of ? &devices[dev->func_of - 1] : dev;
}

/* Read and parse the report descriptor of interface `iface`, whose HID
 * descriptor is somewhere in dev->config_data after it. 1 if it is a pointer. */
static int hid_read_pointer(struct xhci_controller *hc, struct xhci_device *dev, uint8_t iface)
{
    const uint8_t *c = dev->config_data;
    uint32_t len = 0, at = 0;
    int here = 0;

    while (at + 2 <= dev->config_len && c[at] >= 2 && at + c[at] <= dev->config_len) {
        if (c[at + 1] == USB_DESC_INTERFACE && c[at] >= 9) here = c[at + 2] == iface && c[at + 3] == 0;
        else if (here && c[at + 1] == USB_DESC_HID && c[at] >= 9 && c[at + 6] == USB_DESC_HID_REPORT) {
            len = (uint32_t)c[at + 7] | ((uint32_t)c[at + 8] << 8);
            break;
        }
        at += c[at];
    }
    dev->pointer.valid = 0;
    if (len == 0 || len > 4096) return 0;
    const uint8_t *b = dev_read(hc, slot_owner(dev), 0x81, USB_REQ_GET_DESCRIPTOR, USB_DESC_HID_REPORT << 8, iface,
                                (uint16_t)len);
    return b && hid_pointer_parse(b, len, &dev->pointer) && dev->pointer.max_bytes <= 1024;
}

/* Choose what the device sends. A keyboard: the fixed 8-byte boot report. A
 * mouse: its own report when it can be read (it has the wheel), else the boot
 * report. SET_IDLE 0: only on change. Many devices refuse either request, and
 * work all the same. */
static void hid_choose_protocol(struct xhci_controller *hc, struct xhci_device *dev)
{
    struct xhci_device *own = slot_owner(dev);
    uint8_t setup[8] = { 0x21, 0x0B, 0, 0, dev->hid_iface, 0, 0, 0 };     /* SET_PROTOCOL */
    int own_report = dev->hid_proto == USB_PROTO_HID_MOUSE &&
                     (dev->pointer.valid || hid_read_pointer(hc, dev, dev->hid_iface));

    if (!own_report) dev->pointer.valid = 0;
    if (!dev->hid_report_only) {
        setup[2] = own_report ? 1 : 0;
        if (xhci_control_transfer(hc, own, setup, NULL, 0, 0) != 0 && own_report) {
            /* It may be in either protocol: ask for the one that is certain. */
            setup[2] = 0;
            if (xhci_control_transfer(hc, own, setup, NULL, 0, 0) == 0) dev->pointer.valid = 0;
        }
    }
    setup[1] = 0x0A; setup[2] = 0;                                         /* SET_IDLE */
    (void)xhci_control_transfer(hc, own, setup, NULL, 0, 0);

    dev->int_in_len = 0;
    if (dev->pointer.valid && dev->pointer.max_bytes > dev->int_in_max_pkt) {
        uint32_t m = dev->int_in_max_pkt;
        dev->int_in_len = (uint16_t)((dev->pointer.max_bytes + m - 1) / m * m);
    }
}

/* The interfaces after the one xhci_hid_identify() took: the mouse of a
 * wireless receiver whose first interface is the keyboard, or a pointer that is
 * no boot device (tablet, touch screen). Each gets an entry of its own that
 * shares the slot; config_data holds just its interface. */
static void hid_other_functions(struct xhci_controller *hc, struct xhci_device *dev)
{
    const uint8_t *c = dev->config_data;
    uint32_t at = 0;

    while (at + 2 <= dev->config_len && c[at] >= 2 && at + c[at] <= dev->config_len) {
        uint32_t start = at, end = at + c[at];
        int hid = c[at + 1] == USB_DESC_INTERFACE && c[at] >= 9 && c[at + 3] == 0 && c[at + 5] == USB_CLASS_HID;
        at = end;
        if (!hid || (dev->is_hid && c[start + 2] == dev->hid_iface)) continue;
        while (end + 2 <= dev->config_len && c[end] >= 2 && end + c[end] <= dev->config_len &&
               c[end + 1] != USB_DESC_INTERFACE)
            end += c[end];

        struct xhci_device *f = device_entry();
        if (!f) return;
        f->func_of = (uint8_t)(xhci_device_index(dev) + 1);
        f->owner = hc;
        f->slot_id = dev->slot_id;
        f->port = dev->port; f->speed = dev->speed;
        f->route = dev->route; f->depth = dev->depth;
        f->hub = dev->hub; f->hub_port = dev->hub_port;
        f->tt_slot = dev->tt_slot; f->tt_port = dev->tt_port;
        f->vendor_id = dev->vendor_id; f->product_id = dev->product_id;
        f->input_ctx_phys = dev->input_ctx_phys;
        f->output_ctx_phys = dev->output_ctx_phys;
        f->max_dci = dev->max_dci;
        f->config_len = (uint16_t)(end - start);
        dev_copy(f->config_data, c + start, f->config_len);
        uint8_t *itf = f->config_data;
        int boot = itf[6] == USB_SUBCLASS_HID_BOOT &&
                   (itf[7] == USB_PROTO_HID_KEYBOARD || itf[7] == USB_PROTO_HID_MOUSE);
        if (!boot && hid_read_pointer(hc, f, itf[2])) {
            f->hid_report_only = 1;                        /* identified as a mouse from here */
            itf[6] = USB_SUBCLASS_HID_BOOT;
            itf[7] = USB_PROTO_HID_MOUSE;
            boot = 1;
        }
        if (!boot || xhci_hid_identify(hc, f) != 0) {
            f->func_of = 0;
            f->slot_id = 0;
            continue;
        }
        if (dev->max_dci < f->max_dci) dev->max_dci = f->max_dci;
        f->active = 1;
        hid_go_live(hc, f);
    }
}

void xhci_hid_service(void)
{
    uint8_t leds = keyboard_get_capslock() ? 0x02 : 0x00;

    for (int i = 0; i < XHCI_MAX_DEVICES; i++) {
        struct xhci_device *dev = &devices[i], *own;
        if (!dev->active || !dev->is_hid) continue;
        own = slot_owner(dev);
        if (dev->hid_failed && dev->hid_failures < 8) {
            dev->hid_failed = 0;
            dev->hid_failures++;
            if (xhci_recover_endpoint(dev->owner, own, XHCI_DCI(dev->int_in_ep, 1), dev->int_in_addr,
                                      &dev->int_in_ring) == 0)
                hid_go_live(dev->owner, dev);
        }
        if (dev->hid_proto == USB_PROTO_HID_KEYBOARD && dev->int_in_polling && dev->leds != leds) {
            uint8_t setup[8] = { 0x21, 0x09, 0, 2, dev->hid_iface, 0, 1, 0 };      /* SET_REPORT, output */
            uint8_t *b = (uint8_t *)mm_phys_to_hhdm(own->buf_phys);
            b[0] = leds;
            dev->leds = leds;                              /* once, whatever it answers */
            (void)xhci_control_transfer(dev->owner, own, setup, b, 1, 0);
        }
    }
}

static int hid_identify_counted(struct xhci_controller *hc,
                                struct xhci_device *dev, uint32_t *attempts)
{
    const uint8_t *buf = dev->config_data;
    uint16_t len = dev->config_len;
    uint16_t offset = 0;
    int found_hid = 0;
    int found_int_in = 0;
    int in_hid_iface = 0;
    uint8_t hid_proto = 0;

    dev->is_hid = 0;

    /* Walk the config descriptor tree linearly (bLength/bDescriptorType) */
    while (offset + 2 <= len) {
        uint8_t desc_len  = buf[offset];
        uint8_t desc_type = buf[offset + 1];

        if (desc_len < 2)
            break;
        if (offset + desc_len > len)
            break;

        if (desc_type == USB_DESC_INTERFACE && desc_len >= 9) {
            const struct usb_interface_descriptor *iface =
                (const struct usb_interface_descriptor *)(buf + offset);

            if (iface->bInterfaceClass    == USB_CLASS_HID &&
                iface->bInterfaceSubClass == USB_SUBCLASS_HID_BOOT &&
                (iface->bInterfaceProtocol == USB_PROTO_HID_KEYBOARD ||
                 iface->bInterfaceProtocol == USB_PROTO_HID_MOUSE)) {
                found_hid     = 1;
                in_hid_iface  = 1;
                hid_proto     = iface->bInterfaceProtocol;
                dev->hid_iface = iface->bInterfaceNumber;
                dev->hid_proto = hid_proto;
                found_int_in  = 0;   /* search this interface's endpoints */
            } else {
                /* A different interface descriptor ends the HID EP list */
                if (found_hid && found_int_in)
                    break;
                in_hid_iface = 0;
            }
        } else if (desc_type == USB_DESC_ENDPOINT && desc_len >= 7 && in_hid_iface) {
            const struct usb_endpoint_descriptor *ep =
                (const struct usb_endpoint_descriptor *)(buf + offset);
            uint8_t xfer_type = ep->bmAttributes & USB_EP_ATTR_TYPE_MASK;
            uint8_t is_in     = (ep->bEndpointAddress & USB_EP_DIR_IN) ? 1 : 0;

            if (xfer_type == USB_EP_ATTR_INTERRUPT && is_in && !found_int_in) {
                /* Validate untrusted descriptor fields before trusting them:
                 * EP number 0 is the control endpoint (DCI 1) -- a HID
                 * descriptor claiming it would overwrite EP0's context. The
                 * wMaxPacketSize byte count is bits 10:0 (bits 12:11 are the
                 * HS high-bandwidth transaction count, not used for boot HID);
                 * boot reports are <= 8 bytes, so cap well below that range.
                 * A bogus endpoint is skipped, not stored -- keep scanning. */
                uint8_t  ep_num  = ep->bEndpointAddress & USB_EP_NUM_MASK;
                uint16_t wmps    = ep->wMaxPacketSize;
                uint16_t max_pkt = wmps & 0x07FF;
                /* Reject high-bandwidth interrupt endpoints (bits 12:11 set):
                 * boot HID is single-transaction and we do not program the
                 * Mult / Max-ESIT-payload fields those bits imply. */
                if (ep_num != 0 && (wmps & 0x1800) == 0 &&
                    max_pkt != 0 && max_pkt <= 64) {
                    dev->int_in_addr     = ep->bEndpointAddress;
                    dev->int_in_ep       = ep_num;
                    dev->int_in_max_pkt  = max_pkt;
                    dev->int_in_interval =
                        xhci_hid_interval_encode(dev->speed, ep->bInterval);
                    found_int_in = 1;
                }
            }
        }

        offset += desc_len;
    }

    /* A recognized HID boot interface IS a HID boot device, even when none of
     * its endpoints is usable, so every failure from here on is present-but-
     * unusable rather than absent. Counting the attempt HERE (after the
     * interface match, before the endpoint check) is what lets the boot
     * load-status record split SKIPPED from FAILED: an is_hid scan can only
     * see the successes, because is_hid is set at the very tail. */
    if (found_hid)
        __atomic_fetch_add(attempts, 1u, __ATOMIC_RELAXED);

    if (!found_hid || !found_int_in) {
        klog(found_hid ? LOG_WARN : LOG_DEBUG, "usb",
             "Slot %u: no usable HID boot interface (hid=%d, int_in=%d)",
             (uint64_t)dev->slot_id, (uint64_t)found_hid, (uint64_t)found_int_in);
        return -1;
    }

    /* A boot keyboard report is a fixed 8 bytes; reject an endpoint too small
     * to carry one so the parser never reads past a short report. */
    if (hid_proto == USB_PROTO_HID_KEYBOARD && dev->int_in_max_pkt < 8) {
        klog(LOG_WARN, "usb-hid",
             "keyboard EP MaxPkt=%u < 8 -- not a boot keyboard, skipping",
             (uint64_t)dev->int_in_max_pkt);
        return -1;
    }

    /* A boot mouse report is at least 3 bytes [buttons, dx, dy]; reject an
     * endpoint too small to carry one so the parser never reads past a short
     * report. */
    if (hid_proto == USB_PROTO_HID_MOUSE && dev->int_in_max_pkt < 3) {
        klog(LOG_WARN, "usb-hid",
             "mouse EP MaxPkt=%u < 3 -- not a boot mouse, skipping",
             (uint64_t)dev->int_in_max_pkt);
        return -1;
    }

    /* Configuring the endpoint needs the controller. The classifier above is
     * also run without one (xhci_hid_test_identify), and a well-formed
     * descriptor must stop here rather than reach ctx_size(NULL). */
    if (!hc)
        return -1;

    if (hc->ops)
        goto configured;

    /* ---- Allocate Transfer Ring for the Interrupt-IN endpoint ---- */
    if (ep0_ring_init(&dev->int_in_ring) != 0) {
        klog(LOG_ERROR, "usb-hid",
             "Failed to allocate Interrupt-IN Transfer Ring");
        return -1;
    }

    /* ---- Build Input Context with the Interrupt-IN endpoint ----
     * Boot keyboards/mice are HID-only (no MSC), so the single Interrupt-IN
     * endpoint plus the Slot context is the whole configuration. */
    {
        uint32_t csz = ctx_size(hc);
        uint8_t *input_ctx = (uint8_t *)mm_phys_to_hhdm(dev->input_ctx_phys);
        struct xhci_input_ctrl_ctx *ctrl;
        struct xhci_slot_ctx *slot_ctx;
        struct xhci_ep_ctx *ep_in_ctx;
        uint32_t dci_in = XHCI_DCI(dev->int_in_ep, 1);   /* Interrupt-IN DCI */
        struct xhci_trb cmd;
        uint8_t cc;

        dev_zero(input_ctx, 33 * csz);

        /* Input Control Context: add Slot + Interrupt-IN */
        ctrl = (struct xhci_input_ctrl_ctx *)input_ctx;
        ctrl->add_flags  = XHCI_INPUT_ADD_SLOT | (1u << dci_in);
        ctrl->drop_flags = 0;

        /* Slot Context: Context Entries up to the Interrupt-IN DCI */
        slot_ctx = (struct xhci_slot_ctx *)(input_ctx + 1 * csz);
        fill_slot_ctx(slot_ctx, dev, dci_in);

        /* Interrupt-IN Endpoint Context */
        ep_in_ctx = (struct xhci_ep_ctx *)(input_ctx + (dci_in + 1) * csz);
        ep_in_ctx->field0 = XHCI_EPCTX_INTERVAL(dev->int_in_interval);
        ep_in_ctx->field1 = XHCI_EPCTX_CERR(3)
                          | XHCI_EPCTX_TYPE(XHCI_EP_TYPE_INTERRUPT_IN)
                          | XHCI_EPCTX_MAXPKT(dev->int_in_max_pkt);
        ep_in_ctx->tr_dequeue = dev->int_in_ring.phys | 1; /* DCS = 1 */
        /* Interrupt endpoints are periodic: program the Max ESIT Payload so
         * strict (bare-metal) controllers schedule a service budget. Boot HID
         * is single-transaction, so the per-interval payload == wMaxPacketSize. */
        ep_in_ctx->field4 = XHCI_EPCTX_AVG_TRB_LEN(dev->int_in_max_pkt)
                          | XHCI_EPCTX_MAX_ESIT_LO(dev->int_in_max_pkt);

        /* Submit Configure Endpoint Command */
        dev_zero(&cmd, sizeof(cmd));
        cmd.parameter = dev->input_ctx_phys;
        cmd.control   = (XHCI_TRB_CONFIG_EP << XHCI_TRB_TYPE_SHIFT)
                      | ((uint32_t)dev->slot_id << XHCI_TRB_SLOT_SHIFT);

        if (xhci_cmd_submit(hc, &cmd) != 0) {
            klog(LOG_ERROR, "usb-hid",
                 "Failed to submit Configure Endpoint command");
            ep0_ring_free(&dev->int_in_ring);
            return -1;
        }

        cc = xhci_wait_command(hc, NULL);
        if (cc != XHCI_TRB_CC_SUCCESS) {
            klog(LOG_ERROR, "usb-hid",
                 "Configure Endpoint failed (slot %u, cc=%u)",
                 (uint64_t)dev->slot_id, (uint64_t)cc);
            /* On a definite error completion the command was rejected and the
             * EP context was not applied, so the ring is safe to reclaim. On a
             * timeout (0xFF sentinel) the command may still complete later and
             * publish this ring's TR dequeue pointer into hardware -- leave the
             * page quarantined rather than risk a DMA-visible use-after-free. */
            if (cc != 0xFF)
                ep0_ring_free(&dev->int_in_ring);
            return -1;
        }
    }

configured:
    hid_choose_protocol(hc, dev);

    dev->is_hid = 1;
    if (dev->max_dci < XHCI_DCI(dev->int_in_ep, 1)) dev->max_dci = (uint8_t)XHCI_DCI(dev->int_in_ep, 1);
    klog(LOG_INFO, "usb-hid",
         "HID %s found on port %u (EP%u, interval field=%u, MaxPkt=%u)",
         hid_proto == USB_PROTO_HID_KEYBOARD ? "keyboard" : "mouse",
         (uint64_t)dev->port, (uint64_t)dev->int_in_ep,
         (uint64_t)dev->int_in_interval, (uint64_t)dev->int_in_max_pkt);

    /* The first TRB and the poller come later (hid_go_live), once the device is
     * published, so an early tick cannot drop its first report. */
    (void)hid_dma_ready(hc, dev);
    return 0;
}

int xhci_hid_identify(struct xhci_controller *hc, struct xhci_device *dev)
{
    return hid_identify_counted(hc, dev, &s_hid_attempts);
}

#ifdef KERNEL_TESTS
int xhci_hid_test_identify(struct xhci_device *dev, uint32_t *attempts)
{
    return hid_identify_counted(NULL, dev, attempts);
}
#endif

/* ---- Public API ---------------------------------------------------------- */

int xhci_enumerate_ports(struct xhci_controller *hc)
{
    int count = usb_scan_root(hc, 1);

    klog(LOG_INFO, "usb", "%u device(s) enumerated", (uint64_t)count);
    return count;
}

/* ---- Device accessors ---- */

struct xhci_device *xhci_get_device(int index)
{
    if (index < 0 || index >= XHCI_MAX_DEVICES)
        return NULL;
    return devices[index].active ? &devices[index] : NULL;
}

struct xhci_device *xhci_get_device_entry(int index)
{
    return index < 0 || index >= XHCI_MAX_DEVICES ? NULL : &devices[index];
}

/* Global, controller-independent index of a device (its slot in the shared
 * devices[] array). Unlike slot_id -- which xHCI assigns per-controller, so two
 * controllers can both hold slot 1 -- this index is unique across all
 * controllers. Per-device class state (e.g. usb_msc_info) must key off this, not
 * slot_id, or a second controller's device aliases the first one's state.
 * Returns -1 if dev does not point into devices[]. */
int xhci_device_index(const struct xhci_device *dev)
{
    /* Integer (uintptr_t) bounds, not relational pointer comparison: comparing a
     * pointer that is NOT inside devices[] with &devices[...] via < / >= is
     * undefined in C (only same-array pointers may be ordered). This helper is a
     * validation boundary for possibly-foreign pointers, so it must stay
     * well-defined. The alignment check rejects a pointer into the middle of a
     * struct. */
    uintptr_t base = (uintptr_t)&devices[0];
    uintptr_t end  = base + sizeof(devices);
    uintptr_t p    = (uintptr_t)dev;
    uintptr_t off;

    if (!dev || p < base || p >= end)
        return -1;
    off = p - base;
    if (off % sizeof(devices[0]) != 0)
        return -1;
    return (int)(off / sizeof(devices[0]));
}

#ifdef KERNEL_TESTS
struct xhci_device *xhci_test_device_slot(int index)
{
    if (index < 0 || index >= XHCI_MAX_DEVICES)
        return NULL;
    return &devices[index];
}
#endif

int xhci_msc_device_count(void)
{
    int count = 0;
    for (int i = 0; i < XHCI_MAX_DEVICES; i++) {
        if (devices[i].active && devices[i].is_msc)
            count++;
    }
    return count;
}

/* Get the N-th active MSC device (0-based). Returns device index in global array. */
int xhci_msc_device_index(int nth)
{
    int count = 0;
    for (int i = 0; i < XHCI_MAX_DEVICES; i++) {
        if (devices[i].active && devices[i].is_msc) {
            if (count == nth)
                return i;
            count++;
        }
    }
    return -1;
}
