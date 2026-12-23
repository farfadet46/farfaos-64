/* ============================================================================
 * usb_hid_report.c -- HID report descriptors (kernel/drivers/usb_hid_report.h)
 *
 * Reference: Device Class Definition for HID 1.11, section 6.2.2. The bytes
 * come from the device: every length and count is bounded here.
 * ============================================================================ */

#include "kernel/drivers/usb_hid_report.h"
#include "libc/string.h"

#define PAGE_DESKTOP   0x01u
#define PAGE_BUTTON    0x09u
#define PAGE_DIGITIZER 0x0Du
#define U(page, id)    (((uint32_t)(page) << 16) | (id))

#define MAX_USAGES 16u
#define MAX_STACK  4u
#define MAX_IDS    16u
#define MAX_BITS   4096u            /* no input report is longer than 512 bytes */

struct globals {
    uint32_t page, size, count, id;
    int32_t  lmin, lmax;
};

static int32_t sext(uint32_t v, uint32_t bits)
{
    if (bits == 0 || bits >= 32) return (int32_t)v;
    uint32_t m = 1u << (bits - 1);
    v &= (1u << bits) - 1u;
    return (int32_t)((v ^ m) - m);
}

/* The bit counter of a report ID; NULL when there are too many. */
static uint32_t *id_bits(uint32_t ids[][2], uint32_t *n, uint32_t id)
{
    for (uint32_t i = 0; i < *n; i++)
        if (ids[i][0] == id) return &ids[i][1];
    if (*n >= MAX_IDS) return NULL;
    ids[*n][0] = id;
    ids[*n][1] = 0;
    return &ids[(*n)++][1];
}

int hid_pointer_parse(const uint8_t *d, uint32_t len, struct hid_pointer *p)
{
    struct globals g, stack[MAX_STACK];
    uint32_t ids[MAX_IDS][2], nids = 0, sp = 0, i = 0;
    uint32_t us[MAX_USAGES], nus = 0, umin = 0, umax = 0;
    int have_range = 0, depth = 0, app = 0, have_id = 0, started = 0;

    memset(p, 0, sizeof *p);
    memset(&g, 0, sizeof g);
    while (i < len) {
        uint8_t b = d[i++];
        if (b == 0xFE) {                                   /* long item: skipped */
            if (i + 2 > len) break;
            i += 2u + d[i];
            continue;
        }
        uint32_t n = b & 3u, v = 0;
        if (n == 3) n = 4;
        if (n > len - i) break;
        for (uint32_t k = 0; k < n; k++) v |= (uint32_t)d[i + k] << (8 * k);
        i += n;
        switch (b & 0xFCu) {
        case 0x04: g.page = v & 0xFFFFu; break;
        case 0x14: g.lmin = sext(v, n * 8); break;
        case 0x24: g.lmax = sext(v, n * 8); break;
        case 0x74: g.size = v; break;
        case 0x94: g.count = v; break;
        case 0x84: g.id = v & 0xFFu; have_id = 1; break;
        case 0xA4: if (sp < MAX_STACK) stack[sp++] = g; break;
        case 0xB4: if (sp > 0) g = stack[--sp]; break;
        case 0x08: if (nus < MAX_USAGES) us[nus++] = n == 4 ? v : U(g.page, v); break;
        case 0x18: umin = n == 4 ? v : U(g.page, v); have_range = 1; break;
        case 0x28: umax = n == 4 ? v : U(g.page, v); have_range = 1; break;
        case 0xA0:                                         /* collection */
            if (v == 1 && nus && !app &&
                (us[0] == U(PAGE_DESKTOP, 2) || us[0] == U(PAGE_DESKTOP, 1) || us[0] == U(PAGE_DIGITIZER, 4)))
                app = depth + 1;
            depth++;
            nus = 0; have_range = 0;
            break;
        case 0xC0:
            if (app && depth == app) app = 0;
            if (depth > 0) depth--;
            nus = 0; have_range = 0;
            break;
        case 0x80: {                                       /* input */
            uint32_t *bits = id_bits(ids, &nids, g.id);
            if (!bits || g.size > 32 || g.count > MAX_BITS || g.size * g.count > MAX_BITS - *bits) return 0;
            uint32_t at = *bits;
            *bits += g.size * g.count;
            /* one report only: the first with a pointer field */
            if (app && !(v & 1u) && g.size && (!started || p->report_id == g.id)) {
                for (uint32_t k = 0; k < g.count && k < 64; k++) {
                    uint32_t u = 0;
                    if (have_range && umin + k <= umax) u = umin + k;
                    else if (nus) u = us[k < nus ? k : nus - 1];
                    struct hid_field *f = NULL;
                    if (u == U(PAGE_DESKTOP, 0x30) && !p->x.bits) f = &p->x;
                    else if (u == U(PAGE_DESKTOP, 0x31) && !p->y.bits) f = &p->y;
                    else if (u == U(PAGE_DESKTOP, 0x38) && !p->wheel.bits) f = &p->wheel;
                    else if (g.size == 1 && ((u >= U(PAGE_BUTTON, 1) && u <= U(PAGE_BUTTON, 3)) ||
                                             u == U(PAGE_DIGITIZER, 0x42))) {
                        uint32_t bn = u == U(PAGE_DIGITIZER, 0x42) ? 0 : u - U(PAGE_BUTTON, 1);
                        if (bn == 0 && !p->nbuttons) { p->button_bit = (uint16_t)(at + k); p->nbuttons = 1; }
                        else if (bn && bn == p->nbuttons && at + k == p->button_bit + bn) p->nbuttons++;
                        else continue;
                        p->report_id = (uint8_t)g.id; started = 1;
                    }
                    if (!f) continue;
                    f->bit = (uint16_t)(at + k * g.size);
                    f->bits = (uint8_t)g.size;
                    f->is_signed = g.lmin < 0;
                    f->min = g.lmin; f->max = g.lmax;
                    if (f != &p->wheel) p->absolute = !(v & 4u);
                    p->report_id = (uint8_t)g.id; started = 1;
                }
            }
            nus = 0; have_range = 0;
            break;
        }
        case 0x90: case 0xB0:                              /* output, feature */
            nus = 0; have_range = 0;
            break;
        default: break;
        }
    }
    for (uint32_t k = 0; k < nids; k++) {
        uint32_t by = (ids[k][1] + 7) / 8 + (have_id ? 1 : 0);
        if (by > p->max_bytes) p->max_bytes = by;
    }
    if (!p->x.bits || !p->y.bits || (p->absolute && (p->x.max <= p->x.min || p->y.max <= p->y.min))) return 0;
    p->valid = 1;
    return 1;
}

/* Up to 32 bits from bit `at`. The caller checked the length. */
static int32_t take(const uint8_t *r, const struct hid_field *f)
{
    uint32_t v = 0;
    for (uint32_t k = 0; k < f->bits; k++) {
        uint32_t b = f->bit + k;
        v |= (uint32_t)((r[b / 8] >> (b % 8)) & 1u) << k;
    }
    return f->is_signed ? sext(v, f->bits) : (int32_t)v;
}

static int fits(const struct hid_field *f, uint32_t len)
{
    return (uint32_t)f->bit + f->bits <= len * 8u;
}

static int32_t position(const uint8_t *r, const struct hid_field *f)
{
    int64_t v = take(r, f), span = (int64_t)f->max - f->min;
    v -= f->min;
    if (v < 0) v = 0;
    if (v > span) v = span;
    return (int32_t)(v * 32767 / span);
}

int hid_pointer_decode(const struct hid_pointer *p, const uint8_t *r, uint32_t len, struct hid_pointer_event *e)
{
    memset(e, 0, sizeof *e);
    if (!p->valid) return 0;
    if (p->report_id) {
        if (len < 1 || r[0] != p->report_id) return 0;
        r++; len--;
    }
    if (!fits(&p->x, len) || !fits(&p->y, len)) return 0;
    if (p->nbuttons && (uint32_t)p->button_bit + p->nbuttons > len * 8u) return 0;
    e->x = p->absolute ? position(r, &p->x) : take(r, &p->x);
    e->y = p->absolute ? position(r, &p->y) : take(r, &p->y);
    if (p->wheel.bits && fits(&p->wheel, len)) e->wheel = take(r, &p->wheel);
    for (uint32_t k = 0; k < p->nbuttons; k++) {
        uint32_t b = p->button_bit + k;
        if ((r[b / 8] >> (b % 8)) & 1u) e->buttons |= (uint8_t)(1u << k);
    }
    return 1;
}
