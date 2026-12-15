/*
 * backlight.c - the screen's real brightness: the Intel iGPU's PWM, or
 * the firmware's _BCM, or nothing (software dimming). See backlight.h.
 */
#include "drivers/backlight.h"
#include "drivers/acpi/thermal.h"
#include "drivers/pci.h"
#include "boot/boot_info.h"
#include "mm/vmm.h"
#include "sync/mutex.h"
#include "lib/klog.h"
#include "lib/errno.h"

/* Comet Lake's south display engine (the PCH's PWM, the BXT layout). */
#define PP_STATUS           0xC7200u    /* bit 31: the panel is on            */
#define PWM_CTL1            0xC8250u    /* bit 31: enabled, bit 29: inverted  */
#define PWM_FREQ1           0xC8254u
#define PWM_DUTY1           0xC8258u
#define REG_PAGES_BASE      0xC7000u    /* both pages: 0xC7000-0xC8FFF        */
#define REG_PAGES_SIZE      0x2000u

static struct mutex lock = MUTEX_INIT(lock, "backlight");
static enum backlight_way way;
static volatile uint8_t *regs;          /* the two pages, mapped for INTEL    */
static uint32_t frequency;
static bool inverted;
static bool level_set;                  /* backlight_report: the last level   */
static uint32_t level_percent;

uint32_t backlight_intel_duty(uint32_t freq, uint32_t percent, bool invert)
{
    if (percent > 100)
        percent = 100;
    if (percent < BACKLIGHT_FLOOR)
        percent = BACKLIGHT_FLOOR;
    uint32_t duty = (uint32_t)((uint64_t)freq * percent / 100);
    if (duty == 0)
        duty = 1;
    return invert ? freq - duty : duty;
}

static uint32_t reg(uint32_t offset)
{
    return *(volatile uint32_t *)(regs + (offset - REG_PAGES_BASE));
}

static bool holds_picture(const struct pci_device *d)
{
    const struct boot_info *bi = boot_info();
    if (!bi->framebuffer_present)
        return false;
    for (int b = 0; b < 6; b++) {
        const struct pci_bar *bar = &d->bars[b];
        if (bar->address != 0 && !bar->is_io && bi->framebuffer_physical >= bar->address &&
            bi->framebuffer_physical < bar->address + bar->size)
            return true;
    }
    return false;
}

/* Is the Intel PWM there and left running by the firmware? (lock held) */
static bool intel_usable(void)
{
    const struct pci_device *d = NULL;
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *p = pci_device_at(i);
        if (p != NULL && p->vendor_id == 0x8086 && p->class_code == 0x03 && p->bus == 0 &&
            p->slot == 2 && p->function == 0)
            d = p;
    }
    /* Comet Lake only (0x9Bxx): its PCH has this register layout. */
    if (d == NULL || (d->device_id & 0xFF00) != 0x9B00)
        return false;
    const struct pci_bar *bar = &d->bars[0];
    if (!(pci_read16(d, 0x04) & 0x2) || bar->address == 0 || bar->is_io ||
        bar->size < REG_PAGES_BASE + REG_PAGES_SIZE || !holds_picture(d)) {
        klog_detail("Backlight: Intel GPU %04x is not the one showing the picture", d->device_id);
        return false;
    }
    regs = vmm_map_physical(bar->address + REG_PAGES_BASE, REG_PAGES_SIZE,
                            VMM_WRITE | VMM_UNCACHED);
    if (regs == NULL)
        return false;
    uint32_t panel = reg(PP_STATUS), ctl = reg(PWM_CTL1);
    uint32_t freq = reg(PWM_FREQ1), duty = reg(PWM_DUTY1);
    bool ok = (panel & (1u << 31)) && (ctl & (1u << 31)) && freq >= 100 && freq != 0xFFFFFFFFu &&
              duty <= freq;
    klog_detail("Backlight: Intel PWM panel=%08x ctl=%08x freq=%u duty=%u: %s", panel, ctl, freq,
                duty, ok ? "used" : "not as the firmware left it, not touched");
    if (!ok) {
        vmm_unmap_physical((void *)regs, REG_PAGES_SIZE);
        regs = NULL;
        return false;
    }
    frequency = freq;
    inverted = (ctl & (1u << 29)) != 0;
    return true;
}

static enum backlight_way decide(void)
{
    if (way != BACKLIGHT_UNDECIDED)
        return way;
    if (intel_usable())
        way = BACKLIGHT_INTEL;
    else if (thermal_backlight_settable())
        way = BACKLIGHT_ACPI;
    else
        way = BACKLIGHT_NONE;
    klog_info("Backlight: %s", way == BACKLIGHT_INTEL ? "the Intel GPU's PWM" :
                               way == BACKLIGHT_ACPI ? "the firmware's _BCM" :
                               "no way to set it: dimmed in software");
    return way;
}

enum backlight_way backlight_way(void)
{
    mutex_lock(&lock);
    enum backlight_way w = decide();
    mutex_unlock(&lock);
    return w;
}

int backlight_set(uint32_t percent)
{
    if (percent > 100)
        return -EINVAL;
    if (percent < BACKLIGHT_FLOOR)
        percent = BACKLIGHT_FLOOR;
    mutex_lock(&lock);
    int rc = -ENODEV;
    switch (decide()) {
    case BACKLIGHT_INTEL: {
        uint32_t duty = backlight_intel_duty(frequency, percent, inverted);
        *(volatile uint32_t *)(regs + (PWM_DUTY1 - REG_PAGES_BASE)) = duty;
        rc = 0;
        break;
    }
    case BACKLIGHT_ACPI:
        rc = thermal_backlight_set(percent);
        if (rc == -ENODEV)
            way = BACKLIGHT_NONE;       /* _BCM failed earlier: software now */
        break;
    default:
        break;
    }
    if (rc == 0) {
        level_set = true;
        level_percent = percent;
    }
    mutex_unlock(&lock);
    return rc;
}

void backlight_report(struct backlight_report *out)
{
    *out = (struct backlight_report){ 0 };
    mutex_lock(&lock);
    out->way = way;
    out->set = level_set;
    out->percent = level_percent;
    if (way == BACKLIGHT_INTEL && regs != NULL) {
        uint32_t panel = reg(PP_STATUS), ctl = reg(PWM_CTL1);
        uint32_t freq = reg(PWM_FREQ1), duty = reg(PWM_DUTY1);
        /* All ones: the device stopped answering; say nothing. */
        if (panel != 0xFFFFFFFFu && ctl != 0xFFFFFFFFu) {
            out->read = true;
            out->panel_on = (panel & (1u << 31)) != 0;
            out->pwm_on = (ctl & (1u << 31)) != 0;
            out->frequency = freq;
            out->duty = (ctl & (1u << 29)) && duty <= freq ? freq - duty : duty;
        }
    }
    mutex_unlock(&lock);
}
