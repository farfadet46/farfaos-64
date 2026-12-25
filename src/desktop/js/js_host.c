/* ============================================================================
 * js_host.c -- JavaScript pages for the FarfaOS browser (see desktop/js.h)
 *
 * One QuickJS runtime and context per page. The page's objects (window,
 * document, elements, events, timers) are written in JavaScript
 * (prelude.js) over the small native object __n below, which works on the
 * document tree (dom.c) by node numbers. Built with SSE (QuickJS's numbers
 * are doubles): the scheduler keeps each thread's FPU/SSE state.
 * ============================================================================ */

#include "desktop/js.h"
#include "desktop/dom.h"
#include "kernel/mm/heap.h"
#include "kernel/timer.h"
#include "kernel/klog.h"
#include "kernel/errno.h"
#include "kernel/sched/task.h"
#include "kernel/sched/spinlock.h"
#include "kernel/net/http.h"
#include "libc/string.h"
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter"
#include "quickjs.h"
#pragma clang diagnostic pop
#include "js_prelude.h"                  /* fjs_prelude[]: prelude.js (build/generated) */

#define FJS_MEM_MAX     (96u << 20)
#define FJS_STACK       (1u << 20)        /* the browser's page thread is bigger than this */
#define FJS_TIMERS      256
#define FJS_SCRIPTS     96
#define FJS_SCRIPT_MAX  (12u << 20)
#define FJS_SRCS        32               /* scripts kept, to quote the code an error points at */
#define FJS_SRCS_MAX    (48u << 20)
#define FJS_LOG_MAX     (64u * 1024u)
#define FJS_UA          "Mozilla/5.0 (FarfaOS 64) Navigateur/1.0 QuickJS"

typedef unsigned long fjs_jmp_buf[8];
int lc_setjmp(fjs_jmp_buf b) __attribute__((returns_twice));
void lc_longjmp(fjs_jmp_buf b, int v) __attribute__((noreturn));

struct fjs_timer { int id; uint64_t due; };
struct fjs_src { char name[200]; char *code; uint32_t len; };

struct fjs_page {
    JSRuntime   *rt;
    JSContext   *ctx;
    struct dom   dom;
    char         url[1024];
    fjs_fetch_fn fetch;
    void        *user;
    uint64_t     deadline;            /* interrupt: stop the script after this (ms) */
    int          stopped;             /* the last call was stopped by the deadline */
    struct fjs_timer timers[FJS_TIMERS];
    int          ntimers;
    int32_t      cur_script;          /* the <script> running (document.write), -1 */
    int          ready;               /* 0 loading, 1 interactive, 2 complete */
    char        *nav;
    int          nav_new_window;
    char        *alert;
    char         log[FJS_LOG_MAX];
    uint32_t     nlog;
    uint32_t     errors;
    int          dead;                /* QuickJS gave up (out of memory...): nothing more runs */
    fjs_jmp_buf  abort_jb;
    int          in_call;
    int32_t      pending[FJS_SCRIPTS];  /* inline scripts put into the document, to run now */
    int          npending, pending_depth;
    int32_t      async[FJS_SCRIPTS];    /* <script src> put in by a script: run after the current task */
    int          nasync;
    struct fjs_src srcs[FJS_SRCS];      /* the external scripts' code (errors quote it) */
    int          nsrcs;
    uint32_t     srcs_bytes;
};

/* ---- QuickJS's abort(): back to the page call that was running ---- */

static spinlock_t s_pages_lock = SPINLOCK_INIT;
static struct { void *thread; struct fjs_page *pg; } s_running[16];

static void set_running(struct fjs_page *pg)
{
    void *t = thread_current();
    uint64_t irq;
    spin_lock_irqsave(&s_pages_lock, &irq);
    int free_slot = -1;
    for (int i = 0; i < 16; i++) {
        if (s_running[i].thread == t) { s_running[i].pg = pg; free_slot = -2; break; }
        if (!s_running[i].thread && free_slot == -1) free_slot = i;
    }
    if (free_slot >= 0 && pg) { s_running[free_slot].thread = t; s_running[free_slot].pg = pg; }
    if (!pg) for (int i = 0; i < 16; i++) if (s_running[i].thread == t) s_running[i].thread = NULL;
    spin_unlock_irqrestore(&s_pages_lock, irq);
}

void fjs_abort(void) __attribute__((noreturn));
void fjs_abort(void)
{
    void *t = thread_current();
    struct fjs_page *pg = NULL;
    uint64_t irq;
    spin_lock_irqsave(&s_pages_lock, &irq);
    for (int i = 0; i < 16; i++) if (s_running[i].thread == t) pg = s_running[i].pg;
    spin_unlock_irqrestore(&s_pages_lock, irq);
    if (pg && pg->in_call) lc_longjmp(pg->abort_jb, 1);
    klog(LOG_ERROR, "js", "QuickJS abort outside a page call");
    for (;;) yield();
}

uint64_t fjs_now_ms(void) { return uptime_ns() / 1000000ull; }

static int interrupt(JSRuntime *rt, void *opaque)
{
    (void)rt;
    struct fjs_page *pg = opaque;
    if (pg->deadline && fjs_now_ms() > pg->deadline) { pg->stopped = 1; return 1; }
    return 0;
}

static void log_add(struct fjs_page *pg, const char *s, uint32_t n)
{
    if (n > FJS_LOG_MAX / 2) n = FJS_LOG_MAX / 2;
    if (pg->nlog + n + 2 > FJS_LOG_MAX) {               /* keep the newest lines */
        uint32_t drop = pg->nlog + n + 2 - FJS_LOG_MAX;
        if (drop > pg->nlog) drop = pg->nlog;
        memmove(pg->log, pg->log + drop, pg->nlog - drop);
        pg->nlog -= drop;
    }
    for (uint32_t k = 0; k < n; k++)                    /* a line break inside a message: \x1f */
        pg->log[pg->nlog + k] = s[k] == '\n' ? '\x1f' : s[k] == '\r' ? ' ' : s[k];
    pg->nlog += n;
    pg->log[pg->nlog++] = '\n';
    pg->log[pg->nlog] = 0;
}

/* text names a place "file:line:col" of a script kept: a line quoting the code there. */
static void add_snippet(struct fjs_page *pg, const char *text)
{
    const char *best = NULL;
    const struct fjs_src *bs = NULL;
    uint32_t bl = 0, bc = 0;
    for (int i = 0; i < pg->nsrcs; i++) {
        const struct fjs_src *sr = &pg->srcs[i];
        size_t nl = strlen(sr->name);
        for (const char *p = text; (p = strstr(p, sr->name)) != NULL; p += nl) {
            const char *q = p + nl;
            if (*q != ':') continue;
            uint32_t l = 0, c = 0;
            q++;
            if (*q < '0' || *q > '9') continue;
            while (*q >= '0' && *q <= '9') l = l * 10 + (uint32_t)(*q++ - '0');
            if (*q++ != ':' || *q < '0' || *q > '9') continue;
            while (*q >= '0' && *q <= '9') c = c * 10 + (uint32_t)(*q++ - '0');
            if (!best || p < best) { best = p; bs = sr; bl = l; bc = c; }
            break;
        }
    }
    if (!bs || !bl) return;
    uint32_t off = 0, line = 1;
    while (off < bs->len && line < bl) { if (bs->code[off] == '\n') line++; off++; }
    off += bc > 0 ? bc - 1 : 0;
    if (off > bs->len) return;
    uint32_t from = off > 70 ? off - 70 : 0, to = off + 70 < bs->len ? off + 70 : bs->len;
    char out[260];
    uint32_t o = 0;
    const char *base = bs->name;
    for (const char *c = bs->name; *c; c++) if (*c == '/') base = c + 1;
    const char *pre = "[code] ";
    while (*pre) out[o++] = *pre++;
    for (const char *c = base; *c && *c != '?' && o < 40; c++) out[o++] = *c;
    o += (uint32_t)snprintf(out + o, sizeof out - o, ":%u:%u : ", bl, bc);
    for (uint32_t k = from; k < to && o + 8 < sizeof out; k++) {
        if (k == off) { out[o++] = '>'; out[o++] = '>'; }
        char ch = bs->code[k];
        out[o++] = ch == '\n' || ch == '\r' || ch == '\t' ? ' ' : ch;
    }
    log_add(pg, out, o);
}

/* A promise rejected with no handler: an error too (async code fails there). */
static void on_rejection(JSContext *ctx, JSValueConst promise, JSValueConst reason, int handled, void *opaque)
{
    (void)promise;
    struct fjs_page *pg = opaque;
    if (handled || !pg) return;
    pg->errors++;
    char line[400];
    uint32_t o = 0;
    const char *pre = "[erreur] promesse rejet\xc3\xa9" "e : ";
    while (*pre) line[o++] = *pre++;
    const char *s = JS_ToCString(ctx, reason);
    if (s) { for (const char *c = s; *c && o + 1 < sizeof line; c++) line[o++] = *c; JS_FreeCString(ctx, s); }
    const char *ss = NULL;
    JSValue st = JS_UNDEFINED;
    if (JS_IsError(ctx, reason)) {
        st = JS_GetPropertyStr(ctx, reason, "stack");
        ss = JS_IsUndefined(st) ? NULL : JS_ToCString(ctx, st);
        if (ss) {
            const char *nl = ss;
            while (*nl == ' ') nl++;
            if (o + 4 < sizeof line) { line[o++] = ' '; line[o++] = '('; }
            for (const char *c = nl; *c && *c != '\n' && o + 2 < sizeof line; c++) line[o++] = *c;
            if (o + 1 < sizeof line) line[o++] = ')';
        }
    }
    log_add(pg, line, o);
    if (ss) { add_snippet(pg, ss); JS_FreeCString(ctx, ss); }
    JS_FreeValue(ctx, st);
}

/* The exception of a failed call: into the log. */
static void report_exception(struct fjs_page *pg)
{
    JSContext *ctx = pg->ctx;
    JSValue e = JS_GetException(ctx);
    pg->errors++;
    if (pg->stopped) {
        static const char m[] = "[erreur] script arr\xc3\xaat\xc3\xa9 : il prenait trop de temps";
        log_add(pg, m, sizeof m - 1);
    } else {
        const char *s = JS_ToCString(ctx, e);
        char line[400];
        uint32_t o = 0;
        const char *pre = "[erreur] ";
        while (*pre) line[o++] = *pre++;
        if (s) for (const char *c = s; *c && o + 1 < sizeof line; c++) line[o++] = *c;
        if (s) JS_FreeCString(ctx, s);
        if (JS_IsError(ctx, e)) {
            JSValue st = JS_GetPropertyStr(ctx, e, "stack");
            const char *ss = JS_IsUndefined(st) ? NULL : JS_ToCString(ctx, st);
            if (ss) {
                const char *nl = ss;
                while (*nl == ' ') nl++;
                if (o + 4 < sizeof line) { line[o++] = ' '; line[o++] = '('; }
                for (const char *c = nl; *c && *c != '\n' && o + 2 < sizeof line; c++) line[o++] = *c;
                if (o + 1 < sizeof line) line[o++] = ')';
            }
            log_add(pg, line, o);
            if (ss) { add_snippet(pg, ss); JS_FreeCString(ctx, ss); }
            JS_FreeValue(ctx, st);
            JS_FreeValue(ctx, e);
            return;
        }
        log_add(pg, line, o);
    }
    JS_FreeValue(ctx, e);
}

/* Run the promise jobs (then/await) the call left. */
static void run_jobs(struct fjs_page *pg)
{
    JSContext *c;
    for (int i = 0; i < 10000; i++) {
        int r = JS_ExecutePendingJob(pg->rt, &c);
        if (r <= 0) { if (r < 0) report_exception(pg); break; }
    }
}

/* Calls from the host go through here: the time budget, abort() caught. */
#define CALL_BEGIN(pg, budget)                                  \
    if ((pg)->dead) return;                                      \
    set_running(pg);                                             \
    (pg)->deadline = fjs_now_ms() + (budget);                    \
    (pg)->stopped = 0;                                           \
    (pg)->in_call = 1;                                           \
    if (lc_setjmp((pg)->abort_jb)) {                             \
        (pg)->in_call = 0;                                       \
        (pg)->dead = 1;                                          \
        log_add(pg, "[erreur] JavaScript s'est arrete", 32);    \
        set_running(NULL);                                       \
        return;                                                  \
    }
#define CALL_END(pg) do { (pg)->in_call = 0; (pg)->deadline = 0; set_running(NULL); } while (0)

/* ------------------------------------------------------ native functions */

static struct fjs_page *page_of(JSContext *ctx) { return JS_GetContextOpaque(ctx); }

static int32_t arg_i(JSContext *ctx, JSValueConst v)
{
    int32_t x = -1;
    if (JS_ToInt32(ctx, &x, v)) return -1;
    return x;
}

static int node_ok(struct fjs_page *pg, int32_t i) { return i >= 0 && (uint32_t)i < pg->dom.count; }

#define NATIVE(name) static JSValue name(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
#define PG struct fjs_page *pg = page_of(ctx); (void)this_val; (void)argc
#define ID(k) int32_t id##k = argc > (k) ? arg_i(ctx, argv[k]) : -1

NATIVE(n_type)
{
    PG; ID(0);
    if (!node_ok(pg, id0)) return JS_NewInt32(ctx, 0);
    static const int map[] = { 0, 1, 3, 8, 11 };
    return JS_NewInt32(ctx, map[pg->dom.n[id0].type]);
}

NATIVE(n_tag)
{
    PG; ID(0);
    return JS_NewString(ctx, node_ok(pg, id0) ? pg->dom.n[id0].tag : "");
}

#define LINK_FN(fname, field)                                                    \
    NATIVE(fname) { PG; ID(0); return JS_NewInt32(ctx, node_ok(pg, id0) ? pg->dom.n[id0].field : -1); }
LINK_FN(n_parent, parent)
LINK_FN(n_first, first)
LINK_FN(n_last, last)
LINK_FN(n_next, next)
LINK_FN(n_prev, prev)

NATIVE(n_get_attr)
{
    PG; ID(0);
    if (argc < 2) return JS_NULL;
    const char *nm = JS_ToCString(ctx, argv[1]);
    if (!nm) return JS_EXCEPTION;
    const char *v = node_ok(pg, id0) ? dom_get_attr(&pg->dom, id0, nm) : NULL;
    JS_FreeCString(ctx, nm);
    return v ? JS_NewString(ctx, v) : JS_NULL;
}

NATIVE(n_set_attr)
{
    PG; ID(0);
    if (argc < 3 || !node_ok(pg, id0)) return JS_UNDEFINED;
    const char *nm = JS_ToCString(ctx, argv[1]), *v = JS_ToCString(ctx, argv[2]);
    if (nm && v) {
        const char *old = dom_get_attr(&pg->dom, id0, nm);
        if (!old || strcmp(old, v)) (void)dom_set_attr(&pg->dom, id0, nm, v);
    }
    if (nm) JS_FreeCString(ctx, nm);
    if (v) JS_FreeCString(ctx, v);
    return JS_UNDEFINED;
}

NATIVE(n_remove_attr)
{
    PG; ID(0);
    if (argc < 2 || !node_ok(pg, id0)) return JS_UNDEFINED;
    const char *nm = JS_ToCString(ctx, argv[1]);
    if (nm) { dom_remove_attr(&pg->dom, id0, nm); JS_FreeCString(ctx, nm); }
    return JS_UNDEFINED;
}

NATIVE(n_attr_names)
{
    PG; ID(0);
    JSValue a = JS_NewArray(ctx);
    if (node_ok(pg, id0))
        for (uint32_t i = 0; i < pg->dom.n[id0].nattrs; i++)
            JS_SetPropertyUint32(ctx, a, i, JS_NewString(ctx, pg->dom.n[id0].attrs[i].name));
    return a;
}

NATIVE(n_text)
{
    PG; ID(0);
    if (!node_ok(pg, id0)) return JS_NewString(ctx, "");
    uint32_t len;
    char *t = dom_text_content(&pg->dom, id0, &len);
    if (!t) return JS_ThrowOutOfMemory(ctx);
    JSValue r = JS_NewStringLen(ctx, t, len);
    kfree(t);
    return r;
}

NATIVE(n_set_text)
{
    PG; ID(0);
    if (argc < 2 || !node_ok(pg, id0)) return JS_UNDEFINED;
    const char *v = JS_ToCString(ctx, argv[1]);
    if (!v) return JS_EXCEPTION;
    struct dom *d = &pg->dom;
    if (d->n[id0].type == DOM_ELEM || d->n[id0].type == DOM_FRAGMENT) {
        dom_clear_children(d, id0);
        if (v[0]) {
            int32_t t = dom_create(d, DOM_TEXT, v);
            if (t >= 0) dom_append(d, id0, t);
        }
    } else {
        dom_set_text(d, id0, v);
    }
    JS_FreeCString(ctx, v);
    return JS_UNDEFINED;
}

NATIVE(n_html)
{
    PG; ID(0);
    int outer = argc > 1 && JS_ToBool(ctx, argv[1]);
    uint32_t len = 0;
    char *t = node_ok(pg, id0) ? dom_html(&pg->dom, id0, outer, &len) : NULL;
    if (!t) return JS_NewString(ctx, "");
    JSValue r = JS_NewStringLen(ctx, t, len);
    kfree(t);
    return r;
}

static void queue_scripts(struct fjs_page *pg, int32_t root);

NATIVE(n_set_html)
{
    PG; ID(0);
    if (argc < 2 || !node_ok(pg, id0)) return JS_UNDEFINED;
    size_t l;
    const char *v = JS_ToCStringLen(ctx, &l, argv[1]);
    if (!v) return JS_EXCEPTION;
    (void)dom_set_inner_html(&pg->dom, id0, v, (uint32_t)l);
    JS_FreeCString(ctx, v);
    /* scripts put with innerHTML do not run (as in browsers) */
    for (int32_t c = pg->dom.n[id0].first; c >= 0; c = pg->dom.n[c].next) (void)c;
    {
        int32_t found[64];
        int n = dom_query(&pg->dom, id0, "script", found, 64);
        for (int k = 0; k < n && k < 64; k++) pg->dom.n[found[k]].ran = 1;
    }
    return JS_UNDEFINED;
}

NATIVE(n_create)
{
    PG;
    const char *t = argc > 0 ? JS_ToCString(ctx, argv[0]) : NULL;
    int32_t id = dom_create(&pg->dom, DOM_ELEM, t ? t : "div");
    if (t) JS_FreeCString(ctx, t);
    if (id < 0) return JS_ThrowOutOfMemory(ctx);
    return JS_NewInt32(ctx, id);
}

NATIVE(n_create_text)
{
    PG;
    const char *t = argc > 0 ? JS_ToCString(ctx, argv[0]) : NULL;
    int comment = argc > 1 && JS_ToBool(ctx, argv[1]);           /* createComment */
    int32_t id = dom_create(&pg->dom, comment ? DOM_COMMENT : DOM_TEXT, t ? t : "");
    if (t) JS_FreeCString(ctx, t);
    if (id < 0) return JS_ThrowOutOfMemory(ctx);
    return JS_NewInt32(ctx, id);
}

NATIVE(n_create_fragment)
{
    PG;
    (void)argv;
    int32_t id = dom_create(&pg->dom, DOM_FRAGMENT, NULL);
    if (id < 0) return JS_ThrowOutOfMemory(ctx);
    return JS_NewInt32(ctx, id);
}

static int connected(struct fjs_page *pg, int32_t n)
{
    for (int32_t p = n; p >= 0; p = pg->dom.n[p].parent) if (p == pg->dom.html) return 1;
    return 0;
}

static void run_pending_scripts(struct fjs_page *pg);

NATIVE(n_insert)
{
    PG; ID(0); ID(1); ID(2);
    if (!node_ok(pg, id0) || !node_ok(pg, id1)) return JS_ThrowTypeError(ctx, "noeud inconnu");
    int frag = pg->dom.n[id1].type == DOM_FRAGMENT;
    int32_t first_moved = frag ? pg->dom.n[id1].first : id1;
    if (dom_insert_before(&pg->dom, id0, id1, node_ok(pg, id2) ? id2 : -1))
        return JS_ThrowTypeError(ctx, "insertion impossible (un noeud dans lui-m\xc3\xaame ?)");
    /* scripts that come into the document run then */
    if (first_moved >= 0 && connected(pg, id0)) { queue_scripts(pg, frag ? id0 : id1); run_pending_scripts(pg); }
    return JS_UNDEFINED;
}

NATIVE(n_remove)
{
    PG; ID(0);
    if (node_ok(pg, id0)) dom_remove(&pg->dom, id0);
    return JS_UNDEFINED;
}

NATIVE(n_by_id)
{
    PG;
    const char *s = argc > 0 ? JS_ToCString(ctx, argv[0]) : NULL;
    int32_t r = s ? dom_by_id(&pg->dom, s) : -1;
    if (s) JS_FreeCString(ctx, s);
    return JS_NewInt32(ctx, r);
}

NATIVE(n_query)
{
    PG; ID(0);
    if (argc < 2 || !node_ok(pg, id0)) return JS_NewArray(ctx);
    const char *s = JS_ToCString(ctx, argv[1]);
    if (!s) return JS_EXCEPTION;
    int32_t *out = kmalloc(4096 * sizeof *out);
    if (!out) { JS_FreeCString(ctx, s); return JS_ThrowOutOfMemory(ctx); }
    int n = dom_query(&pg->dom, id0, s, out, 4096);
    JS_FreeCString(ctx, s);
    if (n < 0) { kfree(out); return JS_NULL; }
    JSValue a = JS_NewArray(ctx);
    for (int k = 0; k < n && k < 4096; k++) JS_SetPropertyUint32(ctx, a, (uint32_t)k, JS_NewInt32(ctx, out[k]));
    kfree(out);
    return a;
}

NATIVE(n_matches)
{
    PG; ID(0);
    if (argc < 2) return JS_FALSE;
    const char *s = JS_ToCString(ctx, argv[1]);
    if (!s) return JS_EXCEPTION;
    int r = dom_matches(&pg->dom, id0, s);
    JS_FreeCString(ctx, s);
    return JS_NewBool(ctx, r);
}

NATIVE(n_listen)
{
    PG; ID(0); ID(1);
    if (node_ok(pg, id0) && (pg->dom.n[id0].listen | id1) != pg->dom.n[id0].listen) {
        pg->dom.n[id0].listen |= (uint8_t)id1;
        pg->dom.dirty = 1;
    }
    return JS_UNDEFINED;
}

NATIVE(n_root)
{
    PG;
    (void)argv;
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "html", JS_NewInt32(ctx, pg->dom.html));
    JS_SetPropertyStr(ctx, o, "head", JS_NewInt32(ctx, pg->dom.head));
    JS_SetPropertyStr(ctx, o, "body", JS_NewInt32(ctx, pg->dom.body));
    return o;
}

NATIVE(n_ready)
{
    PG;
    (void)argv;
    return JS_NewString(ctx, pg->ready == 0 ? "loading" : pg->ready == 1 ? "interactive" : "complete");
}

NATIVE(n_url) { PG; (void)argv; return JS_NewString(ctx, pg->url); }
NATIVE(n_cur) { PG; (void)argv; return JS_NewInt32(ctx, pg->cur_script); }

/* fetch() and XMLHttpRequest: N.http(method, url, body, type) -> { status, text, type, url } or null.
 * Waits for the reply; the time spent waiting does not count against the script's budget. */
#define FJS_HTTP_MAX (16u << 20)
NATIVE(n_http)
{
    PG;
    if (argc < 2) return JS_NULL;
    const char *method = JS_ToCString(ctx, argv[0]);
    const char *url = JS_ToCString(ctx, argv[1]);
    size_t blen = 0;
    int has_body = argc > 2 && !JS_IsUndefined(argv[2]) && !JS_IsNull(argv[2]);
    const char *body = has_body ? JS_ToCStringLen(ctx, &blen, argv[2]) : NULL;
    const char *type = argc > 3 && JS_IsString(argv[3]) ? JS_ToCString(ctx, argv[3]) : NULL;
    JSValue ret = JS_NULL;
    if (method && url && (!strncmp(url, "http://", 7) || !strncmp(url, "https://", 8))) {
        struct http_opts o;
        memset(&o, 0, sizeof o);
        int post = strcmp(method, "GET") && strcmp(method, "HEAD");
        if (post) {
            o.method = method;
            o.body = body ? body : "";
            o.body_len = (uint32_t)blen;
            o.content_type = type ? type : "text/plain;charset=UTF-8";
        }
        struct http_response r;
        uint64_t t0 = fjs_now_ms();
        int e = http_request(url, &o, &r, FJS_HTTP_MAX, 20000, 0);
        uint64_t spent = fjs_now_ms() - t0;
        if (pg->deadline) pg->deadline += spent;                /* the network's time is not the script's */
        {
            /* for the developer tools (Réseau): \x01NET method status err size ms url, tab-separated */
            char m[1200];
            uint32_t n = (uint32_t)snprintf(m, sizeof m, "\x01NET\t%s\t%d\t%d\t%u\t%u\t%s", method, e ? 0 : r.status, e,
                                            e ? 0u : r.body_len, (uint32_t)spent, url);
            log_add(pg, m, n < sizeof m ? n : (uint32_t)sizeof m - 1);
        }
        if (!e) {
            ret = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, ret, "status", JS_NewInt32(ctx, r.status));
            JS_SetPropertyStr(ctx, ret, "text", JS_NewStringLen(ctx, r.body ? (const char *)r.body : "", r.body_len));
            JS_SetPropertyStr(ctx, ret, "type", JS_NewString(ctx, r.content_type));
            JS_SetPropertyStr(ctx, ret, "url", JS_NewString(ctx, r.final_url[0] ? r.final_url : url));
            http_response_free(&r);
        }
    }
    if (method) JS_FreeCString(ctx, method);
    if (url) JS_FreeCString(ctx, url);
    if (body) JS_FreeCString(ctx, body);
    if (type) JS_FreeCString(ctx, type);
    return ret;
}
/* document.cookie: the system's cookie jar, as seen from this page (no HttpOnly ones) */
NATIVE(n_cookie)
{
    PG; (void)argv;
    if (strncmp(pg->url, "http://", 7) && strncmp(pg->url, "https://", 8)) return JS_NULL;
    enum { CAP = 8192 };
    char *b = kmalloc(CAP);
    if (!b) return JS_NULL;
    int n = http_cookie_get(pg->url, b, CAP);
    JSValue r = n >= 0 ? JS_NewStringLen(ctx, b, (size_t)n) : JS_NULL;
    kfree(b);
    return r;
}
NATIVE(n_set_cookie)
{
    PG;
    if (argc < 1 || (strncmp(pg->url, "http://", 7) && strncmp(pg->url, "https://", 8))) return JS_FALSE;
    const char *v = JS_ToCString(ctx, argv[0]);
    if (!v) return JS_FALSE;
    int r = http_cookie_set(pg->url, v);
    JS_FreeCString(ctx, v);
    return JS_NewBool(ctx, r == 0);
}
NATIVE(n_ua) { PG; (void)argv; (void)pg; return JS_NewString(ctx, FJS_UA); }

/* Resolve an address against the page's (http(s) only; others as written). */
NATIVE(n_resolve)
{
    PG;
    const char *s = argc > 0 ? JS_ToCString(ctx, argv[0]) : NULL;
    if (!s) return JS_NewString(ctx, "");
    enum { CAP = 8192 };                        /* video addresses run past 1500 characters */
    char *out = kmalloc(CAP);
    JSValue r;
    if (out && (!strncmp(pg->url, "http://", 7) || !strncmp(pg->url, "https://", 8)) &&
        !http_resolve_location(pg->url, s, out, CAP))
        r = JS_NewString(ctx, out);
    else
        r = JS_NewString(ctx, s);
    kfree(out);
    JS_FreeCString(ctx, s);
    return r;
}

static void take_str(JSContext *ctx, JSValueConst v, char **slot)
{
    size_t l;
    const char *s = JS_ToCStringLen(ctx, &l, v);
    if (!s) return;
    if (l > 2000) l = 2000;
    char *c = kmalloc(l + 1);
    if (c) {
        memcpy(c, s, l);
        c[l] = 0;
        kfree(*slot);
        *slot = c;
    }
    JS_FreeCString(ctx, s);
}

NATIVE(n_navigate)
{
    PG;
    if (argc > 0) { take_str(ctx, argv[0], &pg->nav); pg->nav_new_window = 0; }
    return JS_UNDEFINED;
}
NATIVE(n_open) { PG; if (argc > 0) { take_str(ctx, argv[0], &pg->nav); pg->nav_new_window = 1; } return JS_UNDEFINED; }
NATIVE(n_alert) { PG; if (argc > 0) take_str(ctx, argv[0], &pg->alert); return JS_UNDEFINED; }

NATIVE(n_log)
{
    PG; ID(0);
    if (argc < 2) return JS_UNDEFINED;
    size_t l;
    const char *s = JS_ToCStringLen(ctx, &l, argv[1]);
    if (!s) return JS_EXCEPTION;
    char line[4096];
    uint32_t o = 0;
    const char *pre = id0 == 2 ? "[erreur] " : id0 == 1 ? "[attention] " : "";
    while (*pre) line[o++] = *pre++;
    for (size_t k = 0; k < l && o + 1 < sizeof line; k++) line[o++] = s[k];
    if (id0 == 2) pg->errors++;
    log_add(pg, line, o);
    if (id0 == 2) add_snippet(pg, s);
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}

NATIVE(n_set_timer)
{
    PG; ID(0); ID(1);
    for (int i = 0; i < pg->ntimers; i++)
        if (pg->timers[i].id == id0) {
            pg->timers[i].due = fjs_now_ms() + (uint32_t)(id1 < 0 ? 0 : id1);
            return JS_UNDEFINED;
        }
    if (pg->ntimers >= FJS_TIMERS) return JS_ThrowRangeError(ctx, "trop de minuteries");
    pg->timers[pg->ntimers].id = id0;
    pg->timers[pg->ntimers].due = fjs_now_ms() + (uint32_t)(id1 < 0 ? 0 : id1);
    pg->ntimers++;
    return JS_UNDEFINED;
}

NATIVE(n_clear_timer)
{
    PG; ID(0);
    for (int i = 0; i < pg->ntimers; i++)
        if (pg->timers[i].id == id0) { pg->timers[i] = pg->timers[--pg->ntimers]; break; }
    return JS_UNDEFINED;
}

/* document.write: HTML put after the running <script> (or at the end of <body>) */
NATIVE(n_write)
{
    PG;
    if (argc < 1) return JS_UNDEFINED;
    size_t l;
    const char *s = JS_ToCStringLen(ctx, &l, argv[0]);
    if (!s) return JS_EXCEPTION;
    struct dom *d = &pg->dom;
    int32_t holder = dom_create(d, DOM_ELEM, "div");
    if (holder >= 0 && !dom_set_inner_html(d, holder, s, (uint32_t)l)) {
        int32_t frag = dom_create(d, DOM_FRAGMENT, NULL);
        if (frag >= 0) {
            while (d->n[holder].first >= 0) dom_append(d, frag, d->n[holder].first);
            int32_t at = pg->cur_script;
            if (at >= 0 && d->n[at].parent >= 0) dom_insert_before(d, d->n[at].parent, frag, d->n[at].next);
            else dom_append(d, d->body, frag);
        }
    }
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}

static const JSCFunctionListEntry s_native[] = {
    JS_CFUNC_DEF("type", 1, n_type), JS_CFUNC_DEF("tag", 1, n_tag),
    JS_CFUNC_DEF("parent", 1, n_parent), JS_CFUNC_DEF("first", 1, n_first), JS_CFUNC_DEF("last", 1, n_last),
    JS_CFUNC_DEF("next", 1, n_next), JS_CFUNC_DEF("prev", 1, n_prev),
    JS_CFUNC_DEF("getAttr", 2, n_get_attr), JS_CFUNC_DEF("setAttr", 3, n_set_attr),
    JS_CFUNC_DEF("removeAttr", 2, n_remove_attr), JS_CFUNC_DEF("attrNames", 1, n_attr_names),
    JS_CFUNC_DEF("text", 1, n_text), JS_CFUNC_DEF("setText", 2, n_set_text),
    JS_CFUNC_DEF("html", 2, n_html), JS_CFUNC_DEF("setHtml", 2, n_set_html),
    JS_CFUNC_DEF("create", 1, n_create), JS_CFUNC_DEF("createText", 1, n_create_text),
    JS_CFUNC_DEF("createFragment", 0, n_create_fragment),
    JS_CFUNC_DEF("insert", 3, n_insert), JS_CFUNC_DEF("remove", 1, n_remove),
    JS_CFUNC_DEF("byId", 1, n_by_id), JS_CFUNC_DEF("query", 3, n_query), JS_CFUNC_DEF("matches", 2, n_matches),
    JS_CFUNC_DEF("listen", 2, n_listen), JS_CFUNC_DEF("root", 0, n_root), JS_CFUNC_DEF("ready", 0, n_ready),
    JS_CFUNC_DEF("url", 0, n_url), JS_CFUNC_DEF("cur", 0, n_cur), JS_CFUNC_DEF("http", 4, n_http),
    JS_CFUNC_DEF("cookie", 0, n_cookie), JS_CFUNC_DEF("setCookie", 1, n_set_cookie),
    JS_CFUNC_DEF("ua", 0, n_ua), JS_CFUNC_DEF("resolve", 1, n_resolve),
    JS_CFUNC_DEF("navigate", 1, n_navigate), JS_CFUNC_DEF("open", 1, n_open), JS_CFUNC_DEF("alert", 1, n_alert),
    JS_CFUNC_DEF("log", 2, n_log), JS_CFUNC_DEF("setTimer", 2, n_set_timer),
    JS_CFUNC_DEF("clearTimer", 1, n_clear_timer), JS_CFUNC_DEF("write", 1, n_write),
};

/* --------------------------------------------------------------- scripts */

static int is_js_type(const char *t)
{
    if (!t || !t[0]) return 1;
    static const char *const ok[] = { "text/javascript", "application/javascript", "text/ecmascript",
                                      "application/ecmascript", "application/x-javascript", "javascript" };
    for (unsigned i = 0; i < sizeof ok / sizeof ok[0]; i++) {
        const char *a = t, *b = ok[i];
        while (*a && *b && ((*a | 32) == *b || *a == *b)) { a++; b++; }
        if (!*b && (!*a || *a == ';')) return 1;
    }
    return 0;
}

/* Scripts not yet run under root (itself included), in order. */
static int collect(struct fjs_page *pg, int32_t root, int32_t *out, int max)
{
    struct dom *d = &pg->dom;
    int n = 0;
    if (d->n[root].type == DOM_ELEM && !strcmp(d->n[root].tag, "script") && !d->n[root].ran && n < max) out[n++] = root;
    int32_t found[FJS_SCRIPTS];
    int k = dom_query(d, root, "script", found, FJS_SCRIPTS);
    for (int i = 0; i < k && i < FJS_SCRIPTS && n < max; i++) if (!d->n[found[i]].ran) out[n++] = found[i];
    return n;
}

/* 0: inline or not run, 1: an external script ran, 2: it could not be fetched */
static int exec_script(struct fjs_page *pg, int32_t s)
{
    struct dom *d = &pg->dom;
    if (d->n[s].ran) return 0;
    d->n[s].ran = 1;
    if (!is_js_type(dom_get_attr(d, s, "type"))) return 0;   /* modules, JSON, templates... */
    const char *src = dom_get_attr(d, s, "src");
    char *code = NULL;
    uint32_t len = 0;
    char name[200];
    uint32_t no = 0;
    if (src && src[0]) {
        int fe = pg->fetch ? pg->fetch(pg->user, src, &code, &len) : -ENOENT;
        if (fe || !code) {
            char m[1300];
            const char *why = fe == -EFBIG || fe == -E2BIG ? "trop grand"
                            : fe == -ETIMEDOUT ? "d\xc3\xa9lai d\xc3\xa9pass\xc3\xa9"
                            : fe == -ENOENT ? "introuvable" : fe == -EACCES ? "refus\xc3\xa9" : "\xc3\xa9" "chec";
            uint32_t o = (uint32_t)snprintf(m, sizeof m, "[erreur] script non charg\xc3\xa9 (%s, code %d) : %s",
                                            why, fe, src);
            pg->errors++;
            log_add(pg, m, o);
            return 2;
        }
        for (const char *c = src; *c && no + 1 < sizeof name; c++) name[no++] = *c;
    } else {
        uint32_t l;
        code = dom_text_content(d, s, &l);
        len = l;
        const char *nm = "<script>";
        while (*nm) name[no++] = *nm++;
    }
    name[no] = 0;
    if (!code) return 0;
    if (len > FJS_SCRIPT_MAX) {
        static const char m[] = "[attention] script trop grand (plus de 12 Mo) : tronqu\xc3\xa9";
        log_add(pg, m, sizeof m - 1);
        len = FJS_SCRIPT_MAX;
    }
    pg->cur_script = s;
    /* JS_Eval wants a NUL at code[len] */
    if (code[len] != 0) code[len] = 0;
    int kept = 0;
    if (src && src[0] && pg->nsrcs < FJS_SRCS && pg->srcs_bytes + len <= FJS_SRCS_MAX) {
        struct fjs_src *k = &pg->srcs[pg->nsrcs++];             /* kept first: an error now can quote it */
        memcpy(k->name, name, no + 1);
        k->code = code;
        k->len = len;
        pg->srcs_bytes += len;
        kept = 1;
    }
    JSValue r = JS_Eval(pg->ctx, code, len, name, JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) report_exception(pg);
    JS_FreeValue(pg->ctx, r);
    if (!kept) kfree(code);
    pg->cur_script = -1;
    run_jobs(pg);
    return src && src[0] ? 1 : 0;
}

/* <script src>: its load or error event (a loader waits for it) */
static void call_fjs(struct fjs_page *pg, const char *fn, int argc, JSValue *argv, JSValue *ret);
static void script_done(struct fjs_page *pg, int32_t s, int r)
{
    if (r < 1) return;
    JSValue a[2] = { JS_NewInt32(pg->ctx, s), JS_NewBool(pg->ctx, r == 1) };
    call_fjs(pg, "scriptEvent", 2, a, NULL);
}

/* the external scripts that scripts put in, in order, each with the whole budget */
static void run_async_scripts(struct fjs_page *pg, uint32_t budget_ms)
{
    for (int guard = 0; guard < 4 * FJS_SCRIPTS && pg->nasync > 0; guard++) {
        int32_t sc = pg->async[0];
        memmove(pg->async, pg->async + 1, (size_t)(--pg->nasync) * sizeof pg->async[0]);
        pg->deadline = fjs_now_ms() + budget_ms;
        pg->stopped = 0;
        int r = exec_script(pg, sc);
        run_pending_scripts(pg);
        script_done(pg, sc, r);
    }
}

static void queue_scripts(struct fjs_page *pg, int32_t root)
{
    int32_t q[FJS_SCRIPTS];
    int n = collect(pg, root, q, FJS_SCRIPTS);
    for (int i = 0; i < n; i++) {
        const char *src = dom_get_attr(&pg->dom, q[i], "src");
        int queued = 0;
        if (src && src[0]) {                              /* as in browsers: not before this script ends */
            for (int k = 0; k < pg->nasync; k++) if (pg->async[k] == q[i]) queued = 1;
            if (!queued && pg->nasync < FJS_SCRIPTS) pg->async[pg->nasync++] = q[i];
        } else if (pg->npending < FJS_SCRIPTS) {
            pg->pending[pg->npending++] = q[i];
        }
    }
}

static void run_pending_scripts(struct fjs_page *pg)
{
    if (pg->pending_depth > 4) return;
    pg->pending_depth++;
    while (pg->npending > 0) {
        int32_t sc = pg->pending[0];
        memmove(pg->pending, pg->pending + 1, (size_t)(--pg->npending) * sizeof pg->pending[0]);
        (void)exec_script(pg, sc);
    }
    pg->pending_depth--;
}

/* ------------------------------------------------------------------ pages */

struct fjs_page *fjs_page_new(const char *url, const char *html, uint32_t len, fjs_fetch_fn fetch, void *user)
{
    struct fjs_page *pg = kmalloc_zeroed(sizeof *pg);
    if (!pg) return NULL;
    uint32_t ul = (uint32_t)strlen(url);
    if (ul >= sizeof pg->url) ul = sizeof pg->url - 1;
    memcpy(pg->url, url, ul);
    pg->url[ul] = 0;
    pg->fetch = fetch;
    pg->user = user;
    pg->cur_script = -1;
    if (dom_parse(&pg->dom, html, len)) { kfree(pg); return NULL; }
    set_running(pg);
    pg->in_call = 1;
    if (lc_setjmp(pg->abort_jb)) {
        pg->in_call = 0;
        set_running(NULL);
        dom_free(&pg->dom);
        kfree(pg);
        return NULL;
    }
    pg->rt = JS_NewRuntime();
    if (!pg->rt) goto fail;
    JS_SetMemoryLimit(pg->rt, FJS_MEM_MAX);
    JS_SetMaxStackSize(pg->rt, FJS_STACK - (128u << 10));
    JS_SetInterruptHandler(pg->rt, interrupt, pg);
    JS_SetHostPromiseRejectionTracker(pg->rt, on_rejection, pg);
    pg->ctx = JS_NewContext(pg->rt);
    if (!pg->ctx) goto fail;
    JS_SetContextOpaque(pg->ctx, pg);
    {
        JSValue g = JS_GetGlobalObject(pg->ctx);
        JSValue n = JS_NewObject(pg->ctx);
        JS_SetPropertyFunctionList(pg->ctx, n, s_native, (int)(sizeof s_native / sizeof s_native[0]));
        JS_SetPropertyStr(pg->ctx, g, "__n", n);
        JS_FreeValue(pg->ctx, g);
    }
    pg->deadline = fjs_now_ms() + 2000;
    JSValue r = JS_Eval(pg->ctx, fjs_prelude, sizeof fjs_prelude - 1, "prelude.js", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) {
        report_exception(pg);
        klog(LOG_ERROR, "js", "prelude: %s", pg->log);
    }
    JS_FreeValue(pg->ctx, r);
    pg->deadline = 0;
    pg->in_call = 0;
    set_running(NULL);
    return pg;
fail:
    pg->in_call = 0;
    set_running(NULL);
    if (pg->ctx) JS_FreeContext(pg->ctx);
    if (pg->rt) JS_FreeRuntime(pg->rt);
    dom_free(&pg->dom);
    kfree(pg);
    return NULL;
}

void fjs_page_free(struct fjs_page *pg)
{
    if (!pg) return;
    if (!pg->dead) {
        set_running(pg);
        pg->in_call = 1;
        if (!lc_setjmp(pg->abort_jb)) {
            JS_FreeContext(pg->ctx);
            JS_FreeRuntime(pg->rt);
        }
        pg->in_call = 0;
        set_running(NULL);
    }
    /* a dead runtime's memory is lost (QuickJS cannot be freed half-way) */
    dom_free(&pg->dom);
    for (int i = 0; i < pg->nsrcs; i++) kfree(pg->srcs[i].code);
    kfree(pg->nav);
    kfree(pg->alert);
    kfree(pg);
}

static void call_fjs(struct fjs_page *pg, const char *fn, int argc, JSValue *argv, JSValue *ret)
{
    JSContext *ctx = pg->ctx;
    JSValue g = JS_GetGlobalObject(ctx);
    JSValue h = JS_GetPropertyStr(ctx, g, "__fjs");
    JSValue f = JS_GetPropertyStr(ctx, h, fn);
    JSValue r = JS_Call(ctx, f, h, argc, argv);
    if (JS_IsException(r)) { report_exception(pg); r = JS_UNDEFINED; }
    if (ret) *ret = r; else JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, f);
    JS_FreeValue(ctx, h);
    JS_FreeValue(ctx, g);
    run_jobs(pg);
}

void fjs_page_start(struct fjs_page *pg, uint32_t budget_ms)
{
    CALL_BEGIN(pg, budget_ms);
    /* Each script has the whole budget: one that loops forever is stopped,
     * and the next ones still run (as in other browsers), up to 3 stopped. */
    int32_t list[FJS_SCRIPTS];
    int stops = 0;
    for (int round = 0; round < 8 && stops < 3; round++) {    /* scripts may add scripts */
        int n = collect(pg, pg->dom.html, list, FJS_SCRIPTS);
        if (!n) break;
        for (int i = 0; i < n && stops < 3; i++) {
            pg->deadline = fjs_now_ms() + budget_ms;
            pg->stopped = 0;
            int r = exec_script(pg, list[i]);
            run_pending_scripts(pg);
            if (pg->stopped) stops++;
            script_done(pg, list[i], r);
        }
    }
    pg->deadline = fjs_now_ms() + budget_ms;
    pg->stopped = 0;
    pg->ready = 1;
    JSValue a = JS_NewInt32(pg->ctx, 1);
    call_fjs(pg, "ready", 1, &a, NULL);
    pg->ready = 2;
    a = JS_NewInt32(pg->ctx, 2);
    call_fjs(pg, "ready", 1, &a, NULL);
    CALL_END(pg);
}

int fjs_page_event(struct fjs_page *pg, int type, int32_t node, uint32_t budget_ms)
{
    int prevented = 0;
    if (pg->dead) return 0;
    set_running(pg);
    pg->deadline = fjs_now_ms() + budget_ms;
    pg->stopped = 0;
    pg->in_call = 1;
    if (lc_setjmp(pg->abort_jb)) {
        pg->in_call = 0;
        pg->dead = 1;
        set_running(NULL);
        return 0;
    }
    static const char *const names[] = { "", "click", "input", "change", "submit" };
    JSValue argv[2] = { JS_NewString(pg->ctx, names[type >= 1 && type <= 4 ? type : 1]), JS_NewInt32(pg->ctx, node) };
    JSValue r = JS_UNDEFINED;
    call_fjs(pg, "event", 2, argv, &r);
    prevented = JS_ToBool(pg->ctx, r) > 0;
    JS_FreeValue(pg->ctx, r);
    JS_FreeValue(pg->ctx, argv[0]);
    CALL_END(pg);
    return prevented;
}

void fjs_page_field(struct fjs_page *pg, int32_t node, const char *value, int checked, int sel)
{
    struct dom *d = &pg->dom;
    if (node < 0 || (uint32_t)node >= d->count || d->n[node].type != DOM_ELEM) return;
    int was = d->dirty;
    const char *tag = d->n[node].tag;
    if (!strcmp(tag, "textarea")) {
        dom_clear_children(d, node);
        int32_t t = dom_create(d, DOM_TEXT, value);
        if (t >= 0) dom_append(d, node, t);
    } else if (!strcmp(tag, "select")) {
        int32_t opts[256];
        int n = dom_query(d, node, "option", opts, 256);
        for (int k = 0; k < n && k < 256; k++) {
            if (k == sel) dom_set_attr(d, opts[k], "selected", "");
            else dom_remove_attr(d, opts[k], "selected");
        }
    } else {
        if (value) dom_set_attr(d, node, "value", value);
        if (checked >= 0) {
            if (checked) dom_set_attr(d, node, "checked", "");
            else dom_remove_attr(d, node, "checked");
        }
    }
    d->dirty = was;                       /* the screen already shows it */
}

void fjs_page_timers(struct fjs_page *pg, uint64_t now, uint64_t *next, uint32_t budget_ms)
{
    *next = 0;
    if (pg->dead) return;
    CALL_BEGIN(pg, budget_ms);
    run_async_scripts(pg, budget_ms < 5000 ? 5000 : budget_ms);   /* a big script may need it */
    pg->deadline = fjs_now_ms() + budget_ms;
    pg->stopped = 0;
    for (int round = 0; round < 64; round++) {
        int best = -1;
        for (int i = 0; i < pg->ntimers; i++)
            if (pg->timers[i].due <= now && (best < 0 || pg->timers[i].due < pg->timers[best].due)) best = i;
        if (best < 0 || fjs_now_ms() > pg->deadline) break;
        int id = pg->timers[best].id;
        pg->timers[best] = pg->timers[--pg->ntimers];     /* an interval sets itself again */
        JSValue a = JS_NewInt32(pg->ctx, id);
        call_fjs(pg, "timer", 1, &a, NULL);
    }
    CALL_END(pg);
    for (int i = 0; i < pg->ntimers; i++)
        if (!*next || pg->timers[i].due < *next) *next = pg->timers[i].due ? pg->timers[i].due : 1;
    if (pg->nasync) *next = 1;                       /* scripts left to run: come back at once */
}

char *fjs_page_render(struct fjs_page *pg, uint32_t *len)
{
    if (!pg->dom.dirty) return NULL;
    return dom_serialize(&pg->dom, len);
}

struct dom *fjs_page_dom(struct fjs_page *pg) { return &pg->dom; }

char *fjs_page_take_nav(struct fjs_page *pg, int *new_window)
{
    char *s = pg->nav;
    pg->nav = NULL;
    if (new_window) *new_window = pg->nav_new_window;
    return s;
}

char *fjs_page_take_alert(struct fjs_page *pg) { char *s = pg->alert; pg->alert = NULL; return s; }

char *fjs_page_take_log(struct fjs_page *pg)
{
    if (!pg->nlog) return NULL;
    char *s = kmalloc(pg->nlog + 1);
    if (!s) return NULL;
    memcpy(s, pg->log, pg->nlog + 1);
    pg->nlog = 0;
    pg->log[0] = 0;
    return s;
}

uint32_t fjs_page_errors(const struct fjs_page *pg) { return pg->errors; }

/* The console's line (F12): run code in the page, its result into the log ("\x02" first). */
void fjs_page_eval(struct fjs_page *pg, const char *code, uint32_t budget_ms)
{
    if (!code) return;
    CALL_BEGIN(pg, budget_ms);
    uint32_t len = (uint32_t)strlen(code);
    JSValue r = JS_Eval(pg->ctx, code, len, "<console>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) {
        pg->errors--;                         /* typed by the user: not the page's error */
        report_exception(pg);
    } else {
        JSValue g = JS_GetGlobalObject(pg->ctx);
        JSValue h = JS_GetPropertyStr(pg->ctx, g, "__fjs");
        JSValue f = JS_GetPropertyStr(pg->ctx, h, "show");
        JSValue t = JS_Call(pg->ctx, f, h, 1, &r);
        const char *s = JS_IsException(t) ? NULL : JS_ToCString(pg->ctx, t);
        if (JS_IsException(t)) { JSValue x = JS_GetException(pg->ctx); JS_FreeValue(pg->ctx, x); }
        char line[8192];
        uint32_t o = 0;
        line[o++] = '\x02';
        const char *src = s ? s : "(r\xc3\xa9sultat illisible)";
        for (const char *c = src; *c && o + 1 < sizeof line; c++) line[o++] = *c;
        log_add(pg, line, o);
        if (s) JS_FreeCString(pg->ctx, s);
        JS_FreeValue(pg->ctx, t);
        JS_FreeValue(pg->ctx, f);
        JS_FreeValue(pg->ctx, h);
        JS_FreeValue(pg->ctx, g);
    }
    JS_FreeValue(pg->ctx, r);
    run_jobs(pg);
    CALL_END(pg);
}

char *fjs_page_tree(struct fjs_page *pg, uint32_t *len) { return dom_outline(&pg->dom, len); }
