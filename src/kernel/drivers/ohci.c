/* ============================================================================
 * ohci.c -- USB 1 host controller, the kind of AMD, NVIDIA and others (OHCI)
 *
 * One endpoint descriptor for control transfers and one for bulk transfers,
 * aimed at the device of the moment; one more per interrupt endpoint, in eight
 * of the 32 periodic lists' heads. The controller reports in each transfer
 * descriptor how it ended, and that is all that is read.
 *
 * Reference: OpenHCI specification 1.0a.
 * ============================================================================ */

#include "kernel/drivers/usb_hc.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "libc/string.h"

#define CONTROL      0x04u
#define COMMAND      0x08u
#define INT_STATUS   0x0Cu
#define INT_DISABLE  0x14u
#define HCCA         0x18u
#define CONTROL_HEAD 0x20u
#define CONTROL_CUR  0x24u
#define BULK_HEAD    0x28u
#define BULK_CUR     0x2Cu
#define FM_INTERVAL  0x34u
#define PERIODIC     0x40u
#define RH_A         0x48u
#define RH_STATUS    0x50u
#define PORT(p)      (0x54u + ((p) - 1u) * 4u)

#define CTL_LISTS    0x37u              /* bulk, control and periodic lists; 4:1 */
#define CTL_RUN      0x80u
#define CTL_SMM      0x100u             /* the firmware's driver has the controller */
#define CMD_RESET    0x01u
#define CMD_CONTROL  0x02u
#define CMD_BULK     0x04u
#define CMD_TAKE     0x08u

#define P_CONNECT    0x00000001u
#define P_ENABLED    0x00000002u
#define P_RESET      0x00000010u
#define P_POWER      0x00000100u
#define P_LOW        0x00000200u
#define P_CHANGE     0x00010000u
#define P_RESET_DONE 0x00100000u
#define P_CHANGES    0x001F0000u

#define E_LOW        (1u << 13)
#define E_SKIP       (1u << 14)
#define H_HALTED     1u
#define H_TOGGLE     2u
#define T_SHORT_OK   (1u << 18)
#define T_QUIET      (7u << 21)
#define T_UNUSED     (0xFu << 28)
#define PID_SETUP    0u
#define PID_OUT      1u
#define PID_IN       2u
#define TDS          16u

struct ed { volatile uint32_t info, tail, head, next; };
struct td { volatile uint32_t info, buf, next, end; };

struct pool {                           /* two pages: the HCCA first */
    volatile uint32_t periodic[32], done[32];
    uint32_t pad[960];
    struct ed control, bulk;
    struct td td[TDS + 1];
};
struct pipe { struct ed ed; struct td td[2]; };

static uint32_t rd(struct xhci_controller *hc, uint32_t r) { return *(volatile uint32_t *)(hc->mmio_base + r); }
static void wr(struct xhci_controller *hc, uint32_t r, uint32_t v) { *(volatile uint32_t *)(hc->mmio_base + r) = v; }
static void fence(void) { __asm__ volatile("mfence" ::: "memory"); }
static struct pool *pool(struct xhci_controller *hc) { return (struct pool *)mm_phys_to_hhdm(hc->hw_phys); }
static uint32_t at(struct xhci_controller *hc, const volatile void *p)
{
    return (uint32_t)(hc->hw_phys + (uint64_t)((uintptr_t)p - (uintptr_t)pool(hc)));
}

static uint32_t aim(const struct xhci_device *dev, uint32_t ep, uint32_t packet)
{
    return dev->slot_id | (ep << 7) | (dev->speed == USB_SPEED_LOW ? E_LOW : 0) | (packet << 16);
}

static uint8_t verdict(uint32_t info)
{
    switch (info >> 28) {
    case 0:  return XHCI_TRB_CC_SUCCESS;
    case 4:  return XHCI_TRB_CC_STALL;
    case 8:  return XHCI_TRB_CC_BABBLE;
    case 9:  return XHCI_TRB_CC_SHORT_PKT;
    case 14:
    case 15: return 0;
    default: return XHCI_TRB_CC_USB_TXN;
    }
}

/* One stage, from or to the bounce buffer at `off` (a page boundary). A page
 * per descriptor; a short packet stops the endpoint, so that the descriptors
 * after it do not take what follows. */
static uint8_t stage(struct xhci_controller *hc, struct xhci_device *dev, uint32_t ep, uint32_t pid, uint32_t *toggle,
                     uint32_t off, uint32_t len, uint32_t packet, uint32_t *moved, uint32_t timeout_ms)
{
    struct pool *p = pool(hc);
    struct ed *e = ep ? &p->bulk : &p->control;
    uint32_t n = 0, done = 0, steps = timeout_ms * 100u, buf = (uint32_t)hc->bounce_phys + off;
    uint64_t start = usb_now_us();
    uint8_t cc = 0;

    do {
        uint32_t part = len - done < 4096u ? len - done : 4096u;
        p->td[n].info = T_UNUSED | T_QUIET | (pid << 19);
        p->td[n].buf = part ? buf + done : 0;
        p->td[n].end = part ? buf + done + part - 1u : 0;
        p->td[n].next = at(hc, &p->td[n + 1]);
        done += part;
        n++;
    } while (done < len && n < TDS);

    e->info = aim(dev, ep, packet) | E_SKIP;
    e->tail = at(hc, &p->td[n]);
    e->head = at(hc, &p->td[0]) | (*toggle ? H_TOGGLE : 0);
    fence();
    e->info = aim(dev, ep, packet);
    fence();
    wr(hc, COMMAND, ep ? CMD_BULK : CMD_CONTROL);

    *moved = 0;
    for (uint32_t i = 0; i < n; ) {
        cc = verdict(p->td[i].info);
        if (cc) {
            uint32_t part = len - i * 4096u < 4096u ? len - i * 4096u : 4096u;
            if (cc != XHCI_TRB_CC_SUCCESS) {
                /* How far it got is written after the code. */
                usb_delay_ms(1);
                uint32_t rest = p->td[i].buf ? p->td[i].end - p->td[i].buf + 1u : 0;
                *moved += rest <= part ? part - rest : 0;
                break;
            }
            *moved += part;
            i++;
            continue;
        }
        if (start ? usb_now_us() - start > (uint64_t)timeout_ms * 1000u : steps-- == 0) { cc = 0xFF; break; }
        usb_wait_step();
    }
    /* The descriptor is written before the endpoint's head: wait for that too,
     * or it would land on the next transfer. */
    start = usb_now_us();
    for (steps = 0; cc == XHCI_TRB_CC_SUCCESS && (e->head & ~15u) != e->tail; steps++) {
        if (start ? usb_now_us() - start > 50000 : steps > 5000) break;
        usb_wait_step();
    }
    e->info |= E_SKIP;
    fence();
    if (cc != XHCI_TRB_CC_SUCCESS) usb_delay_ms(2);
    *toggle = (e->head & H_TOGGLE) != 0;
    e->head = e->tail;
    fence();
    wr(hc, INT_STATUS, 0x02);                              /* the done queue may be written again */
    return cc;
}

static uint8_t ohci_control(struct xhci_controller *hc, struct xhci_device *dev, const uint8_t setup[8], void *data,
                            uint32_t len, int dir_in)
{
    uint32_t toggle = 0, moved = 0, none, packet = dev->max_packet_size ? dev->max_packet_size : 8;
    uint8_t cc;

    if (len > USB_BOUNCE_SIZE - 4096u) return 0xFF;
    memcpy(hc->bounce, setup, 8);
    if (len && !dir_in) memcpy(hc->bounce + 4096, data, len);
    cc = stage(hc, dev, 0, PID_SETUP, &toggle, 0, 8, packet, &none, 1000);
    if (cc != XHCI_TRB_CC_SUCCESS) return cc;
    toggle = 1;
    if (len) {
        cc = stage(hc, dev, 0, dir_in ? PID_IN : PID_OUT, &toggle, 4096, len, packet, &moved, 1000);
        if (cc != XHCI_TRB_CC_SUCCESS && cc != XHCI_TRB_CC_SHORT_PKT) return cc;
        if (dir_in) memcpy(data, hc->bounce + 4096, moved);
    }
    toggle = 1;
    return stage(hc, dev, 0, len && dir_in ? PID_OUT : PID_IN, &toggle, 0, 0, packet, &none, 1000);
}

static uint8_t ohci_bulk(struct xhci_controller *hc, struct xhci_device *dev, void *buf, uint32_t len, int dir_in,
                         uint32_t *moved)
{
    uint32_t done = 0, packet = dir_in ? dev->bulk_in_max_pkt : dev->bulk_out_max_pkt;
    uint8_t cc;

    do {
        uint32_t part = len - done < USB_BOUNCE_SIZE ? len - done : USB_BOUNCE_SIZE, got = 0;
        uint32_t toggle = dev->hw_toggle[dir_in ? 1 : 0];
        if (!dir_in) memcpy(hc->bounce, (uint8_t *)buf + done, part);
        cc = stage(hc, dev, dir_in ? dev->bulk_in_ep : dev->bulk_out_ep, dir_in ? PID_IN : PID_OUT, &toggle, 0, part,
                   packet, &got, USB_BULK_TIMEOUT_MS);
        dev->hw_toggle[dir_in ? 1 : 0] = (uint8_t)toggle;
        if (dir_in) memcpy((uint8_t *)buf + done, hc->bounce, got);
        done += got;
        *moved = done;
        if (cc != XHCI_TRB_CC_SUCCESS) return cc;
    } while (done < len);
    return cc;
}

/* ---- Interrupt endpoints ------------------------------------------------ */

static struct pipe *pipe_of(struct xhci_device *dev) { return (struct pipe *)mm_phys_to_hhdm(dev->hw_phys); }

static void slot_set(struct xhci_controller *hc, uint32_t slot, uint32_t ed)
{
    for (uint32_t i = slot; i < 32; i += USB_INT_SLOTS) pool(hc)->periodic[i] = ed;
    fence();
}

static uint32_t int_len(const struct xhci_device *dev)
{
    return dev->int_in_len ? dev->int_in_len : dev->int_in_max_pkt;
}

static int ohci_int_arm(struct xhci_controller *hc, struct xhci_device *dev)
{
    struct pipe *p;
    uint32_t base, i;

    if (!dev->hw_phys) {
        uint64_t page = usb_low_pages(1);
        if (!page) return -1;
        p = (struct pipe *)mm_phys_to_hhdm(page);
        base = (uint32_t)page + 16;
        dev->hw_slot = (uint8_t)usb_int_slot(hc);
        dev->hw_phys = page;
        dev->hw_index = 1;
        p->ed.info = aim(dev, dev->int_in_ep, dev->int_in_max_pkt);
        p->ed.head = p->ed.tail = base;                    /* nothing to do yet */
        p->ed.next = pool(hc)->periodic[dev->hw_slot];
        fence();
        slot_set(hc, dev->hw_slot, (uint32_t)page);
    }
    p = pipe_of(dev);
    base = (uint32_t)dev->hw_phys + 16;
    i = dev->hw_index ^= 1;
    p->td[i].buf = (uint32_t)dev->int_in_report_phys;
    p->td[i].end = (uint32_t)dev->int_in_report_phys + int_len(dev) - 1u;
    p->td[i].next = base + (i ^ 1u) * 16u;
    p->td[i].info = T_UNUSED | T_QUIET | T_SHORT_OK | (PID_IN << 19);
    fence();
    p->ed.tail = base + (i ^ 1u) * 16u;                    /* the other one: where it stops */
    return 0;
}

static uint8_t ohci_int_poll(struct xhci_controller *hc, struct xhci_device *dev, uint32_t *actual)
{
    struct pipe *p;
    uint8_t cc;
    uint32_t i, rest;

    if (!dev->hw_phys) return 0;
    p = pipe_of(dev);
    i = dev->hw_index;
    cc = verdict(p->td[i].info);
    if (!cc) return 0;
    if (cc == XHCI_TRB_CC_SUCCESS && (p->ed.head & ~15u) != p->ed.tail) return 0;     /* being retired */
    rest = p->td[i].buf ? p->td[i].end - p->td[i].buf + 1u : 0;
    *actual = rest <= int_len(dev) ? int_len(dev) - rest : 0;
    wr(hc, INT_STATUS, 0x02);
    return cc;
}

static void ohci_int_stop(struct xhci_controller *hc, struct xhci_device *dev)
{
    uint32_t me, link;
    struct ed *before = NULL;

    if (!dev->hw_phys) return;
    me = (uint32_t)dev->hw_phys;
    pipe_of(dev)->ed.info |= E_SKIP;
    for (link = pool(hc)->periodic[dev->hw_slot]; link != me && link; link = before->next)
        before = (struct ed *)mm_phys_to_hhdm(link);
    if (link == me) {
        if (before) before->next = pipe_of(dev)->ed.next;
        else slot_set(hc, dev->hw_slot, pipe_of(dev)->ed.next);
    }
    fence();
    usb_delay_ms(3);
    pmm_free_frame(dev->hw_phys);
    dev->hw_phys = 0;
}

/* ---- Root ports --------------------------------------------------------- */

static uint32_t ohci_port(struct xhci_controller *hc, uint32_t port)
{
    uint32_t v = rd(hc, PORT(port));
    return ((v & P_CONNECT) ? XHCI_PORTSC_CCS : 0) | ((v & P_CHANGE) ? XHCI_PORTSC_CSC : 0);
}

static void ohci_port_ack(struct xhci_controller *hc, uint32_t port) { wr(hc, PORT(port), P_CHANGES); }

static uint8_t ohci_port_reset(struct xhci_controller *hc, uint32_t port)
{
    uint32_t v = 0;

    /* The controller times 10 ms; a root port owes the device 50. */
    for (int i = 0; i < 5; i++) {
        uint32_t ms = 0;
        wr(hc, PORT(port), P_RESET);
        do {
            usb_delay_ms(1);
            v = rd(hc, PORT(port));
        } while (!(v & P_RESET_DONE) && ++ms < 100);
        wr(hc, PORT(port), P_RESET_DONE);
        if (!(v & P_RESET_DONE) || !(v & P_CONNECT)) return 0;
    }
    usb_delay_ms(20);
    v = rd(hc, PORT(port));
    if (!(v & P_CONNECT) || !(v & P_ENABLED)) return 0;
    return v & P_LOW ? USB_SPEED_LOW : USB_SPEED_FULL;
}

static const struct usb_host_ops s_ops = {
    .name = "OHCI", .port = ohci_port, .port_ack = ohci_port_ack, .port_reset = ohci_port_reset,
    .control = ohci_control, .bulk = ohci_bulk,
    .int_arm = ohci_int_arm, .int_poll = ohci_int_poll, .int_stop = ohci_int_stop,
};

int ohci_start(struct xhci_controller *hc)
{
    uint32_t fi, ms;
    struct pool *p;

    if ((rd(hc, 0) & 0xFF) != 0x10 && (rd(hc, 0) & 0xFF) != 0x11) return -1;
    if (rd(hc, CONTROL) & CTL_SMM) {
        wr(hc, COMMAND, CMD_TAKE);
        for (ms = 0; ms < 1000 && (rd(hc, CONTROL) & CTL_SMM); ms++) usb_delay_ms(1);
    }
    wr(hc, INT_DISABLE, 0x80000000u);
    fi = rd(hc, FM_INTERVAL) & 0x3FFFu;
    if (fi < 0x2E00 || fi > 0x2F80) fi = 0x2EDF;           /* 12000 bit times, give or take */

    hc->hw_phys = usb_low_pages(2);
    if (!hc->hw_phys) return -1;
    p = pool(hc);
    p->control.info = p->bulk.info = E_SKIP;
    fence();

    wr(hc, CONTROL, 0);                                    /* reset on the bus */
    (void)rd(hc, CONTROL);
    usb_delay_ms(50);
    wr(hc, COMMAND, CMD_RESET);
    uint64_t start = usb_now_us();
    for (uint32_t n = 0; rd(hc, COMMAND) & CMD_RESET; n++)
        if (start ? usb_now_us() - start > 1000 : n > 100000) return -1;

    /* Suspended now, and it must run within 2 ms: no sleep here. */
    wr(hc, FM_INTERVAL, (((fi - 210u) * 6u / 7u) << 16) | fi | ((rd(hc, FM_INTERVAL) & 0x80000000u) ^ 0x80000000u));
    wr(hc, PERIODIC, fi * 9u / 10u);
    wr(hc, HCCA, (uint32_t)hc->hw_phys);
    wr(hc, CONTROL_HEAD, at(hc, &p->control));
    wr(hc, CONTROL_CUR, 0);
    wr(hc, BULK_HEAD, at(hc, &p->bulk));
    wr(hc, BULK_CUR, 0);
    wr(hc, INT_DISABLE, 0xC000007Fu);
    wr(hc, INT_STATUS, 0x4000007Fu);
    wr(hc, CONTROL, CTL_LISTS | CTL_RUN);

    uint32_t a = rd(hc, RH_A);
    hc->max_ports = a & 0xFF;
    if (hc->max_ports > 15) hc->max_ports = 15;
    wr(hc, RH_STATUS, 0x00010000u);                        /* power on, all ports */
    for (uint32_t i = 1; i <= hc->max_ports; i++) wr(hc, PORT(i), P_POWER);
    usb_delay_ms(((a >> 24) * 2u) + 2u);
    hc->ops = &s_ops;
    return 0;
}
