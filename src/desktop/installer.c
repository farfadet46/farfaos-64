/* ============================================================================
 * installer.c -- install FarfaOS 64 from the live ISO (desktop/installer.h)
 *
 * Everything comes from memory, whatever booted the ISO (a CD, a stick
 * written with it, Ventoy...): the loader has read, with the firmware's own
 * drivers, the live C: (initrd=, mounted from RAM by fs/partition.c) and two
 * module= payloads (scripts/make-iso.sh):
 *   - kernel.exe, the file;
 *   - install.skl: the build's system disk with its IXFS slots and its two
 *     copies of kernel.exe zeroed, in 1 MiB LZ4 chunks, then a trailer saying
 *     where they go (include/boot/live_image.h, tools/farfaos/make_skeleton.py).
 * The installer writes the skeleton, kernel.exe where the trailer says, then
 * the live C: (deleting the installer from it first, then a snapshot taken
 * with the volume flushed: fs/partition.h) into both slots. The disk is the
 * build's system disk, with the live session's C:.
 * ============================================================================ */

#include "desktop/installer.h"
#include "boot/live_image.h"
#include "kernel/boot_info.h"
#include "kernel/drivers/blkdev.h"
#include "kernel/fs/partition.h"
#include "kernel/fs/vfs.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/memmap.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/task.h"
#include "libs/lz4.h"
#include "libc/string.h"

#define INST_IO        (64u << 10)           /* bytes per device write */
#define INST_CHUNK     LIVE_IMAGE_CHUNK
#define INST_SELF      "C:\\FarfaOS\\Live\\installeur.fapp"
#define INST_SELF_DIR  "C:\\FarfaOS\\Live"

struct src {
    const uint8_t *kernel;  uint64_t kernel_len;
    const uint8_t *skel;    uint64_t skel_len;      /* chunks, then the trailer */
    struct live_image_header h;
    struct install_skel_trailer t;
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

static void progress(uint64_t done)
{
    uint64_t fl;
    spin_lock_irqsave(&s_lock, &fl);
    s_done = done;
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

static uint64_t fnv64(const uint8_t *p, uint64_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint64_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

/* A module= payload, as the direct map sees it. */
static const uint8_t *payload(uint32_t idx, uint64_t *len)
{
    const struct boot_payload_desc *d = boot_payload_find(&g_boot_info, (uint32_t)BOOT_PAYLOAD_MODULE, idx);
    if (!d || !d->length) return NULL;
    const uint8_t *p = mm_phys_to_hhdm(d->phys_start);
    if (!p || !mm_phys_to_hhdm(d->phys_start + d->length - 1u)) return NULL;
    *len = d->length;
    return p;
}

static int find_source(void)
{
    if (s_src_probed) return s_src_ok;
    s_src_probed = 1;
    if (!partition_live_root()) return 0;
    struct src s;
    memset(&s, 0, sizeof s);
    for (uint32_t i = 0; i < 8; i++) {
        uint64_t len;
        const uint8_t *p = payload(i, &len);
        if (!p) break;
        if (len >= 4 && p[0] == 0x7f && p[1] == 'E' && p[2] == 'L' && p[3] == 'F') { s.kernel = p; s.kernel_len = len; }
        else if (len > sizeof s.h + sizeof s.t) {
            uint32_t magic;
            memcpy(&magic, p, 4);
            if (magic == LIVE_IMAGE_MAGIC) { s.skel = p; s.skel_len = len; }
        }
    }
    if (!s.kernel || !s.skel) {
        klog(LOG_WARN, "inst", "the installer's payloads were not loaded (kernel %s, skeleton %s)",
             s.kernel ? "yes" : "no", s.skel ? "yes" : "no");
        return 0;
    }
    memcpy(&s.h, s.skel, sizeof s.h);
    memcpy(&s.t, s.skel + s.skel_len - sizeof s.t, sizeof s.t);
    const struct live_image_header *h = &s.h;
    const struct install_skel_trailer *t = &s.t;
    uint64_t live = live_size();
    int ok = h->version == LIVE_IMAGE_VERSION && h->chunk == INST_CHUNK && h->size >= (8u << 20) &&
             h->size <= LIVE_IMAGE_MAX && !(h->size & 511u) && h->nchunks == (h->size + h->chunk - 1) / h->chunk &&
             t->magic == INSTALL_SKEL_MAGIC && t->version == INSTALL_SKEL_VERSION && t->disk_size == h->size &&
             t->kernel_size == s.kernel_len && t->nfills >= 1 && t->nfills <= INSTALL_SKEL_FILLS;
    for (int k = 0; ok && k < 2; k++)
        ok = t->slot_off[k] % INST_CHUNK == 0 && t->slot_size[k] <= h->size &&
             t->slot_off[k] <= h->size - t->slot_size[k] && live && live <= t->slot_size[k];
    for (uint32_t k = 0; ok && k < t->nfills; k++)
        ok = t->fill_off[k] <= h->size && t->kernel_size <= h->size - t->fill_off[k];
    if (!ok) { klog(LOG_WARN, "inst", "the installer's skeleton does not fit this live system"); return 0; }
    if (fnv64(s.kernel, s.kernel_len) != t->kernel_fnv) {
        klog(LOG_WARN, "inst", "kernel.exe in memory differs from the build's");
        return 0;
    }
    s_src = s;
    s_src_ok = 1;
    klog(LOG_INFO, "inst", "ready: %u MiB disk, live C: %u MiB, kernel %u KiB, skeleton %u KiB",
         (uint64_t)(h->size >> 20), (uint64_t)(live >> 20), (uint64_t)(s.kernel_len >> 10),
         (uint64_t)(s.skel_len >> 10));
    return 1;
}

int inst_available(void) { return find_source(); }

uint64_t inst_needed(void) { return find_source() ? s_src.h.size : 0; }

/* A whole disk (not a partition "diskNpM", not the live C: "live0"). */
static int whole_disk(const struct blkdev *d)
{
    return d && d->active && d->read && !starts(d->name, "disk") && !starts(d->name, "live");
}

static const char *kind_of(const char *n)
{
    if (starts(n, "nvme")) return "SSD NVMe";
    if (starts(n, "sata")) return "Disque SATA";
    if (starts(n, "virtio")) return "Disque virtuel";
    if (starts(n, "usb")) return "Disque ou cl\xc3\xa9 USB";
    if (starts(n, "ata")) return "Disque IDE";
    return "Disque";
}

/* A Ventoy stick: one of its partitions is Ventoy's own FAT "VTOYEFI"
 * (MBR: by its FAT label; GPT: by its partition name). */
static int ventoy_disk(const struct blkdev *d, uint8_t *tmp)
{
    if (blkdev_read(d, 0, 1, tmp) != 0 || tmp[510] != 0x55 || tmp[511] != 0xAA) return 0;
    uint32_t start[4];
    int gpt = 0;
    for (int i = 0; i < 4; i++) {
        memcpy(&start[i], tmp + 446 + i * 16 + 8, 4);
        if (tmp[446 + i * 16 + 4] == 0xEE) gpt = 1;
    }
    if (!gpt) {
        for (int i = 0; i < 4; i++) {
            if (!start[i] || start[i] >= d->sector_count || blkdev_read(d, start[i], 1, tmp) != 0) continue;
            if (!memcmp(tmp + 0x2B, "VTOYEFI", 7) || !memcmp(tmp + 0x47, "VTOYEFI", 7)) return 1;
        }
        return 0;
    }
    if (blkdev_read(d, 1, 1, tmp) != 0 || memcmp(tmp, "EFI PART", 8)) return 0;
    uint64_t lba;
    uint32_t n, esz;
    memcpy(&lba, tmp + 72, 8);
    memcpy(&n, tmp + 80, 4);
    memcpy(&esz, tmp + 84, 4);
    if (esz < 128 || esz > 512 || n > 256) return 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t byte = i * (uint64_t)esz;
        if (byte % 512u == 0 && blkdev_read(d, lba + byte / 512u, 1, tmp) != 0) return 0;
        const uint8_t *e = tmp + byte % 512u;
        static const char name[] = "VTOYEFI";
        int match = 1;
        for (int k = 0; k < 8; k++)
            if (e[56 + k * 2] != (uint8_t)name[k] || e[57 + k * 2]) { match = 0; break; }
        if (match) return 1;
    }
    return 0;
}

/* The boot media, left out of the list: a CD, a disk the ISO was written to
 * (its ISO 9660 volume "FARFAOS64" at byte 32768), a Ventoy stick. */
static int boot_media(const struct blkdev *d, uint8_t *tmp)
{
    if (starts(d->name, "cdrom")) return 1;
    uint32_t ss = d->sector_size;
    if (ss != 512u) return 0;
    if (64u < d->sector_count && blkdev_read(d, 64, 4, tmp) == 0 &&
        !memcmp(tmp + 1, "CD001", 5) && !memcmp(tmp + 40, "FARFAOS64", 9))
        return 1;
    return ventoy_disk(d, tmp);
}

int inst_list_disks(struct inst_disk *out, int max)
{
    int n = 0;
    if (!find_source()) return 0;
    uint8_t *tmp = kmalloc(INST_IO);
    if (!tmp) return 0;
    for (int i = 0; i < blkdev_count() && n < max; i++) {
        const struct blkdev *d = blkdev_get_by_index(i);
        if (!whole_disk(d) || !d->write || d->sector_size != 512u || boot_media(d, tmp)) continue;
        copy_str(out[n].name, d->name, sizeof out[n].name);
        copy_str(out[n].kind, kind_of(d->name), sizeof out[n].kind);
        out[n].bytes = d->sector_count * 512u;
        out[n].fits = out[n].bytes >= s_src.h.size;
        n++;
    }
    kfree(tmp);
    return n;
}

static int write_bytes(const struct blkdev *dst, uint64_t off, const uint8_t *p, uint64_t n)
{
    for (uint64_t w = 0; w < n; w += INST_IO) {
        uint64_t k = n - w < INST_IO ? n - w : INST_IO;
        if (blkdev_write(dst, (off + w) / 512u, (uint32_t)(k / 512u), p + w) != 0) return -1;
    }
    return 0;
}

static int in_slot(uint64_t off)
{
    for (int k = 0; k < 2; k++)
        if (off >= s_src.t.slot_off[k] && off - s_src.t.slot_off[k] < s_src.t.slot_size[k]) return 1;
    return 0;
}

/* 1. The skeleton, chunk by chunk (the slots' chunks are skipped: the live
 *    C: goes there next). 2. kernel.exe. 3. The live C:, into each slot,
 *    zeros after it to the slot's end. */
static void inst_main(void *arg)
{
    (void)arg;
    const struct blkdev *dst = blkdev_get(s_target);
    uint8_t *chunk = kmalloc(INST_CHUNK);
    uint32_t ccap = (uint32_t)lz4_compress_bound(INST_CHUNK);
    uint8_t *tmp = kmalloc(INST_IO);
    const struct live_image_header *h = &s_src.h;
    const struct install_skel_trailer *t = &s_src.t;
    int frozen = 0;
    uint64_t done = 0;
    if (!dst || !chunk || !tmp) { set_err("M\xc3\xa9moire insuffisante."); goto out; }
    klog(LOG_INFO, "inst", "installing on %s", (const char *)dst->name);

    uint64_t at = sizeof *h, end = s_src.skel_len - sizeof *t;
    for (uint32_t c = 0; c < h->nchunks; c++) {
        uint64_t off = (uint64_t)c * h->chunk;
        uint32_t want = (uint32_t)(h->size - off < h->chunk ? h->size - off : h->chunk);
        uint32_t clen;
        if (at + 4 > end) goto damaged;
        memcpy(&clen, s_src.skel + at, 4);
        at += 4;
        if (clen > ccap || clen > end - at) goto damaged;
        if (in_slot(off)) { at += clen; continue; }
        if (clen == 0) memset(chunk, 0, want);
        else if (lz4_decompress(s_src.skel + at, clen, chunk, want) != (int)want) goto damaged;
        at += clen;
        if (write_bytes(dst, off, chunk, want)) goto write_failed;
        done += want;
        progress(done);
        yield();
    }
    for (uint32_t k = 0; k < t->nfills; k++) {
        uint64_t off = t->fill_off[k], n = t->kernel_size, first = off & 511u;
        /* kernel.exe need not start on a sector: merge with what is there */
        uint64_t lba0 = off / 512u, lbas = (first + n + 511u) / 512u;
        for (uint64_t l = 0; l < lbas; l += INST_IO / 512u) {
            uint64_t cnt = lbas - l < INST_IO / 512u ? lbas - l : INST_IO / 512u;
            if (blkdev_read(dst, lba0 + l, (uint32_t)cnt, tmp) != 0) goto write_failed;
            uint64_t dbeg = (lba0 + l) * 512u, dend = dbeg + cnt * 512u;
            uint64_t s0 = dbeg > off ? dbeg : off, s1 = dend < off + n ? dend : off + n;
            if (s1 > s0) memcpy(tmp + (s0 - dbeg), s_src.kernel + (s0 - off), s1 - s0);
            if (blkdev_write(dst, lba0 + l, (uint32_t)cnt, tmp) != 0) goto write_failed;
        }
        yield();
    }

    /* the installer is not part of what is installed */
    (void)vfs_unlink(INST_SELF);
    (void)vfs_unlink(INST_SELF_DIR);
    if (live_snapshot_freeze() != 0) {
        set_err("Le syst\xc3\xa8me en m\xc3\xa9moire n'a pas pu \xc3\xaatre fig\xc3\xa9.");
        goto out;
    }
    frozen = 1;
    uint64_t live = live_size();
    for (uint32_t c = 0; (uint64_t)c * INST_CHUNK < live; c++) {
        if (live_snapshot_read(c, chunk) != 0) {
            set_err("M\xc3\xa9moire insuffisante pour copier le syst\xc3\xa8me.");
            goto out;
        }
        for (int k = 0; k < 2; k++)
            if (write_bytes(dst, t->slot_off[k] + (uint64_t)c * INST_CHUNK, chunk, INST_CHUNK)) goto write_failed;
        done += 2u * INST_CHUNK;
        progress(done);
        yield();
    }
    live_snapshot_end();
    frozen = 0;
    memset(chunk, 0, INST_CHUNK);
    for (int k = 0; k < 2; k++)
        for (uint64_t off = live; off < t->slot_size[k]; off += INST_CHUNK) {
            uint64_t n = t->slot_size[k] - off < INST_CHUNK ? t->slot_size[k] - off : INST_CHUNK;
            if (write_bytes(dst, t->slot_off[k] + off, chunk, n)) goto write_failed;
            done += n;
            progress(done);
        }

    if (blkdev_sync(dst) != 0) { set_err("Le disque n'a pas confirm\xc3\xa9 l'\xc3\xa9" "criture."); goto out; }
    if (blkdev_read(dst, 1, 1, tmp) != 0 || memcmp(tmp, "EFI PART", 8)) {
        set_err("V\xc3\xa9rification du disque \xc3\xa9" "chou\xc3\xa9" "e."); goto out;
    }
    progress(h->size);
    {
        uint64_t fl;
        spin_lock_irqsave(&s_lock, &fl);
        s_state = INST_DONE;
        spin_unlock_irqrestore(&s_lock, fl);
    }
    klog(LOG_INFO, "inst", "installed on %s", (const char *)dst->name);
    goto out;
damaged:
    set_err("Les fichiers d'installation en m\xc3\xa9moire sont endommag\xc3\xa9s.");
    goto out;
write_failed:
    set_err("\xc3\x89" "criture sur le disque impossible.");
out:
    if (frozen) live_snapshot_end();
    kfree(chunk); kfree(tmp);
}

int inst_start(const char *disk, char *err, uint32_t errcap)
{
    struct inst_disk list[16];
    if (!find_source()) {
        copy_str(err, "Les fichiers d'installation n'ont pas \xc3\xa9t\xc3\xa9 "
                      "charg\xc3\xa9s au d\xc3\xa9marrage.", errcap);
        return -1;
    }
    int n = inst_list_disks(list, 16), ok = -1;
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
