/* ============================================================================
 * stdlib.c -- Standard library functions
 * ============================================================================ */

#include "ntsys.h"
#include "string.h"
#include "stdlib.h"
#include "syscall.h"

/* --- String-to-integer --- */

int atoi(const char *s)
{
    return (int)atol(s);
}

long atol(const char *s)
{
    long result = 0;
    int sign = 1;

    while (*s == ' ' || *s == '\t' || *s == '\n')
        s++;

    if (*s == '-') {
        sign = -1;
        s++;
    } else if (*s == '+') {
        s++;
    }

    while (*s >= '0' && *s <= '9') {
        result = result * 10 + (*s - '0');
        s++;
    }

    return result * sign;
}

/* --- Integer-to-string --- */

static void reverse(char *s, int len)
{
    int i = 0, j = len - 1;
    char tmp;
    while (i < j) {
        tmp = s[i];
        s[i] = s[j];
        s[j] = tmp;
        i++;
        j--;
    }
}

char *itoa(int value, char *buf, int base)
{
    return ltoa((long)value, buf, base);
}

char *ltoa(long value, char *buf, int base)
{
    int i = 0;
    int negative = 0;
    unsigned long uval;

    if (base < 2 || base > 36) {
        buf[0] = '\0';
        return buf;
    }

    if (value == 0) {
        buf[0] = '0';
        buf[1] = '\0';
        return buf;
    }

    if (value < 0 && base == 10) {
        negative = 1;
        uval = (unsigned long)(-(value + 1)) + 1;
    } else {
        uval = (unsigned long)value;
    }

    while (uval > 0) {
        unsigned long rem = uval % (unsigned long)base;
        buf[i++] = (rem < 10) ? (char)('0' + rem) : (char)('a' + rem - 10);
        uval /= (unsigned long)base;
    }

    if (negative)
        buf[i++] = '-';

    buf[i] = '\0';
    reverse(buf, i);
    return buf;
}

char *utoa(unsigned int value, char *buf, int base)
{
    int i = 0;

    if (base < 2 || base > 36) {
        buf[0] = '\0';
        return buf;
    }

    if (value == 0) {
        buf[0] = '0';
        buf[1] = '\0';
        return buf;
    }

    while (value > 0) {
        unsigned int rem = value % (unsigned int)base;
        buf[i++] = (rem < 10) ? (char)('0' + rem) : (char)('a' + rem - 10);
        value /= (unsigned int)base;
    }

    buf[i] = '\0';
    reverse(buf, i);
    return buf;
}

/* --- Absolute value --- */

int abs(int n)
{
    return n < 0 ? -n : n;
}

long labs(long n)
{
    return n < 0 ? -n : n;
}

/* --- Memory allocation ---
 * Blocks with a 16-byte header, in address order inside regions taken from the
 * system: a small one in the image first, then 1 MiB or more at a time. First
 * fit; a freed block joins its free neighbours. One thread at a time, like the
 * rest of this library. */

struct block {
    size_t        size;             /* bytes after the header, a multiple of 16; bit 0: free */
    struct block *next;             /* next in the region, NULL at its end */
};

#define HEAP_FIRST  (64 * 1024)
#define HEAP_REGION (1024 * 1024)
#define HEAP_MAX    ((size_t)1 << 40)

static struct block  s_first[HEAP_FIRST / sizeof(struct block)];
static struct region { struct block *head; struct region *next; } s_region0, *s_regions;

static void region_open(struct region *r, void *mem, size_t bytes)
{
    r->head = (struct block *)mem;
    r->head->size = (bytes - sizeof(struct block)) | 1u;
    r->head->next = NULL;
    r->next = s_regions;
    s_regions = r;
}

static int region_take(size_t need)
{
    unsigned long base = 0, bytes = need + sizeof(struct region) + sizeof(struct block) + 64;

    bytes = bytes < HEAP_REGION ? HEAP_REGION : (bytes + 0xFFFF) & ~0xFFFFUL;
    if ((int)nt_syscall(SSDT_NtAllocateVirtualMemory, -1L, NT_ARG(&base), 0L, NT_ARG(&bytes),
                        0x3000L /* commit, reserve */, 0x04L /* read, write */) < 0 || !base)
        return -1;
    region_open((struct region *)base, (void *)((base + sizeof(struct region) + 15) & ~15UL),
                (bytes - sizeof(struct region) - 16) & ~15UL);
    return 0;
}

static void *block_use(struct block *b, size_t need)
{
    size_t have = b->size & ~(size_t)1;

    if (have >= need + 2 * sizeof(struct block)) {          /* split */
        struct block *rest = (struct block *)((char *)(b + 1) + need);
        rest->size = (have - need - sizeof(struct block)) | 1u;
        rest->next = b->next;
        b->next = rest;
        have = need;
    }
    b->size = have;
    return b + 1;
}

void *malloc(size_t size)
{
    size_t need = (size + 15) & ~(size_t)15;

    if (size == 0 || size > HEAP_MAX)
        return NULL;
    if (!s_regions)
        region_open(&s_region0, s_first, sizeof s_first);
    for (int pass = 0; pass < 2; pass++) {
        for (struct region *r = s_regions; r; r = r->next)
            for (struct block *b = r->head; b; b = b->next)
                if ((b->size & 1u) && (b->size & ~(size_t)1) >= need)
                    return block_use(b, need);
        if (pass || region_take(need) != 0)
            return NULL;
    }
    return NULL;
}

void free(void *ptr)
{
    struct block *b = (struct block *)ptr - 1;

    if (!ptr)
        return;
    for (struct region *r = s_regions; r; r = r->next) {
        struct block *before = NULL, *at = r->head;
        while (at && at != b) { before = at; at = at->next; }
        if (!at)
            continue;
        if (b->size & 1u)
            return;                                         /* freed twice */
        b->size |= 1u;
        if (b->next && (b->next->size & 1u)) {
            b->size += (b->next->size & ~(size_t)1) + sizeof(struct block);
            b->next = b->next->next;
        }
        if (before && (before->size & 1u)) {
            before->size += (b->size & ~(size_t)1) + sizeof(struct block);
            before->next = b->next;
        }
        return;
    }
}

void *calloc(size_t count, size_t size)
{
    void *p;

    if (size && count > HEAP_MAX / size)
        return NULL;
    p = malloc(count * size);
    if (p)
        memset(p, 0, count * size);
    return p;
}

void *realloc(void *ptr, size_t size)
{
    size_t old;
    void *p;

    if (!ptr)
        return malloc(size);
    if (size == 0) {
        free(ptr);
        return NULL;
    }
    old = ((struct block *)ptr - 1)->size;
    if (size <= old)
        return ptr;
    p = malloc(size);
    if (!p)
        return NULL;
    memcpy(p, ptr, old);
    free(ptr);
    return p;
}

/* --- Command-line tokenizer (Windows quoting) --- */

int cmd_tokenize(char *line, char **argv, int max_argc)
{
    int argc = 0;
    char *r = line;   /* read cursor */

    if (!line || !argv || max_argc < 1) {
        if (argv && max_argc >= 1)
            argv[0] = (char *)0;
        return 0;
    }

    for (;;) {
        char *w;      /* write cursor for the compacted token */
        int in_quotes = 0;

        /* Skip inter-token whitespace. */
        while (*r == ' ' || *r == '\t')
            r++;
        if (*r == '\0')
            break;

        /* Cap: leave room for the NULL terminator. Tokens beyond the cap are
         * dropped; the caller warns. */
        if (argc >= max_argc - 1)
            break;

        w = r;
        argv[argc++] = w;

        while (*r) {
            if ((*r == ' ' || *r == '\t') && !in_quotes)
                break;

            if (*r == '\\') {
                /* Count the backslash run and peek at what follows it. */
                int nbs = 0;
                while (*r == '\\') { nbs++; r++; }
                if (*r == '"') {
                    int k;
                    for (k = 0; k < nbs / 2; k++) *w++ = '\\';
                    if (nbs & 1) {
                        *w++ = '"';          /* 2n+1: escaped literal quote */
                        r++;
                    } else {
                        in_quotes = !in_quotes;  /* 2n: quote toggles */
                        r++;
                    }
                } else {
                    int k;
                    for (k = 0; k < nbs; k++) *w++ = '\\';
                }
                continue;
            }

            if (*r == '"') {
                if (in_quotes && r[1] == '"') {
                    *w++ = '"';              /* "" inside quotes -> literal quote */
                    r += 2;
                } else {
                    in_quotes = !in_quotes;
                    r++;
                }
                continue;
            }

            *w++ = *r++;
        }

        /* NUL-terminate the compacted token. If the token ended on whitespace,
         * advance past it; if on end-of-string, leave r at the NUL. */
        if (*r) {
            r++;         /* consume the separating whitespace */
            *w = '\0';
        } else {
            *w = '\0';
        }
    }

    argv[argc] = (char *)0;
    return argc;
}

/* --- Process control --- */

void exit(int status)
{
    sys_exit(status);
}
