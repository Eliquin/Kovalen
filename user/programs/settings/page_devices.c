/*
 * page_devices.c - Devices: the overview above Keyboard and Mouse &
 * Touchpad, and every USB device Kovalen set up.
 *
 * WHY A PAGE OF ITS OWN
 * The keyboard and the mouse have pages of their own (sub-pages here).
 * This one answers "what is plugged in?": the input devices the kernel's
 * input hub found (SYS_INPUT_STATE) and the USB devices the xHCI driver
 * set up (HWINFO_USB, abi/hwinfo.h: what each is, its port and speed, the
 * disk name of a storage device). It is read-only: Kovalen has no
 * per-device settings yet (no Bluetooth, no printers), and the page says
 * so rather than showing controls that would do nothing. When they come
 * (Bluetooth, printers, a camera) they go here as sub-pages; the category
 * table in categories.c is the only place to add them.
 *
 * COST
 * The USB answer is about 3.6 KB; it is read when the page opens and
 * every 2 s while it is shown (tick), and the page is redrawn only when
 * the list changed.
 */
#include "settingsapp.h"

enum { ID_OPEN = 1 };
enum { OPEN_KEYBOARD, OPEN_MOUSE, OPEN_STORAGE };

static struct hwinfo_usb usb;
static long usb_status = -ENODEV;      /* bytes read, or a negative error   */
static struct input_state input;
static bool have_input;
static uint64_t last_read_ms;

static void read_all(void)
{
    struct hwinfo_usb fresh;
    memset(&fresh, 0, sizeof fresh);
    long n = hwinfo(HWINFO_USB, &fresh, sizeof fresh, 0);
    /* Hostile-input rule: trust the count only as far as both sides know. */
    if (n >= (long)offsetof(struct hwinfo_usb, devices)) {
        size_t room = ((size_t)n - offsetof(struct hwinfo_usb, devices)) /
                      sizeof(struct hwinfo_usb_device);
        if (fresh.count > room)
            fresh.count = (uint32_t)room;
        if (fresh.count > HWINFO_USB_MAX)
            fresh.count = HWINFO_USB_MAX;
    }
    usb = fresh;
    usb_status = n;
    have_input = input_state(&input) == 0;
    last_read_ms = uptime_ms();
}

static void enter(void)
{
    read_all();
}

static bool tick(void)
{
    if (uptime_ms() - last_read_ms < 2000)
        return false;
    struct hwinfo_usb before = usb;
    uint32_t devices = have_input ? input.devices : 0;
    long status = usb_status;
    read_all();
    return status != usb_status || before.count != usb.count ||
           memcmp(before.devices, usb.devices, usb.count * sizeof usb.devices[0]) != 0 ||
           devices != (have_input ? input.devices : 0);
}

static void view(kui_ui *ui)
{
    uint32_t d = have_input ? input.devices : 0;

    part_heading(ui, "Input");
    part_card_open(ui, "input");
    part_action(ui, "Keyboard",
                (d & INPUT_DEVICE_KEYBOARD) ? "Connected. Layout, key repeat"
                                            : "None found. Layout, key repeat",
                "Open", ID_OPEN, OPEN_KEYBOARD, PART_NORMAL, true);
    part_line(ui);
    part_action(ui, "Mouse & Touchpad",
                (d & (INPUT_DEVICE_MOUSE | INPUT_DEVICE_ABSOLUTE))
                    ? "Connected. Pointer speed, buttons, scrolling"
                    : "None found. Pointer speed, buttons, scrolling",
                "Open", ID_OPEN, OPEN_MOUSE, PART_NORMAL, true);
    part_close(ui);

    part_heading(ui, "USB devices");
    if (usb_status < 0) {
        char text[96];
        snprintf(text, sizeof text, "The USB list could not be read: %s.",
                 error_name((int)usb_status));
        part_status(ui, text, DOT_WARNING);
    } else if (usb.count == 0) {
        part_card_open(ui, "usb");
        part_value(ui, "No USB devices", usb.controllers == 0
                       ? "No USB controller is running"
                       : "Plug one in and it shows here", NULL);
        part_close(ui);
    } else {
        part_card_open(ui, "usb");
        bool storage = false;
        for (uint32_t i = 0; i < usb.count; i++) {
            const struct hwinfo_usb_device *u = &usb.devices[i];
            if (i > 0)
                part_line(ui);
            char label[48], detail[128], id[16], disk[sizeof u->disk];
            memcpy(disk, u->disk, sizeof disk);
            disk[sizeof disk - 1] = '\0';
            snprintf(label, sizeof label, "%s", usb_kind_text(u->kinds, u->device_class));
            snprintf(detail, sizeof detail, "Port %u%s%s. %s. USB %x.%x", u->port,
                     disk[0] != '\0' ? ", disk " : "", disk, usb_speed_text(u->speed),
                     u->usb_version >> 8, (u->usb_version >> 4) & 0xF);
            snprintf(id, sizeof id, "%04x:%04x", u->vendor, u->product);
            part_value(ui, label, detail, id);
            storage |= (u->kinds & HWINFO_USB_STORAGE) != 0;
        }
        part_close(ui);
        if (storage) {
            part_card_open(ui, "storage");
            part_action(ui, "USB disks", "Space used and what is on them", "Open", ID_OPEN,
                        OPEN_STORAGE, PART_NORMAL, true);
            part_close(ui);
        }
    }
    part_note(ui, "The numbers at the right are the vendor and product ids. Removing a USB "
                  "disk while it is written to can lose the file being saved: wait for "
                  "the save to finish. Bluetooth and printers are not supported yet.");
}

static void update(int id, int choice, const struct kui_msg *m)
{
    (void)m;
    if (id != ID_OPEN)
        return;
    switch (choice) {
    case OPEN_KEYBOARD: app_show_page("devices/keyboard"); break;
    case OPEN_MOUSE:    app_show_page("devices/mouse"); break;
    case OPEN_STORAGE:  app_show_page("storage"); break;
    default:            break;
    }
}

const struct page page_devices = {
    .name = "Devices",
    .key = "devices",
    .keywords = "USB devices|USB=USB devices|Plugged in=USB devices|Hub=USB devices|"
                "Vendor=USB devices|Input|Bluetooth=USB devices|Printer=USB devices|"
                "USB disks",
    .icon = ICON_DEVICES,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,
};
