/* ============================================================================
 * uhci.c -- USB 1 host controller, Intel's kind (UHCI)
 *
 * Every frame starts at one of eight chains of interrupt queue heads, all of
 * which end at the work queue head, where control and bulk transfers run one
 * at a time. One descriptor carries one packet.
 *
 * Reference: UHCI Design Guide 1.1.
 * ============================================================================ */

#include "kernel/drivers/usb_hc.h"
#include "kernel/drivers/pci.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "libc/string.h"

#define CMD        0x00u
#define STS        0x02u
#define INTR       0x04u
#define FRNUM      0x06u
#define FLBASE     0x08u
#define PORTSC(p)  (0x10u + ((p) - 1u) * 2u)

#define CMD_RUN    0x0001u
#define CMD_RESET  0x0002u
#define CMD_CONFIG 0x0040u
#define CMD_MAXP   0x0080u

#define P_CONNECT  0x0001u
#define P_CHANGE   0x0002u
#define P_ENABLED  0x0004u
#define P_CLEAR    0x000Au
#define P_LOW      0x0100u
#define P_RESET    0x0200u

#define END        1u
#define TYPE_QH    2u
#define DEPTH      4u
#define T_ACTIVE   (1u << 23)
#define T_STALL    (1u << 22)
#define T_BABBLE   (1u << 20)
#define T_ERRORS   ((1u << 22) | (1u << 21) | (1u << 20) | (1u << 18) | (1u << 17))
#define T_LOW      (1u << 26)
#define T_TRIES    (3u << 27)
#define T_SHORT    (1u << 29)           /* stop the queue after a short packet */
#define PID_IN     0x69u
#define PID_OUT    0xE1u
#define PID_SETUP  0x2Du
#define TDS        64u

struct td { volatile uint32_t link, status, token, buf; uint32_t pad[4]; };
struct qh { volatile uint32_t link, element, pad[2]; };
_Static_assert(sizeof(struct td) == 32 && sizeof(struct qh) == 16, "UHCI structures");

struct pool { struct qh work; uint32_t pad[4]; struct td td[TDS]; };
struct pipe { struct qh qh; uint32_t pad[4]; struct td td[TDS]; };
_Static_assert(sizeof(struct pool) <= 4096, "one page");

static uint16_t rd(struct xhci_controller *hc, uint32_t r)
{
    uint16_t v;
    __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"((uint16_t)(hc->io_base + r)));
    return v;
}
static void wr(struct xhci_controller *hc, uint32_t r, uint16_t v)
{
    __asm__ volatile("outw %0, %1" :: "a"(v), "Nd"((uint16_t)(hc->io_base + r)));
}
static void wr32(struct xhci_controller *hc, uint32_t r, uint32_t v)
{
    __asm__ volatile("outl %0, %1" :: "a"(v), "Nd"((uint16_t)(hc->io_base + r)));
}
static void fence(void) { __asm__ volatile("mfence" ::: "memory"); }
static struct pool *pool(struct xhci_controller *hc) { return (struct pool *)mm_phys_to_hhdm(hc->hw_phys); }
static uint32_t *frames(struct xhci_controller *hc) { return (uint32_t *)mm_phys_to_hhdm(hc->frames_phys); }

/* The packets of a transfer of `len` bytes, as descriptors at `base`. */
static uint32_t fill(struct td *td, uint32_t base, const struct xhci_device *dev, uint32_t ep, uint32_t pid,
                     uint32_t *toggle, uint32_t buf, uint32_t len, uint32_t packet)
{
    uint32_t n = 0, off = 0;

    do {
        uint32_t part = len - off < packet ? len - off : packet;
        td[n].buf = buf + off;
        td[n].token = pid | ((uint32_t)dev->slot_id << 8) | (ep << 15) | (*toggle << 19) |
                      (((part - 1u) & 0x7FFu) << 21);
        td[n].status = T_ACTIVE | T_TRIES | (dev->speed == USB_SPEED_LOW ? T_LOW : 0) | (pid == PID_IN ? T_SHORT : 0);
        off += part;
        td[n].link = off < len ? (base + (n + 1) * (uint32_t)sizeof *td) | DEPTH : END;
        *toggle ^= 1;
        n++;
    } while (off < len && n < TDS);
    if (off < len) td[n - 1].link = END;
    return n;
}

/* 0 while it runs. `done` gets the packets that moved, `moved` their bytes. */
static uint8_t look(const struct td *td, uint32_t n, uint32_t *done, uint32_t *moved)
{
    *done = *moved = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t s = td[i].status, got = ((s & 0x7FFu) + 1u) & 0x7FFu, want = ((td[i].token >> 21) + 1u) & 0x7FFu;
        if (s & T_ACTIVE) return 0;
        if (s & T_ERRORS)
            return s & T_BABBLE ? XHCI_TRB_CC_BABBLE : s & T_STALL && !(s & (1u << 18))
                   ? XHCI_TRB_CC_STALL : XHCI_TRB_CC_USB_TXN;
        (*done)++;
        *moved += got;
        if (got < want) return XHCI_TRB_CC_SHORT_PKT;
    }
    return XHCI_TRB_CC_SUCCESS;
}

/* One stage, from or to the bounce buffer at `off`. */
static uint8_t stage(struct xhci_controller *hc, struct xhci_device *dev, uint32_t ep, uint32_t pid, uint32_t *toggle,
                     uint32_t off, uint32_t len, uint32_t packet, uint32_t *moved, uint32_t timeout_ms)
{
    struct pool *p = pool(hc);
    uint32_t base = (uint32_t)hc->hw_phys + (uint32_t)__builtin_offsetof(struct pool, td), total = 0;

    if (packet == 0) packet = 8;
    do {
        uint32_t part = len - total < TDS * packet ? len - total : TDS * packet, first = *toggle, t = first, done, got;
        uint32_t n = fill(p->td, base, dev, ep, pid, &t, (uint32_t)hc->bounce_phys + off + total, part, packet);
        uint64_t start = usb_now_us();
        uint32_t steps = timeout_ms * 100u;
        uint8_t cc;

        fence();
        p->work.element = base;
        while (!(cc = look(p->td, n, &done, &got))) {
            if (start ? usb_now_us() - start > (uint64_t)timeout_ms * 1000u : steps-- == 0) { cc = 0xFF; break; }
            usb_wait_step();
        }
        p->work.element = END;
        fence();
        if (cc != XHCI_TRB_CC_SUCCESS) usb_delay_ms(2);    /* the frame that may be reading it is over */
        *toggle = (first + done) & 1u;
        total += got;
        *moved = total;
        if (cc != XHCI_TRB_CC_SUCCESS) return cc;
    } while (total < len);
    return XHCI_TRB_CC_SUCCESS;
}

static uint8_t uhci_control(struct xhci_controller *hc, struct xhci_device *dev, const uint8_t setup[8], void *data,
                            uint32_t len, int dir_in)
{
    uint32_t toggle = 0, moved = 0, none, packet = dev->max_packet_size ? dev->max_packet_size : 8;
    uint8_t cc;

    if (len > USB_BOUNCE_SIZE - 4096u) return 0xFF;
    memcpy(hc->bounce, setup, 8);
    if (len && !dir_in) memcpy(hc->bounce + 4096, data, len);
    cc = stage(hc, dev, 0, PID_SETUP, &toggle, 0, 8, 8, &none, 1000);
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

static uint8_t uhci_bulk(struct xhci_controller *hc, struct xhci_device *dev, void *buf, uint32_t len, int dir_in,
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

static void frame_set(struct xhci_controller *hc, uint32_t slot, uint32_t link)
{
    volatile uint32_t *f = frames(hc);
    for (uint32_t i = slot; i < 1024; i += USB_INT_SLOTS) f[i] = link;
    fence();
}

static int uhci_int_arm(struct xhci_controller *hc, struct xhci_device *dev)
{
    uint32_t len = dev->int_in_len ? dev->int_in_len : dev->int_in_max_pkt, toggle, base;
    struct pipe *p;

    if (!dev->hw_phys) {
        uint64_t page = usb_low_pages(1);
        if (!page) return -1;
        p = (struct pipe *)mm_phys_to_hhdm(page);
        dev->hw_slot = (uint8_t)usb_int_slot(hc);
        dev->hw_phys = page;
        dev->hw_toggle[0] = 0;
        p->qh.element = END;
        p->qh.link = frames(hc)[dev->hw_slot];
        frame_set(hc, dev->hw_slot, (uint32_t)page | TYPE_QH);
    }
    p = pipe_of(dev);
    base = (uint32_t)dev->hw_phys + (uint32_t)__builtin_offsetof(struct pipe, td);
    if (len > TDS * dev->int_in_max_pkt) len = TDS * dev->int_in_max_pkt;
    toggle = dev->hw_toggle[0];
    dev->hw_index = (uint8_t)fill(p->td, base, dev, dev->int_in_ep, PID_IN, &toggle, (uint32_t)dev->int_in_report_phys,
                                  len, dev->int_in_max_pkt);
    fence();
    p->qh.element = base;
    return 0;
}

static uint8_t uhci_int_poll(struct xhci_controller *hc, struct xhci_device *dev, uint32_t *actual)
{
    uint32_t done;
    uint8_t cc;

    (void)hc;
    if (!dev->hw_phys) return 0;
    cc = look(pipe_of(dev)->td, dev->hw_index, &done, actual);
    if (!cc) return 0;
    pipe_of(dev)->qh.element = END;
    dev->hw_toggle[0] = (uint8_t)((dev->hw_toggle[0] + done) & 1u);
    return cc;
}

static void uhci_int_stop(struct xhci_controller *hc, struct xhci_device *dev)
{
    uint32_t me, link;
    struct qh *before = NULL;

    if (!dev->hw_phys) return;
    me = (uint32_t)dev->hw_phys | TYPE_QH;
    for (link = frames(hc)[dev->hw_slot]; link != me && !(link & END); link = before->link)
        before = (struct qh *)mm_phys_to_hhdm(link & ~15u);
    if (link == me) {
        if (before) before->link = pipe_of(dev)->qh.link;
        else frame_set(hc, dev->hw_slot, pipe_of(dev)->qh.link);
    }
    fence();
    usb_delay_ms(3);
    pmm_free_frame(dev->hw_phys);
    dev->hw_phys = 0;
}

/* ---- Root ports --------------------------------------------------------- */

static uint32_t uhci_port(struct xhci_controller *hc, uint32_t port)
{
    uint16_t v = rd(hc, PORTSC(port));
    return ((v & P_CONNECT) ? XHCI_PORTSC_CCS : 0) | ((v & P_CHANGE) ? XHCI_PORTSC_CSC : 0);
}

static void uhci_port_ack(struct xhci_controller *hc, uint32_t port)
{
    wr(hc, PORTSC(port), rd(hc, PORTSC(port)));
}

static uint8_t uhci_port_reset(struct xhci_controller *hc, uint32_t port)
{
    uint16_t v = rd(hc, PORTSC(port));

    wr(hc, PORTSC(port), (uint16_t)((v & ~(P_CLEAR | P_ENABLED)) | P_RESET));
    usb_delay_ms(50);
    wr(hc, PORTSC(port), (uint16_t)(rd(hc, PORTSC(port)) & ~(P_CLEAR | P_RESET)));
    usb_delay_ms(1);
    for (int i = 0; i < 10; i++) {
        v = rd(hc, PORTSC(port));
        if (!(v & P_CONNECT)) return 0;
        if (v & P_ENABLED) {
            usb_delay_ms(20);
            return v & P_LOW ? USB_SPEED_LOW : USB_SPEED_FULL;
        }
        /* A change bit left set keeps some controllers from enabling the port. */
        wr(hc, PORTSC(port), (uint16_t)(v | P_CLEAR | P_ENABLED));
        usb_delay_ms(10);
    }
    return 0;
}

static const struct usb_host_ops s_ops = {
    .name = "UHCI", .port = uhci_port, .port_ack = uhci_port_ack, .port_reset = uhci_port_reset,
    .control = uhci_control, .bulk = uhci_bulk,
    .int_arm = uhci_int_arm, .int_poll = uhci_int_poll, .int_stop = uhci_int_stop,
};

int uhci_start(struct xhci_controller *hc)
{
    /* No more keyboard emulation, and its status cleared (UHCI 5.2.1). */
    pci_write16(hc->pci_bus, hc->pci_dev, hc->pci_func, 0xC0, 0x8F00);
    wr(hc, INTR, 0);
    wr(hc, CMD, CMD_RESET);
    for (uint32_t ms = 0; rd(hc, CMD) & CMD_RESET; ms++) {
        if (ms > 50) return -1;
        usb_delay_ms(1);
    }
    hc->hw_phys = usb_low_pages(1);
    hc->frames_phys = usb_low_pages(1);
    if (!hc->hw_phys || !hc->frames_phys) return -1;
    pool(hc)->work.link = END;
    pool(hc)->work.element = END;
    for (uint32_t i = 0; i < 1024; i++) frames(hc)[i] = (uint32_t)hc->hw_phys | TYPE_QH;
    fence();
    wr(hc, INTR, 0);
    wr(hc, FRNUM, 0);
    wr32(hc, FLBASE, (uint32_t)hc->frames_phys);
    wr(hc, STS, 0x3F);
    wr(hc, CMD, CMD_RUN | CMD_CONFIG | CMD_MAXP);

    /* Bit 7 of a port register always reads 1; there are two at least. */
    for (hc->max_ports = 0; hc->max_ports < 7; hc->max_ports++) {
        uint16_t v = rd(hc, PORTSC(hc->max_ports + 1));
        if (!(v & 0x80) || v == 0xFFFF) break;
    }
    if (hc->max_ports < 2 || hc->max_ports > 7) hc->max_ports = 2;
    hc->ops = &s_ops;
    return 0;
}
