/*
 * tco.c - the read-only look at the chipset's TCO watchdog. See tco.h.
 */
#include "drivers/sensors/tco.h"
#include "drivers/pci.h"
#include "arch/x86_64/io.h"
#include "lib/klog.h"
#include "lib/string.h"

#define SMBUS_SLOT      0x1F
#define SMBUS_FUNCTION  4
#define REG_TCOBASE     0x50
#define REG_TCOCTL      0x54
#define TCOCTL_BASE_EN  (1u << 8)
#define TCOCTL_LOCK     (1u << 0)
#define TCO1_STS        0x04
#define TCO2_STS        0x06
#define TCO1_CNT        0x08
#define TCO_TMR         0x12
#define TCO1_CNT_NO_REBOOT (1u << 0)
#define TCO1_CNT_HALT   (1u << 11)
#define TCO1_CNT_LOCK   (1u << 12)
#define TCO2_SECOND_TO  (1u << 1)

static struct tco_state last;

void tco_decode(uint32_t tcobase, uint32_t tcoctl, uint16_t tco1_cnt, uint16_t tco2_sts,
                uint16_t tco1_sts, uint16_t tco_tmr, struct tco_state *out)
{
    memset(out, 0, sizeof *out);
    out->smbus_found = true;
    out->decoded = (tcoctl & TCOCTL_BASE_EN) != 0;
    out->base_locked = (tcoctl & TCOCTL_LOCK) != 0;
    out->base = (uint16_t)(tcobase & 0xFFE0);
    if (!out->decoded || out->base == 0)
        return;
    out->tco1_cnt = tco1_cnt;
    out->tco2_sts = tco2_sts;
    out->tco1_sts = tco1_sts;
    out->tco_tmr = tco_tmr;
    out->halted = (tco1_cnt & TCO1_CNT_HALT) != 0;
    out->locked = (tco1_cnt & TCO1_CNT_LOCK) != 0;
    out->no_reboot = (tco1_cnt & TCO1_CNT_NO_REBOOT) != 0;
    out->last_reset_tco = (tco2_sts & TCO2_SECOND_TO) != 0;
    out->timeout_ds = (uint32_t)(tco_tmr & 0x3FF) * 6;     /* 0.6 s units */
}

void tco_probe(void)
{
    memset(&last, 0, sizeof last);
    uint32_t id = 0, class_reg = 0;
    if (!pci_config_read(0, SMBUS_SLOT, SMBUS_FUNCTION, 0x00, 32, &id) ||
        !pci_config_read(0, SMBUS_SLOT, SMBUS_FUNCTION, 0x08, 32, &class_reg) ||
        (id & 0xFFFF) != 0x8086 || (class_reg >> 16) != 0x0C05) {
        klog_detail("TCO watchdog: no Intel SMBus controller at 00:1f.4 (not a recent Intel "
                    "chipset): not looked at");
        return;
    }
    uint32_t tcobase = 0, tcoctl = 0;
    pci_config_read(0, SMBUS_SLOT, SMBUS_FUNCTION, REG_TCOBASE, 32, &tcobase);
    pci_config_read(0, SMBUS_SLOT, SMBUS_FUNCTION, REG_TCOCTL, 32, &tcoctl);
    struct tco_state s;
    tco_decode(tcobase, tcoctl, 0, 0, 0, 0, &s);
    if (s.decoded && s.base != 0) {
        uint16_t base = s.base;
        tco_decode(tcobase, tcoctl, inw((uint16_t)(base + TCO1_CNT)),
                   inw((uint16_t)(base + TCO2_STS)), inw((uint16_t)(base + TCO1_STS)),
                   inw((uint16_t)(base + TCO_TMR)), &s);
    }
    last = s;
    if (!s.decoded || s.base == 0) {
        klog_info("TCO watchdog: present (SMBus %04x), its I/O range not decoded (TCOBASE "
                  "%#x, TCOCTL %#x%s): not looked at further", id >> 16, tcobase, tcoctl,
                  s.base_locked ? ", locked" : "");
        return;
    }
    klog_info("TCO watchdog: I/O %#x%s; timer %s, %s, NO_REBOOT %s, timeout %u.%u s%s "
              "(read only: never armed or fed)", s.base, s.base_locked ? " (base locked)" : "",
              s.halted ? "halted" : "counting", s.locked ? "locked" : "not locked",
              s.no_reboot ? "set (a timeout would not reset)" : "clear",
              s.timeout_ds / 10, s.timeout_ds % 10,
              s.last_reset_tco ? "; the last reset was the TCO timer's" : "");
}

void tco_last(struct tco_state *out)
{
    *out = last;
}
