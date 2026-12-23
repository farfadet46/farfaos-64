/* test_apps.exe -- the Navigateur's own tests (HTML, CSS, the DOM and its
 * JavaScript), run as a program on libfarfa like the application itself.
 * Exit code: the number of failed assertions. */
#include "kernel/types.h"
#include "farfa.h"

void test_register_html(void);
void test_register_js(void);
int  farfa_test_failures(void);
void farfa_test_summary(void);

const int farfa_wants_ui = 0;

int farfa_app_main(int argc, char **argv)
{
    (void)argc; (void)argv;
    test_register_html();
    test_register_js();
    farfa_test_summary();
    return farfa_test_failures();          /* 0: no window, so the program ends with 0 */
}
