/* FarfaOS browser HTML engine: parsing (title, entities, skipped elements,
 * links, lists) and layout (wrapping) with a fixed-width measure. */
#include "kernel/test/test.h"
#include "desktop/html.h"
#include "desktop/css.h"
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

/* The first text run containing needle, or NULL. */
static const struct html_run *run_with(const struct html_doc *d, const char *needle)
{
    uint32_t nl = (uint32_t)strlen(needle);
    for (uint32_t i = 0; i < d->nruns; i++) {
        const struct html_run *r = &d->runs[i];
        if (r->type != HR_TEXT || r->len < nl) continue;
        for (uint32_t k = 0; k + nl <= r->len; k++)
            if (!memcmp(d->pool + r->off + k, needle, nl)) return r;
    }
    return NULL;
}

static void test_css_engine(void)
{
    uint32_t c = 0;
    TEST_ASSERT(css_color("#f00", 4, &c) && c == 0xFFFF0000u, "#rgb");
    TEST_ASSERT(css_color("#00ff7f", 7, &c) && c == 0xFF00FF7Fu, "#rrggbb");
    TEST_ASSERT(css_color("rgb(1, 2, 3)", 12, &c) && c == 0xFF010203u, "rgb()");
    TEST_ASSERT(css_color("Navy", 4, &c) && c == 0xFF000080u, "named colour, any case");
    TEST_ASSERT(css_color("transparent", 11, &c) && c == CSS_TRANSPARENT, "transparent");
    TEST_ASSERT(!css_color("bogus", 5, &c), "not a colour");

    struct css_sheet sh;
    memset(&sh, 0, sizeof sh);
    static const char css[] =
        "/* c */ p { color: red } .x { color: blue } #y { color: green }"
        " div > p { font-weight: bold } a:hover { color: pink } @media print { p { color: black } }"
        " @media screen { .s { font-size: 2em } } p.x { color: #123456 !important }";
    TEST_ASSERT_EQ(css_parse(&sh, css, (uint32_t)strlen(css)), 0, "sheet parses");
    TEST_ASSERT_EQ((int)sh.nrules, 6, "unsupported (:hover) and print rules dropped");
    struct css_elem div = { "div", "", "", 0 }, p = { "p", "y", "x s", 0 };
    struct css_decl out[CSS_APPLY_MAX];
    int n = css_cascade(&sh, &div, 1, &p, "color: orange", out, CSS_APPLY_MAX);
    uint32_t col = 0;
    int bold = 0, size = 0;
    for (int i = 0; i < n; i++) {
        if (out[i].prop == CSSP_COLOR) col = (uint32_t)out[i].val;
        if (out[i].prop == CSSP_WEIGHT) bold = out[i].val;
        if (out[i].prop == CSSP_SIZE) size = css_font_px(&out[i], 15, 15);
    }
    TEST_ASSERT_EQ(col, 0xFF123456u, "!important beats id, class, type and style=\"\"");
    TEST_ASSERT_EQ(bold, 1, "child combinator matched");
    TEST_ASSERT_EQ(size, 30, "@media screen kept, 2em of 15 px");
    css_free(&sh);
}

static void test_html_css(void)
{
    struct html_doc d;
    static const char page[] =
        "<html><head><style>body { background: #102030; color: white }"
        " .warn { color: #ff0000; font-weight: bold } #hide, .gone { display: none }"
        " nav a { text-decoration: none } ul.flat li { display: inline } h2 { font-size: 20px }</style>"
        "</head><body><p class=warn>attention</p><p id=hide>secret</p><span class=gone>no</span>"
        "<nav><a href=/a>menu</a></nav><ul class=flat><li>un<li>deux</ul>"
        "<h2>titre</h2><p style=\"color: rgb(0,128,0)\">vert</p><p hidden>cache</p></body></html>";
    TEST_ASSERT_EQ(html_parse(&d, page, (uint32_t)strlen(page), 0), 0, "page with CSS parses");
    char t[512];
    doc_text(&d, t, sizeof t);
    const struct html_run *r = run_with(&d, "attention");
    TEST_ASSERT(r && r->color == 0xFFFF0000u && (r->flags & HF_BOLD), "class rule: colour and weight");
    TEST_ASSERT(!strstr(t, "secret") && !strstr(t, "no|") && !strstr(t, "cache"),
                "display:none and hidden content left out");
    r = run_with(&d, "menu");
    TEST_ASSERT(r && (r->flags & HF_LINK) && (r->flags2 & HF2_NOUNDER), "descendant rule on a link");
    TEST_ASSERT(d.page_bg == 0xFF102030u && d.page_fg == 0xFFFFFFFFu, "body colours become the page's");
    r = run_with(&d, "titre");
    TEST_ASSERT(r && r->size == 20, "font-size from the sheet");
    r = run_with(&d, "vert");
    TEST_ASSERT(r && r->color == 0xFF008000u, "style attribute");
    {
        int bullets = 0;
        for (uint32_t i = 0; i < d.nruns; i++) if (d.runs[i].type == HR_MARK) bullets++;
        TEST_ASSERT_EQ(bullets, 0, "display:inline list items get no bullet");
    }
    html_free(&d);
}

static void test_html5_implied(void)
{
    struct html_doc d;
    static const char page[] =
        "<p><b>gras<p>normal<ul><li>a<li>b</ul><table><tr><td>1<td>2<tr><td>3</table>"
        "<p>x &hearts; &rArr; &frac12; &Omega;</p>";
    TEST_ASSERT_EQ(html_parse(&d, page, (uint32_t)strlen(page), 0), 0, "parses");
    const struct html_run *r = run_with(&d, "normal");
    TEST_ASSERT(r && !(r->flags & HF_BOLD), "a <p> closes the open <p> and its <b>");
    int bullets = 0;
    for (uint32_t i = 0; i < d.nruns; i++) if (d.runs[i].type == HR_MARK) bullets++;
    TEST_ASSERT_EQ(bullets, 2, "an <li> closes the previous one");
    r = run_with(&d, "x ");
    TEST_ASSERT(r != NULL && run_with(&d, "\xe2\x99\xa5 \xe2\x87\x92 \xc2\xbd \xce\xa9") != NULL,
                "HTML5 named references");
    static char href[2][64];
    static const char links[] =
        "<link rel=stylesheet href=a.css><link rel=\"alternate stylesheet\" href=b.css>"
        "<link rel=stylesheet media=print href=c.css><LINK REL=StyleSheet HREF='d.css'>";
    int n = html_find_stylesheets(links, (uint32_t)strlen(links), &href[0][0], 64, 2);
    TEST_ASSERT(n == 2 && !strcmp(href[0], "a.css") && !strcmp(href[1], "d.css"),
                "linked sheets found, alternate and print ones skipped");
    html_free(&d);
}

/* The fragment holding text t, or NULL. */
static const struct html_frag *frag_with(const struct html_doc *d, const char *t)
{
    uint32_t l = (uint32_t)strlen(t);
    for (uint32_t i = 0; i < d->nfrags; i++) {
        const struct html_frag *f = &d->frags[i];
        if (f->len == l && !memcmp(d->pool + f->off, t, l)) return f;
    }
    return NULL;
}

static void test_html_boxes_flex(void)
{
    struct html_doc d;
    static const char page[] =
        "<style>.bar{display:flex;justify-content:space-between}.b{padding:10px;border:2px solid red;"
        "max-width:300px;margin:0 auto;background:#eee}.g{display:grid;grid-template-columns:repeat(2,1fr)}"
        "</style><div class=bar><span>Logo</span><span>Menu</span></div>"
        "<div class=b>Boite</div><div class=g><p>un</p><p>deux</p><p>trois</p></div>"
        "<table><tr><td>a</td><td>bbbbbbbb</td></tr><tr><td>cccccc</td><td>d</td></tr></table>";
    TEST_ASSERT_EQ(html_parse(&d, page, (uint32_t)strlen(page), 0), 0, "parses");
    TEST_ASSERT(d.nboxes >= 1 && d.nflexes >= 2, "boxes and flex rows recorded");
    TEST_ASSERT_EQ(html_layout(&d, 800, fixed_measure), 0, "lays out");
    const struct html_frag *logo = frag_with(&d, "Logo"), *menu = frag_with(&d, "Menu");
    TEST_ASSERT(logo && menu && logo->y == menu->y && menu->x > 600, "flex items side by side, space-between");
    const struct html_frag *boite = frag_with(&d, "Boite");
    TEST_ASSERT(boite && boite->x > 250 && boite->x < 300, "max-width box centred, text inside its padding");
    int bx = 0;
    for (uint32_t i = 0; i < d.nfrags; i++)
        if ((d.frags[i].flags2 & HF2_BOX) && d.frags[i].w == 300) bx = 1;
    TEST_ASSERT(bx, "the box is 300 px wide");
    const struct html_frag *un = frag_with(&d, "un"), *deux = frag_with(&d, "deux"), *trois = frag_with(&d, "trois");
    TEST_ASSERT(un && deux && trois && un->y == deux->y && trois->y > un->y && trois->x == un->x,
                "grid: two columns, the third item on the next row");
    const struct html_frag *a = frag_with(&d, "a"), *c = frag_with(&d, "cccccc");
    const struct html_frag *b2 = frag_with(&d, "bbbbbbbb"), *d2 = frag_with(&d, "d");
    TEST_ASSERT(a && c && b2 && d2 && a->x == c->x && b2->x == d2->x && b2->x > c->x + 60,
                "table columns line up across rows");
    for (uint32_t i = 0; i < d.nfrags; i++)
        TEST_ASSERT(d.frags[i].x + d.frags[i].w <= 800, "nothing past the right edge");
    html_free(&d);
}

static void test_html_forms(void)
{
    struct html_doc d;
    static const char page[] =
        "<form action=/cherche method=post><input name=q value='a b' size=10>"
        "<input type=hidden name=k value=1><input type=checkbox name=c checked>"
        "<select name=s><option value=x>Un</option><option value=y selected>Deux</option></select>"
        "<textarea name=t rows=2>Texte &amp; plus</textarea><button>Chercher</button></form>"
        "<input type=submit>";
    TEST_ASSERT_EQ(html_parse(&d, page, (uint32_t)strlen(page), 0), 0, "parses");
    TEST_ASSERT_EQ(d.nforms, 1, "one form");
    TEST_ASSERT(d.forms[0].post && !strcmp(d.forms[0].action, "/cherche"), "its action and method");
    TEST_ASSERT_EQ(d.nfields, 7, "seven fields (the hidden one too)");
    TEST_ASSERT(d.fields[0].type == HFT_TEXT && !strcmp(d.fields[0].value, "a b") && d.fields[0].form == 0,
                "a text field with its value, in the form");
    TEST_ASSERT(d.fields[1].type == HFT_HIDDEN && d.fields[2].type == HFT_CHECKBOX && d.fields[2].checked,
                "hidden and checked fields");
    TEST_ASSERT(d.fields[3].type == HFT_SELECT && d.fields[3].nopts == 2 && d.fields[3].sel == 1 &&
                !strcmp(d.fields[3].opt_value[1], "y") && !strcmp(d.fields[3].opt_label[0], "Un"),
                "select options, the selected one");
    TEST_ASSERT(d.fields[4].type == HFT_TEXTAREA && !strcmp(d.fields[4].value, "Texte & plus"), "textarea text");
    TEST_ASSERT(d.fields[5].type == HFT_SUBMIT && !strcmp(d.fields[5].value, "Chercher"), "button label");
    TEST_ASSERT(d.fields[6].form == -1 && !strcmp(d.fields[6].value, "Envoyer"), "outside the form, default label");
    TEST_ASSERT_EQ(html_layout(&d, 600, fixed_measure), 0, "lays out");
    int shown = 0;
    for (uint32_t i = 0; i < d.nfrags; i++) if (d.frags[i].flags2 & HF2_FIELD) shown++;
    TEST_ASSERT_EQ(shown, 6, "all but the hidden field are drawn");
    html_free(&d);
}

void test_register_html(void)
{
    test_suite_register_cat("HTML parse", test_html_parse, TEST_CAT_DESKTOP);
    test_suite_register_cat("HTML layout", test_html_layout, TEST_CAT_DESKTOP);
    test_suite_register_cat("HTML hostile input", test_html_hostile, TEST_CAT_DESKTOP);
    test_suite_register_cat("HTML images", test_html_images, TEST_CAT_DESKTOP);
    test_suite_register_cat("CSS engine", test_css_engine, TEST_CAT_DESKTOP);
    test_suite_register_cat("HTML + CSS", test_html_css, TEST_CAT_DESKTOP);
    test_suite_register_cat("HTML5 implied end tags", test_html5_implied, TEST_CAT_DESKTOP);
    test_suite_register_cat("HTML boxes, flexbox, tables", test_html_boxes_flex, TEST_CAT_DESKTOP);
    test_suite_register_cat("HTML forms", test_html_forms, TEST_CAT_DESKTOP);
}
