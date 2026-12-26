/* ============================================================================
 * chr_history.c -- the pages visited in Chromium (see chr_history.h)
 * ============================================================================ */

#include "chr_history.h"
#include "chr_install.h"
#include "kernel/fs/vfs.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/spinlock.h"
#include "kernel/time.h"
#include "libc/string.h"

#define HIST_FILE CHR_DIR "\\profil\\farfaos-historique.txt"

static struct chr_visit *s_v;       /* s_v[0] is the oldest */
static int s_n, s_loaded;
static DEFINE_SPINLOCK(s_lock);

static int keep(const char *url)
{
    return !strncmp(url, "http://", 7) || !strncmp(url, "https://", 8);
}

/* One line into v: 1 if it is one. */
static int parse(char *line, struct chr_visit *v)
{
    char *t1 = strchr(line, '\t'), *t2;
    int64_t w = 0;
    if (!t1 || !(t2 = strchr(t1 + 1, '\t'))) return 0;
    for (char *p = line; p < t1; p++) {
        if (*p < '0' || *p > '9') return 0;
        w = w * 10 + (*p - '0');
    }
    *t2 = 0;
    v->when = w;
    strlcpy(v->url, t1 + 1, sizeof v->url);
    strlcpy(v->title, t2 + 1, sizeof v->title);
    return keep(v->url);
}

void chr_hist_load(void)
{
    struct vfs_node *f;
    uint64_t irq;
    if (__atomic_exchange_n(&s_loaded, 1, __ATOMIC_ACQ_REL)) return;
    struct chr_visit *v = kmalloc_zeroed(sizeof *v * CHR_HIST_MAX);
    if (!v) return;
    int n = 0;
    if ((f = vfs_open(HIST_FILE, VFS_O_READ)) != NULL) {
        uint32_t size = f->size > (1u << 20) ? (1u << 20) : (uint32_t)f->size;
        char *b = kmalloc(size + 1);
        int r = b ? vfs_read(f, 0, size, (uint8_t *)b) : -1;
        vfs_close(f);
        if (r > 0) {
            b[r] = 0;
            for (char *l = b; *l; ) {
                char *e = strchr(l, '\n');
                if (e) *e = 0;
                if (parse(l, &v[n % CHR_HIST_MAX])) n++;    /* the newest stay */
                if (!e) break;
                l = e + 1;
            }
        }
        kfree(b);
    }
    if (n > CHR_HIST_MAX) {                                 /* oldest first again */
        static struct chr_visit t;
        for (int k = 0; k < n % CHR_HIST_MAX; k++) {
            t = v[0];
            memmove(v, v + 1, sizeof *v * (CHR_HIST_MAX - 1));
            v[CHR_HIST_MAX - 1] = t;
        }
        n = CHR_HIST_MAX;
    }
    spin_lock_irqsave(&s_lock, &irq);
    s_v = v;
    s_n = n;
    spin_unlock_irqrestore(&s_lock, irq);
}

/* Write the list again (from a copy, without the lock). */
static void save(void)
{
    uint64_t irq;
    int n;
    char *b = kmalloc((uint32_t)CHR_HIST_MAX * (sizeof s_v[0].url + sizeof s_v[0].title + 24));
    uint32_t len = 0;
    if (!b) return;
    spin_lock_irqsave(&s_lock, &irq);
    n = s_n;
    for (int i = 0; i < n; i++) {
        const struct chr_visit *v = &s_v[i];
        len += (uint32_t)snprintf(b + len, 720, "%lld\t%s\t", (long long)v->when, v->url);
        for (const char *t = v->title; *t; t++) b[len++] = *t == '\t' || *t == '\n' || *t == '\r' ? ' ' : *t;
        b[len++] = '\n';
    }
    spin_unlock_irqrestore(&s_lock, irq);
    (void)vfs_unlink(HIST_FILE);
    if (n) {
        struct vfs_node *f = vfs_open(HIST_FILE, VFS_O_READ | VFS_O_WRITE | VFS_O_CREATE);
        if (f) {
            (void)vfs_write(f, 0, len, (const uint8_t *)b);
            (void)vfs_flush(f);
            vfs_close(f);
        }
    }
    kfree(b);
}

void chr_hist_add(const char *url, const char *title)
{
    uint64_t irq;
    int changed = 0;
    if (!url || !keep(url)) return;
    chr_hist_load();
    spin_lock_irqsave(&s_lock, &irq);
    if (s_v) {
        struct chr_visit *last = s_n ? &s_v[s_n - 1] : NULL;
        if (last && !strcmp(last->url, url)) {
            if (title && title[0] && strcmp(last->title, title)) {
                strlcpy(last->title, title, sizeof last->title);
                changed = 1;
            }
        } else {
            if (s_n == CHR_HIST_MAX) memmove(s_v, s_v + 1, sizeof *s_v * --s_n);
            struct chr_visit *v = &s_v[s_n++];
            v->when = time_now_local();
            strlcpy(v->url, url, sizeof v->url);
            strlcpy(v->title, title ? title : "", sizeof v->title);
            changed = 1;
        }
    }
    spin_unlock_irqrestore(&s_lock, irq);
    if (changed) save();
}

int chr_hist_count(void)
{
    chr_hist_load();
    return __atomic_load_n(&s_n, __ATOMIC_RELAXED);
}

int chr_hist_get(int i, struct chr_visit *out)
{
    uint64_t irq;
    int ok;
    chr_hist_load();
    spin_lock_irqsave(&s_lock, &irq);
    ok = s_v && i >= 0 && i < s_n;
    if (ok) *out = s_v[s_n - 1 - i];
    spin_unlock_irqrestore(&s_lock, irq);
    return ok;
}

void chr_hist_remove(int64_t when, const char *url)
{
    uint64_t irq;
    int changed = 0;
    spin_lock_irqsave(&s_lock, &irq);
    for (int i = 0; s_v && i < s_n; i++)
        if (s_v[i].when == when && !strcmp(s_v[i].url, url)) {
            memmove(&s_v[i], &s_v[i + 1], sizeof *s_v * (uint32_t)(s_n - i - 1));
            s_n--;
            changed = 1;
            break;
        }
    spin_unlock_irqrestore(&s_lock, irq);
    if (changed) save();
}

void chr_hist_clear(void)
{
    uint64_t irq;
    chr_hist_load();
    spin_lock_irqsave(&s_lock, &irq);
    s_n = 0;
    spin_unlock_irqrestore(&s_lock, irq);
    save();
}

int chr_origin_of(const char *url, char *out, uint32_t cap)
{
    const char *p = strstr(url, "://"), *e;
    if (!p || !keep(url)) return 0;
    for (e = p + 3; *e && *e != '/' && *e != '?' && *e != '#'; e++) { }
    uint32_t n = (uint32_t)(e - url);
    if (n + 1 > cap || e == p + 3) return 0;
    memcpy(out, url, n);
    out[n] = 0;
    for (char *k = out; *k; k++) if (*k >= 'A' && *k <= 'Z') *k = (char)(*k + 32);
    return 1;
}

int chr_hist_origins(char (*out)[96], int max)
{
    int k = 0;
    static struct chr_visit v;
    for (int i = 0; k < max && chr_hist_get(i, &v); i++) {
        char o[96];
        int seen = 0;
        if (!chr_origin_of(v.url, o, sizeof o)) continue;
        for (int j = 0; j < k && !seen; j++) seen = !strcmp(out[j], o);
        if (!seen) strlcpy(out[k++], o, sizeof out[0]);
    }
    return k;
}
