/* ============================================================================
 * usb_hub.c -- USB ports: root ports, hubs, plugging and unplugging
 *
 * Ports are watched, not interrupt driven: the "usb" thread reads the status
 * of every root port four times a second and asks every hub for its ports. A
 * lost interrupt or a controller without MSI therefore costs nothing.
 *
 * Reference: USB 2.0 chapter 11, USB 3.2 chapter 10, xHCI 4.3 and 4.19.
 * ============================================================================ */

#include "kernel/drivers/usb_core.h"
#include "kernel/drivers/usb_hc.h"
#include "kernel/drivers/xhci_ring.h"
#include "kernel/boot_info.h"
#include "kernel/klog.h"
#include "kernel/mm/vmm.h"
#include "kernel/panic.h"
#include "kernel/sched/event.h"
#include "kernel/sched/irql.h"
#include "kernel/sched/mutex.h"
#include "kernel/sched/task.h"
#include "kernel/timer.h"
#include "libc/string.h"

#define WATCH_MS     250u
#define TRIES        3
#define DEBOUNCE_MS  100u               /* USB 2.0 7.1.7.3 */
#define RECOVERY_MS  20u                /* after a reset; 10 at least, USB 2.0 7.1.7.5 */
#define BOOT_DISK_MS 8000u

/* Hub class requests and port features (USB 2.0 table 11-17, USB 3.2 table 10-9) */
#define PORT_RESET        4u
#define PORT_POWER        8u
#define C_PORT_CONNECTION 16u
#define C_PORT_ENABLE     17u
#define C_PORT_RESET      20u
#define C_PORT_LINK_STATE 25u
#define BH_PORT_RESET     28u
#define C_BH_PORT_RESET   29u

#define ST_CONNECTED 0x0001u
#define ST_ENABLED   0x0002u
#define ST_RESET     0x0010u
#define ST_LOW       0x0200u            /* USB 2 hubs */
#define ST_HIGH      0x0400u
#define CH_CONNECT   0x0001u
#define CH_RESET     0x0010u
#define CH_BH_RESET  0x0020u

static mutex_t s_lock = MUTEX_INIT("usb");
static volatile uint8_t s_threaded;     /* the thread runs: the lock matters */
static struct thread *s_worker;
static event_t s_nap;                   /* never set: a sleep that gives the CPU away */

/* ---- Time and exclusion ------------------------------------------------- */

uint64_t usb_now_us(void)
{
    static uint32_t per_us;

    if (!per_us) {
        per_us = (uint32_t)(g_boot_info.timing.tsc_freq / 1000000u);
        if (!per_us) return uptime_ns() / 1000u;
    }
    return __builtin_ia32_rdtsc() / per_us;
}

static int in_thread(void)
{
    return s_threaded && s_worker && thread_current() == s_worker;
}

static void spin_us(uint32_t us)
{
    uint64_t t = usb_now_us();

    if (!t) {
        while (us--) __asm__ volatile("outb %%al, $0x80" ::: "memory");
        return;
    }
    while (usb_now_us() - t < us) __asm__ volatile("pause");
}

void usb_delay_ms(uint32_t ms)
{
    if (in_thread()) (void)event_wait_timeout(&s_nap, ms);
    else spin_us(ms * 1000u);
}

void usb_wait_step(void)
{
    if (in_thread()) yield();
    else spin_us(10);
}

void usb_lock(void)
{
    if (!s_threaded || panic_in_progress() || KeGetCurrentIrql() > APC_LEVEL) return;
    mutex_lock(&s_lock);
}

void usb_unlock(void)
{
    if (s_threaded && !panic_in_progress() && KeGetCurrentIrql() <= APC_LEVEL && mutex_held_by_current(&s_lock))
        mutex_unlock(&s_lock);
}

/* ---- Root ports --------------------------------------------------------- */

static uint32_t portsc_off(uint32_t port)
{
    return XHCI_PORTSC_BASE + (port - 1) * XHCI_PORTSC_STRIDE;
}

static uint32_t port_read(struct xhci_controller *hc, uint32_t port)
{
    if (hc->ops) return hc->ops->port(hc, port) | XHCI_PORTSC_PP;
    return *(volatile uint32_t *)(hc->op_base + portsc_off(port));
}

/* Set or acknowledge `bits`, touching no other write-1 bit. */
static void port_write(struct xhci_controller *hc, uint32_t port, uint32_t bits)
{
    if (hc->ops) {
        if (bits & XHCI_PORTSC_CSC) hc->ops->port_ack(hc, port);
        return;
    }
    *(volatile uint32_t *)(hc->op_base + portsc_off(port)) = (port_read(hc, port) & XHCI_PORTSC_PRESERVE_MASK) | bits;
}

/* The major USB version of a root port, from the Supported Protocol
 * capabilities (xHCI 7.2). 2 when nothing says. */
static uint32_t port_major(struct xhci_controller *hc, uint32_t port)
{
    uint32_t at = (*(volatile uint32_t *)(hc->mmio_base + XHCI_CAP_HCCPARAMS1) >> 16) << 2;

    for (int i = 0; i < 64 && at && at + 12 <= hc->mmio_size; i++) {
        uint32_t cap = *(volatile uint32_t *)(hc->mmio_base + at);
        if ((cap & 0xFF) == 2) {
            uint32_t r = *(volatile uint32_t *)(hc->mmio_base + at + 8);
            uint32_t first = r & 0xFF, count = (r >> 8) & 0xFF;
            if (port >= first && port < first + count) return cap >> 24;
        }
        if (!((cap >> 8) & 0xFF)) break;
        at += ((cap >> 8) & 0xFF) << 2;
    }
    return 2;
}

/* Reset a root port and return the speed of what is on it, 0 on failure. */
static uint8_t root_reset(struct xhci_controller *hc, uint32_t port, int attempt)
{
    if (hc->ops) return hc->ops->port_reset(hc, port);

    int usb3 = port_major(hc, port) >= 3;
    uint32_t v = port_read(hc, port), done = XHCI_PORTSC_PRC;

    /* A USB 3 port trains by itself; a warm reset revives one that did not. */
    if (!(usb3 && attempt == 0 && (v & XHCI_PORTSC_PED))) {
        port_write(hc, port, usb3 ? XHCI_PORTSC_WPR : XHCI_PORTSC_PR);
        if (usb3) done |= XHCI_PORTSC_WRC;
        uint32_t ms = 0;
        while (!((v = port_read(hc, port)) & done)) {
            if (++ms > 500) return 0;
            usb_delay_ms(1);
        }
        port_write(hc, port, v & XHCI_PORTSC_CHANGES);
    }
    usb_delay_ms(RECOVERY_MS);
    v = port_read(hc, port);
    if (!(v & XHCI_PORTSC_CCS) || !(v & XHCI_PORTSC_PED)) return 0;
    return (uint8_t)((v & XHCI_PORTSC_SPEED_MASK) >> XHCI_PORTSC_SPEED_SHIFT);
}

/* What the thread believes about each root port. */
enum { P_EMPTY = 0, P_SEEN, P_USED, P_FAILED };
static uint8_t s_root[XHCI_MAX_CONTROLLERS][256];

static struct xhci_device *device_on(struct xhci_controller *hc, uint8_t hub, uint32_t port)
{
    for (int i = 0; i < XHCI_MAX_DEVICES; i++) {
        struct xhci_device *d = xhci_get_device(i);
        if (d && !d->func_of && d->owner == hc && d->hub == hub && (hub ? d->hub_port : d->port) == port) return d;
    }
    return NULL;
}

static int root_attach(struct xhci_controller *hc, uint32_t port)
{
    for (int t = 0; t < TRIES; t++) {
        struct usb_where w;
        memset(&w, 0, sizeof w);
        w.root_port = (uint8_t)port;
        w.speed = root_reset(hc, port, t);
        if (w.speed && usb_device_add(hc, &w)) {
            port_write(hc, port, XHCI_PORTSC_CHANGES);
            return 0;
        }
        if (!(port_read(hc, port) & XHCI_PORTSC_CCS)) break;
        usb_delay_ms(DEBOUNCE_MS);
    }
    if (port_read(hc, port) & XHCI_PORTSC_CCS)
        klog(LOG_WARN, "usb", "Port %u: the device does not answer", (uint64_t)port);
    port_write(hc, port, XHCI_PORTSC_CHANGES);
    return -1;
}

/* Which ports have something on them; a bit per port. */
static void connected(struct xhci_controller *hc, uint32_t map[8])
{
    memset(map, 0, 32);
    for (uint32_t p = 1; p <= hc->max_ports; p++)
        if (port_read(hc, p) & XHCI_PORTSC_CCS) map[p / 32] |= 1u << (p % 32);
}

int usb_scan_root(struct xhci_controller *hc, int at_boot)
{
    int ci = xhci_controller_index(hc), added = 0;

    if (ci < 0) return 0;
    if (at_boot == 1) {
        uint32_t a[8], b[8], calm = 0;
        int dark = 0;
        for (uint32_t p = 1; p <= hc->max_ports; p++)
            if (!(port_read(hc, p) & XHCI_PORTSC_PP)) { port_write(hc, p, XHCI_PORTSC_PP); dark = 1; }
        if (dark) usb_delay_ms(20);
        /* The controller was just reset: devices take a moment to come back. */
        connected(hc, a);
        for (uint32_t t = 0; t < 1000 && calm < DEBOUNCE_MS; t += 10) {
            usb_delay_ms(10);
            connected(hc, b);
            calm = memcmp(a, b, sizeof a) ? 0 : calm + 10;
            memcpy(a, b, sizeof a);
        }
    }
    for (uint32_t p = 1; p <= hc->max_ports; p++) {
        uint8_t *st = &s_root[ci][p];
        uint32_t v = port_read(hc, p);
        int here = (v & XHCI_PORTSC_CCS) != 0;

        if (*st == P_USED && (!here || (v & XHCI_PORTSC_CSC))) {
            struct xhci_device *d = device_on(hc, 0, p);
            if (d) usb_device_remove(d);
            *st = P_EMPTY;
        }
        if (v & XHCI_PORTSC_CSC) {
            port_write(hc, p, XHCI_PORTSC_CSC);
            *st = P_EMPTY;
            if (!at_boot) continue;                        /* one more look before believing it */
        }
        if (!here) { *st = P_EMPTY; continue; }
        if (*st == P_EMPTY && !at_boot) { *st = P_SEEN; continue; }
        if (*st == P_EMPTY || *st == P_SEEN) {
            klog(LOG_INFO, "usb", "Port %u: device connected", (uint64_t)p);
            *st = root_attach(hc, p) == 0 ? P_USED : P_FAILED;
            if (*st == P_USED) added++;
        }
    }
    return added;
}

void usb_wait_boot_disk(void)
{
    if (g_boot_info.boot_device_type != 3 || xhci_controller_count() == 0) return;
    for (uint32_t t = 0; t < BOOT_DISK_MS && xhci_msc_device_count() == 0; t += 200) {
        if (t == 0) klog(LOG_INFO, "usb", "Waiting for the USB disk this PC started from");
        usb_delay_ms(200);
        for (int i = 0; i < xhci_controller_count(); i++) (void)usb_scan_root(xhci_get_controller_mut(i), 0);
    }
}

/* ---- Hubs --------------------------------------------------------------- */

int usb_where_below(const struct xhci_device *hub, uint8_t port, uint8_t speed, struct usb_where *w)
{
    memset(w, 0, sizeof *w);
    if (hub->depth >= USB_MAX_HUB_DEPTH || port == 0 || port > USB_HUB_PORTS_MAX) return -1;
    w->root_port = hub->port;
    w->speed = speed;
    w->depth = (uint8_t)(hub->depth + 1);
    w->hub_port = port;
    w->route = hub->route | ((uint32_t)port << (4u * hub->depth));
    if (speed == USB_SPEED_LOW || speed == USB_SPEED_FULL) {
        if (hub->speed == USB_SPEED_HIGH) { w->tt_slot = hub->slot_id; w->tt_port = port; }
        else { w->tt_slot = hub->tt_slot; w->tt_port = hub->tt_port; }
    }
    w->hub = (struct xhci_device *)(uintptr_t)hub;
    return 0;
}

static int hub_request(struct xhci_device *h, uint8_t type, uint8_t req, uint16_t value, uint16_t index, void *data,
                       uint16_t len)
{
    uint8_t setup[8] = { type, req, (uint8_t)value, (uint8_t)(value >> 8), (uint8_t)index, (uint8_t)(index >> 8),
                         (uint8_t)len, (uint8_t)(len >> 8) };
    uint8_t *page = (uint8_t *)mm_phys_to_hhdm(h->buf_phys);

    if (xhci_send_control(h->owner, h, setup, len ? page : NULL, len, (type & 0x80) != 0) != 0) return -1;
    if (len && data) memcpy(data, page, len);
    return 0;
}

static int port_feature(struct xhci_device *h, int set, uint32_t port, uint32_t feature)
{
    return hub_request(h, 0x23, set ? 3 : 1, (uint16_t)feature, (uint16_t)port, NULL, 0);
}

static int port_status(struct xhci_device *h, uint32_t port, uint32_t *status, uint32_t *change)
{
    uint8_t b[4];

    if (hub_request(h, 0xA3, 0, 0, (uint16_t)port, b, 4) != 0) return -1;
    *status = (uint32_t)b[0] | ((uint32_t)b[1] << 8);
    *change = (uint32_t)b[2] | ((uint32_t)b[3] << 8);
    return 0;
}

static uint8_t hub_reset_port(struct xhci_device *h, uint32_t port, int attempt)
{
    uint32_t st = 0, ch = 0;

    if (port_feature(h, 1, port, h->hub_super && attempt ? BH_PORT_RESET : PORT_RESET) != 0) return 0;
    for (uint32_t t = 0; ; t += 10) {
        usb_delay_ms(10);
        if (port_status(h, port, &st, &ch) != 0 || t >= 800) return 0;
        if ((ch & (CH_RESET | CH_BH_RESET)) && !(st & ST_RESET)) break;
    }
    (void)port_feature(h, 0, port, C_PORT_RESET);
    if (h->hub_super) {
        (void)port_feature(h, 0, port, C_BH_PORT_RESET);
        (void)port_feature(h, 0, port, C_PORT_LINK_STATE);
    }
    usb_delay_ms(RECOVERY_MS);
    if (port_status(h, port, &st, &ch) != 0 || !(st & ST_CONNECTED) || !(st & ST_ENABLED)) return 0;
    if (h->hub_super) return USB_SPEED_SUPER;
    return st & ST_LOW ? USB_SPEED_LOW : st & ST_HIGH ? USB_SPEED_HIGH : USB_SPEED_FULL;
}

static void hub_attach(struct xhci_device *h, uint32_t port)
{
    for (int t = 0; t < TRIES; t++) {
        struct usb_where w;
        uint32_t st = 0, ch = 0;
        uint8_t speed = hub_reset_port(h, port, t);
        if (speed) {
            if (usb_where_below(h, (uint8_t)port, speed, &w) != 0) break;
            if (usb_device_add(h->owner, &w)) return;
        }
        if (port_status(h, port, &st, &ch) != 0 || !(st & ST_CONNECTED)) return;
        usb_delay_ms(DEBOUNCE_MS);
    }
    h->hub_failed |= (uint16_t)(1u << port);
    klog(LOG_WARN, "usb", "Hub port %u: the device does not answer", (uint64_t)port);
}

/* Compare the ports of a hub with what is known; attach and remove. */
static void hub_look(struct xhci_device *h)
{
    uint8_t me = (uint8_t)(xhci_device_index(h) + 1);

    for (uint32_t p = 1; p <= h->hub_ports; p++) {
        uint32_t st, ch;
        struct xhci_device *d = device_on(h->owner, me, p);
        if (port_status(h, p, &st, &ch) != 0) return;      /* gone: its own port will say so */
        if (ch & CH_CONNECT) {
            (void)port_feature(h, 0, p, C_PORT_CONNECTION);
            h->hub_failed &= (uint16_t)~(1u << p);
        }
        if (d && (!(st & ST_CONNECTED) || (ch & CH_CONNECT))) {
            usb_device_remove(d);
            d = NULL;
        }
        if (!(st & ST_CONNECTED) || d || (h->hub_failed & (1u << p))) continue;
        usb_delay_ms(DEBOUNCE_MS);
        klog(LOG_INFO, "usb", "Hub %04x:%04x port %u: device connected", (uint64_t)h->vendor_id,
             (uint64_t)h->product_id, (uint64_t)p);
        hub_attach(h, p);
    }
}

int usb_hub_start(struct xhci_controller *hc, struct xhci_device *h)
{
    uint8_t d[12];

    h->hub_super = h->speed == USB_SPEED_SUPER || h->speed == USB_SPEED_SUPER_PLUS;
    if (hub_request(h, 0xA0, 6, (uint16_t)((h->hub_super ? USB_DESC_SS_HUB : USB_DESC_HUB) << 8), 0, d,
                    h->hub_super ? 12 : 8) != 0)
        return -1;
    h->hub_ports = d[2] > USB_HUB_PORTS_MAX ? USB_HUB_PORTS_MAX : d[2];
    h->hub_think = (d[3] >> 5) & 3u;
    h->hub_power_ms = (uint16_t)(d[5] * 2u);
    if (usb_hub_configure_slot(hc, h) != 0) return -1;
    if (h->hub_super) (void)hub_request(h, 0x20, 12, h->depth, 0, NULL, 0);         /* SET_HUB_DEPTH */
    for (uint32_t p = 1; p <= h->hub_ports; p++) (void)port_feature(h, 1, p, PORT_POWER);
    usb_delay_ms(h->hub_power_ms < 100 ? 100 : h->hub_power_ms);
    klog(LOG_INFO, "usb", "Hub %04x:%04x: %u ports", (uint64_t)h->vendor_id, (uint64_t)h->product_id,
         (uint64_t)h->hub_ports);
    hub_look(h);
    return 0;
}

/* ---- The thread --------------------------------------------------------- */

static void usb_main(void *arg)
{
    (void)arg;
    s_worker = thread_current();
    for (;;) {
        usb_lock();
        for (int c = 0; c < xhci_controller_count(); c++) {
            struct xhci_controller *hc = xhci_get_controller_mut(c);
            struct xhci_trb evt;
            if (!hc || !hc->active) continue;
            while (!hc->ops && xhci_event_poll(hc, &evt)) { }          /* no one waits: port events, late completions */
            (void)usb_scan_root(hc, 0);
        }
        for (int i = 0; i < XHCI_MAX_DEVICES; i++) {
            struct xhci_device *d = xhci_get_device(i);
            if (d && d->is_hub && d->hub_ports) hub_look(d);
        }
        xhci_hid_service();
        usb_unlock();
        usb_disks_follow();                                /* reads the disks: takes the lock itself */
        (void)event_wait_timeout(&s_nap, WATCH_MS);
    }
}

void usb_start_thread(void)
{
    if (s_threaded || xhci_controller_count() == 0) return;
    event_init(&s_nap, "usb", EVENT_AUTO_RESET, 0);
    s_threaded = 1;
    if (kthread_create(usb_main, NULL, 65536u) < 0) {
        s_threaded = 0;
        klog(LOG_ERROR, "usb", "the USB thread did not start: no hot-plug");
    }
}
