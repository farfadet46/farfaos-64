/* clipboard.c -- FarfaOS clipboard. See include/desktop/clipboard.h. */

#include "desktop/clipboard.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/spinlock.h"
#include "libc/string.h"

static DEFINE_SPINLOCK(s_clip_lock);
static char    *s_text;
static uint32_t s_len;
static uint32_t s_seq;

int clipboard_set_text(const char *s, uint32_t len)
{
    if (len > CLIPBOARD_MAX) {
        len = CLIPBOARD_MAX;
        while (len && ((unsigned char)s[len] & 0xC0) == 0x80) len--;   /* whole characters */
    }
    char *n = kmalloc(len + 1);
    if (!n) return -1;
    memcpy(n, s, len);
    n[len] = 0;
    uint64_t f;
    spin_lock_irqsave(&s_clip_lock, &f);
    char *old = s_text;
    s_text = n;
    s_len = len;
    s_seq++;
    spin_unlock_irqrestore(&s_clip_lock, f);
    kfree(old);
    return 0;
}

uint32_t clipboard_get_text(char *out, uint32_t cap)
{
    uint64_t f;
    uint32_t full;
    spin_lock_irqsave(&s_clip_lock, &f);
    full = s_len;
    if (cap) {
        uint32_t n = s_len < cap - 1 ? s_len : cap - 1;
        while (n && n < s_len && ((unsigned char)s_text[n] & 0xC0) == 0x80) n--;
        if (n) memcpy(out, s_text, n);
        out[n] = 0;
    }
    spin_unlock_irqrestore(&s_clip_lock, f);
    return full;
}

uint32_t clipboard_text_len(void)
{
    return __atomic_load_n(&s_len, __ATOMIC_RELAXED);
}

uint32_t clipboard_seq(void)
{
    return __atomic_load_n(&s_seq, __ATOMIC_RELAXED);
}

void clipboard_clear(void)
{
    uint64_t f;
    spin_lock_irqsave(&s_clip_lock, &f);
    char *old = s_text;
    s_text = NULL;
    s_len = 0;
    s_seq++;
    spin_unlock_irqrestore(&s_clip_lock, f);
    kfree(old);
}
