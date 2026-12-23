<!-- docs: covers=todo/04-drivers-hardware/TODO-14-network-drivers.md sources=include/kernel/drivers/rtl8139.h,src/kernel/drivers/rtl8139.c,src/kernel/net/ethernet.c,src/kernel/net/nic.c,include/kernel/net/nic.h,src/kernel/net/intel_eth.c,src/kernel/net/realtek_eth.c,src/kernel/net/dhcp.c,include/kernel/net/net.h,src/kernel/main/boot_storage.c reviewed=2026-12-23 order=14 -->
# Network Drivers

## What is it?

Network drivers connect the TCP/IP stack to a wired network card. FarfaOS 64 builds in three: Intel (PRO/1000 to I226), Realtek Gigabit and 2.5 Gbit/s (RTL8169, RTL8168/8111, RTL8101, RTL8125), and the old Realtek RTL8139. Wi-Fi chips are detected and named, but none has a driver.

## How does it work?

**The adapter layer.** [`nic.c`](../../src/kernel/net/nic.c) walks the PCI bus once and records every network controller, with or without a driver, up to eight. Each driver fills a `struct nic` ([`nic.h`](../../include/kernel/net/nic.h)): `send`, `recv`, `get_link`, a MAC address and a name. One adapter at a time carries traffic: `nic_choose()` keeps the one in use while it has a link, otherwise takes the fastest one with a link.

**The `nic` thread.** It polls the receive ring (every millisecond under load, every ten when idle), reads the links twice a second and drives DHCP. The Intel and Realtek Gigabit drivers use no interrupt at all. A cable pulled out drops the address; a cable plugged in asks for a new one. The RTL8139 still receives through its interrupt.

**Intel** ([`intel_eth.c`](../../src/kernel/net/intel_eth.c)). The chip table and workarounds come from iPXE. Chips up to the 82574 and the I217/I218/I219 use the first PRO/1000 descriptors, the 82575 and later the "advanced" ones. The PHY is powered up and told to negotiate through MDIC.

**Realtek** ([`realtek_eth.c`](../../src/kernel/net/realtek_eth.c)). One ring layout for the Gigabit family, two for the RTL8125 (revisions A/B, and D). The RTL8125 set-up comes from OpenBSD's `if_rge`. No Realtek microcode is loaded.

**DHCP** ([`dhcp.c`](../../src/kernel/net/dhcp.c)) resends with growing waits, renews the lease at half its life and starts over after a refusal or an expiry.

```mermaid
flowchart LR
    P[PCI scan] --> C[nic_init]
    C --> I[intel_eth]
    C --> R[realtek_eth]
    C --> O[rtl8139]
    T[nic thread] -->|poll| I
    T -->|poll| R
    T --> D[DHCP]
    I --> N[net_rx]
    R --> N
    O -->|interrupt| N
```

## What has been tested?

| Driver | Tested on |
| --- | --- |
| RTL8139 | QEMU |
| Intel | QEMU only: 82540EM, 82545EM, 82574L, 82576. The I21x, I22x, I350 and other chips of the table have never run |
| Realtek Gigabit | The ring code only, on QEMU's RTL8139 in C+ mode. The chip set-up has never run |
| RTL8125 | Never run |

## What are its interfaces?

| Interface | Purpose |
| --- | --- |
| `nic_init()`, `nic_start()` | Detect the adapters, start the thread |
| `nic_send()`, `nic_get_mac()`, `nic_active()` | The adapter in use |
| `nic_count()`, `nic_get()`, `nic_generation()` | The list Paramètres shows, and when to redraw it |
| `net_init()`, `eth_send()`, `net_rx()` | Ethernet layer entry points ([`net.h`](../../include/kernel/net/net.h)) |
| `dhcp_discover()`, `dhcp_stop()`, `dhcp_tick()` | The DHCP client |

## How do I use it?

Paramètres > Réseau et Internet lists every network card of the PC with its state and its `[vendor:device]` code. The serial log says the same:

```text
adapter Intel 82574L [8086:10d3] at 0:4.0: ready
DHCP: IP <a.b.c.d>, GW <a.b.c.d>, DNS <a.b.c.d>
```

QEMU attaches an RTL8139 by default; `-device e1000e,netdev=net0` (or `e1000`, `igb`) tries the Intel driver. The suites "Network adapter choice", "Network adapter names" and "DHCP answer parsing" cover the pure parts.

## What is not implemented yet?

- **Wi-Fi** ([Wi-Fi Drivers](wifi-drivers.md)): each chip family needs its own driver, its firmware and WPA2.
- **VirtIO-net** ([VirtIO-net Module](../../todo/04-drivers-hardware/TODO-14-network-drivers.md#3-virtio-net-module)) and USB network adapters.
- **Broadcom, Marvell, Atheros and Aquantia** wired chips.
- **Loadable drivers**: everything is linked into the kernel ([Kernel Module System](kernel-modules.md)).
- **Offloads, jumbo frames, IPv6, wake on LAN.**

## How does it compare with Windows 11 and Linux?

Both put every card behind a common driver interface (NDIS, `struct net_device`) and let several carry traffic at once. FarfaOS 64 has the common interface but uses one adapter at a time, and polls where they use interrupts.

## See also

- [Network drivers roadmap](../../todo/04-drivers-hardware/TODO-14-network-drivers.md)
- [Networking](../networking/index.md)
- [Network Boot](../boot/network-boot.md)
- [Kernel Module System](kernel-modules.md)
- [Wi-Fi Drivers](wifi-drivers.md)
- [Core Built-in Drivers](core-drivers.md)
