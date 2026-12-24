/* ============================================================================
 * hda.c -- Intel High Definition Audio output. See drivers/hda.h.
 *
 * Written from the Intel High Definition Audio Specification 1.0a:
 *   - the controller: reset (GCTL.CRST), codecs seen in STATESTS, verbs
 *     through the CORB / RIRB rings (polled, no interrupt);
 *   - each codec's audio function group: its widgets, and for every
 *     analogue output pin (speaker, headphone, line out; not an unconnected
 *     one) a path through mixers and selectors to an analogue converter
 *     (DAC). Every widget on the paths is powered (D0), unmuted at 0 dB; the
 *     pins are enabled (and EAPD set, which powers the amplifier of many
 *     laptops); the DACs listen to stream 1;
 *   - the first output stream: 48 kHz 16-bit stereo, a ring of HDA_BDL
 *     buffers in a loop. hda_thread keeps HDA_LEAD bytes ahead of the
 *     position the controller reads (LPIB), filled by audio_mix().
 * Volume is the mixer's (software): the codec stays at 0 dB.
 * ============================================================================ */

#include "kernel/drivers/hda.h"
#include "kernel/audio.h"
#include "kernel/drivers/pci.h"
#include "kernel/klog.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "kernel/mm/memmap.h"
#include "kernel/sched/task.h"
#include "kernel/sched/event.h"
#include "kernel/timer.h"
#include "libc/string.h"

/* ---- controller registers ---- */
#define GCAP      0x00
#define GCTL      0x08
#define STATESTS  0x0E
#define INTCTL    0x20
#define CORBLBASE 0x40
#define CORBUBASE 0x44
#define CORBWP    0x48
#define CORBRP    0x4A
#define CORBCTL   0x4C
#define CORBSIZE  0x4E
#define RIRBLBASE 0x50
#define RIRBUBASE 0x54
#define RIRBWP    0x58
#define RINTCNT   0x5A
#define RIRBCTL   0x5C
#define RIRBSTS   0x5D
#define RIRBSIZE  0x5E
#define DPLBASE   0x70
#define DPUBASE   0x74
/* a stream descriptor */
#define SD_CTL    0x00
#define SD_STS    0x03
#define SD_LPIB   0x04
#define SD_CBL    0x08
#define SD_LVI    0x0C
#define SD_FMT    0x12
#define SD_BDPL   0x18
#define SD_BDPU   0x1C

#define FMT_48K_16_STEREO 0x0011u
#define STREAM_TAG        1u

#define HDA_BDL      16                  /* buffers in the ring */
#define HDA_BUF      4096u               /* bytes each: 1024 frames */
#define HDA_RING     (HDA_BDL * HDA_BUF) /* 64 KiB: 341 ms */
/* kept ahead of the controller: 170 ms. Some controllers (QEMU's) read the
 * ring in bursts well ahead of what is heard. */
#define HDA_LEAD     (32u * 1024u)
#define HDA_STEP     768u                /* frames mixed per piece */

/* ---- codec verbs ---- */
#define V_GET_PARAM   0xF00
#define V_GET_CONN    0xF02
#define V_SET_SEL     0x701
#define V_SET_POWER   0x705
#define V_SET_STREAM  0x706
#define V_SET_PINCTL  0x707
#define V_SET_EAPD    0x70C
#define V_GET_CONFIG  0xF1C
#define P_VENDOR      0x00
#define P_NODES       0x04
#define P_FGTYPE      0x05
#define P_WCAPS       0x09
#define P_PINCAPS     0x0C
#define P_INAMP       0x0D
#define P_CONNLEN     0x0E
#define P_OUTAMP      0x12

enum { W_DAC = 0, W_ADC = 1, W_MIXER = 2, W_SELECTOR = 3, W_PIN = 4 };

#define MAX_NODES 128

static volatile uint8_t *s_mmio;
static uint32_t *s_corb;
static uint64_t *s_rirb;
static uintptr_t s_corb_phys, s_rirb_phys;
static uint16_t s_corb_wp, s_rirb_rp;
static uint32_t s_sd;                     /* offset of the output stream descriptor */
static uint8_t *s_ring;
static uintptr_t s_ring_phys;
static char s_name[48];

static uint8_t  r8(uint32_t o)  { return *(volatile uint8_t *)(s_mmio + o); }
static uint16_t r16(uint32_t o) { return *(volatile uint16_t *)(s_mmio + o); }
static uint32_t r32(uint32_t o) { return *(volatile uint32_t *)(s_mmio + o); }
static void w8(uint32_t o, uint8_t v)   { *(volatile uint8_t *)(s_mmio + o) = v; }
static void w16(uint32_t o, uint16_t v) { *(volatile uint16_t *)(s_mmio + o) = v; }
static void w32(uint32_t o, uint32_t v) { *(volatile uint32_t *)(s_mmio + o) = v; }

static int wait_bits32(uint32_t o, uint32_t mask, uint32_t want, uint32_t ms)
{
    for (uint32_t i = 0; i < ms * 10; i++) {
        if ((r32(o) & mask) == want) return 0;
        sleep_ms(0);
        for (volatile int k = 0; k < 2000; k++) { }
    }
    return (r32(o) & mask) == want ? 0 : -1;
}

/* ---------------------------------------------------------------- verbs */

/* Send a verb, wait for its answer: 0 and *resp, or -1. */
static int verb(uint32_t cad, uint32_t nid, uint32_t v, uint32_t payload, uint32_t *resp)
{
    uint32_t cmd = v > 0xF ? (cad << 28) | (nid << 20) | (v << 8) | (payload & 0xFF)
                           : (cad << 28) | (nid << 20) | (v << 16) | (payload & 0xFFFF);
    s_corb_wp = (uint16_t)((s_corb_wp + 1) & 0xFF);
    s_corb[s_corb_wp] = cmd;
    __asm__ volatile("mfence" ::: "memory");
    w16(CORBWP, s_corb_wp);
    for (int i = 0; i < 20000; i++) {
        uint16_t wp = r16(RIRBWP) & 0xFF;
        if (wp != s_rirb_rp) {
            s_rirb_rp = (uint16_t)((s_rirb_rp + 1) & 0xFF);
            uint64_t e = s_rirb[s_rirb_rp];
            w8(RIRBSTS, 0x05);
            if (resp) *resp = (uint32_t)e;
            return 0;
        }
        for (volatile int k = 0; k < 200; k++) { }
    }
    klog(LOG_WARN, "hda", "no answer to verb %08x", cmd);
    return -1;
}

static uint32_t param(uint32_t cad, uint32_t nid, uint32_t p)
{
    uint32_t r = 0;
    return verb(cad, nid, V_GET_PARAM, p, &r) == 0 ? r : 0;
}

/* --------------------------------------------------------- the controller */

static int controller_reset(void)
{
    w32(GCTL, r32(GCTL) & ~1u);
    if (wait_bits32(GCTL, 1, 0, 100)) return -1;
    sleep_ms(1);
    w32(GCTL, r32(GCTL) | 1u);
    if (wait_bits32(GCTL, 1, 1, 100)) return -1;
    sleep_ms(2);                               /* codecs speak up within 521 us */
    return 0;
}

static int rings_start(void)
{
    s_corb_phys = pmm_alloc_contiguous(1);
    s_rirb_phys = pmm_alloc_contiguous(1);
    if (!s_corb_phys || !s_rirb_phys) return -1;
    s_corb = (uint32_t *)mm_phys_to_hhdm(s_corb_phys);
    s_rirb = (uint64_t *)mm_phys_to_hhdm(s_rirb_phys);
    memset(s_corb, 0, 4096);
    memset(s_rirb, 0, 4096);

    w8(CORBCTL, 0);
    w8(RIRBCTL, 0);
    sleep_ms(1);
    w32(CORBLBASE, (uint32_t)s_corb_phys);
    w32(CORBUBASE, (uint32_t)((uint64_t)s_corb_phys >> 32));
    w8(CORBSIZE, (uint8_t)((r8(CORBSIZE) & ~3u) | 2u));          /* 256 entries */
    w16(CORBRP, 0x8000);                                          /* reset the read pointer */
    for (int i = 0; i < 1000 && !(r16(CORBRP) & 0x8000); i++) for (volatile int k = 0; k < 200; k++) { }
    w16(CORBRP, 0);
    for (int i = 0; i < 1000 && (r16(CORBRP) & 0x8000); i++) for (volatile int k = 0; k < 200; k++) { }
    w16(CORBWP, 0);
    s_corb_wp = 0;

    w32(RIRBLBASE, (uint32_t)s_rirb_phys);
    w32(RIRBUBASE, (uint32_t)((uint64_t)s_rirb_phys >> 32));
    w8(RIRBSIZE, (uint8_t)((r8(RIRBSIZE) & ~3u) | 2u));
    w16(RIRBWP, 0x8000);                                          /* reset the write pointer */
    w16(RINTCNT, 0xFF);
    s_rirb_rp = 0;
    w8(CORBCTL, 2);                                               /* run */
    /* run, and the response flag: some controllers (QEMU's) stop taking
     * verbs after RINTCNT answers until the flag is set and cleared */
    w8(RIRBCTL, 3);
    sleep_ms(1);
    return 0;
}

/* ----------------------------------------------------------- the codecs */

struct node {
    uint32_t caps;               /* audio widget capabilities */
    uint8_t  type;
    uint8_t  nconn;
    uint8_t  conn[16];
    uint8_t  used;               /* on a path */
};

static struct node s_n[MAX_NODES];
static uint32_t s_cad, s_start, s_count;

static void read_conns(uint32_t cad, uint32_t nid, struct node *n)
{
    uint32_t len = param(cad, nid, P_CONNLEN);
    if (len & 0x80) { n->nconn = 0; return; }                     /* long form: not used by analogue paths */
    uint32_t cnt = len & 0x7F;
    n->nconn = 0;
    for (uint32_t i = 0; i < cnt && n->nconn < 16; i += 4) {
        uint32_t r = 0;
        if (verb(cad, nid, V_GET_CONN, i, &r)) break;
        for (uint32_t k = 0; k < 4 && i + k < cnt && n->nconn < 16; k++) {
            uint32_t e = (r >> (8 * k)) & 0xFF;
            if (e & 0x80) {                                       /* a range from the previous */
                uint32_t from = n->nconn ? n->conn[n->nconn - 1] : 0, to = e & 0x7F;
                for (uint32_t v = from + 1; v <= to && n->nconn < 16; v++) n->conn[n->nconn++] = (uint8_t)v;
            } else {
                n->conn[n->nconn++] = (uint8_t)e;
            }
        }
    }
}

static struct node *node(uint32_t nid)
{
    return nid >= s_start && nid < s_start + s_count && nid - s_start < MAX_NODES ? &s_n[nid - s_start] : NULL;
}

/* The DAC reached from nid, or 0; marks the path and selects its inputs. */
static uint32_t path_to_dac(uint32_t nid, int depth)
{
    struct node *n = node(nid);
    if (!n || depth > 5) return 0;
    if (n->type == W_DAC) return (n->caps & (1u << 9)) ? 0 : nid;          /* not a digital one */
    if (n->type != W_MIXER && n->type != W_SELECTOR && n->type != W_PIN) return 0;
    for (uint32_t i = 0; i < n->nconn; i++) {
        uint32_t d = path_to_dac(n->conn[i], depth + 1);
        if (!d) continue;
        n->used = 1;
        if (n->type != W_MIXER && n->nconn > 1) (void)verb(s_cad, nid, V_SET_SEL, i, NULL);
        if (n->type == W_MIXER && (n->caps & 2u)) {                       /* unmute that input */
            uint32_t ia = param(s_cad, nid, P_INAMP);
            (void)verb(s_cad, nid, 0x3, 0x7000u | (i << 8) | (ia & 0x7F), NULL);
        }
        return d;
    }
    return 0;
}

static void unmute_out(uint32_t nid, const struct node *n)
{
    if (!(n->caps & 4u)) return;                                          /* no output amplifier */
    uint32_t oa = param(s_cad, nid, P_OUTAMP);
    (void)verb(s_cad, nid, 0x3, 0xB000u | (oa & 0x7F), NULL);             /* both sides, 0 dB */
}

/* One codec: 1 if it has an analogue output now set up. */
static int codec_setup(uint32_t cad)
{
    uint32_t root = param(cad, 0, P_NODES), afg = 0;
    for (uint32_t i = 0; i < (root & 0xFF); i++) {
        uint32_t fg = ((root >> 16) & 0xFF) + i;
        if ((param(cad, fg, P_FGTYPE) & 0xFF) == 1) { afg = fg; break; }
    }
    if (!afg) return 0;
    s_cad = cad;
    (void)verb(cad, afg, V_SET_POWER, 0, NULL);
    sleep_ms(10);
    uint32_t sub = param(cad, afg, P_NODES);
    s_start = (sub >> 16) & 0xFF;
    s_count = sub & 0xFF;
    if (s_count > MAX_NODES) s_count = MAX_NODES;
    memset(s_n, 0, sizeof s_n);
    for (uint32_t i = 0; i < s_count; i++) {
        uint32_t nid = s_start + i;
        struct node *n = &s_n[i];
        n->caps = param(cad, nid, P_WCAPS);
        n->type = (uint8_t)((n->caps >> 20) & 0xF);
        if (n->caps & (1u << 8)) read_conns(cad, nid, n);
    }

    int outs = 0;
    for (uint32_t i = 0; i < s_count; i++) {
        uint32_t nid = s_start + i;
        struct node *n = &s_n[i];
        if (n->type != W_PIN) continue;
        uint32_t pc = param(cad, nid, P_PINCAPS);
        uint32_t cfg = 0;
        (void)verb(cad, nid, V_GET_CONFIG, 0, &cfg);
        uint32_t conn = cfg >> 30, dev = (cfg >> 20) & 0xF;
        if (!(pc & (1u << 4)) || conn == 1 || dev > 2) continue;          /* line out, speaker, headphone */
        uint32_t dac = path_to_dac(nid, 0);
        if (!dac) continue;
        n->used = 1;
        node(dac)->used = 1;
        (void)verb(cad, nid, V_SET_PINCTL, dev == 2 ? 0xC0 : 0x40, NULL); /* out (+ headphone drive) */
        if (pc & (1u << 16)) (void)verb(cad, nid, V_SET_EAPD, 2, NULL);
        klog(LOG_INFO, "hda", "codec %u: %s on pin %u, from converter %u", cad,
             dev == 0 ? "line out" : dev == 1 ? "speakers" : "headphones", nid, dac);
        outs++;
    }
    if (!outs) return 0;
    for (uint32_t i = 0; i < s_count; i++) {
        struct node *n = &s_n[i];
        uint32_t nid = s_start + i;
        if (!n->used) continue;
        (void)verb(cad, nid, V_SET_POWER, 0, NULL);
        unmute_out(nid, n);
        if (n->type == W_DAC) {
            (void)verb(cad, nid, 0x2, FMT_48K_16_STEREO, NULL);
            (void)verb(cad, nid, V_SET_STREAM, (STREAM_TAG << 4) | 0, NULL);
        }
    }
    uint32_t vid = param(cad, 0, P_VENDOR);
    const char *mk = (vid >> 16) == 0x10EC ? "Realtek" : (vid >> 16) == 0x14F1 ? "Conexant"
                   : (vid >> 16) == 0x111D || (vid >> 16) == 0x8384 ? "IDT" : (vid >> 16) == 0x1AF4 ? "QEMU"
                   : (vid >> 16) == 0x11D4 ? "Analog Devices" : (vid >> 16) == 0x1106 ? "VIA"
                   : (vid >> 16) == 0x1102 ? "Creative" : (vid >> 16) == 0x10DE ? "NVIDIA" : NULL;
    if (mk && (vid >> 16) == 0x10EC)
        snprintf(s_name, sizeof s_name, "Realtek ALC%x", vid & 0xFFFF);
    else if (mk)
        snprintf(s_name, sizeof s_name, "%s (%04x)", mk, vid & 0xFFFF);
    else
        snprintf(s_name, sizeof s_name, "Codec %04x:%04x", vid >> 16, vid & 0xFFFF);
    return 1;
}

/* ------------------------------------------------------------ the stream */

static int stream_start(void)
{
    uint32_t gcap = r16(GCAP);
    uint32_t iss = (gcap >> 8) & 0xF, oss = (gcap >> 12) & 0xF;
    if (!oss) return -1;
    s_sd = 0x80 + iss * 0x20;

    uintptr_t bdl_phys = pmm_alloc_contiguous(1);
    s_ring_phys = pmm_alloc_contiguous(HDA_RING / 4096);
    if (!bdl_phys || !s_ring_phys) return -1;
    uint32_t *bdl = (uint32_t *)mm_phys_to_hhdm(bdl_phys);
    s_ring = (uint8_t *)mm_phys_to_hhdm(s_ring_phys);
    memset(bdl, 0, 4096);
    memset(s_ring, 0, HDA_RING);
    for (int i = 0; i < HDA_BDL; i++) {
        uint64_t a = (uint64_t)s_ring_phys + (uint64_t)i * HDA_BUF;
        bdl[i * 4 + 0] = (uint32_t)a;
        bdl[i * 4 + 1] = (uint32_t)(a >> 32);
        bdl[i * 4 + 2] = HDA_BUF;
        bdl[i * 4 + 3] = 0;                                   /* no interrupt: polled */
    }

    w8(s_sd + SD_CTL, 0);
    sleep_ms(1);
    w8(s_sd + SD_CTL, 1);                                     /* stream reset */
    for (int i = 0; i < 1000 && !(r8(s_sd + SD_CTL) & 1); i++) for (volatile int k = 0; k < 200; k++) { }
    w8(s_sd + SD_CTL, 0);
    for (int i = 0; i < 1000 && (r8(s_sd + SD_CTL) & 1); i++) for (volatile int k = 0; k < 200; k++) { }
    w8(s_sd + SD_STS, 0x1C);
    w32(s_sd + SD_BDPL, (uint32_t)bdl_phys);
    w32(s_sd + SD_BDPU, (uint32_t)((uint64_t)bdl_phys >> 32));
    w32(s_sd + SD_CBL, HDA_RING);
    w16(s_sd + SD_LVI, HDA_BDL - 1);
    w16(s_sd + SD_FMT, FMT_48K_16_STEREO);
    w8(s_sd + SD_CTL + 2, (uint8_t)(STREAM_TAG << 4));        /* the stream number, bits 23:20 */
    w8(s_sd + SD_CTL, 2);                                     /* run */
    return 0;
}

static void hda_thread(void *arg)
{
    (void)arg;
    static int16_t mix[HDA_STEP * 2];
    static event_t tick;                                      /* never set: a wait that gives the CPU away */
    event_init(&tick, "hda-tick", EVENT_AUTO_RESET, 0);
    uint32_t w = HDA_LEAD;                                    /* the ring starts silent */
    for (;;) {
        uint32_t p = r32(s_sd + SD_LPIB) % HDA_RING;
        uint32_t ahead = (w + HDA_RING - p) % HDA_RING;
        if (ahead > HDA_RING - HDA_BUF) {                     /* the controller passed us: start again */
            w = (p + 256) % HDA_RING & ~3u;
            ahead = 256;
        }
        while (ahead < HDA_LEAD) {
            uint32_t frames = (HDA_LEAD - ahead) / 4;
            if (frames > HDA_STEP) frames = HDA_STEP;
            if (!frames) break;
            audio_mix(mix, frames);
            uint32_t bytes = frames * 4, first = HDA_RING - w;
            if (first > bytes) first = bytes;
            memcpy(s_ring + w, mix, first);
            if (bytes > first) memcpy(s_ring, (uint8_t *)mix + first, bytes - first);
            w = (w + bytes) % HDA_RING;
            ahead += bytes;
        }
        __asm__ volatile("sfence" ::: "memory");
        (void)event_wait_timeout(&tick, 8);
    }
}

/* ------------------------------------------------------------ discovery */

static int find(struct pci_device *out)
{
    for (int bus = 0; bus < 64; bus++)
        for (int dev = 0; dev < 32; dev++)
            for (int fn = 0; fn < 8; fn++) {
                uint16_t vid = pci_read16((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, PCI_VENDOR_ID);
                if (vid == 0xFFFF) { if (fn == 0) break; continue; }
                if (pci_read8((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, PCI_CLASS) == 0x04 &&
                    pci_read8((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, PCI_SUBCLASS) == 0x03) {
                    memset(out, 0, sizeof *out);
                    out->bus = (uint8_t)bus; out->dev = (uint8_t)dev; out->func = (uint8_t)fn;
                    out->vendor_id = vid;
                    out->device_id = pci_read16((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, PCI_DEVICE_ID);
                    for (int b = 0; b < 6; b++)
                        out->bar[b] = pci_read32((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, (uint8_t)(PCI_BAR0 + b * 4));
                    out->found = 1;
                    return 0;
                }
                if (fn == 0 && !(pci_read8((uint8_t)bus, (uint8_t)dev, 0, PCI_HEADER_TYPE) & 0x80)) break;
            }
    return -1;
}

int hda_init(void)
{
    struct pci_device d;
    if (find(&d) != 0) {
        klog(LOG_INFO, "hda", "no HD Audio controller");
        return -1;
    }
    uint64_t bar = d.bar[0] & ~0xFULL;
    if ((d.bar[0] & 0x6) == 0x4) bar |= (uint64_t)d.bar[1] << 32;        /* 64-bit BAR */
    if (!bar) return -1;
    uint16_t cmd = pci_read16(d.bus, d.dev, d.func, PCI_COMMAND);
    pci_write16(d.bus, d.dev, d.func, PCI_COMMAND, (uint16_t)(cmd | PCI_CMD_MEM_SPACE | PCI_CMD_BUS_MASTER |
                                                              PCI_CMD_INT_DISABLE));
    s_mmio = (volatile uint8_t *)vmm_map_mmio_uc(bar, 0x4000);
    if (!s_mmio) return -1;
    klog(LOG_INFO, "hda", "controller %04x:%04x at %02x:%02x.%u", d.vendor_id, d.device_id, d.bus, d.dev, d.func);

    w32(INTCTL, 0);
    if (controller_reset() != 0) { klog(LOG_WARN, "hda", "the controller did not come out of reset"); return -1; }
    uint16_t codecs = r16(STATESTS);
    w16(STATESTS, codecs);
    if (!codecs) { klog(LOG_WARN, "hda", "no codec answered"); return -1; }
    if (rings_start() != 0) return -1;

    int ok = 0;
    for (uint32_t cad = 0; cad < 15 && !ok; cad++)
        if (codecs & (1u << cad)) ok = codec_setup(cad);
    if (!ok) { klog(LOG_WARN, "hda", "no analogue output on the codecs (0x%x)", codecs); return -1; }
    if (stream_start() != 0) { klog(LOG_WARN, "hda", "the output stream did not start"); return -1; }
    if (kthread_create_detached(hda_thread, NULL, 32768u) < 0) return -1;
    klog(LOG_INFO, "hda", "playing: %s, 48 kHz 16-bit stereo", s_name);
    return 0;
}

const char *hda_name(void) { return s_name[0] ? s_name : NULL; }
