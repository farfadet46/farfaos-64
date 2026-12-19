/* FarfaOS: the Explorer's file operations (paths, free names, copy, rename,
 * delete, Corbeille), the French keyboard layout and the UTF-8 conversion of
 * typed characters. */
#include "kernel/test/test.h"
#include "desktop/fileops.h"
#include "desktop/appwin.h"
#include "kernel/drivers/keyboard.h"
#include "kernel/input.h"
#include "kernel/fs/vfs.h"
#include "libc/string.h"
#include "kernel/errno.h"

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

#define TDIR "C:\\Impossible\\Temp\\farfa-fileops"

static void test_fileops_disk(void)
{
    char p[FO_PATH_MAX], q[FO_PATH_MAX], name[VFS_MAX_NAME], buf[64];
    if (!vfs_is_mounted('C') || (fo_exists(TDIR) && fo_delete(TDIR, NULL)) ||
        vfs_mkdir_listed("C:\\Impossible\\Temp") || vfs_mkdir_listed(TDIR)) {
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
    TEST_ASSERT_EQ((unsigned char)keyboard_test_fr_char(0x12, MOD_RALT, 0, &pre), 0xA4, "AltGr+E gives the euro (Latin-9)");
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

void test_register_farfa(void)
{
    test_suite_register_cat("FarfaOS fileops paths", test_fileops_paths, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS fileops disk", test_fileops_disk, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS keyboard FR", test_keyboard_fr, TEST_CAT_DESKTOP);
    test_suite_register_cat("FarfaOS key UTF-8", test_key_utf8, TEST_CAT_DESKTOP);
}
