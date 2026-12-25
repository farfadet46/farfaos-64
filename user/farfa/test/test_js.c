/* FarfaOS browser: the document tree (desktop/dom.h) and JavaScript
 * (desktop/js.h, QuickJS). The DOM tests run here; a page with scripts runs
 * on its own thread, with a stack as large as the browser gives it. */
#include "kernel/test/test.h"
#include "desktop/dom.h"
#include "desktop/js.h"
#include "kernel/sched/task.h"
#include "kernel/mm/heap.h"
#include "libc/string.h"

static int has(const char *hay, const char *needle) { return hay && strstr(hay, needle) != NULL; }

static void test_dom_tree(void)
{
    struct dom d;
    static const char page[] =
        "<title>T</title><p id=a class=\"x y\">Un <b>deux</b></p><ul><li>1<li>2</ul>"
        "<script>var s='<p>';</script><!-- c --><div onclick=\"f()\"><span class=y>z</span></div>";
    TEST_ASSERT_EQ(dom_parse(&d, page, (uint32_t)strlen(page)), 0, "parses");
    TEST_ASSERT(d.html >= 0 && d.head >= 0 && d.body >= 0, "html, head and body are made");
    int32_t a = dom_by_id(&d, "a");
    TEST_ASSERT(a >= 0 && !strcmp(d.n[a].tag, "p") && d.n[a].parent == d.body, "an element by its id, in body");
    uint32_t len;
    char *t = dom_text_content(&d, a, &len);
    TEST_ASSERT(t && !strcmp(t, "Un deux"), "its text");
    kfree(t);
    int32_t out[8];
    TEST_ASSERT_EQ(dom_query(&d, d.html, "li", out, 8), 2, "implied </li>: two items");
    TEST_ASSERT_EQ(dom_query(&d, d.html, ".y", out, 8), 2, "by class");
    TEST_ASSERT_EQ(dom_query(&d, d.html, "div > span.y", out, 8), 1, "child combinator");
    TEST_ASSERT_EQ(dom_query(&d, d.html, "p b, ul", out, 8), 2, "descendant, list");
    TEST_ASSERT(dom_matches(&d, a, "p#a.x") == 1 && dom_matches(&d, a, "p.z") == 0, "matches");
    TEST_ASSERT_EQ(dom_query(&d, d.html, "li:first-child", out, 8), 1, "pseudo-class :first-child");
    TEST_ASSERT(dom_query(&d, d.html, "li:frobnicate", out, 8) < 0, "unknown pseudo-class refused");
    int32_t s = dom_query(&d, d.html, "script", out, 8) == 1 ? out[0] : -1;
    t = s >= 0 ? dom_text_content(&d, s, &len) : NULL;
    TEST_ASSERT(t && !strcmp(t, "var s='<p>';"), "a script is raw text");
    kfree(t);

    int32_t e = dom_create(&d, DOM_ELEM, "em");
    int32_t x = dom_create(&d, DOM_TEXT, "nouveau & <ok>");
    TEST_ASSERT(e >= 0 && x >= 0 && dom_append(&d, e, x) == 0 && dom_append(&d, a, e) == 0, "create, append");
    TEST_ASSERT_EQ(dom_set_attr(&d, a, "title", "q\"r"), 0, "set an attribute");
    char *h = dom_html(&d, a, 1, &len);
    TEST_ASSERT(has(h, "<em>nouveau &amp; &lt;ok&gt;</em>") && has(h, "title=\"q&quot;r\""),
                "outer HTML escapes text and attributes");
    kfree(h);
    TEST_ASSERT_EQ(dom_set_inner_html(&d, a, "<i>i</i>v", 9), 0, "innerHTML");
    t = dom_text_content(&d, a, &len);
    TEST_ASSERT(t && !strcmp(t, "iv"), "replaces the children");
    kfree(t);
    dom_remove(&d, a);
    TEST_ASSERT(dom_by_id(&d, "a") < 0, "a removed node is not found");

    char *ser = dom_serialize(&d, &len);
    TEST_ASSERT(ser && has(ser, "<!--"), "comments are kept when serialized (scripts read them)");
    TEST_ASSERT(has(ser, "data-fjs=\""), "a node with a listener is marked for the layout");
    kfree(ser);
    dom_free(&d);
}

struct js_run {
    const char *page;
    int clicked_prevented;
    char text[160], log[160];
    uint32_t errors;
    volatile int done;
};

static int no_fetch(void *u, const char *src, char **body, uint32_t *len)
{
    (void)u; (void)src; *body = NULL; *len = 0;
    return -2;
}

static void copy_text(struct fjs_page *pg, const char *id, char *out, uint32_t cap)
{
    struct dom *d = fjs_page_dom(pg);
    int32_t n = dom_by_id(d, id);
    uint32_t len = 0;
    char *t = n >= 0 ? dom_text_content(d, n, &len) : NULL;
    strncpy(out, t ? t : "?", cap - 1);
    out[cap - 1] = 0;
    kfree(t);
}

static void js_worker(void *arg)
{
    struct js_run *r = arg;
    struct fjs_page *pg = fjs_page_new("file:C:\\essai.html", r->page, (uint32_t)strlen(r->page), no_fetch, NULL);
    if (pg) {
        fjs_page_start(pg, 3000);
        int32_t b = dom_by_id(fjs_page_dom(pg), "b");
        r->clicked_prevented = b >= 0 ? fjs_page_event(pg, FJS_EV_CLICK, b, 3000) : -9;
        uint64_t next = 0;
        fjs_page_timers(pg, fjs_now_ms() + 1000, &next, 3000);
        copy_text(pg, "out", r->text, sizeof r->text);
        char *lg = fjs_page_take_log(pg);
        strncpy(r->log, lg ? lg : "", sizeof r->log - 1);
        kfree(lg);
        r->errors = fjs_page_errors(pg);
        fjs_page_free(pg);
    }
    r->done = 1;
}

static int run_page(struct js_run *r)
{
    r->done = 0;
    if (kthread_create_detached(js_worker, r, 1280u << 10) < 0) return -1;
    uint64_t t0 = fjs_now_ms();
    while (!r->done && fjs_now_ms() - t0 < 20000) yield();
    return r->done ? 0 : -1;
}

static void test_js_page(void)
{
    struct js_run *r = kmalloc_zeroed(sizeof *r);
    TEST_ASSERT(r != NULL, "memory");
    if (!r) return;
    r->page =
        "<p id=out>vide</p><button id=b>B</button>"
        "<script>"
        "class C { #n = 40; plus(k) { return this.#n + k; } }\n"
        "const out = document.getElementById('out');\n"
        "out.textContent = [new C().plus(2), JSON.stringify({a:[1,2]}), /(\\d+)-(\\d+)/.exec('7-9')[2],"
        " (0.1 + 0.2).toFixed(2), Math.round(Math.sqrt(2) * 1000), [3,1,2].sort().join('')].join(' ');\n"
        "console.log('pr\\u00eat', typeof window, document.title);\n"
        "document.querySelector('#b').addEventListener('click', e => {\n"
        "  e.preventDefault(); out.append(' clic');\n"
        "  setTimeout(() => { const s = document.createElement('span'); s.textContent = ' minuterie';"
        " out.appendChild(s); }, 10);\n"
        "});\n"
        "Promise.resolve().then(() => out.append(' promesse'));\n"
        "</script><title>Essai</title>";
    TEST_ASSERT_EQ(run_page(r), 0, "the page thread ends");
    TEST_ASSERT(!strcmp(r->text, "42 {\"a\":[1,2]} 9 0.30 1414 123 promesse clic minuterie"),
                "script, promise, click listener and timer change the document");
    TEST_ASSERT_EQ(r->clicked_prevented, 1, "preventDefault is reported");
    TEST_ASSERT(has(r->log, "pr\xc3\xaat object"), "console.log");
    TEST_ASSERT_EQ(r->errors, 0, "no error");

    r->page = "<p id=out>avant</p><script>while (true) {}</script>"
              "<script>document.getElementById('out').textContent = 'apr\\u00e8s';</script>"
              "<script>null.x = 1;</script><button id=b>B</button>";
    TEST_ASSERT_EQ(run_page(r), 0, "a page with an endless loop still ends");
    TEST_ASSERT(!strcmp(r->text, "apr\xc3\xa8s"), "the stopped script does not stop the next one");
    TEST_ASSERT(r->errors >= 2, "the stopped script and the error are counted");
    kfree(r);
}

void test_register_js(void)
{
    test_suite_register_cat("DOM tree", test_dom_tree, TEST_CAT_DESKTOP);
    test_suite_register_cat("JavaScript page", test_js_page, TEST_CAT_DESKTOP);
}
