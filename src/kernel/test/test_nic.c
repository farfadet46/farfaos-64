/* Network adapters: which one to use, how a chip is named, and what a DHCP
 * answer says (pure functions; no network traffic). */
#include "kernel/test/test.h"
#include "kernel/net/net.h"
#include "kernel/net/nic.h"
#include "libc/string.h"

static void test_nic_choose(void)
{
    static struct nic t[4];

    memset(t, 0, sizeof t);
    TEST_ASSERT_EQ(nic_choose(t, 0, -1), -1, "no adapter");
    TEST_ASSERT_EQ(nic_choose(t, 2, -1), -1, "none has a driver");
    t[1].state = NIC_READY;
    t[2].state = NIC_READY;
    TEST_ASSERT_EQ(nic_choose(t, 4, -1), 1, "no cable at all: the first that works");
    t[2].link = 1; t[2].mbps = 100;
    TEST_ASSERT_EQ(nic_choose(t, 4, 1), 2, "the one with a cable");
    t[1].link = 1; t[1].mbps = 1000;
    TEST_ASSERT_EQ(nic_choose(t, 4, -1), 1, "the fastest");
    TEST_ASSERT_EQ(nic_choose(t, 4, 2), 2, "the one in use is kept while it has a link");
    t[2].link = 0;
    TEST_ASSERT_EQ(nic_choose(t, 4, 2), 1, "its cable is pulled: the other");
    t[1].link = 0;
    TEST_ASSERT_EQ(nic_choose(t, 4, 2), 2, "nothing better: stay");
    t[3].link = 1; t[3].mbps = 2500; t[3].state = NIC_FAILED;
    TEST_ASSERT_EQ(nic_choose(t, 4, 2), 2, "a failed adapter is never used");
}

static void test_nic_describe(void)
{
    char s[48];

    TEST_ASSERT(nic_describe(0x10ec, 0x8139, NIC_WIRED, s, sizeof s) == 1 && !strcmp(s, "Realtek RTL8139"),
                "RTL8139");
    TEST_ASSERT(nic_describe(0x8086, 0x10d3, NIC_WIRED, s, sizeof s) == 1 && !strcmp(s, "Intel 82574L"),
                "Intel 82574L");
    TEST_ASSERT(nic_describe(0x8086, 0x08b1, NIC_WIFI, s, sizeof s) == 1 && !strcmp(s, "Intel Wireless 7260"),
                "a Wi-Fi chip by name");
    TEST_ASSERT(nic_describe(0x10ec, 0x8168, NIC_WIRED, s, sizeof s) == 1 && !strncmp(s, "Realtek RTL81", 13),
                "Realtek Gigabit");
    TEST_ASSERT(nic_describe(0x8086, 0xffff, NIC_WIRED, s, sizeof s) == 0 && s[0], "an unknown Intel chip");
    TEST_ASSERT(nic_describe(0xfffe, 1, NIC_OTHER, s, sizeof s) == 0 && s[0], "an unknown maker");
    TEST_ASSERT(nic_describe(0x8086, 0x10d3, NIC_WIRED, s, 6) == 1 && strlen(s) < 6, "cut to the buffer");
    /* a Wi-Fi chip is never handed to a wired driver */
    const char *n;
    TEST_ASSERT(!intel_eth_match(0x8086, 0x08b1, &n) && !realtek_eth_match(0x8086, 0x08b1, &n), "no wired driver");
}

#define HEAD 240u                       /* up to and including the magic cookie */

static const uint8_t s_mac[6] = { 2, 0, 0, 1, 2, 3 };

static uint32_t answer(uint8_t *p, const uint8_t *opts, uint32_t n)
{
    memset(p, 0, HEAD);
    p[0] = 2; p[1] = 1; p[2] = 6;
    p[4] = 0x11; p[5] = 0x22; p[6] = 0x33; p[7] = 0x44;
    p[16] = 192; p[17] = 168; p[18] = 1; p[19] = 20;
    memcpy(p + 28, s_mac, 6);
    p[236] = 0x63; p[237] = 0x82; p[238] = 0x53; p[239] = 0x63;
    memcpy(p + HEAD, opts, n);
    return HEAD + n;
}

static void test_dhcp_parse(void)
{
    static uint8_t p[320];
    struct dhcp_lease l;
    static const uint8_t full[] = {
        53, 1, DHCP_ACK, 0, 1, 4, 255, 255, 0, 0, 3, 8, 192, 168, 1, 1, 192, 168, 1, 2,
        6, 4, 9, 9, 9, 9, 54, 4, 192, 168, 1, 1, 51, 4, 0, 0, 14, 16, 58, 4, 0, 0, 3, 132, 255 };
    static const uint8_t bare[] = { 53, 1, DHCP_OFFER, 3, 4, 10, 0, 0, 1, 255 };
    static const uint8_t cut[] = { 53, 1, DHCP_NAK, 3, 200, 10, 0 };
    static const uint8_t shorty[] = { 53, 1, DHCP_ACK, 51, 4, 0, 0, 0, 5, 58, 4, 0, 0, 1, 0, 255 };
    uint32_t n = answer(p, full, sizeof full);

    TEST_ASSERT_EQ(dhcp_parse(p, n, 0x11223344u, s_mac, &l), DHCP_ACK, "an ACK");
    TEST_ASSERT(l.ip == MAKE_IP(192, 168, 1, 20) && l.subnet == MAKE_IP(255, 255, 0, 0) &&
                l.gateway == MAKE_IP(192, 168, 1, 1) && l.dns == MAKE_IP(9, 9, 9, 9) &&
                l.server == MAKE_IP(192, 168, 1, 1), "addresses; first gateway of two");
    TEST_ASSERT(l.lease_s == 3600 && l.renew_s == 900, "lease times");
    TEST_ASSERT_EQ(dhcp_parse(p, n, 0x11223345u, s_mac, &l), 0, "another request's answer");
    p[28] ^= 4;
    TEST_ASSERT_EQ(dhcp_parse(p, n, 0x11223344u, s_mac, &l), 0, "another PC's answer");
    p[28] ^= 4; p[0] = 1;
    TEST_ASSERT_EQ(dhcp_parse(p, n, 0x11223344u, s_mac, &l), 0, "a request, not an answer");
    p[0] = 2;
    TEST_ASSERT_EQ(dhcp_parse(p, HEAD - 1, 0x11223344u, s_mac, &l), 0, "too short");
    n = answer(p, bare, sizeof bare);
    TEST_ASSERT(dhcp_parse(p, n, 0x11223344u, s_mac, &l) == DHCP_OFFER && l.dns == MAKE_IP(10, 0, 0, 1) &&
                l.subnet == MAKE_IP(255, 255, 255, 0) && l.lease_s == 86400 && l.renew_s == 43200, "defaults");
    n = answer(p, cut, sizeof cut);
    TEST_ASSERT(dhcp_parse(p, n, 0x11223344u, s_mac, &l) == DHCP_NAK && !l.gateway, "an option past the end");
    n = answer(p, shorty, sizeof shorty);
    TEST_ASSERT(dhcp_parse(p, n, 0x11223344u, s_mac, &l) == DHCP_ACK && l.lease_s == 60 && l.renew_s == 30,
                "a lease of seconds is a minute; renewal inside it");
}

void test_register_nic(void)
{
    test_suite_register_cat("Network adapter choice", test_nic_choose, TEST_CAT_IPC);
    test_suite_register_cat("Network adapter names", test_nic_describe, TEST_CAT_IPC);
    test_suite_register_cat("DHCP answer parsing", test_dhcp_parse, TEST_CAT_IPC);
}
