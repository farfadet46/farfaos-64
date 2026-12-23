/* FarfaOS: the Explorer's file operations (paths, free names, copy, rename,
 * delete, Corbeille), the French keyboard layout and the UTF-8 conversion of
 * typed characters; the Lua applications (manifests, .fapp packages, the
 * syntax check, and programs that print, fail or never return). */
#include "kernel/test/test.h"
#include "desktop/fileops.h"
#include "desktop/appwin.h"
#include "desktop/clipboard.h"
#include "desktop/lua_host.h"
#include "desktop/installer.h"
#include "kernel/fs/partition.h"
#include "kernel/mm/heap.h"
#include "kernel/drivers/keyboard.h"
#include "kernel/input.h"
#include "kernel/fs/vfs.h"
#include "libc/string.h"
#include "kernel/errno.h"
#include "kernel/sched/task.h"

static void test_fileops_paths(void)
{
    char o[FO_PATH_MAX];
    TEST_ASSERT_EQ(fo_join("C:\\", "a.txt", o), 0, "join to a root");
    TEST_ASSERT(!strcmp(o, "C:\\a.txt"), "one separator after a root");
    fo_join("C:\\Users\\Default", "Documents", o);
    TEST_ASSERT(!strcmp(o, "C:\\Users\\Default\\Documents"), "separator added");
    TEST_ASSERT(!strcmp(fo_base("C:\\a\\b.txt"), "b.txt"), "base name");
    fo_parent("C:\\a\\b.txt", o);
    TEST_ASSERT(!strcmp(o, "C:\\a"), "parent of a file");
    fo_parent("C:\\a", o);
    TEST_ASSERT(!strcmp(o, "C:\\"), "parent of a top folder is the root");
    TEST_ASSERT(fo_is_inside("C:\\a\\b", "C:\\a"), "inside");
    TEST_ASSERT(fo_is_inside("c:\\A", "C:\\a"), "the folder itself, any case");
    TEST_ASSERT(!fo_is_inside("C:\\ab", "C:\\a"), "a sibling with a longer name is not inside");
    TEST_ASSERT(fo_is_inside("C:\\x", "C:\\"), "everything is inside the root");
    TEST_ASSERT(fo_valid_name("Nouveau dossier"), "plain name");
    TEST_ASSERT(fo_valid_name("\xc3\xa9t\xc3\xa9.txt"), "UTF-8 name");
    TEST_ASSERT(!fo_valid_name("a/b") && !fo_valid_name("a:b") && !fo_valid_name("a?") &&
                !fo_valid_name(""), "forbidden characters, empty");
    TEST_ASSERT(!fo_valid_name("..") && !fo_valid_name("fin.") && !fo_valid_name("fin "),
                "dots and trailing dot or space");
}

static int write_file(const char *path, const char *text)
{
    if (vfs_create(path, VFS_FILE) < 0) return -1;
    struct vfs_node *f = vfs_open(path, VFS_O_WRITE);
    if (!f) return -1;
    int n = vfs_write(f, 0, (uint32_t)strlen(text), (const uint8_t *)text);
    vfs_close(f);
    return n == (int)strlen(text) ? 0 : -1;
}

static int read_file(const char *path, char *buf, uint32_t cap)
{
    struct vfs_node *f = vfs_open(path, VFS_O_READ);
    if (!f) return -1;
    int n = vfs_read(f, 0, cap - 1, (uint8_t *)buf);
    vfs_close(f);
    if (n < 0) return -1;
    buf[n] = 0;
    return n;
}

#define TDIR "C:\\FarfaOS\\Temp\\farfa-fileops"

static void test_fileops_disk(void)
{
    char p[FO_PATH_MAX], q[FO_PATH_MAX], name[VFS_MAX_NAME], buf[64];
    if (!vfs_is_mounted('C') || (fo_exists(TDIR) && fo_delete(TDIR, NULL)) ||
        vfs_mkdir_listed("C:\\FarfaOS\\Temp") || vfs_mkdir_listed(TDIR)) {
        TEST_SKIP("no writable C: in this run");
        return;
    }
    TEST_ASSERT_EQ(write_file(TDIR "\\note.txt", "bonjour"), 0, "a file to work on");
    TEST_ASSERT_EQ(fo_free_name(TDIR, "note.txt", 0, name), 0, "free name");
    TEST_ASSERT(!strcmp(name, "note (2).txt"), "a taken name gets (2) before the extension");
    TEST_ASSERT_EQ(fo_copy_into(TDIR "\\note.txt", TDIR, name, NULL), 0, "copy into its own folder");
    TEST_ASSERT(!strcmp(name, "note - Copie.txt"), "named - Copie");
    TEST_ASSERT(read_file(TDIR "\\note - Copie.txt", buf, sizeof buf) == 7 && !strcmp(buf, "bonjour"),
                "the copy has the same bytes");
    TEST_ASSERT_EQ(fo_new_folder(TDIR, name), 0, "new folder");
    TEST_ASSERT(!strcmp(name, "Nouveau dossier"), "named Nouveau dossier");
    TEST_ASSERT_EQ(fo_new_folder(TDIR, name), 0, "a second one");
    TEST_ASSERT(!strcmp(name, "Nouveau dossier (2)"), "named Nouveau dossier (2)");
    TEST_ASSERT_EQ(fo_rename(TDIR "\\Nouveau dossier", "Projets"), 0, "rename a folder");
    TEST_ASSERT(fo_exists(TDIR "\\Projets") && !fo_exists(TDIR "\\Nouveau dossier"), "renamed");
    TEST_ASSERT_EQ(fo_rename(TDIR "\\Projets", "Nouveau dossier (2)"), -EEXIST, "a taken name is refused");
    TEST_ASSERT_EQ(fo_rename(TDIR "\\Projets", "a:b"), -EINVAL, "a bad name is refused");
    TEST_ASSERT_EQ(fo_move_into(TDIR "\\note.txt", TDIR "\\Projets", NULL), 0, "move into a folder");
    TEST_ASSERT(fo_exists(TDIR "\\Projets\\note.txt") && !fo_exists(TDIR "\\note.txt"), "moved");
    TEST_ASSERT_EQ(fo_copy_into(TDIR "\\Projets", TDIR "\\Projets", NULL, NULL), -EINVAL,
                   "a folder is not copied into itself");
    TEST_ASSERT_EQ(fo_copy_into(TDIR "\\Projets", TDIR "\\Nouveau dossier (2)", name, NULL), 0, "copy a folder");
    fo_join(TDIR "\\Nouveau dossier (2)", name, q);
    fo_join(q, "note.txt", p);
    TEST_ASSERT(read_file(p, buf, sizeof buf) == 7, "the folder copy holds the file");
    TEST_ASSERT_EQ(fo_delete(TDIR "\\Nouveau dossier (2)", NULL), 0, "delete a folder with content");
    TEST_ASSERT(!fo_exists(TDIR "\\Nouveau dossier (2)"), "gone");
    TEST_ASSERT_EQ(fo_new_file(TDIR, "Nouveau document texte.txt", NULL, name), 0, "new empty text file");
    TEST_ASSERT(!strcmp(name, "Nouveau document texte.txt") && fo_exists(TDIR "\\Nouveau document texte.txt"), "named");
    TEST_ASSERT_EQ(fo_new_file(TDIR, "Nouveau document texte.txt", "<p>x</p>", name), 0, "a second one with content");
    TEST_ASSERT(!strcmp(name, "Nouveau document texte (2).txt"), "gets (2)");
    fo_join(TDIR, name, p);
    TEST_ASSERT(read_file(p, buf, sizeof buf) == 8 && !strcmp(buf, "<p>x</p>"), "holds its content");
    TEST_ASSERT_EQ(fo_delete("C:\\", NULL), -EINVAL, "a drive root is never deleted");
    TEST_ASSERT_EQ(fo_delete(TDIR, NULL), 0, "clean up");
}

static void test_keyboard_fr(void)
{
    char pre;
    keyboard_test_fr_reset();
    TEST_ASSERT_EQ((unsigned char)keyboard_test_fr_char(0x10, 0, 0, &pre), 'a', "A key where Q is on QWERTY");
    TEST_ASSERT_EQ((unsigned char)keyboard_test_fr_char(0x03, 0, 0, &pre), 0xE9, "2 key gives e acute");
    TEST_ASSERT_EQ((unsigned char)keyboard_test_fr_char(0x03, MOD_LSHIFT, 0, &pre), '2', "Shift gives the digit");
    TEST_ASSERT_EQ((unsigned char)keyboard_test_fr_char(0x0B, MOD_RALT, 0, &pre), '@', "AltGr+0 gives @");
        TEST_ASSERT_EQ((unsigned char)keyboard_test_fr_char(0x12, MOD_RALT, 0, &pre),
                       0xA4, "AltGr+E gives the euro (Latin-9)");
    TEST_ASSERT_EQ((unsigned char)keyboard_test_fr_char(0x03, 0, 1, &pre), 0xC9, "Caps Lock gives capital E acute");
    TEST_ASSERT_EQ(keyboard_test_fr_char(0x1A, 0, 0, &pre), 0, "the circumflex waits");
    TEST_ASSERT_EQ((unsigned char)keyboard_test_fr_char(0x12, 0, 0, &pre), 0xEA, "then e gives e circumflex");
    TEST_ASSERT_EQ(pre, 0, "nothing sent before");
    keyboard_test_fr_char(0x1A, MOD_LSHIFT, 0, &pre);
    TEST_ASSERT_EQ((unsigned char)keyboard_test_fr_char(0x17, 0, 0, &pre), 0xEF, "diaeresis then i");
    keyboard_test_fr_char(0x1A, 0, 0, &pre);
    TEST_ASSERT_EQ((unsigned char)keyboard_test_fr_char(0x2D, 0, 0, &pre), 'x', "a consonant after the dead key");
    TEST_ASSERT_EQ(pre, '^', "comes after the accent");
    keyboard_test_fr_reset();
}

static void test_key_utf8(void)
{
    char u[4];
    TEST_ASSERT(app_key_utf8('a', u) == 1 && u[0] == 'a', "ASCII as is");
    TEST_ASSERT(app_key_utf8((char)0xE9, u) == 2 && (unsigned char)u[0] == 0xC3 && (unsigned char)u[1] == 0xA9,
                "e acute in UTF-8");
    TEST_ASSERT(app_key_utf8((char)0xA4, u) == 3 && (unsigned char)u[0] == 0xE2, "euro in UTF-8");
    TEST_ASSERT_EQ(app_key_utf8((char)0x81, u), 0, "arrow codes are not characters");
}

static appkey_t key(int code, char ch, uint32_t mods)
{
    appkey_t k;
    k.code = code; k.ch = ch; k.mods = mods;
    return k;
}

static void test_clipboard_fields(void)
{
    char buf[64];
    TEST_ASSERT_EQ(clipboard_set_text("bonjour", 7), 0, "set the clipboard");
    TEST_ASSERT(clipboard_get_text(buf, sizeof buf) == 7 && !strcmp(buf, "bonjour"), "read it back");
    TEST_ASSERT(clipboard_get_text(buf, 4) == 7 && !strcmp(buf, "bon"), "a short buffer gets the start");
    clipboard_set_text("\xc3\xa9t\xc3\xa9", 5);
    TEST_ASSERT(clipboard_get_text(buf, 2) == 5 && buf[0] == 0, "never half a UTF-8 character");

    app_field_t f;
    memset(&f, 0, sizeof f);
    app_field_set(&f, "abcdef");
    appkey_t k = key(AK_LEFT, 0, AK_MOD_SHIFT);
    app_field_key(&f, &k); app_field_key(&f, &k);
    k = key(AK_CHAR, 3, AK_MOD_CTRL);                                  /* Ctrl+C */
    app_field_key(&f, &k);
    TEST_ASSERT(clipboard_get_text(buf, sizeof buf) == 2 && !strcmp(buf, "ef"), "Shift+Left twice selects ef");
    k = key(AK_CHAR, 24, AK_MOD_CTRL);                                 /* Ctrl+X */
    app_field_key(&f, &k);
    TEST_ASSERT(!strcmp(f.text, "abcd") && f.caret == 4, "Ctrl+X cuts it");
    k = key(AK_HOME, 0, 0);
    app_field_key(&f, &k);
    k = key(AK_CHAR, 22, AK_MOD_CTRL);                                 /* Ctrl+V */
    app_field_key(&f, &k);
    TEST_ASSERT(!strcmp(f.text, "efabcd"), "Ctrl+V pastes at the caret");
    clipboard_set_text("x\r\ny\tz", 6);
    k = key(AK_CHAR, 1, AK_MOD_CTRL);                                  /* Ctrl+A */
    app_field_key(&f, &k);
    k = key(AK_CHAR, 22, AK_MOD_CTRL);
    app_field_key(&f, &k);
    TEST_ASSERT(!strcmp(f.text, "x y z"), "a paste replaces the selection, on one line");
    k = key(AK_CHAR, (char)0xE9, 0);
    app_field_key(&f, &k);
    TEST_ASSERT(!strcmp(f.text, "x y z\xc3\xa9"), "typing a French letter inserts UTF-8");
    k = key(AK_BACKSPACE, 0, 0);
    app_field_key(&f, &k);
    TEST_ASSERT(!strcmp(f.text, "x y z"), "Backspace removes the whole character");
    clipboard_clear();
    TEST_ASSERT_EQ(clipboard_text_len(), 0, "cleared");
}

/* Detached kernel threads give their slot back: far more of them than the
 * task's THREAD_MAX slots can be started one after another. Before, every
 * desktop worker kept its slot, and the desktop ran out after about a dozen. */
static volatile int s_det_runs;
static void det_worker(void *arg)
{
    (void)arg;
    __atomic_add_fetch(&s_det_runs, 1, __ATOMIC_ACQ_REL);
}

static void test_kthread_detached(void)
{
    int i, started = 0, spin;
    s_det_runs = 0;
    for (i = 0; i < 3 * THREAD_MAX; i++) {
        int before = __atomic_load_n(&s_det_runs, __ATOMIC_ACQUIRE);
        if (kthread_create_detached(det_worker, (void *)0, 0) < 0) break;
        started++;
        for (spin = 0; spin < 1000 && __atomic_load_n(&s_det_runs, __ATOMIC_ACQUIRE) == before; spin++)
            yield();
        for (spin = 0; spin < 4; spin++) yield();      /* let it reach THREAD_DEAD */
    }
    TEST_ASSERT_EQ(started, 3 * THREAD_MAX, "3 x THREAD_MAX detached threads, one after another");
    TEST_ASSERT_EQ(s_det_runs, 3 * THREAD_MAX, "every one of them ran");
}

/* ---- Lua applications ---- */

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
static void test_installer_off_live(void)
{
    struct inst_disk d[4];
    char err[160];
    TEST_ASSERT(!partition_live_root(), "the test system runs from its disk, not from RAM");
    TEST_ASSERT(!inst_available() && inst_needed() == 0, "no installer off the live system");
    TEST_ASSERT_EQ(inst_list_disks(d, 4), 0, "no disk offered");
    TEST_ASSERT(inst_start("sata0", err, sizeof err) != 0 && err[0], "installing is refused, with a reason");
    uint64_t done = 1, total = 1;
    TEST_ASSERT_EQ(inst_status(&done, &total, err, sizeof err), INST_IDLE, "nothing started");
}

void test_register_farfa(void)
{
    test_suite_register_cat("FarfaOS live installer", test_installer_off_live, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS Lua manifest", test_lua_manifest, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS Lua packages", test_lua_fapp, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS Lua syntax check", test_lua_check, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS Lua programs", test_lua_run, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS clipboard", test_clipboard_fields, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS fileops paths", test_fileops_paths, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS fileops disk", test_fileops_disk, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS keyboard FR", test_keyboard_fr, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS key UTF-8", test_key_utf8, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS detached threads", test_kthread_detached, TEST_CAT_DESKTOP);
}
