/* media_port.c -- the heap of the video decoders (include/fmedia.h). */
#include <stdint.h>
#include <string.h>

void *kmalloc(size_t size);
void kfree(void *ptr);

/* a 16-byte header keeps the size, for realloc */
#define HDR 16

void *fmedia_malloc(size_t n)
{
    if (n > (1ul << 30)) return NULL;
    uint8_t *p = kmalloc(n + HDR);
    if (!p) return NULL;
    *(size_t *)p = n;
    return p + HDR;
}

void fmedia_free(void *p)
{
    if (p) kfree((uint8_t *)p - HDR);
}

void *fmedia_realloc(void *p, size_t n)
{
    if (!p) return fmedia_malloc(n);
    if (!n) { fmedia_free(p); return NULL; }
    size_t old = *(size_t *)((uint8_t *)p - HDR);
    if (n <= old) return p;
    void *q = fmedia_malloc(n);
    if (!q) return NULL;
    memcpy(q, p, old);
    fmedia_free(p);
    return q;
}

void *fmedia_calloc(size_t a, size_t b)
{
    if (b && a > (1ul << 30) / b) return NULL;
    void *p = fmedia_malloc(a * b);
    if (p) memset(p, 0, a * b);
    return p;
}

/* insertion sort: the decoders sort a few dozen frequency bands */
void fmedia_qsort(void *base, size_t n, size_t sz, int (*cmp)(const void *, const void *))
{
    uint8_t *b = base, tmp[64];
    if (sz > sizeof tmp) return;
    for (size_t i = 1; i < n; i++)
        for (size_t j = i; j > 0 && cmp(b + (j - 1) * sz, b + j * sz) > 0; j--) {
            memcpy(tmp, b + j * sz, sz);
            memcpy(b + j * sz, b + (j - 1) * sz, sz);
            memcpy(b + (j - 1) * sz, tmp, sz);
        }
}
