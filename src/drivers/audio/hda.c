/*
 * hda.c - Intel High Definition Audio controllers (Intel HD Audio
 * specification 1.0a). The codec half - widgets and paths - is in
 * hda_codec.c; hda.h explains both halves; the audio layer that programs
 * talk to is audio.c.
 *
 * THE CONTROLLER IN ONE MINUTE
 * It is a PCI device (class 04, subclass 03) with one block of registers
 * (BAR 0). Three jobs:
 *
 *   1. The LINK. Bit CRST of GCTL holds the HDA link in reset. Taking it
 *      out of reset wakes the codecs, and each one that is there sets its
 *      bit in STATESTS: that is how we find them (addresses 0..14).
 *
 *   2. COMMANDS. Software talks to codecs through two rings in RAM:
 *        CORB  "command outbound ring buffer": 32-bit commands we write;
 *              we move its write pointer (CORBWP), the controller sends
 *              each command over the link and moves its read pointer.
 *        RIRB  "response inbound ring buffer": 64-bit answers the
 *              controller writes as the codecs reply; its write pointer
 *              (RIRBWP) says how far it got.
 *      Older and simpler: the IMMEDIATE command registers (IC/IR/ICS), one
 *      command at a time, no rings. We use the rings and fall back to
 *      immediate commands if the rings don't bring answers (as Linux does).
 *
 *   3. STREAMS. Each stream is a DMA engine with its own registers ("stream
 *      descriptor", 0x20 bytes from 0x80 on: the input streams first, then
 *      the output ones). It plays from a BUFFER DESCRIPTOR LIST (BDL): an
 *      array of {address, length} pieces that together form one cyclic
 *      buffer of CBL bytes. When it runs it goes round and round, and LPIB
 *      ("link position in buffer") says how far into the buffer it is.
 *      The stream's number (its "tag", 1..15) goes out on the link with the
 *      samples; a codec's DAC plays the stream whose tag we gave it.
 *
 * POLLING: the audio layer looks at LPIB every few milliseconds; the ring
 * holds ~0.7 s, so there is plenty of time. The one interrupt used is the
 * command ring's "a response came" (INTERRUPTS below), by MSI when it
 * proves itself; without it a verb's answer is polled as before.
 *
 * WHICH ANSWER IS WHOSE. A RIRB entry carries the answering codec's
 * address (bits 3:0 of its second word). Like Linux (hda_controller.c,
 * azx_update_rirb: a count of commands sent per address), we count the
 * verbs each codec has not answered yet: an answer is ours only when it
 * comes from the codec we asked and is its last outstanding one. An
 * answer that comes after its verb timed out (a slow codec) is then
 * swallowed as that codec's late answer - never taken for the answer to
 * the next verb - and one from a codec nobody asked is ignored.
 *
 * A BROKEN STREAM (hda.h, hda_stream_check): the stream's status register
 * reporting a FIFO or descriptor error, or LPIB not moving for 50 ms while
 * the stream runs, makes dev_position say AUDIO_POSITION_ERROR; the audio
 * layer then restarts the stream once (audio.c).
 *
 * ROBUSTNESS: every wait has a time limit; a codec that stops answering is
 * marked dead and never asked again; a controller that doesn't come out of
 * reset is left alone. Nothing here can stop the boot (and it runs in its
 * own thread anyway: see audio.c).
 *
 * REAL LAPTOPS: Intel chipsets (here: the Comet Lake "cAVS" controller of
 * a Lenovo Legion 5) put a Realtek ALC codec at address 0 and the
 * processor graphics' HDMI codec at address 2; an NVIDIA graphics card
 * brings a second controller with HDMI codecs only. We look at every
 * controller and every codec, and pick the codec with the best analog
 * output (built-in speakers first).
 */
#include <stdint.h>
#include <stdbool.h>
#include "drivers/audio/hda.h"
#include "drivers/driver_list.h"
#include "drivers/audio/audio_device.h"
#include "drivers/pci.h"
#include "drivers/pci_msi.h"
#include "sync/semaphore.h"
#include "drivers/timer.h"
#include "mm/dma.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "mm/kheap.h"
#include "sched/thread.h"
#include "arch/x86_64/cpu.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

/* Global registers. */
#define REG_GCAP        0x00    /* 16: streams, 64-bit addressing          */
#define REG_VMIN        0x02    /*  8: version, minor                      */
#define REG_VMAJ        0x03    /*  8: version, major (1)                  */
#define REG_GCTL        0x08    /* 32: global control                      */
#define REG_STATESTS    0x0E    /* 16: which codecs are there              */
#define REG_INTCTL      0x20    /* 32: interrupt enables                   */
#define INTCTL_GIE      (1u << 31)  /* global interrupt enable               */
#define INTCTL_CIE      (1u << 30)  /* controller (RIRB) interrupts          */
#define REG_SSYNC       0x38    /* 32: stream synchronisation (hold)       */
#define REG_CORBLBASE   0x40
#define REG_CORBUBASE   0x44
#define REG_CORBWP      0x48    /* 16 */
#define REG_CORBRP      0x4A    /* 16; bit 15: reset                       */
#define REG_CORBCTL     0x4C    /*  8 */
#define REG_CORBSIZE    0x4E    /*  8 */
#define REG_RIRBLBASE   0x50
#define REG_RIRBUBASE   0x54
#define REG_RIRBWP      0x58    /* 16; bit 15: reset                       */
#define REG_RINTCNT     0x5A    /* 16 */
#define REG_RIRBCTL     0x5C    /*  8 */
#define REG_RIRBSTS     0x5D    /*  8 */
#define REG_RIRBSIZE    0x5E    /*  8 */
#define REG_IC          0x60    /* 32: immediate command                   */
#define REG_IR          0x64    /* 32: immediate response                  */
#define REG_ICS         0x68    /* 16: immediate command status            */
#define REG_DPLBASE     0x70    /* DMA position buffer (unused: off)       */
#define REG_DPUBASE     0x74
#define REG_STREAMS     0x80    /* the first stream descriptor             */

#define GCAP_64BIT      (1u << 0)
#define GCTL_CRST       (1u << 0)   /* 1 = the link runs (out of reset)    */
#define CORBRP_RESET    (1u << 15)
#define RIRBWP_RESET    (1u << 15)
#define CORBCTL_RUN     (1u << 1)
#define RIRBCTL_DMA     (1u << 1)
#define RIRBCTL_STATUS  (1u << 0)   /* set RIRBSTS bit 0 after RINTCNT answers */
#define ICS_BUSY        (1u << 0)
#define ICS_VALID       (1u << 1)
#define RIRB_UNSOLICITED (1u << 4)  /* in the response's second word       */

/* Stream descriptor registers (offsets inside one descriptor). */
#define SD_CTL          0x00    /* 24 bits: byte 0 control, byte 2 tag     */
#define SD_STS          0x03    /*  8 */
#define SD_LPIB         0x04    /* 32: position in the buffer              */
#define SD_CBL          0x08    /* 32: cyclic buffer length                */
#define SD_LVI          0x0C    /* 16: last valid BDL entry                */
#define SD_FIFOS        0x10    /* 16: FIFO size                           */
#define SD_FMT          0x12    /* 16: format                              */
#define SD_BDPL         0x18
#define SD_BDPU         0x1C
#define SD_SIZE         0x20

#define SD_CTL_RESET    (1u << 0)
#define SD_CTL_RUN      (1u << 1)
#define SD_CTL2_OUTPUT  (1u << 3)   /* byte 2: direction, bidirectional only */
#define SD_STS_CLEAR    0x1C        /* buffer complete, FIFO error, descriptor error */

#define FORMAT_48K_16BIT_STEREO 0x0011
#define STREAM_TAG      1

#define VERB_TIMEOUT_MS 20          /* a codec answers in microseconds       */
#define RESET_TIMEOUT_MS 100

/* The ring the stream plays: 32 pages = 128 KiB = 0.68 s at 48 kHz
 * 16-bit stereo, in 8 BDL pieces. */
#define RING_PAGES      32
#define RING_BYTES      (RING_PAGES * PAGE_SIZE)
#define BDL_ENTRIES     8

struct bdl_entry {
    uint64_t address;
    uint32_t length;
    uint32_t flags;                 /* bit 0: interrupt on completion       */
};

struct hda_controller {
    const struct pci_device *pci;
    volatile uint8_t *regs;
    uint64_t regs_size;
    bool     addr64;                /* DMA above 4 GiB is fine               */
    bool     dead;                  /* stopped answering altogether          */
    unsigned input_streams, output_streams, bidi_streams;
    uint16_t codec_mask;            /* STATESTS after the reset              */

    /* Commands. */
    phys_addr_t rings_phys;         /* one page: CORB at 0, RIRB at 2048     */
    volatile uint32_t *corb;
    volatile uint32_t *rirb;        /* two words per answer                  */
    unsigned corb_entries, rirb_entries;
    uint8_t  corb_size_code, rirb_size_code;
    unsigned rirb_read;             /* the last answer we took               */
    uint32_t outstanding[16];       /* verbs sent, not yet answered, by codec */
    uint64_t stray;                 /* answers from codecs nobody asked       */
    bool     immediate;             /* the rings don't work: IC/IR/ICS       */

    /* "A response came" by interrupt (INTERRUPTS below). */
    struct pci_msi msi;
    bool     irq;
    struct semaphore answered;
    uint64_t verbs, waits;          /* ring verbs; times one slept for it    */

    /* The codec we play on, and the others (kept to free them). */
    struct hda_codec *codecs[15];
    struct hda_codec *codec;

    /* The output stream. */
    unsigned stream_index;          /* among all descriptors (for SSYNC)     */
    volatile uint8_t *sd;
    bool     sd_bidirectional;
    struct bdl_entry *bdl;
    phys_addr_t bdl_phys;
    uint8_t *ring;
    phys_addr_t ring_phys;
    struct hda_stream_watch watch;  /* is the stream healthy (A BROKEN STREAM) */

    struct audio_device device;
};

/* ------------------------------------------------------- registers -- */

static inline uint8_t rd8(struct hda_controller *c, uint32_t o)
{ return *(volatile uint8_t *)(c->regs + o); }
static inline uint16_t rd16(struct hda_controller *c, uint32_t o)
{ return *(volatile uint16_t *)(c->regs + o); }
static inline uint32_t rd32(struct hda_controller *c, uint32_t o)
{ return *(volatile uint32_t *)(c->regs + o); }
static inline void wr8(struct hda_controller *c, uint32_t o, uint8_t v)
{ *(volatile uint8_t *)(c->regs + o) = v; }
static inline void wr16(struct hda_controller *c, uint32_t o, uint16_t v)
{ *(volatile uint16_t *)(c->regs + o) = v; }
static inline void wr32(struct hda_controller *c, uint32_t o, uint32_t v)
{ *(volatile uint32_t *)(c->regs + o) = v; }

/* Wait until (register & mask) == value; `width` 8, 16 or 32 bits. */
static bool wait_reg(struct hda_controller *c, uint32_t offset, unsigned width, uint32_t mask,
                     uint32_t value, unsigned timeout_ms)
{
    uint64_t deadline = timer_deadline_ms(timeout_ms);
    for (unsigned spins = 0;; spins++) {
        uint32_t v = width == 8 ? rd8(c, offset) : width == 16 ? rd16(c, offset)
                                                               : rd32(c, offset);
        if ((v & mask) == value)
            return true;
        if (timer_ticks() >= deadline)
            return false;
        if (spins < 200)
            cpu_relax();
        else
            thread_sleep_ms(1);
    }
}

/* ------------------------------------------------------- commands -- */

static void rings_stop(struct hda_controller *c)
{
    wr8(c, REG_CORBCTL, 0);
    wr8(c, REG_RIRBCTL, 0);
    wait_reg(c, REG_CORBCTL, 8, CORBCTL_RUN, 0, 10);
    wait_reg(c, REG_RIRBCTL, 8, RIRBCTL_DMA, 0, 10);
}

/* (Re)start the CORB and RIRB, both empty. */
static void rings_start(struct hda_controller *c)
{
    rings_stop(c);
    wr32(c, REG_CORBLBASE, (uint32_t)c->rings_phys);
    wr32(c, REG_CORBUBASE, (uint32_t)(c->rings_phys >> 32));
    wr8(c, REG_CORBSIZE, c->corb_size_code);
    /* Reset the read pointer: set the bit, see it set, clear it, see it
     * clear. Some controllers never show the bit; like Linux, we carry on. */
    wr16(c, REG_CORBRP, CORBRP_RESET);
    wait_reg(c, REG_CORBRP, 16, CORBRP_RESET, CORBRP_RESET, 2);
    wr16(c, REG_CORBRP, 0);
    wait_reg(c, REG_CORBRP, 16, CORBRP_RESET, 0, 2);
    wr16(c, REG_CORBWP, 0);

    phys_addr_t rirb = c->rings_phys + 2048;
    wr32(c, REG_RIRBLBASE, (uint32_t)rirb);
    wr32(c, REG_RIRBUBASE, (uint32_t)(rirb >> 32));
    wr8(c, REG_RIRBSIZE, c->rirb_size_code);
    wr16(c, REG_RIRBWP, RIRBWP_RESET);
    wr16(c, REG_RINTCNT, 1);                /* 0 confuses some controllers */
    c->rirb_read = 0;
    memset(c->outstanding, 0, sizeof c->outstanding);   /* a fresh start */
    wr8(c, REG_RIRBSTS, 0x05);              /* clear "response" and "overrun" */
    wr8(c, REG_CORBCTL, CORBCTL_RUN);
    /* RIRBCTL_STATUS only makes the controller SET its status bit (no
     * interrupt reaches the processor: INTCTL stays 0). Without it, QEMU
     * never sets the bit we clear in ring_command, and stops after one
     * answer. */
    wr8(c, REG_RIRBCTL, RIRBCTL_DMA | RIRBCTL_STATUS);
    wait_reg(c, REG_CORBCTL, 8, CORBCTL_RUN, CORBCTL_RUN, 10);
}

/* Biggest ring size the controller offers: code 2 = 256, 1 = 16, 0 = 2. */
static void ring_size(uint8_t size_register, uint8_t *code, unsigned *entries)
{
    if (size_register & 0x40) {
        *code = 2;
        *entries = 256;
    } else if (size_register & 0x20) {
        *code = 1;
        *entries = 16;
    } else {
        *code = 0;
        *entries = 2;
    }
}

static bool ring_command(struct hda_controller *c, uint32_t command, uint32_t *response)
{
    /* "A response came" (RIRBSTS bit 0) must be acknowledged even without
     * interrupts: after RINTCNT answers, a controller may hold the next
     * commands back until it is (QEMU's does). */
    wr8(c, REG_RIRBSTS, 0x05);
    if (c->irq)
        while (semaphore_trydown(&c->answered)) {}      /* earlier answers' */
    c->verbs++;
    unsigned address = command >> 28;
    unsigned wp = (rd16(c, REG_CORBWP) & 0xFF) % c->corb_entries;
    wp = (wp + 1) % c->corb_entries;
    c->corb[wp] = command;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    c->outstanding[address]++;
    wr16(c, REG_CORBWP, (uint16_t)wp);

    uint64_t deadline = timer_deadline_ms(VERB_TIMEOUT_MS);
    for (unsigned spins = 0;; spins++) {
        unsigned hw = (rd16(c, REG_RIRBWP) & 0xFF) % c->rirb_entries;
        while (c->rirb_read != hw) {
            c->rirb_read = (c->rirb_read + 1) % c->rirb_entries;
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            uint32_t value = c->rirb[c->rirb_read * 2];
            uint32_t extra = c->rirb[c->rirb_read * 2 + 1];
            if (extra & RIRB_UNSOLICITED)
                continue;                   /* (we never ask for those) */
            /* WHICH ANSWER IS WHOSE (the top). */
            unsigned from = extra & 0xF;
            if (c->outstanding[from] == 0) {
                c->stray++;                 /* nobody asked that codec */
                continue;
            }
            if (--c->outstanding[from] != 0 || from != address)
                continue;                   /* a late answer, or another codec's */
            *response = value;
            return true;
        }
        if (timer_ticks() >= deadline)
            return false;
        if (spins < 2000) {
            cpu_relax();
        } else {
            /* By interrupt: sleep until it says the answer came (5 ms at
             * most, then look anyway: a lost interrupt only costs time). */
            c->waits++;
            if (c->irq)
                semaphore_down_timeout(&c->answered, 5);
            else
                thread_sleep_ms(1);
        }
    }
}

static bool immediate_command(struct hda_controller *c, uint32_t command, uint32_t *response)
{
    if (!wait_reg(c, REG_ICS, 16, ICS_BUSY, 0, VERB_TIMEOUT_MS))
        return false;
    wr16(c, REG_ICS, rd16(c, REG_ICS) | ICS_VALID);         /* clear "valid" */
    wr32(c, REG_IC, command);
    wr16(c, REG_ICS, rd16(c, REG_ICS) | ICS_BUSY);          /* send it */
    if (!wait_reg(c, REG_ICS, 16, ICS_VALID, ICS_VALID, VERB_TIMEOUT_MS))
        return false;
    *response = rd32(c, REG_IR);
    return true;
}

bool hda_command(struct hda_controller *c, struct hda_codec *codec, uint8_t nid,
                 uint32_t verb, uint32_t *response)
{
    if (c->dead || codec->dead)
        return false;
    uint32_t command = (uint32_t)codec->address << 28 | (uint32_t)nid << 20 | (verb & 0xFFFFF);
    if (!c->immediate) {
        if (ring_command(c, command, response))
            return true;
        /* No answer through the rings. Is it the rings, or the codec? Ask
         * again the simple way: if that works, the rings are broken on
         * this controller and we keep the simple way. */
        rings_stop(c);
        if (immediate_command(c, command, response)) {
            c->immediate = true;
            klog_warn("HDA: no answers through the command ring; using immediate commands");
            return true;
        }
        rings_start(c);
    } else if (immediate_command(c, command, response)) {
        return true;
    }
    codec->dead = true;
    klog_warn("HDA: codec %u at %02x:%02x.%u stopped answering; it is no longer used",
              codec->address, c->pci->bus, c->pci->slot, c->pci->function);
    return false;
}

/* --------------------------------------------------- the controller -- */

/* PCI power management: the firmware may have left the device asleep (D3). */
static void pci_wake(const struct pci_device *pci)
{
    if (!(pci_read16(pci, 0x06) & (1u << 4)))       /* no capability list */
        return;
    uint8_t at = pci_read32(pci, 0x34) & 0xFC;
    for (int guard = 0; at >= 0x40 && guard < 48; guard++) {
        uint32_t header = pci_read32(pci, at);
        if ((header & 0xFF) == 0x01) {              /* power management */
            uint16_t control = pci_read16(pci, (uint8_t)(at + 4));
            if ((control & 3) != 0) {
                pci_write16(pci, (uint8_t)(at + 4), control & ~3u);
                thread_sleep_ms(10);                /* D3 -> D0 takes up to 10 ms */
            }
            return;
        }
        at = (header >> 8) & 0xFC;
    }
}

/* Intel's chipset controllers: traffic class 0 (TCSEL), and "snoop" on so
 * the processor caches and the controller see the same memory - Linux does
 * the same for every Intel PCH (hda_intel.c, azx_init_pci). */
static void intel_quirks(const struct pci_device *pci)
{
    if (pci->vendor_id != 0x8086)
        return;
    uint32_t tcsel = pci_read32(pci, 0x44);
    if (tcsel & 7)
        pci_write32(pci, 0x44, tcsel & ~7u);
    uint16_t devc = pci_read16(pci, 0x78);
    if (devc & (1u << 11))
        pci_write16(pci, 0x78, devc & ~(1u << 11));
}

static void stream_stop(volatile uint8_t *sd)
{
    sd[SD_CTL] = sd[SD_CTL] & ~SD_CTL_RUN;
    uint64_t deadline = timer_deadline_ms(10);
    while ((sd[SD_CTL] & SD_CTL_RUN) && timer_ticks() < deadline)
        cpu_relax();
}

/* Reset the link and find the codecs. */
static bool controller_start(struct hda_controller *c)
{
    const struct pci_device *pci = c->pci;
    uint16_t gcap = rd16(c, REG_GCAP);
    c->output_streams = (gcap >> 12) & 0xF;
    c->input_streams = (gcap >> 8) & 0xF;
    c->bidi_streams = (gcap >> 3) & 0x1F;
    c->addr64 = gcap & GCAP_64BIT;
    unsigned streams = c->input_streams + c->output_streams + c->bidi_streams;
    if (gcap == 0xFFFF || REG_STREAMS + streams * SD_SIZE > c->regs_size) {
        klog_warn("HDA %02x:%02x.%u: registers make no sense (GCAP %04x)", pci->bus, pci->slot,
                  pci->function, gcap);
        return false;
    }
    if (c->output_streams + c->bidi_streams == 0) {
        klog_warn("HDA %02x:%02x.%u: no output stream", pci->bus, pci->slot, pci->function);
        return false;
    }

    /* Whatever the firmware left running: stop it. */
    wr32(c, REG_INTCTL, 0);
    rings_stop(c);
    for (unsigned i = 0; i < streams; i++)
        stream_stop(c->regs + REG_STREAMS + i * SD_SIZE);
    wr32(c, REG_DPLBASE, 0);
    wr32(c, REG_DPUBASE, 0);

    /* Reset the link: CRST 0, wait, CRST 1. */
    wr32(c, REG_GCTL, rd32(c, REG_GCTL) & ~GCTL_CRST);
    if (!wait_reg(c, REG_GCTL, 32, GCTL_CRST, 0, RESET_TIMEOUT_MS)) {
        klog_warn("HDA %02x:%02x.%u: does not enter reset", pci->bus, pci->slot, pci->function);
        return false;
    }
    thread_sleep_ms(1);
    wr32(c, REG_GCTL, rd32(c, REG_GCTL) | GCTL_CRST);
    if (!wait_reg(c, REG_GCTL, 32, GCTL_CRST, GCTL_CRST, RESET_TIMEOUT_MS)) {
        klog_warn("HDA %02x:%02x.%u: does not leave reset", pci->bus, pci->slot, pci->function);
        return false;
    }
    /* Codecs ask for an address within 521 us of the reset; give them a
     * little more (some take their time after a cold start). */
    thread_sleep_ms(2);
    uint64_t deadline = timer_deadline_ms(50);
    while ((rd16(c, REG_STATESTS) & 0x7FFF) == 0 && timer_ticks() < deadline)
        thread_sleep_ms(1);
    c->codec_mask = rd16(c, REG_STATESTS) & 0x7FFF;
    wr16(c, REG_STATESTS, c->codec_mask);              /* (write 1 to clear) */

    /* The command rings: one page, CORB first, RIRB at 2048. */
    /* (rings_phys, bdl_phys, ring_phys: the CONTROLLER's addresses, mm/dma.h.) */
    c->corb = dma_alloc_coherent(c->pci, PAGE_SIZE, c->addr64 ? 0 : DMA_32BIT, &c->rings_phys);
    if (c->corb == NULL)
        return false;
    c->rirb = (volatile uint32_t *)((volatile uint8_t *)c->corb + 2048);
    ring_size(rd8(c, REG_CORBSIZE), &c->corb_size_code, &c->corb_entries);
    ring_size(rd8(c, REG_RIRBSIZE), &c->rirb_size_code, &c->rirb_entries);
    rings_start(c);
    return true;
}

static void controller_free(struct hda_controller *c)
{
    /* The interrupt first: its handler points into c. */
    c->irq = false;
    pci_msi_disable(&c->msi);
    if (c->regs != NULL) {
        wr32(c, REG_INTCTL, 0);
        rings_stop(c);
        if (c->sd != NULL)
            stream_stop(c->sd);
        wr32(c, REG_GCTL, rd32(c, REG_GCTL) & ~GCTL_CRST);     /* link off */
        wait_reg(c, REG_GCTL, 32, GCTL_CRST, 0, RESET_TIMEOUT_MS);
        vmm_unmap_physical((void *)c->regs, c->regs_size);
    }
    /* Whatever the stop and the reset achieved, the controller may not
     * master the bus any more: then it can't write to the rings or read
     * the BDL we are about to free, even if it ignored everything above.
     * (A write already on its way lands within microseconds.) */
    pci_stop_dma(c->pci);
    thread_sleep_ms(1);
    for (unsigned i = 0; i < 15; i++)
        kfree(c->codecs[i]);
    dma_free_coherent((void *)c->corb, PAGE_SIZE);
    dma_free_coherent(c->bdl, PAGE_SIZE);
    dma_free_coherent(c->ring, RING_BYTES);
    kfree(c);
}

/* How good a codec's outputs are: its best path's kind, then how many. */
static int codec_rank(const struct hda_codec *codec)
{
    if (codec == NULL || codec->path_count == 0)
        return 0;
    int kind = codec->paths[0].device == HDA_DEVICE_SPEAKER ? 3
             : codec->paths[0].device == HDA_DEVICE_HP_OUT ? 2 : 1;
    return kind * 10 + (int)codec->path_count;
}

static void describe_paths(const struct hda_codec *codec, char *out, size_t size)
{
    out[0] = '\0';
    for (size_t i = 0; i < codec->path_count; i++) {
        const struct hda_path *p = &codec->paths[i];
        size_t len = strlen(out);
        char hops[40] = "";
        for (unsigned k = 0; k < p->length; k++) {
            size_t h = strlen(hops);
            ksnprintf(hops + h, sizeof hops - h, k == 0 ? "%02x" : ">%02x", p->nodes[k]);
        }
        ksnprintf(out + len, size - len, "%s%s (%s)", i > 0 ? ", " : "",
                  hda_device_name(p->device), hops);
    }
}

/* Map the controller, reset it, read every codec. NULL: not usable. */
static struct hda_controller *controller_probe(const struct pci_device *pci)
{
    const struct pci_bar *bar = &pci->bars[0];
    if (bar->is_io || bar->address == 0 || bar->size < 0x100)
        return NULL;
    struct hda_controller *c = kzalloc(sizeof *c);
    if (c == NULL)
        return NULL;
    c->pci = pci;
    pci_wake(pci);
    intel_quirks(pci);
    pci_enable(pci, true);
    c->regs_size = bar->size;
    c->regs = vmm_map_physical(bar->address, bar->size, VMM_WRITE | VMM_UNCACHED);
    if (c->regs == NULL) {
        kfree(c);
        return NULL;
    }
    /* Intel's audio DSPs (class 04/01) have the HD Audio registers too -
     * if they say version 1.0 they are an HDA controller for us. */
    if (pci->subclass != 0x03 && (rd8(c, REG_VMAJ) != 1 || rd8(c, REG_VMIN) != 0)) {
        controller_free(c);
        return NULL;
    }
    if (!controller_start(c)) {
        controller_free(c);
        return NULL;
    }
    if (c->codec_mask == 0)
        klog_info("HDA %02x:%02x.%u: no codec answered", pci->bus, pci->slot, pci->function);

    for (unsigned address = 0; address < 15; address++) {
        if (!(c->codec_mask & (1u << address)))
            continue;
        struct hda_codec *codec = kzalloc(sizeof *codec);
        if (codec == NULL)
            break;
        codec->address = (uint8_t)address;
        c->codecs[address] = codec;
        if (!hda_codec_probe(c, codec)) {
            klog_detail("HDA %02x:%02x.%u codec %u: %s", pci->bus, pci->slot, pci->function,
                        address, codec->dead ? "does not answer" : "no audio function");
            continue;
        }
        hda_find_paths(codec);
        char paths[128];
        describe_paths(codec, paths, sizeof paths);
        klog_detail("HDA %02x:%02x.%u codec %u: %s, %s", pci->bus, pci->slot, pci->function,
                    address, codec->name,
                    codec->path_count > 0 ? paths : "no analog output (HDMI/S-PDIF only?)");
        if (codec_rank(codec) > codec_rank(c->codec))
            c->codec = codec;
    }
    return c;
}

/* ------------------------------------------------------ interrupts -- */

/*
 * INTERRUPTS. Only one: RIRB's "a response came" (RIRBCTL_STATUS makes the
 * controller set RIRBSTS bit 0; with INTCTL GIE|CIE that also raises the
 * controller's interrupt, here as a message). ring_command() clears the
 * bit before each verb, so every answer is a new message. Streams stay
 * polled (audio.c). The proof: a harmless "who are you" verb.
 */
static struct hda_controller *playing;     /* the one in use, for the tests */

static void hda_interrupt(void *context)
{
    struct hda_controller *c = context;
    semaphore_up(&c->answered);
}

static bool prove_interrupt(void *context)
{
    struct hda_controller *c = context;
    uint32_t vendor;
    return ring_command(c, (uint32_t)c->codec->address << 28 | 0xF0000u, &vendor);
}

static void interrupts_setup(struct hda_controller *c)
{
    if (c->immediate)
        return;                         /* no ring: nothing to wait for */
    char name[24];
    ksnprintf(name, sizeof name, "HDA %02x:%02x.%u", c->pci->bus, c->pci->slot,
              c->pci->function);
    semaphore_init(&c->answered, 0, "hda");
    struct pci_msi_request r = {
        .name = name, .vectors = 1, .min_vectors = 1,
        .allow_msix = true, .allow_msi = true,
        .handlers = { hda_interrupt }, .contexts = { c },
        .cpu = -1,
        .prove = prove_interrupt, .prove_context = c, .prove_vector = 0,
    };
    wr32(c, REG_INTCTL, INTCTL_GIE | INTCTL_CIE);
    const char *why;
    int err = pci_msi_enable(&c->msi, c->pci, &r, &why);
    if (err < 0) {
        wr32(c, REG_INTCTL, 0);
        if (err == -ENODEV)
            klog_detail("%s: polled (%s)", name, why);
        else
            klog_warn("%s: no interrupts (%s); answers polled as before", name, why);
        return;
    }
    c->irq = true;
}

void hda_test_interrupt_info(struct hda_interrupt_info *out)
{
    memset(out, 0, sizeof *out);
    struct hda_controller *c = playing;
    if (c == NULL)
        return;
    out->present = true;
    out->irq = c->irq;
    out->mode = c->msi.mode;
    out->interrupts = c->irq ? pci_msi_count(&c->msi, 0) : 0;
    out->verbs = c->verbs;
    out->waits = c->waits;
}

/* ------------------------------------------------- the audio device -- */

static struct hda_controller *controller_of(struct audio_device *d)
{
    return d->driver;
}

static bool stream_reset(struct hda_controller *c)
{
    volatile uint8_t *sd = c->sd;
    stream_stop(sd);
    sd[SD_CTL] = SD_CTL_RESET;
    uint64_t deadline = timer_deadline_ms(50);
    while (!(sd[SD_CTL] & SD_CTL_RESET) && timer_ticks() < deadline)
        cpu_relax();
    sd[SD_CTL] = 0;
    deadline = timer_deadline_ms(50);
    while ((sd[SD_CTL] & SD_CTL_RESET) && timer_ticks() < deadline)
        cpu_relax();
    return !(sd[SD_CTL] & SD_CTL_RESET);
}

static bool dev_start(struct audio_device *d)
{
    struct hda_controller *c = controller_of(d);
    volatile uint8_t *sd = c->sd;
    if (!stream_reset(c))
        return false;
    sd[SD_STS] = SD_STS_CLEAR;
    *(volatile uint32_t *)(sd + SD_CBL) = RING_BYTES;
    *(volatile uint16_t *)(sd + SD_LVI) = BDL_ENTRIES - 1;
    *(volatile uint16_t *)(sd + SD_FMT) = FORMAT_48K_16BIT_STEREO;
    *(volatile uint32_t *)(sd + SD_BDPL) = (uint32_t)c->bdl_phys;
    *(volatile uint32_t *)(sd + SD_BDPU) = (uint32_t)(c->bdl_phys >> 32);
    sd[SD_CTL + 2] = (uint8_t)(STREAM_TAG << 4 | (c->sd_bidirectional ? SD_CTL2_OUTPUT : 0));
    wr32(c, REG_SSYNC, rd32(c, REG_SSYNC) & ~(1u << c->stream_index));
    /* The FIFO: how far ahead of LPIB the stream may already have read. */
    uint32_t fifo = *(volatile uint16_t *)(sd + SD_FIFOS);
    if (fifo > 4096)
        fifo = 4096;
    d->margin = ((fifo + 256) + 127) & ~(size_t)127;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    sd[SD_CTL] = SD_CTL_RUN;
    hda_stream_watch_start(&c->watch, timer_uptime_ns());
    return true;
}

static void dev_stop(struct audio_device *d)
{
    struct hda_controller *c = controller_of(d);
    stream_stop(c->sd);
}

static int64_t dev_position(struct audio_device *d)
{
    struct hda_controller *c = controller_of(d);
    uint32_t lpib = *(volatile uint32_t *)(c->sd + SD_LPIB);
    uint8_t status = c->sd[SD_STS];
    if (lpib == 0xFFFFFFFFu && rd32(c, REG_GCTL) == 0xFFFFFFFFu)
        return AUDIO_POSITION_GONE;
    switch (hda_stream_check(&c->watch, status, lpib, timer_uptime_ns())) {
    case HDA_STREAM_OK:
        break;
    case HDA_STREAM_FIFO_ERROR:
        c->sd[SD_STS] = HDA_SD_STS_FIFOE;           /* (write 1 to clear) */
        d->fault = "the output stream reported a FIFO error";
        return AUDIO_POSITION_ERROR;
    case HDA_STREAM_DESCRIPTOR_ERROR:
        c->sd[SD_STS] = HDA_SD_STS_DESE;
        d->fault = "the output stream could not read its buffer list";
        return AUDIO_POSITION_ERROR;
    case HDA_STREAM_STALLED:
        d->fault = "the output stream stopped moving";
        return AUDIO_POSITION_ERROR;
    }
    return lpib < RING_BYTES ? (int64_t)lpib : (int64_t)(lpib % RING_BYTES);
}

/* ------------------------------------------- A BROKEN STREAM (hda.h) -- */

void hda_stream_watch_start(struct hda_stream_watch *w, uint64_t now_ns)
{
    w->last_lpib = 0xFFFFFFFFu;                     /* the first look is a change */
    w->changed_ns = now_ns;
    w->looked_ns = now_ns;
}

enum hda_stream_health hda_stream_check(struct hda_stream_watch *w, uint8_t status,
                                        uint32_t lpib, uint64_t now_ns)
{
    uint64_t since_look = now_ns >= w->looked_ns ? now_ns - w->looked_ns : 0;
    w->looked_ns = now_ns;
    if (status & HDA_SD_STS_DESE)
        return HDA_STREAM_DESCRIPTOR_ERROR;
    if (status & HDA_SD_STS_FIFOE)
        return HDA_STREAM_FIFO_ERROR;
    if (lpib != w->last_lpib || since_look >= HDA_STALL_UNSURE_MS * 1000000ull ||
        now_ns < w->changed_ns) {
        /* It moved - or we didn't look for so long that standing still
         * can't be told from a whole lap: the clock starts again. */
        w->last_lpib = lpib;
        w->changed_ns = now_ns;
        return HDA_STREAM_OK;
    }
    return now_ns - w->changed_ns >= HDA_STALL_MS * 1000000ull ? HDA_STREAM_STALLED
                                                               : HDA_STREAM_OK;
}

static void dev_set_volume(struct audio_device *d, unsigned volume, bool muted)
{
    struct hda_controller *c = controller_of(d);
    if (d->hw_volume)
        hda_codec_set_volume(c, c->codec, volume, muted);
}

static bool dev_check_jacks(struct audio_device *d)
{
    struct hda_controller *c = controller_of(d);
    return hda_codec_check_jacks(c, c->codec);
}

static void dev_output_name(struct audio_device *d, bool headphones, char *out, size_t size)
{
    struct hda_controller *c = controller_of(d);
    struct hda_codec *codec = c->codec;
    out[0] = '\0';
    for (size_t i = 0; i < codec->path_count; i++) {
        unsigned device = codec->paths[i].device;
        if (headphones && device == HDA_DEVICE_SPEAKER)
            continue;                               /* switched off */
        const char *name = hda_device_name(device);
        if (strstr(out, name) != NULL)
            continue;
        size_t len = strlen(out);
        ksnprintf(out + len, size - len, "%s%s", len > 0 ? " + " : "", name);
    }
}

static bool dev_read_volume_amp(struct audio_device *d, unsigned *gain, bool *muted)
{
    struct hda_controller *c = controller_of(d);
    if (!d->hw_volume || c->codec->path_count == 0)
        return false;
    return hda_codec_read_amp(c, c->codec, &c->codec->paths[0].volume, gain, muted);
}

/* Memory for the stream, the codec's paths, and the audio_device. */
static bool output_setup(struct hda_controller *c)
{
    /* The first output stream (or a bidirectional one turned to output). */
    if (c->output_streams > 0) {
        c->stream_index = c->input_streams;
    } else {
        c->stream_index = c->input_streams + c->output_streams;
        c->sd_bidirectional = true;
    }
    c->sd = c->regs + REG_STREAMS + c->stream_index * SD_SIZE;

    unsigned dma_flags = c->addr64 ? 0 : DMA_32BIT;
    c->bdl = dma_alloc_coherent(c->pci, PAGE_SIZE, dma_flags, &c->bdl_phys);
    c->ring = dma_alloc_coherent(c->pci, RING_BYTES, dma_flags, &c->ring_phys);
    if (c->bdl == NULL || c->ring == NULL) {
        if (!c->addr64)
            klog_warn("HDA: no memory below 4 GiB for this 32-bit controller");
        return false;
    }
    memset(c->ring, 0, RING_BYTES);
    for (unsigned i = 0; i < BDL_ENTRIES; i++) {
        c->bdl[i].address = c->ring_phys + i * (RING_BYTES / BDL_ENTRIES);
        c->bdl[i].length = RING_BYTES / BDL_ENTRIES;
        c->bdl[i].flags = 0;
    }

    struct hda_codec *codec = c->codec;
    hda_codec_setup(c, codec, STREAM_TAG);

    struct audio_device *d = &c->device;
    strlcpy(d->name, codec->name, sizeof d->name);
    d->ring = c->ring;
    d->ring_bytes = RING_BYTES;
    d->margin = 512;
    d->driver = c;
    d->hw_volume = true;
    d->hw_mute = true;
    for (size_t i = 0; i < codec->path_count; i++) {
        const struct hda_amp *a = &codec->paths[i].volume;
        if (a->nid == 0)
            d->hw_volume = false;
        else if (!(a->caps & HDA_AMP_MUTE))
            d->hw_mute = false;
    }
    if (!d->hw_volume)
        d->hw_mute = false;
    d->volume_steps = d->hw_volume ? HDA_AMP_STEPS(codec->paths[0].volume.caps) : 0;
    d->start = dev_start;
    d->stop = dev_stop;
    d->position = dev_position;
    d->set_volume = dev_set_volume;
    d->check_jacks = dev_check_jacks;
    d->output_name = dev_output_name;
    d->read_volume_amp = dev_read_volume_amp;
    return true;
}

/* Is this PCI device an HD Audio controller? 04/03 always; Intel's audio
 * DSPs (04/01) also carry one (checked when mapped). */
static bool is_candidate(const struct pci_device *d)
{
    if (d->class_code != 0x04)
        return false;
    return d->subclass == 0x03 || (d->subclass == 0x01 && d->vendor_id == 0x8086);
}

struct audio_device *hda_probe(void)
{
    struct hda_controller *best = NULL;
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *pci = pci_device_at(i);
        /* Held off: the NVIDIA GPU's HDMI audio with dgpu=off (G6). */
        if (pci == NULL || !is_candidate(pci) || pci_held_off(pci))
            continue;
        struct hda_controller *c = controller_probe(pci);
        if (c == NULL) {
            char where[16];
            driver_pci_name(pci, where);
            driver_fail(DRIVER_HDA, where, "could not be started (the kernel log says why)");
            continue;
        }
        if (best == NULL || codec_rank(c->codec) > codec_rank(best->codec)) {
            if (best != NULL)
                controller_free(best);
            best = c;
        } else {
            controller_free(c);
        }
    }
    if (best == NULL)
        return NULL;                            /* (audio.c says "no sound device") */
    char where[16];
    driver_pci_name(best->pci, where);
    if (best->codec == NULL) {
        klog_info("Sound: HD Audio found, but no codec with a usable output");
        driver_fail(DRIVER_HDA, where, "no codec with a usable output");
        controller_free(best);
        return NULL;
    }
    if (!output_setup(best)) {
        klog_warn("Sound: could not set up the output stream");
        driver_fail(DRIVER_HDA, where, "could not set up the output stream");
        controller_free(best);
        return NULL;
    }
    interrupts_setup(best);
    driver_attach(DRIVER_HDA, where);
    playing = best;
    char outputs[64];
    dev_output_name(&best->device, false, outputs, sizeof outputs);
    char irqs[96] = "";
    if (best->irq) {
        strlcpy(irqs, ", answers by ", sizeof irqs);
        pci_msi_describe(&best->msi, irqs + strlen(irqs), sizeof irqs - strlen(irqs));
    }
    klog_ok("Sound: %s (HD Audio at %02x:%02x.%x): %s, %s volume%s%s", best->device.name,
            best->pci->bus, best->pci->slot, best->pci->function, outputs,
            best->device.hw_volume ? "hardware" : "software",
            best->immediate ? ", immediate commands" : "", irqs);
    return &best->device;
}

/* ------------------------------------------------------------ tests -- */

/* A controller on RAM (hda.h): 0x100 bytes of "registers", and the rings
 * in ordinary memory - ring_command only ever reads and writes them
 * through the CPU. */
#define TEST_REGS_SIZE 0x100

struct hda_controller *hda_test_controller_new(void)
{
    struct hda_controller *c = kzalloc(sizeof *c);
    if (c == NULL)
        return NULL;
    c->regs = kzalloc(TEST_REGS_SIZE);
    c->corb = kzalloc(PAGE_SIZE);
    if (c->regs == NULL || c->corb == NULL) {
        hda_test_controller_free(c);
        return NULL;
    }
    c->regs_size = TEST_REGS_SIZE;
    c->rirb = (volatile uint32_t *)((volatile uint8_t *)c->corb + 2048);
    c->corb_entries = c->rirb_entries = 256;
    return c;
}

void hda_test_controller_free(struct hda_controller *c)
{
    if (c == NULL)
        return;
    kfree((void *)c->regs);
    kfree((void *)c->corb);
    kfree(c);
}

bool hda_test_ring_command(struct hda_controller *c, uint32_t command, uint32_t *response)
{
    return ring_command(c, command, response);
}

void hda_test_rirb_push(struct hda_controller *c, uint32_t value, uint32_t extra)
{
    unsigned wp = ((rd16(c, REG_RIRBWP) & 0xFF) + 1) % c->rirb_entries;
    c->rirb[wp * 2] = value;
    c->rirb[wp * 2 + 1] = extra;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    wr16(c, REG_RIRBWP, (uint16_t)wp);
}

uint64_t hda_test_stray_answers(const struct hda_controller *c)
{
    return c->stray;
}
