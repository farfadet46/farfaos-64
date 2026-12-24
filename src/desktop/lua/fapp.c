/* ============================================================================
 * fapp.c -- application packages (.fapp), manifests and data folders
 *
 * The .fapp format is FarfaOS 2's, so a Lua package made there (or with
 * tools/farfaos/farfapack.py) installs here:
 *
 *   0    "FAPP"
 *   4    u16 format (1: 32-bit ELF, FarfaOS 2 only; 2: Lua 5.4 source;
 *        3: x86-64 program made with the kit, at a 4 KiB boundary)
 *   6    u16 header size (512)
 *   8    u32 API version asked for
 *   12   u32 version number (major * 10000 + minor * 100 + patch)
 *   16   id[32]  48 name[48]  96 version[16]  112 author[48]  160 category[16]
 *   176  extensions[48]  224 description[256]          (UTF-8, NUL padded)
 *   480  u32 icon offset, icon size, program offset, program size,
 *        CRC-32 (IEEE) of everything after the header
 *   500  u32 resources offset, resources size (0: none)
 *
 * Installed packages are copied to C:\Programmes\<id>.fapp. An application's
 * data (fichier "donnees", reglage) is in C:\Users\Default\AppData\<id>.
 * ============================================================================ */

#include "desktop/lua_host.h"
#include "desktop/fileops.h"
#include "kernel/fs/vfs.h"
#include "kernel/kchecksum.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "libc/string.h"

#define FAPP_MAX (32u << 20)
#define FAPP_API 4u               /* the newest API this FarfaOS knows (FarfaOS 2 numbering) */

static void scopy(char *d, const char *s, uint32_t cap)
{
    uint32_t k = 0;
    if (!cap) return;
    while (s && s[k] && k + 1 < cap) { d[k] = s[k]; k++; }
    d[k] = 0;
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static int fail(char *err, uint32_t cap, const char *msg) { scopy(err, msg, cap); return -1; }

int lua_id_valid(const char *id)
{
    uint32_t n = 0;
    if (!id || !id[0]) return 0;
    for (; id[n]; n++) {
        char c = id[n];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return 0;
    }
    return n < 32;
}

void lua_data_dir(const char *app_id, char *out, uint32_t cap)
{
    char p[FO_PATH_MAX];
    if (fo_join("C:\\Users\\Default\\AppData", lua_id_valid(app_id) ? app_id : "atelier", p)) p[0] = 0;
    scopy(out, p, cap);
}

/* ---------------------------------------------------------------- files */

uint8_t *lua_read_file(const char *path, uint32_t *len, uint32_t max)
{
    struct vfs_stat st;
    if (vfs_stat(path, &st) || st.type == VFS_DIRECTORY || st.size > max) return NULL;
    struct vfs_node *f = vfs_open(path, VFS_O_READ);
    if (!f) return NULL;
    uint8_t *b = kmalloc((uint32_t)st.size + 1);
    if (!b) { vfs_close(f); return NULL; }
    uint32_t got = 0;
    while (got < st.size) {
        int n = vfs_read(f, got, (uint32_t)st.size - got, b + got);
        if (n <= 0) break;
        got += (uint32_t)n;
    }
    vfs_close(f);
    b[got] = 0;
    *len = got;
    return b;
}

int lua_write_file(const char *path, const void *data, uint32_t len)
{
    struct vfs_stat st;
    if (vfs_stat(path, &st) != 0 && vfs_create(path, VFS_FILE) < 0) return -1;
    struct vfs_node *f = vfs_open(path, VFS_O_WRITE | VFS_O_TRUNC);
    if (!f) return -1;
    uint32_t done = 0;
    int ok = 1;
    while (done < len) {
        uint32_t chunk = len - done > 65536u ? 65536u : len - done;
        int w = vfs_write(f, done, chunk, (const uint8_t *)data + done);
        if (w != (int)chunk) { ok = 0; break; }
        done += chunk;
    }
    vfs_flush(f);
    vfs_close(f);
    return ok ? 0 : -1;
}

/* ------------------------------------------------------------- manifest */

int lua_manifest_parse(const char *src, uint32_t len, struct lua_manifest *m)
{
    memset(m, 0, sizeof *m);
    scopy(m->version, "1.0", sizeof m->version);
    scopy(m->cat, "bureautique", sizeof m->cat);
    uint32_t i = 0;
    if (len >= 3 && (uint8_t)src[0] == 0xEF && (uint8_t)src[1] == 0xBB && (uint8_t)src[2] == 0xBF) i = 3;
    while (i < len) {
        uint32_t e = i;
        while (e < len && src[e] != '\n') e++;
        uint32_t a = i, b = e;
        while (a < b && (src[a] == ' ' || src[a] == '\t')) a++;
        while (b > a && (src[b - 1] == ' ' || src[b - 1] == '\r' || src[b - 1] == '\t')) b--;
        i = e + 1;
        if (a == b) continue;
        if (b - a < 2 || src[a] != '-' || src[a + 1] != '-') break;   /* the manifest ends at the code */
        a += 2;
        while (a < b && src[a] == ' ') a++;
        if (a >= b || src[a] != '@') continue;
        a++;
        uint32_t c = a;
        while (c < b && src[c] != ':') c++;
        if (c >= b) continue;
        char key[16], val[256];
        uint32_t kl = c - a, vl;
        while (kl && src[a + kl - 1] == ' ') kl--;
        if (kl >= sizeof key) continue;
        for (uint32_t k = 0; k < kl; k++) {
            char ch = src[a + k];
            key[k] = (char)((ch >= 'A' && ch <= 'Z') ? ch + 32 : ch);
        }
        key[kl] = 0;
        c++;
        while (c < b && src[c] == ' ') c++;
        vl = b - c < sizeof val - 1 ? b - c : sizeof val - 1;
        memcpy(val, src + c, vl);
        val[vl] = 0;
        if (!strcmp(key, "nom")) scopy(m->name, val, sizeof m->name);
        else if (!strcmp(key, "id")) scopy(m->id, val, sizeof m->id);
        else if (!strcmp(key, "version")) scopy(m->version, val, sizeof m->version);
        else if (!strcmp(key, "auteur")) scopy(m->author, val, sizeof m->author);
        else if (!strcmp(key, "categorie")) scopy(m->cat, val, sizeof m->cat);
        else if (!strcmp(key, "description")) scopy(m->desc, val, sizeof m->desc);
        else if (!strcmp(key, "icone")) scopy(m->icon, val, sizeof m->icon);
    }
    return (m->name[0] && m->id[0]) ? 0 : -1;
}

static int version_number(const char *v, uint32_t *out)
{
    uint32_t p[3] = { 0, 0, 0 }, k = 0;
    if (!v[0]) return -1;
    for (const char *s = v; *s; s++) {
        if (*s == '.') { if (++k > 2) return -1; continue; }
        if (*s < '0' || *s > '9') return -1;
        p[k] = p[k] * 10 + (uint32_t)(*s - '0');
        if (p[k] > 999) return -1;
    }
    if (p[1] > 99 || p[2] > 99) return -1;
    *out = p[0] * 10000 + p[1] * 100 + p[2];
    return 0;
}

/* -------------------------------------------------------------- packages */

int fapp_build(const struct lua_manifest *m, const char *code, uint32_t len,
               const uint8_t *icon, uint32_t icon_len, uint8_t **out, uint32_t *out_len,
               char *err, uint32_t errcap)
{
    uint32_t vnum;
    if (!m->name[0])
        return fail(err, errcap, "Il manque la ligne \xc2\xab -- @nom: ... \xc2\xbb au d\xc3\xa9" "but du programme.");
    if (!lua_id_valid(m->id)) {
        scopy(err, "La ligne \xc2\xab -- @id: ... \xc2\xbb doit donner un identifiant de 31 caract\xc3\xa8res "
              "au plus : "
              "minuscules sans accents, chiffres et tirets (exemple : mon-jeu).", errcap);
        return -1;
    }
    if (version_number(m->version, &vnum))
        return fail(err, errcap, "La version doit s'\xc3\xa9" "crire comme 1.0 ou 1.2.3.");
    if (len >= 3 && (uint8_t)code[0] == 0xEF && (uint8_t)code[1] == 0xBB && (uint8_t)code[2] == 0xBF) {
        code += 3;
        len -= 3;
    }
    if (len && code[0] == 0x1B)
        return fail(err, errcap, "Le code Lua pr\xc3\xa9" "compil\xc3\xa9 n'est pas accept\xc3\xa9.");
    uint64_t total = (uint64_t)FAPP_HDR + icon_len + len;
    if (total > FAPP_MAX) { scopy(err, "Le paquet d\xc3\xa9passerait 32 Mo.", errcap); return -1; }
    uint8_t *p = kmalloc_zeroed((uint32_t)total);
    if (!p) { scopy(err, "M\xc3\xa9moire insuffisante.", errcap); return -1; }
    memcpy(p, "FAPP", 4);
    p[4] = 2; p[5] = 0;                                    /* format 2: Lua */
    p[6] = (uint8_t)(FAPP_HDR & 0xFF); p[7] = (uint8_t)(FAPP_HDR >> 8);
    wr32(p + 8, 1);
    wr32(p + 12, vnum);
    scopy((char *)p + 16, m->id, 32);
    scopy((char *)p + 48, m->name, 48);
    scopy((char *)p + 96, m->version, 16);
    scopy((char *)p + 112, m->author, 48);
    scopy((char *)p + 160, m->cat[0] ? m->cat : "bureautique", 16);
    scopy((char *)p + 224, m->desc, 256);
    if (icon_len) memcpy(p + FAPP_HDR, icon, icon_len);
    memcpy(p + FAPP_HDR + icon_len, code, len);
    wr32(p + 480, icon_len ? FAPP_HDR : 0);
    wr32(p + 484, icon_len);
    wr32(p + 488, FAPP_HDR + icon_len);
    wr32(p + 492, len);
    wr32(p + 496, kcrc32(p + FAPP_HDR, icon_len + len));
    *out = p;
    *out_len = (uint32_t)total;
    return 0;
}

static void field(const uint8_t *p, uint32_t off, uint32_t n, char *out, uint32_t cap)
{
    uint32_t k = 0;
    while (k < n && k + 1 < cap && p[off + k]) { out[k] = (char)p[off + k]; k++; }
    out[k] = 0;
}

int fapp_parse(const uint8_t *p, uint32_t n, struct fapp_info *fi, char *err, uint32_t errcap)
{
    memset(fi, 0, sizeof *fi);
    if (n < FAPP_HDR || memcmp(p, "FAPP", 4))
        return fail(err, errcap, "Ce fichier n'est pas un paquet d'application FarfaOS.");
    fi->fmt = (uint32_t)p[4] | (uint32_t)p[5] << 8;
    uint32_t hs = (uint32_t)p[6] | (uint32_t)p[7] << 8;
    fi->api = rd32(p + 8);
    fi->vnum = rd32(p + 12);
    fi->icon_off = rd32(p + 480); fi->icon_len = rd32(p + 484);
    fi->code_off = rd32(p + 488); fi->code_len = rd32(p + 492);
    uint32_t crc = rd32(p + 496), res_off = rd32(p + 500), res_len = rd32(p + 504);
    if (hs != FAPP_HDR || fi->fmt < 1 || fi->fmt > 3)
        return fail(err, errcap, "Paquet d'un format inconnu (FarfaOS plus r\xc3\xa9" "cent ?).");
    if (fi->code_off < FAPP_HDR || fi->code_off > n || fi->code_len > n - fi->code_off ||
        (fi->icon_len && (fi->icon_off < FAPP_HDR || fi->icon_off > n || fi->icon_len > n - fi->icon_off)) ||
        (res_len && (res_off < FAPP_HDR || res_off > n || res_len > n - res_off))) {
        scopy(err, "Paquet ab\xc3\xae" "m\xc3\xa9 (tailles incoh\xc3\xa9rentes).", errcap);
        return -1;
    }
    if (kcrc32(p + FAPP_HDR, n - FAPP_HDR) != crc)
        return fail(err, errcap, "Paquet ab\xc3\xae" "m\xc3\xa9 (somme de contr\xc3\xb4le fausse) : "
                                 "t\xc3\xa9l\xc3\xa9" "chargez-le \xc3\xa0 nouveau.");
    if (fi->api > FAPP_API)
        return fail(err, errcap, "Cette application demande une version plus r\xc3\xa9" "cente de FarfaOS.");
    field(p, 16, 32, fi->m.id, sizeof fi->m.id);
    field(p, 48, 48, fi->m.name, sizeof fi->m.name);
    field(p, 96, 16, fi->m.version, sizeof fi->m.version);
    field(p, 112, 48, fi->m.author, sizeof fi->m.author);
    field(p, 160, 16, fi->m.cat, sizeof fi->m.cat);
    field(p, 224, 256, fi->m.desc, sizeof fi->m.desc);
    if (!lua_id_valid(fi->m.id) || !fi->m.name[0]) return fail(err, errcap, "Paquet sans nom ou identifiant valable.");
    return 0;
}

int fapp_install(const char *path, char *err, uint32_t errcap)
{
    uint32_t n;
    uint8_t *p = lua_read_file(path, &n, FAPP_MAX);
    if (!p) { scopy(err, "Paquet introuvable ou illisible.", errcap); return -1; }
    struct fapp_info fi;
    if (fapp_parse(p, n, &fi, err, errcap)) { kfree(p); return -1; }
    if (fi.fmt == 1) {
        kfree(p);
        scopy(err, "Ce paquet contient un programme en C de FarfaOS 2 : il ne fonctionne pas sur FarfaOS 64.", errcap);
        return -1;
    }
    struct vfs_stat st;
    if (vfs_stat(FAPP_DIR, &st) != 0) (void)vfs_create(FAPP_DIR, VFS_DIRECTORY);
    char name[48], dst[FO_PATH_MAX];
    scopy(name, fi.m.id, sizeof name - 6);
    uint32_t l = (uint32_t)strlen(name);
    memcpy(name + l, ".fapp", 6);
    if (fo_join(FAPP_DIR, name, dst)) { kfree(p); scopy(err, "Chemin trop long.", errcap); return -1; }
    int same = !strcmp(dst, path);
    int r = same ? 0 : lua_write_file(dst, p, n);
    kfree(p);
    if (r)
        return fail(err, errcap, "Impossible d'\xc3\xa9" "crire dans C:\\Programmes "
                                 "(disque plein ou en lecture seule ?).");
    klog(LOG_INFO, "fapp", "installed '%s' %s", (const char *)fi.m.id, (const char *)fi.m.version);
    return 0;
}
