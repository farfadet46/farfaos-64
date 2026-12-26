/* ============================================================================
 * chr_install.c -- downloads Chromium and puts it under C:\Linux\chromium
 *
 * The package is @sparticuz/chromium on the npm registry: Chromium built
 * without a window system, compressed with Brotli, with the NSS libraries and
 * a font. It goes from the network to the disk in one pass, nothing kept
 * aside: pieces of the .tgz (HTTP ranges), gunzip, tar, Brotli, then the files
 * themselves or the second tar they are in. The SHA-256 of the whole package
 * is compared to the one written here before the program may be started: the
 * file `installe` is made last.
 * ============================================================================ */

#include "chr_install.h"
#include "desktop/farfa_abi.h"
#include "farfa_sys.h"
#include "kernel/fs/vfs.h"
#include "kernel/mm/heap.h"
#include "kernel/net/http.h"
#include "libc/string.h"
#include <brotli/decode.h>

#define PKG_URL  "https://registry.npmjs.org/@sparticuz/chromium/-/chromium-158.0.1.tgz"
#define PKG_SIZE 76429276u
#define PIECE    (4u << 20)
#define DONE_MARK CHR_DIR "\\installe"
#define VERSION  "158.0.1"

static const uint8_t PKG_SHA256[32] = {
    0x75, 0x01, 0xf4, 0xd7, 0x65, 0x93, 0x20, 0xa2, 0x5c, 0x86, 0x56, 0x82, 0x46, 0xc2, 0xca, 0x87,
    0xf5, 0x51, 0x78, 0x60, 0xfb, 0x4a, 0xf0, 0xe1, 0x65, 0xd6, 0x7c, 0x2e, 0x94, 0x0f, 0xb8, 0x4e,
};

/* ---- SHA-256 -------------------------------------------------------------- */

struct sha { uint32_t h[8]; uint64_t n; uint8_t b[64]; };

static const uint32_t SHA_K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROR(x, n) ((x) >> (n) | (x) << (32 - (n)))

static void sha_block(struct sha *s, const uint8_t *p)
{
    uint32_t w[64], v[8];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t a = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ w[i - 15] >> 3;
        uint32_t b = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ w[i - 2] >> 10;
        w[i] = w[i - 16] + a + w[i - 7] + b;
    }
    memcpy(v, s->h, sizeof v);
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = v[7] + (ROR(v[4], 6) ^ ROR(v[4], 11) ^ ROR(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) +
                      SHA_K[i] + w[i];
        uint32_t t2 = (ROR(v[0], 2) ^ ROR(v[0], 13) ^ ROR(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        for (int k = 7; k > 0; k--) v[k] = v[k - 1];
        v[4] += t1;
        v[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) s->h[i] += v[i];
}

static void sha_init(struct sha *s)
{
    static const uint32_t h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    memcpy(s->h, h, sizeof h);
    s->n = 0;
}

static void sha_add(struct sha *s, const uint8_t *p, uint32_t n)
{
    uint32_t have = (uint32_t)(s->n & 63);
    s->n += n;
    while (n) {
        uint32_t k = 64 - have < n ? 64 - have : n;
        if (!have && k == 64) sha_block(s, p);
        else {
            memcpy(s->b + have, p, k);
            if (have + k == 64) sha_block(s, s->b);
        }
        have = (have + k) & 63;
        p += k;
        n -= k;
    }
}

static void sha_end(struct sha *s, uint8_t out[32])
{
    uint64_t bits = s->n * 8;
    uint8_t pad[72];
    uint32_t n = 64 - (uint32_t)((s->n + 8) & 63);
    memset(pad, 0, sizeof pad);
    pad[0] = 0x80;
    for (int i = 0; i < 8; i++) pad[n + (uint32_t)i] = (uint8_t)(bits >> (56 - 8 * i));
    sha_add(s, pad, n + 8);
    for (int i = 0; i < 32; i++) out[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i % 4)));
}

/* ---- tar, a piece at a time ------------------------------------------------ */

struct tar {
    uint8_t  hd[512];
    uint32_t have;                  /* of the header */
    uint64_t left, pad;             /* of the current file */
    int      open;
    int    (*begin)(void *u, const char *name, uint64_t size);     /* 1: wanted, 0: skipped, -1 */
    int    (*data)(void *u, const uint8_t *p, uint32_t n);
    int    (*end)(void *u);
    void    *u;
};

static int tar_feed(struct tar *t, const uint8_t *p, uint32_t n)
{
    while (n) {
        uint32_t k;
        if (t->left) {
            k = t->left < n ? (uint32_t)t->left : n;
            if (t->open && t->data(t->u, p, k)) return -1;
            t->left -= k;
            if (!t->left && t->open) { t->open = 0; if (t->end(t->u)) return -1; }
        } else if (t->pad) {
            k = t->pad < n ? (uint32_t)t->pad : n;
            t->pad -= k;
        } else {
            k = 512 - t->have < n ? 512 - t->have : n;
            memcpy(t->hd + t->have, p, k);
            t->have += k;
            if (t->have == 512) {
                char name[101];
                uint64_t size = 0;
                t->have = 0;
                memcpy(name, t->hd, 100);
                name[100] = 0;
                for (int i = 124; i < 135; i++)
                    if (t->hd[i] >= '0' && t->hd[i] <= '7') size = size * 8 + (uint64_t)(t->hd[i] - '0');
                t->left = size;
                t->pad = (512 - (size & 511)) & 511;
                t->open = 0;
                if (name[0] && size && (t->hd[156] == '0' || !t->hd[156])) {
                    int r = t->begin(t->u, name, size);
                    if (r < 0) return -1;
                    t->open = r;
                }
            }
        }
        p += k;
        n -= k;
    }
    return 0;
}

/* ---- the state ------------------------------------------------------------ */

struct job {
    struct chr_install *ci;
    /* the package, read in order */
    uint8_t *piece;
    uint32_t have, at, off;         /* piece[at..have); off: of the next piece */
    struct sha sha;
    int      failed;
    /* deflate */
    uint32_t bits;
    int      nbits;
    uint8_t *win;
    uint32_t wpos;
    /* inside it */
    struct tar outer, inner;
    BrotliDecoderState *br;
    uint8_t *out;                   /* what Brotli gives */
    int      to_tar;                /* the entry is itself a tar */
    struct vfs_node *file;
    uint32_t fpos;
    uint8_t *fbuf;                  /* writes are gathered: a disk block at a time is slow */
    uint32_t fhave;
};

#define OUT_CAP  (256u << 10)
#define FBUF_CAP (512u << 10)

static int fail(struct job *j, const char *why)
{
    if (!j->failed) strlcpy(j->ci->error, why, sizeof j->ci->error);
    j->failed = 1;
    return -1;
}

/* ---- the files ------------------------------------------------------------- */

static int file_flush(struct job *j)
{
    uint32_t done = 0;
    while (done < j->fhave) {
        int w = vfs_write(j->file, j->fpos + done, j->fhave - done, j->fbuf + done);
        if (w <= 0) return fail(j, "Le disque a refus\xc3\xa9 l'\xc3\xa9" "criture : est-il plein ?");
        done += (uint32_t)w;
    }
    j->fpos += done;
    j->fhave = 0;
    return 0;
}

static int file_begin(struct job *j, const char *path)
{
    (void)vfs_unlink(path);
    j->file = vfs_open(path, VFS_O_READ | VFS_O_WRITE | VFS_O_CREATE);
    j->fpos = j->fhave = 0;
    if (j->file) return 0;
    return fail(j, "Impossible de cr\xc3\xa9" "er les fichiers dans C:\\Linux\\chromium.");
}

static int file_data(struct job *j, const uint8_t *p, uint32_t n)
{
    while (n) {
        uint32_t k = FBUF_CAP - j->fhave < n ? FBUF_CAP - j->fhave : n;
        memcpy(j->fbuf + j->fhave, p, k);
        j->fhave += k;
        p += k;
        n -= k;
        if (j->fhave == FBUF_CAP && file_flush(j)) return -1;
    }
    return 0;
}

static int file_end(struct job *j)
{
    int r = file_flush(j);
    vfs_close(j->file);
    j->file = NULL;
    return r;
}

static const char *base(const char *n)
{
    const char *b = n;
    for (; *n; n++) if (*n == '/') b = n + 1;
    return b;
}

/* A file of the second tar: all in one directory, the fonts in theirs. */
static int in_begin(void *u, const char *name, uint64_t size)
{
    struct job *j = u;
    char path[200];
    const char *b = base(name);
    uint32_t l = (uint32_t)strlen(b);
    int font = l > 4 && !strcmp(b + l - 4, ".ttf");
    (void)size;
    if (!strcmp(b, "fonts.conf") || l > 100) return 0;     /* ours says where the fonts are */
    snprintf(path, sizeof path, "%s\\%s%s", CHR_DIR, font ? "fonts\\" : "", b);
    return file_begin(j, path) ? -1 : 1;
}

static int in_data(void *u, const uint8_t *p, uint32_t n) { return file_data(u, p, n); }
static int in_end(void *u) { return file_end(u); }

/* A file of the package: those under bin are compressed with Brotli. */
static int pkg_begin(void *u, const char *name, uint64_t size)
{
    struct job *j = u;
    const char *b = base(name);
    uint32_t l = (uint32_t)strlen(b);
    (void)size;
    if (strncmp(name, "package/bin/", 12) || l < 4 || strcmp(b + l - 3, ".br")) return 0;
    j->to_tar = l > 7 && !strcmp(b + l - 7, ".tar.br");
    if (!j->to_tar && strcmp(b, "chromium.br")) return 0;
    j->br = BrotliDecoderCreateInstance(NULL, NULL, NULL);
    if (!j->br) return fail(j, "Pas assez de m\xc3\xa9moire pour d\xc3\xa9" "compresser.");
    if (j->to_tar) {
        memset(&j->inner, 0, sizeof j->inner);
        j->inner.begin = in_begin;
        j->inner.data = in_data;
        j->inner.end = in_end;
        j->inner.u = j;
        return 1;
    }
    return file_begin(j, CHR_EXE) ? -1 : 1;
}

static int pkg_data(void *u, const uint8_t *p, uint32_t n)
{
    struct job *j = u;
    size_t in = n;
    for (;;) {
        size_t room = OUT_CAP;
        uint8_t *o = j->out;
        BrotliDecoderResult r = BrotliDecoderDecompressStream(j->br, &in, &p, &room, &o, NULL);
        uint32_t got = OUT_CAP - (uint32_t)room;
        if (r == BROTLI_DECODER_RESULT_ERROR) return fail(j, "Le paquet est ab\xc3\xaem\xc3\xa9 (Brotli).");
        if (got && (j->to_tar ? tar_feed(&j->inner, j->out, got) : file_data(j, j->out, got))) return -1;
        if (r != BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT) return 0;
    }
}

static int pkg_end(void *u)
{
    struct job *j = u;
    int ok = BrotliDecoderIsFinished(j->br);
    BrotliDecoderDestroyInstance(j->br);
    j->br = NULL;
    if (!ok) return fail(j, "Le paquet est incomplet.");
    return j->to_tar ? 0 : file_end(j);
}

/* ---- the network ---------------------------------------------------------- */

static int next_piece(struct job *j)
{
    uint32_t want = PKG_SIZE - j->off < PIECE ? PKG_SIZE - j->off : PIECE;
    if (!want) return fail(j, "Le paquet est incomplet.");
    kfree(j->piece);
    j->piece = NULL;
    for (int tries = 0; tries < 6 && !j->ci->cancel; tries++) {
        struct http_opts o;
        struct http_response r;
        int e;
        memset(&o, 0, sizeof o);
        o.range_from = j->off;
        o.range_to = j->off + want - 1;
        o.cancel = &j->ci->cancel;
        e = http_request(PKG_URL, &o, &r, want + 65536, 180000, HTTP_RANGE);
        if (!e && r.status == 206 && r.body_len == want) {
            j->piece = r.body;                            /* ours to free now */
            j->have = want;
            j->at = 0;
            j->off += want;
            sha_add(&j->sha, j->piece, want);
            j->ci->done = j->off;
            strlcpy(j->ci->step, "T\xc3\xa9l\xc3\xa9" "chargement et installation de Chromium...", sizeof j->ci->step);
            return 0;
        }
        if (!e) http_response_free(&r);
        strlcpy(j->ci->step, "La connexion a \xc3\xa9t\xc3\xa9 coup\xc3\xa9" "e, nouvel essai...", sizeof j->ci->step);
        fs_sleep_ms(1000u << tries);
    }
    return fail(j, j->ci->cancel ? "Installation annul\xc3\xa9" "e." :
                "Le t\xc3\xa9l\xc3\xa9" "chargement a \xc3\xa9" "chou\xc3\xa9 : v\xc3\xa9rifiez la connexion, puis "
                "r\xc3\xa9" "essayez.");
}

/* ---- gunzip --------------------------------------------------------------- */

#define WIN 32768u

static int byte(struct job *j)
{
    if (j->at >= j->have && (j->failed || next_piece(j))) return 0;
    return j->piece[j->at++];
}

static uint32_t bits(struct job *j, int n)
{
    uint32_t v;
    while (j->nbits < n) { j->bits |= (uint32_t)byte(j) << j->nbits; j->nbits += 8; }
    v = j->bits & ((1u << n) - 1);
    j->bits >>= n;
    j->nbits -= n;
    return v;
}

static int out_byte(struct job *j, uint8_t b)
{
    j->win[j->wpos++] = b;
    if (j->wpos < WIN) return 0;
    j->wpos = 0;
    return tar_feed(&j->outer, j->win, WIN);
}

/* A stored block: most of the package, whose files are already compressed. */
static int stored(struct job *j)
{
    uint32_t len;
    j->bits >>= j->nbits & 7;
    j->nbits &= ~7;
    len = bits(j, 16);
    if ((len ^ bits(j, 16)) != 0xFFFF) return fail(j, "Le paquet est ab\xc3\xaem\xc3\xa9 (gzip).");
    while (len && j->nbits) { if (out_byte(j, (uint8_t)bits(j, 8))) return -1; len--; }
    while (len) {
        uint32_t k;
        if (j->at >= j->have && next_piece(j)) return -1;
        k = j->have - j->at;
        if (k > len) k = len;
        if (k > WIN - j->wpos) k = WIN - j->wpos;
        memcpy(j->win + j->wpos, j->piece + j->at, k);
        j->wpos += k;
        j->at += k;
        len -= k;
        if (j->wpos == WIN) {
            j->wpos = 0;
            if (tar_feed(&j->outer, j->win, WIN)) return -1;
        }
    }
    return 0;
}

struct huff { uint16_t count[16], sym[288]; };

static void huff_make(struct huff *h, const uint8_t *len, int n)
{
    uint16_t at[16];
    memset(h->count, 0, sizeof h->count);
    for (int i = 0; i < n; i++) h->count[len[i]]++;
    h->count[0] = 0;
    at[1] = 0;
    for (int i = 1; i < 15; i++) at[i + 1] = (uint16_t)(at[i] + h->count[i]);
    for (int i = 0; i < n; i++) if (len[i]) h->sym[at[len[i]]++] = (uint16_t)i;
}

static int huff_get(struct job *j, const struct huff *h)
{
    int code = 0, first = 0, idx = 0;
    for (int l = 1; l <= 15; l++) {
        code |= (int)bits(j, 1);
        if (code - h->count[l] < first) return h->sym[idx + (code - first)];
        idx += h->count[l];
        first = (first + h->count[l]) << 1;
        code <<= 1;
    }
    return -1;
}

static int coded(struct job *j, const struct huff *lit, const struct huff *dist)
{
    static const uint16_t LB[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83,
                                     99, 115, 131, 163, 195, 227, 258 };
    static const uint8_t LX[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4,
                                    5, 5, 5, 5, 0 };
    static const uint16_t DB[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769,
                                     1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
    static const uint8_t DX[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11,
                                    12, 12, 13, 13 };
    for (;;) {
        int s = huff_get(j, lit), d;
        uint32_t n, back;
        if (j->failed) return -1;
        if (s < 0 || s > 285) return fail(j, "Le paquet est ab\xc3\xaem\xc3\xa9 (gzip).");
        if (s < 256) { if (out_byte(j, (uint8_t)s)) return -1; continue; }
        if (s == 256) return 0;
        n = LB[s - 257] + bits(j, LX[s - 257]);
        d = huff_get(j, dist);
        if (d < 0 || d > 29) return fail(j, "Le paquet est ab\xc3\xaem\xc3\xa9 (gzip).");
        back = DB[d] + bits(j, DX[d]);
        while (n--) if (out_byte(j, j->win[(j->wpos - back) & (WIN - 1)])) return -1;
    }
}

static int dynamic(struct job *j, struct huff *lit, struct huff *dist)
{
    static const uint8_t ORD[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    uint8_t len[320];
    int nl = (int)bits(j, 5) + 257, nd = (int)bits(j, 5) + 1, nc = (int)bits(j, 4) + 4, i = 0;
    memset(len, 0, sizeof len);
    for (; i < nc; i++) len[ORD[i]] = (uint8_t)bits(j, 3);
    huff_make(lit, len, 19);
    memset(len, 0, sizeof len);
    for (i = 0; i < nl + nd;) {
        int s = huff_get(j, lit), n = 1;
        uint8_t v = 0;
        if (s < 0 || j->failed) return fail(j, "Le paquet est ab\xc3\xaem\xc3\xa9 (gzip).");
        if (s < 16) v = (uint8_t)s;
        else if (s == 16) { v = i ? len[i - 1] : 0; n = 3 + (int)bits(j, 2); }
        else if (s == 17) n = 3 + (int)bits(j, 3);
        else n = 11 + (int)bits(j, 7);
        if (i + n > nl + nd) return fail(j, "Le paquet est ab\xc3\xaem\xc3\xa9 (gzip).");
        while (n--) len[i++] = v;
    }
    huff_make(lit, len, nl);
    huff_make(dist, len + nl, nd);
    return 0;
}

static int gunzip(struct job *j, struct huff *lit, struct huff *dist)
{
    uint8_t hd[10], len[320];
    int last;
    for (int i = 0; i < 10; i++) hd[i] = (uint8_t)byte(j);
    if (j->failed) return -1;
    if (hd[0] != 0x1f || hd[1] != 0x8b || hd[2] != 8) return fail(j, "Le paquet n'est pas un gzip.");
    if (hd[3] & 4) { uint32_t n = (uint32_t)byte(j); n |= (uint32_t)byte(j) << 8; while (n--) (void)byte(j); }
    if (hd[3] & 8) while (byte(j) && !j->failed) { }
    if (hd[3] & 16) while (byte(j) && !j->failed) { }
    if (hd[3] & 2) { (void)byte(j); (void)byte(j); }
    do {
        uint32_t type;
        last = (int)bits(j, 1);
        type = bits(j, 2);
        if (j->failed || type == 3) return fail(j, "Le paquet est ab\xc3\xaem\xc3\xa9 (gzip).");
        if (type == 0) {
            if (stored(j)) return -1;
            continue;
        }
        if (type == 1) {
            for (int i = 0; i < 288; i++) len[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
            huff_make(lit, len, 288);
            memset(len, 5, 30);
            huff_make(dist, len, 30);
        } else if (dynamic(j, lit, dist)) {
            return -1;
        }
        if (coded(j, lit, dist)) return -1;
    } while (!last);
    if (j->wpos && tar_feed(&j->outer, j->win, j->wpos)) return -1;
    while (j->off < PKG_SIZE) if (next_piece(j)) return -1;       /* the end, for the fingerprint */
    return 0;
}

/* ---- the whole ------------------------------------------------------------ */

static int write_text(const char *path, const char *text)
{
    struct vfs_node *f;
    int n = (int)strlen(text), w;
    (void)vfs_unlink(path);
    f = vfs_open(path, VFS_O_READ | VFS_O_WRITE | VFS_O_CREATE);
    if (!f) return -1;
    w = vfs_write(f, 0, (uint32_t)n, (const uint8_t *)text);
    (void)vfs_flush(f);
    vfs_close(f);
    return w == n ? 0 : -1;
}

int chr_installed(void)
{
    char v[16];
    struct vfs_stat st;
    struct vfs_node *f;
    int n;
    if (vfs_stat(CHR_EXE, &st) != 0 || !(f = vfs_open(DONE_MARK, VFS_O_READ))) return 0;
    n = vfs_read(f, 0, sizeof v - 1, (uint8_t *)v);
    vfs_close(f);
    if (n < 0) n = 0;
    v[n] = 0;
    return !strcmp(v, VERSION);
}

uint64_t chr_free_bytes(void)
{
    struct vfs_volume_info vi;
    memset(&vi, 0, sizeof vi);
    if (FCALL3(FOP_FS_VOLUME_INFO, 'C', &vi, VFS_VOLINFO_SIZE) != 0) return 0;
    return vi.free_units * vi.sectors_per_unit * vi.bytes_per_sector;
}

int chr_install_run(struct chr_install *ci)
{
    struct job *j = kmalloc_zeroed(sizeof *j);
    struct huff *h = kmalloc(2 * sizeof *h);
    uint8_t sum[32];
    int r = -1;

    ci->error[0] = 0;
    ci->done = 0;
    ci->total = PKG_SIZE;
    strlcpy(ci->step, "Connexion \xc3\xa0 registry.npmjs.org...", sizeof ci->step);
    if (!j || !h) { strlcpy(ci->error, "Pas assez de m\xc3\xa9moire.", sizeof ci->error); goto out; }
    j->ci = ci;
    j->win = kmalloc_zeroed(WIN);
    j->out = kmalloc(OUT_CAP);
    j->fbuf = kmalloc(FBUF_CAP);
    if (!j->win || !j->out || !j->fbuf) { (void)fail(j, "Pas assez de m\xc3\xa9moire."); goto out; }
    (void)vfs_unlink(DONE_MARK);
    (void)vfs_create("C:\\Linux", VFS_DIRECTORY);          /* those already there stay */
    (void)vfs_create("C:\\Linux\\tmp", VFS_DIRECTORY);
    (void)vfs_create(CHR_DIR, VFS_DIRECTORY);
    (void)vfs_create(CHR_DIR "\\fonts", VFS_DIRECTORY);
    sha_init(&j->sha);
    j->outer.begin = pkg_begin;
    j->outer.data = pkg_data;
    j->outer.end = pkg_end;
    j->outer.u = j;
    if (gunzip(j, &h[0], &h[1])) { (void)fail(j, "Le paquet ne s'installe pas."); goto out; }
    strlcpy(ci->step, "V\xc3\xa9rification...", sizeof ci->step);
    sha_end(&j->sha, sum);
    if (memcmp(sum, PKG_SHA256, 32)) {
        (void)fail(j, "L'empreinte du paquet n'est pas celle attendue : il n'est pas utilis\xc3\xa9.");
        goto out;
    }
    if (write_text(CHR_DIR "\\fonts.conf",
                   "<?xml version=\"1.0\"?>\n<!DOCTYPE fontconfig SYSTEM \"fonts.dtd\">\n<fontconfig>"
                   "<dir>/chromium/fonts</dir><cachedir>/tmp/fonts-cache</cachedir><config></config></fontconfig>\n") ||
        write_text(DONE_MARK, VERSION)) {
        (void)fail(j, "Le disque a refus\xc3\xa9 l'\xc3\xa9" "criture : est-il plein ?");
        goto out;
    }
    r = 0;
out:
    if (j) {
        if (j->file) vfs_close(j->file);
        if (j->br) BrotliDecoderDestroyInstance(j->br);
        if (r) (void)vfs_unlink(CHR_EXE);                 /* its place back */
        kfree(j->piece);
        kfree(j->win);
        kfree(j->out);
        kfree(j->fbuf);
    }
    kfree(h);
    kfree(j);
    return r;
}
