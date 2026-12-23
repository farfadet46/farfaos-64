/* nt_farfa.c -- SSDT_NtFarfaUser, the FarfaOS applications' service: an
 * operation number and five arguments, run by src/desktop/remote_app.c (see
 * include/desktop/farfa_abi.h). */

#include "kernel/nt/ssdt.h"
#include "kernel/nt/service_numbers.h"
#include "desktop/remote_app.h"

static NTSTATUS NtFarfaUser_handler(SSDT_W op, SSDT_W a1, SSDT_W a2, SSDT_W a3, SSDT_W a4, SSDT_W a5)
{
    return (NTSTATUS)remote_app_dispatch(op, a1, a2, a3, a4, a5);
}

void nt_farfa_register_ssdt(void)
{
    ssdt_register(SSDT_ENTRY(SSDT_NtFarfaUser, NtFarfaUser_handler));
}
