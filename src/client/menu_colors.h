#pragma once

#include "shared/shared.h"

/* Independent, globally saved palettes. Renderer code receives colours
 * as draw parameters; it never reads UI cvars or owns their lifetime. */
typedef enum {
    MENU_COLOR_TEXT, MENU_COLOR_SELECTED_TEXT, MENU_COLOR_SECTION_TEXT,
    MENU_COLOR_TITLE, MENU_COLOR_SECTION, MENU_COLOR_SELECTION,
    MENU_COLOR_PANEL, MENU_COLOR_BACKGROUND, MENU_COLOR_ACCENT, MENU_COLOR_HINT,
    MENU_COLOR_LOGO, MENU_COLOR_LOGO_BLOOM, MENU_COLOR_LOGO_LIGHTNING,
    MENU_COLOR_MUSIC_SPECTRUM, MENU_COLOR_MUSIC_WAVE, MENU_COLOR_MUSIC_RADIAL,
    MENU_COLOR_VERSION, MENU_COLOR_VERSION_GLOW,
    MENU_COLOR_BUTTON_INTRO, MENU_COLOR_BUTTON_INTRO_MUSIC,
    MENU_COLOR_BUTTON_ONLINE, MENU_COLOR_BUTTON_OFF, MENU_COLOR_BUTTON_BACKGROUND,
    MENU_COLOR_CON_TEXT, MENU_COLOR_CON_SELECTED_TEXT, MENU_COLOR_CON_ACCENT,
    MENU_COLOR_CON_TOOLBAR, MENU_COLOR_CON_SELECTED,
    MENU_COLOR_CON_ALL, MENU_COLOR_CON_CHAT, MENU_COLOR_CON_PLAYERS, MENU_COLOR_CON_SERVER,
    MENU_COLOR_CON_SYSTEM, MENU_COLOR_CON_COMMANDS, MENU_COLOR_CON_ERRORS, MENU_COLOR_CON_DEBUG,
    MENU_COLOR_DIALOG_PANEL, MENU_COLOR_DIALOG_TITLE, MENU_COLOR_DIALOG_TEXT,
    MENU_COLOR_DIALOG_ACCENT, MENU_COLOR_DIALOG_BUTTON, MENU_COLOR_DIALOG_SELECTED,
    MENU_COLOR_DIALOG_BUTTON_TEXT, MENU_COLOR_DIALOG_SELECTED_TEXT,
    MENU_COLOR_DIALOG_FIELD, MENU_COLOR_DIALOG_FIELD_TEXT, MENU_COLOR_DIALOG_ERROR,
    MENU_COLOR_WINDOW_PANEL, MENU_COLOR_WINDOW_HEADER, MENU_COLOR_WINDOW_TITLE, MENU_COLOR_WINDOW_TEXT, MENU_COLOR_WINDOW_MUTED, MENU_COLOR_WINDOW_ACCENT, MENU_COLOR_WINDOW_BORDER, MENU_COLOR_WINDOW_BUTTON, MENU_COLOR_WINDOW_HOVER, MENU_COLOR_WINDOW_BUTTON_TEXT, MENU_COLOR_WINDOW_SELECTION, MENU_COLOR_WINDOW_SELECTED_TEXT, MENU_COLOR_WINDOW_FIELD, MENU_COLOR_WINDOW_FIELD_TEXT, MENU_COLOR_WINDOW_SCROLLBAR, MENU_COLOR_WINDOW_SUCCESS, MENU_COLOR_WINDOW_WARNING, MENU_COLOR_WINDOW_ERROR,
    MENU_COLOR_COUNT
} menu_color_role_t;

void MenuColors_Init(void);
bool MenuColors_Custom(menu_color_role_t role);
bool MenuColors_VersionAnimated(void);
/* Preserve the caller's opacity, including animated fade and menu alpha. */
uint32_t MenuColors_Get(menu_color_role_t role, uint32_t fallback);
void MenuColors_RGB(menu_color_role_t role, vec3_t rgb);
bool MenuColors_DrawLogo(int width, int height, int x, int y, int w, int h,
                        qhandle_t pic, float alpha, menu_color_role_t role);
/* Keep each consumer's existing font and exact build text. ASCII build label;
 * no changes to hit testing, layout, version data or the clock beside it. */
void MenuColors_DrawVersion(int x, int y, int height, const char *text,
    int (*width)(const char *, int), void (*draw)(int, int, int, const char *));

/* The same named choices are used by every appearance picker. */
typedef struct { const char *en, *ru, *value; } menu_named_color_t;
const menu_named_color_t *MenuColors_Palette(int *count);
typedef enum { MENU_SIZE_TITLE, MENU_SIZE_SECTION, MENU_SIZE_ITEM, MENU_SIZE_SELECTED } menu_size_role_t;
float MenuColors_Size(menu_size_role_t role);
unsigned MenuColors_LayoutRevision(void);
unsigned MenuColors_ColorRevision(void);
int MenuColors_SelectionStyle(void);
bool MenuColors_Shadow(uint32_t *color, int *distance, int *softness);
int MenuColors_SettingCount(void);
cvar_t *MenuColors_Setting(int index);

const char *MenuColors_DisplayName(const char *hex, const char *fallback, bool russian);

typedef enum { MENU_DIALOG_TITLE, MENU_DIALOG_TEXT, MENU_DIALOG_BUTTON } menu_dialog_size_t;
float MenuColors_DialogSize(menu_dialog_size_t role);
