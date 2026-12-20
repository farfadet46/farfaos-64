/* ============================================================================
 * html.c -- small HTML engine for the FarfaOS browser (see desktop/html.h)
 *
 * Tolerant by design: unknown tags are ignored, unclosed inline tags close
 * at the end of their block, stray closing tags are dropped. Every buffer
 * grows from the heap with a hard cap, so a hostile page can only make the
 * engine stop early, never write out of bounds.
 * ============================================================================ */

#include "desktop/html.h"
#include "kernel/mm/heap.h"
#include "kernel/errno.h"
#include "libc/string.h"

#define POOL_MAX   (8u << 20)
#define RUNS_MAX   200000u
#define LINKS_MAX  4096u
#define FRAGS_MAX  400000u
#define STACK_MAX  48

#define SZ_BODY 15

/* ------------------------------------------------------------- utilities */

static char lc(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static int grow(void **buf, uint32_t *cap, uint32_t need, uint32_t elem, uint32_t max)
{
    if (need <= *cap) return 0;
    if (need > max) return -1;
    uint32_t nc = *cap ? *cap : 64;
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

int html_utf8_put(char *out, uint32_t cap, uint32_t cp)
{
    char b[4];
    int n;
    if (cp == 0 || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) cp = 0xFFFD;
    if (cp < 0x80) { b[0] = (char)cp; n = 1; }
    else if (cp < 0x800) { b[0] = (char)(0xC0 | (cp >> 6)); b[1] = (char)(0x80 | (cp & 0x3F)); n = 2; }
    else if (cp < 0x10000) {
        b[0] = (char)(0xE0 | (cp >> 12)); b[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        b[2] = (char)(0x80 | (cp & 0x3F)); n = 3;
    } else {
        b[0] = (char)(0xF0 | (cp >> 18)); b[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        b[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); b[3] = (char)(0x80 | (cp & 0x3F)); n = 4;
    }
    if ((uint32_t)n >= cap) return 0;
    memcpy(out, b, (size_t)n);
    return n;
}

/* Windows-1252 0x80..0x9F */
static const uint16_t cp1252[32] = {
    0x20AC, 0xFFFD, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039,
    0x0152, 0xFFFD, 0x017D, 0xFFFD, 0xFFFD, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0xFFFD, 0x017E, 0x0178 };

char *html_latin1_to_utf8(const char *src, uint32_t len, uint32_t *out_len)
{
    if (len > POOL_MAX) len = POOL_MAX;
    char *o = kmalloc((size_t)len * 3 + 1);
    if (!o) return NULL;
    uint32_t n = 0;
    for (uint32_t i = 0; i < len; i++) {
        uint8_t c = (uint8_t)src[i];
        uint32_t cp = c >= 0x80 && c < 0xA0 ? cp1252[c - 0x80] : c;
        if (cp < 0x80) o[n++] = (char)cp;
        else n += (uint32_t)html_utf8_put(o + n, 5, cp);
    }
    o[n] = 0;
    if (out_len) *out_len = n;
    return o;
}

static int find_ci(const char *s, uint32_t len, const char *needle)
{
    uint32_t nl = (uint32_t)strlen(needle);
    for (uint32_t i = 0; i + nl <= len; i++) {
        uint32_t k = 0;
        while (k < nl && lc(s[i + k]) == needle[k]) k++;
        if (k == nl) return (int)i;
    }
    return -1;
}

int html_is_latin1(const char *ct, const char *src, uint32_t len)
{
    static const char *names[] = { "iso-8859-1", "iso-8859-15", "windows-1252", "latin1" };
    if (ct) {
        uint32_t cl = (uint32_t)strlen(ct);
        for (unsigned i = 0; i < 4; i++) if (find_ci(ct, cl, names[i]) >= 0) return 1;
        if (find_ci(ct, cl, "utf-8") >= 0) return 0;
    }
    uint32_t head = len < 2048 ? len : 2048;
    int cs = find_ci(src, head, "charset=");
    if (cs < 0) return 0;
    const char *p = src + cs + 8;
    uint32_t rest = head - (uint32_t)cs - 8;
    if (rest && (*p == '"' || *p == '\'')) { p++; rest--; }
    for (unsigned i = 0; i < 4; i++) {
        uint32_t nl = (uint32_t)strlen(names[i]);
        if (rest >= nl) {
            uint32_t k = 0;
            while (k < nl && lc(p[k]) == names[i][k]) k++;
            if (k == nl) return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------- the parser */

struct style { uint8_t flags, size, pre; int16_t link; uint8_t tag; };

struct parser {
    struct html_doc *d;
    struct style st[STACK_MAX];
    int depth;
    int pending_space;        /* collapse: a space is owed before the next word */
    int at_line_start;
    int indent;
    int list_kind[16];        /* 0 = ul, else next number for ol */
    int list_depth;
    int center;
    int oom;
};

static struct style *cur(struct parser *p) { return &p->st[p->depth]; }

static void add_run(struct parser *p, uint8_t type, int16_t value, uint32_t off, uint32_t len)
{
    struct html_doc *d = p->d;
    if (p->oom) return;
    if (grow((void **)&d->runs, &d->runs_cap, d->nruns + 1, sizeof *d->runs, RUNS_MAX)) { p->oom = 1; return; }
    struct html_run *r = &d->runs[d->nruns++];
    struct style *s = cur(p);
    r->type = type; r->flags = s->flags; r->size = s->size; r->pre = s->pre; r->link = s->link;
    r->value = value; r->off = off; r->len = len;
    r->img = -1;
}

static uint32_t pool_add(struct parser *p, const char *s, uint32_t n)
{
    struct html_doc *d = p->d;
    if (p->oom) return 0;
    if (grow((void **)&d->pool, &d->pool_cap, d->pool_len + n + 1, 1, POOL_MAX)) { p->oom = 1; return 0; }
    memcpy(d->pool + d->pool_len, s, n);
    uint32_t o = d->pool_len;
    d->pool_len += n;
    d->pool[d->pool_len] = 0;
    return o;
}

/* Append text to the last text run if it has the same style, else start one. */
static void emit_text(struct parser *p, const char *s, uint32_t n)
{
    if (!n) return;
    struct html_doc *d = p->d;
    struct style *st = cur(p);
    struct html_run *last = d->nruns ? &d->runs[d->nruns - 1] : NULL;
    uint32_t off = pool_add(p, s, n);
    if (p->oom) return;
    if (last && last->type == HR_TEXT && last->flags == st->flags && last->size == st->size &&
        last->pre == st->pre && last->link == st->link && last->off + last->len == off)
        last->len += n;
    else
        add_run(p, HR_TEXT, 0, off, n);
    p->at_line_start = 0;
}

static void block_break(struct parser *p, int gap)
{
    p->pending_space = 0;
    struct html_doc *d = p->d;
    if (d->nruns && d->runs[d->nruns - 1].type == HR_PARA) {
        if (d->runs[d->nruns - 1].value < gap) d->runs[d->nruns - 1].value = (int16_t)gap;
    } else if (d->nruns) {
        add_run(p, HR_PARA, (int16_t)gap, 0, 0);
    }
    p->at_line_start = 1;
}

static void line_break(struct parser *p)
{
    p->pending_space = 0;
    add_run(p, HR_BREAK, 0, 0, 0);
    p->at_line_start = 1;
}

/* Text between tags: decode entities, collapse whitespace unless pre. */
static uint32_t decode_entity(const char *s, uint32_t n, uint32_t *cp);

static void text_chunk(struct parser *p, const char *s, uint32_t n)
{
    char buf[512];
    uint32_t bl = 0;
    int pre = cur(p)->pre;
    for (uint32_t i = 0; i < n; ) {
        if (bl > sizeof buf - 8) { emit_text(p, buf, bl); bl = 0; }
        char c = s[i];
        if (!pre && (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f')) {
            if (!p->at_line_start || bl) p->pending_space = 1;
            i++;
            continue;
        }
        if (pre && c == '\r') { i++; continue; }
        if (pre && c == '\n') {
            if (bl) { emit_text(p, buf, bl); bl = 0; }
            line_break(p);
            i++;
            continue;
        }
        if (p->pending_space) { buf[bl++] = ' '; p->pending_space = 0; }
        if (c == '&') {
            uint32_t cp;
            uint32_t used = decode_entity(s + i, n - i, &cp);
            if (used) {
                if (cp == 0xA0) buf[bl++] = ' ';             /* &nbsp; */
                else bl += (uint32_t)html_utf8_put(buf + bl, (uint32_t)(sizeof buf - bl), cp);
                i += used;
                continue;
            }
        }
        if (pre && c == '\t') { memcpy(buf + bl, "    ", 4); bl += 4; i++; continue; }
        buf[bl++] = c;
        i++;
    }
    if (bl) emit_text(p, buf, bl);
}

static const struct { const char *n; uint16_t cp; } entities[] = {
    {"amp",'&'},{"lt",'<'},{"gt",'>'},{"quot",'"'},{"apos",'\''},{"nbsp",0xA0},
    {"eacute",0xE9},{"egrave",0xE8},{"ecirc",0xEA},{"euml",0xEB},{"agrave",0xE0},{"acirc",0xE2},
    {"auml",0xE4},{"ccedil",0xE7},{"icirc",0xEE},{"iuml",0xEF},{"ocirc",0xF4},{"ouml",0xF6},
    {"ugrave",0xF9},{"ucirc",0xFB},{"uuml",0xFC},{"Eacute",0xC9},{"Egrave",0xC8},{"Agrave",0xC0},
    {"Ccedil",0xC7},{"oelig",0x153},{"aelig",0xE6},{"szlig",0xDF},{"ntilde",0xF1},{"aacute",0xE1},
    {"iacute",0xED},{"oacute",0xF3},{"uacute",0xFA},{"laquo",0xAB},{"raquo",0xBB},{"copy",0xA9},
    {"reg",0xAE},{"trade",0x2122},{"deg",0xB0},{"hellip",0x2026},{"mdash",0x2014},{"ndash",0x2013},
    {"lsquo",0x2018},{"rsquo",0x2019},{"ldquo",0x201C},{"rdquo",0x201D},{"bull",0x2022},
    {"middot",0xB7},{"euro",0x20AC},{"pound",0xA3},{"times",0xD7},{"divide",0xF7},{"sect",0xA7},
    {"para",0xB6},{"rarr",0x2192},{"larr",0x2190},{"uarr",0x2191},{"darr",0x2193},{"shy",0x00AD},
};

static uint32_t decode_entity(const char *s, uint32_t n, uint32_t *cp)
{
    if (n < 3 || s[0] != '&') return 0;
    uint32_t i = 1;
    if (s[1] == '#') {
        uint32_t v = 0, digits = 0;
        int hex = (n > 2 && (s[2] == 'x' || s[2] == 'X'));
        i = hex ? 3 : 2;
        while (i < n && digits < 8) {
            char c = s[i];
            int d = (c >= '0' && c <= '9') ? c - '0' :
                    (hex && lc(c) >= 'a' && lc(c) <= 'f') ? lc(c) - 'a' + 10 : -1;
            if (d < 0) break;
            v = v * (hex ? 16u : 10u) + (uint32_t)d;
            digits++; i++;
        }
        if (!digits) return 0;
        if (i < n && s[i] == ';') i++;
        if (v >= 0x80 && v < 0xA0) v = cp1252[v - 0x80];
        *cp = v;
        return i;
    }
    while (i < n && i < 10 && ((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z'))) i++;
    uint32_t nl = i - 1;
    for (unsigned k = 0; k < sizeof entities / sizeof entities[0]; k++) {
        if (strlen(entities[k].n) == nl && !strncmp(entities[k].n, s + 1, nl)) {
            *cp = entities[k].cp;
            if (i < n && s[i] == ';') i++;
            return i;
        }
    }
    return 0;
}

/* tags we know */
enum {
    T_OTHER, T_A, T_B, T_STRONG, T_I, T_EM, T_CODE, T_TT, T_KBD, T_SAMP, T_PRE, T_H1, T_H2, T_H3,
    T_H4, T_H5, T_H6, T_P, T_DIV, T_BR, T_HR, T_UL, T_OL, T_LI, T_BLOCKQUOTE, T_TABLE, T_TR, T_TD,
    T_TH, T_IMG, T_TITLE, T_SCRIPT, T_STYLE, T_HEAD, T_CENTER, T_SMALL, T_BIG, T_DL, T_DT, T_DD,
    T_SECTION, T_ARTICLE, T_HEADER, T_FOOTER, T_NAV, T_MAIN, T_FORM, T_FIGURE, T_FIGCAPTION,
    T_ASIDE, T_ADDRESS, T_NOSCRIPT, T_SVG, T_TEMPLATE, T_IFRAME, T_BUTTON, T_INPUT, T_SELECT,
    T_OPTION, T_TEXTAREA, T_CAPTION, T_LABEL, T_U, T_SPAN, T_FONT, T_BODY, T_HTML, T_MENU,
};
static const char *const tag_names[] = {
    "", "a", "b", "strong", "i", "em", "code", "tt", "kbd", "samp", "pre", "h1", "h2", "h3",
    "h4", "h5", "h6", "p", "div", "br", "hr", "ul", "ol", "li", "blockquote", "table", "tr", "td",
    "th", "img", "title", "script", "style", "head", "center", "small", "big", "dl", "dt", "dd",
    "section", "article", "header", "footer", "nav", "main", "form", "figure", "figcaption",
    "aside", "address", "noscript", "svg", "template", "iframe", "button", "input", "select",
    "option", "textarea", "caption", "label", "u", "span", "font", "body", "html", "menu",
};

static int tag_id(const char *s, uint32_t n)
{
    char b[12];
    if (n == 0 || n >= sizeof b) return T_OTHER;
    for (uint32_t i = 0; i < n; i++) b[i] = lc(s[i]);
    b[n] = 0;
    for (unsigned i = 1; i < sizeof tag_names / sizeof tag_names[0]; i++)
        if (!strcmp(b, tag_names[i])) return (int)i;
    return T_OTHER;
}

static int is_block(int t)
{
    switch (t) {
    case T_P: case T_DIV: case T_H1: case T_H2: case T_H3: case T_H4: case T_H5: case T_H6:
    case T_UL: case T_OL: case T_LI: case T_BLOCKQUOTE: case T_TABLE: case T_TR: case T_PRE:
    case T_DL: case T_DT: case T_DD: case T_SECTION: case T_ARTICLE: case T_HEADER: case T_FOOTER:
    case T_NAV: case T_MAIN: case T_FORM: case T_FIGURE: case T_FIGCAPTION: case T_ASIDE:
    case T_ADDRESS: case T_CENTER: case T_CAPTION: case T_MENU: case T_BODY:
        return 1;
    default:
        return 0;
    }
}

static int heading_size(int t)
{
    static const uint8_t sz[] = { 30, 24, 19, 17, 15, 14 };
    return sz[t - T_H1];
}

/* Value of attribute name in a tag's attribute text, copied into out. */
static int get_attr(const char *a, uint32_t n, const char *name, char *out, uint32_t cap)
{
    uint32_t nl = (uint32_t)strlen(name);
    uint32_t i = 0;
    while (i < n) {
        while (i < n && (a[i] == ' ' || a[i] == '\t' || a[i] == '\n' || a[i] == '\r' || a[i] == '/')) i++;
        uint32_t ks = i;
        while (i < n && a[i] != '=' && a[i] != ' ' && a[i] != '\t' && a[i] != '\n' && a[i] != '>') i++;
        uint32_t kl = i - ks;
        while (i < n && (a[i] == ' ' || a[i] == '\t')) i++;
        const char *v = NULL;
        uint32_t vl = 0;
        if (i < n && a[i] == '=') {
            i++;
            while (i < n && (a[i] == ' ' || a[i] == '\t')) i++;
            if (i < n && (a[i] == '"' || a[i] == '\'')) {
                char q = a[i++];
                v = a + i;
                while (i < n && a[i] != q) i++;
                vl = (uint32_t)(a + i - v);
                if (i < n) i++;
            } else {
                v = a + i;
                while (i < n && a[i] != ' ' && a[i] != '\t' && a[i] != '\n' && a[i] != '>') i++;
                vl = (uint32_t)(a + i - v);
            }
        }
        if (kl == nl) {
            uint32_t k = 0;
            while (k < nl && lc(a[ks + k]) == name[k]) k++;
            if (k == nl) {
                if (!v) { out[0] = 0; return 1; }
                /* decode entities in the value (&amp; in URLs) */
                uint32_t o = 0;
                for (uint32_t j = 0; j < vl && o + 5 < cap; ) {
                    uint32_t cp;
                    uint32_t used = v[j] == '&' ? decode_entity(v + j, vl - j, &cp) : 0;
                    if (used) { o += (uint32_t)html_utf8_put(out + o, cap - o, cp); j += used; }
                    else out[o++] = v[j++];
                }
                out[o] = 0;
                return 1;
            }
        }
        if (kl == 0 && i < n) i++;        /* junk: move on */
    }
    return 0;
}

static void push_style(struct parser *p, int tag)
{
    if (p->depth + 1 >= STACK_MAX) return;
    p->st[p->depth + 1] = p->st[p->depth];
    p->depth++;
    cur(p)->tag = (uint8_t)tag;
}

static void pop_style(struct parser *p, int tag)
{
    for (int i = p->depth; i > 0; i--)
        if (p->st[i].tag == tag) { p->depth = i - 1; return; }
}

#define IMGS_MAX 256

static int img_dup(char **slot, const char *s)
{
    uint32_t l = (uint32_t)strlen(s);
    char *c = kmalloc(l + 1);
    if (!c) return -1;
    memcpy(c, s, l + 1);
    *slot = c;
    return 0;
}

/* Register an <img>; returns its index or -1. */
static int add_img(struct parser *p, const char *src, const char *alt, int hw, int hh)
{
    struct html_doc *d = p->d;
    if (d->nimgs >= IMGS_MAX) return -1;
    if (d->nimgs >= d->imgs_cap) {
        /* All four arrays share one capacity: grow them together,
         * grow()-style (kmalloc + copy + kfree). */
        uint32_t nc = d->imgs_cap ? d->imgs_cap : 64;
        char **ni, **na;
        int32_t *nw, *nh;
        while (nc < d->nimgs + 1) nc *= 2;
        if (nc > IMGS_MAX) nc = IMGS_MAX;
        ni = kmalloc((size_t)nc * sizeof(char *));
        na = kmalloc((size_t)nc * sizeof(char *));
        nw = kmalloc((size_t)nc * sizeof(int32_t));
        nh = kmalloc((size_t)nc * sizeof(int32_t));
        if (!ni || !na || !nw || !nh) {
            kfree(ni); kfree(na); kfree(nw); kfree(nh);
            return -1;
        }
        if (d->imgs_cap) {
            memcpy(ni, d->imgs, (size_t)d->imgs_cap * sizeof(char *));
            memcpy(na, d->img_alts, (size_t)d->imgs_cap * sizeof(char *));
            memcpy(nw, d->img_hint_w, (size_t)d->imgs_cap * sizeof(int32_t));
            memcpy(nh, d->img_hint_h, (size_t)d->imgs_cap * sizeof(int32_t));
        }
        kfree(d->imgs); kfree(d->img_alts);
        kfree(d->img_hint_w); kfree(d->img_hint_h);
        d->imgs = ni; d->img_alts = na; d->img_hint_w = nw; d->img_hint_h = nh;
        d->imgs_cap = nc;
    }
    d->imgs[d->nimgs] = NULL;
    d->img_alts[d->nimgs] = NULL;
    if (img_dup(&d->imgs[d->nimgs], src) || img_dup(&d->img_alts[d->nimgs], alt ? alt : "")) {
        if (d->imgs[d->nimgs]) kfree(d->imgs[d->nimgs]);
        d->imgs[d->nimgs] = NULL;
        return -1;
    }
    d->img_hint_w[d->nimgs] = hw;
    d->img_hint_h[d->nimgs] = hh;
    return (int)d->nimgs++;
}

/* Leading integer of a width/height attribute ("640", "640px"); 0 = none. */
static int img_attr_int(const char *attrs, uint32_t an, const char *name)
{
    char v[32];
    int n = 0;
    if (!get_attr(attrs, an, name, v, sizeof v)) return 0;
    for (int i = 0; v[i] >= '0' && v[i] <= '9'; i++) {
        n = n * 10 + (v[i] - '0');
        if (n > 8192) return 8192;
    }
    return n;
}

static void add_link(struct parser *p, const char *href)
{
    struct html_doc *d = p->d;
    if (d->nlinks >= LINKS_MAX) return;
    if (grow((void **)&d->links, &d->links_cap, d->nlinks + 1, sizeof(char *), LINKS_MAX)) return;
    uint32_t l = (uint32_t)strlen(href);
    char *c = kmalloc(l + 1);
    if (!c) return;
    memcpy(c, href, l + 1);
    d->links[d->nlinks] = c;
    cur(p)->link = (int16_t)d->nlinks;
    cur(p)->flags |= HF_LINK;
    d->nlinks++;
}

static void mark(struct parser *p, const char *s)
{
    uint32_t off = pool_add(p, s, (uint32_t)strlen(s));
    uint8_t f = cur(p)->flags;
    cur(p)->flags = (uint8_t)((f & ~HF_LINK) | HF_MARK);
    int16_t l = cur(p)->link;
    cur(p)->link = -1;
    add_run(p, HR_MARK, 0, off, (uint32_t)strlen(s));
    cur(p)->flags = f;
    cur(p)->link = l;
}

static void open_tag(struct parser *p, int t, const char *attrs, uint32_t an, int self_close)
{
    char v[600];
    int sz = cur(p)->size;
    if (is_block(t)) block_break(p, (t >= T_H1 && t <= T_H6) ? sz : (t == T_P || t == T_PRE ||
                                    t == T_UL || t == T_OL || t == T_BLOCKQUOTE || t == T_TABLE) ? sz * 2 / 3 : 0);
    switch (t) {
    case T_BR: line_break(p); return;
    case T_HR: block_break(p, 6); add_run(p, HR_RULE, 0, 0, 0); block_break(p, 6); return;
    case T_IMG: {
        char srcv[600];
        if (get_attr(attrs, an, "src", srcv, sizeof srcv) && srcv[0]) {
            char altv[256];
            uint32_t before;
            int idx;
            if (!get_attr(attrs, an, "alt", altv, sizeof altv)) altv[0] = 0;
            block_break(p, 4);
            idx = add_img(p, srcv, altv, img_attr_int(attrs, an, "width"),
                          img_attr_int(attrs, an, "height"));
            if (idx >= 0) {
                before = p->d->nruns;
                add_run(p, HR_IMAGE, 0, 0, 0);
                if (p->d->nruns > before)
                    p->d->runs[p->d->nruns - 1].img = (int16_t)idx;
            }
            block_break(p, 4);
            return;
        }
        if (get_attr(attrs, an, "alt", v, sizeof v) && v[0]) {
            push_style(p, T_IMG);
            cur(p)->flags |= HF_DIM;
            if (p->pending_space) { emit_text(p, " ", 1); p->pending_space = 0; }
            emit_text(p, "[", 1);
            text_chunk(p, v, (uint32_t)strlen(v));
            emit_text(p, "]", 1);
            pop_style(p, T_IMG);
        }
        return;
    }
    case T_INPUT:
        if (get_attr(attrs, an, "type", v, sizeof v) && (!strcmp(v, "submit") || !strcmp(v, "button")) &&
            get_attr(attrs, an, "value", v, sizeof v) && v[0]) {
            push_style(p, T_INPUT);
            cur(p)->flags |= HF_DIM;
            emit_text(p, "[", 1);
            text_chunk(p, v, (uint32_t)strlen(v));
            emit_text(p, "]", 1);
            pop_style(p, T_INPUT);
        }
        return;
    default: break;
    }
    if (self_close) return;
    switch (t) {
    case T_A:
        push_style(p, T_A);
        if (get_attr(attrs, an, "href", v, sizeof v) && v[0] && v[0] != '#' &&
            strncmp(v, "javascript:", 11) != 0)
            add_link(p, v);
        return;
    case T_B: case T_STRONG: case T_TH: case T_DT:
        if (t == T_TH && !p->at_line_start) { emit_text(p, "   ", 3); p->pending_space = 0; }
        push_style(p, t); cur(p)->flags |= HF_BOLD;
        return;
    case T_I: case T_EM: case T_ADDRESS: case T_CAPTION: case T_FIGCAPTION:
        push_style(p, t); cur(p)->flags |= HF_ITALIC; return;
    case T_CODE: case T_TT: case T_KBD: case T_SAMP:
        push_style(p, t); cur(p)->flags |= HF_MONO; return;
    case T_PRE:
        push_style(p, t); cur(p)->flags |= HF_MONO; cur(p)->pre = 1; cur(p)->size = 13;
        p->at_line_start = 1;
        return;
    case T_H1: case T_H2: case T_H3: case T_H4: case T_H5: case T_H6:
        push_style(p, t); cur(p)->flags |= HF_BOLD; cur(p)->size = (uint8_t)heading_size(t); return;
    case T_SMALL: push_style(p, t); if (cur(p)->size > 12) cur(p)->size -= 2; return;
    case T_BIG: push_style(p, t); cur(p)->size += 3; return;
    case T_CENTER:
        push_style(p, t); p->center++; add_run(p, HR_CENTER, 1, 0, 0); return;
    case T_UL: case T_OL: case T_MENU:
        push_style(p, t);
        if (p->list_depth < 15) p->list_kind[++p->list_depth] = (t == T_OL) ? 1 : 0;
        p->indent++;
        add_run(p, HR_INDENT, (int16_t)p->indent, 0, 0);
        return;
    case T_BLOCKQUOTE: case T_DD:
        push_style(p, t); p->indent++; add_run(p, HR_INDENT, (int16_t)p->indent, 0, 0); return;
    case T_LI: {
        char m[16];
        int k = p->list_kind[p->list_depth];
        if (k > 0) {
            int n = k, o = 0;
            char t2[8]; int tl = 0;
            do { t2[tl++] = (char)('0' + n % 10); n /= 10; } while (n && tl < 6);
            while (tl) m[o++] = t2[--tl];
            m[o++] = '.'; m[o] = 0;
            p->list_kind[p->list_depth]++;
        } else {
            memcpy(m, "\xe2\x80\xa2", 4);                 /* • */
        }
        mark(p, m);
        p->at_line_start = 1;
        return;
    }
    default:
        if (t == T_P || t == T_DIV) {
            if (get_attr(attrs, an, "align", v, sizeof v) && !strcmp(v, "center")) {
                push_style(p, t); p->center++; add_run(p, HR_CENTER, 1, 0, 0);
            }
        }
        if (t == T_TD) { if (!p->at_line_start) emit_text(p, "   ", 3); p->pending_space = 0; }
        return;
    }
}

static void close_tag(struct parser *p, int t)
{
    switch (t) {
    case T_UL: case T_OL: case T_MENU:
        if (p->list_depth > 0) p->list_depth--;
        /* fallthrough */
    case T_BLOCKQUOTE: case T_DD:
        if (p->indent > 0) p->indent--;
        block_break(p, 0);
        add_run(p, HR_INDENT, (int16_t)p->indent, 0, 0);
        pop_style(p, t);
        block_break(p, (t == T_UL || t == T_OL) ? cur(p)->size * 2 / 3 : 0);
        return;
    case T_CENTER:
        block_break(p, 0);
        if (p->center > 0) p->center--;
        add_run(p, HR_CENTER, (int16_t)(p->center > 0), 0, 0);
        pop_style(p, t);
        return;
    case T_P: case T_DIV: {
        int had_center = 0;
        for (int i = p->depth; i > 0; i--) if (p->st[i].tag == t) { had_center = 1; break; }
        block_break(p, t == T_P ? cur(p)->size * 2 / 3 : 0);
        if (had_center && p->center > 0) {
            p->center--;
            add_run(p, HR_CENTER, (int16_t)(p->center > 0), 0, 0);
            pop_style(p, t);
        }
        return;
    }
    default:
        break;
    }
    if (is_block(t)) block_break(p, (t >= T_H1 && t <= T_H6) ? cur(p)->size / 2 :
                                    (t == T_PRE || t == T_TABLE) ? cur(p)->size * 2 / 3 : 0);
    pop_style(p, t);
    if (is_block(t)) p->at_line_start = 1;
}

/* Skip to the matching </name> (case-insensitive); returns the new index. */
static uint32_t skip_raw(const char *s, uint32_t n, uint32_t i, const char *name, uint32_t *body_end)
{
    uint32_t nl = (uint32_t)strlen(name);
    for (; i + nl + 2 < n; i++) {
        if (s[i] == '<' && s[i + 1] == '/') {
            uint32_t k = 0;
            while (k < nl && lc(s[i + 2 + k]) == name[k]) k++;
            if (k == nl) {
                *body_end = i;
                while (i < n && s[i] != '>') i++;
                return i < n ? i + 1 : n;
            }
        }
    }
    *body_end = n;
    return n;
}

int html_parse(struct html_doc *d, const char *s, uint32_t n, int plain)
{
    memset(d, 0, sizeof *d);
    struct parser *p = kmalloc_zeroed(sizeof *p);
    if (!p) return -ENOMEM;
    p->d = d;
    p->st[0].size = SZ_BODY;
    p->st[0].link = -1;
    p->at_line_start = 1;
    if (plain) {
        p->st[0].pre = 1; p->st[0].flags = HF_MONO; p->st[0].size = 13;
        text_chunk(p, s, n);
        int oom = p->oom;
        kfree(p);
        return oom ? -ENOMEM : 0;
    }
    uint32_t i = 0, text_start = 0;
    while (i < n && !p->oom) {
        if (s[i] != '<') { i++; continue; }
        if (i > text_start) text_chunk(p, s + text_start, i - text_start);
        if (i + 4 <= n && !strncmp(s + i, "<!--", 4)) {               /* comment */
            uint32_t j = i + 4;
            while (j + 3 <= n && strncmp(s + j, "-->", 3)) j++;
            i = j + 3 <= n ? j + 3 : n;
            text_start = i;
            continue;
        }
        uint32_t j = i + 1;
        int closing = 0;
        if (j < n && s[j] == '/') { closing = 1; j++; }
        if (j >= n || !((s[j] >= 'a' && s[j] <= 'z') || (s[j] >= 'A' && s[j] <= 'Z') || s[j] == '!' || s[j] == '?')) {
            text_chunk(p, "<", 1);                                  /* a lone '<' is text */
            i++;
            text_start = i;
            continue;
        }
        uint32_t ns = j;
        while (j < n && s[j] != '>' && s[j] != ' ' && s[j] != '/' && s[j] != '\t' && s[j] != '\n' && s[j] != '\r') j++;
        int t = tag_id(s + ns, j - ns);
        uint32_t as = j;
        char q = 0;
        while (j < n && (q || s[j] != '>')) {                        /* end of tag, quotes respected */
            if (q) { if (s[j] == q) q = 0; }
            else if (s[j] == '"' || s[j] == '\'') q = s[j];
            j++;
        }
        uint32_t ae = j;
        int self_close = ae > as && s[ae - 1] == '/';
        i = j < n ? j + 1 : n;
        text_start = i;
        if (closing) { close_tag(p, t); continue; }
        if (t == T_SCRIPT || t == T_STYLE || t == T_SVG || t == T_TEMPLATE || t == T_IFRAME ||
            t == T_TITLE || t == T_TEXTAREA || t == T_SELECT) {
            if (self_close) continue;
            uint32_t body_end;
            uint32_t ni = skip_raw(s, n, i, tag_names[t], &body_end);
            if (t == T_TITLE && !d->title[0]) {                      /* collapse spaces, decode */
                uint32_t o = 0;
                int sp = 0;
                for (uint32_t k = i; k < body_end && o + 6 < sizeof d->title; k++) {
                    char c = s[k];
                    if (c == ' ' || c == '\n' || c == '\r' || c == '\t') { sp = o > 0; continue; }
                    if (sp) { d->title[o++] = ' '; sp = 0; }
                    uint32_t cp;
                    uint32_t used = c == '&' ? decode_entity(s + k, body_end - k, &cp) : 0;
                        if (used) {
                            o += (uint32_t)html_utf8_put(d->title + o,
                                                         (uint32_t)(sizeof d->title - o), cp);
                            k += used - 1;
                        }
                    else d->title[o++] = c;
                }
                d->title[o] = 0;
            } else if (t == T_TEXTAREA) {
                text_chunk(p, s + i, body_end - i);
            }
            i = ni;
            text_start = i;
            continue;
        }
        if (t == T_HEAD) {                                           /* keep <title>, skip the rest */
            uint32_t body_end;
            uint32_t ni = skip_raw(s, n, i, "head", &body_end);
            int ti = find_ci(s + i, body_end - i, "<title");
            if (ti >= 0) {
                uint32_t k = i + (uint32_t)ti;
                while (k < body_end && s[k] != '>') k++;
                uint32_t te;
                (void)skip_raw(s, body_end, k + 1, "title", &te);
                uint32_t o = 0;
                int sp = 0;
                for (uint32_t m = k + 1; m < te && o + 6 < sizeof d->title; m++) {
                    char c = s[m];
                    if (c == ' ' || c == '\n' || c == '\r' || c == '\t') { sp = o > 0; continue; }
                    if (sp) { d->title[o++] = ' '; sp = 0; }
                    uint32_t cp;
                    uint32_t used = c == '&' ? decode_entity(s + m, te - m, &cp) : 0;
                        if (used) {
                            o += (uint32_t)html_utf8_put(d->title + o,
                                                         (uint32_t)(sizeof d->title - o), cp);
                            m += used - 1;
                        }
                    else d->title[o++] = c;
                }
                d->title[o] = 0;
            }
            i = ni;
            text_start = i;
            continue;
        }
        if (s[ns] == '!' || s[ns] == '?') continue;                  /* doctype, processing instr. */
        open_tag(p, t, s + as, ae - as, self_close);
    }
    if (i > text_start && !p->oom) text_chunk(p, s + text_start, i - text_start);
    int oom = p->oom;
    kfree(p);
    return oom && !d->nruns ? -ENOMEM : 0;
}

void html_free(struct html_doc *d)
{
    for (uint32_t i = 0; i < d->nlinks; i++) kfree(d->links[i]);
    kfree(d->links);
    for (uint32_t i = 0; i < d->nimgs; i++) { kfree(d->imgs[i]); kfree(d->img_alts[i]); }
    kfree(d->imgs);
    kfree(d->img_alts);
    kfree(d->img_hint_w);
    kfree(d->img_hint_h);
    kfree(d->pool);
    kfree(d->runs);
    kfree(d->frags);
    memset(d, 0, sizeof *d);
}

/* ------------------------------------------------------------- the layout */

#define INDENT_PX 28
#define MARGIN    16

struct lay {
    struct html_doc *d;
    html_measure_fn m;
    html_img_size_fn img_size;
    void *img_user;
    int32_t width, x, y, line_h, indent, line_first;
    int center;
    int oom;
};

static int32_t line_height(int size) { return size + size / 2 + 2; }

static void end_line(struct lay *l, int empty_too)
{
    struct html_doc *d = l->d;
    if ((uint32_t)l->line_first == d->nfrags && !empty_too) return;
    int32_t lh = l->line_h ? l->line_h : line_height(SZ_BODY);
    int32_t line_w = 0;
    for (uint32_t i = (uint32_t)l->line_first; i < d->nfrags; i++) {
        struct html_frag *f = &d->frags[i];
        if (f->flags & HF_RULE) continue;
        f->y = l->y + (lh - f->h);                       /* bottom-align on the line */
        if (f->x + f->w > line_w) line_w = f->x + f->w;
    }
    if (l->center && line_w < l->width - MARGIN) {
        int32_t shift = (l->width - MARGIN - line_w) / 2;
        for (uint32_t i = (uint32_t)l->line_first; i < d->nfrags; i++) d->frags[i].x += shift;
    }
    l->y += lh;
    l->x = MARGIN + l->indent * INDENT_PX;
    l->line_h = 0;
    l->line_first = (int32_t)d->nfrags;
}

static struct html_frag *new_frag(struct lay *l)
{
    struct html_doc *d = l->d;
        if (grow((void **)&d->frags, &d->frags_cap, d->nfrags + 1,
                 sizeof *d->frags, FRAGS_MAX)) {
            l->oom = 1;
            return NULL;
        }
    struct html_frag *f = &d->frags[d->nfrags++];
    memset(f, 0, sizeof *f);
    f->link = -1;
    f->img = -1;
    return f;
}

static void place(struct lay *l, const struct html_run *r, uint32_t off, uint32_t len, int32_t w)
{
    struct html_doc *d = l->d;
    int32_t h = line_height(r->size);
    struct html_frag *prev = d->nfrags > (uint32_t)l->line_first ? &d->frags[d->nfrags - 1] : NULL;
    if (prev && prev->off + prev->len == off && prev->flags == r->flags && prev->size == r->size &&
        prev->link == r->link && prev->x + prev->w == l->x) {
        prev->len += len;                                 /* extend the fragment on this line */
        prev->w = (uint16_t)(prev->w + w);
    } else {
        struct html_frag *f = new_frag(l);
        if (!f) return;
        f->x = l->x; f->w = (uint16_t)(w > 65535 ? 65535 : w); f->h = (uint16_t)h;
        f->size = r->size; f->flags = r->flags; f->link = r->link; f->off = off; f->len = len;
    }
    l->x += w;
    if (h > l->line_h) l->line_h = h;
}

static void lay_text(struct lay *l, const struct html_run *r)
{
    const char *t = l->d->pool + r->off;
    uint32_t i = 0;
    int32_t right = l->width - MARGIN;
    while (i < r->len && !l->oom) {
        uint32_t ws = i;
        /* one word, with the spaces in front of it */
        while (i < r->len && t[i] == ' ') i++;
        uint32_t wstart = i;
        while (i < r->len && t[i] != ' ') i++;
        uint32_t spaces = wstart - ws;
        int32_t sw = spaces ? l->m(t + ws, spaces, r->size, r->flags) : 0;
        int32_t ww = l->m(t + wstart, i - wstart, r->size, r->flags);
        int at_start = (uint32_t)l->line_first == l->d->nfrags;
        if (!r->pre && !at_start && l->x + sw + ww > right) {
            end_line(l, 0);
            sw = 0;
            ws = wstart;                                  /* drop the spaces at a wrap */
            at_start = 1;
        }
        if (at_start && !r->pre) { ws = wstart; sw = 0; }
        /* a word wider than the line: cut it by characters */
        if (!r->pre && ww > right - (MARGIN + l->indent * INDENT_PX) && i > wstart) {
            uint32_t k = wstart;
            while (k < i && !l->oom) {
                uint32_t e = k, fit = k;
                int32_t room = right - l->x;
                while (e < i) {
                    uint32_t nx = e + 1;
                    while (nx < i && ((unsigned char)t[nx] & 0xC0) == 0x80) nx++;
                    if (l->m(t + k, nx - k, r->size, r->flags) > room && fit > k) break;
                    fit = e = nx;
                }
                place(l, r, (uint32_t)(r->off + k), fit - k, l->m(t + k, fit - k, r->size, r->flags));
                k = fit;
                if (k < i) end_line(l, 0);
            }
            continue;
        }
        if (i > ws) place(l, r, r->off + ws, i - ws, sw + ww);
    }
}

int html_layout_ex(struct html_doc *d, int32_t width, html_measure_fn measure,
                       html_img_size_fn img_size, void *user)
{
    struct lay l;
    memset(&l, 0, sizeof l);
    l.d = d; l.m = measure; l.width = width < 200 ? 200 : width;
    l.img_size = img_size; l.img_user = user;
    l.x = MARGIN; l.y = MARGIN;
    d->nfrags = 0;
    for (uint32_t i = 0; i < d->nruns && !l.oom; i++) {
        const struct html_run *r = &d->runs[i];
        switch (r->type) {
        case HR_TEXT: lay_text(&l, r); break;
        case HR_BREAK: end_line(&l, 1); break;
        case HR_PARA:
            end_line(&l, 0);
            l.y += r->value;
            break;
        case HR_INDENT:
            end_line(&l, 0);
            l.indent = r->value > 12 ? 12 : r->value;
            l.x = MARGIN + l.indent * INDENT_PX;
            break;
        case HR_CENTER:
            end_line(&l, 0);
            l.center = r->value;
            break;
        case HR_RULE: {
            end_line(&l, 0);
            struct html_frag *f = new_frag(&l);
            if (f) {
                f->x = MARGIN + l.indent * INDENT_PX; f->y = l.y + 4;
                f->w = (uint16_t)(l.width - MARGIN - f->x); f->h = 1; f->flags = HF_RULE;
            }
            l.y += 9;
            l.line_first = (int32_t)d->nfrags;
            break;
        }
        case HR_IMAGE: {
            int32_t left = MARGIN + l.indent * INDENT_PX;
            int32_t avail = l.width - MARGIN - left;
            int32_t iw = 0, ih = 0;
            end_line(&l, 0);
            if (r->img >= 0 && (uint32_t)r->img < d->nimgs) {
                if (l.img_size) l.img_size(l.img_user, r->img, &iw, &ih);
                if ((iw <= 0 || ih <= 0) && d->img_hint_w && d->img_hint_w[r->img] > 0) {
                    iw = d->img_hint_w[r->img];
                    ih = d->img_hint_h[r->img];
                }
            }
            if (iw <= 0) iw = 320;
            if (ih <= 0) ih = iw * 3 / 4;
            if (avail < 16) avail = 16;
            if (iw > avail) { ih = ih * avail / iw; iw = avail; }
            if (iw < 16) iw = 16;
            if (ih < 16) ih = 16;
            {
                struct html_frag *f = new_frag(&l);
                if (f) {
                    f->x = l.center ? left + (avail - iw) / 2 : left;
                    f->y = l.y + 4;
                    f->w = (uint16_t)(iw > 65535 ? 65535 : iw);
                    f->h = (uint16_t)(ih > 65535 ? 65535 : ih);
                    f->flags = HF_IMAGE;
                    f->link = r->link;
                    f->img = r->img;
                    f->size = r->size;
                }
            }
            l.y += ih + 8;
            l.line_first = (int32_t)d->nfrags;
            break;
        }
        case HR_MARK: {
            end_line(&l, 0);
            int32_t mw = measure(d->pool + r->off, r->len, r->size, r->flags);
            int32_t save = l.x;
            l.x = l.x - mw - 8 < MARGIN ? MARGIN : l.x - mw - 8;
            place(&l, r, r->off, r->len, mw);
            l.x = save;
            if (l.x < MARGIN + mw + 8) l.x = MARGIN + mw + 8;
            break;
        }
        default: break;
        }
    }
    end_line(&l, 0);
    d->height = l.y + MARGIN;
    d->width = width;
    return l.oom ? -ENOMEM : 0;
}

int html_layout(struct html_doc *d, int32_t width, html_measure_fn measure)
{
    return html_layout_ex(d, width, measure, (html_img_size_fn)0, (void *)0);
}
