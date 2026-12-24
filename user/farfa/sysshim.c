/* ============================================================================
 * sysshim.c -- libfarfa: the machine as the applications see it (the
 * network, the clock, the keyboard, the processor, the desktop's wallpaper,
 * USB sticks, the installer). Read through the applications' service, with a
 * snapshot of what changes slowly (FOP_SYSINFO) kept a fifth of a second.
 * ============================================================================ */

#include "kernel/types.h"
#include "kernel/input.h"
#include "kernel/cpuid.h"
#include "kernel/net/net.h"
#include "kernel/net/nic.h"
#include "kernel/mm/heap.h"
#include "kernel/time.h"
#include "kernel/timer.h"
#include "desktop/desktop.h"
#include "desktop/installer.h"
#include "desktop/farfa_abi.h"
#include "libc/string.h"
#include "include/farfa_sys.h"
#include "include/farfa.h"

struct net_config net_cfg;
static struct farfa_sysinfo s_si;
static struct nic s_nics[FARFA_NICS];
static uint64_t s_si_ns;

static void si_refresh(void)
{
    uint64_t now = uptime_ns();
    if (s_si_ns && now - s_si_ns < 200000000ull) return;
    if (FCALL1(FOP_SYSINFO, &s_si) != 0) return;
    s_si_ns = now ? now : 1;
    net_cfg.ip = s_si.ip; net_cfg.subnet = s_si.subnet;
    net_cfg.gateway = s_si.gateway; net_cfg.dns = s_si.dns;
    memcpy(net_cfg.mac, s_si.mac, sizeof s_si.mac);
    net_cfg.configured = s_si.configured;
    for (int i = 0; i < FARFA_NICS; i++) {
        struct nic *n = &s_nics[i];
        n->kind = s_si.nics[i].kind; n->state = s_si.nics[i].state; n->link = s_si.nics[i].link;
        memcpy(n->mac, s_si.nics[i].mac, 6);
        n->mbps = s_si.nics[i].mbps;
        memcpy(n->name, s_si.nics[i].name, sizeof n->name);
    }
}

int nic_count(void)                 { si_refresh(); return s_si.nic_count < FARFA_NICS ? s_si.nic_count : FARFA_NICS; }
const struct nic *nic_get(int i)    { si_refresh(); return i >= 0 && i < nic_count() ? &s_nics[i] : NULL; }
const struct nic *nic_active(void)  { si_refresh(); return s_si.nic_active >= 0 ? &s_nics[s_si.nic_active] : NULL; }
uint32_t nic_generation(void)       { si_refresh(); return s_si.nic_generation; }
int ntp_client_state(void)          { si_refresh(); return s_si.ntp_state; }
int64_t ntp_client_last_sync(void)  { si_refresh(); return s_si.ntp_last_sync; }
int32_t timezone_total_bias(void)   { si_refresh(); return s_si.tz_bias; }
int keyboard_get_layout(void)       { si_refresh(); return s_si.keyboard; }
uint32_t smp_cpu_count(void)        { si_refresh(); return s_si.cpus; }
uint64_t pmm_get_total_frames(void) { si_refresh(); return s_si.total_frames; }
uint64_t pmm_get_used_frames(void)  { si_refresh(); return s_si.used_frames; }

int farfa_sys_set(int what, int64_t value)
{
    int r = (int)FCALL2(FOP_SYS_SET, what, value);
    s_si_ns = 0;                                    /* read it again */
    return r;
}

void keyboard_set_layout(int layout)       { (void)farfa_sys_set(SYSSET_KEYBOARD, layout); }
void time_set_timezone(int16_t offset_min) { (void)farfa_sys_set(SYSSET_TIMEZONE, offset_min); }
void ntp_client_kick(void)                 { (void)farfa_sys_set(SYSSET_NTP_KICK, 0); }
void ntp_client_start(void)                { (void)farfa_sys_set(SYSSET_NTP_START, 0); }

int farfa_net_test(const char *host, uint16_t port, uint32_t timeout_ms)
{
    return (int)FCALL3(FOP_NET_TEST, host, port, timeout_ms);
}

int farfa_display_modes(struct farfa_mode *out, int max)
{
    return (int)FCALL2(FOP_DISPLAY_MODES, out, max);
}

int farfa_boot_resolution(uint32_t w, uint32_t h)
{
    return (int)FCALL2(FOP_BOOT_RES, w, h);
}

int farfa_password(const char *old_pw, const char *new_pw)
{
    return (int)FCALL2(FOP_PASSWORD, old_pw, new_pw);
}

int farfa_audio_open(uint32_t rate, uint32_t channels) { return (int)FCALL2(FOP_AUDIO_OPEN, rate, channels); }
int farfa_audio_write(int s, const int16_t *pcm, uint32_t frames)
{
    return (int)FCALL3(FOP_AUDIO_WRITE, s, pcm, frames);
}
int farfa_audio_queued(int s) { return (int)FCALL1(FOP_AUDIO_QUEUED, s); }
int farfa_audio_flush(int s) { return (int)FCALL1(FOP_AUDIO_FLUSH, s); }
int farfa_audio_close(int s) { return (int)FCALL1(FOP_AUDIO_CLOSE, s); }
int farfa_audio_info(struct farfa_audio *out) { return (int)FCALL1(FOP_AUDIO_INFO, out); }

static struct cpu_features s_cpu;
static int s_cpu_ok;
const struct cpu_features *cpuid_get(void)
{
    if (!s_cpu_ok) s_cpu_ok = FCALL2(FOP_CPUID, &s_cpu, sizeof s_cpu) == 0;
    return &s_cpu;
}

uint16_t input_get_modifiers(void) { return (uint16_t)FCALL0(FOP_INPUT_MODS); }

void desktop_get_wallpaper(char *path, uint32_t cap, char *mode, uint32_t mcap)
{
    if (cap) path[0] = 0;
    if (mcap) mode[0] = 0;
    (void)FCALL4(FOP_WALLPAPER_GET, path, cap, mode, mcap);
}
int desktop_set_wallpaper(const char *path, const char *mode) { return (int)FCALL2(FOP_WALLPAPER_SET, path, mode); }
int desktop_wallpaper_busy(void)                             { return (int)FCALL0(FOP_WALLPAPER_BUSY); }

int  usb_can_eject(char letter)  { return (int)FCALL1(FOP_USB_CAN_EJECT, (unsigned char)letter); }
void usb_eject(char letter)      { (void)FCALL1(FOP_USB_EJECT, (unsigned char)letter); }
int  usb_eject_result(void)      { return (int)FCALL0(FOP_USB_EJECT_RESULT); }

void acpi_reboot(void)           { (void)FCALL1(FOP_POWER, 0); }
int  partition_live_root(void)   { return (int)FCALL0(FOP_LIVE_ROOT); }

int inst_available(void)         { return (int)FCALL0(FOP_INST_AVAILABLE); }
uint64_t inst_needed(void)       { uint64_t n = 0; (void)FCALL1(FOP_INST_NEEDED, &n); return n; }
int inst_list_disks(struct inst_disk *out, int max) { return (int)FCALL2(FOP_INST_LIST, out, max); }
int inst_start(const char *disk, char *err, uint32_t errcap)
{
    if (errcap) err[0] = 0;
    return (int)FCALL3(FOP_INST_START, disk, err, errcap);
}
int inst_status(uint64_t *done, uint64_t *total, char *err, uint32_t errcap)
{
    struct farfa_inst_status st;
    memset(&st, 0, sizeof st);
    int r = (int)FCALL1(FOP_INST_STATUS, &st);
    if (done) *done = st.done;
    if (total) *total = st.total;
    if (errcap) strlcpy(err, st.err, errcap);
    return r;
}

/* The applications' memory is their own: the kernel heap's figure means
 * nothing here. Lua asks it to size its limit: plenty. */
__attribute__((weak)) uint64_t heap_get_free(void) { return 256ull << 20; }

__attribute__((noreturn)) void boot_halt(const char *reason)
{
    (void)FCALL3(FOP_LOG, 3, "app", reason ? reason : "halt");
    fs_exit(134);
}
