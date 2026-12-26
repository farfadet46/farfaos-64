/* ============================================================================
 * lua_host.c -- running Lua applications (see desktop/lua_host.h)
 *
 * One program = one Lua state + one kernel thread with a 512 KB stack.
 * Every piece of Lua code runs on that thread, never on the compositor's:
 *
 *   compositor (paint, mouse, key, tick...)        program thread
 *   ---------------------------------------        --------------
 *   h->req = R_PAINT; granted = 1; set(go)  --->   runs f:dessiner()
 *   wait(done, budget)                       <---   set(done)
 *   granted = 0
 *
 * While the compositor waits nothing else draws, so the program draws
 * straight into its window and may call the window manager. The fonts and
 * the WM are not built for two threads at once: an API function that
 * touches them first checks `granted` (the compositor is waiting).
 *
 * A call that runs longer than its budget (3 s, 5 s for the start) is cut:
 * a count hook checks the deadline every 1000 Lua instructions and leaves
 * the Lua code with a longjmp to the top of the thread, which gives back all
 * the program's memory at once (flua_discard). A Lua error is caught by
 * lua_pcall: the program stops, its windows close and the message (in
 * French, with its line) goes to the Atelier's console or to a window.
 *
 * Built with SSE enabled: Lua numbers are doubles.
 * ============================================================================ */

#include "desktop/lua_host.h"
#include "farfa.h"
#include "desktop/installer.h"
#include "kernel/acpi.h"
#include "kernel/fs/partition.h"
#include "desktop/appwin.h"
#include "desktop/farfa_icons.h"
#include "desktop/clipboard.h"
#include "desktop/fileops.h"
#include "desktop/wm.h"
#include "kernel/drivers/framebuffer.h"
#include "kernel/boot_halt.h"
#include "kernel/fs/vfs.h"
#include "kernel/image.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/event.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/task.h"
#include "kernel/time.h"
#include "kernel/timer.h"
#include "libc/string.h"

#include "lua.h"
#include "lauxlib.h"

/* lua_port.c */
lua_State *flua_new(void);
void flua_close(lua_State *L);
void flua_discard(lua_State *L);
size_t flua_memory(lua_State *L);
typedef unsigned long lh_jmp_buf[8];
int lc_setjmp(lh_jmp_buf b) __attribute__((returns_twice));
void lc_longjmp(lh_jmp_buf b, int v) __attribute__((noreturn));

#define LH_MAX        8            /* programs at once (each has a thread) */
#define LH_WIN_MAX    4            /* windows per program */
#define LH_STACK      (512u * 1024u)
#define LH_BUDGET_MS  3000u
#define LH_MAIN_MS    5000u
#define LH_HOOK_COUNT 1000
#define LH_MB_TEXT    1024         /* menu bar texts of a window */
#define LH_POP_TEXT   512

enum { R_NONE, R_MAIN, R_PAINT, R_MOUSE, R_WHEEL, R_KEY, R_ANIM, R_SECOND, R_CLOSE, R_MENU,
       R_DLG, R_POP, R_QUIT };

struct lhost;

struct lwin {
    struct lhost *host;
    int           h;               /* WM handle, -1 when gone */
    int           ref;             /* registry ref of the window table */
    int           open;
    int           close_pending;   /* f:fermer(): closed by the compositor */
    int           has_anim, has_second, has_close;
    uint64_t      next_anim;
    int64_t       last_sec;
    uint8_t       buttons;
    /* menu bar */
    app_menubar_entry_t mb[APP_MENUBAR_MAX];
    int           nmb;
    struct { int16_t first, n; } mbm[APP_MENUBAR_MAX];
    struct { const char *label, *hint; int id; uint8_t sep, on; } mbi[48];
    int           nmbi;
    char          mbtext[LH_MB_TEXT];
    /* dialog (f:message, f:saisie) and right-click menu */
    app_dialog_t  dlg;
    int           dlg_ref, dlg_field;
    app_menu_t    pop;
    int           pop_ref;
    char          poptext[LH_POP_TEXT];
};

struct lhost {
    int           id;              /* handle (> 0) */
    lua_State    *L;
    event_t       go, done;
    spinlock_t    lock;
    volatile int  req;
    struct lwin  *rw;              /* window of the request */
    int           a1, a2, a3, a4;  /* request arguments */
    appkey_t      key;
    const char   *s1;
    volatile int  result;
    volatile int  granted;         /* the compositor waits: the program may draw */
    volatile int  abort;           /* stop at the next hook */
    volatile int  killed;          /* left the Lua code by longjmp */
    volatile int  overtime;        /* ... because a call ran past its deadline */
    volatile int  dead;            /* error reported: windows to close */
    int           closing;         /* windows being closed by the compositor */
    volatile int  quit_sent;
    volatile int  refs;            /* the thread + the compositor side */
    uint64_t      deadline;
    lh_jmp_buf    kill_jb;
    char          name[48], app_id[32];
    char         *src;
    uint32_t      srclen;
    lua_sink_t    sink;
    int           has_sink;
    int           fast;            /* temps.rapide(true) */
    struct lwin   win[LH_WIN_MAX];
    app_canvas_t  cv;              /* during f:dessiner */
    int           painting;
    char          err[400];
    int           err_line;
    int           report_pending;  /* dead: the compositor shows err */
};

static struct lhost *s_hosts[LH_MAX];
static spinlock_t s_hosts_lock = SPINLOCK_INIT;
static int s_next_id = 1;

static uint64_t lh_now(void) { return uptime_ns() / 1000000ull; }
unsigned long flua_uptime_ms(void) { return (unsigned long)lh_now(); }
void flua_panic(const char *msg) { boot_halt(msg); }

static void scopy(char *d, const char *s, uint32_t cap)
{
    uint32_t k = 0;
    if (!cap) return;
    while (s && s[k] && k + 1 < cap) { d[k] = s[k]; k++; }
    d[k] = 0;
}

static struct lhost *host_of(lua_State *L) { return *(struct lhost **)lua_getextraspace(L); }

static void host_unref(struct lhost *h)
{
    uint64_t fl;
    spin_lock_irqsave(&s_hosts_lock, &fl);
    int left = --h->refs;
    if (!left)
        for (int i = 0; i < LH_MAX; i++) if (s_hosts[i] == h) s_hosts[i] = NULL;
    spin_unlock_irqrestore(&s_hosts_lock, fl);
    if (left) return;
    kfree(h->src);
    kfree(h);
}

static struct lhost *find_host(int id)
{
    for (int i = 0; i < LH_MAX; i++) if (s_hosts[i] && s_hosts[i]->id == id) return s_hosts[i];
    return NULL;
}

/* ---------------------------------------------------------- the console */

static void sink_print(struct lhost *h, const char *s, uint32_t n)
{
    uint64_t fl;
    spin_lock_irqsave(&h->lock, &fl);
    if (h->has_sink && h->sink.print) h->sink.print(h->sink.ctx, s, n);
    spin_unlock_irqrestore(&h->lock, fl);
}

void flua_write(const char *s, unsigned long n) { (void)s; (void)n; }   /* print is ours */

/* ------------------------------------------------------------- errors */

static const char *const tr[][2] = {
    { "C stack overflow", "trop d'appels imbriqu\xc3\xa9s" },
    { "stack overflow", "d\xc3\xa9" "bordement de pile (r\xc3\xa9" "cursion sans fin ?)" },
    { "not enough memory", "m\xc3\xa9moire insuffisante" },
    { "number has no integer representation", "ce nombre n'a pas de valeur enti\xc3\xa8re" },
    { "attempt to perform 'n//0'", "division enti\xc3\xa8re par z\xc3\xa9ro" },
    { "attempt to perform 'n%%0'", "reste d'une division par z\xc3\xa9ro" },
    { "attempt to index a ", "indexation impossible d'une valeur " },
    { "attempt to call a ", "appel impossible d'une valeur " },
    { "attempt to perform arithmetic on a ", "calcul impossible avec une valeur " },
    { "attempt to perform bitwise operation on a ", "op\xc3\xa9ration binaire impossible avec une valeur " },
    { "attempt to concatenate a ", "concat\xc3\xa9nation impossible d'une valeur " },
    { "attempt to get length of a ", "longueur impossible d'une valeur " },
    { "attempt to compare two ", "comparaison impossible de deux " },
    { "attempt to compare ", "comparaison impossible : " },
    { " values", " valeurs" },
    { "nil value", "nil" }, { "number value", "nombre" }, { "string value", "texte" }, { "table value", "table" },
    { "boolean value", "bool\xc3\xa9" "en" }, { "function value", "fonction" }, { "userdata value", "objet" },
    { "local '", "variable locale '" }, { "global '", "variable globale '" }, { "field '", "champ '" },
    { "method '", "m\xc3\xa9thode '" }, { "upvalue '", "variable '" }, { "constant '", "constante '" },
    { "bad argument #", "mauvais argument n\xc2\xb0" }, { " to '", " de '" },
    { "(number expected", "(nombre attendu" }, { "(string expected", "(texte attendu" },
    { "(table expected", "(table attendue" },
    { "(integer expected", "(entier attendu" }, { "(boolean expected", "(bool\xc3\xa9" "en attendu" },
    { "(function expected", "(fonction attendue" }, { "(value expected", "(valeur attendue" },
    { ", got no value)", ", rien re\xc3\xa7u)" }, { ", got nil)", ", re\xc3\xa7u nil)" },
    { ", got number)", ", re\xc3\xa7u un nombre)" },
    { ", got string)", ", re\xc3\xa7u un texte)" }, { ", got table)", ", re\xc3\xa7u une table)" },
    { ", got boolean)", ", re\xc3\xa7u un bool\xc3\xa9" "en)" }, { ", got function)", ", re\xc3\xa7u une fonction)" },
    { "invalid option ", "option inconnue " }, { "number expected", "nombre attendu" },
    { "unexpected symbol", "symbole inattendu" }, { "unfinished string", "texte non termin\xc3\xa9" },
    { "unfinished long string", "texte long non termin\xc3\xa9" },
    { "unfinished long comment", "commentaire long non termin\xc3\xa9" },
    { "malformed number", "nombre mal form\xc3\xa9" }, { "(to close ", "(pour fermer " },
    { " at line ", " de la ligne " },
    { " expected", " attendu" }, { " near ", " pr\xc3\xa8s de " }, { "<eof>", "<fin du programme>" },
    { "attempt to ", "tentative de " },
};

static void translate(const char *m, char *o, uint32_t max)
{
    uint32_t n = 0;
    while (*m && n + 1 < max) {
        int hit = 0;
        for (uint32_t k = 0; k < sizeof tr / sizeof tr[0]; k++) {
            const char *a = tr[k][0];
            if (a[0] == 'a' && !strcmp(a, "attempt to perform 'n%%0'")) a = "attempt to perform 'n%0'";
            uint32_t l = (uint32_t)strlen(a);
            if (!strncmp(m, a, l)) {
                for (const char *t = tr[k][1]; *t && n + 1 < max; t++) o[n++] = *t;
                m += l; hit = 1; break;
            }
        }
        if (!hit) o[n++] = *m++;
    }
    o[n] = 0;
}

/* « programme:12: texte » -> line 12 and « ligne 12 : texte » */
static int split_line(char *msg, uint32_t cap)
{
    static const char pre[] = "programme:";
    int line = 0;
    uint32_t j = sizeof pre - 1;
    if (strncmp(msg, pre, j) || msg[j] < '0' || msg[j] > '9') return 0;
    while (msg[j] >= '0' && msg[j] <= '9') line = line * 10 + (msg[j++] - '0');
    if (msg[j] != ':') return 0;
    const char *r = msg + j + 1;
    while (*r == ' ') r++;
    char t[400];
    char num[12];
    int q = 0, v = line;
    do { num[q++] = (char)('0' + v % 10); v /= 10; } while (v);
    uint32_t p = 0;
    memcpy(t, "ligne ", 6); p = 6;
    while (q) t[p++] = num[--q];
    t[p++] = ' '; t[p++] = ':'; t[p++] = ' ';
    scopy(t + p, r, sizeof t - p);
    scopy(msg, t, cap);
    return line;
}

/* The program stops (called on its thread, or by the compositor for a
 * program that does not answer). */
static void report(struct lhost *h, const char *msg0)
{
    if (h->dead) return;
    char msg[400];
    translate(msg0, msg, sizeof msg);
    int line = split_line(msg, sizeof msg);
    scopy(h->err, msg, sizeof h->err);
    h->err_line = line;
    uint64_t fl;
    spin_lock_irqsave(&h->lock, &fl);
    int sinked = h->has_sink && h->sink.error;
    if (sinked) h->sink.error(h->sink.ctx, msg, line);
    spin_unlock_irqrestore(&h->lock, fl);
    h->report_pending = !sinked;
    h->dead = 1;
    klog(LOG_WARN, "lua", "%s: %s", (const char *)h->name, (const char *)msg);
}

static void hook(lua_State *L, lua_Debug *ar)
{
    (void)ar;
    struct lhost *h = host_of(L);
    if (h->abort) lc_longjmp(h->kill_jb, 1);
    if (h->deadline && lh_now() > h->deadline) {
        h->abort = 1;
        h->overtime = 1;
        lc_longjmp(h->kill_jb, 1);
    }
}

/* Call the function under its nargs arguments; 0 if it failed (stopped). */
static int pcall(struct lhost *h, int nargs, int nres)
{
    lua_State *L = h->L;
    if (lua_pcall(L, nargs, nres, 0) != LUA_OK) {
        const char *m = lua_tostring(L, -1);
        report(h, m ? m : "erreur");
        lua_pop(L, 1);
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------- window tables */

static char s_winkey;                      /* address = key of the lwin pointer */

static struct lwin *chk_win(lua_State *L, int i)
{
    luaL_checktype(L, i, LUA_TTABLE);
    lua_rawgetp(L, i, &s_winkey);
    struct lwin *w = lua_touserdata(L, -1);
    lua_pop(L, 1);
    if (!w) luaL_error(L, "ce n'est pas une fen\xc3\xaatre");
    return w;
}

/* push window w's method `name` and the window; 0 if there is none */
static int method(struct lhost *h, struct lwin *w, const char *name)
{
    lua_State *L = h->L;
    lua_rawgeti(L, LUA_REGISTRYINDEX, w->ref);
    lua_getfield(L, -1, name);
    if (!lua_isfunction(L, -1)) { lua_pop(L, 2); return 0; }
    lua_insert(L, -2);                     /* function, window */
    return 1;
}

static int has_method(struct lhost *h, struct lwin *w, const char *name)
{
    lua_State *L = h->L;
    lua_rawgeti(L, LUA_REGISTRYINDEX, w->ref);
    lua_getfield(L, -1, name);
    int r = lua_isfunction(L, -1);
    lua_pop(L, 2);
    return r;
}

static void refresh_flags(struct lhost *h)
{
    for (int i = 0; i < LH_WIN_MAX; i++) {
        struct lwin *w = &h->win[i];
        if (!w->open) continue;
        w->has_anim = has_method(h, w, "animer");
        w->has_second = has_method(h, w, "seconde");
        w->has_close = has_method(h, w, "fermeture");
    }
}

/* ------------------------------------------------------------ requests */

static const char *key_name(const appkey_t *k, char *buf)
{
    switch (k->code) {
    case AK_ENTER: return "entree";
    case AK_BACKSPACE: return "retour";
    case AK_DELETE: return "suppr";
    case AK_TAB: return "tab";
    case AK_ESC: return "echap";
    case AK_LEFT: return "gauche";
    case AK_RIGHT: return "droite";
    case AK_UP: return "haut";
    case AK_DOWN: return "bas";
    case AK_HOME: return "debut";
    case AK_END: return "fin";
    case AK_PGUP: return "pgprec";
    case AK_PGDN: return "pgsuiv";
    case AK_F2: return "f2";
    case AK_F3: return "f3";
    case AK_F5: return "f5";
    case AK_F10: return "f10";
    case AK_F12: return "f12";
    case AK_CHAR: {
        unsigned char c = (unsigned char)k->ch;
        if (c == ' ') return "espace";
        if (c > 0 && c < 27 && (k->mods & AK_MOD_CTRL)) c = (unsigned char)(c + 96);   /* Ctrl+lettre */
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + 32);
        uint32_t n = app_key_utf8((char)c, buf);
        buf[n] = 0;
        return buf;
    }
    default: return "";
    }
}

static void push_key(lua_State *L, const appkey_t *k)
{
    char b[8], cb[8];
    lua_createtable(L, 0, 8);
    lua_pushstring(L, key_name(k, b)); lua_setfield(L, -2, "touche");
    if (k->code == AK_CHAR && (unsigned char)k->ch >= 32 && !(k->mods & AK_MOD_CTRL)) {
        uint32_t n = app_key_utf8(k->ch, cb);
        lua_pushlstring(L, cb, n); lua_setfield(L, -2, "car");
    }
    lua_pushboolean(L, (k->mods & AK_MOD_CTRL) != 0); lua_setfield(L, -2, "ctrl");
    lua_pushboolean(L, (k->mods & AK_MOD_SHIFT) != 0); lua_setfield(L, -2, "maj");
    lua_pushboolean(L, (k->mods & AK_MOD_ALT) != 0); lua_setfield(L, -2, "alt");
    lua_pushinteger(L, k->code); lua_setfield(L, -2, "_code");
    lua_pushinteger(L, (unsigned char)k->ch); lua_setfield(L, -2, "_ch");
    lua_pushinteger(L, k->mods); lua_setfield(L, -2, "_mods");
}

static void install_api(lua_State *L);

static void do_request(struct lhost *h)
{
    lua_State *L = h->L;
    struct lwin *w = h->rw;
    int r = 0;
    switch (h->req) {
    case R_MAIN:
        if (luaL_loadbufferx(L, h->src, h->srclen, "=programme", "t") != LUA_OK) {
            report(h, lua_tostring(L, -1));
            lua_pop(L, 1);
            break;
        }
        pcall(h, 0, 0);
        break;
    case R_PAINT:
        if (app_canvas(w->h, &h->cv)) break;
        if (!method(h, w, "dessiner")) { app_fill(&h->cv, 0, 0, (int32_t)h->cv.w, (int32_t)h->cv.h, AW_BG); break; }
        h->painting = 1;
        pcall(h, 1, 0);
        h->painting = 0;
        break;
    case R_MOUSE: {
        static const char *const ev[] = { "appui", "relache", "deplace", "droit", "sortie" };
        if (!method(h, w, "souris")) break;
        lua_pushstring(L, ev[h->a1]); lua_pushinteger(L, h->a2); lua_pushinteger(L, h->a3);
        if (pcall(h, 4, 1)) { r = lua_toboolean(L, -1); lua_pop(L, 1); }
        break;
    }
    case R_WHEEL:
        if (!method(h, w, "molette")) break;
        lua_pushinteger(L, h->a1); lua_pushinteger(L, h->a2); lua_pushinteger(L, h->a3);
        if (pcall(h, 4, 1)) { r = lua_toboolean(L, -1); lua_pop(L, 1); }
        break;
    case R_KEY:
        if (!method(h, w, "clavier")) break;
        push_key(L, &h->key);
        if (pcall(h, 2, 1)) { r = lua_toboolean(L, -1); lua_pop(L, 1); }
        break;
    case R_ANIM:
    case R_SECOND:
        if (!method(h, w, h->req == R_ANIM ? "animer" : "seconde")) break;
        if (pcall(h, 1, 1)) { r = lua_toboolean(L, -1); lua_pop(L, 1); }
        break;
    case R_CLOSE:
        r = 1;
        if (!method(h, w, "fermeture")) break;
        if (pcall(h, 1, 1)) { r = !(lua_isboolean(L, -1) && !lua_toboolean(L, -1)); lua_pop(L, 1); }
        break;
    case R_MENU:
        if (!method(h, w, "menu")) break;
        lua_pushinteger(L, h->a1);
        if (pcall(h, 2, 1)) { r = lua_toboolean(L, -1); lua_pop(L, 1); }
        break;
    case R_DLG: {                          /* a1: 1 yes, 0 no; s1: the field's text */
        int ref = w->dlg_ref;
        w->dlg_ref = LUA_NOREF;
        if (ref == LUA_NOREF) break;
        lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
        luaL_unref(L, LUA_REGISTRYINDEX, ref);
        if (!lua_isfunction(L, -1)) { lua_pop(L, 1); break; }
        if (w->dlg_field) { if (h->a1) lua_pushstring(L, h->s1); else lua_pushnil(L); }
        else lua_pushboolean(L, h->a1);
        if (pcall(h, 1, 1)) { r = lua_toboolean(L, -1); lua_pop(L, 1); }
        break;
    }
    case R_POP: {
        int ref = w->pop_ref;
        w->pop_ref = LUA_NOREF;
        if (ref == LUA_NOREF) break;
        lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
        luaL_unref(L, LUA_REGISTRYINDEX, ref);
        if (!lua_isfunction(L, -1)) { lua_pop(L, 1); break; }
        if (h->a1 >= 0) lua_pushinteger(L, h->a1); else lua_pushnil(L);
        if (pcall(h, 1, 1)) { r = lua_toboolean(L, -1); lua_pop(L, 1); }
        break;
    }
    default: break;
    }
    if (!h->dead) refresh_flags(h);
    lua_settop(L, 0);
    h->result = r;
}

#define MSG_MAIN_SLOW "le programme a calcul\xc3\xa9 plus de 5 secondes sans rendre la main " \
                      "(boucle sans fin ?) : il a \xc3\xa9t\xc3\xa9 arr\xc3\xaat\xc3\xa9"
#define MSG_SLOW "le programme ne r\xc3\xa9pond plus (une fonction a dur\xc3\xa9 plus de 3 secondes, " \
                 "boucle sans fin ?) : il a \xc3\xa9t\xc3\xa9 arr\xc3\xaat\xc3\xa9"

static void sink_ended(struct lhost *h)
{
    uint64_t fl;
    spin_lock_irqsave(&h->lock, &fl);
    if (h->has_sink && h->sink.ended) h->sink.ended(h->sink.ctx);
    h->has_sink = 0;
    spin_unlock_irqrestore(&h->lock, fl);
}

static void lh_thread(void *arg)
{
    struct lhost *h = arg;
    if (lc_setjmp(h->kill_jb) == 0) {
        for (;;) {
            event_wait(&h->go);
            if (h->req == R_QUIT) break;
            h->result = 0;
            if (!h->dead) do_request(h);
            h->deadline = 0;
            event_set(&h->done);
        }
        flua_close(h->L);
    } else {
        h->killed = 1;
        h->deadline = 0;
        /* reported here, before the console is let go (sink_ended) */
        if (h->overtime) report(h, h->req == R_MAIN ? MSG_MAIN_SLOW : MSG_SLOW);
        flua_discard(h->L);
        event_set(&h->done);
    }
    h->L = NULL;
    sink_ended(h);
    host_unref(h);
}

/* ------------------------------------------------------ compositor side */

static void err_window(const char *name, const char *msg);

static void send_quit(struct lhost *h)
{
    if (h->quit_sent) return;
    h->quit_sent = 1;
    h->req = R_QUIT;                       /* harmless if the thread has already gone */
    event_set(&h->go);
    host_unref(h);                         /* the compositor's reference */
}

/* What the compositor does after a call: close windows of a program that
 * stopped, close windows it asked to close, end it when none is left. */
static void after_call(struct lhost *h)
{
    if (h->dead && !h->closing) {
        h->closing = 1;
        if (h->report_pending) { h->report_pending = 0; err_window(h->name, h->err); }
        for (int i = 0; i < LH_WIN_MAX; i++)
            if (h->win[i].open && h->win[i].h >= 0) wm_destroy_window(h->win[i].h);
    }
    for (int i = 0; i < LH_WIN_MAX; i++) {
        struct lwin *w = &h->win[i];
        if (w->open && w->close_pending) { w->close_pending = 0; wm_destroy_window(w->h); }
    }
    int any = 0;
    for (int i = 0; i < LH_WIN_MAX; i++) if (h->win[i].open) any = 1;
    if (!any) send_quit(h);
}

static int lh_call(struct lhost *h, int req, struct lwin *w, uint32_t budget)
{
    if (h->dead || h->killed || h->quit_sent) return 0;
    uint64_t fl;
    h->req = req;
    h->rw = w;
    h->deadline = lh_now() + budget;
    spin_lock_irqsave(&h->lock, &fl);
    h->granted = 1;
    spin_unlock_irqrestore(&h->lock, fl);
    event_set(&h->go);
    int ok = event_wait_timeout(&h->done, budget + 700u);
    spin_lock_irqsave(&h->lock, &fl);
    h->granted = 0;
    spin_unlock_irqrestore(&h->lock, fl);
    if (!ok) h->abort = 1;
    if (!ok || h->killed) {
        h->killed = 1;
        report(h, req == R_MAIN ? MSG_MAIN_SLOW : MSG_SLOW);    /* no-op if the thread did */
    }
    int r = h->result;
    after_call(h);
    return r;
}

static struct lwin *win_of(int handle, void *ctx)
{
    struct lwin *w = ctx;
    return (w && w->open && w->h == handle) ? w : NULL;
}

static void paint_overlays(struct lwin *w)
{
    app_canvas_t c;
    if (app_canvas(w->h, &c)) return;
    app_menu_paint(&c, &w->pop);
    app_dialog_paint(&c, &w->dlg);
}

static void op_paint(int handle, void *ctx)
{
    struct lwin *w = win_of(handle, ctx);
    if (!w) return;
    lh_call(w->host, R_PAINT, w, LH_BUDGET_MS);
    if (w->open) paint_overlays(w);
}

static void call_redraw(struct lwin *w, int req)
{
    if (lh_call(w->host, req, w, LH_BUDGET_MS) && w->open) appwin_invalidate(w->h);
}

static void dlg_answer(struct lwin *w, int r)
{
    char t[APP_FIELD_MAX];
    scopy(t, w->dlg.field.text, sizeof t);
    w->dlg.open = 0;
    w->host->a1 = r == APP_DLG_YES;
    w->host->s1 = t;
    appwin_invalidate(w->h);
    call_redraw(w, R_DLG);
}

static void op_mouse(int handle, void *ctx, int32_t cx, int32_t cy, uint8_t buttons)
{
    struct lwin *w = win_of(handle, ctx);
    if (!w) return;
    struct lhost *h = w->host;
    int pressed = (buttons & 1) && !(w->buttons & 1);
    int rpressed = (buttons & 2) && !(w->buttons & 2);
    int released = !(buttons & 1) && (w->buttons & 1);
    w->buttons = buttons;
    if (w->dlg.open) {
        app_canvas_t c;
        if (app_canvas(handle, &c)) return;
        int r = app_dialog_mouse(&w->dlg, (int32_t)c.w, (int32_t)c.h, cx, cy, pressed);
        if (r != APP_DLG_NONE) dlg_answer(w, r);
        appwin_invalidate(handle);
        return;
    }
    if (w->pop.open) {
        int id = app_menu_mouse(&w->pop, cx, cy, pressed);
        if (id >= 0 || id == APP_MENU_CLOSED) {
            w->pop.open = 0;
            h->a1 = id >= 0 ? id : -1;
            call_redraw(w, R_POP);
        }
        appwin_invalidate(handle);
        return;
    }
    h->a2 = cx; h->a3 = cy;
    if (pressed) h->a1 = 0;
    else if (rpressed) h->a1 = 3;
    else if (released) h->a1 = 1;
    else h->a1 = 2;
    call_redraw(w, R_MOUSE);
    if (w->open && (w->pop.open || w->dlg.open)) appwin_invalidate(handle);
}

static int op_key(int handle, void *ctx, const appkey_t *k)
{
    struct lwin *w = win_of(handle, ctx);
    if (!w) return 0;
    if (w->dlg.open) {
        int r = app_dialog_key(&w->dlg, k);
        if (r != APP_DLG_NONE) dlg_answer(w, r);
        appwin_invalidate(handle);
        return 1;
    }
    if (w->pop.open) {
        int id = app_menu_key(&w->pop, k);
        if (id >= 0 || id == APP_MENU_CLOSED) {
            w->pop.open = 0;
            w->host->a1 = id >= 0 ? id : -1;
            call_redraw(w, R_POP);
        }
        appwin_invalidate(handle);
        return 1;
    }
    w->host->key = *k;
    call_redraw(w, R_KEY);
    if (w->open && (w->pop.open || w->dlg.open)) appwin_invalidate(handle);
    return 1;
}

static void op_wheel(int handle, void *ctx, int32_t cx, int32_t cy, int32_t notches)
{
    struct lwin *w = win_of(handle, ctx);
    if (!w || w->dlg.open || w->pop.open) return;
    w->host->a1 = notches; w->host->a2 = cx; w->host->a3 = cy;
    call_redraw(w, R_WHEEL);
}

static void op_tick(int handle, void *ctx)
{
    struct lwin *w = win_of(handle, ctx);
    if (!w) return;
    struct lhost *h = w->host;
    if (h->dead || h->killed) { after_call(h); return; }
    if (w->close_pending) { after_call(h); return; }
    uint64_t now = lh_now();
    if (w->has_anim && now >= w->next_anim && !w->dlg.open) {
        w->next_anim = now + (h->fast ? 14u : 40u);
        call_redraw(w, R_ANIM);
        if (!w->open) return;
    }
    if (w->has_second) {
        int64_t s = (int64_t)time_now();
        if (s <= 0) s = (int64_t)(now / 1000);
        if (s != w->last_sec) {
            w->last_sec = s;
            call_redraw(w, R_SECOND);
        }
    }
}

static int op_close_request(int handle, void *ctx)
{
    struct lwin *w = win_of(handle, ctx);
    if (!w) return 1;
    struct lhost *h = w->host;
    if (h->dead || h->killed || !w->has_close) return 1;
    return lh_call(h, R_CLOSE, w, LH_BUDGET_MS);
}

static void op_destroyed(int handle, void *ctx)
{
    struct lwin *w = ctx;
    (void)handle;
    if (!w || !w->open) return;
    w->open = 0;
    w->h = -1;
    struct lhost *h = w->host;
    int any = 0;
    for (int i = 0; i < LH_WIN_MAX; i++) if (h->win[i].open) any = 1;
    if (!any) send_quit(h);
}

static int op_menu_items(int handle, void *ctx, int menu, app_menu_item_t *out, int max)
{
    struct lwin *w = win_of(handle, ctx);
    if (!w || menu < 0 || menu >= w->nmb) return 0;
    int n = 0;
    for (int i = 0; i < w->mbm[menu].n && n < max; i++) {
        int k = w->mbm[menu].first + i;
        if (!w->mbi[k].label) continue;
        out[n++] = (app_menu_item_t){ w->mbi[k].label, w->mbi[k].id, w->mbi[k].on, w->mbi[k].sep, 0,
                                      w->mbi[k].hint };
    }
    return n;
}

static void op_menu_cmd(int handle, void *ctx, int id)
{
    struct lwin *w = win_of(handle, ctx);
    if (!w) return;
    w->host->a1 = id;
    call_redraw(w, R_MENU);
}

static const appwin_ops_t s_win_ops = {
    .paint = op_paint, .mouse = op_mouse, .key = op_key, .wheel = op_wheel, .tick = op_tick,
    .destroyed = op_destroyed, .close_request = op_close_request,
    .menu_items = op_menu_items, .menu_cmd = op_menu_cmd,
};

/* ----------------------------------------------------- the API: helpers */

/* Functions that touch the WM, the fonts or the screen run only while the
 * compositor waits for this program. */
static struct lhost *granted(lua_State *L)
{
    struct lhost *h = host_of(L);
    if (!h->granted || h->abort) lc_longjmp(h->kill_jb, 1);
    return h;
}

/* A colour: 0xRRGGBB is opaque, 0xAARRGGBB (from rvb(r, g, b, a)) keeps its alpha. */
static uint32_t color_arg(lua_State *L, int i, uint32_t def)
{
    if (lua_isnoneornil(L, i)) return def;
    uint64_t v = (uint64_t)luaL_checkinteger(L, i);
    uint32_t c = (uint32_t)v;
    return (c >> 24) ? c : (c | 0xFF000000u);
}

static int ival(lua_State *L, int i)
{
    lua_Number n = luaL_checknumber(L, i);
    if (n > 1e7) return 10000000;
    if (n < -1e7) return -10000000;
    return (int)(n < 0 ? n - 0.5 : n + 0.5);
}
static int ivalopt(lua_State *L, int i, int def) { return lua_isnoneornil(L, i) ? def : ival(L, i); }

/* text style (FarfaOS 2 names): normale, grasse, petite, titre, grande,
 * enorme, fixe (monospace); words can be combined ("grande grasse"). */
static void style_arg(lua_State *L, int i, int *size, int *flags)
{
    *size = 14; *flags = 0;
    const char *s = lua_isstring(L, i) && !lua_isnumber(L, i) ? lua_tostring(L, i) : "";
    if (strstr(s, "titre")) { *size = 20; *flags |= AF_BOLD; }
    if (strstr(s, "grand")) *size = 18;
    if (strstr(s, "enorme")) { *size = 30; *flags |= AF_BOLD; }
    if (strstr(s, "petit")) *size = 12;
    if (strstr(s, "gras")) *flags |= AF_BOLD;
    if (strstr(s, "fixe") || strstr(s, "mono")) *flags |= AF_MONO;
}

static app_canvas_t *canvas(lua_State *L)
{
    struct lhost *h = granted(L);
    return h->painting ? &h->cv : NULL;
}

/* ------------------------------------------------------------ globals */

static int l_print(lua_State *L)
{
    struct lhost *h = host_of(L);
    int n = lua_gettop(L);
    luaL_Buffer b;
    luaL_buffinit(L, &b);
    for (int i = 1; i <= n; i++) {
        size_t l;
        const char *s = luaL_tolstring(L, i, &l);
        if (i > 1) luaL_addchar(&b, '\t');
        luaL_addlstring(&b, s, l);
        lua_pop(L, 1);
    }
    luaL_addchar(&b, '\n');
    luaL_pushresult(&b);
    size_t l;
    const char *s = lua_tolstring(L, -1, &l);
    if (h->has_sink) sink_print(h, s, (uint32_t)l);
    else klog(LOG_INFO, "lua", "%s: %s", (const char *)h->name, s);
    return 0;
}

static int l_rvb(lua_State *L)
{
    lua_Integer r = luaL_checkinteger(L, 1), g = luaL_checkinteger(L, 2), b = luaL_checkinteger(L, 3);
    lua_Integer a = luaL_optinteger(L, 4, 255);
#define CL(v) ((v) < 0 ? 0 : (v) > 255 ? 255 : (v))
    uint32_t c = ((uint32_t)CL(a) << 24) | ((uint32_t)CL(r) << 16) | ((uint32_t)CL(g) << 8) | (uint32_t)CL(b);
#undef CL
    if ((c >> 24) == 255) c &= 0xFFFFFFu;                 /* opaque: written 0xRRGGBB */
    else if (!(c >> 24)) c = 0x01000000u | (c & 0xFFFFFFu); /* fully transparent stays transparent */
    lua_pushinteger(L, c);
    return 1;
}

static int l_theme(lua_State *L)
{
    static const struct { const char *k; uint32_t v; } t[] = {
        { "fond", 0x202020 }, { "cote", 0x1B1B1B }, { "carte", 0x2B2B2B }, { "champ", 0x1F1F1F },
        { "texte", 0xFFFFFF }, { "texte2", 0xDADADA }, { "texte3", 0xB0B0B0 }, { "lien", 0x7FD0FF },
        { "bordure", 0x3A3A3A }, { "survol", 0x323232 }, { "erreur", 0xFF6B6B }, { "succes", 0x3DD68C },
    };
    lua_createtable(L, 0, 14);
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) { lua_pushinteger(L, t[i].v); lua_setfield(L, -2, t[i].k); }
    lua_pushinteger(L, AW_ACCENT & 0xFFFFFFu); lua_setfield(L, -2, "accent");
    lua_pushboolean(L, 1); lua_setfield(L, -2, "sombre");
    return 1;
}

/* ------------------------------------------------------------ fenetre */

static int l_fen_ouvrir(lua_State *L)
{
    struct lhost *h = granted(L);
    const char *title = luaL_checkstring(L, 1);
    int cw = ivalopt(L, 2, 480), ch = ivalopt(L, 3, 320);
    if (cw < 120) cw = 120;
    if (ch < 60) ch = 60;
    if (cw > 3000) cw = 3000;
    if (ch > 2000) ch = 2000;
    struct lwin *w = NULL;
    for (int i = 0; i < LH_WIN_MAX; i++) if (!h->win[i].open && h->win[i].h < 0) { w = &h->win[i]; break; }
    if (!w) return luaL_error(L, "trop de fen\xc3\xaatres (%d au plus par programme)", LH_WIN_MAX);
    static int cascade;
    int32_t off = (cascade++ % 6) * 28;
    uint32_t ww = (uint32_t)cw + 2u * WM_BORDER_WIDTH, wh = (uint32_t)ch + WM_TITLEBAR_HEIGHT + WM_BORDER_WIDTH;
    int32_t sw = (int32_t)fb_get_width(), sh = (int32_t)fb_get_height();
    int32_t x = sw > (int32_t)ww ? (sw - (int32_t)ww) / 2 + 160 + off : 0;     /* right of centre: */
    int32_t y = sh > (int32_t)wh + 60 ? (sh - 48 - (int32_t)wh) / 3 + off : 0; /* the Atelier stays visible */
    if (x + (int32_t)ww > sw) x = sw > (int32_t)ww ? sw - (int32_t)ww : 0;
    int hd = wm_create_window(title, x, y, ww, wh, WM_DEFAULT_FLAGS);
    if (hd < 0) return luaL_error(L, "impossible d'ouvrir une fen\xc3\xaatre de plus");
    memset(w, 0, sizeof *w);
    w->host = h;
    w->h = hd;
    w->dlg_ref = w->pop_ref = LUA_NOREF;
    w->open = 1;
    if (appwin_attach(hd, &s_win_ops, w)) { wm_destroy_window(hd); w->open = 0; w->h = -1;
                                            return luaL_error(L, "impossible d'ouvrir une fen\xc3\xaatre de plus"); }
    appwin_set_kind(hd, APPK_LUAPROG);
    lua_createtable(L, 0, 4);
    lua_pushlightuserdata(L, w);
    lua_rawsetp(L, -2, &s_winkey);
    luaL_setmetatable(L, "farfa.fenetre");
    lua_pushvalue(L, -1);
    w->ref = luaL_ref(L, LUA_REGISTRYINDEX);
    wm_raise_window(hd);
    wm_focus_window(hd);
    return 1;
}

static int l_fen_redessiner(lua_State *L)
{
    struct lwin *w = chk_win(L, 1);
    if (w->open) appwin_invalidate(w->h);
    return 0;
}
static int l_fen_titre(lua_State *L)
{
    struct lwin *w = chk_win(L, 1);
    granted(L);
    if (w->open) wm_set_title(w->h, luaL_checkstring(L, 2));
    return 0;
}
static int l_fen_taille(lua_State *L)
{
    struct lwin *w = chk_win(L, 1);
    granted(L);
    lua_pushinteger(L, w->open ? (lua_Integer)wm_get_client_width(w->h) : 0);
    lua_pushinteger(L, w->open ? (lua_Integer)appwin_client_h(w->h) : 0);
    return 2;
}
static int l_fen_dimensions(lua_State *L)
{
    struct lwin *w = chk_win(L, 1);
    granted(L);
    int cw = ival(L, 2), ch = ival(L, 3);
    if (cw < 120 || ch < 60 || cw > 3000 || ch > 2000 || !w->open) return 0;
    uint32_t top = (uint32_t)wm_get_client_height(w->h) - appwin_client_h(w->h);
    wm_resize_window(w->h, (uint32_t)cw + 2u * WM_BORDER_WIDTH,
                     (uint32_t)ch + top + WM_TITLEBAR_HEIGHT + WM_BORDER_WIDTH);
    return 0;
}
static int l_fen_limites(lua_State *L) { chk_win(L, 1); return 0; }   /* kept for FarfaOS 2 programs */
static int l_fen_fermer(lua_State *L) { struct lwin *w = chk_win(L, 1); if (w->open) w->close_pending = 1; return 0; }
static int l_fen_ouverte(lua_State *L) { struct lwin *w = chk_win(L, 1); lua_pushboolean(L, w->open); return 1; }
static int l_fen_active(lua_State *L)
{
    struct lwin *w = chk_win(L, 1);
    granted(L);
    lua_pushboolean(L, w->open && wm_get_focused_window() == w->h);
    return 1;
}
static int l_fen_premier(lua_State *L)
{
    struct lwin *w = chk_win(L, 1);
    granted(L);
    if (w->open) { wm_raise_window(w->h); wm_focus_window(w->h); }
    return 0;
}

/* f:menus{ { "Fichier", { "Nouveau\tCtrl+N", 1 }, { "-" }, { "Quitter", 2 } }, ... } */
static int l_fen_menus(lua_State *L)
{
    struct lwin *w = chk_win(L, 1);
    struct lhost *h = granted(L);
    (void)h;
    if (!w->open) return 0;
    int had = w->nmb > 0;
    w->nmb = 0; w->nmbi = 0;
    uint32_t o = 0;
    if (!lua_isnoneornil(L, 2)) {
        luaL_checktype(L, 2, LUA_TTABLE);
        int nm = (int)lua_rawlen(L, 2);
        if (nm > APP_MENUBAR_MAX) nm = APP_MENUBAR_MAX;
        for (int m = 1; m <= nm; m++) {
            lua_rawgeti(L, 2, m);
            luaL_checktype(L, -1, LUA_TTABLE);
            lua_rawgeti(L, -1, 1);
            size_t l;
            const char *t = luaL_tolstring(L, -1, &l);
            if (o + l + 1 > LH_MB_TEXT) return luaL_error(L, "menus : trop de texte");
            memcpy(w->mbtext + o, t, l + 1);
            w->mb[w->nmb].title = w->mbtext + o;
            char k = t[0];
            if (k >= 'A' && k <= 'Z') k = (char)(k + 32);
            w->mb[w->nmb].key = (k >= 'a' && k <= 'z') ? k : 0;
            o += (uint32_t)l + 1;
            lua_pop(L, 2);
            w->mbm[w->nmb].first = (int16_t)w->nmbi;
            int n = (int)lua_rawlen(L, -1), sep = 0;
            for (int k2 = 2; k2 <= n; k2++) {
                lua_rawgeti(L, -1, k2);
                if (!lua_istable(L, -1))
                    return luaL_error(L, "menu : chaque \xc3\xa9l\xc3\xa9ment est une table "
                                         "{ \"texte\", num\xc3\xa9ro }");
                lua_rawgeti(L, -1, 1);
                t = luaL_tolstring(L, -1, &l);
                if (!strcmp(t, "-")) { sep = 1; lua_pop(L, 3); continue; }
                if (w->nmbi >= (int)(sizeof w->mbi / sizeof w->mbi[0]) || o + l + 1 > LH_MB_TEXT)
                    return luaL_error(L, "menus : trop d'\xc3\xa9l\xc3\xa9ments");
                memcpy(w->mbtext + o, t, l + 1);
                char *lab = w->mbtext + o, *tab = strchr(lab, '\t');
                o += (uint32_t)l + 1;
                lua_pop(L, 2);
                if (tab) *tab = 0;
                w->mbi[w->nmbi].label = lab;
                w->mbi[w->nmbi].hint = tab ? tab + 1 : NULL;
                lua_rawgeti(L, -1, 2); w->mbi[w->nmbi].id = (int)lua_tointeger(L, -1); lua_pop(L, 1);
                lua_getfield(L, -1, "inactif"); w->mbi[w->nmbi].on = !lua_toboolean(L, -1); lua_pop(L, 1);
                w->mbi[w->nmbi].sep = (uint8_t)sep;
                sep = 0;
                w->nmbi++;
                lua_pop(L, 1);
            }
            w->mbm[w->nmb].n = (int16_t)(w->nmbi - w->mbm[w->nmb].first);
            w->nmb++;
            lua_pop(L, 1);
        }
    }
    uint32_t before = appwin_client_h(w->h);
    appwin_set_menubar(w->h, w->mb, w->nmb);
    if (!had && w->nmb) {                  /* keep the client height the program asked for */
        int32_t x, y; uint32_t ww, wh;
        if (!wm_get_window_rect(w->h, &x, &y, &ww, &wh))
            wm_resize_window(w->h, ww, wh + (before - appwin_client_h(w->h)));
    }
    appwin_invalidate(w->h);
    return 0;
}

/* f:message(titre, texte [, fonction]) and f:saisie(titre, question, defaut, fonction) */
static int show_dialog(lua_State *L, int field)
{
    struct lwin *w = chk_win(L, 1);
    granted(L);
    if (!w->open) return 0;
    const char *title = luaL_checkstring(L, 2), *text = luaL_optstring(L, 3, "");
    int fi = field ? 5 : 4;
    if (w->dlg_ref != LUA_NOREF) { luaL_unref(L, LUA_REGISTRYINDEX, w->dlg_ref); w->dlg_ref = LUA_NOREF; }
    if (lua_isfunction(L, fi)) { lua_pushvalue(L, fi); w->dlg_ref = luaL_ref(L, LUA_REGISTRYINDEX); }
    app_dialog_show(&w->dlg, 1, title, text, field ? "OK" : "OK", field ? "Annuler" : NULL, 0);
    w->dlg_field = field;
    if (field) {
        w->dlg.field_on = 1;
        app_field_set(&w->dlg.field, luaL_optstring(L, 4, ""));
        w->dlg.field.focused = 1;
        w->dlg.field.select_all = 1;
    }
    appwin_invalidate(w->h);
    return 0;
}
static int l_fen_message(lua_State *L) { return show_dialog(L, 0); }
static int l_fen_saisie(lua_State *L) { return show_dialog(L, 1); }

/* f:menu_contextuel(x, y, { { "Supprimer", 1 }, ... }, fonction(choix)) */
static int l_fen_menu_ctx(lua_State *L)
{
    struct lwin *w = chk_win(L, 1);
    granted(L);
    if (!w->open) return 0;
    int x = ival(L, 2), y = ival(L, 3);
    luaL_checktype(L, 4, LUA_TTABLE);
    app_menu_item_t it[APP_MENU_MAX];
    int n = 0, sep = 0;
    uint32_t o = 0;
    for (int k = 1; k <= (int)lua_rawlen(L, 4) && n < APP_MENU_MAX; k++) {
        lua_rawgeti(L, 4, k);
        if (!lua_istable(L, -1)) { lua_pop(L, 1); continue; }
        lua_rawgeti(L, -1, 1);
        size_t l;
        const char *t = luaL_tolstring(L, -1, &l);
        if (!strcmp(t, "-")) { sep = 1; lua_pop(L, 3); continue; }
        if (o + l + 1 > LH_POP_TEXT) { lua_pop(L, 3); break; }
        memcpy(w->poptext + o, t, l + 1);
        lua_pop(L, 2);
        lua_rawgeti(L, -1, 2);
        it[n] = (app_menu_item_t){ w->poptext + o, (int)lua_tointeger(L, -1), 1, (uint8_t)sep, 0, NULL };
        lua_pop(L, 2);
        o += (uint32_t)l + 1;
        sep = 0;
        n++;
    }
    if (!n) return 0;
    if (w->pop_ref != LUA_NOREF) luaL_unref(L, LUA_REGISTRYINDEX, w->pop_ref);
    w->pop_ref = LUA_NOREF;
    if (lua_isfunction(L, 5)) { lua_pushvalue(L, 5); w->pop_ref = luaL_ref(L, LUA_REGISTRYINDEX); }
    app_menu_show(&w->pop, x, y, it, n, (int32_t)wm_get_client_width(w->h), (int32_t)appwin_client_h(w->h));
    appwin_invalidate(w->h);
    return 0;
}

static const luaL_Reg fen_m[] = {
    { "redessiner", l_fen_redessiner }, { "titre", l_fen_titre }, { "taille", l_fen_taille },
    { "dimensions", l_fen_dimensions }, { "limites", l_fen_limites }, { "fermer", l_fen_fermer },
    { "ouverte", l_fen_ouverte }, { "active", l_fen_active }, { "premier_plan", l_fen_premier },
    { "menus", l_fen_menus }, { "message", l_fen_message }, { "saisie", l_fen_saisie },
    { "menu_contextuel", l_fen_menu_ctx }, { NULL, NULL } };
static const luaL_Reg fen_f[] = { { "ouvrir", l_fen_ouvrir }, { NULL, NULL } };

/* ------------------------------------------------------------- dessin */

static int l_fond(lua_State *L)
{
    app_canvas_t *c = canvas(L);
    if (c) app_fill(c, 0, 0, (int32_t)c->w, (int32_t)c->h, color_arg(L, 1, AW_BG));
    return 0;
}
static int l_rect(lua_State *L)
{
    app_canvas_t *c = canvas(L);
    if (c) app_fill(c, ival(L, 1), ival(L, 2), ival(L, 3), ival(L, 4), color_arg(L, 5, AW_TEXT));
    return 0;
}
static int l_rect_arrondi(lua_State *L)
{
    app_canvas_t *c = canvas(L);
    int r = ival(L, 5);
    if (c) app_round(c, ival(L, 1), ival(L, 2), ival(L, 3), ival(L, 4), (uint32_t)(r < 0 ? 0 : r),
                     color_arg(L, 6, AW_TEXT));
    return 0;
}
/* contour(x, y, l, h, couleur) or contour(x, y, l, h, rayon, couleur) */
static int l_contour(lua_State *L)
{
    app_canvas_t *c = canvas(L);
    if (!c) return 0;
    int x = ival(L, 1), y = ival(L, 2), w = ival(L, 3), h = ival(L, 4);
    if (w <= 0 || h <= 0) return 0;
    if (lua_gettop(L) >= 6) {
        int r = ival(L, 5);
        gfx_draw_rounded_rect(&c->s, x, y, (uint32_t)w, (uint32_t)h, (uint32_t)(r < 0 ? 0 : r), 1,
                              color_arg(L, 6, AW_TEXT));
    } else app_frame(c, x, y, w, h, color_arg(L, 5, AW_TEXT));
    return 0;
}
static int l_cercle(lua_State *L)
{
    app_canvas_t *c = canvas(L);
    int r = ival(L, 3);
    if (c && r > 0) gfx_fill_circle(&c->s, ival(L, 1), ival(L, 2), r, color_arg(L, 4, AW_TEXT));
    return 0;
}
/* anneau(cx, cy, r, epaisseur, couleur) */
static int l_anneau(lua_State *L)
{
    app_canvas_t *c = canvas(L);
    int r = ival(L, 3), e = ival(L, 4);
    if (!c || r <= 0 || e <= 0) return 0;
    gfx_draw_rounded_rect(&c->s, ival(L, 1) - r, ival(L, 2) - r, (uint32_t)(2 * r), (uint32_t)(2 * r),
                          (uint32_t)r, (uint32_t)e, color_arg(L, 5, AW_TEXT));
    return 0;
}
/* ligne(x1, y1, x2, y2, couleur [, epaisseur]) */
static int l_ligne(lua_State *L)
{
    app_canvas_t *c = canvas(L);
    if (!c) return 0;
    int e = ivalopt(L, 6, 1);
    if (e < 1) e = 1;
    if (e > 64) e = 64;
    gfx_draw_line(&c->s, ival(L, 1), ival(L, 2), ival(L, 3), ival(L, 4), (uint32_t)e, color_arg(L, 5, AW_TEXT));
    return 0;
}
/* texte(x, y, texte, couleur, style) -> x after the text */
static int l_texte(lua_State *L)
{
    app_canvas_t *c = canvas(L);
    int sz, fl, x = ival(L, 1);
    style_arg(L, 5, &sz, &fl);
    const char *s = luaL_tolstring(L, 3, NULL);
    int wdt = c ? app_text(c, x, ival(L, 2), s, sz, fl, color_arg(L, 4, AW_TEXT)) : app_text_w(s, sz, fl);
    lua_pushinteger(L, x + wdt);
    return 1;
}
/* texte_centre(x, y, largeur, texte, couleur, style) */
static int l_texte_centre(lua_State *L)
{
    app_canvas_t *c = canvas(L);
    int sz, fl;
    style_arg(L, 6, &sz, &fl);
    const char *s = luaL_tolstring(L, 4, NULL);
    int tw = app_text_w(s, sz, fl);
    if (c) app_text(c, ival(L, 1) + (ival(L, 3) - tw) / 2, ival(L, 2), s, sz, fl, color_arg(L, 5, AW_TEXT));
    return 0;
}
/* texte_tronque(x, y, texte, largeur_max, couleur, style): cut with « … » */
static int l_texte_tronque(lua_State *L)
{
    app_canvas_t *c = canvas(L);
    int sz, fl;
    style_arg(L, 6, &sz, &fl);
    if (c) app_text_fit(c, ival(L, 1), ival(L, 2), ival(L, 4), luaL_tolstring(L, 3, NULL), sz, fl,
                        color_arg(L, 5, AW_TEXT));
    return 0;
}
/* texte_long(x, y, largeur, texte, couleur, style) -> lignes : passe à la ligne aux espaces */
static int l_texte_long(lua_State *L)
{
    app_canvas_t *c = canvas(L);
    int sz, fl;
    style_arg(L, 6, &sz, &fl);
    int n = app_text_wrap(c, ival(L, 1), ival(L, 2), ival(L, 3), luaL_checkstring(L, 4), sz, fl,
                          color_arg(L, 5, AW_TEXT), app_text_h(sz, fl) + 2);
    lua_pushinteger(L, n);
    return 1;
}
static int l_largeur_texte(lua_State *L)
{
    granted(L);
    int sz, fl;
    style_arg(L, 2, &sz, &fl);
    lua_pushinteger(L, app_text_w(luaL_tolstring(L, 1, NULL), sz, fl));
    return 1;
}
static int l_hauteur_police(lua_State *L)
{
    granted(L);
    int sz, fl;
    style_arg(L, 1, &sz, &fl);
    lua_pushinteger(L, app_text_h(sz, fl));
    return 1;
}
/* bouton(x, y, l, h, texte, style) ; style : "accent", "survol", "inactif" */
static int l_bouton(lua_State *L)
{
    app_canvas_t *c = canvas(L);
    if (!c) return 0;
    int x = ival(L, 1), y = ival(L, 2), w = ival(L, 3), h = ival(L, 4);
    const char *t = luaL_optstring(L, 5, ""), *st = luaL_optstring(L, 6, "");
    int accent = strstr(st, "accent") != NULL, hover = strstr(st, "survol") != NULL;
    int off = strstr(st, "inactif") != NULL;
    uint32_t bg = accent ? AW_ACCENT : 0xFF3A3A3Au, fg = accent ? 0xFF102030u : AW_TEXT;
    if (hover && !off && !accent) bg = 0xFF454545u;
    if (off) { bg = 0xFF2E2E2Eu; fg = 0xFF6A6A6Au; }
    app_round(c, x, y, w, h, 6, bg);
    if (hover && !off && accent) gfx_fill_rounded_rect(&c->s, x, y, (uint32_t)(w > 0 ? w : 0),
                                                       (uint32_t)(h > 0 ? h : 0), 6, 0x30FFFFFFu);
    if (!accent) gfx_draw_rounded_rect(&c->s, x, y, (uint32_t)(w > 0 ? w : 0), (uint32_t)(h > 0 ? h : 0), 6, 1,
                                       0xFF4A4A4Au);
    int tw = app_text_w(t, 14, 0), th = app_text_h(14, 0);
    app_text(c, x + (w - tw) / 2, y + (h - th) / 2 + 1, t, 14, accent ? AF_BOLD : 0, fg);
    return 0;
}

/* ------------------------------------------------------------- images */

struct limg { uint32_t w, h; uint32_t px[]; };

static struct limg *chk_img(lua_State *L, int i) { return luaL_checkudata(L, i, "farfa.image"); }

static struct limg *new_img(lua_State *L, int w, int h)
{
    if (w < 1 || h < 1 || w > 4096 || h > 4096) luaL_error(L, "image : taille de 1 \xc3\xa0 4096 points");
    struct limg *im = lua_newuserdatauv(L, sizeof *im + (size_t)w * (size_t)h * 4u, 0);
    im->w = (uint32_t)w; im->h = (uint32_t)h;
    luaL_setmetatable(L, "farfa.image");
    return im;
}

static void img_rect(struct limg *im, int x, int y, int w, int h, uint32_t c)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > (int)im->w) w = (int)im->w - x;
    if (y + h > (int)im->h) h = (int)im->h - y;
    if (w <= 0 || h <= 0) return;
    for (int j = 0; j < h; j++) {
        uint32_t *p = im->px + (uint32_t)(y + j) * im->w + (uint32_t)x;
        for (int i = 0; i < w; i++) p[i] = c;
    }
}

/* image.creer(l, h [, couleur]) */
static int l_img_creer(lua_State *L)
{
    struct limg *im = new_img(L, ival(L, 1), ival(L, 2));
    img_rect(im, 0, 0, (int)im->w, (int)im->h, color_arg(L, 3, 0x00000000u) | 0xFF000000u);
    if (lua_isnoneornil(L, 3)) memset(im->px, 0, (size_t)im->w * im->h * 4u);
    return 1;
}

static int resolve_path(lua_State *L, int i, char *out, uint32_t cap);

/* image.charger(dossier, nom) or image.charger("C:\\...\\photo.png") */
static int l_img_charger(lua_State *L)
{
    char p[FO_PATH_MAX];
    if (resolve_path(L, 1, p, sizeof p)) { lua_pushnil(L); lua_pushstring(L, "chemin refus\xc3\xa9"); return 2; }
    image_t img;
    memset(&img, 0, sizeof img);
    if (image_load(&img, p) || !img.pixels) { lua_pushnil(L); lua_pushstring(L, "image illisible"); return 2; }
    if (img.width > 4096 || img.height > 4096) { image_free(&img); return luaL_error(L, "image trop grande"); }
    struct limg *im = new_img(L, (int)img.width, (int)img.height);
    memcpy(im->px, img.pixels, (size_t)img.width * img.height * 4u);
    image_free(&img);
    return 1;
}

static int l_img_rect(lua_State *L)
{
    struct limg *im = chk_img(L, 1);
    img_rect(im, ival(L, 2), ival(L, 3), ival(L, 4), ival(L, 5), color_arg(L, 6, 0xFF000000u));
    return 0;
}
static int l_img_remplir(lua_State *L)
{
    struct limg *im = chk_img(L, 1);
    img_rect(im, 0, 0, (int)im->w, (int)im->h, color_arg(L, 2, 0xFF000000u));
    return 0;
}
static int l_img_taille(lua_State *L)
{
    struct limg *im = chk_img(L, 1);
    lua_pushinteger(L, im->w); lua_pushinteger(L, im->h);
    return 2;
}
/* img:pixel(x, y) -> couleur ; img:pixel(x, y, couleur) */
static int l_img_pixel(lua_State *L)
{
    struct limg *im = chk_img(L, 1);
    int x = ival(L, 2), y = ival(L, 3);
    if (x < 0 || y < 0 || x >= (int)im->w || y >= (int)im->h) { lua_pushnil(L); return 1; }
    uint32_t *p = im->px + (uint32_t)y * im->w + (uint32_t)x;
    if (lua_gettop(L) >= 4) { *p = color_arg(L, 4, 0); return 0; }
    uint32_t c = *p;
    lua_pushinteger(L, (c >> 24) == 0xFF ? (c & 0xFFFFFFu) : c);
    return 1;
}

/* dessin.image(img, x, y) */
static int l_dessin_image(lua_State *L)
{
    struct limg *im = chk_img(L, 1);
    app_canvas_t *c = canvas(L);
    if (!c) return 0;
    gfx_surface_t s;
    gfx_surface_init(&s, im->px, im->w, im->h, im->w);
    gfx_blit(&c->s, ival(L, 2), ival(L, 3), &s, 0, 0, im->w, im->h);
    return 0;
}

static const luaL_Reg dessin_f[] = {
    { "fond", l_fond }, { "rect", l_rect }, { "rect_arrondi", l_rect_arrondi }, { "contour", l_contour },
    { "cercle", l_cercle }, { "anneau", l_anneau }, { "ligne", l_ligne }, { "texte", l_texte },
    { "texte_centre", l_texte_centre }, { "texte_tronque", l_texte_tronque }, { "texte_long", l_texte_long },
    { "largeur_texte", l_largeur_texte }, { "hauteur_police", l_hauteur_police }, { "bouton", l_bouton },
    { "image", l_dessin_image }, { NULL, NULL } };
static const luaL_Reg img_m[] = { { "rect", l_img_rect }, { "remplir", l_img_remplir }, { "taille", l_img_taille },
    { "pixel", l_img_pixel }, { NULL, NULL } };
static const luaL_Reg img_f[] = { { "creer", l_img_creer }, { "charger", l_img_charger }, { NULL, NULL } };

/* -------------------------------------------------------------- champ */

static app_field_t *chk_field(lua_State *L, int i) { return luaL_checkudata(L, i, "farfa.champ"); }

static int l_champ_creer(lua_State *L)
{
    app_field_t *f = lua_newuserdatauv(L, sizeof *f, 0);
    memset(f, 0, sizeof *f);
    luaL_setmetatable(L, "farfa.champ");
    if (lua_isstring(L, 2)) app_field_set(f, lua_tostring(L, 2));
    return 1;
}
static int l_champ_texte(lua_State *L)
{
    app_field_t *f = chk_field(L, 1);
    lua_pushlstring(L, f->text, f->len);
    return 1;
}
static int l_champ_definir(lua_State *L) { app_field_set(chk_field(L, 1), luaL_optstring(L, 2, "")); return 0; }
/* c:dessiner(x, y, l, h, actif [, indication]) */
static int l_champ_dessiner(lua_State *L)
{
    app_field_t *f = chk_field(L, 1);
    app_canvas_t *c = canvas(L);
    f->focused = lua_toboolean(L, 6);
    if (c) app_field_paint(c, f, ival(L, 2), ival(L, 3), ival(L, 4), ival(L, 5), luaL_optstring(L, 7, ""));
    return 0;
}
/* c:clavier(t) with the t received by f:clavier -> true if something changed */
static int l_champ_clavier(lua_State *L)
{
    app_field_t *f = chk_field(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);
    appkey_t k;
    lua_getfield(L, 2, "_code"); k.code = (int)lua_tointeger(L, -1);
    lua_getfield(L, 2, "_ch"); k.ch = (char)lua_tointeger(L, -1);
    lua_getfield(L, 2, "_mods"); k.mods = (uint32_t)lua_tointeger(L, -1);
    lua_pop(L, 3);
    if ((k.mods & AK_MOD_CTRL) && k.code == AK_CHAR) {
        char c = k.ch;
        if (c > 0 && c < 27) c = (char)(c + 96);
        granted(L);
        if (c == 'c') { lua_pushboolean(L, app_field_copy(f)); return 1; }
        if (c == 'v') { lua_pushboolean(L, app_field_paste(f)); return 1; }
        if (c == 'x') { int r = app_field_copy(f); appkey_t d = { AK_DELETE, 0, 0 };
                        if (r && f->has_sel) app_field_key(f, &d); lua_pushboolean(L, r); return 1; }
    }
    lua_pushboolean(L, app_field_key(f, &k) == 1);
    return 1;
}
static int l_champ_clic(lua_State *L)
{
    granted(L);
    app_field_click(chk_field(L, 1), ival(L, 2));
    return 0;
}
static const luaL_Reg champ_m[] = { { "texte", l_champ_texte }, { "definir", l_champ_definir },
    { "changer", l_champ_definir }, { "dessiner", l_champ_dessiner }, { "clavier", l_champ_clavier },
    { "clic", l_champ_clic }, { NULL, NULL } };
static const luaL_Reg champ_f[] = { { "creer", l_champ_creer }, { NULL, NULL } };

/* -------------------------------------------------------------- temps */

static int l_ms(lua_State *L) { lua_pushinteger(L, (lua_Integer)lh_now()); return 1; }
static int l_date(lua_State *L)
{
    struct datetime d;
    time_t t = time_now_local();
    if (t <= 0) t = (time_t)(lh_now() / 1000);
    time_to_datetime(t, 0, &d);
    lua_createtable(L, 0, 8);
    lua_pushinteger(L, d.year); lua_setfield(L, -2, "annee");
    lua_pushinteger(L, d.month); lua_setfield(L, -2, "mois");
    lua_pushinteger(L, d.day); lua_setfield(L, -2, "jour");
    lua_pushinteger(L, d.hour); lua_setfield(L, -2, "heure");
    lua_pushinteger(L, d.minute); lua_setfield(L, -2, "minute");
    lua_pushinteger(L, d.second); lua_setfield(L, -2, "seconde");
    lua_pushinteger(L, d.weekday == 0 ? 7 : d.weekday); lua_setfield(L, -2, "jour_semaine");
    return 1;
}
static int l_rapide(lua_State *L) { host_of(L)->fast = lua_toboolean(L, 1); return 0; }
static const luaL_Reg temps_f[] = { { "ms", l_ms }, { "date", l_date }, { "rapide", l_rapide }, { NULL, NULL } };

/* ------------------------------------------------------------ fichier */

void lua_data_dir(const char *app_id, char *out, uint32_t cap);

/* Folder names: "donnees" (the application's own folder), "documents",
 * "images", "bureau", "telechargements", "musique", or a full path. */
static int dir_of(lua_State *L, const char *d, char *out, uint32_t cap)
{
    struct lhost *h = host_of(L);
    static const struct { const char *k, *p; } known[] = {
        { "documents", "C:\\Users\\Default\\Documents" }, { "images", "C:\\Users\\Default\\Pictures" },
        { "bureau", "C:\\Users\\Default\\Desktop" }, { "telechargements", "C:\\Users\\Default\\Downloads" },
        { "musique", "C:\\Users\\Default\\Music" }, { "videos", "C:\\Users\\Default\\Videos" },
    };
    if (!strcmp(d, "donnees")) { lua_data_dir(h->app_id, out, cap); return 0; }
    for (unsigned i = 0; i < sizeof known / sizeof known[0]; i++)
        if (!strcmp(d, known[i].k)) { scopy(out, known[i].p, cap); return 0; }
    if (((d[0] | 0x20) >= 'a' && (d[0] | 0x20) <= 'z') && d[1] == ':' && d[2] == '\\') { scopy(out, d, cap); return 0; }
    return -1;
}

/* (dossier, nom) or a single full path; i: the first argument */
static int resolve_path(lua_State *L, int i, char *out, uint32_t cap)
{
    const char *a = luaL_checkstring(L, i);
    if (lua_isnoneornil(L, i + 1)) return dir_of(L, a, out, cap);
    char d[FO_PATH_MAX];
    if (dir_of(L, a, d, sizeof d)) return -1;
    const char *n = luaL_checkstring(L, i + 1);
    if (strstr(n, "..")) return -1;
    char nn[FO_PATH_MAX];
    scopy(nn, n, sizeof nn);
    for (char *p = nn; *p; p++) if (*p == '/') *p = '\\';
    return fo_join(d, nn, out) ? -1 : 0;
}

static int fail(lua_State *L, const char *msg) { lua_pushnil(L); lua_pushstring(L, msg); return 2; }

static void ensure_dir(const char *p)
{
    struct vfs_stat st;
    if (vfs_stat(p, &st) == 0) return;
    char parent[FO_PATH_MAX];
    fo_parent(p, parent);
    if (parent[0] && strcmp(parent, p)) ensure_dir(parent);
    (void)vfs_create(p, VFS_DIRECTORY);
}

static int l_f_lire(lua_State *L)
{
    char p[FO_PATH_MAX];
    if (resolve_path(L, 1, p, sizeof p)) return fail(L, "chemin refus\xc3\xa9");
    uint32_t n;
    uint8_t *b = lua_read_file(p, &n, 32u << 20);
    if (!b) return fail(L, "fichier introuvable ou illisible");
    lua_pushlstring(L, (const char *)b, n);
    kfree(b);
    return 1;
}
static int l_f_ecrire(lua_State *L)
{
    char p[FO_PATH_MAX];
    int ti = lua_isnoneornil(L, 3) ? 2 : 3;
    if (ti == 2) { if (dir_of(L, luaL_checkstring(L, 1), p, sizeof p)) return fail(L, "chemin refus\xc3\xa9"); }
    else if (resolve_path(L, 1, p, sizeof p)) return fail(L, "chemin refus\xc3\xa9");
    size_t n;
    const char *s = luaL_checklstring(L, ti, &n);
    if (n > (32u << 20)) return fail(L, "trop gros (32 Mo au plus)");
    char d[FO_PATH_MAX];
    fo_parent(p, d);
    if (!strcmp(luaL_checkstring(L, 1), "donnees")) ensure_dir(d);
    if (lua_write_file(p, s, (uint32_t)n)) return fail(L, "\xc3\xa9" "criture impossible");
    lua_pushboolean(L, 1);
    return 1;
}
static int l_f_existe(lua_State *L)
{
    char p[FO_PATH_MAX];
    struct vfs_stat st;
    lua_pushboolean(L, !resolve_path(L, 1, p, sizeof p) && vfs_stat(p, &st) == 0);
    return 1;
}
/* fichier.lister(dossier) -> { { nom=..., dossier=bool, taille=n }, ... } */
static int l_f_lister(lua_State *L)
{
    char p[FO_PATH_MAX];
    if (resolve_path(L, 1, p, sizeof p)) return fail(L, "chemin refus\xc3\xa9");
    struct vfs_node *d = vfs_open(p, VFS_O_READ);
    if (!d) return fail(L, "dossier introuvable");
    lua_createtable(L, 16, 0);
    struct vfs_dirent e;
    int k = 0;
    for (uint32_t i = 0; i < 4096; i++) {
        if (vfs_readdir_entry(d, i, &e) != VFS_DIR_ENTRY) break;
        if (!strcmp(e.name, ".") || !strcmp(e.name, "..")) continue;
        lua_createtable(L, 0, 3);
        lua_pushstring(L, e.name); lua_setfield(L, -2, "nom");
        lua_pushboolean(L, e.type == VFS_DIRECTORY); lua_setfield(L, -2, "dossier");
        lua_pushinteger(L, e.has_stat ? (lua_Integer)e.st.size : 0); lua_setfield(L, -2, "taille");
        lua_rawseti(L, -2, ++k);
    }
    vfs_close(d);
    return 1;
}
static int l_f_creer_dossier(lua_State *L)
{
    char p[FO_PATH_MAX];
    if (resolve_path(L, 1, p, sizeof p)) return fail(L, "chemin refus\xc3\xa9");
    ensure_dir(p);
    struct vfs_stat st;
    lua_pushboolean(L, vfs_stat(p, &st) == 0 && st.type == VFS_DIRECTORY);
    return 1;
}
static int l_f_supprimer(lua_State *L)
{
    char p[FO_PATH_MAX];
    if (resolve_path(L, 1, p, sizeof p) || lua_isnoneornil(L, 2)) return fail(L, "chemin refus\xc3\xa9");
    lua_pushboolean(L, fo_delete(p, NULL) == 0);
    return 1;
}
static int l_f_chemin(lua_State *L)
{
    char p[FO_PATH_MAX];
    if (resolve_path(L, 1, p, sizeof p)) return fail(L, "chemin refus\xc3\xa9");
    lua_pushstring(L, p);
    return 1;
}
static const luaL_Reg fichier_f[] = { { "lire", l_f_lire }, { "ecrire", l_f_ecrire }, { "existe", l_f_existe },
    { "lister", l_f_lister }, { "creer_dossier", l_f_creer_dossier }, { "supprimer", l_f_supprimer },
    { "chemin", l_f_chemin }, { NULL, NULL } };

/* ------------------------------------------- reglage (key = value file) */

static int reg_load(lua_State *L)                  /* pushes the settings text or "" */
{
    char d[FO_PATH_MAX], p[FO_PATH_MAX];
    lua_data_dir(host_of(L)->app_id, d, sizeof d);
    if (fo_join(d, "reglages.txt", p)) { lua_pushliteral(L, ""); return 0; }
    uint32_t n;
    uint8_t *b = lua_read_file(p, &n, 1u << 20);
    if (!b) { lua_pushliteral(L, ""); return 0; }
    lua_pushlstring(L, (const char *)b, n);
    kfree(b);
    return 0;
}
/* reglage.lire(cle, defaut) */
static int l_reg_lire(lua_State *L)
{
    const char *k = luaL_checkstring(L, 1);
    size_t kl = strlen(k);
    reg_load(L);
    const char *s = lua_tostring(L, -1);
    while (s && *s) {
        const char *e = strchr(s, '\n');
        size_t ll = e ? (size_t)(e - s) : strlen(s);
        if (ll > kl && !strncmp(s, k, kl) && s[kl] == '=') {
            lua_pushlstring(L, s + kl + 1, ll - kl - 1);
            if (lua_stringtonumber(L, lua_tostring(L, -1))) lua_remove(L, -2);
            return 1;
        }
        s = e ? e + 1 : NULL;
    }
    lua_settop(L, 2);
    return 1;
}
/* reglage.ecrire(cle, valeur) ; valeur nil : effacée */
static int l_reg_ecrire(lua_State *L)
{
    const char *k = luaL_checkstring(L, 1);
    size_t kl = strlen(k);
    if (!kl || strchr(k, '=') || strchr(k, '\n')) return luaL_error(L, "reglage : nom refus\xc3\xa9");
    reg_load(L);
    const char *s = lua_tostring(L, -1);
    luaL_Buffer b;
    luaL_buffinit(L, &b);
    while (s && *s) {
        const char *e = strchr(s, '\n');
        size_t ll = e ? (size_t)(e - s) : strlen(s);
        if (!(ll > kl && !strncmp(s, k, kl) && s[kl] == '=') && ll) {
            luaL_addlstring(&b, s, ll);
            luaL_addchar(&b, '\n');
        }
        s = e ? e + 1 : NULL;
    }
    if (!lua_isnoneornil(L, 2)) {
        size_t vl;
        const char *v = luaL_tolstring(L, 2, &vl);
        lua_pop(L, 1);
        luaL_addlstring(&b, k, kl);
        luaL_addchar(&b, '=');
        for (size_t i = 0; i < vl; i++) luaL_addchar(&b, v[i] == '\n' ? ' ' : v[i]);
        luaL_addchar(&b, '\n');
    }
    luaL_pushresult(&b);
    size_t n;
    const char *t = lua_tolstring(L, -1, &n);
    char d[FO_PATH_MAX], p[FO_PATH_MAX];
    lua_data_dir(host_of(L)->app_id, d, sizeof d);
    ensure_dir(d);
    lua_pushboolean(L, !fo_join(d, "reglages.txt", p) && !lua_write_file(p, t, (uint32_t)n));
    return 1;
}
static const luaL_Reg reglage_f[] = { { "lire", l_reg_lire }, { "ecrire", l_reg_ecrire }, { NULL, NULL } };

/* ------------------------------------------------- presse_papiers, systeme */

static int l_copier(lua_State *L)
{
    size_t n;
    const char *s = luaL_checklstring(L, 1, &n);
    granted(L);
    lua_pushboolean(L, clipboard_set_text(s, (uint32_t)n) == 0);
    return 1;
}
static int l_coller(lua_State *L)
{
    granted(L);
    uint32_t n = clipboard_text_len();
    if (!n) { lua_pushliteral(L, ""); return 1; }
    char *b = kmalloc(n + 1);
    if (!b) return luaL_error(L, "m\xc3\xa9moire insuffisante");
    uint32_t got = clipboard_get_text(b, n + 1);
    lua_pushlstring(L, b, got);
    kfree(b);
    return 1;
}
static const luaL_Reg pp_f[] = { { "copier", l_copier }, { "coller", l_coller }, { NULL, NULL } };

static int l_version(lua_State *L) { lua_pushliteral(L, "FarfaOS 64"); lua_pushinteger(L, 1); return 2; }
static int l_ecran(lua_State *L)
{
    lua_pushinteger(L, fb_get_width()); lua_pushinteger(L, fb_get_height());
    return 2;
}
static int l_quitter(lua_State *L)
{
    struct lhost *h = host_of(L);
    for (int i = 0; i < LH_WIN_MAX; i++) if (h->win[i].open) h->win[i].close_pending = 1;
    return 0;
}
static int l_memoire(lua_State *L) { lua_pushinteger(L, (lua_Integer)flua_memory(L)); return 1; }
/* systeme.notifier(titre [, texte]) -> true, or false when refused */
static int l_notifier(lua_State *L)
{
    const char *title = luaL_checkstring(L, 1), *text = luaL_optstring(L, 2, "");
    static uint64_t last;
    uint64_t now = lh_now();
    int ok = !last || now - last >= 1000;                  /* one a second */
    if (ok) {
        last = now;
        ok = farfa_notify(FI_LUAAPP, host_of(L)->name, title, text, NULL, 0) == 0;
    }
    lua_pushboolean(L, ok);
    return 1;
}
static const luaL_Reg sys_f[] = { { "notifier", l_notifier },
    { "version", l_version }, { "ecran", l_ecran }, { "quitter", l_quitter },
    { "memoire", l_memoire }, { NULL, NULL } };

/* ------------------------------------------ installeur (live ISO only) */
/* Registered only on the live system (C: in RAM): the installer program on
 * the live desktop uses it; an installed system has neither. */

static int l_inst_disponible(lua_State *L) { lua_pushboolean(L, inst_available()); return 1; }
static int l_inst_taille(lua_State *L) { lua_pushinteger(L, (lua_Integer)inst_needed()); return 1; }

static int l_inst_disques(lua_State *L)
{
    struct inst_disk d[16];
    int n = inst_list_disks(d, 16);
    lua_createtable(L, n, 0);
    for (int i = 0; i < n; i++) {
        lua_createtable(L, 0, 4);
        lua_pushstring(L, d[i].name); lua_setfield(L, -2, "nom");
        lua_pushstring(L, d[i].kind); lua_setfield(L, -2, "type");
        lua_pushinteger(L, (lua_Integer)d[i].bytes); lua_setfield(L, -2, "octets");
        lua_pushboolean(L, d[i].fits); lua_setfield(L, -2, "assez");
        lua_rawseti(L, -2, i + 1);
    }
    return 1;
}

static int l_inst_installer(lua_State *L)
{
    char err[160];
    if (inst_start(luaL_checkstring(L, 1), err, sizeof err) == 0) { lua_pushboolean(L, 1); return 1; }
    lua_pushnil(L);
    lua_pushstring(L, err);
    return 2;
}

static int l_inst_etat(lua_State *L)
{
    static const char *const names[] = { "attente", "en_cours", "fini", "erreur" };
    uint64_t done, total;
    char err[160];
    int st = inst_status(&done, &total, err, sizeof err);
    lua_pushstring(L, names[st & 3]);
    lua_pushinteger(L, (lua_Integer)done);
    lua_pushinteger(L, (lua_Integer)total);
    lua_pushstring(L, err);
    return 4;
}

static int l_inst_redemarrer(lua_State *L) { (void)L; acpi_reboot(); return 0; }

static const luaL_Reg inst_f[] = {
    { "disponible", l_inst_disponible }, { "taille", l_inst_taille }, { "disques", l_inst_disques },
    { "installer", l_inst_installer }, { "etat", l_inst_etat }, { "redemarrer", l_inst_redemarrer },
    { NULL, NULL }
};

/* ------------------------------------------------------------ install */

static void lib(lua_State *L, const char *name, const luaL_Reg *f)
{
    lua_newtable(L);
    luaL_setfuncs(L, f, 0);
    lua_setglobal(L, name);
}

static void meta(lua_State *L, const char *name, const luaL_Reg *m)
{
    luaL_newmetatable(L, name);
    lua_newtable(L);
    luaL_setfuncs(L, m, 0);
    lua_setfield(L, -2, "__index");
    lua_pushliteral(L, "verrouille");
    lua_setfield(L, -2, "__metatable");
    lua_pop(L, 1);
}

static void install_api(lua_State *L)
{
    /* window tables: methods by __index; the program adds its own functions */
    luaL_newmetatable(L, "farfa.fenetre");
    lua_newtable(L);
    luaL_setfuncs(L, fen_m, 0);
    lua_setfield(L, -2, "__index");
    lua_pop(L, 1);
    meta(L, "farfa.image", img_m);
    meta(L, "farfa.champ", champ_m);
    lib(L, "fenetre", fen_f);
    lib(L, "dessin", dessin_f);
    lib(L, "image", img_f);
    lib(L, "champ", champ_f);
    lib(L, "temps", temps_f);
    lib(L, "fichier", fichier_f);
    lib(L, "reglage", reglage_f);
    lib(L, "presse_papiers", pp_f);
    lib(L, "systeme", sys_f);
    if (partition_live_root()) lib(L, "installeur", inst_f);
    lua_register(L, "print", l_print);
    lua_register(L, "rvb", l_rvb);
    lua_register(L, "theme", l_theme);
}

/* ---------------------------------------------------------- public API */

int lua_app_start(const char *name, const char *app_id, const char *src, uint32_t len,
                  const lua_sink_t *sink, char *err, uint32_t errcap)
{
    if (len > (8u << 20)) { scopy(err, "Programme trop gros (8 Mo au plus).", errcap); return -1; }
    struct lhost *h = kmalloc_zeroed(sizeof *h);
    if (!h) { scopy(err, "M\xc3\xa9moire insuffisante.", errcap); return -1; }
    h->src = kmalloc(len + 1);
    if (!h->src) { kfree(h); scopy(err, "M\xc3\xa9moire insuffisante.", errcap); return -1; }
    memcpy(h->src, src, len);
    h->src[len] = 0;
    h->srclen = len;
    scopy(h->name, name && name[0] ? name : "Programme Lua", sizeof h->name);
    scopy(h->app_id, app_id && lua_id_valid(app_id) ? app_id : "atelier", sizeof h->app_id);
    if (sink) { h->sink = *sink; h->has_sink = 1; }
    h->lock = (spinlock_t)SPINLOCK_INIT;
    for (int i = 0; i < LH_WIN_MAX; i++) { h->win[i].h = -1; h->win[i].dlg_ref = h->win[i].pop_ref = -2; }
    event_init(&h->go, "lua_go", EVENT_AUTO_RESET, 0);
    event_init(&h->done, "lua_done", EVENT_AUTO_RESET, 0);
    h->L = flua_new();
    if (!h->L) { kfree(h->src); kfree(h); scopy(err, "M\xc3\xa9moire insuffisante.", errcap); return -1; }
    *(struct lhost **)lua_getextraspace(h->L) = h;
    install_api(h->L);
    lua_sethook(h->L, hook, LUA_MASKCOUNT, LH_HOOK_COUNT);

    uint64_t fl;
    int slot = -1;
    spin_lock_irqsave(&s_hosts_lock, &fl);
    for (int i = 0; i < LH_MAX; i++) if (!s_hosts[i]) { slot = i; break; }
    if (slot >= 0) { s_hosts[slot] = h; h->id = s_next_id++; h->refs = 2; }
    spin_unlock_irqrestore(&s_hosts_lock, fl);
    if (slot < 0) {
        flua_close(h->L); kfree(h->src); kfree(h);
        scopy(err, "Trop de programmes Lua ouverts (8 au plus) : fermez-en un.", errcap);
        return -1;
    }
    if (kthread_create_detached(lh_thread, h, LH_STACK) < 0) {
        spin_lock_irqsave(&s_hosts_lock, &fl);
        s_hosts[slot] = NULL;
        spin_unlock_irqrestore(&s_hosts_lock, fl);
        flua_close(h->L); kfree(h->src); kfree(h);
        scopy(err, "Le syst\xc3\xa8me n'a plus de place pour un programme de plus.", errcap);
        return -1;
    }
    int id = h->id;
    klog(LOG_INFO, "lua", "start '%s' (%u bytes)", (const char *)h->name, (uint64_t)len);
    lh_call(h, R_MAIN, NULL, LH_MAIN_MS);
    return id;
}

void lua_app_stop(int handle)
{
    struct lhost *h = find_host(handle);
    if (!h || h->quit_sent) return;
    h->dead = 1;
    h->abort = 1;
    h->closing = 1;
    for (int i = 0; i < LH_WIN_MAX; i++)
        if (h->win[i].open && h->win[i].h >= 0) wm_destroy_window(h->win[i].h);
    send_quit(h);
}

void lua_app_detach(int handle)
{
    struct lhost *h = find_host(handle);
    if (!h) return;
    uint64_t fl;
    spin_lock_irqsave(&h->lock, &fl);
    h->has_sink = 0;
    spin_unlock_irqrestore(&h->lock, fl);
}

int lua_app_running(int handle)
{
    struct lhost *h = find_host(handle);
    return h && !h->quit_sent;
}

int lua_app_count(void)
{
    int n = 0;
    for (int i = 0; i < LH_MAX; i++) if (s_hosts[i] && !s_hosts[i]->quit_sent) n++;
    return n;
}

/* ------------------------------------------------- syntax check (thread) */

struct chk {
    const char *src;
    uint32_t len;
    char msg[400];
    int line, res;
    event_t done;
    volatile int refs;
};

static void chk_main(void *arg)
{
    struct chk *c = arg;
    lua_State *L = flua_new();
    if (!L) { c->res = -1; scopy(c->msg, "m\xc3\xa9moire insuffisante", sizeof c->msg); }
    else {
        if (luaL_loadbufferx(L, c->src, c->len, "=programme", "t") != LUA_OK) {
            char m[400];
            translate(lua_tostring(L, -1), m, sizeof m);
            c->line = split_line(m, sizeof m);
            scopy(c->msg, m, sizeof c->msg);
            c->res = -1;
        } else c->res = 0;
        flua_close(L);
    }
    event_set(&c->done);
    if (__atomic_sub_fetch(&c->refs, 1, __ATOMIC_ACQ_REL) == 0) kfree(c);
}

int lua_check(const char *src, uint32_t len, char *err, uint32_t errcap, int *line)
{
    struct chk *c = kmalloc_zeroed(sizeof *c);
    if (!c) { scopy(err, "m\xc3\xa9moire insuffisante", errcap); return -1; }
    c->src = src; c->len = len; c->refs = 2;
    event_init(&c->done, "lua_chk", EVENT_AUTO_RESET, 0);
    if (kthread_create_detached(chk_main, c, LH_STACK) < 0) {
        kfree(c);
        scopy(err, "syst\xc3\xa8me occup\xc3\xa9", errcap);
        return -1;
    }
    int ok = event_wait_timeout(&c->done, 5000);
    int r = ok ? c->res : -1;
    if (ok) { scopy(err, c->msg, errcap); if (line) *line = c->line; }
    else scopy(err, "v\xc3\xa9rification trop longue", errcap);
    if (__atomic_sub_fetch(&c->refs, 1, __ATOMIC_ACQ_REL) == 0) kfree(c);
    return r;
}

/* ------------------------------------------------------- the error window */

struct errwin { char title[80]; char msg[440]; int hover; };

static void ew_paint(int h, void *ctx)
{
    struct errwin *e = ctx;
    app_canvas_t c;
    if (app_canvas(h, &c)) return;
    app_fill(&c, 0, 0, (int32_t)c.w, (int32_t)c.h, AW_BG);
    app_icon(&c, ICON_WARNING, 32, 24, 24);
    app_text(&c, 72, 24, "Le programme s'est arr\xc3\xaat\xc3\xa9", 16, AF_BOLD, AW_TEXT);
    app_text_wrap(&c, 72, 54, (int32_t)c.w - 96, e->msg, 14, 0, AW_TEXT2, 20);
    int32_t bx = (int32_t)c.w - 124, by = (int32_t)c.h - 52;
    app_round(&c, bx, by, 100, 32, 6, e->hover ? 0xFF6AD0FFu : AW_ACCENT);
    app_text(&c, bx + 30, by + 7, "Fermer", 14, AF_BOLD, 0xFF102030u);
}
static void ew_mouse(int h, void *ctx, int32_t cx, int32_t cy, uint8_t buttons)
{
    struct errwin *e = ctx;
    app_canvas_t c;
    if (app_canvas(h, &c)) return;
    int32_t bx = (int32_t)c.w - 124, by = (int32_t)c.h - 52;
    int in = cx >= bx && cx < bx + 100 && cy >= by && cy < by + 32;
    if (in != e->hover) { e->hover = in; appwin_invalidate(h); }
    if (in && (buttons & 1)) app_close_window(h);
}
static int ew_key(int h, void *ctx, const appkey_t *k)
{
    (void)ctx;
    if (k->code == AK_ENTER || k->code == AK_ESC) { app_close_window(h); return 1; }
    return 0;
}
static void ew_destroyed(int h, void *ctx) { (void)h; kfree(ctx); }
static const appwin_ops_t s_err_ops = { .paint = ew_paint, .mouse = ew_mouse, .key = ew_key,
                                        .destroyed = ew_destroyed };

static void err_window(const char *name, const char *msg)
{
    struct errwin *e = kmalloc_zeroed(sizeof *e);
    if (!e) return;
    scopy(e->title, name, sizeof e->title);
    scopy(e->msg, msg, sizeof e->msg);
    if (e->msg[0] >= 'a' && e->msg[0] <= 'z') e->msg[0] = (char)(e->msg[0] - 32);
    int h = wm_create_window(e->title, 420, 300, 560, 240, WM_DIALOG_FLAGS);
    if (h < 0) { kfree(e); return; }
    if (appwin_attach(h, &s_err_ops, e)) { wm_destroy_window(h); kfree(e); return; }
    wm_raise_window(h);
    wm_focus_window(h);
}

/* --------------------------------------------------------- run a package */

int fapp_run_file(const char *path, char *err, uint32_t errcap)
{
    uint32_t n;
    uint8_t *p = lua_read_file(path, &n, 32u << 20);
    if (!p) { scopy(err, "Paquet introuvable ou illisible.", errcap); return -1; }
    struct fapp_info fi;
    if (fapp_parse(p, n, &fi, err, errcap)) { kfree(p); return -1; }
    if (fi.fmt == 3) {                       /* a C program: its own process */
        kfree(p);
        if (farfa_open_app(FAPP_NATIVE, path) < 0) {
            scopy(err, "Le programme n'a pas pu d\xc3\xa9marrer.", errcap);
            return -1;
        }
        return 0;
    }
    if (fi.fmt != 2) {
        kfree(p);
        scopy(err, "Ce paquet contient un programme en C de FarfaOS 2 : il ne fonctionne pas sur FarfaOS 64.",
              errcap);
        return -1;
    }
    int r = lua_app_start(fi.m.name, fi.m.id, (const char *)p + fi.code_off, fi.code_len, NULL, err, errcap);
    kfree(p);
    return r < 0 ? -1 : 0;
}
