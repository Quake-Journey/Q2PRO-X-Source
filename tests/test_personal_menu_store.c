#include "../src/client/ui/personal_menu_store.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void)
{
    pm_store_t *a = calloc(1, sizeof(*a)), *b = calloc(1, sizeof(*b));
    char *text = malloc(PM_FILE_LIMIT), *again = malloc(PM_FILE_LIMIT);
    assert(a && b && text && again);
    a->count = 2;
    strcpy(a->groups[0].name, "Графика 1; \"личное\"");
    strcpy(a->groups[1].name, "Network");
    a->groups[0].count = 1;
    pm_entry_t *e = &a->groups[0].entries[0];
    strcpy(e->menu, "g_video"); strcpy(e->key, "range:r_gamma:0.5:3:0.1");
    strcpy(e->label, "Gamma"); strcpy(e->label_ru, "Яркость"); strcpy(e->alias, "Для дуэли");
    size_t n = PM_Encode(a, text, PM_FILE_LIMIT);
    assert(n && PM_Decode(b, text, n));
    assert(!memcmp(a, b, sizeof(*a)));
    assert(PM_Encode(b, again, PM_FILE_LIMIT) == n && !memcmp(text, again, n));
    assert(!PM_Encode(a, again, 10));
    /* A newer factory/menu catalog is not an input to persistence. Missing and
     * renamed source IDs round-trip unchanged rather than being pruned. */
    strcpy(e->menu, "not_installed_in_this_profile");
    n = PM_Encode(a, text, PM_FILE_LIMIT);
    assert(PM_Decode(b, text, n) && !strcmp(b->groups[0].entries[0].menu, e->menu));
    /* Reject future versions, embedded NULs, invalid hex and incomplete writes. */
    char *version = strchr(text, '\n') - 1;
    *version = '1'; assert(PM_Decode(b, text, n)); /* Existing PO layout migrates losslessly. */
    *version = '9'; assert(!PM_Decode(b, text, n));
    n = PM_Encode(a, text, PM_FILE_LIMIT);
    assert(!PM_Decode(b, text, n - 1));
    char *hex = strchr(text, '\t') + 1;
    char saved = *hex; *hex = 'z'; assert(!PM_Decode(b, text, n)); *hex = saved;
    hex[0] = hex[1] = '0'; assert(!PM_Decode(b, text, n));
    strcpy(a->groups[0].parent, "main");
    memset(e->menu, 0, sizeof(e->menu)); memset(e->key, 0, sizeof(e->key));
    strcpy(e->menu, "@cvar"); strcpy(e->key, "gl_modulate");
    e->style = PM_SLIDER; e->minimum = 0.5f; e->maximum = 8; e->step = 0.1f;
    n = PM_Encode(a, text, PM_FILE_LIMIT);
    assert(n && PM_Decode(b, text, n) && !memcmp(a, b, sizeof(*a)));
    version = strchr(text, '\n') - 1;
    *version = '2'; assert(PM_Decode(b, text, n) && !memcmp(a, b, sizeof(*a)));
    strcpy(a->groups[0].before, "action:pushmenu options");
    n = PM_Encode(a, text, PM_FILE_LIMIT);
    assert(n && PM_Decode(b, text, n) && !memcmp(a, b, sizeof(*a)));
    version = strchr(text, '\n') - 1;
    *version = '2'; assert(!PM_Decode(b, text, n)); /* v2 must not accept a v3 anchor. */
    *version = '3'; assert(PM_Decode(b, text, n) && !memcmp(a, b, sizeof(*a)));
    /* Categories are shared records, including empty categories. A membership
     * cannot refer elsewhere or retain a competing individual location. */
    a->category_count = 2;
    strcpy(a->categories[0].name, "Графика"); strcpy(a->categories[0].parent, "main");
    strcpy(a->categories[0].before, "heading:1:Play");
    strcpy(a->categories[1].name, "Empty"); strcpy(a->categories[1].parent, "options");
    a->groups[0].category = 1;
    assert(!PM_Encode(a, text, PM_FILE_LIMIT)); /* Conflicting before anchor. */
    memset(a->groups[0].before, 0, PM_KEY);
    n = PM_Encode(a, text, PM_FILE_LIMIT);
    assert(n && PM_Decode(b, text, n) && !memcmp(a, b, sizeof(*a)));
    * (strchr(text, '\n') - 1) = '3'; assert(!PM_Decode(b, text, n));
    a->groups[0].category = 2; assert(!PM_Encode(a, text, PM_FILE_LIMIT)); /* Wrong parent. */
    a->groups[0].category = 3; assert(!PM_Encode(a, text, PM_FILE_LIMIT)); /* Missing category. */
    a->groups[0].category = 0; strcpy(a->groups[0].section, "heading:1:Play");
    n = PM_Encode(a, text, PM_FILE_LIMIT);
    assert(n && PM_Decode(b, text, n) && !memcmp(a, b, sizeof(*a)));
    e->step = 0; assert(!PM_Encode(a, text, PM_FILE_LIMIT)); e->step = 0.1f;
    /* Old v4 entries inherit factory apply behavior; explicit per-item choices
     * round-trip in v5, including factory-reference items, without any values. */
    n = PM_Encode(a, text, PM_FILE_LIMIT);
    *(strchr(text, '\n') - 1) = '4';
    assert(PM_Decode(b, text, n) && b->groups[0].entries[0].apply_mode == PM_APPLY_AUTO);
    for (int apply = PM_APPLY_LIVE; apply < PM_APPLY_MODES; apply++) {
        e->apply_mode = apply;
        n = PM_Encode(a, text, PM_FILE_LIMIT);
        assert(n && PM_Decode(b, text, n) && !memcmp(a, b, sizeof(*a)));
        *(strchr(text, '\n') - 1) = '4'; assert(!PM_Decode(b, text, n));
    }
    e->apply_mode = PM_APPLY_MODES; assert(!PM_Encode(a, text, PM_FILE_LIMIT));
    e->apply_mode = PM_APPLY_AUTO;
    /* Full supported capacity must still fit and recover every ordered entry. */
    memset(a, 0, sizeof(*a)); a->count = PM_GROUPS;
    for (int i = 0; i < PM_GROUPS; i++) {
        pm_group_t *g = &a->groups[i]; snprintf(g->name, sizeof(g->name), "Group %d", i);
        g->count = PM_ENTRIES;
        for (int j = 0; j < PM_ENTRIES; j++) {
            pm_entry_t *p = &g->entries[j];
            strcpy(p->menu, "options"); snprintf(p->key, sizeof(p->key), "action:pushmenu test_%d_%d", i, j);
            strcpy(p->label, "Unresolved link"); strcpy(p->label_ru, "Недоступная ссылка");
        }
    }
    n = PM_Encode(a, text, PM_FILE_LIMIT);
    assert(n && PM_Decode(b, text, n) && !memcmp(a, b, sizeof(*a)));
    a->groups[0].count = PM_ENTRIES + 1; assert(!PM_Encode(a, text, PM_FILE_LIMIT));
    free(a); free(b); free(text); free(again);
    puts("Personal menu storage: PASS (UTF-8/order, unknown references, corrupt/future files, capacity)");
    return 0;
}
