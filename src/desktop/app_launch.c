/* ============================================================================
 * app_launch.c -- start a FarfaOS application as its own program.
 *
 * Each application is C:\FarfaOS\Apps\<name>.exe. farfa_app_launch makes a
 * kernel task that reads the file and becomes the program, with the file to
 * open (if any) as its argv[1]. The old in-kernel entry points (explorer_open
 * and the like) are here too: the start menu, the taskbar and the desktop
 * still call them.
 *
 * FAPP_NATIVE starts the C program a .fapp package holds (format 3, made with
 * the kit, tools/farfaos/farfapack.py): the program starts at a 4 KiB
 * boundary of the package, the whole package is read and checked (header,
 * sizes, CRC-32) first. Such a program is not one of the system's: it is not
 * trusted, so what changes the machine is refused to it.
 * ============================================================================ */

#include "desktop/remote_app.h"
#include "desktop/farfa_abi.h"
#include "kernel/sched/task.h"
#include "kernel/sched/spinlock.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "kernel/fs/vfs.h"
#include "kernel/exec.h"
#include "kernel/env.h"
#include "kernel/linux/linux.h"
#include "kernel/klog.h"
#include "libc/string.h"
#include "desktop/appwin.h"
#include "desktop/lua_host.h"
#include "desktop/farfa_settings.h"
#include "kernel/kchecksum.h"
#include "kernel/timer.h"
#include "desktop/journal.h"
#include "desktop/terminal.h"
#include "desktop/assoc.h"

static const char *const s_file[FAPP_COUNT] = {
    [FAPP_EXPLORER] = "explorer", [FAPP_NOTEPAD] = "notepad", [FAPP_ATELIER] = "notepad",
    [FAPP_IMAGEVIEW] = "imageview", [FAPP_TASKMGR] = "taskmgr", [FAPP_SETTINGS] = "settings",
    [FAPP_MESAPPS] = "mesapps", [FAPP_BROWSER] = "browser", [FAPP_LUA] = "mesapps",
    [FAPP_PLAYER] = "lecteur", [FAPP_CHROMIUM] = "chromium",
};
/* Task names last as long as the task: static. */
static const char *const s_task[FAPP_COUNT] = {
    [FAPP_EXPLORER] = "explorer.exe", [FAPP_NOTEPAD] = "notepad.exe", [FAPP_ATELIER] = "notepad.exe",
    [FAPP_IMAGEVIEW] = "imageview.exe", [FAPP_TASKMGR] = "taskmgr.exe", [FAPP_SETTINGS] = "settings.exe",
    [FAPP_MESAPPS] = "mesapps.exe", [FAPP_BROWSER] = "browser.exe", [FAPP_LUA] = "mesapps.exe",
    [FAPP_PLAYER] = "lecteur.exe", [FAPP_CHROMIUM] = "chromium.exe",
};

/* A native program's task name, "<id>.exe" (task names are not copied). */
static struct { uint32_t pid; char name[40]; } s_native[TASK_MAX];

#define LAUNCH_SLOTS 8
#define WATCH_SLOTS  8
static struct { uint32_t pid; uint64_t born, start; char name[40]; } s_watch[WATCH_SLOTS];
#define TRUSTED_MAX  TASK_MAX

struct launch {
    int      used;
    uint32_t pid;             /* 0 until task_create_suspended returned */
    int      app;
    int      has_path;
    char     path[VFS_MAX_PATH];
};

static struct launch s_launch[LAUNCH_SLOTS];
static struct { uint32_t pid; uint64_t born; } s_trusted[TRUSTED_MAX];
static DEFINE_SPINLOCK(s_launch_lock);

int farfa_app_trusted(void)
{
    struct task *t = task_current();
    if (!t) return 0;
    for (int i = 0; i < TRUSTED_MAX; i++)
        if (s_trusted[i].pid == t->pid && s_trusted[i].born == t->create_time_ns) return 1;
    return 0;
}

static void trust(struct task *t)
{
    uint64_t irq;
    int slot = -1;
    spin_lock_irqsave(&s_launch_lock, &irq);
    for (int i = 0; i < TRUSTED_MAX; i++) {
        struct task *o = s_trusted[i].pid ? task_get_by_pid(s_trusted[i].pid) : NULL;
        if (!o || o->state == TASK_DEAD || o->create_time_ns != s_trusted[i].born) { slot = i; break; }
    }
    if (slot >= 0) { s_trusted[slot].pid = t->pid; s_trusted[slot].born = t->create_time_ns; }
    spin_unlock_irqrestore(&s_launch_lock, irq);
}

static void free_frames(struct task_exec_staging *st)
{
    pmm_free_contiguous(st->phys, st->pages);
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* The program of a format-3 package: 0 and its place, or -1. */
int native_program(const uint8_t *p, uint32_t n, uint32_t *off, uint32_t *len)
{
    if (n < FAPP_NATIVE_HDR || memcmp(p, "FAPP", 4)) return -1;
    if (((uint32_t)p[4] | (uint32_t)p[5] << 8) != 3) return -1;
    if (((uint32_t)p[6] | (uint32_t)p[7] << 8) != FAPP_NATIVE_HDR) return -1;
    uint32_t o = rd32(p + 488), l = rd32(p + 492);
    if (o < FAPP_NATIVE_HDR || (o & (PMM_FRAME_SIZE - 1)) || o > n || l < 64 || l > n - o ||
        l > EXEC_MAX_IMAGE_SIZE)
        return -1;
    if (kcrc32(p + FAPP_NATIVE_HDR, n - FAPP_NATIVE_HDR) != rd32(p + 496)) return -1;
    *off = o;
    *len = l;
    return 0;
}

static int ends_fapp(const char *p)
{
    size_t l = p ? strlen(p) : 0;
    if (l < 6) return 0;
    p += l - 5;
    return p[0] == '.' && (p[1] | 0x20) == 'f' && (p[2] | 0x20) == 'a' && (p[3] | 0x20) == 'p' &&
           (p[4] | 0x20) == 'p';
}

/* "C:\Programmes\mon-jeu.fapp" -> "mon-jeu.exe", in a slot no live task uses. */
static const char *native_name(const char *path)
{
    const char *b = path;
    for (const char *q = path; *q; q++)
        if (*q == '\\' || *q == '/' || *q == ':') b = q + 1;
    int slot = 0;
    for (int i = 0; i < TASK_MAX; i++) {
        struct task *o = s_native[i].pid ? task_get_by_pid(s_native[i].pid) : NULL;
        if (!o || o->state == TASK_DEAD) { slot = i; break; }
    }
    char *n = s_native[slot].name;
    size_t k = 0;
    while (b[k] && b[k] != '.' && k < sizeof s_native[slot].name - 5) { n[k] = b[k]; k++; }
    memcpy(n + k, ".exe", 5);
    s_native[slot].pid = 0;
    return n;
}

static void app_loader(void)
{
    struct task *t = task_current();
    struct launch me;
    uint64_t irq;
    int found = 0;
    char exe[64];

    /* The slot is ours once farfa_app_launch has written our pid. */
    for (int tries = 0; tries < 1000 && !found; tries++) {
        spin_lock_irqsave(&s_launch_lock, &irq);
        for (int i = 0; i < LAUNCH_SLOTS; i++)
            if (s_launch[i].used && s_launch[i].pid == t->pid) {
                me = s_launch[i];
                s_launch[i].used = 0;
                found = 1;
                break;
            }
        spin_unlock_irqrestore(&s_launch_lock, irq);
        if (!found) yield();
    }
    if (!found) return;

    const int native = me.app == FAPP_NATIVE;
    const char *file = exe;
    if (native) {
        file = me.path;
    } else {
        strlcpy(exe, "C:\\FarfaOS\\Apps\\", sizeof exe);
        strlcat(exe, s_file[me.app], sizeof exe);
        strlcat(exe, ".exe", sizeof exe);
    }

    struct vfs_node *f = vfs_open(file, VFS_O_READ);
    if (!f) {
        klog(LOG_WARN, "apps", "%s is missing", file);
        return;
    }
    uint64_t size = f->size;
    if (size == 0 || size > EXEC_MAX_IMAGE_SIZE + (native ? FAPP_NATIVE_SLACK : 0)) {
        vfs_close(f);
        klog(LOG_WARN, "apps", "%s: size %u", file, size);
        return;
    }
    uint64_t pages = (size + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
    uintptr_t phys = pmm_alloc_contiguous(pages);
    if (!phys) {
        vfs_close(f);
        klog(LOG_WARN, "apps", "%s: no memory to load it", file);
        return;
    }
    uint8_t *buf = (uint8_t *)mm_phys_to_hhdm(phys);
    int rd = vfs_read(f, 0, (uint32_t)size, buf);
    vfs_close(f);
    if (rd != (int)size) {
        pmm_free_contiguous(phys, pages);
        klog(LOG_WARN, "apps", "%s: short read", file);
        return;
    }
    uint32_t off = 0, len = (uint32_t)size;
    if (native && native_program(buf, (uint32_t)size, &off, &len) != 0) {
        pmm_free_contiguous(phys, pages);
        klog(LOG_WARN, "apps", "%s: not a valid C application package", file);
        return;
    }

    const char *argv[2] = { exe, me.path };
    if (native) { argv[0] = me.path; }
    if (task_set_argv(t, (me.has_path && !native) ? 2 : 1, argv) != 0) {
        pmm_free_contiguous(phys, pages);
        return;
    }
    if (!native) trust(t);
    {
        struct task_exec_staging st = { .release = free_frames, .phys = phys, .pages = (uint32_t)pages };
        int rc = task_exec(buf + off, len, &st);
        task_exec_staging_release(&st);
        if (rc < 0) {
            klog(LOG_ERROR, "apps", "%s would not start", file);
            if (rc == TASK_EXEC_IMAGE_DESTROYED)
                task_exit(TASK_EXIT_EXEC_IMAGE_DESTROYED);
            return;
        }
    }
    for (;;)
        __asm__ volatile("hlt");
}

/* "7" or "12": the page a second start of Paramètres asks for; -1 none. */
static int page_arg(const char *path)
{
    if (!path || path[0] < '0' || path[0] > '9') return -1;
    if (path[1] >= '0' && path[1] <= '9') return (path[0] - '0') * 10 + path[1] - '0';
    return path[0] - '0';
}

/* One window of these at a time: a second start shows the first. */
static int single(int app) { return app == FAPP_TASKMGR || app == FAPP_SETTINGS; }
static struct { uint32_t pid; uint64_t born; } s_last[FAPP_COUNT];

int farfa_app_launch(int app, const char *path)
{
    struct launch *l = NULL;
    uint64_t irq;
    int pid;

    if (app <= 0 || app >= FAPP_COUNT) return -1;
    if (app == FAPP_RUN) return terminal_run(path);
    if (app == FAPP_NATIVE ? !ends_fapp(path) || strlen(path) >= VFS_MAX_PATH : !s_file[app]) return -1;
    if (single(app) && s_last[app].pid) {
        struct task *o = task_get_by_pid(s_last[app].pid);
        if (o && o->state != TASK_DEAD && o->create_time_ns == s_last[app].born &&
            remote_app_focus_pid(o->pid, page_arg(path)) == 0)
            return (int)o->pid;
    }
    spin_lock_irqsave(&s_launch_lock, &irq);
    for (int i = 0; i < LAUNCH_SLOTS; i++)
        if (!s_launch[i].used) { l = &s_launch[i]; l->used = 1; l->pid = 0; break; }
    spin_unlock_irqrestore(&s_launch_lock, irq);
    if (!l) return -1;
    l->app = app;
    l->has_path = path != NULL;
    l->path[0] = 0;
    /* The Atelier is the Bloc-notes in Lua mode; a package is opened (or, for
     * "run:", run) by Mes applications. */
    if (app == FAPP_ATELIER) { strlcpy(l->path, "atelier:", sizeof l->path); l->has_path = 1; }
    if (app == FAPP_LUA && path && strncmp(path, "run:", 4)) { strlcpy(l->path, "open:", sizeof l->path); }
    if (path) strlcat(l->path, path, sizeof l->path);

    const char *tname = s_task[app];
    if (app == FAPP_NATIVE) {
        spin_lock_irqsave(&s_launch_lock, &irq);
        tname = native_name(path);
        spin_unlock_irqrestore(&s_launch_lock, irq);
    }
    pid = task_create_suspended(app_loader, tname);
    if (pid <= 0) {
        l->used = 0;
        klog(LOG_WARN, "apps", "no room for %s", s_task[app]);
        return -1;
    }
    if (app == FAPP_NATIVE)
        for (int i = 0; i < TASK_MAX; i++)
            if (s_native[i].name == tname) { s_native[i].pid = (uint32_t)pid; break; }
    __atomic_store_n(&l->pid, (uint32_t)pid, __ATOMIC_RELEASE);
    {
        struct task *nt = task_get_by_pid((uint32_t)pid);
        s_last[app].pid = (uint32_t)pid;
        s_last[app].born = nt ? nt->create_time_ns : 0;
        /* Nobody waits for an application: once it ends, its memory goes back
         * at once (before, a dead application kept it until the process table
         * was full). */
        if (nt) nt->nt_auto_reap = 1;
    }
    {
        /* watched until it shows a window (app_launch_watch) */
        struct task *nt = task_get_by_pid((uint32_t)pid);
        int quiet = app == FAPP_MESAPPS && path && !strncmp(path, "run:", 4);   /* starts another, then ends */
        spin_lock_irqsave(&s_launch_lock, &irq);
        for (int i = 0; i < WATCH_SLOTS && !quiet; i++)
            if (!s_watch[i].pid) {
                s_watch[i].pid = (uint32_t)pid;
                s_watch[i].born = nt ? nt->create_time_ns : 0;
                s_watch[i].start = uptime_ns();
                strlcpy(s_watch[i].name, tname, sizeof s_watch[i].name);
                break;
            }
        spin_unlock_irqrestore(&s_launch_lock, irq);
    }
    task_resume_initial((uint32_t)pid);
    return pid;
}

/* The compositor, each turn: an application that ends before showing a
 * window, or shows none for 30 s, opens the Journal du système, saying so:
 * on a machine where programs cannot start, that is where to read why. */
void app_launch_watch(void)
{
    char msg[160];
    msg[0] = 0;
    uint64_t irq, now = uptime_ns();
    linux_host_watch();
    spin_lock_irqsave(&s_launch_lock, &irq);
    for (int i = 0; i < WATCH_SLOTS; i++) {
        if (!s_watch[i].pid) continue;
        struct task *t = task_get_by_pid(s_watch[i].pid);
        int alive = t && t->state != TASK_DEAD && t->create_time_ns == s_watch[i].born;
        if (alive && remote_app_pid_has_window(s_watch[i].pid)) {
            s_watch[i].pid = 0;
        } else if (!alive) {
            if (!msg[0])
                snprintf(msg, sizeof msg, "%s s'est arr\xc3\xaat\xc3\xa9 avant d'ouvrir sa fen\xc3\xaatre. "
                         "Voici le journal : les lignes en rouge disent pourquoi.", s_watch[i].name);
            klog(LOG_ERROR, "apps", "%s (pid %u) ended before showing a window", s_watch[i].name, s_watch[i].pid);
            s_watch[i].pid = 0;
        } else if (now - s_watch[i].start > 30000000000ull) {
            if (!msg[0])
                snprintf(msg, sizeof msg, "%s ne montre pas de fen\xc3\xaatre apr\xc3\xa8s 30 secondes. "
                         "Voici le journal.", s_watch[i].name);
            klog(LOG_WARN, "apps", "%s (pid %u): no window after 30 s", s_watch[i].name, s_watch[i].pid);
            s_watch[i].pid = 0;
        }
    }
    spin_unlock_irqrestore(&s_launch_lock, irq);
    if (msg[0]) journal_request(msg);
}

/* ---- the entry points the desktop already calls ---- */

void explorer_open(const char *path)  { (void)farfa_app_launch(FAPP_EXPLORER, path); }
void notepad_open(const char *path)   { (void)farfa_app_launch(FAPP_NOTEPAD, path); }
void atelier_open(const char *path)   { (void)farfa_app_launch(FAPP_ATELIER, path); }
void imageview_open(const char *path) { (void)farfa_app_launch(FAPP_IMAGEVIEW, path); }
void player_open(const char *path)    { (void)farfa_app_launch(FAPP_PLAYER, path); }
void chromium_open(const char *url)   { (void)farfa_app_launch(FAPP_CHROMIUM, url); }
void browser_open(const char *url)    { (void)farfa_app_launch(FAPP_BROWSER, url); }
void taskmgr_open(void)               { (void)farfa_app_launch(FAPP_TASKMGR, NULL); }
void mesapps_open(void)               { (void)farfa_app_launch(FAPP_MESAPPS, NULL); }
void fapp_open_file(const char *path) { (void)farfa_app_launch(FAPP_LUA, path); }
void run_in_terminal(const char *path) { (void)farfa_app_launch(FAPP_RUN, path); }

void settings_open(int page)
{
    char arg[4] = { 0 };
    if (page >= 10) { arg[0] = (char)('0' + page / 10 % 10); arg[1] = (char)('0' + page % 10); }
    else arg[0] = (char)('0' + (page < 0 ? 0 : page));
    (void)farfa_app_launch(FAPP_SETTINGS, page < 0 ? NULL : arg);
}
