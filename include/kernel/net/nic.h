/* ============================================================================
 * nic.h -- network adapters: detection, drivers, the active one
 *
 * nic_init() walks the PCI bus once and records every network adapter, with
 * or without a driver, so Paramètres can name the chip of a PC whose card is
 * not supported yet (Wi-Fi above all). A driver fills a struct nic: send,
 * recv (polled by the "nic" thread, no interrupt needed: the PCI interrupt
 * line of a modern PC is often meaningless) and link.
 *
 * One adapter at a time carries traffic, the active one: the first with a
 * link. The thread follows the cables: link gained or lost, another card
 * plugged in; it drives DHCP (dhcp_tick) accordingly.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/drivers/pci.h"

#define NIC_MAX 8

enum { NIC_WIRED = 1, NIC_WIFI, NIC_OTHER };
enum { NIC_NO_DRIVER = 0, NIC_FAILED, NIC_READY };

struct nic {
    struct pci_device pci;
    uint8_t  kind;                /* NIC_WIRED, NIC_WIFI, NIC_OTHER */
    uint8_t  state;               /* NIC_NO_DRIVER, NIC_FAILED, NIC_READY */
    uint8_t  mac[6];
    char     name[48];            /* "Intel I219-V" */
    volatile uint8_t  link;       /* 1: a link */
    volatile uint32_t mbps;       /* its speed, 0 unknown */
    /* the driver's: */
    void    *priv;
    int      (*send)(struct nic *n, const void *frame, uint32_t len);
    uint32_t (*recv)(struct nic *n, void *buf, uint32_t cap);   /* 0: nothing; NULL: interrupt driven */
    int      (*get_link)(struct nic *n, uint32_t *mbps);
};

/* Detect the adapters and start their drivers. An enum boot_probe_result: OK
 * when one at least works, FAILED when none does but one should have, ABSENT
 * when no adapter has a driver. */
int nic_init(void);
/* Start the thread (after net_init). */
void nic_start(void);
/* From a card's interrupt: frames are waiting, don't wait for the next poll. */
void nic_wake(void);

int nic_count(void);
const struct nic *nic_get(int i);
/* The adapter in use, or NULL. */
const struct nic *nic_active(void);
/* Changes whenever an adapter's link or the active adapter changes. */
uint32_t nic_generation(void);

/* Send a frame through the active adapter. 0, or -1. */
int  nic_send(const void *frame, uint32_t len);
void nic_get_mac(uint8_t mac[6]);

/* Pure: which adapter to use, given the one in use (-1 none): keep a card
 * with a link; else the fastest with a link; else the first that works. */
int nic_choose(const struct nic *t, int n, int cur);
/* Pure: the name of a chip. 1 if it is known by name, 0: a generic name. */
int nic_describe(uint16_t vendor, uint16_t device, int kind, char *out, uint32_t cap);

/* ---- for the drivers ---- */
/* Power up, enable memory and DMA, mask INTx; map the first memory BAR. */
volatile uint8_t *nic_map_bar(struct nic *n, uint32_t size);
/* Zeroed, physically contiguous memory below 4 GiB; NULL if there is none. */
void *nic_dma_alloc(uint32_t bytes, uint64_t *phys);
void  nic_dma_free(void *p, uint32_t bytes);

/* Drivers: 1 if the chip is theirs. */
int intel_eth_match(uint16_t vendor, uint16_t device, const char **name);
int intel_eth_init(struct nic *n);
int realtek_eth_match(uint16_t vendor, uint16_t device, const char **name);
int realtek_eth_init(struct nic *n);
