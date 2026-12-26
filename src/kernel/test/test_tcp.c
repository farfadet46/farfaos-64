/* TCP client: checksum against an independent oracle, handshake, RST
 * acceptance, in-order delivery, FIN, unknown-connection reset and the
 * IPv4 input checks TCP relies on. The transmit path is replaced by a
 * capture hook, so nothing leaves the machine. */
#include "kernel/test/test.h"
#include "kernel/net/net.h"
#include "kernel/net/tcp.h"
#include "kernel/errno.h"
#include "libc/string.h"

static uint8_t  cap[8][1500];
static uint32_t cap_len[8];
static uint32_t cap_dst[8];
static int      ncap;

static void capture(uint32_t dst, const void *seg, uint32_t len)
{
    if (ncap < 8 && len <= sizeof cap[0]) {
        memcpy(cap[ncap], seg, len);
        cap_len[ncap] = len;
        cap_dst[ncap] = dst;
    }
    ncap++;
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

#define PEER    MAKE_IP(93, 184, 216, 34)
#define LPORT   49200
#define RPORT   80
#define ISS     0x12345678u
#define PISS    0xABCDEF00u

/* A segment from the peer to us, with a valid checksum. */
static uint32_t mk(uint8_t *s, uint32_t seq, uint32_t ack, uint8_t flags, uint16_t wnd,
                   const char *data, uint32_t dl)
{
    put16(s, RPORT); put16(s + 2, LPORT); put32(s + 4, seq); put32(s + 8, ack);
    s[12] = 5 << 4; s[13] = flags; put16(s + 14, wnd); put16(s + 16, 0); put16(s + 18, 0);
    if (dl) memcpy(s + 20, data, dl);
    put16(s + 16, tcp_checksum(PEER, net_cfg.ip, s, 20 + dl));
    return 20 + dl;
}

static void feed(uint32_t seq, uint32_t ack, uint8_t flags, uint16_t wnd, const char *data, uint32_t dl)
{
    uint8_t s[1500];
    uint32_t n = mk(s, seq, ack, flags, wnd, data, dl);
    tcp_handle(PEER, net_cfg.ip, s, n);
}

static void begin(void)
{
    tcp_test_reset();
    tcp_test_set_tx(capture);
    tcp_test_set_iss(ISS);
    ncap = 0;
}

static void end(void)
{
    tcp_test_reset();
    tcp_test_set_tx(NULL);
    tcp_test_set_iss(0);
}

/* An established connection: SYN-ACK with MSS-less header, window 8192. */
static int established(void)
{
    int h = tcp_test_open(PEER, LPORT, RPORT);
    if (h < 0) return h;
    feed(PISS, ISS + 1, TCP_SYN | TCP_ACK, 8192, NULL, 0);
    return h;
}

static void test_tcp_checksum_oracle(void)
{
    /* Both vectors were computed by an independent Python implementation
     * (struct.unpack over pseudo-header + segment). */
    static const uint8_t syn[] = {
        0xc0, 0x30, 0x00, 0x50, 0x12, 0x34, 0x56, 0x78, 0x00, 0x00, 0x00, 0x00,
        0x60, 0x02, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x02, 0x04, 0x05, 0xb4 };
    static const uint8_t data[] = {
        0x00, 0x50, 0xc0, 0x30, 0xab, 0xcd, 0xef, 0x01, 0x12, 0x34, 0x56, 0x79,
        0x50, 0x18, 0x72, 0x10, 0x00, 0x00, 0x00, 0x00, 'H', 'e', 'l', 'l', 'o' };
    uint32_t a = MAKE_IP(10, 0, 2, 15), b = MAKE_IP(93, 184, 216, 34);
    TEST_ASSERT_EQ(tcp_checksum(a, b, syn, sizeof syn), 0x2d10, "SYN with MSS option");
    TEST_ASSERT_EQ(tcp_checksum(b, a, data, sizeof data), 0x13fe, "odd-length data segment");
    uint8_t ok[sizeof data];
    memcpy(ok, data, sizeof data);
    put16(ok + 16, 0x13fe);
    TEST_ASSERT_EQ(tcp_checksum(b, a, ok, sizeof ok), 0, "valid segment verifies to zero");
}

static void test_tcp_handshake(void)
{
    begin();
    int h = tcp_test_open(PEER, LPORT, RPORT);
    TEST_ASSERT(h >= 0, "slot opened");
    TEST_ASSERT_EQ(tcp_test_state(h), TCP_ST_SYN_SENT, "SYN-SENT before the answer");

    feed(PISS, ISS + 5, TCP_SYN | TCP_ACK, 8192, NULL, 0);        /* wrong ack */
    TEST_ASSERT_EQ(tcp_test_state(h), TCP_ST_SYN_SENT, "SYN-ACK for another SYN is ignored");
    TEST_ASSERT(ncap == 1 && (cap[0][13] & TCP_RST) && be32(cap[0] + 4) == ISS + 5,
                "and answered with RST seq=ack");

    ncap = 0;
    feed(PISS, ISS + 1, TCP_SYN | TCP_ACK, 8192, NULL, 0);
    TEST_ASSERT_EQ(tcp_test_state(h), TCP_ST_ESTABLISHED, "ESTABLISHED after SYN-ACK");
    TEST_ASSERT(ncap == 1 && cap[0][13] == TCP_ACK && be32(cap[0] + 4) == ISS + 1 &&
                be32(cap[0] + 8) == PISS + 1 && cap_dst[0] == PEER, "final ACK seq/ack");
    TEST_ASSERT_EQ(tcp_checksum(net_cfg.ip, PEER, cap[0], cap_len[0]), 0, "our ACK checksums");
    end();
}

static void test_tcp_refused(void)
{
    begin();
    int h = tcp_test_open(PEER, LPORT, RPORT);
    feed(0, ISS + 7, TCP_RST | TCP_ACK, 0, NULL, 0);
    TEST_ASSERT_EQ(tcp_test_state(h), TCP_ST_SYN_SENT, "RST not acknowledging our SYN ignored");
    feed(0, ISS + 1, TCP_RST | TCP_ACK, 0, NULL, 0);
    TEST_ASSERT_EQ(tcp_test_state(h), TCP_ST_CLOSED, "RST for our SYN closes");
    char b[4];
    TEST_ASSERT_EQ(tcp_recv(h, b, sizeof b, 0), -ECONNREFUSED, "recv reports refused");
    end();
}

static void test_tcp_data_in_order(void)
{
    begin();
    int h = established();
    char b[32];
    ncap = 0;
    feed(PISS + 1, ISS + 1, TCP_ACK | TCP_PSH, 8192, "Hello", 5);
    TEST_ASSERT_EQ(tcp_available(h), 5, "5 bytes buffered");
    TEST_ASSERT(ncap == 1 && be32(cap[0] + 8) == PISS + 6, "ACK of the new data");

    feed(PISS + 3, ISS + 1, TCP_ACK, 8192, "llo, world", 10);     /* overlaps 3 bytes */
    TEST_ASSERT_EQ(tcp_available(h), 12, "overlap trimmed, 7 new bytes kept");

    ncap = 0;
    feed(PISS + 40, ISS + 1, TCP_ACK, 8192, "future", 6);          /* a hole before it */
    TEST_ASSERT_EQ(tcp_available(h), 12, "segment after a hole not readable yet");
    TEST_ASSERT(ncap == 1 && be32(cap[0] + 8) == PISS + 13, "and rcv_nxt re-ACKed");

    /* A read of exactly one byte returns it (it used to be taken for the
     * internal "keep waiting" value and swallow the whole ring). */
    TEST_ASSERT(tcp_recv(h, b, 1, 0) == 1 && b[0] == 'H', "a 1-byte read returns one byte");
    TEST_ASSERT_EQ(tcp_available(h), 11, "and leaves the rest buffered");
    int n = tcp_recv(h, b, sizeof b, 0);
    TEST_ASSERT(n == 11 && !memcmp(b, "ello, world", 11), "bytes read in order");
    TEST_ASSERT_EQ(tcp_recv(h, b, sizeof b, 0), -ETIMEDOUT, "empty ring times out at once");
    end();
}

/* Segments out of order, with overlaps and duplicates: the reader gets the
 * bytes once, in order, as soon as each hole is filled. */
static void test_tcp_out_of_order(void)
{
    static const char t[] = "abcdefghijklmnopqrstuvwxyz";
    begin();
    int h = established();
    char b[32];
    feed(PISS + 1 + 20, ISS + 1, TCP_ACK | TCP_FIN, 8192, t + 20, 6);
    feed(PISS + 1 + 10, ISS + 1, TCP_ACK, 8192, t + 10, 4);
    feed(PISS + 1 + 5, ISS + 1, TCP_ACK, 8192, t + 5, 3);
    feed(PISS + 1 + 10, ISS + 1, TCP_ACK, 8192, t + 10, 4);
    TEST_ASSERT_EQ(tcp_available(h), 0, "nothing readable before the first byte");
    ncap = 0;
    feed(PISS + 1, ISS + 1, TCP_ACK, 8192, t, 5);
    TEST_ASSERT_EQ(tcp_available(h), 8, "the first hole filled: 8 bytes");
    TEST_ASSERT(ncap == 1 && be32(cap[0] + 8) == PISS + 1 + 8, "the ACK covers what waited");
    TEST_ASSERT(tcp_recv(h, b, 3, 0) == 3 && !memcmp(b, t, 3), "a read between two holes");
    feed(PISS + 1 + 7, ISS + 1, TCP_ACK, 8192, t + 7, 5);          /* overlaps both sides */
    TEST_ASSERT_EQ(tcp_available(h), 11, "up to the second hole");
    TEST_ASSERT_EQ(tcp_test_state(h), TCP_ST_ESTABLISHED, "the early FIN waits");
    feed(PISS + 1 + 14, ISS + 1, TCP_ACK, 8192, t + 14, 6);
    TEST_ASSERT_EQ(tcp_test_state(h), TCP_ST_CLOSE_WAIT, "and counts once reached");
    TEST_ASSERT(tcp_recv(h, b, sizeof b, 0) == 23 && !memcmp(b, t + 3, 23), "every byte once, in order");
    TEST_ASSERT_EQ(tcp_recv(h, b, sizeof b, 0), 0, "then end of stream");
    end();

    /* more holes than can be remembered, across the end of the ring */
    begin();
    h = established();
    static char big[1400], got[1400];
    uint32_t at = 0;
    for (uint32_t i = 0; i < sizeof big; i++) big[i] = (char)(i * 7 + 3);
    for (int i = 0; i < 46; i++, at += 1400) {                     /* 64400 bytes: near the end */
        feed(PISS + 1 + at, ISS + 1, TCP_ACK, 8192, big, 1400);
        (void)tcp_recv(h, got, sizeof got, 0);
    }
    for (int pass = 0; pass < 2; pass++)
        for (uint32_t i = 14; i-- > 0; )
            if ((i & 1) != (uint32_t)pass) feed(PISS + 1 + at + i * 100, ISS + 1, TCP_ACK, 8192, big + i * 100, 100);
    for (uint32_t i = 0; i < 14; i++)
        feed(PISS + 1 + at + i * 100, ISS + 1, TCP_ACK, 8192, big + i * 100, 100);
    TEST_ASSERT_EQ(tcp_available(h), 1400, "all there");
    at += 1400;
    feed(PISS + 1 + at + 700, ISS + 1, TCP_ACK, 8192, big + 700, 700);
    feed(PISS + 1 + at, ISS + 1, TCP_ACK, 8192, big, 700);
    TEST_ASSERT(tcp_recv(h, got, 1400, 0) == 1400 && !memcmp(got, big, 1400), "the first 1400 intact");
    TEST_ASSERT(tcp_recv(h, got, 1400, 0) == 1400 && !memcmp(got, big, 1400), "and those over the ring's end");
    end();
}

/* What the peer lost comes again without waiting for the timer. */
static void test_tcp_fast_retransmit(void)
{
    static char d[4380];
    begin();
    int h = established();
    ncap = 0;
    TEST_ASSERT_EQ(tcp_send(h, d, sizeof d, 0), 0, "three segments sent");
    TEST_ASSERT_EQ(ncap, 3, "of the default size");
    ncap = 0;
    feed(PISS + 1, ISS + 1, TCP_ACK, 8192, NULL, 0);
    feed(PISS + 1, ISS + 1, TCP_ACK, 8192, NULL, 0);
    TEST_ASSERT_EQ(ncap, 0, "two duplicate ACKs: could be reordering");
    feed(PISS + 1, ISS + 1, TCP_ACK, 8192, NULL, 0);
    TEST_ASSERT(ncap == 1 && be32(cap[0] + 4) == ISS + 1 && cap_len[0] == 1480, "the third: the oldest again");
    ncap = 0;
    feed(PISS + 1, ISS + 1 + 1460, TCP_ACK, 8192, NULL, 0);
    TEST_ASSERT(ncap == 1 && be32(cap[0] + 4) == ISS + 1 + 1460, "a partial ACK: the next one again");
    ncap = 0;
    feed(PISS + 1, ISS + 1 + 4380, TCP_ACK, 8192, NULL, 0);
    TEST_ASSERT_EQ(ncap, 0, "all acknowledged: nothing more");
    end();
}

static void test_tcp_fin(void)
{
    begin();
    int h = established();
    char b[8];
    feed(PISS + 1, ISS + 1, TCP_ACK | TCP_FIN, 8192, "bye", 3);
    TEST_ASSERT_EQ(tcp_test_state(h), TCP_ST_CLOSE_WAIT, "CLOSE-WAIT after the peer's FIN");
    TEST_ASSERT(tcp_recv(h, b, sizeof b, 0) == 3 && !memcmp(b, "bye", 3), "data before FIN");
    TEST_ASSERT_EQ(tcp_recv(h, b, sizeof b, 0), 0, "then end of stream");
    end();
}

static void test_tcp_rst_window(void)
{
    begin();
    int h = established();
    ncap = 0;
    feed(PISS + 100, 0, TCP_RST, 0, NULL, 0);                     /* in window, not exact */
    TEST_ASSERT_EQ(tcp_test_state(h), TCP_ST_ESTABLISHED, "in-window RST does not reset");
    TEST_ASSERT(ncap == 1 && cap[0][13] == TCP_ACK, "it gets a challenge ACK");
    feed(PISS + 1 + 200000, 0, TCP_RST, 0, NULL, 0);
    TEST_ASSERT_EQ(tcp_test_state(h), TCP_ST_ESTABLISHED, "out-of-window RST ignored");
    feed(PISS + 1, 0, TCP_RST, 0, NULL, 0);
    TEST_ASSERT_EQ(tcp_test_state(h), TCP_ST_CLOSED, "exact RST resets");
    char b[2];
    TEST_ASSERT_EQ(tcp_recv(h, b, 2, 0), -ECONNRESET, "recv reports reset");
    end();
}

static void test_tcp_send_ack(void)
{
    begin();
    int h = established();
    ncap = 0;
    TEST_ASSERT_EQ(tcp_send(h, "GET / HTTP/1.0\r\n\r\n", 18, 0), 0, "send queued");
    TEST_ASSERT(ncap == 1 && cap_len[0] == 38 && (cap[0][13] & TCP_PSH) &&
                be32(cap[0] + 4) == ISS + 1 && !memcmp(cap[0] + 20, "GET /", 5), "one data segment");
    TEST_ASSERT_EQ(tcp_checksum(net_cfg.ip, PEER, cap[0], cap_len[0]), 0, "data segment checksums");
    ncap = 0;
    tcp_tick();
    TEST_ASSERT_EQ(ncap, 0, "no retransmission before the timeout");
    feed(PISS + 1, ISS + 19, TCP_ACK, 8192, NULL, 0);
    tcp_tick();
    TEST_ASSERT_EQ(ncap, 0, "acknowledged data is not retransmitted");

    /* the peer's window bounds what one send puts in flight */
    feed(PISS + 1, ISS + 19, TCP_ACK, 4, NULL, 0);
    ncap = 0;
    TEST_ASSERT_EQ(tcp_send(h, "abcdefgh", 8, 0), -ETIMEDOUT, "window full: send times out");
    TEST_ASSERT(ncap >= 1 && cap_len[0] == 24, "only 4 bytes went out");
    end();
}

static void test_tcp_bad_input(void)
{
    begin();
    int h = established();
    uint8_t s[64];
    uint32_t n = mk(s, PISS + 1, ISS + 1, TCP_ACK, 8192, "x", 1);
    s[20] ^= 0xFF;                                                /* corrupt payload */
    tcp_handle(PEER, net_cfg.ip, s, n);
    TEST_ASSERT_EQ(tcp_available(h), 0, "bad checksum dropped");
    n = mk(s, PISS + 1, ISS + 1, TCP_ACK, 8192, NULL, 0);
    s[12] = 15 << 4;                                              /* header longer than segment */
    tcp_handle(PEER, net_cfg.ip, s, n);
    s[12] = 4 << 4;                                               /* shorter than 20 */
    tcp_handle(PEER, net_cfg.ip, s, n);
    TEST_ASSERT_EQ(tcp_test_state(h), TCP_ST_ESTABLISHED, "malformed data offsets ignored");
    TEST_ASSERT_EQ(tcp_send(h + (1 << 8), "x", 1, 0), -ENOTCONN, "stale handle rejected");
    end();
}

static void test_tcp_unknown_connection(void)
{
    begin();
    ncap = 0;
    feed(5000, 0, TCP_SYN, 1024, NULL, 0);
    TEST_ASSERT(ncap == 1 && cap[0][13] == (TCP_RST | TCP_ACK) && be32(cap[0] + 8) == 5001,
                "SYN to a closed port gets RST/ACK seq+1");
    ncap = 0;
    feed(5000, 777, TCP_ACK, 1024, NULL, 0);
    TEST_ASSERT(ncap == 1 && cap[0][13] == TCP_RST && be32(cap[0] + 4) == 777, "stray ACK gets RST seq=ack");
    ncap = 0;
    feed(5000, 0, TCP_RST, 0, NULL, 0);
    TEST_ASSERT_EQ(ncap, 0, "RST is never answered");
    end();
}

/* IPv4 input checks TCP rides on: build an IP datagram around a TCP SYN
 * for a closed port and count the RSTs it provokes. */
static void test_tcp_ipv4_validation(void)
{
    begin();
    uint8_t pkt[80];
    struct ipv4_header *ip = (struct ipv4_header *)pkt;
    uint8_t *t = pkt + 20;
    uint32_t tl = mk(t, 5000, 0, TCP_SYN, 1024, NULL, 0);
    memset(ip, 0, 20);
    ip->ver_ihl = 0x45; ip->ttl = 64; ip->protocol = IP_PROTO_TCP;
    ip->total_len = htons((uint16_t)(20 + tl));
    ip->src_ip = PEER; ip->dst_ip = net_cfg.ip;
    ip->checksum = ipv4_checksum(ip, 20);

    ncap = 0;
    ipv4_handle(pkt, 20 + tl);
    TEST_ASSERT_EQ(ncap, 1, "well-formed datagram reaches TCP");

    ncap = 0;
    ip->ver_ihl = 0x44; ip->checksum = 0; ip->checksum = ipv4_checksum(ip, 20);
    ipv4_handle(pkt, 20 + tl);
    TEST_ASSERT_EQ(ncap, 0, "IHL below 5 dropped");

    ip->ver_ihl = 0x45; ip->total_len = htons(10); ip->checksum = 0; ip->checksum = ipv4_checksum(ip, 20);
    ipv4_handle(pkt, 20 + tl);
    TEST_ASSERT_EQ(ncap, 0, "total_len below the header dropped");

    ip->total_len = htons((uint16_t)(20 + tl)); ip->checksum = 0x1234;
    ipv4_handle(pkt, 20 + tl);
    TEST_ASSERT_EQ(ncap, 0, "bad header checksum dropped");

    ip->flags_frag = htons(0x2000); ip->checksum = 0; ip->checksum = ipv4_checksum(ip, 20);
    ipv4_handle(pkt, 20 + tl);
    TEST_ASSERT_EQ(ncap, 0, "fragment dropped");
    end();
}

void test_register_tcp(void)
{
    test_suite_register_cat("TCP checksum oracle", test_tcp_checksum_oracle, TEST_CAT_IPC);
    test_suite_register_cat("TCP handshake", test_tcp_handshake, TEST_CAT_IPC);
    test_suite_register_cat("TCP connection refused", test_tcp_refused, TEST_CAT_IPC);
    test_suite_register_cat("TCP in-order delivery", test_tcp_data_in_order, TEST_CAT_IPC);
    test_suite_register_cat("TCP out of order", test_tcp_out_of_order, TEST_CAT_IPC);
    test_suite_register_cat("TCP fast retransmit", test_tcp_fast_retransmit, TEST_CAT_IPC);
    test_suite_register_cat("TCP peer FIN", test_tcp_fin, TEST_CAT_IPC);
    test_suite_register_cat("TCP RST window check", test_tcp_rst_window, TEST_CAT_IPC);
    test_suite_register_cat("TCP send and ACK", test_tcp_send_ack, TEST_CAT_IPC);
    test_suite_register_cat("TCP malformed input", test_tcp_bad_input, TEST_CAT_IPC);
    test_suite_register_cat("TCP unknown connection", test_tcp_unknown_connection, TEST_CAT_IPC);
    test_suite_register_cat("TCP IPv4 input checks", test_tcp_ipv4_validation, TEST_CAT_IPC);
}
