/*
 * preview.c - a layout file drawn headless without its app (TK8c;
 * TOOLKIT.md section 6c): what a designer shows while a person edits a
 * file, in any theme, at any scale and size.
 *
 * The rule: the preview never runs an app's code. There is no app here:
 * the bound values ("{name}") come from samples the designer gives (or
 * are left as the file's own), the messages go nowhere, and each
 * <slot> - where the program would describe its own content, a list's
 * rows or a painter - is drawn as a marked placeholder with its name. So
 * opening a project in the designer can't open files, reach the network
 * or start work on anyone's behalf.
 */
#include "kui/internal.h"

#define PREVIEW_MISSING_MAX 16          /* names remembered for the caller    */

struct preview {
    kui_layout *layout;
    const struct kui_preview *p;
    char  missing[PREVIEW_MISSING_MAX][64];     /* cut at 63 bytes          */
    uint32_t missing_count;
    int   result;                       /* kui_layout_view's                  */
};

static void note_missing(struct preview *v, const char *name)
{
    for (uint32_t i = 0; i < v->missing_count; i++)
        if (strcmp(v->missing[i], name) == 0)
            return;
    if (v->missing_count < PREVIEW_MISSING_MAX)
        snprintf(v->missing[v->missing_count++], sizeof v->missing[0], "%s", name);
}

static const char *sample(struct preview *v, const char *name)
{
    for (uint32_t i = 0; i < v->p->sample_count; i++)
        if (v->p->samples[i].name != NULL && strcmp(v->p->samples[i].name, name) == 0)
            return v->p->samples[i].value != NULL ? v->p->samples[i].value : "";
    note_missing(v, name);
    return NULL;
}

static const char *bound_text(void *user, const char *name)
{
    return sample(user, name);
}

/* A number or true/false sample: "12", "-3", "true", "false". */
static bool bound_number(void *user, const char *name, int64_t *value)
{
    struct preview *v = user;
    const char *s = sample(v, name);
    if (s == NULL)
        return false;
    if (strcmp(s, "true") == 0 || strcmp(s, "false") == 0) {
        *value = s[0] == 't';
        return true;
    }
    /* a whole number: an optional '-', then 1-18 digits (no overflow) */
    bool negative = s[0] == '-';
    const char *d = s + negative;
    int64_t n = 0;
    size_t digits = 0;
    for (; *d >= '0' && *d <= '9' && digits < 18; d++, digits++)
        n = n * 10 + (*d - '0');
    if (digits == 0 || *d != '\0') {
        note_missing(v, name);          /* not a number: as if not given */
        return false;
    }
    *value = negative ? -n : n;
    return true;
}

/* What the program would fill: a placeholder with the slot's name. */
static void slot(void *user, kui_ui *ui, const char *name)
{
    (void)user;
    kui_column(ui, KUI_KEY("kui-preview-slot"), .width = KUI_GROW, .height = KUI_GROW,
               .min_height = 24, .border = KUI_TOKEN(KUI_C_FIELD_BORDER), .radius = 4,
               .align_x = KUI_CENTER, .align_y = KUI_CENTER, .pad = KUI_EDGES(4))
        kui_textf(ui, KUI_P(KUI_KEY("name"), .font = KUI_FONT(KUI_F_CAPTION),
                            .color = KUI_TOKEN(KUI_C_TEXT_3)), "slot %s", name);
}

static void view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    struct preview *v = user;
    struct kui_layout_binding b = { .size = sizeof b, .user = v, .text = bound_text,
                                    .number = bound_number, .slot = slot };
    v->result = kui_layout_view(ui, v->layout, &b);
}

static void update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)app, (void)state, (void)m, (void)user;    /* a preview takes no messages */
}

static int setup(kui_app *app, void *user)
{
    struct preview *v = user;
    return kui_layout_install(kui_app_ui(app), v->layout);
}

int kui_layout_preview(kui_layout *layout, const struct kui_preview *p, struct gfx_surface *s)
{
    if (layout == NULL || p == NULL || s == NULL || p->size < sizeof *p || s->pixels == NULL ||
        s->width <= 0 || s->height <= 0 || (p->sample_count > 0 && p->samples == NULL) ||
        (p->scale != 0 && (p->scale < 50 || p->scale > 400)))
        return -EINVAL;
    struct preview *v = calloc(1, sizeof *v);
    if (v == NULL)
        return -ENOMEM;
    v->layout = layout;
    v->p = p;
    struct kui_app_def def = { .size = sizeof def, .title = "preview", .view = view,
                               .update = update, .user = v, .setup = setup,
                               .theme = p->theme, .scale = p->scale };
    kui_app *app = NULL;
    int r = kui_app_create(&def, &app);
    if (r == 0)
        r = kui_app_frame(app, s->width, s->height);
    if (r == 0) {
        kui_paint(kui_app_ui(app), s, true);
        r = v->result == -ENOENT ? 0 : v->result;     /* missing: said below */
    }
    if (app != NULL)
        kui_app_destroy(app);
    if (p->missing != NULL && p->missing_size > 0) {
        size_t used = 0;
        p->missing[0] = '\0';
        for (uint32_t i = 0; i < v->missing_count && used < p->missing_size; i++) {
            int w = snprintf(p->missing + used, p->missing_size - used, "%s%s",
                             i > 0 ? " " : "", v->missing[i]);
            if (w < 0)
                break;
            used += (size_t)w;
        }
    }
    free(v);
    return r;
}
