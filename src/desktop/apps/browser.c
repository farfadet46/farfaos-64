/* ============================================================================
 * browser.c -- FarfaOS web browser ("Navigateur")
 *
 * http://, file: and about: pages through the kernel HTTP client and the
 * small HTML engine (html.c). Pages load on a worker thread (the compositor
 * thread never waits on the network); the result is parsed there too and
 * handed back under a lock, then laid out at the window width.
 *
 * https:// goes through the kernel TLS 1.3 / 1.2 client (kernel/net/tls.h),
 * which checks the site's certificate against the built-in Mozilla roots:
 * a green padlock when it is valid. A refused certificate gives a warning
 * page that says why and lets the user go on anyway for that site (for this
 * session only): the padlock is then orange. A site the handshake fails with
 * gets an error page that offers FrogFind's reader
 * (http://frogfind.com/read.php). Words typed in the address bar that are not
 * an address are searched with FrogFind.
 *
 * Keyboard: Ctrl+L / F6 address bar, Alt+Left / Alt+Right / Backspace
 * history, F5 reload, arrows / Page Up / Page Down / Space / Home / End
 * scrolling. Ctrl+F finds text in the page (F3 / Shift+F3 steps through
 * the matches), Ctrl+D bookmarks the page, Ctrl+H lists the history,
 * F12 opens the developer tools.
 * Bookmarks and history persist as text files in
 * C:\Users\Default\Navigateur\ (favoris.txt, historique.txt).
 *
 * Forms: text fields, passwords, checkboxes, radio buttons, lists, text
 * areas and buttons, sent with GET or POST (Enter in a field sends its form,
 * Tab moves to the next field). Downloads: a file the browser does not show
 * (or a link saved from its right-click menu) goes to
 * C:\Users\Default\Downloads, with the progress in the status bar and a bar
 * to open it once saved; the page stays.
 *
 * JavaScript (QuickJS, desktop/js.h): a page with <script> runs on its own
 * thread, one per window, over a document tree (desktop/dom.h). Clicks,
 * field changes and form submissions go to it as messages; each change it
 * makes to the tree comes back as HTML, laid out again with the scroll
 * kept. Display > JavaScript turns it off (the page is then shown as
 * written, with its <noscript>).
 *
 * F12 (or Display > Outils de développement) opens the developer tools
 * under the page (desktop/devtools.h): the console with a line to run
 * JavaScript in the page, the document tree, the requests and the source.
 * ============================================================================ */

#include "desktop/appwin.h"
#include "desktop/farfa_icons.h"
#include "desktop/html.h"
#include "desktop/dom.h"
#include "desktop/js.h"
#include "desktop/devtools.h"
#include "kernel/sched/event.h"
#include "desktop/clipboard.h"
#include "desktop/fileops.h"
#include "desktop/wm.h"
#include "kernel/net/http.h"
#include "kernel/net/tls.h"
#include "kernel/image.h"
#include "kernel/fs/vfs.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/task.h"
#include "kernel/errno.h"
#include "kernel/klog.h"
#include "libc/string.h"
#include "farfa.h"
#include "mplayer.h"

#define BR_URL_MAX   1024
#define BR_HIST      16
#define BR_TOOL_H    44
#define BR_STATUS_H  24
#define BR_BODY_MAX  (4u << 20)
#define BR_HOME      "about:accueil"
#define BR_FIND_H    34
#define BR_ADDR_X    216
#define BR_FAV_MAX   32
#define BR_HIST_MAX  60
#define BR_DATA_DIR  "C:\\Users\\Default\\Navigateur"
#define BR_FAV_FILE  BR_DATA_DIR "\\favoris.txt"
#define BR_HIST_FILE BR_DATA_DIR "\\historique.txt"

#define PAGE_BG      0xFFFFFFFFu
#define PAGE_TEXT    0xFF1A1A1Au
#define PAGE_LINK    0xFF0B57D0u
#define PAGE_DIM     0xFF6A6A6Au
#define PAGE_RULE    0xFFD0D0D0u

struct br_result {
    uint32_t        gen;
    int             err;          /* 0 or -errno */
    int             status;
    int             tls;          /* fetched over https:// */
    uint32_t        cert;         /* TLS_CERT_* bits (0 = valid certificate) */
    char            final_url[BR_URL_MAX];
    struct html_doc doc;          /* parsed on the worker */
    int             update;       /* a script changed the page shown: keep the scroll, the history */
    uint32_t        js_errors;
    int             download;     /* 1: saved to Téléchargements (dl_name), -errno: failed */
    char            dl_name[160];
    uint32_t        dl_size;
};

/* FarfaOS: decoded <img> cache, keyed by resolved absolute URL. At most
 * BR_IMG_MAX images per page are shown (the rest keep their placeholder)
 * and at most BR_IMG_PAR downloads run at once; the next ones start when
 * one finishes (its completion relays out the page, which kicks them). */
#define BR_IMG_MAX 16
#define BR_IMG_PAR 4
struct br_img_ent {
    char    url[BR_URL_MAX];
    uint32_t gen;             /* page (b->gen) that asked for it */
    int     busy;
    int     failed;
    int32_t nat_w, nat_h;      /* natural size once decoded */
    int32_t want_w, want_h;   /* box of the current/last job */
    image_t img;              /* scaled copy for (want_w, want_h) */
};

struct br_img_req {
    struct browser *b;
    uint32_t        gen;
    char            url[BR_URL_MAX];
    int32_t         w, h;
};

struct br_video;

struct browser {
    int              h;
    int              refs;        /* window + running workers */
    int              closed;
    spinlock_t       lock;
    struct br_result *done;       /* under lock */
    struct br_img_ent *imgq;        /* <img> cache (under lock) */
    volatile int     img_gen;       /* bumped on every cache insert */
    int              layout_img_gen;/* img_gen seen by the last layout */
    uint64_t         img_retry_ms;  /* paint thread: retry the image kicks then (0 = none) */
    uint32_t         gen;         /* current navigation */
    int              loading;
    int              secure;        /* page came over https:// */
    uint32_t         cert;          /* its TLS_CERT_* bits (0 = valid) */
    char             warn_url[BR_URL_MAX]; /* the certificate warning shown is for this URL ("" none) */
    char             url[BR_URL_MAX];
    char             back[BR_HIST][BR_URL_MAX];
    int              nback;
    char             fwd[BR_HIST][BR_URL_MAX];
    int              nfwd;
    struct html_doc  doc;
    int              have_doc;
    int32_t          scroll;
    app_field_t      addr;
    char             status[300];
    int              hover_btn, hover_link;
    uint8_t          prev_buttons;
    int              drag_thumb;
    int32_t          drag_off;
    /* text selected on the page: from (fragment, byte) a to b */
    int              has_sel, selecting, sel_moved;
    uint32_t         sa_f, sa_o, sb_f, sb_o;
    int              press_link;      /* a link pressed: followed on release if not dragged */
    int32_t          press_x, press_y;
    int              addr_drag;
    app_menu_t       menu;
    int              menu_link;
    /* find-in-page bar (Ctrl+F): query field + matches in the doc */
    app_field_t      find;
    int              find_open, find_drag;
    uint32_t        *fm_frag, *fm_off;   /* match: fragment, offset in it */
    uint32_t         nfm, fm_cap, fm_cur;
    /* form fields: the one typed into, its editor, the hovered one */
    int              ffocus, hover_field, menu_field;
    app_field_t      fedit;
    /* downloads: progress of the running load (written by the worker), the
     * address to go back to, and the bar shown once a file is saved */
    volatile uint32_t dl_got;
    volatile int64_t  dl_total;
    volatile int      dl_cancel;
    uint32_t         dl_seen;
    uint64_t         dl_paint_ms;
    char             dl_prev[BR_URL_MAX];
    int              dl_prev_recorded;
    int              dl_bar;            /* 1 saved, -1 failed */
    char             dl_name[160];
    uint32_t         dl_size;
    int              hover_dl;
    /* JavaScript: the page thread (under lock), its replies (under lock) */
    struct br_js    *js;
    struct br_jsreply { uint8_t type; int32_t field; char *str; } jr[16];
    int              njr;
    int              js_enabled;
    app_dialog_t     dlg;               /* alert() */
    struct br_video *video;             /* the <video> playing (one at a time), or NULL */
    struct devtools *dt;                /* F12: always collecting, shown when dev_open */
    int              dev_open;
};
#define BR_JSR 16

enum { BM_COPY = 1, BM_COPY_LINK, BM_SELALL, BM_RELOAD, BM_BACK, BM_FIND, BM_FAV_TOGGLE, BM_SAVE_LINK,
       BM_JS_TOGGLE, BM_DEVTOOLS };
#define BM_FAV_BASE  100
#define BM_HIST_BASE 200

static void find_clear(struct browser *b);   /* defined with the find bar */

struct br_req {
    struct browser *b;
    uint32_t        gen;
    char            url[BR_URL_MAX];
    int             allow_file;   /* file: refused unless user-typed or local/built-in origin */
    char           *post;         /* a form sent with POST: its body (heap), or NULL */
    uint32_t        post_len;
    int             force_dl;     /* save it whatever it is ("Enregistrer le lien") */
};

/* ---------------------------------------------------------------- helpers */

static void copy_str(char *dst, uint32_t cap, const char *src)
{
    uint32_t n = (uint32_t)strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

static int starts_ci(const char *s, const char *p)
{
    while (*p) {
        char a = *s++, b = *p++;
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (a != b) return 0;
    }
    return 1;
}

static void put_ref(struct browser *b)
{
    if (__atomic_sub_fetch(&b->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        if (b->done) { html_free(&b->done->doc); kfree(b->done); }
        if (b->have_doc) html_free(&b->doc);
        { int i;
          if (b->imgq) for (i = 0; i < BR_IMG_MAX; i++) image_free(&b->imgq[i].img);
          kfree(b->imgq); }
        dt_free(b->dt);
        kfree(b);
    }
}

static int measure(const char *s, uint32_t len, int size, int flags)
{
    char buf[1024];
    if (len >= sizeof buf) len = sizeof buf - 1;
    memcpy(buf, s, len);
    buf[len] = 0;
    return app_text_w(buf, size, ((flags & HF_BOLD) ? AF_BOLD : 0) | ((flags & HF_MONO) ? AF_MONO : 0));
}

/* FarfaOS: the sites whose refused certificate the user chose to accept,
 * for this session (all browser windows; forgotten at shutdown). */
#define BR_CERT_OK_MAX 32
static char s_cert_ok[BR_CERT_OK_MAX][128];
static int s_ncert_ok;
static DEFINE_SPINLOCK(s_cert_lock);

/* The host[:port] of an http(s) URL, lower case. */
static void url_host(const char *url, char *out, uint32_t cap)
{
    const char *p = strstr(url, "://");
    uint32_t o = 0;
    p = p ? p + 3 : url;
    while (*p && *p != '/' && *p != '?' && *p != '#' && o + 1 < cap) {
        char c = *p++;
        out[o++] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    out[o] = 0;
}

static int cert_allowed(const char *url)
{
    char h[128];
    int ok = 0;
    uint64_t irq;
    url_host(url, h, sizeof h);
    spin_lock_irqsave(&s_cert_lock, &irq);
    for (int i = 0; i < s_ncert_ok && !ok; i++) ok = !strcmp(s_cert_ok[i], h);
    spin_unlock_irqrestore(&s_cert_lock, irq);
    return ok;
}

static void cert_allow(const char *url)
{
    char h[128];
    uint64_t irq;
    url_host(url, h, sizeof h);
    if (!h[0] || cert_allowed(url)) return;
    spin_lock_irqsave(&s_cert_lock, &irq);
    if (s_ncert_ok < BR_CERT_OK_MAX) copy_str(s_cert_ok[s_ncert_ok++], sizeof s_cert_ok[0], h);
    spin_unlock_irqrestore(&s_cert_lock, irq);
}

static uint32_t http_flags(const char *url) { return cert_allowed(url) ? HTTP_ALLOW_BAD_CERT : 0; }

/* Why a certificate was refused, in words. */
static void cert_reason(uint32_t bits, char *out, uint32_t cap)
{
    out[0] = 0;
#define WHY(b, t) do { if (bits & (b)) { if (out[0]) copy_str(out + strlen(out), cap - (uint32_t)strlen(out), " ; "); \
                       copy_str(out + strlen(out), cap - (uint32_t)strlen(out), (t)); } } while (0)
    WHY(TLS_CERT_UNTRUSTED, "il n'est sign\xc3\xa9 par aucune autorit\xc3\xa9 connue (certificat auto-sign\xc3\xa9 ?)");
    WHY(TLS_CERT_NAME, "il a \xc3\xa9t\xc3\xa9 d\xc3\xa9livr\xc3\xa9 pour un autre nom de site");
    WHY(TLS_CERT_EXPIRED, "il a expir\xc3\xa9");
    WHY(TLS_CERT_FUTURE, "il n'est pas encore valable (ou l'horloge de l'ordinateur est fausse)");
    WHY(TLS_CERT_OTHER, "il est mal form\xc3\xa9 ou pas fait pour un site web");
#undef WHY
    if (!out[0]) copy_str(out, cap, "raison inconnue");
}

static void url_decode(const char *in, char *out, uint32_t cap)
{
    uint32_t o = 0;
    while (*in && o + 1 < cap) {
        if (*in == '%' && in[1] && in[2]) {
            int a = in[1], b2 = in[2];
            a = (a >= 'a') ? a - 'a' + 10 : (a >= 'A') ? a - 'A' + 10 : a - '0';
            b2 = (b2 >= 'a') ? b2 - 'a' + 10 : (b2 >= 'A') ? b2 - 'A' + 10 : b2 - '0';
            out[o++] = (char)(a * 16 + b2);
            in += 3;
        } else if (*in == '+') { out[o++] = ' '; in++; }
        else out[o++] = *in++;
    }
    out[o] = 0;
}

static void url_encode(const char *in, char *out, uint32_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    uint32_t o = 0;
    for (; *in && o + 4 < cap; in++) {
        unsigned char c = (unsigned char)*in;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') out[o++] = (char)c;
        else if (c == ' ') out[o++] = '+';
        else { out[o++] = '%'; out[o++] = hex[c >> 4]; out[o++] = hex[c & 15]; }
    }
    out[o] = 0;
}

/* What the user typed -> an address. */
static void normalize_input(const char *in, char *out, uint32_t cap)
{
    while (*in == ' ') in++;
    if (starts_ci(in, "http://") || starts_ci(in, "https://") || starts_ci(in, "file:") ||
        starts_ci(in, "about:")) { copy_str(out, cap, in); return; }
    if (((in[0] >= 'A' && in[0] <= 'Z') || (in[0] >= 'a' && in[0] <= 'z')) && in[1] == ':') {
        copy_str(out, 6, "file:");
        copy_str(out + 5, cap - 5, in);
        return;
    }
    int has_dot = 0, has_space = 0;
    for (const char *p = in; *p; p++) { if (*p == '.') has_dot = 1; if (*p == ' ') has_space = 1; }
    if (has_dot && !has_space) {
        copy_str(out, cap, "http://");
        copy_str(out + 7, cap - 7, in);
        return;
    }
    char q[600];
    url_encode(in, q, sizeof q);
    copy_str(out, cap, "http://frogfind.com/?q=");
    copy_str(out + 23, cap - 23, q);
}

/* Resolve a link of the current page. */
static int resolve(const char *base, const char *href, char *out, uint32_t cap)
{
    if (starts_ci(href, "http://") || starts_ci(href, "https://") || starts_ci(href, "about:")) {
        copy_str(out, cap, href); return 0;
    }
    if (starts_ci(href, "file:")) {
        /* A remote page must never lead to a local file: only links from a
         * local (file:) or built-in (about:) page may follow file:. */
        if (starts_ci(base, "http://") || starts_ci(base, "https://")) return -1;
        copy_str(out, cap, href); return 0;
    }
    if (starts_ci(href, "mailto:")) return -1;
    if (starts_ci(base, "http://") || starts_ci(base, "https://"))
        return http_resolve_location(base, href, out, cap);
    if (starts_ci(base, "file:")) {
        /* file:C:\dir\page.html + "img/x.html" -> file:C:\dir\img\x.html */
        uint32_t bl = (uint32_t)strlen(base), cut = 5;
        for (uint32_t i = 5; i < bl; i++) if (base[i] == '\\' || base[i] == '/') cut = i + 1;
        if (href[0] == '/' || href[0] == '\\') cut = 7 < bl ? 7 : bl;     /* drive root */
        if (cut + strlen(href) >= cap) return -1;
        memcpy(out, base, cut);
        uint32_t o = cut;
        for (const char *p = href; *p && *p != '#' && *p != '?' && o + 1 < cap; p++)
            out[o++] = (*p == '/') ? '\\' : *p;
        out[o] = 0;
        return 0;
    }
    return -1;
}

/* ------------------------------------------------------------- built-in pages */

static const char home_top[] =
    "<html><head><title>Accueil</title></head><body>"
    "<center><h1>Navigateur FarfaOS</h1>"
    "<p>Tapez une adresse ou des mots \xc3\xa0 chercher dans la barre du haut.</p></center>"
    "<p>Raccourcis : Ctrl+F chercher dans la page, Ctrl+D favori, Ctrl+H historique.</p>";

static const char home_bottom[] =
    "<h3>Sites l\xc3\xa9gers</h3><ul>"
    "<li><a href=\"http://frogfind.com/\">FrogFind</a> : moteur de recherche pour navigateurs simples</li>"
    "<li><a href=\"http://68k.news/\">68k.news</a> : l'actualit\xc3\xa9 en pages l\xc3\xa9g\xc3\xa8res</li>"
    "<li><a href=\"http://info.cern.ch/\">info.cern.ch</a> : le tout premier site web</li>"
    "<li><a href=\"http://neverssl.com/\">neverssl.com</a> : page de test</li>"
    "</ul><h3>Sur cet ordinateur</h3><ul>"
    "<li><a href=\"file:C:\\\">Le disque C:</a></li>"
    "<li><a href=\"file:C:\\FarfaOS\\Web\\Aide\\creer-une-application.html\">Cr\xc3\xa9" "er une application "
    "(tutoriel)</a></li>"
    "<li><a href=\"file:C:\\FarfaOS\\Web\\Test\\index.html\">Page de test HTML5 et CSS</a></li>"
    "<li><a href=\"file:C:\\FarfaOS\\Web\\Test\\mise-en-page.html\">Mise en page : flexbox, grille, "
    "tableaux, formulaires</a></li>"
    "<li><a href=\"file:C:\\FarfaOS\\Web\\Test\\javascript.html\">JavaScript : compteur, horloge, t\xc3\xa2" "ches, "
    "onglets</a></li>"
    "</ul><hr><p><small>HTTPS : TLS 1.3 et 1.2, certificats v\xc3\xa9rifi\xc3\xa9s avec les autorit\xc3\xa9s "
    "racines de Mozilla (cadenas vert). JavaScript : QuickJS, avec le DOM de base "
    "(menu Affichage pour le couper).</small></p></body></html>";

static int make_error_page(struct html_doc *d, const char *url, int err, int status, uint32_t cert)
{
    char page[3000];
    char enc[1100];
    const char *what;
    switch (err) {
    case -ENOSYS: what = "Ce site utilise HTTPS, que FarfaOS ne sait pas encore chiffrer."; break;
    case -EKEYREJECTED: what = "Le certificat de ce site n'est pas valable : rien ne prouve que vous parlez au vrai "
                               "site. Quelqu'un sur le r\xc3\xa9seau pourrait lire ou modifier ce que vous "
                               "\xc3\xa9" "changez."; break;
    case -EPROTO: what = "La connexion s\xc3\xa9" "curis\xc3\xa9" "e (HTTPS) a \xc3\xa9" "chou\xc3\xa9" "e : le site "
                         "demande peut-\xc3\xaatre TLS 1.3, que FarfaOS ne sait pas encore faire."; break;
    case -ENETDOWN: what = "Pas de r\xc3\xa9seau : la carte r\xc3\xa9seau n'a pas encore d'adresse."; break;
    case -ENOENT: what = "Ce nom de site n'existe pas (DNS)."; break;
    case -ETIMEDOUT: what = "Le site ne r\xc3\xa9pond pas (d\xc3\xa9lai d\xc3\xa9pass\xc3\xa9)."; break;
    case -ECONNREFUSED: what = "Le site a refus\xc3\xa9 la connexion."; break;
    case -ENOMEM: what = "Il n'y a pas assez de m\xc3\xa9moire pour ce fichier."; break;
    case -E2BIG: what = "La page est trop grande (plus de 4 Mo)."; break;
    case -ELOOP: what = "Trop de redirections."; break;
    case -EINVAL: what = "Adresse invalide."; break;
    case -EACCES: what = "Acc\xc3\xa8s aux fichiers locaux bloqu\xc3\xa9 depuis une page web."; break;
        default:
            what = status ? "Le site a répondu par une erreur." :
                            "La page n'a pas pu être chargée.";
    }
    url_encode(url, enc, sizeof enc);
    uint32_t o = 0;
#define ADD(s) do { const char *s_ = (s); uint32_t l_ = (uint32_t)strlen(s_); \
                    if (o + l_ < sizeof page) { memcpy(page + o, s_, l_); o += l_; } } while (0)
    ADD("<html><head><title>Erreur</title></head><body><h2>Impossible d'afficher la page</h2><p>");
    ADD(what);
    ADD("</p><p><code>");
    for (const char *p = url; *p && o + 8 < sizeof page; p++) {
        if (*p == '<') ADD("&lt;"); else if (*p == '&') ADD("&amp;"); else page[o++] = *p;
    }
    ADD("</code></p>");
    if (err == -EKEYREJECTED) {
        char why[400];
        cert_reason(cert, why, sizeof why);
        ADD("<p><b>Pourquoi :</b> ");
        ADD(why);
        ADD(".</p><p><a href=\"" BR_HOME "\">Revenir en lieu s\xc3\xbbr</a></p>"
            "<p><small><a href=\"about:certok?u=");
        ADD(enc);
        ADD("\">Continuer vers ce site quand m\xc3\xaame (non s\xc3\xa9" "curis\xc3\xa9)</a> : seulement si vous savez "
            "pourquoi, par exemple un appareil de votre r\xc3\xa9seau. N'y tapez pas de mot de passe.</small></p>");
    }
    if (err == -ENOSYS || err == -EPROTO) {
        ADD("<p><a href=\"http://frogfind.com/read.php?a=");
        ADD(enc);
            ADD("\">Lire cette page via FrogFind</a> (version allégée"
                ", sans chiffrement de bout en bout)</p>");
    }
    ADD("<p><a href=\"" BR_HOME "\">Page d'accueil</a></p></body></html>");
#undef ADD
    page[o] = 0;
    return html_parse(d, page, o, 0);
}

/* ------------------------------------------------------------------ worker */

static int read_file(const char *path, char **out, uint32_t *len)
{
    struct vfs_node *n = vfs_open(path, VFS_O_READ);
    if (!n) return -ENOENT;
    /* node->size is not filled in by every filesystem at open: use stat, and
     * read in blocks until the end anyway. */
    struct vfs_stat st;
    uint64_t want = n->size;
    if (vfs_stat(path, &st) == 0 && st.size > want) want = st.size;
    if (want > BR_BODY_MAX) { vfs_close(n); return -E2BIG; }
    uint32_t cap = want ? (uint32_t)want + 1 : 65536, got = 0;
    char *buf = kmalloc(cap);
    if (!buf) { vfs_close(n); return -ENOMEM; }
    for (;;) {
        if (got + 1 >= cap) {
            if (cap > BR_BODY_MAX) { kfree(buf); vfs_close(n); return -E2BIG; }
            char *nb = kmalloc((size_t)cap * 2);
            if (!nb) { kfree(buf); vfs_close(n); return -ENOMEM; }
            memcpy(nb, buf, got);
            kfree(buf);
            buf = nb;
            cap *= 2;
        }
        int r = vfs_read(n, got, cap - 1 - got, (uint8_t *)buf + got);
        if (r < 0) { kfree(buf); vfs_close(n); return -EIO; }
        if (r == 0) break;
        got += (uint32_t)r;
    }
    vfs_close(n);
    buf[got] = 0;
    *out = buf;
    *len = got;
    return 0;
}

/* ------------------------------------------------------- favoris et historique */
/* Persisted as plain text, one "url<TAB>title" per line, so the lists stay
 * readable -- and fixable -- in the Bloc-notes:
 * C:\Users\Default\Navigateur\favoris.txt and historique.txt.
 * Loaded once per boot and only touched on the compositor thread (like the
 * rest of the app state); every change rewrites the whole file, the way the
 * Corbeille rewrites its index. The home page is built on the fetch worker,
 * so it re-reads the files directly instead of sharing these arrays. */

struct br_link {
    char url[BR_URL_MAX];
    char title[128];
};

static struct br_link *s_fav, *s_hist;
static int s_nfav, s_nhist, s_data_loaded;

static void br_copy_field(char *dst, uint32_t cap, const char *src, uint32_t n)
{
    uint32_t o = 0;
    for (uint32_t i = 0; i < n && o + 1 < cap; i++) {
        char c = src[i];
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
        dst[o++] = c;
    }
    dst[o] = 0;
}

static int br_load_file(const char *path, struct br_link *arr, int max)
{
    char *buf = NULL;
    uint32_t len = 0;
    if (read_file(path, &buf, &len)) return 0;
    int n = 0;
    char *p = buf;
    while (*p && n < max) {
        char *eol = strchr(p, '\n');
        char *end = eol ? eol : p + strlen(p);
        if (end > p && end[-1] == '\r') end--;
        if (end > p && *p != '#') {
            char *tab = NULL;
            for (char *q = p; q < end; q++)
                if (*q == '\t') { tab = q; break; }
            br_copy_field(arr[n].url, sizeof arr[n].url, p, (uint32_t)((tab ? tab : end) - p));
            arr[n].title[0] = 0;
            if (tab)
                br_copy_field(arr[n].title, sizeof arr[n].title, tab + 1,
                              (uint32_t)(end - tab - 1));
            if (arr[n].url[0]) n++;
        }
        if (!eol) break;
        p = eol + 1;
    }
    kfree(buf);
    return n;
}

static void br_save_file(const char *path, const struct br_link *arr, int n)
{
    uint32_t cap = 64;
    for (int i = 0; i < n; i++)
        cap += (uint32_t)strlen(arr[i].url) + (uint32_t)strlen(arr[i].title) + 2;
    char *buf = kmalloc(cap);
    if (!buf) return;
    uint32_t o = 0;
#define BADD(t) do { const char *s_ = (t); uint32_t l_ = (uint32_t)strlen(s_); \
                       if (o + l_ < cap) { memcpy(buf + o, s_, l_); o += l_; } } while (0)
    BADD("# FarfaOS Navigateur\n");
    for (int i = 0; i < n; i++) {
        BADD(arr[i].url);
        if (arr[i].title[0]) { BADD("\t"); BADD(arr[i].title); }
        BADD("\n");
    }
#undef BADD
    buf[o] = 0;
    (void)vfs_mkdir_listed(BR_DATA_DIR);
    if (!fo_exists(path) && vfs_create(path, VFS_FILE) < 0) { kfree(buf); return; }
    struct vfs_node *f = vfs_open(path, VFS_O_WRITE | VFS_O_TRUNC);
    if (!f) { kfree(buf); return; }
    int w = vfs_write(f, 0, o, (const uint8_t *)buf);
    vfs_flush(f);
    vfs_close(f);
    kfree(buf);
    if (w != (int)o) klog(LOG_WARN, "browser", "cannot write %s", path);
}

static void br_data_ensure(void)
{
    if (s_data_loaded) return;
    s_data_loaded = 1;
    s_fav = kmalloc_zeroed(BR_FAV_MAX * sizeof *s_fav);
    s_hist = kmalloc_zeroed(BR_HIST_MAX * sizeof *s_hist);
    if (s_fav) s_nfav = br_load_file(BR_FAV_FILE, s_fav, BR_FAV_MAX);
    if (s_hist) s_nhist = br_load_file(BR_HIST_FILE, s_hist, BR_HIST_MAX);
}

static int br_fav_index(const char *url)
{
    for (int i = 0; i < s_nfav; i++)
        if (!strcmp(s_fav[i].url, url)) return i;
    return -1;
}

/* 1 added, 0 removed, -1 impossible (internal page, full, or no memory) */
static int br_fav_toggle(struct browser *b)
{
    br_data_ensure();
    if (!s_fav || !b->url[0] || starts_ci(b->url, "about:")) return -1;
    int i = br_fav_index(b->url);
    if (i >= 0) {
        memmove(&s_fav[i], &s_fav[i + 1], (uint32_t)(s_nfav - i - 1) * sizeof *s_fav);
        s_nfav--;
        br_save_file(BR_FAV_FILE, s_fav, s_nfav);
        return 0;
    }
    if (s_nfav >= BR_FAV_MAX) return -1;
    br_copy_field(s_fav[s_nfav].url, sizeof s_fav[s_nfav].url, b->url,
                  (uint32_t)strlen(b->url));
    s_fav[s_nfav].title[0] = 0;
    if (b->have_doc && b->doc.title[0])
        br_copy_field(s_fav[s_nfav].title, sizeof s_fav[s_nfav].title,
                      b->doc.title, (uint32_t)strlen(b->doc.title));
    s_nfav++;
    br_save_file(BR_FAV_FILE, s_fav, s_nfav);
    return 1;
}

static void br_hist_record(const char *url, const char *title)
{
    if (!url[0] || starts_ci(url, "about:")) return;
    br_data_ensure();
    if (!s_hist) return;
    int i = -1;
    for (int k = 0; k < s_nhist; k++)
        if (!strcmp(s_hist[k].url, url)) { i = k; break; }
    if (i > 0) {
        memmove(&s_hist[1], &s_hist[0], (uint32_t)i * sizeof *s_hist);
    } else if (i < 0) {
        if (s_nhist == BR_HIST_MAX) s_nhist--;
        memmove(&s_hist[1], &s_hist[0], (uint32_t)s_nhist * sizeof *s_hist);
        s_nhist++;
    }
    /* i == 0: already at the front, only the title is refreshed */
    br_copy_field(s_hist[0].url, sizeof s_hist[0].url, url, (uint32_t)strlen(url));
    s_hist[0].title[0] = 0;
    if (title[0])
        br_copy_field(s_hist[0].title, sizeof s_hist[0].title, title,
                      (uint32_t)strlen(title));
    br_save_file(BR_HIST_FILE, s_hist, s_nhist);
}

/* The home page, with the bookmarks and the recent history read straight
 * from their files (this runs on the fetch worker). */
static void home_add(char *page, uint32_t cap, uint32_t *o, const char *t)
{
    uint32_t l = (uint32_t)strlen(t);
    if (*o + l < cap) { memcpy(page + *o, t, l); *o += l; }
}

static void home_add_esc(char *page, uint32_t cap, uint32_t *o, const char *t, int attr)
{
    for (; *t; t++) {
        const char *e = NULL;
        char one[2] = { *t, 0 };
        switch (*t) {
        case '&':  e = "&amp;"; break;
        case '<':  e = "&lt;"; break;
        case '>':  e = "&gt;"; break;
        case '"':  e = attr ? "&quot;" : "\""; break;
        default: break;
        }
        home_add(page, cap, o, e ? e : one);
    }
}

static void home_add_list(char *page, uint32_t cap, uint32_t *o,
                          const struct br_link *arr, int n)
{
    for (int i = 0; i < n; i++) {
        home_add(page, cap, o, "<li><a href=\"");
        home_add_esc(page, cap, o, arr[i].url, 1);
        home_add(page, cap, o, "\">");
        home_add_esc(page, cap, o, arr[i].title[0] ? arr[i].title : arr[i].url, 0);
        home_add(page, cap, o, "</a></li>");
    }
}

static int make_home_page(struct html_doc *d)
{
    struct br_link *fav = kmalloc_zeroed(BR_FAV_MAX * sizeof *fav);
    struct br_link *hist = kmalloc_zeroed(BR_HIST_MAX * sizeof *hist);
    uint32_t cap = 128u << 10, o = 0;   /* 128 KiB: generous for both lists */
    char *page = kmalloc(cap);
    if (!page) { kfree(fav); kfree(hist); return -ENOMEM; }
    int nfav = fav ? br_load_file(BR_FAV_FILE, fav, BR_FAV_MAX) : 0;
    int nhist = hist ? br_load_file(BR_HIST_FILE, hist, BR_HIST_MAX) : 0;
    home_add(page, cap, &o, home_top);
    if (nfav) {
        home_add(page, cap, &o, "<h3>Favoris</h3><ul>");
        home_add_list(page, cap, &o, fav, nfav);
        home_add(page, cap, &o, "</ul>");
    }
    if (nhist) {
        home_add(page, cap, &o, "<h3>Historique récent</h3><ul>");
        home_add_list(page, cap, &o, hist, nhist > 15 ? 15 : nhist);
        home_add(page, cap, &o, "</ul>");
    }
    home_add(page, cap, &o, home_bottom);
    page[o] = 0;
    int r = html_parse(d, page, o, 0);
    kfree(page);
    kfree(fav);
    kfree(hist);
    return r;
}

static int ends_ci(const char *s, const char *suf)
{
    uint32_t a = (uint32_t)strlen(s), b = (uint32_t)strlen(suf);
    return a >= b && starts_ci(s + a - b, suf);
}

/* A folder as a page of links. */
static int dir_page(const char *path, struct html_doc *d)
{
    struct vfs_node *dir = vfs_open_listed(path);
    if (!dir) return -ENOENT;
    uint32_t cap = 65536, o = 0;
    char *page = kmalloc(cap);
    struct vfs_dirent *de = kmalloc(sizeof *de);
    if (!page || !de) { kfree(page); kfree(de); vfs_close(dir); return -ENOMEM; }
#define ADD(s) do { const char *s_ = (s); uint32_t l_ = (uint32_t)strlen(s_); \
                    if (o + l_ + 1 < cap) { memcpy(page + o, s_, l_); o += l_; } } while (0)
    ADD("<html><head><title>");
    ADD(path);
    ADD("</title></head><body><h2>");
    ADD(path);
    ADD("</h2><ul>");
    for (uint32_t i = 0; i < 2000 && vfs_readdir_entry(dir, i, de) == VFS_DIR_ENTRY; i++) {
        if (!strcmp(de->name, ".") || !strcmp(de->name, "..")) continue;
        ADD("<li><a href=\"");
        ADD(de->name);
        if (de->type == VFS_DIRECTORY) ADD("\\");
        ADD("\">");
        ADD(de->name);
        if (de->type == VFS_DIRECTORY) ADD("\\");
        ADD("</a></li>");
    }
    ADD("</ul></body></html>");
#undef ADD
    vfs_close(dir);
    kfree(de);
    page[o] = 0;
    int r = html_parse(d, page, o, 0);
    kfree(page);
    return r;
}

/* FarfaOS: the page's linked style sheets (<link rel="stylesheet">), fetched
 * in order and joined; NULL if none. A local page may link local sheets; a
 * remote page only remote ones (http:// or https://). */
#define BR_SHEETS_MAX   6
#define BR_SHEET_MAX    (256u * 1024u)
static uint32_t ms_since(uint64_t t0) { return (uint32_t)(app_now_ms() - t0); }

static char *fetch_sheets(struct browser *b, uint32_t gen, const char *base, const char *body, uint32_t len,
                          uint32_t *out_len)
{
    char (*href)[BR_URL_MAX] = kmalloc(BR_SHEETS_MAX * BR_URL_MAX);
    char *all = NULL;
    uint32_t n_all = 0;
    int n;
    *out_len = 0;
    if (!href) return NULL;
    n = html_find_stylesheets(body, len, (char *)href, BR_URL_MAX, BR_SHEETS_MAX);
    for (int i = 0; i < n; i++) {
        char u[BR_URL_MAX];
        char *txt = NULL;
        uint32_t tl = 0;
        struct http_response r;
        int have_r = 0;
        if (resolve(base, href[i], u, sizeof u)) continue;
        if (starts_ci(u, "file:")) {
            if (!starts_ci(base, "file:")) continue;
            int fe = read_file(u + 5, &txt, &tl);
            dt_net(b->dt, gen, "GET", "style", u, fe ? 0 : 200, fe, tl, 0);
            if (fe) continue;
        } else if (starts_ci(u, "http://") || starts_ci(u, "https://")) {
            uint64_t t0 = app_now_ms();
            int he = http_get_ex(u, &r, BR_SHEET_MAX, 10000, http_flags(u));
            dt_net(b->dt, gen, "GET", "style", u, he ? 0 : r.status, he, he ? 0 : r.body_len, ms_since(t0));
            if (he) continue;
            have_r = 1;
            if (r.status == 200) { txt = (char *)r.body; tl = r.body_len; }
        } else {
            continue;
        }
        if (txt && tl) {
            if (tl > BR_SHEET_MAX) tl = BR_SHEET_MAX;
            char *nb = kmalloc(n_all + tl + 2);
            if (nb) {
                if (all) memcpy(nb, all, n_all);
                memcpy(nb + n_all, txt, tl);
                n_all += tl;
                nb[n_all++] = '\n';
                nb[n_all] = 0;
                kfree(all);
                all = nb;
            }
        }
        if (have_r) http_response_free(&r);
        else kfree(txt);
    }
    kfree(href);
    *out_len = n_all;
    return all;
}

static int view_h(const struct browser *b);
static uint32_t fmt_u32(char *out, uint32_t cap, uint32_t v);
static void set_status(struct browser *b, const char *s);

/* ------------------------------------------------------------ form fields */

/* FarfaOS: <input>, <textarea>, <select>, <button> drawn on the page (light
 * theme, like a web page), edited through b->fedit while focused. */

#define FLD_BORDER  0xFF8A8A8Au
#define FLD_BG      0xFFFFFFFFu
#define FLD_TEXT    0xFF1A1A1Au
#define FLD_HINT    0xFF8A8A8Au
#define FLD_BTN     0xFFE8E8EAu
#define FLD_ACCENT  0xFF2563EBu

static int is_text_field(const struct html_field *f)
{
    return f->type == HFT_TEXT || f->type == HFT_PASSWORD || f->type == HFT_TEXTAREA;
}

static void fld_set_value(struct html_field *f, const char *v, uint32_t n)
{
    char *c = kmalloc(n + 1);
    if (!c) return;
    memcpy(c, v, n);
    c[n] = 0;
    kfree(f->value);
    f->value = c;
}

/* The field being typed into: keep its value in step with the editor. */
static void js_field(struct browser *b, int fi, int ev);   /* the page thread (below) */
static int js_form_send(struct browser *b, int via, int32_t button_node);
static int js_click(struct browser *b, int32_t node, const char *follow_url);

static void fld_sync(struct browser *b)
{
    if (b->ffocus < 0 || (uint32_t)b->ffocus >= b->doc.nfields) return;
    struct html_field *f = &b->doc.fields[b->ffocus];
    if (strlen(f->value) == b->fedit.len && !memcmp(f->value, b->fedit.text, b->fedit.len)) return;
    fld_set_value(f, b->fedit.text, b->fedit.len);
    js_field(b, b->ffocus, (f->listen & DOM_ON_INPUT) ? FJS_EV_INPUT : 0);
}

static void fld_focus(struct browser *b, int fi)
{
    if (b->ffocus == fi) return;
    fld_sync(b);
    b->ffocus = fi;
    if (fi >= 0) {
        app_field_set(&b->fedit, b->doc.fields[fi].value);
        b->fedit.focused = 1;
        b->addr.focused = 0;
        b->find.focused = 0;
    }
}

/* A single-line text of a field, clipped, with its caret if focused. */
static void fld_paint_line(app_canvas_t *pg, int32_t x, int32_t y, int32_t w, int32_t h, const char *text,
                           uint32_t len, int masked, uint32_t caret, int focused, const char *hint)
{
    char buf[512];
    uint32_t n = len < sizeof buf - 1 ? len : sizeof buf - 1;
    if (masked) for (uint32_t i = 0; i < n; i++) buf[i] = '*';
    else memcpy(buf, text, n);
    buf[n] = 0;
    app_canvas_t cl;
    if (app_canvas_sub(pg, x + 6, y, (uint32_t)(w > 12 ? w - 12 : 1), (uint32_t)h, &cl)) return;
    if (caret > n) caret = n;
    int cx = measure(buf, caret, 14, 0);
    int off = cx > w - 20 ? cx - (w - 20) : 0;
    int ty = (h - app_text_h(14, 0)) / 2;
    if (!n && hint && hint[0] && !focused) app_text(&cl, 0, ty, hint, 14, 0, FLD_HINT);
    else app_text(&cl, -off, ty, buf, 14, 0, FLD_TEXT);
    if (focused) app_fill(&cl, cx - off, 5, 1, h - 10, FLD_TEXT);
}

static void br_paint_field(app_canvas_t *pg, struct browser *b, const struct html_frag *fr, int32_t y)
{
    if (fr->img < 0 || (uint32_t)fr->img >= b->doc.nfields) return;
    struct html_field *f = &b->doc.fields[fr->img];
    int32_t x = fr->x, w = fr->w, h = fr->h - 4;
    y += 2;
    int focused = b->ffocus == fr->img;
    int hover = b->hover_field == fr->img;
    uint32_t border = focused ? FLD_ACCENT : FLD_BORDER;
    switch (f->type) {
    case HFT_CHECKBOX:
        app_round(pg, x, y, 18, 18, 4, f->checked ? FLD_ACCENT : border);
        if (!f->checked) app_round(pg, x + 1, y + 1, 16, 16, 3, FLD_BG);
        else {
            icon_bitmap_t *ic = icon_get_colored(ICON_CHECK, 16, 0xFFFFFFFFu);
            if (ic) icon_draw(&pg->s, ic, x + 1, y + 1);
        }
        return;
    case HFT_RADIO:
        app_round(pg, x, y, 18, 18, 9, f->checked ? FLD_ACCENT : border);
        app_round(pg, x + 2, y + 2, 14, 14, 7, FLD_BG);
        if (f->checked) app_round(pg, x + 5, y + 5, 8, 8, 4, FLD_ACCENT);
        return;
    case HFT_SUBMIT: case HFT_BUTTON: case HFT_RESET: case HFT_IMAGE: {
        uint32_t bg = f->disabled ? 0xFFF2F2F2u : hover ? 0xFFDADADEu : FLD_BTN;
        app_round(pg, x, y, w, h, 5, border);
        app_round(pg, x + 1, y + 1, w - 2, h - 2, 4, bg);
        int tw = measure(f->value, (uint32_t)strlen(f->value), 14, 0);
        app_text_fit(pg, x + (w - tw) / 2 > x + 6 ? x + (w - tw) / 2 : x + 6, y + (h - app_text_h(14, 0)) / 2,
                     w - 12, f->value, 14, 0, f->disabled ? FLD_HINT : FLD_TEXT);
        return;
    }
    case HFT_SELECT: {
        app_round(pg, x, y, w, h, 4, border);
        app_round(pg, x + 1, y + 1, w - 2, h - 2, 3, hover ? 0xFFF4F4F6u : FLD_BG);
        const char *lab = f->nopts && f->sel >= 0 && f->sel < f->nopts ? f->opt_label[f->sel] : "";
        app_text_fit(pg, x + 8, y + (h - app_text_h(14, 0)) / 2, w - 36, lab, 14, 0, FLD_TEXT);
        icon_bitmap_t *ic = icon_get_colored(ICON_CHEVRON_DOWN, 16, 0xFF555555u);
        if (ic) icon_draw(&pg->s, ic, x + w - 24, y + (h - 16) / 2);
        return;
    }
    case HFT_TEXTAREA: {
        app_round(pg, x, y, w, h, 4, border);
        app_round(pg, x + 1, y + 1, w - 2, h - 2, 3, f->disabled ? 0xFFF2F2F2u : FLD_BG);
        const char *t = focused ? b->fedit.text : f->value;
        uint32_t len = focused ? b->fedit.len : (uint32_t)strlen(f->value);
        app_canvas_t cl;
        if (app_canvas_sub(pg, x + 6, y + 4, (uint32_t)(w - 12), (uint32_t)(h - 8), &cl)) return;
        if (!len && f->placeholder[0] && !focused) { app_text(&cl, 0, 0, f->placeholder, 14, 0, FLD_HINT); return; }
        /* the lines, wrapped at the box width; the caret where it falls */
        int32_t ly = 0, lh = 18;
        uint32_t i = 0, caret = focused ? b->fedit.caret : 0xFFFFFFFFu;
        int32_t caret_x = 0, caret_y = 0;
        while (i <= len) {
            uint32_t s0 = i, last_fit = i;
            while (i < len && t[i] != '\n') {
                uint32_t nx = i + 1;
                while (nx < len && ((unsigned char)t[nx] & 0xC0) == 0x80) nx++;
                if (measure(t + s0, nx - s0, 14, 0) > w - 14 && i > s0) break;
                i = nx;
                last_fit = i;
            }
            (void)last_fit;
            char buf[512];
            uint32_t n = i - s0 < sizeof buf - 1 ? i - s0 : sizeof buf - 1;
            memcpy(buf, t + s0, n);
            buf[n] = 0;
            app_text(&cl, 0, ly, buf, 14, 0, FLD_TEXT);
            if (caret >= s0 && caret <= s0 + n) { caret_x = measure(buf, caret - s0, 14, 0); caret_y = ly; }
            ly += lh;
            if (i < len && t[i] == '\n') i++;
            else if (i >= len) break;
        }
        if (focused) app_fill(&cl, caret_x, caret_y + 1, 1, lh - 2, FLD_TEXT);
        return;
    }
    default: {
        app_round(pg, x, y, w, h, 4, border);
        app_round(pg, x + 1, y + 1, w - 2, h - 2, 3, f->disabled ? 0xFFF2F2F2u : FLD_BG);
        if (focused)
            fld_paint_line(pg, x, y, w, h, b->fedit.text, b->fedit.len, f->type == HFT_PASSWORD, b->fedit.caret, 1,
                           f->placeholder);
        else
            fld_paint_line(pg, x, y, w, h, f->value, (uint32_t)strlen(f->value), f->type == HFT_PASSWORD, 0, 0,
                           f->placeholder);
        return;
    }
    }
}

/* The field under a client point, or -1. */
static int field_at(struct browser *b, int32_t cx, int32_t cy)
{
    if (!b->have_doc || cy < BR_TOOL_H || cy >= BR_TOOL_H + view_h(b)) return -1;
    int32_t py = cy - BR_TOOL_H + b->scroll;
    for (uint32_t i = 0; i < b->doc.nfrags; i++) {
        const struct html_frag *f = &b->doc.frags[i];
        if (!(f->flags2 & HF2_FIELD)) continue;
        if (cx >= f->x && cx < f->x + f->w && py >= f->y && py < f->y + f->h) return f->img;
    }
    return -1;
}

static int field_frag(struct browser *b, int fi)
{
    for (uint32_t i = 0; i < b->doc.nfrags; i++)
        if ((b->doc.frags[i].flags2 & HF2_FIELD) && b->doc.frags[i].img == fi) return (int)i;
    return -1;
}

static void q_add(char *q, uint32_t cap, uint32_t *o, const char *name, const char *value)
{
    char enc[1024];
    if (*o && *o + 1 < cap) q[(*o)++] = '&';
    url_encode(name, enc, sizeof enc);
    for (const char *p = enc; *p && *o + 1 < cap; p++) q[(*o)++] = *p;
    if (*o + 1 < cap) q[(*o)++] = '=';
    url_encode(value, enc, sizeof enc);
    for (const char *p = enc; *p && *o + 1 < cap; p++) q[(*o)++] = *p;
    q[*o] = 0;
}

static void navigate_ex(struct browser *b, const char *url, int record, int user_typed, const char *post,
                        uint32_t post_len, int force_dl);

/* Send the form of field `via` (a submit button, or a text field on Enter). */
static void form_submit(struct browser *b, int via)
{
    const struct html_doc *d = &b->doc;
    if (via < 0 || (uint32_t)via >= d->nfields) return;
    fld_sync(b);
    int form = d->fields[via].form;
    if (form < 0 || (uint32_t)form >= d->nforms) {
        set_status(b, "Ce champ ne fait partie d'aucun formulaire.");
        return;
    }
    char *q = kmalloc(8192);
    if (!q) return;
    uint32_t o = 0;
    q[0] = 0;
    for (uint32_t i = 0; i < d->nfields; i++) {
        const struct html_field *f = &d->fields[i];
        if (f->form != form || f->disabled || !f->name[0]) continue;
        switch (f->type) {
        case HFT_CHECKBOX: case HFT_RADIO: if (f->checked) q_add(q, 8192, &o, f->name, f->value); break;
        case HFT_SELECT:
            if (f->nopts && f->sel >= 0 && f->sel < f->nopts) q_add(q, 8192, &o, f->name, f->opt_value[f->sel]);
            break;
        case HFT_SUBMIT: case HFT_IMAGE: if ((int)i == via) q_add(q, 8192, &o, f->name, f->value); break;
        case HFT_BUTTON: case HFT_RESET: break;
        default: q_add(q, 8192, &o, f->name, f->value); break;
        }
    }
    char act[BR_URL_MAX], u[BR_URL_MAX];
    const char *a = d->forms[form].action;
    if (!a[0]) copy_str(act, sizeof act, b->url);
    else if (resolve(b->url, a, act, sizeof act)) {
        kfree(q);
        set_status(b, "Adresse du formulaire refus\xc3\xa9" "e.");
        return;
    }
    if (d->forms[form].post) {
        if (starts_ci(act, "file:") || starts_ci(act, "about:")) { kfree(q); return; }
        set_status(b, "Envoi du formulaire\xe2\x80\xa6");
        navigate_ex(b, act, 1, 0, q, o, 0);
    } else {
        /* GET: the fields replace the address's query */
        uint32_t k = 0;
        while (act[k] && act[k] != '?' && act[k] != '#') k++;
        act[k] = 0;
        copy_str(u, sizeof u, act);
        uint32_t ul = (uint32_t)strlen(u);
        if (ul + 2 < sizeof u) { u[ul++] = '?'; u[ul] = 0; }
        copy_str(u + ul, sizeof u - ul, q);
        navigate_ex(b, u, 1, 0, NULL, 0, 0);
    }
    kfree(q);
}

static void form_reset(struct browser *b, int via)
{
    int form = b->doc.fields[via].form;
    for (uint32_t i = 0; i < b->doc.nfields; i++) {
        struct html_field *f = &b->doc.fields[i];
        if (f->form != form) continue;
        if (is_text_field(f)) fld_set_value(f, "", 0);
        if (f->type == HFT_CHECKBOX || f->type == HFT_RADIO) f->checked = 0;
        if (f->type == HFT_SELECT) f->sel = 0;
    }
    if (b->ffocus >= 0) app_field_set(&b->fedit, b->doc.fields[b->ffocus].value);
}

#define BM_OPT_BASE 300

/* A click on field fi. */
static void field_click(struct browser *b, int fi, int32_t cx)
{
    struct html_field *f = &b->doc.fields[fi];
    if (f->disabled) return;
    switch (f->type) {
    case HFT_CHECKBOX:
        fld_focus(b, -1);
        f->checked = !f->checked;
        js_field(b, fi, (f->listen & DOM_ON_CLICK) ? FJS_EV_CLICK : (f->listen & DOM_ON_CHANGE) ? FJS_EV_CHANGE : 0);
        break;
    case HFT_RADIO:
        fld_focus(b, -1);
        for (uint32_t i = 0; i < b->doc.nfields; i++) {
            struct html_field *o = &b->doc.fields[i];
            if (o->type == HFT_RADIO && o->form == f->form && !strcmp(o->name, f->name)) o->checked = 0;
        }
        f->checked = 1;
        for (uint32_t i = 0; i < b->doc.nfields; i++)
            if (b->doc.fields[i].type == HFT_RADIO && (int)i != fi && b->doc.fields[i].form == f->form &&
                !strcmp(b->doc.fields[i].name, f->name)) js_field(b, (int)i, 0);
        js_field(b, fi, (f->listen & DOM_ON_CLICK) ? FJS_EV_CLICK : (f->listen & DOM_ON_CHANGE) ? FJS_EV_CHANGE : 0);
        break;
    case HFT_SUBMIT: case HFT_IMAGE:
        fld_focus(b, -1);
        if (!js_form_send(b, fi, (f->listen & DOM_ON_CLICK) ? f->node : -1)) form_submit(b, fi);
        break;
    case HFT_BUTTON: fld_focus(b, -1); if (f->node >= 0) (void)js_click(b, f->node, NULL); break;
    case HFT_RESET: fld_focus(b, -1); form_reset(b, fi); break;
    case HFT_SELECT: {
        fld_focus(b, -1);
        int fr = field_frag(b, fi);
        if (fr < 0 || !f->nopts) break;
        app_menu_item_t it[APP_MENU_MAX];
        int n = 0;
        for (int k = 0; k < f->nopts && n < APP_MENU_MAX; k++)
            it[n++] = (app_menu_item_t){ f->opt_label[k], BM_OPT_BASE + k, 1, 0,
                                         k == f->sel ? APP_ICON(ICON_CHECK) : 0, NULL };
        b->menu_field = fi;
        const struct html_frag *g = &b->doc.frags[fr];
        app_menu_show(&b->menu, g->x, BR_TOOL_H + g->y + g->h - b->scroll, it, n,
                      (int32_t)wm_get_client_width(b->h), (int32_t)appwin_client_h(b->h));
        break;
    }
    case HFT_TEXT: case HFT_PASSWORD: case HFT_TEXTAREA: {
        int was = b->ffocus == fi;
        fld_focus(b, fi);
        int fr = field_frag(b, fi);
        if (fr >= 0 && f->type != HFT_TEXTAREA && was) app_field_click(&b->fedit, cx - b->doc.frags[fr].x - 6);
        break;
    }
    default: break;
    }
}

/* Keys for the focused field: 1 if used. */
static int field_key(struct browser *b, const appkey_t *k)
{
    struct html_field *f = &b->doc.fields[b->ffocus];
    if (k->code == AK_ESC) { fld_focus(b, -1); return 1; }
    if (k->code == AK_TAB) {                          /* the next text field */
        int from = b->ffocus;
        uint32_t n = b->doc.nfields;
        for (uint32_t s = 1; s <= n; s++) {
            uint32_t i = (uint32_t)(from + (int)((k->mods & AK_MOD_SHIFT) ? n - s : s)) % n;
            if (is_text_field(&b->doc.fields[i]) && !b->doc.fields[i].disabled && field_frag(b, (int)i) >= 0) {
                fld_focus(b, (int)i);
                return 1;
            }
        }
        return 1;
    }
    if (k->code == AK_ENTER) {
        if (f->type == HFT_TEXTAREA) {
            appkey_t nl = *k;
            nl.code = AK_CHAR;
            nl.ch = '\n';
            nl.mods = 0;
            if (b->fedit.len + 1 < APP_FIELD_MAX) {
                memmove(b->fedit.text + b->fedit.caret + 1, b->fedit.text + b->fedit.caret,
                        b->fedit.len - b->fedit.caret + 1);
                b->fedit.text[b->fedit.caret] = '\n';
                b->fedit.len++;
                b->fedit.caret++;
                b->fedit.has_sel = 0;
                b->fedit.select_all = 0;
            }
            (void)nl;
            fld_sync(b);
            return 1;
        }
        int via = b->ffocus;
        for (uint32_t i = 0; i < b->doc.nfields; i++)        /* the form's first submit button */
            if ((b->doc.fields[i].type == HFT_SUBMIT || b->doc.fields[i].type == HFT_IMAGE) &&
                b->doc.fields[i].form == f->form) { via = (int)i; break; }
        if (!js_form_send(b, via, -1)) form_submit(b, via);
        return 1;
    }
    int r = app_field_key(&b->fedit, k);
    if (r) fld_sync(b);
    if (r) return 1;
    /* the field keeps the editing keys even when they do nothing (no Back on
     * Backspace in an empty field); F5 and Ctrl shortcuts go on */
    if (k->code == AK_F5 || k->code == AK_F3 || k->code == AK_F10 || k->code == AK_F12) return 0;
    if (k->code == AK_CHAR && (k->mods & AK_MOD_CTRL)) return 0;
    return 1;
}

/* ---------------------------------------------------------------- downloads */

#define BR_DL_DIR  "C:\\Users\\Default\\Downloads"
#define BR_DL_MAX  (48u << 20)
#define BR_DL_H    36

static void fmt_bytes(uint64_t v, char *out, uint32_t cap)
{
    static const char *u[] = { "o", "Ko", "Mo", "Go" };
    int i = 0;
    uint64_t whole = v, frac = 0;
    while (whole >= 1024 && i < 3) { frac = (whole % 1024) * 10 / 1024; whole /= 1024; i++; }
    char t[32];
    uint32_t o = fmt_u32(t, sizeof t, (uint32_t)whole);
    if (i > 0 && whole < 100) { t[o++] = ','; t[o++] = (char)('0' + frac); }
    t[o++] = ' ';
    t[o] = 0;
    copy_str(out, cap, t);
    uint32_t l = (uint32_t)strlen(out);
    copy_str(out + l, cap - l, u[i]);
}

/* A file name for a download, from its address (and its type when the
 * address does not give one). */
static void dl_file_name(const char *url, const char *ct, char *out, uint32_t cap)
{
    const char *p = url, *last = NULL;
    const char *q = url;
    while (*q && *q != '?' && *q != '#') q++;
    for (const char *s = p; s < q; s++) if (*s == '/') last = s;
    char raw[256], dec[256];
    uint32_t n = 0;
    if (last && last + 1 < q) {
        for (const char *s = last + 1; s < q && n + 1 < sizeof raw; s++) raw[n++] = *s;
    }
    raw[n] = 0;
    url_decode(raw, dec, sizeof dec);
    uint32_t o = 0;
    for (const char *s = dec; *s && o + 1 < cap; s++) {
        char c = *s;
        if (c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' ||
            c == '|' || (unsigned char)c < 32) c = '_';
        out[o++] = c;
    }
    out[o] = 0;
    while (o && (out[o - 1] == '.' || out[o - 1] == ' ')) out[--o] = 0;
    if (!o || !strcmp(out, "_")) {
        copy_str(out, cap, "telechargement");
        o = (uint32_t)strlen(out);
    }
    int has_ext = 0;
    for (uint32_t i = 0; i < o; i++) if (out[i] == '.') has_ext = 1;
    if (!has_ext && ct) {
        static const struct { const char *ct, *ext; } m[] = {
            { "application/pdf", ".pdf" }, { "application/zip", ".zip" }, { "text/html", ".html" },
            { "text/plain", ".txt" }, { "image/png", ".png" }, { "image/jpeg", ".jpg" },
            { "image/gif", ".gif" }, { "application/json", ".json" }, { "text/css", ".css" },
        };
        for (unsigned i = 0; i < sizeof m / sizeof m[0]; i++)
            if (starts_ci(ct, m[i].ct)) { copy_str(out + o, cap - o, m[i].ext); break; }
    }
}

/* s[0..n) contains needle (lower case), case aside */
static int find_ci_n(const char *s, uint32_t n, const char *needle)
{
    uint32_t l = (uint32_t)strlen(needle);
    for (uint32_t i = 0; i + l <= n; i++) {
        uint32_t k = 0;
        while (k < l && (s[i + k] | (s[i + k] >= 'A' && s[i + k] <= 'Z' ? 32 : 0)) == needle[k]) k++;
        if (k == l) return 1;
    }
    return 0;
}

static void put_ref(struct browser *b);
/* ---------------------------------------------------------------- JavaScript */

/* FarfaOS: a page with scripts runs on its own thread (one per window, while
 * the page is shown): the thread owns the page's document tree and QuickJS
 * context (desktop/js.h). It draws the page (a new html_doc through b->done,
 * like a load) after the scripts and after each change, and takes the
 * user's actions from a small queue. Replies (follow a link, send a form,
 * go elsewhere, show a message) come back through b->jr. */

#define BR_JS_STACK    (1280u * 1024u)
#define BR_JS_START_MS 5000
#define BR_JS_CALL_MS  2000
#define BR_JS_RENDER_MS 80

enum { JM_CLICK = 1, JM_FIELD, JM_EVENT, JM_SUBMIT, JM_EVAL, JM_TREE };
struct br_jsmsg {
    uint8_t  type;
    uint8_t  ev;              /* JM_EVENT: FJS_EV_* */
    int8_t   checked;         /* JM_FIELD: -1 unchanged */
    int16_t  sel;             /* JM_FIELD: select index */
    int32_t  node;
    int32_t  node2;           /* JM_SUBMIT: the form's node */
    int32_t  field;           /* JM_SUBMIT: the button / field the form goes through */
    char    *str;             /* JM_CLICK: the link to follow if not prevented; JM_FIELD: the value */
};
#define BR_JSQ 64

struct br_js {
    struct browser *b;
    uint32_t gen;
    char     url[BR_URL_MAX];
    char    *html, *css;
    uint32_t len, css_len;
    int      status, tls;
    uint32_t cert;
    event_t  wake;
    struct br_jsmsg q[BR_JSQ];        /* under b->lock */
    int      nq;
    int      quit;
};

enum { JR_FOLLOW = 1, JR_SUBMIT, JR_NAV, JR_NEWWIN, JR_ALERT, JR_STATUS };

/* the browser side (compositor thread): post a message */
static void js_post(struct browser *b, const struct br_jsmsg *m)
{
    uint64_t irq;
    int ok = 0;
    spin_lock_irqsave(&b->lock, &irq);
    struct br_js *js = b->js;
    if (js && js->gen == b->gen && js->nq < BR_JSQ) { js->q[js->nq++] = *m; ok = 1; }
    spin_unlock_irqrestore(&b->lock, irq);
    if (ok) event_set(&js->wake);
    else kfree(m->str);
}

static int js_active(struct browser *b)
{
    uint64_t irq;
    spin_lock_irqsave(&b->lock, &irq);
    int on = b->js && b->js->gen == b->gen;
    spin_unlock_irqrestore(&b->lock, irq);
    return on;
}

static void js_reply(struct browser *b, int type, int32_t field, char *str)
{
    uint64_t irq;
    spin_lock_irqsave(&b->lock, &irq);
    if (b->njr < BR_JSR) {
        b->jr[b->njr].type = (uint8_t)type;
        b->jr[b->njr].field = field;
        b->jr[b->njr].str = str;
        b->njr++;
        str = NULL;
    }
    spin_unlock_irqrestore(&b->lock, irq);
    kfree(str);
    appwin_invalidate(b->h);
}

static char *dup_cstr(const char *s)
{
    uint32_t l = (uint32_t)strlen(s);
    char *c = kmalloc(l + 1);
    if (c) memcpy(c, s, l + 1);
    return c;
}

#define BR_SCRIPT_MAX (12u << 20)        /* as much as the JavaScript host takes */

/* <script src>: fetched for the page (a local page may use local scripts) */
static int js_fetch(void *user, const char *src, char **body, uint32_t *len)
{
    struct br_js *js = user;
    char u[BR_URL_MAX];
    *body = NULL;
    if (resolve(js->url, src, u, sizeof u)) return -EINVAL;
    if (starts_ci(u, "file:")) {
        if (!starts_ci(js->url, "file:")) return -EACCES;
        int fe = read_file(u + 5, body, len);
        dt_net(js->b->dt, js->gen, "GET", "script", u, fe ? 0 : 200, fe, fe ? 0 : *len, 0);
        return fe;
    }
    if (!starts_ci(u, "http://") && !starts_ci(u, "https://")) return -EINVAL;
    struct http_response r;
    uint64_t t0 = app_now_ms();
    int e = http_get_ex(u, &r, BR_SCRIPT_MAX, 30000, http_flags(u));
    if (e == -E2BIG) e = -EFBIG;
    dt_net(js->b->dt, js->gen, "GET", "script", u, e ? 0 : r.status, e, e ? 0 : r.body_len, ms_since(t0));
    if (e) return e;
    if (r.status != 200) { http_response_free(&r); return -ENOENT; }
    *body = (char *)r.body;
    *len = r.body_len;
    r.body = NULL;
    http_response_free(&r);
    return 0;
}

/* Draw the page again: its HTML through the layout engine, to the window. */
static void js_deliver(struct br_js *js, struct fjs_page *pg, int first)
{
    uint32_t len;
    char *h = fjs_page_render(pg, &len);
    if (!h && !first) return;
    if (!h) h = dom_serialize(fjs_page_dom(pg), &len);
    if (!h) return;
    struct br_result *res = kmalloc_zeroed(sizeof *res);
    if (!res) { kfree(h); return; }
    res->gen = js->gen;
    res->status = js->status;
    res->tls = js->tls;
    res->cert = js->cert;
    res->update = !first;
    res->js_errors = fjs_page_errors(pg);
    copy_str(res->final_url, sizeof res->final_url, js->url);
    res->err = html_parse_ex(&res->doc, h, len, 0, js->css, js->css_len);
    kfree(h);
    struct browser *b = js->b;
    uint64_t irq;
    spin_lock_irqsave(&b->lock, &irq);
    struct br_result *old = NULL;
    if (!b->closed && res->gen == b->gen) {
        old = b->done;
        if (old && !old->update) { res->update = 0; }      /* the first one is not drawn yet */
        b->done = res;
        res = NULL;
    }
    spin_unlock_irqrestore(&b->lock, irq);
    if (old) { html_free(&old->doc); kfree(old); }
    if (res) { html_free(&res->doc); kfree(res); }
    appwin_invalidate(b->h);
}

static void js_requests(struct br_js *js, struct fjs_page *pg)
{
    int nw = 0;
    char *s = fjs_page_take_nav(pg, &nw);
    if (s) js_reply(js->b, nw ? JR_NEWWIN : JR_NAV, -1, s);
    s = fjs_page_take_alert(pg);
    if (s) js_reply(js->b, JR_ALERT, -1, s);
    s = fjs_page_take_log(pg);
    if (s) {
        /* the console: to the developer tools and the kernel log, the last error to the status bar */
        struct devtools *dt = js->b->dt;
        char *line = s, *last_err = NULL;
        while (*line) {
            char *e = line;
            while (*e && *e != '\n') e++;
            char keep = *e;
            *e = 0;
            if (!strncmp(line, "\x01NET\t", 5)) {
                /* method, status, err, size, ms, url */
                char *f[6];
                int nf = 0;
                char *p = line + 5;
                while (nf < 6) {
                    f[nf++] = p;
                    if (nf == 6) break;
                    while (*p && *p != '\t') p++;
                    if (!*p) break;
                    *p++ = 0;
                }
                if (nf == 6) {
                    int st = 0, er = 0;
                    uint32_t sz = 0, ms = 0;
                    const char *q = f[1];
                    while (*q >= '0' && *q <= '9') st = st * 10 + (*q++ - '0');
                    q = f[2];
                    int neg = *q == '-';
                    if (neg) q++;
                    while (*q >= '0' && *q <= '9') er = er * 10 + (*q++ - '0');
                    if (neg) er = -er;
                    for (q = f[3]; *q >= '0' && *q <= '9'; q++) sz = sz * 10 + (uint32_t)(*q - '0');
                    for (q = f[4]; *q >= '0' && *q <= '9'; q++) ms = ms * 10 + (uint32_t)(*q - '0');
                    dt_net(dt, js->gen, f[0], "fetch", f[5], st, er, sz, ms);
                    if (er || st >= 400)
                        klog(LOG_INFO, "js", "[r\xc3\xa9seau] %d %d %s %s", (int64_t)st, (int64_t)er,
                             (const char *)f[0], (const char *)f[5]);     /* status first: a long URL is cut */
                }
            } else {
                int lvl = DT_LOG;
                const char *show = line;
                if (line[0] == '\x02') { lvl = DT_OUT; show = line + 1; }
                else if (!strncmp(line, "[erreur]", 8)) { lvl = DT_ERR; last_err = line; }
                else if (!strncmp(line, "[attention]", 11)) lvl = DT_WARN;
                else if (!strncmp(line, "[code]", 6)) lvl = DT_CODE;
                /* a message on several lines (a stack): one item per line, the next ones indented */
                const char *a = show;
                int first = 1;
                for (;;) {
                    const char *z = a;
                    while (*z && *z != '\x1f') z++;
                    if (first) dt_log(dt, js->gen, lvl, a, (uint32_t)(z - a));
                    else if (z > a) {
                        char cont[1024];
                        uint32_t n = (uint32_t)(z - a);
                        if (n > sizeof cont - 5) n = sizeof cont - 5;
                        memcpy(cont, "    ", 4);
                        memcpy(cont + 4, a, n);
                        dt_log(dt, js->gen, lvl == DT_ERR ? DT_CODE : lvl, cont, n + 4);
                    }
                    first = 0;
                    if (!*z) break;
                    a = z + 1;
                }
                for (char *c = line; *c; c++) if (*c == '\x1f') *c = '|';
                if (line[0] != '\x02') klog(LOG_INFO, "js", "%s", line);
            }
            if (!keep) break;
            line = e + 1;
        }
        if (last_err && !strstr(last_err, "<console>")) {     /* not what the user typed in F12 */
            char m[300];
            copy_str(m, sizeof m - 40, last_err);
            for (char *c = m; *c; c++) if (*c == '|') { *c = 0; break; }   /* the first line of a stack */
            uint32_t ml = (uint32_t)strlen(m);
            while (ml && m[ml - 1] == ' ') m[--ml] = 0;
            copy_str(m + ml, sizeof m - ml, " (F12 : console)");
            js_reply(js->b, JR_STATUS, -1, dup_cstr(m));
        }
        kfree(s);
    }
}

static void js_main(void *arg)
{
    struct br_js *js = arg;
    struct browser *b = js->b;
    struct fjs_page *pg = fjs_page_new(js->url, js->html, js->len, js_fetch, js);
    kfree(js->html);
    js->html = NULL;
    if (!pg) {
        klog(LOG_ERROR, "js", "page not made (memory?)");
    } else {
        fjs_page_start(pg, BR_JS_START_MS);
        js_requests(js, pg);
        js_deliver(js, pg, 1);
        uint64_t last_draw = fjs_now_ms();
        for (;;) {
            if (__atomic_load_n(&b->closed, __ATOMIC_ACQUIRE) || js->gen != __atomic_load_n(&b->gen, __ATOMIC_ACQUIRE))
                break;
            struct br_jsmsg m[BR_JSQ];
            int n = 0;
            uint64_t irq;
            spin_lock_irqsave(&b->lock, &irq);
            n = js->nq;
            memcpy(m, js->q, (size_t)n * sizeof m[0]);
            js->nq = 0;
            spin_unlock_irqrestore(&b->lock, irq);
            int acted = 0;
            for (int i = 0; i < n; i++) {
                struct br_jsmsg *x = &m[i];
                if (x->type == JM_FIELD) {
                    fjs_page_field(pg, x->node, x->str, x->checked, x->sel);
                } else if (x->type == JM_EVENT) {
                    (void)fjs_page_event(pg, x->ev, x->node, BR_JS_CALL_MS);
                    acted = 1;
                } else if (x->type == JM_CLICK) {
                    int prevented = fjs_page_event(pg, FJS_EV_CLICK, x->node, BR_JS_CALL_MS);
                    if (!prevented && x->str) { js_reply(b, JR_FOLLOW, -1, x->str); x->str = NULL; }
                    acted = 1;
                } else if (x->type == JM_SUBMIT) {
                    int prevented = x->node >= 0 && fjs_page_event(pg, FJS_EV_CLICK, x->node, BR_JS_CALL_MS);
                    if (!prevented && x->node2 >= 0)
                        prevented = fjs_page_event(pg, FJS_EV_SUBMIT, x->node2, BR_JS_CALL_MS);
                    if (!prevented) js_reply(b, JR_SUBMIT, x->field, NULL);
                    acted = 1;
                } else if (x->type == JM_EVAL) {
                    fjs_page_eval(pg, x->str, BR_JS_CALL_MS);
                    js_requests(js, pg);
                    acted = 1;
                } else if (x->type == JM_TREE) {
                    uint32_t tl = 0;
                    char *t = fjs_page_tree(pg, &tl);
                    if (t) dt_tree(b->dt, js->gen, t, tl);
                    appwin_invalidate(b->h);
                }
                kfree(x->str);
            }
            uint64_t next = 0;
            fjs_page_timers(pg, fjs_now_ms(), &next, BR_JS_CALL_MS);
            js_requests(js, pg);
            uint64_t now = fjs_now_ms();
            if (acted || now - last_draw >= BR_JS_RENDER_MS) {
                if (fjs_page_dom(pg)->dirty) { js_deliver(js, pg, 0); last_draw = now; }
            }
            uint32_t wait = 500;
            if (fjs_page_dom(pg)->dirty) wait = BR_JS_RENDER_MS;
            if (next) { uint64_t dt = next > now ? next - now : 1; if (dt < wait) wait = (uint32_t)dt; }
            (void)event_wait_timeout(&js->wake, wait);
        }
        fjs_page_free(pg);
    }
    /* the window may still point at us: unhook, drop what was queued */
    uint64_t irq;
    spin_lock_irqsave(&b->lock, &irq);
    if (b->js == js) b->js = NULL;
    for (int i = 0; i < js->nq; i++) kfree(js->q[i].str);
    js->nq = 0;
    spin_unlock_irqrestore(&b->lock, irq);
    kfree(js->css);
    kfree(js);
    put_ref(b);
}

/* A form control changed (value, ticked, chosen): the page's tree follows;
 * ev: an event to send then (FJS_EV_*, 0 none). */
static void js_field(struct browser *b, int fi, int ev)
{
    if (fi < 0 || (uint32_t)fi >= b->doc.nfields || b->doc.fields[fi].node < 0 || !js_active(b)) return;
    const struct html_field *f = &b->doc.fields[fi];
    struct br_jsmsg m;
    memset(&m, 0, sizeof m);
    m.type = JM_FIELD;
    m.node = f->node;
    m.checked = (f->type == HFT_CHECKBOX || f->type == HFT_RADIO) ? (int8_t)f->checked : -1;
    m.sel = f->sel;
    m.str = (f->type == HFT_CHECKBOX || f->type == HFT_RADIO || f->type == HFT_SELECT) ? NULL : dup_cstr(f->value);
    js_post(b, &m);
    if (ev) {
        memset(&m, 0, sizeof m);
        m.type = JM_EVENT;
        m.ev = (uint8_t)ev;
        m.node = f->node;
        js_post(b, &m);
    }
}

/* A click on an element a script listens to: 1 if the page thread got it
 * (it follows follow_url afterwards unless a script prevents it). */
static int js_click(struct browser *b, int32_t node, const char *follow_url)
{
    if (node < 0 || !js_active(b)) return 0;
    struct br_jsmsg m;
    memset(&m, 0, sizeof m);
    m.type = JM_CLICK;
    m.node = node;
    m.str = follow_url ? dup_cstr(follow_url) : NULL;
    js_post(b, &m);
    return 1;
}

/* Sending a form a script watches: 1 if the page thread decides. */
static int js_form_send(struct browser *b, int via, int32_t button_node)
{
    if (via < 0 || (uint32_t)via >= b->doc.nfields || !js_active(b)) return 0;
    int form = b->doc.fields[via].form;
    int32_t form_node = (form >= 0 && (uint32_t)form < b->doc.nforms && (b->doc.forms[form].listen & DOM_ON_SUBMIT))
                        ? b->doc.forms[form].node : -1;
    if (form < 0) return button_node >= 0 ? js_click(b, button_node, NULL) : 0;   /* a button outside forms */
    if (button_node < 0 && form_node < 0) return 0;
    struct br_jsmsg m;
    memset(&m, 0, sizeof m);
    m.type = JM_SUBMIT;
    m.node = button_node;
    m.node2 = form_node;
    m.field = via;
    js_post(b, &m);
    return 1;
}

/* fetch_main: a page with scripts goes to a page thread (0), else -1. */
static int js_start(struct browser *b, uint32_t gen, const struct br_result *res, const char *body, uint32_t len,
                    const char *css, uint32_t css_len)
{
    if (!b->js_enabled || !find_ci_n(body, len, "<script")) return -1;
    struct br_js *js = kmalloc_zeroed(sizeof *js);
    if (!js) return -1;
    js->b = b;
    js->gen = gen;
    copy_str(js->url, sizeof js->url, res->final_url);
    js->html = kmalloc(len + 1);
    js->css = css_len ? kmalloc(css_len + 1) : NULL;
    if (!js->html || (css_len && !js->css)) { kfree(js->html); kfree(js->css); kfree(js); return -1; }
    memcpy(js->html, body, len);
    js->html[len] = 0;
    js->len = len;
    if (css_len) { memcpy(js->css, css, css_len); js->css[css_len] = 0; js->css_len = css_len; }
    js->status = res->status;
    js->tls = res->tls;
    js->cert = res->cert;
    event_init(&js->wake, "browser-js", EVENT_AUTO_RESET, 0);
    uint64_t irq;
    spin_lock_irqsave(&b->lock, &irq);
    if (b->closed || gen != b->gen) {
        spin_unlock_irqrestore(&b->lock, irq);
        kfree(js->html); kfree(js->css); kfree(js);
        return 0;
    }
    struct br_js *old = b->js;
    b->js = js;
    spin_unlock_irqrestore(&b->lock, irq);
    if (old) event_set(&old->wake);                    /* it sees the new gen and ends */
    __atomic_add_fetch(&b->refs, 1, __ATOMIC_ACQ_REL);
    if (kthread_create_detached(js_main, js, BR_JS_STACK) < 0) {
        spin_lock_irqsave(&b->lock, &irq);
        if (b->js == js) b->js = NULL;
        spin_unlock_irqrestore(&b->lock, irq);
        __atomic_sub_fetch(&b->refs, 1, __ATOMIC_ACQ_REL);
        kfree(js->html); kfree(js->css); kfree(js);
        return -1;
    }
    return 0;
}

static void fetch_main(void *arg)
{
    struct br_req *rq = arg;
    struct browser *b = rq->b;
    struct br_result *res = kmalloc_zeroed(sizeof *res);
    if (!res) goto out;
    res->gen = rq->gen;
    copy_str(res->final_url, sizeof res->final_url, rq->url);
    int js_taken = 0;                         /* the page thread draws it */

    if (starts_ci(rq->url, "about:")) {
        res->err = make_home_page(&res->doc);
    } else if (starts_ci(rq->url, "file:") && !rq->allow_file) {
        /* Defense in depth (resolve() already refuses file: links from
         * remote pages): never read a local file for such a navigation. */
        res->err = -EACCES;
    } else if (starts_ci(rq->url, "file:")) {
        const char *path = rq->url + 5;
        char *body = NULL;
        uint32_t len = 0;
        if (ends_ci(path, "\\") || ends_ci(path, ":")) {
            res->err = dir_page(path, &res->doc);
        } else {
            res->err = read_file(path, &body, &len);
            dt_net(b->dt, rq->gen, "GET", "document", rq->url, res->err ? 0 : 200, res->err, res->err ? 0 : len, 0);
            if (res->err == -ENOENT) res->err = dir_page(path, &res->doc) ? -ENOENT : 0;
            else if (!res->err) {
                int plain = !(ends_ci(path, ".htm") || ends_ci(path, ".html") || ends_ci(path, ".xhtml"));
                if (!plain && html_is_latin1(NULL, body, len)) {
                    uint32_t ul;
                    char *u = html_latin1_to_utf8(body, len, &ul);
                    if (u) { kfree(body); body = u; len = ul; }
                }
                dt_source(b->dt, rq->gen, body, len);
                uint32_t cl = 0;
                char *css = plain ? NULL : fetch_sheets(b, rq->gen, rq->url, body, len, &cl);
                if (!plain && !js_start(b, rq->gen, res, body, len, css, cl)) js_taken = 1;
                else res->err = html_parse_ex(&res->doc, body, len, plain, css, cl);
                kfree(css);
            }
        }
        kfree(body);
    } else {
        struct http_response r;
        struct http_opts o;
        memset(&o, 0, sizeof o);
        o.progress = &b->dl_got;
        o.total = &b->dl_total;
        o.cancel = &b->dl_cancel;
        if (rq->post) { o.method = "POST"; o.body = rq->post; o.body_len = rq->post_len; }
        uint64_t t0 = app_now_ms();
        int e = http_request(rq->url, &o, &r, 48u << 20, rq->force_dl ? 600000 : 120000, http_flags(rq->url));
        if (e == -E2BIG) e = -EFBIG;
        dt_net(b->dt, rq->gen, rq->post ? "POST" : "GET", "document", rq->url, e ? 0 : r.status, e,
               e ? 0 : r.body_len, ms_since(t0));
        if (e) {
            klog(LOG_WARN, "browser", "%s: error %d", (const char *)rq->url, (uint64_t)(int64_t)e);
            res->err = e;
            if (e == -EKEYREJECTED) {
                res->cert = r.cert;
                copy_str(res->final_url, sizeof res->final_url, r.final_url);
            }
        } else {
            res->status = r.status;
            res->tls = r.tls;
            res->cert = r.cert;
            copy_str(res->final_url, sizeof res->final_url, r.final_url);
            const char *ct = r.content_type;
            int plain = ct[0] && !starts_ci(ct, "text/html") && !starts_ci(ct, "application/xhtml");
            int binary = ct[0] && !starts_ci(ct, "text/") && plain;
            int image = starts_ci(ct, "image/") && !starts_ci(ct, "image/svg");
            if (image && !rq->force_dl && r.status == 200) {
                /* an image on its own: a page that shows it */
                char page[BR_URL_MAX + 200];
                uint32_t po = 0;
                const char *p1 = "<html><body style=\"background:#202020\"><center><img src=\"";
                copy_str(page, sizeof page, p1);
                po = (uint32_t)strlen(page);
                for (const char *c = res->final_url; *c && po + 8 < sizeof page; c++) {
                    if (*c == '"') { memcpy(page + po, "%22", 3); po += 3; } else page[po++] = *c;
                }
                copy_str(page + po, sizeof page - po, "\"></center></body></html>");
                res->err = html_parse(&res->doc, page, (uint32_t)strlen(page), 0);
            } else if ((binary || rq->force_dl) && r.status == 200) {
                char name[160];
                dl_file_name(res->final_url, ct, name, sizeof name);
                (void)vfs_mkdir_listed(BR_DL_DIR);
                int w = fo_new_file_bytes(BR_DL_DIR, name, r.body, r.body_len, res->dl_name);
                res->download = w ? w : 1;
                res->dl_size = r.body_len;
                if (w) copy_str(res->dl_name, sizeof res->dl_name, name);
            } else if (binary) {
                res->err = -EINVAL;
            } else {
                char *body = (char *)r.body;
                uint32_t len = r.body_len;
                char *u = NULL;
                if (!plain && html_is_latin1(ct, body, len)) {
                    uint32_t ul;
                    u = html_latin1_to_utf8(body, len, &ul);
                    if (u) { body = u; len = ul; }
                }
                dt_source(b->dt, rq->gen, body, len);
                uint32_t cl = 0;
                char *css = plain ? NULL : fetch_sheets(b, rq->gen, res->final_url, body, len, &cl);
                if (!plain && !js_start(b, rq->gen, res, body, len, css, cl)) js_taken = 1;
                else res->err = html_parse_ex(&res->doc, body, len, plain, css, cl);
                kfree(css);
                kfree(u);
            }
            http_response_free(&r);
        }
    }
    if (js_taken) {
        html_free(&res->doc);
        kfree(res);
        goto out;
    }
    if (res->err && !res->download && rq->force_dl) {
        res->download = res->err;
        dl_file_name(rq->url, NULL, res->dl_name, sizeof res->dl_name);
        res->err = 0;
    }
    if (res->err) {
        int e = res->err;
        html_free(&res->doc);
        make_error_page(&res->doc, e == -EKEYREJECTED ? res->final_url : rq->url, e, res->status, res->cert);
    }

    uint64_t irq;
    spin_lock_irqsave(&b->lock, &irq);
    struct br_result *old = NULL;
    if (!b->closed && res->gen == b->gen) { old = b->done; b->done = res; res = NULL; }
    spin_unlock_irqrestore(&b->lock, irq);
    if (old) { html_free(&old->doc); kfree(old); }
    if (res) { html_free(&res->doc); kfree(res); }
    if (!__atomic_load_n(&b->closed, __ATOMIC_ACQUIRE)) appwin_invalidate(b->h);
out:
    kfree(rq->post);
    kfree(rq);
    put_ref(b);
}

static void set_status(struct browser *b, const char *s) { copy_str(b->status, sizeof b->status, s); }

/* user_typed: 1 when the user entered the address explicitly (address bar,
 * Back/Forward/Home buttons, launch argument). file: navigation is refused
 * unless user_typed or the page being left is local/built-in. */
static void navigate_ex(struct browser *b, const char *url, int record, int user_typed, const char *post,
                        uint32_t post_len, int force_dl)
{
    if (starts_ci(url, "about:certok?u=")) {      /* "Continuer quand meme" on a certificate warning */
        char real[BR_URL_MAX];
        url_decode(url + 15, real, sizeof real);
        /* only from the warning page for that very address: a page must not
         * be able to accept a certificate for the user with a link */
        if (!starts_ci(real, "https://") || strcmp(real, b->warn_url)) return;
        cert_allow(real);
        navigate_ex(b, real, 0, 1, NULL, 0, 0);
        return;
    }
    struct br_req *rq = kmalloc(sizeof *rq);
    if (!rq) return;
    rq->post = NULL;
    rq->post_len = 0;
    rq->force_dl = force_dl;
    if (post) {
        rq->post = kmalloc(post_len + 1);
        if (!rq->post) { kfree(rq); return; }
        memcpy(rq->post, post, post_len);
        rq->post[post_len] = 0;
        rq->post_len = post_len;
    }
    copy_str(b->dl_prev, sizeof b->dl_prev, b->url);
    b->dl_prev_recorded = 0;
    b->dl_got = 0;
    b->dl_total = -1;
    b->dl_cancel = 0;
    b->dl_seen = 0;
    if (b->ffocus >= 0) { fld_sync(b); b->ffocus = -1; }
    if (record && b->url[0] && strcmp(b->url, url)) {
        b->dl_prev_recorded = 1;
        if (b->nback == BR_HIST) { memmove(b->back[0], b->back[1], (BR_HIST - 1) * BR_URL_MAX); b->nback--; }
        memcpy(b->back[b->nback++], b->url, BR_URL_MAX);
        b->nfwd = 0;
    }
    rq->allow_file = user_typed ||
        !(starts_ci(b->url, "http://") || starts_ci(b->url, "https://"));
    copy_str(b->url, sizeof b->url, url);
    app_field_set(&b->addr, url);
    rq->b = b;
    rq->gen = __atomic_add_fetch(&b->gen, 1, __ATOMIC_ACQ_REL);
    dt_reset(b->dt, rq->gen);
    {
        uint64_t irq;
        spin_lock_irqsave(&b->lock, &irq);
        if (b->js) event_set(&b->js->wake);            /* the old page's thread ends */
        spin_unlock_irqrestore(&b->lock, irq);
    }
    copy_str(rq->url, sizeof rq->url, url);
    b->loading = 1;
    find_clear(b);          /* matches belong to the page being left */
    set_status(b, "Chargement\xe2\x80\xa6");
    __atomic_add_fetch(&b->refs, 1, __ATOMIC_ACQ_REL);
    if (kthread_create_detached(fetch_main, rq, 262144u) < 0) {
        __atomic_sub_fetch(&b->refs, 1, __ATOMIC_ACQ_REL);
        kfree(rq->post);
        kfree(rq);
        b->loading = 0;
        set_status(b, "Impossible de lancer le chargement.");
    }
    appwin_invalidate(b->h);
}

static void navigate(struct browser *b, const char *url, int record, int user_typed)
{
    navigate_ex(b, url, record, user_typed, NULL, 0, 0);
}

static void go_back(struct browser *b)
{
    if (!b->nback) return;
    if (b->nfwd < BR_HIST) memcpy(b->fwd[b->nfwd++], b->url, BR_URL_MAX);
    char u[BR_URL_MAX];
    memcpy(u, b->back[--b->nback], BR_URL_MAX);
    navigate(b, u, 0, 1);
}

static void go_fwd(struct browser *b)
{
    if (!b->nfwd) return;
    if (b->nback < BR_HIST) memcpy(b->back[b->nback++], b->url, BR_URL_MAX);
    char u[BR_URL_MAX];
    memcpy(u, b->fwd[--b->nfwd], BR_URL_MAX);
    navigate(b, u, 0, 1);
}

/* ------------------------------------------------------------------- paint */

static int view_h(const struct browser *b)
{
    int h = (int)appwin_client_h(b->h) - BR_TOOL_H - BR_STATUS_H;
    if (b->find_open) h -= BR_FIND_H;
    if (b->dl_bar) h -= 36;
    if (b->dev_open) h -= dt_height(b->dt, (int32_t)appwin_client_h(b->h));
    return h;
}

static void clamp_scroll(struct browser *b)
{
    int max = (b->have_doc ? b->doc.height : 0) - view_h(b);
    if (max < 0) max = 0;
    if (b->scroll > max) b->scroll = max;
    if (b->scroll < 0) b->scroll = 0;
}


/* ------------------------------------------------------------------ images */

/* FarfaOS: decoded <img> cache keyed by resolved absolute URL. Workers
 * fetch+decode+scale off the paint thread (fetch_main pattern); the
 * scaled copy is fitted inside the layout box for its URL. */
static struct br_img_ent *imgq_ensure(struct browser *b)
{
    if (!b->imgq)
        b->imgq = kmalloc_zeroed(sizeof(struct br_img_ent) * BR_IMG_MAX);
    return b->imgq;
}

/* Caller holds b->lock (img_find also used lock-free after ensure). */
static struct br_img_ent *img_find(struct browser *b, const char *url)
{
    int i;
    if (!b->imgq) return NULL;
    for (i = 0; i < BR_IMG_MAX; i++)
        if (b->imgq[i].url[0] && !strcmp(b->imgq[i].url, url)) return &b->imgq[i];
    return NULL;
}

/* Caller holds b->lock. Entry for url, re-tagged with the current page;
 * when missing, claim a slot: empty, else an idle one left by an earlier
 * page (failed ones first). An idle slot of the current page is never
 * taken: a page with more images than slots would otherwise evict and
 * re-download them in a loop. NULL if none. The evicted picture goes to
 * *drop, for the caller to free once the lock is released. */
static struct br_img_ent *img_slot(struct browser *b, const char *url, image_t *drop)
{
    struct br_img_ent *e = img_find(b, url);
    uint32_t gen = b->gen;
    int i;
    if (e) { e->gen = gen; return e; }
    if (!b->imgq) return NULL;
    for (i = 0; i < BR_IMG_MAX; i++)
        if (!b->imgq[i].busy && !b->imgq[i].url[0]) { e = &b->imgq[i]; break; }
    for (i = 0; i < BR_IMG_MAX && !e; i++)
        if (!b->imgq[i].busy && b->imgq[i].gen != gen && b->imgq[i].failed) e = &b->imgq[i];
    for (i = 0; i < BR_IMG_MAX && !e; i++)
        if (!b->imgq[i].busy && b->imgq[i].gen != gen) e = &b->imgq[i];
    if (!e) return NULL;
    *drop = e->img;
    memset(e, 0, sizeof *e);
    copy_str(e->url, sizeof e->url, url);
    e->gen = gen;
    return e;
}

/* Caller holds b->lock. Downloads in flight. */
static int img_busy_count(struct browser *b)
{
    int i, n = 0;
    for (i = 0; b->imgq && i < BR_IMG_MAX; i++) n += b->imgq[i].busy != 0;
    return n;
}

/* Resolve the doc's img idx against the current page URL (resolve()
 * already refuses file: targets from remote pages). 1 on success. */
static int img_resolve(struct browser *b, int16_t idx, char *out, uint32_t cap)
{
    if (idx < 0 || (uint32_t)idx >= b->doc.nimgs) return 0;
    if (!b->doc.imgs[idx] || !b->doc.imgs[idx][0]) return 0;       /* a <video> with no poster */
    return resolve(b->url, b->doc.imgs[idx], out, cap) == 0;
}

static int video_of(const struct browser *b, int16_t idx);

/* html_layout_ex callback: natural size if already decoded. */
static void br_img_size(void *user, int16_t idx, int32_t *w, int32_t *h)
{
    struct browser *b = user;
    char url[BR_URL_MAX];
    struct br_img_ent *e;
    uint64_t irq;
    *w = 0; *h = 0;
    if (b->doc.nvideos && video_of(b, idx) >= 0) return;           /* a <video>: its own size */
    if (!img_resolve(b, idx, url, sizeof url)) return;
    spin_lock_irqsave(&b->lock, &irq);
    e = img_find(b, url);
    if (e && e->nat_w > 0) { *w = e->nat_w; *h = e->nat_h; }
    spin_unlock_irqrestore(&b->lock, irq);
}

static void br_img_worker(void *arg)
{
    struct br_img_req *rq = arg;
    struct browser *b = rq->b;
    image_t raw, scaled, old;
    int have_scaled = 0, failed = 1;
    int32_t nat_w = 0, nat_h = 0;
    uint64_t irq;

    memset(&raw, 0, sizeof raw);
    memset(&scaled, 0, sizeof scaled);
    memset(&old, 0, sizeof old);
    if (starts_ci(rq->url, "file:")) {
        char *body = NULL;
        uint32_t blen = 0;
        if (read_file(rq->url + 5, &body, &blen) == 0) {
            if (image_load_mem(&raw, body, blen) == 0) failed = 0;
            kfree(body);
        }
    } else {
        struct http_response r;
        uint64_t t0 = app_now_ms();
        int he = http_get_ex(rq->url, &r, BR_BODY_MAX, 15000, http_flags(rq->url));
        if (he == -E2BIG) he = -EFBIG;
        dt_net(b->dt, rq->gen, "GET", "image", rq->url, he ? 0 : r.status, he, he ? 0 : r.body_len, ms_since(t0));
        if (he == 0) {
            if (r.status == 200 && r.body_len
                && image_load_mem(&raw, r.body, r.body_len) == 0)
                failed = 0;
            http_response_free(&r);
        }
    }
    if (!failed) {
        nat_w = (int32_t)raw.width;
        nat_h = (int32_t)raw.height;
        if (image_scale(&scaled, &raw, (uint32_t)rq->w, (uint32_t)rq->h,
                        IMAGE_FIT_FIT) == 0)
            have_scaled = 1;
        else
            failed = 1;
    }
    image_free(&raw);

    spin_lock_irqsave(&b->lock, &irq);
    {
        /* The entry this job marked busy (slots holding a busy entry are
         * never reused, so it is still there). Always clear busy, or the
         * slot would stay taken forever once the page changed. */
        struct br_img_ent *e = img_find(b, rq->url);
        if (e && e->busy) {
            e->busy = 0;
            if (!b->closed && rq->gen == b->gen) {
                e->failed = failed;
                e->nat_w = nat_w;
                e->nat_h = nat_h;
                e->want_w = rq->w;
                e->want_h = rq->h;
                if (!failed && have_scaled) {
                    old = e->img;             /* an earlier size, if any */
                    e->img = scaled;
                    have_scaled = 0;          /* the cache owns it now */
                }
            }
        }
        /* A download slot is free: relayout kicks the images still waiting. */
        __atomic_add_fetch(&b->img_gen, 1, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&b->lock, irq);
    image_free(&old);
    if (have_scaled) image_free(&scaled);
    if (!__atomic_load_n(&b->closed, __ATOMIC_ACQUIRE)) appwin_invalidate(b->h);
    kfree(rq);
    put_ref(b);
}

/* Ensure a fetch/decode/scale job for url at box (w,h). Paint thread. */
static void br_img_ensure(struct browser *b, const char *url, int32_t w, int32_t h)
{
    struct br_img_ent *e = NULL;
    struct br_img_req *rq;
    image_t drop;
    int start = 0;
    uint64_t irq;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (!imgq_ensure(b)) return;
    /* Allocated before taking the spinlock, and freed after it: the heap
     * is not called with the lock held. */
    rq = kmalloc(sizeof *rq);
    if (!rq) return;
    memset(rq, 0, sizeof *rq);
    memset(&drop, 0, sizeof drop);
    spin_lock_irqsave(&b->lock, &irq);
    if (!b->closed) {
        e = img_slot(b, url, &drop);
        if (e && !e->busy && !e->failed
            && !(e->img.pixels && e->want_w == w && e->want_h == h)
            && img_busy_count(b) < BR_IMG_PAR) {
            e->busy = 1;
            e->want_w = w;
            e->want_h = h;
            rq->b = b;
            rq->gen = b->gen;
            copy_str(rq->url, sizeof rq->url, url);
            rq->w = w;
            rq->h = h;
            __atomic_add_fetch(&b->refs, 1, __ATOMIC_ACQ_REL);
            start = 1;
        }
    }
    spin_unlock_irqrestore(&b->lock, irq);
    image_free(&drop);
    if (!start) { kfree(rq); return; }
    if (kthread_create_detached(br_img_worker, rq, 65536u) < 0) {
        /* The kernel task's thread table is small (THREAD_MAX) and a worker
         * that just ended may not be reaped yet: try again shortly (br_tick)
         * instead of leaving the image waiting for ever. */
        b->img_retry_ms = app_now_ms() + 300;
        spin_lock_irqsave(&b->lock, &irq);
        e = img_find(b, rq->url);
        if (e && e->want_w == rq->w && e->want_h == rq->h) e->busy = 0;
        spin_unlock_irqrestore(&b->lock, irq);
        kfree(rq);
        put_ref(b);
    }
}

/* Kick jobs for every image of the current doc (called after layout). */
static void br_img_kick_all(struct browser *b)
{
    uint32_t i;
    for (i = 0; i < b->doc.nfrags; i++) {
        const struct html_frag *f = &b->doc.frags[i];
        char url[BR_URL_MAX];
        if (!(f->flags & HF_IMAGE)) continue;
        if (img_resolve(b, f->img, url, sizeof url))
            br_img_ensure(b, url, f->w, f->h);
    }
}

/* Draw one image fragment: the scaled copy when ready (blitted under the
 * lock so eviction cannot free it mid-blit), else a placeholder box
 * with the alt text. */
/* ---- <video> (FarfaOS): downloaded whole, then played in its box (mplayer.c) ---- */

#define BR_VIDEO_MAX (128u << 20)          /* the largest video downloaded */
#define BR_VIDEO_BAR 4                     /* the progress line at the box's foot */

enum { BV_LOADING = 1, BV_READY, BV_FAILED };

struct br_video {
    struct mplayer mp;
    struct browser *b;
    int refs;                              /* the browser and the thread */
    int img;                               /* the box: image index in the page */
    char url[BR_URL_MAX];
    uint8_t *data;
    uint32_t len;
    volatile int state;                    /* BV_* */
    volatile uint32_t got;                 /* bytes downloaded */
    volatile int64_t total;                /* -1 unknown */
    volatile int cancel;
    char msg[120];
    volatile uint32_t box_w, box_h;        /* the box's size (paint) */
};

/* The video drawn as image idx, or -1. */
static int video_of(const struct browser *b, int16_t idx)
{
    for (uint32_t i = 0; i < b->doc.nvideos; i++)
        if (b->doc.videos[i].img == idx) return (int)i;
    return -1;
}

static void bv_put(struct br_video *v)
{
    if (__atomic_sub_fetch(&v->refs, 1, __ATOMIC_ACQ_REL) != 0) return;
    mplayer_free(&v->mp);
    kfree(v->data);
    kfree(v);
}

static long bv_read(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    struct br_video *v = ctx;
    if (off >= v->len) return 0;
    if (n > v->len - off) n = (uint32_t)(v->len - off);
    memcpy(buf, v->data + off, n);
    return n;
}

static void bv_size(void *u, uint32_t *w, uint32_t *h)
{
    struct br_video *v = u;
    *w = v->box_w;
    *h = v->box_h;
}

static void bv_repaint(void *u)
{
    struct br_video *v = u;
    if (!__atomic_load_n(&v->b->closed, __ATOMIC_ACQUIRE)) appwin_invalidate(v->b->h);
}

static void bv_main(void *arg)
{
    struct br_video *v = arg;
    struct browser *b = v->b;
    int e = 0;
    if (starts_ci(v->url, "file:")) {
        char *body = NULL;
        uint32_t len = 0;
        e = read_file(v->url + 5, &body, &len);
        if (!e) { v->data = (uint8_t *)body; v->len = len; }
    } else {
        struct http_opts o;
        memset(&o, 0, sizeof o);
        o.progress = &v->got;
        o.total = &v->total;
        o.cancel = &v->cancel;
        struct http_response r;
        uint64_t t0 = app_now_ms();
        uint32_t vgen = __atomic_load_n(&b->gen, __ATOMIC_ACQUIRE);
        e = http_request(v->url, &o, &r, BR_VIDEO_MAX, 60000, http_flags(v->url));
        dt_net(b->dt, vgen, "GET", "media", v->url, e ? 0 : r.status, e == -E2BIG ? -EFBIG : e, e ? 0 : r.body_len,
               ms_since(t0));
        if (!e && r.status != 200) {
            snprintf(v->msg, sizeof v->msg,
                     "La vid\xc3\xa9o n'a pas pu \xc3\xaatre t\xc3\xa9l\xc3\xa9" "charg\xc3\xa9" "e (erreur %d).",
                     r.status);
            http_response_free(&r);
            e = -ENOENT;
        } else if (!e) {
            v->data = r.body;
            v->len = r.body_len;
            r.body = NULL;
            http_response_free(&r);
        }
    }
    if (e && !v->msg[0])
        copy_str(v->msg, sizeof v->msg, e == -E2BIG ? "Vid\xc3\xa9o trop grande (plus de 128 Mo)."
                 : "La vid\xc3\xa9o n'a pas pu \xc3\xaatre t\xc3\xa9l\xc3\xa9" "charg\xc3\xa9" "e.");
    if (!e && !v->cancel) {
        if (media_open(&v->mp.m, bv_read, v, v->len) != 0) {
            copy_str(v->msg, sizeof v->msg, v->mp.m.error);
            e = -EINVAL;
        }
    }
    if (e || v->cancel) {
        v->state = BV_FAILED;
        bv_repaint(v);
        bv_put(v);
        put_ref(b);
        return;
    }
    v->mp.size = bv_size;
    v->mp.repaint = bv_repaint;
    v->mp.user = v;
    if (v->mp.m.has_audio) v->mp.stream = farfa_audio_open(v->mp.m.rate, v->mp.m.channels);
    v->mp.seek_ms = 0;
    if (!v->mp.quit) v->mp.playing = 1;
    if (v->mp.m.note[0]) copy_str(v->msg, sizeof v->msg, v->mp.m.note);
    v->state = BV_READY;
    bv_repaint(v);
    mplayer_run(&v->mp);
    bv_put(v);
    put_ref(b);
}

/* Stop the video playing (navigation, a closed window, another video). */
static void br_video_stop(struct browser *b)
{
    struct br_video *v = b->video;
    if (!v) return;
    b->video = NULL;
    v->cancel = 1;
    v->mp.quit = 1;
    v->mp.playing = 0;
    bv_put(v);
}

/* A click in video vi's box (x relative to it, h its height). */
static void br_video_click(struct browser *b, int vi, int32_t rx, int32_t ry, int32_t w, int32_t h)
{
    struct html_video *hv = &b->doc.videos[vi];
    struct br_video *v = b->video;
    if (v && v->img == hv->img && v->state != BV_FAILED) {
        if (v->state != BV_READY) return;                       /* still downloading */
        if (ry >= h - 14 && v->mp.m.duration_ms) {              /* the foot: go to that place */
            mplayer_seek(&v->mp, (int64_t)rx * v->mp.m.duration_ms / (w > 0 ? w : 1));
        } else {
            mplayer_toggle(&v->mp);
        }
        appwin_invalidate(b->h);
        return;
    }
    br_video_stop(b);
    if (!hv->src || !hv->src[0]) return;
    v = kmalloc_zeroed(sizeof *v);
    if (!v) return;
    mplayer_init(&v->mp);                                  /* here: a stop during the download stays */
    v->total = -1;
    v->b = b;
    v->img = hv->img;
    v->box_w = (uint32_t)w;
    v->box_h = (uint32_t)h;
    if (resolve(b->url, hv->src, v->url, sizeof v->url)) { kfree(v); return; }
    if (starts_ci(v->url, "file:") && !starts_ci(b->url, "file:")) { kfree(v); return; }   /* as for scripts */
    v->state = BV_LOADING;
    v->refs = 2;
    __atomic_add_fetch(&b->refs, 1, __ATOMIC_ACQ_REL);        /* the thread keeps the browser */
    b->video = v;
    if (kthread_create_detached(bv_main, v, 262144u) < 0) {
        b->video = NULL;
        v->refs = 1;
        bv_put(v);
        put_ref(b);
    }
    appwin_invalidate(b->h);
}

/* The video's box: its picture, else its poster or black, and a play button. */
static void br_paint_video(app_canvas_t *pg, struct browser *b, const struct html_frag *f, int32_t y, int vi)
{
    struct html_video *hv = &b->doc.videos[vi];
    struct br_video *v = b->video && b->video->img == hv->img ? b->video : NULL;
    int drawn = 0;
    app_fill(pg, f->x, y, f->w, f->h, 0xFF000000u);
    if (v) { v->box_w = f->w; v->box_h = f->h; }
    if (v && v->state == BV_READY && v->mp.m.has_video)
        drawn = mplayer_blit(&v->mp, &pg->s, f->x, y, f->w, f->h);
    if (!drawn) {                                               /* the poster */
        char url[BR_URL_MAX];
        uint64_t irq;
        if (img_resolve(b, f->img, url, sizeof url)) {
            spin_lock_irqsave(&b->lock, &irq);
            struct br_img_ent *e = img_find(b, url);
            if (e && !e->busy && !e->failed && e->img.pixels) {
                gfx_surface_t s;
                memset(&s, 0, sizeof s);
                s.pixels = e->img.pixels;
                s.width = e->img.width;
                s.height = e->img.height;
                s.stride = e->img.width;
                s.owner = GFX_BORROWED;
                s.storage = e->img.pixels;
                s.storage_width = e->img.width;
                s.storage_height = e->img.height;
                uint32_t iw = e->img.width < f->w ? e->img.width : f->w;
                uint32_t ih = e->img.height < f->h ? e->img.height : f->h;
                gfx_blit(&pg->s, f->x + (f->w - (int32_t)iw) / 2, y + (f->h - (int32_t)ih) / 2, &s, 0, 0, iw, ih);
            }
            spin_unlock_irqrestore(&b->lock, irq);
        }
    }
    int32_t cx = f->x + f->w / 2, cy = y + f->h / 2;
    char line[140];
    line[0] = 0;
    int playing = v && v->state == BV_READY && v->mp.playing;
    if (!playing) {                                             /* the play button */
        app_round(pg, cx - 32, cy - 32, 64, 64, 32, 0x60FFFFFFu);
        app_round(pg, cx - 30, cy - 30, 60, 60, 30, 0xD0101010u);
        for (int k = 0; k < 24; k++) {
            int wv = k < 12 ? k : 24 - k;
            app_fill(pg, cx - 8, cy - 12 + k, wv + 1, 1, 0xFFFFFFFFu);
        }
    }
    if (v && v->state == BV_LOADING) {
        uint32_t got = v->got;
        int64_t tot = v->total;
        if (tot > 0) snprintf(line, sizeof line, "Chargement de la vid\xc3\xa9o\xe2\x80\xa6 %u %%",
                              (uint32_t)((uint64_t)got * 100 / (uint64_t)tot));
        else snprintf(line, sizeof line, "Chargement de la vid\xc3\xa9o\xe2\x80\xa6 %u Ko", got / 1024);
    } else if (v && v->msg[0]) {
        copy_str(line, sizeof line, v->msg);
    } else if (!hv->src || !hv->src[0]) {
        copy_str(line, sizeof line, "Aucune vid\xc3\xa9o MP4 \xc3\xa0 lire ici.");
    }
    if (line[0]) {
        int tw = app_text_w(line, 13, 0);
        int32_t tx = cx - tw / 2;
        if (tx < f->x + 6) tx = f->x + 6;
        app_round(pg, tx - 6, cy + 38, tw + 12, 22, 6, 0xC0000000u);
        app_text_fit(pg, tx, cy + 41, (int32_t)f->w - 12, line, 13, 0, 0xFFFFFFFFu);
    }
    if (v && v->state == BV_READY && v->mp.m.duration_ms) {   /* where it is */
        int32_t fill = (int32_t)((uint64_t)v->mp.at_ms * f->w / v->mp.m.duration_ms);
        if (fill > f->w) fill = f->w;
        app_fill(pg, f->x, y + f->h - BR_VIDEO_BAR, f->w, BR_VIDEO_BAR, 0x80FFFFFFu);
        app_fill(pg, f->x, y + f->h - BR_VIDEO_BAR, fill, BR_VIDEO_BAR, 0xFFFF3B30u);
    }
}

/* A video's box under (cx, cy): its index, and the click relative to it. */
static int video_at(struct browser *b, int32_t cx, int32_t cy, int32_t *rx, int32_t *ry, int32_t *w, int32_t *h)
{
    if (!b->have_doc || !b->doc.nvideos || cy < BR_TOOL_H || cy >= BR_TOOL_H + view_h(b)) return -1;
    int32_t py = cy - BR_TOOL_H + b->scroll;
    for (uint32_t i = 0; i < b->doc.nfrags; i++) {
        struct html_frag *f = &b->doc.frags[i];
        if (!(f->flags & HF_IMAGE)) continue;
        if (cx < f->x || cx >= f->x + f->w || py < f->y || py >= f->y + f->h) continue;
        int vi = video_of(b, f->img);
        if (vi < 0) continue;
        *rx = cx - f->x; *ry = py - f->y; *w = f->w; *h = f->h;
        return vi;
    }
    return -1;
}

static void br_paint_img(app_canvas_t *pg, struct browser *b,
                         const struct html_frag *f, int32_t y)
{
    {
        int vi = b->doc.nvideos ? video_of(b, f->img) : -1;
        if (vi >= 0) { br_paint_video(pg, b, f, y, vi); return; }
    }
    char url[BR_URL_MAX];
    uint64_t irq;
    int have = 0;
    int ok;
    const char *alt = "image";

    ok = img_resolve(b, f->img, url, sizeof url);
    if (ok && f->img >= 0 && (uint32_t)f->img < b->doc.nimgs
        && b->doc.img_alts[f->img] && b->doc.img_alts[f->img][0])
        alt = b->doc.img_alts[f->img];

    spin_lock_irqsave(&b->lock, &irq);
    if (ok) {
        struct br_img_ent *e = img_find(b, url);
        if (e && !e->busy && !e->failed && e->img.pixels) {
            gfx_surface_t s;
            int32_t iw = (int32_t)e->img.width, ih = (int32_t)e->img.height;
            if (iw > f->w) iw = f->w;
            if (ih > f->h) ih = f->h;
            memset(&s, 0, sizeof s);
            s.pixels = e->img.pixels;
            s.width = e->img.width;
            s.height = e->img.height;
            s.stride = e->img.width;
            s.owner = GFX_BORROWED;
            s.storage = e->img.pixels;
            s.storage_width = e->img.width;
            s.storage_height = e->img.height;
            gfx_blit(&pg->s, f->x, y, &s, 0, 0, (uint32_t)iw, (uint32_t)ih);
            have = 1;
        }
    }
    spin_unlock_irqrestore(&b->lock, irq);
    if (have) return;

    app_fill(pg, f->x, y, f->w, f->h, 0xFFF0F0F0u);
    app_fill(pg, f->x, y, f->w, 1, 0xFFB9BDC4u);
    app_fill(pg, f->x, y + f->h - 1, f->w, 1, 0xFFB9BDC4u);
    if (f->w > 1) app_fill(pg, f->x, y, 1, f->h, 0xFFB9BDC4u);
    if (f->w > 1) app_fill(pg, f->x + f->w - 1, y, 1, f->h, 0xFFB9BDC4u);
    {
        int tw = app_text_w(alt, f->size, 0);
        int th = app_text_h(f->size, 0);
        int32_t tx = f->x + (f->w - tw) / 2;
        int32_t ty = y + (f->h - th) / 2;
        if (tx < f->x + 2) tx = f->x + 2;
        if (ty < y) ty = y;
        app_text_fit(pg, tx, ty, (int32_t)f->w - 4, alt, f->size, 0, PAGE_DIM);
    }
}

static void ensure_layout(struct browser *b)
{
    int32_t w = (int32_t)wm_get_client_width(b->h) - 14;
    int ig = __atomic_load_n(&b->img_gen, __ATOMIC_ACQUIRE);
    if (b->have_doc && (b->doc.width != w || b->layout_img_gen != ig)) {
        html_layout_ex(&b->doc, w, measure, br_img_size, b);
        b->layout_img_gen = ig;
        b->has_sel = 0;                 /* the fragments changed */
        find_clear(b);
        clamp_scroll(b);
        br_img_kick_all(b);          /* FarfaOS: fetch the page images */
    }
}

/* ------------------------------------------------------------------ find */

/* decimal v into out, returns the length */
static uint32_t fmt_u32(char *out, uint32_t cap, uint32_t v)
{
    char t[10];
    int n = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    uint32_t o = 0;
    while (n && o + 1 < cap) out[o++] = t[--n];
    out[o] = 0;
    return o;
}

static void find_clear(struct browser *b)
{
    kfree(b->fm_frag);
    kfree(b->fm_off);
    b->fm_frag = b->fm_off = NULL;
    b->nfm = b->fm_cap = 0;
    b->fm_cur = 0;
}

static int fold_eq(const char *a, const char *q, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        char x = a[i], y = q[i];
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
    }
    return 1;
}

/* Rebuild the match list for the current query. The comparison folds ASCII
 * case only (pool and query are both UTF-8, accented letters must match
 * exactly), and a match stays inside a single fragment -- fragments are
 * the wrapped lines, so a phrase split across lines is not found. */
static void find_recompute(struct browser *b)
{
    find_clear(b);
    uint32_t qlen = b->find.len;
    if (!qlen || !b->have_doc) return;
    const char *q = b->find.text;
    for (uint32_t i = 0; i < b->doc.nfrags; i++) {
        const struct html_frag *f = &b->doc.frags[i];
        if (f->len < qlen) continue;
        const char *hay = b->doc.pool + f->off;
        for (uint32_t o = 0; o + qlen <= f->len; o++) {
            if (!fold_eq(hay + o, q, qlen)) continue;
            if (b->nfm >= 8192) return;    /* display bound: stop counting */
            if (b->nfm == b->fm_cap) {
                uint32_t nc = b->fm_cap ? b->fm_cap * 2 : 64;
                uint32_t *nf = kmalloc(nc * sizeof *nf);
                uint32_t *no = kmalloc(nc * sizeof *no);
                if (!nf || !no) { kfree(nf); kfree(no); return; }
                if (b->nfm) {
                    memcpy(nf, b->fm_frag, b->nfm * sizeof *nf);
                    memcpy(no, b->fm_off, b->nfm * sizeof *no);
                }
                kfree(b->fm_frag);
                kfree(b->fm_off);
                b->fm_frag = nf;
                b->fm_off = no;
                b->fm_cap = nc;
            }
            b->fm_frag[b->nfm] = i;
            b->fm_off[b->nfm] = o;
            b->nfm++;
        }
    }
}

static void find_jump(struct browser *b)
{
    if (!b->nfm || !b->have_doc || b->fm_cur >= b->nfm) return;
    b->scroll = b->doc.frags[b->fm_frag[b->fm_cur]].y - view_h(b) / 3;
    clamp_scroll(b);
}

static void find_step(struct browser *b, int dir)
{
    if (!b->have_doc) return;
    if (!b->nfm) find_recompute(b);
    if (!b->nfm) return;
    b->fm_cur = (uint32_t)(((int64_t)b->fm_cur + dir + (int64_t)b->nfm) % (int64_t)b->nfm);
    find_jump(b);
}

static void find_open_bar(struct browser *b)
{
    b->find_open = 1;
    b->find.focused = 1;
    b->addr.focused = 0;
    if (b->find.len) {
        b->find.select_all = 1;
        find_recompute(b);
    }
}

static void find_close(struct browser *b)
{
    b->find_open = 0;
    b->find.focused = 0;
    find_clear(b);
}

/* geometry of the find bar, shared by paint and mouse */
static void find_layout(int W, int H, int32_t *fy, int32_t *fw, int32_t *btn_x)
{
    *fy = H - BR_STATUS_H - BR_FIND_H;
    *fw = W * 2 / 5;
    if (*fw > 340) *fw = 340;
    if (*fw < 120) *fw = 120;
    *btn_x = 12 + *fw + 12 + 84;
}

static void find_button(app_canvas_t *c, int32_t x, int32_t y, int32_t w,
                        const char *label, int on)
{
    app_round(c, x, y, w, 22, 4, on ? AW_CARD : AW_BG);
    app_frame(c, x, y, w, 22, AW_BORDER);
    app_text(c, x + 8, y + 4, label, 13, 0, on ? AW_TEXT : AW_TEXT3);
}

static void br_tick(int h, void *ctx)
{
    struct browser *b = ctx;
    uint64_t irq;
    spin_lock_irqsave(&b->lock, &irq);
    struct br_result *res = b->done;
    b->done = NULL;
    struct br_jsreply jr[BR_JSR];
    int njr = b->njr;
    memcpy(jr, b->jr, (size_t)njr * sizeof jr[0]);
    b->njr = 0;
    spin_unlock_irqrestore(&b->lock, irq);
    if (dt_drain(b->dt) && b->dev_open) appwin_invalidate(h);
    for (int i = 0; i < njr; i++) {
        switch (jr[i].type) {
        case JR_FOLLOW:
        case JR_NAV:
            if (jr[i].str && !strcmp(jr[i].str, "about:back")) go_back(b);
            else if (jr[i].str) navigate(b, jr[i].str, 1, 0);
            break;
        case JR_NEWWIN: if (jr[i].str && (starts_ci(jr[i].str, "http://") || starts_ci(jr[i].str, "https://")))
                            browser_open(jr[i].str);
                        break;
        case JR_SUBMIT:
            if (b->have_doc && jr[i].field >= 0 && (uint32_t)jr[i].field < b->doc.nfields) form_submit(b, jr[i].field);
            break;
        case JR_ALERT:
            app_dialog_show(&b->dlg, 1, "Message de la page", jr[i].str ? jr[i].str : "", NULL, "OK", 0);
            break;
        case JR_STATUS:
            if (jr[i].str) set_status(b, jr[i].str);
            break;
        default: break;
        }
        kfree(jr[i].str);
        appwin_invalidate(h);
    }
    if (b->img_retry_ms) {
        if (app_now_ms() >= b->img_retry_ms) {
            b->img_retry_ms = 0;
            __atomic_add_fetch(&b->img_gen, 1, __ATOMIC_RELEASE);  /* relayout kicks them */
            appwin_invalidate(h);
        } else {
            wm_mark_dirty_internal();     /* keep the frames (and this tick) coming */
        }
    }
    if (!res) {
        if (b->loading && b->dl_got != b->dl_seen) {            /* receiving: show the progress */
            if (app_now_ms() - b->dl_paint_ms > 200) {
                b->dl_seen = b->dl_got;
                b->dl_paint_ms = app_now_ms();
                appwin_invalidate(h);
            } else {
                wm_mark_dirty_internal();
            }
        } else if (b->loading) {
            wm_mark_dirty_internal();
        }
        return;
    }
    if (res->download) {
        /* a file was saved: the page stays, the address goes back to it */
        b->loading = 0;
        if (b->dl_prev_recorded && b->nback > 0) b->nback--;
        copy_str(b->url, sizeof b->url, b->dl_prev);
        if (!b->addr.focused) app_field_set(&b->addr, b->url);
        b->dl_bar = res->download > 0 ? 1 : -1;
        copy_str(b->dl_name, sizeof b->dl_name, res->dl_name);
        b->dl_size = res->dl_size;
        if (res->download > 0) {
            char p[260];
            snprintf(p, sizeof p, "C:\\Users\\Default\\Downloads\\%s", res->dl_name);
            (void)farfa_notify(FI_F_DL, "Navigateur",
                               "T\xc3\xa9l\xc3\xa9" "chargement termin\xc3\xa9", res->dl_name, p, 0);
        } else {
            (void)farfa_notify(FI_WEB, "Navigateur", "Le t\xc3\xa9l\xc3\xa9" "chargement a \xc3\xa9" "chou\xc3\xa9",
                               res->dl_name, NULL, 0);
        }
        if (res->download > 0) set_status(b, "T\xc3\xa9l\xc3\xa9" "chargement termin\xc3\xa9.");
        else if (res->download == -EFBIG) set_status(b, "Fichier trop gros (48 Mo au plus).");
        else set_status(b, "Le t\xc3\xa9l\xc3\xa9" "chargement a \xc3\xa9" "chou\xc3\xa9.");
        html_free(&res->doc);
        kfree(res);
        clamp_scroll(b);
        appwin_invalidate(h);
        return;
    }
    if (res->update && b->have_doc) {
        /* a script changed the page: the same page, drawn again */
        int keep_focus = b->ffocus >= 0 && (uint32_t)b->ffocus < res->doc.nfields &&
                         b->doc.nfields == res->doc.nfields;
        if (b->video) {                               /* a video playing stays if the page still has it */
            int keep = 0;
            for (uint32_t i = 0; i < res->doc.nvideos; i++)
                if (res->doc.videos[i].img == b->video->img) keep = 1;
            if (!keep) br_video_stop(b);
        }
        html_free(&b->doc);
        memcpy(&b->doc, &res->doc, sizeof b->doc);
        b->doc.width = -1;
        b->has_sel = 0;
        b->hover_link = -1;
        b->hover_field = -1;
        if (keep_focus) fld_set_value(&b->doc.fields[b->ffocus], b->fedit.text, b->fedit.len);
        else b->ffocus = -1;
        find_clear(b);
        if (b->find.len) find_recompute(b);
        if (b->doc.title[0]) {
            char title[WM_TITLE_MAX];
            copy_str(title, 40, b->doc.title);
            uint32_t l = (uint32_t)strlen(title);
            copy_str(title + l, sizeof title - l, " - Navigateur");
            wm_set_title(h, title);
        }
        kfree(res);
        appwin_invalidate(h);
        return;
    }
    b->has_sel = 0;
    b->selecting = 0;
    b->menu.open = 0;   /* a finished load closes any open menu */
    b->ffocus = -1;
    b->hover_field = -1;
    br_video_stop(b);
    if (b->have_doc) html_free(&b->doc);
    memcpy(&b->doc, &res->doc, sizeof b->doc);
    b->have_doc = 1;
    b->doc.width = -1;
    b->scroll = 0;
    b->loading = 0;
    copy_str(b->url, sizeof b->url, res->final_url);
    b->secure = !res->err && res->tls;
    b->cert = res->cert;
    if (res->err == -EKEYREJECTED) copy_str(b->warn_url, sizeof b->warn_url, res->final_url);
    else b->warn_url[0] = 0;
    find_clear(b);                        /* matches of the previous page */
    if (b->find.len) find_recompute(b);   /* keep an open search alive */
    if (!res->err) br_hist_record(b->url, b->doc.title);
    if (!b->addr.focused) app_field_set(&b->addr, b->url);
    char title[WM_TITLE_MAX];
    if (b->doc.title[0]) {
        copy_str(title, 40, b->doc.title);
        uint32_t l = (uint32_t)strlen(title);
        copy_str(title + l, sizeof title - l, " - Navigateur");
    } else {
        copy_str(title, sizeof title, "Navigateur");
    }
    wm_set_title(h, title);
    const char *st;
    if (res->err == -EKEYREJECTED) st = "Certificat refus\xc3\xa9.";
    else if (res->err) st = "Erreur de chargement.";
    else if (!b->secure) st = "Termin\xc3\xa9";
    else if (b->cert & TLS_CERT_BAD)
        st = "Termin\xc3\xa9 \xe2\x80\x94 ATTENTION : certificat non valable, accept\xc3\xa9 "
             "\xc3\xa0 votre demande (site non authentifi\xc3\xa9)";
    else if (b->cert & TLS_CERT_NOCLOCK)
        st = "Termin\xc3\xa9 \xe2\x80\x94 connexion s\xc3\xa9" "curis\xc3\xa9" "e ; "
             "horloge non r\xc3\xa9gl\xc3\xa9" "e : dates du certificat non v\xc3\xa9rifi\xc3\xa9" "es";
    else st = "Termin\xc3\xa9 \xe2\x80\x94 connexion s\xc3\xa9" "curis\xc3\xa9" "e (HTTPS, certificat valable)";
    set_status(b, st);
    if (res->js_errors && !res->err) {
        char m[120];
        uint32_t o = fmt_u32(m, sizeof m, res->js_errors);
        copy_str(m + o, sizeof m - o, res->js_errors > 1 ? " erreurs JavaScript sur cette page (F12 pour les voir)." :
                                                         " erreur JavaScript sur cette page (F12 pour la voir).");
        set_status(b, m);
    }
    kfree(res);
    appwin_invalidate(h);
}

/* ------------------------------------------------------------- selection */

/* 1 if (f1,o1) comes before (f2,o2) in reading order */
static int pos_before(uint32_t f1, uint32_t o1, uint32_t f2, uint32_t o2)
{
    return f1 < f2 || (f1 == f2 && o1 < o2);
}

static void sel_range(const struct browser *b, uint32_t *f1, uint32_t *o1, uint32_t *f2, uint32_t *o2)
{
    if (pos_before(b->sb_f, b->sb_o, b->sa_f, b->sa_o)) {
        *f1 = b->sb_f; *o1 = b->sb_o; *f2 = b->sa_f; *o2 = b->sa_o;
    } else {
        *f1 = b->sa_f; *o1 = b->sa_o; *f2 = b->sb_f; *o2 = b->sb_o;
    }
}

/* The byte in fragment f under page x. */
static uint32_t frag_offset(const struct browser *b, const struct html_frag *f, int32_t x)
{
    const char *t = b->doc.pool + f->off;
    uint32_t i = 0;
    while (i < f->len) {
        uint32_t n = i + 1;
        while (n < f->len && ((unsigned char)t[n] & 0xC0) == 0x80) n++;
        int wi = measure(t, i, f->size, f->flags), wn = measure(t, n, f->size, f->flags);
        if (f->x + (wi + wn) / 2 > x) break;
        i = n;
    }
    return i;
}

/* The text position under a page point (page coordinates). */
static void pos_at(const struct browser *b, int32_t px, int32_t py, uint32_t *fo, uint32_t *oo)
{
    uint32_t n = b->doc.nfrags;
    *fo = 0; *oo = 0;
    if (!n) return;
    int32_t best = -1;
    for (uint32_t i = 0; i < n; i++) {
        const struct html_frag *f = &b->doc.frags[i];
        if (f->flags & HF_RULE) continue;
        if (py < f->y) {                        /* above this line: its start (or the end before) */
            if (best < 0) { *fo = i; *oo = 0; return; }
            break;
        }
        if (py < f->y + f->h) {                 /* on this line */
            if (px < f->x) { if (best < 0 || b->doc.frags[best].y != f->y) { *fo = i; *oo = 0; return; } break; }
            best = (int32_t)i;
            if (px < f->x + f->w) { *fo = i; *oo = frag_offset(b, f, px); return; }
            continue;
        }
        best = (int32_t)i;
    }
    if (best >= 0) { *fo = (uint32_t)best; *oo = b->doc.frags[best].len; }
}

/* The selected text (heap, NUL-terminated); line breaks where lines change. */
static char *sel_text(const struct browser *b, uint32_t *out_len)
{
    uint32_t f1, o1, f2, o2;
    sel_range(b, &f1, &o1, &f2, &o2);
    uint32_t cap = 64;
    for (uint32_t i = f1; i <= f2 && i < b->doc.nfrags; i++) cap += b->doc.frags[i].len + 2;
    char *t = kmalloc(cap);
    if (!t) return NULL;
    uint32_t o = 0;
    for (uint32_t i = f1; i <= f2 && i < b->doc.nfrags; i++) {
        const struct html_frag *f = &b->doc.frags[i];
        if (f->flags & HF_RULE) continue;
        uint32_t s0 = i == f1 ? o1 : 0, s1 = i == f2 ? o2 : f->len;
        if (s1 > f->len) s1 = f->len;
        if (i > f1 && f->y > b->doc.frags[i - 1].y) {
            while (o && t[o - 1] == ' ') o--;
            t[o++] = '\n';
        }
        if (s1 > s0) { memcpy(t + o, b->doc.pool + f->off + s0, s1 - s0); o += s1 - s0; }
    }
    t[o] = 0;
    *out_len = o;
    return t;
}

static int copy_selection(struct browser *b)
{
    if (!b->has_sel || !b->have_doc) return 0;
    uint32_t n;
    char *t = sel_text(b, &n);
    if (!t) return 0;
    if (n) clipboard_set_text(t, n);
    kfree(t);
    if (n) set_status(b, "Texte copi\xc3\xa9.");
    return n != 0;
}

/* A CSS box: background (rounded corners), then its borders. */
static void br_paint_box(app_canvas_t *pg, struct browser *b, const struct html_frag *f, int32_t y, uint32_t fg)
{
    const struct html_box *bx = f->img >= 0 && (uint32_t)f->img < b->doc.nboxes ? &b->doc.boxes[f->img] : NULL;
    uint32_t bc = bx && bx->bcolor ? bx->bcolor : (fg & 0x00FFFFFFu) | 0x60000000u;
    int r = bx ? bx->radius : 0;
    if (r * 2 > f->h) r = f->h / 2;
    if (r * 2 > f->w) r = f->w / 2;
    int uniform = bx && bx->bt && bx->bt == bx->br && bx->bt == bx->bb && bx->bt == bx->bl;
    if (r > 0 && uniform) {
        app_round(pg, f->x, y, f->w, f->h, (uint32_t)r, bc);
        int t = bx->bt;
        uint32_t inner = f->bg ? f->bg : (b->doc.page_bg ? b->doc.page_bg : PAGE_BG);
        app_round(pg, f->x + t, y + t, f->w - 2 * t, f->h - 2 * t, (uint32_t)(r > t ? r - t : 0), inner);
        return;
    }
    if (f->bg) {
        if (r > 0) app_round(pg, f->x, y, f->w, f->h, (uint32_t)r, f->bg);
        else app_fill(pg, f->x, y, f->w, f->h, f->bg);
    }
    if (!bx) return;
    if (bx->bt) app_fill(pg, f->x, y, f->w, bx->bt, bc);
    if (bx->bb) app_fill(pg, f->x, y + f->h - bx->bb, f->w, bx->bb, bc);
    if (bx->bl) app_fill(pg, f->x, y, bx->bl, f->h, bc);
    if (bx->br) app_fill(pg, f->x + f->w - bx->br, y, bx->br, f->h, bc);
}

static void br_paint(int h, void *ctx)
{
    struct browser *b = ctx;
    app_canvas_t c;
    if (app_canvas(h, &c)) return;
    int W = (int)c.w, H = (int)c.h;
    ensure_layout(b);

    /* page */
    app_canvas_t pg;
    int vh = view_h(b);
    uint32_t page_bg = b->have_doc && b->doc.page_bg ? b->doc.page_bg : PAGE_BG;
    uint32_t page_fg = b->have_doc && b->doc.page_fg ? b->doc.page_fg : PAGE_TEXT;
    app_fill(&c, 0, BR_TOOL_H, W, vh, page_bg);
    if (b->have_doc && !app_canvas_sub(&c, 0, BR_TOOL_H, (uint32_t)W, (uint32_t)(vh > 1 ? vh : 1), &pg)) {
        char buf[1024];
        uint32_t fm_i = 0;   /* matches are sorted like the fragments */
        for (uint32_t i = 0; i < b->doc.nfrags; i++) {
            struct html_frag *f = &b->doc.frags[i];
            while (fm_i < b->nfm && b->fm_frag[fm_i] < i) fm_i++;
            int32_t y = f->y - b->scroll;
            if (y + f->h < 0 || y > vh) continue;
            if (f->flags2 & HF2_BOX) { br_paint_box(&pg, b, f, y, page_fg); continue; }
            if (f->flags2 & HF2_FIELD) { br_paint_field(&pg, b, f, y); continue; }
            if (f->flags & HF_RULE) { app_fill(&pg, f->x, y, f->w, 1, PAGE_RULE); continue; }
            if (f->flags & HF_IMAGE) { br_paint_img(&pg, b, f, y); continue; }
            uint32_t len = f->len < sizeof buf - 1 ? f->len : sizeof buf - 1;
            memcpy(buf, b->doc.pool + f->off, len);
            buf[len] = 0;
            if (f->bg) app_fill(&pg, f->x, y, f->w, f->h, f->bg);          /* CSS background */
            if (b->has_sel) {
                uint32_t f1, o1, f2, o2;
                sel_range(b, &f1, &o1, &f2, &o2);
                if (i >= f1 && i <= f2) {
                    uint32_t s0 = i == f1 ? o1 : 0, s1 = i == f2 ? o2 : f->len;
                    if (s1 > f->len) s1 = f->len;
                    if (s1 > s0) {
                        int xa = measure(buf, s0, f->size, f->flags), xb = measure(buf, s1, f->size, f->flags);
                        app_fill(&pg, f->x + xa, y, xb - xa, f->h, 0xFFB3D7FFu);
                    }
                }
            }
            if (fm_i < b->nfm && b->fm_frag[fm_i] == i && b->find.len) {
                for (uint32_t m = fm_i; m < b->nfm && b->fm_frag[m] == i; m++) {
                    uint32_t s0 = b->fm_off[m], s1 = s0 + b->find.len;
                    if (s1 > f->len) s1 = f->len;
                    if (s1 > s0) {
                        int xa = measure(buf, s0, f->size, f->flags);
                        int xb = measure(buf, s1, f->size, f->flags);
                        app_fill(&pg, f->x + xa, y, xb - xa, f->h,
                                 m == b->fm_cur ? 0xFFFFC866u : 0xFFFFFF9Cu);
                    }
                }
            }
            uint32_t col = f->color ? f->color :
                           (f->flags & HF_LINK) ? PAGE_LINK : (f->flags & (HF_DIM | HF_MARK)) ? PAGE_DIM : page_fg;
            int af = ((f->flags & HF_BOLD) ? AF_BOLD : 0) | ((f->flags & HF_MONO) ? AF_MONO : 0);
            int ty = y + f->h - app_text_h(f->size, af) - 2;
            app_text(&pg, f->x, ty, buf, f->size, af, col);
            {
                int lead = 0;
                while (lead < (int)len && buf[lead] == ' ') lead++;
                int sw = lead ? measure(buf, (uint32_t)lead, f->size, f->flags) : 0;
                if ((f->flags & HF_LINK) && !(f->flags2 & HF2_NOUNDER))
                    app_fill(&pg, f->x + sw, y + f->h - 3, f->w - sw, 1,
                             f->link == b->hover_link ? col : ((col & 0x00FFFFFFu) | 0x80000000u));
                else if (f->flags2 & HF2_UNDER)
                    app_fill(&pg, f->x + sw, y + f->h - 3, f->w - sw, 1, col);
                if (f->flags2 & HF2_STRIKE)
                    app_fill(&pg, f->x + sw, ty + app_text_h(f->size, af) * 3 / 5, f->w - sw, 1, col);
            }
        }
        int ch = b->doc.height;
        if (ch > vh && vh > 20) {
            int th = vh * vh / ch;
            if (th < 24) th = 24;
            int ty = (vh - th) * b->scroll / (ch - vh);
            app_round(&pg, W - 10, ty + 2, 6, th - 4, 3, 0x60000000u);
        }
    }
    if (b->loading) {
        if (b->dl_total > 0) {
            int64_t pw = (int64_t)W * b->dl_got / b->dl_total;
            app_fill(&c, 0, BR_TOOL_H, W, 3, 0x40FFFFFFu);
            app_fill(&c, 0, BR_TOOL_H, (int32_t)(pw > W ? W : pw), 3, AW_ACCENT);
        } else {
            app_fill(&c, 0, BR_TOOL_H, W, 2, AW_ACCENT);
        }
    }

    if (b->dev_open) dt_paint(b->dt, &c, 0, BR_TOOL_H + vh, W, dt_height(b->dt, H));

    /* toolbar */
    app_fill(&c, 0, 0, W, BR_TOOL_H, AW_SIDE);
    static const system_icon_t icons[6] = { ICON_BACK, ICON_FORWARD, ICON_REFRESH, ICON_HOME,
                                            ICON_STAR, ICON_CLOCK };
    int on[6] = { b->nback > 0, b->nfwd > 0, 1, 1, 1, s_nhist > 0 };
    for (int i = 0; i < 6; i++)
        app_button(&c, 8 + i * 34, 8, 30, 28, icons[i], NULL, b->hover_btn == i, on[i]);
    {
        /* https: a green padlock (valid certificate) or an orange one (accepted
         * despite a refused certificate, or dates unchecked: no clock) */
        int lock = b->secure && !b->addr.focused;
        app_field_paint(&c, &b->addr, BR_ADDR_X, 8, W - BR_ADDR_X - 12 - (lock ? 32 : 0), 28, "Adresse ou recherche");
        if (lock) {
            uint32_t lc_ = (b->cert & (TLS_CERT_BAD | TLS_CERT_NOCLOCK)) ? 0xFFFFB020u : 0xFF3DD68Cu;
            icon_bitmap_t *ic = icon_get_colored(ICON_LOCK, 16, lc_);
            app_round(&c, W - 12 - 28, 8, 28, 28, 4, 0xFF2A2A2Au);
            if (ic) icon_draw(&c.s, ic, W - 12 - 22, 14);
        }
    }
    app_fill(&c, 0, BR_TOOL_H - 1, W, 1, AW_BORDER);

    /* status */
    app_fill(&c, 0, H - BR_STATUS_H, W, BR_STATUS_H, AW_SIDE);
    const char *st = b->status;
    char linkbuf[BR_URL_MAX];
    if (b->hover_link >= 0 && b->have_doc && (uint32_t)b->hover_link < b->doc.nlinks &&
        !resolve(b->url, b->doc.links[b->hover_link], linkbuf, sizeof linkbuf))
        st = linkbuf;
    char prog[120];
    if (b->loading && b->dl_got > 0 && b->hover_link < 0) {
        char a[32], t[32];
        fmt_bytes(b->dl_got, a, sizeof a);
        copy_str(prog, sizeof prog, "R\xc3\xa9" "ception : ");
        uint32_t pl = (uint32_t)strlen(prog);
        copy_str(prog + pl, sizeof prog - pl, a);
        if (b->dl_total > 0) {
            fmt_bytes((uint64_t)b->dl_total, t, sizeof t);
            pl = (uint32_t)strlen(prog);
            copy_str(prog + pl, sizeof prog - pl, " sur ");
            pl = (uint32_t)strlen(prog);
            copy_str(prog + pl, sizeof prog - pl, t);
        }
        st = prog;
    }
    app_text_fit(&c, 12, H - BR_STATUS_H + 4, W - 24, st, 13, 0, AW_TEXT2);
    if (b->dl_bar) {
        int32_t dy = H - BR_STATUS_H - (b->find_open ? BR_FIND_H : 0) - BR_DL_H;
        app_fill(&c, 0, dy, W, BR_DL_H, AW_CARD);
        app_fill(&c, 0, dy, W, 1, AW_BORDER);
        icon_bitmap_t *ic = icon_get_colored(b->dl_bar > 0 ? ICON_DOWNLOAD : ICON_WARNING, 16,
                                             b->dl_bar > 0 ? 0xFF3DD68Cu : 0xFFFFB020u);
        if (ic) icon_draw(&c.s, ic, 12, dy + 10);
        char line[260], sz[32];
        copy_str(line, sizeof line, b->dl_name);
        if (b->dl_bar > 0) {
            fmt_bytes(b->dl_size, sz, sizeof sz);
            uint32_t ll = (uint32_t)strlen(line);
            copy_str(line + ll, sizeof line - ll, "  \xe2\x80\x94  ");
            ll = (uint32_t)strlen(line);
            copy_str(line + ll, sizeof line - ll, sz);
            ll = (uint32_t)strlen(line);
            copy_str(line + ll, sizeof line - ll, ", dans T\xc3\xa9l\xc3\xa9" "chargements");
        } else {
            uint32_t ll = (uint32_t)strlen(line);
            copy_str(line + ll, sizeof line - ll, " : t\xc3\xa9l\xc3\xa9" "chargement impossible");
        }
        int32_t bx = W - 40 - 150 - 8 - 80;
        app_text_fit(&c, 36, dy + 10, bx - 48, line, 13, 0, AW_TEXT);
        if (b->dl_bar > 0) {
            find_button(&c, bx, dy + 7, 80, "Ouvrir", 1);
            find_button(&c, bx + 88, dy + 7, 150, "Ouvrir le dossier", 1);
        }
        app_icon(&c, ICON_CLOSE, 16, W - 30, dy + 10);
    }
    if (b->find_open) {
        int32_t fy, fw, bx;
        find_layout(W, H, &fy, &fw, &bx);
        app_fill(&c, 0, fy, W, BR_FIND_H, AW_SIDE);
        app_fill(&c, 0, fy, W, 1, AW_BORDER);
        app_field_paint(&c, &b->find, 12, fy + 3, (uint32_t)fw, BR_FIND_H - 6,
                        "Rechercher dans la page");
        char cnt[40];
        uint32_t co = 0;
        if (b->find.len && b->nfm) {
            co += fmt_u32(cnt + co, sizeof cnt - co, b->fm_cur + 1);
            cnt[co++] = '/';
            cnt[co] = 0;
            co += fmt_u32(cnt + co, sizeof cnt - co, b->nfm);
        } else if (b->find.len) {
            copy_str(cnt, sizeof cnt, "Aucun résultat");
        } else cnt[0] = 0;
        app_text(&c, 12 + fw + 12, fy + 10, cnt, 13, 0, b->nfm ? AW_TEXT2 : AW_TEXT3);
        find_button(&c, bx, fy + 6, 88, "Précédent", b->nfm > 0);
        find_button(&c, bx + 94, fy + 6, 76, "Suivant", b->nfm > 0);
        app_icon(&c, ICON_CLOSE, 16, W - 32, fy + 9);
    }
    app_menu_paint(&c, &b->menu);
    app_dialog_paint(&c, &b->dlg);
}

/* ------------------------------------------------------------------- input */

/* The DOM node listening for clicks under a client point, or -1. */
static int32_t evt_at(struct browser *b, int32_t cx, int32_t cy)
{
    if (!b->have_doc || cy < BR_TOOL_H || cy >= BR_TOOL_H + view_h(b)) return -1;
    int32_t py = cy - BR_TOOL_H + b->scroll, best = -1;
    for (uint32_t i = 0; i < b->doc.nfrags; i++) {
        struct html_frag *f = &b->doc.frags[i];
        if (f->evt < 0 || (f->flags2 & HF2_FIELD)) continue;
        if (cx >= f->x && cx < f->x + f->w && py >= f->y && py < f->y + f->h) best = f->evt;   /* the innermost */
    }
    return best;
}

static int link_at(struct browser *b, int32_t cx, int32_t cy)
{
    if (!b->have_doc || cy < BR_TOOL_H || cy >= BR_TOOL_H + view_h(b)) return -1;
    int32_t py = cy - BR_TOOL_H + b->scroll;
    for (uint32_t i = 0; i < b->doc.nfrags; i++) {
        struct html_frag *f = &b->doc.frags[i];
        if (f->link < 0) continue;
        if (cx >= f->x && cx < f->x + f->w && py >= f->y && py < f->y + f->h) return f->link;
    }
    return -1;
}

static void follow(struct browser *b, int link)
{
    char u[BR_URL_MAX];
    if (link < 0 || (uint32_t)link >= b->doc.nlinks) return;
    if (resolve(b->url, b->doc.links[link], u, sizeof u)) {
        if (starts_ci(b->doc.links[link], "file:") &&
            (starts_ci(b->url, "http://") || starts_ci(b->url, "https://")))
            set_status(b, "Lien bloqu\xc3\xa9 : acc\xc3\xa8s aux fichiers locaux interdit depuis une page web.");
        else
            set_status(b, "Ce type de lien n'est pas pris en charge.");
        return;
    }
    navigate(b, u, 1, 0);
}

/* ---- developer tools (F12) ---- */

static void dev_tree(struct browser *b)
{
    if (js_active(b)) {                              /* the live tree, from the page thread */
        struct br_jsmsg m;
        memset(&m, 0, sizeof m);
        m.type = JM_TREE;
        js_post(b, &m);
        return;
    }
    uint32_t len = 0;
    const char *src = dt_source_text(b->dt, &len);
    struct dom d;
    if (src && !dom_parse(&d, src, len)) {           /* no script: the tree of the source */
        uint32_t tl = 0;
        char *t = dom_outline(&d, &tl);
        dom_free(&d);
        if (t) dt_tree(b->dt, b->gen, t, tl);
    } else {
        static const char m[] = "(cette page n'a pas d'arbre de document : page interne ou fichier)";
        char *t = kmalloc(sizeof m);
        if (t) { memcpy(t, m, sizeof m); dt_tree(b->dt, b->gen, t, sizeof m - 1); }
    }
    (void)dt_drain(b->dt);
}

static void dev_action(struct browser *b, int act)
{
    if (act == DT_A_CLOSE) {
        b->dev_open = 0;
        dt_blur(b->dt);
        clamp_scroll(b);
    } else if (act == DT_A_EVAL) {
        char *code = dt_take_eval(b->dt);
        if (code && js_active(b)) {
            struct br_jsmsg m;
            memset(&m, 0, sizeof m);
            m.type = JM_EVAL;
            m.str = code;
            js_post(b, &m);
        } else if (code) {
            static const char m[] = "Cette page n'ex\xc3\xa9" "cute pas de JavaScript (elle n'a pas de <script>, "
                                    "ou JavaScript est d\xc3\xa9sactiv\xc3\xa9 dans Affichage) : rien \xc3\xa0 "
                                    "\xc3\xa9valuer.";
            dt_log(b->dt, b->gen, DT_INFO, m, sizeof m - 1);
            (void)dt_drain(b->dt);
            kfree(code);
        }
    } else if (act == DT_A_TREE) {
        dev_tree(b);
    }
    if (act != DT_A_NONE) appwin_invalidate(b->h);
}

static void dev_toggle(struct browser *b)
{
    b->dev_open = !b->dev_open;
    if (!b->dev_open) dt_blur(b->dt);
    else if (dt_tab(b->dt) == 1) dev_tree(b);
    clamp_scroll(b);
    appwin_invalidate(b->h);
}

static void do_menu(struct browser *b, int id)
{
    if (id >= BM_FAV_BASE && id - BM_FAV_BASE < s_nfav) {
        navigate(b, s_fav[id - BM_FAV_BASE].url, 1, 1);
        return;
    }
    if (id >= BM_HIST_BASE && id - BM_HIST_BASE < s_nhist) {
        navigate(b, s_hist[id - BM_HIST_BASE].url, 1, 1);
        return;
    }
    char u[BR_URL_MAX];
    if (id >= BM_OPT_BASE && id < BM_OPT_BASE + 64) {
        if (b->menu_field >= 0 && (uint32_t)b->menu_field < b->doc.nfields &&
            id - BM_OPT_BASE < b->doc.fields[b->menu_field].nopts)
        {
            b->doc.fields[b->menu_field].sel = (int16_t)(id - BM_OPT_BASE);
            js_field(b, b->menu_field, (b->doc.fields[b->menu_field].listen & DOM_ON_CHANGE) ? FJS_EV_CHANGE : 0);
        }
        b->menu_field = -1;
        appwin_invalidate(b->h);
        return;
    }
    switch (id) {
    case BM_DEVTOOLS: dev_toggle(b); break;
    case BM_JS_TOGGLE:
        b->js_enabled = !b->js_enabled;
        set_status(b, b->js_enabled ? "JavaScript activ\xc3\xa9 (la page se recharge)." :
                                      "JavaScript d\xc3\xa9sactiv\xc3\xa9 (la page se recharge).");
        navigate(b, b->url, 0, 0);
        break;
    case BM_SAVE_LINK:
        if (b->menu_link >= 0 && (uint32_t)b->menu_link < b->doc.nlinks &&
            !resolve(b->url, b->doc.links[b->menu_link], u, sizeof u) &&
            (starts_ci(u, "http://") || starts_ci(u, "https://"))) {
            navigate_ex(b, u, 1, 0, NULL, 0, 1);
            set_status(b, "T\xc3\xa9l\xc3\xa9" "chargement\xe2\x80\xa6");
        }
        break;
    case BM_COPY: copy_selection(b); break;
    case BM_COPY_LINK:
        if (b->menu_link >= 0 && (uint32_t)b->menu_link < b->doc.nlinks &&
            !resolve(b->url, b->doc.links[b->menu_link], u, sizeof u)) {
            clipboard_set_text(u, (uint32_t)strlen(u));
            set_status(b, "Adresse du lien copi\xc3\xa9" "e.");
        }
        break;
    case BM_SELALL:
        if (b->have_doc && b->doc.nfrags) {
            b->has_sel = 1;
            b->sa_f = 0; b->sa_o = 0;
            b->sb_f = b->doc.nfrags - 1; b->sb_o = b->doc.frags[b->doc.nfrags - 1].len;
        }
        break;
    case BM_RELOAD: navigate(b, b->url, 0, 0); break;
    case BM_BACK: go_back(b); break;
    case BM_FIND: find_open_bar(b); break;
    case BM_FAV_TOGGLE: {
        int r = br_fav_toggle(b);
        if (r > 0) set_status(b, "Ajouté aux favoris.");
        else if (r == 0) set_status(b, "Retiré des favoris.");
        else if (starts_ci(b->url, "about:"))
            set_status(b, "Les pages internes ne se mettent pas en favoris.");
        else set_status(b, "Impossible d'enregistrer le favori.");
        break;
    }
    default: break;
    }
}

/* The two latest toolbar buttons open these menus: star (bookmarks) and
 * clock (recent history). Item ids BM_FAV_BASE+i / BM_HIST_BASE+i index
 * into s_fav / s_hist; the labels point into those arrays. They are stable
 * while the menu is open: it takes the mouse and the keys, and br_tick
 * closes it when a load finishes (which is when history is recorded). */
static void br_open_fav_menu(struct browser *b, int32_t x, int32_t y)
{
    br_data_ensure();
    app_menu_item_t it[APP_MENU_MAX];
    int n = 0;
    int can = b->url[0] && !starts_ci(b->url, "about:");
    int fav = can && br_fav_index(b->url) >= 0;
    it[n++] = (app_menu_item_t){ fav ? "Retirer des favoris" : "Ajouter aux favoris",
                                  BM_FAV_TOGGLE, (uint8_t)can, 0, APP_ICON(ICON_STAR), "Ctrl+D" };
    if (!s_nfav) {
        it[n++] = (app_menu_item_t){ "(aucun favori)", 0, 0, 1, 0, NULL };
    } else {
        for (int i = 0; i < s_nfav && n < APP_MENU_MAX; i++)
            it[n++] = (app_menu_item_t){ s_fav[i].title[0] ? s_fav[i].title : s_fav[i].url,
                                         BM_FAV_BASE + i, 1, (uint8_t)(i == 0), 0, NULL };
    }
    app_menu_show(&b->menu, x, y, it, n, (int32_t)wm_get_client_width(b->h),
                  (int32_t)appwin_client_h(b->h));
    appwin_invalidate(b->h);
}

static void br_open_hist_menu(struct browser *b, int32_t x, int32_t y)
{
    br_data_ensure();
    app_menu_item_t it[APP_MENU_MAX];
    int n = 0;
    if (!s_nhist) {
        it[n++] = (app_menu_item_t){ "(aucune page visitée)", 0, 0, 0, 0, NULL };
    } else {
        for (int i = 0; i < s_nhist && n < APP_MENU_MAX; i++)
            it[n++] = (app_menu_item_t){ s_hist[i].title[0] ? s_hist[i].title : s_hist[i].url,
                                         BM_HIST_BASE + i, 1, 0, 0, NULL };
    }
    app_menu_show(&b->menu, x, y, it, n, (int32_t)wm_get_client_width(b->h),
                  (int32_t)appwin_client_h(b->h));
    appwin_invalidate(b->h);
}

static void br_mouse(int h, void *ctx, int32_t cx, int32_t cy, uint8_t buttons)
{
    struct browser *b = ctx;
    int pressed = (buttons & 1) && !(b->prev_buttons & 1);
    int released = !(buttons & 1) && (b->prev_buttons & 1);
    int rpressed = (buttons & 2) && !(b->prev_buttons & 2);
    b->prev_buttons = buttons;
    int W = (int)wm_get_client_width(h);
    if (b->dlg.open) {
        int hv = b->dlg.hover;
        int r = app_dialog_mouse(&b->dlg, W, (int32_t)appwin_client_h(h), cx, cy, pressed);
        if (r != APP_DLG_NONE || hv != b->dlg.hover) appwin_invalidate(h);
        return;
    }
    if (b->menu.open) {
        int hv = b->menu.hover;
        int r = app_menu_mouse(&b->menu, cx, cy, pressed || rpressed);
        if (r >= 0) do_menu(b, r);
        if (r != APP_MENU_NONE || hv != b->menu.hover) appwin_invalidate(h);
        return;
    }
    if (b->dev_open) {
        int32_t dh = dt_height(b->dt, (int32_t)appwin_client_h(h)), dy = BR_TOOL_H + view_h(b);
        if (dt_capturing(b->dt) || (cy >= dy && cy < dy + dh && cx >= 0 && cx < W)) {
            if (pressed) { b->addr.focused = 0; b->find.focused = 0; if (b->ffocus >= 0) fld_focus(b, -1); }
            int act = dt_mouse(b->dt, cx, cy, 0, dy, W, dh, buttons, pressed, released, (int32_t)appwin_client_h(h));
            if (act == DT_A_REDRAW) clamp_scroll(b);
            dev_action(b, act);
            return;
        }
        if (pressed || rpressed) dt_blur(b->dt);
    }
    int hb = -1;
    if (cy >= 8 && cy < 36) for (int i = 0; i < 6; i++) if (cx >= 8 + i * 34 && cx < 38 + i * 34) hb = i;
    int hl = link_at(b, cx, cy);
    int hf = field_at(b, cx, cy);
    if (hb != b->hover_btn || hl != b->hover_link || hf != b->hover_field) {
        b->hover_btn = hb; b->hover_link = hl; b->hover_field = hf;
        appwin_invalidate(h);
    }
    if (b->dl_bar && pressed) {
        int32_t H = (int32_t)appwin_client_h(h);
        int32_t dy = H - BR_STATUS_H - (b->find_open ? BR_FIND_H : 0) - BR_DL_H;
        if (cy >= dy && cy < dy + BR_DL_H) {
            int32_t bx = W - 40 - 150 - 8 - 80;
            char p[300];
            copy_str(p, sizeof p, BR_DL_DIR "\\");
            uint32_t pl = (uint32_t)strlen(p);
            copy_str(p + pl, sizeof p - pl, b->dl_name);
            if (cx >= W - 36) { b->dl_bar = 0; clamp_scroll(b); }
            else if (b->dl_bar > 0 && cx >= bx && cx < bx + 80) {
                if (ends_ci(p, ".png") || ends_ci(p, ".jpg") || ends_ci(p, ".jpeg") || ends_ci(p, ".bmp") ||
                    ends_ci(p, ".gif")) imageview_open(p);
                else if (ends_ci(p, ".txt") || ends_ci(p, ".md") || ends_ci(p, ".lua") || ends_ci(p, ".json") ||
                         ends_ci(p, ".css") || ends_ci(p, ".csv")) notepad_open(p);
                else if (ends_ci(p, ".html") || ends_ci(p, ".htm")) {
                    char u[BR_URL_MAX];
                    copy_str(u, sizeof u, "file:");
                    copy_str(u + 5, sizeof u - 5, p);
                    navigate(b, u, 1, 1);
                } else explorer_open(BR_DL_DIR);
            } else if (b->dl_bar > 0 && cx >= bx + 88 && cx < bx + 88 + 150) {
                explorer_open(BR_DL_DIR);
            }
            appwin_invalidate(h);
            return;
        }
    }
    int vh = view_h(b), ch = b->have_doc ? b->doc.height : 0;
    if (b->drag_thumb) {
        if (released) b->drag_thumb = 0;
        else if (ch > vh && ch > 0) {
            int th = vh * vh / ch; if (th < 24) th = 24;
            b->scroll = (vh - th) > 0 ? (cy - BR_TOOL_H - b->drag_off) * (ch - vh) / (vh - th) : 0;
            clamp_scroll(b);
            appwin_invalidate(h);
        }
        return;
    }
    if (b->addr_drag) {                                   /* selecting in the address bar */
        if (buttons & 1) { app_field_drag(&b->addr, cx - BR_ADDR_X); appwin_invalidate(h); }
        else b->addr_drag = 0;
        return;
    }
    if (b->find_drag) {                                   /* selecting in the find bar */
        if (buttons & 1) { app_field_drag(&b->find, cx - 12); appwin_invalidate(h); }
        else b->find_drag = 0;
        return;
    }
    if (b->find_open) {
        int32_t fy, fw, bx;
        find_layout(W, (int32_t)appwin_client_h(h), &fy, &fw, &bx);
        if (cy >= fy && cy < fy + BR_FIND_H) {
            if (!pressed) return;
            if (cx >= W - 36) { find_close(b); }
            else if (cx >= bx && cx < bx + 88 && cy >= fy + 6 && cy < fy + 28) find_step(b, -1);
            else if (cx >= bx + 94 && cx < bx + 94 + 76 && cy >= fy + 6 && cy < fy + 28)
                find_step(b, 1);
            else if (cx >= 12 && cx < 12 + fw) {
                if (!b->find.focused) { b->find.focused = 1; b->find.select_all = 1; }
                else { app_field_click(&b->find, cx - 12); b->find_drag = 1; }
            }
            appwin_invalidate(h);
            return;
        }
    }
    if (b->selecting) {                                   /* selecting on the page */
        int32_t dx = cx - b->press_x, dy = cy - b->press_y;
        if (dx * dx + dy * dy > 16) b->sel_moved = 1;
        if (b->sel_moved && b->have_doc) {
            if (cy < BR_TOOL_H) { b->scroll -= 20; clamp_scroll(b); }          /* scroll while dragging */
            else if (cy >= BR_TOOL_H + vh) { b->scroll += 20; clamp_scroll(b); }
            pos_at(b, cx, cy - BR_TOOL_H + b->scroll, &b->sb_f, &b->sb_o);
                b->has_sel = pos_before(b->sa_f, b->sa_o, b->sb_f, b->sb_o) ||
                             pos_before(b->sb_f, b->sb_o, b->sa_f, b->sa_o);
            appwin_invalidate(h);
        }
        if (!(buttons & 1)) {
            b->selecting = 0;
            if (!b->sel_moved) {
                int32_t evt = evt_at(b, b->press_x, b->press_y);
                char lu[BR_URL_MAX];
                int have_link = b->press_link >= 0 && (uint32_t)b->press_link < b->doc.nlinks &&
                                !resolve(b->url, b->doc.links[b->press_link], lu, sizeof lu);
                if (evt >= 0 && js_click(b, evt, have_link ? lu : NULL)) { /* the page thread decides */ }
                else if (b->press_link >= 0) follow(b, b->press_link);
            }
            appwin_invalidate(h);
        }
        return;
    }
    if (rpressed) {
        int in_page = cy >= BR_TOOL_H && cy < BR_TOOL_H + vh;
        if (!in_page) return;
        b->addr.focused = 0;
        b->menu_link = hl;
        br_data_ensure();
        app_menu_item_t it[12];
        int n = 0;
        it[n++] = (app_menu_item_t){ "Copier", BM_COPY, (uint8_t)b->has_sel, 0, APP_ICON(ICON_COPY), "Ctrl+C" };
        if (hl >= 0) {
            it[n++] = (app_menu_item_t){ "Copier l'adresse du lien", BM_COPY_LINK, 1, 0, APP_ICON(ICON_LINK), NULL };
            it[n++] = (app_menu_item_t){ "Enregistrer le lien dans T\xc3\xa9l\xc3\xa9" "chargements",
                                         BM_SAVE_LINK, 1, 0,
                                         APP_ICON(ICON_DOWNLOAD), NULL };
        }
        it[n++] = (app_menu_item_t){ "Tout s\xc3\xa9lectionner", BM_SELALL, (uint8_t)(b->have_doc && b->doc.nfrags), 0,
                                      APP_ICON(ICON_CHECK), "Ctrl+A" };
        it[n++] = (app_menu_item_t){ "Rechercher dans la page…", BM_FIND,
                                      (uint8_t)(b->have_doc && b->doc.nfrags), 0,
                                      APP_ICON(ICON_SEARCH), "Ctrl+F" };
        it[n++] = (app_menu_item_t){ br_fav_index(b->url) >= 0 ? "Retirer des favoris" : "Ajouter aux favoris",
                                      BM_FAV_TOGGLE,
                                      (uint8_t)(b->url[0] && !starts_ci(b->url, "about:")), 1,
                                      APP_ICON(ICON_STAR), "Ctrl+D" };
            it[n++] = (app_menu_item_t){ "Précédent", BM_BACK,
                                         (uint8_t)(b->nback > 0), 1, APP_ICON(ICON_BACK), "Alt+Gauche" };
        it[n++] = (app_menu_item_t){ "Actualiser", BM_RELOAD, 1, 0, APP_ICON(ICON_REFRESH), "F5" };
        it[n++] = (app_menu_item_t){ "Outils de d\xc3\xa9veloppement", BM_DEVTOOLS, 1, 1, 0, "F12" };
        app_menu_show(&b->menu, cx, cy, it, n, W, (int32_t)appwin_client_h(h));
        appwin_invalidate(h);
        return;
    }
    if (!pressed) return;
    {
        int32_t rx, ry, vw, vh2;
        int vi = video_at(b, cx, cy, &rx, &ry, &vw, &vh2);
        if (vi >= 0) {
            b->addr.focused = 0;
            b->find.focused = 0;
            br_video_click(b, vi, rx, ry, vw, vh2);
            return;
        }
    }
    int was_focused = b->addr.focused;
    b->addr.focused = 0;
    b->find.focused = 0;
    if (hb >= 0) {
        if (hb == 0) go_back(b);
        else if (hb == 1) go_fwd(b);
        else if (hb == 2) navigate(b, b->url, 0, 0);
        else if (hb == 3) navigate(b, BR_HOME, 1, 1);
        else if (hb == 4) br_open_fav_menu(b, 8 + 4 * 34, BR_TOOL_H);
        else br_open_hist_menu(b, 8 + 5 * 34, BR_TOOL_H);
        return;
    }
    if (cy >= 8 && cy < 36 && cx >= BR_ADDR_X && cx < W - 12) {
        if (b->ffocus >= 0) fld_focus(b, -1);
        b->addr.focused = 1;
        if (!was_focused) b->addr.select_all = 1;
        else { app_field_click(&b->addr, cx - BR_ADDR_X); b->addr_drag = 1; }
        appwin_invalidate(h);
        return;
    }
    if (ch > vh && cx >= W - 14 && cy >= BR_TOOL_H && cy < BR_TOOL_H + vh) {
        int th = vh * vh / ch; if (th < 24) th = 24;
        int ty = (vh - th) * b->scroll / (ch - vh);
        if (cy - BR_TOOL_H >= ty && cy - BR_TOOL_H < ty + th) { b->drag_thumb = 1; b->drag_off = cy - BR_TOOL_H - ty; }
        else { b->scroll += (cy - BR_TOOL_H < ty) ? -vh : vh; clamp_scroll(b); }
        appwin_invalidate(h);
        return;
    }
    if (hf >= 0) {
        b->has_sel = 0;
        field_click(b, hf, cx);
        appwin_invalidate(h);
        return;
    }
    if (b->ffocus >= 0) fld_focus(b, -1);            /* a press elsewhere on the page */
    if (cy >= BR_TOOL_H && cy < BR_TOOL_H + vh && b->have_doc) {
        /* a press on the page starts a selection; on a link, a click without
         * dragging follows it */
        b->has_sel = 0;
        b->selecting = 1;
        b->sel_moved = 0;
        b->press_link = hl;
        b->press_x = cx; b->press_y = cy;
        pos_at(b, cx, cy - BR_TOOL_H + b->scroll, &b->sa_f, &b->sa_o);
        b->sb_f = b->sa_f; b->sb_o = b->sa_o;
    }
    appwin_invalidate(h);
}

static int br_key(int h, void *ctx, const appkey_t *k)
{
    struct browser *b = ctx;
    if (b->dlg.open) { (void)app_dialog_key(&b->dlg, k); appwin_invalidate(h); return 1; }
    if (b->menu.open) {
        int r = app_menu_key(&b->menu, k);
        if (r >= 0) do_menu(b, r);
        return 1;
    }
    if (k->code == AK_F12) { dev_toggle(b); return 1; }
    if (b->dev_open && dt_focused(b->dt) && k->code != AK_F5) {
        int act = dt_key(b->dt, k);
        dev_action(b, act);
        return 1;                                  /* typing in the tools never reaches the page */
    }
    /* Ctrl+H reaches us as AK_BACKSPACE with Ctrl (its control code is 8,
     * which the key decoder maps to Backspace); plain Backspace carries no
     * modifier, so the two stay told apart. */
    if (k->code == AK_CHAR && (k->mods & AK_MOD_CTRL) &&
        (k->ch == 'f' || k->ch == 'F' || k->ch == 6)) {      /* Ctrl+F */
        find_open_bar(b);
        return 1;
    }
    if (k->code == AK_CHAR && (k->mods & AK_MOD_CTRL) &&
        (k->ch == 'd' || k->ch == 'D' || k->ch == 4)) {      /* Ctrl+D */
        do_menu(b, BM_FAV_TOGGLE);
        return 1;
    }
    if (k->code == AK_BACKSPACE && (k->mods & AK_MOD_CTRL)) { /* Ctrl+H */
        br_open_hist_menu(b, 8 + 5 * 34, BR_TOOL_H);
        return 1;
    }
    if (b->ffocus >= 0 && (uint32_t)b->ffocus < b->doc.nfields && !b->addr.focused && !b->find.focused) {
        int r = field_key(b, k);
        appwin_invalidate(h);
        if (r) return 1;
    }
    if (b->find_open && b->find.focused) {
        if (k->code == AK_ESC) { find_close(b); return 1; }
        if (k->code == AK_ENTER && (k->mods & AK_MOD_SHIFT)) { find_step(b, -1); return 1; }
        if (k->code == AK_F3) { find_step(b, (k->mods & AK_MOD_SHIFT) ? -1 : 1); return 1; }
        int r = app_field_key(&b->find, k);
        if (r == 2) { find_step(b, 1); return 1; }
        if (r) {
            find_recompute(b);
            if (b->nfm) find_jump(b);
            appwin_invalidate(h);
            return 1;
        }
        /* unused by the field (F5 and friends): fall through */
    }
    if (!b->addr.focused && k->code == AK_CHAR) {
        if (k->ch == 3 || ((k->mods & AK_MOD_CTRL) && (k->ch == 'c' || k->ch == 'C'))) { copy_selection(b); return 1; }
            if (k->ch == 1 || ((k->mods & AK_MOD_CTRL) && (k->ch == 'a' || k->ch == 'A'))) {
                do_menu(b, BM_SELALL);
                return 1;
            }
        if (k->ch == 12) { b->addr.focused = 1; b->find.focused = 0; b->addr.select_all = 1; return 1; } /* Ctrl+L */
    }
    if ((k->code == AK_CHAR && (k->mods & AK_MOD_CTRL) && (k->ch == 'l' || k->ch == 'L'))) {
        b->addr.focused = 1;
        b->find.focused = 0;
        b->addr.select_all = 1;
        return 1;
    }
    if (b->addr.focused) {
        if (k->code == AK_ESC) { b->addr.focused = 0; app_field_set(&b->addr, b->url); return 1; }
        int r = app_field_key(&b->addr, k);
        if (r == 2 && b->addr.len) {
            char u[BR_URL_MAX];
            normalize_input(b->addr.text, u, sizeof u);
            b->addr.focused = 0;
            navigate(b, u, 1, 1);
        }
        return r != 0;
    }
    if (k->code == AK_ESC && b->find_open) { find_close(b); return 1; }
    int vh = view_h(b), line = 40;
    switch (k->code) {
    case AK_UP: b->scroll -= line; break;
    case AK_DOWN: b->scroll += line; break;
    case AK_PGUP: b->scroll -= vh - line; break;
    case AK_PGDN: b->scroll += vh - line; break;
    case AK_HOME: b->scroll = 0; break;
    case AK_END: b->scroll = b->have_doc ? b->doc.height : 0; break;
    case AK_F3:
        if (!b->find_open) find_open_bar(b);
        find_step(b, (k->mods & AK_MOD_SHIFT) ? -1 : 1);
        return 1;
    case AK_F5: navigate(b, b->url, 0, 0); return 1;
    case AK_BACKSPACE: go_back(b); return 1;
    case AK_LEFT: if (k->mods & AK_MOD_ALT) { go_back(b); return 1; } return 0;
    case AK_RIGHT: if (k->mods & AK_MOD_ALT) { go_fwd(b); return 1; } return 0;
    case AK_CHAR:
        if (k->ch == ' ') { b->scroll += (k->mods & AK_MOD_SHIFT) ? -(vh - line) : vh - line; break; }
        return 0;
    default: return 0;
    }
    clamp_scroll(b);
    return 1;
}

static void br_wheel(int h, void *ctx, int32_t cx, int32_t cy, int32_t notches)
{
    struct browser *b = ctx;
    (void)cx;
    if (b->dev_open && cy >= BR_TOOL_H + view_h(b) &&
        cy < BR_TOOL_H + view_h(b) + dt_height(b->dt, (int32_t)appwin_client_h(h))) {
        dev_action(b, dt_wheel(b->dt, notches));
        return;
    }
    b->scroll += notches * 60;
    clamp_scroll(b);
}

static void br_destroyed(int h, void *ctx)
{
    struct browser *b = ctx;
    (void)h;
    uint64_t irq;
    spin_lock_irqsave(&b->lock, &irq);
    __atomic_store_n(&b->closed, 1, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&b->lock, irq);
    b->dl_cancel = 1;                              /* a download in progress stops */
    br_video_stop(b);
    spin_lock_irqsave(&b->lock, &irq);
    if (b->js) event_set(&b->js->wake);            /* the page thread ends */
    for (int i = 0; i < b->njr; i++) kfree(b->jr[i].str);
    b->njr = 0;
    spin_unlock_irqrestore(&b->lock, irq);
    put_ref(b);                                    /* a running fetch keeps it alive */
}

/* ---- menu bar ---- */
enum { MB_NEWWIN = 50, MB_FWD, MB_HOME, MB_ADDR };
static const app_menubar_entry_t br_bar[] = {
    { "Fichier", 'f' }, { "\xc3\x89" "dition", 'e' }, { "Affichage", 'h' }, { "Navigation", 'n' },
    { "Favoris", 'v' }, { "Aide", 'a' },
};

static int br_menu_items(int h, void *ctx, int menu, app_menu_item_t *it, int max)
{
    struct browser *b = ctx;
    int n = 0;
    (void)h;
    if (max < 16) return 0;
    b->menu.open = 0;                       /* its own popup, if open */
    br_data_ensure();
    switch (menu) {
    case 0:
        it[n++] = (app_menu_item_t){ "Nouvelle fen\xc3\xaatre", MB_NEWWIN, 1, 0, 0, NULL };
        it[n++] = (app_menu_item_t){ "Aller \xc3\xa0 une adresse...", MB_ADDR, 1, 0, APP_ICON(ICON_LINK), "Ctrl+L" };
        it[n++] = (app_menu_item_t){ "Fermer", APP_CMD_CLOSE, 1, 1, APP_ICON(ICON_CLOSE), "Alt+F4" };
        break;
    case 1:
        it[n++] = (app_menu_item_t){ "Copier", BM_COPY, (uint8_t)b->has_sel, 0, APP_ICON(ICON_COPY), "Ctrl+C" };
        it[n++] = (app_menu_item_t){ "Tout s\xc3\xa9lectionner", BM_SELALL, (uint8_t)(b->have_doc && b->doc.nfrags),
                                     0, APP_ICON(ICON_CHECK), "Ctrl+A" };
        it[n++] = (app_menu_item_t){ "Rechercher dans la page...", BM_FIND, (uint8_t)b->have_doc, 1,
                                     APP_ICON(ICON_SEARCH), "Ctrl+F" };
        break;
    case 2:
        it[n++] = (app_menu_item_t){ "Actualiser", BM_RELOAD, 1, 0, APP_ICON(ICON_REFRESH), "F5" };
        it[n++] = (app_menu_item_t){ "JavaScript", BM_JS_TOGGLE, 1, 1, b->js_enabled ? APP_ICON(ICON_CHECK) : 0, NULL };
        it[n++] = (app_menu_item_t){ "Outils de d\xc3\xa9veloppement", BM_DEVTOOLS, 1, 1,
                                     b->dev_open ? APP_ICON(ICON_CHECK) : 0, "F12" };
        break;
    case 3:
        it[n++] = (app_menu_item_t){ "Pr\xc3\xa9" "c\xc3\xa9" "dent", BM_BACK, (uint8_t)(b->nback > 0), 0,
                                     APP_ICON(ICON_BACK), NULL };
        it[n++] = (app_menu_item_t){ "Suivant", MB_FWD, (uint8_t)(b->nfwd > 0), 0, APP_ICON(ICON_FORWARD), NULL };
        it[n++] = (app_menu_item_t){ "Page d'accueil", MB_HOME, 1, 0, APP_ICON(ICON_HOME), NULL };
        for (int i = 0; i < s_nhist && n < max && i < 10; i++)
            it[n++] = (app_menu_item_t){ s_hist[i].title[0] ? s_hist[i].title : s_hist[i].url,
                                         BM_HIST_BASE + i, 1, (uint8_t)(i == 0), 0, NULL };
        break;
    case 4: {
        int can = b->url[0] && !starts_ci(b->url, "about:");
        int fav = can && br_fav_index(b->url) >= 0;
        it[n++] = (app_menu_item_t){ fav ? "Retirer des favoris" : "Ajouter aux favoris",
                                     BM_FAV_TOGGLE, (uint8_t)can, 0, APP_ICON(ICON_STAR), "Ctrl+D" };
        for (int i = 0; i < s_nfav && n < max; i++)
            it[n++] = (app_menu_item_t){ s_fav[i].title[0] ? s_fav[i].title : s_fav[i].url,
                                         BM_FAV_BASE + i, 1, (uint8_t)(i == 0), 0, NULL };
        break;
    }
    default:
        it[n++] = (app_menu_item_t){ "\xc3\x80 propos de FarfaOS 64", APP_CMD_ABOUT, 1, 0, APP_ICON(ICON_INFO), NULL };
        break;
    }
    return n;
}

static void br_menu_cmd(int h, void *ctx, int id)
{
    struct browser *b = ctx;
    if (id == MB_NEWWIN) browser_open(NULL);
    else if (id == MB_FWD) go_fwd(b);
    else if (id == MB_HOME) navigate(b, BR_HOME, 1, 1);
    else if (id == MB_ADDR) { b->addr.focused = 1; b->find.focused = 0; b->addr.select_all = 1; }
    else do_menu(b, id);
    appwin_invalidate(h);
}

static const appwin_ops_t br_ops = {
    .paint = br_paint, .mouse = br_mouse, .key = br_key, .wheel = br_wheel,
    .tick = br_tick, .destroyed = br_destroyed,
    .menu_items = br_menu_items, .menu_cmd = br_menu_cmd,
};

void browser_open(const char *url)
{
    struct browser *b = kmalloc_zeroed(sizeof *b);
    if (!b) return;
    static int cascade;
    int32_t off = (cascade++ % 6) * 28;
    int h = wm_create_window("Navigateur", 220 + off, 60 + off, 1100, 760, WM_DEFAULT_FLAGS);
    if (h < 0) { kfree(b); return; }
    b->h = h;
    b->refs = 1;
    b->lock = (spinlock_t)SPINLOCK_INIT;
    b->hover_btn = -1;
    b->hover_link = -1;
    b->press_link = -1;
    b->ffocus = b->hover_field = b->menu_field = -1;
    b->hover_dl = -1;
    b->js_enabled = 1;
    b->dt = dt_new();
    if (appwin_attach(h, &br_ops, b)) { wm_destroy_window(h); dt_free(b->dt); kfree(b); return; }
    br_data_ensure();
    appwin_set_kind(h, APPK_BROWSER);
    appwin_set_menubar(h, br_bar, 6);
    navigate(b, url ? url : BR_HOME, 0, 1);
    wm_raise_window(h);
    wm_focus_window(h);
    klog(LOG_INFO, "browser", "opened '%s'", (const char *)(url ? url : BR_HOME));
}

/* browser.exe [adresse] */
int farfa_app_main(int argc, char **argv)
{
    browser_open(argc > 1 && argv[1][0] ? argv[1] : NULL);
    return 0;
}
