/* ============================================================================
 * audio.c -- the sound mixer. See kernel/audio.h.
 *
 * Each stream is a ring of AUDIO_RATE stereo frames (one second). A write
 * converts to 48 kHz stereo as it copies: linear interpolation, with the
 * fractional position kept from one write to the next so the joins are
 * seamless. audio_mix() sums the rings, applies the general volume (a
 * squared curve: half way sounds half as loud) and clips. A stream whose task
 * ended is closed at the next mix.
 * ============================================================================ */

#include "kernel/audio.h"
#include "kernel/drivers/hda.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/task.h"
#include "libc/string.h"

#define RING AUDIO_RATE                  /* frames */

struct stream {
    int       used;
    uint32_t  owner;
    uint64_t  born;
    uint32_t  channels;
    uint64_t  step;                      /* input frames per output frame, 32.32 */
    uint64_t  pos;                       /* fractional input position, 32.32 */
    int16_t   last[2];                   /* the input frame before this write's first */
    int16_t  *ring;                      /* RING stereo frames */
    volatile uint32_t head, tail;        /* frames written / mixed, free-running */
};

static struct stream s_st[AUDIO_STREAMS];
static DEFINE_SPINLOCK(s_lock);
static volatile uint32_t s_volume = 80;
static volatile int s_muted;
static volatile int s_present;

int audio_open(uint32_t rate, uint32_t channels, uint32_t owner_pid, uint64_t owner_born)
{
    if (rate < 8000 || rate > 192000 || (channels != 1 && channels != 2)) return -1;
    int16_t *ring = kmalloc(RING * 4);
    if (!ring) return -1;
    uint64_t irq;
    spin_lock_irqsave(&s_lock, &irq);
    for (int i = 0; i < AUDIO_STREAMS; i++)
        if (!s_st[i].used) {
            struct stream *s = &s_st[i];
            memset(s, 0, sizeof *s);
            s->used = 1;
            s->owner = owner_pid;
            s->born = owner_born;
            s->channels = channels;
            s->step = ((uint64_t)rate << 32) / AUDIO_RATE;
            s->ring = ring;
            spin_unlock_irqrestore(&s_lock, irq);
            return i;
        }
    spin_unlock_irqrestore(&s_lock, irq);
    kfree(ring);
    return -1;
}

static struct stream *get(int s) { return s >= 0 && s < AUDIO_STREAMS && s_st[s].used ? &s_st[s] : NULL; }

uint32_t audio_write(int sn, const int16_t *pcm, uint32_t frames)
{
    struct stream *s = get(sn);
    if (!s || !pcm) return 0;
    uint32_t ch = s->channels, used = 0;
    uint32_t head = s->head;
    uint32_t space = RING - (head - __atomic_load_n(&s->tail, __ATOMIC_ACQUIRE));
    /* output frames while the input lasts: position p (32.32) in [0, frames) */
    while (space) {
        uint32_t i = (uint32_t)(s->pos >> 32);
        if (i >= frames) break;
        uint32_t f = (uint32_t)(s->pos & 0xFFFFFFFFu) >> 16;         /* 16-bit fraction */
        for (uint32_t c = 0; c < 2; c++) {
            uint32_t cc = ch == 2 ? c : 0;
            int32_t a = i == 0 ? s->last[c] : pcm[(i - 1) * ch + cc];
            int32_t b = pcm[i * ch + cc];
            s->ring[(head % RING) * 2 + c] = (int16_t)(a + (((b - a) * (int32_t)f) >> 16));
        }
        head++;
        space--;
        s->pos += s->step;
    }
    used = (uint32_t)(s->pos >> 32);
    if (used > frames) used = frames;
    if (used) {
        s->last[0] = pcm[(used - 1) * ch];
        s->last[1] = pcm[(used - 1) * ch + (ch == 2 ? 1 : 0)];
        s->pos -= (uint64_t)used << 32;
    }
    __atomic_store_n(&s->head, head, __ATOMIC_RELEASE);
    return used;
}

uint32_t audio_queued(int sn)
{
    struct stream *s = get(sn);
    return s ? s->head - __atomic_load_n(&s->tail, __ATOMIC_ACQUIRE) : 0;
}

void audio_flush(int sn)
{
    struct stream *s = get(sn);
    if (s) __atomic_store_n(&s->tail, s->head, __ATOMIC_RELEASE);
}

void audio_close(int sn)
{
    uint64_t irq;
    int16_t *ring = NULL;
    spin_lock_irqsave(&s_lock, &irq);
    if (sn >= 0 && sn < AUDIO_STREAMS && s_st[sn].used) {
        ring = s_st[sn].ring;
        s_st[sn].ring = NULL;
        s_st[sn].used = 0;
    }
    spin_unlock_irqrestore(&s_lock, irq);
    kfree(ring);
}

uint32_t audio_channels(int sn)
{
    struct stream *s = get(sn);
    return s ? s->channels : 0;
}

int audio_owned_by(int sn, uint32_t pid)
{
    struct stream *s = get(sn);
    return s && s->owner == pid;
}

void audio_set_volume(uint32_t vol, int muted)
{
    s_volume = vol > 100 ? 100 : vol;
    s_muted = muted ? 1 : 0;
}

uint32_t audio_volume(void) { return s_volume; }
int audio_muted(void) { return s_muted; }
int audio_present(void) { return s_present; }
void audio_set_present(int on) { s_present = on; }

void audio_mix(int16_t *out, uint32_t frames)
{
    static int32_t acc[2048 * 2];
    if (frames > 2048) frames = 2048;
    memset(acc, 0, frames * 2 * sizeof acc[0]);
    uint32_t v = s_muted ? 0 : s_volume;
    int32_t gain = (int32_t)(v * v * 65536u / 10000u);                 /* 0..65536 */
    for (int i = 0; i < AUDIO_STREAMS; i++) {
        struct stream *s = &s_st[i];
        if (!s->used || !s->ring) continue;
        if (s->owner) {                                                 /* its task ended: the stream goes */
            struct task *t = task_get_by_pid(s->owner);
            if (!t || t->state == TASK_DEAD || t->create_time_ns != s->born) { audio_close(i); continue; }
        }
        uint32_t tail = s->tail, have = __atomic_load_n(&s->head, __ATOMIC_ACQUIRE) - tail;
        uint32_t n = have < frames ? have : frames;
        for (uint32_t k = 0; k < n; k++) {
            uint32_t r = ((tail + k) % RING) * 2;
            acc[k * 2] += s->ring[r];
            acc[k * 2 + 1] += s->ring[r + 1];
        }
        __atomic_store_n(&s->tail, tail + n, __ATOMIC_RELEASE);
    }
    for (uint32_t k = 0; k < frames * 2; k++) {
        int64_t x = ((int64_t)acc[k] * gain) >> 16;
        out[k] = (int16_t)(x > 32767 ? 32767 : x < -32768 ? -32768 : x);
    }
}

static void audio_main(void *arg)
{
    (void)arg;
    audio_set_present(hda_init() == 0);
}

void audio_start(void)
{
    if (kthread_create_detached(audio_main, NULL, 32768u) < 0)
        klog(LOG_WARN, "audio", "no thread to find the sound hardware");
}
