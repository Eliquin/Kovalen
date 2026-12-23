/*
 * view_diagnostics.c - the Diagnostics page: every check diagnose.c
 * made, worst first, each with its result and the explanation; the
 * checks that cannot be made yet (fans, battery, AC adapter, ...) are
 * listed too, in grey, with the reason. Ctrl+C copies the list as text.
 */
#include "sysmon.h"

static const enum severity order[] = { SEV_PROBLEM, SEV_ATTENTION, SEV_INFO, SEV_OK,
                                       SEV_UNCHECKED };

static const char *section_name(enum severity s)
{
    switch (s) {
    case SEV_PROBLEM:   return "Problems";
    case SEV_ATTENTION: return "Needs attention";
    case SEV_INFO:      return "For information";
    case SEV_OK:        return "Passed";
    default:            return "Cannot be checked yet";
    }
}

static struct mark_paint marks[FINDINGS_MAX];

static void finding_card(kui_ui *ui, uint32_t i, const struct finding *f)
{
    enum severity sev = (enum severity)f->severity;
    severity_painter(&marks[i], sev);
    char name[200];
    snprintf(name, sizeof name, "%s, %s: %s", severity_name(sev), f->area, f->title);
    /* The card with the severity's colour down its left edge. */
    view_card(ui, KUI_KEY_N("finding", i), .width = KUI_GROW, .gap = 0, .name = name,
             .pad = { .left = 1, .right = 16, .top = 1, .bottom = 1 }) {
        kui_row(ui, KUI_KEY("in"), .width = KUI_GROW, .gap = 0) {
            kui_box(ui, KUI_KEY("edge"), .width = KUI_FIXED(4), .height = KUI_GROW,
                    .radius = 2, .background = KUI_TOKEN(severity_token(sev)));
            kui_column(ui, KUI_KEY("mark-box"), .width = KUI_FIXED(47),
                       .pad = { .left = 15, .top = 11 }) {
                kui_custom(ui, KUI_KEY("mark"), .width = KUI_FIXED(21), .height = KUI_FIXED(21),
                           .painter = &marks[i].painter, .name = severity_name(sev));
            }
            kui_column(ui, KUI_KEY("text"), .width = KUI_GROW, .gap = 4,
                       .pad = { .top = 11, .bottom = 12 }) {
                kui_row(ui, KUI_KEY("head"), .width = KUI_GROW, .align_y = KUI_CENTER,
                        .gap = 8) {
                    view_pill(ui, kui_key("area"), f->area, view_tint(ui, KUI_C_TEXT, 0x14), 0);
                    kui_text(ui, f->title, KUI_KEY("title"), .width = KUI_GROW,
                             .font = KUI_FONT(KUI_F_STRONG));
                }
                kui_text(ui, f->detail, KUI_KEY("detail"), .width = KUI_GROW, .flags = KUI_WRAP,
                         .color = KUI_TOKEN(sev == SEV_UNCHECKED ? KUI_C_TEXT_3 : KUI_C_TEXT_2));
            }
        }
    }
}

void diagnostics_view(kui_ui *ui)
{
    const struct snapshot *snap = app.snap;
    if (snap == NULL) {
        view_note(ui, "Measuring...");
        return;
    }
    kui_scroll(ui, KUI_KEY("diagnostics"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_column(ui, KUI_KEY("in"), .width = KUI_GROW, .gap = 8, .pad = { .right = 12, .bottom = 8 }) {
            for (size_t k = 0; k < sizeof order / sizeof order[0]; k++) {
                unsigned count = 0;
                for (uint32_t i = 0; i < snap->finding_count; i++)
                    count += snap->findings[i].severity == order[k];
                if (count == 0)
                    continue;
                char title[64];
                snprintf(title, sizeof title, "%s (%u)", section_name(order[k]), count);
                view_heading(ui, kui_key_n("section", k), title);
                for (uint32_t i = 0; i < snap->finding_count && i < FINDINGS_MAX; i++)
                    if (snap->findings[i].severity == order[k])
                        finding_card(ui, i, &snap->findings[i]);
            }
        }
    }
}

void diagnostics_copy(void)
{
    const struct snapshot *snap = app.snap;
    if (snap == NULL) {
        app_message(true, "Nothing measured yet; try again in a second.");
        return;
    }
    static char text[FINDINGS_MAX * 480];
    size_t n = 0;
    for (size_t k = 0; k < sizeof order / sizeof order[0]; k++) {
        for (uint32_t i = 0; i < snap->finding_count; i++) {
            const struct finding *f = &snap->findings[i];
            if (f->severity != order[k] || n + 1 >= sizeof text)
                continue;
            int w = snprintf(text + n, sizeof text - n, "[%s] %s: %s\n    %s\n",
                             severity_name((enum severity)f->severity), f->area, f->title,
                             f->detail);
            if (w < 0)
                break;
            n += (size_t)w < sizeof text - n ? (size_t)w : sizeof text - n - 1;
        }
    }
    app_copy_text("the diagnostics", text, n);
}
