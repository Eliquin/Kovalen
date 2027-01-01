/*
 * clip - the system clipboard from a terminal (G8d: the kernel shell's
 * `clip`, as a program). The terminal and the desktop share the one
 * clipboard: copy a line in Notepad and `clip` shows it, or the other way
 * round.
 *
 *   clip                show what is on it: the text, or the files
 *   clip TEXT...        put TEXT on it (the words, one space between)
 *   clip < FILE         put what comes in on it (a file, or a pipe:
 *   ls | clip           kosh makes the redirection)
 *   clip > FILE         write all its text into a file (>> adds)
 *   clip clear          empty it
 *
 * The kernel decides who may use it (SYS_CLIPBOARD): the person logged in
 * and root; never an agent (docs/AGENTS.md). On the screen, at most 4 KiB
 * of the text is shown; redirected, all of it is written, byte for byte.
 */
#include "command.h"
#include "lib/safe_name.h"
#include "clipboard.h"

#define SHOWN_MAX 4096          /* bytes of text shown on the screen */

static struct command c = {
    .name = "clip",
    .group = HELP_GROUP_FILES,
    .usage = "clip [TEXT... | clear]   (clip < FILE puts a file on it, clip > FILE saves it)",
    .about = "Shows the clipboard, puts text on it, or empties it.",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

/* A refusal or failure of the clipboard, said plainly. */
static void clipboard_failed(const char *action, int err)
{
    if (err == -EACCES || err == -EPERM)
        command_error(&c, err, "the clipboard is the logged-in person's; this program may "
                               "not %s it", action);
    else if (err == -EFBIG)
        command_error(&c, err, "too big for the clipboard (at most %u MiB of text)",
                      CLIPBOARD_ITEM_LIMIT >> 20);
    else if (err == -EINVAL)
        command_error(&c, err, "that has NUL bytes: it isn't text");
    else if (err == -ENOMEM)
        command_error(&c, err, "not enough memory free for that on the clipboard now");
    else
        command_error(&c, err, "can't %s the clipboard", action);
}

static void put(const char *text, size_t length)
{
    if (c.preview) {
        if (c.json)
            json_uint(&c, "would_put_bytes", length);
        else
            command_print(&c, "Would put %lu byte(s) of text on the clipboard.\n",
                          (unsigned long)length);
        return;
    }
    int err = clipboard_put_text(text, length);
    if (err < 0) {
        clipboard_failed("change", err);
        return;
    }
    if (c.json)
        json_uint(&c, "put_bytes", length);
    else
        command_print(&c, "On the clipboard: %lu byte(s) of text.\n", (unsigned long)length);
}

/* Everything that comes in on handle 0, up to the clipboard's limit. */
static void put_input(void)
{
    size_t capacity = 64 * 1024, used = 0;
    char *text = malloc(capacity);
    if (text == NULL) {
        command_error(&c, -ENOMEM, "out of memory");
        return;
    }
    for (;;) {
        if (used == capacity) {
            if (capacity >= CLIPBOARD_ITEM_LIMIT) {
                clipboard_failed("change", -EFBIG);
                free(text);
                return;
            }
            size_t bigger = capacity * 2 > CLIPBOARD_ITEM_LIMIT ? CLIPBOARD_ITEM_LIMIT + 1
                                                              : capacity * 2;
            char *more = realloc(text, bigger);
            if (more == NULL) {
                command_error(&c, -ENOMEM, "out of memory");
                free(text);
                return;
            }
            text = more;
            capacity = bigger;
        }
        long n = file_read(0, text + used, capacity - used);
        if (n < 0) {
            command_error(&c, (int)n, "can't read what comes in");
            free(text);
            return;
        }
        if (n == 0)
            break;
        used += (size_t)n;
    }
    if (used > CLIPBOARD_ITEM_LIMIT)
        clipboard_failed("change", -EFBIG);
    else
        put(text, used);
    free(text);
}

static void show(void)
{
    struct clipboard_info info;
    int err = clipboard_info(&info);
    if (err < 0) {
        clipboard_failed("read", err);
        return;
    }
    bool redirected = command_output_redirected();
    if (info.formats == 0) {
        if (c.json)
            json_null(&c, "text");
        else if (!redirected)
            command_print(&c, "The clipboard is empty.\n");
        return;
    }
    bool files = (info.formats & (1u << CLIPBOARD_FILES)) != 0;
    size_t length = 0;
    char *text = clipboard_get_text(&length, &err);
    if (text == NULL && err != -ENOENT) {
        clipboard_failed("read", err);
        return;
    }
    if (c.json) {
        if (text != NULL)
            json_string(&c, "text", text);
        else
            json_null(&c, "text");
        if (files) {
            struct clipboard_files list;
            err = clipboard_get_files(&list);
            if (err < 0) {
                clipboard_failed("read", err);
            } else {
                json_bool(&c, "cut", list.cut);
                json_array(&c, "files");
                for (size_t i = 0; i < list.count; i++)
                    json_string(&c, NULL, list.paths[i]);
                json_end_array(&c);
                clipboard_files_free(&list);
            }
        }
        free(text);
        return;
    }
    if (text == NULL) {
        /* A clip of other formats only (an image): nothing to print. */
        if (!redirected)
            command_print(&c, "The clipboard holds no text (an image, perhaps: paste it in "
                              "Paint).\n");
        return;
    }
    if (redirected) {
        command_write(&c, text, length);
        free(text);
        return;
    }
    if (files)
        command_print(&c, "Files, to be %s (paste them in Files):\n",
                      (info.flags & CLIPBOARD_CUT) ? "moved" : "copied");
    /* At the screen the text is shown as text (K1445, audit 16 L3): a
     * clip may hold terminal control bytes, which would act on the
     * terminal; `clip > FILE` above keeps every byte. Cut at SHOWN_MAX
     * (never inside a UTF-8 character: safe_text would show its first
     * bytes as \xHH), and the cut part made safe. */
    size_t shown = length > SHOWN_MAX ? SHOWN_MAX : length;
    while (shown > 0 && shown < length && ((unsigned char)text[shown] & 0xC0) == 0x80)
        shown--;
    static char cut[SHOWN_MAX + 1], safe[SAFE_NAME_SIZE(SHOWN_MAX)];
    memcpy(cut, text, shown);
    cut[shown] = '\0';
    size_t safe_length = safe_text(cut, safe, sizeof safe);
    command_write(&c, safe, safe_length);
    if (safe_length > 0 && safe[safe_length - 1] != '\n')
        command_write(&c, "\n", 1);
    if (shown < length)
        command_print(&c, "... (%lu bytes in all; 'clip > FILE' saves everything)\n",
                      (unsigned long)length);
    free(text);
}

static void clear(void)
{
    if (c.preview) {
        if (c.json)
            json_bool(&c, "would_clear", true);
        else
            command_print(&c, "Would empty the clipboard.\n");
        return;
    }
    int err = clipboard_clear(0);
    if (err < 0) {
        clipboard_failed("empty", err);
        return;
    }
    if (c.json)
        json_bool(&c, "cleared", true);
    else
        command_print(&c, "The clipboard is empty now.\n");
}

/* The person's clipboard is put back as it was (its text) at the end. */
static int selftest(void)
{
    /* The checks start `clip` with this program's standard input; given a
     * file or a pipe, `clip` alone would put it on the clipboard instead
     * of showing it. */
    if (command_input_redirected()) {
        printf("clip selftest: run it without '<' or a pipe\n");
        return 2;
    }
    int failures = 0;
    static char out[8192];
    size_t kept_length = 0;
    int err;
    char *kept = clipboard_get_text(&kept_length, &err);
    bool usable = kept != NULL || err == -ENOENT;
    if (!usable) {
        /* An account the clipboard isn't for: the refusal says so. */
        const char *plain[] = { "clip" };
        COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 1 &&
                                command_contains(out, "logged-in person's"),
                      "the refusal");
    } else {
        const char *put_words[] = { "clip", "hello", "clip" };
        COMMAND_CHECK(failures, command_run_capture(put_words, 3, out, sizeof out) == 0 &&
                                command_contains(out, "10 byte(s)"),
                      "put words");
        const char *plain[] = { "clip" };
        COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                                command_contains(out, "hello clip"),
                      "show");
        const char *json[] = { "clip", "--json" };
        COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                                command_contains(out, "\"text\":\"hello clip\""),
                      "--json");
        const char *preview[] = { "clip", "--preview", "clear" };
        COMMAND_CHECK(failures, command_run_capture(preview, 3, out, sizeof out) == 0 &&
                                command_contains(out, "Would empty"),
                      "--preview leaves it");
        COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                                command_contains(out, "hello clip"),
                      "still there");
        /* Captured, `clip` writes into a pipe: an empty clipboard is
         * then nothing at all (so `clip > FILE` makes an empty file), and
         * --json says it. */
        const char *empty[] = { "clip", "clear" };
        COMMAND_CHECK(failures, command_run_capture(empty, 2, out, sizeof out) == 0 &&
                                command_contains(out, "The clipboard is empty now."),
                      "clear");
        COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                                out[0] == '\0',
                      "nothing written when empty");
        COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                                command_contains(out, "\"text\":null"),
                      "empty, --json");
        if (kept != NULL)
            clipboard_put_text(kept, kept_length);
    }
    free(kept);
    printf("clip selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc == 2 && strcmp(argv[1], "clear") == 0) {
        clear();
    } else if (argc > 1) {
        /* The words, one space between: "clip hello world". */
        size_t length = 0;
        for (int i = 1; i < argc; i++)
            length += strlen(argv[i]) + (i > 1);
        char *text = malloc(length + 1);
        if (text == NULL) {
            command_error(&c, -ENOMEM, "out of memory");
            return command_end(&c);
        }
        size_t at = 0;
        for (int i = 1; i < argc; i++) {
            if (i > 1)
                text[at++] = ' ';
            size_t n = strlen(argv[i]);
            memcpy(text + at, argv[i], n);
            at += n;
        }
        text[at] = '\0';
        put(text, at);
        free(text);
    } else if (command_input_redirected()) {
        put_input();
    } else if (c.preview) {
        return command_usage(&c, "--preview needs a change");
    } else {
        show();
    }
    return command_end(&c);
}
