/* ============================================================================
 * nic.c -- network adapters: detection, the active one, the polling thread
 * (kernel/net/nic.h)
 * ============================================================================ */

#include "kernel/net/nic.h"
#include "kernel/net/net.h"
#include "kernel/net/ntp_client.h"
#include "kernel/boot_probe.h"
#include "kernel/drivers/pci_pm.h"
#include "kernel/drivers/rtl8139.h"
#include "kernel/klog.h"
#include "kernel/mm/memmap.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "kernel/sched/event.h"
#include "kernel/sched/task.h"
#include "kernel/timer.h"
#include "libc/string.h"

#define NIC_FAST_MS     1u          /* poll period while frames flow */
#define NIC_IDLE_MS    10u          /* and on a quiet network */
#define NIC_FAST_FOR 2000u          /* fast for this long after a frame */
#define NIC_LINK_MS   500u
#define NIC_BATCH     256u          /* frames per adapter per round */

static struct nic s_nic[NIC_MAX];
static int s_count;
static volatile int s_active = -1;
static volatile uint32_t s_gen;
static event_t s_wake;
static int s_wake_ready, s_started;

static uint64_t now_ms(void) { return uptime_ns() / 1000000ull; }

/* ------------------------------------------------------------ names */

struct wifi_name { uint16_t vendor, device; const char *name; };

static const struct wifi_name s_wifi[] = {
    { 0x8086, 0x0082, "Intel Centrino Advanced-N 6205" }, { 0x8086, 0x0085, "Intel Centrino Advanced-N 6205" },
    { 0x8086, 0x0887, "Intel Centrino Wireless-N 2230" }, { 0x8086, 0x0888, "Intel Centrino Wireless-N 2230" },
    { 0x8086, 0x08b1, "Intel Wireless 7260" }, { 0x8086, 0x08b2, "Intel Wireless 7260" },
    { 0x8086, 0x08b3, "Intel Wireless 3160" }, { 0x8086, 0x095a, "Intel Wireless 7265" },
    { 0x8086, 0x095b, "Intel Wireless 7265" }, { 0x8086, 0x3165, "Intel Wireless 3165" },
    { 0x8086, 0x3166, "Intel Wireless 3165" }, { 0x8086, 0x24fb, "Intel Wireless 3168" },
    { 0x8086, 0x24f3, "Intel Wireless 8260" }, { 0x8086, 0x24fd, "Intel Wireless 8265" },
    { 0x8086, 0x2526, "Intel Wireless-AC 9260" }, { 0x8086, 0x9df0, "Intel Wireless-AC 9560" },
    { 0x8086, 0xa370, "Intel Wireless-AC 9560" }, { 0x8086, 0x31dc, "Intel Wireless-AC 9560" },
    { 0x8086, 0x2723, "Intel Wi-Fi 6 AX200" }, { 0x8086, 0x02f0, "Intel Wi-Fi 6 AX201" },
    { 0x8086, 0x06f0, "Intel Wi-Fi 6 AX201" }, { 0x8086, 0x34f0, "Intel Wi-Fi 6 AX201" },
    { 0x8086, 0xa0f0, "Intel Wi-Fi 6 AX201" }, { 0x8086, 0x2725, "Intel Wi-Fi 6E AX210" },
    { 0x8086, 0x51f0, "Intel Wi-Fi 6E AX211" }, { 0x8086, 0x272b, "Intel Wi-Fi 7 BE200" },
    { 0x10ec, 0x8179, "Realtek RTL8188EE" }, { 0x10ec, 0x818b, "Realtek RTL8192EE" },
    { 0x10ec, 0x8812, "Realtek RTL8812AE" }, { 0x10ec, 0x8821, "Realtek RTL8821AE" },
    { 0x10ec, 0xb723, "Realtek RTL8723BE" }, { 0x10ec, 0xd723, "Realtek RTL8723DE" },
    { 0x10ec, 0xb822, "Realtek RTL8822BE" }, { 0x10ec, 0xc821, "Realtek RTL8821CE" },
    { 0x10ec, 0xc822, "Realtek RTL8822CE" }, { 0x10ec, 0x8852, "Realtek RTL8852AE" },
    { 0x10ec, 0xb852, "Realtek RTL8852BE" }, { 0x10ec, 0xc852, "Realtek RTL8852CE" },
    { 0x14c3, 0x7961, "MediaTek MT7921" }, { 0x14c3, 0x0616, "MediaTek MT7922" },
    { 0x14c3, 0x7925, "MediaTek MT7925" }, { 0x14c3, 0x7663, "MediaTek MT7663" },
    { 0x168c, 0x002b, "Atheros AR9285" }, { 0x168c, 0x0032, "Atheros AR9485" },
    { 0x168c, 0x0034, "Atheros AR9462" }, { 0x168c, 0x0036, "Atheros QCA9565" },
    { 0x168c, 0x003e, "Qualcomm QCA6174" }, { 0x168c, 0x0042, "Qualcomm QCA9377" },
    { 0x17cb, 0x1103, "Qualcomm WCN6855" }, { 0x17cb, 0x1107, "Qualcomm WCN7850" },
    { 0x14e4, 0x4727, "Broadcom BCM4313" }, { 0x14e4, 0x4365, "Broadcom BCM43142" },
    { 0x14e4, 0x43b1, "Broadcom BCM4352" }, { 0x14e4, 0x43a0, "Broadcom BCM4360" },
    { 0x14e4, 0x43ba, "Broadcom BCM43602" },
};

static void put(char *out, uint32_t cap, const char *s)
{
    uint32_t o = (uint32_t)strlen(out);
    while (*s && o + 1 < cap) out[o++] = *s++;
    out[o] = 0;
}

static const char *vendor_name(uint16_t v)
{
    switch (v) {
    case 0x8086: return "Intel";
    case 0x10ec: return "Realtek";
    case 0x14c3: return "MediaTek";
    case 0x168c: return "Atheros";
    case 0x17cb: return "Qualcomm";
    case 0x14e4: return "Broadcom";
    case 0x1969: return "Killer / Atheros";
    case 0x1d6a: return "Aquantia";
    case 0x11ab: return "Marvell";
    case 0x10de: return "NVIDIA";
    case 0x15ad: return "VMware";
    case 0x1af4: return "VirtIO";
    default:     return NULL;
    }
}

int nic_describe(uint16_t vendor, uint16_t device, int kind, char *out, uint32_t cap)
{
    const char *n = NULL;
    out[0] = 0;
    if (kind == NIC_WIFI) {
        for (uint32_t i = 0; i < sizeof s_wifi / sizeof s_wifi[0]; i++)
            if (s_wifi[i].vendor == vendor && s_wifi[i].device == device) { put(out, cap, s_wifi[i].name); return 1; }
    } else if (vendor == RTL8139_VENDOR_ID && device == RTL8139_DEVICE_ID) {
        put(out, cap, "Realtek RTL8139");
        return 1;
    } else if (intel_eth_match(vendor, device, &n)) {
        put(out, cap, "Intel ");
        put(out, cap, n);
        return 1;
    } else if (realtek_eth_match(vendor, device, &n)) {
        put(out, cap, "Realtek ");
        put(out, cap, n);
        return 1;
    }
    n = vendor_name(vendor);
    put(out, cap, n ? n : "Fabricant inconnu");
    return 0;
}

/* ------------------------------------------------------------ driver help */

volatile uint8_t *nic_map_bar(struct nic *n, uint32_t size)
{
    struct pci_device *p = &n->pci;
    int reinit = 0;
    (void)pci_set_d_state(p->bus, p->dev, p->func, 0, &reinit);          /* D0: firmware may leave it asleep */
    pci_enable_bus_mastering(p);
    uint16_t cmd = pci_read16(p->bus, p->dev, p->func, PCI_COMMAND);
    pci_write16(p->bus, p->dev, p->func, PCI_COMMAND, (uint16_t)(cmd | PCI_CMD_INT_DISABLE));
    for (int i = 0; i < 6; i++) {
        uint32_t lo = pci_read32(p->bus, p->dev, p->func, (uint8_t)(PCI_BAR0 + i * 4));
        if (!lo || (lo & 1u)) continue;                                  /* absent, or I/O ports */
        uint64_t pa = lo & ~0xFull;
        if (((lo >> 1) & 3u) == 2u && i < 5)
            pa |= (uint64_t)pci_read32(p->bus, p->dev, p->func, (uint8_t)(PCI_BAR0 + i * 4 + 4)) << 32;
        if (!pa) return NULL;
        uint32_t in = (uint32_t)(pa & 0xFFFu);
        uint8_t *v = vmm_map_mmio_uc(pa - in, (in + size + 0xFFFu) & ~0xFFFu);
        return v ? v + in : NULL;
    }
    return NULL;
}

void *nic_dma_alloc(uint32_t bytes, uint64_t *phys)
{
    uint64_t pages = (bytes + 0xFFFu) / 0x1000u;
    uintptr_t pa = pmm_alloc_contiguous_in(0x100000ull, 0x100000000ull, pages);
    if (!pa) return NULL;
    void *v = mm_phys_to_hhdm(pa);
    if (!v) { pmm_free_contiguous(pa, pages); return NULL; }
    memset(v, 0, pages * 0x1000u);
    *phys = pa;
    return v;
}

void nic_dma_free(void *p, uint32_t bytes)
{
    if (p) pmm_free_contiguous(mm_hhdm_to_phys(p), (bytes + 0xFFFu) / 0x1000u);
}

/* ------------------------------------------------------------ RTL8139 */

static int r8139_send(struct nic *n, const void *f, uint32_t len) { (void)n; return rtl8139_send(f, len); }
static uint32_t r8139_recv(struct nic *n, void *f, uint32_t cap) { (void)n; return rtl8139_receive(f, cap); }
static int r8139_link(struct nic *n, uint32_t *mbps) { (void)n; return rtl8139_link(mbps); }

static int r8139_start(struct nic *n)
{
    int rc = rtl8139_init();
    if (rc) return rc;
    rtl8139_get_mac(n->mac);
    n->send = r8139_send;
    n->recv = r8139_recv;
    n->get_link = r8139_link;
    return 0;
}

/* ------------------------------------------------------------ detection */

static void add(uint8_t bus, uint8_t dev, uint8_t func, int *failed)
{
    if (s_count >= NIC_MAX) return;
    struct nic *n = &s_nic[s_count];
    memset(n, 0, sizeof *n);
    struct pci_device *p = &n->pci;
    p->bus = bus; p->dev = dev; p->func = func;
    p->vendor_id = pci_read16(bus, dev, func, PCI_VENDOR_ID);
    p->device_id = pci_read16(bus, dev, func, PCI_DEVICE_ID);
    p->class_code = pci_read8(bus, dev, func, PCI_CLASS);
    p->subclass = pci_read8(bus, dev, func, PCI_SUBCLASS);
    p->irq_line = pci_read8(bus, dev, func, PCI_IRQ_LINE);
    for (int i = 0; i < 6; i++) p->bar[i] = pci_read32(bus, dev, func, (uint8_t)(PCI_BAR0 + i * 4));
    p->found = 1;
    n->kind = p->subclass == 0x00 ? NIC_WIRED : p->subclass == 0x80 ? NIC_WIFI : NIC_OTHER;
    (void)nic_describe(p->vendor_id, p->device_id, n->kind, n->name, sizeof n->name);
    const char *unused;
    int (*start)(struct nic *) = NULL;
    static int s_r8139_used;
    if (n->kind == NIC_WIRED) {
        if (p->vendor_id == RTL8139_VENDOR_ID && p->device_id == RTL8139_DEVICE_ID && !s_r8139_used) {
            s_r8139_used = 1;                              /* that driver knows one card */
            start = r8139_start;
        } else if (intel_eth_match(p->vendor_id, p->device_id, &unused)) start = intel_eth_init;
        else if (realtek_eth_match(p->vendor_id, p->device_id, &unused)) start = realtek_eth_init;
    }
    if (start) {
        n->state = start(n) == 0 ? NIC_READY : NIC_FAILED;
        if (n->state == NIC_FAILED) *failed = 1;
    }
    s_count++;
    klog(LOG_INFO, "net", "adapter %s [%04x:%04x] at %u:%u.%u: %s", (const char *)n->name, (uint64_t)p->vendor_id,
         (uint64_t)p->device_id, (uint64_t)bus, (uint64_t)dev, (uint64_t)func,
         n->state == NIC_READY ? "ready" : n->state == NIC_FAILED ? "init failed" : "no driver");
}

int nic_init(void)
{
    int failed = 0, ready = 0;
    s_count = 0;
    s_active = -1;
    for (int bus = 0; bus < 255; bus++) {
        for (int dev = 0; dev < PCI_MAX_DEV; dev++) {
            if (pci_read16((uint8_t)bus, (uint8_t)dev, 0, PCI_VENDOR_ID) == 0xFFFF) {
                if (dev == 0) break;                       /* an empty bus, as pci_scan() */
                continue;
            }
            int multi = pci_read8((uint8_t)bus, (uint8_t)dev, 0, PCI_HEADER_TYPE) & 0x80;
            for (int fn = 0; fn < (multi ? PCI_MAX_FUNC : 1); fn++) {
                if (pci_read16((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, PCI_VENDOR_ID) == 0xFFFF) continue;
                if (pci_read8((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, PCI_CLASS) != 0x02) continue;
                add((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, &failed);
            }
        }
    }
    for (int i = 0; i < s_count; i++) {
        struct nic *n = &s_nic[i];
        if (n->state != NIC_READY) continue;
        uint32_t mbps = 0;
        n->link = (uint8_t)n->get_link(n, &mbps);
        n->mbps = mbps;
        ready++;
    }
    s_active = nic_choose(s_nic, s_count, -1);
    s_gen++;
    return ready ? BOOT_PROBE_OK : failed ? BOOT_PROBE_FAILED : BOOT_PROBE_ABSENT;
}

int nic_choose(const struct nic *t, int n, int cur)
{
    if (cur >= 0 && cur < n && t[cur].state == NIC_READY && t[cur].link) return cur;
    int best = -1;
    for (int i = 0; i < n; i++)
        if (t[i].state == NIC_READY && t[i].link && (best < 0 || t[i].mbps > t[best].mbps)) best = i;
    if (best >= 0) return best;
    if (cur >= 0 && cur < n && t[cur].state == NIC_READY) return cur;
    for (int i = 0; i < n; i++) if (t[i].state == NIC_READY) return i;
    return -1;
}

int nic_count(void) { return s_count; }
const struct nic *nic_get(int i) { return i >= 0 && i < s_count ? &s_nic[i] : NULL; }
const struct nic *nic_active(void) { int a = s_active; return a >= 0 ? &s_nic[a] : NULL; }
uint32_t nic_generation(void) { return s_gen; }

int nic_send(const void *frame, uint32_t len)
{
    int a = s_active;
    if (a < 0) return -1;
    int rc = s_nic[a].send(&s_nic[a], frame, len);
    if (s_wake_ready && s_nic[a].recv) event_set(&s_wake);   /* an answer is coming: poll fast */
    return rc;
}

void nic_get_mac(uint8_t mac[6])
{
    int a = s_active;
    if (a >= 0) memcpy(mac, s_nic[a].mac, 6);
    else memset(mac, 0, 6);
}

/* ------------------------------------------------------------ the thread */

static void check_links(void)
{
    int changed = 0, a = s_active;
    int had = a >= 0 && s_nic[a].link;
    for (int i = 0; i < s_count; i++) {
        struct nic *n = &s_nic[i];
        if (n->state != NIC_READY) continue;
        uint32_t mbps = 0;
        int up = n->get_link(n, &mbps);
        if (up == n->link && (!up || mbps == n->mbps)) continue;
        n->link = (uint8_t)up;
        n->mbps = up ? mbps : 0;
        changed = 1;
        if (up) klog(LOG_INFO, "net", "%s: link up, %u Mbit/s", (const char *)n->name, (uint64_t)mbps);
        else klog(LOG_INFO, "net", "%s: link down", (const char *)n->name);
    }
    if (!changed) return;
    int next = nic_choose(s_nic, s_count, a);
    int have = next >= 0 && s_nic[next].link;
    if (next != a || have != had) {
        dhcp_stop();
        s_active = next;
        nic_get_mac(net_cfg.mac);
        arp_init();
        if (have) dhcp_discover();
    }
    s_gen++;
}

static void nic_main(void *arg)
{
    (void)arg;
    static uint8_t buf[2048] __attribute__((aligned(16)));
    uint64_t busy = 0, link_at = 0;
    for (;;) {
        uint64_t now = now_ms();
        uint32_t got = 0;
        for (int i = 0; i < s_count; i++) {
            struct nic *n = &s_nic[i];
            if (n->state != NIC_READY || !n->recv) continue;
            uint32_t len;
            for (uint32_t k = 0; k < NIC_BATCH && (len = n->recv(n, buf, sizeof buf)) > 0; k++) {
                got++;
                if (i == s_active) net_rx(buf, len);         /* the others are only kept drained */
            }
        }
        if (got) busy = now;
        if (now >= link_at) { link_at = now + NIC_LINK_MS; check_links(); }
        const struct nic *a = nic_active();
        if (a && a->link) dhcp_tick(now);
        if (got == 0 && event_wait_timeout(&s_wake, now - busy < NIC_FAST_FOR && busy ? NIC_FAST_MS : NIC_IDLE_MS))
            busy = now_ms();
        else if (got) yield();
    }
}

void nic_wake(void)
{
    if (__atomic_load_n(&s_wake_ready, __ATOMIC_ACQUIRE)) event_set(&s_wake);
}

void nic_start(void)
{
    if (s_started || s_active < 0) return;
    event_init(&s_wake, "nic", EVENT_AUTO_RESET, 0);
    s_wake_ready = 1;
    s_started = 1;
    if (kthread_create(nic_main, NULL, 65536u) < 0) {
        s_started = 0;
        klog(LOG_ERROR, "net", "the network thread did not start");
    }
}
