/*
 * wordcraft_test.c - WordCraft's command line on Kovalen (docs/RUST.md
 * section 9, PLAN.md "Rust step 3").
 *
 * wordcraft-cli is WordCraft's (github.com/storytold/wordcraft) document
 * engine behind a command line, built from its own sources, unchanged, for
 * Rust's x86_64-unknown-linux-musl target on Kovalen's musl, as an app of
 * Kovalen-apps (wordcraft/wordcraft.mk): about 340 crates of real Rust - XML and ZIP
 * reading, text shaping, page layout, a PDF writer, a rasteriser and a PNG
 * encoder. These tests run it as a user would:
 *
 *   - a Markdown file the test writes becomes a Word file (.docx), made by
 *     WordCraft itself, so no outside document is needed;
 *   - that .docx gives back its text, its facts (`info`) and its structure
 *     (`inspect`);
 *   - it becomes a PDF (checked here: the header, the cross-reference
 *     table it points to, the end marker, and as many pages as `info`
 *     counts) and a PNG of its first page (the signature, the size of an
 *     A4 page, and the same picture every run: its hash);
 *   - broken files (empty, garbage, a .docx cut in half, a ZIP whose
 *     directory lies) are refused with exit code 1 and a message, in
 *     bounded time, never a crash or a hang.
 *
 * Each run's standard output and error go to files the test reads. The
 * environment is fixed (WORDCRAFT_REGION=en-GB: A4 paper whatever the
 * locale), so the output is the same on every run. With the host disk
 * there, the page's PNG is saved in "Kovalen Golden" for a person to see
 * (tests/run-tests.sh copies it to build/golden/). Times and the largest
 * memory the program had promised are printed for docs/RUST.md section 9.
 *
 * The program (74 MB) is on no image: it is an installed app. Each test
 * installs wordcraft.kapp from the host disk (test/app_install.h) the
 * owner's way - unpacked, made root's, hashed - runs `wordcraft-cli` by
 * its name as an installed app (the hash rule checks its 74 MB at its
 * first start: the time is printed, docs/RUST.md section 9.3), and
 * uninstalls it, so no test leaves it behind for the next. Kovalen-apps'
 * `make test-wordcraft` puts the package there (TEST_KAPPS, then
 * KTEST=wordcraft_cli). Without it the tests say so and pass, as every
 * app's test does - unless the command line asks for them (ktest=
 * wordcraft...): then a missing package fails every test.
 */
#include "test/ktest.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "proc/environment.h"
#include "boot/boot_info.h"
#include "fs/vfs.h"
#include "fs/tree.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "lib/format.h"
#include "lib/blake2b.h"
#include "test/app_install.h"
#include "security/apps.h"

#define WC          "wordcraft-cli"     /* the app's name and program */
#define WC_KAPP     "wordcraft.kapp"
#define WC_DIR      "/tmp/wordcraft-test"
#define WC_MD       WC_DIR "/sample.md"
#define WC_DOCX     WC_DIR "/sample.docx"
#define WC_PDF      WC_DIR "/sample.pdf"
#define WC_PNG      WC_DIR "/page1.png"
#define WC_OUT      WC_DIR "/stdout.txt"
#define WC_ERR      WC_DIR "/stderr.txt"
#define WC_OUT_MAX  (1u << 20)          /* what a run may print            */
#define WC_FILE_MAX (16u << 20)         /* a PDF or PNG it writes          */
#define GOLDEN_FOLDER "/disk/Kovalen Golden"
/* The long paragraphs that push the sample onto more pages. */
#define WC_PARAGRAPHS 60

/* The package on the host disk, into path (FILE_PATH_MAX)? Not there (no
 * TEST_KAPPS): a SKIP (ktest_app_kapp), and the test has nothing to do. Asked for by the
 * command line (ktest=wordcraft...) and missing: a failure. */
static bool wc_package(struct ktest_context *ktest_ctx, char *path)
{
    if (ktest_app_kapp(ktest_ctx, WC_KAPP, path))
        return true;
    char only[160] = "";
    ktest_option_value(boot_info()->cmdline, "ktest", only, sizeof only);
    if (strstr(only, "wordcraft") != NULL) {
        kprintf("    the tests were asked for, but " WC_KAPP " is not on the host disk\n");
        ktest_fail(ktest_ctx, __FILE__, __LINE__, WC_KAPP " is missing (TEST_KAPPS)");
    }
    return false;
}

/* The test's apps folder with wordcraft-cli installed in it: true, or the
 * failure reported (and nothing left set up). The install time and whether
 * the first start hashed the program go to the log. */
static bool wc_install(struct ktest_context *ktest_ctx, struct ktest_app_env *env)
{
    char path[FILE_PATH_MAX];
    if (!wc_package(ktest_ctx, path))
        return false;
    int err = ktest_app_setup(env);
    if (err != 0) {
        ktest_fail(ktest_ctx, __FILE__, __LINE__, "no apps folder for the test: %d", err);
        return false;
    }
    uint64_t start = timer_uptime_ms();
    int code = ktest_app_install(path);
    if (code != 0) {
        ktest_app_teardown(env);
        ktest_fail(ktest_ctx, __FILE__, __LINE__, "install " WC_KAPP ": exit %d", code);
        return false;
    }
    kprintf("    " WC_KAPP " installed in %lu ms\n", (unsigned long)(timer_uptime_ms() - start));
    return true;
}

static void wc_uninstall(struct ktest_context *ktest_ctx, struct ktest_app_env *env)
{
    int code = ktest_app_uninstall(WC);
    ktest_app_teardown(env);
    if (code != 0)
        ktest_fail(ktest_ctx, __FILE__, __LINE__, "uninstall " WC ": exit %d", code);
    /* The runs' folder too: no test leaves anything in /tmp (K654). */
    int err = tree_delete(WC_DIR, NULL);
    if (err != 0 && err != -ENOENT)
        ktest_fail(ktest_ctx, __FILE__, __LINE__, "delete " WC_DIR ": %d", err);
}

/* A WordCraft test: its body runs with the app installed, and the app is
 * uninstalled after it whatever the body's checks said (a failed KCHECK
 * returns from the body only). */
#define WORDCRAFT_TEST(name)                                                  \
    static void name##_body(struct ktest_context *ktest_ctx);                 \
    KTEST(name)                                                               \
    {                                                                         \
        struct ktest_app_env env;                                             \
        if (!wc_install(ktest_ctx, &env))                                     \
            return;                                                           \
        name##_body(ktest_ctx);                                               \
        wc_uninstall(ktest_ctx, &env);                                        \
    }                                                                         \
    static void name##_body(__attribute__((unused)) struct ktest_context *ktest_ctx)

/* What a run said and how it ended. */
struct wc_run {
    int      code;                  /* exit code, EXIT_SIGNALED(n), < 0 not run */
    char    *out, *err;             /* NUL-terminated (kfree); NULL if none */
    size_t   out_size, err_size;
    uint64_t ms;                    /* from spawn to exit              */
    size_t   peak_pages;            /* the most it had promised at once */
    size_t   peak_resident;         /* the most private pages in RAM    */
};

/* The environment: fixed, so every run sees the same (paper from the
 * region, not the locale). HOME is the test's folder: nothing is kept. */
static char wc_env_block[] =
    "PATH=/bin\0HOME=" WC_DIR "\0LANG=C.UTF-8\0WORDCRAFT_REGION=en-GB\0";

/* The test's folder, open to the user the program runs as. */
static int ensure_dir(void)
{
    int err = vfs_mkdir(WC_DIR);
    if (err == -EEXIST)
        err = 0;
    if (err == 0)
        err = vfs_chmod(WC_DIR, 0777);
    return err;
}

static char *read_text(const char *path, size_t *size_out)
{
    void *data = NULL;
    size_t size = 0;
    *size_out = 0;
    if (vfs_read_whole(path, WC_OUT_MAX, &data, &size) != 0)
        return NULL;
    char *text = kmalloc(size + 1);
    if (text != NULL) {
        memcpy(text, data, size);
        text[size] = '\0';
        *size_out = size;
    }
    kfree(data);
    return text;
}

/* Run wordcraft-cli with argv (argv[0] is WC) as a user, for at most
 * `seconds`; a run that takes longer is killed (code -ETIMEDOUT). Its
 * promised memory is sampled every 10 ms for the peak. */
static struct wc_run run_wc(const char *const *argv, size_t argc, uint32_t seconds)
{
    struct wc_run r = { .code = -EIO };
    struct vfs_file *out = NULL, *err_file = NULL;
    int err = ensure_dir();
    if (err == 0)
        err = vfs_open(WC_OUT, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &out);
    if (err == 0)
        err = vfs_open(WC_ERR, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &err_file);
    if (err < 0) {
        if (out != NULL)
            vfs_close(out);
        r.code = err;
        return r;
    }
    struct spawn_std std = { 0 };
    std.object[1] = &out->object;
    std.object[2] = &err_file->object;
    std.rights[1] = RIGHT_WRITE;
    std.rights[2] = RIGHT_WRITE;
    struct spawn_env env = { .block = wc_env_block, .size = sizeof wc_env_block - 1, .count = 4 };
    struct cred user = CRED_USER;
    struct process *p = NULL;
    uint64_t start = timer_uptime_ms();
    err = process_spawn_env(argv[0], argv, argc, NULL, "/", 0, &user, &std, &env, &p);
    vfs_close(out);
    vfs_close(err_file);
    if (err < 0) {
        r.code = err;
        return r;
    }
    uint64_t end_ms = start + (uint64_t)seconds * 1000;
    int code = 0;
    for (;;) {
        /* Read without memory_lock: a sample for a measurement, a word
         * read whole, never used for a decision. */
        size_t now = __atomic_load_n(&p->committed_pages, __ATOMIC_RELAXED);
        size_t resident = __atomic_load_n(&p->private_pages, __ATOMIC_RELAXED);
        if (now > r.peak_pages)
            r.peak_pages = now;
        if (resident > r.peak_resident)
            r.peak_resident = resident;
        if (process_wait(p, &code, false, timer_deadline_ms(10)) == 0)
            break;
        if (timer_uptime_ms() >= end_ms) {
            process_kill(p);
            process_wait(p, &code, false, WAIT_FOREVER);
            code = -ETIMEDOUT;
            break;
        }
    }
    r.ms = timer_uptime_ms() - start;
    process_release(p);
    r.code = code;
    r.out = read_text(WC_OUT, &r.out_size);
    r.err = read_text(WC_ERR, &r.err_size);
    vfs_unlink(WC_OUT);
    vfs_unlink(WC_ERR);
    return r;
}

static void wc_free(struct wc_run *r)
{
    kfree(r->out);
    kfree(r->err);
    r->out = r->err = NULL;
}

static bool said(const char *text, const char *words)
{
    return text != NULL && strstr(text, words) != NULL;
}

/* Print what a run said (a failure's evidence), in pieces the log keeps. */
static void show_text(const char *label, const char *text, size_t size)
{
    kprintf("  %s:\n", label);
    if (text == NULL) {
        kprintf("    (nothing)\n");
        return;
    }
    size_t shown = size > 8192 ? 8192 : size;
    for (size_t at = 0; at < shown; at += 512)
        kprintf("%.*s", (int)(shown - at < 512 ? shown - at : 512), text + at);
    kprintf("%s\n", shown < size ? "\n    (cut)" : "");
}

static void show(const char *what, const struct wc_run *r)
{
    kprintf("wordcraft-cli %s: exit %d after %lu ms\n", what, r->code, (unsigned long)r->ms);
    show_text("stdout", r->out, r->out_size);
    show_text("stderr", r->err, r->err_size);
}

/* The sample, in Markdown: a title, sections, a list, emphasis, a table,
 * then long numbered paragraphs (several pages of them). */
static int write_sample(void)
{
    size_t cap = 64u << 10, used = 0;
    char *md = kmalloc(cap);
    if (md == NULL)
        return -ENOMEM;
#define ADD(...) (used += (size_t)ksnprintf(md + used, cap - used, __VA_ARGS__))
    ADD("# Kovalen and WordCraft\n\n");
    ADD("This document was written by Kovalen's kernel test and turned into a Word "
        "file by WordCraft, a Rust program, running on Kovalen.\n\n");
    ADD("## What it shows\n\n");
    ADD("- Rust's standard library on Kovalen's musl\n");
    ADD("- A document engine with **bold** and *italic* text\n");
    ADD("- Pages laid out and drawn by Rust code on the processor\n\n");
    ADD("## A small table\n\n");
    ADD("| Part | Language |\n|---|---|\n| Kernel | C |\n| WordCraft | Rust |\n\n");
    ADD("## Many paragraphs\n\n");
    for (int i = 1; i <= WC_PARAGRAPHS; i++)
        ADD("Paragraph %d. A covalent bond is a pair of electrons shared by two atoms; "
            "the name Kovalen comes from it, a partnership between people and machines "
            "that holds because each side gives something.\n\n", i);
    ADD("The end of the sample.\n");
#undef ADD
    int err = used < cap - 1 ? 0 : -E2BIG;
    if (err == 0)
        err = ensure_dir();
    if (err == 0)
        err = vfs_save_atomic(WC_MD, md, used, 0644);
    kfree(md);
    return err;
}

static bool docx_ready(void)
{
    struct file_info info;
    return vfs_stat(WC_DOCX, &info) == 0 && info.size > 0;
}

/* The sample as a .docx, made by WordCraft from the Markdown (once);
 * the caller checks docx_ready() (a KCHECK here only ends this). */
static void make_docx_once(struct ktest_context *ktest_ctx)
{
    if (docx_ready())
        return;
    KCHECK_EQ(write_sample(), 0);
    const char *argv[] = { WC, "convert", WC_MD, WC_DOCX };
    struct wc_run r = run_wc(argv, 4, 300);
    if (r.code != 0 || !said(r.out, "wrote "))
        show("convert sample.md sample.docx", &r);
    bool ok = r.code == 0 && said(r.out, "wrote ");
    kprintf("    wordcraft-cli: Markdown to .docx in %lu ms\n", (unsigned long)r.ms);
    wc_free(&r);
    KCHECK(ok);
}

#define make_docx(ctx) (make_docx_once(ctx), docx_ready())

/* Read a file wordcraft-cli wrote (at most WC_FILE_MAX). */
static void *read_file(const char *path, size_t *size)
{
    void *data = NULL;
    *size = 0;
    if (vfs_read_whole(path, WC_FILE_MAX, &data, size) != 0)
        return NULL;
    return data;
}

static bool has_bytes(const void *data, size_t size, const char *what)
{
    size_t n = strlen(what);
    const uint8_t *d = data;
    for (size_t i = 0; n <= size && i + n <= size; i++)
        if (d[i] == (uint8_t)what[0] && memcmp(d + i, what, n) == 0)
            return true;
    return false;
}

WORDCRAFT_TEST(wordcraft_cli_turns_markdown_into_a_word_file)
{
    vfs_unlink(WC_DOCX);
    KCHECK(make_docx(ktest_ctx));
    size_t size;
    uint8_t *docx = read_file(WC_DOCX, &size);
    KCHECK(docx != NULL);
    /* A ZIP (a local file header first) holding Word's main part. */
    KCHECK(size > 1000);
    KCHECK(memcmp(docx, "PK\x03\x04", 4) == 0);
    KCHECK(has_bytes(docx, size, "word/document.xml"));
    KCHECK(has_bytes(docx, size, "[Content_Types].xml"));
    kprintf("    sample.docx: %lu bytes\n", (unsigned long)size);
    kfree(docx);
}

WORDCRAFT_TEST(wordcraft_cli_reads_the_text_of_a_word_file)
{
    KCHECK(make_docx(ktest_ctx));
    const char *argv[] = { WC, "text", WC_DOCX };
    struct wc_run r = run_wc(argv, 3, 300);
    static const char *const lines[] = {
        "Kovalen and WordCraft\n",
        "This document was written by Kovalen's kernel test and turned into a Word "
            "file by WordCraft, a Rust program, running on Kovalen.\n",
        "Rust's standard library on Kovalen's musl\n",
        "A document engine with bold and italic text\n",
        "WordCraft",
        "Rust",
        "Paragraph 1. A covalent bond",
        "Paragraph 60. A covalent bond is a pair of electrons shared by two atoms; "
            "the name Kovalen comes from it, a partnership between people and machines "
            "that holds because each side gives something.\n",
        "The end of the sample.\n",
    };
    bool ok = r.code == 0;
    for (size_t i = 0; i < sizeof lines / sizeof lines[0]; i++)
        ok = ok && said(r.out, lines[i]);
    if (!ok)
        show("text", &r);
    KCHECK_EQ(r.code, 0);
    for (size_t i = 0; i < sizeof lines / sizeof lines[0]; i++)
        KCHECK(said(r.out, lines[i]));
    /* No Markdown left over: the marks became formatting. */
    KCHECK(!said(r.out, "**"));
    KCHECK(!said(r.out, "## "));
    kprintf("    wordcraft-cli text: %lu ms\n", (unsigned long)r.ms);
    wc_free(&r);
}

/* The number after `"key": ` in JSON text, or -1. */
static long json_number(const char *text, const char *key)
{
    char pattern[64];
    ksnprintf(pattern, sizeof pattern, "\"%s\": ", key);
    const char *at = text != NULL ? strstr(text, pattern) : NULL;
    if (at == NULL)
        return -1;
    at += strlen(pattern);
    if (*at < '0' || *at > '9')
        return -1;
    long n = 0;
    while (*at >= '0' && *at <= '9' && n < 1000000000)
        n = n * 10 + (*at++ - '0');
    return n;
}

/* `info`'s page count, or -1. */
static long sample_pages(void)
{
    const char *argv[] = { WC, "info", WC_DOCX };
    struct wc_run r = run_wc(argv, 3, 300);
    long pages = r.code == 0 ? json_number(r.out, "pages") : -1;
    if (pages < 0)
        show("info", &r);
    wc_free(&r);
    return pages;
}

WORDCRAFT_TEST(wordcraft_cli_says_what_a_word_file_holds)
{
    KCHECK(make_docx(ktest_ctx));
    const char *argv[] = { WC, "info", WC_DOCX };
    struct wc_run r = run_wc(argv, 3, 300);
    long pages = json_number(r.out, "pages");
    long words = json_number(r.out, "words");
    long paragraphs = json_number(r.out, "paragraphs");
    if (r.code != 0 || pages < 2 || words < 1000 || paragraphs < WC_PARAGRAPHS)
        show("info", &r);
    KCHECK_EQ(r.code, 0);
    KCHECK(r.out != NULL && r.out[0] == '{');
    /* 60 paragraphs of 30 words and the rest: more than one page. */
    KCHECK(pages >= 2 && pages <= 20);
    KCHECK(words >= 1000);
    KCHECK(paragraphs >= WC_PARAGRAPHS);
    kprintf("    info: %ld pages, %ld words, %ld paragraphs (%lu ms)\n", pages, words,
            paragraphs, (unsigned long)r.ms);
    wc_free(&r);

    const char *inspect[] = { WC, "inspect", WC_DOCX };
    r = run_wc(inspect, 3, 300);
    bool ok = r.code == 0 && r.out != NULL && r.out[0] == '{' &&
              said(r.out, "Kovalen and WordCraft") && said(r.out, "The end of the sample.");
    if (!ok)
        show("inspect", &r);
    KCHECK_EQ(r.code, 0);
    KCHECK(ok);
    kprintf("    inspect: %lu bytes of JSON (%lu ms)\n", (unsigned long)r.out_size,
            (unsigned long)r.ms);
    wc_free(&r);
}

/* Count `/Type /Page` (or `/Type/Page`) not followed by `s`. */
static long pdf_pages(const uint8_t *pdf, size_t size)
{
    long n = 0;
    for (size_t i = 0; i + 10 < size; i++) {
        if (pdf[i] != '/' || memcmp(pdf + i, "/Type", 5) != 0)
            continue;
        size_t j = i + 5;
        while (j < size && (pdf[j] == ' ' || pdf[j] == '\n' || pdf[j] == '\r'))
            j++;
        if (j + 5 <= size && memcmp(pdf + j, "/Page", 5) == 0 &&
            (j + 5 == size || pdf[j + 5] != 's'))
            n++;
    }
    return n;
}

/* The offset after the last "startxref", or -1. */
static long pdf_startxref(const uint8_t *pdf, size_t size)
{
    for (size_t i = size >= 9 ? size - 9 : 0; i-- > 0;) {
        if (memcmp(pdf + i, "startxref", 9) != 0)
            continue;
        size_t j = i + 9;
        while (j < size && (pdf[j] == '\n' || pdf[j] == '\r' || pdf[j] == ' '))
            j++;
        long n = 0;
        bool digits = false;
        while (j < size && pdf[j] >= '0' && pdf[j] <= '9' && n < (1l << 40)) {
            n = n * 10 + (pdf[j++] - '0');
            digits = true;
        }
        return digits ? n : -1;
    }
    return -1;
}

WORDCRAFT_TEST(wordcraft_cli_writes_a_pdf)
{
    KCHECK(make_docx(ktest_ctx));
    long pages = sample_pages();
    KCHECK(pages >= 2);
    vfs_unlink(WC_PDF);
    const char *argv[] = { WC, "convert", WC_DOCX, WC_PDF };
    struct wc_run r = run_wc(argv, 4, 600);
    if (r.code != 0 || !said(r.out, "wrote "))
        show("convert sample.docx sample.pdf", &r);
    KCHECK_EQ(r.code, 0);
    KCHECK(said(r.out, "wrote "));
    kprintf("    wordcraft-cli: .docx to PDF in %lu ms, at most %lu KiB promised, %lu KiB in RAM\n",
            (unsigned long)r.ms, (unsigned long)(r.peak_pages * 4),
            (unsigned long)(r.peak_resident * 4));
    wc_free(&r);

    size_t size;
    uint8_t *pdf = read_file(WC_PDF, &size);
    KCHECK(pdf != NULL);
    KCHECK(size > 1000);
    /* The header, and the end marker in the last bytes. */
    KCHECK(memcmp(pdf, "%PDF-", 5) == 0);
    KCHECK(pdf[5] >= '1' && pdf[5] <= '2' && pdf[6] == '.');
    bool eof = false;
    for (size_t i = size > 32 ? size - 32 : 0; i + 5 <= size; i++)
        eof = eof || memcmp(pdf + i, "%%EOF", 5) == 0;
    KCHECK(eof);
    /* startxref points at the cross-reference table ("xref") or stream
     * (an object, "N 0 obj"), inside the file. */
    long xref = pdf_startxref(pdf, size);
    KCHECK(xref > 0 && (size_t)xref + 8 < size);
    bool table = memcmp(pdf + xref, "xref", 4) == 0;
    size_t head = size - (size_t)xref < 32 ? size - (size_t)xref : 32;
    bool stream = pdf[xref] >= '1' && pdf[xref] <= '9' && has_bytes(pdf + xref, head, " obj");
    if (!table && !stream)
        kprintf("    startxref %ld points at \"%.16s\"\n", xref, (const char *)pdf + xref);
    KCHECK(table || stream);
    /* As many page objects as WordCraft counts pages. */
    long counted = pdf_pages(pdf, size);
    if (counted != pages)
        kprintf("    the PDF has %ld page objects, info says %ld pages\n", counted, pages);
    KCHECK_EQ(counted, pages);
    kprintf("    sample.pdf: %lu bytes, %ld pages, cross-reference %s\n", (unsigned long)size,
            counted, table ? "table" : "stream");
    kfree(pdf);
}

/* A PNG's width and height from its IHDR, or false. */
static bool png_size(const uint8_t *png, size_t size, uint32_t *w, uint32_t *h)
{
    static const uint8_t signature[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
    if (size < 33 || memcmp(png, signature, 8) != 0 || memcmp(png + 12, "IHDR", 4) != 0)
        return false;
    *w = (uint32_t)png[16] << 24 | (uint32_t)png[17] << 16 | (uint32_t)png[18] << 8 | png[19];
    *h = (uint32_t)png[20] << 24 | (uint32_t)png[21] << 16 | (uint32_t)png[22] << 8 | png[23];
    return true;
}

/*
 * The first page at one pixel per point: an A4 page (595.3 x 841.9
 * points), and the same picture on every run, 1 or 4 processors. The
 * hash is the one this test printed on its first run (23 December 2026,
 * WordCraft c2505f8a); a new WordCraft draws differently and updates it,
 * after a look at build/golden/wordcraft-page1.png.
 */
#define WC_PAGE_BLAKE2B_HEAD "04bf5b8a4e03215b34a4f0adb2c4ec46"

WORDCRAFT_TEST(wordcraft_cli_renders_a_page_as_png)
{
    KCHECK(make_docx(ktest_ctx));
    vfs_unlink(WC_PNG);
    const char *argv[] = { WC, "render", WC_DOCX, WC_PNG, "--page", "1", "--scale", "1" };
    struct wc_run r = run_wc(argv, 8, 600);
    if (r.code != 0)
        show("render", &r);
    KCHECK_EQ(r.code, 0);
    kprintf("    wordcraft-cli: page 1 to PNG in %lu ms, at most %lu KiB promised, %lu KiB in RAM\n",
            (unsigned long)r.ms, (unsigned long)(r.peak_pages * 4),
            (unsigned long)(r.peak_resident * 4));
    wc_free(&r);

    size_t size;
    uint8_t *png = read_file(WC_PNG, &size);
    KCHECK(png != NULL);
    uint32_t w = 0, h = 0;
    KCHECK(png_size(png, size, &w, &h));
    if (!(w >= 595 && w <= 596 && h >= 841 && h <= 842))
        kprintf("    the page is %u x %u pixels\n", w, h);
    KCHECK(w >= 595 && w <= 596);
    KCHECK(h >= 841 && h <= 842);
    KCHECK(has_bytes(png, size, "IEND"));
    uint8_t hash[BLAKE2B_SIZE];
    blake2b(png, size, hash);
    char hex[2 * 16 + 1];
    for (int i = 0; i < 16; i++)
        ksnprintf(hex + 2 * i, 3, "%02x", hash[i]);
    kprintf("    page1.png: %u x %u, %lu bytes, BLAKE2b %s...\n", w, h, (unsigned long)size, hex);
    /* For a person to see (tests/run-tests.sh copies it out). */
    if (vfs_mounted_at("/disk") != NULL) {
        int err = vfs_mkdir(GOLDEN_FOLDER);
        if (err == 0 || err == -EEXIST)
            err = vfs_save_atomic(GOLDEN_FOLDER "/wordcraft-page1.png", png, size, 0644);
        if (err < 0)
            kprintf("    could not save the page in " GOLDEN_FOLDER ": %d\n", err);
    }
    kfree(png);
    /* The same page at two pixels a point, WordCraft's default, only for
     * a person to look at (the hash above is the check); written where
     * the program may write, then saved on the host disk by the kernel. */
    if (vfs_mounted_at("/disk") != NULL) {
        const char *big[] = { WC, "render", WC_DOCX, WC_DIR "/page1-2x.png",
                              "--page", "1", "--scale", "2" };
        r = run_wc(big, 8, 600);
        if (r.code != 0)
            show("render --scale 2", &r);
        KCHECK_EQ(r.code, 0);
        kprintf("    wordcraft-cli: page 1 at scale 2 in %lu ms\n", (unsigned long)r.ms);
        wc_free(&r);
        png = read_file(WC_DIR "/page1-2x.png", &size);
        KCHECK(png != NULL);
        KCHECK(png_size(png, size, &w, &h));
        KCHECK(w >= 1190 && w <= 1192 && h >= 1683 && h <= 1685);
        int err = vfs_save_atomic(GOLDEN_FOLDER "/wordcraft-page1-2x.png", png, size, 0644);
        if (err < 0)
            kprintf("    could not save the page in " GOLDEN_FOLDER ": %d\n", err);
        kfree(png);
        vfs_unlink(WC_DIR "/page1-2x.png");
    }
    if (strcmp(hex, WC_PAGE_BLAKE2B_HEAD) != 0)
        kprintf("    expected BLAKE2b %s...\n", WC_PAGE_BLAKE2B_HEAD);
    KCHECK(strcmp(hex, WC_PAGE_BLAKE2B_HEAD) == 0);
}

/* Write `size` bytes as a file the user's program can read. */
static int put(const char *path, const void *data, size_t size)
{
    return vfs_save_atomic(path, data, size, 0644);
}

WORDCRAFT_TEST(wordcraft_cli_refuses_broken_word_files_cleanly)
{
    KCHECK(make_docx(ktest_ctx));
    size_t size;
    uint8_t *docx = read_file(WC_DOCX, &size);
    KCHECK(docx != NULL);
    KCHECK(size > 64);

    /* Garbage: bytes from a fixed generator (the same every run). */
    uint8_t *garbage = kmalloc(8192);
    KCHECK(garbage != NULL);
    uint32_t x = 0x2545F491u;
    for (size_t i = 0; i < 8192; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        garbage[i] = (uint8_t)x;
    }
    /* A ZIP's end record that names a central directory far past the
     * file's end and 65535 entries. */
    uint8_t liar[22 + 64] = { 0 };
    memcpy(liar, "PK\x03\x04", 4);
    uint8_t *end = liar + 64;
    memcpy(end, "PK\x05\x06", 4);
    end[8] = end[9] = end[10] = end[11] = 0xff;         /* entries          */
    end[12] = 0x00; end[13] = 0x00; end[14] = 0x00; end[15] = 0x40; /* size */
    end[16] = 0x10;                                     /* offset           */
    garbage[0] = 'P';           /* half the garbage looks like a ZIP start */
    garbage[1] = 'K';
    garbage[2] = 3;
    garbage[3] = 4;

    /* The sample with 1 KiB in its first half overwritten: the ZIP's
     * directory at the end is intact, the compressed parts it points at
     * are not. And the sample with its first third gone: a directory
     * whose offsets all point at the wrong bytes. */
    size_t damaged_at = size / 4, damaged = size - damaged_at > 1024 ? 1024 : size - damaged_at;
    uint8_t *broken = kmalloc(size);
    KCHECK(broken != NULL);
    memcpy(broken, docx, size);
    memcpy(broken + damaged_at, garbage + 4096, damaged);

    /* exact: refused (exit 1); otherwise WordCraft may also read what is
     * left (a repair, exit 0) - either is clean. */
    static const struct {
        const char *name, *path;
        bool exact;
    } cases[] = {
        { "an empty file", WC_DIR "/empty.docx", true },
        { "8 KiB of garbage", WC_DIR "/garbage.docx", true },
        { "the sample cut in half", WC_DIR "/half.docx", true },
        { "the sample without its last 100 bytes", WC_DIR "/short.docx", true },
        { "a ZIP whose directory lies", WC_DIR "/liar.docx", true },
        { "the sample with 1 KiB overwritten", WC_DIR "/damaged.docx", false },
        { "the sample without its first third", WC_DIR "/headless.docx", false },
    };
    KCHECK_EQ(put(cases[0].path, "", 0), 0);
    KCHECK_EQ(put(cases[1].path, garbage, 8192), 0);
    KCHECK_EQ(put(cases[2].path, docx, size / 2), 0);
    KCHECK_EQ(put(cases[3].path, docx, size - 100), 0);
    KCHECK_EQ(put(cases[4].path, liar, sizeof liar), 0);
    KCHECK_EQ(put(cases[5].path, broken, size), 0);
    KCHECK_EQ(put(cases[6].path, docx + size / 3, size - size / 3), 0);
    kfree(broken);
    kfree(garbage);
    kfree(docx);

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        static const char *const commands[] = { "text", "pdf" };
        for (size_t c = 0; c < 2; c++) {
            struct wc_run r;
            if (c == 0) {
                const char *argv[] = { WC, "text", cases[i].path };
                r = run_wc(argv, 3, 120);
            } else {
                const char *argv[] = { WC, "convert", cases[i].path, WC_DIR "/broken.pdf" };
                r = run_wc(argv, 4, 120);
            }
            /* Refused: exit 1 (the command failed) with a message saying
             * why, within the time limit, no signal, nothing written. */
            bool refused = r.code == 1 && r.err != NULL && r.err_size > 0;
            bool ok = refused || (!cases[i].exact && r.code == 0);
            if (!ok) {
                kprintf("wordcraft-cli %s on %s:\n", commands[c], cases[i].name);
                show(commands[c], &r);
            } else if (refused) {
                kprintf("    %s, %s: exit 1 in %lu ms: %.*s", cases[i].name, commands[c],
                        (unsigned long)r.ms, (int)(r.err_size > 160 ? 160 : r.err_size), r.err);
                if (r.err_size > 160 || r.err[r.err_size - 1] != '\n')
                    kprintf("\n");
            } else {
                kprintf("    %s, %s: read what was left (exit 0) in %lu ms\n", cases[i].name,
                        commands[c], (unsigned long)r.ms);
            }
            KCHECK(r.code != -ETIMEDOUT);
            KCHECK(ok);
            wc_free(&r);
            struct file_info info;
            if (refused)
                KCHECK(vfs_stat(WC_DIR "/broken.pdf", &info) != 0);    /* nothing written */
            vfs_unlink(WC_DIR "/broken.pdf");
        }
        vfs_unlink(cases[i].path);
    }
    /* And it still works afterwards. */
    const char *argv[] = { WC, "text", WC_DOCX };
    struct wc_run r = run_wc(argv, 3, 300);
    KCHECK_EQ(r.code, 0);
    KCHECK(said(r.out, "The end of the sample."));
    wc_free(&r);
}

/* Usage errors are exit 2 (clap), and --version answers. */
WORDCRAFT_TEST(wordcraft_cli_answers_version_and_usage_errors)
{
    /* Twice: the first start after the install hashes the whole app (the
     * hash rule, security/apps.c), the second is answered by the verdict
     * cache. Both times are printed (docs/RUST.md section 9.3). */
    const char *version[] = { WC, "--version" };
    uint64_t hashes = apps_test_hashes();
    struct wc_run r = run_wc(version, 2, 120);
    if (r.code != 0 || !said(r.out, "wordcraft-cli 0.22.0"))
        show("--version", &r);
    KCHECK_EQ(r.code, 0);
    KCHECK(said(r.out, "wordcraft-cli 0.22.0"));
    uint64_t first_ms = r.ms, first_hashes = apps_test_hashes() - hashes;
    wc_free(&r);
    hashes = apps_test_hashes();
    r = run_wc(version, 2, 120);
    KCHECK_EQ(r.code, 0);
    uint64_t again_hashes = apps_test_hashes() - hashes;
    kprintf("    wordcraft-cli --version: %lu ms the first time (%lu hash of the app), "
            "%lu ms again (%lu)\n", (unsigned long)first_ms, (unsigned long)first_hashes,
            (unsigned long)r.ms, (unsigned long)again_hashes);
    KCHECK_EQ(first_hashes, 1);
    KCHECK_EQ(again_hashes, 0);
    wc_free(&r);
    const char *bad[] = { WC, "convert", "--no-such-option" };
    r = run_wc(bad, 3, 120);
    if (r.code != 2)
        show("a usage error", &r);
    KCHECK_EQ(r.code, 2);
    wc_free(&r);
    const char *missing[] = { WC, "text", WC_DIR "/no-such-file.docx" };
    r = run_wc(missing, 3, 120);
    if (r.code != 1)
        show("a missing file", &r);
    KCHECK_EQ(r.code, 1);
    wc_free(&r);
}
