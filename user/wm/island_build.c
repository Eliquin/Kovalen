/*
 * island_build.c - the live island message a program sends (wm.h,
 * wm_island_build; protocol.h "LIVE ISLANDS"): the library's friendly
 * struct wm_island made into the wire's struct wm_island_set and checked
 * with wm_island_check (island.c) before anything is sent.
 *
 * Apart from wm.c because it makes no system call: the host checks
 * (tests/host/fetch_island_test.c) build exactly the message a program
 * such as `fetch` would send, and check it with the desktop's own rules.
 */
#ifdef ISLAND_BUILD_HOST
#include <string.h>
#include "abi/errno.h"
#else
#include "kovalen.h"
#endif
#include "wm/wm.h"
#include "wm/island_text.h"

/* island_text.h */
int wm_island_text(char *field, size_t size, const char *text)
{
    if (text == NULL)
        text = "";
    size_t len = strlen(text);
    if (len >= size)
        return -E2BIG;
    memcpy(field, text, len);           /* the rest is zero: memset below */
    return 0;
}

int wm_island_build(uint32_t id, const struct wm_island *island, struct wm_island_set *out,
                    uint32_t *rule)
{
    uint32_t dummy;
    if (rule == NULL)
        rule = &dummy;
    *rule = WM_ISLAND_RULE_NONE;
    if (island == NULL || out == NULL)
        return -EINVAL;
    memset(out, 0, sizeof *out);
    out->header.type = WM_ISLAND_SET;
    out->id = id;
    out->kind = island->kind;
    out->flags = island->flags;
    /* The library's struct is zero-friendly: a message or reminder has no
     * progress whatever the field says, and seconds_left 0 is "unknown"
     * (the wire's values are strict: WM_ISLAND_NO_PROGRESS, _NO_TIME). */
    bool progress = island->kind == WM_ISLAND_PROGRESS;
    out->progress = progress ? island->progress : WM_ISLAND_NO_PROGRESS;
    out->seconds_left = progress && island->seconds_left != 0 ? island->seconds_left
                                                               : WM_ISLAND_NO_TIME;
    int err = wm_island_text(out->title, sizeof out->title, island->title);
    if (err == 0)
        err = wm_island_text(out->body, sizeof out->body, island->body);
    if (err == 0)
        err = wm_island_text(out->icon, sizeof out->icon, island->icon);
    for (int b = 0; b < WM_ISLAND_BUTTONS && err == 0; b++)
        err = wm_island_text(out->buttons[b], sizeof out->buttons[b], island->buttons[b]);
    if (err < 0)
        return err;
    *rule = wm_island_check(out, sizeof *out);
    return *rule == WM_ISLAND_RULE_NONE ? 0 : -EINVAL;
}

