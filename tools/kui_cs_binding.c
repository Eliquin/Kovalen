/*
 * kui_cs_binding.c - writes the generated half of the C# binding of Kovalen
 * UI, user/csharp/Kovalen.Kui/Kui.g.cs (docs/CSHARP.md section 7, PLAN.md
 * TK10). Built for the build machine with kui itself (like the host tests),
 * so what it writes comes from the one source of truth:
 *
 *   - kui's catalogue (kui_catalog, kui_catalog_props, kui_catalog_has):
 *     one C# method per element a binding may describe (what kui_element
 *     accepts: every element a layout file may hold, and a list with its
 *     items and cells), each with a props struct holding exactly the
 *     properties that element takes, typed by the property's kui_cat_type,
 *     and an enum for each set of choices (an element's variants are its
 *     own enum);
 *   - kui's headers: the layout of every C struct the binding passes or
 *     reads (offsetof and sizeof, so a C# struct can't drift from the C
 *     one), and the constants it uses.
 *
 *   build/host/kui_cs_binding OUT.cs      write the file
 *
 * `make kui-cs-binding` writes it into the tree; the host check
 * (`make kui-cs-binding-test`, part of `make host-tests`) writes it to
 * build/ and fails when it differs from the committed file - so a
 * catalogue or struct change can't leave the C# binding behind, as
 * docs/KUI_CATALOG.md can't be left behind either.
 *
 * The output is plain ASCII C#; names are the catalogue's in PascalCase
 * ("align-x" -> AlignX, "menu-item" -> MenuItem).
 */
#include <ctype.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kui/kui.h"
#include "gfx/gfx.h"

static FILE *out;

/* "align-x" -> "AlignX"; digits and letters kept, '-' and '_' start a new
 * word. A name starting with a digit gets a leading '_'. */
static void pascal(char *dst, size_t size, const char *src)
{
    size_t n = 0;
    int upper = 1;
    if (isdigit((unsigned char)*src) && n + 1 < size)
        dst[n++] = '_';
    for (; *src != '\0' && n + 1 < size; src++) {
        if (*src == '-' || *src == '_' || *src == ' ') {
            upper = 1;
            continue;
        }
        dst[n++] = upper ? (char)toupper((unsigned char)*src) : *src;
        upper = 0;
    }
    dst[n] = '\0';
}

/* A C# string literal of s (ASCII expected; anything else escaped). */
static void literal(const char *s)
{
    fputc('"', out);
    for (; s != NULL && *s != '\0'; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\')
            fprintf(out, "\\%c", c);
        else if (c < 0x20 || c >= 0x7f)
            fprintf(out, "\\u%04x", c);
        else
            fputc(c, out);
    }
    fputc('"', out);
}

/* The summary as a one-line XML doc comment (escaped). */
static void doc(const char *indent, const char *s)
{
    fprintf(out, "%s/// <summary>", indent);
    for (; s != NULL && *s != '\0'; s++) {
        if (*s == '<')
            fputs("&lt;", out);
        else if (*s == '>')
            fputs("&gt;", out);
        else if (*s == '&')
            fputs("&amp;", out);
        else if (*s != '\n')
            fputc(*s, out);
    }
    fputs("</summary>\n", out);
}

static const struct kui_cat_prop *props;
static uint32_t prop_count;

static int prop_index(const char *name)
{
    for (uint32_t i = 0; i < prop_count; i++)
        if (strcmp(props[i].name, name) == 0)
            return (int)i;
    return -1;
}

/* What a binding may describe: kui_element's own rule (layoutfile.c). */
static int offered(const struct kui_cat_element *e)
{
    if (strcmp(e->name, "slot") == 0)
        return 0;
    if (e->flags & KUI_CAT_IN_FILES)
        return 1;
    return e->kind == KUI_LIST || e->kind == KUI_ITEM || e->kind == KUI_CELL;
}

/* An enum of the words in `words` (space-separated), named `name`. */
static void choice_enum(const char *name, const char *words, const char *summary)
{
    doc("    ", summary);
    fprintf(out, "    public enum %s\n    {\n", name);
    char w[64], p[80];
    const char *s = words;
    while (*s != '\0') {
        size_t n = strcspn(s, " ");
        if (n > 0 && n < sizeof w) {
            memcpy(w, s, n);
            w[n] = '\0';
            pascal(p, sizeof p, w);
            fprintf(out, "        %s,\n", p);
        }
        s += n;
        while (*s == ' ')
            s++;
    }
    fprintf(out, "    }\n\n");
    /* And its words, in order, for the text kui reads. */
    fprintf(out, "    internal static partial class Words\n    {\n");
    fprintf(out, "        public static string Of(%s v) => v switch\n        {\n", name);
    s = words;
    while (*s != '\0') {
        size_t n = strcspn(s, " ");
        if (n > 0 && n < sizeof w) {
            memcpy(w, s, n);
            w[n] = '\0';
            pascal(p, sizeof p, w);
            fprintf(out, "            %s.%s => ", name, p);
            literal(w);
            fputs(",\n", out);
        }
        s += n;
        while (*s == ' ')
            s++;
    }
    fprintf(out, "            _ => throw new System.ArgumentOutOfRangeException(nameof(v), v, "
                 "\"not a %s\"),\n        };\n    }\n\n", name);
}

/* The C# type of property p in element e's props struct. */
static void prop_type(const struct kui_cat_element *e, const struct kui_cat_prop *p, char *t,
                      size_t size)
{
    char a[80], b[80];
    switch (p->type) {
    case KUI_CAT_INT:      snprintf(t, size, "long?"); break;
    case KUI_CAT_BOOL:     snprintf(t, size, "bool?"); break;
    case KUI_CAT_LENGTH:   snprintf(t, size, "Length?"); break;
    case KUI_CAT_EDGES:    snprintf(t, size, "Edges?"); break;
    case KUI_CAT_COLOR:    snprintf(t, size, "Color?"); break;
    case KUI_CAT_CHOICE:
        if (strcmp(p->name, "variant") == 0) {
            pascal(a, sizeof a, e->name);
            snprintf(t, size, "%sVariant?", a);
        } else {
            pascal(b, sizeof b, p->name);
            snprintf(t, size, "%s?", b);
        }
        break;
    default:               snprintf(t, size, "string?"); break;
    }
}

/* How the props struct writes property p (field F) as kui_attr text. */
static void prop_write(const struct kui_cat_prop *p, const char *field)
{
    switch (p->type) {
    case KUI_CAT_INT:
        fprintf(out, "            if (%s is long %s_) w.Number(\"%s\"u8, %s_);\n", field, field,
                p->name, field);
        break;
    case KUI_CAT_BOOL:
        fprintf(out, "            if (%s is bool %s_) w.Text(\"%s\"u8, %s_ ? \"true\" : \"false\");\n",
                field, field, p->name, field);
        break;
    case KUI_CAT_LENGTH: case KUI_CAT_EDGES: case KUI_CAT_COLOR:
        fprintf(out, "            if (%s is { } %s_) w.Text(\"%s\"u8, %s_.Text);\n", field, field,
                p->name, field);
        break;
    case KUI_CAT_CHOICE:
        fprintf(out, "            if (%s is { } %s_) w.Text(\"%s\"u8, Words.Of(%s_));\n", field, field,
                p->name, field);
        break;
    default:
        fprintf(out, "            if (%s is { } %s_) w.Text(\"%s\"u8, %s_);\n", field, field,
                p->name, field);
        break;
    }
}

/* The C structs the binding uses, laid out from the headers. */
#define FIELD(type, cs, member) \
    fprintf(out, "        [FieldOffset(%zu)] public %s %s;\n", offsetof(type, member), cs, #member)
static void structs(void)
{
    fprintf(out, "    // The C structs the binding passes or reads, laid out by offsetof and\n"
                 "    // sizeof from kui's headers (kui/kui.h, gfx/gfx.h). Field names are C's.\n");
    fprintf(out, "    [StructLayout(LayoutKind.Explicit, Size = %zu)]\n", sizeof(struct kui_attr));
    fprintf(out, "    internal unsafe struct KuiAttr\n    {\n");
    FIELD(struct kui_attr, "byte*", name);
    FIELD(struct kui_attr, "byte*", value);
    fprintf(out, "    }\n\n");

    fprintf(out, "    [StructLayout(LayoutKind.Explicit, Size = %zu)]\n", sizeof(struct kui_range));
    fprintf(out, "    internal struct KuiRange\n    {\n");
    FIELD(struct kui_range, "uint", first);
    FIELD(struct kui_range, "uint", count);
    fprintf(out, "    }\n\n");

    fprintf(out, "    [StructLayout(LayoutKind.Explicit, Size = %zu)]\n", sizeof(struct kui_element_out));
    fprintf(out, "    internal struct KuiElementOut\n    {\n");
    FIELD(struct kui_element_out, "ulong", id);
    FIELD(struct kui_element_out, "KuiRange", range);
    fprintf(out, "    }\n\n");

    fprintf(out, "    [StructLayout(LayoutKind.Explicit, Size = %zu)]\n", sizeof(struct kui_app_def));
    fprintf(out, "    internal unsafe struct KuiAppDef\n    {\n");
    FIELD(struct kui_app_def, "uint", size);
    FIELD(struct kui_app_def, "byte*", title);
    FIELD(struct kui_app_def, "byte*", icon);
    FIELD(struct kui_app_def, "int", width);
    FIELD(struct kui_app_def, "int", height);
    FIELD(struct kui_app_def, "byte", resizable);
    FIELD(struct kui_app_def, "void*", state);
    FIELD(struct kui_app_def, "nuint", state_size);
    FIELD(struct kui_app_def, "delegate* unmanaged<void*, void*, void*, void>", view);
    FIELD(struct kui_app_def, "delegate* unmanaged<void*, void*, KuiMsg*, void*, void>", update);
    FIELD(struct kui_app_def, "void*", user);
    FIELD(struct kui_app_def, "uint", close_msg);
    FIELD(struct kui_app_def, "void*", theme);
    FIELD(struct kui_app_def, "uint", scale);
    FIELD(struct kui_app_def, "uint", keys_msg);
    fprintf(out, "    }\n\n");

    fprintf(out, "    [StructLayout(LayoutKind.Explicit, Size = %zu)]\n", sizeof(struct kui_msg));
    fprintf(out, "    internal unsafe struct KuiMsg\n    {\n");
    FIELD(struct kui_msg, "uint", size);
    FIELD(struct kui_msg, "uint", msg);
    FIELD(struct kui_msg, "ulong", element);
    FIELD(struct kui_msg, "uint", source);
    FIELD(struct kui_msg, "uint", agent);
    FIELD(struct kui_msg, "long", value);
    FIELD(struct kui_msg, "uint", what);
    FIELD(struct kui_msg, "byte*", text);
    FIELD(struct kui_msg, "uint", text_len);
    FIELD(struct kui_msg, "int", x);
    FIELD(struct kui_msg, "int", y);
    FIELD(struct kui_msg, "long", last);
    fprintf(out, "    }\n\n");

    fprintf(out, "    [StructLayout(LayoutKind.Explicit, Size = %zu)]\n", sizeof(struct kui_event));
    fprintf(out, "    internal unsafe struct KuiEvent\n    {\n");
    FIELD(struct kui_event, "uint", size);
    FIELD(struct kui_event, "uint", kind);
    fprintf(out, "    }\n\n");

    fprintf(out, "    [StructLayout(LayoutKind.Explicit, Size = %zu)]\n", sizeof(struct gfx_surface));
    fprintf(out, "    internal unsafe struct GfxSurface\n    {\n");
    FIELD(struct gfx_surface, "uint*", pixels);
    FIELD(struct gfx_surface, "int", width);
    FIELD(struct gfx_surface, "int", height);
    FIELD(struct gfx_surface, "int", stride);
    fprintf(out, "    }\n\n");
}

static void constants(void)
{
    fprintf(out, "    // kui's constants the binding uses (kui/kui.h).\n");
    fprintf(out, "    internal static class K\n    {\n");
#define C(name) fprintf(out, "        public const int %s = %d;\n", #name, (int)(name))
    C(KUI_VERSION);
    C(KUI_VERSION_MINOR);
    C(KUI_ELEMENT_LEAF);
    C(KUI_ELEMENT_OPEN);
    C(KUI_ELEMENT_SHUT);
    C(KUI_ELEMENT_ATTRS);
    C(KUI_UNDO_STATES_MAX);
    C(KUI_ACT_PRESS);
    C(KUI_ACT_FOCUS);
    C(KUI_SOURCE_PERSON);
    C(KUI_SOURCE_PROGRAM);
    C(KUI_SOURCE_AGENT);
    C(KUI_WHAT_PRESS);
    C(KUI_WHAT_ACTIVATE);
    C(KUI_WHAT_CLOSE);
    C(KUI_WHAT_KEY);
    C(KUI_WHAT_TEXT);
    C(EINVAL);
    C(ENOENT);
    C(EPERM);
    C(EBUSY);
    C(E2BIG);
    C(ENOMEM);
    C(ENOSPC);
#undef C
    fprintf(out, "    }\n\n");
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: kui_cs_binding OUT.cs\n");
        return 2;
    }
    out = fopen(argv[1], "w");
    if (out == NULL) {
        perror(argv[1]);
        return 1;
    }
    uint32_t count = 0;
    const struct kui_cat_element *all = kui_catalog(&count);
    props = kui_catalog_props(&prop_count);
    if (all == NULL || count == 0 || props == NULL || prop_count == 0) {
        fprintf(stderr, "kui_cs_binding: the catalogue is empty\n");
        return 1;
    }

    fprintf(out,
            "// <auto-generated>\n"
            "// Kui.g.cs - the generated half of Kovalen UI's C# binding (docs/CSHARP.md\n"
            "// section 7). Written by tools/kui_cs_binding.c from kui's catalogue and\n"
            "// headers (`make kui-cs-binding`); never edited by hand. The host check\n"
            "// (`make kui-cs-binding-test`) fails when this file differs from what the\n"
            "// generator writes, so the binding always matches the catalogue.\n"
            "// kui %d.%d: %u elements (%u offered to a binding), %u properties.\n"
            "// </auto-generated>\n",
            KUI_VERSION, KUI_VERSION_MINOR, (unsigned)count, 0u, (unsigned)prop_count);
    fprintf(out, "#nullable enable\n"
                 "using System.Runtime.InteropServices;\n\n"
                 "namespace Kovalen.Kui\n{\n");
    structs();
    constants();

    /* The choices of each CHOICE property but "variant", one enum each. */
    for (uint32_t i = 0; i < prop_count; i++) {
        const struct kui_cat_prop *p = &props[i];
        if (p->type != KUI_CAT_CHOICE || strcmp(p->name, "variant") == 0 || p->choices == NULL)
            continue;
        char name[80];
        pascal(name, sizeof name, p->name);
        choice_enum(name, p->choices, p->summary);
    }
    /* Each offered element's variants. */
    int variant = prop_index("variant");
    for (uint32_t i = 0; i < count; i++) {
        const struct kui_cat_element *e = &all[i];
        if (!offered(e) || e->variants == NULL || variant < 0 ||
            !kui_catalog_has(e, (uint32_t)variant))
            continue;
        char name[96], el[80];
        pascal(el, sizeof el, e->name);
        snprintf(name, sizeof name, "%sVariant", el);
        char summary[160];
        snprintf(summary, sizeof summary, "The variants of %s.", e->name);
        choice_enum(name, e->variants, summary);
    }

    /* The catalogue as data: every element's name, and whether the binding
     * offers it (for an inspector, and for the self-check below). */
    unsigned offered_count = 0;
    fprintf(out, "    /// <summary>kui's catalogue as this binding was generated from it.</summary>\n");
    fprintf(out, "    public static class KuiCatalog\n    {\n");
    fprintf(out, "        public const int Version = %d;\n        public const int VersionMinor = %d;\n",
            KUI_VERSION, KUI_VERSION_MINOR);
    fprintf(out, "        /// <summary>The elements this binding describes, by their catalogue names.</summary>\n");
    fprintf(out, "        public static readonly string[] Offered =\n        {\n");
    for (uint32_t i = 0; i < count; i++)
        if (offered(&all[i])) {
            fputs("            ", out);
            literal(all[i].name);
            fputs(",\n", out);
            offered_count++;
        }
    fprintf(out, "        };\n");
    fprintf(out, "        /// <summary>The elements a binding can't describe yet (they need the program's own code: K489).</summary>\n");
    fprintf(out, "        public static readonly string[] NotOffered =\n        {\n");
    for (uint32_t i = 0; i < count; i++)
        if (!offered(&all[i])) {
            fputs("            ", out);
            literal(all[i].name);
            fputs(",\n", out);
        }
    fprintf(out, "        };\n    }\n\n");

    /* One props struct per offered element. */
    for (uint32_t i = 0; i < count; i++) {
        const struct kui_cat_element *e = &all[i];
        if (!offered(e))
            continue;
        char el[80];
        pascal(el, sizeof el, e->name);
        char summary[300];
        snprintf(summary, sizeof summary, "The properties of %s: %s", e->name,
                 e->summary != NULL ? e->summary : "");
        doc("    ", summary);
        fprintf(out, "    public struct %sProps\n    {\n", el);
        for (uint32_t k = 0; k < prop_count; k++) {
            const struct kui_cat_prop *p = &props[k];
            if (!kui_catalog_has(e, k) || (p->flags & KUI_CAT_PART))
                continue;
            if (strcmp(p->name, "text") == 0 && e->content == KUI_CAT_LABEL)
                continue;               /* the method's first argument */
            char field[80], type[96];
            pascal(field, sizeof field, p->name);
            if (strcmp(p->name, "msg") == 0) {
                doc("        ", "The message's name (the program's update gets it as Message.Name).");
                fprintf(out, "        public string? Msg;\n");
                continue;
            }
            prop_type(e, p, type, sizeof type);
            doc("        ", p->summary);
            fprintf(out, "        public %s %s;\n", type, field);
        }
        fprintf(out, "\n        internal readonly void Write(ref AttrWriter w)\n        {\n");
        for (uint32_t k = 0; k < prop_count; k++) {
            const struct kui_cat_prop *p = &props[k];
            if (!kui_catalog_has(e, k) || (p->flags & KUI_CAT_PART) || strcmp(p->name, "msg") == 0)
                continue;
            if (strcmp(p->name, "text") == 0 && e->content == KUI_CAT_LABEL)
                continue;
            char field[80];
            pascal(field, sizeof field, p->name);
            prop_write(p, field);
        }
        fprintf(out, "        }\n\n");
        int has_msg = prop_index("msg") >= 0 && kui_catalog_has(e, (uint32_t)prop_index("msg"));
        fprintf(out, "        internal readonly string? MessageName => %s;\n    }\n\n",
                has_msg ? "Msg" : "null");
    }

    /* The Ui's methods: one per offered element. */
    fprintf(out, "    public sealed partial class Ui\n    {\n");
    for (uint32_t i = 0; i < count; i++) {
        const struct kui_cat_element *e = &all[i];
        if (!offered(e))
            continue;
        char el[80];
        pascal(el, sizeof el, e->name);
        doc("        ", e->summary);
        fputs("        public ElementId ", out);
        fputs(el, out);
        fputs("(", out);
        if (e->content == KUI_CAT_LABEL)
            fputs("string text, ", out);
        fprintf(out, "in %sProps props = default", el);
        if (e->kind == KUI_LIST)
            fputs(", System.Action<int>? items = null", out);
        else if (e->content == KUI_CAT_CHILDREN)
            fputs(", System.Action? content = null", out);
        fputs(")\n        {\n", out);
        fputs("            var w = Begin();\n", out);
        if (e->content == KUI_CAT_LABEL)
            fputs("            w.Text(\"text\"u8, text);\n", out);
        fputs("            props.Write(ref w);\n", out);
        fputs("            return Describe(", out);
        literal(e->name);
        fprintf(out, "u8, ref w, props.MessageName, %s);\n        }\n\n",
                e->kind == KUI_LIST ? "null, items" :
                e->content == KUI_CAT_CHILDREN ? "content, null" : "null, null");
    }
    /* The self-check: every method once, empty (kui must accept each). */
    fprintf(out, "        /// <summary>Describes every element the binding offers once, with no\n"
                 "        /// properties, inside a column: kui must accept each (the self-tests call\n"
                 "        /// it). Returns how many were described.</summary>\n");
    fprintf(out, "        public int DescribeEveryElement()\n        {\n            int n = 0;\n"
                 "            Column(new ColumnProps { Key = \"every-element\" }, () =>\n            {\n");
    for (uint32_t i = 0; i < count; i++) {
        const struct kui_cat_element *e = &all[i];
        if (!offered(e))
            continue;
        char el[80];
        pascal(el, sizeof el, e->name);
        if (e->kind == KUI_ITEM || e->kind == KUI_CELL)
            continue;                   /* only inside a list (below) */
        if (e->kind == KUI_LIST)
            fprintf(out, "                %s(new %sProps { Count = 1 }, items: i => { Item(new ItemProps { Value = i }, () => "
                         "{ Cell(new CellProps()); n += 2; }); });\n", el, el);
        else if (e->content == KUI_CAT_LABEL)
            fprintf(out, "                %s(\"%s\");\n", el, e->name);
        else
            fprintf(out, "                %s();\n", el);
        fprintf(out, "                n++;\n");
    }
    fprintf(out, "            });\n            return n;\n        }\n    }\n}\n");
    if (fclose(out) != 0) {
        perror(argv[1]);
        return 1;
    }
    /* The element count line was written before the count was known: fix
     * it now (the file is small). */
    FILE *f = fopen(argv[1], "r+");
    if (f == NULL) {
        perror(argv[1]);
        return 1;
    }
    char head[1024];
    size_t got = fread(head, 1, sizeof head - 1, f);
    head[got] = '\0';
    char *at = strstr(head, " (0 offered");
    if (at == NULL) {
        fprintf(stderr, "kui_cs_binding: header line not found\n");
        fclose(f);
        return 1;
    }
    char fixed[32];
    int len = snprintf(fixed, sizeof fixed, " (%u offered", offered_count);
    if (len != (int)strlen(" (0 offered")) {
        /* Not the same width: rewrite the whole file with the number. */
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        char *all_text = malloc((size_t)size + 1);
        if (all_text == NULL) {
            fclose(f);
            return 1;
        }
        fseek(f, 0, SEEK_SET);
        if (fread(all_text, 1, (size_t)size, f) != (size_t)size) {
            free(all_text);
            fclose(f);
            return 1;
        }
        all_text[size] = '\0';
        fclose(f);
        char *mark = strstr(all_text, " (0 offered");
        f = fopen(argv[1], "w");
        if (f == NULL || mark == NULL) {
            free(all_text);
            return 1;
        }
        fwrite(all_text, 1, (size_t)(mark - all_text), f);
        fputs(fixed, f);
        fputs(mark + strlen(" (0 offered"), f);
        free(all_text);
        return fclose(f) == 0 ? 0 : 1;
    }
    fseek(f, (long)(at - head), SEEK_SET);
    fputs(fixed, f);
    return fclose(f) == 0 ? 0 : 1;
}
