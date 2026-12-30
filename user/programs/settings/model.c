/*
 * model.c - the Settings app's pure computation.
 *
 * Nothing here draws or makes a system call: these functions only turn
 * numbers and text into other numbers and text. That keeps them easy to
 * check - `settings --selftest` (selftest.c) feeds them known cases - and
 * keeps the pages short.
 *
 * READING A SHELL
 * The Users and Keyboard pages get some things done by a shell (shell.c),
 * the way a person would type them in the Terminal. A program reading a
 * shell has to recognise its questions from the text alone, as the Unix
 * tool `expect` does: the shell prints "New password: " and then waits.
 * So the questions are recognised by how the output ENDS, after the
 * colour codes are taken out - never by where in the output they are,
 * which depends on how the text happened to arrive in pieces.
 *
 * THE CONNECTION TEST
 * NET_PING waits for its answer inside the kernel. Waiting a second there
 * would freeze the window for a second, so the Network page sends one
 * echo per step of its event loop, each waiting at most PING_WAIT_MS, with
 * the window drawn and answering in between. What to make of the answers
 * - go on, stop, what to say - is decided here, where it can be tested.
 */
#include "settingsapp.h"

/* ------------------------------------------------------------- search -- */

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

bool text_contains(const char *text, const char *query)
{
    size_t n = strlen(query);
    if (n == 0)
        return true;
    for (const char *p = text; *p != '\0'; p++) {
        size_t i = 0;
        while (i < n && p[i] != '\0' && lower(p[i]) == lower(query[i]))
            i++;
        if (i == n)
            return true;
    }
    return false;
}

bool text_equal(const char *a, const char *b)
{
    while (*a != '\0' && lower(*a) == lower(*b)) {
        a++;
        b++;
    }
    return lower(*a) == lower(*b);
}

int search_rank(const char *words, const char *query)
{
    size_t n = strlen(query);
    for (const char *p = words; *p != '\0'; p++) {
        bool word_start = p == words || p[-1] == ' ' || p[-1] == '-' || p[-1] == '/';
        if (!word_start)
            continue;
        size_t i = 0;
        while (i < n && p[i] != '\0' && lower(p[i]) == lower(query[i]))
            i++;
        if (i == n)
            return p == words ? 0 : 1;
    }
    return 2;
}

/* Copy n bytes of src to a SEARCH_TEXT_MAX buffer, cut if need be. */
static void copy_part(char *out, const char *src, size_t n)
{
    if (n > SEARCH_TEXT_MAX - 1)
        n = SEARCH_TEXT_MAX - 1;
    memcpy(out, src, n);
    out[n] = '\0';
}

int search_page(const char *name, const char *keywords, const char *query,
                struct search_hit *out, int max)
{
    if (max <= 0)
        return 0;
    if (text_contains(name, query)) {
        out[0].hint[0] = out[0].anchor[0] = '\0';
        return 1;
    }
    int hits = 0;
    /* Each keyword in turn: "Words" or "Words=Anchor". */
    const char *p = keywords;
    while (p != NULL && *p != '\0' && hits < max) {
        const char *end = p;
        while (*end != '\0' && *end != '|')
            end++;
        const char *equals = p;
        while (equals < end && *equals != '=')
            equals++;
        char words[SEARCH_TEXT_MAX];
        copy_part(words, p, (size_t)(equals - p));
        if (words[0] != '\0' && text_contains(words, query)) {
            struct search_hit *h = &out[hits++];
            strlcpy(h->hint, words, sizeof h->hint);
            if (equals < end)
                copy_part(h->anchor, equals + 1, (size_t)(end - equals - 1));
            else
                strlcpy(h->anchor, words, sizeof h->anchor);
        }
        p = *end == '|' ? end + 1 : end;
    }
    return hits;
}

/* ----------------------------------------------------------- calendar -- */

int calendar_first_weekday(int32_t year, int month)
{
    struct date_time dt = { year, (uint8_t)month, 1, 0, 0, 0, 0 };
    struct date_time back;
    time_from_unix(time_to_unix(&dt), &back);   /* fills in the weekday */
    return back.weekday == 0 ? 7 : back.weekday;  /* Sunday is the 7th day */
}

int calendar_rows(int32_t year, int month)
{
    int cells = calendar_first_weekday(year, month) - 1 + time_days_in_month(year, (uint8_t)month);
    return (cells + 6) / 7;
}

void month_step(int32_t *year, int *month, int delta)
{
    int m = *month - 1 + delta;
    int32_t y = *year;
    while (m < 0) {
        m += 12;
        y--;
    }
    while (m >= 12) {
        m -= 12;
        y++;
    }
    *year = y;
    *month = m + 1;
}

/* -------------------------------------------------------------- sizes -- */

void size_words(uint64_t bytes, char *out, size_t size)
{
    static const char *const units[] = { "bytes", "KB", "MB", "GB", "TB" };
    int unit = 0;
    uint64_t div = 1;
    while (unit < 4 && bytes / div >= 1024) {
        div *= 1024;
        unit++;
    }
    if (unit == 0) {
        snprintf(out, size, "%u bytes", (unsigned)bytes);
        return;
    }
    /* Tenths of the unit, rounded - in integers, so the answer is exact
     * and can't overflow (the remainder is below div <= 2^40). */
    uint64_t tenths = bytes / div * 10 + (bytes % div * 10 + div / 2) / div;
    if ((tenths + 5) / 10 >= 1024 && unit < 4) {
        /* 1023.99 KB rounds to 1024 KB: say 1 MB instead. */
        unit++;
        tenths = 10;
    }
    if (tenths >= 100 || tenths % 10 == 0)
        snprintf(out, size, "%u %s", (unsigned)((tenths + 5) / 10), units[unit]);
    else
        snprintf(out, size, "%u.%u %s", (unsigned)(tenths / 10), (unsigned)(tenths % 10),
                 units[unit]);
}

static size_t add_part(char *out, size_t size, size_t used, uint64_t n, const char *unit)
{
    if (used >= size)
        return used;
    return used + snprintf(out + used, size - used, "%s%u %s%s", used > 0 ? ", " : "",
                           (unsigned)n, unit, n == 1 ? "" : "s");
}

void format_duration(uint64_t ms, char *out, size_t size)
{
    uint64_t s = ms / 1000;
    uint64_t days = s / 86400, hours = s / 3600 % 24, minutes = s / 60 % 60, seconds = s % 60;
    size_t used = 0;
    if (size > 0)
        out[0] = '\0';
    /* The two biggest units that are there, as people say it. */
    if (days > 0) {
        used = add_part(out, size, used, days, "day");
        if (hours > 0)
            add_part(out, size, used, hours, "hour");
    } else if (hours > 0) {
        used = add_part(out, size, used, hours, "hour");
        if (minutes > 0)
            add_part(out, size, used, minutes, "minute");
    } else if (minutes > 0) {
        used = add_part(out, size, used, minutes, "minute");
        if (seconds > 0)
            add_part(out, size, used, seconds, "second");
    } else {
        add_part(out, size, used, seconds, "second");
    }
}

uint32_t usage_permille(uint64_t total, uint64_t free)
{
    if (total == 0)
        return 0;
    if (free > total)
        free = total;
    uint64_t used = total - free;
    /* used * 1000 could overflow for huge disks: divide first then. */
    if (used > UINT64_MAX / 1000)
        return (uint32_t)(used / (total / 1000));
    return (uint32_t)(used * 1000 / total);
}

void format_count(uint64_t n, char *out, size_t size)
{
    char digits[24];
    int length = snprintf(digits, sizeof digits, "%lu", (unsigned long)n);
    char text[32];
    int used = 0;
    for (int i = 0; i < length; i++) {
        if (i > 0 && (length - i) % 3 == 0)
            text[used++] = ',';
        text[used++] = digits[i];
    }
    text[used] = '\0';
    strlcpy(out, text, size);
}

/* ------------------------------------------------------------ network -- */

void format_ipv4(uint32_t address, char *out, size_t size)
{
    if (address == 0) {
        strlcpy(out, "none", size);
        return;
    }
    snprintf(out, size, "%u.%u.%u.%u", address >> 24, (address >> 16) & 0xFF,
             (address >> 8) & 0xFF, address & 0xFF);
}

void format_mac(const uint8_t mac[6], char *out, size_t size)
{
    snprintf(out, size, "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3],
             mac[4], mac[5]);
}

void format_link(uint32_t mbps, bool full_duplex, char *out, size_t size)
{
    if (mbps == 0) {
        strlcpy(out, "no link", size);
        return;
    }
    const char *duplex = full_duplex ? "full duplex" : "half duplex";
    if (mbps >= 1000 && mbps % 1000 == 0)
        snprintf(out, size, "%u Gb/s, %s", mbps / 1000, duplex);
    else
        snprintf(out, size, "%u Mb/s, %s", mbps, duplex);
}

int netmask_bits(uint32_t mask)
{
    int bits = 0;
    while (bits < 32 && (mask & (0x80000000u >> bits)) != 0)
        bits++;
    /* Everything after the ones must be zero. */
    if (bits < 32 && (mask & (0xFFFFFFFFu >> bits)) != 0)
        return -1;
    return bits;
}

const char *net_state_title(uint32_t state, uint32_t flags, bool *good)
{
    *good = state == NET_STATE_ONLINE;
    switch (state) {
    case NET_STATE_ONLINE:     return "Connected";
    case NET_STATE_LINK_UP:    return "Getting an address...";
    case NET_STATE_UNPLUGGED:
        return (flags & NET_STATUS_WIFI_PRESENT) ? "Not connected" : "Cable unplugged";
    case NET_STATE_NO_ADAPTER:
        return (flags & NET_STATUS_WIFI_PRESENT) ? "Wi-Fi is not supported"
                                                  : "No network adapter";
    default:                   return "Unknown";
    }
}

/* --------------------------------------------------------------- Wi-Fi -- */

int wifi_bars(int dbm)
{
    return dbm >= -55 ? 4 : dbm >= -65 ? 3 : dbm >= -75 ? 2 : dbm >= -85 ? 1 : 0;
}

const char *wifi_security_text(uint32_t security)
{
    switch (security) {
    case NET_WIFI_SEC_OPEN:       return "Open";
    case NET_WIFI_SEC_WPA2_PSK:   return "WPA2-Personal";
    case NET_WIFI_SEC_WPA3_SAE:   return "WPA3-Personal (not supported)";
    case NET_WIFI_SEC_ENTERPRISE: return "Enterprise (not supported)";
    case NET_WIFI_SEC_WEP:        return "WEP (not supported)";
    case NET_WIFI_SEC_WPA1:       return "WPA/TKIP (not supported)";
    default:                      return "Unknown (not supported)";
    }
}

const char *wifi_band(uint32_t mhz)
{
    if (mhz >= 2400 && mhz < 2500)
        return "2.4 GHz";
    if (mhz >= 4900 && mhz < 5925)
        return "5 GHz";
    if (mhz >= 5925 && mhz < 7200)
        return "6 GHz";
    return "";
}

static bool is_hex(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

const char *wifi_passphrase_problem(const char *text, size_t length)
{
    if (length == 64) {
        for (size_t i = 0; i < 64; i++)
            if (!is_hex(text[i]))
                return "A 64-character key must be hex digits (0-9, a-f) only.";
        return NULL;
    }
    if (length < 8)
        return "A WPA2 password has at least 8 characters.";
    if (length > 63)
        return "A WPA2 password has at most 63 characters (or is a 64-digit hex key).";
    for (size_t i = 0; i < length; i++)
        if ((unsigned char)text[i] < 32 || (unsigned char)text[i] > 126)
            return "A WPA2 password is made of plain characters (letters, digits, "
                   "punctuation, spaces).";
    return NULL;
}

bool wifi_passphrase_ok(const char *text, size_t length)
{
    return wifi_passphrase_problem(text, length) == NULL;
}

/* Which of two rows of the same network to keep, and how rows are
 * ordered: in use, then saved, then signal. */
static int wifi_rank(const struct net_wifi_bss *b)
{
    return (b->flags & NET_WIFI_BSS_CURRENT) ? 2 : (b->flags & NET_WIFI_BSS_SAVED) ? 1 : 0;
}

static bool wifi_before(const struct net_wifi_bss *a, const struct net_wifi_bss *b)
{
    int ra = wifi_rank(a), rb = wifi_rank(b);
    if (ra != rb)
        return ra > rb;
    return a->signal_dbm > b->signal_dbm;
}

int wifi_list_tidy(struct net_wifi_bss *list, int count)
{
    int n = 0;
    for (int i = 0; i < count; i++) {
        struct net_wifi_bss b = list[i];
        if (b.ssid_len == 0 || b.ssid_len > NET_WIFI_SSID_MAX)
            continue;                           /* hidden: no name to show */
        b.ssid[b.ssid_len < sizeof b.ssid ? b.ssid_len : sizeof b.ssid - 1] = '\0';
        int same = -1;
        for (int j = 0; j < n; j++)
            if (list[j].ssid_len == b.ssid_len && memcmp(list[j].ssid, b.ssid, b.ssid_len) == 0)
                same = j;
        if (same < 0) {
            list[n++] = b;
            continue;
        }
        struct net_wifi_bss *kept = &list[same];
        uint8_t flags = (uint8_t)((kept->flags | b.flags) &
                                  (NET_WIFI_BSS_CURRENT | NET_WIFI_BSS_SAVED));
        /* The access point in use, else the strongest, speaks for it. */
        bool take = (b.flags & NET_WIFI_BSS_CURRENT) ||
                    (!(kept->flags & NET_WIFI_BSS_CURRENT) && b.signal_dbm > kept->signal_dbm);
        if (take)
            *kept = b;
        kept->flags |= flags;
    }
    /* Insertion sort: a few dozen rows at most. */
    for (int i = 1; i < n; i++) {
        struct net_wifi_bss moving = list[i];
        int j = i;
        while (j > 0 && wifi_before(&moving, &list[j - 1])) {
            list[j] = list[j - 1];
            j--;
        }
        list[j] = moving;
    }
    return n;
}

const uint32_t wifi_priority_values[WIFI_PRIORITY_CHOICES] = { 4, NET_WIFI_PRIORITY_DEFAULT,
                                                               12 };

int wifi_priority_choice(uint32_t priority)
{
    int best = 0;
    uint32_t best_gap = UINT32_MAX;
    for (int i = 0; i < WIFI_PRIORITY_CHOICES; i++) {
        uint32_t v = wifi_priority_values[i];
        uint32_t gap = v > priority ? v - priority : priority - v;
        if (gap < best_gap) {           /* a tie goes to the lower one */
            best_gap = gap;
            best = i;
        }
    }
    return best;
}

const char *wifi_fail_text(uint32_t reason)
{
    switch (reason) {
    case NET_WIFI_FAIL_NOT_FOUND:   return "the network is not in range";
    case NET_WIFI_FAIL_UNSUPPORTED: return "Kovalen can't join this kind of network";
    case NET_WIFI_FAIL_AUTH:        return "the access point refused the connection";
    case NET_WIFI_FAIL_ASSOC:       return "the access point refused the connection";
    case NET_WIFI_FAIL_PASSWORD:    return "the password is wrong";
    case NET_WIFI_FAIL_TIMEOUT:     return "the access point stopped answering";
    case NET_WIFI_FAIL_DEVICE:      return "the Wi-Fi adapter failed";
    case NET_WIFI_FAIL_LOST:        return "the network went out of reach";
    case NET_WIFI_FAIL_KICKED:      return "the access point disconnected this computer";
    case NET_WIFI_FAIL_HANDSHAKE:   return "the secure connection could not be set up (trying again)";
    default:                        return "it did not work";
    }
}

/* ------------------------------------------------------- DNS servers -- */

int dns_list_parse(const char *text, uint32_t *out, int max)
{
    int count = 0;
    const char *p = text;
    for (;;) {
        while (*p == ' ' || *p == ',' || *p == ';' || *p == '\t')
            p++;
        if (*p == '\0')
            return count;
        char word[20];
        size_t n = 0;
        while (*p != '\0' && *p != ' ' && *p != ',' && *p != ';' && *p != '\t') {
            if (n + 1 >= sizeof word)
                return -1;
            word[n++] = *p++;
        }
        word[n] = '\0';
        uint32_t address;
        if (!net_parse_ipv4(word, &address) || address == 0 || address == 0xFFFFFFFFu ||
            (address >> 24) == 127 || (address >> 24) >= 224)
            return -1;
        if (count >= max)
            return -1;
        out[count++] = address;
    }
}

const char *net_error_text(int err)
{
    switch (err) {
    case 0:             return "it answered";
    case -ENODEV:       return "there is no network adapter";
    case -ENETDOWN:     return "no cable is plugged in";
    case -ENETUNREACH:  return "there is no address yet";
    case -EHOSTUNREACH: return "nobody has that address";
    case -ETIMEDOUT:    return "no answer came in time";
    case -EAGAIN:       return "too many tests at once; try again";
    case -EINVAL:       return "that is not an address one can ask";
    default:            return "it could not be asked";
    }
}

void ping_test_start(struct ping_test *t, uint32_t target)
{
    memset(t, 0, sizeof *t);
    t->target = target;
    t->running = true;
}

bool ping_test_record(struct ping_test *t, int err, uint32_t rtt_ms)
{
    if (!t->running)
        return false;
    t->sent++;
    if (err == 0) {
        if (t->answered == 0 || rtt_ms < t->rtt_min)
            t->rtt_min = rtt_ms;
        if (rtt_ms > t->rtt_max)
            t->rtt_max = rtt_ms;
        t->rtt_sum += rtt_ms;
        t->answered++;
    } else {
        t->last_error = err;
    }
    /* Asking again can't help when the network itself is missing. */
    bool hopeless = err == -ENODEV || err == -ENETDOWN || err == -ENETUNREACH ||
                    err == -EINVAL;
    if (hopeless || t->sent >= PING_ECHOES) {
        t->running = false;
        t->done = true;
        return false;
    }
    return true;
}

void ping_test_summary(const struct ping_test *t, char *out, size_t size, bool *good)
{
    char who[20];
    format_ipv4(t->target, who, sizeof who);
    *good = t->answered > 0;
    if (t->answered == 0) {
        snprintf(out, size, "The router (%s) did not answer: %s.", who,
                 net_error_text(t->last_error != 0 ? t->last_error : -ETIMEDOUT));
        return;
    }
    uint32_t average = (t->rtt_sum + (uint32_t)t->answered / 2) / (uint32_t)t->answered;
    char time[24];
    if (average == 0)
        strlcpy(time, "under 1 ms", sizeof time);
    else
        snprintf(time, sizeof time, "%u ms", average);
    if (t->answered == t->sent)
        snprintf(out, size, "The router (%s) answered %d of %d times, in %s on average.", who,
                 t->answered, t->sent, time);
    else
        snprintf(out, size, "The router (%s) answered only %d of %d times (%s on average): "
                 "the connection loses some.", who, t->answered, t->sent, time);
}

/* ------------------------------------------------------- slider scales -- */

uint32_t speed_from_permille(uint32_t permille)
{
    if (permille > 1000)
        permille = 1000;
    uint32_t speed;
    if (permille <= 500)            /* 25 .. 100 over the left half  */
        speed = INPUT_SPEED_MIN + (100 - INPUT_SPEED_MIN) * permille / 500;
    else                            /* 100 .. 400 over the right half */
        speed = 100 + (INPUT_SPEED_MAX - 100) * (permille - 500) / 500;
    speed = (speed + 2) / 5 * 5;    /* to 5 % */
    if (speed < INPUT_SPEED_MIN)
        speed = INPUT_SPEED_MIN;
    if (speed > INPUT_SPEED_MAX)
        speed = INPUT_SPEED_MAX;
    return speed;
}

uint32_t permille_from_speed(uint32_t speed)
{
    if (speed <= INPUT_SPEED_MIN)
        return 0;
    if (speed >= INPUT_SPEED_MAX)
        return 1000;
    if (speed <= 100)
        return (speed - INPUT_SPEED_MIN) * 500 / (100 - INPUT_SPEED_MIN);
    return 500 + (speed - 100) * 500 / (INPUT_SPEED_MAX - 100);
}

int choice_index(const uint32_t *choices, int count, uint32_t value)
{
    for (int i = 0; i < count; i++)
        if (choices[i] == value)
            return i;
    return -1;
}

/* ----------------------------------------------------------- accounts -- */

bool account_name_ok(const char *name)
{
    static const char *const reserved[] = {
        "root", "nobody", "login", "admin", "administrator", "system", "home", "user",
        "users", "guest", "settings",
    };
    size_t n = strlen(name);
    if (n == 0 || n >= ACCOUNT_NAME_MAX)
        return false;
    if (!((name[0] >= 'a' && name[0] <= 'z') || name[0] == '_'))
        return false;
    for (size_t i = 1; i < n; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    for (size_t i = 0; i < sizeof reserved / sizeof reserved[0]; i++)
        if (strcmp(name, reserved[i]) == 0)
            return false;
    return true;
}

const char *home_privacy_text(uint32_t mode)
{
    if (mode & (FILE_MODE_OTHER_R | FILE_MODE_OTHER_X))
        return "Everyone can look in it";
    if (mode & (FILE_MODE_GROUP_R | FILE_MODE_GROUP_X))
        return "You and your group (and root)";
    return "Only you (and root)";
}

/* ---------------------------------------------------------- wallpaper -- */

void wallpaper_geometry(int32_t image_w, int32_t image_h, int32_t screen_w, int32_t screen_h,
                        const char *fit, struct gfx_rect *src, struct gfx_rect *dst)
{
    *src = gfx_rect_make(0, 0, image_w, image_h);
    *dst = gfx_rect_make(0, 0, screen_w, screen_h);
    if (image_w <= 0 || image_h <= 0 || screen_w <= 0 || screen_h <= 0)
        return;
    /* Compare the shapes without dividing: image_w / image_h against
     * screen_w / screen_h, cross-multiplied. */
    int64_t lhs = (int64_t)image_w * screen_h;
    int64_t rhs = (int64_t)image_h * screen_w;
    if (strcmp(fit, "stretch") == 0)
        return;
    if (strcmp(fit, "fit") == 0) {
        if (lhs > rhs) {                /* wider: bands above and below */
            int32_t h = (int32_t)(rhs / image_w);
            *dst = gfx_rect_make(0, (screen_h - h) / 2, screen_w, h);
        } else if (lhs < rhs) {         /* taller: bands left and right */
            int32_t w = (int32_t)(lhs / image_h);
            *dst = gfx_rect_make((screen_w - w) / 2, 0, w, screen_h);
        }
        return;
    }
    /* fill: cut the image to the screen's shape, from its middle. */
    if (lhs > rhs) {
        int32_t w = (int32_t)(rhs / screen_h);
        *src = gfx_rect_make((image_w - w) / 2, 0, w, image_h);
    } else if (lhs < rhs) {
        int32_t h = (int32_t)(lhs / screen_w);
        *src = gfx_rect_make(0, (image_h - h) / 2, image_w, h);
    }
}

/* -------------------------------------------------------------- shell -- */

#define OSC_MAX 512

size_t transcript_clean(char *text, size_t length, size_t *pending)
{
    size_t out = 0, i = 0;
    *pending = 0;
    while (i < length) {
        unsigned char c = (unsigned char)text[i];
        if (c == 0x1B) {
            /* ESC [ parameters... final byte (0x40-0x7E): a "CSI"
             * sequence (colours, cursor moves). ESC + one other byte:
             * a short one. */
            size_t j = i + 1;
            if (j < length && text[j] == ']') {
                /* ESC ] ... BEL (or ESC \\): an "OSC" string. The shell
                 * sends two before each prompt - the folder (OSC 7) and
                 * the tab title (OSC 0) - which are not text. One cut
                 * off by a read is finished next time; one with no end
                 * in sight (longer than OSC_MAX) is dropped as it is. */
                j++;
                while (j < length && text[j] != '\x07' &&
                       !(text[j] == 0x1B && j + 1 < length && text[j + 1] == '\\'))
                    j++;
                if (j >= length || (text[j] == 0x1B && j + 1 >= length)) {
                    if (length - i <= OSC_MAX) {
                        memmove(text + out, text + i, length - i);
                        *pending = length - i;
                        return out + *pending;
                    }
                    return out;             /* runaway: drop it */
                }
                i = j + (text[j] == 0x1B ? 2 : 1);
                continue;
            }
            if (j < length && text[j] == '[') {
                j++;
                while (j < length && !((unsigned char)text[j] >= 0x40 &&
                                       (unsigned char)text[j] <= 0x7E))
                    j++;
                if (j >= length) {          /* cut off: finish it next time */
                    memmove(text + out, text + i, length - i);
                    *pending = length - i;
                    return out + *pending;
                }
                i = j + 1;
            } else if (j < length) {
                i = j + 1;
            } else {
                memmove(text + out, text + i, 1);
                *pending = 1;
                return out + 1;
            }
            continue;
        }
        if (c == '\r') {
            i++;
            continue;
        }
        if (c == '\b') {                /* the line editor stepping back */
            if (out > 0 && text[out - 1] != '\n')
                out--;
            i++;
            continue;
        }
        text[out++] = (char)c;
        i++;
    }
    return out;
}

static bool ends_with(const char *text, size_t length, const char *suffix)
{
    size_t n = strlen(suffix);
    return length >= n && memcmp(text + length - n, suffix, n) == 0;
}

/* A name is a-z 0-9 _ - only. */
static bool name_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

/* How long the shell's prompt is at the start of `line` - "alice@kovalen>
 * ", "root@kovalen:/disk/docs# " - or 0 if it doesn't start with one. A
 * name before "@kovalen" and nothing else: a line that only ends the same
 * way is not a prompt. */
static size_t prompt_length(const char *line, size_t n)
{
    size_t i = 0;
    while (i < n && name_char(line[i]))
        i++;
    if (i == 0 || n - i < 8 || memcmp(line + i, "@kovalen", 8) != 0)
        return 0;
    i += 8;
    if (i < n && line[i] == ':') {          /* the working directory */
        if (i + 1 >= n || line[i + 1] != '/')
            return 0;
        while (i + 1 < n && !((line[i] == '>' || line[i] == '#') && line[i + 1] == ' '))
            i++;
    }
    if (i + 1 < n && (line[i] == '>' || line[i] == '#') && line[i + 1] == ' ')
        return i + 2;
    return 0;
}

enum prompt prompt_at_end(const char *text, size_t length)
{
    if (ends_with(text, length, "Current password: "))
        return PROMPT_CURRENT;
    if (ends_with(text, length, "root's password: "))
        return PROMPT_ADMIN;
    if (ends_with(text, length, "New password: "))
        return PROMPT_NEW;
    if (ends_with(text, length, "The same again: "))
        return PROMPT_AGAIN;
    if (ends_with(text, length, "password: "))
        return PROMPT_OTHER;
    /* The command prompt: "alice@kovalen:/home/alice> " or, for root,
     * "root@kovalen:/# " - on a line of its own. */
    if (ends_with(text, length, "> ") || ends_with(text, length, "# ")) {
        size_t start = length;
        while (start > 0 && text[start - 1] != '\n')
            start--;
        size_t n = length - start;
        return n > 0 && prompt_length(text + start, n) == n ? PROMPT_SHELL : PROMPT_NONE;
    }
    return PROMPT_NONE;
}

/* "alice@kovalen:/disk> passwd": a prompt with the command typed after it. */
static bool is_command_line(const char *line, size_t n)
{
    for (size_t i = 0; i + 8 <= n; i++) {
        if (memcmp(line + i, "@kovalen", 8) != 0)
            continue;
        size_t start = i;               /* back over the name */
        while (start > 0 && name_char(line[start - 1]))
            start--;
        if (prompt_length(line + start, n - start) > 0)
            return true;
    }
    return false;
}

void transcript_answer(const char *text, size_t length, char *out, size_t size)
{
    if (size > 0)
        out[0] = '\0';
    /* Walk the lines backwards, skipping the final prompt and empty
     * lines; the first other line is the answer. Prompt lines with an
     * answer typed after them ("New password: ") are skipped too. */
    size_t end = length;
    while (end > 0) {
        size_t start = end;
        while (start > 0 && text[start - 1] != '\n')
            start--;
        size_t n = end - start;
        const char *line = text + start;
        bool skip = n == 0 || prompt_at_end(line, n) != PROMPT_NONE ||
                    is_command_line(line, n);
        if (!skip) {
            /* A line of spaces only says nothing either. */
            skip = true;
            for (size_t i = 0; i < n; i++)
                if (line[i] != ' ')
                    skip = false;
        }
        if (!skip) {
            size_t copy = n < size - 1 ? n : size - 1;
            memcpy(out, line, copy);
            out[copy] = '\0';
            return;
        }
        if (start == 0)
            break;
        end = start - 1;
    }
}

bool transcript_field(const char *text, size_t length, const char *label, char *out,
                      size_t size)
{
    if (size == 0)
        return false;
    size_t n = strlen(label);
    size_t start = 0;
    while (start < length) {
        size_t end = start;
        while (end < length && text[end] != '\n')
            end++;
        if (end - start >= n && memcmp(text + start, label, n) == 0) {
            size_t from = start + n, to = end;
            while (from < to && text[from] == ' ')
                from++;
            while (to > from && text[to - 1] == ' ')
                to--;
            size_t copy = to - from < size - 1 ? to - from : size - 1;
            memcpy(out, text + from, copy);
            out[copy] = '\0';
            return true;
        }
        start = end + 1;
    }
    out[0] = '\0';
    return false;
}

/* `info` prints "Kovalen 0.1-dev (stage 8) - a small x86_64 learning
 * kernel"; the shell's own greeting also starts with "Kovalen " ("Kovalen
 * shell. Type ...") - so the line wanted is the one with " - " in it. */
bool info_version(const char *text, size_t length, char *out, size_t size)
{
    static const char prefix[] = "Kovalen ";
    const size_t n = sizeof prefix - 1;
    if (size == 0)
        return false;
    size_t start = 0;
    while (start < length) {
        size_t end = start;
        while (end < length && text[end] != '\n')
            end++;
        if (end - start > n && memcmp(text + start, prefix, n) == 0) {
            for (size_t i = start + n; i + 3 <= end; i++) {
                if (memcmp(text + i, " - ", 3) != 0)
                    continue;
                size_t copy = i - (start + n);
                if (copy == 0)
                    break;
                if (copy > size - 1)
                    copy = size - 1;
                memcpy(out, text + start + n, copy);
                out[copy] = '\0';
                return true;
            }
        }
        start = end + 1;
    }
    out[0] = '\0';
    return false;
}

/* ------------------------------------------------------- installed apps -- */

/*
 * The Apps page (page_apps.c) removes an app the way a person would in
 * the Terminal: `uninstall NAME --yes` (Kondensar's program, as root;
 * `sudo` in front for anyone else, which asks root's password). What
 * Kondensar and the shell print is read here, line by line - the echoed
 * command line left out, since it holds the app's name too.
 */

bool uninstall_command(const char *name, bool delete_data, bool root, char *out, size_t size)
{
    if (size > 0)
        out[0] = '\0';
    if (name == NULL || !appconf_name_ok(name))
        return false;
    int n = snprintf(out, size, "%suninstall %s --yes%s", root ? "" : "sudo ", name,
                     delete_data ? " --delete-data" : "");
    if (n < 0 || (size_t)n >= size) {
        if (size > 0)
            out[0] = '\0';
        return false;
    }
    return true;
}

/* Does line[0..n) start with `prefix`? */
static bool line_starts(const char *line, size_t n, const char *prefix)
{
    size_t k = strlen(prefix);
    return n >= k && memcmp(line, prefix, k) == 0;
}

/* Does line[0..n) contain `part`? */
static bool line_has(const char *line, size_t n, const char *part)
{
    size_t k = strlen(part);
    for (size_t i = 0; k <= n && i + k <= n; i++)
        if (memcmp(line + i, part, k) == 0)
            return true;
    return false;
}

enum uninstall_result uninstall_verdict(const char *text, size_t length, const char *name,
                                        int *data_deleted)
{
    enum uninstall_result result = UNINSTALL_FAILED;
    bool done = false;
    int deleted = 0;
    char done_line[APPCONF_NAME_MAX + 16];
    snprintf(done_line, sizeof done_line, "%s uninstalled.", name != NULL ? name : "");
    size_t done_n = strlen(done_line);
    size_t start = 0;
    while (start < length) {
        size_t end = start;
        while (end < length && text[end] != '\n')
            end++;
        const char *line = text + start;
        size_t n = end - start;
        start = end + 1;
        if (n == 0 || is_command_line(line, n))
            continue;
        if (n == done_n && memcmp(line, done_line, n) == 0) {
            done = true;
        } else if (line_starts(line, n, "Deleted /home/")) {
            deleted++;
        } else if (line_starts(line, n, "Wrong password")) {
            result = UNINSTALL_WRONG_PASSWORD;
        } else if (line_starts(line, n, "Too many wrong passwords")) {
            result = UNINSTALL_TOO_MANY_TRIES;
        } else if (line_has(line, n, "no app of that name")) {
            result = UNINSTALL_NO_APP;
        } else if (line_has(line, n, "no apps here")) {
            result = UNINSTALL_NO_PLACE;
        } else if (line_has(line, n, "only root")) {
            result = UNINSTALL_NOT_ROOT;
        }
    }
    if (data_deleted != NULL)
        *data_deleted = done ? deleted : 0;
    return done ? UNINSTALL_DONE : result;
}

const char *uninstall_result_text(enum uninstall_result r)
{
    switch (r) {
    case UNINSTALL_DONE:           return "It was uninstalled.";
    case UNINSTALL_WRONG_PASSWORD: return "That is not root's password; nothing was removed.";
    case UNINSTALL_TOO_MANY_TRIES: return "Too many wrong passwords: wait a little, then try "
                                          "again.";
    case UNINSTALL_NO_APP:         return "No app of that name is installed: it may have been "
                                          "uninstalled already.";
    case UNINSTALL_NO_PLACE:       return "No apps here: your files are not kept on this "
                                          "stick.";
    case UNINSTALL_NOT_ROOT:       return "Only root may remove apps.";
    case UNINSTALL_FAILED:         break;
    }
    return "It was not uninstalled.";
}

/*
 * The install window (page_install.c) installs the way `install` does in
 * the Terminal - `sudo install ...` in the hidden shell - but the
 * package's path never goes into that line: it is written to a file of
 * our own, whose name is ours too (letters, digits, / . _ - only), and
 * the line names that file (`install --path-file`). So a path with a
 * quote, a semicolon or a control character installs like any other,
 * and nothing in it can be read by the shell as a command.
 */

static bool path_file_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '/' || c == '.' || c == '_' || c == '-';
}

bool install_command(const char *path_file, const char *name, const char *sha256, bool root,
                     char *out, size_t size)
{
    if (size > 0)
        out[0] = '\0';
    if (path_file == NULL || path_file[0] != '/' || name == NULL || !appconf_name_ok(name) ||
        sha256 == NULL || strlen(sha256) != 64)
        return false;
    for (const char *p = path_file; *p != '\0'; p++)
        if (!path_file_char(*p))
            return false;
    for (const char *p = sha256; *p != '\0'; p++)
        if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f')))
            return false;
    int n = snprintf(out, size, "%sinstall --path-file %s --expect %s --sha256 %s --progress --yes",
                     root ? "" : "sudo ", path_file, name, sha256);
    if (n < 0 || (size_t)n >= size) {
        if (size > 0)
            out[0] = '\0';
        return false;
    }
    return true;
}

bool install_progress(const char *text, size_t length, char *stage, size_t stage_size,
                      int *percent)
{
    static const char label[] = "Progress: ";
    const size_t k = sizeof label - 1;
    bool found = false;
    size_t start = 0;
    while (start < length) {
        size_t end = start;
        while (end < length && text[end] != '\n')
            end++;
        /* Only a whole line counts (the last one may still be coming). */
        if (end < length && end - start > k && memcmp(text + start, label, k) == 0) {
            size_t from = start + k, word = from;
            while (word < end && text[word] != ' ')
                word++;
            size_t n = word - from < stage_size - 1 ? word - from : stage_size - 1;
            memcpy(stage, text + from, n);
            stage[n] = '\0';
            int value = -1;
            if (word < end && text[word] == ' ') {
                value = 0;
                size_t i = word + 1;
                while (i < end && text[i] >= '0' && text[i] <= '9' && value <= 100)
                    value = value * 10 + (text[i++] - '0');
                if (i == word + 1 || i >= end || text[i] != '%' || value > 100)
                    value = -1;
            }
            *percent = value;
            found = true;
        }
        start = end + 1;
    }
    return found;
}

/* After "install: " in line[0..n), cut to fit, into `out`. */
static void after_prefix(const char *line, size_t n, size_t skip, char *out, size_t size)
{
    if (size == 0)
        return;
    size_t copy = n > skip ? n - skip : 0;
    if (copy > size - 1)
        copy = size - 1;
    memcpy(out, line + skip, copy);
    out[copy] = '\0';
}

enum install_result install_verdict(const char *text, size_t length, const char *name,
                                    char *detail, size_t detail_size)
{
    enum install_result result = INSTALL_FAILED;
    bool done = false, updated = false;
    if (detail_size > 0)
        detail[0] = '\0';
    char ending[APPCONF_NAME_MAX + 48];
    snprintf(ending, sizeof ending, ". Start it from the menu, or: run %s",
             name != NULL ? name : "");
    size_t ending_n = strlen(ending);
    size_t start = 0;
    while (start < length) {
        size_t end = start;
        while (end < length && text[end] != '\n')
            end++;
        const char *line = text + start;
        size_t n = end - start;
        start = end + 1;
        if (n == 0 || is_command_line(line, n))
            continue;
        if (n > ending_n && line[0] != ' ' &&
            memcmp(line + n - ending_n, ending, ending_n) == 0) {
            /* "TITLE VERSION installed. Start it ..." or "... updated. ..."
             * (not the package's description, which is indented; the
             * window also asks the kernel's list afterwards). */
            done = true;
            updated = n >= ending_n + 8 && memcmp(line + n - ending_n - 8, " updated", 8) == 0;
        } else if (line_starts(line, n, "Wrong password")) {
            result = INSTALL_WRONG_PASSWORD;
        } else if (line_starts(line, n, "Too many wrong passwords")) {
            result = INSTALL_TOO_MANY_TRIES;
        } else if (line_starts(line, n, "install: Installing apps needs your files kept")) {
            result = INSTALL_NO_PLACE;
        } else if (line_starts(line, n, "install: only root")) {
            result = INSTALL_NOT_ROOT;
        } else if (line_starts(line, n, "install: ")) {
            /* "install: FILE is refused: WHY" - the reason is what matters
             * (the file's name the window shows already). */
            bool refused = line_has(line, n, " is refused: ");
            size_t skip = 9;
            if (refused)
                for (size_t i = 9; i + 13 <= n; i++)
                    if (memcmp(line + i, " is refused: ", 13) == 0) {
                        skip = i + 13;
                        break;
                    }
            result = refused ? INSTALL_REFUSED : INSTALL_FAILED;
            after_prefix(line, n, skip, detail, detail_size);
        }
    }
    if (done)
        return updated ? INSTALL_UPDATED : INSTALL_DONE;
    return result;
}

const char *install_result_text(enum install_result r)
{
    switch (r) {
    case INSTALL_DONE:           return "It was installed: start it from the menu.";
    case INSTALL_UPDATED:        return "It was updated: start it from the menu. People's "
                                        "data of it is kept.";
    case INSTALL_WRONG_PASSWORD: return "That is not root's password; nothing was installed.";
    case INSTALL_TOO_MANY_TRIES: return "Too many wrong passwords: wait a little, then try "
                                        "again.";
    case INSTALL_NO_PLACE:       return "Apps can't be installed here: your files are not kept "
                                        "on this stick (Settings > Storage).";
    case INSTALL_NOT_ROOT:       return "Only root may install apps.";
    case INSTALL_REFUSED:        return "The package was refused; nothing was installed.";
    case INSTALL_FAILED:         break;
    }
    return "It was not installed.";
}

void install_replaces_text(const char *old_version, const char *new_version, char *out,
                           size_t size)
{
    if (old_version == NULL || old_version[0] == '\0')
        snprintf(out, size, "Nothing: it is a new app.");
    else if (new_version != NULL && strcmp(old_version, new_version) == 0)
        snprintf(out, size, "The same version, %s, already installed: installed again. "
                 "People's data of it is kept.", old_version);
    else
        snprintf(out, size, "Version %s, installed now. People's data of it is kept.",
                 old_version);
}

static int compare_apps(const struct app_row *a, const struct app_row *b)
{
    for (size_t i = 0;; i++) {
        char x = lower(a->title[i]), y = lower(b->title[i]);
        if (x != y)
            return (unsigned char)x < (unsigned char)y ? -1 : 1;
        if (x == '\0')
            break;
    }
    return strcmp(a->name, b->name);
}

void app_rows_sort(struct app_row *rows, int count)
{
    /* Insertion sort: a few dozen apps at most. */
    for (int i = 1; i < count; i++) {
        struct app_row row = rows[i];
        int j = i;
        while (j > 0 && compare_apps(&rows[j - 1], &row) > 0) {
            rows[j] = rows[j - 1];
            j--;
        }
        rows[j] = row;
    }
}

const char *program_base(const char *program)
{
    const char *slash = strrchr(program, '/');
    return slash != NULL ? slash + 1 : program;
}

/* ---- the licence index ---- */

/* Copy the n bytes at `from` into out (size bytes), cut to fit. */
static void copy_value(char *out, size_t size, const char *from, size_t n)
{
    if (n > size - 1)
        n = size - 1;
    memcpy(out, from, n);
    out[n] = '\0';
}

/* Keep `e` if it has what the page needs to show and open it. */
static bool licence_complete(const struct licence_entry *e)
{
    return e->name[0] != '\0' && e->text[0] != '\0';
}

int licence_index_parse(const char *text, size_t length, struct licence_entry *out, int max)
{
    int count = 0;
    bool open = false;              /* out[count] is being filled         */
    size_t at = 0;
    while (at < length && count < max) {
        size_t end = at;
        while (end < length && text[end] != '\n')
            end++;
        const char *line = text + at;
        size_t n = end - at;
        if (n > 0 && line[n - 1] == '\r')
            n--;
        at = end + 1;
        if (n == 0) {
            /* A blank line: the entry so far is done. */
            if (open && licence_complete(&out[count]))
                count++;
            open = false;
            continue;
        }
        const char *colon = memchr(line, ':', n);
        if (line[0] == '#' || colon == NULL)
            continue;
        if (!open) {
            memset(&out[count], 0, sizeof out[count]);
            open = true;
        }
        size_t key = (size_t)(colon - line);
        const char *value = colon + 1;
        size_t left = n - key - 1;
        while (left > 0 && *value == ' ') {
            value++;
            left--;
        }
        struct licence_entry *e = &out[count];
        if (key == 4 && memcmp(line, "name", 4) == 0)
            copy_value(e->name, sizeof e->name, value, left);
        else if (key == 7 && memcmp(line, "version", 7) == 0)
            copy_value(e->version, sizeof e->version, value, left);
        else if (key == 7 && memcmp(line, "licence", 7) == 0)
            copy_value(e->licence, sizeof e->licence, value, left);
        else if (key == 4 && memcmp(line, "text", 4) == 0)
            copy_value(e->text, sizeof e->text, value, left);
    }
    /* The last entry, when no blank line follows it. */
    if (open && count < max && licence_complete(&out[count]))
        count++;
    return count;
}

/* ------------------------------------------------- your own randomness -- */

uint32_t randomness_earned_bits(const struct hwinfo_random *start, const struct hwinfo_random *now,
                                int source)
{
    uint32_t count = now->source_count < start->source_count ? now->source_count
                                                             : start->source_count;
    if (count > HWINFO_RANDOM_SOURCES_MAX)
        count = HWINFO_RANDOM_SOURCES_MAX;
    uint64_t eighths = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (source >= 0 && (uint32_t)source != i)
            continue;
        uint64_t a = start->sources[i].earned_eighths, b = now->sources[i].earned_eighths;
        if (b > a)
            eighths += b - a;
    }
    uint64_t bits = eighths / 8;
    return bits > UINT32_MAX ? UINT32_MAX : (uint32_t)bits;
}

uint32_t randomness_seconds_left(uint32_t earned, uint32_t goal, uint32_t caps_per_s)
{
    if (earned >= goal || caps_per_s == 0)
        return 0;
    uint32_t rest = goal - earned;
    return rest / caps_per_s + (rest % caps_per_s != 0);
}

const char *randomness_seed_text(uint32_t state)
{
    switch (state) {
    case HWINFO_RANDOM_SEED_NOT_YET:       return "None: no system disk to keep one on";
    case HWINFO_RANDOM_SEED_NONE:          return "None yet: one is kept from now on";
    case HWINFO_RANDOM_SEED_COUNTED:       return "Fresh from the last shutdown: used and counted";
    case HWINFO_RANDOM_SEED_NOT_CLEAN:     return "Mixed in, not counted: the last start "
                                                  "ended without saving one";
    case HWINFO_RANDOM_SEED_OTHER_MACHINE: return "Mixed in, not counted: it was written on "
                                                  "another computer";
    case HWINFO_RANDOM_SEED_SEEN_BEFORE:   return "Mixed in, not counted: it had been read "
                                                  "before";
    case HWINFO_RANDOM_SEED_NOT_REPLACED:  return "Mixed in, not counted: it could not be "
                                                  "replaced first";
    case HWINFO_RANDOM_SEED_DAMAGED:       return "Damaged: not used, and replaced";
    case HWINFO_RANDOM_SEED_UNREADABLE:    return "The disk would not read it: not used";
    case HWINFO_RANDOM_SEED_READ_ONLY:     return "None: the system disk takes no writes";
    default:                               return "Unknown";
    }
}

void randomness_status_text(const struct hwinfo_random *r, char *out, size_t size)
{
    bool ready = (r->flags & HWINFO_RANDOM_READY) != 0;
    const char *cpu = r->cpu_source == HWINFO_RANDOM_CPU_RDSEED ? "RDSEED"
                    : r->cpu_source == HWINFO_RANDOM_CPU_RDRAND ? "RDRAND" : NULL;
    if (!ready) {
        snprintf(out, size, "Not ready yet: %u of %u bits", r->credited_bits,
                 r->ready_bits > 0 ? r->ready_bits : (uint32_t)RANDOMNESS_GOAL_BITS);
    } else if ((r->flags & HWINFO_RANDOM_CPU_COUNTED) && cpu != NULL) {
        snprintf(out, size, "Ready: the processor's generator (%s) seeded it at startup", cpu);
    } else if (r->flags & HWINFO_RANDOM_SEED_TRUSTED) {
        snprintf(out, size, "Ready: seeded by the seed saved at the last shutdown");
    } else if (r->input_bits >= r->jitter_bits) {
        snprintf(out, size, "Ready: seeded by your own typing and movements");
    } else {
        snprintf(out, size, "Ready: seeded by the processor's timing at startup");
    }
}

/* ------------------------------------------------------------- devices -- */

const char *usb_kind_text(uint32_t kinds, uint8_t device_class)
{
    if (kinds & HWINFO_USB_KEYBOARD)
        return "Keyboard";
    if (kinds & HWINFO_USB_MOUSE)
        return "Mouse";
    if (kinds & HWINFO_USB_STORAGE)
        return "Storage";
    if (kinds & HWINFO_USB_HID_OTHER)
        return "Input device";
    if (kinds & HWINFO_USB_CAMERA)
        return "Camera";
    switch (device_class) {
    case 0x01: return "Audio";
    case 0x02: return "Communications";
    case 0x06: return "Camera or scanner";
    case 0x07: return "Printer";
    case 0x09: return "Hub";
    case 0x0E: return "Video";
    case 0xE0: return "Wireless (Bluetooth)";
    default:   return "Device";
    }
}

const char *usb_speed_text(uint8_t speed)
{
    switch (speed) {
    case 1:  return "Full speed, 12 Mbit/s";
    case 2:  return "Low speed, 1.5 Mbit/s";
    case 3:  return "High speed, 480 Mbit/s";
    case 4:  return "SuperSpeed, 5 Gbit/s";
    case 5:  return "SuperSpeed+, 10 Gbit/s";
    default: return "Speed unknown";
    }
}

/* ------------------------------------- the firewall's rules (K418) -- */

bool fw_rule_is_port(const struct net_fw_rule2 *r)
{
    return r->action == NET_FW_ALLOW && r->direction == NET_FW_IN &&
           r->subject_kind == NET_FW_SUBJECT_ANY && r->duration_s == 0 &&
           r->protocol != NET_FW_PROTO_ANY;
}

void fw_rule_words(const struct net_fw_rule2 *r, uint64_t now_ms, bool hide_use, char *label,
                   size_t label_size, char *detail, size_t detail_size)
{
    /* The rule's text is the kernel's own format (abi/net.h); an app's or
     * agent's name in it is outside text, made safe to draw (K778). */
    char text[NET_FW_RULE2_TEXT_MAX];
    struct net_fw_rule2 copy = *r;
    copy.subject[sizeof copy.subject - 1] = '\0';
    net_fw_rule2_format(&copy, text, sizeof text);
    if (text[0] >= 'a' && text[0] <= 'z')
        text[0] = (char)(text[0] - 'a' + 'A');
    gfx_text_safe(text, sizeof text, label, label_size);

    const char *what = r->action == NET_FW_BLOCK ? "Blocks" : "Allows";
    const char *where = r->profiles == NET_FW_PROFILE_HOME   ? "Home networks only"
                      : r->profiles == NET_FW_PROFILE_PUBLIC ? "Public networks only"
                                                             : "every network";
    char use[96];
    if (hide_use) {
        strlcpy(use, "its use is root's to see", sizeof use);
    } else if (r->hits == 0) {
        strlcpy(use, "not used yet", sizeof use);
    } else {
        char count[32];
        format_count(r->hits, count, sizeof count);
        int n = snprintf(use, sizeof use, "used %s time%s", count, r->hits == 1 ? "" : "s");
        if (n > 0 && (size_t)n < sizeof use && r->last_used_ms != 0 && now_ms >= r->last_used_ms) {
            char ago[48];
            format_duration(now_ms - r->last_used_ms, ago, sizeof ago);
            snprintf(use + n, sizeof use - (size_t)n, ", last %s ago", ago);
        }
    }
    char ends[80] = "";
    if (r->flags & NET_FW_RULE_TEMPORARY) {
        strlcpy(ends, " - the kernel's own, until the next start", sizeof ends);
    } else if ((r->flags & NET_FW_RULE_TIMED) && r->expires_ms != 0) {
        char left[48];
        format_duration(r->expires_ms > now_ms ? r->expires_ms - now_ms : 0, left, sizeof left);
        snprintf(ends, sizeof ends, " - ends in %s", left);
    }
    snprintf(detail, detail_size, "%s - %s - %s%s", what, where, use, ends);
}

void fw_guard_words(const struct net_guard_entry *e, char *label, size_t label_size,
                    char *detail, size_t detail_size)
{
    char who[24];
    format_ipv4(e->address, who, sizeof who);
    if (e->reason == NET_GUARD_SCAN)
        snprintf(label, label_size, "%s probed %u closed port%s", who, e->ports,
                 e->ports == 1 ? "" : "s");
    else if (e->reason == NET_GUARD_FLOOD)
        snprintf(label, label_size, "%s sent a flood of new connections", who);
    else
        snprintf(label, label_size, "%s", who);
    char left[48], dropped[32];
    format_duration(e->left_ms, left, sizeof left);
    format_count(e->dropped, dropped, sizeof dropped);
    snprintf(detail, detail_size, "Blocked %s more - block %u (each repeat doubles) - %s "
             "packet%s dropped", left, e->strikes, dropped, e->dropped == 1 ? "" : "s");
}

int fw_explain_question(int direction, int kind, const char *port, const char *address,
                        const char *app, struct net_fw_explain *out, const char **why)
{
    memset(out, 0, sizeof *out);
    *why = NULL;
    if (direction < 0 || direction > 1 || kind < 0 || kind > 2) {
        *why = "Choose in or out, and TCP, UDP or a ping.";
        return -EINVAL;
    }
    out->direction = direction == 0 ? NET_FW_IN : NET_FW_OUT;
    out->protocol = kind == 0 ? NET_FW_PROTO_TCP : kind == 1 ? NET_FW_PROTO_UDP
                                                             : NET_FW_PROTO_ICMP;
    if (kind != 2) {
        /* 1-65535, digits only (no sign, no spaces). */
        uint32_t value = 0;
        size_t n = 0;
        for (; port[n] != '\0'; n++) {
            if (port[n] < '0' || port[n] > '9' || n >= 5) {
                value = 0;
                break;
            }
            value = value * 10 + (uint32_t)(port[n] - '0');
        }
        if (n == 0 || value == 0 || value > 65535) {
            *why = "Give a port from 1 to 65535.";
            return -EINVAL;
        }
        out->port = (uint16_t)value;
    }
    if (!net_parse_ipv4(address, &out->peer) || out->peer == 0) {
        *why = "Give the other computer's address, like 192.168.1.20.";
        return -EINVAL;
    }
    size_t length = strlen(app);
    if (length >= NET_FW_APP_NAME_MAX + 1) {
        *why = "An app's name is 32 characters at most.";
        return -EINVAL;
    }
    for (size_t i = 0; i < length; i++)
        if ((unsigned char)app[i] < 0x20 || app[i] == ' ' || app[i] == 0x7F) {
            *why = "An app's name has no spaces or control characters.";
            return -EINVAL;
        }
    memcpy(out->app, app, length);
    return 0;
}

/* ------------------------------------ the router's MAC (K920, K807) -- */

const struct net_arp_pin *gateway_pin_find(const struct net_arp_pin *pins, int count,
                                           uint32_t adapter, uint32_t gateway)
{
    if (gateway == 0)
        return NULL;
    if (count > NET_ARP_PINS_MAX)
        count = NET_ARP_PINS_MAX;
    for (int i = 0; i < count; i++)
        if ((pins[i].flags & NET_ARP_PIN_ACTIVE) && pins[i].adapter == adapter &&
            pins[i].address == gateway)
            return &pins[i];
    return NULL;
}
