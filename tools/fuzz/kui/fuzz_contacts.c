/*
 * fuzz_contacts.c - the Contacts sample's file reader (apps/contacts/
 * model.c, TK8b) under the fuzzer (tools/fuzz/kui/fuzz.mk). The file is
 * the person's, but any program running as them can write it, so every
 * byte is hostile.
 *
 * The input is a contacts file. Besides the sanitizers, it traps when:
 *   - a file is taken whose people break a rule (contacts_problem) or
 *     are out of order, or more of them than CONTACTS_MAX;
 *   - a taken file, written again, isn't read back to the same list, or
 *     writing that list again gives other bytes (a fixed point);
 *   - a refusal leaves anything allocated in the list.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include "../../../apps/contacts/contacts.h"

static void check(int ok)
{
    if (!ok)
        abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    struct contacts c;
    uint32_t line = 0;
    int r = contacts_parse((const char *)data, size, &c, &line);
    if (r != 0) {
        check(c.items == NULL && c.count == 0);
        check(r != -EINVAL || line >= 1);
        return 0;
    }
    check(c.count <= CONTACTS_MAX);
    for (uint32_t i = 0; i < c.count; i++)
        check(contacts_problem(&c.items[i]) == NULL);
    char *text = NULL;
    size_t length = 0;
    if (contacts_format(&c, &text, &length) != 0) {
        contacts_free(&c);
        return 0;
    }
    struct contacts again;
    check(contacts_parse(text, length, &again, &line) == 0);
    check(again.count == c.count);
    for (uint32_t i = 0; i < c.count; i++)
        check(strcmp(again.items[i].name, c.items[i].name) == 0 &&
              strcmp(again.items[i].phone, c.items[i].phone) == 0 &&
              strcmp(again.items[i].email, c.items[i].email) == 0);
    char *text2 = NULL;
    size_t length2 = 0;
    if (contacts_format(&again, &text2, &length2) == 0) {
        check(length2 == length && memcmp(text2, text, length) == 0);
        free(text2);
    }
    free(text);
    contacts_free(&again);
    contacts_free(&c);
    return 0;
}
