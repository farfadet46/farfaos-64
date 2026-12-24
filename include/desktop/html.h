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
 * sizes, weights, underline, alignment, display:none; and the box model
 * (margins, padding, borders, width / max-width, centring), flexbox and grid
 * rows, tables with shared column widths, and form fields. Both are pure (no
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
/* (an HF2_BOX fragment's img is its box index; an HF2_FIELD fragment's img its field) */

/* flags2 */
#define HF2_UNDER   0x01      /* text-decoration: underline (not a link) */
#define HF2_STRIKE  0x02      /* text-decoration: line-through */
#define HF2_NOUNDER 0x04      /* a link with text-decoration: none */
#define HF2_BOX     0x08      /* a block's box (bg, borders), drawn under what follows */
#define HF2_FIELD   0x10      /* a form control */

enum { HR_TEXT, HR_BREAK, HR_PARA, HR_RULE, HR_MARK, HR_INDENT, HR_CENTER, HR_IMAGE,
       HR_BOX,   /* value 1: a block box starts (img: its index in doc.boxes), 0: it ends */
       HR_COLS,  /* value 1: a flex row starts, 2: a table row starts (img: index in
                  * doc.flexes, -1 for a table row), 0: the row ends */
       HR_COL,   /* the next item / cell of the row: value = its width (px > 0, -percent,
                  * 0 auto), link = colspan, size = 1 if it grows (flex-grow) */
       HR_TABLE, /* value 1: a table starts (its rows share column widths), 0: it ends */
       HR_FIELD, /* a form control (img: index in doc.fields) */
};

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
    int32_t  evt;             /* a script listens for clicks on it: its DOM node, -1 none */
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
    int32_t  evt;             /* as in html_run */
};

/* A block box (HR_BOX): background, borders, padding, width (FarfaOS). */
struct html_box {
    int16_t  ml, mr;          /* horizontal margins, px */
    int16_t  pt, pr, pb, pl;  /* padding, px */
    int16_t  bt, br, bb, bl;  /* border widths, px */
    int16_t  radius;
    int16_t  width, maxw;     /* px > 0, -percent, 0 none */
    uint8_t  auto_l, auto_r;  /* margin-left / -right: auto (centred box) */
    uint32_t bg, bcolor;      /* 0 = none / the text colour */
};

/* A flex container (HR_COLS value 1). */
struct html_flex {
    uint8_t  justify, align;  /* CSS_JUST_*, CSS_ALIGNI_* */
    uint8_t  wrap;            /* flex-wrap: wrap (or a grid) */
    uint8_t  grid_cols;       /* a grid: this many equal columns (0 = flex) */
    int16_t  gap;             /* px between items */
};

/* A form control (HR_FIELD), laid out as one fragment. */
enum { HFT_TEXT = 1, HFT_PASSWORD, HFT_CHECKBOX, HFT_RADIO, HFT_SUBMIT, HFT_BUTTON, HFT_TEXTAREA,
       HFT_SELECT, HFT_HIDDEN, HFT_RESET, HFT_IMAGE };
struct html_field {
    uint8_t  type;            /* HFT_* */
    uint8_t  checked;         /* checkbox / radio */
    uint8_t  disabled;
    int16_t  form;            /* index in doc.forms, -1 none */
    int16_t  cols;            /* size / cols attribute (characters), 0 = default */
    int16_t  rows;            /* textarea rows */
    int16_t  sel;             /* select: the chosen option */
    int16_t  nopts;
    char    *name;            /* heap (all of these), "" when absent */
    char    *value;           /* the current value (text typed, button label) */
    char    *placeholder;
    char   **opt_label;       /* select: options (nopts of each) */
    char   **opt_value;
    int32_t  node;            /* its DOM node (pages with scripts), -1 none */
    uint8_t  listen;          /* DOM_ON_* a script put on it */
};

/* A form: where and how its fields are sent. */
struct html_form {
    char    *action;          /* heap, "" = the page itself */
    uint8_t  post;            /* method=post */
    uint8_t  listen;          /* DOM_ON_* a script put on the <form> */
    int32_t  node;            /* its DOM node (pages with scripts), -1 none */
};

/* A <video> (FarfaOS): drawn as image img (its poster, or a dark box), playing src. */
struct html_video {
    int16_t  img;             /* index in imgs */
    char    *src;             /* heap: the video's address, "" until a <source> gives it */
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
    struct html_box  *boxes;
    uint32_t          nboxes, boxes_cap;
    struct html_flex *flexes;
    uint32_t          nflexes, flexes_cap;
    struct html_field *fields;
    uint32_t          nfields, fields_cap;
    struct html_form *forms;
    uint32_t          nforms, forms_cap;
    struct html_video *videos;
    uint32_t          nvideos, videos_cap;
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
/* An HTML character reference at s ("&amp;", "&#233;"...): its length and
 * code point, or 0 if s does not start one. */
uint32_t html_decode_entity(const char *s, uint32_t n, uint32_t *cp);
/* Append the UTF-8 form of cp to out (cap includes the NUL). Returns bytes. */
int  html_utf8_put(char *out, uint32_t cap, uint32_t cp);
