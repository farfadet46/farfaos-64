/* ============================================================================
 * chromium.c -- the window of Chromium
 *
 * Chromium is the Linux program (src/kernel/linux runs it) without a window
 * of its own: this application starts it, and speaks to it over two pipes in
 * the DevTools protocol, JSON messages ended by a NUL. The pages come as JPEG
 * pictures (Page.startScreencast), the mouse and the keys go as
 * Input.dispatch*. The tabs, the address and the buttons are drawn here.
 *
 * Without Chromium on the disk the window offers to download it
 * (chr_install.c). One thread (run_main) owns the pipes; the window's
 * callbacks only put messages in the queue it sends.
 * ============================================================================ */

#include "chr_history.h"
#include "chr_install.h"
#include "desktop/appwin.h"
#include "desktop/farfa_icons.h"
#include "desktop/clipboard.h"
#include "desktop/wm.h"
#include "farfa.h"
#include "farfa_sys.h"
#include "kernel/fs/vfs.h"
#include "kernel/image.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/spinlock.h"
#include "kernel/time.h"
#include "libc/string.h"

#define TAB_H   34
#define BAR_H   42
#define TOP     (TAB_H + BAR_H)
#define TABS    12
#define HOME    "https://www.google.com/"
#define NBTN    4                   /* back, forward, reload, home */
#define UA      "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) " \
                "Chrome/158.0.0.0 Safari/537.36 FarfaOS/64"

enum { ST_ABSENT, ST_INSTALL, ST_START, ST_RUN, ST_ENDED };
/* What the page area shows. */
enum { VIEW_PAGE, VIEW_HISTORY, VIEW_CLEAR };
/* The menu's choices. */
enum { M_NEWTAB = 1, M_HISTORY, M_CLEAR, M_ZOOM_IN, M_ZOOM_OUT, M_ZOOM_RESET, M_COPY_URL, M_CLOSE };
/* Hover codes past the toolbar's: the menu button, the history page, the
 * clearing panel. */
enum { H_MENU = 500, H_HCLEAR = 610, H_HCLOSE, H_HFIELD, H_CHECK = 700, H_CANCEL = 710, H_DOIT, H_ROW = 1000,
       H_ROWX = 2000 };
#define HROWS 128                   /* history rows laid out at a time */
/* What a request was for, in the low bits of its id: the answers read here. */
enum { ID_ANY, ID_DISCOVER, ID_MOVE, ID_COPY, ID_TITLE, ID_NAV, ID_KINDS = 8 };

struct tab {
    char target[64], session[64];
    char title[128], url[1024];
    int  loading;
    char neterr[80];               /* why the last address did not open */
};

/* A request of a page that has no answer yet (for the journal). */
#define NREQ 48
struct req {
    char     id[24];                /* "" : free */
    char     url[100];              /* without its parameters: they can be private */
    uint64_t at;
    int      said, began;           /* told to the journal; the answer has begun */
};

struct chr {
    struct req    rq[NREQ];
    int           h, state, refs;
    volatile int  quit;
    spinlock_t    lock;             /* the queue, the picture, the tabs */
    long          pid;
    char          first[1024];      /* the address asked for at the start */
    char          msg[200];
    uint64_t      started;
    struct chr_install ci;

    char         *q;                /* to send */
    uint32_t      qlen, qcap;
    int           seq;              /* requests so far: each id is new */

    char         *jb64;             /* the newest frame not decoded yet (base64), or NULL */
    uint32_t      jlen;
    char          jack[200];        /* and its acknowledgement, sent once the decoder takes it */
    volatile int  dec_stop;
    uint8_t       pressed;          /* the buttons pressed on the page */
    int           zoom;             /* percent */
    int           view;             /* VIEW_* */
    app_menu_t    menu;
    app_field_t   hq;               /* the history's search field */
    int32_t       hscroll;          /* pixels */
    int           hn;               /* the rows of the last drawing */
    struct { int32_t y; int16_t head; int64_t when; char url[512]; } hrow[HROWS];
    uint8_t       wipe[3];          /* history, cookies and site data, cache */
    uint32_t     *img;              /* the page, ARGB */
    uint32_t      iw, ih;
    volatile int  paint;

    struct tab    t[TABS];
    int           nt, cur;

    int32_t       vw, vh;           /* the page's size, as Chromium has it */
    app_field_t   addr;
    int           hover;            /* 1.. a button, 100 + i a tab, 200 + i its cross, 300 new, 400 install */
    uint8_t       btn;
    int32_t       mx, my;           /* the last move not sent, -1 none */
    int           moving;           /* a move waits for its answer */
    uint64_t      move_at, click_at;
    int           clicks;
    int32_t       cx, cy;
};

/* ---- JSON ----------------------------------------------------------------- */

static const char *ws(const char *p) { while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++; return p; }

static const char *skip_str(const char *p)
{
    for (p++; *p && *p != '"'; p++) if (*p == '\\' && p[1]) p++;
    return *p ? p + 1 : p;
}

static const char *skip(const char *p)
{
    int depth = 0;
    p = ws(p);
    if (*p == '"') return skip_str(p);
    if (*p != '{' && *p != '[') { while (*p && *p != ',' && *p != '}' && *p != ']') p++; return p; }
    do {
        if (*p == '"') { p = skip_str(p); continue; }
        if (*p == '{' || *p == '[') depth++;
        if (*p == '}' || *p == ']') depth--;
        p++;
    } while (*p && depth);
    return p;
}

/* The value at "a.b.c" in the object p, or NULL. */
static const char *at(const char *p, const char *path)
{
    while (p) {
        uint32_t n = 0;
        while (path[n] && path[n] != '.') n++;
        p = ws(p);
        if (*p != '{') return NULL;
        p = ws(p + 1);
        for (;;) {
            const char *k = p, *e;
            if (*p != '"') return NULL;
            e = skip_str(p);
            p = ws(e);
            if (*p != ':') return NULL;
            p = ws(p + 1);
            if ((uint32_t)(e - k) == n + 2 && !memcmp(k + 1, path, n)) break;
            p = ws(skip(p));
            if (*p != ',') return NULL;
            p = ws(p + 1);
        }
        if (!path[n]) return p;
        path += n + 1;
    }
    return NULL;
}

static uint32_t hex4(const char *p)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i], l = (char)(c | 32);
        v = v * 16 + (uint32_t)(c >= '0' && c <= '9' ? c - '0' : l >= 'a' && l <= 'f' ? l - 'a' + 10 : 0);
        if (!c) break;
    }
    return v;
}

/* The string at path as UTF-8 (cut to cap); its length, or -1. */
static int str_at(const char *o, const char *path, char *out, uint32_t cap)
{
    const char *p = at(o, path);
    uint32_t n = 0;
    out[0] = 0;
    if (!p || *p != '"') return -1;
    for (p++; *p && *p != '"'; p++) {
        uint32_t c = (uint8_t)*p;
        if (n + 5 > cap) break;
        if (c != '\\') { out[n++] = (char)c; continue; }
        p++;
        if (*p == 'n') c = '\n';
        else if (*p == 't') c = '\t';
        else if (*p == 'r') c = '\r';
        else if (*p == 'b' || *p == 'f') c = ' ';
        else if (*p != 'u') c = (uint8_t)*p;
        else {
            if (strlen(p) < 5) break;
            c = hex4(p + 1);
            p += 4;
            if (c >= 0xD800 && c < 0xDC00 && p[1] == '\\' && p[2] == 'u' && strlen(p) >= 7) {
                c = 0x10000 + ((c - 0xD800) << 10) + ((hex4(p + 3) - 0xDC00) & 0x3FF);
                p += 6;
            }
        }
        if (c < 0x80) out[n++] = (char)c;
        else if (c < 0x800) { out[n++] = (char)(0xC0 | c >> 6); out[n++] = (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) {
            out[n++] = (char)(0xE0 | c >> 12);
            out[n++] = (char)(0x80 | (c >> 6 & 63));
            out[n++] = (char)(0x80 | (c & 63));
        } else {
            out[n++] = (char)(0xF0 | c >> 18); out[n++] = (char)(0x80 | (c >> 12 & 63));
            out[n++] = (char)(0x80 | (c >> 6 & 63)); out[n++] = (char)(0x80 | (c & 63));
        }
    }
    out[n] = 0;
    return (int)n;
}

static int64_t int_at(const char *o, const char *path)
{
    const char *p = at(o, path);
    int64_t v = 0;
    if (!p) return -1;
    while (*p >= '0' && *p <= '9') v = v * 10 + (*p++ - '0');
    return v;
}

/* s between quotes, escaped, into out. */
static void quote(char *out, uint32_t cap, const char *s)
{
    uint32_t n = 0;
    out[n++] = '"';
    for (; *s && n + 8 < cap; s++) {
        uint8_t c = (uint8_t)*s;
        if (c == '"' || c == '\\') { out[n++] = '\\'; out[n++] = (char)c; }
        else if (c < 0x20) n += (uint32_t)snprintf(out + n, 8, "\\u%04x", c);
        else out[n++] = (char)c;
    }
    out[n++] = '"';
    out[n] = 0;
}

/* ---- sending -------------------------------------------------------------- */

static void put_raw(struct chr *c, const char *s, uint32_t n)
{
    uint64_t f;
    spin_lock_irqsave(&c->lock, &f);
    if (c->qlen + n > c->qcap) {
        uint32_t cap = (c->qlen + n) * 2 + 4096;
        char *b = kmalloc(cap);
        if (!b) { spin_unlock_irqrestore(&c->lock, f); return; }
        if (c->qlen) memcpy(b, c->q, c->qlen);
        kfree(c->q);
        c->q = b;
        c->qcap = cap;
    }
    memcpy(c->q + c->qlen, s, n);
    c->qlen += n;
    spin_unlock_irqrestore(&c->lock, f);
}

/* A request; params is JSON ("{}" when none); session "" for the browser. */
static void ask(struct chr *c, const char *session, int id, const char *method, const char *params)
{
    uint32_t cap = (uint32_t)strlen(params) + 256;
    char *b = kmalloc(cap);
    int n;
    if (!b) return;
    id += (__atomic_add_fetch(&c->seq, 1, __ATOMIC_RELAXED) & 0x0FFFFFFF) * ID_KINDS;
    if (session && session[0])
        n = snprintf(b, cap, "{\"id\":%d,\"method\":\"%s\",\"sessionId\":\"%s\",\"params\":%s}",
                     id, method, session, params);
    else
        n = snprintf(b, cap, "{\"id\":%d,\"method\":\"%s\",\"params\":%s}", id, method, params);
    if (n > 0 && (uint32_t)n < cap) put_raw(c, b, (uint32_t)n + 1);       /* with its NUL */
    kfree(b);
}

static const char *session(struct chr *c) { return c->cur < c->nt ? c->t[c->cur].session : ""; }

static void ask_page(struct chr *c, int id, const char *method, const char *params)
{
    if (session(c)[0]) ask(c, session(c), id, method, params);
}

static void eval(struct chr *c, int id, const char *js)
{
    char q[512], p[640];
    quote(q, sizeof q, js);
    snprintf(p, sizeof p, "{\"expression\":%s,\"returnByValue\":true}", q);
    ask_page(c, id, "Runtime.evaluate", p);
}

static void page_size(struct chr *c, int32_t *w, int32_t *h)
{
    *w = (int32_t)wm_get_client_width(c->h);
    *h = (int32_t)wm_get_client_height(c->h) - TOP;
    if (*w < 64) *w = 64;
    if (*h < 64) *h = 64;
}

/* The tab shown sends its pictures, at the window's size. A screencast
 * already running keeps the size it was started with ("Screencast is
 * already active"): it is stopped first, or the page grows in Chromium while
 * its picture stays small, and the clicks land beside what is shown. */
static void show_tab(struct chr *c)
{
    char p[200];
    page_size(c, &c->vw, &c->vh);
    ask_page(c, ID_ANY, "Page.stopScreencast", "{}");
    /* Zoom: a smaller page, as Chrome does. The pictures come at the page's
     * size whatever its pixel ratio, so the decoder enlarges them. */
    snprintf(p, sizeof p, "{\"width\":%d,\"height\":%d,\"deviceScaleFactor\":1,\"mobile\":false}",
             c->vw * 100 / c->zoom, c->vh * 100 / c->zoom);
    ask_page(c, ID_ANY, "Emulation.setDeviceMetricsOverride", p);
    snprintf(p, sizeof p, "{\"format\":\"jpeg\",\"quality\":80,\"maxWidth\":%d,\"maxHeight\":%d}",
             c->vw * 100 / c->zoom, c->vh * 100 / c->zoom);
    ask_page(c, ID_ANY, "Page.startScreencast", p);
    ask_page(c, ID_ANY, "Emulation.setFocusEmulationEnabled", "{\"enabled\":true}");
}

static void retitle(struct chr *c)
{
    char t[160];
    struct tab *k = &c->t[c->cur];
    if (c->cur < c->nt && k->title[0]) snprintf(t, sizeof t, "%s - Chromium", k->title);
    else strlcpy(t, "Chromium", sizeof t);
    wm_set_title(c->h, t);
}

static void select_tab(struct chr *c, int i)
{
    if (i < 0 || i >= c->nt) return;
    if (i != c->cur) ask_page(c, ID_ANY, "Page.stopScreencast", "{}");
    c->cur = i;
    app_field_set(&c->addr, strcmp(c->t[i].url, "about:blank") ? c->t[i].url : "");
    c->addr.focused = 0;
    if (c->t[i].target[0]) {
        char p[128];
        snprintf(p, sizeof p, "{\"targetId\":\"%s\"}", c->t[i].target);
        ask(c, "", ID_ANY, "Target.activateTarget", p);
    }
    c->moving = 0;
    show_tab(c);
    retitle(c);
    c->paint = 1;
}

static void new_tab(struct chr *c)
{
    if (c->nt < TABS) ask(c, "", ID_ANY, "Target.createTarget", "{\"url\":\"" HOME "\"}");
}

static void close_tab(struct chr *c, int i)
{
    char p[128];
    if (i < 0 || i >= c->nt) return;
    if (c->nt == 1) { app_close_window(c->h); return; }
    snprintf(p, sizeof p, "{\"targetId\":\"%s\"}", c->t[i].target);
    ask(c, "", ID_ANY, "Target.closeTarget", p);
}

/* What was typed: an address, or words to look for. */
static void go(struct chr *c, const char *s)
{
    char *u = kmalloc(4096), *q = kmalloc(8192), *p = kmalloc(8400);
    int spaced = 0, dotted = 0;
    if (!u || !q || !p) goto out;
    while (*s == ' ') s++;
    if (!*s) goto out;
    for (const char *k = s; *k; k++) { spaced |= *k == ' '; dotted |= *k == '.'; }
    if (!strncmp(s, "http://", 7) || !strncmp(s, "https://", 8) || !strncmp(s, "about:", 6) ||
        !strncmp(s, "chrome:", 7) || !strncmp(s, "data:", 5)) {
        strlcpy(u, s, 4096);
    } else if (dotted && !spaced) {
        snprintf(u, 4096, "https://%s", s);
    } else {
        uint32_t n = (uint32_t)snprintf(u, 4096, "https://www.google.com/search?q=");
        for (; *s && n < 4000; s++) {
            uint8_t b = (uint8_t)*s;
            if ((b >= '0' && b <= '9') || ((b | 32) >= 'a' && (b | 32) <= 'z')) u[n++] = (char)b;
            else n += (uint32_t)snprintf(u + n, 8, "%%%02X", b);
        }
        u[n] = 0;
    }
    quote(q, 8192, u);
    snprintf(p, 8400, "{\"url\":%s}", q);
    ask_page(c, ID_NAV, "Page.navigate", p);
    c->addr.focused = 0;
    if (c->cur < c->nt) { c->t[c->cur].loading = 1; c->t[c->cur].neterr[0] = 0; }
out:
    kfree(u);
    kfree(q);
    kfree(p);
}

/* ---- receiving ------------------------------------------------------------ */

static uint8_t *unbase64(const char *s, uint32_t n, uint32_t *len)
{
    uint8_t *o = kmalloc(n / 4 * 3 + 4);
    uint32_t v = 0, k = 0;
    int nb = 0;
    if (!o) return NULL;
    for (uint32_t i = 0; i < n; i++) {
        char c = s[i];
        uint32_t d;
        if (c >= 'A' && c <= 'Z') d = (uint32_t)(c - 'A');
        else if (c >= 'a' && c <= 'z') d = (uint32_t)(c - 'a') + 26;
        else if (c >= '0' && c <= '9') d = (uint32_t)(c - '0') + 52;
        else if (c == '+') d = 62;
        else if (c == '/') d = 63;
        else continue;
        v = v << 6 | d;
        nb += 6;
        if (nb >= 8) { nb -= 8; o[k++] = (uint8_t)(v >> nb); }
    }
    *len = k;
    return o;
}

static int tab_of(struct chr *c, const char *m, const char *path, int by_session)
{
    char id[64];
    if (str_at(m, path, id, sizeof id) <= 0) return -1;
    for (int i = 0; i < c->nt; i++) if (!strcmp(by_session ? c->t[i].session : c->t[i].target, id)) return i;
    return -1;
}

/* A frame: kept for the decoder, which takes the newest. Chromium sends the
 * next one only once a frame is acknowledged; it is acknowledged when the
 * decoder takes it (or when a newer one replaces it), so one is decoded while
 * the next is drawn, and none is drawn for nothing. The reading thread stays
 * free for the clicks and keys, which used to wait behind the decoding. */
static void chr_put(struct chr *c);

static int num(const char *p)
{
    int v = 0;
    while (*p >= '0' && *p <= '9') v = v * 10 + (*p++ - '0');
    return v;
}

static void got_frame(struct chr *c, const char *m)
{
    const char *d = at(m, "params.data"), *e;
    char s[64], ack[200], old[200];
    char *copy = NULL, *drop = NULL;
    uint32_t n = 0;
    uint64_t f;
    str_at(m, "sessionId", s, sizeof s);
    snprintf(ack, sizeof ack, "%d %s", (int)int_at(m, "params.sessionId"), s);
    if (d && *d == '"' && tab_of(c, m, "sessionId", 1) == c->cur) {
        e = skip_str(d);
        n = (uint32_t)(e - d) - 2;
        if ((copy = kmalloc(n + 1)) != NULL) memcpy(copy, d + 1, n);
    }
    old[0] = 0;
    spin_lock_irqsave(&c->lock, &f);
    if (copy) {
        drop = c->jb64;
        if (drop) strlcpy(old, c->jack, sizeof old);
        c->jb64 = copy;
        c->jlen = n;
        strlcpy(c->jack, ack, sizeof c->jack);
        ack[0] = 0;
    }
    spin_unlock_irqrestore(&c->lock, f);
    kfree(drop);
    for (int i = 0; i < 2; i++) {
        const char *a = i ? old : ack, *sp;
        char p[64];
        if (!a[0] || !(sp = strchr(a, ' '))) continue;
        snprintf(p, sizeof p, "{\"sessionId\":%d}", num(a));
        ask(c, sp + 1, ID_ANY, "Page.screencastFrameAck", p);
    }
}

static void decode_main(void *arg)
{
    struct chr *c = arg;
    while (!c->dec_stop) {
        char *b64, ack[200];
        uint32_t n, len;
        uint64_t f;
        uint8_t *jpg;
        image_t im;
        spin_lock_irqsave(&c->lock, &f);
        b64 = c->jb64;
        n = c->jlen;
        c->jb64 = NULL;
        strlcpy(ack, c->jack, sizeof ack);
        spin_unlock_irqrestore(&c->lock, f);
        if (!b64) { fs_sleep_ms(3); continue; }
        const char *sp = strchr(ack, ' ');
        if (sp) {
            char p[64];
            snprintf(p, sizeof p, "{\"sessionId\":%d}", num(ack));
            ask(c, sp + 1, ID_ANY, "Page.screencastFrameAck", p);   /* the next one may come */
        }
        jpg = unbase64(b64, n, &len);
        kfree(b64);
        if (!jpg) continue;
        if (image_load_mem(&im, jpg, len) == 0) {
            int z = c->zoom;
            if (z != 100) {                                      /* to the zoom's size */
                image_t big;
                if (image_scale(&big, &im, im.width * (uint32_t)z / 100u, im.height * (uint32_t)z / 100u,
                                IMAGE_FIT_STRETCH) == 0) {
                    image_free(&im);
                    im = big;
                }
            }
            uint32_t *px = kmalloc(im.width * im.height * 4u), *old;
            if (px) {
                memcpy(px, im.pixels, im.width * im.height * 4u);
                spin_lock_irqsave(&c->lock, &f);
                old = c->img;
                c->img = px;
                c->iw = im.width;
                c->ih = im.height;
                spin_unlock_irqrestore(&c->lock, f);
                kfree(old);
                c->paint = 1;
            }
            image_free(&im);
        }
        kfree(jpg);
    }
    chr_put(c);
}

/* ---- what the network does, for the journal -------------------------------- */

static struct req *req_of(struct chr *c, const char *m)
{
    char id[24];
    if (str_at(m, "params.requestId", id, sizeof id) <= 0) return NULL;
    for (int i = 0; i < NREQ; i++) if (!strcmp(c->rq[i].id, id)) return &c->rq[i];
    return NULL;
}

static void got_network(struct chr *c, const char *k, const char *m)
{
    struct req *r = req_of(c, m);
    if (!strcmp(k, "Network.requestWillBeSent")) {
        for (int i = 0; !r && i < NREQ; i++) if (!c->rq[i].id[0]) r = &c->rq[i];
        if (!r) return;                                          /* too many at once: not followed */
        str_at(m, "params.requestId", r->id, sizeof r->id);
        str_at(m, "params.request.url", r->url, sizeof r->url);
        for (char *p = r->url; *p; p++) if (*p == '?' || *p == '#') { *p = 0; break; }
        if (strncmp(r->url, "http", 4)) r->id[0] = 0;            /* data:, blob: */
        r->at = app_now_ms();
        r->said = r->began = 0;
        return;
    }
    if (!r) return;
    if (!strcmp(k, "Network.responseReceived")) { r->began = 1; return; }
    if (!strcmp(k, "Network.loadingFailed")) {
        char e[64];
        str_at(m, "params.errorText", e, sizeof e);
        if (strcmp(e, "net::ERR_ABORTED")) klog(LOG_WARN, "chromium", "%s : %s", r->url, e);
    } else if (r->said) {
        klog(LOG_WARN, "chromium", "%s : r\xc3\xa9ponse apr\xc3\xa8s %u s", r->url,
             (uint32_t)((app_now_ms() - r->at) / 1000));
    }
    r->id[0] = 0;
}

/* Now and then: who still waits after ten seconds. */
static void watch_requests(struct chr *c)
{
    uint64_t now = app_now_ms();
    for (int i = 0; i < NREQ; i++) {
        struct req *r = &c->rq[i];
        if (!r->id[0]) continue;
        if (!r->said && now - r->at > 10000) {
            r->said = 1;
            klog(LOG_WARN, "chromium", r->began ? "%s : r\xc3\xa9ponse commenc\xc3\xa9" "e, pas finie apr\xc3\xa8s 10 s"
                                                 : "%s : pas de r\xc3\xa9ponse depuis 10 s", r->url);
        }
        if (now - r->at > 300000) r->id[0] = 0;                  /* a page's open channel, or a closed tab */
    }
}

static void got_message(struct chr *c, const char *m)
{
    char k[64], id[64];
    int i;
    if (str_at(m, "method", k, sizeof k) < 0) {
        int64_t n = int_at(m, "id") % ID_KINDS;
        if (n == ID_MOVE) c->moving = 0;
        if (n == ID_DISCOVER && c->state == ST_START) c->state = ST_RUN, c->paint = 1;
        if (n == ID_COPY) {
            char *t = kmalloc(65536);
            int l = t ? str_at(m, "result.result.value", t, 65536) : 0;
            if (l > 0) clipboard_set_text(t, (uint32_t)l);
            kfree(t);
        }
        if (n == ID_NAV && (i = tab_of(c, m, "sessionId", 1)) >= 0) {
            str_at(m, "result.errorText", c->t[i].neterr, sizeof c->t[i].neterr);
            if (!strcmp(c->t[i].neterr, "net::ERR_ABORTED")) c->t[i].neterr[0] = 0;       /* a download, or Stop */
            if (c->t[i].neterr[0]) c->t[i].loading = 0;
            c->paint = 1;
        }
        if (n == ID_TITLE && (i = tab_of(c, m, "sessionId", 1)) >= 0) {
            char t[128];
            if (str_at(m, "result.result.value", t, sizeof t) > 0) {
                strlcpy(c->t[i].title, t, sizeof c->t[i].title);
                chr_hist_add(c->t[i].url, t);
                if (i == c->cur) retitle(c);
                c->paint = 1;
            }
        }
        if (at(m, "error")) {
            char e[160];
            str_at(m, "error.message", e, sizeof e);
            klog(LOG_WARN, "chromium", "%s", e);
        }
        return;
    }
    if (!strcmp(k, "Page.screencastFrame")) { got_frame(c, m); return; }
    if (!strncmp(k, "Network.", 8)) {
        if (!strcmp(k + 8, "requestWillBeSent") || !strcmp(k + 8, "loadingFinished") ||
            !strcmp(k + 8, "responseReceived") ||
            !strcmp(k + 8, "loadingFailed"))
            got_network(c, k, m);
        return;
    }
    if (!strcmp(k, "Target.targetCreated")) {
        char p[160];
        str_at(m, "params.targetInfo.type", id, sizeof id);
        if (strcmp(id, "page") || tab_of(c, m, "params.targetInfo.targetId", 0) >= 0) return;
        if (str_at(m, "params.targetInfo.targetId", id, sizeof id) <= 0) return;
        if (c->nt == TABS) {
            snprintf(p, sizeof p, "{\"targetId\":\"%s\"}", id);
            ask(c, "", ID_ANY, "Target.closeTarget", p);
            return;
        }
        memset(&c->t[c->nt], 0, sizeof c->t[0]);
        strlcpy(c->t[c->nt].target, id, sizeof c->t[0].target);
        str_at(m, "params.targetInfo.url", c->t[c->nt].url, sizeof c->t[0].url);
        c->nt++;
        snprintf(p, sizeof p, "{\"targetId\":\"%s\",\"flatten\":true}", id);
        ask(c, "", ID_ANY, "Target.attachToTarget", p);
        c->paint = 1;
        return;
    }
    if (!strcmp(k, "Target.attachedToTarget")) {
        if ((i = tab_of(c, m, "params.targetInfo.targetId", 0)) < 0) return;
        str_at(m, "params.sessionId", c->t[i].session, sizeof c->t[i].session);
        ask(c, c->t[i].session, ID_ANY, "Page.enable", "{}");
        ask(c, c->t[i].session, ID_ANY, "Network.enable", "{\"maxTotalBufferSize\":1,\"maxResourceBufferSize\":1}");
        select_tab(c, i);
        if (c->first[0]) { go(c, c->first); c->first[0] = 0; }
        return;
    }
    if (!strcmp(k, "Target.targetDestroyed")) {
        if ((i = tab_of(c, m, "params.targetId", 0)) < 0) return;
        memmove(&c->t[i], &c->t[i + 1], (uint32_t)(c->nt - i - 1) * sizeof c->t[0]);
        c->nt--;
        if (!c->nt) { c->cur = 0; new_tab(c); return; }
        if (c->cur > i || c->cur == c->nt) { c->cur--; i = -1; }
        select_tab(c, c->cur);
        return;
    }
    if (!strcmp(k, "Target.targetInfoChanged")) {
        if ((i = tab_of(c, m, "params.targetInfo.targetId", 0)) < 0) return;
        str_at(m, "params.targetInfo.title", c->t[i].title, sizeof c->t[i].title);
        str_at(m, "params.targetInfo.url", c->t[i].url, sizeof c->t[i].url);
        if (!c->t[i].loading) chr_hist_add(c->t[i].url, c->t[i].title);    /* a page that changes its address */
        if (i == c->cur) {
            if (!c->addr.focused) app_field_set(&c->addr, strcmp(c->t[i].url, "about:blank") ? c->t[i].url : "");
            retitle(c);
        }
        c->paint = 1;
        return;
    }
    if (!strcmp(k, "Page.frameStartedLoading") || !strcmp(k, "Page.loadEventFired") ||
        !strcmp(k, "Page.frameStoppedLoading")) {
        if ((i = tab_of(c, m, "sessionId", 1)) < 0) return;
        c->t[i].loading = !strcmp(k, "Page.frameStartedLoading");
        if (c->t[i].loading) c->t[i].neterr[0] = 0;
        else
            ask(c, c->t[i].session, ID_TITLE, "Runtime.evaluate",
                "{\"expression\":\"document.title\",\"returnByValue\":true}");
        c->paint = 1;
        return;
    }
    if (!strcmp(k, "Page.javascriptDialogOpening")) {            /* no box of ours yet: "OK" */
        str_at(m, "sessionId", id, sizeof id);
        ask(c, id, ID_ANY, "Page.handleJavaScriptDialog", "{\"accept\":true}");
    }
}

/* ---- the thread ----------------------------------------------------------- */

static uint32_t add_str(char *b, uint32_t n, uint32_t cap, const char *s)
{
    uint32_t l = (uint32_t)strlen(s) + 1;
    if (n + l > cap) return n;
    memcpy(b + n, s, l);
    return n + l;
}

static int start(struct chr *c)
{
    static const char *const args[] = {
        "/chromium/chromium", "--headless", "--no-sandbox", "--no-zygote", "--single-process", "--disable-gpu",
        "--remote-debugging-pipe", "--user-data-dir=/chromium/profil", "--no-first-run",
        "--disable-dev-shm-usage", "--disable-quic", "--disable-breakpad", "--disable-crash-reporter",
        "--disable-component-update", "--disable-background-networking", "--disable-sync",
        "--disable-extensions", "--lang=fr", "--accept-lang=fr-FR,fr,en", "--user-agent=" UA,
        "--enable-unsafe-swiftshader",                           /* WebGL drawn by the processor */
        "about:blank",
    };
    static const char *const env[] = {
        "LD_LIBRARY_PATH=/chromium", "FONTCONFIG_PATH=/chromium", "HOME=/chromium", "TMPDIR=/tmp",
        "LANG=fr_FR.UTF-8", "PATH=/", 0,
    };
    char a[1536], e[512];
    struct farfa_linux q;
    memset(&q, 0, sizeof q);
    for (uint32_t i = 0; i < sizeof args / sizeof args[0]; i++) q.argv_len = add_str(a, q.argv_len, sizeof a, args[i]);
    for (uint32_t i = 0; env[i]; i++) q.envp_len = add_str(e, q.envp_len, sizeof e, env[i]);
    q.path = CHR_EXE;
    q.argv = a;
    q.envp = e;
    (void)vfs_create("C:\\Linux\\tmp", VFS_DIRECTORY);
    c->pid = FCALL1(FOP_LINUX_START, &q);
    return c->pid > 0 ? 0 : -1;
}

/* Send what waits: 1 something went, -1 the program has ended. */
static int flush(struct chr *c)
{
    char *b;
    uint32_t n, done = 0;
    uint64_t f;
    spin_lock_irqsave(&c->lock, &f);
    b = c->q;
    n = c->qlen;
    c->q = NULL;
    c->qlen = c->qcap = 0;
    spin_unlock_irqrestore(&c->lock, f);
    while (done < n && !c->quit) {
        long r = FCALL3(FOP_LINUX_SEND, c->pid, b + done, n - done);
        if (r < 0) { kfree(b); return -1; }
        done += (uint32_t)r;
        if (!r) fs_sleep_ms(5);
    }
    kfree(b);
    return n != 0;
}

static void chr_put(struct chr *c)
{
    if (__atomic_sub_fetch(&c->refs, 1, __ATOMIC_ACQ_REL)) return;
    kfree(c->q);
    kfree(c->jb64);
    kfree(c->img);
    kfree(c);
}

static void run_main(void *arg)
{
    struct chr *c = arg;
    uint32_t cap = 1u << 20, len = 0;
    char *b = kmalloc(cap);
    uint64_t watched = 0;

    c->started = app_now_ms();
    c->dec_stop = 0;
    __atomic_add_fetch(&c->refs, 1, __ATOMIC_ACQ_REL);
    if (farfa_thread(decode_main, c, 256u << 10)) __atomic_sub_fetch(&c->refs, 1, __ATOMIC_ACQ_REL);
    if (!b || start(c)) {
        strlcpy(c->msg, "Chromium n'a pas pu d\xc3\xa9marrer.", sizeof c->msg);
        goto end;
    }
    ask(c, "", ID_DISCOVER, "Target.setDiscoverTargets", "{\"discover\":true}");
    while (!c->quit) {
        long r;
        if (app_now_ms() - watched > 1000) { watched = app_now_ms(); watch_requests(c); }
        int busy = flush(c);
        if (busy < 0) break;
        if (len + 65536 > cap) {                                 /* a long message: more room */
            char *nb = cap < (64u << 20) ? kmalloc(cap * 2) : NULL;
            if (!nb) break;
            memcpy(nb, b, len);
            kfree(b);
            b = nb;
            cap *= 2;
        }
        r = FCALL3(FOP_LINUX_RECV, c->pid, b + len, 65536);
        if (r < 0) break;
        if (r) {
            uint32_t from = 0, seen = len;
            len += (uint32_t)r;
            for (uint32_t i = seen; i < len; i++)
                if (!b[i]) { got_message(c, b + from); from = i + 1; }
            if (from) { memmove(b, b + from, len - from); len -= from; }
        } else if (!busy) {
            fs_sleep_ms(4);
        }
    }
    if (c->quit) {
        ask(c, "", ID_ANY, "Browser.close", "{}");               /* it writes its cookies first */
        (void)flush(c);
        for (int i = 0; i < 100 && FCALL3(FOP_LINUX_RECV, c->pid, b, 65536) >= 0; i++) fs_sleep_ms(30);
    } else {
        strlcpy(c->msg, "Chromium s'est arr\xc3\xaat\xc3\xa9. Le Journal du syst\xc3\xa8me dit pourquoi.",
                sizeof c->msg);
    }
    (void)FCALL1(FOP_LINUX_STOP, c->pid);
end:
    kfree(b);
    c->dec_stop = 1;
    c->nt = 0;
    c->state = ST_ENDED;
    c->paint = 1;
    if (c->quit) farfa_quit(0);
    chr_put(c);
}

static void begin(struct chr *c)
{
    c->state = ST_START;
    c->paint = 1;
    c->refs++;
    if (farfa_thread(run_main, c, 512u << 10)) {
        c->refs--;
        c->state = ST_ENDED;
        strlcpy(c->msg, "Pas assez de m\xc3\xa9moire.", sizeof c->msg);
    }
}

static void install_main(void *arg)
{
    struct chr *c = arg;
    int r = chr_install_run(&c->ci);
    if (!r)
        (void)farfa_notify(FI_WEB2, "Chromium", "Chromium est install\xc3\xa9",
                           "Il d\xc3\xa9marre tout de suite.", NULL, 0);
    else if (!c->quit && !c->ci.cancel)
        (void)farfa_notify(FI_WEB2, "Chromium", "L'installation a \xc3\xa9" "chou\xc3\xa9", c->ci.error, NULL, 0);
    if (!c->quit && !r) begin(c);
    else c->state = ST_ABSENT;
    c->paint = 1;
    chr_put(c);
}

static void install(struct chr *c)
{
    uint64_t room = chr_free_bytes();
    c->ci.cancel = 0;
    if (room && room < CHR_NEED) {
        snprintf(c->ci.error, sizeof c->ci.error, "Il faut %u Mo libres sur C:, il en reste %u.",
                 CHR_NEED >> 20, (uint32_t)(room >> 20));
        c->paint = 1;
        return;
    }
    c->state = ST_INSTALL;
    c->paint = 1;
    c->refs++;
    if (farfa_thread(install_main, c, 512u << 10)) { c->refs--; c->state = ST_ABSENT; }
}

/* ---- the window ----------------------------------------------------------- */

static int32_t tab_w(struct chr *c, int32_t W)
{
    int32_t w = c->nt ? (W - 48) / c->nt : 0;
    return w > 220 ? 220 : w;
}

static void center(app_canvas_t *k, int32_t y, const char *s, int size, int bold, uint32_t color)
{
    app_text(k, ((int32_t)k->w - app_text_w(s, size, bold)) / 2, y, s, size, bold, color);
}

static void big_button(struct chr *c, app_canvas_t *k, int32_t y, const char *s)
{
    int32_t x = ((int32_t)k->w - 240) / 2;
    app_round(k, x, y, 240, 40, 6, c->hover == 400 ? (AW_ACCENT & 0xFFFFFFu) | 0xD0000000u : AW_ACCENT);
    app_text(k, x + (240 - app_text_w(s, 14, 1)) / 2, y + 11, s, 14, 1, 0xFF101820u);
}

static int32_t mid(struct chr *c) { return TOP + ((int32_t)wm_get_client_height(c->h) - TOP) / 2; }

static void paint_message(struct chr *c, app_canvas_t *k)
{
    int32_t y = mid(c) - 120, W = (int32_t)k->w, tw = W - 80 > 620 ? 620 : W - 80;
    char t[120];
    app_fill(k, 0, TOP, W, (int32_t)k->h - TOP, AW_BG);
    if (c->state == ST_ABSENT) {
        center(k, y, "Installer Chromium", 24, 1, AW_TEXT);
        app_text_wrap(k, (W - tw) / 2, y + 46, tw,
                      "Chromium est le navigateur libre dont Google Chrome est tir\xc3\xa9. Il est t\xc3\xa9l\xc3\xa9"
                      "charg\xc3\xa9 depuis le registre npm (73 Mo), v\xc3\xa9rifi\xc3\xa9, puis install\xc3\xa9 dans "
                      "C:\\Linux\\chromium (240 Mo).", 14, 0, AW_TEXT2, 21);
        big_button(c, k, mid(c) + 20, c->ci.error[0] ? "R\xc3\xa9" "essayer" :
                   "T\xc3\xa9l\xc3\xa9" "charger et installer");
        if (c->ci.error[0]) app_text_wrap(k, (W - tw) / 2, mid(c) + 80, tw, c->ci.error, 13, 0, 0xFFFF8A8Au, 18);
    } else if (c->state == ST_INSTALL) {
        uint32_t d = c->ci.done, n = c->ci.total ? c->ci.total : 1;
        center(k, y, "Installation de Chromium", 24, 1, AW_TEXT);
        center(k, y + 50, c->ci.step, 14, 0, AW_TEXT2);
        app_round(k, (W - tw) / 2, y + 86, tw, 8, 4, AW_CARD);
        app_round(k, (W - tw) / 2, y + 86, 8 + (int32_t)((uint64_t)(tw - 8) * d / n), 8, 4, AW_ACCENT);
        snprintf(t, sizeof t, "%u Mo sur %u", d >> 20, n >> 20);
        center(k, y + 104, t, 13, 0, AW_TEXT3);
        big_button(c, k, mid(c) + 20, "Annuler");
    } else if (c->state == ST_ENDED) {
        center(k, y + 20, c->msg, 15, 0, AW_TEXT);
        big_button(c, k, mid(c) + 20, "Relancer");
    } else {
        center(k, y + 20, "Chromium d\xc3\xa9marre...", 20, 1, AW_TEXT);
        snprintf(t, sizeof t, "%u s", (uint32_t)((app_now_ms() - c->started) / 1000));
        center(k, y + 54, t, 14, 0, AW_TEXT3);
    }
}

static const char *why(const char *e)
{
    static const struct { const char *e, *fr; } k[] = {
        { "NAME_NOT_RESOLVED", "Ce nom de site est introuvable. V\xc3\xa9rifiez l'adresse et la connexion." },
        { "INTERNET_DISCONNECTED", "Pas de connexion \xc3\xa0 Internet." },
        { "ADDRESS_UNREACHABLE", "Pas de connexion \xc3\xa0 Internet." },
        { "CONNECTION_REFUSED", "Le site refuse la connexion." },
        { "TIMED_OUT", "Le site ne r\xc3\xa9pond pas." },
        { "ERR_CERT", "Le certificat du site n'est pas valable : la connexion ne serait pas s\xc3\xbbre." },
        { "ERR_SSL", "La connexion s\xc3\xa9" "curis\xc3\xa9" "e a \xc3\xa9" "chou\xc3\xa9." },
    };
    for (uint32_t i = 0; i < sizeof k / sizeof k[0]; i++) if (strstr(e, k[i].e)) return k[i].fr;
    return "La page n'a pas pu s'ouvrir.";
}


/* ---- the menu, the history, the clearing of what was kept ------------------ */

static const int s_zooms[] = { 25, 33, 50, 67, 75, 80, 90, 100, 110, 125, 150, 175, 200, 250, 300 };
#define NZOOM ((int)(sizeof s_zooms / sizeof s_zooms[0]))

static void zoom_step(struct chr *c, int d)
{
    int i = 0;
    while (i < NZOOM - 1 && s_zooms[i] < c->zoom) i++;
    i = d > 0 ? (s_zooms[i] > c->zoom ? i : i + 1) : d < 0 ? i - 1 : 7;
    if (i < 0) i = 0;
    if (i >= NZOOM) i = NZOOM - 1;
    if (s_zooms[i] == c->zoom) return;
    c->zoom = s_zooms[i];
    if (c->state == ST_RUN) show_tab(c);
    c->paint = 1;
}

static void open_menu(struct chr *c)
{
    static char zl[48];
    int32_t W = (int32_t)wm_get_client_width(c->h), H = (int32_t)wm_get_client_height(c->h);
    int run = c->state == ST_RUN, n = 0;
    app_menu_item_t it[10];
    if (c->zoom == 100) strlcpy(zl, "Taille normale", sizeof zl);
    else snprintf(zl, sizeof zl, "Taille normale (%d %%)", c->zoom);
    it[n++] = (app_menu_item_t){ "Nouvel onglet", M_NEWTAB, (uint8_t)run, 0, APP_ICON(ICON_ADD), "Ctrl+T" };
    it[n++] = (app_menu_item_t){ "Historique", M_HISTORY, 1, 1, APP_ICON(ICON_HISTORY), "Ctrl+H" };
    it[n++] = (app_menu_item_t){ "Effacer les donn\xc3\xa9" "es de navigation\xe2\x80\xa6", M_CLEAR, 1, 0,
                                 APP_ICON(ICON_DELETE), "Ctrl+Maj+Suppr" };
    it[n++] = (app_menu_item_t){ "Zoom avant", M_ZOOM_IN, (uint8_t)(c->zoom < s_zooms[NZOOM - 1]), 1,
                                 APP_ICON(ICON_ZOOM_IN), "Ctrl++" };
    it[n++] = (app_menu_item_t){ "Zoom arri\xc3\xa8re", M_ZOOM_OUT, (uint8_t)(c->zoom > s_zooms[0]), 0,
                                 APP_ICON(ICON_ZOOM_OUT), "Ctrl+-" };
    it[n++] = (app_menu_item_t){ zl, M_ZOOM_RESET, (uint8_t)(c->zoom != 100), 0, 0, "Ctrl+0" };
    it[n++] = (app_menu_item_t){ "Copier l'adresse de la page", M_COPY_URL,
                                 (uint8_t)(run && c->cur < c->nt && c->t[c->cur].url[0]), 1,
                                 APP_ICON(ICON_COPY), NULL };
    it[n++] = (app_menu_item_t){ "Fermer Chromium", M_CLOSE, 1, 1, APP_ICON(ICON_CLOSE), NULL };
    app_menu_show(&c->menu, W - 8, TAB_H + 40, it, n, W, H);
    if (c->menu.x + c->menu.w > W - 6) c->menu.x = W - 6 - c->menu.w;      /* under the button, to its left */
    c->paint = 1;
}

static void show_view(struct chr *c, int v)
{
    c->view = v;
    c->hover = 0;
    c->addr.focused = 0;
    if (v == VIEW_HISTORY) { c->hscroll = 0; app_field_set(&c->hq, ""); c->hq.focused = 1; }
    if (v == VIEW_CLEAR) c->wipe[0] = c->wipe[1] = c->wipe[2] = 1;
    c->paint = 1;
}

static void menu_command(struct chr *c, int id)
{
    switch (id) {
    case M_NEWTAB: new_tab(c); break;
    case M_HISTORY: show_view(c, VIEW_HISTORY); break;
    case M_CLEAR: show_view(c, VIEW_CLEAR); break;
    case M_ZOOM_IN: zoom_step(c, 1); break;
    case M_ZOOM_OUT: zoom_step(c, -1); break;
    case M_ZOOM_RESET: zoom_step(c, 0); break;
    case M_COPY_URL:
        if (c->cur < c->nt) clipboard_set_text(c->t[c->cur].url, (uint32_t)strlen(c->t[c->cur].url));
        break;
    case M_CLOSE: app_close_window(c->h); break;
    default: break;
    }
}

/* The address without its scheme and path, for the history's right column. */
static void host_of(const char *url, char *out, uint32_t cap)
{
    const char *p = strstr(url, "://");
    uint32_t n = 0;
    p = p ? p + 3 : url;
    if (!strncmp(p, "www.", 4)) p += 4;
    while (p[n] && p[n] != '/' && p[n] != '?' && p[n] != '#' && n + 1 < cap) n++;
    memcpy(out, p, n);
    out[n] = 0;
}

static int has_text(const char *hay, const char *q)
{
    for (; *hay; hay++) {
        const char *a = hay, *b = q;
        while (*a && *b && ((*a | (*a >= 'A' && *a <= 'Z' ? 32 : 0)) == (*b | (*b >= 'A' && *b <= 'Z' ? 32 : 0)))) {
            a++;
            b++;
        }
        if (!*b) return 1;
    }
    return 0;
}

static void day_label(int64_t when, char *out, uint32_t cap)
{
    static const char *const days[7] = { "dimanche", "lundi", "mardi", "mercredi", "jeudi", "vendredi", "samedi" };
    static const char *const months[12] = { "janvier", "f\xc3\xa9vrier", "mars", "avril", "mai", "juin", "juillet",
                                            "ao\xc3\xbbt", "septembre", "octobre", "novembre", ("d\xc3\xa9" "cembre") };
    struct datetime d, t;
    int64_t today = time_now_local() / 86400, day = when / 86400;
    if (day == today) { strlcpy(out, "Aujourd'hui", cap); return; }
    if (day == today - 1) { strlcpy(out, "Hier", cap); return; }
    time_to_datetime(when, 0, &d);
    time_to_datetime(time_now_local(), 0, &t);
    if (d.month < 1 || d.month > 12 || d.weekday > 6) { strlcpy(out, "Plus ancien", cap); return; }
    if (d.year == t.year) snprintf(out, cap, "%s %u %s", days[d.weekday], (uint32_t)d.day, months[d.month - 1]);
    else snprintf(out, cap, "%s %u %s %u", days[d.weekday], (uint32_t)d.day, months[d.month - 1], (uint32_t)d.year);
}

#define HIST_W(W) ((W) - 64 > 900 ? 900 : (W) - 64)
#define HIST_X(W) (((W) - HIST_W(W)) / 2)
#define HLIST_Y   (TOP + 110)
#define HEAD_H    38
#define ITEM_H    44

static void paint_history(struct chr *c, app_canvas_t *k)
{
    int32_t W = (int32_t)k->w, H = (int32_t)k->h, cw = HIST_W(W), x0 = HIST_X(W);
    static struct chr_visit v;
    app_canvas_t l;
    char last[64] = "", lab[64], t[16], host[96];
    int total = 0, any = 0;
    app_fill(k, 0, TOP, W, H - TOP, AW_BG);
    app_text(k, x0, TOP + 22, "Historique", 22, 1, AW_TEXT);
    const char *wl = "Effacer les donn\xc3\xa9" "es\xe2\x80\xa6";
    int32_t bw = app_text_w(wl, 13, 0) + 28;
    app_round(k, x0 + cw - bw - 44, TOP + 20, bw, 32, 6, c->hover == H_HCLEAR ? 0x30FFFFFFu : 0x18FFFFFFu);
    app_text(k, x0 + cw - bw - 30, TOP + 28, wl, 13, 0, AW_TEXT);
    app_button(k, x0 + cw - 36, TOP + 20, 32, 32, ICON_CLOSE, NULL, c->hover == H_HCLOSE, 1);
    app_field_paint(k, &c->hq, x0, TOP + 64, cw < 420 ? cw : 420, 32, "Rechercher dans l'historique");
    c->hn = 0;
    if (app_canvas_sub(k, 0, HLIST_Y, (uint32_t)W, (uint32_t)(H - HLIST_Y > 0 ? H - HLIST_Y : 1), &l)) return;
    int32_t y = -c->hscroll, lh = H - HLIST_Y;
    for (int i = 0; chr_hist_get(i, &v); i++) {
        if (c->hq.len && !has_text(v.title, c->hq.text) && !has_text(v.url, c->hq.text)) continue;
        any = 1;
        day_label(v.when, lab, sizeof lab);
        if (strcmp(lab, last)) {
            strlcpy(last, lab, sizeof last);
            if (y + HEAD_H > 0 && y < lh) app_text(&l, x0 + 4, y + 14, lab, 14, 1, AW_TEXT2);
            y += HEAD_H;
        }
        if (y + ITEM_H > 0 && y < lh && c->hn < HROWS) {
            int r = c->hn++;
            struct datetime d;
            c->hrow[r].y = y + HLIST_Y;
            c->hrow[r].when = v.when;
            strlcpy(c->hrow[r].url, v.url, sizeof c->hrow[r].url);
            if (c->hover == H_ROW + r || c->hover == H_ROWX + r)
                app_round(&l, x0 - 8, y, cw + 16, ITEM_H - 4, 6, AW_HOVER);
            time_to_datetime(v.when, 0, &d);
            app_fmt_time(t, sizeof t, d.hour, d.minute);
            app_text(&l, x0 + 4, y + 12, t, 12, 0, AW_TEXT3);
            host_of(v.url, host, sizeof host);
            app_text_fit(&l, x0 + 64, y + 11, cw - 300, v.title[0] ? v.title : host, 14, 0, AW_TEXT);
            app_text_fit(&l, x0 + cw - 220, y + 12, 170, host, 12, 0, AW_TEXT3);
            if (c->hover == H_ROW + r || c->hover == H_ROWX + r)
                app_icon(&l, ICON_CLOSE, 16, x0 + cw - 26, y + 11);
        }
        y += ITEM_H;
        total++;
    }
    if (!any)
        app_text(&l, x0 + 4, 16, c->hq.len ? "Aucune page ne correspond." :
                 "Les pages que vous ouvrez dans Chromium appara\xc3\xaetront ici.", 14, 0, AW_TEXT3);
    int32_t full = y + c->hscroll, max = full - lh + 20;
    if (c->hscroll > 0 && c->hscroll > (max > 0 ? max : 0)) { c->hscroll = max > 0 ? max : 0; c->paint = 1; }
    (void)total;
}

static int hit_history(struct chr *c, int32_t x, int32_t y)
{
    int32_t W = (int32_t)wm_get_client_width(c->h), cw = HIST_W(W), x0 = HIST_X(W);
    int32_t bw = app_text_w("Effacer les donn\xc3\xa9" "es\xe2\x80\xa6", 13, 0) + 28;
    if (y >= TOP + 20 && y < TOP + 52) {
        if (x >= x0 + cw - 36 && x < x0 + cw - 4) return H_HCLOSE;
        if (x >= x0 + cw - bw - 44 && x < x0 + cw - 44) return H_HCLEAR;
    }
    if (y >= TOP + 64 && y < TOP + 96 && x >= x0 && x < x0 + (cw < 420 ? cw : 420)) return H_HFIELD;
    if (y < HLIST_Y || x < x0 - 8 || x >= x0 + cw + 8) return 0;
    for (int r = 0; r < c->hn; r++)
        if (y >= c->hrow[r].y && y < c->hrow[r].y + ITEM_H - 4)
            return (x >= x0 + cw - 36 ? H_ROWX : H_ROW) + r;
    return 0;
}

#define CL_W 500
#define CL_H 340
static void clear_box(struct chr *c, int32_t *x, int32_t *y)
{
    int32_t W = (int32_t)wm_get_client_width(c->h), H = (int32_t)wm_get_client_height(c->h);
    *x = (W - CL_W) / 2;
    *y = TOP + (H - TOP - CL_H) / 2;
    if (*y < TOP + 10) *y = TOP + 10;
}

static void paint_clear(struct chr *c, app_canvas_t *k)
{
    static const char *const what[3] = { "Historique de navigation", ("Cookies et donn\xc3\xa9" "es des sites"),
                                         "Images et fichiers en cache" };
    static const char *const why_[3] = { NULL, ("Vous serez d\xc3\xa9" "connect\xc3\xa9 de la plupart des sites."),
                                         ("Les pages seront de nouveau t\xc3\xa9l\xc3\xa9" "charg\xc3\xa9" "es.") };
    int32_t W = (int32_t)k->w, H = (int32_t)k->h, x, y;
    char sub[64];
    app_fill(k, 0, TOP, W, H - TOP, AW_BG);
    clear_box(c, &x, &y);
    app_round(k, x - 1, y - 1, CL_W + 2, CL_H + 2, 10, AW_BORDER);
    app_round(k, x, y, CL_W, CL_H, 9, AW_CARD);
    app_text(k, x + 28, y + 24, "Effacer les donn\xc3\xa9" "es de navigation", 18, 1, AW_TEXT);
    for (int i = 0; i < 3; i++) {
        int32_t ry = y + 74 + i * 66;
        int n = chr_hist_count();
        if (c->hover == H_CHECK + i) app_round(k, x + 12, ry - 8, CL_W - 24, 58, 6, AW_HOVER);
        app_round(k, x + 28, ry + 2, 20, 20, 4, c->wipe[i] ? AW_ACCENT : 0xFF8A8A8Au);
        if (!c->wipe[i]) app_round(k, x + 30, ry + 4, 16, 16, 3, AW_CARD);
        else app_icon(k, ICON_CHECK, 16, x + 30, ry + 4);
        app_text(k, x + 62, ry, what[i], 14, 0, AW_TEXT);
        if (i == 0) snprintf(sub, sizeof sub, n ? "%d page%s" : "Vide", n, n > 1 ? "s" : "");
        app_text(k, x + 62, ry + 22, i == 0 ? sub : why_[i], 12, 0, AW_TEXT3);
    }
    int ok = c->wipe[0] || c->wipe[1] || c->wipe[2];
    app_round(k, x + CL_W - 248, y + CL_H - 60, 104, 36, 6, c->hover == H_CANCEL ? 0x30FFFFFFu : 0x18FFFFFFu);
    app_text(k, x + CL_W - 248 + (104 - app_text_w("Annuler", 14, 0)) / 2, y + CL_H - 51, "Annuler", 14, 0, AW_TEXT);
    app_round(k, x + CL_W - 132, y + CL_H - 60, 104, 36, 6, !ok ? 0x30FFFFFFu : c->hover == H_DOIT ?
              (AW_ACCENT & 0xFFFFFFu) | 0xD0000000u : AW_ACCENT);
    app_text(k, x + CL_W - 132 + (104 - app_text_w("Effacer", 14, 1)) / 2, y + CL_H - 51, "Effacer", 14, 1,
             ok ? 0xFF101820u : AW_TEXT3);
}

static int hit_clear(struct chr *c, int32_t mx, int32_t my)
{
    int32_t x, y;
    clear_box(c, &x, &y);
    for (int i = 0; i < 3; i++) {
        int32_t ry = y + 74 + i * 66;
        if (mx >= x + 12 && mx < x + CL_W - 12 && my >= ry - 8 && my < ry + 50) return H_CHECK + i;
    }
    if (my >= y + CL_H - 60 && my < y + CL_H - 24) {
        if (mx >= x + CL_W - 248 && mx < x + CL_W - 144) return H_CANCEL;
        if (mx >= x + CL_W - 132 && mx < x + CL_W - 28) return H_DOIT;
    }
    return 0;
}

/* What the clearing panel asks for. The cookies are the browser's; the rest
 * of what sites keep (local storage, databases, workers...) is cleared for
 * each site of the history and of the open tabs. */
static void wipe(struct chr *c)
{
    static char origins[64][96];
    int n = 0, run = c->state == ST_RUN;
    if (!(c->wipe[0] || c->wipe[1] || c->wipe[2])) return;
    if (c->wipe[1] && run) {
        char q[160], p[260];
        n = chr_hist_origins(origins, 60);
        for (int i = 0; i < c->nt && n < 64; i++) {
            int seen = 0;
            if (!chr_origin_of(c->t[i].url, origins[n], sizeof origins[0])) continue;
            for (int j = 0; j < n && !seen; j++) seen = !strcmp(origins[j], origins[n]);
            if (!seen) n++;
        }
        for (int i = 0; i < n; i++) {
            quote(q, sizeof q, origins[i]);
            snprintf(p, sizeof p, "{\"origin\":%s,\"storageTypes\":\"all\"}", q);
            ask_page(c, ID_ANY, "Storage.clearDataForOrigin", p);     /* the browser's answers "Internal error" */
        }
        ask(c, "", ID_ANY, "Storage.clearCookies", "{}");
    }
    if (c->wipe[2] && run) ask_page(c, ID_ANY, "Network.clearBrowserCache", "{}");
    if (c->wipe[0]) chr_hist_clear();
    if ((c->wipe[1] || c->wipe[2]) && run) ask_page(c, ID_ANY, "Page.reload", "{}");
    if ((c->wipe[1] || c->wipe[2]) && !run)
        (void)farfa_notify(FI_WEB2, "Chromium", "Chromium n'est pas d\xc3\xa9marr\xc3\xa9",
                           "Seul l'historique a pu \xc3\xaatre effac\xc3\xa9.", NULL, 0);
    else
        (void)farfa_notify(FI_WEB2, "Chromium", "Donn\xc3\xa9" "es de navigation effac\xc3\xa9" "es",
                           c->wipe[1] ? "Les cookies ont \xc3\xa9t\xc3\xa9 supprim\xc3\xa9s." : "", NULL, 0);
}

/* A click on the history page or the clearing panel. */
static void view_click(struct chr *c, int t, int32_t x)
{
    int32_t W = (int32_t)wm_get_client_width(c->h);
    if (t == H_HCLOSE || t == H_CANCEL) { show_view(c, VIEW_PAGE); return; }
    if (t == H_HCLEAR) { show_view(c, VIEW_CLEAR); return; }
    if (t == H_HFIELD) { c->hq.focused = 1; app_field_click(&c->hq, x - HIST_X(W)); return; }
    if (t >= H_CHECK && t < H_CHECK + 3) { c->wipe[t - H_CHECK] ^= 1; return; }
    if (t == H_DOIT) { wipe(c); show_view(c, VIEW_PAGE); return; }
    if (t >= H_ROWX && t < H_ROWX + c->hn) {
        chr_hist_remove(c->hrow[t - H_ROWX].when, c->hrow[t - H_ROWX].url);
        return;
    }
    if (t >= H_ROW && t < H_ROW + c->hn) {
        static char u[512];
        strlcpy(u, c->hrow[t - H_ROW].url, sizeof u);
        show_view(c, VIEW_PAGE);
        if (c->state == ST_RUN) go(c, u);
    }
}

static void paint(int h, void *ctx)
{
    static const system_icon_t icons[NBTN] = { ICON_BACK, ICON_FORWARD, ICON_REFRESH, ICON_HOME };
    struct chr *c = ctx;
    app_canvas_t k;
    int32_t W, H, tw;
    if (app_canvas(h, &k)) return;
    W = (int32_t)k.w;
    H = (int32_t)k.h;
    app_fill(&k, 0, 0, W, TAB_H, AW_SIDE);
    app_fill(&k, 0, TAB_H, W, BAR_H, AW_CARD);
    tw = tab_w(c, W);
    for (int i = 0; i < c->nt; i++) {
        struct tab *t = &c->t[i];
        int32_t x = i * tw;
        if (i == c->cur) app_round(&k, x + 2, 4, tw - 4, TAB_H, 6, AW_CARD);
        else if (c->hover == 100 + i) app_round(&k, x + 2, 4, tw - 4, TAB_H - 8, 6, AW_HOVER);
        if (t->loading) app_round(&k, x + 10, 14, 8, 8, 4, AW_ACCENT);
        app_text_fit(&k, x + 24, 10, tw - 54, t->title[0] ? t->title : "Nouvel onglet", 13, 0,
                     i == c->cur ? AW_TEXT : AW_TEXT2);
        app_icon(&k, ICON_CLOSE, 16, x + tw - 24, 10);
    }
    if (c->nt) app_button(&k, c->nt * tw + 4, 3, 28, 28, ICON_ADD, NULL, c->hover == 300, 1);
    for (int i = 0; i < NBTN; i++)
        app_button(&k, 6 + i * 36, TAB_H + 5, 32, 32, icons[i], NULL, c->hover == i + 1, c->state == ST_RUN);
    app_field_paint(&k, &c->addr, 6 + NBTN * 36 + 4, TAB_H + 6, W - NBTN * 36 - 60, 30,
                    "Rechercher ou saisir une adresse");
    if (c->zoom != 100) {                                        /* the zoom, in the field's end */
        char z[16];
        snprintf(z, sizeof z, "%d %%", c->zoom);
        app_text(&k, W - 58 - app_text_w(z, 12, 0), TAB_H + 14, z, 12, 0, AW_TEXT3);
    }
    app_button(&k, W - 40, TAB_H + 5, 32, 32, ICON_MORE, NULL, c->hover == H_MENU || c->menu.open, 1);
    if (c->view == VIEW_HISTORY) {
        paint_history(c, &k);
    } else if (c->view == VIEW_CLEAR) {
        paint_clear(c, &k);
    } else if (c->state == ST_RUN && c->cur < c->nt && c->t[c->cur].neterr[0]) {
        int32_t y = mid(c) - 80;
        app_fill(&k, 0, TOP, W, H - TOP, AW_BG);
        center(&k, y, "Page inaccessible", 22, 1, AW_TEXT);
        center(&k, y + 44, why(c->t[c->cur].neterr), 14, 0, AW_TEXT2);
        center(&k, y + 72, c->t[c->cur].neterr, 12, 0, AW_TEXT3);
    } else if (c->state == ST_RUN && c->img) {
        uint64_t f;
        spin_lock_irqsave(&c->lock, &f);
        uint32_t w = c->iw < k.w ? c->iw : k.w, n = c->ih < (uint32_t)(H - TOP) ? c->ih : (uint32_t)(H - TOP);
        for (uint32_t y = 0; y < n; y++)
            memcpy(k.s.pixels + (uint64_t)(y + TOP) * k.s.stride, c->img + (uint64_t)y * c->iw, w * 4u);
        spin_unlock_irqrestore(&c->lock, f);
        app_fill(&k, (int32_t)w, TOP, W - (int32_t)w, (int32_t)n, 0xFFFFFFFFu);
        app_fill(&k, 0, TOP + (int32_t)n, W, H - TOP - (int32_t)n, 0xFFFFFFFFu);
    } else {
        paint_message(c, &k);
    }
    if (c->menu.open) app_menu_paint(&k, &c->menu);
}

static int hit(struct chr *c, int32_t x, int32_t y)
{
    int32_t W = (int32_t)wm_get_client_width(c->h), tw = tab_w(c, W);
    if (y >= 0 && y < TAB_H) {
        int i = tw ? x / tw : 0;
        if (tw && x >= 0 && i < c->nt) return x >= (i + 1) * tw - 28 ? 200 + i : 100 + i;
        if (c->nt && x >= c->nt * tw + 4 && x < c->nt * tw + 32) return 300;
        return 0;
    }
    if (y >= TAB_H && y < TOP && x >= 6 && x < 6 + NBTN * 36) return 1 + (x - 6) / 36;
    if (y >= TAB_H && y < TOP && x >= W - 40 && x < W - 8) return H_MENU;
    if (y >= TOP && c->view == VIEW_HISTORY) return hit_history(c, x, y);
    if (y >= TOP && c->view == VIEW_CLEAR) return hit_clear(c, x, y);
    if (c->state != ST_RUN && c->state != ST_START && x >= (W - 240) / 2 && x < (W + 240) / 2 && y >= mid(c) + 20 &&
        y < mid(c) + 60)
        return 400;
    return 0;
}

static uint32_t mods_of(uint32_t m)
{
    return (m & AK_MOD_ALT ? 1u : 0) | (m & AK_MOD_CTRL ? 2u : 0) | (m & AK_MOD_SHIFT ? 8u : 0);
}

/* A point of the picture to the page's CSS pixels: the picture is the page
 * enlarged by the zoom. */
static void to_page(struct chr *c, int32_t *x, int32_t *y)
{
    *x = *x * 100 / c->zoom;
    *y = *y * 100 / c->zoom;
}

static void send_mouse(struct chr *c, int id, const char *type, int32_t x, int32_t y, const char *button, uint8_t held,
                       int clicks)
{
    char p[220];
    uint32_t b = (held & 1u) | (held & 2u) | (held & 4u);        /* the same bits: left 1, right 2, middle 4 */
    to_page(c, &x, &y);
    snprintf(p, sizeof p, "{\"type\":\"%s\",\"x\":%d,\"y\":%d,\"button\":\"%s\",\"buttons\":%u,\"clickCount\":%d}",
             type, x, y, button, b, clicks);
    ask_page(c, id, "Input.dispatchMouseEvent", p);
}

static void mouse(int h, void *ctx, int32_t x, int32_t y, uint8_t b)
{
    static const char *const names[3] = { "left", "right", "middle" };
    struct chr *c = ctx;
    uint8_t was = c->btn, down = (uint8_t)(b & ~was);
    int32_t W = (int32_t)wm_get_client_width(h), fx = 6 + NBTN * 36 + 4;
    int t = hit(c, x, y), in_page = c->state == ST_RUN && y >= TOP && c->view == VIEW_PAGE;
    c->btn = b;
    if (c->menu.open) {                                          /* it takes the mouse while open */
        int r = app_menu_mouse(&c->menu, x, y, (down & 3) != 0);
        c->paint = 1;
        if (r >= 0) menu_command(c, r);
        return;
    }
    if (t != c->hover) { c->hover = t; c->paint = 1; }
    if ((down & 1) && !in_page) {
        int field = y >= TAB_H && y < TOP && x >= fx && x < W - 50;
        if (field && !c->addr.focused) { c->addr.focused = 1; c->addr.select_all = 1; c->addr.caret = c->addr.len; }
        else if (field) app_field_click(&c->addr, x - fx);
        else c->addr.focused = 0;
        c->paint = 1;
        if (t != H_HFIELD) c->hq.focused = 0;
        if (t == H_MENU) { open_menu(c); return; }
        if (t >= H_HCLEAR) { view_click(c, t, x); return; }
        if (t == 400) {
            if (c->state == ST_ABSENT) install(c);
            else if (c->state == ST_INSTALL) c->ci.cancel = 1;
            else if (c->state == ST_ENDED) begin(c);
        } else if (t == 300) new_tab(c);
        else if (t >= 200) close_tab(c, t - 200);
        else if (t >= 100) select_tab(c, t - 100);
        else if (t == 1) eval(c, ID_ANY, "history.back()");
        else if (t == 2) eval(c, ID_ANY, "history.forward()");
        else if (t == 3) ask_page(c, ID_ANY, "Page.reload", "{}");
        else if (t == 4) go(c, HOME);
        return;
    }
    if (c->addr.focused && (b & 1) && (was & 1) && y >= TAB_H && y < TOP) {
        app_field_drag(&c->addr, x - fx);
        c->paint = 1;
        return;
    }
    if (c->state != ST_RUN) return;
    for (int i = 0; i < 3; i++) {
        uint8_t m = (uint8_t)(1u << i);
        if (!((was ^ b) & m)) continue;
        if (b & m) {
            uint64_t now = app_now_ms();
            int near = x - c->cx < 5 && c->cx - x < 5 && y - c->cy < 5 && c->cy - y < 5;
            if (!in_page) continue;
            if (c->addr.focused) { c->addr.focused = 0; c->paint = 1; }
            c->clicks = near && now - c->click_at < app_dblclick_ms() ? c->clicks % 3 + 1 : 1;
            c->click_at = now;
            c->cx = x;
            c->cy = y;
            c->mx = -1;
            c->pressed |= m;
            send_mouse(c, ID_ANY, "mousePressed", x, y - TOP, names[i], b, c->clicks);
        } else if (c->pressed & m) {                             /* not a release of a press elsewhere */
            c->pressed &= (uint8_t)~m;
            send_mouse(c, ID_ANY, "mouseReleased", x, y - TOP, names[i], b, c->clicks);
        }
    }
    if (was == b && (in_page || b)) { c->mx = x; c->my = y - TOP; }
}

static void wheel(int h, void *ctx, int32_t x, int32_t y, int32_t n)
{
    struct chr *c = ctx;
    char p[160];
    if (c->view == VIEW_HISTORY) {
        c->hscroll += n * 88;
        if (c->hscroll < 0) c->hscroll = 0;
        c->paint = 1;
        return;
    }
    if (c->state != ST_RUN || y < TOP || c->view != VIEW_PAGE || c->menu.open) return;
    y -= TOP;
    to_page(c, &x, &y);
    snprintf(p, sizeof p, "{\"type\":\"mouseWheel\",\"x\":%d,\"y\":%d,\"deltaX\":0,\"deltaY\":%d}",
             x, y, n * 100);
    ask_page(c, ID_ANY, "Input.dispatchMouseEvent", p);
}

static void send_key(struct chr *c, const char *key, const char *code, int vk, const char *text, uint32_t mods,
                     const char *command)
{
    char p[420], qk[24], qt[24], cmd[48];
    quote(qk, sizeof qk, key);
    quote(qt, sizeof qt, text);
    cmd[0] = 0;
    if (command) snprintf(cmd, sizeof cmd, ",\"commands\":[\"%s\"]", command);
    snprintf(p, sizeof p, "{\"type\":\"%s\",\"key\":%s,\"code\":\"%s\",\"windowsVirtualKeyCode\":%d,\"text\":%s,"
             "\"modifiers\":%u%s}", text[0] ? "keyDown" : "rawKeyDown", qk, code, vk, qt, mods, cmd);
    ask_page(c, ID_ANY, "Input.dispatchKeyEvent", p);
    snprintf(p, sizeof p, "{\"type\":\"keyUp\",\"key\":%s,\"code\":\"%s\",\"windowsVirtualKeyCode\":%d,"
             "\"modifiers\":%u}",
             qk, code, vk, mods);
    ask_page(c, ID_ANY, "Input.dispatchKeyEvent", p);
}

static void insert(struct chr *c, const char *text)
{
    uint32_t n = (uint32_t)strlen(text);
    char *q = kmalloc(n * 6 + 16), *p = kmalloc(n * 6 + 48);
    if (q && p) {
        quote(q, n * 6 + 16, text);
        snprintf(p, n * 6 + 48, "{\"text\":%s}", q);
        ask_page(c, ID_ANY, "Input.insertText", p);
    }
    kfree(q);
    kfree(p);
}

static void paste(struct chr *c)
{
    char *t = kmalloc(65536);
    if (!t) return;
    t[0] = 0;
    uint32_t n = clipboard_get_text(t, 65536);
    t[n < 65535 ? n : 65535] = 0;
    insert(c, t);
    kfree(t);
}

static int key(int h, void *ctx, const appkey_t *k)
{
    static const struct { int ak; const char *key; int vk; const char *text; } named[] = {
        { AK_ENTER, "Enter", 13, "\r" }, { AK_BACKSPACE, "Backspace", 8, "" }, { AK_TAB, "Tab", 9, "" },
        { AK_ESC, "Escape", 27, "" }, { AK_DELETE, "Delete", 46, "" }, { AK_LEFT, "ArrowLeft", 37, "" },
        { AK_UP, "ArrowUp", 38, "" }, { AK_RIGHT, "ArrowRight", 39, "" }, { AK_DOWN, "ArrowDown", 40, "" },
        { AK_HOME, "Home", 36, "" }, { AK_END, "End", 35, "" }, { AK_PGUP, "PageUp", 33, "" },
        { AK_PGDN, "PageDown", 34, "" }, { AK_F2, "F2", 113, "" }, { AK_F3, "F3", 114, "" },
    };
    struct chr *c = ctx;
    uint32_t m = mods_of(k->mods);
    char low = k->code == AK_CHAR ? (char)(k->ch >= 'A' && k->ch <= 'Z' ? k->ch + 32 : k->ch) : 0;
    int ctrl = (k->mods & AK_MOD_CTRL) && !(k->mods & AK_MOD_ALT);

    if (c->menu.open) {
        int r = app_menu_key(&c->menu, k);
        c->paint = 1;
        if (r >= 0) menu_command(c, r);
        return 1;
    }
    if (k->code == AK_F10 || (k->mods == AK_MOD_ALT && low == 'f')) { open_menu(c); return 1; }
    if (ctrl && low == 'h') { show_view(c, c->view == VIEW_HISTORY ? VIEW_PAGE : VIEW_HISTORY); return 1; }
    if (ctrl && (k->mods & AK_MOD_SHIFT) && k->code == AK_DELETE) { show_view(c, VIEW_CLEAR); return 1; }
    if (ctrl && (low == '+' || low == '=')) { zoom_step(c, 1); return 1; }
    if (ctrl && low == '-') { zoom_step(c, -1); return 1; }
    if (ctrl && (low == '0' || (uint8_t)k->ch == 0xE0)) { zoom_step(c, 0); return 1; }   /* AZERTY: the 0 key */
    if (c->view == VIEW_CLEAR && !c->addr.focused) {
        if (k->code == AK_ESC) show_view(c, VIEW_PAGE);
        else if (k->code == AK_ENTER) { wipe(c); show_view(c, VIEW_PAGE); }
        return 1;
    }
    if (c->view == VIEW_HISTORY && !c->addr.focused) {
        if (k->code == AK_ESC && !c->hq.len) { show_view(c, VIEW_PAGE); return 1; }
        if (k->code == AK_ESC) app_field_set(&c->hq, "");
        else { c->hq.focused = 1; if (app_field_key(&c->hq, k)) c->hscroll = 0; }
        c->paint = 1;
        return 1;
    }
    if (ctrl && low == 'l') { c->addr.focused = c->addr.select_all = 1; c->paint = 1; return 1; }
    if (ctrl && low == 't') { new_tab(c); return 1; }
    if (ctrl && low == 'w') { close_tab(c, c->cur); return 1; }
    if (c->addr.focused) {
        int r = app_field_key(&c->addr, k);
        if (r == 2) go(c, c->addr.text);
        else if (!r && k->code == AK_ESC) {
            c->addr.focused = 0;
            app_field_set(&c->addr, c->cur < c->nt ? c->t[c->cur].url : "");
        }
        c->paint = 1;
        return 1;
    }
    if (c->state != ST_RUN) return 0;
    if (k->code == AK_F5 || (ctrl && low == 'r')) { ask_page(c, ID_ANY, "Page.reload", "{}"); return 1; }
    if (k->mods == AK_MOD_ALT && k->code == AK_LEFT) { eval(c, ID_ANY, "history.back()"); return 1; }
    if (k->mods == AK_MOD_ALT && k->code == AK_RIGHT) { eval(c, ID_ANY, "history.forward()"); return 1; }
    if (ctrl && low == 'v') { paste(c); return 1; }
    if (ctrl && (low == 'c' || low == 'x'))
        eval(c, ID_COPY, "(()=>{const e=document.activeElement;return e&&e.selectionStart!=null&&e.value!=null?"
                         "e.value.slice(e.selectionStart,e.selectionEnd):String(getSelection())})()");
    if (k->code == AK_CHAR) {
        char t[5] = { 0 }, code[8] = "";
        const char *cmd = !ctrl ? NULL : low == 'a' ? "selectAll" : low == 'x' ? "cut" : low == 'z' ? "undo" :
                          low == 'y' ? "redo" : NULL;
        uint32_t n = app_key_utf8(k->ch, t);
        int vk = low >= 'a' && low <= 'z' ? low - 32 : low >= '0' && low <= '9' ? low : low == ' ' ? 32 : 0;
        t[n < 4 ? n : 4] = 0;
        if (low >= 'a' && low <= 'z') snprintf(code, sizeof code, "Key%c", low - 32);
        else if (low == ' ') strlcpy(code, "Space", sizeof code);
        if (!ctrl && (uint8_t)t[0] >= 0x80) { insert(c, t); return 1; }      /* accents: no key of a US keyboard */
        send_key(c, t, code, vk, ctrl ? "" : t, m, cmd);
        return 1;
    }
    for (uint32_t i = 0; i < sizeof named / sizeof named[0]; i++)
        if (named[i].ak == k->code) {
            send_key(c, named[i].key, named[i].key, named[i].vk, named[i].text, m, NULL);
            return 1;
        }
    return 0;
}

static void tick(int h, void *ctx)
{
    struct chr *c = ctx;
    uint64_t now = app_now_ms();
    if (c->state == ST_RUN) {
        int32_t w, n;
        page_size(c, &w, &n);
        if (c->vw && (w != c->vw || n != c->vh)) show_tab(c);
        if (c->mx >= 0 && (!c->moving || now - c->move_at > 1000)) {
            int32_t x = c->mx;
            c->mx = -1;
            c->moving = 1;
            c->move_at = now;
            send_mouse(c, ID_MOVE, "mouseMoved", x, c->my,
                       c->btn & 1 ? "left" : c->btn & 2 ? "right" : "none", c->btn, 0);
        }
    } else if (c->state != ST_ABSENT && c->state != ST_ENDED) {
        static uint64_t last;
        if (now - last > 500) { last = now; c->paint = 1; }
    }
    if (c->paint) { c->paint = 0; appwin_invalidate(h); }
}

static void destroyed(int h, void *ctx)
{
    struct chr *c = ctx;
    c->quit = 1;
    c->ci.cancel = 1;
    chr_put(c);
}

static const appwin_ops_t ops = {
    .paint = paint, .mouse = mouse, .key = key, .wheel = wheel, .tick = tick, .destroyed = destroyed,
};

/* chromium.exe [address] */
int farfa_app_main(int argc, char **argv)
{
    struct chr *c = kmalloc_zeroed(sizeof *c);
    if (!c) return -1;
    c->lock = (spinlock_t)SPINLOCK_INIT;
    c->refs = 1;
    c->mx = -1;
    c->zoom = 100;
    strlcpy(c->first, argc > 1 && argv[1][0] ? argv[1] : HOME, sizeof c->first);
    c->h = wm_create_window("Chromium", 200, 50, 1180, 800, WM_DEFAULT_FLAGS);
    if (c->h < 0) { kfree(c); return -1; }
    if (appwin_attach(c->h, &ops, c)) { wm_destroy_window(c->h); kfree(c); return -1; }
    appwin_set_kind(c->h, APPK_CHROMIUM);
    wm_raise_window(c->h);
    wm_focus_window(c->h);
    if (chr_installed()) begin(c);
    return 0;
}
