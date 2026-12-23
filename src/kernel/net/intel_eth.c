/* ============================================================================
 * intel_eth.c -- Intel wired Ethernet (kernel/net/nic.h)
 *
 * The 8254x, 8257x, 82580, I21x, I22x and I350 families share the registers
 * and the 16-byte descriptors of the first PRO/1000. Everything is polled by
 * the network thread; interrupts stay masked.
 *
 * The device table and the workarounds (which chips must not have their PHY
 * reset, the ICH packet buffer erratum, the I219 hang, the I210 buffer
 * sizes) come from iPXE's intel.c, Copyright (C) 2012 Michael Brown
 * <mbrown@fensystems.co.uk>, GPL version 2 or later, used here under
 * version 3 (CREDITS.md).
 * ============================================================================ */

#include "kernel/net/nic.h"
#include "kernel/boot_probe.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/spinlock.h"
#include "kernel/timer.h"
#include "libc/string.h"

#define REG_CTRL      0x0000u
#define   CTRL_LRST     0x00000008u
#define   CTRL_ASDE     0x00000020u
#define   CTRL_SLU      0x00000040u
#define   CTRL_FRCSPD   0x00000800u
#define   CTRL_FRCDPLX  0x00001000u
#define   CTRL_RST      0x04000000u
#define   CTRL_PHY_RST  0x80000000u
#define REG_STATUS    0x0008u
#define   STATUS_LU     0x00000002u
#define   STATUS_2500   0x00400000u
#define REG_EERD      0x0014u
#define REG_MDIC      0x0020u
#define   MDIC_WRITE    0x04000000u
#define   MDIC_READ     0x08000000u
#define   MDIC_READY    0x10000000u
#define   MDIC_ERROR    0x40000000u
#define REG_ICR       0x00C0u
#define REG_IMC       0x00D8u
#define REG_RCTL      0x0100u
#define   RCTL_EN       0x00000002u
#define   RCTL_MPE      0x00000010u
#define   RCTL_BAM      0x00008000u
#define   RCTL_BSIZE    0x02030000u        /* BSEX | BSIZE: 0 = 2048 bytes */
#define   RCTL_SECRC    0x04000000u
#define REG_TCTL      0x0400u
#define   TCTL_EN       0x00000002u
#define   TCTL_PSP      0x00000008u
#define   TCTL_CT       0x00000FF0u
#define   TCTL_COLD     0x003FF000u
#define REG_PBA       0x1000u
#define REG_PBS       0x1008u
#define REG_RXPBS     0x2404u
#define REG_TXPBS     0x3404u
#define REG_RX        0x2800u
#define REG_TX        0x3800u
#define   Q_BAL         0x00u
#define   Q_BAH         0x04u
#define   Q_LEN         0x08u
#define   Q_HEAD        0x10u
#define   Q_TAIL        0x18u
#define   Q_DCTL        0x28u
#define     DCTL_ENABLE   0x02000000u
#define REG_RX_ADV    0xC000u
#define REG_TX_ADV    0xE000u
#define   Q_SRRCTL      0x0Cu
#define     SRR_ADV_2K    0x02000002u      /* one buffer, 2 KiB */
#define REG_RAL0      0x5400u
#define REG_RAH0      0x5404u
#define   RAH_AV        0x80000000u
#define REG_FEXTNVM11 0x5BBCu
#define BAR_SIZE      0x20000u

#define RX_N   256u
#define TX_N   64u
#define BUF_SZ 2048u

enum { F_PBS = 1, F_NOPHY = 2, F_NOASDE = 4, F_HANG = 8, F_PBSIZE = 16, F_ADV = 32, F_I219 = F_NOPHY | F_HANG };

struct desc {
    uint64_t addr;
    uint16_t len;
    uint8_t  cso, cmd;            /* receive: a checksum */
    uint8_t  status, errors;      /* status: 1 done, 2 end of packet */
    uint16_t special;
} __attribute__((packed));

/* the same 16 bytes, advanced format, as words (0-1: address) */
#define ADV_TX_CMD  0x2B300000u    /* DEXT, RS, IFCS, EOP, data; + the length */
#define ADV_RX_ERR  0x97000000u

#define CMD_EOP  0x01u
#define CMD_IFCS 0x02u
#define CMD_RS   0x08u

struct intel {
    volatile uint8_t *r;
    volatile struct desc *rx, *tx;
    uint8_t *rxb, *txb;
    uint64_t rx_pa, tx_pa, rxb_pa, txb_pa;
    uint32_t rx_i, tx_i;
    uint32_t flags;
    uint32_t rxq, txq;              /* the queue's registers */
    int tx_used;                    /* the ring has gone round once */
    spinlock_t lock;
};

static const struct { uint16_t device; uint8_t flags; const char *name; } s_chips[] = {
    { 0x0438, F_ADV, "DH8900CC" }, { 0x043a, F_ADV, "DH8900CC Fiber" }, { 0x043c, F_ADV, "DH8900CC Backplane" },
    { 0x0440, F_ADV, "DH8900CC SFP" }, { 0x0d4c, F_I219, "I219-LM (11)" }, { 0x0d4d, F_I219, "I219-V (11)" },
    { 0x0d4e, F_I219, "I219-LM (10)" }, { 0x0d4f, F_I219, "I219-V (10)" }, { 0x0d53, F_I219, "I219-LM (12)" },
    { 0x0d55, F_I219, "I219-V (12)" }, { 0x0d9f, F_PBSIZE | F_ADV, "I225-IT" }, { 0x0dc5, F_I219, "I219-LM (23)" },
    { 0x0dc6, F_I219, "I219-V (23)" }, { 0x1000, 0, "82542 (Fiber)" }, { 0x1001, 0, "82543GC (Fiber)" },
    { 0x1004, 0, "82543GC (Copper)" }, { 0x1008, 0, "82544EI (Copper)" }, { 0x1009, 0, "82544EI (Fiber)" },
    { 0x100c, 0, "82544GC (Copper)" }, { 0x100d, 0, "82544GC (LOM)" }, { 0x100e, 0, "82540EM" },
    { 0x100f, 0, "82545EM (Copper)" }, { 0x1010, 0, "82546EB (Copper)" }, { 0x1011, 0, "82545EM (Fiber)" },
    { 0x1012, 0, "82546EB (Fiber)" }, { 0x1013, 0, "82541EI" }, { 0x1014, 0, "82541ER" },
    { 0x1015, 0, "82540EM (LOM)" }, { 0x1016, 0, "82540EP (Mobile)" }, { 0x1017, 0, "82540EP" },
    { 0x1018, 0, "82541EI" }, { 0x1019, 0, "82547EI" }, { 0x101a, 0, "82547EI (Mobile)" }, { 0x101d, 0, "82546EB" },
    { 0x101e, 0, "82540EP (Mobile)" }, { 0x1026, 0, "82545GM" }, { 0x1027, 0, "82545GM" }, { 0x1028, 0, "82545GM" },
    { 0x1049, F_PBS, "82566MM" }, { 0x104a, F_PBS, "82566DM" }, { 0x104b, F_PBS, "82566DC" },
    { 0x104c, F_PBS, "82562V" }, { 0x104d, F_PBS, "82566MC" }, { 0x105e, 0, "82571EB" }, { 0x105f, 0, "82571EB" },
    { 0x1060, 0, "82571EB" }, { 0x1075, 0, "82547GI" }, { 0x1076, 0, "82541GI" }, { 0x1077, 0, "82541GI" },
    { 0x1078, 0, "82541ER" }, { 0x1079, 0, "82546GB" }, { 0x107a, 0, "82546GB" }, { 0x107b, 0, "82546GB" },
    { 0x107c, 0, "82541PI" }, { 0x107d, 0, "82572EI (Copper)" }, { 0x107e, 0, "82572EI (Fiber)" },
    { 0x107f, 0, "82572EI" }, { 0x108a, 0, "82546GB" }, { 0x108b, 0, "82573V (Copper)" },
    { 0x108c, 0, "82573E (Copper)" }, { 0x1096, 0, "80003ES2LAN (Copper)" }, { 0x1098, 0, "80003ES2LAN (Serdes)" },
    { 0x1099, 0, "82546GB (Copper)" }, { 0x109a, 0, "82573L" }, { 0x10a4, 0, "82571EB" },
    { 0x10a5, 0, "82571EB (Fiber)" }, { 0x10a7, F_ADV, "82575EB" }, { 0x10a9, F_ADV, "82575EB Backplane" },
    { 0x10b5, 0, "82546GB (Copper)" }, { 0x10b9, 0, "82572EI (Copper)" }, { 0x10ba, 0, "80003ES2LAN (Copper)" },
    { 0x10bb, 0, "80003ES2LAN (Serdes)" }, { 0x10bc, 0, "82571EB (Copper)" }, { 0x10bd, 0, "82566DM-2" },
    { 0x10bf, 0, "82567LF" }, { 0x10c0, 0, "82562V-2" }, { 0x10c2, 0, "82562G-2" }, { 0x10c3, 0, "82562GT-2" },
    { 0x10c4, F_PBS, "82562GT" }, { 0x10c5, F_PBS, "82562G" }, { 0x10c9, F_ADV, "82576" }, { 0x10cb, 0, "82567V" },
    { 0x10cc, 0, "82567LM-2" }, { 0x10cd, 0, "82567LF-2" }, { 0x10ce, 0, "82567V-2" }, { 0x10d3, 0, "82574L" },
    { 0x10d5, 0, "82571PT PT Quad" }, { 0x10d6, F_ADV, "82575GB" }, { 0x10d9, 0, "82571EB Dual Mezzanine" },
    { 0x10da, 0, "82571EB Quad Mezzanine" }, { 0x10de, 0, "82567LM-3" }, { 0x10df, 0, "82567LF-3" },
    { 0x10e5, 0, "82567LM-4" }, { 0x10e6, F_ADV, "82576" }, { 0x10e7, F_ADV, "82576" }, { 0x10e8, F_ADV, "82576" },
    { 0x10ea, 0, "82577LM" }, { 0x10eb, 0, "82577LC" }, { 0x10ef, 0, "82578DM" }, { 0x10f0, 0, "82578DC" },
    { 0x10f5, 0, "82567LM" }, { 0x10f6, 0, "82574L" }, { 0x125b, F_PBSIZE | F_ADV, "I226-LM" },
    { 0x125c, F_PBSIZE | F_ADV, "I226-V" }, { 0x125d, F_PBSIZE | F_ADV, "I226-IT" }, { 0x1501, F_PBS, "82567V-3" },
    { 0x1502, F_NOPHY, "82579LM" }, { 0x1503, 0, "82579V" }, { 0x150a, F_ADV, "82576NS" }, { 0x150c, 0, "82583V" },
    { 0x150d, F_ADV, "82576 Backplane" }, { 0x150e, F_ADV, "82580" }, { 0x150f, F_ADV, "82580 Fiber" },
    { 0x1510, F_ADV, "82580 Backplane" }, { 0x1511, F_ADV, "82580 SFP" }, { 0x1516, F_ADV, "82580" },
    { 0x1518, F_ADV, "82576NS SerDes" }, { 0x1521, F_ADV, "I350" }, { 0x1522, F_ADV, "I350 Fiber" },
    { 0x1523, F_NOASDE | F_ADV, "I350 Backplane" }, { 0x1524, F_ADV, "I350" }, { 0x1525, 0, "82567V-4" },
    { 0x1526, F_ADV, "82576" }, { 0x1527, F_ADV, "82580 Fiber" }, { 0x1533, F_PBSIZE | F_ADV, "I210" },
    { 0x1539, F_ADV, "I211" }, { 0x153a, F_NOPHY, "I217-LM" }, { 0x153b, 0, "I217-V" }, { 0x1559, F_NOPHY, "I218-V" },
    { 0x155a, F_NOPHY, "I218-LM" }, { 0x156f, F_I219, "I219-LM" }, { 0x1570, F_I219, "I219-V" },
    { 0x157b, F_PBSIZE | F_ADV, "I210" }, { 0x15a0, F_NOPHY, "I218-LM" }, { 0x15a1, 0, "I218-V" },
    { 0x15a2, F_NOPHY, "I218-LM" }, { 0x15a3, F_NOPHY, "I218-V" }, { 0x15b7, F_I219, "I219-LM (2)" },
    { 0x15b8, F_I219, "I219-V (2)" }, { 0x15b9, F_I219, "I219-LM (3)" }, { 0x15bb, F_I219, "I219-LM (7)" },
    { 0x15bc, F_I219, "I219-V (7)" }, { 0x15bd, F_I219, "I219-LM (6)" }, { 0x15be, F_I219, "I219-V (6)" },
    { 0x15d6, F_I219, "I219-V (5)" }, { 0x15d7, F_I219, "I219-LM (4)" }, { 0x15d8, F_I219, "I219-V (4)" },
    { 0x15df, F_I219, "I219-LM (8)" }, { 0x15e0, F_I219, "I219-V (8)" }, { 0x15e1, F_I219, "I219-LM (9)" },
    { 0x15e2, F_I219, "I219-V (9)" }, { 0x15e3, F_I219, "I219-LM (5)" }, { 0x15f2, F_PBSIZE | F_ADV, "I225-LM" },
    { 0x15f3, F_PBSIZE | F_ADV, "I225-V" }, { 0x15f4, F_I219, "I219-LM (15)" }, { 0x15f5, F_I219, "I219-V (15)" },
    { 0x15f9, F_I219, "I219-LM (14)" }, { 0x15fa, F_I219, "I219-V (14)" }, { 0x15fb, F_I219, "I219-LM (13)" },
    { 0x15fc, F_I219, "I219-V (13)" }, { 0x1a1c, F_I219, "I219-LM (17)" }, { 0x1a1d, F_I219, "I219-V (17)" },
    { 0x1a1e, F_I219, "I219-LM (16)" }, { 0x1a1f, F_I219, "I219-V (16)" }, { 0x1f41, F_NOASDE | F_ADV, "I354" },
    { 0x294c, 0, "82566DC-2" }, { 0x2e6e, 0, "CE Media Processor" }, { 0x5502, F_PBSIZE | F_ADV, "I225-LMvP" },
    { 0x550a, F_I219, "I219-LM (18)" }, { 0x550b, F_I219, "I219-V (18)" }, { 0x550c, F_I219, "I219-LM (19)" },
    { 0x550d, F_I219, "I219-V (19)" }, { 0x550e, F_I219, "I219-LM (20)" }, { 0x550f, F_I219, "I219-V (20)" },
    { 0x5510, F_I219, "I219-LM (21)" }, { 0x5511, F_I219, "I219-V (21)" }, { 0x57a0, F_I219, "I219-LM (24)" },
    { 0x57a1, F_I219, "I219-V (24)" }, { 0x57b3, F_I219, "I219-LM (25)" }, { 0x57b4, F_I219, "I219-V (25)" },
    { 0x57b5, F_I219, "I219-LM (26)" }, { 0x57b6, F_I219, "I219-V (26)" }, { 0x57b7, F_I219, "I219-LM (27)" },
    { 0x57b8, F_I219, "I219-V (27)" }, { 0x57b9, F_I219, "I219-LM (29)" }, { 0x57ba, F_I219, "I219-V (29)" },
};

static uint32_t rd(struct intel *d, uint32_t o) { return *(volatile uint32_t *)(d->r + o); }
static void wr(struct intel *d, uint32_t o, uint32_t v) { *(volatile uint32_t *)(d->r + o) = v; }

static int chip(uint16_t device)
{
    for (uint32_t i = 0; i < sizeof s_chips / sizeof s_chips[0]; i++)
        if (s_chips[i].device == device) return (int)i;
    return -1;
}

int intel_eth_match(uint16_t vendor, uint16_t device, const char **name)
{
    int i = vendor == 0x8086 ? chip(device) : -1;
    if (i < 0) return 0;
    *name = s_chips[i].name;
    return 1;
}

/* A PHY register (PHY 1, the built-in one). -1: no answer. */
static int mdic(struct intel *d, uint32_t op, uint32_t reg, uint32_t data)
{
    wr(d, REG_MDIC, op | 1u << 21 | reg << 16 | (data & 0xFFFFu));
    for (int i = 0; i < 20; i++) {
        uint32_t v = rd(d, REG_MDIC);
        if (v & MDIC_READY) return v & MDIC_ERROR ? -1 : (int)(v & 0xFFFFu);
        sleep_ms(1);
    }
    return -1;
}

static void reset(struct intel *d)
{
    uint32_t ctrl = rd(d, REG_CTRL);
    wr(d, REG_IMC, 0xFFFFFFFFu);
    if (d->flags & F_PBS) { wr(d, REG_PBA, 0x08); wr(d, REG_PBS, 0x10); }
    if (d->flags & F_PBSIZE) { wr(d, REG_RXPBS, 0x000000A2u); wr(d, REG_TXPBS, 0x04000014u); }
    wr(d, REG_CTRL, ctrl | CTRL_RST);
    sleep_ms(20);
    if (!(d->flags & F_NOASDE)) ctrl |= CTRL_ASDE;
    ctrl |= CTRL_SLU;
    ctrl &= ~(CTRL_LRST | CTRL_FRCSPD | CTRL_FRCDPLX);
    wr(d, REG_CTRL, ctrl);
    sleep_ms(20);
    /* On ICH and PCH parts a PHY reset loses its settings (10 Mbit/s after):
     * leave the PHY alone there, and wherever it already has a link. */
    if (!(d->flags & F_NOPHY) && !(rd(d, REG_STATUS) & STATUS_LU)) {
        wr(d, REG_CTRL, ctrl | CTRL_RST | CTRL_PHY_RST);
        sleep_ms(20);
        wr(d, REG_CTRL, ctrl);
        sleep_ms(20);
        /* powered up (another system may have turned it off), negotiating */
        int bmcr = mdic(d, MDIC_READ, 0, 0);
        if (bmcr >= 0) (void)mdic(d, MDIC_WRITE, 0, ((uint32_t)bmcr & ~0x0C00u) | 0x1200u);
    }
    wr(d, REG_IMC, 0xFFFFFFFFu);
    (void)rd(d, REG_ICR);
}

static int mac_ok(const uint8_t *m)
{
    return !(m[0] & 1) && (m[0] | m[1] | m[2] | m[3] | m[4] | m[5]);
}

/* One EEPROM word; the register has two layouts (large: done bit 1). */
static int eeprom(struct intel *d, uint32_t addr, uint16_t *out)
{
    static const struct { uint32_t done, shift; } k[2] = { { 0x02u, 2 }, { 0x10u, 8 } };
    for (int f = 0; f < 2; f++) {
        wr(d, REG_EERD, 1u | (addr << k[f].shift));
        for (int i = 0; i < 10; i++) {
            uint32_t v = rd(d, REG_EERD);
            if (v & k[f].done) { *out = (uint16_t)(v >> 16); return 0; }
            sleep_ms(1);
        }
    }
    return -1;
}

static int read_mac(struct intel *d, uint8_t *mac, uint8_t port)
{
    uint32_t lo = rd(d, REG_RAL0), hi = rd(d, REG_RAH0);
    memcpy(mac, &lo, 4);
    memcpy(mac + 4, &hi, 2);
    if (mac_ok(mac)) return 0;
    for (uint32_t i = 0; i < 3; i++) {
        uint16_t w;
        if (eeprom(d, i, &w)) return -1;
        memcpy(mac + i * 2, &w, 2);
    }
    mac[5] ^= port;
    return mac_ok(mac) ? 0 : -1;
}

static void ring(struct intel *d, uint32_t reg, uint64_t pa, uint32_t bytes)
{
    wr(d, reg + Q_DCTL, 0);
    for (int i = 0; i < 20 && (rd(d, reg + Q_DCTL) & DCTL_ENABLE); i++) sleep_ms(1);
    wr(d, reg + Q_BAL, (uint32_t)pa);
    wr(d, reg + Q_BAH, (uint32_t)(pa >> 32));
    wr(d, reg + Q_LEN, bytes);
    wr(d, reg + Q_HEAD, 0);
    wr(d, reg + Q_TAIL, 0);
    wr(d, reg + Q_DCTL, rd(d, reg + Q_DCTL) | DCTL_ENABLE);
    for (int i = 0; i < 20 && !(rd(d, reg + Q_DCTL) & DCTL_ENABLE); i++) sleep_ms(1);
}

static int intel_send(struct nic *n, const void *frame, uint32_t len)
{
    struct intel *d = n->priv;
    uint64_t fl;
    if (!len || len > 1600) return -1;
    spin_lock_irqsave(&d->lock, &fl);
    volatile struct desc *t = &d->tx[d->tx_i];
    volatile uint32_t *w = (volatile uint32_t *)t;
    if (d->tx_used && !(w[3] & 1u)) {                     /* the ring is full: the frame is lost */
        spin_unlock_irqrestore(&d->lock, fl);
        return -1;
    }
    memcpy(d->txb + d->tx_i * BUF_SZ, frame, len);
    t->addr = d->txb_pa + d->tx_i * BUF_SZ;
    if (d->flags & F_ADV) {
        w[3] = len << 14;
        w[2] = ADV_TX_CMD | len;
    } else {
        w[3] = 0;
        w[2] = (uint32_t)(CMD_EOP | CMD_IFCS | CMD_RS) << 24 | len;
    }
    d->tx_i = (d->tx_i + 1) % TX_N;
    if (d->tx_i == 0) d->tx_used = 1;
    __asm__ volatile("sfence" ::: "memory");
    wr(d, d->txq + Q_TAIL, d->tx_i);
    spin_unlock_irqrestore(&d->lock, fl);
    return 0;
}

static uint32_t intel_recv(struct nic *n, void *buf, uint32_t cap)
{
    struct intel *d = n->priv;
    for (uint32_t k = 0; k < RX_N; k++) {
        volatile struct desc *r = &d->rx[d->rx_i];
        volatile uint32_t *w = (volatile uint32_t *)r;
        uint32_t len, st;
        int bad;
        if (d->flags & F_ADV) {
            st = w[2];
            bad = (st & ADV_RX_ERR) != 0;
        } else {
            st = r->status;
            bad = (r->errors & 0x97u) != 0;
        }
        if (!(st & 1u)) return 0;
        __asm__ volatile("lfence" ::: "memory");
        len = d->flags & F_ADV ? w[3] & 0xFFFFu : r->len;
        int ok = (st & 2u) && !bad && len >= 14 && len <= cap && len <= BUF_SZ;
        if (ok) memcpy(buf, d->rxb + d->rx_i * BUF_SZ, len);
        r->addr = d->rxb_pa + d->rx_i * BUF_SZ;
        w[2] = 0;                                          /* the status, or the unused header address */
        w[3] = 0;
        __asm__ volatile("sfence" ::: "memory");
        wr(d, d->rxq + Q_TAIL, d->rx_i);                   /* the card may fill it again */
        d->rx_i = (d->rx_i + 1) % RX_N;
        if (ok) return len;
    }
    return 0;
}

static int intel_link(struct nic *n, uint32_t *mbps)
{
    struct intel *d = n->priv;
    uint32_t s = rd(d, REG_STATUS);
    if (s == 0xFFFFFFFFu || !(s & STATUS_LU)) return 0;    /* all ones: the card is gone */
    static const uint16_t speed[4] = { 10, 100, 1000, 1000 };
    int i22x = n->pci.device_id == 0x15f2 || n->pci.device_id == 0x15f3 || n->pci.device_id == 0x0d9f ||
               n->pci.device_id == 0x5502 || (n->pci.device_id >= 0x125b && n->pci.device_id <= 0x125d);
    *mbps = i22x && (s & STATUS_2500) ? 2500u : speed[(s >> 6) & 3u];
    return 1;
}

int intel_eth_init(struct nic *n)
{
    int c = chip(n->pci.device_id);
    struct intel *d = c < 0 ? NULL : kmalloc_zeroed(sizeof *d);
    if (!d) return BOOT_PROBE_FAILED;
    const char *why = "no memory BAR";
    d->flags = s_chips[c].flags;
    d->lock = (spinlock_t)SPINLOCK_INIT;
    d->r = nic_map_bar(n, BAR_SIZE);
    if (!d->r || rd(d, REG_STATUS) == 0xFFFFFFFFu) goto fail;
    reset(d);
    why = "no MAC address";
    if (read_mac(d, n->mac, n->pci.func)) goto fail;
    why = "no memory";
    d->rx = nic_dma_alloc(RX_N * sizeof(struct desc), &d->rx_pa);
    d->tx = nic_dma_alloc(TX_N * sizeof(struct desc), &d->tx_pa);
    d->rxb = nic_dma_alloc(RX_N * BUF_SZ, &d->rxb_pa);
    d->txb = nic_dma_alloc(TX_N * BUF_SZ, &d->txb_pa);
    if (!d->rx || !d->tx || !d->rxb || !d->txb) goto fail;
    for (uint32_t i = 0; i < RX_N; i++) d->rx[i].addr = d->rxb_pa + i * BUF_SZ;
    if (d->flags & F_HANG) wr(d, REG_FEXTNVM11, rd(d, REG_FEXTNVM11) | 0x00002000u);
    d->rxq = d->flags & F_ADV ? REG_RX_ADV : REG_RX;
    d->txq = d->flags & F_ADV ? REG_TX_ADV : REG_TX;
    if (d->flags & F_ADV) wr(d, d->rxq + Q_SRRCTL, SRR_ADV_2K);
    ring(d, d->txq, d->tx_pa, TX_N * sizeof(struct desc));
    ring(d, d->rxq, d->rx_pa, RX_N * sizeof(struct desc));
    uint32_t lo, hi = 0;
    memcpy(&lo, n->mac, 4);
    memcpy(&hi, n->mac + 4, 2);
    wr(d, REG_RAL0, lo);
    wr(d, REG_RAH0, hi | RAH_AV);
    wr(d, REG_TCTL, (rd(d, REG_TCTL) & ~(TCTL_CT | TCTL_COLD)) | TCTL_EN | TCTL_PSP | (0x0Fu << 4) | (0x40u << 12));
    wr(d, REG_RCTL, (rd(d, REG_RCTL) & ~RCTL_BSIZE) | RCTL_EN | RCTL_MPE | RCTL_BAM | RCTL_SECRC);
    wr(d, d->rxq + Q_TAIL, RX_N - 1);
    n->priv = d;
    n->send = intel_send;
    n->recv = intel_recv;
    n->get_link = intel_link;
    return BOOT_PROBE_OK;
fail:
    klog(LOG_ERROR, "net", "Intel %s: %s", s_chips[c].name, why);
    nic_dma_free((void *)d->rx, RX_N * sizeof(struct desc));
    nic_dma_free((void *)d->tx, TX_N * sizeof(struct desc));
    nic_dma_free(d->rxb, RX_N * BUF_SZ);
    nic_dma_free(d->txb, TX_N * BUF_SZ);
    kfree(d);
    return BOOT_PROBE_FAILED;
}
