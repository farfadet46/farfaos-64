/* ============================================================================
 * devtools.c -- the Navigateur's developer tools (see desktop/devtools.h)
 *
 * Each tab is a list of items (a console line, a request, a line of the
 * tree or of the source), shown in a fixed-width font and wrapped at the
 * panel's width; a filter keeps the items that contain its text. Rows are
 * counted in bytes (an accented letter takes two): cheap enough for a
 * source of several megabytes.
 * ============================================================================ */

#include "desktop/devtools.h"
#include "desktop/clipboard.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/spinlock.h"
#include "kernel/errno.h"
#include "libc/string.h"

#define DT_TABS      4
#define DT_HEAD_H    30
#define DT_INPUT_H   28
#define DT_NETHEAD_H 20
#define DT_ROW_H     17
#define DT_FONT      12
#define DT_CON_MAX   4000
#define DT_NET_MAX   1500
#define DT_INBOX_MAX 6000
#define DT_HIST      32
#define DT_ITEM_MAX  (256u * 1024u)       /* longer console lines are cut */
#define DT_MIN_H     140

enum { M_LOG = 1, M_NET, M_SRC, M_TREE };

struct dt_msg {
    struct dt_msg *next;
    uint8_t  type, lvl;
    uint32_t gen;
    char    *s;
    uint32_t len;
};

struct dt_item { char *s; uint32_t len; uint8_t style; uint8_t owned; };

struct dt_list {
    struct dt_item *it;
    uint32_t n, cap;
    uint32_t *vis, *cum;          /* visible items, rows before each */
    uint32_t nvis, vcap, total;
    uint32_t built;               /* items looked at for vis */
    int32_t  cols;                /* vis built for this width ... */
    char     filt[64];            /* ... and this filter */
    int32_t  scroll;              /* first row shown */
    int32_t  sel;                 /* selected item (index in it), -1 */
    int      stick;               /* follow the end as items come */
    char    *buf;                 /* the text the items point into (tree, source) */
    uint32_t buf_len;
};

struct devtools {
    spinlock_t     lock;
    struct dt_msg *in_head, *in_tail;
    uint32_t       in_n;
    volatile uint32_t gen;
    struct dt_list l[DT_TABS];
    uint32_t       nerr, nwarn;
    int            tab;
    int            focus;          /* 0 none, 1 the list, 2 the console's line, 3 the filter */
    app_field_t    input, filter;
    char          *hist[DT_HIST];
    int            nhist, hpos;
    char          *eval;
    int32_t        height;         /* 0: the default (2/5 of the window) */
    int            resizing, dragging_input, dragging_filter;
    int32_t        res_y0, res_h0;
    int            hover;          /* button under the pointer */
    int            tree_wanted;
};

/* ------------------------------------------------------------------ queue */

struct devtools *dt_new(void)
{
    struct devtools *d = kmalloc_zeroed(sizeof *d);
    if (!d) return NULL;
    d->lock = (spinlock_t)SPINLOCK_INIT;
    for (int i = 0; i < DT_TABS; i++) { d->l[i].sel = -1; d->l[i].stick = 1; d->l[i].cols = -1; }
    d->hover = -1;
    return d;
}

static void list_clear(struct dt_list *l)
{
    for (uint32_t i = 0; i < l->n; i++) if (l->it[i].owned) kfree(l->it[i].s);
    l->n = 0;
    l->nvis = 0;
    l->total = 0;
    l->built = 0;
    l->scroll = 0;
    l->sel = -1;
    l->stick = 1;
    kfree(l->buf);
    l->buf = NULL;
    l->buf_len = 0;
}

static void list_free(struct dt_list *l)
{
    list_clear(l);
    kfree(l->it);
    kfree(l->vis);
    kfree(l->cum);
}

static void msg_free(struct dt_msg *m)
{
    while (m) { struct dt_msg *n = m->next; kfree(m->s); kfree(m); m = n; }
}

void dt_free(struct devtools *d)
{
    if (!d) return;
    msg_free(d->in_head);
    for (int i = 0; i < DT_TABS; i++) list_free(&d->l[i]);
    for (int i = 0; i < d->nhist; i++) kfree(d->hist[i]);
    kfree(d->eval);
    kfree(d);
}

/* s is taken (heap) */
static void post(struct devtools *d, int type, int lvl, uint32_t gen, char *s, uint32_t len)
{
    if (!d) { kfree(s); return; }
    if (gen != __atomic_load_n(&d->gen, __ATOMIC_ACQUIRE)) { kfree(s); return; }
    struct dt_msg *m = kmalloc(sizeof *m);
    if (!m) { kfree(s); return; }
    m->next = NULL;
    m->type = (uint8_t)type;
    m->lvl = (uint8_t)lvl;
    m->gen = gen;
    m->s = s;
    m->len = len;
    uint64_t irq;
    spin_lock_irqsave(&d->lock, &irq);
    int full = d->in_n >= DT_INBOX_MAX && type != M_SRC && type != M_TREE;
    if (!full) {
        if (d->in_tail) d->in_tail->next = m; else d->in_head = m;
        d->in_tail = m;
        d->in_n++;
    }
    spin_unlock_irqrestore(&d->lock, irq);
    if (full) msg_free(m);
}

static char *dup_n(const char *s, uint32_t len)
{
    char *c = kmalloc(len + 1);
    if (!c) return NULL;
    memcpy(c, s, len);
    c[len] = 0;
    return c;
}

void dt_log(struct devtools *d, uint32_t gen, int level, const char *s, uint32_t len)
{
    if (!d || !s) return;
    if (len > DT_ITEM_MAX) len = DT_ITEM_MAX;
    char *c = dup_n(s, len);
    if (c) post(d, M_LOG, level, gen, c, len);
}

static uint32_t put_s(char *o, uint32_t at, uint32_t cap, const char *s)
{
    while (*s && at + 1 < cap) o[at++] = *s++;
    o[at] = 0;
    return at;
}

static uint32_t pad_to(char *o, uint32_t at, uint32_t cap, uint32_t col)
{
    while (at < col && at + 1 < cap) o[at++] = ' ';
    o[at] = 0;
    return at;
}

static void fmt_size(uint32_t v, char *out, uint32_t cap)
{
    if (v < 1024) snprintf(out, cap, "%u o", v);
    else if (v < 1024u * 1024u) snprintf(out, cap, "%u,%u Ko", v / 1024, (v % 1024) * 10 / 1024);
    else snprintf(out, cap, "%u,%u Mo", v / (1024u * 1024u), (v % (1024u * 1024u)) * 10 / (1024u * 1024u));
}

static const char *err_text(int err)
{
    switch (-err) {
    case ENOENT:       return "introuvable";
    case ENOMEM:       return "m\xc3\xa9moire insuffisante";
    case EACCES:       return "refus\xc3\xa9";
    case EINVAL:       return "adresse non prise en charge";
    case EFBIG:        return "trop grand";
    case E2BIG:        return "trop grand";
    case EIO:          return "erreur de lecture";
    case ETIMEDOUT:    return "d\xc3\xa9lai d\xc3\xa9pass\xc3\xa9";
    case ECONNREFUSED: return "connexion refus\xc3\xa9" "e";
    case ECONNRESET:   return "connexion coup\xc3\xa9" "e";
    case EHOSTUNREACH: return "serveur injoignable";
    case ENETUNREACH:  return "r\xc3\xa9seau injoignable";
    case EKEYREJECTED: return "certificat refus\xc3\xa9";
    default:  return "\xc3\xa9" "chec";
    }
}

void dt_net(struct devtools *d, uint32_t gen, const char *method, const char *kind, const char *url,
            int status, int err, uint32_t size, uint32_t ms)
{
    if (!d) return;
    char head[160];
    uint32_t o = 0;
    char t[48];
    if (err) snprintf(t, sizeof t, "%s", err_text(err));
    else snprintf(t, sizeof t, "%d", status);
    o = put_s(head, o, sizeof head, t);
    o = pad_to(head, o, sizeof head, err ? (o + 2) : 6);
    o = put_s(head, o, sizeof head, method ? method : "GET");
    o = pad_to(head, o, sizeof head, (o > 12 ? o + 1 : 12));
    o = put_s(head, o, sizeof head, kind ? kind : "");
    o = pad_to(head, o, sizeof head, (o > 22 ? o + 1 : 22));
    fmt_size(size, t, sizeof t);
    o = put_s(head, o, sizeof head, err ? "-" : t);
    o = pad_to(head, o, sizeof head, (o > 33 ? o + 1 : 33));
    snprintf(t, sizeof t, "%u ms", ms);
    o = put_s(head, o, sizeof head, t);
    o = pad_to(head, o, sizeof head, (o > 43 ? o + 1 : 43));
    uint32_t ul = url ? (uint32_t)strlen(url) : 0;
    char *line = kmalloc(o + ul + 1);
    if (!line) return;
    memcpy(line, head, o);
    if (ul) memcpy(line + o, url, ul);
    line[o + ul] = 0;
    int bad = err || status >= 400 || status == 0;
    post(d, M_NET, bad ? 2 : (status >= 300 ? 1 : 0), gen, line, o + ul);
    if (bad) {                                         /* Firefox says it in the console too */
        char m[1200];
        snprintf(m, sizeof m, "[r\xc3\xa9seau] %s %s : %s", method ? method : "GET", url ? url : "",
                 err ? err_text(err) : t);
        if (!err) snprintf(m, sizeof m, "[r\xc3\xa9seau] %s %s : r\xc3\xa9ponse %d", method ? method : "GET",
                           url ? url : "", status);
        dt_log(d, gen, DT_WARN, m, (uint32_t)strlen(m));
    }
}

void dt_source(struct devtools *d, uint32_t gen, const char *s, uint32_t len)
{
    if (!d || !s) return;
    char *c = dup_n(s, len);
    if (c) post(d, M_SRC, 0, gen, c, len);
}

void dt_tree(struct devtools *d, uint32_t gen, char *s, uint32_t len)
{
    if (!d) { kfree(s); return; }
    if (!s) return;
    post(d, M_TREE, 0, gen, s, len);
}

/* ------------------------------------------------------------------ lists */

static int list_grow(struct dt_list *l, uint32_t need)
{
    if (need <= l->cap) return 0;
    uint32_t nc = l->cap ? l->cap * 2 : 256;
    while (nc < need) nc *= 2;
    struct dt_item *n = krealloc(l->it, nc * sizeof *n);
    if (!n) return -1;
    l->it = n;
    l->cap = nc;
    return 0;
}

static void list_add(struct dt_list *l, char *s, uint32_t len, int style, int owned, uint32_t max)
{
    if (l->n >= max) {                                 /* drop the oldest quarter */
        uint32_t drop = max / 4;
        for (uint32_t i = 0; i < drop; i++) if (l->it[i].owned) kfree(l->it[i].s);
        memmove(l->it, l->it + drop, (l->n - drop) * sizeof *l->it);
        l->n -= drop;
        l->cols = -1;                                  /* vis is rebuilt */
        if (l->sel >= 0) l->sel = l->sel >= (int32_t)drop ? l->sel - (int32_t)drop : -1;
    }
    if (list_grow(l, l->n + 1)) { if (owned) kfree(s); return; }
    l->it[l->n].s = s;
    l->it[l->n].len = len;
    l->it[l->n].style = (uint8_t)style;
    l->it[l->n].owned = (uint8_t)owned;
    l->n++;
}

/* text cut into lines (the list keeps the text) */
static void list_set_text(struct dt_list *l, char *s, uint32_t len)
{
    list_clear(l);
    l->buf = s;
    l->buf_len = len;
    uint32_t a = 0;
    for (uint32_t i = 0; i <= len; i++) {
        if (i == len || s[i] == '\n') {
            uint32_t e = i;
            if (e > a && s[e - 1] == '\r') e--;
            if (i < len || e > a) list_add(l, s + a, e - a, 0, 0, 0xFFFFFFFFu);
            a = i + 1;
        }
    }
    l->stick = 0;
    l->cols = -1;
}

static char low(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

static int has_ci(const char *s, uint32_t len, const char *f)
{
    if (!f[0]) return 1;
    uint32_t fl = (uint32_t)strlen(f);
    if (fl > len) return 0;
    char f0 = low(f[0]);
    for (uint32_t i = 0; i + fl <= len; i++) {
        if (low(s[i]) != f0) continue;
        uint32_t k = 1;
        while (k < fl && low(s[i + k]) == low(f[k])) k++;
        if (k == fl) return 1;
    }
    return 0;
}

static uint32_t rows_of(const struct dt_item *it, int32_t cols)
{
    if (cols < 8) cols = 8;
    uint32_t r = (it->len + (uint32_t)cols - 1) / (uint32_t)cols;
    return r ? r : 1;
}

/* vis and cum up to date for this width and filter */
static void list_sync(struct dt_list *l, int32_t cols, const char *filt)
{
    if (cols != l->cols || strcmp(filt, l->filt)) {
        l->cols = cols;
        uint32_t k = 0;
        while (filt[k] && k + 1 < sizeof l->filt) { l->filt[k] = filt[k]; k++; }
        l->filt[k] = 0;
        l->nvis = 0;
        l->total = 0;
        l->built = 0;
    }
    if (l->built > l->n) { l->built = 0; l->nvis = 0; l->total = 0; }
    for (; l->built < l->n; l->built++) {
        struct dt_item *it = &l->it[l->built];
        if (!has_ci(it->s, it->len, l->filt)) continue;
        if (l->nvis >= l->vcap) {
            uint32_t nc = l->vcap ? l->vcap * 2 : 256;
            uint32_t *a = krealloc(l->vis, nc * sizeof *a), *b;
            if (!a) break;
            l->vis = a;
            b = krealloc(l->cum, nc * sizeof *b);
            if (!b) break;
            l->cum = b;
            l->vcap = nc;
        }
        l->vis[l->nvis] = l->built;
        l->cum[l->nvis] = l->total;
        l->nvis++;
        l->total += rows_of(it, cols);
    }
}

/* the visible item holding this row */
static int32_t vis_at_row(const struct dt_list *l, uint32_t row)
{
    if (!l->nvis || row >= l->total) return -1;
    uint32_t lo = 0, hi = l->nvis - 1;
    while (lo < hi) {
        uint32_t mid = (lo + hi + 1) / 2;
        if (l->cum[mid] <= row) lo = mid; else hi = mid - 1;
    }
    return (int32_t)lo;
}

static int32_t vis_of_item(const struct dt_list *l, int32_t item)
{
    if (item < 0) return -1;
    uint32_t lo = 0, hi = l->nvis;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (l->vis[mid] < (uint32_t)item) lo = mid + 1; else hi = mid;
    }
    return lo < l->nvis && l->vis[lo] == (uint32_t)item ? (int32_t)lo : -1;
}

/* ------------------------------------------------------------------ drain */

void dt_reset(struct devtools *d, uint32_t gen)
{
    if (!d) return;
    uint64_t irq;
    spin_lock_irqsave(&d->lock, &irq);
    struct dt_msg *m = d->in_head;
    d->in_head = d->in_tail = NULL;
    d->in_n = 0;
    __atomic_store_n(&d->gen, gen, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&d->lock, irq);
    msg_free(m);
    for (int i = 0; i < DT_TABS; i++) list_clear(&d->l[i]);
    d->nerr = d->nwarn = 0;
    d->tree_wanted = d->tab == 1;
}

int dt_drain(struct devtools *d)
{
    if (!d) return 0;
    uint64_t irq;
    spin_lock_irqsave(&d->lock, &irq);
    struct dt_msg *m = d->in_head;
    d->in_head = d->in_tail = NULL;
    d->in_n = 0;
    uint32_t gen = d->gen;
    spin_unlock_irqrestore(&d->lock, irq);
    int changed = 0;
    while (m) {
        struct dt_msg *n = m->next;
        if (m->gen == gen) {
            switch (m->type) {
            case M_LOG:
                if (m->lvl == DT_ERR) d->nerr++;
                if (m->lvl == DT_WARN) d->nwarn++;
                list_add(&d->l[0], m->s, m->len, m->lvl, 1, DT_CON_MAX);
                m->s = NULL;
                changed |= d->tab == 0 ? 1 : 2;
                break;
            case M_NET:
                list_add(&d->l[2], m->s, m->len, m->lvl, 1, DT_NET_MAX);
                m->s = NULL;
                changed |= d->tab == 2 ? 1 : 0;
                break;
            case M_SRC:
                list_set_text(&d->l[3], m->s, m->len);
                m->s = NULL;
                changed |= d->tab == 3 ? 1 : 0;
                break;
            case M_TREE:
                {
                    int32_t keep = d->l[1].scroll;
                    list_set_text(&d->l[1], m->s, m->len);
                    d->l[1].scroll = keep;
                }
                m->s = NULL;
                changed |= d->tab == 1 ? 1 : 0;
                break;
            default: break;
            }
        }
        kfree(m->s);
        kfree(m);
        m = n;
    }
    return changed != 0;
}

uint32_t dt_errors(const struct devtools *d) { return d ? d->nerr : 0; }

const char *dt_source_text(const struct devtools *d, uint32_t *len)
{
    if (!d || !d->l[3].buf) return NULL;
    *len = d->l[3].buf_len;
    return d->l[3].buf;
}

int32_t dt_height(const struct devtools *d, int32_t client_h)
{
    int32_t h = d && d->height ? d->height : client_h * 2 / 5;
    int32_t max = client_h - 44 - 24 - 80;
    if (h > max) h = max;
    if (h < DT_MIN_H) h = DT_MIN_H;
    return h;
}

void dt_show_tab(struct devtools *d, int tab)
{
    if (!d || tab < 0 || tab >= DT_TABS) return;
    d->tab = tab;
    if (tab == 1) d->tree_wanted = 1;
}

int dt_tab(const struct devtools *d) { return d ? d->tab : 0; }
int dt_focused(const struct devtools *d) { return d && d->focus != 0; }

void dt_blur(struct devtools *d)
{
    if (!d) return;
    d->focus = 0;
    d->input.focused = 0;
    d->filter.focused = 0;
}

int dt_capturing(const struct devtools *d)
{
    return d && (d->resizing || d->dragging_input || d->dragging_filter);
}

char *dt_take_eval(struct devtools *d)
{
    if (!d) return NULL;
    char *s = d->eval;
    d->eval = NULL;
    return s;
}

/* ------------------------------------------------------------------ paint */

static const char *const s_tab_name[DT_TABS] = { "Console", "\xc3\x89l\xc3\xa9ments", "R\xc3\xa9seau", "Source" };

struct dt_geo {
    int32_t tab_x[DT_TABS], tab_w[DT_TABS];
    int32_t filt_x, filt_w;
    int32_t b1_x, b1_w;            /* "Copier tout" */
    int32_t b2_x, b2_w;            /* "Effacer" / "Actualiser" (0: none) */
    int32_t close_x;
    int32_t body_y, body_h;        /* the list, panel coordinates */
    int32_t cw;                    /* a character's width */
    int32_t cols;
};

static void geo(const struct devtools *d, int32_t w, int32_t h, struct dt_geo *g)
{
    int32_t x = 8;
    for (int i = 0; i < DT_TABS; i++) {
        int32_t tw = app_text_w(s_tab_name[i], 13, 0) + 18;
        if (i == 0 && (d->nerr || d->nwarn)) tw += 64;
        g->tab_x[i] = x;
        g->tab_w[i] = tw;
        x += tw + 2;
    }
    g->close_x = w - 30;
    g->b1_w = app_text_w("Copier tout", 12, 0) + 16;
    g->b1_x = g->close_x - 8 - g->b1_w;
    const char *b2 = d->tab == 0 ? "Effacer" : d->tab == 1 ? "Actualiser" : NULL;
    g->b2_w = b2 ? app_text_w(b2, 12, 0) + 16 : 0;
    g->b2_x = g->b1_x - (b2 ? g->b2_w + 6 : 0);
    g->filt_w = 200;
    g->filt_x = g->b2_x - 8 - g->filt_w;
    if (g->filt_x < x + 8) { g->filt_w = g->b2_x - 8 - (x + 8); g->filt_x = x + 8; }
    if (g->filt_w < 60) g->filt_w = 0;
    g->body_y = DT_HEAD_H + (d->tab == 2 ? DT_NETHEAD_H : 0);
    g->body_h = h - g->body_y - (d->tab == 0 ? DT_INPUT_H : 0);
    if (g->body_h < 0) g->body_h = 0;
    g->cw = app_text_w("0", DT_FONT, AF_MONO);
    if (g->cw < 4) g->cw = 7;
    g->cols = (w - 16 - 12) / g->cw;
    if (g->cols < 8) g->cols = 8;
}

static void small_button(app_canvas_t *c, int32_t x, int32_t y, int32_t w, const char *s, int hover)
{
    app_round(c, x, y, w, 22, 4, hover ? AW_HOVER : AW_CARD);
    app_frame(c, x, y, w, 22, AW_BORDER);
    app_text(c, x + 8, y + 4, s, 12, 0, AW_TEXT);
}

static uint32_t style_fg(int tab, int st)
{
    if (tab == 0) {
        switch (st) {
        case DT_ERR:  return 0xFFFF8A80u;
        case DT_WARN: return 0xFFFFD166u;
        case DT_CODE: return 0xFFB0B0B0u;
        case DT_IN:   return AW_ACCENT;
        case DT_OUT:  return 0xFF9CDCFEu;
        case DT_INFO: return AW_TEXT2;
        default:      return AW_TEXT;
        }
    }
    if (tab == 2) return st == 2 ? 0xFFFF8A80u : st == 1 ? 0xFFFFD166u : AW_TEXT;
    return AW_TEXT;
}

static uint32_t style_bg(int tab, int st)
{
    if (tab == 0 && st == DT_ERR) return 0x30FF3030u;
    if (tab == 0 && st == DT_WARN) return 0x24FFB020u;
    if (tab == 2 && st == 2) return 0x24FF3030u;
    return 0;
}

/* one row of an item: bytes [a, b) adjusted not to cut a UTF-8 sequence */
static void paint_row(app_canvas_t *c, int32_t x, int32_t y, const struct dt_item *it, uint32_t row, int32_t cols,
                      uint32_t fg)
{
    uint32_t a = row * (uint32_t)cols, b = a + (uint32_t)cols;
    if (b > it->len) b = it->len;
    while (a < b && a > 0 && ((unsigned char)it->s[a] & 0xC0) == 0x80) a++;
    while (b < it->len && b > a && ((unsigned char)it->s[b] & 0xC0) == 0x80) b++;
    char buf[1024];
    uint32_t n = 0;
    for (uint32_t k = a; k < b && n + 1 < sizeof buf; k++) {
        char ch = it->s[k];
        buf[n++] = ch == '\t' || ch == '\r' || ch == '\n' ? ' ' : ch;
    }
    buf[n] = 0;
    app_text(c, x, y, buf, DT_FONT, AF_MONO, fg);
}

void dt_paint(struct devtools *d, app_canvas_t *pc, int32_t x, int32_t y, int32_t w, int32_t h)
{
    app_canvas_t c;
    if (!d || w < 50 || h < 40 || app_canvas_sub(pc, x, y, (uint32_t)w, (uint32_t)h, &c)) return;
    struct dt_geo g;
    geo(d, w, h, &g);
    app_fill(&c, 0, 0, w, h, AW_BG);
    app_fill(&c, 0, 0, w, 1, AW_BORDER);
    app_fill(&c, 0, 1, w, DT_HEAD_H - 1, AW_SIDE);
    app_fill(&c, 0, DT_HEAD_H - 1, w, 1, AW_BORDER);
    for (int i = 0; i < DT_TABS; i++) {
        int on = i == d->tab;
        if (d->hover == 10 + i && !on) app_fill(&c, g.tab_x[i], 1, g.tab_w[i], DT_HEAD_H - 2, AW_HOVER);
        app_text(&c, g.tab_x[i] + 9, 8, s_tab_name[i], 13, on ? AF_BOLD : 0, on ? AW_TEXT : AW_TEXT2);
        if (on) app_fill(&c, g.tab_x[i] + 4, DT_HEAD_H - 3, g.tab_w[i] - 8, 2, AW_ACCENT);
        if (i == 0 && (d->nerr || d->nwarn)) {
            char t[32];
            int32_t tx = g.tab_x[i] + 9 + app_text_w(s_tab_name[i], 13, on ? AF_BOLD : 0) + 8;
            if (d->nerr) {
                snprintf(t, sizeof t, "%u", d->nerr);
                app_round(&c, tx, 7, app_text_w(t, 11, AF_BOLD) + 10, 16, 8, 0xFFD13438u);
                app_text(&c, tx + 5, 8, t, 11, AF_BOLD, 0xFFFFFFFFu);
                tx += app_text_w(t, 11, AF_BOLD) + 14;
            }
            if (d->nwarn) {
                snprintf(t, sizeof t, "%u", d->nwarn);
                app_round(&c, tx, 7, app_text_w(t, 11, AF_BOLD) + 10, 16, 8, 0xFFC08000u);
                app_text(&c, tx + 5, 8, t, 11, AF_BOLD, 0xFFFFFFFFu);
            }
        }
    }
    if (g.filt_w) app_field_paint(&c, &d->filter, g.filt_x, 4, g.filt_w, 22, "Filtrer");
    if (g.b2_w) small_button(&c, g.b2_x, 4, g.b2_w, d->tab == 0 ? "Effacer" : "Actualiser", d->hover == 2);
    small_button(&c, g.b1_x, 4, g.b1_w, "Copier tout", d->hover == 1);
    app_icon(&c, ICON_CLOSE, 16, g.close_x + 4, 7);

    struct dt_list *l = &d->l[d->tab];
    list_sync(l, g.cols, d->filter.text);
    int32_t vrows = g.body_h / DT_ROW_H;
    if (vrows < 1) vrows = 1;
    int32_t maxs = (int32_t)l->total - vrows;
    if (maxs < 0) maxs = 0;
    if (l->stick) l->scroll = maxs;
    if (l->scroll > maxs) l->scroll = maxs;
    if (l->scroll < 0) l->scroll = 0;

    if (d->tab == 2) {
        app_fill(&c, 0, DT_HEAD_H, w, DT_NETHEAD_H, AW_CARD);
        static const char hdr[] = "\xc3\x89tat  M\xc3\xa9thode Type      Taille     Dur\xc3\xa9" "e     Adresse";
        app_text(&c, 8, DT_HEAD_H + 3, hdr, DT_FONT, AF_MONO | AF_BOLD, AW_TEXT2);
    }
    app_canvas_t body;
    if (g.body_h > 0 && !app_canvas_sub(&c, 0, g.body_y, (uint32_t)w, (uint32_t)g.body_h, &body)) {
        if (!l->n) {
            const char *empty =
                d->tab == 0 ? "Aucun message. Les erreurs et les console.log() de la page s'affichent ici ; "
                              "la ligne du bas ex\xc3\xa9" "cute du JavaScript dans la page." :
                d->tab == 1 ? "L'arbre du document appara\xc3\xaet ici (bouton Actualiser)." :
                d->tab == 2 ? "Aucune requ\xc3\xaate pour l'instant : rechargez la page (F5) pour tout voir." :
                              "La source de la page appara\xc3\xaet ici quand elle est charg\xc3\xa9" "e.";
            app_text_wrap(&body, 12, 8, w - 24, empty, 13, 0, AW_TEXT3, 18);
        } else if (!l->nvis) {
            app_text(&body, 12, 8, "Rien ne correspond au filtre.", 13, 0, AW_TEXT3);
        }
        int32_t vi = vis_at_row(l, (uint32_t)l->scroll);
        int32_t row_y = 0;
        while (vi >= 0 && (uint32_t)vi < l->nvis && row_y < g.body_h) {
            const struct dt_item *it = &l->it[l->vis[vi]];
            uint32_t r0 = (uint32_t)l->scroll > l->cum[vi] && row_y == 0 ? (uint32_t)l->scroll - l->cum[vi] : 0;
            uint32_t nr = rows_of(it, g.cols);
            int32_t ih = (int32_t)(nr - r0) * DT_ROW_H;
            uint32_t bg = (int32_t)l->vis[vi] == l->sel ? AW_SEL : style_bg(d->tab, it->style);
            if (bg) app_fill(&body, 0, row_y, w, ih, bg);
            uint32_t fg = style_fg(d->tab, it->style);
            for (uint32_t r = r0; r < nr && row_y < g.body_h; r++) {
                paint_row(&body, 8, row_y + 2, it, r, g.cols, fg);
                row_y += DT_ROW_H;
            }
            if (d->tab == 0 && row_y < g.body_h) app_fill(&body, 0, row_y - 1, w, 1, 0x18FFFFFFu);
            vi++;
        }
        if ((int32_t)l->total > vrows) {
            int32_t th = g.body_h * vrows / (int32_t)l->total;
            if (th < 20) th = 20;
            int32_t ty = maxs ? (g.body_h - th) * l->scroll / maxs : 0;
            app_round(&body, w - 9, ty + 1, 5, th - 2, 2, 0x70808080u);
        }
    }
    if (d->tab == 0) {
        int32_t iy = h - DT_INPUT_H;
        app_fill(&c, 0, iy, w, 1, AW_BORDER);
        app_text(&c, 10, iy + 6, "\xc2\xbb", 14, AF_BOLD, AW_ACCENT);
        app_field_paint(&c, &d->input, 26, iy + 3, w - 34, DT_INPUT_H - 6,
                        "JavaScript \xc3\xa0 ex\xc3\xa9" "cuter dans la page (Entr\xc3\xa9" "e)");
    }
}

/* ------------------------------------------------------------------ input */

static void copy_items(struct devtools *d, int all)
{
    struct dt_list *l = &d->l[d->tab];
    if (!all) {
        if (l->sel < 0 || (uint32_t)l->sel >= l->n) return;
        clipboard_set_text(l->it[l->sel].s, l->it[l->sel].len);
        return;
    }
    uint32_t total = 0;
    for (uint32_t i = 0; i < l->nvis; i++) {
        total += l->it[l->vis[i]].len + 1;
        if (total >= CLIPBOARD_MAX) break;
    }
    if (!total) return;
    if (total > CLIPBOARD_MAX) total = CLIPBOARD_MAX;
    char *s = kmalloc(total + 1);
    if (!s) return;
    uint32_t o = 0;
    for (uint32_t i = 0; i < l->nvis && o < total; i++) {
        const struct dt_item *it = &l->it[l->vis[i]];
        uint32_t n = it->len;
        if (o + n + 1 > total) n = total - o - 1;
        memcpy(s + o, it->s, n);
        o += n;
        s[o++] = '\n';
    }
    clipboard_set_text(s, o);
    kfree(s);
}

static void scroll_by(struct devtools *d, int32_t rows)
{
    struct dt_list *l = &d->l[d->tab];
    l->scroll += rows;
    if (l->scroll < 0) l->scroll = 0;
    l->stick = 0;
    if (rows > 0 && (uint32_t)l->scroll + 4 >= l->total) l->stick = 1;  /* back at the end: follow it */
}

int dt_wheel(struct devtools *d, int32_t notches)
{
    if (!d) return 0;
    scroll_by(d, notches * 3);
    return DT_A_REDRAW;
}

static void add_input(struct devtools *d, const char *s)
{
    if (d->nhist && !strcmp(d->hist[d->nhist - 1], s)) { d->hpos = d->nhist; return; }
    if (d->nhist == DT_HIST) {
        kfree(d->hist[0]);
        memmove(d->hist, d->hist + 1, (DT_HIST - 1) * sizeof d->hist[0]);
        d->nhist--;
    }
    d->hist[d->nhist++] = dup_n(s, (uint32_t)strlen(s));
    if (!d->hist[d->nhist - 1]) d->nhist--;
    d->hpos = d->nhist;
}

static int run_input(struct devtools *d)
{
    if (!d->input.len) return DT_A_NONE;
    add_input(d, d->input.text);
    kfree(d->eval);
    d->eval = dup_n(d->input.text, d->input.len);
    uint32_t gen = d->gen;
    char line[APP_FIELD_MAX + 8];
    snprintf(line, sizeof line, "\xe2\x80\xba %s", d->input.text);
    dt_log(d, gen, DT_IN, line, (uint32_t)strlen(line));
    app_field_set(&d->input, "");
    d->l[0].stick = 1;
    (void)dt_drain(d);
    return d->eval ? DT_A_EVAL : DT_A_REDRAW;
}

int dt_mouse(struct devtools *d, int32_t mx, int32_t my, int32_t px, int32_t py, int32_t w, int32_t h,
             uint8_t buttons, int pressed, int released, int32_t client_h)
{
    if (!d) return 0;
    int32_t cx = mx - px, cy = my - py;
    struct dt_geo g;
    geo(d, w, h, &g);
    if (d->resizing) {                                  /* window coordinates: the panel moves */
        if (released || !(buttons & 1)) { d->resizing = 0; return DT_A_REDRAW; }
        int32_t nh = d->res_h0 - (my - d->res_y0);
        int32_t max = client_h - 44 - 24 - 80;
        if (nh > max) nh = max;
        if (nh < DT_MIN_H) nh = DT_MIN_H;
        d->height = nh;
        return DT_A_REDRAW;
    }
    if (d->dragging_input) {
        if (buttons & 1) { app_field_drag(&d->input, cx - 26); return DT_A_REDRAW; }
        d->dragging_input = 0;
        return DT_A_NONE;
    }
    if (d->dragging_filter) {
        if (buttons & 1) { app_field_drag(&d->filter, cx - g.filt_x); return DT_A_REDRAW; }
        d->dragging_filter = 0;
        return DT_A_NONE;
    }
    int hv = -1;
    if (cy >= 4 && cy < 26) {
        if (cx >= g.b1_x && cx < g.b1_x + g.b1_w) hv = 1;
        else if (g.b2_w && cx >= g.b2_x && cx < g.b2_x + g.b2_w) hv = 2;
        else for (int i = 0; i < DT_TABS; i++) if (cx >= g.tab_x[i] && cx < g.tab_x[i] + g.tab_w[i]) hv = 10 + i;
    }
    int act = DT_A_NONE;
    if (hv != d->hover) { d->hover = hv; act = DT_A_REDRAW; }
    if (!pressed) return act;
    if (cy < 4) {                                       /* the top edge: resize */
        d->resizing = 1;
        d->res_y0 = my;
        d->res_h0 = h;
        return DT_A_REDRAW;
    }
    d->input.focused = 0;
    d->filter.focused = 0;
    if (cy < DT_HEAD_H) {
        d->focus = 0;
        if (cx >= g.close_x) return DT_A_CLOSE;
        if (hv == 1) { copy_items(d, 1); return DT_A_REDRAW; }
        if (hv == 2 && d->tab == 0) {
            list_clear(&d->l[0]);
            d->nerr = d->nwarn = 0;
            return DT_A_REDRAW;
        }
        if (hv == 2 && d->tab == 1) return DT_A_TREE;
        if (hv >= 10) {
            d->tab = hv - 10;
            if (d->tab == 1 && (!d->l[1].n || d->tree_wanted)) { d->tree_wanted = 0; return DT_A_TREE; }
            return DT_A_REDRAW;
        }
        if (g.filt_w && cx >= g.filt_x && cx < g.filt_x + g.filt_w) {
            d->focus = 3;
            if (!d->filter.focused) { d->filter.focused = 1; app_field_click(&d->filter, cx - g.filt_x); }
            d->dragging_filter = 1;
            return DT_A_REDRAW;
        }
        return DT_A_REDRAW;
    }
    if (d->tab == 0 && cy >= h - DT_INPUT_H) {
        d->focus = 2;
        d->input.focused = 1;
        app_field_click(&d->input, cx - 26);
        d->dragging_input = 1;
        return DT_A_REDRAW;
    }
    if (cy >= g.body_y && cy < g.body_y + g.body_h) {
        struct dt_list *l = &d->l[d->tab];
        d->focus = 1;
        int32_t vi = vis_at_row(l, (uint32_t)(l->scroll + (cy - g.body_y) / DT_ROW_H));
        l->sel = vi >= 0 ? (int32_t)l->vis[vi] : -1;
        return DT_A_REDRAW;
    }
    d->focus = 1;
    return DT_A_REDRAW;
}

int dt_key(struct devtools *d, const appkey_t *k)
{
    if (!d || !d->focus) return DT_A_NONE;
    struct dt_list *l = &d->l[d->tab];
    if (k->code == AK_ESC) { dt_blur(d); return DT_A_REDRAW; }
    if (d->focus == 2) {
        if (k->code == AK_UP && d->nhist) {
            if (d->hpos > 0) d->hpos--;
            app_field_set(&d->input, d->hist[d->hpos]);
            return DT_A_REDRAW;
        }
        if (k->code == AK_DOWN && d->nhist) {
            if (d->hpos < d->nhist) d->hpos++;
            app_field_set(&d->input, d->hpos < d->nhist ? d->hist[d->hpos] : "");
            return DT_A_REDRAW;
        }
        int r = app_field_key(&d->input, k);
        if (r == 2) return run_input(d);
        return r ? DT_A_REDRAW : DT_A_NONE;
    }
    if (d->focus == 3) {
        int r = app_field_key(&d->filter, k);
        if (r == 1) { l->stick = 0; l->scroll = 0; }
        return r ? DT_A_REDRAW : DT_A_NONE;
    }
    /* the list */
    if (k->code == AK_CHAR && (k->ch == 3 || ((k->mods & AK_MOD_CTRL) && (k->ch == 'c' || k->ch == 'C')))) {
        copy_items(d, 0);
        return DT_A_REDRAW;
    }
    int32_t vi = vis_of_item(l, l->sel);
    switch (k->code) {
    case AK_UP:   if (vi > 0) vi--; else if (vi < 0 && l->nvis) vi = (int32_t)l->nvis - 1; break;
    case AK_DOWN: if (vi + 1 < (int32_t)l->nvis) vi++; break;
    case AK_PGUP: scroll_by(d, -10); return DT_A_REDRAW;
    case AK_PGDN: scroll_by(d, 10); return DT_A_REDRAW;
    case AK_HOME: l->scroll = 0; l->stick = 0; return DT_A_REDRAW;
    case AK_END:  l->stick = 1; return DT_A_REDRAW;
    default: return DT_A_NONE;
    }
    if (vi >= 0 && (uint32_t)vi < l->nvis) {
        l->sel = (int32_t)l->vis[vi];
        l->stick = 0;
        if ((int32_t)l->cum[vi] < l->scroll) l->scroll = (int32_t)l->cum[vi];
        else if ((int32_t)l->cum[vi] >= l->scroll + 6) l->scroll = (int32_t)l->cum[vi] - 5;
    }
    return DT_A_REDRAW;
}
