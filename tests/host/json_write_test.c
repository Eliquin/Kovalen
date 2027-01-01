/*
 * json_write_test.c - the /bin commands' JSON writer and strict reader
 * (user/lib/json_write.c; K1790, docs/JSON_OUTPUT.md) on the build
 * machine, with the sanitizers: the exact text of each kind of value,
 * commas and nesting, escapes from json_text.c (quotes, control bytes, a
 * '\0' inside a length, broken UTF-8), the integer edges, every misuse
 * refused without writing, and the reader on good and bad documents.
 * `make json-write-host-test`.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "json_write.h"

static int failures;

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "json_write_test.c:%d: CHECK(%s) failed\n", __LINE__, #cond); \
    failures++; } } while (0)

/* A bounded sink: what does not fit is counted, never written past. */
struct buffer {
    char   text[4096];
    size_t used;
    size_t lost;
};

static void sink(void *context, const char *data, size_t size)
{
    struct buffer *b = context;
    for (size_t i = 0; i < size; i++) {
        if (b->used + 1 < sizeof b->text)
            b->text[b->used++] = data[i];
        else
            b->lost++;
    }
    b->text[b->used] = '\0';
}

static struct buffer out;
static struct json_writer w;

static void fresh(void)
{
    memset(&out, 0, sizeof out);
    json_write_start(&w, sink, &out);
}

static void test_values(void)
{
    fresh();
    json_write_open(&w, NULL, '{');
    json_write_string(&w, "command", "ps", 2);
    json_write_int(&w, "version", 1);
    json_write_open(&w, "list", '[');
    json_write_uint(&w, NULL, 0);
    json_write_int(&w, NULL, -7);
    json_write_bool(&w, NULL, true);
    json_write_bool(&w, NULL, false);
    json_write_null(&w, NULL);
    json_write_open(&w, NULL, '{');
    json_write_close(&w);
    json_write_open(&w, NULL, '[');
    json_write_close(&w);
    json_write_close(&w);
    json_write_bool(&w, "ok", true);
    json_write_close(&w);
    CHECK(!w.misused);
    CHECK(w.depth == 0);
    CHECK(strcmp(out.text, "{\"command\":\"ps\",\"version\":1,\"list\":[0,-7,true,false,null,"
                           "{},[]],\"ok\":true}") == 0);
    CHECK(json_whole(out.text));
}

static void test_integer_edges(void)
{
    fresh();
    json_write_open(&w, NULL, '[');
    json_write_int(&w, NULL, INT64_MIN);
    json_write_int(&w, NULL, INT64_MAX);
    json_write_uint(&w, NULL, UINT64_MAX);
    json_write_int(&w, NULL, 0);
    json_write_close(&w);
    CHECK(strcmp(out.text, "[-9223372036854775808,9223372036854775807,"
                           "18446744073709551615,0]") == 0);
    CHECK(json_whole(out.text));
}

static void test_escapes(void)
{
    fresh();
    json_write_open(&w, NULL, '{');
    /* The key is outside data too (never in practice, but escaped). */
    json_write_string(&w, "k\"y", "a\"b\\c\n\r\t\x01\x7f", 10);
    json_write_string(&w, "nul", "a\0b", 3);                    /* '\0' kept, escaped */
    json_write_string(&w, "utf8", "caf\xC3\xA9", 5);           /* valid: as it is   */
    json_write_string(&w, "bad", "\xFF\xC0\x80\xED\xA0\x80", 6); /* each byte U+FFFD */
    json_write_string(&w, "cut", "\xE2\x82", 2);               /* cut short         */
    json_write_string(&w, "empty", "", 0);
    json_write_close(&w);
    CHECK(!w.misused);
    CHECK(strcmp(out.text,
                 "{\"k\\\"y\":\"a\\\"b\\\\c\\n\\r\\t\\u0001\\u007f\","
                 "\"nul\":\"a\\u0000b\","
                 "\"utf8\":\"caf\xC3\xA9\","
                 "\"bad\":\"\\ufffd\\ufffd\\ufffd\\ufffd\\ufffd\\ufffd\","
                 "\"cut\":\"\\ufffd\\ufffd\","
                 "\"empty\":\"\"}") == 0);
    CHECK(json_whole(out.text));
}

/* Every misuse writes nothing and is flagged: the caller (command.c)
 * asserts, so a command's bug is loud, never a broken document. */
static void test_misuse(void)
{
    fresh();
    json_write_int(&w, "key", 1);                  /* a key at the top */
    CHECK(w.misused && out.used == 0);

    fresh();
    json_write_close(&w);                          /* nothing open */
    CHECK(w.misused && out.used == 0);

    fresh();
    json_write_open(&w, NULL, '[');
    json_write_int(&w, "key", 1);                  /* a key in an array */
    CHECK(w.misused && strcmp(out.text, "[") == 0);

    fresh();
    json_write_open(&w, NULL, '{');
    json_write_int(&w, NULL, 1);                   /* no key in an object */
    CHECK(w.misused && strcmp(out.text, "{") == 0);

    fresh();
    json_write_open(&w, NULL, '(');                /* not a bracket */
    CHECK(w.misused && out.used == 0);

    fresh();
    for (int i = 0; i < JSON_WRITE_DEPTH; i++)
        json_write_open(&w, NULL, '[');
    CHECK(!w.misused && w.depth == JSON_WRITE_DEPTH);
    size_t before = out.used;
    json_write_open(&w, NULL, '[');                /* one too deep */
    CHECK(w.misused && out.used == before && w.depth == JSON_WRITE_DEPTH);
}

static void test_close_to_and_in_array(void)
{
    fresh();
    json_write_open(&w, NULL, '{');
    CHECK(!json_write_in_array(&w));
    json_write_open(&w, "a", '[');
    CHECK(json_write_in_array(&w));
    json_write_open(&w, NULL, '{');
    json_write_open(&w, "b", '[');
    json_write_close_to(&w, 1);                    /* what a failed command leaves */
    CHECK(w.depth == 1);
    json_write_bool(&w, "ok", false);
    json_write_close(&w);
    CHECK(!w.misused);
    CHECK(strcmp(out.text, "{\"a\":[{\"b\":[]}],\"ok\":false}") == 0);
    CHECK(json_whole(out.text));
}

static void test_reader(void)
{
    static const char *const good[] = {
        "{}", "[]", "0", "-0", "1.5e-3", "\"\"", "true", "false", "null",
        " { \"a\" : [ 1 , 2 ] , \"b\" : { } } \n", "\"\\u00e9\\n\\/\"", "[[[[]]]]",
    };
    static const char *const bad[] = {
        "", "{", "}", "[1,]", "{\"a\"}", "{\"a\":}", "{a:1}", "01", "1.", "-", "1e",
        "tru", "nul", "\"abc", "\"\\x\"", "\"\\u12g4\"", "\"a\nb\"", "{} {}", "[1 2]",
        "{\"a\":1,}", "'a'",
    };
    for (size_t i = 0; i < sizeof good / sizeof good[0]; i++)
        CHECK(json_whole(good[i]));
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(!json_whole(bad[i]));
    /* Nesting: 64 levels read, 66 refused (never a deep recursion). */
    char deep[200];
    memset(deep, '[', 65);
    memset(deep + 65, ']', 65);
    deep[130] = '\0';
    CHECK(json_whole(deep));
    memset(deep, '[', 66);
    memset(deep + 66, ']', 66);
    deep[132] = '\0';
    CHECK(!json_whole(deep));
}

/* Every byte value in every position: the output always reads as JSON. */
static void test_every_byte(void)
{
    for (int a = 0; a < 256; a++) {
        fresh();
        char text[3] = { (char)a, (char)(255 - a), 'x' };
        json_write_open(&w, NULL, '[');
        json_write_string(&w, NULL, text, sizeof text);
        json_write_close(&w);
        CHECK(!w.misused && out.lost == 0);
        CHECK(json_whole(out.text));
    }
}

int main(void)
{
    test_values();
    test_integer_edges();
    test_escapes();
    test_misuse();
    test_close_to_and_in_array();
    test_reader();
    test_every_byte();
    if (failures != 0) {
        printf("json_write_test: %d failure(s)\n", failures);
        return 1;
    }
    printf("json_write_test: passed\n");
    return 0;
}
