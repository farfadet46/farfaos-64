/* FarfaOS: the Explorer's file operations (paths, free names, copy, rename,
 * delete, Corbeille), the French keyboard layout and the UTF-8 conversion of
 * typed characters. The Lua applications' own tests are a program now
 * (user/farfa/test/test_apps.c). */
#include "kernel/test/test.h"
#include "desktop/fileops.h"
#include "desktop/appwin.h"
#include "desktop/clipboard.h"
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
    test_suite_register_cat("FarfaOS clipboard", test_clipboard_fields, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS fileops paths", test_fileops_paths, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS fileops disk", test_fileops_disk, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS keyboard FR", test_keyboard_fr, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS key UTF-8", test_key_utf8, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS detached threads", test_kthread_detached, TEST_CAT_DESKTOP);
}
