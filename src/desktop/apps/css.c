/* ============================================================================
 * css.c -- a small CSS engine for the FarfaOS browser (see desktop/css.h)
 *
 * Tolerant like the HTML side: a declaration or a selector it cannot read is
 * dropped (CSS's own error rule), never the whole sheet. Every array grows
 * from the heap with a hard cap, so a hostile sheet can only stop early.
 * ============================================================================ */

#include "desktop/css.h"
#include "kernel/mm/heap.h"
#include "kernel/errno.h"
#include "libc/string.h"

#define RULES_MAX  4096u
#define PARTS_MAX  12000u
#define DECLS_MAX  16384u
#define SHEET_MAX  (1u << 20)        /* bytes of style sheet text looked at */

static char lc(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }
static int  is_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }
static int  is_ident(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
           c == '_' || (unsigned char)c >= 0x80;
}

static int grow(void **buf, uint32_t *cap, uint32_t need, uint32_t elem, uint32_t max)
{
    if (need <= *cap) return 0;
    if (need > max) return -1;
    uint32_t nc = *cap ? *cap : 32;
    while (nc < need) nc *= 2;
    if (nc > max) nc = max;
    void *nb = kmalloc((size_t)nc * elem);
    if (!nb) return -1;
    if (*cap) memcpy(nb, *buf, (size_t)*cap * elem);
    kfree(*buf);
    *buf = nb;
    *cap = nc;
    return 0;
}

/* s[0..n) equals the lower-case word w, case-insensitively. */
static int word_is(const char *s, uint32_t n, const char *w)
{
    uint32_t l = (uint32_t)strlen(w);
    if (n != l) return 0;
    for (uint32_t i = 0; i < n; i++) if (lc(s[i]) != w[i]) return 0;
    return 1;
}

static int contains_ci(const char *s, uint32_t n, const char *w)
{
    uint32_t l = (uint32_t)strlen(w);
    for (uint32_t i = 0; i + l <= n; i++) {
        uint32_t k = 0;
        while (k < l && lc(s[i + k]) == w[k]) k++;
        if (k == l) return 1;
    }
    return 0;
}

static void trim(const char **s, uint32_t *n)
{
    while (*n && is_ws(**s)) { (*s)++; (*n)--; }
    while (*n && is_ws((*s)[*n - 1])) (*n)--;
}

/* ------------------------------------------------------------- colours */

static const struct { const char *n; uint32_t rgb; } named[] = {
    {"black",0x000000},{"silver",0xC0C0C0},{"gray",0x808080},{"grey",0x808080},{"white",0xFFFFFF},
    {"maroon",0x800000},{"red",0xFF0000},{"purple",0x800080},{"fuchsia",0xFF00FF},{"magenta",0xFF00FF},
    {"green",0x008000},{"lime",0x00FF00},{"olive",0x808000},{"yellow",0xFFFF00},{"navy",0x000080},
    {"blue",0x0000FF},{"teal",0x008080},{"aqua",0x00FFFF},{"cyan",0x00FFFF},{"orange",0xFFA500},
    {"darkgray",0xA9A9A9},{"darkgrey",0xA9A9A9},{"lightgray",0xD3D3D3},{"lightgrey",0xD3D3D3},
    {"dimgray",0x696969},{"dimgrey",0x696969},{"gainsboro",0xDCDCDC},{"whitesmoke",0xF5F5F5},
    {"darkred",0x8B0000},{"brown",0xA52A2A},{"firebrick",0xB22222},{"crimson",0xDC143C},
    {"tomato",0xFF6347},{"coral",0xFF7F50},{"salmon",0xFA8072},{"pink",0xFFC0CB},{"hotpink",0xFF69B4},
    {"gold",0xFFD700},{"khaki",0xF0E68C},{"beige",0xF5F5DC},{"ivory",0xFFFFF0},{"wheat",0xF5DEB3},
    {"tan",0xD2B48C},{"chocolate",0xD2691E},{"darkorange",0xFF8C00},{"darkgreen",0x006400},
    {"forestgreen",0x228B22},{"seagreen",0x2E8B57},{"limegreen",0x32CD32},{"lightgreen",0x90EE90},
    {"darkblue",0x00008B},{"mediumblue",0x0000CD},{"royalblue",0x4169E1},{"steelblue",0x4682B4},
    {"dodgerblue",0x1E90FF},{"deepskyblue",0x00BFFF},{"skyblue",0x87CEEB},{"lightblue",0xADD8E6},
    {"cornflowerblue",0x6495ED},{"slategray",0x708090},{"slategrey",0x708090},
    {"darkslategray",0x2F4F4F},{"indigo",0x4B0082},{"violet",0xEE82EE},{"orchid",0xDA70D6},
    {"plum",0xDDA0DD},{"lavender",0xE6E6FA},{"turquoise",0x40E0D0},{"aquamarine",0x7FFFD4},
    {"lightyellow",0xFFFFE0},{"lightcyan",0xE0FFFF},{"aliceblue",0xF0F8FF},{"ghostwhite",0xF8F8FF},
    {"honeydew",0xF0FFF0},{"mintcream",0xF5FFFA},{"seashell",0xFFF5EE},{"snow",0xFFFAFA},
    {"linen",0xFAF0E6},{"oldlace",0xFDF5E6},{"rebeccapurple",0x663399},{"darkviolet",0x9400D3},
};

static int hexv(char c)
{
    c = lc(c);
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

/* rgb(r, g, b) / rgba(...), numbers or percentages; alpha 0 -> transparent. */
static int rgb_func(const char *s, uint32_t n, uint32_t *out)
{
    int v[4] = { 0, 0, 0, 255 }, k = 0;
    uint32_t i = 0;
    while (i < n && s[i] != '(') i++;
    i++;
    while (i < n && k < 4) {
        while (i < n && (is_ws(s[i]) || s[i] == ',' || s[i] == '/')) i++;
        if (i >= n || s[i] == ')') break;
        int x = 0, frac = 0, fd = 0, any = 0;
        while (i < n && s[i] >= '0' && s[i] <= '9') {
            x = x * 10 + (s[i] - '0');
            i++;
            any = 1;
            if (x > 100000) x = 100000;
        }
        if (i < n && s[i] == '.') {
            i++;
            while (i < n && s[i] >= '0' && s[i] <= '9') {
                if (fd < 3) { frac = frac * 10 + (s[i] - '0'); fd++; }
                i++;
                any = 1;
            }
        }
        while (fd < 3) { frac *= 10; fd++; }
        if (!any) return 0;
        if (i < n && s[i] == '%') { i++; x = (x * 1000 + frac) * 255 / 100000; }
        else if (k == 3) x = (x * 1000 + frac) * 255 / 1000;          /* alpha 0..1 */
        if (x > 255) x = 255;
        v[k++] = x;
        while (i < n && is_ident(s[i])) i++;                       /* deg and the like */
    }
    if (k < 3) return 0;
    *out = v[3] == 0 ? CSS_TRANSPARENT : (0xFF000000u | ((uint32_t)v[0] << 16) | ((uint32_t)v[1] << 8) | (uint32_t)v[2]);
    return 1;
}

int css_color(const char *s, uint32_t n, uint32_t *out)
{
    trim(&s, &n);
    if (!n) return 0;
    if (s[0] == '#') {
        int d[8];
        uint32_t l = n - 1;
        if (l != 3 && l != 4 && l != 6 && l != 8) return 0;
        for (uint32_t i = 0; i < l; i++) if ((d[i] = hexv(s[1 + i])) < 0) return 0;
        uint32_t r, g, b, a = 255;
        if (l <= 4) {
            r = (uint32_t)d[0] * 17; g = (uint32_t)d[1] * 17; b = (uint32_t)d[2] * 17;
            if (l == 4) a = (uint32_t)d[3] * 17;
        } else {
            r = (uint32_t)(d[0] * 16 + d[1]); g = (uint32_t)(d[2] * 16 + d[3]); b = (uint32_t)(d[4] * 16 + d[5]);
            if (l == 8) a = (uint32_t)(d[6] * 16 + d[7]);
        }
        *out = a == 0 ? CSS_TRANSPARENT : (0xFF000000u | (r << 16) | (g << 8) | b);
        return 1;
    }
    if (n > 4 && (lc(s[0]) == 'r') && (contains_ci(s, 4, "rgb("))) return rgb_func(s, n, out);
    if (n > 5 && contains_ci(s, 5, "rgba(")) return rgb_func(s, n, out);
    if (word_is(s, n, "transparent")) { *out = CSS_TRANSPARENT; return 1; }
    for (unsigned i = 0; i < sizeof named / sizeof named[0]; i++)
        if (word_is(s, n, named[i].n)) { *out = 0xFF000000u | named[i].rgb; return 1; }
    return 0;
}

/* ------------------------------------------------------------- lengths */

/* A font size: 1 and the declaration fields, or 0. */
static int font_size(const char *s, uint32_t n, struct css_decl *d)
{
    static const struct { const char *n; int px; } kw[] = {
        {"xx-small",9},{"x-small",10},{"small",13},{"medium",15},{"large",18},{"x-large",24},
        {"xx-large",32},{"xxx-large",40},
    };
    trim(&s, &n);
    if (!n) return 0;
    for (unsigned i = 0; i < sizeof kw / sizeof kw[0]; i++)
        if (word_is(s, n, kw[i].n)) { d->unit = CSS_U_PX; d->val = kw[i].px; return 1; }
    if (word_is(s, n, "larger"))  { d->unit = CSS_U_EM100; d->val = 120; return 1; }
    if (word_is(s, n, "smaller")) { d->unit = CSS_U_EM100; d->val = 83; return 1; }
    uint32_t i = 0;
    int32_t ip = 0, fp = 0, fd = 0;
    int any = 0;
    while (i < n && s[i] >= '0' && s[i] <= '9') {
        ip = ip * 10 + (s[i] - '0');
        i++;
        any = 1;
        if (ip > 10000) ip = 10000;
    }
    if (i < n && s[i] == '.') {
        i++;
        while (i < n && s[i] >= '0' && s[i] <= '9') { if (fd < 2) { fp = fp * 10 + (s[i] - '0'); fd++; } i++; any = 1; }
    }
    while (fd < 2) { fp *= 10; fd++; }
    if (!any) return 0;
    int32_t x100 = ip * 100 + fp;                        /* the number x 100 */
    const char *u = s + i;
    uint32_t ul = n - i;
    if (ul == 0 || word_is(u, ul, "px")) { d->unit = CSS_U_PX; d->val = (x100 + 50) / 100; }
    else if (word_is(u, ul, "pt"))  { d->unit = CSS_U_PX; d->val = (x100 * 4 / 3 + 50) / 100; }
    else if (word_is(u, ul, "em"))  { d->unit = CSS_U_EM100; d->val = x100; }
    else if (word_is(u, ul, "rem")) { d->unit = CSS_U_REM100; d->val = x100; }
    else if (word_is(u, ul, "%"))   { d->unit = CSS_U_EM100; d->val = x100 / 100; }
    else return 0;
    return 1;
}

int css_font_px(const struct css_decl *d, int parent_px, int root_px)
{
    int px = d->val;
    if (d->unit == CSS_U_EM100) px = parent_px * d->val / 100;
    else if (d->unit == CSS_U_REM100) px = root_px * d->val / 100;
    if (px < 6) px = 6;
    if (px > 72) px = 72;
    return px;
}

/* A length: px, pt, em, rem, %, vw (as %), a bare 0, or auto. 1 and the
 * declaration's unit and value, or 0. */
static int css_length(const char *s, uint32_t n, struct css_decl *d)
{
    trim(&s, &n);
    if (!n) return 0;
    if (word_is(s, n, "auto")) { d->unit = CSS_U_AUTO; d->val = 0; return 1; }
    uint32_t i = 0;
    int neg = 0;
    if (s[0] == '-' || s[0] == '+') { neg = s[0] == '-'; i++; }
    int32_t ip = 0, fp = 0, fd = 0;
    int any = 0;
    while (i < n && s[i] >= '0' && s[i] <= '9') {
        ip = ip * 10 + (s[i] - '0');
        if (ip > 100000) ip = 100000;
        i++;
        any = 1;
    }
    if (i < n && s[i] == '.') {
        i++;
        while (i < n && s[i] >= '0' && s[i] <= '9') { if (fd < 2) { fp = fp * 10 + (s[i] - '0'); fd++; } i++; any = 1; }
    }
    while (fd < 2) { fp *= 10; fd++; }
    if (!any) return 0;
    int32_t x100 = ip * 100 + fp;
    if (neg) x100 = -x100;
    const char *u = s + i;
    uint32_t ul = n - i;
    if (ul == 0) { if (x100) return 0; d->unit = CSS_U_PX; d->val = 0; }
    else if (word_is(u, ul, "px")) { d->unit = CSS_U_PX; d->val = x100 / 100; }
    else if (word_is(u, ul, "pt")) { d->unit = CSS_U_PX; d->val = x100 * 4 / 300; }
    else if (word_is(u, ul, "em") || word_is(u, ul, "ch")) {
        d->unit = CSS_U_EM100; d->val = word_is(u, ul, "ch") ? x100 / 2 : x100;
    }
    else if (word_is(u, ul, "rem")) { d->unit = CSS_U_REM100; d->val = x100; }
    else if (word_is(u, ul, "%") || word_is(u, ul, "vw")) { d->unit = CSS_U_PCT; d->val = x100 / 100; }
    else return 0;
    return 1;
}

int css_len_px(const struct css_decl *d, int font_px, int root_px, int ref)
{
    int px;
    switch (d->unit) {
    case CSS_U_EM100: px = font_px * d->val / 100; break;
    case CSS_U_REM100: px = root_px * d->val / 100; break;
    case CSS_U_PCT: px = ref > 0 ? ref * d->val / 100 : 0; break;
    case CSS_U_AUTO: px = 0; break;
    default: px = d->val; break;
    }
    if (px > 4000) px = 4000;
    if (px < -4000) px = -4000;
    return px;
}

/* A border width: a length or thin / medium / thick. */
static int border_width(const char *t, uint32_t tl, struct css_decl *d)
{
    if (word_is(t, tl, "thin")) { d->unit = CSS_U_PX; d->val = 1; return 1; }
    if (word_is(t, tl, "medium")) { d->unit = CSS_U_PX; d->val = 3; return 1; }
    if (word_is(t, tl, "thick")) { d->unit = CSS_U_PX; d->val = 5; return 1; }
    return css_length(t, tl, d) && d->unit != CSS_U_AUTO && d->unit != CSS_U_PCT;
}

/* ------------------------------------------------------------- declarations */

static int is_mono_family(const char *v, uint32_t n)
{
    return contains_ci(v, n, "monospace") || contains_ci(v, n, "courier") || contains_ci(v, n, "consolas") ||
           contains_ci(v, n, "menlo") || contains_ci(v, n, " mono") || contains_ci(v, n, "mono,");
}

/* Next space-separated token of v (commas and slashes split too). */
static int next_token(const char *v, uint32_t n, uint32_t *i, const char **t, uint32_t *tl)
{
    while (*i < n && (is_ws(v[*i]) || v[*i] == ',' || v[*i] == '/')) (*i)++;
    if (*i >= n) return 0;
    uint32_t s = *i;
    int depth = 0;
    while (*i < n && (depth || (!is_ws(v[*i]) && v[*i] != ',' && v[*i] != '/'))) {
        if (v[*i] == '(') depth++;
        else if (v[*i] == ')' && depth) depth--;
        (*i)++;
    }
    *t = v + s;
    *tl = *i - s;
    return 1;
}

/* Up to four lengths of a margin / padding shorthand, as CSS spreads them
 * (top, right, bottom, left). Returns how many were read (0 if any is bad). */
static int four_lengths(const char *v, uint32_t vl, struct css_decl q[4])
{
    uint32_t i = 0, tl;
    const char *t;
    int k = 0;
    while (k < 4 && next_token(v, vl, &i, &t, &tl)) {
        memset(&q[k], 0, sizeof q[k]);
        if (!css_length(t, tl, &q[k])) return 0;
        k++;
    }
    if (k == 1) { q[1] = q[0]; q[2] = q[0]; q[3] = q[0]; }
    else if (k == 2) { q[2] = q[0]; q[3] = q[1]; }
    else if (k == 3) { q[3] = q[1]; }
    return k;
}

/* The box model and flexbox properties (see one_decl). */
static int box_decl(const char *p, uint32_t pl, const char *v, uint32_t vl, uint8_t imp,
                    struct css_decl *out, int room)
{
    int n_out = 0;
    struct css_decl d, q[4];
    memset(&d, 0, sizeof d);
    d.important = imp;
#define ADD(pr, src) do { if (n_out < room) { out[n_out] = (src); out[n_out].prop = (pr); \
    out[n_out].important = imp; n_out++; } } while (0)
    static const char *const side[4] = { "top", "right", "bottom", "left" };
    if (word_is(p, pl, "margin") || word_is(p, pl, "padding")) {
        int m = p[0] == 'm' || p[0] == 'M';
        if (four_lengths(v, vl, q))
            for (int k = 0; k < 4; k++) {
                if (!m && q[k].unit == CSS_U_AUTO) continue;
                ADD((m ? CSSP_MT : CSSP_PT) + k, q[k]);
            }
        return n_out;
    }
    for (int k = 0; k < 4; k++) {
        char nm[24];
        uint32_t o = 0;
        const char *a = p[0] == 'm' || p[0] == 'M' ? "margin-" : "padding-";
        while (*a) nm[o++] = *a++;
        for (const char *b = side[k]; *b; b++) nm[o++] = *b;
        nm[o] = 0;
        if (word_is(p, pl, nm)) {
            if (css_length(v, vl, &d)) ADD((nm[0] == 'm' ? CSSP_MT : CSSP_PT) + k, d);
            return n_out;
        }
    }
    if (word_is(p, pl, "border") || word_is(p, pl, "border-top") || word_is(p, pl, "border-right") ||
        word_is(p, pl, "border-bottom") || word_is(p, pl, "border-left")) {
        int which = pl == 6 ? -1 : word_is(p, pl, "border-top") ? 0 : word_is(p, pl, "border-right") ? 1 :
                    word_is(p, pl, "border-bottom") ? 2 : 3;
        uint32_t i = 0, tl, col = 0;
        const char *t;
        int none = 0, got_w = 0, got_c = 0, styled = 0;
        struct css_decl w;
        memset(&w, 0, sizeof w);
        while (next_token(v, vl, &i, &t, &tl)) {
            if (word_is(t, tl, "none") || word_is(t, tl, "hidden")) none = 1;
            else if (word_is(t, tl, "solid") || word_is(t, tl, "dashed") || word_is(t, tl, "dotted") ||
                     word_is(t, tl, "double") || word_is(t, tl, "groove") || word_is(t, tl, "ridge") ||
                     word_is(t, tl, "inset") || word_is(t, tl, "outset")) styled = 1;
            else if (!got_w && border_width(t, tl, &w)) got_w = 1;
            else if (css_color(t, tl, &col)) got_c = 1;
        }
        if (!got_w) { w.unit = CSS_U_PX; w.val = 3; }
        if (none || (!styled && !got_w && !got_c)) { w.unit = CSS_U_PX; w.val = 0; }
        if (!styled && !none) w.val = 0;              /* border-style defaults to none */
        for (int k = 0; k < 4; k++) if (which < 0 || which == k) ADD(CSSP_BT + k, w);
        if (got_c) { d.unit = 0; d.val = (int32_t)col; ADD(CSSP_BCOLOR, d); }
        return n_out;
    }
    if (word_is(p, pl, "border-width")) {
        uint32_t i = 0, tl;
        const char *t;
        int k = 0;
        while (k < 4 && next_token(v, vl, &i, &t, &tl)) {
            memset(&q[k], 0, sizeof q[k]);
            if (!border_width(t, tl, &q[k])) return 0;
            k++;
        }
        if (!k) return 0;
        if (k == 1) { q[1] = q[0]; q[2] = q[0]; q[3] = q[0]; }
        else if (k == 2) { q[2] = q[0]; q[3] = q[1]; }
        else if (k == 3) q[3] = q[1];
        for (k = 0; k < 4; k++) ADD(CSSP_BT + k, q[k]);
        return n_out;
    }
    if (word_is(p, pl, "border-color")) {
        uint32_t col;
        if (css_color(v, vl, &col)) { d.val = (int32_t)col; ADD(CSSP_BCOLOR, d); }
        return n_out;
    }
    if (word_is(p, pl, "border-style")) {
        if (word_is(v, vl, "none") || word_is(v, vl, "hidden")) {
            d.unit = CSS_U_PX; d.val = 0;
            for (int k = 0; k < 4; k++) ADD(CSSP_BT + k, d);
        }
        return n_out;
    }
    if (word_is(p, pl, "border-radius")) {
        uint32_t i = 0, tl;
        const char *t;
        if (next_token(v, vl, &i, &t, &tl) && css_length(t, tl, &d)) ADD(CSSP_RADIUS, d);
        return n_out;
    }
    if (word_is(p, pl, "width") || word_is(p, pl, "max-width")) {
        if (css_length(v, vl, &d)) ADD(pl == 5 ? CSSP_WIDTH : CSSP_MAXW, d);
        return n_out;
    }
    if (word_is(p, pl, "justify-content")) {
        d.val = contains_ci(v, vl, "between") ? CSS_JUST_BETWEEN :
                (contains_ci(v, vl, "around") || contains_ci(v, vl, "evenly")) ? CSS_JUST_AROUND :
                contains_ci(v, vl, "center") ? CSS_JUST_CENTER :
                (contains_ci(v, vl, "end") || contains_ci(v, vl, "right")) ? CSS_JUST_END : CSS_JUST_START;
        ADD(CSSP_JUSTIFY, d);
        return n_out;
    }
    if (word_is(p, pl, "align-items")) {
        d.val = contains_ci(v, vl, "center") ? CSS_ALIGNI_CENTER :
                contains_ci(v, vl, "end") ? CSS_ALIGNI_END :
                (contains_ci(v, vl, "start") || contains_ci(v, vl, "baseline")) ? CSS_ALIGNI_START :
                CSS_ALIGNI_STRETCH;
        ADD(CSSP_ALIGNI, d);
        return n_out;
    }
    if (word_is(p, pl, "flex-wrap")) {
        d.val = word_is(v, vl, "wrap") || word_is(v, vl, "wrap-reverse");
        ADD(CSSP_WRAP, d);
        return n_out;
    }
    if (word_is(p, pl, "flex-direction")) { d.val = contains_ci(v, vl, "column"); ADD(CSSP_FDIR, d); return n_out; }
    if (word_is(p, pl, "flex-flow")) {
        d.val = contains_ci(v, vl, "column"); ADD(CSSP_FDIR, d);
        d.val = contains_ci(v, vl, "wrap") && !contains_ci(v, vl, "nowrap"); ADD(CSSP_WRAP, d);
        return n_out;
    }
    if (word_is(p, pl, "gap") || word_is(p, pl, "column-gap") || word_is(p, pl, "grid-gap") ||
        word_is(p, pl, "grid-column-gap")) {
        uint32_t i = 0, tl;
        const char *t;
        if (word_is(p, pl, "gap") || word_is(p, pl, "grid-gap")) {
            /* "row column": the column gap is the second one, if any */
            const char *t1;
            uint32_t l1;
            if (!next_token(v, vl, &i, &t1, &l1)) return 0;
            if (next_token(v, vl, &i, &t, &tl)) { t1 = t; l1 = tl; }
            if (css_length(t1, l1, &d)) ADD(CSSP_GAP, d);
            return n_out;
        }
        if (next_token(v, vl, &i, &t, &tl) && css_length(t, tl, &d)) ADD(CSSP_GAP, d);
        return n_out;
    }
    if (word_is(p, pl, "flex-grow")) { d.val = v[0] >= '1' && v[0] <= '9'; ADD(CSSP_GROW, d); return n_out; }
    if (word_is(p, pl, "flex-basis")) {
        if (css_length(v, vl, &d) && d.unit != CSS_U_AUTO) ADD(CSSP_BASIS, d);
        return n_out;
    }
    if (word_is(p, pl, "flex")) {
        /* "1", "1 1 0", "0 0 200px", "auto", "none" */
        uint32_t i = 0, tl;
        const char *t;
        int k = 0;
        if (word_is(v, vl, "none")) { d.val = 0; ADD(CSSP_GROW, d); return n_out; }
        if (word_is(v, vl, "auto")) { d.val = 1; ADD(CSSP_GROW, d); return n_out; }
        while (next_token(v, vl, &i, &t, &tl)) {
            int unitless = 1;
            for (uint32_t c = 0; c < tl; c++) if (!((t[c] >= '0' && t[c] <= '9') || t[c] == '.')) unitless = 0;
            if (unitless && k < 2) {
                if (k == 0) { d.val = t[0] >= '1' && t[0] <= '9'; ADD(CSSP_GROW, d); }
                k++;
            } else if (css_length(t, tl, &d) && d.unit != CSS_U_AUTO && (d.val || d.unit != CSS_U_PX)) {
                ADD(CSSP_BASIS, d);
            }
        }
        return n_out;
    }
    if (word_is(p, pl, "grid-template-columns")) {
        /* how many tracks: repeat(3, 1fr) or "1fr 1fr 200px" */
        int count = 0;
        if (contains_ci(v, vl, "repeat(")) {
            uint32_t i = 0;
            while (i < vl && v[i] != '(') i++;
            i++;
            while (i < vl && v[i] == ' ') i++;
            while (i < vl && v[i] >= '0' && v[i] <= '9') { count = count * 10 + (v[i] - '0'); i++; }
            if (!count) count = 3;                  /* auto-fill / auto-fit */
        } else {
            uint32_t i = 0, tl;
            const char *t;
            while (next_token(v, vl, &i, &t, &tl)) count++;
        }
        if (count > 12) count = 12;
        if (count > 0) { d.val = count; ADD(CSSP_GRIDCOLS, d); }
        return n_out;
    }
#undef ADD
    return 0;
}

/* Parse "prop: value" into out[] (a shorthand may give several); returns
 * how many were added. */
static int one_decl(const char *s, uint32_t n, struct css_decl *out, int room)
{
    uint32_t c = 0;
    while (c < n && s[c] != ':') c++;
    if (c >= n || room <= 0) return 0;
    const char *p = s, *v = s + c + 1;
    uint32_t pl = c, vl = n - c - 1;
    trim(&p, &pl);
    trim(&v, &vl);
    uint8_t imp = 0;
    {
        uint32_t b = vl;
        while (b && v[b - 1] != '!') b--;
        if (b && contains_ci(v + b, vl - b, "important")) { imp = 1; vl = b - 1; trim(&v, &vl); }
    }
    if (!pl || !vl) return 0;
    if (word_is(v, vl, "inherit") || word_is(v, vl, "initial") || word_is(v, vl, "unset")) return 0;
    struct css_decl d;
    memset(&d, 0, sizeof d);
    d.important = imp;
    uint32_t col;
    int n_out = 0;
#define PUT(pr, value) do { if (n_out < room) { d.prop = (pr); d.val = (int32_t)(value); out[n_out++] = d; } } while (0)
    if (word_is(p, pl, "color")) {
        if (css_color(v, vl, &col)) PUT(CSSP_COLOR, col);
    } else if (word_is(p, pl, "background-color")) {
        if (css_color(v, vl, &col)) PUT(CSSP_BG, col);
    } else if (word_is(p, pl, "background")) {
        uint32_t i = 0, tl;
        const char *t;
        while (next_token(v, vl, &i, &t, &tl)) {
            if (word_is(t, tl, "none")) { PUT(CSSP_BG, CSS_TRANSPARENT); break; }
            if (css_color(t, tl, &col)) { PUT(CSSP_BG, col); break; }
        }
    } else if (word_is(p, pl, "font-weight")) {
        int bold = word_is(v, vl, "bold") || word_is(v, vl, "bolder") ||
                   (v[0] >= '6' && v[0] <= '9' && vl == 3);
        PUT(CSSP_WEIGHT, bold);
    } else if (word_is(p, pl, "font-style")) {
        PUT(CSSP_STYLE, word_is(v, vl, "italic") || word_is(v, vl, "oblique"));
    } else if (word_is(p, pl, "font-size")) {
        if (font_size(v, vl, &d)) { d.prop = CSSP_SIZE; out[n_out++] = d; }
    } else if (word_is(p, pl, "font-family")) {
        PUT(CSSP_MONO, is_mono_family(v, vl));
    } else if (word_is(p, pl, "font")) {
        uint32_t i = 0, tl;
        const char *t;
        int bold = 0, ital = 0, got_size = 0;
        struct css_decl sz;
        memset(&sz, 0, sizeof sz);
        while (next_token(v, vl, &i, &t, &tl)) {
            if (word_is(t, tl, "bold") || word_is(t, tl, "bolder") || (tl == 3 && t[0] >= '6' && t[0] <= '9' &&
                t[1] == '0')) bold = 1;
            else if (word_is(t, tl, "italic") || word_is(t, tl, "oblique")) ital = 1;
            else if (!got_size && font_size(t, tl, &sz)) {
                got_size = 1;
                if (i < vl && v[i] == '/') { const char *lh; uint32_t ll; i++; (void)next_token(v, vl, &i, &lh, &ll); }
                break;                                      /* the family follows */
            }
        }
        if (got_size) {
            PUT(CSSP_WEIGHT, bold);
            PUT(CSSP_STYLE, ital);
            if (n_out < room) { sz.prop = CSSP_SIZE; sz.important = imp; out[n_out++] = sz; }
            PUT(CSSP_MONO, is_mono_family(v + i, vl - i));
        }
    } else if (word_is(p, pl, "text-decoration") || word_is(p, pl, "text-decoration-line")) {
        if (contains_ci(v, vl, "underline")) PUT(CSSP_DECO, CSS_DECO_UNDERLINE);
        else if (contains_ci(v, vl, "line-through")) PUT(CSSP_DECO, CSS_DECO_STRIKE);
        else if (contains_ci(v, vl, "none")) PUT(CSSP_DECO, CSS_DECO_NONE);
    } else if (word_is(p, pl, "text-align")) {
        if (word_is(v, vl, "center") || word_is(v, vl, "-webkit-center")) PUT(CSSP_ALIGN, CSS_ALIGN_CENTER);
        else if (word_is(v, vl, "right") || word_is(v, vl, "end")) PUT(CSSP_ALIGN, CSS_ALIGN_RIGHT);
        else PUT(CSSP_ALIGN, CSS_ALIGN_LEFT);
    } else if (word_is(p, pl, "display")) {
        if (word_is(v, vl, "none")) PUT(CSSP_DISPLAY, CSS_DISPLAY_NONE);
        else if (word_is(v, vl, "list-item")) PUT(CSSP_DISPLAY, CSS_DISPLAY_LISTITEM);
        else if (contains_ci(v, vl, "flex")) PUT(CSSP_DISPLAY, CSS_DISPLAY_FLEX);
        else if (contains_ci(v, vl, "grid")) PUT(CSSP_DISPLAY, CSS_DISPLAY_GRID);
        else if (word_is(v, vl, "table-cell")) PUT(CSSP_DISPLAY, CSS_DISPLAY_CELL);
        else if (word_is(v, vl, "table-row")) PUT(CSSP_DISPLAY, CSS_DISPLAY_ROW);
        else if (word_is(v, vl, "table")) PUT(CSSP_DISPLAY, CSS_DISPLAY_TABLE);
        else if (contains_ci(v, vl, "inline") || word_is(v, vl, "contents"))
            PUT(CSSP_DISPLAY, CSS_DISPLAY_INLINE);
        else PUT(CSSP_DISPLAY, CSS_DISPLAY_BLOCK);
    } else if (word_is(p, pl, "visibility")) {
        PUT(CSSP_VISIBILITY, word_is(v, vl, "hidden") || word_is(v, vl, "collapse"));
    } else if (word_is(p, pl, "white-space")) {
        PUT(CSSP_WHITESPACE, word_is(v, vl, "pre") || word_is(v, vl, "pre-wrap") || word_is(v, vl, "break-spaces"));
    } else if (word_is(p, pl, "list-style-type") || word_is(p, pl, "list-style")) {
        PUT(CSSP_LISTSTYLE, contains_ci(v, vl, "none"));
    } else {
        n_out = box_decl(p, pl, v, vl, imp, out, room);
    }
#undef PUT
    return n_out;
}

/* A declaration block ("a: b; c: d"): into out[], returns the count. */
static int decl_block(const char *s, uint32_t n, struct css_decl *out, int room)
{
    int got = 0;
    uint32_t i = 0;
    while (i < n && got < room) {
        uint32_t st = i;
        int depth = 0;
        char q = 0;
        while (i < n && (q || depth || s[i] != ';')) {
            if (q) { if (s[i] == q) q = 0; }
            else if (s[i] == '"' || s[i] == '\'') q = s[i];
            else if (s[i] == '(') depth++;
            else if (s[i] == ')' && depth) depth--;
            i++;
        }
        got += one_decl(s + st, i - st, out + got, room - got);
        if (i < n) i++;
    }
    return got;
}

/* ------------------------------------------------------------- selectors */

static void copy_ident(char *dst, uint32_t cap, const char *s, uint32_t n)
{
    uint32_t k = 0;
    for (; k < n && k + 1 < cap; k++) dst[k] = lc(s[k]);
    dst[k] = 0;
}

/* One complex selector ("div.a > p") into parts[]; 0 if unsupported. */
static int parse_selector(const char *s, uint32_t n, struct css_compound *parts, int *nparts, uint32_t *spec)
{
    uint32_t i = 0;
    int np = 0;
    uint32_t ids = 0, cls = 0, types = 0;
    uint8_t comb = 0;
    trim(&s, &n);
    if (!n) return 0;
    while (i < n) {
        if (np >= CSS_PARTS_MAX) return 0;
        struct css_compound *c = &parts[np];
        memset(c, 0, sizeof *c);
        c->comb = comb;
        int any = 0;
        while (i < n && !is_ws(s[i]) && s[i] != '>') {
            char ch = s[i];
            if (ch == '*') { i++; any = 1; continue; }
            if (ch == '#' || ch == '.') {
                uint32_t b = ++i;
                while (i < n && is_ident(s[i])) i++;
                if (i == b) return 0;
                if (ch == '#') { copy_ident(c->id, sizeof c->id, s + b, i - b); ids++; }
                else {
                    if (c->ncls >= CSS_CLASSES_MAX) return 0;
                    copy_ident(c->cls[c->ncls++], sizeof c->cls[0], s + b, i - b);
                    cls++;
                }
                any = 1;
                continue;
            }
            if (ch == ':') {
                uint32_t b = ++i;
                if (i < n && s[i] == ':') return 0;              /* ::before and friends */
                while (i < n && is_ident(s[i])) i++;
                if (word_is(s + b, i - b, "link") || word_is(s + b, i - b, "visited")) {
                    c->link = 1;
                    cls++;
                    any = 1;
                    continue;
                }
                return 0;                                          /* :hover, :nth-child()... */
            }
            if (is_ident(ch)) {
                uint32_t b = i;
                while (i < n && is_ident(s[i])) i++;
                copy_ident(c->tag, sizeof c->tag, s + b, i - b);
                types++;
                any = 1;
                continue;
            }
            return 0;                                              /* [attr], +, ~ ... */
        }
        if (!any) return 0;
        np++;
        /* the combinator to the next compound */
        while (i < n && is_ws(s[i])) i++;
        comb = 1;
        if (i < n && s[i] == '>') { comb = 2; i++; while (i < n && is_ws(s[i])) i++; }
    }
    *nparts = np;
    *spec = (ids > 255 ? 255 : ids) << 16 | (cls > 255 ? 255 : cls) << 8 | (types > 255 ? 255 : types);
    return np > 0;
}

/* ------------------------------------------------------------- the sheet */

static void add_rules(struct css_sheet *sh, const char *sel, uint32_t sl, const char *body, uint32_t bl, int *oom)
{
    struct css_decl tmp[48];
    int nd = decl_block(body, bl, tmp, 48);
    if (nd <= 0) return;
    uint32_t i = 0;
    while (i < sl && !*oom) {
        uint32_t st = i;
        while (i < sl && sel[i] != ',') i++;
        struct css_compound parts[CSS_PARTS_MAX];
        int np = 0;
        uint32_t spec = 0;
        if (parse_selector(sel + st, i - st, parts, &np, &spec)) {
            if (grow((void **)&sh->rules, &sh->rules_cap, sh->nrules + 1, sizeof *sh->rules, RULES_MAX) ||
                grow((void **)&sh->parts, &sh->parts_cap, sh->nparts + (uint32_t)np, sizeof *sh->parts, PARTS_MAX) ||
                grow((void **)&sh->decls, &sh->decls_cap, sh->ndecls + (uint32_t)nd, sizeof *sh->decls, DECLS_MAX)) {
                *oom = 1;
                return;
            }
            struct css_rule *r = &sh->rules[sh->nrules];
            r->part_first = sh->nparts;
            r->nparts = (uint8_t)np;
            r->spec = spec;
            r->order = sh->nrules;
            r->decl_first = sh->ndecls;
            r->ndecl = (uint16_t)nd;
            memcpy(&sh->parts[sh->nparts], parts, (size_t)np * sizeof parts[0]);
            memcpy(&sh->decls[sh->ndecls], tmp, (size_t)nd * sizeof tmp[0]);
            sh->nparts += (uint32_t)np;
            sh->ndecls += (uint32_t)nd;
            sh->nrules++;
        }
        if (i < sl) i++;
    }
}

/* Index just past the block that starts at s[i] == '{' (nesting counted). */
static uint32_t skip_block(const char *s, uint32_t n, uint32_t i)
{
    int depth = 0;
    for (; i < n; i++) {
        if (s[i] == '{') depth++;
        else if (s[i] == '}' && --depth <= 0) return i + 1;
    }
    return n;
}

static void parse_rules(struct css_sheet *sh, const char *s, uint32_t n, int *oom, int nest)
{
    uint32_t i = 0;
    while (i < n && !*oom) {
        while (i < n && (is_ws(s[i]) || s[i] == ';' || s[i] == '}')) i++;
        if (i >= n) break;
        if (s[i] == '@') {
            uint32_t b = i + 1;
            while (i < n && s[i] != '{' && s[i] != ';') i++;
            int media = (i - b >= 5) && word_is(s + b, 5, "media");
            if (i >= n) break;
            if (s[i] == ';') { i++; continue; }                     /* @import, @charset */
            uint32_t end = skip_block(s, n, i);
            if (media && nest < 3) {
                const char *q = s + b + 5;
                uint32_t ql = i - b - 5;
                trim(&q, &ql);
                int want = !ql || contains_ci(q, ql, "screen") || contains_ci(q, ql, "all") ||
                           (!contains_ci(q, ql, "print") && !contains_ci(q, ql, "speech"));
                if (want) parse_rules(sh, s + i + 1, end > i + 2 ? end - i - 2 : 0, oom, nest + 1);
            }
            i = end;
            continue;
        }
        uint32_t ss = i;
        while (i < n && s[i] != '{' && s[i] != '}') i++;
        if (i >= n || s[i] == '}') { i++; continue; }              /* junk */
        uint32_t se = i;
        uint32_t end = skip_block(s, n, i);
        uint32_t bl = end > i + 2 ? end - i - 2 : 0;
        add_rules(sh, s + ss, se - ss, s + i + 1, bl, oom);
        i = end;
    }
}

int css_parse(struct css_sheet *sh, const char *text, uint32_t len)
{
    if (!text || !len) return 0;
    if (len > SHEET_MAX) len = SHEET_MAX;
    /* comments out first; also cut HTML comment markers some pages keep */
    char *t = kmalloc(len + 1);
    if (!t) return -ENOMEM;
    uint32_t o = 0;
    for (uint32_t i = 0; i < len; ) {
        if (i + 1 < len && text[i] == '/' && text[i + 1] == '*') {
            i += 2;
            while (i + 1 < len && !(text[i] == '*' && text[i + 1] == '/')) i++;
            i += 2;
            t[o++] = ' ';
            continue;
        }
        if (i + 3 < len && !strncmp(text + i, "<!--", 4)) { i += 4; continue; }
        if (i + 2 < len && !strncmp(text + i, "-->", 3)) { i += 3; continue; }
        t[o++] = text[i++];
    }
    t[o] = 0;
    int oom = 0;
    parse_rules(sh, t, o, &oom, 0);
    kfree(t);
    return oom ? -ENOMEM : 0;
}

void css_free(struct css_sheet *s)
{
    kfree(s->rules);
    kfree(s->parts);
    kfree(s->decls);
    memset(s, 0, sizeof *s);
}

/* ------------------------------------------------------------- matching */

static int has_class(const char *list, const char *c)
{
    uint32_t cl = (uint32_t)strlen(c);
    const char *p = list;
    while (p && *p) {
        while (*p && is_ws(*p)) p++;
        const char *b = p;
        while (*p && !is_ws(*p)) p++;
        if ((uint32_t)(p - b) == cl) {
            uint32_t k = 0;
            while (k < cl && lc(b[k]) == c[k]) k++;
            if (k == cl) return 1;
        }
    }
    return 0;
}

static int match_compound(const struct css_compound *c, const struct css_elem *e)
{
    if (c->tag[0] && strcmp(c->tag, e->tag)) return 0;
    if (c->id[0]) {
        uint32_t k = 0;
        const char *id = e->id ? e->id : "";
        while (c->id[k] && lc(id[k]) == c->id[k]) k++;
        if (c->id[k] || id[k]) return 0;
    }
    for (int i = 0; i < c->ncls; i++)
        if (!e->cls || !has_class(e->cls, c->cls[i])) return 0;
    if (c->link && !(e->has_href && !strcmp(e->tag, "a"))) return 0;
    return 1;
}

static int match_rule(const struct css_sheet *sh, const struct css_rule *r, const struct css_elem *anc, int nanc,
                      const struct css_elem *el)
{
    const struct css_compound *p = &sh->parts[r->part_first];
    int k = r->nparts - 1;
    if (!match_compound(&p[k], el)) return 0;
    int ai = nanc - 1;
    for (; k > 0; k--) {
        if (p[k].comb == 2) {
            if (ai < 0 || !match_compound(&p[k - 1], &anc[ai])) return 0;
            ai--;
        } else {
            while (ai >= 0 && !match_compound(&p[k - 1], &anc[ai])) ai--;
            if (ai < 0) return 0;
            ai--;
        }
    }
    return 1;
}

struct hit { uint64_t key; struct css_decl d; };

int css_cascade(const struct css_sheet *s, const struct css_elem *anc, int nanc, const struct css_elem *el,
                const char *inline_style, struct css_decl *out, int max)
{
    struct hit h[160];
    int nh = 0;
    for (uint32_t r = 0; s && r < s->nrules; r++) {
        const struct css_rule *ru = &s->rules[r];
        if (!match_rule(s, ru, anc, nanc, el)) continue;
        for (uint32_t k = 0; k < ru->ndecl && nh < (int)(sizeof h / sizeof h[0]); k++) {
            const struct css_decl *d = &s->decls[ru->decl_first + k];
            h[nh].key = (uint64_t)d->important << 60 | (uint64_t)ru->spec << 24 | (uint64_t)ru->order << 8 | k;
            h[nh].d = *d;
            nh++;
        }
    }
    if (inline_style && inline_style[0]) {
        struct css_decl tmp[32];
        int n = decl_block(inline_style, (uint32_t)strlen(inline_style), tmp, 32);
        for (int k = 0; k < n && nh < (int)(sizeof h / sizeof h[0]); k++) {
            h[nh].key = (uint64_t)tmp[k].important << 60 | (uint64_t)1 << 59 | (uint64_t)k;
            h[nh].d = tmp[k];
            nh++;
        }
    }
    for (int i = 1; i < nh; i++) {                               /* insertion sort, stable */
        struct hit x = h[i];
        int j = i - 1;
        while (j >= 0 && h[j].key > x.key) { h[j + 1] = h[j]; j--; }
        h[j + 1] = x;
    }
    int first = nh > max ? nh - max : 0;                           /* the last ones win */
    for (int i = first; i < nh; i++) out[i - first] = h[i].d;
    return nh - first;
}
