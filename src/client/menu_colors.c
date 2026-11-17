#include "client.h"
#include "menu_colors.h"

static cvar_t *defaults[8], *colors[MENU_COLOR_COUNT];
static cvar_t *version_effect, *version_glow, *version_speed;
static cvar_t *size_default, *sizes[4], *shadow_enable, *shadow_color;
static cvar_t *shadow_opacity, *shadow_distance, *shadow_softness, *selection_style;
static cvar_t *dialog_sizes[3];
static unsigned layout_revision;
static unsigned color_revision;
static void palette_changed(cvar_t *var) { (void)var; color_revision++; }
unsigned MenuColors_ColorRevision(void) { return color_revision; }
static void layout_changed(cvar_t *var) { (void)var; layout_revision++; }
static uint32_t parsed[MENU_COLOR_COUNT];

static int palette(menu_color_role_t role)
{
    return role < MENU_COLOR_LOGO ? 0 : role < MENU_COLOR_MUSIC_SPECTRUM ? 1
         : role < MENU_COLOR_VERSION ? 2 : role < MENU_COLOR_BUTTON_INTRO ? 3
         : role < MENU_COLOR_CON_TEXT ? 4 : role < MENU_COLOR_DIALOG_PANEL ? 5 : role < MENU_COLOR_WINDOW_PANEL ? 6 : 7;
}

static void color_changed(cvar_t *var)
{
    color_revision++;
    for (int i = 0; i < MENU_COLOR_COUNT; i++) {
        if (colors[i] != var) continue;
        color_t c = {.u32=U32_WHITE};
        if (!SCR_ParseColor(var->string, &c))
            SCR_ParseColor(var->default_string, &c);
        parsed[i] = c.u32 & 0x00ffffffu;
        return;
    }
}

void MenuColors_Init(void)
{
    const int flags = CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL;
    defaults[0] = Cvar_Get("cl_menu_colors_default", "1", flags);
    defaults[1] = Cvar_Get("cl_menu_logo_colors_default", "1", flags);
    defaults[2] = Cvar_Get("cl_music_visualization_colors_default", "1", flags);
    defaults[3] = Cvar_Get("cl_menu_version_default", "1", flags);
    defaults[4] = Cvar_Get("cl_menu_button_colors_default", "1", flags);
    colors[MENU_COLOR_TEXT] = Cvar_Get("cl_menu_color_text", "#ffffff", flags);
    colors[MENU_COLOR_SELECTED_TEXT] = Cvar_Get("cl_menu_color_selected_text", "#ffffff", flags);
    colors[MENU_COLOR_SECTION_TEXT] = Cvar_Get("cl_menu_color_section_text", "#bee6ff", flags);
    colors[MENU_COLOR_TITLE] = Cvar_Get("cl_menu_color_title", "#96d7ff", flags);
    colors[MENU_COLOR_SECTION] = Cvar_Get("cl_menu_color_section", "#264669", flags);
    colors[MENU_COLOR_SELECTION] = Cvar_Get("cl_menu_color_selection", "#377dcd", flags);
    colors[MENU_COLOR_PANEL] = Cvar_Get("cl_menu_color_panel", "#12161e", flags);
    colors[MENU_COLOR_BACKGROUND] = Cvar_Get("cl_menu_color_background", "#080a0e", flags);
    colors[MENU_COLOR_ACCENT] = Cvar_Get("cl_menu_color_accent", "#8cc8ff", flags);
    colors[MENU_COLOR_HINT] = Cvar_Get("cl_menu_color_hint", "#b4dcff", flags);
    colors[MENU_COLOR_LOGO] = Cvar_Get("cl_menu_logo_color", "#5e91de", flags);
    colors[MENU_COLOR_LOGO_BLOOM] = Cvar_Get("cl_menu_logo_bloom_color", "#3399ff", flags);
    colors[MENU_COLOR_LOGO_LIGHTNING] = Cvar_Get("cl_menu_logo_lightning_color", "#10ccff", flags);
    colors[MENU_COLOR_MUSIC_SPECTRUM] = Cvar_Get("cl_music_visualization_spectrum_color", "#10ccff", flags);
    colors[MENU_COLOR_MUSIC_WAVE] = Cvar_Get("cl_music_visualization_wave_color", "#10ccff", flags);
    colors[MENU_COLOR_MUSIC_RADIAL] = Cvar_Get("cl_music_visualization_radial_color", "#10ccff", flags);
    colors[MENU_COLOR_VERSION] = Cvar_Get("cl_menu_version_color", "#00ffff", flags);
    colors[MENU_COLOR_VERSION_GLOW] = Cvar_Get("cl_menu_version_glow_color", "#10ccff", flags);
    colors[MENU_COLOR_BUTTON_INTRO] = Cvar_Get("cl_menu_button_intro_color", "#5e91de", flags);
    colors[MENU_COLOR_BUTTON_INTRO_MUSIC] = Cvar_Get("cl_menu_button_intro_music_color", "#5e91de", flags);
    colors[MENU_COLOR_BUTTON_ONLINE] = Cvar_Get("cl_menu_button_online_color", "#5e91de", flags);
    colors[MENU_COLOR_BUTTON_OFF] = Cvar_Get("cl_menu_button_off_color", "#808080", flags);
    colors[MENU_COLOR_BUTTON_BACKGROUND] = Cvar_Get("cl_menu_button_background_color", "#12161e", flags);
    version_effect = Cvar_Get("cl_menu_version_effect", "0", flags);
    version_glow = Cvar_Get("cl_menu_version_glow", "0.5", flags);
    version_speed = Cvar_Get("cl_menu_version_speed", "1", flags);
    defaults[5] = Cvar_Get("con_colors_default", "1", flags);
    size_default = Cvar_Get("cl_menu_sizes_default", "1", flags);
    sizes[MENU_SIZE_TITLE] = Cvar_Get("cl_menu_size_title", "1", flags);
    sizes[MENU_SIZE_SECTION] = Cvar_Get("cl_menu_size_section", "1", flags);
    sizes[MENU_SIZE_ITEM] = Cvar_Get("cl_menu_size_item", "1", flags);
    sizes[MENU_SIZE_SELECTED] = Cvar_Get("cl_menu_size_selected", "1", flags);
    shadow_enable = Cvar_Get("cl_menu_text_shadow", "0", flags);
    shadow_color = Cvar_Get("cl_menu_shadow_color", "#000000", flags);
    shadow_opacity = Cvar_Get("cl_menu_shadow_opacity", "0.7", flags);
    shadow_distance = Cvar_Get("cl_menu_shadow_distance", "1", flags);
    shadow_softness = Cvar_Get("cl_menu_shadow_softness", "0", flags);
    selection_style = Cvar_Get("cl_menu_selection_style", "0", flags);
    size_default->changed = layout_changed;
    for (int i = 0; i < 4; i++) sizes[i]->changed = layout_changed;
    colors[MENU_COLOR_CON_TEXT] = Cvar_Get("con_color_text", "#e6ebf2", flags);
    colors[MENU_COLOR_CON_SELECTED_TEXT] = Cvar_Get("con_color_selected_text", "#ffffff", flags);
    colors[MENU_COLOR_CON_ACCENT] = Cvar_Get("con_color_accent", "#ffde72", flags);
    colors[MENU_COLOR_CON_TOOLBAR] = Cvar_Get("con_color_toolbar", "#26466e", flags);
    colors[MENU_COLOR_CON_SELECTED] = Cvar_Get("con_color_selected", "#377dcd", flags);
    colors[MENU_COLOR_CON_ALL] = Cvar_Get("con_color_all", "#3e485c", flags);
    colors[MENU_COLOR_CON_CHAT] = Cvar_Get("con_color_chat", "#24643e", flags);
    colors[MENU_COLOR_CON_PLAYERS] = Cvar_Get("con_color_players", "#684f20", flags);
    colors[MENU_COLOR_CON_SERVER] = Cvar_Get("con_color_server", "#264a70", flags);
    colors[MENU_COLOR_CON_SYSTEM] = Cvar_Get("con_color_system", "#50376c", flags);
    colors[MENU_COLOR_CON_COMMANDS] = Cvar_Get("con_color_commands", "#275d64", flags);
    colors[MENU_COLOR_CON_ERRORS] = Cvar_Get("con_color_errors", "#823028", flags);
    colors[MENU_COLOR_CON_DEBUG] = Cvar_Get("con_color_debug", "#565656", flags);
    defaults[6] = Cvar_Get("cl_menu_dialog_default", "1", flags);
    colors[MENU_COLOR_DIALOG_PANEL] = Cvar_Get("cl_menu_dialog_color_panel", "#11161d", flags);
    colors[MENU_COLOR_DIALOG_TITLE] = Cvar_Get("cl_menu_dialog_color_title", "#eef7ff", flags);
    colors[MENU_COLOR_DIALOG_TEXT] = Cvar_Get("cl_menu_dialog_color_text", "#c8dae8", flags);
    colors[MENU_COLOR_DIALOG_ACCENT] = Cvar_Get("cl_menu_dialog_color_accent", "#78cdf5", flags);
    colors[MENU_COLOR_DIALOG_BUTTON] = Cvar_Get("cl_menu_dialog_color_button", "#1e3646", flags);
    colors[MENU_COLOR_DIALOG_SELECTED] = Cvar_Get("cl_menu_dialog_color_selected", "#2a5c76", flags);
    colors[MENU_COLOR_DIALOG_BUTTON_TEXT] = Cvar_Get("cl_menu_dialog_color_button_text", "#eef7ff", flags);
    colors[MENU_COLOR_DIALOG_SELECTED_TEXT] = Cvar_Get("cl_menu_dialog_color_selected_text", "#ffffff", flags);
    colors[MENU_COLOR_DIALOG_FIELD] = Cvar_Get("cl_menu_dialog_color_field", "#070b10", flags);
    colors[MENU_COLOR_DIALOG_FIELD_TEXT] = Cvar_Get("cl_menu_dialog_color_field_text", "#ebf8ff", flags);
    colors[MENU_COLOR_DIALOG_ERROR] = Cvar_Get("cl_menu_dialog_color_error", "#ffb996", flags);
    defaults[7] = Cvar_Get("cl_window_colors_default", "1", flags);
    colors[MENU_COLOR_WINDOW_PANEL] = Cvar_Get("cl_window_color_panel", "#10141c", flags);
    colors[MENU_COLOR_WINDOW_HEADER] = Cvar_Get("cl_window_color_header", "#1c283c", flags);
    colors[MENU_COLOR_WINDOW_TITLE] = Cvar_Get("cl_window_color_title", "#78c8ff", flags);
    colors[MENU_COLOR_WINDOW_TEXT] = Cvar_Get("cl_window_color_text", "#e0e6f0", flags);
    colors[MENU_COLOR_WINDOW_MUTED] = Cvar_Get("cl_window_color_muted", "#8a94a4", flags);
    colors[MENU_COLOR_WINDOW_ACCENT] = Cvar_Get("cl_window_color_accent", "#60b2e0", flags);
    colors[MENU_COLOR_WINDOW_BORDER] = Cvar_Get("cl_window_color_border", "#506078", flags);
    colors[MENU_COLOR_WINDOW_BUTTON] = Cvar_Get("cl_window_color_button", "#282d41", flags);
    colors[MENU_COLOR_WINDOW_HOVER] = Cvar_Get("cl_window_color_hover", "#3c4664", flags);
    colors[MENU_COLOR_WINDOW_BUTTON_TEXT] = Cvar_Get("cl_window_color_button_text", "#d2e1ff", flags);
    colors[MENU_COLOR_WINDOW_SELECTION] = Cvar_Get("cl_window_color_selection", "#2d3c5f", flags);
    colors[MENU_COLOR_WINDOW_SELECTED_TEXT] = Cvar_Get("cl_window_color_selected_text", "#ffffff", flags);
    colors[MENU_COLOR_WINDOW_FIELD] = Cvar_Get("cl_window_color_field", "#12121c", flags);
    colors[MENU_COLOR_WINDOW_FIELD_TEXT] = Cvar_Get("cl_window_color_field_text", "#e6ebf5", flags);
    colors[MENU_COLOR_WINDOW_SCROLLBAR] = Cvar_Get("cl_window_color_scrollbar", "#465878", flags);
    colors[MENU_COLOR_WINDOW_SUCCESS] = Cvar_Get("cl_window_color_success", "#68d690", flags);
    colors[MENU_COLOR_WINDOW_WARNING] = Cvar_Get("cl_window_color_warning", "#ebb43c", flags);
    colors[MENU_COLOR_WINDOW_ERROR] = Cvar_Get("cl_window_color_error", "#e85c5c", flags);
    dialog_sizes[0] = Cvar_Get("cl_menu_dialog_size_title", "1", flags);
    dialog_sizes[1] = Cvar_Get("cl_menu_dialog_size_text", "1", flags);
    dialog_sizes[2] = Cvar_Get("cl_menu_dialog_size_button", "1", flags);
    for (int i = 0; i < MENU_COLOR_COUNT; i++) {
        colors[i]->changed = color_changed;
        color_changed(colors[i]);
    }
    for (int i = 0; i < q_countof(defaults); i++) defaults[i]->changed = palette_changed;
}

/* New windows inherit an already selected menu theme until explicitly edited.
 * Stock colours and each component's opacity remain unchanged on defaults. */
static menu_color_role_t window_source(menu_color_role_t role)
{
    static const menu_color_role_t sources[] = {MENU_COLOR_PANEL,MENU_COLOR_SECTION,MENU_COLOR_TITLE,MENU_COLOR_TEXT,MENU_COLOR_HINT,MENU_COLOR_ACCENT,MENU_COLOR_ACCENT,MENU_COLOR_SECTION,MENU_COLOR_SELECTION,MENU_COLOR_TEXT,MENU_COLOR_SELECTION,MENU_COLOR_SELECTED_TEXT,MENU_COLOR_BACKGROUND,MENU_COLOR_TEXT,MENU_COLOR_ACCENT,MENU_COLOR_COUNT,MENU_COLOR_COUNT,MENU_COLOR_COUNT};
    return sources[role - MENU_COLOR_WINDOW_PANEL];
}

/* Default dialog styling follows the chosen menu palette, just like browser
 * chrome. If the menu itself is stock, preserve each caller's original colour.
 * Custom dialog colours remain independent when their default switch is off. */
static menu_color_role_t dialog_source(menu_color_role_t role)
{
    static const menu_color_role_t sources[] = {
        MENU_COLOR_PANEL, MENU_COLOR_TITLE, MENU_COLOR_TEXT, MENU_COLOR_ACCENT,
        MENU_COLOR_SECTION, MENU_COLOR_SELECTION, MENU_COLOR_TEXT,
        MENU_COLOR_SELECTED_TEXT, MENU_COLOR_BACKGROUND, MENU_COLOR_TEXT,
        MENU_COLOR_ACCENT
    };
    return sources[role - MENU_COLOR_DIALOG_PANEL];
}

bool MenuColors_Custom(menu_color_role_t role)
{
    if (role >= MENU_COLOR_DIALOG_PANEL && role < MENU_COLOR_WINDOW_PANEL &&
        defaults[6] && defaults[6]->integer)
        return MenuColors_Custom(dialog_source(role));
    if (role >= MENU_COLOR_WINDOW_PANEL && role < MENU_COLOR_COUNT &&
        defaults[7] && defaults[7]->integer) {
        menu_color_role_t source = window_source(role);
        return source < MENU_COLOR_COUNT && MenuColors_Custom(source);
    }
    return role >= 0 && role < MENU_COLOR_COUNT && defaults[palette(role)] &&
           !defaults[palette(role)]->integer;
}

bool MenuColors_VersionAnimated(void)
{
    return MenuColors_Custom(MENU_COLOR_VERSION) && version_effect->integer >= 2;
}

uint32_t MenuColors_Get(menu_color_role_t role, uint32_t fallback)
{
    if (role >= MENU_COLOR_DIALOG_PANEL && role < MENU_COLOR_WINDOW_PANEL &&
        defaults[6] && defaults[6]->integer)
        return MenuColors_Get(dialog_source(role), fallback);
    if (role >= MENU_COLOR_WINDOW_PANEL && role < MENU_COLOR_COUNT &&
        defaults[7] && defaults[7]->integer) {
        menu_color_role_t source = window_source(role);
        return source < MENU_COLOR_COUNT ? MenuColors_Get(source, fallback) : fallback;
    }
    return MenuColors_Custom(role) ? parsed[role] | (fallback & 0xff000000u) : fallback;
}

void MenuColors_RGB(menu_color_role_t role, vec3_t rgb)
{
    color_t c = {.u32 = MenuColors_Get(role, U32_WHITE)};
    for (int i = 0; i < 3; i++) rgb[i] = c.u8[i] / 255.0f;
}

bool MenuColors_DrawLogo(int width, int height, int x, int y, int w, int h,
                        qhandle_t pic, float alpha, menu_color_role_t role)
{
    if (!MenuColors_Custom(role) || !R_PrewarmStartupIntroMenuEffect()) return false;
    r_menu_logo_colors_t c = {.custom=true};
    MenuColors_RGB(role,c.logo);
    MenuColors_RGB(MENU_COLOR_LOGO_BLOOM,c.bloom);
    MenuColors_RGB(MENU_COLOR_LOGO_LIGHTNING,c.lightning);
    if (alpha > 0)
        R_DrawStartupIntroMenuEffect(R_STARTUP_MENU_LOGO_TINT, pic,
            width,height,x,y,w,h,0,0,10,alpha,-1,0,&c);
    return true;
}

void MenuColors_DrawVersion(int x, int y, int height, const char *text,
    int (*width)(const char *, int), void (*draw)(int, int, int, const char *))
{
    int len = min((int)strlen(text), MAX_STRING_CHARS - 1);
    if (!MenuColors_Custom(MENU_COLOR_VERSION)) {
        R_SetColor(U32_CYAN);
        draw(x, y, len, text);
        return;
    }
    int effect = Q_clip(version_effect->integer, 0, 5);
    float speed = isfinite(version_speed->value) ? Q_clipf(version_speed->value, .1f, 3) : 1;
    float strength = isfinite(version_glow->value) ? Q_clipf(version_glow->value, 0, 1) : .5f;
    float t = (Sys_Milliseconds() % 120000u) * .001f * speed;
    bool glow = effect == 1 || effect == 4 || effect == 5;
    bool glint = effect == 2 || effect == 4;
    bool rainbow = effect == 3 || effect == 5;
    int radius = max(1, height / 8);
    const int offsets[8][2] = {{-1,0},{1,0},{0,-1},{0,1},{-1,-1},{-1,1},{1,-1},{1,1}};
    for (int i = 0; i < len; i++) {
        float pos = (float)i / max(len - 1, 1);
        color_t c = {.u32 = MenuColors_Get(MENU_COLOR_VERSION, U32_WHITE)};
        if (rainbow) {
            for (int k = 0; k < 3; k++)
                c.u8[k] = Q_rint(255 * (.56f + .44f * cosf(2*M_PIf*(pos - t*.18f + k/3.f))));
        } else if (glint) {
            float d = (pos - (fmodf(t * .3f, 1.5f) - .25f)) / .07f;
            float shine = expf(-d*d);
            for (int k = 0; k < 3; k++) c.u8[k] += Q_rint((255 - c.u8[k]) * shine);
        }
        if (glow && text[i] != ' ') {
            color_t g = {.u32 = MenuColors_Get(MENU_COLOR_VERSION_GLOW, U32_WHITE)};
            g.u8[3] = Q_rint(35 * strength);
            R_SetColor(g.u32);
            for (int j = 0; j < 8; j++)
                draw(x + offsets[j][0]*radius, y + offsets[j][1]*radius, 1, text+i);
        }
        R_SetColor(c.u32);
        draw(x, y, 1, text+i);
        x += width(text+i, 1);
    }
    R_SetColor(U32_CYAN);
}

static float bounded(cvar_t *v, float lo, float hi, float fallback)
{ return v && isfinite(v->value) ? Q_clipf(v->value, lo, hi) : fallback; }
float MenuColors_Size(menu_size_role_t role)
{
    if (!size_default || size_default->integer || role < 0 || role > MENU_SIZE_SELECTED) return 1;
    return bounded(sizes[role], .75f, 1.5f, 1);
}
unsigned MenuColors_LayoutRevision(void) { return layout_revision; }
int MenuColors_SelectionStyle(void) { return selection_style && selection_style->integer == 1; }
bool MenuColors_Shadow(uint32_t *color, int *distance, int *softness)
{
    if (!shadow_enable || !shadow_enable->integer) return false;
    color_t c = {.u32=U32_BLACK};
    if (!SCR_ParseColor(shadow_color->string, &c)) c.u32=U32_BLACK;
    c.u8[3] = Q_rint(255 * bounded(shadow_opacity, 0, 1, .7f));
    *color=c.u32; *distance=Q_rint(bounded(shadow_distance, 0, 4, 1));
    *softness=Q_rint(bounded(shadow_softness, 0, 2, 0));
    return c.u8[3] != 0;
}
/* Explicit presentation-only snapshot. No gameplay, AVFX, sound volume,
 * intro playback or console message colours enter an appearance preset. */
int MenuColors_SettingCount(void) { return MENU_COLOR_COUNT + 8 + 17; }
cvar_t *MenuColors_Setting(int index)
{
    if (index < 0 || index >= MenuColors_SettingCount()) return NULL;
    if (index < MENU_COLOR_COUNT) return colors[index];
    index -= MENU_COLOR_COUNT;
    if (index < 8) return defaults[index];
    index -= 8;
    cvar_t *extra[] = {version_effect,version_glow,version_speed,size_default,
        sizes[0],sizes[1],sizes[2],sizes[3],shadow_enable,shadow_color,
        shadow_opacity,shadow_distance,shadow_softness,selection_style,
        dialog_sizes[0],dialog_sizes[1],dialog_sizes[2]};
    return extra[index];
}
const menu_named_color_t *MenuColors_Palette(int *count)
{
    static const menu_named_color_t palette[] = {
#define NAMED_COLOR(en, ru, value) {en, ru, value},
#include "shared/named_colors.inc"
#undef NAMED_COLOR
    };
    *count = q_countof(palette); return palette;
}

const char *MenuColors_DisplayName(const char *hex, const char *fallback, bool russian)
{
    int count; const menu_named_color_t *colors=MenuColors_Palette(&count);
    for(int i=0;i<count;i++) if(!Q_stricmp(hex,colors[i].value)) return russian ? colors[i].ru : colors[i].en;
    return fallback;
}

float MenuColors_DialogSize(menu_dialog_size_t role)
{
    if (!defaults[6] || defaults[6]->integer || role < 0 || role > MENU_DIALOG_BUTTON) return 1;
    return bounded(dialog_sizes[role], .75f, 1.5f, 1);
}
