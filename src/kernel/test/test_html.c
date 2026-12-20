/* FarfaOS browser HTML engine: parsing (title, entities, skipped elements,
 * links, lists) and layout (wrapping) with a fixed-width measure. */
#include "kernel/test/test.h"
#include "desktop/html.h"
#include "libc/string.h"
#include "kernel/mm/heap.h"

static int fixed_measure(const char *s, uint32_t len, int size, int flags)
{
    (void)s; (void)size; (void)flags;
    return (int)len * 10;                       /* 10 px per byte */
}

/* All the text of the document, runs concatenated (spaces kept). */
static void doc_text(const struct html_doc *d, char *out, uint32_t cap)
{
    uint32_t o = 0;
    for (uint32_t i = 0; i < d->nruns; i++) {
        const struct html_run *r = &d->runs[i];
        if (r->type != HR_TEXT && r->type != HR_MARK) continue;
        for (uint32_t k = 0; k < r->len && o + 1 < cap; k++) out[o++] = d->pool[r->off + k];
        if (o + 1 < cap) out[o++] = '|';
    }
    out[o] = 0;
}

static void test_html_parse(void)
{
    struct html_doc d;
    static const char page[] =
        "<html><head><title> Mon  &amp; titre </title><style>p{x:1}</style></head>"
        "<body><script>var a='<b>';</script><h1>T&eacute;l&eacute;</h1>"
        "<p>Un <a href=\"/x?a=1&amp;b=2\">lien</a> &laquo;ici&raquo;&#33;</p>"
        "<!-- <p>cach\xc3\xa9</p> --><ul><li>a</li><li>b</li></ul></body></html>";
    char t[256];
    TEST_ASSERT_EQ(html_parse(&d, page, (uint32_t)strlen(page), 0), 0, "parses");
    TEST_ASSERT(!strcmp(d.title, "Mon & titre"), "title collapsed and decoded");
    doc_text(&d, t, sizeof t);
    TEST_ASSERT(strstr(t, "T\xc3\xa9l\xc3\xa9") != NULL, "entities decoded to UTF-8");
    TEST_ASSERT(strstr(t, "var a") == NULL && strstr(t, "x:1") == NULL, "script and style skipped");
    TEST_ASSERT(strstr(t, "cach") == NULL, "comment skipped");
    TEST_ASSERT(strstr(t, "\xc2\xab" "ici" "\xc2\xbb!") != NULL, "named and numeric entities");
    TEST_ASSERT(d.nlinks == 1 && !strcmp(d.links[0], "/x?a=1&b=2"), "link href decoded");
    int bullets = 0, linked = 0;
    for (uint32_t i = 0; i < d.nruns; i++) {
        if (d.runs[i].type == HR_MARK) bullets++;
        if (d.runs[i].type == HR_TEXT && d.runs[i].link == 0) linked++;
    }
    TEST_ASSERT_EQ(bullets, 2, "two list bullets");
    TEST_ASSERT_EQ(linked, 1, "the link text carries the link");
    html_free(&d);
}

static void test_html_layout(void)
{
    struct html_doc d;
    static const char page[] = "<p>aaaa bbbb cccc dddd eeee</p><pre>x  y\nz</pre>";
    TEST_ASSERT_EQ(html_parse(&d, page, (uint32_t)strlen(page), 0), 0, "parses");
    /* width 200 - margins 16+16 = 168 px: "aaaa bbbb" is 90, + " cccc" 140, + " dddd" 190 > 168 */
    TEST_ASSERT_EQ(html_layout(&d, 200, fixed_measure), 0, "lays out");
    int lines = 0;
    int32_t last_y = -1;
    for (uint32_t i = 0; i < d.nfrags; i++) {
        if (d.frags[i].y != last_y) { lines++; last_y = d.frags[i].y; }
        TEST_ASSERT(d.frags[i].x + d.frags[i].w <= 200, "no fragment past the right edge");
    }
    TEST_ASSERT_EQ(lines, 4, "two wrapped lines plus two preformatted lines");
    int pre_spaces = 0;
    for (uint32_t i = 0; i < d.nfrags; i++)
        if (d.frags[i].len == 4 && !memcmp(d.pool + d.frags[i].off, "x  y", 4)) pre_spaces = 1;
    TEST_ASSERT(pre_spaces, "spaces kept in <pre>");
    TEST_ASSERT(d.height > 0, "height computed");
    html_free(&d);
}

static void test_html_hostile(void)
{
    struct html_doc d;
    static const char junk[] = "<<<a href=\"x<p></b></i><td>&#xFFFFFFFF;&#0;&bogus;<img alt='";
    TEST_ASSERT_EQ(html_parse(&d, junk, (uint32_t)strlen(junk), 0), 0, "broken markup does not fail");
    TEST_ASSERT_EQ(html_layout(&d, 300, fixed_measure), 0, "and lays out");
    html_free(&d);
    char *l = html_latin1_to_utf8("caf\xe9 \x80", 6, NULL);
    TEST_ASSERT(l && !strcmp(l, "caf\xc3\xa9 \xe2\x82\xac"), "Latin-1 and cp1252 to UTF-8");
    kfree(l);
    TEST_ASSERT(html_is_latin1("text/html; charset=ISO-8859-1", "", 0), "charset from Content-Type");
    TEST_ASSERT(html_is_latin1(NULL, "<meta charset=\"windows-1252\">", 30), "charset from meta");
    TEST_ASSERT(!html_is_latin1("text/html; charset=utf-8", "", 0), "UTF-8 is not Latin-1");
}


static void img_size_200x100(void *user, int16_t img, int32_t *w, int32_t *h)
{
    (void)user; (void)img;
    *w = 200; *h = 100;
}

static void test_html_images(void)
{
    struct html_doc d;
    static const char page[] =
        "<p>before</p>"
        "<img src=\"pic.png\" alt=\"A cat\" width=\"100\" height=\"50\">"
        "<p>after</p><img alt=\"[offline]\">";
    TEST_ASSERT_EQ(html_parse(&d, page, (uint32_t)strlen(page), 0), 0, "parse with images");
    TEST_ASSERT_EQ((int)d.nimgs, 1, "one <img src> registered (alt-only one is not)");
    TEST_ASSERT(d.nimgs == 1 && !strcmp(d.imgs[0], "pic.png"), "src kept as written");
    TEST_ASSERT(d.nimgs == 1 && !strcmp(d.img_alts[0], "A cat"), "alt kept");
    TEST_ASSERT(d.nimgs == 1 && d.img_hint_w[0] == 100 && d.img_hint_h[0] == 50,
                "width/height hints parsed");

    /* With a decoded size supplied, the frag takes it (bounded by width). */
    TEST_ASSERT_EQ(html_layout_ex(&d, 300, fixed_measure, img_size_200x100, NULL), 0,
                   "layout with image size");
    {
        int found = 0;
        for (uint32_t i = 0; i < d.nfrags; i++) {
            const struct html_frag *f = &d.frags[i];
            if (f->flags & HF_IMAGE) {
                found++;
                TEST_ASSERT_EQ(f->img, 0, "frag bound to image 0");
                TEST_ASSERT_EQ(f->w, 200, "decoded width kept");
                TEST_ASSERT_EQ(f->h, 100, "decoded height kept");
            }
        }
        TEST_ASSERT_EQ(found, 1, "exactly one image frag");
    }

    /* Without a size callback, the attribute hints are the fallback. */
    TEST_ASSERT_EQ(html_layout(&d, 300, fixed_measure), 0, "layout without callback");
    {
        int found = 0;
        for (uint32_t i = 0; i < d.nfrags; i++) {
            const struct html_frag *f = &d.frags[i];
            if (f->flags & HF_IMAGE) {
                found++;
                TEST_ASSERT_EQ(f->w, 100, "hint width fallback");
                TEST_ASSERT_EQ(f->h, 50, "hint height fallback");
            }
        }
        TEST_ASSERT_EQ(found, 1, "still one image frag");
    }
    html_free(&d);
}

void test_register_html(void)
{
    test_suite_register_cat("HTML parse", test_html_parse, TEST_CAT_DESKTOP);
    test_suite_register_cat("HTML layout", test_html_layout, TEST_CAT_DESKTOP);
    test_suite_register_cat("HTML hostile input", test_html_hostile, TEST_CAT_DESKTOP);
    test_suite_register_cat("HTML images", test_html_images, TEST_CAT_DESKTOP);
}
