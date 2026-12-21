/* ============================================================================
 * html.h -- small HTML engine for the FarfaOS browser
 *
 * html_parse() turns a page into styled runs (text, breaks, rules, bullets);
 * html_layout() wraps them to a width into positioned fragments. Supported:
 * headings, paragraphs, line breaks, lists, block quotes, preformatted text,
 * bold / italic / monospace, links, rules, simple tables (cells side by
 * side), centred blocks, image alt text, HTML entities, <title>. Scripts
 * and <head> are skipped. FarfaOS: the HTML5 implied end tags (p, li,
 * dt/dd, tr, td/th, headings, a) and the CSS of desktop/css.h (<style>,
 * style="", sheets the caller fetched) are applied: colours, backgrounds,
 * sizes, weights, underline, alignment, display:none. Both are pure (no
 * I/O), so the measuring function is passed in and tests can use a
 * fixed-width one.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

#define HF_BOLD    0x01
#define HF_MONO    0x02
#define HF_LINK    0x04       /* underline, link colour */
#define HF_ITALIC  0x08       /* drawn upright (no italic face), kept for colour */
#define HF_RULE    0x10       /* horizontal rule fragment */
#define HF_DIM     0x20       /* alt text, captions */
#define HF_MARK    0x40       /* list bullet / number */
#define HF_IMAGE   0x80       /* image block fragment (see doc.imgs) */

/* flags2 */
#define HF2_UNDER   0x01      /* text-decoration: underline (not a link) */
#define HF2_STRIKE  0x02      /* text-decoration: line-through */
#define HF2_NOUNDER 0x04      /* a link with text-decoration: none */
#define HF2_BOX     0x08      /* a block's background (bg), drawn under what follows */

enum { HR_TEXT, HR_BREAK, HR_PARA, HR_RULE, HR_MARK, HR_INDENT, HR_CENTER, HR_IMAGE,
       HR_BOX /* value 1: a block with background bg starts, 0: it ends */ };

struct html_run {
    uint8_t  type;            /* HR_* */
    uint8_t  flags;           /* HF_* */
    uint8_t  size;            /* pixels */
    uint8_t  pre;             /* keep spaces and newlines */
    uint8_t  flags2;          /* HF2_* */
    int16_t  link;            /* index into links, -1 */
    int16_t  img;             /* HR_IMAGE: index into imgs, -1 */
    int16_t  value;           /* HR_INDENT: new indent level; HR_CENTER: 0/1; HR_PARA: gap px */
    uint32_t off, len;        /* text in the pool (HR_TEXT, HR_MARK) */
    uint32_t color, bg;       /* 0xFFRRGGBB, 0 = the page default / none */
};

struct html_frag {
    int32_t  x, y;
    uint16_t w, h;
    uint8_t  size, flags;
    uint8_t  flags2;          /* HF2_* */
    int16_t  link;
    int16_t  img;             /* HF_IMAGE: index into imgs, -1 */
    uint32_t off, len;        /* text in the pool */
    uint32_t color, bg;       /* as in html_run */
};

typedef int (*html_measure_fn)(const char *s, uint32_t len, int size, int flags);

struct html_doc {
    char             *pool;   /* all text, UTF-8 */
    uint32_t          pool_len, pool_cap;
    struct html_run  *runs;
    uint32_t          nruns, runs_cap;
    char            **links;  /* href as written in the page */
    uint32_t          nlinks, links_cap;
    char             **imgs;    /* <img src> as written in the page */
    char             **img_alts;
    int32_t          *img_hint_w, *img_hint_h;  /* width/height attrs, 0 = none */
    uint32_t          nimgs, imgs_cap;
    char             title[128];
    struct html_frag *frags;
    uint32_t          nfrags, frags_cap;
    uint32_t          page_bg, page_fg;   /* from body / html CSS, 0 = default */
    int32_t           height; /* laid-out height */
    int32_t           width;  /* width of the last layout */
};

/* plain: show src as preformatted text (text/plain). Returns 0 or -ENOMEM. */
int  html_parse(struct html_doc *d, const char *src, uint32_t len, int plain);
/* The same, with style sheet text that comes before the page's own
 * <style> elements (the linked sheets, fetched by the caller). */
int  html_parse_ex(struct html_doc *d, const char *src, uint32_t len, int plain,
                   const char *css, uint32_t css_len);
/* The href of the page's <link rel="stylesheet"> (media screen/all), in
 * order, into out[max][cap]; returns how many. */
int  html_find_stylesheets(const char *src, uint32_t len, char *out, uint32_t cap, int max);
int  html_layout(struct html_doc *d, int32_t width, html_measure_fn measure);
/* Natural size of image idx through cb (0,0 while unknown); cb may be NULL. */
typedef void (*html_img_size_fn)(void *user, int16_t img, int32_t *w, int32_t *h);
int  html_layout_ex(struct html_doc *d, int32_t width, html_measure_fn measure,
                    html_img_size_fn img_size, void *user);
void html_free(struct html_doc *d);

/* Latin-1 / Windows-1252 bytes to UTF-8 (kmalloc'd, NUL-terminated). */
char *html_latin1_to_utf8(const char *src, uint32_t len, uint32_t *out_len);
/* 1 if the head of the page or the Content-Type names a Latin-1 charset. */
int  html_is_latin1(const char *content_type, const char *src, uint32_t len);
/* Append the UTF-8 form of cp to out (cap includes the NUL). Returns bytes. */
int  html_utf8_put(char *out, uint32_t cap, uint32_t cp);
