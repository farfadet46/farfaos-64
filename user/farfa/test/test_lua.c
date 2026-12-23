/* FarfaOS: the Lua applications (manifests, .fapp packages, the syntax
 * check, and programs that print, fail or never return), as a program. */
#include "kernel/test/test.h"
#include "desktop/lua_host.h"
#include "desktop/appwin.h"
#include "kernel/mm/heap.h"
#include "kernel/fs/vfs.h"
#include "kernel/sched/task.h"
#include "libc/string.h"

static void test_lua_manifest(void)
{
    TEST_ASSERT(lua_id_valid("mon-jeu2") && !lua_id_valid("") && !lua_id_valid("Mon") &&
                !lua_id_valid("a_b") && !lua_id_valid("\xc3\xa9t\xc3\xa9"), "ids: a-z, 0-9 and '-'");
    TEST_ASSERT(!lua_id_valid("abcdefghijabcdefghijabcdefghijab") && lua_id_valid("abcdefghijabcdefghijabcdefghija"),
                "ids: 31 characters at most");
    static const char src[] = "\xef\xbb\xbf-- @nom: Mon jeu\r\n--@id:mon-jeu\n-- @Version : 1.2.3\n"
                              "\n-- @description: Un jeu.\nlocal x = 1\n-- @auteur: trop tard\n";
    struct lua_manifest m;
    TEST_ASSERT_EQ(lua_manifest_parse(src, sizeof src - 1, &m), 0, "a manifest with @nom and @id");
    TEST_ASSERT(!strcmp(m.name, "Mon jeu") && !strcmp(m.id, "mon-jeu") && !strcmp(m.version, "1.2.3") &&
                !strcmp(m.desc, "Un jeu."), "fields read (BOM, CRLF, spaces, case of the key)");
    TEST_ASSERT(m.author[0] == 0, "the manifest ends at the first line of code");
    TEST_ASSERT(lua_manifest_parse("print(1)", 8, &m) != 0 && !strcmp(m.version, "1.0"),
                "no manifest: refused, defaults kept");
}

static void test_lua_fapp(void)
{
    struct lua_manifest m;
    memset(&m, 0, sizeof m);
    memcpy(m.name, "Essai", 6); memcpy(m.id, "essai", 6); memcpy(m.version, "2.10", 5);
    memcpy(m.author, "Moi", 4);
    static const char code[] = "print('ok')\n";
    static const uint8_t icon[] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10, 1, 2, 3 };
    uint8_t *p = NULL;
    uint32_t n = 0;
    char err[200];
    struct fapp_info fi;
    TEST_ASSERT_EQ(fapp_build(&m, code, sizeof code - 1, icon, sizeof icon, &p, &n, err, sizeof err), 0, "built");
    TEST_ASSERT(p && n == FAPP_HDR + sizeof icon + sizeof code - 1, "header, icon, program");
    TEST_ASSERT_EQ(fapp_parse(p, n, &fi, err, sizeof err), 0, "parsed back");
    TEST_ASSERT(fi.fmt == 2 && fi.vnum == 21000 && !strcmp(fi.m.id, "essai") && !strcmp(fi.m.name, "Essai") &&
                !strcmp(fi.m.version, "2.10") && !strcmp(fi.m.author, "Moi"), "same description");
    TEST_ASSERT(fi.icon_len == sizeof icon && fi.code_len == sizeof code - 1 &&
                !memcmp(p + fi.code_off, code, sizeof code - 1) && !memcmp(p + fi.icon_off, icon, sizeof icon),
                "same icon and program");
    p[n - 2] ^= 1;
    TEST_ASSERT(fapp_parse(p, n, &fi, err, sizeof err) != 0, "a changed byte is caught by the CRC");
    p[n - 2] ^= 1;
    TEST_ASSERT(fapp_parse(p, n - 1, &fi, err, sizeof err) != 0, "a cut package is refused");
    p[0] = 'X';
    TEST_ASSERT(fapp_parse(p, n, &fi, err, sizeof err) != 0, "not FAPP: refused");
    kfree(p);
    memcpy(m.id, "Bad", 4);
    TEST_ASSERT(fapp_build(&m, code, sizeof code - 1, NULL, 0, &p, &n, err, sizeof err) != 0, "a bad id is refused");
    memcpy(m.id, "essai", 6); memcpy(m.version, "1.x", 4);
    TEST_ASSERT(fapp_build(&m, code, sizeof code - 1, NULL, 0, &p, &n, err, sizeof err) != 0, "a bad version too");
}

static void test_lua_check(void)
{
    char err[200];
    int line = 0;
    static const char ok[] = "local t = {}\nfor i = 1, 3 do t[i] = i * i end\nreturn #t\n";
    TEST_ASSERT_EQ(lua_check(ok, sizeof ok - 1, err, sizeof err, &line), 0, "correct program");
    static const char bad[] = "local x = 1\nif x then\n  print(x\nend\n";
    TEST_ASSERT(lua_check(bad, sizeof bad - 1, err, sizeof err, &line) != 0, "syntax error found");
    TEST_ASSERT(line == 4 && !strncmp(err, "ligne 4 : ", 10) && strstr(err, "attendu"),
                "in French, with its line");
}

struct lua_out { char buf[512]; uint32_t len; char err[300]; int line; volatile int ended; };
static void lo_print(void *ctx, const char *s, uint32_t n)
{
    struct lua_out *o = ctx;
    while (n-- && o->len + 1 < sizeof o->buf) o->buf[o->len++] = *s++;
    o->buf[o->len] = 0;
}
static void lo_error(void *ctx, const char *msg, int line)
{
    struct lua_out *o = ctx;
    uint32_t k = 0;
    while (msg[k] && k + 1 < sizeof o->err) { o->err[k] = msg[k]; k++; }
    o->err[k] = 0;
    o->line = line;
}
static void lo_ended(void *ctx) { ((struct lua_out *)ctx)->ended = 1; }

static int run_lua(const char *src, struct lua_out *o)
{
    memset(o, 0, sizeof *o);
    lua_sink_t sk = { lo_print, lo_error, lo_ended, o };
    char err[200];
    int h = lua_app_start("essai", "essai", src, (uint32_t)strlen(src), &sk, err, sizeof err);
    uint64_t t0 = app_now_ms();
    while (!o->ended && app_now_ms() - t0 < 9000) yield();
    return h;
}

static void test_lua_run(void)
{
    struct lua_out *o = kmalloc_zeroed(sizeof *o);
    TEST_ASSERT(o != NULL, "memory");
    if (!o) return;
    int h = run_lua("print(1 + 2, 7 // 2, 2^10, 1/4, math.floor(-2.5))\n"
                    "print(string.format('%05.1f|%x|%s', math.pi, 255, utf8.char(233)))\n"
                    "local t = {} for i = 1, 1000 do t[#t + 1] = tostring(i) end print(#table.concat(t))\n"
                    "print(rvb(255, 0, 0), theme().texte, type(fenetre.ouvrir), io, os)\n", o);
    TEST_ASSERT(h > 0, "started");
    TEST_ASSERT(o->ended, "a program without a window ends after its main chunk");
    TEST_ASSERT(!strcmp(o->buf, "3\t3\t1024.0\t0.25\t-3\n003.1|ff|\xc3\xa9\n2893\n"
                                "16711680\t16777215\tfunction\tnil\tnil\n"), "print, numbers, strings, the API");
    TEST_ASSERT(o->err[0] == 0, "no error");
    h = run_lua("local x = nil\nprint('avant')\nx.y = 1\n", o);
    TEST_ASSERT(h > 0 && o->ended, "a failing program ends");
    TEST_ASSERT(!strcmp(o->buf, "avant\n") && o->line == 3 &&
                !strcmp(o->err, "ligne 3 : indexation impossible d'une valeur nil (variable locale 'x')"),
                "its error, in French, with its line");
    h = run_lua("local n = 0\nwhile true do n = n + 1 end\n", o);
    TEST_ASSERT(h > 0 && o->ended, "an endless loop is stopped");
    TEST_ASSERT(strstr(o->err, "5 secondes") != NULL, "and says why");
    TEST_ASSERT(!lua_app_running(h), "and is gone");
    h = run_lua("local function f() return f() + 1 end\nf()\n", o);
    TEST_ASSERT(h > 0 && o->ended && (strstr(o->err, "pile") || strstr(o->err, "m\xc3\xa9moire")),
                "an endless recursion is an error (stack or memory limit, whichever comes first)");
    h = run_lua("local t = {}\nwhile true do t[#t + 1] = string.rep('x', 100000) end\n", o);
    TEST_ASSERT(h > 0 && o->ended && strstr(o->err, "m\xc3\xa9moire") != NULL, "so is running out of memory");
    kfree(o);
}

/* The live ISO's installer: on an installed system (C: from a disk) it
 * offers nothing and refuses to write anywhere. */
void test_register_lua(void)
{
    test_suite_register_cat("FarfaOS Lua manifest", test_lua_manifest, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS Lua packages", test_lua_fapp, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS Lua syntax check", test_lua_check, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS Lua programs", test_lua_run, TEST_CAT_DESKTOP);
}
