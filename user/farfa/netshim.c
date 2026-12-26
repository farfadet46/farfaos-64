/* ============================================================================
 * netshim.c -- libfarfa: the kernel's web client (http.c, TLS) for the
 * Navigateur, through FOP_HTTP_*. The request runs in the calling thread;
 * when the caller watches the progress (or may cancel), a small thread keeps
 * its variables up to date meanwhile, as the kernel did directly before.
 * ============================================================================ */

#include "kernel/types.h"
#include "kernel/net/http.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/task.h"
#include "desktop/farfa_abi.h"
#include "libc/string.h"
#include "include/farfa_sys.h"
#include "include/farfa.h"

struct pump {
    long id;
    const struct http_opts *o;
    volatile int done;
    volatile int gone;
};

static void pump_main(void *arg)
{
    struct pump *p = arg;
    while (!p->done) {
        uint32_t got = 0;
        int64_t tot = -1;
        if (FCALL3(FOP_HTTP_PROGRESS, p->id, &got, &tot) >= 0) {
            if (p->o->progress) *p->o->progress = got;
            if (p->o->total) *p->o->total = tot;
        }
        if (p->o->cancel && *p->o->cancel) (void)FCALL1(FOP_HTTP_CANCEL, p->id);
        fs_sleep_ms(100);
    }
    p->gone = 1;
}

int http_request(const char *url, const struct http_opts *o, struct http_response *out, uint32_t max_body,
                 uint32_t timeout_ms, uint32_t flags)
{
    struct farfa_http q;
    struct farfa_http_meta *m;
    struct pump pump;
    int watched = o && (o->progress || o->total || o->cancel);
    long id, r;

    memset(out, 0, sizeof *out);
    id = FCALL0(FOP_HTTP_BEGIN);
    if (id < 0) return -12;                       /* -ENOMEM: no free request */
    memset(&q, 0, sizeof q);
    q.url = url;
    q.method = o ? o->method : NULL;
    q.body = o ? o->body : NULL;
    q.body_len = o ? o->body_len : 0;
    q.content_type = o ? o->content_type : NULL;
    q.max_body = max_body;
    q.timeout_ms = timeout_ms;
    q.flags = flags;
    q.range_from = o ? o->range_from : 0;
    q.range_to = o ? o->range_to : 0;
    memset(&pump, 0, sizeof pump);
    pump.id = id;
    pump.o = o;
    if (watched && farfa_thread(pump_main, &pump, 0) != 0) { watched = 0; pump.gone = 1; }
    r = FCALL2(FOP_HTTP_RUN, id, &q);
    pump.done = 1;
    while (watched && !pump.gone) fs_sleep_ms(5);
    m = kmalloc_zeroed(sizeof *m);
    {
        long len = FCALL4(FOP_HTTP_TAKE, id, NULL, 0, NULL);
        uint32_t cap = len > 0 ? (uint32_t)len : 0;
        uint8_t *body = m ? kmalloc(cap + 1) : NULL;
        if (!body) {
            struct farfa_http_meta junk;
            (void)FCALL4(FOP_HTTP_TAKE, id, &junk, 0, &junk);      /* end it */
            kfree(m);
            return -12;
        }
        if (FCALL4(FOP_HTTP_TAKE, id, body, cap, m) != 0) { kfree(body); kfree(m); return r ? (int)r : -5; }
        if (m->body_len > cap) m->body_len = cap;
        body[m->body_len] = 0;
        out->status = m->status;
        out->body = body;
        out->body_len = m->body_len;
        out->tls = m->tls;
        out->cert = m->cert;
        strlcpy(out->content_type, m->content_type, sizeof out->content_type);
        strlcpy(out->final_url, m->final_url, sizeof out->final_url);
    }
    kfree(m);
    return (int)r;
}

int http_get_ex(const char *url, struct http_response *out, uint32_t max_body, uint32_t timeout_ms,
                uint32_t flags)
{
    return http_request(url, NULL, out, max_body, timeout_ms, flags);
}

int http_get(const char *url, struct http_response *out, uint32_t max_body, uint32_t timeout_ms)
{
    return http_request(url, NULL, out, max_body, timeout_ms, 0);
}

void http_response_free(struct http_response *r)
{
    if (!r) return;
    kfree(r->body);
    r->body = NULL;
    r->body_len = 0;
}

int http_cookie_get(const char *page_url, char *out, uint32_t cap)
{
    if (!cap) return -1;
    out[0] = 0;
    return (int)FCALL3(FOP_COOKIE_GET, page_url, out, cap);
}

int http_cookie_set(const char *page_url, const char *line)
{
    return (int)FCALL2(FOP_COOKIE_SET, page_url, line);
}

int http_resolve_location(const char *base, const char *loc, char *out, uint32_t cap)
{
    if (!cap) return -22;
    out[0] = 0;
    return (int)FCALL4(FOP_HTTP_RESOLVE, base, loc, out, cap);
}

/* The thread's identity: its TEB (NT_TIB.Self at gs:0x30). */
struct thread *thread_current(void)
{
    uint64_t teb;
    __asm__ volatile("movq %%gs:0x30, %0" : "=r"(teb));
    return (struct thread *)(uintptr_t)teb;
}
