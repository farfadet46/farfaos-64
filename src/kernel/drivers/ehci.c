/* ============================================================================
 * ehci.c -- USB 2 host controller (EHCI)
 *
 * High-speed devices, and slow ones behind a high-speed hub (which most PCs of
 * 2010 to 2013 have inside). A slow device on a root port is handed to the
 * USB 1 companion controller, which sees it appear.
 *
 * The asynchronous list holds a head that never works; the one transfer that
 * runs is linked after it, and unlinked when it is over. Each interrupt
 * endpoint has a queue head in one of eight periodic lists, with two transfer
 * descriptors: the free one is always the one the controller stops at, so a
 * report is asked for without touching the queue head.
 *
 * Reference: EHCI specification 1.0, chapters 2 to 4.
 * ============================================================================ */

#include "kernel/drivers/usb_hc.h"
#include "kernel/drivers/pci.h"
#include "kernel/klog.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "libc/string.h"

#define CMD          0x00u
#define STS          0x04u
#define INTR         0x08u
#define SEGMENT      0x10u
#define PERIODIC     0x14u
#define ASYNC        0x18u
#define CONFIG       0x40u
#define PORTSC(p)    (0x44u + ((p) - 1u) * 4u)

#define CMD_RUN      0x01u
#define CMD_RESET    0x02u
#define CMD_PERIODIC 0x10u
#define CMD_ASYNC    0x20u
#define CMD_DOORBELL 0x40u
#define STS_ADVANCE  0x20u
#define STS_HALTED   0x1000u

#define P_CONNECT    0x0001u
#define P_CHANGE     0x0002u
#define P_ENABLED    0x0004u
#define P_CLEAR      0x002Au            /* the bits that a 1 clears */
#define P_RESET      0x0100u
#define P_POWER      0x1000u
#define P_COMPANION  0x2000u

#define END          1u
#define TYPE_QH      2u
#define TOK_ACTIVE   0x80u
#define TOK_HALTED   0x40u
#define TOK_BABBLE   0x10u
#define TOK_ERRORS   (3u << 10)         /* tries left */
#define TOK_TOGGLE   0x80000000u
#define PID_OUT      0u
#define PID_IN       1u
#define PID_SETUP    2u

#define CHUNK        16384u             /* per descriptor: a multiple of every packet size */
#define TDS          4u

struct td {
    volatile uint32_t next, alt, token, buf[5], buf_hi[5], pad[3];
};
struct qh {
    volatile uint32_t link, chr, cap, cur;
    volatile uint32_t next, alt, token, buf[5], buf_hi[5];
    uint32_t pad[15];
};
_Static_assert(sizeof(struct td) == 64 && sizeof(struct qh) == 128, "EHCI structures");

struct pool {                           /* one page */
    struct qh head, work;
    struct td td[TDS + 2], dead;        /* dead: never active, where a short transfer stops */
};
struct pipe {                           /* one page per interrupt endpoint */
    struct qh qh;
    struct td td[2];
};

static uint32_t rd(struct xhci_controller *hc, uint32_t r) { return *(volatile uint32_t *)(hc->op_base + r); }
static void wr(struct xhci_controller *hc, uint32_t r, uint32_t v) { *(volatile uint32_t *)(hc->op_base + r) = v; }
static struct pool *pool(struct xhci_controller *hc) { return (struct pool *)mm_phys_to_hhdm(hc->hw_phys); }
static uint32_t at(struct xhci_controller *hc, const volatile void *p)
{
    return (uint32_t)(hc->hw_phys + (uint64_t)((uintptr_t)p - (uintptr_t)pool(hc)));
}
static void fence(void) { __asm__ volatile("mfence" ::: "memory"); }

static void td_fill(struct td *t, uint32_t next, uint32_t alt, uint32_t pid, uint32_t toggle, uint64_t buf,
                    uint32_t len)
{
    t->next = next;
    t->alt = alt;
    for (uint32_t i = 0; i < 5; i++) {
        t->buf[i] = len ? (uint32_t)(i ? (buf & ~0xFFFull) + i * 4096u : buf) : 0;
        t->buf_hi[i] = 0;
    }
    fence();
    t->token = toggle | (len << 16) | TOK_ERRORS | (pid << 8) | TOK_ACTIVE;
}

static uint8_t td_verdict(uint32_t token)
{
    if (!(token & TOK_HALTED)) return XHCI_TRB_CC_SUCCESS;
    if (token & TOK_BABBLE) return XHCI_TRB_CC_BABBLE;
    return token & TOK_ERRORS ? XHCI_TRB_CC_STALL : XHCI_TRB_CC_USB_TXN;
}

/* What a queue head says of its device: speed, address, and for a slow device
 * the hub that translates. */
static void qh_aim(struct qh *q, const struct xhci_device *dev, uint32_t ep, uint32_t packet, int control,
                   uint32_t masks)
{
    uint32_t eps = dev->speed == USB_SPEED_HIGH ? 2u : dev->speed == USB_SPEED_LOW ? 1u : 0u;

    q->chr = dev->slot_id | (ep << 8) | (eps << 12) | (control ? 1u << 14 : 0) | (packet << 16) |
             (control && eps != 2 ? 1u << 27 : 0);
    q->cap = masks | (1u << 30);
    if (eps != 2) q->cap |= ((uint32_t)dev->tt_slot << 16) | ((uint32_t)dev->tt_port << 23);
}

static void doorbell(struct xhci_controller *hc)
{
    wr(hc, STS, STS_ADVANCE);
    wr(hc, CMD, rd(hc, CMD) | CMD_DOORBELL);
}

/* Until the controller has answered the doorbell; 20 ms at most, some lose it. */
static void advance_wait(struct xhci_controller *hc, uint32_t rung)
{
    uint64_t start = usb_now_us();

    for (uint32_t steps = 0; rung && !(rd(hc, STS) & STS_ADVANCE) && steps < 2000; steps++) {
        if (start && usb_now_us() - start > 20000) break;
        usb_wait_step();
    }
    wr(hc, STS, STS_ADVANCE);
}

/* Run td[0..n) on the work queue head. `n` descriptors are consecutive; with
 * `status`, the last one also runs after a short one. Returns the code and the
 * bytes the data descriptors [first, last] left out. */
static uint8_t run(struct xhci_controller *hc, uint32_t n, int status, uint32_t toggle, uint32_t *left,
                   uint32_t *toggle_out, uint32_t timeout_ms)
{
    struct pool *p = pool(hc);
    uint64_t start = usb_now_us();
    uint32_t steps = timeout_ms * 100u;
    uint8_t cc = 0;

    p->work.cur = 0;
    p->work.next = at(hc, &p->td[0]);
    p->work.alt = END;
    p->work.token = toggle;
    for (uint32_t i = 0; i < 5; i++) p->work.buf[i] = p->work.buf_hi[i] = 0;
    p->work.link = at(hc, &p->head) | TYPE_QH;
    fence();
    p->head.link = at(hc, &p->work) | TYPE_QH;
    fence();
    /* The controller walks its list by itself. An emulated one sleeps between
     * two looks, and the doorbell wakes it. */
    doorbell(hc);

    *left = 0;
    while (!cc) {
        for (uint32_t i = 0; i < n; i++) {
            uint32_t t = p->td[i].token, rest = (t >> 16) & 0x7FFFu;
            if (t & TOK_ACTIVE) break;
            cc = td_verdict(t);
            if (cc != XHCI_TRB_CC_SUCCESS) break;
            if (rest && !(status && i == n - 1)) {         /* short: the rest does not run */
                *left = rest;
                if (!status) { cc = XHCI_TRB_CC_SHORT_PKT; break; }
                i = n - 2;                                 /* the status stage does */
            }
            if (i != n - 1) cc = 0;
        }
        if (cc) break;
        if (start ? usb_now_us() - start > (uint64_t)timeout_ms * 1000u : steps-- == 0) { cc = 0xFF; break; }
        usb_wait_step();
    }

    /* Unlink, and wait until the controller holds no copy. */
    p->head.link = at(hc, &p->head) | TYPE_QH;
    fence();
    advance_wait(hc, rd(hc, CMD) & CMD_DOORBELL);          /* the first ring, if it is not over */
    doorbell(hc);
    advance_wait(hc, 1);
    if (toggle_out) *toggle_out = p->work.token & TOK_TOGGLE;
    return cc;
}

static uint8_t ehci_control(struct xhci_controller *hc, struct xhci_device *dev, const uint8_t setup[8], void *data,
                            uint32_t len, int dir_in)
{
    struct pool *p = pool(hc);
    uint32_t n = 0, last = len ? 2 : 1, left;
    uint8_t cc;

    if (len > CHUNK) return 0xFF;
    memcpy(hc->bounce, setup, 8);
    if (len && !dir_in) memcpy(hc->bounce + 4096, data, len);
    qh_aim(&p->work, dev, 0, dev->max_packet_size ? dev->max_packet_size : 8, 1, 0);
    td_fill(&p->td[n++], at(hc, &p->td[1]), END, PID_SETUP, 0, hc->bounce_phys, 8);
    if (len)
        td_fill(&p->td[n++], at(hc, &p->td[last]), at(hc, &p->td[last]), dir_in ? PID_IN : PID_OUT, TOK_TOGGLE,
                hc->bounce_phys + 4096, len);
    td_fill(&p->td[n++], END, END, len && dir_in ? PID_OUT : PID_IN, TOK_TOGGLE, 0, 0);
    cc = run(hc, n, 1, 0, &left, NULL, 1000);
    if (cc == XHCI_TRB_CC_SUCCESS && len && dir_in) memcpy(data, hc->bounce + 4096, len - left);
    return cc;
}

static uint8_t ehci_bulk(struct xhci_controller *hc, struct xhci_device *dev, void *buf, uint32_t len, int dir_in,
                         uint32_t *moved)
{
    struct pool *p = pool(hc);
    uint32_t ep = dir_in ? dev->bulk_in_ep : dev->bulk_out_ep, done = 0;
    uint32_t packet = dir_in ? dev->bulk_in_max_pkt : dev->bulk_out_max_pkt;
    uint8_t cc;

    do {
        uint32_t want = len - done < TDS * CHUNK ? len - done : TDS * CHUNK, n = 0, left, toggle;
        if (!dir_in) memcpy(hc->bounce, (uint8_t *)buf + done, want);
        qh_aim(&p->work, dev, ep, packet, 0, 0);
        do {
            uint32_t off = n * CHUNK, part = want - off < CHUNK ? want - off : CHUNK;
            int end = off + part >= want;
            td_fill(&p->td[n], end ? END : at(hc, &p->td[n + 1]), at(hc, &p->dead), dir_in ? PID_IN : PID_OUT, 0,
                    hc->bounce_phys + off, part);
            n++;
            if (end) break;
        } while (1);
        cc = run(hc, n, 0, dev->hw_toggle[dir_in ? 1 : 0] ? TOK_TOGGLE : 0, &left, &toggle, USB_BULK_TIMEOUT_MS);
        dev->hw_toggle[dir_in ? 1 : 0] = toggle != 0;
        if (cc != XHCI_TRB_CC_SUCCESS && cc != XHCI_TRB_CC_SHORT_PKT) return cc;
        uint32_t got = 0;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t off = i * CHUNK, part = want - off < CHUNK ? want - off : CHUNK;
            uint32_t t = p->td[i].token;
            if (t & TOK_ACTIVE) break;
            got += part - ((t >> 16) & 0x7FFFu);
        }
        if (dir_in) memcpy((uint8_t *)buf + done, hc->bounce, got);
        done += got;
        *moved = done;
        if (cc == XHCI_TRB_CC_SHORT_PKT) return cc;
    } while (done < len);
    return cc;
}

/* ---- Interrupt endpoints ------------------------------------------------ */

static struct pipe *pipe_of(struct xhci_device *dev) { return (struct pipe *)mm_phys_to_hhdm(dev->hw_phys); }

static uint32_t *frames(struct xhci_controller *hc) { return (uint32_t *)mm_phys_to_hhdm(hc->frames_phys); }

static void frame_set(struct xhci_controller *hc, uint32_t slot, uint32_t link)
{
    volatile uint32_t *f = frames(hc);
    for (uint32_t i = slot; i < 1024; i += USB_INT_SLOTS) f[i] = link;
    fence();
}

static uint32_t int_len(const struct xhci_device *dev)
{
    return dev->int_in_len ? dev->int_in_len : dev->int_in_max_pkt;
}

static int ehci_int_arm(struct xhci_controller *hc, struct xhci_device *dev)
{
    struct pipe *p;
    uint32_t base;

    if (!dev->hw_phys) {
        uint64_t page = usb_low_pages(1);
        if (!page) return -1;
        p = (struct pipe *)mm_phys_to_hhdm(page);
        dev->hw_slot = (uint8_t)usb_int_slot(hc);
        dev->hw_phys = page;
        dev->hw_index = 1;
        base = (uint32_t)page;
        p->td[0].next = base + 192; p->td[0].alt = END;
        p->td[1].next = base + 128; p->td[1].alt = END;
        /* Start in microframe 0; a slow device's answer is fetched from its hub
         * in microframes 2 to 4. */
        qh_aim(&p->qh, dev, dev->int_in_ep, dev->int_in_max_pkt, 0, dev->speed == USB_SPEED_HIGH ? 0x01u : 0x1C01u);
        p->qh.next = base + 128;
        p->qh.alt = END;
        p->qh.link = frames(hc)[dev->hw_slot];
        frame_set(hc, dev->hw_slot, base | TYPE_QH);
    }
    p = pipe_of(dev);
    base = (uint32_t)dev->hw_phys;
    dev->hw_index ^= 1;
    td_fill(&p->td[dev->hw_index], dev->hw_index ? base + 128 : base + 192, END, PID_IN, 0, dev->int_in_report_phys,
            int_len(dev));
    return 0;
}

static uint8_t ehci_int_poll(struct xhci_controller *hc, struct xhci_device *dev, uint32_t *actual)
{
    uint32_t t, rest;

    (void)hc;
    if (!dev->hw_phys) return 0;
    t = pipe_of(dev)->td[dev->hw_index].token;
    if (t & TOK_ACTIVE) return 0;
    rest = (t >> 16) & 0x7FFFu;
    *actual = rest <= int_len(dev) ? int_len(dev) - rest : 0;
    return td_verdict(t);
}

static void ehci_int_stop(struct xhci_controller *hc, struct xhci_device *dev)
{
    uint32_t me, link;
    struct qh *before = NULL;

    if (!dev->hw_phys) return;
    me = (uint32_t)dev->hw_phys | TYPE_QH;
    for (link = frames(hc)[dev->hw_slot]; link != me && !(link & END); link = before->link)
        before = (struct qh *)mm_phys_to_hhdm(link & ~31u);
    if (link == me) {
        if (before) before->link = pipe_of(dev)->qh.link;
        else frame_set(hc, dev->hw_slot, pipe_of(dev)->qh.link);
    }
    fence();
    usb_delay_ms(3);                                       /* the frame that may be reading it is over */
    pmm_free_frame(dev->hw_phys);
    dev->hw_phys = 0;
}

/* ---- Root ports --------------------------------------------------------- */

static uint32_t ehci_port(struct xhci_controller *hc, uint32_t port)
{
    uint32_t v = rd(hc, PORTSC(port));

    if (v & P_COMPANION) return 0;
    return ((v & P_CONNECT) ? XHCI_PORTSC_CCS : 0) | ((v & P_CHANGE) ? XHCI_PORTSC_CSC : 0);
}

static void ehci_port_ack(struct xhci_controller *hc, uint32_t port)
{
    wr(hc, PORTSC(port), rd(hc, PORTSC(port)));
}

static void to_companion(struct xhci_controller *hc, uint32_t port)
{
    if (hc->max_slots)                                     /* here: the number of companions */
        wr(hc, PORTSC(port), (rd(hc, PORTSC(port)) & ~P_CLEAR) | P_COMPANION);
}

static uint8_t ehci_port_reset(struct xhci_controller *hc, uint32_t port)
{
    uint32_t v = rd(hc, PORTSC(port)), ms = 0;

    if (!(v & P_CONNECT) || (v & P_COMPANION)) return 0;
    if (((v >> 10) & 3) == 1) {                            /* line state K: a low-speed device */
        to_companion(hc, port);
        return 0;
    }
    wr(hc, PORTSC(port), (v & ~(P_CLEAR | P_ENABLED)) | P_RESET);
    usb_delay_ms(50);                                      /* USB 2.0 7.1.7.5 */
    wr(hc, PORTSC(port), rd(hc, PORTSC(port)) & ~(P_CLEAR | P_RESET));
    while ((v = rd(hc, PORTSC(port))) & P_RESET) {
        if (++ms > 10) return 0;
        usb_delay_ms(1);
    }
    usb_delay_ms(20);
    v = rd(hc, PORTSC(port));
    if (!(v & P_CONNECT)) return 0;
    if (v & P_ENABLED) return USB_SPEED_HIGH;
    to_companion(hc, port);
    return 0;
}

static const struct usb_host_ops s_ops = {
    .name = "EHCI", .port = ehci_port, .port_ack = ehci_port_ack, .port_reset = ehci_port_reset,
    .control = ehci_control, .bulk = ehci_bulk,
    .int_arm = ehci_int_arm, .int_poll = ehci_int_poll, .int_stop = ehci_int_stop,
};

/* Take the controller from the firmware (EHCI 2.1.7, 5.1), and turn off the
 * system management interrupts it asked for. */
static void take_over(struct xhci_controller *hc, uint32_t capability)
{
    uint8_t b = hc->pci_bus, d = hc->pci_dev, f = hc->pci_func;

    for (int i = 0; i < 16 && capability >= 0x40; i++) {
        uint32_t v = pci_read32(b, d, f, (uint8_t)capability);
        if ((v & 0xFF) == 1) {
            pci_write32(b, d, f, (uint8_t)capability, v | (1u << 24));
            for (uint32_t ms = 0; ms < 1000 && (pci_read32(b, d, f, (uint8_t)capability) & (1u << 16)); ms++)
                usb_delay_ms(1);
            pci_write32(b, d, f, (uint8_t)capability, (v | (1u << 24)) & ~(1u << 16));
            pci_write32(b, d, f, (uint8_t)(capability + 4), 0xE0000000u);   /* acknowledge, enable none */
        }
        capability = (v >> 8) & 0xFF;
    }
}

int ehci_start(struct xhci_controller *hc)
{
    uint32_t caps = *(volatile uint32_t *)hc->mmio_base;
    uint32_t structure = *(volatile uint32_t *)(hc->mmio_base + 4), params = *(volatile uint32_t *)(hc->mmio_base + 8);
    uint32_t ms;

    if ((caps & 0xFF) < 0x10 || (caps & 0xFF) > 0x80) return -1;
    hc->op_base = hc->mmio_base + (caps & 0xFF);
    hc->hci_version = (uint16_t)(caps >> 16);
    hc->max_ports = structure & 0xF;
    hc->max_slots = (structure >> 12) & 0xF;
    take_over(hc, (params >> 8) & 0xFF);

    wr(hc, INTR, 0);
    wr(hc, CMD, rd(hc, CMD) & ~(CMD_RUN | CMD_PERIODIC | CMD_ASYNC));
    for (ms = 0; !(rd(hc, STS) & STS_HALTED); ms++) {
        if (ms > 50) return -1;
        usb_delay_ms(1);
    }
    wr(hc, CMD, CMD_RESET);
    for (ms = 0; rd(hc, CMD) & CMD_RESET; ms++) {
        if (ms > 250) return -1;
        usb_delay_ms(1);
    }

    hc->hw_phys = usb_low_pages(1);
    hc->frames_phys = usb_low_pages(1);
    if (!hc->hw_phys || !hc->frames_phys) return -1;
    for (uint32_t i = 0; i < 1024; i++) frames(hc)[i] = END;
    struct pool *p = pool(hc);
    p->head.link = at(hc, &p->head) | TYPE_QH;
    p->head.chr = (1u << 15) | (2u << 12) | (64u << 16);   /* H: the head of the list */
    p->head.cap = 1u << 30;
    p->head.next = p->head.alt = END;
    p->head.token = TOK_HALTED;
    p->dead.next = p->dead.alt = END;
    fence();

    if (params & 1) wr(hc, SEGMENT, 0);
    wr(hc, INTR, 0);
    wr(hc, PERIODIC, (uint32_t)hc->frames_phys);
    wr(hc, ASYNC, at(hc, &p->head));
    wr(hc, CMD, (8u << 16) | CMD_RUN | CMD_PERIODIC | CMD_ASYNC);
    wr(hc, CONFIG, 1);                                     /* every port starts here */
    (void)rd(hc, CMD);
    usb_delay_ms(5);
    if (structure & 0x10)
        for (uint32_t i = 1; i <= hc->max_ports; i++) wr(hc, PORTSC(i), (rd(hc, PORTSC(i)) & ~P_CLEAR) | P_POWER);
    if (rd(hc, STS) & STS_HALTED) return -1;
    hc->ops = &s_ops;
    return 0;
}
