#include "personal_menu_store.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>

/* Hex-escaped UTF-8 fields keep this versioned sidecar independent of console
 * parsing, executable cfg syntax, locale, host ABI and line-ending conversion. */
static const char header[] = "Q2PRO-X personal menus 5\n";
static const char v4_header[] = "Q2PRO-X personal menus 4\n";
static const char v3_header[] = "Q2PRO-X personal menus 3\n";
static const char v2_header[] = "Q2PRO-X personal menus 2\n";
static const char old_header[] = "Q2PRO-X personal menus 1\n";

bool PM_ValidRange(float lo, float hi, float step)
{
    return isfinite(lo) && isfinite(hi) && isfinite(step) && lo < hi &&
        step > 0 && isfinite(hi - lo) && step <= hi - lo &&
        (double)(hi - lo) / step <= 10000000;
}

static int unhex(unsigned char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool read_field(const char **cursor, const char *end, char *out,
                       size_t capacity, char delimiter)
{
    size_t n = 0;
    const char *p = *cursor;
    while (p < end && *p != delimiter) {
        if (end - p < 2 || n + 1 >= capacity) return false;
        int a = unhex((unsigned char)p[0]), b = unhex((unsigned char)p[1]);
        if (a < 0 || b < 0) return false;
        unsigned char c = (unsigned char)((a << 4) | b);
        if (c < 32 || c == 127) return false;
        out[n++] = (char)c;
        p += 2;
    }
    if (p == end) return false;
    out[n] = 0;
    *cursor = p + 1;
    return true;
}

bool PM_Decode(pm_store_t *out, const char *data, size_t size)
{
    if (!out || !data || size < sizeof(header) - 1 || size > PM_FILE_LIMIT) return false;
    bool v5 = !memcmp(data, header, sizeof(header) - 1);
    bool v4 = v5 || !memcmp(data, v4_header, sizeof(v4_header) - 1);
    bool v3 = v4 || !memcmp(data, v3_header, sizeof(v3_header) - 1);
    bool v2 = v3 || !memcmp(data, v2_header, sizeof(v2_header) - 1);
    if (!v2 && memcmp(data, old_header, sizeof(old_header) - 1)) return false;
    memset(out, 0, sizeof(*out));
    const char *p = data + sizeof(header) - 1, *end = data + size;
    while (p < end) {
        if (end - p < 2 || p[1] != '\t') return false;
        char kind = *p;
        p += 2;
        if (kind == 't' && v4) {
            if (out->count || out->category_count == PM_CATEGORIES) return false;
            pm_category_t *c = &out->categories[out->category_count++];
            if (!read_field(&p, end, c->name, sizeof(c->name), '\t') || !c->name[0] ||
                !read_field(&p, end, c->parent, sizeof(c->parent), '\t') || !c->parent[0] ||
                !read_field(&p, end, c->before, sizeof(c->before), '\n')) return false;
        } else if (kind == 'g') {
            if (out->count == PM_GROUPS) return false;
            pm_group_t *g = &out->groups[out->count++];
            if (!read_field(&p, end, g->name, sizeof(g->name), '\n') || !g->name[0])
                return false;
        } else if (kind == 'p' && v2) {
            if (!out->count) return false;
            pm_group_t *g = &out->groups[out->count - 1];
            if (g->parent[0] || g->count || !read_field(&p, end, g->parent, sizeof(g->parent), '\n')) return false;
        } else if (kind == 'b' && v3) {
            if (!out->count) return false;
            pm_group_t *g = &out->groups[out->count - 1];
            if (!g->parent[0] || g->before[0] || g->category || g->count ||
                !read_field(&p, end, g->before, sizeof(g->before), '\n') || !g->before[0]) return false;
        } else if ((kind == 's' || kind == 'k') && v4) {
            if (!out->count) return false;
            pm_group_t *g = &out->groups[out->count - 1];
            if (!g->parent[0] || g->count || g->section[0] || g->category) return false;
            if (kind == 's') {
                if (!read_field(&p, end, g->section, sizeof(g->section), '\n') || !g->section[0]) return false;
            } else {
                char value[16]; int used = 0;
                if (!read_field(&p, end, value, sizeof(value), '\n') ||
                    sscanf(value, "%d%n", &g->category, &used) != 1 || value[used] ||
                    g->before[0] || g->category < 1 || g->category > out->category_count ||
                    strcmp(g->parent, out->categories[g->category - 1].parent)) return false;
            }
        } else if (kind == 'a' && v5) {
            if (!out->count || !out->groups[out->count - 1].count) return false;
            pm_group_t *g = &out->groups[out->count - 1];
            pm_entry_t *e = &g->entries[g->count - 1];
            char value[16]; int used = 0;
            if (e->apply_mode || !read_field(&p, end, value, sizeof(value), '\n') ||
                sscanf(value, "%d%n", &e->apply_mode, &used) != 1 || value[used] ||
                e->apply_mode <= PM_APPLY_AUTO || e->apply_mode >= PM_APPLY_MODES) return false;
        } else if (kind == 'v' && v2) {
            if (!out->count || !out->groups[out->count - 1].count) return false;
            pm_group_t *g = &out->groups[out->count - 1];
            pm_entry_t *e = &g->entries[g->count - 1];
            char value[128];
            if (strcmp(e->menu, "@cvar") || !read_field(&p, end, value, sizeof(value), '\n')) return false;
            int used = 0;
            if (sscanf(value, "%d %f %f %f%n", &e->style, &e->minimum, &e->maximum, &e->step, &used) != 4 || value[used] ||
                e->style < 0 || e->style >= PM_STYLES || !PM_ValidRange(e->minimum, e->maximum, e->step)) return false;
        } else if (kind == 'i') {
            if (!out->count) return false;
            pm_group_t *g = &out->groups[out->count - 1];
            if (g->count == PM_ENTRIES) return false;
            pm_entry_t *e = &g->entries[g->count++];
            if (!read_field(&p, end, e->menu, sizeof(e->menu), '\t') || !e->menu[0] ||
                !read_field(&p, end, e->key, sizeof(e->key), '\t') || !e->key[0] ||
                !read_field(&p, end, e->label, sizeof(e->label), '\t') ||
                !read_field(&p, end, e->label_ru, sizeof(e->label_ru), '\t') ||
                !read_field(&p, end, e->alias, sizeof(e->alias), '\n')) return false;
            if (!strcmp(e->menu, "@cvar")) e->maximum = e->step = 1;
        } else return false;
    }
    return true;
}

static bool write_field(char **cursor, char *end, const char *s, size_t capacity, char delimiter)
{
    static const char hex[] = "0123456789abcdef";
    char *p = *cursor;
    for (size_t i = 0; i < capacity; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!c) {
            if (p == end) return false;
            *p++ = delimiter;
            *cursor = p;
            return true;
        }
        if (c < 32 || c == 127 || end - p < 2) return false;
        *p++ = hex[c >> 4]; *p++ = hex[c & 15];
    }
    return false;
}

size_t PM_Encode(const pm_store_t *store, char *out, size_t capacity)
{
    if (!store || !out || capacity < sizeof(header) || store->count < 0 || store->count > PM_GROUPS ||
        store->category_count < 0 || store->category_count > PM_CATEGORIES)
        return 0;
    memcpy(out, header, sizeof(header) - 1);
    char *p = out + sizeof(header) - 1, *end = out + capacity;
    for (int i = 0; i < store->category_count; i++) {
        const pm_category_t *c = &store->categories[i];
        if (!c->name[0] || !c->parent[0] || end - p < 2) return 0;
        *p++ = 't'; *p++ = '\t';
        if (!write_field(&p, end, c->name, sizeof(c->name), '\t') ||
            !write_field(&p, end, c->parent, sizeof(c->parent), '\t') ||
            !write_field(&p, end, c->before, sizeof(c->before), '\n')) return 0;
    }
    for (int i = 0; i < store->count; i++) {
        const pm_group_t *g = &store->groups[i];
        if (!g->name[0] || g->count < 0 || g->count > PM_ENTRIES || end - p < 2) return 0;
        *p++ = 'g'; *p++ = '\t';
        if (!write_field(&p, end, g->name, sizeof(g->name), '\n')) return 0;
        if (g->parent[0]) {
            if (end - p < 2) return 0;
            *p++ = 'p'; *p++ = '\t';
            if (!write_field(&p, end, g->parent, sizeof(g->parent), '\n')) return 0;
        }
        if (g->before[0]) {
            if (!g->parent[0] || end - p < 2) return 0;
            *p++ = 'b'; *p++ = '\t';
            if (!write_field(&p, end, g->before, sizeof(g->before), '\n')) return 0;
        }
        if (g->section[0] || g->category) {
            if (!g->parent[0] || end - p < 2 || (g->section[0] && g->category)) return 0;
            if (g->section[0]) {
                *p++ = 's'; *p++ = '\t';
                if (!write_field(&p, end, g->section, sizeof(g->section), '\n')) return 0;
            } else {
                if (g->before[0] || g->category < 1 || g->category > store->category_count ||
                    strcmp(g->parent, store->categories[g->category - 1].parent)) return 0;
                char value[16]; snprintf(value, sizeof(value), "%d", g->category);
                *p++ = 'k'; *p++ = '\t';
                if (!write_field(&p, end, value, sizeof(value), '\n')) return 0;
            }
        }
        for (int j = 0; j < g->count; j++) {
            const pm_entry_t *e = &g->entries[j];
            if (!e->menu[0] || !e->key[0] || end - p < 2) return 0;
            *p++ = 'i'; *p++ = '\t';
            if (!write_field(&p, end, e->menu, sizeof(e->menu), '\t') ||
                !write_field(&p, end, e->key, sizeof(e->key), '\t') ||
                !write_field(&p, end, e->label, sizeof(e->label), '\t') ||
                !write_field(&p, end, e->label_ru, sizeof(e->label_ru), '\t') ||
                !write_field(&p, end, e->alias, sizeof(e->alias), '\n')) return 0;
            if (!strcmp(e->menu, "@cvar")) {
                char value[128];
                if (e->style < 0 || e->style >= PM_STYLES || !PM_ValidRange(e->minimum, e->maximum, e->step) || end - p < 2) return 0;
                snprintf(value, sizeof(value), "%d %.9g %.9g %.9g", e->style, e->minimum, e->maximum, e->step);
                *p++ = 'v'; *p++ = '\t';
                if (!write_field(&p, end, value, sizeof(value), '\n')) return 0;
            }
            if (e->apply_mode < PM_APPLY_AUTO || e->apply_mode >= PM_APPLY_MODES) return 0;
            if (e->apply_mode != PM_APPLY_AUTO) {
                char value[16]; snprintf(value, sizeof(value), "%d", e->apply_mode);
                if (end - p < 2) return 0;
                *p++ = 'a'; *p++ = '\t';
                if (!write_field(&p, end, value, sizeof(value), '\n')) return 0;
            }
        }
    }
    return (size_t)(p - out);
}
