/* ============================================================================
 * realtek_eth.c -- Realtek wired Ethernet but the RTL8139 (kernel/net/nic.h)
 *
 * Two families behind one descriptor ring: the Gigabit RTL8169, RTL8168 /
 * RTL8111 and the RTL810x, then the 2.5 Gbit/s RTL8125 (A, B and D), which
 * moved registers and needs a long setup. Everything is polled by the
 * network thread; interrupts stay masked.
 *
 * Gigabit family: after iPXE's realtek.c, Copyright (C) 2012 Michael Brown
 * <mbrown@fensystems.co.uk>, GPL version 2 or later, used here under
 * version 3 (CREDITS.md).
 *
 * RTL8125: setup sequence from OpenBSD's if_rge.c:
 *   Copyright (c) 2019, 2020, 2023-2026 Kevin Lo <kevlo@openbsd.org>
 *   Permission to use, copy, modify, and distribute this software for any
 *   purpose with or without fee is hereby granted, provided that the above
 *   copyright notice and this permission notice appear in all copies.
 *   THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 *   WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 *   MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 *   ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 *   WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 *   ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 *   OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 * Its PHY and MAC microcode patches are not loaded: the chip runs with what
 * it has in its own memory.
 * ============================================================================ */

#include "kernel/net/nic.h"
#include "kernel/boot_probe.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/spinlock.h"
#include "kernel/timer.h"
#include "libc/string.h"

/* both families */
#define R_MAC0      0x00u
#define R_MAR0      0x08u
#define R_MAR4      0x0Cu
#define R_TXD       0x20u
#define R_CMD       0x37u
#define   CMD_TE      0x04u
#define   CMD_RE      0x08u
#define   CMD_RST     0x10u
#define   CMD_STOP    0x80u
#define R_TCR       0x40u
#define   TCR_HWREV   0x7CF00000u
#define R_RCR       0x44u
#define   RCR_APM     0x02u
#define   RCR_AM      0x04u
#define   RCR_AB      0x08u
#define R_EECMD     0x50u
#define   EECMD_CFG   0xC0u
#define R_PHYSTAT   0x6Cu
#define   PHY_LINK    0x0002u
#define   PHY_10      0x0004u
#define   PHY_100     0x0008u
#define   PHY_1000    0x0010u
#define   PHY_2500    0x0400u
#define R_PMCH      0x6Fu
#define R_PHYOCP    0xB8u
#define R_RMS       0xDAu
#define R_CPCR      0xE0u
#define R_RXD       0xE4u
/* Gigabit family */
#define R_TPPOLL    0x38u
#define R_IMR16     0x3Cu
#define R_ISR16     0x3Eu
#define R_PHYAR     0x60u
#define R_MISC      0xF0u
#define   MISC_RXDV   0x00080000u
/* RTL8125 */
#define R_INT_CFG0  0x34u
#define R_IMR32     0x38u
#define R_ISR32     0x3Cu
#define R_CFG1      0x52u
#define R_CFG2      0x53u
#define R_CFG5      0x56u
#define R_TDFNR     0x57u
#define R_CSIDR     0x64u
#define R_CSIAR     0x68u
#define R_INT_CFG1  0x7Au
#define R_TXSTART   0x90u
#define R_MACOCP    0xB0u
#define R_DLLPR     0xD0u
#define R_TWICMD    0xD2u
#define R_MCUCMD    0xD3u
#define R_RXDTYPE   0xD8u
#define R_IM        0xE2u
#define R_PPSW      0xF2u
#define R_ADDR0     0x19E0u
#define R_RSS       0x4500u
#define R_RXQ       0x4800u
#define R_EEE_TXI   0x6048u

#define D_OWN       0x80000000u
#define D_EOR       0x40000000u
#define D_FS        0x20000000u
#define D_LS        0x10000000u
#define D_LEN       0x00003FFFu

#define RX_N   256u
#define TX_N   64u
#define BUF_SZ 2048u
#define RX_MAX 1528u

enum { GIGA = 0, R25A, R25B, R25D };

struct rtk {
    volatile uint8_t *r;
    uint8_t *rx, *tx, *rxb, *txb;
    uint64_t rx_pa, tx_pa, rxb_pa, txb_pa;
    uint32_t rx_i, tx_i;
    int type;
    int ocp_phy;                       /* PHY behind R_PHYOCP, not R_PHYAR */
    /* layout of a receive descriptor, and its status bits */
    uint32_t rx_sz, rx_cmd, rx_addr, rx_first, rx_last, rx_err;
    uint32_t tx_sz;
    spinlock_t lock;
};

static const struct { uint16_t vendor, device; const char *name; } s_chips[] = {
    { 0x10ec, 0x8125, "RTL8125 2,5 Gbit/s" }, { 0x10ec, 0x3000, "Killer E3000 2,5 Gbit/s" },
    { 0x10ec, 0x8168, "RTL8111/8168" }, { 0x10ec, 0x8161, "RTL8111/8168" }, { 0x10ec, 0x2600, "Killer E2600" },
    { 0x10ec, 0x8169, "RTL8169" }, { 0x10ec, 0x8167, "RTL8110SC/8169SC" }, { 0x10ec, 0x8136, "RTL8101/8102/8106" },
    { 0x1186, 0x4300, "D-Link DGE-528T" }, { 0x1259, 0xc107, "Allied Telesyn 8169" },
    { 0x1737, 0x1032, "Linksys 8169" },
};

int realtek_eth_match(uint16_t vendor, uint16_t device, const char **name)
{
    for (uint32_t i = 0; i < sizeof s_chips / sizeof s_chips[0]; i++)
        if (s_chips[i].vendor == vendor && s_chips[i].device == device) { *name = s_chips[i].name; return 1; }
    return 0;
}

static uint8_t  r8(struct rtk *d, uint32_t o) { return *(volatile uint8_t *)(d->r + o); }
static uint16_t r16(struct rtk *d, uint32_t o) { return *(volatile uint16_t *)(d->r + o); }
static uint32_t r32(struct rtk *d, uint32_t o) { return *(volatile uint32_t *)(d->r + o); }
static void w8(struct rtk *d, uint32_t o, uint8_t v) { *(volatile uint8_t *)(d->r + o) = v; }
static void w16(struct rtk *d, uint32_t o, uint16_t v) { *(volatile uint16_t *)(d->r + o) = v; }
static void w32(struct rtk *d, uint32_t o, uint32_t v) { *(volatile uint32_t *)(d->r + o) = v; }
static void m8(struct rtk *d, uint32_t o, uint8_t clr, uint8_t set) { w8(d, o, (uint8_t)((r8(d, o) & ~clr) | set)); }

static void usleep_busy(uint32_t us)
{
    uint64_t end = uptime_ns() + (uint64_t)us * 1000u;
    for (uint32_t i = 0; i < us * 100u && uptime_ns() < end; i++) __asm__ volatile("pause");
}

/* ------------------------------------------------------------ PHY */

static void phy_ocp_w(struct rtk *d, uint16_t reg, uint16_t v)
{
    w32(d, R_PHYOCP, 0x80000000u | ((uint32_t)(reg >> 1) << 16) | v);
    for (int i = 0; i < 2000 && (r32(d, R_PHYOCP) & 0x80000000u); i++) usleep_busy(1);
}

static uint16_t phy_ocp_r(struct rtk *d, uint16_t reg)
{
    w32(d, R_PHYOCP, (uint32_t)(reg >> 1) << 16);
    for (int i = 0; i < 2000 && !(r32(d, R_PHYOCP) & 0x80000000u); i++) usleep_busy(1);
    return (uint16_t)r32(d, R_PHYOCP);
}

/* The standard MII registers, wherever they are. */
static void mii_w(struct rtk *d, uint8_t reg, uint16_t v)
{
    if (d->ocp_phy) { phy_ocp_w(d, (uint16_t)(0xA400u + reg * 2u), v); return; }
    w32(d, R_PHYAR, 0x80000000u | ((uint32_t)reg << 16) | v);
    for (int i = 0; i < 1000 && (r32(d, R_PHYAR) & 0x80000000u); i++) usleep_busy(1);
    usleep_busy(20);
}

static uint16_t mii_r(struct rtk *d, uint8_t reg)
{
    if (d->ocp_phy) return phy_ocp_r(d, (uint16_t)(0xA400u + reg * 2u));
    w32(d, R_PHYAR, (uint32_t)reg << 16);
    for (int i = 0; i < 1000 && !(r32(d, R_PHYAR) & 0x80000000u); i++) usleep_busy(1);
    uint16_t v = (uint16_t)r32(d, R_PHYAR);
    usleep_busy(20);
    return v;
}

/* ------------------------------------------------------------ Gigabit family */

static int giga_init(struct rtk *d)
{
    int i;
    w16(d, R_IMR16, 0);
    w8(d, R_CMD, CMD_RST);
    for (i = 0; i < 100 && (r8(d, R_CMD) & CMD_RST); i++) sleep_ms(1);
    if (i == 100) return -1;
    w16(d, R_IMR16, 0);
    w16(d, R_ISR16, 0xFFFFu);
    /* Another system may have cut the data path from the PHY; a reset does
     * not restore it. */
    w32(d, R_MISC, r32(d, R_MISC) & ~MISC_RXDV);
    d->ocp_phy = (r32(d, R_TCR) & TCR_HWREV) >= 0x4C000000u;         /* RTL8168G and later */
    /* transmit and receive engines on, no VLAN stripping (addresses are
     * below 4 GiB: no dual address cycle) */
    w16(d, R_CPCR, (uint16_t)((r16(d, R_CPCR) & ~0x0050u) | 0x000Bu));
    w16(d, R_RMS, RX_MAX);
    if (!(r8(d, R_PHYSTAT) & PHY_LINK)) {
        m8(d, R_PMCH, 0, 0x80);                                      /* PHY clock on */
        if (!d->ocp_phy) mii_w(d, 0x0E, 0);                          /* RTL8211B: no link without it */
        uint16_t g = mii_r(d, 9);
        if (g != 0xFFFFu) mii_w(d, 9, (uint16_t)(g | 0x0300u));      /* advertise 1 Gbit/s */
        mii_w(d, 0, 0x1200u);                                        /* power up, negotiate */
    }
    return 0;
}

static void giga_start(struct rtk *d)
{
    w32(d, R_TXD + 4, (uint32_t)(d->tx_pa >> 32));
    w32(d, R_TXD, (uint32_t)d->tx_pa);
    w32(d, R_RXD + 4, (uint32_t)(d->rx_pa >> 32));
    w32(d, R_RXD, (uint32_t)d->rx_pa);
    w32(d, R_MAR0, 0xFFFFFFFFu);
    w32(d, R_MAR4, 0xFFFFFFFFu);
    w8(d, R_CMD, CMD_TE | CMD_RE);
    w32(d, R_TCR, (r32(d, R_TCR) & ~0x0700u) | 0x0700u);
    uint32_t rcr = r32(d, R_RCR) & ~(0x01000000u | 0xE000u | 0x1800u | 0x0700u | 0x3Fu);
    w32(d, R_RCR, rcr | 0xE000u | 0x0700u | RCR_AB | RCR_AM | RCR_APM);
}

/* ------------------------------------------------------------ RTL8125 */

static void mac_w(struct rtk *d, uint16_t reg, uint16_t v)
{
    w32(d, R_MACOCP, 0x80000000u | ((uint32_t)(reg >> 1) << 16) | v);
}

static uint16_t mac_r(struct rtk *d, uint16_t reg)
{
    w32(d, R_MACOCP, (uint32_t)(reg >> 1) << 16);
    return (uint16_t)r32(d, R_MACOCP);
}

static void mac_m(struct rtk *d, uint16_t reg, uint16_t clr, uint16_t set)
{
    mac_w(d, reg, (uint16_t)((mac_r(d, reg) & ~clr) | set));
}

static void no_aspm(struct rtk *d)
{
    m8(d, R_CFG2, 0x80, 0);
    m8(d, R_CFG5, 0x01, 0);
}

static int r25_reset(struct rtk *d)
{
    int i;
    w32(d, R_RCR, r32(d, R_RCR) & ~0x3Fu);
    m8(d, R_PPSW, 0, 0x08);                                          /* close the receive gate */
    m8(d, R_CMD, 0, CMD_STOP);
    usleep_busy(200);
    for (i = 0; i < 3000 && (r8(d, R_MCUCMD) & 0x30u) != 0x30u; i++) usleep_busy(50);
    if (d->type != R25A)
        for (i = 0; i < 3000 && (r16(d, R_IM) & 0x0103u) != 0x0103u; i++) usleep_busy(50);
    w8(d, R_CMD, r8(d, R_CMD) & (CMD_TE | CMD_RE));
    w8(d, R_CMD, CMD_RST);
    for (i = 0; i < 100 && (r8(d, R_CMD) & CMD_RST); i++) sleep_ms(1);
    return i == 100 ? -1 : 0;
}

static void r25_wait_list(struct rtk *d)
{
    for (int i = 0; i < 10; i++) {
        usleep_busy(100);
        if (r16(d, R_TWICMD) & 0x0200u) return;
    }
}

static int r25_init(struct rtk *d)
{
    int i;
    w32(d, R_IMR32, 0);
    w32(d, R_ISR32, 0xFFFFFFFFu);
    m8(d, R_EECMD, 0, EECMD_CFG);
    /* leave the "out of band" state (wake on LAN, management) */
    mac_w(d, 0xC0BC, 0x00FF);
    if (r25_reset(d)) return -1;
    m8(d, R_MCUCMD, 0x80, 0);
    mac_m(d, 0xE8DE, 0x4000, 0);
    r25_wait_list(d);
    mac_w(d, 0xC0AA, 0x06BE);
    mac_w(d, 0xC0A6, (uint16_t)((14125u + 1500u) >> 4));
    mac_w(d, 0xC01E, 0x5555);
    r25_wait_list(d);
    if (mac_r(d, 0xD42C) & 0x0100u) {
        for (i = 0; i < 100 && (phy_ocp_r(d, 0xA420) & 7u) != 2u; i++) sleep_ms(1);
        mac_m(d, 0xD42C, 0x0100, 0);
        if (d->type != R25A) phy_ocp_w(d, 0xA466, (uint16_t)(phy_ocp_r(d, 0xA466) & ~0x0001u));
        phy_ocp_w(d, 0xA468, (uint16_t)(phy_ocp_r(d, 0xA468) & ~0x000Au));
    }
    /* PHY power */
    m8(d, R_PMCH, 0, 0xC0);
    mii_w(d, 0, 0x1000u);
    for (i = 0; i < 100 && (phy_ocp_r(d, 0xA420) & 7u) != 3u; i++) sleep_ms(1);
    /* chip */
    no_aspm(d);
    m8(d, 0xF1, 0x80, 0);
    if (d->type == R25D) mac_m(d, 0xD434, 0, 0x0002);
    mac_m(d, 0xD40A, 0x0010, 0);
    w32(d, 0x58, 0); w32(d, 0x5C, 0); w32(d, 0x8C, 0); w32(d, 0xF4, 0);   /* its timers */
    return r25_reset(d);
}

static void r25_start(struct rtk *d)
{
    static const uint32_t rxcfg[] = { [R25A] = 0x41000400u, [R25B] = 0x41000C00u, [R25D] = 0x40200C00u };
    uint32_t v;
    m8(d, R_EECMD, 0, EECMD_CFG);
    m8(d, 0xF1, 0x80, 0);
    no_aspm(d);
    w16(d, R_EEE_TXI, 1500u + 14u + 32u);
    w32(d, R_RXD, (uint32_t)d->rx_pa);
    w32(d, R_RXD + 4, (uint32_t)(d->rx_pa >> 32));
    w32(d, R_TXD, (uint32_t)d->tx_pa);
    w32(d, R_TXD + 4, (uint32_t)(d->tx_pa >> 32));
    w32(d, R_RCR, rxcfg[d->type]);
    w32(d, R_TCR, 0x03000700u);
    if (d->type != R25D) w16(d, 0x0382, 0x221B);
    w32(d, R_RSS, 0);                                                /* one queue */
    w16(d, R_RXQ, r16(d, R_RXQ) & 0xFFE3u);
    m8(d, R_CFG1, 0x10, 0);
    mac_w(d, 0xC140, 0xFFFF);
    mac_w(d, 0xC142, 0xFFFF);
    mac_m(d, 0xEB58, 0, 0x0001);                                     /* 32-byte transmit descriptors */
    if (d->type == R25D) m8(d, R_RXDTYPE, 0x01, 0x02);
    mac_m(d, 0xE614, 0x0700, d->type == R25B ? 0x0200 : 0x0300);
    mac_m(d, 0xE63E, 0x0C00, 0);
    mac_m(d, 0xE63E, 0x0030, 0x0020);
    mac_m(d, 0xC0B4, 0x0001, 0);
    mac_m(d, 0xC0B4, 0, 0x0001);
    mac_m(d, 0xC0B4, 0, 0x000C);
    mac_m(d, 0xEB6A, 0x00FF, 0x0033);
    mac_m(d, 0xEB50, 0x03E0, 0x0040);
    mac_m(d, 0xE056, 0x00F0, 0);
    w8(d, R_TDFNR, 0x10);
    mac_m(d, 0xE040, 0x1000, 0);
    mac_m(d, 0xEA1C, 0x0003, 0x0001);
    mac_w(d, 0xE0C0, d->type == R25D ? 0x4403 : 0x4400);
    mac_m(d, 0xE052, 0x0088, 0x0060);
    mac_m(d, 0xD430, 0x0FFF, 0x045F);
    m8(d, R_DLLPR, 0, 0xC0);
    m8(d, R_PPSW, 0, 0x40);
    if (d->type == R25A) m8(d, R_MCUCMD, 0, 0x01);
    mac_m(d, 0xE080, 0x0002, 0);
    mac_m(d, 0xEA1C, 0x0004, 0);
    mac_m(d, 0xEB54, 0, 0x0001);
    usleep_busy(1);
    mac_m(d, 0xEB54, 0x0001, 0);
    w16(d, 0x1880, r16(d, 0x1880) & 0xFFCFu);
    if (d->type != R25A) m8(d, R_INT_CFG0, d->type == R25D ? 0x21 : 0x07, 0);
    if (d->type == R25B) w16(d, R_INT_CFG1, 0);
    for (uint32_t i = 0; i < (d->type == R25B ? 32u : 64u); i++) w32(d, 0x0A00u + i * 4u, 0);
    mac_m(d, 0xC0AC, 0, 0x1F80);
    mac_w(d, 0xE098, 0xC302);
    mac_m(d, 0xE032, 0x0003, 0);
    /* PCI configuration space, through the chip */
    w32(d, R_CSIAR, 0x98u | 0xF000u);
    for (int i = 0; i < 2000 && !(r32(d, R_CSIAR) & 0x80000000u); i++) usleep_busy(1);
    v = r32(d, R_CSIDR) & ~0x0000FF00u;
    w32(d, R_CSIDR, v);
    w32(d, R_CSIAR, 0x98u | 0xF000u | 0x80000000u);
    for (int i = 0; i < 2000 && (r32(d, R_CSIAR) & 0x80000000u); i++) usleep_busy(1);
    usleep_busy(20);
    mac_m(d, 0xE092, 0x00FF, 0);
    if (d->type == R25D) {
        mac_m(d, 0xD3F0, 0x0001, 0);
        mac_m(d, 0xD3F2, 0x0001, 0);
        mac_m(d, 0xE85A, 0x0040, 0);
    }
    w16(d, R_RMS, d->type == R25D ? RX_MAX | 0x8000u : RX_MAX);
    m8(d, R_PPSW, 0x08, 0);                                          /* open the receive gate */
    w32(d, R_RCR, r32(d, R_RCR) | RCR_AB | RCR_AM | RCR_APM);
    w32(d, R_MAR0, 0xFFFFFFFFu);
    w32(d, R_MAR4, 0xFFFFFFFFu);
    no_aspm(d);
    m8(d, R_EECMD, EECMD_CFG, 0);
    usleep_busy(10);
    /* 10 Mbit/s to 2.5 Gbit/s, negotiated */
    phy_ocp_w(d, 0xA428, (uint16_t)(phy_ocp_r(d, 0xA428) & ~0x0200u));
    phy_ocp_w(d, 0xA5EA, (uint16_t)(phy_ocp_r(d, 0xA5EA) & ~0x0001u));
    mii_w(d, 4, 0x0DE1u);
    mii_w(d, 9, 0x0300u);
    phy_ocp_w(d, 0xA5D4, (uint16_t)(phy_ocp_r(d, 0xA5D4) | 0x0080u));
    mii_w(d, 0, 0x9200u);
    w8(d, R_CMD, CMD_TE | CMD_RE);
}

/* ------------------------------------------------------------ frames */

static volatile uint32_t *word(uint8_t *ring, uint32_t i, uint32_t sz, uint32_t off)
{
    return (volatile uint32_t *)(ring + i * sz + off);
}

static void rx_give(struct rtk *d, uint32_t i)
{
    uint64_t pa = d->rxb_pa + i * BUF_SZ;
    *word(d->rx, i, d->rx_sz, d->rx_addr) = (uint32_t)pa;
    *word(d->rx, i, d->rx_sz, d->rx_addr + 4) = (uint32_t)(pa >> 32);
    *word(d->rx, i, d->rx_sz, d->rx_cmd ? d->rx_cmd - 4 : 4) = 0;
    __asm__ volatile("sfence" ::: "memory");
    *word(d->rx, i, d->rx_sz, d->rx_cmd) = D_OWN | (i == RX_N - 1 ? D_EOR : 0) | BUF_SZ;
}

static int rtk_send(struct nic *n, const void *frame, uint32_t len)
{
    struct rtk *d = n->priv;
    uint64_t fl;
    if (!len || len > 1600) return -1;
    spin_lock_irqsave(&d->lock, &fl);
    uint32_t i = d->tx_i;
    volatile uint32_t *cmd = word(d->tx, i, d->tx_sz, 0);
    if (*cmd & D_OWN) { spin_unlock_irqrestore(&d->lock, fl); return -1; }   /* full: the frame is lost */
    memcpy(d->txb + i * BUF_SZ, frame, len);
    uint64_t pa = d->txb_pa + i * BUF_SZ;
    *word(d->tx, i, d->tx_sz, 4) = 0;
    *word(d->tx, i, d->tx_sz, 8) = (uint32_t)pa;
    *word(d->tx, i, d->tx_sz, 12) = (uint32_t)(pa >> 32);
    __asm__ volatile("sfence" ::: "memory");
    *cmd = D_OWN | (i == TX_N - 1 ? D_EOR : 0) | D_FS | D_LS | len;
    __asm__ volatile("mfence" ::: "memory");
    if (d->type == GIGA) w8(d, R_TPPOLL, 0x40);
    else w16(d, R_TXSTART, 0x0001);
    d->tx_i = (i + 1) % TX_N;
    spin_unlock_irqrestore(&d->lock, fl);
    return 0;
}

static uint32_t rtk_recv(struct nic *n, void *buf, uint32_t cap)
{
    struct rtk *d = n->priv;
    for (uint32_t k = 0; k < RX_N; k++) {
        uint32_t i = d->rx_i, st = *word(d->rx, i, d->rx_sz, d->rx_cmd);
        if (st & D_OWN) break;
        __asm__ volatile("lfence" ::: "memory");
        uint32_t len = st & D_LEN;                                   /* with its 4-byte checksum */
        int ok = (st & d->rx_first) && (st & d->rx_last) && !(st & d->rx_err) && len >= 18 && len - 4 <= cap &&
                 len <= BUF_SZ;
        if (ok) memcpy(buf, d->rxb + i * BUF_SZ, len - 4);
        rx_give(d, i);
        d->rx_i = (i + 1) % RX_N;
        if (ok) return len - 4;
    }
    /* acknowledge "no descriptor left" and the rest: some chips wait for it */
    if (d->type == GIGA) { uint16_t s = r16(d, R_ISR16); if (s) w16(d, R_ISR16, s); }
    else { uint32_t s = r32(d, R_ISR32); if (s) w32(d, R_ISR32, s); }
    return 0;
}

static int rtk_link(struct nic *n, uint32_t *mbps)
{
    struct rtk *d = n->priv;
    uint32_t s = d->type == GIGA ? r8(d, R_PHYSTAT) : r16(d, R_PHYSTAT);
    if (r32(d, R_TCR) == 0xFFFFFFFFu || !(s & PHY_LINK)) return 0;   /* all ones: the card is gone */
    *mbps = s & PHY_2500 ? 2500u : s & PHY_1000 ? 1000u : s & PHY_100 ? 100u : s & PHY_10 ? 10u : 0u;
    return 1;
}

int realtek_eth_init(struct nic *n)
{
    struct rtk *d = kmalloc_zeroed(sizeof *d);
    if (!d) return BOOT_PROBE_FAILED;
    int r25 = n->pci.device_id == 0x8125 || n->pci.device_id == 0x3000;
    const char *why = "no memory BAR";
    uint32_t rev = 0;
    d->lock = (spinlock_t)SPINLOCK_INIT;
    d->r = nic_map_bar(n, r25 ? 0x10000u : 0x100u);
    if (!d->r || r32(d, R_TCR) == 0xFFFFFFFFu) goto fail;
    rev = r32(d, R_TCR) & TCR_HWREV;
    d->rx_sz = 16; d->rx_cmd = 0; d->rx_addr = 8;
    d->rx_first = D_FS; d->rx_last = D_LS; d->rx_err = 0x00200000u;
    d->tx_sz = 16;
    if (r25) {
        d->ocp_phy = 1;
        d->tx_sz = 32;
        d->type = rev == 0x60900000u ? R25A : rev == 0x64100000u ? R25B :
                  rev == 0x68800000u || rev == 0x68900000u ? R25D : GIGA;
        why = "unknown revision";
        if (d->type == GIGA) goto fail;
        if (d->type == R25D) d->rx_err = 0x00400000u;
        else {
            d->rx_sz = 32; d->rx_cmd = 28; d->rx_addr = 16;
            d->rx_first = 0x02000000u; d->rx_last = 0x01000000u; d->rx_err = 0x00100000u;
        }
    }
    why = "reset timeout";
    if (r25 ? r25_init(d) : giga_init(d)) goto fail;
    if (r25) {
        uint32_t lo = r32(d, R_ADDR0);
        uint16_t hi = r16(d, R_ADDR0 + 4);
        memcpy(n->mac, &lo, 4);
        memcpy(n->mac + 4, &hi, 2);
    }
    if (!r25 || (n->mac[0] & 1) || !(n->mac[0] | n->mac[1] | n->mac[2] | n->mac[3] | n->mac[4] | n->mac[5]))
        for (uint32_t i = 0; i < 6; i++) n->mac[i] = r8(d, R_MAC0 + i);
    why = "no MAC address";
    if ((n->mac[0] & 1) || !(n->mac[0] | n->mac[1] | n->mac[2] | n->mac[3] | n->mac[4] | n->mac[5])) goto fail;
    why = "no memory";
    d->rx = nic_dma_alloc(RX_N * d->rx_sz, &d->rx_pa);
    d->tx = nic_dma_alloc(TX_N * d->tx_sz, &d->tx_pa);
    d->rxb = nic_dma_alloc(RX_N * BUF_SZ, &d->rxb_pa);
    d->txb = nic_dma_alloc(TX_N * BUF_SZ, &d->txb_pa);
    if (!d->rx || !d->tx || !d->rxb || !d->txb) goto fail;
    for (uint32_t i = 0; i < RX_N; i++) rx_give(d, i);
    if (r25) {
        uint32_t lo, hi = 0;
        memcpy(&lo, n->mac, 4);
        memcpy(&hi, n->mac + 4, 2);
        m8(d, R_EECMD, 0, EECMD_CFG);
        w32(d, R_MAC0, lo);
        w32(d, R_MAC0 + 4, hi);
        r25_start(d);
    } else {
        giga_start(d);
    }
    n->priv = d;
    n->send = rtk_send;
    n->recv = rtk_recv;
    n->get_link = rtk_link;
    klog(LOG_INFO, "net", "%s: revision %08x", (const char *)n->name, (uint64_t)rev);
    return BOOT_PROBE_OK;
fail:
    klog(LOG_ERROR, "net", "%s: %s (revision %08x)", (const char *)n->name, why, (uint64_t)rev);
    nic_dma_free(d->rx, RX_N * d->rx_sz);
    nic_dma_free(d->tx, TX_N * d->tx_sz);
    nic_dma_free(d->rxb, RX_N * BUF_SZ);
    nic_dma_free(d->txb, TX_N * BUF_SZ);
    kfree(d);
    return BOOT_PROBE_FAILED;
}
