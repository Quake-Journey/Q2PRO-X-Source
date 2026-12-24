/* HF3: independent native fonts in existing fixed-cell interface renderers. */
#pragma once

typedef enum {
    CUSTOM_FONT_CONSOLE, CUSTOM_FONT_BROWSER, CUSTOM_FONT_HUD,
    CUSTOM_FONT_TDM_SCORE, CUSTOM_FONT_TDM_HUD,
    CUSTOM_FONT_TDMX_SCORE, CUSTOM_FONT_TDMX_HUD,
    CUSTOM_FONT_FFA_SCORE, CUSTOM_FONT_FFA_HUD,
    CUSTOM_FONT_ESPORTS_BASE, CUSTOM_FONT_ESPORTS_TDM, CUSTOM_FONT_ESPORTS_FFA,
    CUSTOM_FONT_ESPORTS_TDMX, CUSTOM_FONT_LOADOUT,
    CUSTOM_FONT_DRAW, CUSTOM_FONT_TIMERS, CUSTOM_FONT_SUGGESTIONS, CUSTOM_FONT_COUNT
} custom_font_role_t;

void CustomFont_Init(void);
void CustomFont_Bind(custom_font_role_t role, const char *prefix);
void CustomFont_VidRestart(void);
unsigned CustomFont_Revision(void);
bool CustomFont_OwnsCvar(const cvar_t *var);
/* False means use the caller's existing bundled font. Keeps colour and grid. */
bool CustomFont_DrawByte(custom_font_role_t role, float x, float y, int code,
                         int cell_w, int cell_h);
/* Opt-in natural layout for mod UI. Existing fixed-cell consumers are unchanged. */
typedef struct { float x,y,w,h,advance,s1,t1,s2,t2; int atlas; } custom_font_glyph_t;
bool CustomFont_GetGlyph(custom_font_role_t role,int code,float height,custom_font_glyph_t *out);
