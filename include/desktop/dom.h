/* ============================================================================
 * dom.h -- a document tree for JavaScript (FarfaOS browser)
 *
 * The page's elements and texts as a tree, built from the HTML source,
 * changed by scripts (desktop/js.h), and written back to HTML for the
 * layout engine (desktop/html.h) after each change. Nodes are numbered:
 * scripts hold a node by its number; a removed node keeps its number (and
 * can be put back) until the document is freed.
 *
 * Pure (no I/O): tests drive it directly.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

enum { DOM_ELEM = 1, DOM_TEXT, DOM_COMMENT, DOM_FRAGMENT };

/* listeners a script put on a node (dom_node.listen) */
#define DOM_ON_CLICK   0x01
#define DOM_ON_INPUT   0x02
#define DOM_ON_CHANGE  0x04
#define DOM_ON_SUBMIT  0x08
#define DOM_ON_KEY     0x10

struct dom_attr { char *name, *value; };

struct dom_node {
    uint8_t  type;            /* DOM_* */
    uint8_t  listen;          /* DOM_ON_* */
    uint8_t  ran;             /* a <script>: already run (or not to be run) */
    char     tag[16];         /* lower case ("" for texts) */
    char    *text;            /* DOM_TEXT / DOM_COMMENT: the text (heap, UTF-8) */
    struct dom_attr *attrs;
    uint16_t nattrs, attrs_cap;
    int32_t  parent, first, last, next, prev;    /* node numbers, -1 none */
};

struct dom {
    struct dom_node *n;
    uint32_t count, cap;
    int32_t  html, head, body;   /* the main elements (always there after dom_parse) */
    int      dirty;              /* changed since the last dom_serialize */
};

/* Build the tree of a page: <html>, <head> and <body> are always made. 0 or -ENOMEM. */
int  dom_parse(struct dom *d, const char *src, uint32_t len);
void dom_free(struct dom *d);

/* New nodes, not yet in the tree; -1 if out of memory. */
int32_t dom_create(struct dom *d, int type, const char *tag_or_text);

/* Tree changes (set d->dirty). Moving a node that is in the tree takes it out first. */
int  dom_append(struct dom *d, int32_t parent, int32_t child);
int  dom_insert_before(struct dom *d, int32_t parent, int32_t child, int32_t ref);
void dom_remove(struct dom *d, int32_t child);
void dom_clear_children(struct dom *d, int32_t node);
/* Parse an HTML fragment into the children of node (innerHTML). */
int  dom_set_inner_html(struct dom *d, int32_t node, const char *html, uint32_t len);

/* Attributes (names in lower case). dom_get_attr: NULL if absent. */
const char *dom_get_attr(const struct dom *d, int32_t node, const char *name);
int  dom_set_attr(struct dom *d, int32_t node, const char *name, const char *value);
void dom_remove_attr(struct dom *d, int32_t node, const char *name);
/* Replace a text node's text. */
int  dom_set_text(struct dom *d, int32_t node, const char *text);

/* Text of a node and everything inside it (textContent), heap, NUL-ended. */
char *dom_text_content(const struct dom *d, int32_t node, uint32_t *len);
/* HTML of the node's children (inner) or of the node itself (outer), heap. */
char *dom_html(const struct dom *d, int32_t node, int outer, uint32_t *len);
/* The whole document as HTML for the layout engine: nodes with listeners
 * and form controls carry data-fjs="number:listeners" so clicks and
 * values can be traced back to them. Clears d->dirty. Heap, NUL-ended. */
char *dom_serialize(struct dom *d, uint32_t *len);

/* The element with this id, or -1. */
int32_t dom_by_id(const struct dom *d, const char *id);
/* Elements under root (excluded) matching a CSS selector, in document
 * order: tag, *, #id, .class, [attr], [attr=value], compounds of them,
 * descendant and child combinators, lists. Returns how many were found
 * (out may be NULL); -1 if the selector is not understood. */
int  dom_query(const struct dom *d, int32_t root, const char *sel, int32_t *out, int max);
/* 1 if node matches the selector. */
int  dom_matches(const struct dom *d, int32_t node, const char *sel);
/* The tree as indented text, one node per line (developer tools). Heap. */
char *dom_outline(const struct dom *d, uint32_t *len);
