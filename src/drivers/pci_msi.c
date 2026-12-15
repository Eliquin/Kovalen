/*
 * pci_msi.c - MSI and MSI-X: finding the capabilities, programming the
 * messages, masking, and proving that an interrupt really arrives (see
 * pci_msi.h for the ideas).
 *
 * THE REGISTERS (PCI Local Bus 3.0, section 6.8; PCI Express base 4.0)
 *   MSI capability (id 0x05)
 *     +2  message control: bit 0 enable, bits 1-3 vectors it can do
 *         (log2), bits 4-6 vectors enabled (log2), bit 7 64-bit address,
 *         bit 8 per-vector masking
 *     +4  address, low half;  then +8 address high (64-bit only)
 *     +8 or +C   data (16 bits)
 *     +C or +10  mask bits (if per-vector masking)
 *   MSI-X capability (id 0x11)
 *     +2  message control: bits 0-10 table size - 1, bit 14 function mask,
 *         bit 15 enable
 *     +4  table: BAR number (bits 0-2) and offset in that BAR
 *     +8  pending bit array: likewise (not needed: a masked vector's
 *         interrupt is simply sent when it is unmasked)
 *   MSI-X table entry (16 bytes, in the BAR, mapped uncached):
 *     address low, address high, data, vector control (bit 0: masked)
 *
 * THE MESSAGE (Intel SDM vol. 3, 10.11 "Message Signalled Interrupts")
 *   address 0xFEE00000 | apic id << 12   (physical destination, no
 *           redirection hint: exactly this CPU)
 *   data    vector                       (fixed delivery, edge)
 * or the IOMMU's remappable form (drivers/iommu/iommu.c), which names an
 * entry of its interrupt remapping table instead.
 *
 * ORDER OF SETUP
 * MSI-X: the function mask goes on together with "enable", the entries
 * are written (each masked while it is written), unmasked, and only then
 * the function mask comes off - the device never sees a half-written
 * entry. MSI: address and data first, the enable bit last. INTx stays off
 * all the time (pci_enable switched it off; a device with MSI on doesn't
 * use it anyway).
 *
 * LOCKING
 * `setup_lock` serialises every enable and disable: proving takes up to a
 * tenth of a second, and the decision about interrupt remapping (made by
 * the first proof) must not race with a second device. Setups happen
 * when drivers start, so nobody waits long.
 */
#include "drivers/pci_msi.h"
#include "drivers/iommu/iommu.h"
#include "drivers/iommu/iommu_ir.h"
#include "drivers/timer.h"
#include "boot/boot_info.h"
#include "mm/vmm.h"
#include "sched/thread.h"
#include "sync/mutex.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/string.h"
#include "lib/panic.h"

#define CAP_ID_MSI          0x05
#define CAP_ID_MSIX         0x11

#define MSI_CTRL_ENABLE     (1u << 0)
#define MSI_CTRL_64BIT      (1u << 7)
#define MSI_CTRL_MASKABLE   (1u << 8)
#define MSIX_CTRL_FMASK     (1u << 14)
#define MSIX_CTRL_ENABLE    (1u << 15)
#define MSIX_ENTRY_MASKED   1u

#define PROVE_DEFAULT_MS    100

static struct mutex setup_lock = MUTEX_INIT(setup_lock, "pci msi");
static const struct pci_device *lose_next_proof;

bool pci_msi_disabled_by_boot_option(void)
{
    return boot_cmdline_has("msi=off");
}

const char *pci_msi_mode_name(enum pci_msi_mode mode)
{
    switch (mode) {
    case PCI_MSI_MSI:  return "MSI";
    case PCI_MSI_MSIX: return "MSI-X";
    default:           return "off";
    }
}

/*
 * A plain (not remapped) message names its CPU in address bits 19:12:
 * eight bits. An x2APIC id above 255 does not fit - `apic_id & 0xFF`
 * would quietly send the interrupt to another CPU, or to none (G6). Such
 * a CPU can only be reached through interrupt remapping; without it the
 * caller picks another CPU or does without messages.
 */
bool pci_msi_plain_address(uint32_t apic_id, uint64_t *address)
{
    if (apic_id > 0xFF)
        return false;
    *address = 0xFEE00000ull | (uint64_t)apic_id << 12;
    return true;
}

/* The first online CPU a plain message can name (APIC id 0-255), as an
 * index for irq_vector_alloc; -1 if none. */
static int cpu_for_plain_messages(void)
{
    for (uint32_t i = 0; i < cpu_count(); i++) {
        const struct cpu *c = cpu_at(i);
        if (c != NULL && c->online && c->apic_id <= 0xFF)
            return (int)i;
    }
    return -1;
}

/* ---- configuration space ---------------------------------------------------- */

static uint8_t cfg8(const struct pci_device *d, uint8_t offset)
{
    return (uint8_t)(pci_read32(d, offset & 0xFC) >> ((offset & 3) * 8));
}

uint8_t pci_find_capability(const struct pci_device *d, uint8_t id)
{
    if (!(pci_read16(d, 0x06) & (1u << 4)))         /* status: no capability list */
        return 0;
    uint8_t at = cfg8(d, 0x34) & 0xFC;
    /* 48 is the most capabilities 192 bytes can hold: a list that loops
     * (a broken device, or one that is gone and reads all ones) ends. */
    for (int guard = 0; at >= 0x40 && guard < 48; guard++) {
        uint32_t header = pci_read32(d, at);
        if (header == 0xFFFFFFFFu)
            return 0;
        if ((header & 0xFF) == id)
            return at;
        at = (uint8_t)((header >> 8) & 0xFC);
    }
    return 0;
}

bool pci_msi_caps(const struct pci_device *d, struct pci_msi_caps *out)
{
    memset(out, 0, sizeof *out);
    out->msi_at = pci_find_capability(d, CAP_ID_MSI);
    if (out->msi_at != 0) {
        uint16_t control = pci_read16(d, (uint8_t)(out->msi_at + 2));
        out->msi_64bit = (control & MSI_CTRL_64BIT) != 0;
        out->msi_maskable = (control & MSI_CTRL_MASKABLE) != 0;
        unsigned log2 = (control >> 1) & 7;
        out->msi_vectors = 1u << (log2 > 5 ? 5 : log2);
    }
    uint8_t x = pci_find_capability(d, CAP_ID_MSIX);
    if (x != 0) {
        uint16_t control = pci_read16(d, (uint8_t)(x + 2));
        uint32_t table = pci_read32(d, (uint8_t)(x + 4));
        out->msix_bar = (uint8_t)(table & 7);
        out->msix_offset = table & ~7u;
        out->msix_vectors = (control & 0x7FF) + 1u;
        /* The table must be in a memory BAR, and fit in it. */
        const struct pci_bar *bar = out->msix_bar < 6 ? &d->bars[out->msix_bar] : NULL;
        if (bar != NULL && !bar->is_io && bar->address != 0 &&
            (uint64_t)out->msix_offset + out->msix_vectors * 16ull <= bar->size)
            out->msix_at = x;
    }
    return out->msi_at != 0 || out->msix_at != 0;
}

static uint8_t msi_data_offset(const struct pci_msi *m)
{
    return (uint8_t)(m->caps.msi_at + (m->caps.msi_64bit ? 0x0C : 0x08));
}

static uint8_t msi_mask_offset(const struct pci_msi *m)
{
    return (uint8_t)(m->caps.msi_at + (m->caps.msi_64bit ? 0x10 : 0x0C));
}

static volatile uint32_t *entry(const struct pci_msi *m, unsigned index)
{
    return m->table + index * 4;
}

/* ---- giving a vector its message -------------------------------------------------- */

/* Take vectors (and remapping entries) for the first `count` handlers. */
static int take_vectors(struct pci_msi *m, const struct pci_msi_request *r, unsigned count)
{
    for (unsigned i = 0; i < count; i++) {
        char name[IRQ_NAME_MAX];
        if (r->labels[i] != NULL)
            ksnprintf(name, sizeof name, "%s %s", r->name, r->labels[i]);
        else
            strlcpy(name, r->name, sizeof name);
        struct pci_msi_vector *v = &m->vectors[i];
        enum irq_kind kind = m->mode == PCI_MSI_MSIX ? IRQ_KIND_MSIX : IRQ_KIND_MSI;
        int err = irq_vector_alloc(name, kind, r->handlers[i], r->contexts[i], r->cpu,
                                   &v->vector, &v->cpu, &v->apic_id);
        if (err < 0)
            return err;
        m->count = i + 1;
        v->remapped = false;
        err = iommu_ir_map(m->pci, v->vector, v->apic_id, &v->handle);
        if (err < 0)
            return err;
        v->remapped = err == 1;
        if (v->remapped || v->apic_id <= 0xFF)
            continue;
        /* A plain message can't name this CPU (x2APIC id above 255): the
         * vector moves to one it can name, or the request fails. */
        int cpu = cpu_for_plain_messages();
        irq_vector_free(v->vector);
        m->count = i;
        if (cpu < 0)
            return -ERANGE;
        err = irq_vector_alloc(name, kind, r->handlers[i], r->contexts[i], cpu, &v->vector,
                               &v->cpu, &v->apic_id);
        if (err < 0)
            return err;
        m->count = i + 1;
        if (v->apic_id > 0xFF)
            return -ERANGE;
    }
    return 0;
}

static void message_for(const struct pci_msi *m, unsigned index, uint64_t *address,
                        uint32_t *data)
{
    const struct pci_msi_vector *v = &m->vectors[index];
    if (v->remapped) {
        iommu_ir_message(v->handle, address, data);
    } else {
        /* take_vectors only keeps plain vectors on CPUs a message can name. */
        if (!pci_msi_plain_address(v->apic_id, address))
            *address = 0;
        *data = v->vector;
    }
}

static void give_back_vectors(struct pci_msi *m)
{
    for (unsigned i = 0; i < m->count; i++) {
        struct pci_msi_vector *v = &m->vectors[i];
        irq_vector_free(v->vector);
        if (v->remapped)
            iommu_ir_unmap(m->pci, v->handle);
        memset(v, 0, sizeof *v);
    }
    m->count = 0;
}

/* Program the capability and switch it on. */
static int switch_on(struct pci_msi *m)
{
    const struct pci_device *d = m->pci;
    if (m->mode == PCI_MSI_MSIX) {
        uint8_t at = m->caps.msix_at;
        const struct pci_bar *bar = &d->bars[m->caps.msix_bar];
        m->table_bytes = m->caps.msix_vectors * 16u;
        m->table = vmm_map_physical(bar->address + m->caps.msix_offset, m->table_bytes,
                                    VMM_WRITE | VMM_UNCACHED);
        if (m->table == NULL)
            return -ENOMEM;
        uint16_t control = pci_read16(d, (uint8_t)(at + 2));
        pci_write16(d, (uint8_t)(at + 2), control | MSIX_CTRL_ENABLE | MSIX_CTRL_FMASK);
        for (unsigned i = 0; i < m->caps.msix_vectors; i++) {
            volatile uint32_t *e = entry(m, i);
            e[3] = e[3] | MSIX_ENTRY_MASKED;
            if (i >= m->count)
                continue;
            uint64_t address;
            uint32_t data;
            message_for(m, i, &address, &data);
            e[0] = (uint32_t)address;
            e[1] = (uint32_t)(address >> 32);
            e[2] = data;
            e[3] = e[3] & ~MSIX_ENTRY_MASKED;
        }
        (void)entry(m, 0)[3];                       /* the writes have arrived */
        control = pci_read16(d, (uint8_t)(at + 2));
        pci_write16(d, (uint8_t)(at + 2),
                    (uint16_t)((control | MSIX_CTRL_ENABLE) & ~MSIX_CTRL_FMASK));
        return 0;
    }
    uint8_t at = m->caps.msi_at;
    uint64_t address;
    uint32_t data;
    message_for(m, 0, &address, &data);
    pci_write32(d, (uint8_t)(at + 4), (uint32_t)address);
    if (m->caps.msi_64bit)
        pci_write32(d, (uint8_t)(at + 8), (uint32_t)(address >> 32));
    else if (address >> 32)
        return -EINVAL;
    pci_write16(d, msi_data_offset(m), (uint16_t)data);
    if (m->caps.msi_maskable)
        pci_write32(d, msi_mask_offset(m), pci_read32(d, msi_mask_offset(m)) & ~1u);
    uint16_t control = pci_read16(d, (uint8_t)(at + 2));
    control = (uint16_t)((control & ~(7u << 4)) | MSI_CTRL_ENABLE);    /* one vector */
    pci_write16(d, (uint8_t)(at + 2), control);
    return 0;
}

static void switch_off(struct pci_msi *m)
{
    const struct pci_device *d = m->pci;
    if (m->mode == PCI_MSI_MSIX && m->caps.msix_at != 0) {
        uint8_t at = m->caps.msix_at;
        uint16_t control = pci_read16(d, (uint8_t)(at + 2));
        pci_write16(d, (uint8_t)(at + 2), control | MSIX_CTRL_FMASK);
        if (m->table != NULL) {
            for (unsigned i = 0; i < m->caps.msix_vectors; i++)
                entry(m, i)[3] = entry(m, i)[3] | MSIX_ENTRY_MASKED;
            (void)entry(m, 0)[3];
        }
        pci_write16(d, (uint8_t)(at + 2),
                    (uint16_t)(control & ~(MSIX_CTRL_ENABLE | MSIX_CTRL_FMASK)));
    } else if (m->mode == PCI_MSI_MSI && m->caps.msi_at != 0) {
        uint8_t at = m->caps.msi_at;
        uint16_t control = pci_read16(d, (uint8_t)(at + 2));
        pci_write16(d, (uint8_t)(at + 2), control & ~MSI_CTRL_ENABLE);
    }
    if (m->table != NULL)
        vmm_unmap_physical((void *)m->table, m->table_bytes);
    m->table = NULL;
    m->table_bytes = 0;
}

/* Undo everything (capability off first: then nothing new is sent). */
static void undo(struct pci_msi *m)
{
    switch_off(m);
    give_back_vectors(m);
    m->mode = PCI_MSI_OFF;
}

/* ---- the proof ---------------------------------------------------------------- */

enum proof { PROOF_ARRIVED, PROOF_SILENT, PROOF_COMMAND_FAILED };

static enum proof prove(struct pci_msi *m, const struct pci_msi_request *r)
{
    unsigned index = r->prove_vector < m->count ? r->prove_vector : 0;
    uint8_t vector = m->vectors[index].vector;
    uint64_t before = irq_vector_count(vector);
    bool lose = lose_next_proof == m->pci;
    if (lose)
        lose_next_proof = NULL;
    if (!r->prove(r->prove_context))
        return PROOF_COMMAND_FAILED;
    uint32_t limit = r->prove_timeout_ms != 0 ? r->prove_timeout_ms : PROVE_DEFAULT_MS;
    uint64_t deadline = timer_uptime_ms() + limit;
    for (;;) {
        if (!lose && irq_vector_count(vector) != before)
            return PROOF_ARRIVED;
        if (timer_uptime_ms() > deadline)
            return PROOF_SILENT;
        thread_sleep_ms(1);
    }
}

/* ---- getting a device ready ------------------------------------------------- */

void pci_msi_prepare(const struct pci_device *d)
{
    const char *reason;
    struct pci_msi_caps caps;
    if (pci_msi_disabled_by_boot_option() || !irq_vector_usable(&reason) ||
        !pci_msi_caps(d, &caps) || caps.msix_at == 0)
        return;
    uint8_t at = (uint8_t)(caps.msix_at + 2);
    pci_write16(d, at, pci_read16(d, at) | MSIX_CTRL_ENABLE | MSIX_CTRL_FMASK);
}

void pci_msi_unprepare(const struct pci_device *d)
{
    uint8_t x = pci_find_capability(d, CAP_ID_MSIX);
    if (x == 0)
        return;
    uint8_t at = (uint8_t)(x + 2);
    uint16_t control = pci_read16(d, at);
    if ((control & (MSIX_CTRL_ENABLE | MSIX_CTRL_FMASK)) == (MSIX_CTRL_ENABLE | MSIX_CTRL_FMASK))
        pci_write16(d, at, (uint16_t)(control & ~(MSIX_CTRL_ENABLE | MSIX_CTRL_FMASK)));
}

/* ---- the public calls ------------------------------------------------------------- */

int pci_msi_enable(struct pci_msi *m, const struct pci_device *d,
                   const struct pci_msi_request *r, const char **why)
{
    static const char *const no_reason = "";
    *why = no_reason;
    KASSERT(m->mode == PCI_MSI_OFF);
    memset(m, 0, sizeof *m);
    m->pci = d;
    if (r->vectors == 0 || r->vectors > PCI_MSI_MAX_VECTORS || r->min_vectors == 0 ||
        r->min_vectors > r->vectors)
        return -EINVAL;
    for (unsigned i = 0; i < r->vectors; i++)
        if (r->handlers[i] == NULL)
            return -EINVAL;
    if (pci_msi_disabled_by_boot_option()) {
        *why = "switched off with the boot option msi=off";
        return -ENODEV;
    }
    const char *reason;
    if (!irq_vector_usable(&reason)) {
        *why = reason;
        return -ENODEV;
    }
    if (!pci_msi_caps(d, &m->caps)) {
        *why = "the device has no MSI or MSI-X capability";
        return -ENODEV;
    }
    unsigned count;
    if (r->allow_msix && m->caps.msix_at != 0 && m->caps.msix_vectors >= r->min_vectors) {
        m->mode = PCI_MSI_MSIX;
        count = m->caps.msix_vectors < r->vectors ? m->caps.msix_vectors : r->vectors;
    } else if (r->allow_msi && m->caps.msi_at != 0 && r->min_vectors == 1) {
        m->mode = PCI_MSI_MSI;
        count = 1;              /* several MSI vectors need aligned blocks: not worth it */
    } else {
        *why = "the device offers no message interrupts this driver can use";
        m->mode = PCI_MSI_OFF;
        pci_msi_unprepare(d);
        return -ENODEV;
    }
    enum pci_msi_mode mode = m->mode;

    mutex_lock(&setup_lock);
    /* Interrupt remapping not decided yet for this device's IOMMU: this
     * device decides it, if it can prove an interrupt. */
    bool trial = false;
    enum iommu_ir_state ir = iommu_ir_state(d);
    if (ir == IOMMU_IR_UNDECIDED) {
        if (r->prove == NULL) {
            mutex_unlock(&setup_lock);
            m->mode = PCI_MSI_OFF;
            *why = "it can't prove an interrupt, and interrupt remapping is not decided yet";
            pci_msi_unprepare(d);
            return -EAGAIN;
        }
        trial = iommu_ir_trial_begin(d);
    }

    int result = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        m->mode = mode;
        result = take_vectors(m, r, count);
        if (result == 0)
            result = switch_on(m);
        if (result < 0) {
            undo(m);
            if (trial)
                iommu_ir_trial_end(d, IOMMU_IR_TRIAL_ABORTED, r->name);
            *why = result == -ENOSPC ? "no free interrupt vector or remapping entry"
                                     : "out of memory to map its MSI-X table";
            break;
        }
        if (r->prove == NULL)
            break;
        enum proof p = prove(m, r);
        if (p == PROOF_ARRIVED) {
            if (trial)
                iommu_ir_trial_end(d, IOMMU_IR_TRIAL_PROVEN, r->name);
            break;
        }
        if (p == PROOF_SILENT) {
            /* What the device says, for the log (once per failed proof):
             * K114 - the Legion's RTL8168 and AX201 never interrupted. */
            char explain[256];
            pci_msi_explain(m, explain, sizeof explain);
            klog_detail("%s: its test interrupt did not come: %s", r->name, explain);
        }
        undo(m);
        if (p == PROOF_COMMAND_FAILED) {
            if (trial)
                iommu_ir_trial_end(d, IOMMU_IR_TRIAL_ABORTED, r->name);
            *why = "the device did not do the command that tests its interrupt";
            result = -EIO;
            break;
        }
        if (trial) {
            /* Through remapping it did not come: remapping goes off for
             * good, and the device gets one more try the plain way. */
            iommu_ir_trial_end(d, IOMMU_IR_TRIAL_FAILED, r->name);
            trial = false;
            continue;
        }
        *why = "its test interrupt did not arrive";
        result = -ETIMEDOUT;
        break;
    }
    mutex_unlock(&setup_lock);
    if (result < 0)
        m->mode = PCI_MSI_OFF;
    return result;
}

void pci_msi_disable(struct pci_msi *m)
{
    if (m->mode == PCI_MSI_OFF)
        return;
    mutex_lock(&setup_lock);
    undo(m);
    mutex_unlock(&setup_lock);
}

bool pci_msi_mask(struct pci_msi *m, unsigned index, bool masked)
{
    if (index >= m->count)
        return false;
    if (m->mode == PCI_MSI_MSIX) {
        volatile uint32_t *e = entry(m, index);
        e[3] = masked ? (e[3] | MSIX_ENTRY_MASKED) : (e[3] & ~MSIX_ENTRY_MASKED);
        (void)e[3];
        return true;
    }
    if (m->mode == PCI_MSI_MSI && m->caps.msi_maskable) {
        uint32_t bits = pci_read32(m->pci, msi_mask_offset(m));
        pci_write32(m->pci, msi_mask_offset(m), masked ? bits | 1u : bits & ~1u);
        return true;
    }
    return false;
}

bool pci_msi_masked(const struct pci_msi *m, unsigned index)
{
    if (index >= m->count)
        return false;
    if (m->mode == PCI_MSI_MSIX)
        return (entry(m, index)[3] & MSIX_ENTRY_MASKED) != 0;
    if (m->mode == PCI_MSI_MSI && m->caps.msi_maskable)
        return (pci_read32(m->pci, msi_mask_offset(m)) & 1u) != 0;
    return false;
}

uint64_t pci_msi_count(const struct pci_msi *m, unsigned index)
{
    if (m->mode == PCI_MSI_OFF || index >= m->count)
        return 0;
    return irq_vector_count(m->vectors[index].vector);
}

void pci_msi_describe(const struct pci_msi *m, char *out, size_t size)
{
    size_t used = (size_t)ksnprintf(out, size, "%s, %u vector%s on CPU%s",
                                    pci_msi_mode_name(m->mode), m->count,
                                    m->count == 1 ? "" : "s", m->count == 1 ? "" : "s");
    for (unsigned i = 0; i < m->count && used < size; i++)
        used += (size_t)ksnprintf(out + used, size - used, "%s %u", i == 0 ? "" : ",",
                                  m->vectors[i].cpu);
    if (used < size && m->count > 0)
        ksnprintf(out + used, size - used, "%s",
                  m->vectors[0].remapped ? ", through interrupt remapping" : "");
}

void pci_msi_explain(const struct pci_msi *m, char *out, size_t size)
{
    const struct pci_device *d = m->pci;
    if (d == NULL || size == 0) {
        if (size > 0)
            out[0] = '\0';
        return;
    }
    uint16_t command = pci_read16(d, 0x04), status = pci_read16(d, 0x06);
    size_t used = (size_t)ksnprintf(out, size, "PCI command %04x (bus master %s), status %04x "
                                    "(INTx %s)", command, command & 0x4 ? "on" : "OFF",
                                    status, status & 0x8 ? "PENDING" : "quiet");
    if (m->mode == PCI_MSI_MSI && m->caps.msi_at != 0 && used < size) {
        uint8_t at = m->caps.msi_at;
        uint16_t control = pci_read16(d, (uint8_t)(at + 2));
        uint32_t lo = pci_read32(d, (uint8_t)(at + 4));
        uint32_t hi = m->caps.msi_64bit ? pci_read32(d, (uint8_t)(at + 8)) : 0;
        uint16_t data = pci_read16(d, msi_data_offset(m));
        used += (size_t)ksnprintf(out + used, size - used,
                                  "; MSI control %04x (%s), address %08x%08x, data %04x",
                                  control, control & MSI_CTRL_ENABLE ? "on" : "OFF", hi, lo,
                                  data);
        if (m->caps.msi_maskable && used < size) {
            uint32_t mask = pci_read32(d, msi_mask_offset(m));
            uint32_t pending = pci_read32(d, (uint8_t)(msi_mask_offset(m) + 4));
            used += (size_t)ksnprintf(out + used, size - used, ", mask %x, pending %x", mask,
                                      pending);
        }
    } else if (m->mode == PCI_MSI_MSIX && m->caps.msix_at != 0 && used < size) {
        uint16_t control = pci_read16(d, (uint8_t)(m->caps.msix_at + 2));
        used += (size_t)ksnprintf(out + used, size - used, "; MSI-X control %04x", control);
        if (m->table != NULL && used < size)
            used += (size_t)ksnprintf(out + used, size - used,
                                      ", entry 0 address %08x%08x data %08x control %08x",
                                      entry(m, 0)[1], entry(m, 0)[0], entry(m, 0)[2],
                                      entry(m, 0)[3]);
    }
    if (m->count > 0 && used < size)
        ksnprintf(out + used, size - used, "; vector %u on CPU %u%s, count %lu",
                  m->vectors[0].vector, m->vectors[0].cpu,
                  m->vectors[0].remapped ? " (remapped)" : "",
                  (unsigned long)irq_vector_count(m->vectors[0].vector));
}

/* ---- for the tests ---------------------------------------------------------------- */

void pci_msi_test_lose_next_proof(const struct pci_device *d)
{
    mutex_lock(&setup_lock);
    lose_next_proof = d;
    mutex_unlock(&setup_lock);
}

bool pci_msi_hw_enabled(const struct pci_device *d, enum pci_msi_mode mode)
{
    uint8_t at = pci_find_capability(d, mode == PCI_MSI_MSIX ? CAP_ID_MSIX : CAP_ID_MSI);
    if (at == 0)
        return false;
    uint16_t control = pci_read16(d, (uint8_t)(at + 2));
    return mode == PCI_MSI_MSIX ? (control & MSIX_CTRL_ENABLE) != 0
                                : (control & MSI_CTRL_ENABLE) != 0;
}

bool pci_msi_hw_message(const struct pci_msi *m, unsigned index, uint64_t *address,
                        uint32_t *data)
{
    if (index >= m->count)
        return false;
    if (m->mode == PCI_MSI_MSIX) {
        volatile uint32_t *e = entry(m, index);
        *address = e[0] | (uint64_t)e[1] << 32;
        *data = e[2];
        return true;
    }
    if (m->mode == PCI_MSI_MSI) {
        uint8_t at = m->caps.msi_at;
        *address = pci_read32(m->pci, (uint8_t)(at + 4));
        if (m->caps.msi_64bit)
            *address |= (uint64_t)pci_read32(m->pci, (uint8_t)(at + 8)) << 32;
        *data = pci_read16(m->pci, msi_data_offset(m));
        return true;
    }
    return false;
}
