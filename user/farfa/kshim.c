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
#include "kernel/cpu_security.h"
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

/* ---- events: the waiting is done on one NT event of each thread's, which
 * an event_set wakes; the event itself needs no handle (the kernel's event_t
 * has no end of life). Its waiter_threads[] hold those threads' handles. ---- */

#define TW_MAX 64
static struct { uint64_t teb; long h; } s_tw[TW_MAX];
static spinlock_t s_tw_lock = SPINLOCK_INIT;

static uint64_t teb_of_this(void)
{
    uint64_t teb;
    __asm__ volatile("movq %%gs:0x30, %0" : "=r"(teb));
    return teb;
}

/* This thread's wake-up event, made at its first wait. */
static long my_wake(void)
{
    uint64_t teb = teb_of_this(), irq;
    long h = 0;
    spin_lock_irqsave(&s_tw_lock, &irq);
    for (int i = 0; i < TW_MAX; i++) if (s_tw[i].teb == teb) { h = s_tw[i].h; break; }
    spin_unlock_irqrestore(&s_tw_lock, irq);
    if (h) return h;
    h = fs_event_new(0, 0);
    if (h <= 0) return 0;
    spin_lock_irqsave(&s_tw_lock, &irq);
    for (int i = 0; i < TW_MAX; i++) if (!s_tw[i].teb) { s_tw[i].teb = teb; s_tw[i].h = h; break; }
    spin_unlock_irqrestore(&s_tw_lock, irq);
    return h;
}

/* A thread ends: its wake-up event goes. */
void farfa_wake_drop(void)
{
    uint64_t teb = teb_of_this(), irq;
    long h = 0;
    spin_lock_irqsave(&s_tw_lock, &irq);
    for (int i = 0; i < TW_MAX; i++) if (s_tw[i].teb == teb) { h = s_tw[i].h; s_tw[i].teb = 0; s_tw[i].h = 0; break; }
    spin_unlock_irqrestore(&s_tw_lock, irq);
    if (h) fs_close(h);
}

void event_init(event_t *ev, const char *name, event_type_t type, int initial_state)
{
    memset(ev, 0, sizeof *ev);
    ev->type = type;
    ev->state.val = initial_state ? 1 : 0;
    ev->name = name;
}

void event_set(event_t *ev)
{
    uint64_t irq;
    spin_lock_irqsave(&ev->lock, &irq);
    __atomic_store_n(&ev->state.val, 1, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < ev->num_waiters && i < EVENT_MAX_WAITERS; i++)
        fs_event_set((long)ev->waiter_threads[i]);
    spin_unlock_irqrestore(&ev->lock, irq);
}

void event_reset(event_t *ev)
{
    __atomic_store_n(&ev->state.val, 0, __ATOMIC_RELEASE);
}

/* Take the signal if it is there (auto-reset events give it to one waiter). */
static int ev_take(event_t *ev)
{
    if (ev->type == EVENT_MANUAL_RESET) return __atomic_load_n(&ev->state.val, __ATOMIC_ACQUIRE) != 0;
    int one = 1;
    return __atomic_compare_exchange_n(&ev->state.val, &one, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

int event_wait_timeout(event_t *ev, uint32_t timeout_ms)
{
    long me = my_wake();
    uint64_t start = uptime_ns(), irq;
    for (;;) {
        if (ev_take(ev)) return 1;
        uint64_t spent = (uptime_ns() - start) / 1000000ull;
        if (timeout_ms != ~0u && spent >= timeout_ms) return 0;
        uint32_t left = timeout_ms == ~0u ? ~0u : timeout_ms - (uint32_t)spent;
        int queued = 0;
        if (me) {
            spin_lock_irqsave(&ev->lock, &irq);
            if (ev->num_waiters < EVENT_MAX_WAITERS) {
                ev->waiter_threads[ev->num_waiters++] = (uint32_t)me;
                queued = 1;
            }
            spin_unlock_irqrestore(&ev->lock, irq);
        }
        if (queued && !__atomic_load_n(&ev->state.val, __ATOMIC_ACQUIRE)) (void)fs_event_wait(me, left);
        else if (!queued) fs_sleep_ms(left < 5 ? left : 5);        /* no room: look again soon */
        if (queued) {
            spin_lock_irqsave(&ev->lock, &irq);
            for (uint32_t i = 0; i < ev->num_waiters; i++)
                if (ev->waiter_threads[i] == (uint32_t)me) {
                    ev->waiter_threads[i] = ev->waiter_threads[--ev->num_waiters];
                    break;
                }
            spin_unlock_irqrestore(&ev->lock, irq);
        }
    }
}

void event_wait(event_t *ev)
{
    (void)event_wait_timeout(ev, ~0u);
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
    farfa_wake_drop();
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

/* No CPU feature is taken for granted here: the plain code paths. */
int cpu_feature_global_has(enum cpu_feature feature) { (void)feature; return 0; }
