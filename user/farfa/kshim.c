/* ============================================================================
 * kshim.c -- libfarfa: the kernel functions the application code calls,
 * done the way a program does them. Logging goes to the kernel log, locks
 * spin in user mode, events and threads are the NT ones, the clock and the
 * clipboard are the applications' service (farfa_abi.h).
 * ============================================================================ */

#include "kernel/types.h"
#include "kernel/klog.h"
#include "kernel/timer.h"
#include "kernel/time.h"
#include "kernel/cpuid.h"
#include "kernel/msr.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/event.h"
#include "kernel/sched/task.h"
#include "kernel/mm/heap.h"
#include "kernel/drivers/framebuffer.h"
#include "desktop/clipboard.h"
#include "desktop/farfa_settings.h"
#include "desktop/farfa_abi.h"
#include "libc/string.h"
#include "include/farfa_sys.h"
#include "include/farfa.h"

/* ---- log ---- */

void klog(log_level_t level, const char *subsystem, const char *fmt, ...)
{
    char msg[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    (void)FCALL3(FOP_LOG, level, subsystem ? subsystem : "app", msg);
}

void klog_unrated(log_level_t level, const char *subsystem, const char *fmt, ...)
{
    char msg[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    (void)FCALL3(FOP_LOG, level, subsystem ? subsystem : "app", msg);
}

/* ---- locks: no interrupts to mask in a program ---- */

void spin_lock_irqsave(spinlock_t *s, uint64_t *flags)
{
    uint32_t spins = 0;
    *flags = 0;
    while (__atomic_exchange_n(&s->flag, 1u, __ATOMIC_ACQUIRE)) {
        if (++spins > 100) { fs_yield(); spins = 0; }
        else __asm__ volatile("pause");
    }
}

void spin_unlock_irqrestore(spinlock_t *s, uint64_t flags)
{
    (void)flags;
    __atomic_store_n(&s->flag, 0u, __ATOMIC_RELEASE);
}

void spin_lock(spinlock_t *s)   { uint64_t f; spin_lock_irqsave(s, &f); }
void spin_unlock(spinlock_t *s) { spin_unlock_irqrestore(s, 0); }

/* ---- events: an NT event, made at the first use (kept in multi_waiters,
 * which a program's event never needs) ---- */

static long ev_handle(event_t *ev)
{
    long h = (long)(uintptr_t)__atomic_load_n(&ev->multi_waiters, __ATOMIC_ACQUIRE);
    if (h) return h;
    h = fs_event_new(ev->type == EVENT_MANUAL_RESET, ev->state.val != 0);
    if (h <= 0) return 0;
    void *expect = NULL;
    if (!__atomic_compare_exchange_n(&ev->multi_waiters, &expect, (void *)(uintptr_t)h, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return (long)(uintptr_t)expect;   /* another thread made one first (this one stays) */
    return h;
}

void event_init(event_t *ev, const char *name, event_type_t type, int initial_state)
{
    memset(ev, 0, sizeof *ev);
    ev->type = type;
    ev->state.val = initial_state ? 1 : 0;
    ev->name = name;
    (void)ev_handle(ev);
}

void event_set(event_t *ev)
{
    long h = ev_handle(ev);
    if (h) fs_event_set(h);
}

void event_wait(event_t *ev)
{
    long h = ev_handle(ev);
    if (h) (void)fs_event_wait(h, ~0u);
    else fs_sleep_ms(10);
}

int event_wait_timeout(event_t *ev, uint32_t timeout_ms)
{
    long h = ev_handle(ev);
    if (!h) { fs_sleep_ms(timeout_ms); return 0; }
    return fs_event_wait(h, timeout_ms);
}

/* ---- threads: big stacks (the code was written for the kernel's) ---- */

struct tstart { thread_entry_t fn; void *arg; };
extern void farfa_thread_tramp(void *);

__attribute__((noreturn)) void farfa_thread_body(struct tstart *s)
{
    thread_entry_t fn = s->fn;
    void *arg = s->arg;
    kfree(s);
    fn(arg);
    fs_thread_exit();
}

int farfa_thread(thread_entry_t entry, void *arg, uint32_t stack_size)
{
    struct tstart *s = kmalloc(sizeof *s);
    long h;
    if (!s) return -1;
    s->fn = entry;
    s->arg = arg;
    if (stack_size < (256u << 10)) stack_size = 256u << 10;
    h = fs_thread(farfa_thread_tramp, s, stack_size);
    if (h < 0) { kfree(s); return -1; }
    return 0;
}

int kthread_create_detached(thread_entry_t entry, void *arg, uint32_t stack_size)
{
    return farfa_thread(entry, arg, stack_size);
}

void yield(void) { fs_yield(); }

/* ---- time ---- */

static void now(struct farfa_time *t)
{
    memset(t, 0, sizeof *t);
    (void)FCALL1(FOP_TIME, t);
}

uint64_t uptime_ns(void)   { struct farfa_time t; now(&t); return t.uptime_ns; }
uint64_t uptime(void)      { return uptime_ns() / 1000000000ull; }
time_t   time_now(void)    { struct farfa_time t; now(&t); return t.unix_utc; }
time_t   time_now_local(void) { struct farfa_time t; now(&t); return t.unix_local; }

/* ---- the screen, the colours, the clipboard ---- */

static struct farfa_ui s_ui;
static int s_ui_read;

const struct farfa_ui *farfa_ui(int refresh)
{
    if (refresh || !s_ui_read) {
        (void)FCALL1(FOP_UI, &s_ui);
        s_ui_read = 1;
    }
    return &s_ui;
}

uint32_t fb_get_width(void)  { return farfa_ui(0)->screen_w; }
uint32_t fb_get_height(void) { return farfa_ui(0)->screen_h; }

int clipboard_set_text(const char *s, uint32_t len)
{
    return (int)FCALL2(FOP_CLIP_SET, s, len);
}

uint32_t clipboard_get_text(char *out, uint32_t cap)
{
    long full = FCALL2(FOP_CLIP_GET, out, cap);
    if (full < 0) { if (cap) out[0] = 0; return 0; }
    return (uint32_t)full < cap ? (uint32_t)full : (cap ? cap - 1 : 0);
}

uint32_t clipboard_text_len(void)
{
    long full = FCALL2(FOP_CLIP_GET, NULL, 0);
    return full < 0 ? 0 : (uint32_t)full;
}

/* ---- the settings store ---- */

uint32_t farfa_get_dword(const char *name, uint32_t def)
{
    uint32_t v = def;
    if (FCALL3(FOP_SET_GET_DWORD, name, def, &v) != 0) return def;
    return v;
}

void farfa_set_dword(const char *name, uint32_t value)
{
    (void)FCALL2(FOP_SET_SET_DWORD, name, value);
}

int farfa_get_str(const char *name, char *out, uint32_t cap)
{
    long r;
    if (!cap) return 0;
    out[0] = 0;
    r = FCALL3(FOP_SET_GET_STR, name, out, cap);
    return r > 0;
}

void farfa_set_str(const char *name, const char *value)
{
    (void)FCALL2(FOP_SET_SET_STR, name, value);
}

/* ---- the processor: the drawing code takes the plain SSE2 paths ---- */

struct cpu_features g_cpu;

int msr_try_read(uint32_t index, uint64_t *out)
{
    (void)index;
    if (out) *out = 0;
    return -1;
}

/* ---- the compiler's ---- */

uintptr_t __stack_chk_guard = 0x595e9fbd94fda766ull;
__attribute__((noreturn)) void __stack_chk_fail(void)
{
    klog(LOG_ERROR, "app", "stack smashed");
    fs_exit(134);
}
