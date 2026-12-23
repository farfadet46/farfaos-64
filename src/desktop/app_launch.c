/* ============================================================================
 * app_launch.c -- start a FarfaOS application as its own program.
 *
 * Each application is C:\FarfaOS\Apps\<name>.exe. farfa_app_launch makes a
 * kernel task that reads the file and becomes the program, with the file to
 * open (if any) as its argv[1]. The old in-kernel entry points (explorer_open
 * and the like) are here too: the start menu, the taskbar and the desktop
 * still call them.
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
#include "kernel/klog.h"
#include "libc/string.h"
#include "desktop/appwin.h"
#include "desktop/lua_host.h"
#include "desktop/farfa_settings.h"

static const char *const s_file[FAPP_COUNT] = {
    [FAPP_EXPLORER] = "explorer", [FAPP_NOTEPAD] = "notepad", [FAPP_ATELIER] = "notepad",
    [FAPP_IMAGEVIEW] = "imageview", [FAPP_TASKMGR] = "taskmgr", [FAPP_SETTINGS] = "settings",
    [FAPP_MESAPPS] = "mesapps", [FAPP_BROWSER] = "browser", [FAPP_LUA] = "mesapps",
};
/* Task names last as long as the task: static. */
static const char *const s_task[FAPP_COUNT] = {
    [FAPP_EXPLORER] = "explorer.exe", [FAPP_NOTEPAD] = "notepad.exe", [FAPP_ATELIER] = "notepad.exe",
    [FAPP_IMAGEVIEW] = "imageview.exe", [FAPP_TASKMGR] = "taskmgr.exe", [FAPP_SETTINGS] = "settings.exe",
    [FAPP_MESAPPS] = "mesapps.exe", [FAPP_BROWSER] = "browser.exe", [FAPP_LUA] = "mesapps.exe",
};

#define LAUNCH_SLOTS 8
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

    strlcpy(exe, "C:\\FarfaOS\\Apps\\", sizeof exe);
    strlcat(exe, s_file[me.app], sizeof exe);
    strlcat(exe, ".exe", sizeof exe);

    struct vfs_node *f = vfs_open(exe, VFS_O_READ);
    if (!f) {
        klog(LOG_WARN, "apps", "%s is missing", exe);
        return;
    }
    uint64_t size = f->size;
    if (size == 0 || size > EXEC_MAX_IMAGE_SIZE) {
        vfs_close(f);
        klog(LOG_WARN, "apps", "%s: size %u", exe, size);
        return;
    }
    uint64_t pages = (size + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
    uintptr_t phys = pmm_alloc_contiguous(pages);
    if (!phys) {
        vfs_close(f);
        klog(LOG_WARN, "apps", "%s: no memory to load it", exe);
        return;
    }
    uint8_t *buf = (uint8_t *)mm_phys_to_hhdm(phys);
    int rd = vfs_read(f, 0, (uint32_t)size, buf);
    vfs_close(f);
    if (rd != (int)size) {
        pmm_free_contiguous(phys, pages);
        klog(LOG_WARN, "apps", "%s: short read", exe);
        return;
    }

    const char *argv[2] = { exe, me.path };
    if (task_set_argv(t, me.has_path ? 2 : 1, argv) != 0) {
        pmm_free_contiguous(phys, pages);
        return;
    }
    trust(t);
    {
        struct task_exec_staging st = { .release = free_frames, .phys = phys, .pages = (uint32_t)pages };
        int rc = task_exec(buf, size, &st);
        task_exec_staging_release(&st);
        if (rc < 0) {
            klog(LOG_ERROR, "apps", "%s would not start", exe);
            if (rc == TASK_EXEC_IMAGE_DESTROYED)
                task_exit(TASK_EXIT_EXEC_IMAGE_DESTROYED);
            return;
        }
    }
    for (;;)
        __asm__ volatile("hlt");
}

/* One window of these at a time: a second start shows the first. */
static int single(int app) { return app == FAPP_TASKMGR || app == FAPP_SETTINGS; }
static struct { uint32_t pid; uint64_t born; } s_last[FAPP_COUNT];

int farfa_app_launch(int app, const char *path)
{
    struct launch *l = NULL;
    uint64_t irq;
    int pid;

    if (app <= 0 || app >= FAPP_COUNT || !s_file[app]) return -1;
    if (single(app) && s_last[app].pid) {
        struct task *o = task_get_by_pid(s_last[app].pid);
        if (o && o->state != TASK_DEAD && o->create_time_ns == s_last[app].born &&
            remote_app_focus_pid(o->pid, path && path[0] >= '0' && path[0] <= '9' ? path[0] - '0' : -1) == 0)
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

    pid = task_create_suspended(app_loader, s_task[app]);
    if (pid <= 0) {
        l->used = 0;
        klog(LOG_WARN, "apps", "no room for %s", s_task[app]);
        return -1;
    }
    __atomic_store_n(&l->pid, (uint32_t)pid, __ATOMIC_RELEASE);
    {
        struct task *nt = task_get_by_pid((uint32_t)pid);
        s_last[app].pid = (uint32_t)pid;
        s_last[app].born = nt ? nt->create_time_ns : 0;
    }
    task_resume_initial((uint32_t)pid);
    return pid;
}

/* ---- the entry points the desktop already calls ---- */

void explorer_open(const char *path)  { (void)farfa_app_launch(FAPP_EXPLORER, path); }
void notepad_open(const char *path)   { (void)farfa_app_launch(FAPP_NOTEPAD, path); }
void atelier_open(const char *path)   { (void)farfa_app_launch(FAPP_ATELIER, path); }
void imageview_open(const char *path) { (void)farfa_app_launch(FAPP_IMAGEVIEW, path); }
void browser_open(const char *url)    { (void)farfa_app_launch(FAPP_BROWSER, url); }
void taskmgr_open(void)               { (void)farfa_app_launch(FAPP_TASKMGR, NULL); }
void mesapps_open(void)               { (void)farfa_app_launch(FAPP_MESAPPS, NULL); }
void fapp_open_file(const char *path) { (void)farfa_app_launch(FAPP_LUA, path); }

void settings_open(int page)
{
    char arg[4] = { (char)('0' + (page < 0 ? 0 : page % 10)), 0 };
    (void)farfa_app_launch(FAPP_SETTINGS, page < 0 ? NULL : arg);
}
