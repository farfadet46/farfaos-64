/* ============================================================================
 * ntp_client.h -- SNTP client (FarfaOS)
 *
 * When the network is configured (DHCP done), a small thread queries public
 * NTP servers over UDP and corrects the wall clock through the existing
 * discipline (ke_ntp_adjtime). Started lazily by the desktop's Paramètres
 * window; the query entry points are thread-context only.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

enum ntp_client_state {
    NTP_OFFLINE = 0,   /* no network configuration yet */
    NTP_WAITING = 1,   /* online, not synced (yet) */
    NTP_SYNCING = 2,   /* a query round is in flight */
    NTP_SYNCED  = 3    /* the last attempt succeeded */
};

/* Spawn the sync thread (once; later calls are no-ops). */
void ntp_client_start(void);

/* Start if needed and wake the thread for an immediate attempt. */
void ntp_client_kick(void);

/* One of enum ntp_client_state. */
int ntp_client_state(void);

/* Unix seconds of the last successful sync, 0 if never. */
int64_t ntp_client_last_sync(void);

/* Inbound UDP demux hook (called from udp_handle). 1 if consumed. */
int ntp_udp_input(uint32_t src_ip, uint16_t src_port, uint16_t dst_port,
                  const void *data, uint32_t len);
