/* ============================================================================
 * dom.c -- the document tree scripts change (see desktop/dom.h)
 *
 * The tree builder follows the parts of HTML5's tree construction that
 * shape real pages: <html>/<head>/<body> made when missing, void elements,
 * raw text elements (script, style, textarea, title), and the implied end
 * tags (p, li, dt/dd, tr, td/th, option, headings). Everything grows from
 * the heap with hard caps: a hostile page can only stop the build early.
 * ============================================================================ */

#include "desktop/dom.h"
#include "desktop/html.h"
#include "kernel/mm/heap.h"
#include "kernel/errno.h"
#include "libc/string.h"

#define NODES_MAX   200000u
#define ATTRS_MAX   64u
#define DEPTH_MAX   400
#define TEXT_MAX    (4u << 20)

static char lc(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }
static int is_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

static char *dup_n(const char *s, uint32_t n)
{
    char *c = kmalloc(n + 1);
    if (!c) return NULL;
    memcpy(c, s, n);
    c[n] = 0;
    return c;
}

/* ------------------------------------------------------------------ nodes */

int32_t dom_create(struct dom *d, int type, const char *s)
{
    if (d->count >= NODES_MAX) return -1;
    if (d->count == d->cap) {
        uint32_t nc = d->cap ? d->cap * 2 : 256;
        if (nc > NODES_MAX) nc = NODES_MAX;
        struct dom_node *nn = kmalloc((size_t)nc * sizeof *nn);
        if (!nn) return -1;
        if (d->count) memcpy(nn, d->n, (size_t)d->count * sizeof *nn);
        kfree(d->n);
        d->n = nn;
        d->cap = nc;
    }
    struct dom_node *x = &d->n[d->count];
    memset(x, 0, sizeof *x);
    x->type = (uint8_t)type;
    x->parent = x->first = x->last = x->next = x->prev = -1;
    if (type == DOM_ELEM) {
        uint32_t k = 0;
        for (; s && s[k] && k + 1 < sizeof x->tag; k++) x->tag[k] = lc(s[k]);
        x->tag[k] = 0;
    } else if (type == DOM_FRAGMENT) {
        memcpy(x->tag, "#fragment", 10);
    } else {
        x->text = dup_n(s ? s : "", s ? (uint32_t)strlen(s) : 0);
        if (!x->text) return -1;
    }
    return (int32_t)d->count++;
}

static int valid(const struct dom *d, int32_t i) { return i >= 0 && (uint32_t)i < d->count; }

static void unlink(struct dom *d, int32_t c)
{
    struct dom_node *x = &d->n[c];
    if (x->parent < 0) return;
    struct dom_node *p = &d->n[x->parent];
    if (x->prev >= 0) d->n[x->prev].next = x->next; else p->first = x->next;
    if (x->next >= 0) d->n[x->next].prev = x->prev; else p->last = x->prev;
    x->parent = x->prev = x->next = -1;
}

static int is_ancestor(const struct dom *d, int32_t a, int32_t n)
{
    for (int32_t p = n; p >= 0; p = d->n[p].parent) if (p == a) return 1;
    return 0;
}

int dom_insert_before(struct dom *d, int32_t parent, int32_t child, int32_t ref)
{
    if (!valid(d, parent) || !valid(d, child) || is_ancestor(d, child, parent)) return -EINVAL;
    if (ref >= 0 && (!valid(d, ref) || d->n[ref].parent != parent)) ref = -1;
    if (d->n[child].type == DOM_FRAGMENT) {               /* its children move instead */
        while (d->n[child].first >= 0) {
            int32_t c = d->n[child].first;
            unlink(d, c);
            dom_insert_before(d, parent, c, ref);
        }
        return 0;
    }
    if (ref == child) return 0;
    unlink(d, child);
    struct dom_node *p = &d->n[parent], *x = &d->n[child];
    x->parent = parent;
    if (ref < 0) {
        x->prev = p->last;
        x->next = -1;
        if (p->last >= 0) d->n[p->last].next = child; else p->first = child;
        p->last = child;
    } else {
        x->next = ref;
        x->prev = d->n[ref].prev;
        if (x->prev >= 0) d->n[x->prev].next = child; else p->first = child;
        d->n[ref].prev = child;
    }
    d->dirty = 1;
    return 0;
}

int dom_append(struct dom *d, int32_t parent, int32_t child) { return dom_insert_before(d, parent, child, -1); }

void dom_remove(struct dom *d, int32_t child)
{
    if (!valid(d, child) || d->n[child].parent < 0) return;
    unlink(d, child);
    d->dirty = 1;
}

void dom_clear_children(struct dom *d, int32_t node)
{
    if (!valid(d, node)) return;
    while (d->n[node].first >= 0) unlink(d, d->n[node].first);
    d->dirty = 1;
}

/* ------------------------------------------------------------- attributes */

const char *dom_get_attr(const struct dom *d, int32_t node, const char *name)
{
    if (!valid(d, node)) return NULL;
    const struct dom_node *x = &d->n[node];
    for (uint32_t i = 0; i < x->nattrs; i++) if (!strcmp(x->attrs[i].name, name)) return x->attrs[i].value;
    return NULL;
}

static int listen_bit(const char *name)
{
    if (name[0] != 'o' || name[1] != 'n') return 0;
    const char *e = name + 2;
    if (!strcmp(e, "click") || !strcmp(e, "mousedown") || !strcmp(e, "mouseup")) return DOM_ON_CLICK;
    if (!strcmp(e, "input")) return DOM_ON_INPUT;
    if (!strcmp(e, "change")) return DOM_ON_CHANGE;
    if (!strcmp(e, "submit")) return DOM_ON_SUBMIT;
    if (!strcmp(e, "keydown") || !strcmp(e, "keyup") || !strcmp(e, "keypress")) return DOM_ON_KEY;
    return 0;
}

int dom_set_attr(struct dom *d, int32_t node, const char *name, const char *value)
{
    if (!valid(d, node) || d->n[node].type != DOM_ELEM) return -EINVAL;
    struct dom_node *x = &d->n[node];
    char nm[64];
    uint32_t k = 0;
    for (; name[k] && k + 1 < sizeof nm; k++) nm[k] = lc(name[k]);
    nm[k] = 0;
    char *v = dup_n(value, (uint32_t)strlen(value));
    if (!v) return -ENOMEM;
    for (uint32_t i = 0; i < x->nattrs; i++)
        if (!strcmp(x->attrs[i].name, nm)) {
            kfree(x->attrs[i].value);
            x->attrs[i].value = v;
            x->listen |= (uint8_t)listen_bit(nm);
            d->dirty = 1;
            return 0;
        }
    if (x->nattrs >= ATTRS_MAX) { kfree(v); return -ENOSPC; }
    if (x->nattrs == x->attrs_cap) {
        uint16_t nc = (uint16_t)(x->attrs_cap ? x->attrs_cap * 2 : 4);
        struct dom_attr *na = kmalloc((size_t)nc * sizeof *na);
        if (!na) { kfree(v); return -ENOMEM; }
        if (x->nattrs) memcpy(na, x->attrs, (size_t)x->nattrs * sizeof *na);
        kfree(x->attrs);
        x->attrs = na;
        x->attrs_cap = nc;
    }
    char *n = dup_n(nm, k);
    if (!n) { kfree(v); return -ENOMEM; }
    x->attrs[x->nattrs].name = n;
    x->attrs[x->nattrs].value = v;
    x->nattrs++;
    x->listen |= (uint8_t)listen_bit(nm);
    d->dirty = 1;
    return 0;
}

void dom_remove_attr(struct dom *d, int32_t node, const char *name)
{
    if (!valid(d, node)) return;
    struct dom_node *x = &d->n[node];
    for (uint32_t i = 0; i < x->nattrs; i++)
        if (!strcmp(x->attrs[i].name, name)) {
            kfree(x->attrs[i].name);
            kfree(x->attrs[i].value);
            memmove(&x->attrs[i], &x->attrs[i + 1], (size_t)(x->nattrs - i - 1) * sizeof x->attrs[0]);
            x->nattrs--;
            d->dirty = 1;
            return;
        }
}

int dom_set_text(struct dom *d, int32_t node, const char *text)
{
    if (!valid(d, node) || d->n[node].type == DOM_ELEM) return -EINVAL;
    char *t = dup_n(text, (uint32_t)strlen(text));
    if (!t) return -ENOMEM;
    kfree(d->n[node].text);
    d->n[node].text = t;
    d->dirty = 1;
    return 0;
}

void dom_free(struct dom *d)
{
    for (uint32_t i = 0; i < d->count; i++) {
        struct dom_node *x = &d->n[i];
        kfree(x->text);
        for (uint32_t k = 0; k < x->nattrs; k++) { kfree(x->attrs[k].name); kfree(x->attrs[k].value); }
        kfree(x->attrs);
    }
    kfree(d->n);
    memset(d, 0, sizeof *d);
    d->html = d->head = d->body = -1;
}

/* ---------------------------------------------------------- tree building */

static int is_void(const char *t)
{
    static const char *const v[] = { "area", "base", "br", "col", "embed", "hr", "img", "input", "link", "meta",
                                     "param", "source", "track", "wbr", "keygen" };
    for (unsigned i = 0; i < sizeof v / sizeof v[0]; i++) if (!strcmp(t, v[i])) return 1;
    return 0;
}

static int is_raw(const char *t)
{
    return !strcmp(t, "script") || !strcmp(t, "style") || !strcmp(t, "textarea") || !strcmp(t, "title") ||
           !strcmp(t, "xmp") || !strcmp(t, "iframe") || !strcmp(t, "noembed");
}

static int in_list(const char *t, const char *const *l, unsigned n)
{
    for (unsigned i = 0; i < n; i++) if (!strcmp(t, l[i])) return 1;
    return 0;
}

static const char *const closes_p[] = {
    "address", "article", "aside", "blockquote", "center", "details", "dialog", "dir", "div", "dl",
    "fieldset", "figcaption", "figure", "footer", "form", "h1", "h2", "h3", "h4", "h5", "h6", "header",
    "hgroup", "hr", "main", "menu", "nav", "ol", "p", "pre", "section", "table", "ul", "li", "dd", "dt",
};
static const char *const head_tags[] = { "title", "meta", "link", "style", "base", "script", "noscript" };

struct builder {
    struct dom *d;
    int32_t st[DEPTH_MAX];
    int depth;
    int in_body;              /* body content has started */
    int explicit_body;
    int oom;
};

static int32_t cur_node(struct builder *b) { return b->st[b->depth - 1]; }

static int find_in_stack(struct builder *b, const char *tag, const char *const *stops, unsigned nstops)
{
    for (int i = b->depth - 1; i >= 1; i--) {
        const char *t = b->d->n[b->st[i]].tag;
        if (!strcmp(t, tag)) return i;
        if (stops && in_list(t, stops, nstops)) return -1;
    }
    return -1;
}

static void pop_to(struct builder *b, int i) { if (i >= 1) b->depth = i; }

static void start_body(struct builder *b)
{
    if (b->in_body) return;
    b->in_body = 1;
    /* anything still open in <head> closes */
    b->depth = 1;
    b->st[b->depth++] = b->d->body;
}

static void add_child(struct builder *b, int32_t n)
{
    if (n < 0) { b->oom = 1; return; }
    (void)dom_append(b->d, cur_node(b), n);
}

/* raw: 0 text, 1 as written (no entities), 2 RCDATA (<title>, <textarea>: entities, no body start) */
static void text_node(struct builder *b, const char *s, uint32_t n, int raw)
{
    char *buf = kmalloc(n + 8);
    if (!buf) { b->oom = 1; return; }
    uint32_t o = 0;
    int all_ws = 1;
    for (uint32_t i = 0; i < n; ) {
        if (raw != 1 && s[i] == '&') {
            uint32_t cp, used = html_decode_entity(s + i, n - i, &cp);
            if (used) { o += (uint32_t)html_utf8_put(buf + o, n + 8 - o, cp); i += used; all_ws = 0; continue; }
        }
        if (!is_ws(s[i])) all_ws = 0;
        buf[o++] = s[i++];
    }
    buf[o] = 0;
    if (raw != 2) {                                       /* not inside <title> or <textarea> */
        if (all_ws && !b->in_body) { kfree(buf); return; }  /* spaces in <head> */
        if (!all_ws) start_body(b);
    }
    /* join with a text just before it */
    int32_t p = cur_node(b), last = b->d->n[p].last;
    if (last >= 0 && b->d->n[last].type == DOM_TEXT) {
        uint32_t l = (uint32_t)strlen(b->d->n[last].text);
        char *j = kmalloc(l + o + 1);
        if (j) {
            memcpy(j, b->d->n[last].text, l);
            memcpy(j + l, buf, o + 1);
            kfree(b->d->n[last].text);
            b->d->n[last].text = j;
        }
        kfree(buf);
        return;
    }
    int32_t t = dom_create(b->d, DOM_TEXT, buf);
    kfree(buf);
    add_child(b, t);
}

static void set_attrs(struct builder *b, int32_t node, const char *a, uint32_t n)
{
    uint32_t i = 0;
    while (i < n) {
        while (i < n && (is_ws(a[i]) || a[i] == '/')) i++;
        uint32_t ns = i;
        while (i < n && !is_ws(a[i]) && a[i] != '=' && a[i] != '/' && a[i] != '>') i++;
        if (i == ns) { i++; continue; }
        char name[64];
        uint32_t nl = i - ns < sizeof name - 1 ? i - ns : sizeof name - 1;
        memcpy(name, a + ns, nl);
        name[nl] = 0;
        while (i < n && is_ws(a[i])) i++;
        const char *v = "";
        uint32_t vl = 0;
        if (i < n && a[i] == '=') {
            i++;
            while (i < n && is_ws(a[i])) i++;
            if (i < n && (a[i] == '"' || a[i] == '\'')) {
                char q = a[i++];
                v = a + i;
                while (i < n && a[i] != q) i++;
                vl = (uint32_t)(a + i - v);
                if (i < n) i++;
            } else {
                v = a + i;
                while (i < n && !is_ws(a[i]) && a[i] != '>') i++;
                vl = (uint32_t)(a + i - v);
            }
        }
        char *dv = kmalloc(vl + 8);
        if (!dv) { b->oom = 1; return; }
        uint32_t o = 0;
        for (uint32_t k = 0; k < vl; ) {
            if (v[k] == '&') {
                uint32_t cp, used = html_decode_entity(v + k, vl - k, &cp);
                if (used) { o += (uint32_t)html_utf8_put(dv + o, vl + 8 - o, cp); k += used; continue; }
            }
            dv[o++] = v[k++];
        }
        dv[o] = 0;
        if (!dom_get_attr(b->d, node, name)) (void)dom_set_attr(b->d, node, name, dv);   /* the first one wins */
        kfree(dv);
    }
}

static void implied_close(struct builder *b, const char *t)
{
    static const char *const list_stop[] = { "ul", "ol", "menu", "table" };
    static const char *const dl_stop[] = { "dl", "table" };
    static const char *const row_stop[] = { "table" };
    static const char *const cell_stop[] = { "tr", "table" };
    static const char *const p_stop[] = { "button", "table", "td", "th", "caption", "html" };
    static const char *const sect_stop[] = { "table" };
    int i;
    if (in_list(t, closes_p, sizeof closes_p / sizeof closes_p[0]) && (i = find_in_stack(b, "p", p_stop, 6)) > 0)
        pop_to(b, i);
    if (!strcmp(t, "li") && (i = find_in_stack(b, "li", list_stop, 4)) > 0) pop_to(b, i);
    if (!strcmp(t, "dd") || !strcmp(t, "dt")) {
        int a = find_in_stack(b, "dd", dl_stop, 2), c = find_in_stack(b, "dt", dl_stop, 2);
        if ((a > c ? a : c) > 0) pop_to(b, a > c ? a : c);
    }
    if (!strcmp(t, "tr") && (i = find_in_stack(b, "tr", row_stop, 1)) > 0) pop_to(b, i);
    if (!strcmp(t, "td") || !strcmp(t, "th") || !strcmp(t, "tr")) {
        int a = find_in_stack(b, "td", cell_stop, 2), c = find_in_stack(b, "th", cell_stop, 2);
        if ((a > c ? a : c) > 0) pop_to(b, a > c ? a : c);
    }
    if (!strcmp(t, "tbody") || !strcmp(t, "thead") || !strcmp(t, "tfoot")) {
        static const char *const secs[] = { "tbody", "thead", "tfoot" };
        for (unsigned k = 0; k < 3; k++) if ((i = find_in_stack(b, secs[k], sect_stop, 1)) > 0) pop_to(b, i);
    }
    if (!strcmp(t, "option") || !strcmp(t, "optgroup")) {
        if ((i = find_in_stack(b, "option", NULL, 0)) > 0) pop_to(b, i);
        if (!strcmp(t, "optgroup") && (i = find_in_stack(b, "optgroup", NULL, 0)) > 0) pop_to(b, i);
    }
    if (t[0] == 'h' && t[1] >= '1' && t[1] <= '6' && !t[2]) {
        const char *c = b->d->n[cur_node(b)].tag;
        if (c[0] == 'h' && c[1] >= '1' && c[1] <= '6' && !c[2]) b->depth--;
    }
    if (!strcmp(t, "a") && (i = find_in_stack(b, "a", NULL, 0)) > 0) pop_to(b, i);
}

static uint32_t find_ci(const char *s, uint32_t n, uint32_t from, const char *needle)
{
    uint32_t l = (uint32_t)strlen(needle);
    for (uint32_t i = from; i + l <= n; i++) {
        uint32_t k = 0;
        while (k < l && lc(s[i + k]) == needle[k]) k++;
        if (k == l) return i;
    }
    return n;
}

static void build(struct builder *b, const char *s, uint32_t n)
{
    uint32_t i = 0, text_start = 0;
    while (i < n && !b->oom) {
        if (s[i] != '<') { i++; continue; }
        if (i > text_start) text_node(b, s + text_start, i - text_start, 0);
        if (i + 4 <= n && !strncmp(s + i, "<!--", 4)) {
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
            text_node(b, "<", 1, 1);
            i++;
            text_start = i;
            continue;
        }
        uint32_t ns = j;
        while (j < n && s[j] != '>' && !is_ws(s[j]) && s[j] != '/') j++;
        char tag[16];
        uint32_t tl = 0;
        for (uint32_t k = ns; k < j && tl + 1 < sizeof tag; k++) tag[tl++] = lc(s[k]);
        tag[tl] = 0;
        uint32_t as = j;
        char q = 0;
        while (j < n && (q || s[j] != '>')) {
            if (q) { if (s[j] == q) q = 0; }
            else if (s[j] == '"' || s[j] == '\'') q = s[j];
            j++;
        }
        uint32_t ae = j;
        i = j < n ? j + 1 : n;
        text_start = i;
        if (s[ns] == '!' || s[ns] == '?') continue;
        if (closing) {
            if (!strcmp(tag, "body") || !strcmp(tag, "html")) continue;
            if (!strcmp(tag, "head")) { if (!b->in_body) b->depth = 1; continue; }
            if (!strcmp(tag, "br")) { start_body(b); add_child(b, dom_create(b->d, DOM_ELEM, "br")); continue; }
            int k = find_in_stack(b, tag, NULL, 0);
            if (k > 0) pop_to(b, k);
            continue;
        }
        if (!strcmp(tag, "html")) { set_attrs(b, b->d->html, s + as, ae - as); continue; }
        if (!strcmp(tag, "head")) { set_attrs(b, b->d->head, s + as, ae - as); continue; }
        if (!strcmp(tag, "body")) {
            set_attrs(b, b->d->body, s + as, ae - as);
            b->explicit_body = 1;
            start_body(b);
            continue;
        }
        int head = !b->in_body && in_list(tag, head_tags, sizeof head_tags / sizeof head_tags[0]);
        if (!head) start_body(b);
        else if (b->depth == 1) b->st[b->depth++] = b->d->head;
        implied_close(b, tag);
        int32_t e = dom_create(b->d, DOM_ELEM, tag);
        if (e < 0) { b->oom = 1; break; }
        set_attrs(b, e, s + as, ae - as);
        add_child(b, e);
        if (is_void(tag)) continue;
        if (is_raw(tag)) {
            uint32_t close_at = n, k = i;
            char endtag[20];
            uint32_t el = 0;
            endtag[el++] = '<';
            endtag[el++] = '/';
            for (uint32_t c = 0; tag[c] && el + 1 < sizeof endtag; c++) endtag[el++] = tag[c];
            endtag[el] = 0;
            close_at = find_ci(s, n, k, endtag);
            if (close_at > i) {
                int32_t t = -1;
                if (!strcmp(tag, "textarea") || !strcmp(tag, "title")) {
                    /* RCDATA: entities are decoded */
                    b->st[b->depth++] = e;
                    uint32_t from = i;
                    if (!strcmp(tag, "textarea") && from < close_at && s[from] == '\n') from++;
                    text_node(b, s + from, close_at - from, 2);
                    b->depth--;
                } else {
                    char *raw = dup_n(s + i, close_at - i);
                    if (raw) { t = dom_create(b->d, DOM_TEXT, raw); kfree(raw); }
                    if (t >= 0) (void)dom_append(b->d, e, t);
                }
            }
            i = close_at;
            while (i < n && s[i] != '>') i++;
            if (i < n) i++;
            text_start = i;
            continue;
        }
        if (b->depth < DEPTH_MAX) b->st[b->depth++] = e;
    }
    if (i > text_start && !b->oom) text_node(b, s + text_start, i - text_start, 0);
}

int dom_parse(struct dom *d, const char *src, uint32_t len)
{
    memset(d, 0, sizeof *d);
    d->html = d->head = d->body = -1;
    d->html = dom_create(d, DOM_ELEM, "html");
    d->head = dom_create(d, DOM_ELEM, "head");
    d->body = dom_create(d, DOM_ELEM, "body");
    if (d->html < 0 || d->head < 0 || d->body < 0) { dom_free(d); return -ENOMEM; }
    dom_append(d, d->html, d->head);
    dom_append(d, d->html, d->body);
    struct builder *b = kmalloc_zeroed(sizeof *b);
    if (!b) { dom_free(d); return -ENOMEM; }
    b->d = d;
    b->st[0] = d->html;
    b->depth = 1;
    build(b, src, len);
    int oom = b->oom;
    kfree(b);
    d->dirty = 1;
    return oom && d->count < 4 ? -ENOMEM : 0;
}

int dom_set_inner_html(struct dom *d, int32_t node, const char *html, uint32_t len)
{
    if (!valid(d, node) || d->n[node].type != DOM_ELEM) return -EINVAL;
    dom_clear_children(d, node);
    struct builder *b = kmalloc_zeroed(sizeof *b);
    if (!b) return -ENOMEM;
    b->d = d;
    b->st[0] = node;
    b->depth = 1;
    b->in_body = 1;                           /* no <head> handling inside a fragment */
    if (!strcmp(d->n[node].tag, "textarea") || !strcmp(d->n[node].tag, "script") ||
        !strcmp(d->n[node].tag, "style") || !strcmp(d->n[node].tag, "title")) {
        char *t = dup_n(html, len);
        int32_t x = t ? dom_create(d, DOM_TEXT, t) : -1;
        kfree(t);
        if (x >= 0) dom_append(d, node, x);
    } else {
        /* start_body() would reset the stack to <body>: keep it at the node */
        build(b, html, len);
    }
    int oom = b->oom;
    kfree(b);
    d->dirty = 1;
    return oom ? -ENOMEM : 0;
}

/* --------------------------------------------------------------- writing */

struct sbuf { char *b; uint32_t n, cap; int oom; };

static void sb_add(struct sbuf *s, const char *t, uint32_t n)
{
    if (s->oom) return;
    if (s->n + n + 1 > s->cap) {
        uint32_t nc = s->cap ? s->cap : 4096;
        while (nc < s->n + n + 1) nc *= 2;
        if (nc > TEXT_MAX * 4) { s->oom = 1; return; }
        char *nb = kmalloc(nc);
        if (!nb) { s->oom = 1; return; }
        if (s->n) memcpy(nb, s->b, s->n);
        kfree(s->b);
        s->b = nb;
        s->cap = nc;
    }
    memcpy(s->b + s->n, t, n);
    s->n += n;
    s->b[s->n] = 0;
}

static void sb_str(struct sbuf *s, const char *t) { sb_add(s, t, (uint32_t)strlen(t)); }

static void sb_esc(struct sbuf *s, const char *t, int attr)
{
    const char *run = t;
    for (; *t; t++) {
        const char *e = NULL;
        if (*t == '&') e = "&amp;";
        else if (*t == '<') e = "&lt;";
        else if (*t == '>') e = "&gt;";
        else if (attr && *t == '"') e = "&quot;";
        if (e) {
            sb_add(s, run, (uint32_t)(t - run));
            sb_str(s, e);
            run = t + 1;
        }
    }
    sb_add(s, run, (uint32_t)(t - run));
}

static int is_control(const char *t)
{
    return !strcmp(t, "input") || !strcmp(t, "select") || !strcmp(t, "textarea") || !strcmp(t, "button") ||
           !strcmp(t, "form") || !strcmp(t, "a");
}

static void put_num(struct sbuf *s, uint32_t v)
{
    char t[12];
    int k = 0;
    do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    char o[12];
    int j = 0;
    while (k) o[j++] = t[--k];
    sb_add(s, o, (uint32_t)j);
}

static void write_node(const struct dom *d, int32_t i, struct sbuf *s, int tags, int depth)
{
    const struct dom_node *x = &d->n[i];
    if (depth > DEPTH_MAX) return;
    if (x->type == DOM_TEXT) {
        const char *pt = x->parent >= 0 ? d->n[x->parent].tag : "";
        if (!strcmp(pt, "script") || !strcmp(pt, "style")) sb_str(s, x->text);
        else sb_esc(s, x->text, 0);
        return;
    }
    if (x->type == DOM_COMMENT) return;
    if (x->type == DOM_FRAGMENT) {
        for (int32_t c = x->first; c >= 0; c = d->n[c].next) write_node(d, c, s, tags, depth + 1);
        return;
    }
    if (tags && !strcmp(x->tag, "noscript")) return;      /* scripts run: <noscript> does not show */
    sb_str(s, "<");
    sb_str(s, x->tag);
    for (uint32_t k = 0; k < x->nattrs; k++) {
        if (tags && !strcmp(x->attrs[k].name, "data-fjs")) continue;
        sb_str(s, " ");
        sb_str(s, x->attrs[k].name);
        sb_str(s, "=\"");
        sb_esc(s, x->attrs[k].value, 1);
        sb_str(s, "\"");
    }
    if (tags && (x->listen || is_control(x->tag))) {
        sb_str(s, " data-fjs=\"");
        put_num(s, (uint32_t)i);
        sb_str(s, ":");
        put_num(s, x->listen);
        sb_str(s, "\"");
    }
    sb_str(s, ">");
    if (is_void(x->tag)) return;
    for (int32_t c = x->first; c >= 0; c = d->n[c].next) write_node(d, c, s, tags, depth + 1);
    sb_str(s, "</");
    sb_str(s, x->tag);
    sb_str(s, ">");
}

char *dom_html(const struct dom *d, int32_t node, int outer, uint32_t *len)
{
    struct sbuf s = { 0 };
    sb_add(&s, "", 0);
    if (valid(d, node)) {
        if (outer) write_node(d, node, &s, 0, 0);
        else for (int32_t c = d->n[node].first; c >= 0; c = d->n[c].next) write_node(d, c, &s, 0, 1);
    }
    if (s.oom) { kfree(s.b); return NULL; }
    if (len) *len = s.n;
    return s.b;
}

char *dom_serialize(struct dom *d, uint32_t *len)
{
    struct sbuf s = { 0 };
    sb_str(&s, "<!DOCTYPE html>");
    write_node(d, d->html, &s, 1, 0);
    d->dirty = 0;
    if (s.oom) { kfree(s.b); return NULL; }
    if (len) *len = s.n;
    return s.b;
}

static void text_of(const struct dom *d, int32_t i, struct sbuf *s, int depth)
{
    const struct dom_node *x = &d->n[i];
    if (depth > DEPTH_MAX) return;
    if (x->type == DOM_TEXT) { sb_str(s, x->text); return; }
    if (x->type == DOM_COMMENT) return;
    for (int32_t c = x->first; c >= 0; c = d->n[c].next) text_of(d, c, s, depth + 1);
}

char *dom_text_content(const struct dom *d, int32_t node, uint32_t *len)
{
    struct sbuf s = { 0 };
    sb_add(&s, "", 0);
    if (valid(d, node)) text_of(d, node, &s, 0);
    if (s.oom) { kfree(s.b); return NULL; }
    if (len) *len = s.n;
    return s.b;
}

/* ------------------------------------------------------------ selectors */

int32_t dom_by_id(const struct dom *d, const char *id)
{
    /* in document order: walk the tree from <html> */
    int32_t i = d->html;
    while (i >= 0) {
        const char *v = dom_get_attr(d, i, "id");
        if (v && !strcmp(v, id)) return i;
        if (d->n[i].first >= 0) i = d->n[i].first;
        else {
            while (i >= 0 && d->n[i].next < 0) i = d->n[i].parent;
            if (i >= 0) i = d->n[i].next;
        }
    }
    return -1;
}

#define SEL_PARTS 8
#define SEL_ITEMS 6
struct sel_item { char kind; char name[32]; char value[64]; };   /* kind: t # . [ = (attr=value) * */
struct sel_part { struct sel_item it[SEL_ITEMS]; int n; int comb; };   /* comb: to the left: 1 desc, 2 child */

/* One selector of a list: its parts, left to right. 0 or -1. */
static int parse_sel(const char *s, uint32_t n, struct sel_part *p, int *np)
{
    uint32_t i = 0;
    int k = 0;
    int comb = 0;
    while (i < n) {
        while (i < n && is_ws(s[i])) { i++; if (k && !comb) comb = 1; }
        if (i >= n) break;
        if (s[i] == '>') { comb = 2; i++; continue; }
        if (s[i] == '+' || s[i] == '~') return -1;
        if (k >= SEL_PARTS) return -1;
        struct sel_part *pp = &p[k];
        memset(pp, 0, sizeof *pp);
        pp->comb = k ? (comb ? comb : 1) : 0;
        comb = 0;
        while (i < n && !is_ws(s[i]) && s[i] != '>') {
            if (pp->n >= SEL_ITEMS) return -1;
            struct sel_item *it = &pp->it[pp->n];
            char c = s[i];
            uint32_t st, l;
            if (c == '*') { it->kind = '*'; i++; pp->n++; continue; }
            if (c == '#' || c == '.') { it->kind = c; i++; }
            else if (c == '[') {
                i++;
                st = i;
                while (i < n && s[i] != ']' && s[i] != '=' && s[i] != '~' && s[i] != '^' && s[i] != '$' &&
                       s[i] != '*' && s[i] != '|') i++;
                l = i - st < sizeof it->name - 1 ? i - st : sizeof it->name - 1;
                for (uint32_t q = 0; q < l; q++) it->name[q] = lc(s[st + q]);
                it->kind = '[';
                if (i < n && s[i] != ']' && s[i] != '=') return -1;   /* ~= ^= and friends */
                if (i < n && s[i] == '=') {
                    i++;
                    char qc = (i < n && (s[i] == '"' || s[i] == '\'')) ? s[i++] : 0;
                    st = i;
                    while (i < n && (qc ? s[i] != qc : s[i] != ']')) i++;
                    l = i - st < sizeof it->value - 1 ? i - st : sizeof it->value - 1;
                    memcpy(it->value, s + st, l);
                    it->kind = '=';
                    if (qc && i < n) i++;
                }
                if (i < n && s[i] == ']') i++;
                pp->n++;
                continue;
            } else if (c == ':') return -1;                  /* pseudo-classes: not supported */
            else it->kind = 't';
            st = i;
            while (i < n && (s[i] == '-' || s[i] == '_' || (s[i] >= '0' && s[i] <= '9') ||
                             (s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') ||
                             (unsigned char)s[i] >= 0x80)) i++;
            l = i - st < sizeof it->name - 1 ? i - st : sizeof it->name - 1;
            if (!l) return -1;
            for (uint32_t q = 0; q < l; q++) it->name[q] = it->kind == 't' ? lc(s[st + q]) : s[st + q];
            pp->n++;
        }
        k++;
    }
    *np = k;
    return k ? 0 : -1;
}

static int has_class(const char *list, const char *c)
{
    uint32_t cl = (uint32_t)strlen(c);
    const char *p = list;
    while (*p) {
        while (*p && is_ws(*p)) p++;
        const char *st = p;
        while (*p && !is_ws(*p)) p++;
        if ((uint32_t)(p - st) == cl && !memcmp(st, c, cl)) return 1;
    }
    return 0;
}

static int match_part(const struct dom *d, int32_t node, const struct sel_part *p)
{
    const struct dom_node *x = &d->n[node];
    if (x->type != DOM_ELEM) return 0;
    for (int k = 0; k < p->n; k++) {
        const struct sel_item *it = &p->it[k];
        const char *v;
        switch (it->kind) {
        case '*': break;
        case 't': if (strcmp(x->tag, it->name)) return 0; break;
        case '#': v = dom_get_attr(d, node, "id"); if (!v || strcmp(v, it->name)) return 0; break;
        case '.': v = dom_get_attr(d, node, "class"); if (!v || !has_class(v, it->name)) return 0; break;
        case '[': if (!dom_get_attr(d, node, it->name)) return 0; break;
        case '=': v = dom_get_attr(d, node, it->name); if (!v || strcmp(v, it->value)) return 0; break;
        default: return 0;
        }
    }
    return 1;
}

static int match_from(const struct dom *d, int32_t node, const struct sel_part *p, int k)
{
    if (!match_part(d, node, &p[k])) return 0;
    if (k == 0) return 1;
    if (p[k].comb == 2) {
        int32_t par = d->n[node].parent;
        return par >= 0 && match_from(d, par, p, k - 1);
    }
    for (int32_t a = d->n[node].parent; a >= 0; a = d->n[a].parent)
        if (match_from(d, a, p, k - 1)) return 1;
    return 0;
}

/* A selector list: each selector into parts; matches node? (-1: not understood) */
static int match_list(const struct dom *d, int32_t node, const char *sel)
{
    const char *s = sel;
    int any = 0;
    while (*s) {
        const char *e = s;
        while (*e && *e != ',') e++;
        struct sel_part parts[SEL_PARTS];
        int np = 0;
        if (parse_sel(s, (uint32_t)(e - s), parts, &np) < 0) return -1;
        if (!any && match_from(d, node, parts, np - 1)) any = 1;
        s = *e ? e + 1 : e;
    }
    return any;
}

int dom_matches(const struct dom *d, int32_t node, const char *sel)
{
    if (!valid(d, node)) return 0;
    return match_list(d, node, sel) == 1;
}

int dom_query(const struct dom *d, int32_t root, const char *sel, int32_t *out, int max)
{
    if (!valid(d, root)) return 0;
    {
        int32_t probe = root;
        if (match_list(d, probe, sel) < 0) return -1;     /* check the syntax once */
    }
    int found = 0;
    int32_t i = d->n[root].first;
    while (i >= 0) {
        if (d->n[i].type == DOM_ELEM && match_list(d, i, sel) == 1) {
            if (out && found < max) out[found] = i;
            found++;
            if (out && found >= max) return found;
        }
        if (d->n[i].first >= 0) i = d->n[i].first;
        else {
            while (i >= 0 && i != root && d->n[i].next < 0) i = d->n[i].parent;
            if (i < 0 || i == root) break;
            i = d->n[i].next;
        }
    }
    return found;
}
