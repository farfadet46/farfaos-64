/* ============================================================================
 * html.c -- small HTML engine for the FarfaOS browser (see desktop/html.h)
 *
 * Tolerant by design: unknown tags are ignored, unclosed inline tags close
 * at the end of their block, stray closing tags are dropped. Every buffer
 * grows from the heap with a hard cap, so a hostile page can only make the
 * engine stop early, never write out of bounds.
 * ============================================================================ */

#include "desktop/html.h"
#include "desktop/css.h"
#include "kernel/mm/heap.h"
#include "kernel/errno.h"
#include "libc/string.h"

#define POOL_MAX   (8u << 20)
#define RUNS_MAX   200000u
#define LINKS_MAX  4096u
#define FRAGS_MAX  400000u
#define STACK_MAX  160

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

/* One open element: its identity (for CSS selectors) and the text style
 * inside it (inherited by its children), plus what closing it must undo. */
struct style {
    uint8_t  flags, size, pre, flags2;
    int16_t  link;
    uint8_t  tag;                 /* T_* (T_OTHER for unknown names) */
    uint8_t  hidden;              /* display:none, visibility:hidden, hidden attr */
    uint8_t  block;               /* laid out as a block: a break when it closes */
    uint8_t  gap_after;           /* the break's gap, px */
    uint8_t  centered;            /* it raised p->center */
    uint8_t  indented;            /* it raised p->indent */
    uint8_t  listed;              /* it raised p->list_depth */
    uint8_t  nobullet;            /* list-style: none (for its li) */
    uint8_t  closed_details;      /* <details> without open: only <summary> shows */
    uint8_t  has_href;
    uint8_t  boxed;               /* it opened an HR_BOX (block background) */
    uint32_t color, bg;
    char     name[12];            /* lower-case tag name */
    char     id[24];
    char     cls[64];
};

struct parser {
    struct html_doc *d;
    struct style st[STACK_MAX];
    int depth;
    int overflow;             /* opens past STACK_MAX not pushed (their closes are dropped) */
    struct css_sheet sheet;
    struct css_elem anc[STACK_MAX];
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
    r->flags2 = s->flags2; r->color = s->color; r->bg = s->bg;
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
        last->pre == st->pre && last->link == st->link && last->off + last->len == off &&
        last->flags2 == st->flags2 && last->color == st->color && last->bg == st->bg)
        last->len += n;
    else
        add_run(p, HR_TEXT, 0, off, n);
    p->at_line_start = 0;
}

static void block_break(struct parser *p, int gap)
{
    if (cur(p)->hidden) return;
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
    if (cur(p)->hidden) return;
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
    if (cur(p)->hidden) return;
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
    /* FarfaOS: the rest of Latin-1 and the common HTML5 names */
    {"iexcl",0xA1},{"cent",0xA2},{"curren",0xA4},{"yen",0xA5},{"brvbar",0xA6},{"uml",0xA8},
    {"ordf",0xAA},{"not",0xAC},{"macr",0xAF},{"plusmn",0xB1},{"sup2",0xB2},{"sup3",0xB3},
    {"acute",0xB4},{"micro",0xB5},{"cedil",0xB8},{"sup1",0xB9},{"ordm",0xBA},{"frac14",0xBC},
    {"frac12",0xBD},{"frac34",0xBE},{"iquest",0xBF},{"Aacute",0xC1},{"Acirc",0xC2},{"Atilde",0xC3},
    {"Auml",0xC4},{"Aring",0xC5},{"AElig",0xC6},{"Ecirc",0xCA},{"Euml",0xCB},{"Igrave",0xCC},
    {"Iacute",0xCD},{"Icirc",0xCE},{"Iuml",0xCF},{"ETH",0xD0},{"Ntilde",0xD1},{"Ograve",0xD2},
    {"Oacute",0xD3},{"Ocirc",0xD4},{"Otilde",0xD5},{"Ouml",0xD6},{"Oslash",0xD8},{"Ugrave",0xD9},
    {"Uacute",0xDA},{"Ucirc",0xDB},{"Uuml",0xDC},{"Yacute",0xDD},{"THORN",0xDE},{"atilde",0xE3},
    {"aring",0xE5},{"igrave",0xEC},{"eth",0xF0},{"ograve",0xF2},{"otilde",0xF5},{"oslash",0xF8},
    {"yacute",0xFD},{"thorn",0xFE},{"yuml",0xFF},{"OElig",0x152},{"Scaron",0x160},{"scaron",0x161},
    {"Yuml",0x178},{"fnof",0x192},{"circ",0x2C6},{"tilde",0x2DC},{"ensp",0x2002},{"emsp",0x2003},
    {"thinsp",0x2009},{"zwnj",0x200C},{"zwj",0x200D},{"lrm",0x200E},{"rlm",0x200F},
    {"sbquo",0x201A},{"bdquo",0x201E},{"dagger",0x2020},{"Dagger",0x2021},{"permil",0x2030},
    {"lsaquo",0x2039},{"rsaquo",0x203A},{"prime",0x2032},{"Prime",0x2033},{"oline",0x203E},
    {"frasl",0x2044},{"harr",0x2194},{"crarr",0x21B5},{"lArr",0x21D0},{"uArr",0x21D1},
    {"rArr",0x21D2},{"dArr",0x21D3},{"hArr",0x21D4},{"forall",0x2200},{"part",0x2202},
    {"exist",0x2203},{"empty",0x2205},{"nabla",0x2207},{"isin",0x2208},{"notin",0x2209},
    {"ni",0x220B},{"prod",0x220F},{"sum",0x2211},{"minus",0x2212},{"lowast",0x2217},
    {"radic",0x221A},{"prop",0x221D},{"infin",0x221E},{"ang",0x2220},{"and",0x2227},{"or",0x2228},
    {"cap",0x2229},{"cup",0x222A},{"int",0x222B},{"there4",0x2234},{"sim",0x223C},{"cong",0x2245},
    {"asymp",0x2248},{"ne",0x2260},{"equiv",0x2261},{"le",0x2264},{"ge",0x2265},{"sub",0x2282},
    {"sup",0x2283},{"nsub",0x2284},{"sube",0x2286},{"supe",0x2287},{"oplus",0x2295},
    {"otimes",0x2297},{"perp",0x22A5},{"sdot",0x22C5},{"lceil",0x2308},{"rceil",0x2309},
    {"lfloor",0x230A},{"rfloor",0x230B},{"loz",0x25CA},{"spades",0x2660},{"clubs",0x2663},
    {"hearts",0x2665},{"diams",0x2666},{"Alpha",0x391},{"Beta",0x392},{"Gamma",0x393},
    {"Delta",0x394},{"Omega",0x3A9},{"Pi",0x3A0},{"Sigma",0x3A3},{"alpha",0x3B1},{"beta",0x3B2},
    {"gamma",0x3B3},{"delta",0x3B4},{"epsilon",0x3B5},{"lambda",0x3BB},{"mu",0x3BC},{"pi",0x3C0},
    {"sigma",0x3C3},{"tau",0x3C4},{"phi",0x3C6},{"omega",0x3C9},{"theta",0x3B8},
    {"check",0x2713},{"star",0x2606},{"starf",0x2605},{"hyphen",0x2010},{"dash",0x2010},
    {"NewLine",0x0A},{"Tab",0x09},{"colon",0x3A},{"comma",0x2C},{"period",0x2E},{"excl",0x21},
    {"quest",0x3F},{"num",0x23},{"dollar",0x24},{"percnt",0x25},{"lpar",0x28},{"rpar",0x29},
    {"ast",0x2A},{"plus",0x2B},{"sol",0x2F},{"semi",0x3B},{"equals",0x3D},{"commat",0x40},
    {"lsqb",0x5B},{"bsol",0x5C},{"rsqb",0x5D},{"lowbar",0x5F},{"grave",0x60},{"lcub",0x7B},
    {"verbar",0x7C},{"rcub",0x7D},{"half",0xBD},{"centerdot",0xB7},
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
    while (i < n && i < 12 && ((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') ||
                               (s[i] >= '0' && s[i] <= '9'))) i++;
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
    T_S, T_STRIKE, T_DEL, T_INS, T_MARK, T_SUB, T_SUP, T_Q, T_CITE, T_VAR, T_DFN, T_ABBR,
    T_DETAILS, T_SUMMARY, T_FIELDSET, T_LEGEND, T_HGROUP, T_DIALOG, T_TBODY, T_THEAD, T_TFOOT,
    T_WBR, T_META, T_LINK, T_BASE, T_AREA, T_COL, T_EMBED, T_PARAM, T_SOURCE, T_TRACK,
};
static const char *const tag_names[] = {
    "", "a", "b", "strong", "i", "em", "code", "tt", "kbd", "samp", "pre", "h1", "h2", "h3",
    "h4", "h5", "h6", "p", "div", "br", "hr", "ul", "ol", "li", "blockquote", "table", "tr", "td",
    "th", "img", "title", "script", "style", "head", "center", "small", "big", "dl", "dt", "dd",
    "section", "article", "header", "footer", "nav", "main", "form", "figure", "figcaption",
    "aside", "address", "noscript", "svg", "template", "iframe", "button", "input", "select",
    "option", "textarea", "caption", "label", "u", "span", "font", "body", "html", "menu",
    "s", "strike", "del", "ins", "mark", "sub", "sup", "q", "cite", "var", "dfn", "abbr",
    "details", "summary", "fieldset", "legend", "hgroup", "dialog", "tbody", "thead", "tfoot",
    "wbr", "meta", "link", "base", "area", "col", "embed", "param", "source", "track",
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
    case T_DETAILS: case T_SUMMARY: case T_FIELDSET: case T_LEGEND: case T_HGROUP: case T_DIALOG:
    case T_HTML: case T_HR:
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

static int is_void(int t)
{
    switch (t) {
    case T_BR: case T_HR: case T_IMG: case T_INPUT: case T_WBR: case T_META: case T_LINK:
    case T_BASE: case T_AREA: case T_COL: case T_EMBED: case T_PARAM: case T_SOURCE: case T_TRACK:
        return 1;
    default:
        return 0;
    }
}

/* Push an element: it inherits the text style; identity and the undo
 * flags start clear. 0 if the stack is full (the element is not tracked). */
static int push_elem(struct parser *p, int tag, const char *name, uint32_t nlen)
{
    if (p->depth + 1 >= STACK_MAX) { p->overflow++; return 0; }
    struct style *par = cur(p);
    struct style *e = &p->st[p->depth + 1];
    *e = *par;
    e->tag = (uint8_t)tag;
    e->block = e->gap_after = e->centered = e->indented = e->listed = 0;
    e->nobullet = e->closed_details = e->has_href = e->boxed = 0;
    e->bg = 0;                                   /* backgrounds do not inherit */
    e->id[0] = e->cls[0] = 0;
    uint32_t k = 0;
    for (; k < nlen && k + 1 < sizeof e->name; k++) e->name[k] = lc(name[k]);
    e->name[k] = 0;
    p->depth++;
    return 1;
}

/* Close the elements from the top of the stack down to index i (included),
 * undoing what each one did when it opened. */
static void pop_to(struct parser *p, int i)
{
    if (i < 1) return;
    while (p->depth >= i) {
        struct style *e = cur(p);
        int block = e->block, gap = e->gap_after, centered = e->centered;
        int indented = e->indented, listed = e->listed, boxed = e->boxed;
        p->depth--;
        if (boxed) { block_break(p, 0); add_run(p, HR_BOX, 0, 0, 0); }
        if (listed && p->list_depth > 0) p->list_depth--;
        if (indented) {
            if (p->indent > 0) p->indent--;
            block_break(p, 0);
            add_run(p, HR_INDENT, (int16_t)p->indent, 0, 0);
        }
        if (centered) {
            block_break(p, 0);
            if (p->center > 0) p->center--;
            add_run(p, HR_CENTER, (int16_t)(p->center > 0), 0, 0);
        }
        if (block) { block_break(p, gap); p->at_line_start = 1; }
    }
}

/* Index of the nearest open element with tag t, looking down from the top
 * but not past an element with one of the stop tags; 0 if none. */
static int find_open(struct parser *p, int t, const int *stops, int nstops)
{
    for (int i = p->depth; i > 0; i--) {
        if (p->st[i].tag == t) return i;
        for (int k = 0; k < nstops; k++) if (p->st[i].tag == stops[k]) return 0;
    }
    return 0;
}

/* HTML5 implied end tags for an element about to open (the parts of the
 * tree-construction rules that change what a page looks like). */
static void implied_close(struct parser *p, int t)
{
    static const int button_scope[] = { T_TABLE, T_TD, T_TH, T_CAPTION, T_BUTTON, T_HTML, T_TEMPLATE };
    static const int list_scope[]   = { T_UL, T_OL, T_MENU, T_TABLE, T_TD, T_TH };
    static const int dl_scope[]     = { T_DL, T_TABLE, T_TD, T_TH };
    static const int row_scope[]    = { T_TABLE };
    static const int cell_scope[]   = { T_TR, T_TABLE };
    int i;
    switch (t) {
    case T_ADDRESS: case T_ARTICLE: case T_ASIDE: case T_BLOCKQUOTE: case T_CENTER: case T_DETAILS:
    case T_DIALOG: case T_DIV: case T_DL: case T_FIELDSET: case T_FIGCAPTION: case T_FIGURE:
    case T_FOOTER: case T_FORM: case T_H1: case T_H2: case T_H3: case T_H4: case T_H5: case T_H6:
    case T_HEADER: case T_HGROUP: case T_HR: case T_MAIN: case T_MENU: case T_NAV: case T_OL:
    case T_P: case T_PRE: case T_SECTION: case T_SUMMARY: case T_TABLE: case T_UL: case T_LI:
    case T_DD: case T_DT:
        if (t == T_LI && (i = find_open(p, T_LI, list_scope, 6)) > 0) pop_to(p, i);
        if ((t == T_DD || t == T_DT)) {
            int a = find_open(p, T_DD, dl_scope, 4), b = find_open(p, T_DT, dl_scope, 4);
            int m = a > b ? a : b;
            if (m > 0) pop_to(p, m);
        }
        if ((i = find_open(p, T_P, button_scope, 7)) > 0) pop_to(p, i);
        if (t >= T_H1 && t <= T_H6 && cur(p)->tag >= T_H1 && cur(p)->tag <= T_H6) pop_to(p, p->depth);
        break;
    case T_TR:
        if ((i = find_open(p, T_TR, row_scope, 1)) > 0) pop_to(p, i);
        break;
    case T_TD: case T_TH: {
        int a = find_open(p, T_TD, cell_scope, 2), b = find_open(p, T_TH, cell_scope, 2);
        int m = a > b ? a : b;
        if (m > 0) pop_to(p, m);
        break;
    }
    case T_A:
        if ((i = find_open(p, T_A, NULL, 0)) > 0) pop_to(p, i);
        break;
    default:
        break;
    }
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
    if (cur(p)->hidden) return;
    uint32_t off = pool_add(p, s, (uint32_t)strlen(s));
    uint8_t f = cur(p)->flags, f2 = cur(p)->flags2;
    cur(p)->flags = (uint8_t)((f & ~HF_LINK) | HF_MARK);
    cur(p)->flags2 = 0;
    int16_t l = cur(p)->link;
    cur(p)->link = -1;
    add_run(p, HR_MARK, 0, off, (uint32_t)strlen(s));
    cur(p)->flags = f;
    cur(p)->flags2 = f2;
    cur(p)->link = l;
}

/* Default (user-agent) display of an element. */
static int ua_display(int t)
{
    if (t == T_LI) return CSS_DISPLAY_LISTITEM;
    if (t == T_TITLE || t == T_META || t == T_LINK || t == T_BASE || t == T_AREA || t == T_PARAM ||
        t == T_SOURCE || t == T_TRACK || t == T_DIALOG)
        return CSS_DISPLAY_NONE;
    return is_block(t) ? CSS_DISPLAY_BLOCK : CSS_DISPLAY_INLINE;
}

/* Gap (px) before / after a block element, from its tag and text size. */
static int gap_before(int t, int sz)
{
    if (t >= T_H1 && t <= T_H6) return sz;
    if (t == T_P || t == T_PRE || t == T_UL || t == T_OL || t == T_BLOCKQUOTE || t == T_TABLE ||
        t == T_DL || t == T_FIGURE || t == T_FIELDSET || t == T_DETAILS)
        return sz * 2 / 3;
    return 0;
}

static int gap_after(int t, int sz)
{
    if (t >= T_H1 && t <= T_H6) return sz / 2;
    if (t == T_P || t == T_PRE || t == T_TABLE || t == T_DL || t == T_FIGURE || t == T_FIELDSET)
        return sz * 2 / 3;
    if (t == T_UL || t == T_OL) return sz * 2 / 3;
    return 0;
}

/* The user-agent text style of an element (before the page's CSS). */
static void ua_style(struct parser *p, int t, const char *attrs, uint32_t an)
{
    struct style *e = cur(p);
    char v[64];
    switch (t) {
    case T_B: case T_STRONG: case T_TH: case T_DT: case T_SUMMARY: case T_LEGEND:
        e->flags |= HF_BOLD; break;
    case T_I: case T_EM: case T_ADDRESS: case T_CAPTION: case T_FIGCAPTION: case T_CITE: case T_VAR:
    case T_DFN:
        e->flags |= HF_ITALIC; break;
    case T_CODE: case T_TT: case T_KBD: case T_SAMP:
        e->flags |= HF_MONO; break;
    case T_PRE:
        e->flags |= HF_MONO; e->pre = 1; e->size = 13; break;
    case T_H1: case T_H2: case T_H3: case T_H4: case T_H5: case T_H6:
        e->flags |= HF_BOLD; e->size = (uint8_t)heading_size(t); break;
    case T_SMALL: case T_SUB: case T_SUP: if (e->size > 12) e->size -= 2; break;
    case T_BIG: e->size += 3; break;
    case T_U: case T_INS: e->flags2 |= HF2_UNDER; break;
    case T_S: case T_STRIKE: case T_DEL: e->flags2 |= HF2_STRIKE; break;
    case T_MARK: e->bg = 0xFFFFF59Du; e->color = 0xFF1A1A1Au; break;
    case T_FONT:
        if (get_attr(attrs, an, "color", v, sizeof v)) {
            uint32_t c;
            if (css_color(v, (uint32_t)strlen(v), &c) && c) e->color = c;
        }
        break;
    case T_DETAILS:
        if (!get_attr(attrs, an, "open", v, sizeof v)) e->closed_details = 1;
        break;
    default: break;
    }
}

/* Apply the cascaded declarations to the element on top of the stack. */
static void apply_css(struct parser *p, int t, const struct css_decl *d, int n, int parent_size, int *display)
{
    struct style *e = cur(p);
    for (int i = 0; i < n; i++) {
        switch (d[i].prop) {
        case CSSP_COLOR: if (d[i].val) e->color = (uint32_t)d[i].val; break;
        case CSSP_BG:
            e->bg = (uint32_t)d[i].val;
            if (t == T_BODY || t == T_HTML) { if (d[i].val) p->d->page_bg = (uint32_t)d[i].val; e->bg = 0; }
            break;
        case CSSP_WEIGHT: if (d[i].val) e->flags |= HF_BOLD; else e->flags &= (uint8_t)~HF_BOLD; break;
        case CSSP_STYLE: if (d[i].val) e->flags |= HF_ITALIC; else e->flags &= (uint8_t)~HF_ITALIC; break;
        case CSSP_SIZE: e->size = (uint8_t)css_font_px(&d[i], parent_size, SZ_BODY); break;
        case CSSP_MONO: if (d[i].val) e->flags |= HF_MONO; else if (!e->pre) e->flags &= (uint8_t)~HF_MONO; break;
        case CSSP_DECO:
            e->flags2 &= (uint8_t)~(HF2_UNDER | HF2_STRIKE | HF2_NOUNDER);
            if (d[i].val == CSS_DECO_UNDERLINE) e->flags2 |= HF2_UNDER;
            else if (d[i].val == CSS_DECO_STRIKE) e->flags2 |= HF2_STRIKE;
            else e->flags2 |= HF2_NOUNDER;
            break;
        case CSSP_ALIGN: e->centered = (uint8_t)(d[i].val == CSS_ALIGN_CENTER ? 2 : 0); break;
        case CSSP_DISPLAY: *display = d[i].val; break;
        case CSSP_VISIBILITY: if (d[i].val) e->hidden = 1; break;
        case CSSP_WHITESPACE: e->pre = (uint8_t)d[i].val; break;
        case CSSP_LISTSTYLE: e->nobullet = (uint8_t)d[i].val; break;
        default: break;
        }
    }
    if (t == T_BODY || t == T_HTML) {
        if (e->color) p->d->page_fg = e->color;
    }
}

static void open_tag(struct parser *p, int t, const char *name, uint32_t nlen, const char *attrs, uint32_t an,
                     int self_close)
{
    char v[600];
    char id[24], cls[64];
    char style[600];
    struct css_decl decls[CSS_APPLY_MAX];
    int nd = 0;

    implied_close(p, t);
    if (t == T_HTML || t == T_BODY) {           /* their CSS still applies (page colours) */
        for (int i = p->depth; i > 0; i--) if (p->st[i].tag == t) return;   /* a second <body> */
    }
    if (!get_attr(attrs, an, "id", id, sizeof id)) id[0] = 0;
    if (!get_attr(attrs, an, "class", cls, sizeof cls)) cls[0] = 0;
    if (!get_attr(attrs, an, "style", style, sizeof style)) style[0] = 0;
    {
        int na = 0;
        for (int i = 1; i <= p->depth && na < STACK_MAX; i++) {
            p->anc[na].tag = p->st[i].name; p->anc[na].id = p->st[i].id;
            p->anc[na].cls = p->st[i].cls; p->anc[na].has_href = p->st[i].has_href;
            na++;
        }
        char nm[12];
        uint32_t k = 0;
        for (; k < nlen && k + 1 < sizeof nm; k++) nm[k] = lc(name[k]);
        nm[k] = 0;
        struct css_elem el = { nm, id, cls, (uint8_t)(t == T_A && get_attr(attrs, an, "href", v, sizeof v)) };
        if (p->sheet.nrules || style[0])
            nd = css_cascade(&p->sheet, p->anc, na, &el, style, decls, CSS_APPLY_MAX);
    }
    int display = ua_display(t);
    for (int i = 0; i < nd; i++) if (decls[i].prop == CSSP_DISPLAY) display = decls[i].val;
    if (get_attr(attrs, an, "hidden", v, sizeof v)) display = CSS_DISPLAY_NONE;
    {
        struct style *par = cur(p);
        if (par->closed_details && t != T_SUMMARY) display = CSS_DISPLAY_NONE;
    }

    if (is_void(t)) {
        if (display == CSS_DISPLAY_NONE || cur(p)->hidden) return;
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
                idx = add_img(p, srcv, altv, img_attr_int(attrs, an, "width"), img_attr_int(attrs, an, "height"));
                if (idx >= 0) {
                    before = p->d->nruns;
                    add_run(p, HR_IMAGE, 0, 0, 0);
                    if (p->d->nruns > before) p->d->runs[p->d->nruns - 1].img = (int16_t)idx;
                }
                block_break(p, 4);
                return;
            }
            if (get_attr(attrs, an, "alt", v, sizeof v) && v[0]) {
                uint8_t f = cur(p)->flags;
                cur(p)->flags |= HF_DIM;
                if (p->pending_space) { emit_text(p, " ", 1); p->pending_space = 0; }
                emit_text(p, "[", 1);
                text_chunk(p, v, (uint32_t)strlen(v));
                emit_text(p, "]", 1);
                cur(p)->flags = f;
            }
            return;
        }
        case T_INPUT:
            if (get_attr(attrs, an, "type", v, sizeof v) && (!strcmp(v, "submit") || !strcmp(v, "button")) &&
                get_attr(attrs, an, "value", v, sizeof v) && v[0]) {
                uint8_t f = cur(p)->flags;
                cur(p)->flags |= HF_DIM;
                emit_text(p, "[", 1);
                text_chunk(p, v, (uint32_t)strlen(v));
                emit_text(p, "]", 1);
                cur(p)->flags = f;
            }
            return;
        default: return;
        }
    }
    (void)self_close;                             /* HTML5: "<div/>" opens a div */

    int block = display != CSS_DISPLAY_INLINE && display != CSS_DISPLAY_NONE;
    int sz = cur(p)->size;
    if (block) block_break(p, gap_before(t, sz));
    if (!push_elem(p, t, name, nlen)) return;
    struct style *e = cur(p);
    memcpy(e->id, id, sizeof e->id);
    {
        uint32_t k = 0;
        for (; cls[k] && k + 1 < sizeof e->cls; k++) e->cls[k] = cls[k];
        e->cls[k] = 0;
    }
    if (display == CSS_DISPLAY_NONE) e->hidden = 1;
    ua_style(p, t, attrs, an);
    apply_css(p, t, decls, nd, sz, &display);
    e = cur(p);
    if (block) { e->block = 1; e->gap_after = (uint8_t)gap_after(t, e->size); }
    if (e->hidden) return;
    if (block && e->bg && t != T_BODY && t != T_HTML) {     /* a block background */
        add_run(p, HR_BOX, 1, 0, 0);
        e->boxed = 1;
        e->bg = 0;                                  /* the box paints it, not each word */
    }

    switch (t) {
    case T_A:
        if (get_attr(attrs, an, "href", v, sizeof v) && v[0] && v[0] != '#' && strncmp(v, "javascript:", 11) != 0) {
            add_link(p, v);
            cur(p)->has_href = 1;
        }
        break;
    case T_TH: case T_TD:
        if (!p->at_line_start) emit_text(p, "   ", 3);
        p->pending_space = 0;
        break;
    case T_PRE: p->at_line_start = 1; break;
    case T_CENTER: e->centered = 2; break;
    case T_P: case T_DIV:
        if (get_attr(attrs, an, "align", v, sizeof v) && !strcmp(v, "center")) e->centered = 2;
        break;
    case T_UL: case T_OL: case T_MENU:
        if (p->list_depth < 15) { p->list_kind[++p->list_depth] = (t == T_OL) ? 1 : 0; e->listed = 1; }
        p->indent++;
        e->indented = 1;
        add_run(p, HR_INDENT, (int16_t)p->indent, 0, 0);
        break;
    case T_BLOCKQUOTE: case T_DD:
        p->indent++;
        e->indented = 1;
        add_run(p, HR_INDENT, (int16_t)p->indent, 0, 0);
        break;
    case T_Q: emit_text(p, "\xc2\xab\xc2\xa0", 4); break;
    default: break;
    }
    /* text-align: center (CSS or <center>) on a block */
    if (e->centered == 2) {
        if (block) { e->centered = 1; p->center++; add_run(p, HR_CENTER, 1, 0, 0); }
        else e->centered = 0;
    } else {
        e->centered = 0;
    }
    if (display == CSS_DISPLAY_LISTITEM || (t == T_LI && display != CSS_DISPLAY_INLINE)) {
        struct style *par = &p->st[p->depth - 1];
        if (!e->nobullet && !par->nobullet) {
            char m[16];
            int k = p->list_kind[p->list_depth];
            if (k > 0) {
                int nn = k, o = 0;
                char t2[8]; int tl = 0;
                do { t2[tl++] = (char)('0' + nn % 10); nn /= 10; } while (nn && tl < 6);
                while (tl) m[o++] = t2[--tl];
                m[o++] = '.'; m[o] = 0;
                p->list_kind[p->list_depth]++;
            } else {
                memcpy(m, "\xe2\x80\xa2", 4);                 /* • */
            }
            mark(p, m);
        }
        p->at_line_start = 1;
    }
}

static void close_tag(struct parser *p, int t, const char *name, uint32_t nlen)
{
    int i;
    if (t == T_BR) { line_break(p); return; }       /* </br> is a <br> */
    if (t == T_BODY || t == T_HTML) return;         /* keep them: trailing text still belongs */
    for (i = p->depth; i > 0; i--) {
        if (p->st[i].tag != t) continue;
        if (t == T_OTHER) {                           /* unknown names: compare them */
            uint32_t k = 0;
            while (k < nlen && k + 1 < sizeof p->st[i].name && p->st[i].name[k] == lc(name[k])) k++;
            if (k < nlen && k + 1 < sizeof p->st[i].name) continue;
            if (p->st[i].name[k]) continue;
        }
        break;
    }
    if (i <= 0) {
        if (p->overflow > 0) p->overflow--;          /* an element we could not track */
        else if (t == T_P) line_break(p);           /* </p> with no <p>: an empty paragraph */
        return;
    }
    if (t == T_Q && !p->st[i].hidden) {
        int d = p->depth;
        p->depth = i;
        emit_text(p, "\xc2\xa0\xc2\xbb", 4);
        p->depth = d;
    }
    pop_to(p, i);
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

/* Copy the text of <title>..</title> (s[from..to)) into d->title. */
static void set_title(struct html_doc *d, const char *s, uint32_t from, uint32_t to)
{
    uint32_t o = 0;
    int sp = 0;
    for (uint32_t k = from; k < to && o + 6 < sizeof d->title; k++) {
        char c = s[k];
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') { sp = o > 0; continue; }
        if (sp) { d->title[o++] = ' '; sp = 0; }
        uint32_t cp;
        uint32_t used = c == '&' ? decode_entity(s + k, to - k, &cp) : 0;
        if (used) {
            o += (uint32_t)html_utf8_put(d->title + o, (uint32_t)(sizeof d->title - o), cp);
            k += used - 1;
        } else {
            d->title[o++] = c;
        }
    }
    d->title[o] = 0;
}

/* 1 if a media attribute value (or none) means "this screen". */
static int media_ok(const char *m)
{
    uint32_t n = (uint32_t)strlen(m);
    if (!n) return 1;
    return find_ci(m, n, "screen") >= 0 || find_ci(m, n, "all") >= 0 ||
           (find_ci(m, n, "print") < 0 && find_ci(m, n, "speech") < 0);
}

/* Walk the tags named `name` (lower case): cb(attrs, an, after_tag_index). */
static void each_tag(const char *s, uint32_t n, const char *name,
                     void (*cb)(void *u, const char *s, uint32_t n, const char *a, uint32_t an, uint32_t after),
                     void *u)
{
    uint32_t nl = (uint32_t)strlen(name);
    for (uint32_t i = 0; i + nl + 1 < n; i++) {
        if (s[i] != '<') continue;
        if (i + 4 <= n && !strncmp(s + i, "<!--", 4)) {               /* not inside comments */
            uint32_t j = i + 4;
            while (j + 3 <= n && strncmp(s + j, "-->", 3)) j++;
            i = j + 2;
            continue;
        }
        uint32_t k = 0;
        while (k < nl && lc(s[i + 1 + k]) == name[k]) k++;
        if (k < nl) continue;
        char after = s[i + 1 + nl];
        if (after != ' ' && after != '>' && after != '\t' && after != '\n' && after != '\r' && after != '/') continue;
        uint32_t as = i + 1 + nl, j = as;
        char q = 0;
        while (j < n && (q || s[j] != '>')) {
            if (q) { if (s[j] == q) q = 0; }
            else if (s[j] == '"' || s[j] == '\'') q = s[j];
            j++;
        }
        cb(u, s, n, s + as, j - as, j < n ? j + 1 : n);
        i = j;
    }
}

static void style_cb(void *u, const char *s, uint32_t n, const char *a, uint32_t an, uint32_t after)
{
    struct parser *p = u;
    char m[128];
    if (get_attr(a, an, "media", m, sizeof m) && !media_ok(m)) return;
    uint32_t end;
    (void)skip_raw(s, n, after, "style", &end);
    if (end > after) (void)css_parse(&p->sheet, s + after, end - after);
}

struct link_acc { char *out; uint32_t cap; int max, n; };

static void link_cb(void *u, const char *s, uint32_t n, const char *a, uint32_t an, uint32_t after)
{
    struct link_acc *la = u;
    char rel[64], m[128];
    (void)s; (void)n; (void)after;
    if (la->n >= la->max) return;
    if (!get_attr(a, an, "rel", rel, sizeof rel) || find_ci(rel, (uint32_t)strlen(rel), "stylesheet") < 0) return;
    if (find_ci(rel, (uint32_t)strlen(rel), "alternate") >= 0) return;
    if (get_attr(a, an, "media", m, sizeof m) && !media_ok(m)) return;
    char *dst = la->out + (uint32_t)la->n * la->cap;
    if (!get_attr(a, an, "href", dst, la->cap) || !dst[0]) return;
    la->n++;
}

int html_find_stylesheets(const char *src, uint32_t len, char *out, uint32_t cap, int max)
{
    struct link_acc la = { out, cap, max, 0 };
    if (!src || !out || cap < 8 || max <= 0) return 0;
    each_tag(src, len, "link", link_cb, &la);
    return la.n;
}

int html_parse(struct html_doc *d, const char *s, uint32_t n, int plain)
{
    return html_parse_ex(d, s, n, plain, NULL, 0);
}

int html_parse_ex(struct html_doc *d, const char *s, uint32_t n, int plain, const char *css, uint32_t css_len)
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
    /* the style sheets first: linked ones (given), then the <style> elements */
    if (css && css_len) (void)css_parse(&p->sheet, css, css_len);
    each_tag(s, n, "style", style_cb, p);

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
        uint32_t nlen = j - ns;
        int t = tag_id(s + ns, nlen);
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
        if (s[ns] == '!' || s[ns] == '?') continue;                  /* doctype, processing instr. */
        if (closing) { close_tag(p, t, s + ns, nlen); continue; }
        if (t == T_SCRIPT || t == T_STYLE || t == T_SVG || t == T_TEMPLATE || t == T_IFRAME ||
            t == T_TITLE || t == T_TEXTAREA || t == T_SELECT) {
            if (self_close && t != T_TEXTAREA) continue;
            uint32_t body_end;
            uint32_t ni = skip_raw(s, n, i, tag_names[t], &body_end);
            if (t == T_TITLE && !d->title[0]) set_title(d, s, i, body_end);
            else if (t == T_TEXTAREA) text_chunk(p, s + i, body_end - i);
            i = ni;
            text_start = i;
            continue;
        }
        if (t == T_HEAD) {                         /* skip it, keeping <title>; no </head>: just go on */
            uint32_t body_end;
            uint32_t ni = skip_raw(s, n, i, "head", &body_end);
            if (body_end >= n) continue;
            int ti = find_ci(s + i, body_end - i, "<title");
            if (ti >= 0 && !d->title[0]) {
                uint32_t k = i + (uint32_t)ti;
                while (k < body_end && s[k] != '>') k++;
                uint32_t te;
                (void)skip_raw(s, body_end, k + 1, "title", &te);
                set_title(d, s, k + 1, te);
            }
            i = ni;
            text_start = i;
            continue;
        }
        open_tag(p, t, s + ns, nlen, s + as, ae - as, self_close);
    }
    if (i > text_start && !p->oom) text_chunk(p, s + text_start, i - text_start);
    int oom = p->oom;
    css_free(&p->sheet);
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
    uint32_t box[16];                 /* open block backgrounds: their frag index */
    int nbox;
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
        prev->link == r->link && prev->x + prev->w == l->x && prev->flags2 == r->flags2 &&
        prev->color == r->color && prev->bg == r->bg) {
        prev->len += len;                                 /* extend the fragment on this line */
        prev->w = (uint16_t)(prev->w + w);
    } else {
        struct html_frag *f = new_frag(l);
        if (!f) return;
        f->x = l->x; f->w = (uint16_t)(w > 65535 ? 65535 : w); f->h = (uint16_t)h;
        f->size = r->size; f->flags = r->flags; f->link = r->link; f->off = off; f->len = len;
        f->flags2 = r->flags2; f->color = r->color; f->bg = r->bg;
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
        case HR_BOX:
            end_line(&l, 0);
            if (r->value) {
                struct html_frag *f = l.nbox < 16 ? new_frag(&l) : NULL;
                if (f) {
                    f->x = MARGIN / 2 + l.indent * INDENT_PX;
                    f->y = l.y;
                    f->w = (uint16_t)(l.width - MARGIN / 2 - f->x);
                    f->flags = HF_RULE;              /* skipped by text code, like a rule */
                    f->flags2 = HF2_BOX;
                    f->bg = r->bg;
                    l.box[l.nbox++] = d->nfrags - 1;
                }
                l.y += 6;
            } else if (l.nbox > 0) {
                struct html_frag *f = &d->frags[l.box[--l.nbox]];
                l.y += 6;
                f->h = (uint16_t)(l.y - f->y > 65535 ? 65535 : l.y - f->y);
            }
            l.line_first = (int32_t)d->nfrags;
            break;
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
    while (l.nbox > 0) {                           /* a box never closed: to the end */
        struct html_frag *f = &d->frags[l.box[--l.nbox]];
        f->h = (uint16_t)(l.y - f->y > 65535 ? 65535 : l.y - f->y);
    }
    d->height = l.y + MARGIN;
    d->width = width;
    return l.oom ? -ENOMEM : 0;
}

int html_layout(struct html_doc *d, int32_t width, html_measure_fn measure)
{
    return html_layout_ex(d, width, measure, (html_img_size_fn)0, (void *)0);
}
