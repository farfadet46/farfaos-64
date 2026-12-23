/* ============================================================================
 * remote_app_more.c -- the applications' service, continued: what only some
 * applications use (the settings store; and, further down, Paramètres, the
 * network, Lua and the installer). See include/desktop/farfa_abi.h.
 * ============================================================================ */

#include "desktop/remote_app.h"
#include "desktop/farfa_abi.h"
#include "desktop/farfa_settings.h"
#include "kernel/cpu_security.h"
#include "kernel/mm/user_range.h"
#include "kernel/mm/vmm.h"
#include "desktop/desktop.h"
#include "desktop/installer.h"
#include "kernel/input.h"
#include "kernel/drivers/usb_core.h"
#include "kernel/acpi.h"
#include "kernel/fs/partition.h"
#include "kernel/net/net.h"
#include "kernel/net/nic.h"
#include "kernel/net/dns.h"
#include "kernel/net/tcp.h"
#include "kernel/net/ntp_client.h"
#include "kernel/net/http.h"
#include "kernel/sched/task.h"
#include "kernel/sched/spinlock.h"
#include "kernel/drivers/keyboard.h"
#include "kernel/time.h"
#include "kernel/time/timezone.h"
#include "kernel/cpuid.h"
#include "kernel/smp.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/heap.h"
#include "libc/string.h"

static int ok_range(uint64_t p, uint64_t n) { return p && p < MM_USER_END && n <= MM_USER_END - p; }

static int get_str(char *dst, uint64_t src, uint32_t cap)
{
    uint32_t i = 0;
    if (!src || !cap) return -1;
    while (i < cap) {
        uint64_t a = src + i;
        uint32_t chunk = (uint32_t)(VMM_PAGE_SIZE - (a & (VMM_PAGE_SIZE - 1)));
        if (chunk > cap - i) chunk = cap - i;
        if (!ok_range(a, chunk) || copy_from_user(dst + i, (const void *)a, chunk) != 0) return -1;
        for (uint32_t k = 0; k < chunk; k++)
            if (!dst[i + k]) return 0;
        i += chunk;
    }
    dst[cap - 1] = 0;
    return -1;
}

static int put(uint64_t dst, const void *src, uint32_t n)
{
    if (!ok_range(dst, n)) return -1;
    return copy_to_user((void *)dst, src, n) == 0 ? 0 : -1;
}

/* ---- the web client's requests ---- */

#define HTTP_SLOTS 8
static struct http_slot {
    int      used;
    uint32_t pid;
    uint64_t born;
    int      running, done;
    volatile uint32_t progress;
    volatile int64_t  total;
    volatile int      cancel;
    struct http_response r;
} s_http[HTTP_SLOTS];
static DEFINE_SPINLOCK(s_http_lock);

static int slot_owner_alive(const struct http_slot *h)
{
    struct task *t = task_get_by_pid(h->pid);
    return t && t->state != TASK_DEAD && t->create_time_ns == h->born;
}

static struct http_slot *http_of(uint64_t id)
{
    struct task *t = task_current();
    if (id >= HTTP_SLOTS || !t) return NULL;
    struct http_slot *h = &s_http[id];
    return h->used && h->pid == t->pid && h->born == t->create_time_ns ? h : NULL;
}

static int64_t http_begin(void)
{
    struct task *t = task_current();
    uint64_t irq;
    int id = -1;
    spin_lock_irqsave(&s_http_lock, &irq);
    for (int i = 0; i < HTTP_SLOTS; i++) {
        struct http_slot *h = &s_http[i];
        if (h->used && !h->running && !slot_owner_alive(h)) {     /* its program is gone */
            http_response_free(&h->r);
            h->used = 0;
        }
        if (!h->used && id < 0) {
            memset(h, 0, sizeof *h);
            h->used = 1;
            h->pid = t->pid;
            h->born = t->create_time_ns;
            h->total = -1;
            id = i;
        }
    }
    spin_unlock_irqrestore(&s_http_lock, irq);
    return id;
}

static int64_t http_run(struct http_slot *h, uint64_t ureq)
{
    struct farfa_http q;
    char *url = NULL, *method = NULL, *ctype = NULL, *body = NULL;
    struct http_opts o;
    int64_t r = -1;

    if (h->running || h->done) return -1;
    if (!ok_range(ureq, sizeof q) || copy_from_user(&q, (const void *)ureq, sizeof q) != 0) return -1;
    url = kmalloc(2048);
    method = kmalloc(16);
    ctype = kmalloc(128);
    if (!url || !method || !ctype) goto out;
    if (get_str(url, (uint64_t)(uintptr_t)q.url, 2048) != 0) goto out;
    if (q.method && get_str(method, (uint64_t)(uintptr_t)q.method, 16) != 0) goto out;
    if (q.content_type && get_str(ctype, (uint64_t)(uintptr_t)q.content_type, 128) != 0) goto out;
    if (q.body_len) {
        if (q.body_len > (1u << 20) || !ok_range((uint64_t)(uintptr_t)q.body, q.body_len)) goto out;
        body = kmalloc(q.body_len);
        if (!body || copy_from_user(body, q.body, q.body_len) != 0) goto out;
    }
    memset(&o, 0, sizeof o);
    o.method = q.method ? method : NULL;
    o.body = body;
    o.body_len = q.body_len;
    o.content_type = q.content_type ? ctype : NULL;
    o.progress = &h->progress;
    o.total = &h->total;
    o.cancel = &h->cancel;
    h->running = 1;
    r = http_request(url, &o, &h->r, q.max_body ? q.max_body : (1u << 20), q.timeout_ms ? q.timeout_ms : 15000,
                     q.flags);
    h->running = 0;
    h->done = 1;
out:
    kfree(url); kfree(method); kfree(ctype); kfree(body);
    return r;
}

static int64_t http_take(struct http_slot *h, uint64_t buf, uint32_t cap, uint64_t umeta)
{
    struct farfa_http_meta *m = kmalloc_zeroed(sizeof *m);
    uint32_t n;
    int64_t r = 0;
    if (!m) return -1;
    m->status = h->r.status;
    m->body_len = h->r.body_len;
    m->tls = h->r.tls;
    m->cert = h->r.cert;
    strlcpy(m->content_type, h->r.content_type, sizeof m->content_type);
    strlcpy(m->final_url, h->r.final_url, sizeof m->final_url);
    n = h->r.body_len < cap ? h->r.body_len : cap;
    for (uint32_t o = 0; o < n && r == 0; ) {
        uint32_t k = n - o > 65536 ? 65536 : n - o;
        if (put(buf + o, h->r.body + o, k) != 0) r = -1;
        o += k;
    }
    if (r == 0 && put(umeta, m, sizeof *m) != 0) r = -1;
    kfree(m);
    http_response_free(&h->r);
    h->used = 0;
    return r;
}

/* ---- what the compositor does for a program (see remote_app_call) ---- */

struct wp_call { char wp[260]; char mode[32]; int has_mode; };
static int64_t do_wallpaper(void *a)
{
    struct wp_call *c = a;
    return desktop_set_wallpaper(c->wp, c->has_mode ? c->mode : NULL);
}
static int64_t do_eject(void *a) { usb_eject(*(char *)a); return 0; }
struct inst_call { char disk[32]; char err[160]; };
static int64_t do_inst(void *a)
{
    struct inst_call *c = a;
    c->err[0] = 0;
    return inst_start(c->disk, c->err, sizeof c->err);
}
struct set_call { uint32_t what; int64_t value; };
static int64_t do_sysset(void *a)
{
    struct set_call *c = a;
    switch (c->what) {
    case SYSSET_TIMEZONE: time_set_timezone((int16_t)c->value); return 0;
    case SYSSET_KEYBOARD: keyboard_set_layout((int)c->value); return 0;
    case SYSSET_TIME_DELTA: {
        time_t now = time_now(), d = (time_t)c->value;
        if (now > 0 && now + d >= 0) time_set(now + d);
        return 0;
    }
    case SYSSET_NTP_KICK: ntp_client_kick(); return 0;
    case SYSSET_NTP_START: ntp_client_start(); return 0;
    default: return -1;
    }
}
static int64_t do_reboot(void *a) { (void)a; acpi_reboot(); return -1; }

int remote_app_more(struct ra_proc *p, uint32_t op, uint64_t a1, uint64_t a2,
                    uint64_t a3, uint64_t a4, uint64_t a5)
{
    char name[64], val[160];
    (void)p; (void)a4; (void)a5;

    switch (op) {
    case FOP_SET_GET_DWORD: {
        uint32_t v;
        if (get_str(name, a1, sizeof name) != 0) return -1;
        v = farfa_get_dword(name, (uint32_t)a2);
        return put(a3, &v, sizeof v);
    }
    case FOP_SET_SET_DWORD:
        if (!farfa_app_trusted() || get_str(name, a1, sizeof name) != 0) return -1;
        farfa_set_dword(name, (uint32_t)a2);
        return 0;
    case FOP_SET_GET_STR: {
        uint32_t cap = (uint32_t)a3 < sizeof val ? (uint32_t)a3 : sizeof val;
        int found;
        if (!cap || get_str(name, a1, sizeof name) != 0) return -1;
        found = farfa_get_str(name, val, cap);
        if (!found) val[0] = 0;
        if (put(a2, val, (uint32_t)strlen(val) + 1) != 0) return -1;
        return found;
    }
    case FOP_SET_SET_STR:
        if (!farfa_app_trusted() || get_str(name, a1, sizeof name) != 0 ||
            get_str(val, a2, sizeof val) != 0) return -1;
        farfa_set_str(name, val);
        return 0;

    case FOP_INPUT_MODS:
        return input_get_modifiers();
    case FOP_WALLPAPER_GET: {
        char wp[260], mode[32];
        uint32_t c1 = (uint32_t)a2 < sizeof wp ? (uint32_t)a2 : sizeof wp;
        uint32_t c2 = (uint32_t)a4 < sizeof mode ? (uint32_t)a4 : sizeof mode;
        if (!c1 || !c2) return -1;
        desktop_get_wallpaper(wp, c1, mode, c2);
        wp[c1 - 1] = 0; mode[c2 - 1] = 0;
        if (put(a1, wp, (uint32_t)strlen(wp) + 1) != 0 || put(a3, mode, (uint32_t)strlen(mode) + 1) != 0)
            return -1;
        return 0;
    }
    case FOP_WALLPAPER_SET: {
        struct wp_call c;
        memset(&c, 0, sizeof c);
        if (!farfa_app_trusted() || get_str(c.wp, a1, sizeof c.wp) != 0) return -1;
        if (a2 && get_str(c.mode, a2, sizeof c.mode) != 0) return -1;
        c.has_mode = a2 != 0;
        return (int)remote_app_call(do_wallpaper, &c, sizeof c);
    }
    case FOP_WALLPAPER_BUSY:
        return desktop_wallpaper_busy();
    case FOP_USB_CAN_EJECT:
        return usb_can_eject((char)a1);
    case FOP_USB_EJECT: {
        char letter = (char)a1;
        if (!farfa_app_trusted()) return -1;
        return (int)remote_app_call(do_eject, &letter, sizeof letter);
    }
    case FOP_USB_EJECT_RESULT:
        return usb_eject_result();
    case FOP_POWER:
        if (!farfa_app_trusted() || a1 != 0) return -1;
        return (int)remote_app_call(do_reboot, NULL, 0);
    case FOP_LIVE_ROOT:
        return partition_live_root();
    case FOP_INST_AVAILABLE:
        return inst_available();
    case FOP_INST_NEEDED: {
        uint64_t n = inst_needed();
        return put(a1, &n, sizeof n);
    }
    case FOP_INST_LIST: {
        struct inst_disk d[8];
        int max = (int)a2 < 8 ? (int)a2 : 8;
        int n = max > 0 ? inst_list_disks(d, max) : 0;
        if (n < 0) return n;
        if (n && put(a1, d, (uint32_t)n * sizeof d[0]) != 0) return -1;
        return n;
    }
    case FOP_INST_START: {
        struct inst_call c;
        uint32_t cap = (uint32_t)a3 < sizeof c.err ? (uint32_t)a3 : sizeof c.err;
        int r;
        memset(&c, 0, sizeof c);
        if (!farfa_app_trusted() || !cap || get_str(c.disk, a1, sizeof c.disk) != 0) return -1;
        r = (int)remote_app_call(do_inst, &c, sizeof c);
        c.err[cap - 1] = 0;
        (void)put(a2, c.err, (uint32_t)strlen(c.err) + 1);
        return r;
    }
    case FOP_INST_STATUS: {
        struct farfa_inst_status st;
        int r;
        memset(&st, 0, sizeof st);
        r = inst_status(&st.done, &st.total, st.err, sizeof st.err);
        if (put(a1, &st, sizeof st) != 0) return -1;
        return r;
    }
    case FOP_SYSINFO: {
        struct farfa_sysinfo *si = kmalloc_zeroed(sizeof *si);
        const struct nic *act = nic_active();
        int r;
        if (!si) return -1;
        si->ip = net_cfg.ip; si->subnet = net_cfg.subnet;
        si->gateway = net_cfg.gateway; si->dns = net_cfg.dns;
        memcpy(si->mac, net_cfg.mac, sizeof si->mac);
        si->configured = net_cfg.configured;
        si->nic_count = nic_count();
        si->nic_active = -1;
        si->nic_generation = nic_generation();
        for (int i = 0; i < si->nic_count && i < FARFA_NICS; i++) {
            const struct nic *n = nic_get(i);
            if (!n) continue;
            if (n == act) si->nic_active = i;
            si->nics[i].kind = n->kind; si->nics[i].state = n->state; si->nics[i].link = n->link;
            memcpy(si->nics[i].mac, n->mac, 6);
            si->nics[i].mbps = n->mbps;
            strlcpy(si->nics[i].name, n->name, sizeof si->nics[i].name);
        }
        si->ntp_state = ntp_client_state();
        si->ntp_last_sync = ntp_client_last_sync();
        si->tz_bias = timezone_total_bias();
        si->keyboard = keyboard_get_layout();
        si->cpus = smp_cpu_count();
        si->total_frames = pmm_get_total_frames();
        si->used_frames = pmm_get_used_frames();
        r = put(a1, si, sizeof *si);
        kfree(si);
        return r;
    }
    case FOP_CPUID: {
        const struct cpu_features *cf = cpuid_get();
        if (!cf || a2 != sizeof *cf) return -1;
        return put(a1, cf, sizeof *cf);
    }
    case FOP_SYS_SET: {
        struct set_call c = { .what = (uint32_t)a1, .value = (int64_t)a2 };
        if (!farfa_app_trusted()) return -1;
        return (int)remote_app_call(do_sysset, &c, sizeof c);
    }
    case FOP_HTTP_BEGIN:
        return (int)http_begin();
    case FOP_HTTP_RUN: {
        struct http_slot *h = http_of(a1);
        return h ? (int)http_run(h, a2) : -1;
    }
    case FOP_HTTP_PROGRESS: {
        struct http_slot *h = http_of(a1);
        uint32_t got;
        int64_t tot;
        if (!h) return -1;
        got = h->progress;
        tot = h->total;
        if (put(a2, &got, sizeof got) != 0 || put(a3, &tot, sizeof tot) != 0) return -1;
        return h->done;
    }
    case FOP_HTTP_CANCEL: {
        struct http_slot *h = http_of(a1);
        if (!h) return -1;
        h->cancel = 1;
        return 0;
    }
    case FOP_HTTP_TAKE: {
        struct http_slot *h = http_of(a1);
        if (!h || h->running) return -1;
        if (!a2 && !a4) return h->done ? (int)(h->r.body_len & 0x7FFFFFFF) : -1;   /* the size, first */
        return (int)http_take(h, a2, (uint32_t)a3, a4);
    }
    case FOP_HTTP_RESOLVE: {
        char *base = kmalloc(1024), *loc = kmalloc(1024), *out = kmalloc(1024);
        uint32_t cap = (uint32_t)a4 < 1024 ? (uint32_t)a4 : 1024;
        int r = -1;
        if (base && loc && out && cap && get_str(base, a1, 1024) == 0 && get_str(loc, a2, 1024) == 0) {
            r = http_resolve_location(base, loc, out, cap);
            if (r == 0 && put(a3, out, (uint32_t)strlen(out) + 1) != 0) r = -1;
        }
        kfree(base); kfree(loc); kfree(out);
        return r;
    }
    case FOP_NET_TEST: {
        char host[128];
        uint32_t ip = 0;
        if (get_str(host, a1, sizeof host) != 0) return -1;
        if (dns_resolve(host, &ip, (uint32_t)a3) != 0) return -1;
        int h = tcp_connect(ip, (uint16_t)a2, (uint32_t)a3);
        if (h < 0) return -2;
        tcp_close(h);
        return 0;
    }
    default:
        return -1;
    }
}
