/* Personal menu layout only. No cvar values, executable commands or factory writes. */
#pragma once
#include <stdbool.h>
#include <stddef.h>

#define PM_GROUPS 32
#define PM_CATEGORIES 32
#define PM_ENTRIES 64
#define PM_NAME 128
#define PM_KEY 512
#define PM_FILE_LIMIT (4 * 1024 * 1024)
enum { PM_AUTO, PM_SLIDER, PM_TOGGLE, PM_NUMBER, PM_TEXT, PM_STYLES };
enum { PM_APPLY_AUTO, PM_APPLY_LIVE, PM_APPLY_ON_LEAVE, PM_APPLY_MODES };

typedef struct {
    char menu[96], key[PM_KEY];
    char label[PM_NAME], label_ru[PM_NAME], alias[PM_NAME];
    int style, apply_mode;
    float minimum, maximum, step;
} pm_entry_t;
typedef struct {
    char name[PM_NAME];
    char parent[96]; /* Optional factory parent. Empty = My menus only. */
    char before[PM_KEY]; /* Stable factory item key. Empty/missing = at end. */
    char section[PM_KEY]; /* Factory section; mutually exclusive with category. */
    int category; /* 1-based reference into the shared personal category table. */
    int count;
    pm_entry_t entries[PM_ENTRIES];
} pm_group_t;
typedef struct {
    char name[PM_NAME], parent[96], before[PM_KEY];
} pm_category_t;
typedef struct {
    int category_count;
    pm_category_t categories[PM_CATEGORIES];
    int count;
    pm_group_t groups[PM_GROUPS];
} pm_store_t;

/* Decode into a temporary store; on failure callers must retain the old file/state.
 * Unknown versions and malformed files are rejected, never silently reset. */
bool PM_Decode(pm_store_t *out, const char *data, size_t size);
size_t PM_Encode(const pm_store_t *store, char *out, size_t capacity);
bool PM_ValidRange(float minimum, float maximum, float step);
