/*
 * appconf_test.c - app.conf (user/lib/appconf.c) on the host, with the
 * sanitizers: the required keys, the optional ones, and 1.11's `category`
 * line (where the desktop's Open > menu lists an app): every word it
 * takes, its default, and what it refuses.
 */
#include <stdio.h>
#include <string.h>

#include "appconf.h"

static int failures, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { failures++; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); \
    fputc('\n', stderr); } } while (0)

static int parse(const char *text, struct appconf *c, char *why, size_t why_size)
{
    return appconf_parse(text, strlen(text), c, why, why_size);
}

int main(void)
{
    struct appconf c;
    char why[96];
    const char *base = "name = hello\nversion = 1.0\nprogram = hello\n";

    CHECK(parse(base, &c, why, sizeof why) == 0 && c.category == APPCONF_CATEGORY_ACCESSORIES,
          "no category line: accessories");
    CHECK(strcmp(c.title, "hello") == 0 && c.requires == 1 &&
          c.network == APPCONF_NETWORK_UNDECLARED, "the other defaults");

    static const struct { const char *word; unsigned category; } words[] = {
        { "system", APPCONF_CATEGORY_SYSTEM }, { "media", APPCONF_CATEGORY_MEDIA },
        { "office", APPCONF_CATEGORY_OFFICE }, { "accessories", APPCONF_CATEGORY_ACCESSORIES },
        { "games", APPCONF_CATEGORY_GAMES }, { "\"games\"", APPCONF_CATEGORY_GAMES },
    };
    for (size_t i = 0; i < sizeof words / sizeof words[0]; i++) {
        char text[256];
        snprintf(text, sizeof text, "%scategory = %s\n", base, words[i].word);
        CHECK(parse(text, &c, why, sizeof why) == 0 && c.category == words[i].category,
              "category = %s (%s)", words[i].word, why);
    }
    for (unsigned i = 0; i < APPCONF_CATEGORY_COUNT; i++)
        CHECK(appconf_category_word(i) != NULL, "category %u has a word", i);
    CHECK(appconf_category_word(APPCONF_CATEGORY_COUNT) == NULL, "past the last: none");

    static const char *const refused[] = {
        "category = Media\n", "category = music\n", "category = media \"x\"\n",
        "category = \n", "category = media\ncategory = office\n",
        "category = gamesgamesgamesgames\n", "category = med ia\n",
    };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        char text[256];
        snprintf(text, sizeof text, "%s%s", base, refused[i]);
        why[0] = '\0';
        CHECK(parse(text, &c, why, sizeof why) == -1 && why[0] != '\0',
              "refused: %s", refused[i]);
    }
    CHECK(parse("name = x\nversion = 1\nprogram = x\ncategory = toys\n", &c, why, sizeof why) == -1 &&
          strstr(why, "category must be") != NULL, "the reason names the words (%s)", why);

    if (failures == 0)
        printf("appconf: all %d checks passed\n", checks);
    return failures != 0;
}
