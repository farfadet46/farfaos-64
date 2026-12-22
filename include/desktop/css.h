/* ============================================================================
 * css.h -- a small CSS engine for the FarfaOS browser (see desktop/html.h)
 *
 * What it understands (CSS 2.1 subset):
 *   - rules from <style> elements, linked style sheets and style="";
 *   - selectors: type, *, .class, #id, compounds of them (p.note#x),
 *     descendant (A B) and child (A > B) combinators, selector lists (A, B),
 *     :link and :visited (treated as "any a with href"); a selector with
 *     anything else (attribute selectors, :hover, ::before, + and ~) is
 *     dropped, as a browser drops a rule it does not support;
 *   - @media blocks for screen / all (others skipped), other @ rules skipped;
 *   - the cascade: specificity, then source order; !important wins; the
 *     style attribute wins over the sheets;
 *   - properties: color, background-color / background (colour part),
 *     font-weight, font-style, font-size, font-family (monospace only),
 *     font (size and weight), text-decoration, text-align, display,
 *     visibility, white-space, list-style(-type) none;
 *   - FarfaOS: margin, padding, border (widths, colour, radius), width,
 *     max-width, and flexbox / grid basics: display flex / grid / table
 *     parts, justify-content, align-items, flex-wrap, flex-direction, gap,
 *     flex(-grow, -basis), grid-template-columns (how many columns).
 * Pure (no I/O, no globals): tests can drive it directly.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* Properties */
enum {
    CSSP_COLOR = 1, CSSP_BG, CSSP_WEIGHT, CSSP_STYLE, CSSP_SIZE, CSSP_MONO, CSSP_DECO,
    CSSP_ALIGN, CSSP_DISPLAY, CSSP_VISIBILITY, CSSP_WHITESPACE, CSSP_LISTSTYLE,
    /* FarfaOS: the box model and flexbox (lengths: css_decl.unit) */
    CSSP_MT, CSSP_MR, CSSP_MB, CSSP_ML,            /* margins (CSS_U_AUTO allowed) */
    CSSP_PT, CSSP_PR, CSSP_PB, CSSP_PL,            /* paddings */
    CSSP_BT, CSSP_BR, CSSP_BB, CSSP_BL,            /* border widths */
    CSSP_BCOLOR, CSSP_RADIUS, CSSP_WIDTH, CSSP_MAXW,
    CSSP_JUSTIFY, CSSP_ALIGNI, CSSP_WRAP, CSSP_FDIR, CSSP_GAP, CSSP_GROW, CSSP_BASIS,
    CSSP_GRIDCOLS,                                 /* the number of grid tracks */
    CSSP_COUNT
};

/* Values */
enum { CSS_DISPLAY_NONE = 0, CSS_DISPLAY_BLOCK, CSS_DISPLAY_INLINE, CSS_DISPLAY_LISTITEM,
       CSS_DISPLAY_FLEX, CSS_DISPLAY_GRID, CSS_DISPLAY_TABLE, CSS_DISPLAY_ROW, CSS_DISPLAY_CELL };
/* justify-content and align-items */
enum { CSS_JUST_START = 0, CSS_JUST_CENTER, CSS_JUST_END, CSS_JUST_BETWEEN, CSS_JUST_AROUND };
enum { CSS_ALIGNI_STRETCH = 0, CSS_ALIGNI_START, CSS_ALIGNI_CENTER, CSS_ALIGNI_END };
enum { CSS_ALIGN_LEFT = 0, CSS_ALIGN_CENTER, CSS_ALIGN_RIGHT };
enum { CSS_DECO_NONE = 0, CSS_DECO_UNDERLINE = 1, CSS_DECO_STRIKE = 2 };
/* font-size units (css_decl.unit) */
enum { CSS_U_PX = 0, CSS_U_EM100, CSS_U_REM100,     /* EM100: value is em x 100 */
       CSS_U_PCT, CSS_U_AUTO };                     /* lengths only: percent, auto */

#define CSS_TRANSPARENT 0x00000000u   /* a colour value meaning "no colour" */

struct css_decl {
    uint8_t  prop;            /* CSSP_* */
    uint8_t  important;
    uint8_t  unit;            /* CSSP_SIZE only */
    int32_t  val;             /* colour 0xFFRRGGBB, or an enum value, or a size */
};

#define CSS_PARTS_MAX 8
#define CSS_CLASSES_MAX 3
struct css_compound {
    char     tag[12];         /* "" = any element */
    char     id[24];          /* "" = none */
    char     cls[CSS_CLASSES_MAX][24];
    uint8_t  ncls;
    uint8_t  link;            /* :link / :visited */
    uint8_t  comb;            /* to the compound on its left: 1 descendant, 2 child */
};

struct css_rule {
    uint32_t part_first;      /* compounds in css_sheet.parts, left to right */
    uint8_t  nparts;
    uint32_t spec;            /* ids << 16 | classes << 8 | types */
    uint32_t order;
    uint32_t decl_first;
    uint16_t ndecl;
};

struct css_sheet {
    struct css_rule *rules;
    uint32_t         nrules, rules_cap;
    struct css_compound *parts;
    uint32_t         nparts, parts_cap;
    struct css_decl *decls;
    uint32_t         ndecls, decls_cap;
};

/* An element as the matcher sees it (and its ancestors, nearest last). */
struct css_elem {
    const char *tag;          /* lower case */
    const char *id;           /* "" if none */
    const char *cls;          /* space-separated, "" if none */
    uint8_t     has_href;     /* an <a href> (for :link) */
};

/* Add the rules of a style sheet text (may be called several times; later
 * text comes later in the cascade). Returns 0 or -ENOMEM (rules parsed so
 * far are kept). */
int  css_parse(struct css_sheet *s, const char *text, uint32_t len);
void css_free(struct css_sheet *s);

/* The declarations that apply to el (ancestors[0] is the root, nanc of
 * them), in cascade order: the caller applies out[0..n) one after the other
 * so later ones win. inline_style (style="", may be NULL) comes after the
 * sheet's normal declarations and before !important ones. Returns n. */
#define CSS_APPLY_MAX 64
int  css_cascade(const struct css_sheet *s, const struct css_elem *ancestors, int nanc,
                 const struct css_elem *el, const char *inline_style,
                 struct css_decl *out, int max);

/* Parse one colour ("#abc", "#aabbcc", "rgb(1,2,3)", "red"...).
 * 1 and *out (0xFFRRGGBB, or CSS_TRANSPARENT), or 0 if not a colour. */
int  css_color(const char *s, uint32_t len, uint32_t *out);

/* Resolve a CSSP_SIZE declaration against the parent's size in px. */
int  css_font_px(const struct css_decl *d, int parent_px, int root_px);
/* Resolve a length declaration (margin, padding, width...) to px with the
 * element's font size; percents against ref (when ref <= 0 they give 0),
 * auto gives 0. Clamped to [-4000, 4000]. */
int  css_len_px(const struct css_decl *d, int font_px, int root_px, int ref);
