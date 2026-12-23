/* ============================================================================
 * installer.c -- install FarfaOS 64 from the live ISO (desktop/installer.h)
 *
 * The ISO (tools/farfaos/make_iso.py) carries INSTALL.IMG in its ISO 9660
 * root: the build's system disk, never booted, in LZ4 chunks
 * (include/boot/live_image.h). It is found on whatever device the ISO was
 * booted from (a CD: 2048-byte sectors; a USB stick: 512) by reading the
 * volume descriptor and the root directory, then unpacked chunk by chunk
 * onto the chosen disk, zeros included (the A/B metadata partition must read
 * as zeros). A disk larger than the image keeps its tail: the image's GPT
 * describes a disk of the image's size, which is valid.
 * ============================================================================ */

#include "desktop/installer.h"
#include "boot/live_image.h"
#include "kernel/drivers/blkdev.h"
#include "kernel/fs/partition.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/task.h"
#include "libs/lz4.h"
#include "libc/string.h"

#define INST_IO        (64u << 10)           /* bytes per device read / write */
#define ISO_SECTOR     2048u

struct src {
    const struct blkdev *dev;
    uint64_t off, size;                      /* INSTALL.IMG on the device, bytes */
    struct live_image_header h;
};

static spinlock_t s_lock = SPINLOCK_INIT;
static int s_state = INST_IDLE;
static uint64_t s_done, s_total;
static char s_err[160];
static char s_target[16];
static struct src s_src;
static int s_src_probed, s_src_ok;

static void set_err(const char *m)
{
    uint64_t fl;
    spin_lock_irqsave(&s_lock, &fl);
    uint32_t i = 0;
    for (; m[i] && i + 1 < sizeof s_err; i++) s_err[i] = m[i];
    s_err[i] = 0;
    s_state = INST_FAILED;
    spin_unlock_irqrestore(&s_lock, fl);
}

static void copy_str(char *d, const char *s, uint32_t cap)
{
    uint32_t i = 0;
    if (!cap) return;
    for (; s[i] && i + 1 < cap; i++) d[i] = s[i];
    d[i] = 0;
}

static int starts(const char *s, const char *p)
{
    while (*p) if (*s++ != *p++) return 0;
    return 1;
}

/* A whole disk (not a partition "diskNpM", not the live C: "live0"). */
static int whole_disk(const struct blkdev *d)
{
    return d && d->active && d->read && !starts(d->name, "disk") && !starts(d->name, "live");
}

/* Read len bytes at byte offset off of the device. */
static int read_at(const struct blkdev *d, uint64_t off, void *dst, uint32_t len, uint8_t *tmp)
{
    uint32_t ss = d->sector_size;
    uint8_t *out = dst;
    while (len) {
        uint64_t lba = off / ss;
        uint32_t skip = (uint32_t)(off % ss);
        uint32_t want = skip + len;
        uint32_t secs = (want + ss - 1) / ss;
        if (secs > INST_IO / ss) secs = INST_IO / ss;
        if (lba + secs > d->sector_count) return -1;
        if (blkdev_read(d, lba, secs, tmp) != 0) return -1;
        uint32_t got = secs * ss - skip;
        if (got > len) got = len;
        memcpy(out, tmp + skip, got);
        out += got; off += got; len -= got;
    }
    return 0;
}

/* INSTALL.IMG on this device? */
static int probe(const struct blkdev *d, struct src *s, uint8_t *tmp)
{
    if (!d->sector_size || d->sector_count * d->sector_size < 64u * ISO_SECTOR) return 0;
    static uint8_t pvd[ISO_SECTOR], dir[ISO_SECTOR];
    if (read_at(d, 16u * ISO_SECTOR, pvd, ISO_SECTOR, tmp)) return 0;
    if (pvd[0] != 1 || memcmp(pvd + 1, "CD001", 5) || memcmp(pvd + 40, "FARFAOS64", 9)) return 0;
    uint32_t root_lba, root_len;
    memcpy(&root_lba, pvd + 156 + 2, 4);
    memcpy(&root_len, pvd + 156 + 10, 4);
    if (root_len > ISO_SECTOR) root_len = ISO_SECTOR;
    if (read_at(d, (uint64_t)root_lba * ISO_SECTOR, dir, root_len, tmp)) return 0;
    for (uint32_t at = 0; at + 33 < root_len && dir[at];) {
        uint32_t rl = dir[at], nl = dir[at + 32];
        if (rl < 34 || at + rl > root_len) break;
        if (nl == 13 && !memcmp(dir + at + 33, "INSTALL.IMG;1", 13)) {
            uint32_t lba, size;
            memcpy(&lba, dir + at + 2, 4);
            memcpy(&size, dir + at + 10, 4);
            s->dev = d;
            s->off = (uint64_t)lba * ISO_SECTOR;
            s->size = size;
            if (read_at(d, s->off, &s->h, sizeof s->h, tmp)) return 0;
            const struct live_image_header *h = &s->h;
            if (h->magic != LIVE_IMAGE_MAGIC || h->version != LIVE_IMAGE_VERSION ||
                h->chunk != LIVE_IMAGE_CHUNK || h->size < (1u << 20) || h->size > LIVE_IMAGE_MAX ||
                (h->size & 511u) || h->nchunks != (h->size + h->chunk - 1) / h->chunk)
                return 0;
            return 1;
        }
        at += rl;
    }
    return 0;
}

static int find_source(void)
{
    if (s_src_probed) return s_src_ok;
    s_src_probed = 1;
    if (!partition_live_root()) return 0;
    uint8_t *tmp = kmalloc(INST_IO);
    if (!tmp) { s_src_probed = 0; return 0; }
    for (int i = 0; i < blkdev_count(); i++) {
        const struct blkdev *d = blkdev_get_by_index(i);
        if (whole_disk(d) && probe(d, &s_src, tmp)) {
            s_src_ok = 1;
            klog(LOG_INFO, "inst", "system image on %s (%u MiB packed, %u MiB disk)",
                 (const char *)d->name, (uint64_t)(s_src.size >> 20), (uint64_t)(s_src.h.size >> 20));
            break;
        }
    }
    kfree(tmp);
    return s_src_ok;
}

int inst_available(void) { return find_source(); }

uint64_t inst_needed(void) { return find_source() ? s_src.h.size : 0; }

static const char *kind_of(const char *n)
{
    if (starts(n, "nvme")) return "SSD NVMe";
    if (starts(n, "sata")) return "Disque SATA";
    if (starts(n, "virtio")) return "Disque virtuel";
    if (starts(n, "usb")) return "Disque ou cl\xc3\xa9 USB";
    if (starts(n, "ata")) return "Disque IDE";
    return "Disque";
}

int inst_list_disks(struct inst_disk *out, int max)
{
    int n = 0;
    if (!find_source()) return 0;
    for (int i = 0; i < blkdev_count() && n < max; i++) {
        const struct blkdev *d = blkdev_get_by_index(i);
        if (!whole_disk(d) || !d->write || d == s_src.dev || d->sector_size != 512u) continue;
        copy_str(out[n].name, d->name, sizeof out[n].name);
        copy_str(out[n].kind, kind_of(d->name), sizeof out[n].kind);
        out[n].bytes = d->sector_count * 512u;
        out[n].fits = out[n].bytes >= s_src.h.size;
        n++;
    }
    return n;
}

static void inst_main(void *arg)
{
    (void)arg;
    const struct blkdev *dst = blkdev_get(s_target);
    uint8_t *tmp = kmalloc(INST_IO);
    uint8_t *chunk = kmalloc(LIVE_IMAGE_CHUNK);
    uint32_t ccap = (uint32_t)lz4_compress_bound(LIVE_IMAGE_CHUNK);
    uint8_t *packed = kmalloc(ccap);
    if (!dst || !tmp || !chunk || !packed) { set_err("M\xc3\xa9moire insuffisante."); goto out; }
    const struct live_image_header *h = &s_src.h;
    uint64_t at = s_src.off + sizeof *h, end = s_src.off + s_src.size;
    klog(LOG_INFO, "inst", "installing on %s", (const char *)dst->name);
    for (uint32_t c = 0; c < h->nchunks; c++) {
        uint64_t off = (uint64_t)c * h->chunk;
        uint32_t want = (uint32_t)(h->size - off < h->chunk ? h->size - off : h->chunk);
        uint32_t clen;
        if (at + 4 > end || read_at(s_src.dev, at, &clen, 4, tmp)) {
            set_err("Lecture du support d'installation impossible."); goto out;
        }
        at += 4;
        if (clen == 0) {
            memset(chunk, 0, want);
        } else {
            if (clen > ccap || at + clen > end || read_at(s_src.dev, at, packed, clen, tmp)) {
                set_err("Lecture du support d'installation impossible."); goto out;
            }
            at += clen;
            if (lz4_decompress(packed, clen, chunk, want) != (int)want) {
                set_err("L'image du syst\xc3\xa8me est endommag\xc3\xa9" "e sur le support."); goto out;
            }
        }
        for (uint32_t w = 0; w < want; w += INST_IO) {
            uint32_t n = want - w < INST_IO ? want - w : INST_IO;
            if (blkdev_write(dst, (off + w) / 512u, n / 512u, chunk + w) != 0) {
                set_err("\xc3\x89" "criture sur le disque impossible."); goto out;
            }
        }
        uint64_t fl;
        spin_lock_irqsave(&s_lock, &fl);
        s_done = off + want;
        spin_unlock_irqrestore(&s_lock, fl);
        yield();
    }
    if (blkdev_sync(dst) != 0) { set_err("Le disque n'a pas confirm\xc3\xa9 l'\xc3\xa9" "criture."); goto out; }
    /* Read the GPT header back: it must be on the disk now. */
    if (blkdev_read(dst, 1, 1, tmp) != 0 || memcmp(tmp, "EFI PART", 8)) {
        set_err("V\xc3\xa9rification du disque \xc3\xa9" "chou\xc3\xa9" "e."); goto out;
    }
    {
        uint64_t fl;
        spin_lock_irqsave(&s_lock, &fl);
        s_state = INST_DONE;
        spin_unlock_irqrestore(&s_lock, fl);
    }
    klog(LOG_INFO, "inst", "installed on %s", (const char *)dst->name);
out:
    kfree(tmp); kfree(chunk); kfree(packed);
}

int inst_start(const char *disk, char *err, uint32_t errcap)
{
    struct inst_disk list[16];
    int n = inst_list_disks(list, 16), ok = -1;
    if (!find_source()) { copy_str(err, "Le support d'installation est introuvable.", errcap); return -1; }
    for (int i = 0; i < n; i++)
        if (!strcmp(list[i].name, disk)) ok = list[i].fits ? 1 : 0;
    if (ok < 0) { copy_str(err, "Ce disque n'est pas disponible.", errcap); return -1; }
    if (!ok) { copy_str(err, "Ce disque est trop petit.", errcap); return -1; }
    uint64_t fl;
    spin_lock_irqsave(&s_lock, &fl);
    if (s_state == INST_RUNNING || s_state == INST_DONE) {
        spin_unlock_irqrestore(&s_lock, fl);
        copy_str(err, "Une installation a d\xc3\xa9j\xc3\xa0 eu lieu.", errcap);
        return -1;
    }
    s_state = INST_RUNNING;
    s_done = 0;
    s_total = s_src.h.size;
    s_err[0] = 0;
    copy_str(s_target, disk, sizeof s_target);
    spin_unlock_irqrestore(&s_lock, fl);
    if (kthread_create_detached(inst_main, NULL, 65536u) < 0) {
        set_err("Le syst\xc3\xa8me n'a pas pu lancer l'installation.");
        copy_str(err, s_err, errcap);
        return -1;
    }
    return 0;
}

int inst_status(uint64_t *done, uint64_t *total, char *err, uint32_t errcap)
{
    uint64_t fl;
    spin_lock_irqsave(&s_lock, &fl);
    int st = s_state;
    if (done) *done = s_done;
    if (total) *total = s_total;
    if (err) copy_str(err, s_err, errcap);
    spin_unlock_irqrestore(&s_lock, fl);
    return st;
}
