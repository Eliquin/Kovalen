/*
 * main.c - Contacts (TK8b; app.h): the window on the person's file, or
 * `contacts --selftest [--golden-out DIR]`.
 *
 * The file is /config/contacts.list: /config is the person's own settings
 * folder, so each account has its own contacts and no other account can
 * read them. The self-test works on a file of its own in /tmp and never
 * touches the person's.
 */
#include "app.h"
#include "golden.h"

#include <stdio.h>
#include <string.h>

#define CONTACTS_FILE "/config/contacts.list"

static int check_picture(const char *name, const struct gfx_surface *s, uint64_t expected)
{
    return golden_check("contacts", name, s, expected) < 0 ? -1 : 0;
}

static int usage(void)
{
    fprintf(stderr, "usage: contacts [--selftest [--golden-out DIR]]\n");
    return 2;
}

int main(int argc, char **argv)
{
    bool selftest = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--selftest") == 0 && !selftest)
            selftest = true;
        else if (!selftest || !golden_option(argc, argv, &i))
            return usage();
    }
    if (selftest)
        return contacts_selftest(kui_system_theme(false), check_picture, "/tmp") == 0 ? 0 : 1;

    static struct contacts_app a;
    contacts_app_init(&a, CONTACTS_FILE);
    struct kui_app_def def = contacts_def(&a);
    int r = kui_run_app(&def);
    contacts_app_free(&a);
    if (r < 0) {
        fprintf(stderr, "contacts: the window couldn't open (error %d)\n", -r);
        return 1;
    }
    return r;
}
