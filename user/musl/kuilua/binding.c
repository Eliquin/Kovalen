/*
 * binding.c - Kovalen UI from Lua: the `ui`, `ctl` and self-test objects
 * and the app around a script (TK6; kuilua.h says what a script sees).
 *
 * HOW. The script's app table lives in the Lua registry. kui calls our
 * view and update (struct kui_app_def) and we call the script's, each in
 * a protected call with a time limit (an instruction-count hook looks at
 * the clock) on a heap with a limit (our allocator). Each `ui:NAME(...)`
 * turns its props table into kui_attr text and calls kui_element, so a
 * Lua view is checked by exactly the code that checks layout files, and
 * draws exactly what the same C view draws (the host tests compare).
 *
 * WHY A STATE OF 8 BYTES. kui's undo copies the app's state bytes, which
 * can't hold a Lua table. With app.undo the binding gives kui a
 * generation number as the state and keeps a copy of the Lua state for
 * each generation kui may bring back (the one before an undoable step,
 * and the one left by an undo or redo). When kui undoes, the number
 * changes and the next view or update puts that copy back. kui keeps the
 * history, its limits and who did each step; we keep only the tables.
 *
 * MESSAGE NAMES get numbers from 1 in the order first seen (at most
 * KUILUA_NAMES); KUILUA_QUIT_MSG, past them, is the failure page's Quit.
 *
 * PROTECTED, ALL OF IT. Every way kui comes into Lua (setup, view,
 * update, the self-test) runs as one C function under lua_pcall
 * (guarded): any Lua call can fail for memory, and an unprotected one
 * would abort the runner, or jump over kui's own frames. A guarded call
 * inside another (an update the self-test's t:press caused) keeps the
 * outer one's deadline when it is sooner, and gives the hook back after.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "kuilua.h"
#include "gfx/bmp.h"

#define KUILUA_QUIT_MSG   (KUILUA_NAMES + 1u)
#define LISTS_MAX         8               /* lists inside lists' items        */
#define SNAPSHOTS_KEPT    256             /* undo copies before a sweep; kui
                                             keeps at most KUI_UNDO_STATES_MAX */
#define COPY_DEPTH_MAX    64              /* nesting of a state's tables       */
#define UI_META           "kuilua.ui"
#define CTL_META          "kuilua.ctl"
#define TEST_META         "kuilua.test"
#define FAILURE_MAX       400

struct list_ctx {
    uint32_t place;                       /* the item being described (0-based) */
    bool     item_done;
};

struct kuilua {
    lua_State *L;
    size_t   mem_used, mem_max;
    uint32_t call_ms;
    uint64_t deadline;                    /* ms, while a call runs              */
    char     failure[FAILURE_MAX];        /* "" while all is well               */

    int      app_ref, state_ref, names_ref, snaps_ref;
    int      places_ref;                  /* this frame's: element id -> its
                                             list item's place (msg.place)     */
    uint32_t name_count;
    uint8_t  msg_kind[KUILUA_NAMES + 2];  /* this frame's: the catalogue kind
                                             that sends it; 0xFF a list         */
    char     title[128];
    int32_t  width, height;
    bool     resizable, undo;

    struct { uint64_t gen; } st;          /* the state kui sees (see the top)   */
    uint64_t cur_gen, next_gen;
    uint32_t snap_count;                  /* copies in snaps                    */

    kui_layout *styles;                   /* app.styles: its classes and
                                             templates (K489), or NULL        */
    kui_app *app;                         /* set in setup                       */
    kui_ui  *ui;                          /* while view runs                    */
    uint32_t open_depth;                  /* kui_element opens of this view     */
    struct list_ctx lists[LISTS_MAX];
    uint32_t list_depth;
    bool     in_update, in_init;          /* ctl may act                        */
    bool     in_selftest;                 /* t may act (not inside view/update) */
    bool     undoable;                    /* ctl:undoable() in this update      */

    /* the self-test */
    int32_t  test_w, test_h;
    uint64_t test_now;
    uint32_t test_checks, test_failed;
    bool     test_agent;
    const char *golden_out;               /* t:pixels saves NAME.bmp here      */
};

/* ---------------------------------------------------------- helpers -- */

static uint64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

static kuilua *self_of(lua_State *L)
{
    void *k = NULL;
    (void)lua_getallocf(L, &k);
    return k;
}

/* The heap, with its limit: a refusal is Lua's "not enough memory". */
static void *alloc(void *ud, void *ptr, size_t osize, size_t nsize)
{
    kuilua *k = ud;
    size_t old = ptr != NULL ? osize : 0;
    if (nsize == 0) {
        free(ptr);
        k->mem_used -= old;
        return NULL;
    }
    if (nsize > old && nsize - old > k->mem_max - k->mem_used)
        return NULL;
    void *n = realloc(ptr, nsize);
    if (n == NULL)
        return NULL;
    k->mem_used = k->mem_used - old + nsize;
    return n;
}

static void hook(lua_State *L, lua_Debug *ar)
{
    (void)ar;
    kuilua *k = self_of(L);
    if (k->deadline != 0 && now_ms() > k->deadline)
        luaL_error(L, "the script took longer than %I ms", (lua_Integer)k->call_ms);
}

static int traceback(lua_State *L)
{
    const char *m = lua_tostring(L, 1);
    if (m == NULL)
        m = luaL_typename(L, 1);
    luaL_traceback(L, L, m, 1);
    return 1;
}

static void fail(kuilua *k, const char *what, const char *why)
{
    if (k->failure[0] != '\0')
        return;
    snprintf(k->failure, sizeof k->failure, "%s: %s", what, why != NULL ? why : "(no reason)");
    fprintf(stderr, "kui-lua: %s\n", k->failure);
}

/* What a guarded call runs (see the top). */
struct body {
    void (*fn)(kuilua *k, void *arg);
    void *arg;
};

static int run_body(lua_State *L)
{
    struct body *b = lua_touserdata(L, 1);
    b->fn(self_of(L), b->arg);
    return 0;
}

/* fn(k, arg) under one protected call with a limit of `ms`: true, or false
 * with the failure recorded. The stack is as it was either way. */
static bool guarded(kuilua *k, void (*fn)(kuilua *, void *), void *arg, uint32_t ms,
                    const char *what)
{
    lua_State *L = k->L;
    int top = lua_gettop(L);
    if (!lua_checkstack(L, 4)) {            /* the pushes below don't allocate */
        fail(k, what, "no room on Lua's stack");
        return false;
    }
    struct body b = { fn, arg };
    lua_pushcfunction(L, traceback);
    lua_pushcfunction(L, run_body);
    lua_pushlightuserdata(L, &b);
    uint64_t outer = k->deadline, mine = now_ms() + ms;
    k->deadline = outer != 0 && outer < mine ? outer : mine;
    lua_sethook(L, hook, LUA_MASKCOUNT, 10000);
    int r = lua_pcall(L, 1, 0, top + 1);
    k->deadline = outer;
    if (outer == 0)
        lua_sethook(L, NULL, 0, 0);         /* nested: the outer keeps its hook */
    if (r != LUA_OK)                        /* the handler's text, or a fixed one */
        fail(k, what, r == LUA_ERRMEM ? "not enough memory (the script's limit)"
                      : lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : NULL);
    lua_settop(L, top);
    return r == LUA_OK;
}

/* A name's message number (made if new), or 0 past KUILUA_NAMES. */
static uint32_t name_number(kuilua *k, lua_State *L, int idx)
{
    idx = lua_absindex(L, idx);
    lua_rawgeti(L, LUA_REGISTRYINDEX, k->names_ref);
    lua_pushvalue(L, idx);
    lua_rawget(L, -2);
    uint32_t n = (uint32_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
    if (n == 0 && k->name_count < KUILUA_NAMES) {
        n = ++k->name_count;
        lua_pushvalue(L, idx);
        lua_pushinteger(L, n);
        lua_rawset(L, -3);                  /* names[name] = n */
        lua_pushvalue(L, idx);
        lua_rawseti(L, -2, (lua_Integer)n); /* names[n] = name */
    }
    lua_pop(L, 1);
    return n;
}

/* ------------------------------------------------------------- the view -- */

struct attrs {
    struct kui_attr a[KUI_ELEMENT_ATTRS];
    char names[KUI_ELEMENT_ATTRS][32];
    char values[KUI_ELEMENT_ATTRS][96];   /* four 20-digit numbers fit          */
    uint32_t n;
};

static void add_attr(lua_State *L, struct attrs *at, const char *name, const char *value)
{
    if (at->n >= KUI_ELEMENT_ATTRS)
        luaL_error(L, "more than %d properties", KUI_ELEMENT_ATTRS);
    at->a[at->n].name = name;
    at->a[at->n].value = value;
    at->n++;
}

/* A whole number as text into buf: true, or false if v isn't one. */
static bool whole(lua_State *L, int idx, char *buf, size_t size)
{
    int ok = 0;
    lua_Integer i = lua_tointegerx(L, idx, &ok);
    if (!ok)
        return false;
    snprintf(buf, size, "%lld", (long long)i);
    return true;
}

/* A text without zero bytes (kui's strings end at one). */
static const char *text_at(lua_State *L, int idx, const char *what)
{
    size_t len;
    const char *s = lua_tolstring(L, idx, &len);
    if (s == NULL)
        luaL_error(L, "%s: a text, not %s", what, luaL_typename(L, idx));
    if (strlen(s) != len)
        luaL_error(L, "%s: a text with a zero byte", what);
    return s;
}

/* The props table at idx into at (msg apart: *msg). In a list's item the
 * key and the value are the binding's. */
static void read_props(kuilua *k, lua_State *L, int idx, const char *element, struct attrs *at,
                       uint32_t *msg, bool in_item, bool list)
{
    *msg = 0;
    if (lua_isnoneornil(L, idx))
        return;
    luaL_checktype(L, idx, LUA_TTABLE);
    idx = lua_absindex(L, idx);
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        if (lua_type(L, -2) != LUA_TSTRING)
            luaL_error(L, "<%s>: property names are texts", element);
        size_t nl;
        const char *raw = lua_tolstring(L, -2, &nl);
        if (nl == 0 || nl >= sizeof at->names[0])
            luaL_error(L, "<%s> has no property \"%s\"", element, raw);
        if (strcmp(raw, "msg") == 0) {
            if (lua_type(L, -1) != LUA_TSTRING)
                luaL_error(L, "<%s>: msg is a message's name (a text)", element);
            *msg = name_number(k, L, -1);
            if (*msg == 0)
                luaL_error(L, "more than %d message names", (int)KUILUA_NAMES);
            lua_pop(L, 1);
            continue;
        }
        if (in_item && (strcmp(raw, "key") == 0 || strcmp(raw, "value") == 0))
            luaL_error(L, "<item> in a list: its key and value are its place, given by kui-lua");
        if (at->n >= KUI_ELEMENT_ATTRS)
            luaL_error(L, "<%s>: more than %d properties", element, KUI_ELEMENT_ATTRS);
        char *name = at->names[at->n];
        for (size_t i = 0; i <= nl; i++)
            name[i] = raw[i] == '_' ? '-' : raw[i];
        char *buf = at->values[at->n];
        const char *value = NULL;
        switch (lua_type(L, -1)) {
        case LUA_TSTRING:
            value = text_at(L, -1, name);   /* stays alive: the table holds it */
            break;
        case LUA_TBOOLEAN:
            value = lua_toboolean(L, -1) ? "true" : "false";
            break;
        case LUA_TNUMBER:
            if (!whole(L, -1, buf, sizeof at->values[0]))
                luaL_error(L, "<%s> %s: a whole number", element, name);
            if (list && strcmp(name, "value") == 0) {
                /* a list's chosen place: 1 is the first, 0 none (kui: -1) */
                lua_Integer v = lua_tointeger(L, -1);
                if (v < 0 || v > INT32_MAX)
                    luaL_error(L, "<list> value: a place from 1, or 0 for none");
                snprintf(buf, sizeof at->values[0], "%lld", (long long)v - 1);
            }
            value = buf;
            break;
        case LUA_TTABLE: {                  /* pad = { 4 } / { 8, 4 } / { l, t, r, b } */
            lua_Integer len = (lua_Integer)lua_rawlen(L, -1);
            if (len != 1 && len != 2 && len != 4)
                luaL_error(L, "<%s> %s: a list of 1, 2 or 4 numbers", element, name);
            size_t used = 0;
            for (lua_Integer i = 1; i <= len; i++) {
                lua_rawgeti(L, -1, i);
                char one[24];
                if (!whole(L, -1, one, sizeof one))
                    luaL_error(L, "<%s> %s: whole numbers", element, name);
                int w = snprintf(buf + used, sizeof at->values[0] - used, "%s%s",
                                 i > 1 ? "," : "", one);
                if (w < 0 || (size_t)w >= sizeof at->values[0] - used)
                    luaL_error(L, "<%s> %s: too long", element, name);
                used += (size_t)w;
                lua_pop(L, 1);
            }
            value = buf;
            break;
        }
        default:
            luaL_error(L, "<%s> %s: a text, a number, true or false, not %s", element, name,
                       luaL_typename(L, -1));
        }
        add_attr(L, at, name, value);
        lua_pop(L, 1);
    }
}

static void note_msg(kuilua *k, lua_State *L, uint32_t msg, uint8_t kind)
{
    if (msg == 0)
        return;
    uint8_t *was = &k->msg_kind[msg];
    bool list = kind == 0xFF;
    if (*was != 0 && (*was == 0xFF) != list)
        luaL_error(L, "a list's message name must be its own (one list's, no other element's)");
    *was = kind;
}

static kuilua *view_ui(lua_State *L)
{
    kuilua **p = luaL_checkudata(L, 1, UI_META);
    kuilua *k = *p;
    if (k == NULL || k->ui == NULL)
        luaL_error(L, "the ui is only there while view runs");
    return k;
}

/* ui:NAME(...) and ui:element(name, ...): describe element e. `first` is
 * the stack index of the first argument after the ui (and the name). */
static int describe(lua_State *L, const struct kui_cat_element *e, int first)
{
    kuilua *k = view_ui(L);
    int props = first, fn = first + 1;
    const char *label = NULL;
    if (e->content == KUI_CAT_LABEL) {
        if (!lua_isnoneornil(L, first)) {
            if (lua_type(L, first) == LUA_TNUMBER)
                (void)lua_tostring(L, first);   /* the number as text, in its slot */
            label = text_at(L, first, e->name);
        }
        props = first + 1;
        fn = first + 2;
    }
    if (e->content != KUI_CAT_CHILDREN && !lua_isnoneornil(L, fn))
        luaL_error(L, "<%s> holds no children", e->name);
    if (!lua_isnoneornil(L, fn))
        luaL_checktype(L, fn, LUA_TFUNCTION);
    bool in_item = e->kind == KUI_ITEM && k->list_depth > 0;
    struct attrs at;
    at.n = 0;
    uint32_t msg;
    read_props(k, L, props, e->name, &at, &msg, in_item, e->kind == KUI_LIST);
    if (label != NULL)
        add_attr(L, &at, "text", label);
    char key[32], value[24];
    if (in_item) {
        struct list_ctx *c = &k->lists[k->list_depth - 1];
        if (c->item_done)
            luaL_error(L, "one <item> for each place of a list");
        c->item_done = true;
        snprintf(key, sizeof key, "item-%u", (unsigned)c->place + 1);
        snprintf(value, sizeof value, "%u", (unsigned)c->place);
        add_attr(L, &at, "key", key);
        add_attr(L, &at, "value", value);
    }
    note_msg(k, L, msg, e->kind == KUI_LIST ? 0xFF : (uint8_t)(e->kind != 0 ? e->kind : 0xFE));
    bool items = e->kind == KUI_LIST && !lua_isnoneornil(L, fn);
    if (items && k->list_depth >= LISTS_MAX)
        luaL_error(L, "lists more than %d deep", LISTS_MAX);
    char why[200];
    struct kui_element_out out;
    int r = kui_element(k->ui, e->name, at.a, at.n, msg, &out, why, sizeof why);
    if (r < 0)
        return luaL_error(L, "%s", why);
    struct kui_range range = out.range;
    if (r == KUI_ELEMENT_OPEN)
        k->open_depth++;                    /* before anything below can fail */
    if (msg != 0 && out.id != 0 && k->list_depth > 0) {
        /* in a list's item: its messages say which place */
        lua_rawgeti(L, LUA_REGISTRYINDEX, k->places_ref);
        lua_pushinteger(L, (lua_Integer)out.id);
        lua_pushinteger(L, (lua_Integer)k->lists[k->list_depth - 1].place + 1);
        lua_rawset(L, -3);
        lua_pop(L, 1);
    }
    if (r != KUI_ELEMENT_OPEN)
        return 0;
    /* The children, protected: an error inside them (which the script may
     * catch with pcall) still closes this element, then goes on up. */
    int st = LUA_OK;
    if (items) {
        k->list_depth++;
        for (uint32_t i = range.first; i < range.first + range.count && st == LUA_OK; i++) {
            k->lists[k->list_depth - 1] = (struct list_ctx){ .place = i };
            lua_pushvalue(L, fn);
            lua_pushinteger(L, (lua_Integer)i + 1);
            st = lua_pcall(L, 1, 0, 0);
        }
        k->list_depth--;
    } else if (!lua_isnoneornil(L, fn)) {
        lua_pushvalue(L, fn);
        st = lua_pcall(L, 0, 0, 0);
    }
    kui_element_close(k->ui);
    k->open_depth--;
    if (st != LUA_OK)
        return lua_error(L);                /* the error, as it was */
    return 0;
}

static int ui_named(lua_State *L)
{
    const struct kui_cat_element *e = lua_touserdata(L, lua_upvalueindex(1));
    return describe(L, e, 2);
}

static int ui_element(lua_State *L)
{
    (void)view_ui(L);
    const char *name = luaL_checkstring(L, 2);
    const struct kui_cat_element *e = kui_catalog_find(name);
    if (e == NULL)
        return luaL_error(L, "<%s>: no such element", name);
    return describe(L, e, 3);
}

/* The failure page, alone in the window: what the view had described of
 * this frame before it failed is dropped (kui_restart). */
static void failure_page(kuilua *k, kui_ui *ui)
{
    /* what the failed view described goes: the page is the window alone */
    k->open_depth = 0;
    k->list_depth = 0;
    if (kui_restart(ui) != 0)
        return;
    struct kui_attr page[] = { { "key", "kuilua-failure" }, { "width", "*" }, { "height", "*" },
                               { "pad", "24" }, { "gap", "12" }, { "background", "window" } };
    if (kui_element(ui, "column", page, 6, 0, NULL, NULL, 0) != KUI_ELEMENT_OPEN)
        return;
    struct kui_attr title[] = { { "key", "title" }, { "font", "title" },
                                { "text", "This app stopped working" } };
    kui_element(ui, "text", title, 3, 0, NULL, NULL, 0);
    struct kui_attr why[] = { { "key", "why" }, { "wrap", "true" }, { "width", "*" },
                              { "text", k->failure } };
    kui_element(ui, "text", why, 4, 0, NULL, NULL, 0);
    struct kui_attr quit[] = { { "key", "quit" }, { "variant", "primary" }, { "text", "Quit" } };
    kui_element(ui, "button", quit, 3, KUILUA_QUIT_MSG, NULL, NULL, 0);
    kui_element_close(ui);
}

/* ------------------------------------------------------------ undo -- */

/* These run inside a guarded call: an error goes to its failure. */

/* A deep copy of the plain data at idx, pushed. `seen` (a table at
 * seen_idx) refuses cycles. */
static void copy_value(lua_State *L, int idx, int seen_idx, int depth)
{
    idx = lua_absindex(L, idx);
    switch (lua_type(L, idx)) {
    case LUA_TNIL:
    case LUA_TBOOLEAN:
    case LUA_TNUMBER:
    case LUA_TSTRING:
        lua_pushvalue(L, idx);
        return;
    case LUA_TTABLE:
        break;
    default:
        luaL_error(L, "with app.undo the state is plain data: tables, texts, numbers and "
                   "true/false (it holds %s)", luaL_typename(L, idx));
    }
    if (depth >= COPY_DEPTH_MAX)
        luaL_error(L, "with app.undo the state's tables nest at most %d deep", COPY_DEPTH_MAX);
    luaL_checkstack(L, 6, "the state's tables nest too deep");  /* each level's slots */
    lua_pushvalue(L, idx);
    if (lua_rawget(L, seen_idx) != LUA_TNIL)
        luaL_error(L, "with app.undo the state can't hold a table twice (or itself)");
    lua_pop(L, 1);
    lua_pushvalue(L, idx);
    lua_pushboolean(L, 1);
    lua_rawset(L, seen_idx);
    if (lua_getmetatable(L, idx)) {
        lua_pop(L, 1);
        luaL_error(L, "with app.undo the state's tables have no metatables");
    }
    lua_newtable(L);
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        copy_value(L, -2, seen_idx, depth + 1);
        copy_value(L, -2, seen_idx, depth + 1);
        lua_rawset(L, -5);
        lua_pop(L, 1);
    }
}

/* A copy of the value at the top (popped), pushed. */
static void copy_top(lua_State *L)
{
    lua_newtable(L);                        /* seen */
    copy_value(L, -2, lua_gettop(L), 0);
    lua_replace(L, -3);                     /* over the original */
    lua_pop(L, 1);                          /* seen */
}

/* The generation number kui keeps for a state (its bytes: struct { gen }). */
static uint64_t gen_of(const void *state)
{
    uint64_t g;
    memcpy(&g, state, sizeof g);
    return g;
}

/* Forget the copies kui can no longer bring back: all but the present,
 * `also` and the states kui keeps for undo and redo (kui_undo_states).
 * During an update `also` is the copy just made (the new present: cur_gen
 * still names the one before, which kui turns into an undo step only
 * after update returns, so both must stay; K641). */
static void snaps_sweep(kuilua *k, uint64_t also)
{
    lua_State *L = k->L;
    const void *kept[KUI_UNDO_STATES_MAX];
    uint32_t n = kui_undo_states(k->app, kept, KUI_UNDO_STATES_MAX);
    if (n > KUI_UNDO_STATES_MAX)
        n = KUI_UNDO_STATES_MAX;            /* kui keeps no more (assert-like) */
    lua_createtable(L, 0, (int)n + 1);      /* live: gen -> true */
    for (uint32_t i = 0; i < n; i++) {
        lua_pushboolean(L, 1);
        lua_rawseti(L, -2, (lua_Integer)gen_of(kept[i]));
    }
    lua_pushboolean(L, 1);
    lua_rawseti(L, -2, (lua_Integer)k->cur_gen);
    lua_pushboolean(L, 1);
    lua_rawseti(L, -2, (lua_Integer)also);
    lua_rawgeti(L, LUA_REGISTRYINDEX, k->snaps_ref);
    uint32_t left = 0;
    lua_pushnil(L);
    while (lua_next(L, -2) != 0) {          /* clearing a field while walking: allowed */
        lua_pop(L, 1);
        lua_pushvalue(L, -1);
        if (lua_rawget(L, -4) == LUA_TNIL) {
            lua_pushvalue(L, -2);
            lua_pushnil(L);
            lua_rawset(L, -5);
        } else {
            left++;
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 2);
    k->snap_count = left;
}

/* The copy at the top (popped) becomes generation gen's. */
static void snaps_set(kuilua *k, uint64_t gen)
{
    lua_State *L = k->L;
    lua_rawgeti(L, LUA_REGISTRYINDEX, k->snaps_ref);
    lua_insert(L, -2);
    lua_rawseti(L, -2, (lua_Integer)gen);
    lua_pop(L, 1);
    k->snap_count++;
    if (k->snap_count > SNAPSHOTS_KEPT)
        snaps_sweep(k, gen);
}

static void snaps_drop(kuilua *k, uint64_t gen)
{
    lua_State *L = k->L;
    lua_rawgeti(L, LUA_REGISTRYINDEX, k->snaps_ref);
    if (lua_rawgeti(L, -1, (lua_Integer)gen) != LUA_TNIL && k->snap_count > 0)
        k->snap_count--;
    lua_pop(L, 1);
    lua_pushnil(L);
    lua_rawseti(L, -2, (lua_Integer)gen);
    lua_pop(L, 1);
}

/* kui changed the generation (undo or redo): put that state back. The
 * one left stays in snaps: kui keeps it for redo (or undo). */
static void follow_undo(kuilua *k)
{
    if (!k->undo || k->st.gen == k->cur_gen)
        return;
    lua_State *L = k->L;
    lua_rawgeti(L, LUA_REGISTRYINDEX, k->snaps_ref);
    int t = lua_rawgeti(L, -1, (lua_Integer)k->st.gen);
    lua_remove(L, -2);
    if (t == LUA_TNIL)                      /* kui's and ours disagree: a bug */
        luaL_error(L, "undo: state %I is no longer kept", (lua_Integer)k->st.gen);
    copy_top(L);                            /* the kept copy stays untouched */
    lua_rawseti(L, LUA_REGISTRYINDEX, k->state_ref);
    k->cur_gen = k->st.gen;
}

/* After an update: the state as it now is becomes a new generation. */
static void after_update(kuilua *k)
{
    if (!k->undo)
        return;
    if (k->st.gen != k->cur_gen) {          /* the update was an undo or a redo */
        follow_undo(k);
        return;
    }
    lua_State *L = k->L;
    lua_rawgeti(L, LUA_REGISTRYINDEX, k->state_ref);
    copy_top(L);
    uint64_t gen = ++k->next_gen;
    snaps_set(k, gen);
    if (!k->undoable)                       /* kui kept no copy of the one before */
        snaps_drop(k, k->cur_gen);
    k->cur_gen = gen;
    k->st.gen = gen;
}

/* ----------------------------------------------------------- ctl -- */

static kuilua *ctl_self(lua_State *L)
{
    kuilua **p = luaL_checkudata(L, 1, CTL_META);
    kuilua *k = *p;
    if (k == NULL || k->app == NULL || !(k->in_update || k->in_init))
        luaL_error(L, "ctl is only there in init and update");
    return k;
}

static int ctl_timer(lua_State *L)
{
    kuilua *k = ctl_self(L);
    lua_Integer ms = luaL_checkinteger(L, 2);
    luaL_checktype(L, 3, LUA_TSTRING);
    bool repeat = lua_toboolean(L, 4);
    uint32_t msg = name_number(k, L, 3);
    if (msg == 0)
        return luaL_error(L, "more than %d message names", (int)KUILUA_NAMES);
    if (ms < 1 || ms > 86400000)
        return luaL_error(L, "ctl:timer: from 1 ms to a day");
    int id = kui_timer_start(k->app, msg, (uint32_t)ms, repeat);
    if (id < 0)
        return luaL_error(L, "ctl:timer: %s", id == -E2BIG ? "too many timers" : "refused");
    lua_pushinteger(L, id);
    return 1;
}

static int ctl_stop_timer(lua_State *L)
{
    kuilua *k = ctl_self(L);
    lua_Integer id = luaL_checkinteger(L, 2);
    lua_pushboolean(L, id > 0 && id <= INT32_MAX && kui_timer_stop(k->app, (int)id));
    return 1;
}

static int ctl_quit(lua_State *L)
{
    kuilua *k = ctl_self(L);
    lua_Integer code = luaL_optinteger(L, 2, 0);
    kui_quit(k->app, code < 0 || code > 255 ? 1 : (int)code);
    return 0;
}

static int ctl_undoable(lua_State *L)
{
    kuilua *k = ctl_self(L);
    if (!k->undo)
        return luaL_error(L, "ctl:undoable: set app.undo = true first");
    if (!k->in_update)
        return luaL_error(L, "ctl:undoable: only in update");
    if (kui_undoable(k->app) == 0)
        k->undoable = true;
    return 0;
}

static int ctl_undo_redo(lua_State *L, bool redo)
{
    kuilua *k = ctl_self(L);
    if (!k->undo)
        return luaL_error(L, "set app.undo = true first");
    lua_pushboolean(L, (redo ? kui_redo(k->app) : kui_undo(k->app)) == 0);
    return 1;
}

static int ctl_undo(lua_State *L) { return ctl_undo_redo(L, false); }
static int ctl_redo(lua_State *L) { return ctl_undo_redo(L, true); }

/* A ctl or ui object for k, pushed. */
static void push_handle(kuilua *k, const char *meta)
{
    kuilua **p = lua_newuserdatauv(k->L, sizeof *p, 0);
    *p = k;
    luaL_setmetatable(k->L, meta);
}

/* ----------------------------------------------------- view, update -- */

static void view_body(kuilua *k, void *arg)
{
    kui_ui *ui = arg;
    lua_State *L = k->L;
    follow_undo(k);
    k->open_depth = 0;
    k->list_depth = 0;
    lua_newtable(L);
    lua_rawseti(L, LUA_REGISTRYINDEX, k->places_ref);
    lua_rawgeti(L, LUA_REGISTRYINDEX, k->app_ref);
    lua_getfield(L, -1, "view");
    lua_remove(L, -2);
    push_handle(k, UI_META);
    lua_rawgeti(L, LUA_REGISTRYINDEX, k->state_ref);
    k->ui = ui;
    lua_call(L, 2, 0);
    k->ui = NULL;
    if (k->open_depth != 0)                 /* only a bug of ours could leave one */
        luaL_error(L, "an element was left open");
}

static void view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    kuilua *k = user;
    memset(k->msg_kind, 0, sizeof k->msg_kind);
    if (k->failure[0] == '\0')
        (void)guarded(k, view_body, ui, k->call_ms, "view");
    k->ui = NULL;                           /* a ui the script kept is dead */
    if (k->failure[0] != '\0')
        failure_page(k, ui);
}

static const char *what_word(uint32_t what)
{
    static const char *const words[] = { "press", "activate", "expand", "collapse", "close",
                                         "toggle", "range", "range-add", "all", "current",
                                         "key", "text", "hover", "leave" };
    return what < sizeof words / sizeof words[0] ? words[what] : "other";
}

static void update_body(kuilua *k, void *arg)
{
    const struct kui_msg *m = arg;
    lua_State *L = k->L;
    follow_undo(k);
    lua_rawgeti(L, LUA_REGISTRYINDEX, k->app_ref);
    lua_getfield(L, -1, "update");
    lua_remove(L, -2);
    if (!lua_isfunction(L, -1))
        return;                             /* an app without update: a still picture */
    lua_rawgeti(L, LUA_REGISTRYINDEX, k->state_ref);
    lua_createtable(L, 0, 8);
    lua_rawgeti(L, LUA_REGISTRYINDEX, k->names_ref);
    lua_rawgeti(L, -1, (lua_Integer)m->msg);
    lua_setfield(L, -3, "name");
    lua_pop(L, 1);
    lua_pushstring(L, what_word(m->what));
    lua_setfield(L, -2, "what");
    uint8_t kind = k->msg_kind[m->msg];
    if (m->source == KUI_SOURCE_PROGRAM && m->element == 0)
        lua_pushinteger(L, m->value);       /* a timer's id, a post's value */
    else if (kind == KUI_CHECKBOX || kind == KUI_SWITCH)
        lua_pushboolean(L, m->value != 0);
    else if (kind == 0xFF)
        lua_pushinteger(L, m->value + 1);   /* a list's place, from 1 */
    else
        lua_pushinteger(L, m->value);
    lua_setfield(L, -2, "value");
    if (kind == 0xFF && (m->what == KUI_WHAT_RANGE || m->what == KUI_WHAT_RANGE_ADD)) {
        lua_pushinteger(L, m->last + 1);
        lua_setfield(L, -2, "last");
    }
    if (m->text != NULL) {
        lua_pushlstring(L, m->text, m->text_len);
        lua_setfield(L, -2, "text");
    }
    if (m->element != 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, k->places_ref);
        lua_rawgeti(L, -1, (lua_Integer)m->element);
        lua_setfield(L, -3, "place");
        lua_pop(L, 1);
    }
    lua_pushstring(L, m->source == KUI_SOURCE_AGENT ? "agent"
                      : m->source == KUI_SOURCE_PROGRAM ? "program" : "person");
    lua_setfield(L, -2, "source");
    if (m->source == KUI_SOURCE_AGENT) {
        lua_pushinteger(L, m->agent);
        lua_setfield(L, -2, "agent");
    }
    push_handle(k, CTL_META);
    k->in_update = true;
    k->undoable = false;
    lua_call(L, 3, 1);
    k->in_update = false;
    if (!lua_isnil(L, -1))                  /* update may return the new state */
        lua_rawseti(L, LUA_REGISTRYINDEX, k->state_ref);
    else
        lua_pop(L, 1);
    after_update(k);
}

static void update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)state;
    kuilua *k = user;
    if (k->failure[0] != '\0') {
        if (m->msg == KUILUA_QUIT_MSG)
            kui_quit(app, 1);
        return;
    }
    if (m->msg == 0 || m->msg > k->name_count)
        return;
    (void)guarded(k, update_body, (void *)m, k->call_ms, "update");
    k->in_update = false;
}

static void setup_body(kuilua *k, void *arg)
{
    (void)arg;
    lua_State *L = k->L;
    lua_rawgeti(L, LUA_REGISTRYINDEX, k->app_ref);
    lua_getfield(L, -1, "init");
    lua_remove(L, -2);
    if (lua_isfunction(L, -1)) {
        push_handle(k, CTL_META);
        k->in_init = true;
        lua_call(L, 1, 1);
        k->in_init = false;
        if (lua_isnil(L, -1)) {
            lua_pop(L, 1);
            lua_newtable(L);
        }
    } else {
        lua_pop(L, 1);
        lua_newtable(L);
    }
    lua_rawseti(L, LUA_REGISTRYINDEX, k->state_ref);
    if (k->undo) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, k->state_ref);
        copy_top(L);
        k->cur_gen = k->next_gen = k->st.gen = 1;
        snaps_set(k, 1);
    }
}

static int setup(kui_app *app, void *user)
{
    kuilua *k = user;
    k->app = app;
    if (k->styles != NULL) {
        /* a fresh ui: only memory can run short (the file's limits are
         * kui's own, checked when it was read) */
        int r = kui_layout_install(kui_app_ui(app), k->styles);
        if (r < 0) {
            fprintf(stderr, "kui-lua: app.styles could not be installed (%d)\n", r);
            return r;
        }
    }
    (void)guarded(k, setup_body, NULL, k->call_ms, "init");
    k->in_init = false;
    return 0;                               /* a failure shows its page */
}

/* -------------------------------------------------------- loading -- */

/* Only text chunks: the base functions that load, with mode "t". */
static int safe_load(lua_State *L)
{
    lua_settop(L, 4);
    lua_pushliteral(L, "t");
    lua_replace(L, 3);
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, 4, LUA_MULTRET);
    return lua_gettop(L);
}

static int safe_loadfile(lua_State *L)
{
    const char *name = luaL_optstring(L, 1, NULL);
    if (name == NULL)
        return luaL_error(L, "loadfile: a file's name");
    int env = !lua_isnone(L, 3) ? 3 : 0;
    if (luaL_loadfilex(L, name, "t") != LUA_OK) {
        luaL_pushfail(L);
        lua_insert(L, -2);
        return 2;
    }
    if (env != 0) {
        lua_pushvalue(L, env);
        if (!lua_setupvalue(L, -2, 1))
            lua_pop(L, 1);
    }
    return 1;
}

static int safe_dofile(lua_State *L)
{
    const char *name = luaL_checkstring(L, 1);
    lua_settop(L, 1);
    if (luaL_loadfilex(L, name, "t") != LUA_OK)
        return lua_error(L);
    lua_call(L, 0, LUA_MULTRET);
    return lua_gettop(L) - 1;
}

/* require("a.b"): FOLDER/a/b.lua, text only. */
static int searcher(lua_State *L)
{
    const char *name = luaL_checkstring(L, 1);
    const char *folder = lua_tostring(L, lua_upvalueindex(1));
    size_t n = strlen(name);
    if (n == 0 || n > 64)
        return luaL_error(L, "require: a module's name is 1 to 64 letters, digits, _ - and .");
    char path[512];
    size_t used = (size_t)snprintf(path, sizeof path, "%s/", folder != NULL ? folder : "");
    if (used + n + 5 > sizeof path)
        return luaL_error(L, "require \"%s\": the app's folder's path is too long", name);
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '_' || c == '-' || c == '.';
        if (!ok || (c == '.' && (i == 0 || i + 1 == n || name[i - 1] == '.')))
            return luaL_error(L, "require \"%s\": a module's name is letters, digits, _ - and .",
                              name);
        path[used++] = c == '.' ? '/' : c;
    }
    if (folder == NULL) {                   /* a script given alone has no modules */
        lua_pushliteral(L, "\n\tno module folder");
        return 1;
    }
    snprintf(path + used, sizeof path - used, ".lua");
    if (luaL_loadfilex(L, path, "t") != LUA_OK)
        return lua_error(L);
    lua_pushstring(L, path);
    return 2;
}

static void open_libs(lua_State *L, const char *folder)
{
    static const luaL_Reg libs[] = {
        { LUA_GNAME, luaopen_base }, { LUA_LOADLIBNAME, luaopen_package },
        { LUA_COLIBNAME, luaopen_coroutine }, { LUA_TABLIBNAME, luaopen_table },
        { LUA_IOLIBNAME, luaopen_io }, { LUA_OSLIBNAME, luaopen_os },
        { LUA_STRLIBNAME, luaopen_string }, { LUA_MATHLIBNAME, luaopen_math },
        { LUA_UTF8LIBNAME, luaopen_utf8 },
    };
    for (size_t i = 0; i < sizeof libs / sizeof libs[0]; i++) {
        luaL_requiref(L, libs[i].name, libs[i].func, 1);
        lua_pop(L, 1);
    }
    lua_getglobal(L, "load");
    lua_pushcclosure(L, safe_load, 1);
    lua_setglobal(L, "load");
    lua_pushcfunction(L, safe_loadfile);
    lua_setglobal(L, "loadfile");
    lua_pushcfunction(L, safe_dofile);
    lua_setglobal(L, "dofile");
    /* package: the preload searcher, then ours; no C modules */
    lua_getglobal(L, "package");
    lua_getfield(L, -1, "searchers");
    lua_rawgeti(L, -1, 1);
    lua_createtable(L, 2, 0);
    lua_insert(L, -2);
    lua_rawseti(L, -2, 1);
    if (folder != NULL)
        lua_pushstring(L, folder);
    else
        lua_pushnil(L);
    lua_pushcclosure(L, searcher, 1);
    lua_rawseti(L, -2, 2);
    lua_setfield(L, -3, "searchers");
    lua_pop(L, 1);
    lua_pushliteral(L, "");
    lua_setfield(L, -2, "cpath");
    lua_pushliteral(L, "");
    lua_setfield(L, -2, "path");
    lua_pushnil(L);
    lua_setfield(L, -2, "loadlib");
    lua_pop(L, 1);
}

static int test_methods(lua_State *L);
static void check(kuilua *k, bool ok, const char *what);

static void make_metatables(lua_State *L)
{
    /* ui: a method for each element of the catalogue, '-' as '_' */
    luaL_newmetatable(L, UI_META);
    lua_newtable(L);
    uint32_t count;
    const struct kui_cat_element *all = kui_catalog(&count);
    for (uint32_t i = 0; i < count; i++) {
        char name[40];
        snprintf(name, sizeof name, "%s", all[i].name);
        for (char *c = name; *c != '\0'; c++)
            if (*c == '-')
                *c = '_';
        lua_pushlightuserdata(L, (void *)&all[i]);
        lua_pushcclosure(L, ui_named, 1);
        lua_setfield(L, -2, name);
    }
    lua_pushcfunction(L, ui_element);
    lua_setfield(L, -2, "element");
    lua_setfield(L, -2, "__index");
    lua_pushliteral(L, "kui ui");
    lua_setfield(L, -2, "__metatable");
    lua_pop(L, 1);

    static const luaL_Reg ctl[] = {
        { "timer", ctl_timer }, { "stop_timer", ctl_stop_timer }, { "quit", ctl_quit },
        { "undoable", ctl_undoable }, { "undo", ctl_undo }, { "redo", ctl_redo }, { NULL, NULL },
    };
    luaL_newmetatable(L, CTL_META);
    luaL_newlib(L, ctl);
    lua_setfield(L, -2, "__index");
    lua_pushliteral(L, "kui ctl");
    lua_setfield(L, -2, "__metatable");
    lua_pop(L, 1);

    luaL_newmetatable(L, TEST_META);
    test_methods(L);
    lua_setfield(L, -2, "__index");
    lua_pushliteral(L, "kui test");
    lua_setfield(L, -2, "__metatable");
    lua_pop(L, 1);
}

/* The libraries and the metatables (protected: they allocate). */
static int init_state(lua_State *L)
{
    open_libs(L, lua_touserdata(L, 1));
    make_metatables(L);
    return 0;
}

/* app.styles: NAME.xml in the app's folder, a layout file whose classes
 * and templates the view may name (K489). Read and checked here, so a bad
 * file stops the app at loading with the file's line and reason. */
static void load_styles(lua_State *L, kuilua *k, const char *folder)
{
    const char *name = lua_tostring(L, -1);
    if (name == NULL)
        luaL_error(L, "app.styles: a file's name (a text)");
    size_t n = strlen(name);
    bool ok = n > 4 && n <= 64 && strcmp(name + n - 4, ".xml") == 0 && name[0] != '.';
    for (size_t i = 0; ok && i < n; i++) {
        char c = name[i];
        ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
             c == '_' || c == '-' || c == '.';
    }
    if (!ok)
        luaL_error(L, "app.styles: NAME.xml in the app's folder (letters, digits, _ - and ., "
                   "at most 64)");
    if (folder == NULL)
        luaL_error(L, "app.styles: a script given alone has no folder to read it from");
    char path[512];
    if ((size_t)snprintf(path, sizeof path, "%s/%s", folder, name) >= sizeof path)
        luaL_error(L, "app.styles: the app's folder's path is too long");
    /* no Lua error between here and the end: the file and buffer are freed */
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        luaL_error(L, "app.styles \"%s\": %s", name, strerror(errno));
    char *text = malloc(KUI_LAYOUT_FILE_MAX + 1);
    size_t length = text != NULL ? fread(text, 1, KUI_LAYOUT_FILE_MAX + 1, f) : 0;
    bool failed = text == NULL || ferror(f);
    fclose(f);
    if (failed) {
        free(text);
        luaL_error(L, "app.styles \"%s\": %s", name, text == NULL ? "no memory" : "not readable");
    }
    if (length > KUI_LAYOUT_FILE_MAX) {
        free(text);
        luaL_error(L, "app.styles \"%s\": over %d bytes", name, (int)KUI_LAYOUT_FILE_MAX);
    }
    struct kui_layout_error e;
    memset(&e, 0, sizeof e);
    int r = kui_layout_load(text, length, &k->styles, &e);
    free(text);
    if (r < 0)
        luaL_error(L, "app.styles \"%s\", line %d: %s", name, (int)e.line, e.message);
}

static int load_app(lua_State *L)
{
    /* 1: kuilua, 2: the options (light): pushed here, protected */
    kuilua *k = lua_touserdata(L, 1);
    const struct kuilua_options *o = lua_touserdata(L, 2);
    if (luaL_loadbufferx(L, o->source, o->length, o->chunk != NULL ? o->chunk : "main.lua",
                         "t") != LUA_OK)
        return lua_error(L);
    lua_call(L, 0, 1);
    if (!lua_istable(L, -1))
        return luaL_error(L, "the script must return its app table (return app)");
    if (lua_getfield(L, -1, "view") != LUA_TFUNCTION)
        return luaL_error(L, "the app has no view function (app.view)");
    lua_pop(L, 1);
    static const char *const fns[] = { "init", "update", "selftest" };
    for (size_t i = 0; i < sizeof fns / sizeof fns[0]; i++) {
        int t = lua_getfield(L, -1, fns[i]);
        lua_pop(L, 1);
        if (t != LUA_TNIL && t != LUA_TFUNCTION)
            return luaL_error(L, "app.%s must be a function", fns[i]);
    }
    if (lua_getfield(L, -1, "title") != LUA_TNIL) {
        const char *t = luaL_checkstring(L, -1);
        snprintf(k->title, sizeof k->title, "%s", t);
    }
    lua_pop(L, 1);
    lua_Integer w = 0, h = 0;
    if (lua_getfield(L, -1, "width") != LUA_TNIL)
        w = luaL_checkinteger(L, -1);
    if (lua_getfield(L, -2, "height") != LUA_TNIL)
        h = luaL_checkinteger(L, -1);
    lua_pop(L, 2);
    if (w < 0 || w > 4096 || h < 0 || h > 4096)
        return luaL_error(L, "app.width and app.height: 0 to 4096 points");
    k->width = (int32_t)w;
    k->height = (int32_t)h;
    lua_getfield(L, -1, "resizable");
    k->resizable = lua_isnil(L, -1) || lua_toboolean(L, -1);
    lua_getfield(L, -2, "undo");
    k->undo = lua_toboolean(L, -1);
    lua_pop(L, 2);
    if (lua_getfield(L, -1, "styles") != LUA_TNIL)
        load_styles(L, k, o->folder);
    lua_pop(L, 1);
    /* the binding's own tables, in the registry */
    k->app_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    int *refs[] = { &k->names_ref, &k->snaps_ref, &k->state_ref, &k->places_ref };
    for (size_t i = 0; i < sizeof refs / sizeof refs[0]; i++) {
        lua_newtable(L);
        *refs[i] = luaL_ref(L, LUA_REGISTRYINDEX);
    }
    return 0;
}

int kuilua_load(const struct kuilua_options *o, kuilua **out, char *why, size_t why_size)
{
    char spare[1];
    if (why == NULL || why_size == 0) {
        why = spare;
        why_size = sizeof spare;
    }
    why[0] = '\0';
    if (out == NULL || o == NULL || o->size < sizeof *o || o->source == NULL) {
        snprintf(why, why_size, "no script");
        return -EINVAL;
    }
    *out = NULL;
    if (o->length > KUILUA_SCRIPT_MAX) {
        snprintf(why, why_size, "the script is over %u bytes", (unsigned)KUILUA_SCRIPT_MAX);
        return -E2BIG;
    }
    kuilua *k = calloc(1, sizeof *k);
    if (k == NULL) {
        snprintf(why, why_size, "no memory");
        return -ENOMEM;
    }
    k->mem_max = o->memory != 0 ? o->memory : KUILUA_MEMORY;
    k->call_ms = o->call_ms != 0 ? o->call_ms : KUILUA_CALL_MS;
    k->app_ref = k->state_ref = k->names_ref = k->snaps_ref = LUA_NOREF;
    k->places_ref = LUA_NOREF;
    snprintf(k->title, sizeof k->title, "Lua app");
    k->test_w = 640;
    k->test_h = 400;
    k->L = lua_newstate(alloc, k);
    if (k->L == NULL) {
        free(k);
        snprintf(why, why_size, "no memory");
        return -ENOMEM;
    }
    lua_State *L = k->L;
    /* the libraries and the metatables, then the script, all protected */
    lua_pushcfunction(L, init_state);
    lua_pushlightuserdata(L, (void *)o->folder);
    if (lua_pcall(L, 1, 0, 0) != LUA_OK) {
        snprintf(why, why_size, "no memory for Lua");
        kuilua_free(k);
        return -ENOMEM;
    }
    lua_pushcfunction(L, traceback);
    int msgh = lua_gettop(L);
    lua_pushcfunction(L, load_app);
    lua_pushlightuserdata(L, k);
    lua_pushlightuserdata(L, (void *)o);
    k->deadline = now_ms() + k->call_ms;
    lua_sethook(L, hook, LUA_MASKCOUNT, 10000);
    int r = lua_pcall(L, 2, 0, msgh);
    lua_sethook(L, NULL, 0, 0);
    k->deadline = 0;
    if (r != LUA_OK) {
        snprintf(why, why_size, "%s", r == LUA_ERRMEM ? "not enough memory"
                                    : lua_tostring(L, -1) != NULL ? lua_tostring(L, -1)
                                    : "the script failed");
        kuilua_free(k);
        return -EINVAL;
    }
    lua_pop(L, 1);                          /* the handler */
    *out = k;
    return 0;
}

void kuilua_free(kuilua *k)
{
    if (k == NULL)
        return;
    if (k->L != NULL)
        lua_close(k->L);
    kui_layout_free(k->styles);
    free(k);
}

void kuilua_app_def(kuilua *k, struct kui_app_def *def)
{
    memset(def, 0, sizeof *def);
    def->size = sizeof *def;
    def->title = k->title;
    def->width = k->width;
    def->height = k->height;
    def->resizable = k->resizable;
    def->view = view;
    def->update = update;
    def->user = k;
    def->setup = setup;
    if (k->undo) {
        def->state = &k->st;
        def->state_size = sizeof k->st;
    }
}

const char *kuilua_failure(const kuilua *k)
{
    return k != NULL && k->failure[0] != '\0' ? k->failure : NULL;
}

/* ------------------------------------------------------ the self-test -- */

static kuilua *test_self(lua_State *L)
{
    kuilua **p = luaL_checkudata(L, 1, TEST_META);
    kuilua *k = *p;
    if (k == NULL || k->app == NULL || !k->in_selftest)
        luaL_error(L, "the test object is only there in app.selftest");
    if (k->ui != NULL || k->in_update || k->in_init)   /* kui is busy: no way back in */
        luaL_error(L, "the test object acts from app.selftest, not from view, update or init");
    return k;
}

static void pump(kuilua *k)
{
    kui_app_event(k->app, &(struct kui_event){ .size = sizeof(struct kui_event) });
    kui_app_frame(k->app, k->test_w, k->test_h);
}

static kui_id path_id(lua_State *L, int idx)
{
    const char *path = luaL_checkstring(L, idx);
    kui_id id = kui_child_id(0, kui_key("kui-root"));
    char part[64];
    size_t n = 0;
    for (const char *c = path;; c++) {
        if (*c == '/' || *c == '\0') {
            if (n == 0)
                luaL_error(L, "\"%s\": a path is keys with / between", path);
            part[n] = '\0';
            id = kui_child_id(id, kui_key(part));
            n = 0;
            if (*c == '\0')
                break;
            continue;
        }
        if (n + 1 >= sizeof part)
            luaL_error(L, "\"%s\": a key is at most 63 bytes", path);
        part[n++] = *c;
    }
    return id;
}

static int acted(lua_State *L, kuilua *k, int r)
{
    /* the words first: pumping runs update, which may act again */
    const char *why = kui_refusal(kui_app_ui(k->app));
    char words[96];
    snprintf(words, sizeof words, "%s", why[0] != 0 ? why : "refused");
    pump(k);
    lua_pushboolean(L, r == 0);
    if (r == 0)
        return 1;
    lua_pushstring(L, words);       /* kui's own words: which rule refused */
    return 2;
}

static enum kui_source test_source(const kuilua *k)
{
    return k->test_agent ? KUI_SOURCE_AGENT : KUI_SOURCE_PERSON;
}

static int t_press(lua_State *L)
{
    kuilua *k = test_self(L);
    kui_id id = path_id(L, 2);
    return acted(L, k, kui_act(kui_app_ui(k->app), id, KUI_ACT_PRESS, test_source(k),
                               k->test_agent ? 1 : 0));
}

static int t_type(lua_State *L)
{
    kuilua *k = test_self(L);
    kui_id id = path_id(L, 2);
    size_t len;
    const char *s = luaL_checklstring(L, 3, &len);
    return acted(L, k, kui_act_text(kui_app_ui(k->app), id, s, len, test_source(k),
                                    k->test_agent ? 1 : 0));
}

static int t_set(lua_State *L)
{
    kuilua *k = test_self(L);
    kui_id id = path_id(L, 2);
    lua_Integer v = luaL_checkinteger(L, 3);
    return acted(L, k, kui_act_value(kui_app_ui(k->app), id, v, test_source(k),
                                     k->test_agent ? 1 : 0));
}

static int t_choose(lua_State *L)
{
    kuilua *k = test_self(L);
    kui_id id = path_id(L, 2);
    lua_Integer place = luaL_checkinteger(L, 3);
    if (place < 1)
        return luaL_error(L, "t:choose: places start at 1");
    return acted(L, k, kui_act_choose(kui_app_ui(k->app), id, KUI_WHAT_PRESS, place - 1, 0,
                                      test_source(k), k->test_agent ? 1 : 0));
}

static int t_frame(lua_State *L)
{
    kuilua *k = test_self(L);
    lua_Integer w = luaL_optinteger(L, 2, k->test_w), h = luaL_optinteger(L, 3, k->test_h);
    if (w < 1 || w > 4096 || h < 1 || h > 4096)
        return luaL_error(L, "t:frame: 1 to 4096 pixels");
    k->test_w = (int32_t)w;
    k->test_h = (int32_t)h;
    lua_pushboolean(L, kui_app_frame(k->app, k->test_w, k->test_h) == 0);
    return 1;
}

static int t_tick(lua_State *L)
{
    kuilua *k = test_self(L);
    lua_Integer ms = luaL_checkinteger(L, 2);
    if (ms < 0 || ms > 86400000)
        return luaL_error(L, "t:tick: 0 to a day");
    k->test_now += (uint64_t)ms;
    kui_app_tick(k->app, k->test_now);
    kui_app_frame(k->app, k->test_w, k->test_h);
    return 0;
}

static int t_state(lua_State *L)
{
    kuilua *k = test_self(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, k->state_ref);
    return 1;
}

static int t_meaning(lua_State *L)
{
    kuilua *k = test_self(L);
    kui_ui *ui = kui_app_ui(k->app);
    size_t need = kui_meaning(ui, NULL, 0);
    luaL_Buffer b;
    char *p = luaL_buffinitsize(L, &b, need + 1);
    kui_meaning(ui, p, need + 1);
    luaL_pushresultsize(&b, need);
    return 1;
}

/* NAME.bmp in the golden folder (a 24-bit BMP, gfx's writer): what was
 * hashed, for a person to look at. A failure is a failed check. */
static void save_picture(kuilua *k, const char *name, const struct gfx_surface *s)
{
    char path[512];
    int n = snprintf(path, sizeof path, "%s/%s.bmp", k->golden_out, name);
    size_t size = gfx_bmp_encoded_size(s->width, s->height, false);
    void *data = size != 0 ? malloc(size) : NULL;
    int64_t made = data != NULL ? gfx_bmp_encode(s, gfx_surface_rect(s), false, data, size) : -1;
    FILE *f = n > 0 && (size_t)n < sizeof path && made > 0 ? fopen(path, "wb") : NULL;
    bool ok = f != NULL && fwrite(data, 1, (size_t)made, f) == (size_t)made;
    if (f != NULL && fclose(f) != 0)
        ok = false;
    free(data);
    check(k, ok, "the picture saved in the golden folder");
}

static bool picture_word(const char *w)
{
    size_t n = strlen(w);
    if (n == 0 || n > 40)
        return false;
    for (size_t i = 0; i < n; i++)
        if (!((w[i] >= 'a' && w[i] <= 'z') || (w[i] >= '0' && w[i] <= '9') || w[i] == '-'))
            return false;
    return true;
}

/* t:pixels([w, h [, name]]): the drawn window's FNV-1a 64 hash (the one
 * user/include/golden.h uses), as 16 hex digits. With a name and the
 * runner's --golden-out DIR, the picture is also saved as DIR/NAME.bmp. */
static int t_pixels(lua_State *L)
{
    kuilua *k = test_self(L);
    lua_Integer w = luaL_optinteger(L, 2, k->test_w), h = luaL_optinteger(L, 3, k->test_h);
    const char *name = luaL_optstring(L, 4, NULL);
    if (w < 1 || w > 2048 || h < 1 || h > 2048)
        return luaL_error(L, "t:pixels: 1 to 2048 pixels");
    if (name != NULL && !picture_word(name))
        return luaL_error(L, "t:pixels: a picture's name is 1 to 40 of a-z, 0-9 and -");
    k->test_w = (int32_t)w;
    k->test_h = (int32_t)h;
    kui_app_frame(k->app, k->test_w, k->test_h);
    uint32_t *px = calloc((size_t)w * (size_t)h, sizeof *px);
    if (px == NULL)
        return luaL_error(L, "t:pixels: no memory");
    struct gfx_surface s;
    if (!gfx_surface_init(&s, px, (int32_t)w, (int32_t)h, (int32_t)w)) {
        free(px);
        return luaL_error(L, "t:pixels: no surface");
    }
    kui_paint(kui_app_ui(k->app), &s, true);
    if (name != NULL && k->golden_out != NULL)
        save_picture(k, name, &s);
    uint64_t hash = 0xcbf29ce484222325ull;
    const uint8_t *b = (const uint8_t *)px;
    for (size_t i = 0; i < (size_t)w * (size_t)h * 4; i++) {
        hash ^= b[i];
        hash *= 0x100000001b3ull;
    }
    free(px);
    char text[17];
    snprintf(text, sizeof text, "%016llx", (unsigned long long)hash);
    lua_pushstring(L, text);
    return 1;
}

static int t_as_agent(lua_State *L)
{
    kuilua *k = test_self(L);
    k->test_agent = lua_toboolean(L, 2);
    return 0;
}

static int t_undo(lua_State *L)
{
    kuilua *k = test_self(L);
    int r = kui_undo(k->app);
    pump(k);
    lua_pushboolean(L, r == 0);
    return 1;
}

static int t_redo(lua_State *L)
{
    kuilua *k = test_self(L);
    int r = kui_redo(k->app);
    pump(k);
    lua_pushboolean(L, r == 0);
    return 1;
}

/* Who made the step an undo would take back: "person", "agent",
 * "program", or nil. */
static int t_undo_by(lua_State *L)
{
    kuilua *k = test_self(L);
    struct kui_undo_info info = { .size = sizeof info };
    if (!kui_undo_peek(k->app, false, &info)) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushstring(L, info.source == KUI_SOURCE_AGENT ? "agent"
                      : info.source == KUI_SOURCE_PROGRAM ? "program" : "person");
    return 1;
}

static int t_check(lua_State *L)
{
    kuilua *k = test_self(L);
    bool ok = lua_toboolean(L, 2);
    const char *what = luaL_optstring(L, 3, "a check");
    k->test_checks++;
    if (!ok) {
        k->test_failed++;
        lua_Debug ar;
        int line = lua_getstack(L, 1, &ar) && lua_getinfo(L, "l", &ar) ? ar.currentline : 0;
        fprintf(stderr, "selftest: FAILED (line %d): %s\n", line, what);
    }
    lua_pushboolean(L, ok);
    return 1;
}

static int test_methods(lua_State *L)
{
    static const luaL_Reg t[] = {
        { "press", t_press }, { "type", t_type }, { "set", t_set }, { "choose", t_choose },
        { "frame", t_frame }, { "tick", t_tick }, { "state", t_state },
        { "meaning", t_meaning }, { "pixels", t_pixels }, { "as_agent", t_as_agent },
        { "check", t_check }, { "undo", t_undo }, { "redo", t_redo },
        { "undo_by", t_undo_by }, { NULL, NULL },
    };
    luaL_newlib(L, t);
    return 1;
}

static void check(kuilua *k, bool ok, const char *what)
{
    k->test_checks++;
    if (!ok) {
        k->test_failed++;
        fprintf(stderr, "selftest: FAILED: %s%s%s\n", what, k->failure[0] != '\0' ? ": " : "",
                k->failure);
    }
}

static void selftest_body(kuilua *k, void *arg)
{
    (void)arg;
    lua_State *L = k->L;
    lua_rawgeti(L, LUA_REGISTRYINDEX, k->app_ref);
    lua_getfield(L, -1, "selftest");
    lua_remove(L, -2);
    if (!lua_isfunction(L, -1))
        return;
    push_handle(k, TEST_META);
    lua_call(L, 1, 0);
}

int kuilua_selftest(kuilua *k, const struct kui_theme *light, const char *golden_out)
{
    k->golden_out = golden_out;
    struct kui_app_def def;
    kuilua_app_def(k, &def);
    kui_app *app = NULL;
    k->test_checks = k->test_failed = 0;
    int r = kui_app_create(&def, &app);
    check(k, r == 0, "the app starts");
    if (r != 0)
        return (int)k->test_failed;
    kui_ui *ui = kui_app_ui(app);
    /* every app: its window in both themes, at two sizes, with no error */
    check(k, kui_app_frame(app, 640, 400) == 0 && k->failure[0] == '\0', "the view at 640 x 400");
    char probe[64];
    check(k, kui_meaning(ui, probe, sizeof probe) > 0, "a meaning tree");
    check(k, kui_app_frame(app, 320, 240) == 0 && k->failure[0] == '\0', "the view at 320 x 240");
    if (light != NULL) {
        const struct kui_theme *dark = kui_get_theme(ui);
        struct kui_theme saved = *dark;
        kui_set_theme(ui, light);
        check(k, kui_app_frame(app, 640, 400) == 0 && k->failure[0] == '\0',
              "the view in the light theme");
        kui_set_theme(ui, &saved);
    }
    kui_app_frame(app, k->test_w, k->test_h);
    /* the app's own, ten times the time: a self-test does many frames */
    if (k->failure[0] == '\0') {
        k->in_selftest = true;
        bool ok = guarded(k, selftest_body, NULL, k->call_ms * 10, "selftest");
        k->in_selftest = false;
        check(k, ok, "app.selftest ran to its end");
    }
    check(k, k->failure[0] == '\0', "no script error");
    printf("kui-lua selftest: %u checks, %u failed\n", (unsigned)k->test_checks,
           (unsigned)k->test_failed);
    kui_app_destroy(app);
    k->app = NULL;
    return (int)k->test_failed;
}
