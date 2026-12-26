/* ============================================================================
 * remote_app_more.c -- the applications' service, continued: what only some
 * applications use (the settings store; and, further down, Paramètres, the
 * network, Lua and the installer). See include/desktop/farfa_abi.h.
 * ============================================================================ */

#include "desktop/remote_app.h"
#include "desktop/farfa_abi.h"
#include "desktop/farfa_settings.h"
#include "kernel/linux/linux.h"
#include "kernel/cpu_security.h"
#include "kernel/mm/user_range.h"
#include "kernel/mm/vmm.h"
#include "desktop/desktop.h"
#include "desktop/installer.h"
#include "desktop/lock_screen.h"
#include "kernel/audio.h"
#include "kernel/drivers/hda.h"
#include "desktop/appwin.h"
#include "desktop/wm.h"
#include "kernel/boot_info.h"
#include "kernel/fs/vfs.h"
#include "kernel/klog.h"
#include "kernel/drivers/framebuffer.h"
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
#include "kernel/sched/event.h"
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

/* ---- work that needs a deep stack ----
 * A program's threads have 8 KiB of kernel stack: enough for the service's
 * own work, not for a name lookup, a TCP connection or a TLS handshake. Those
 * run on a kernel thread with a large stack (made by the compositor: a
 * program may not create kernel threads), the program's thread waiting.
 * fn owns arg (and frees it): if the program is ended meanwhile, the work
 * finishes on its own. */
struct deep_job {
    int64_t (*fn)(void *arg);
    void    *arg;
    int64_t  result;
    event_t  done;
    volatile int finished, refs;
};

static void deep_main(void *a)
{
    struct deep_job *j = a;
    j->result = j->fn(j->arg);
    __atomic_store_n(&j->finished, 1, __ATOMIC_RELEASE);
    event_set(&j->done);
    if (__atomic_sub_fetch(&j->refs, 1, __ATOMIC_ACQ_REL) == 0) kfree(j);
}

static int64_t deep_spawn(void *payload)
{
    struct deep_job *j = *(struct deep_job **)payload;
    return kthread_create_detached(deep_main, j, 256u << 10) < 0 ? -1 : 0;
}

static int64_t run_deep(int64_t (*fn)(void *arg), void *arg)
{
    struct deep_job *j = kmalloc_zeroed(sizeof *j);
    if (!j) { kfree(arg); return -1; }
    j->fn = fn;
    j->arg = arg;
    j->refs = 2;
    event_init(&j->done, "farfa-deep", EVENT_AUTO_RESET, 0);
    if (remote_app_call(deep_spawn, &j, sizeof j) != 0) { kfree(arg); kfree(j); return -1; }
    while (!__atomic_load_n(&j->finished, __ATOMIC_ACQUIRE))
        (void)event_wait_timeout(&j->done, 100);
    int64_t r = j->result;
    if (__atomic_sub_fetch(&j->refs, 1, __ATOMIC_ACQ_REL) == 0) kfree(j);
    return r;
}

/* ---- a Linux program for the application ---- */

struct linux_job {
    char        path[260];
    char       *blk[2];                         /* argv, envp: copies */
    const char *v[2][FARFA_LINUX_ARGS];
    int         n[2];
    uint32_t    owner;
};

static int64_t linux_job_main(void *payload)
{
    struct linux_job *j = *(struct linux_job **)payload;
    return linux_host_start(j->path, j->n[0], j->v[0], j->n[1], j->v[1], j->owner);
}

static int64_t linux_start(uint64_t ureq)
{
    struct farfa_linux q;
    struct linux_job *j;
    int64_t r = -1;
    if (!ok_range(ureq, sizeof q) || copy_from_user(&q, (const void *)ureq, sizeof q) != 0) return -1;
    if (!(j = kmalloc_zeroed(sizeof *j))) return -1;
    j->owner = task_current()->pid;
    if (get_str(j->path, (uint64_t)(uintptr_t)q.path, sizeof j->path) != 0) goto out;
    for (int k = 0; k < 2; k++) {
        uint32_t len = k ? q.envp_len : q.argv_len;
        const char *u = k ? q.envp : q.argv;
        if (!len) continue;
        if (len > 8192 || !ok_range((uint64_t)(uintptr_t)u, len) || !(j->blk[k] = kmalloc(len)) ||
            copy_from_user(j->blk[k], u, len) != 0 || j->blk[k][len - 1])
            goto out;
        for (uint32_t i = 0; i < len; i += (uint32_t)strlen(j->blk[k] + i) + 1) {
            if (j->n[k] == FARFA_LINUX_ARGS) goto out;
            j->v[k][j->n[k]++] = j->blk[k] + i;
        }
    }
    if (j->n[0]) r = remote_app_call(linux_job_main, &j, sizeof j);
out:
    kfree(j->blk[0]);
    kfree(j->blk[1]);
    kfree(j);
    return r;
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

struct http_job {
    struct http_slot *h;
    char *url, *method, *ctype, *body;
    struct http_opts o;
    uint32_t max_body, timeout_ms, flags;
};

static int64_t http_job_main(void *a)
{
    struct http_job *j = a;
    int64_t r = http_request(j->url, &j->o, &j->h->r, j->max_body, j->timeout_ms, j->flags);
    j->h->running = 0;
    j->h->done = 1;
    kfree(j->url); kfree(j->method); kfree(j->ctype); kfree(j->body);
    kfree(j);
    return r;
}

static int64_t http_run(struct http_slot *h, uint64_t ureq)
{
    struct farfa_http q;
    char *url = NULL, *method = NULL, *ctype = NULL, *body = NULL;
    struct http_opts o;
    struct http_job *j = NULL;
    int64_t r = -1;

    if (h->running || h->done) return -1;
    if (!ok_range(ureq, sizeof q) || copy_from_user(&q, (const void *)ureq, sizeof q) != 0) return -1;
    url = kmalloc(4096);                         /* as HTTP_URL_MAX in http.c */
    method = kmalloc(16);
    ctype = kmalloc(128);
    if (!url || !method || !ctype) goto out;
    if (get_str(url, (uint64_t)(uintptr_t)q.url, 4096) != 0) goto out;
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
    j = kmalloc_zeroed(sizeof *j);
    if (!j) goto out;
    j->h = h;
    j->url = url; j->method = method; j->ctype = ctype; j->body = body;
    j->o = o;
    j->o.method = q.method ? method : NULL;
    j->o.content_type = q.content_type ? ctype : NULL;
    j->max_body = q.max_body ? q.max_body : (1u << 20);
    j->timeout_ms = q.timeout_ms ? q.timeout_ms : 15000;
    j->flags = q.flags;
    j->o.range_from = q.range_from;
    j->o.range_to = q.range_to;
    h->running = 1;
    r = run_deep(http_job_main, j);              /* frees j and the strings */
    if (r == -1 && h->running && !h->done) { h->running = 0; h->done = 1; }
    return r;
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
    case SYSSET_APPLY:
        farfa_prefs_apply();
        remote_app_ui_changed();                    /* every program draws again */
        for (int k = 0; k < WM_MAX_WINDOWS; k++) if (appwin_is_app(k)) appwin_invalidate(k);
        wm_mark_dirty();
        return 0;
    case SYSSET_LOCK: return lock_now();
    case SYSSET_VOLUME:
        audio_set_volume(c->value & 0xFF, (c->value & 0x100) != 0);
        farfa_set_dword("Volume", c->value & 0xFF);
        farfa_set_dword("Muted", (c->value & 0x100) ? 1 : 0);
        return 0;
    default: return -1;
    }
}

/* Paramètres > Écran et veille: Resolution=WxH (or auto) in the boot.conf of
 * the EFI partition, read by the loader at the next start. The partition has
 * no drive letter: it gets one for this, then is written back and freed. */
static int boot_conf_resolution(uint32_t w, uint32_t h)
{
    char path[40], line[32];
    struct vfs_stat st;
    char letter = 0;
    for (char d = 'Y'; d > 'D' && !letter; d--)          /* a free letter, from the end */
        if (!vfs_get_drive_root(d)) letter = d;
    if (!letter || partition_esp_mount(letter) != 0) return -2;
    strlcpy(path, "A:\\EFI\\FarfaOS\\boot.conf", sizeof path);
    path[0] = letter;
    if (vfs_stat(path, &st) != 0 || st.type == VFS_DIRECTORY || st.size >= 64 * 1024) {
        (void)partition_esp_unmount(letter);
        return -2;
    }
    if (w) snprintf(line, sizeof line, "Resolution=%ux%u", w, h);
    else strlcpy(line, "Resolution=auto", sizeof line);
    uint32_t n = (uint32_t)st.size, cap = n + sizeof line + 4, o = 0;
    char *in = kmalloc(n + 1), *out = kmalloc(cap);
    struct vfs_node *f = in && out ? vfs_open(path, VFS_O_READ) : NULL;
    int r = -3;
    if (f) {
        int got = vfs_read(f, 0, n, (uint8_t *)in);
        vfs_close(f);
        if (got == (int)n) {
            int done = 0;
            for (uint32_t i = 0; i < n;) {
                uint32_t e = i;
                while (e < n && in[e] != '\n') e++;
                if (!done && e - i >= 11 && !memcmp(in + i, "Resolution=", 11)) {
                    uint32_t l = (uint32_t)strlen(line);
                    memcpy(out + o, line, l); o += l;
                    if (e > i && in[e - 1] == '\r') out[o++] = '\r';
                    done = 1;
                } else {
                    memcpy(out + o, in + i, e - i); o += e - i;
                }
                if (e < n) out[o++] = '\n';
                i = e + 1;
            }
            if (!done) {
                uint32_t l = (uint32_t)strlen(line);
                if (o && out[o - 1] != '\n') out[o++] = '\n';
                memcpy(out + o, line, l); o += l;
                out[o++] = '\n';
            }
            f = vfs_open(path, VFS_O_WRITE | VFS_O_TRUNC);
            if (f) {
                int wr = vfs_write(f, 0, o, (const uint8_t *)out);
                vfs_flush(f);
                vfs_close(f);
                r = wr == (int)o ? 0 : -3;
            }
        }
    }
    kfree(in);
    kfree(out);
    if (partition_esp_unmount(letter) != 0 && r == 0) r = -3;
    klog(r ? LOG_WARN : LOG_INFO, "settings", "%s: %s -> %d", path, line, r);
    return r;
}
static int64_t do_reboot(void *a) { (void)a; acpi_reboot(); return -1; }

struct net_test { char host[128]; uint16_t port; uint32_t timeout_ms; };
static int64_t net_test_main(void *a)
{
    struct net_test *t = a;
    uint32_t ip = 0;
    int64_t r = 0;
    if (dns_resolve(t->host, &ip, t->timeout_ms) != 0) r = -1;
    else {
        int h = tcp_connect(ip, t->port, t->timeout_ms);
        if (h < 0) r = -2;
        else tcp_close(h);
    }
    kfree(t);
    return r;
}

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
        found = strcmp(name, "PasswordHash") ? farfa_get_str(name, val, cap) : 0;   /* never handed out */
        if (!found) val[0] = 0;
        if (put(a2, val, (uint32_t)strlen(val) + 1) != 0) return -1;
        return found;
    }
    case FOP_SET_SET_STR:
        if (!farfa_app_trusted() || get_str(name, a1, sizeof name) != 0 ||
            get_str(val, a2, sizeof val) != 0 || !strcmp(name, "PasswordHash")) return -1;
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
        enum { RMAX = 8192 };                  /* a video's address runs past 1500 characters */
        char *base = kmalloc(RMAX), *loc = kmalloc(RMAX), *out = kmalloc(RMAX);
        uint32_t cap = (uint32_t)a4 < RMAX ? (uint32_t)a4 : RMAX;
        int r = -1;
        if (base && loc && out && cap && get_str(base, a1, RMAX) == 0 && get_str(loc, a2, RMAX) == 0) {
            r = http_resolve_location(base, loc, out, cap);
            if (r == 0 && put(a3, out, (uint32_t)strlen(out) + 1) != 0) r = -1;
        }
        kfree(base); kfree(loc); kfree(out);
        return r;
    }
    case FOP_COOKIE_GET:
    case FOP_COOKIE_SET: {                     /* document.cookie: the jar http.c uses, HttpOnly left out */
        enum { UMAX = 4096, CMAX = 8192 };
        char *url = kmalloc(UMAX), *buf = kmalloc(CMAX);
        int r = -1;
        if (url && buf && get_str(url, a1, UMAX) == 0) {
            if (op == FOP_COOKIE_SET) {
                if (get_str(buf, a2, CMAX) == 0) r = http_cookie_set(url, buf);
            } else {
                uint32_t cap = (uint32_t)a3 < CMAX ? (uint32_t)a3 : CMAX;
                int n = cap ? http_cookie_get(url, buf, cap) : -1;
                if (n >= 0 && put(a2, buf, (uint32_t)n + 1) == 0) r = n;
            }
        }
        kfree(url); kfree(buf);
        return r;
    }
    case FOP_LINUX_START:
        return farfa_app_trusted() ? (int)linux_start(a1) : -1;
    case FOP_LINUX_SEND:
    case FOP_LINUX_RECV: {
        uint32_t n = a3 > 65536 ? 65536 : (uint32_t)a3;
        uint8_t *k;
        int r;
        if (!farfa_app_trusted() || !n || !ok_range(a2, n) || !(k = kmalloc(n))) return -1;
        if (op == FOP_LINUX_SEND) {
            r = copy_from_user(k, (const void *)a2, n) != 0 ? -1 : linux_host_send((uint32_t)a1, k, n);
        } else {
            r = linux_host_recv((uint32_t)a1, k, n);
            if (r > 0 && put(a2, k, (uint32_t)r) != 0) r = -1;
        }
        kfree(k);
        return r;
    }
    case FOP_LINUX_STOP:
        if (!farfa_app_trusted()) return -1;
        linux_host_stop((uint32_t)a1);
        return 0;
    case FOP_AUDIO_OPEN: {
        struct task *t = task_current();
        if (!audio_present() || !t) return -1;
        return audio_open((uint32_t)a1, (uint32_t)a2, t->pid, t->create_time_ns);
    }
    case FOP_AUDIO_WRITE: {
        struct task *t = task_current();
        static int16_t buf[2048 * 2];     /* one writer at a time: s_audio_lock */
        static DEFINE_SPINLOCK(s_audio_lock);
        int s = (int)a1;
        uint32_t frames = (uint32_t)a3, taken = 0;
        if (!t || !audio_owned_by(s, t->pid) || !a2) return -1;
        /* in pieces of 2048 frames (1 or 2 samples each) */
        while (taken < frames) {
            uint32_t n = frames - taken < 2048 ? frames - taken : 2048;
            uint64_t irq;
            spin_lock_irqsave(&s_audio_lock, &irq);
            int rc = copy_from_user(buf, (const void *)(a2 + (uint64_t)taken * 2u * audio_channels(s)),
                                    n * 2u * audio_channels(s));
            uint32_t got = rc == 0 ? audio_write(s, buf, n) : 0;
            spin_unlock_irqrestore(&s_audio_lock, irq);
            taken += got;
            if (got < n) break;                              /* the ring is full */
        }
        return (int)taken;
    }
    case FOP_AUDIO_QUEUED: {
        struct task *t = task_current();
        return t && audio_owned_by((int)a1, t->pid) ? (int)audio_queued((int)a1) : -1;
    }
    case FOP_AUDIO_FLUSH: {
        struct task *t = task_current();
        if (!t || !audio_owned_by((int)a1, t->pid)) return -1;
        audio_flush((int)a1);
        return 0;
    }
    case FOP_AUDIO_CLOSE: {
        struct task *t = task_current();
        if (!t || !audio_owned_by((int)a1, t->pid)) return -1;
        audio_close((int)a1);
        return 0;
    }
    case FOP_AUDIO_INFO: {
        struct farfa_audio ai;
        memset(&ai, 0, sizeof ai);
        ai.present = (uint32_t)audio_present();
        ai.volume = audio_volume();
        ai.muted = (uint32_t)audio_muted();
        if (hda_name()) strlcpy(ai.device, hda_name(), sizeof ai.device);
        return put(a1, &ai, sizeof ai);
    }
    case FOP_DISPLAY_MODES: {
        struct farfa_mode m;
        uint32_t n = g_boot_info.gop_mode_count, k = 0;
        if (n > BOOT_GOP_MODE_MAX) n = BOOT_GOP_MODE_MAX;
        for (uint32_t i = 0; i < n && k < (uint32_t)a2; i++) {
            m.width = g_boot_info.gop_modes[i].width;
            m.height = g_boot_info.gop_modes[i].height;
            m.current = m.width == fb_get_width() && m.height == fb_get_height();
            m.pad = 0;
            if (put(a1 + (uint64_t)k * sizeof m, &m, sizeof m) != 0) return -1;
            k++;
        }
        return (int)k;
    }
    case FOP_BOOT_RES:
        if (!farfa_app_trusted() || a1 > 16384 || a2 > 16384 || (!a1 != !a2)) return -1;
        return boot_conf_resolution((uint32_t)a1, (uint32_t)a2);
    case FOP_PASSWORD: {
        char o[64], nw[64];
        if (!a1 && !a2) return lock_has_password();
        if (!farfa_app_trusted() || get_str(o, a1, sizeof o) != 0 || get_str(nw, a2, sizeof nw) != 0) return -2;
        int r = lock_set_password(o, nw);
        memset(o, 0, sizeof o);
        memset(nw, 0, sizeof nw);
        return r;
    }
    case FOP_NET_TEST: {
        struct net_test *t = kmalloc_zeroed(sizeof *t);
        if (!t) return -1;
        if (get_str(t->host, a1, sizeof t->host) != 0) { kfree(t); return -1; }
        t->port = (uint16_t)a2;
        t->timeout_ms = (uint32_t)a3;
        return (int)run_deep(net_test_main, t);
    }
    default:
        return -1;
    }
}
