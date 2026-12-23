/* ============================================================================
 * ktest.c -- the kernel test suite's assertions (kernel/test/test.h), for a
 * test program built on libfarfa: each suite runs as it is registered, each
 * result goes to the kernel log, and the program's exit code is the number
 * of failures (the user test launcher's contract, user/include/test.h).
 * ============================================================================ */

#include "kernel/types.h"
#include "kernel/test/test.h"
#include "kernel/klog.h"

static int s_pass, s_fail, s_skip;
static const char *s_suite = "";

int farfa_test_failures(void) { return s_fail; }

void test_suite_register_cat(const char *name, test_fn_t fn, test_category_t cat)
{
    int before = s_fail;
    (void)cat;
    s_suite = name;
    klog(LOG_INFO, "test", "[UTEST-BEGIN] %s", name);
    fn();
    klog(LOG_INFO, "test", "[UTEST-END] %s: %s", name, s_fail == before ? "all pass" : "some FAIL");
}

void _test_assert(int condition, const char *msg, const char *file, int line)
{
    if (condition) { s_pass++; return; }
    s_fail++;
    klog(LOG_WARN, "test", "[FAIL] %s: %s (%s:%d)", s_suite, msg, file, line);
}

void _test_assert_eq(uint64_t a, uint64_t b, const char *msg, const char *file, int line)
{
    if (a == b) { s_pass++; return; }
    s_fail++;
    klog(LOG_WARN, "test", "[FAIL] %s: %s: %u != %u (%s:%d)", s_suite, msg, a, b, file, line);
}

void _test_assert_neq(uint64_t a, uint64_t b, const char *msg, const char *file, int line)
{
    if (a != b) { s_pass++; return; }
    s_fail++;
    klog(LOG_WARN, "test", "[FAIL] %s: %s: both %u (%s:%d)", s_suite, msg, a, file, line);
}

void _test_skip(const char *msg, const char *file, int line)
{
    (void)file; (void)line;
    s_skip++;
    klog(LOG_INFO, "test", "[SKIP] %s: %s", s_suite, msg);
}

void farfa_test_summary(void)
{
    klog(LOG_INFO, "test", "test_apps: %d passed, %d failed, %d skipped", s_pass, s_fail, s_skip);
}
