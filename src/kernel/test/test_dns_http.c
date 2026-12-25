/* DNS query/answer codec and HTTP response helpers (pure functions; no
 * network traffic). */
#include "kernel/test/test.h"
#include "kernel/net/net.h"
#include "kernel/net/dns.h"
#include "kernel/net/http.h"
#include "kernel/net/cookie.h"
#include "kernel/errno.h"
#include "libc/string.h"

static void test_dns_query(void)
{
    uint8_t q[64];
    static const uint8_t want[] = {
        0x12, 0x34, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0, 0x00, 0x01, 0x00, 0x01 };
    int n = dns_build_query(q, sizeof q, 0x1234, "example.com");
    TEST_ASSERT(n == (int)sizeof want && !memcmp(q, want, sizeof want), "example.com query bytes");
    TEST_ASSERT_EQ(dns_build_query(q, sizeof q, 1, "example.com."), (int)sizeof want, "absolute name");
    TEST_ASSERT_EQ(dns_build_query(q, sizeof q, 1, ""), -EINVAL, "empty name");
    TEST_ASSERT_EQ(dns_build_query(q, sizeof q, 1, "a..b"), -EINVAL, "empty label");
    TEST_ASSERT_EQ(dns_build_query(q, sizeof q, 1, "a b"), -EINVAL, "space in name");
    TEST_ASSERT_EQ(dns_build_query(q, sizeof q, 1,
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.com"), -EINVAL, "label over 63");
    TEST_ASSERT_EQ(dns_build_query(q, 20, 1, "example.com"), -EINVAL, "buffer too small");
}

/* answer: header, question example.com, CNAME -> ptr, A 93.184.216.34 */
static const uint8_t ans[] = {
    0x12, 0x34, 0x81, 0x80, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00,
    7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0, 0x00, 0x01, 0x00, 0x01,
    0xC0, 0x0C, 0x00, 0x05, 0x00, 0x01, 0x00, 0x00, 0x00, 0x3C, 0x00, 0x05, 3, 'w', 'w', 'w', 0,
    0xC0, 0x0C, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x01, 0x2C, 0x00, 0x04, 93, 184, 216, 34 };

static void test_dns_answer(void)
{
    uint32_t ip = 0, ttl = 0;
    TEST_ASSERT(dns_parse_answer(ans, sizeof ans, 0x1234, &ip, &ttl) == 0 &&
                ip == MAKE_IP(93, 184, 216, 34) && ttl == 300, "A record after a CNAME");
    TEST_ASSERT_EQ(dns_parse_answer(ans, sizeof ans, 0x9999, &ip, &ttl), -EIO, "wrong id");
    uint8_t m[sizeof ans];
    memcpy(m, ans, sizeof m);
    m[3] = 0x83;
    TEST_ASSERT_EQ(dns_parse_answer(m, sizeof m, 0x1234, &ip, &ttl), -ENOENT, "NXDOMAIN");
    memcpy(m, ans, sizeof m);
    m[2] |= 0x02;
    TEST_ASSERT_EQ(dns_parse_answer(m, sizeof m, 0x1234, &ip, &ttl), -EIO, "truncated answer refused");
    TEST_ASSERT_EQ(dns_parse_answer(ans, sizeof ans - 2, 0x1234, &ip, &ttl), -EIO, "rdata past the end");
    memcpy(m, ans, sizeof m);
    m[7] = 1;                                         /* only the CNAME */
    TEST_ASSERT_EQ(dns_parse_answer(m, 46, 0x1234, &ip, &ttl), -ENOENT, "no A record");
    /* a name made of labels that never ends */
    uint8_t loop[40];
    memset(loop, 0, sizeof loop);
    loop[0] = 0x12; loop[1] = 0x34; loop[2] = 0x81; loop[5] = 1;
    for (int i = 12; i < 40; i += 2) { loop[i] = 1; loop[i + 1] = 'a'; }
    TEST_ASSERT_EQ(dns_parse_answer(loop, sizeof loop, 0x1234, &ip, &ttl), -EIO, "unterminated name");
    TEST_ASSERT_EQ(dns_parse_answer(ans, 11, 0x1234, &ip, &ttl), -EIO, "short header");
}

static void test_dns_ipv4_literal(void)
{
    uint32_t ip;
    TEST_ASSERT(dns_parse_ipv4("10.0.2.2", &ip) == 0 && ip == MAKE_IP(10, 0, 2, 2), "dotted quad");
    TEST_ASSERT_EQ(dns_parse_ipv4("256.1.1.1", &ip), -EINVAL, "octet over 255");
    TEST_ASSERT_EQ(dns_parse_ipv4("1.2.3", &ip), -EINVAL, "three parts");
    TEST_ASSERT_EQ(dns_parse_ipv4("1.2.3.4.5", &ip), -EINVAL, "five parts");
    TEST_ASSERT_EQ(dns_parse_ipv4("example.com", &ip), -EINVAL, "a name is not a literal");
    TEST_ASSERT(dns_resolve("192.168.1.9", &ip, 0) == 0 && ip == MAKE_IP(192, 168, 1, 9),
                "resolve takes literals without a query");
}

static void test_http_head(void)
{
    static struct http_head h;                           /* 4 KB: off the stack */
    const char *r1 = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                     "content-length: 12\r\n\r\nHello world!";
    TEST_ASSERT(http_parse_head(r1, (uint32_t)strlen(r1), &h) == 0 && h.status == 200 &&
                h.content_length == 12 && !h.chunked && h.head_len == strlen(r1) - 12 &&
                !strcmp(h.content_type, "text/html; charset=utf-8"), "200 with Content-Length");
    const char *r2 = "HTTP/1.1 301 Moved\r\nLocation:  /new/place \r\nTransfer-Encoding: chunked\r\n"
                     "Content-Length: 5\r\n\r\n";
    TEST_ASSERT(http_parse_head(r2, (uint32_t)strlen(r2), &h) == 0 && h.status == 301 &&
                h.chunked && h.content_length == -1 && !strcmp(h.location, "/new/place"),
                "redirect, chunked overrides Content-Length");
    TEST_ASSERT_EQ(http_parse_head("HTTP/1.1 200 OK\r\nX: y\r\n", 23, &h), 1, "incomplete head");
    TEST_ASSERT_EQ(http_parse_head("SSH-2.0-x\r\n\r\n", 13, &h), -EIO, "not HTTP");
    const char *r3 = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Length: 6\r\n\r\n";
    TEST_ASSERT_EQ(http_parse_head(r3, (uint32_t)strlen(r3), &h), -EIO, "conflicting lengths");
    const char *r4 = "HTTP/1.1 200 OK\r\nContent-Length: 5x\r\n\r\n";
    TEST_ASSERT_EQ(http_parse_head(r4, (uint32_t)strlen(r4), &h), -EIO, "bad length");
    const char *r5 = "HTTP/1.0 404 Not Found\n\n";
    TEST_ASSERT_EQ(http_parse_head(r5, (uint32_t)strlen(r5), &h), 1, "bare LF heads are not accepted");
}

static void test_http_chunked(void)
{
    uint8_t b[64];
    const char *c = "4\r\nWiki\r\n5;ext=1\r\npedia\r\n0\r\nTrailer: x\r\n\r\n";
    memcpy(b, c, strlen(c));
    int n = http_dechunk(b, (uint32_t)strlen(c));
    TEST_ASSERT(n == 9 && !memcmp(b, "Wikipedia", 9), "two chunks and a trailer");
    const char *bad = "A\r\nshort\r\n0\r\n\r\n";
    memcpy(b, bad, strlen(bad));
    TEST_ASSERT_EQ(http_dechunk(b, (uint32_t)strlen(bad)), -EIO, "chunk longer than the data");
    const char *big = "123456789\r\nx\r\n";
    memcpy(b, big, strlen(big));
    TEST_ASSERT_EQ(http_dechunk(b, (uint32_t)strlen(big)), -EIO, "size over 8 hex digits");
    const char *nolast = "3\r\nabc\r\n";
    memcpy(b, nolast, strlen(nolast));
    TEST_ASSERT_EQ(http_dechunk(b, (uint32_t)strlen(nolast)), -EIO, "missing last chunk");
}

static void test_http_location(void)
{
    char o[128];
    TEST_ASSERT(http_resolve_location("http://a.org/x/y?q", "/z", o, sizeof o) == 0 &&
                !strcmp(o, "http://a.org/z"), "absolute path");
    TEST_ASSERT(http_resolve_location("http://a.org/x/y?q", "w", o, sizeof o) == 0 &&
                !strcmp(o, "http://a.org/x/w"), "relative path");
    TEST_ASSERT(http_resolve_location("http://a.org:8080", "w", o, sizeof o) == 0 &&
                !strcmp(o, "http://a.org:8080/w"), "relative to an empty path");
    TEST_ASSERT(http_resolve_location("http://a.org/x", "https://b.org/", o, sizeof o) == 0 &&
                !strcmp(o, "https://b.org/"), "full URL");
    TEST_ASSERT(http_resolve_location("http://a.org/x", "//c.org/p", o, sizeof o) == 0 &&
                !strcmp(o, "http://c.org/p"), "scheme-relative");
    TEST_ASSERT_EQ(http_resolve_location("http://a.org/x", "/very/long/path", o, 16), -EINVAL, "too long");
}

static void test_http_url_clean(void)
{
    char o[96];
    TEST_ASSERT(http_url_clean("https://m.x.com/I/a._RC|b.js,c+d.js_.js?q=a b#frag", o, sizeof o) == 0 &&
                !strcmp(o, "https://m.x.com/I/a._RC%7Cb.js,c+d.js_.js?q=a%20b"), "| and space escaped, no fragment");
    TEST_ASSERT(http_url_clean("http://a.org/\xc3\xa9", o, sizeof o) == 0 && !strcmp(o, "http://a.org/%C3%A9"),
                "UTF-8 escaped");
    TEST_ASSERT_EQ(http_url_clean("http://a.org/||||", o, 16), -EINVAL, "too long once escaped");
}

static void test_http_cookies(void)
{
    char o[256];
    const int64_t now = 1798000000;                       /* 2026-12 */
    cookie_clear();
    TEST_ASSERT_EQ(cookie_parse_date("Wed, 21 Oct 2015 07:28:00 GMT", 29), (int64_t)1445412480, "IMF date");
    TEST_ASSERT_EQ(cookie_parse_date("Thu, 01-Jan-70 00:00:01 GMT", 27), (int64_t)1, "old two-digit year");
    TEST_ASSERT_EQ(cookie_parse_date("nonsense", 8), (int64_t)-1, "not a date");
    TEST_ASSERT(cookie_domain_match("www.youtube.com", "youtube.com") &&
                !cookie_domain_match("evilyoutube.com", "youtube.com"),
                "domain suffix on a dot only");
    TEST_ASSERT(cookie_path_match("/a/b", "/a") && cookie_path_match("/a/", "/a/") && !cookie_path_match("/ab", "/a"),
                "path prefix on a slash only");
    TEST_ASSERT_EQ(cookie_set("www.youtube.com", "/watch", 1,
                              "YSC=abc; Domain=.youtube.com; Path=/; Secure; HttpOnly", 0, now), 0,
                   "domain cookie stored");
    TEST_ASSERT_EQ(cookie_set("www.youtube.com", "/x/y", 1, "PREF=f6=40", 0, now), 0, "host cookie, default path");
    cookie_get("m.youtube.com", "/", 1, 0, o, sizeof o, now);
    TEST_ASSERT(!strcmp(o, "YSC=abc"), "sent to a subdomain, host cookie not");
    cookie_get("www.youtube.com", "/x/z", 1, 0, o, sizeof o, now);
    TEST_ASSERT(!strcmp(o, "YSC=abc; PREF=f6=40"), "both on the host and path");
    cookie_get("www.youtube.com", "/x/z", 0, 0, o, sizeof o, now);
    TEST_ASSERT(!strcmp(o, "PREF=f6=40"), "Secure kept off http");
    cookie_get("www.youtube.com", "/x/z", 1, 1, o, sizeof o, now);
    TEST_ASSERT(!strcmp(o, "PREF=f6=40"), "HttpOnly hidden from scripts");
    TEST_ASSERT_EQ(cookie_set("www.youtube.com", "/", 1, "YSC=js", 1, now), 0, "a script sets its own host cookie");
    TEST_ASSERT_EQ(cookie_set("www.youtube.com", "/", 1, "YSC=js; Domain=youtube.com", 1, now), -1,
                   "a script cannot replace an HttpOnly cookie");
    TEST_ASSERT_EQ(cookie_set("a.example.com", "/", 1, "x=1; Domain=other.org", 0, now), -1, "foreign domain refused");
    TEST_ASSERT_EQ(cookie_set("a.example.com", "/", 1, "x=1; Domain=com", 0, now), -1, "a top-level domain refused");
    TEST_ASSERT_EQ(cookie_set("www.youtube.com", "/x/y", 1, "PREF=; Max-Age=0", 0, now), 0, "Max-Age=0 deletes");
    TEST_ASSERT_EQ(cookie_set("t.org", "/", 1, "old=1; Expires=Wed, 21 Oct 2015 07:28:00 GMT", 0, now), 0,
                   "expired date");
    cookie_get("t.org", "/", 1, 0, o, sizeof o, now);
    TEST_ASSERT(!o[0], "an expired cookie is not sent");
    cookie_get("www.youtube.com", "/x/z", 1, 0, o, sizeof o, now);
    TEST_ASSERT(!strcmp(o, "YSC=abc; YSC=js"), "deleted one gone, the others kept");
    cookie_clear();
}

void test_register_dns_http(void)
{
    test_suite_register_cat("DNS query encoding", test_dns_query, TEST_CAT_IPC);
    test_suite_register_cat("DNS answer parsing", test_dns_answer, TEST_CAT_IPC);
    test_suite_register_cat("DNS IPv4 literals", test_dns_ipv4_literal, TEST_CAT_IPC);
    test_suite_register_cat("HTTP response head", test_http_head, TEST_CAT_IPC);
    test_suite_register_cat("HTTP chunked body", test_http_chunked, TEST_CAT_IPC);
    test_suite_register_cat("HTTP redirect target", test_http_location, TEST_CAT_IPC);
    test_suite_register_cat("HTTP cookies", test_http_cookies, TEST_CAT_IPC);
    test_suite_register_cat("HTTP address escaping", test_http_url_clean, TEST_CAT_IPC);
}
