/* test_apps_lua.exe -- the Lua applications' tests (manifests, packages,
 * the syntax check, programs), as a program. Exit code: the failures. */
#include "kernel/types.h"
#include "farfa.h"

void test_register_lua(void);
int  farfa_test_failures(void);
void farfa_test_summary(void);

const int farfa_wants_ui = 0;

/* The programs' Lua gets the kernel's old limit here (2 to 4 MB, not 64):
 * the out-of-memory test is the same, and quick. */
uint64_t heap_get_free(void) { return 8ull << 20; }

int farfa_app_main(int argc, char **argv)
{
    (void)argc; (void)argv;
    test_register_lua();
    farfa_test_summary();
    return farfa_test_failures();
}
