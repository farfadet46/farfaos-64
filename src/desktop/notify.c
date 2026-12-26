/* ============================================================================
 * notify.c -- the list of notifications, and what the system itself notifies
 * (see notify.h).
 * ============================================================================ */

#include "desktop/notify.h"
#include "desktop/appwin.h"
#include "desktop/farfa_icons.h"
#include "desktop/farfa_settings.h"
#include "desktop/wm.h"
#include "kernel/boot_info.h"
#include "kernel/drivers/usb_core.h"
#include "kernel/fs/vfs.h"
#include "kernel/mm/pmm.h"
#include "kernel/net/net.h"
#include "kernel/sched/spinlock.h"
#include "kernel/printk.h"
#include "libc/string.h"

static struct notification s_n[NOTIFY_MAX];        /* s_n[0] is the newest */
static int      s_count;
static uint32_t s_next_id = 1;
static int      s_quiet = -1;                      /* -1: not read from the settings yet */
static DEFINE_SPINLOCK(s_lock);

static uint32_t post(int icon, const char *app, const char *title, const char *text, int act, int page,
                     const char *path)
{
    uint64_t irq;
    if (!title || !title[0]) return 0;
    spin_lock_irqsave(&s_lock, &irq);
    if (s_count < NOTIFY_MAX) s_count++;
    for (int i = s_count - 1; i > 0; i--) s_n[i] = s_n[i - 1];
    struct notification *n = &s_n[0];
    memset(n, 0, sizeof *n);
    n->id = s_next_id++;
    n->icon = icon >= 0 && icon < FI_COUNT ? icon : FI_INFO;
    n->act = (uint8_t)act;
    n->page = (uint8_t)page;
    n->unread = 1;
    n->when_ms = app_now_ms();
    strlcpy(n->app, app && app[0] ? app : "FarfaOS", sizeof n->app);
    strlcpy(n->title, title, sizeof n->title);
    strlcpy(n->text, text ? text : "", sizeof n->text);
    strlcpy(n->path, path ? path : "", sizeof n->path);
    uint32_t id = n->id;
    spin_unlock_irqrestore(&s_lock, irq);
    wm_mark_dirty();
    return id;
}

uint32_t notify_post(int icon, const char *app, const char *title, const char *text, int act, const char *path)
{
    return post(icon, app, title, text, act, 0, path);
}

uint32_t notify_post_page(int icon, const char *app, const char *title, const char *text, int page)
{
    return post(icon, app, title, text, NACT_SETTINGS, page, NULL);
}

int notify_count(void) { return __atomic_load_n(&s_count, __ATOMIC_RELAXED); }

int notify_unread(void)
{
    uint64_t irq;
    int k = 0;
    spin_lock_irqsave(&s_lock, &irq);
    for (int i = 0; i < s_count; i++) k += s_n[i].unread;
    spin_unlock_irqrestore(&s_lock, irq);
    return k;
}

int notify_get(int i, struct notification *out)
{
    uint64_t irq;
    spin_lock_irqsave(&s_lock, &irq);
    int ok = i >= 0 && i < s_count;
    if (ok) *out = s_n[i];
    spin_unlock_irqrestore(&s_lock, irq);
    return ok;
}

int notify_find(uint32_t id, struct notification *out)
{
    uint64_t irq;
    int ok = 0;
    spin_lock_irqsave(&s_lock, &irq);
    for (int i = 0; i < s_count && !ok; i++)
        if (s_n[i].id == id) { *out = s_n[i]; ok = 1; }
    spin_unlock_irqrestore(&s_lock, irq);
    return ok;
}

void notify_remove(uint32_t id)
{
    uint64_t irq;
    spin_lock_irqsave(&s_lock, &irq);
    for (int i = 0; i < s_count; i++)
        if (s_n[i].id == id) {
            for (; i + 1 < s_count; i++) s_n[i] = s_n[i + 1];
            s_count--;
        }
    spin_unlock_irqrestore(&s_lock, irq);
    wm_mark_dirty();
}

void notify_clear(void)
{
    uint64_t irq;
    spin_lock_irqsave(&s_lock, &irq);
    s_count = 0;
    spin_unlock_irqrestore(&s_lock, irq);
    wm_mark_dirty();
}

void notify_read_all(void)
{
    uint64_t irq;
    spin_lock_irqsave(&s_lock, &irq);
    for (int i = 0; i < s_count; i++) s_n[i].unread = 0;
    spin_unlock_irqrestore(&s_lock, irq);
}

int notify_next_card(struct notification *out)
{
    uint64_t irq;
    int ok = 0;
    spin_lock_irqsave(&s_lock, &irq);
    for (int i = s_count - 1; i >= 0 && !ok; i--)
        if (!s_n[i].toasted) { s_n[i].toasted = 1; *out = s_n[i]; ok = 1; }
    spin_unlock_irqrestore(&s_lock, irq);
    return ok;
}

int notify_quiet(void)
{
    if (s_quiet < 0) s_quiet = farfa_get_dword("DoNotDisturb", 0) != 0;
    return s_quiet;
}

void notify_set_quiet(int on)
{
    s_quiet = on != 0;
    farfa_set_dword("DoNotDisturb", (uint32_t)s_quiet);
    wm_mark_dirty();
}

/* ---- what the system watches ---- */

static void watch_network(uint32_t t)
{
    static int up = -1;
    static uint32_t since;
    int now = net_cfg.configured != 0;
    if (up < 0) {                                  /* the start: the first address is no news */
        if (now || t > 30) up = now;
        return;
    }
    if (now == up) { since = t; return; }
    if (t - since < 3) return;                     /* a lease renewed is no news either */
    up = now;
    if (up) {
        char v[80];
        const uint8_t *a = (const uint8_t *)&net_cfg.ip;
        snprintf(v, sizeof v, "Adresse %u.%u.%u.%u", a[0], a[1], a[2], a[3]);
        notify_post_page(FI_WEB, "R\xc3\xa9seau", "Connect\xc3\xa9 au r\xc3\xa9seau", v, SETP_NETWORK);
    } else {
        notify_post_page(FI_WEB, "R\xc3\xa9seau", "R\xc3\xa9seau d\xc3\xa9" "connect\xc3\xa9",
                         "V\xc3\xa9rifiez le c\xc3\xa2" "ble ou la box.", SETP_NETWORK);
    }
}

static void watch_usb(void)
{
    static uint32_t gen, seen;                     /* seen: a bit per letter on a stick */
    static int first = 1;
    uint32_t g = vfs_mount_generation(), now = 0;
    if (!first && g == gen) return;
    gen = g;
    for (int i = 0; i < 26; i++)
        if (vfs_is_mounted((char)('A' + i)) && usb_can_eject((char)('A' + i))) now |= 1u << i;
    for (int i = 0; i < 26 && !first; i++) {
        uint32_t b = 1u << i;
        if ((now & b) == (seen & b)) continue;
        char title[64], path[4] = { (char)('A' + i), ':', 0, 0 };
        if (now & b) {
            snprintf(title, sizeof title, "Cl\xc3\xa9 USB pr\xc3\xaate (%c:)", 'A' + i);
            path[2] = '\\';
            notify_post(FI_USB, "P\xc3\xa9riph\xc3\xa9riques", title, "Cliquez pour voir les fichiers.",
                        NACT_FOLDER, path);
        } else {
            snprintf(title, sizeof title, "Cl\xc3\xa9 USB d\xc3\xa9" "connect\xc3\xa9" "e (%c:)", 'A' + i);
            notify_post(FI_USB, "P\xc3\xa9riph\xc3\xa9riques", title, "", NACT_NONE, NULL);
        }
    }
    seen = now;
    first = 0;
}

static void watch_space(void)
{
    static int said;
    struct vfs_volume_info vi;
    struct vfs_node *root = vfs_get_drive_root('C');
    if (!root || vfs_volume_info(root, &vi, VFS_VOLINFO_SIZE) != 0 || !vi.total_units) return;
    uint64_t unit = (uint64_t)vi.sectors_per_unit * vi.bytes_per_sector;
    uint64_t mb = vi.free_units * unit >> 20;
    if (mb >= 60) { said = 0; return; }
    if (said || mb >= 40) return;
    said = 1;
    char v[96];
    snprintf(v, sizeof v, "Il reste %u Mo sur C:. Videz la corbeille ou supprimez des fichiers.", (uint32_t)mb);
    notify_post_page(FI_DRIVE, "Stockage", "Disque presque plein", v, SETP_STORAGE);
}

static void watch_memory(void)
{
    static int said;
    uint64_t mb = pmm_get_free_frames() >> 8;
    if (mb >= 200) { said = 0; return; }
    if (said || mb >= 100) return;
    said = 1;
    char v[96];
    snprintf(v, sizeof v, "Il reste %u Mo de m\xc3\xa9moire. Fermez les applications inutilis\xc3\xa9" "es.",
             (uint32_t)mb);
    notify_post(FI_TASKMGR, "M\xc3\xa9moire", "M\xc3\xa9moire presque pleine", v, NACT_NONE, NULL);
}

static char s_crash[40];
static volatile uint32_t s_crashed;

void notify_crash(const char *name)
{
    const char *b = name;
    for (; name && *name; name++) if ((*name == '\\' || *name == '/') && name[1]) b = name + 1;
    if (!b || __atomic_exchange_n(&s_crashed, 1, __ATOMIC_ACQ_REL)) return;
    strlcpy(s_crash, b, sizeof s_crash);
    __atomic_store_n(&s_crashed, 2, __ATOMIC_RELEASE);
}

static void watch_crash(void)
{
    char v[80];
    if (__atomic_load_n(&s_crashed, __ATOMIC_ACQUIRE) != 2) return;
    snprintf(v, sizeof v, "%s a cess\xc3\xa9 de fonctionner", s_crash);
    __atomic_store_n(&s_crashed, 0, __ATOMIC_RELEASE);
    notify_post(FI_INFO, "Syst\xc3\xa8me", v, "Cliquez pour lire le journal du syst\xc3\xa8me.", NACT_JOURNAL, NULL);
}

void notify_watch(void)
{
    static uint32_t t;
    if (g_boot_info.config.test) return;
    t++;
    watch_crash();
    watch_network(t);
    watch_usb();
    if (t % 30 == 10) { watch_space(); watch_memory(); }
    if (t == 3 && !farfa_get_dword("Welcomed", 0)) {
        farfa_set_dword("Welcomed", 1);
        notify_post(FI_INFO, "FarfaOS 64", "Bienvenue !",
                    "Les notifications arrivent ici. Retrouvez-les avec la cloche, ou Win+N.", NACT_NONE, NULL);
    }
}
