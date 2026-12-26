/* ============================================================================
 * tcp.h -- TCP client connections (RFC 9293 subset)
 *
 * Active open only (connect / send / recv / close), which is what the HTTP,
 * TLS and DNS-over-TCP clients need. Ported from FarfaOS's tcp.c and made
 * SMP-safe: one irqsave spinlock guards the connection table, and no
 * segment is ever transmitted while it is held.
 *
 * Handles are small integers (>= 0). Every call that waits takes a timeout
 * in milliseconds and polls with sleep_ms(), so it must run in thread
 * context with interrupts enabled.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

#define TCP_MAX_CONN   64
#define TCP_RBUF_SIZE  65536u      /* receive ring per connection */
#define TCP_SBUF_SIZE  32768u      /* sent-but-unacknowledged bytes */
#define TCP_MSS_DEFAULT 1460u

/* TCP flag bits (byte 13 of the header) */
#define TCP_FIN 0x01
#define TCP_SYN 0x02
#define TCP_RST 0x04
#define TCP_PSH 0x08
#define TCP_ACK 0x10
#define TCP_URG 0x20

struct tcp_header {
    uint16_t src_port;     /* big-endian */
    uint16_t dst_port;
    uint32_t seq;
    uint32_t ack;
    uint8_t  data_off;     /* upper 4 bits: header length in 32-bit words */
    uint8_t  flags;
    uint16_t window;
    uint16_t checksum;
    uint16_t urgent;
} __attribute__((packed));

#define TCP_HEADER_SIZE 20

/* Open a connection to ip (network byte order) : port (host order).
 * Returns a handle >= 0, or -ECONNREFUSED (RST), -ETIMEDOUT, -ENETDOWN
 * (no address yet), -EMFILE (table full), -ENOMEM. */
int  tcp_connect(uint32_t ip, uint16_t port, uint32_t timeout_ms);

/* Queue all of data. Returns 0, or -ECONNRESET / -ENOTCONN / -ETIMEDOUT
 * (peer window stayed closed for timeout_ms). */
int  tcp_send(int h, const void *data, uint32_t len, uint32_t timeout_ms);

/* Read up to max bytes. Returns the count (> 0), 0 at end of stream (peer
 * closed), -ETIMEDOUT when nothing arrived in timeout_ms, -ECONNRESET. */
int  tcp_recv(int h, void *buf, uint32_t max, uint32_t timeout_ms);

/* Send FIN, give the peer a moment to acknowledge, free the slot. */
void tcp_close(int h);

/* Bytes waiting in the receive ring (0 if none or bad handle). */
uint32_t tcp_available(int h);

/* The same without waiting, for a program that polls (linux_inet.c).
 * tcp_connect_start sends the SYN and returns the handle at once; tcp_status
 * says what the connection is ready for; tcp_send_some takes what fits now
 * (0: nothing does); tcp_recv with timeout 0 does not wait; tcp_close_later
 * sends FIN and leaves the slot to the timers. */
#define TCP_RDY_READ  1u      /* bytes, end of stream or an error to read */
#define TCP_RDY_WRITE 2u      /* connected, with room */
#define TCP_RDY_HUP   4u      /* the peer sends no more */
#define TCP_RDY_ERR   8u      /* *err is the -errno it died of */
#define TCP_RDY_WAIT  16u     /* still connecting */
int      tcp_connect_start(uint32_t ip, uint16_t port);
uint32_t tcp_status(int h, int *err);
int      tcp_send_some(int h, const void *data, uint32_t len);
void     tcp_close_later(int h);
uint16_t tcp_local_port(int h);
/* Called with its handle after anything happened to a connection, any context. */
extern void (*tcp_activity)(int h);

/* RX path: an IPv4 payload with protocol 6. src/dst in network order. */
void tcp_handle(uint32_t src_ip, uint32_t dst_ip, const void *seg, uint32_t len);

/* Retransmission timers; run every ~100 ms by the TCP timer thread and by
 * every waiting call. */
void tcp_tick(void);

/* Start the timer thread (called by net_init). */
void tcp_init(void);

/* Ones-complement checksum of seg with the IPv4 pseudo-header. */
uint16_t tcp_checksum(uint32_t src_ip, uint32_t dst_ip, const void *seg, uint32_t len);

/* Tests: replace the transmit path (NULL restores ipv4_send) and the
 * initial sequence number source. */
typedef void (*tcp_tx_fn)(uint32_t dst_ip, const void *seg, uint32_t len);
void tcp_test_set_tx(tcp_tx_fn fn);
void tcp_test_set_iss(uint32_t iss);   /* 0 = random again */
void tcp_test_reset(void);             /* drop every connection */
/* Open a slot in SYN-SENT without waiting (tests drive the handshake). */
int  tcp_test_open(uint32_t ip, uint16_t lport, uint16_t rport);
int  tcp_test_state(int h);            /* TCP_ST_* or -1 */

enum {
    TCP_ST_CLOSED = 0,
    TCP_ST_SYN_SENT,
    TCP_ST_ESTABLISHED,
    TCP_ST_FIN_WAIT,       /* we sent FIN */
    TCP_ST_CLOSE_WAIT,     /* peer sent FIN, we may still send */
};
