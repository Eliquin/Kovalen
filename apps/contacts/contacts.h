/*
 * contacts.h - Contacts, the sample app made only with Kovalen UI (TK8b):
 * a list of people with a phone number and an e-mail address, kept in a
 * text file, found by typing, added, changed and removed in a dialog.
 *
 * It is the toolkit's milestone (PLAN.md TK8b): built from outside the
 * system with the app SDK alone (build/app-sdk.mk), packed as a .kapp,
 * installed and self-tested like any app. A developer reading it sees
 * every part of a real kui app: state, view and update; a list, a dialog
 * and fields; loading in the background with a task (kui_task_start);
 * saving safely (file_save_atomic); the system's themes; the keyboard;
 * and an agent's actions marked and limited (a delete is the person's).
 *
 * This header is the model: the list and its file, plain C with no kui
 * and no Kovalen calls, so the build machine tests it and fuzzes its
 * reader (tests/host/contacts_test.c, tools/fuzz/contacts).
 *
 * THE FILE (contacts.list), UTF-8 text:
 *
 *     kovalen-contacts 1
 *     Ada Lovelace<TAB>+44 20 7946 0000<TAB>ada@example.org
 *
 * one line per person, three fields split by a tab, in order of name. A
 * field may hold \t, \n and \\ for a tab, a line break and a backslash;
 * no other control character. It is input like any other: every line,
 * field and count is checked, and a file that breaks a rule is refused as
 * a whole, with the line that broke it.
 */
#ifndef CONTACTS_H
#define CONTACTS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CONTACT_FIELD_MAX  128          /* bytes of one field, without the NUL */
#define CONTACTS_MAX       5000         /* people in one file                  */
#define CONTACTS_FILE_MAX  (4u << 20)   /* bytes of the file: a full list of the
                                           longest fields, all escaped, fits  */
#define CONTACTS_HEADER    "kovalen-contacts 1"

struct contact {
    char name[CONTACT_FIELD_MAX + 1];
    char phone[CONTACT_FIELD_MAX + 1];
    char email[CONTACT_FIELD_MAX + 1];
};

struct contacts {
    struct contact *items;              /* in order of name                    */
    uint32_t count, capacity;
};

void contacts_init(struct contacts *c);
void contacts_free(struct contacts *c);

/* Read a file's bytes into *out (initialised here; free it with
 * contacts_free also after an error). 0, or -EINVAL (a broken line: its
 * number in *bad_line, 1 the header), -E2BIG (more than CONTACTS_MAX
 * people, or a file over CONTACTS_FILE_MAX), -ENOMEM. An empty file is an
 * empty list. */
int contacts_parse(const char *text, size_t length, struct contacts *out, uint32_t *bad_line);

/* The file for c (malloc'd, *length bytes, NUL-ended): 0 or -ENOMEM. */
int contacts_format(const struct contacts *c, char **out, size_t *length);

/* Whether x may be kept: NULL, or why not, in words for the person. */
const char *contacts_problem(const struct contact *x);

/* Put x in its place by name (a new one when replace is -1, else in place
 * of item `replace`, which may move). 0 and its index in *at, or -EINVAL
 * (contacts_problem says why), -E2BIG (full), -ENOMEM, -ERANGE (replace
 * out of range). */
int contacts_put(struct contacts *c, const struct contact *x, int32_t replace, uint32_t *at);

/* Remove item i: 0 or -ERANGE. */
int contacts_remove(struct contacts *c, uint32_t i);

/* Whether x matches what was typed to find it: any field holds it, letters
 * A-Z matched without regard to case. "" matches everyone. */
bool contacts_match(const struct contact *x, const char *query);

#endif
