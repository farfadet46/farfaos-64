/* ============================================================================
 * mem.c -- libfarfa: memory for the applications. kmalloc and friends (the
 * names the application code was written with), malloc and friends, and the
 * frame calls the drawing code makes (pmm_*: here a "frame address" is simply
 * the page's address, see the FARFA_USER case of mm_phys_to_hhdm).
 *
 * Up to 32 KiB a block comes from a size class carved out of 1 MiB chunks;
 * a freed block goes back to its class. Above that, a block has pages of its
 * own and gives them back when freed. One lock, any thread.
 * ============================================================================ */

#include "kernel/types.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/pmm.h"
#include "libc/string.h"
#include "include/farfa_sys.h"
#include "desktop/farfa_abi.h"

#define HDR        16u
#define MAGIC_S    0x5346u      /* small: header holds the class */
#define MAGIC_L    0x4C46u      /* large: header holds the size */
#define CHUNK      (1u << 20)

static const uint32_t s_class[] = {
    16, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768, 1024, 1536, 2048,
    3072, 4096, 6144, 8192, 12288, 16384, 24576, 32768,
};
#define NCLASS ((int)(sizeof s_class / sizeof s_class[0]))

struct hdr {
    uint16_t magic;
    uint16_t cls;
    uint32_t pad;
    uint64_t size;      /* asked for (large: and owned) */
};
_Static_assert(sizeof(struct hdr) == HDR, "header size");

struct free_blk { struct free_blk *next; };

static struct free_blk *s_free[NCLASS];
static uint8_t *s_chunk;
static uint32_t s_chunk_left;
static volatile uint32_t s_lock;

static void lock(void)
{
    uint32_t spins = 0;
    while (__atomic_exchange_n(&s_lock, 1u, __ATOMIC_ACQUIRE)) {
        if (++spins > 200) { fs_yield(); spins = 0; }
        else __asm__ volatile("pause");
    }
}

static void unlock(void) { __atomic_store_n(&s_lock, 0u, __ATOMIC_RELEASE); }

static int class_of(size_t n)
{
    for (int i = 0; i < NCLASS; i++)
        if (n <= s_class[i]) return i;
    return -1;
}

static void *carve(uint32_t bytes)
{
    if (s_chunk_left < bytes) {
        uint8_t *c = fs_pages(CHUNK);
        if (!c) return NULL;
        /* What is left of the old chunk is given to the smaller classes. */
        while (s_chunk && s_chunk_left >= HDR + 16) {
            int k = NCLASS - 1;
            while (k > 0 && HDR + s_class[k] > s_chunk_left) k--;
            struct free_blk *f = (struct free_blk *)(s_chunk + HDR);
            ((struct hdr *)s_chunk)->magic = MAGIC_S;
            ((struct hdr *)s_chunk)->cls = (uint16_t)k;
            f->next = s_free[k];
            s_free[k] = f;
            s_chunk += HDR + s_class[k];
            s_chunk_left -= HDR + s_class[k];
        }
        s_chunk = c;
        s_chunk_left = CHUNK;
    }
    void *p = s_chunk;
    s_chunk += bytes;
    s_chunk_left -= bytes;
    return p;
}

void *kmalloc(size_t size)
{
    int k;
    struct hdr *h;
    if (!size) size = 1;
    k = class_of(size);
    if (k < 0) {
        h = fs_pages(size + HDR);
        if (!h) return NULL;
        h->magic = MAGIC_L;
        h->size = size;
        return h + 1;
    }
    lock();
    if (s_free[k]) {
        struct free_blk *f = s_free[k];
        s_free[k] = f->next;
        h = (struct hdr *)f - 1;
    } else {
        h = carve(HDR + s_class[k]);
        if (!h) { unlock(); return NULL; }
        h->magic = MAGIC_S;
        h->cls = (uint16_t)k;
    }
    h->size = size;
    unlock();
    return h + 1;
}

void kfree(void *p)
{
    struct hdr *h;
    if (!p) return;
    h = (struct hdr *)p - 1;
    if (h->magic == MAGIC_L) {
        h->magic = 0;
        fs_pages_free(h);
        return;
    }
    if (h->magic != MAGIC_S || h->cls >= NCLASS) {
        static const char msg[] = "libfarfa: kfree of a block it did not give";
        (void)FCALL3(FOP_LOG, 3, "farfa", msg);
        return;
    }
    lock();
    ((struct free_blk *)p)->next = s_free[h->cls];
    s_free[h->cls] = p;
    unlock();
}

static size_t block_size(const void *p)
{
    const struct hdr *h = (const struct hdr *)p - 1;
    return h->size;
}

void *kmalloc_zeroed(size_t size)
{
    void *p = kmalloc(size);
    if (p) {
        struct hdr *h = (struct hdr *)p - 1;
        if (h->magic == MAGIC_S) memset(p, 0, size);   /* fresh pages are zero already */
    }
    return p;
}

void *kmalloc_tagged(size_t size, uint32_t tag) { (void)tag; return kmalloc(size); }
void  kfree_tagged(void *p, uint32_t tag)       { (void)tag; kfree(p); }

void *krealloc(void *p, size_t n)
{
    void *q;
    size_t old;
    if (!p) return kmalloc(n);
    if (!n) { kfree(p); return NULL; }
    old = block_size(p);
    {
        struct hdr *h = (struct hdr *)p - 1;
        if (h->magic == MAGIC_S && n <= s_class[h->cls]) { h->size = n; return p; }
    }
    q = kmalloc(n);
    if (!q) return NULL;
    memcpy(q, p, old < n ? old : n);
    kfree(p);
    return q;
}

void *malloc(size_t n)            { return kmalloc(n); }
void  free(void *p)               { kfree(p); }
void *realloc(void *p, size_t n)  { return krealloc(p, n); }
void *calloc(size_t a, size_t b)
{
    if (b && a > (size_t)-1 / b) return NULL;
    return kmalloc_zeroed(a * b);
}

/* ---- frames ---- */

uintptr_t pmm_alloc_contiguous(uint64_t count)
{
    return (uintptr_t)fs_pages(count * 4096u);
}

uint64_t pmm_free_contiguous(uintptr_t base, uint64_t count)
{
    if (base) fs_pages_free((void *)base);
    return count;
}

void *pmm_alloc_run(uint64_t pages) { return fs_pages(pages * 4096u); }
void  pmm_free_run(const void *run, uint64_t pages) { (void)pages; if (run) fs_pages_free((void *)run); }
int   pmm_free_frame(uintptr_t addr) { if (addr) fs_page_decommit((void *)addr); return 0; }
