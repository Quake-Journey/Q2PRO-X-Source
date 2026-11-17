/* Native rasterization is shared with the menu. Layout stays with its owner:
 * console columns, browser hitboxes and HUD positions never depend on a TTF. */
#include "client.h"
#include "refresh/refresh.h"
#include "custom_font.h"
#include "ui/menu_font_native.h"

typedef struct {
    cvar_t *mode, *family, *file, *bold;
    bool dirty;
    qhandle_t atlas;
    native_menu_glyph_t glyphs[256];
    float height, top;
} custom_font_t;
static custom_font_t fonts[CUSTOM_FONT_COUNT];
static unsigned revision;

static void changed(cvar_t *var)
{
    for (int i = 0; i < CUSTOM_FONT_COUNT; i++) {
        custom_font_t *f = &fonts[i];
        if (var == f->mode || var == f->family || var == f->file || var == f->bold)
            f->dirty = true;
    }
    revision++;
}

void CustomFont_Init(void)
{
    static const char *names[] = {"console", "browser", "hud"};
    for (int i = 0; i < q_countof(names); i++) {
        custom_font_t *f = &fonts[i];
        if (f->mode) continue;
        char name[64];
#define FONT_SETTING(member, def) \
        Q_snprintf(name, sizeof(name), "cl_%s_font_%s", names[i], #member); \
        f->member = Cvar_Get(name, def, CVAR_ARCHIVE); \
        f->member->changed = changed
        FONT_SETTING(mode, "1");
        FONT_SETTING(family, "Segoe UI");
        FONT_SETTING(file, "");
        FONT_SETTING(bold, "0");
#undef FONT_SETTING
        f->dirty = true;
    }
}

void CustomFont_Bind(custom_font_role_t role, const char *prefix)
{
    if (role < CUSTOM_FONT_TDM_SCORE || role >= CUSTOM_FONT_COUNT) return;
    custom_font_t *f=&fonts[role];
    if (f->mode) return;
    char name[80];
#define BIND(member, def) \
    Q_snprintf(name,sizeof(name),"%s_%s",prefix,#member); \
    f->member=Cvar_Get(name,def,CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL); \
    f->member->changed=changed
    BIND(mode,"1"); BIND(family,"Segoe UI"); BIND(file,""); BIND(bold,"0");
#undef BIND
    f->dirty=true;
}

void CustomFont_VidRestart(void)
{
    for (int i = 0; i < CUSTOM_FONT_COUNT; i++) {
        fonts[i].atlas = 0;
        fonts[i].dirty = true;
    }
    revision++;
}
unsigned CustomFont_Revision(void) { return revision; }
bool CustomFont_OwnsCvar(const cvar_t *var)
{
    if (!var) return false;
    for (int i = 0; i < CUSTOM_FONT_COUNT; i++) {
        custom_font_t *f = &fonts[i];
        if (var == f->mode || var == f->family || var == f->file || var == f->bold) return true;
    }
    return false;
}

static uint32_t codepoint(int b)
{
    if (b < 128) return b;
    if (b >= 192) return 0x410 + b - 192;
    static const uint16_t extra[64] = {
        0x402,0x403,0x201a,0x453,0x201e,0x2026,0x2020,0x2021,
        0x20ac,0x2030,0x409,0x2039,0x40a,0x40c,0x40b,0x40f,
        0x452,0x2018,0x2019,0x201c,0x201d,0x2022,0x2013,0x2014,
        '?',0x2122,0x459,0x203a,0x45a,0x45c,0x45b,0x45f,
        0xa0,0x40e,0x45e,0x408,0xa4,0x490,0xa6,0xa7,
        0x401,0xa9,0x404,0xab,0xac,0xad,0xae,0x407,
        0xb0,0xb1,0x406,0x456,0x491,0xb5,0xb6,0xb7,
        0x451,0x2116,0x454,0xbb,0x458,0x405,0x455,0x457
    };
    return extra[b - 128];
}

static void build(custom_font_role_t role, custom_font_t *f)
{
    f->dirty = false;
    f->atlas = 0;
    for (int i = 0; i < 256; i++)
        f->glyphs[i] = (native_menu_glyph_t){.cp = i < 32 || i == 127 ? ' ' : codepoint(i)};
    byte *pixels = NULL;
    float ascent;
    const char *name = f->mode->integer == 2 ? f->family->string : f->file->string;
    if (!UI_NativeFont_Build(f->mode->integer, name, f->bold->integer != 0,
                            f->glyphs, 256, &pixels, &ascent, &f->height)) {
        Com_WPrintf("%s: cannot load text font '%s'; using the bundled font.\n", f->mode->name, name);
        return;  /* One warning/attempt per change, not per glyph/frame. */
    }
    f->top = f->height;
    float bottom = 0;
    for (int i = 32; i < 256; i++) {
        native_menu_glyph_t *g = &f->glyphs[i];
        if (!g->w || !g->h) continue;
        f->top = min(f->top, g->yoff);
        bottom = max(bottom, g->yoff + g->h);
    }
    f->height = max(1, bottom - f->top);
    f->atlas = R_UpdateInterfaceFontAtlas(role, MENU_FONT_ATLAS_SIZE, MENU_FONT_ATLAS_SIZE, pixels);
    Z_Free(pixels);
}

bool CustomFont_GetGlyph(custom_font_role_t role,int code,float height,custom_font_glyph_t *out)
{
    if(role<0 || role>=CUSTOM_FONT_COUNT || !out || height<=0) return false;
    custom_font_t *f=&fonts[role];int b=code&255;
    if(!f->mode || f->mode->integer<2 || f->mode->integer>3 || b<32 || b==127) return false;
    if(f->dirty) build(role,f);
    if(!f->atlas) return false;
    native_menu_glyph_t *g=&f->glyphs[b];float scale=height/f->height;
    *out=(custom_font_glyph_t){.x=g->xoff*scale,.y=(g->yoff-f->top)*scale,.w=g->w*scale,.h=g->h*scale,.advance=g->adv*scale,
        .s1=g->s/(float)MENU_FONT_ATLAS_SIZE,.t1=g->t/(float)MENU_FONT_ATLAS_SIZE,
        .s2=(g->s+g->w)/(float)MENU_FONT_ATLAS_SIZE,.t2=(g->t+g->h)/(float)MENU_FONT_ATLAS_SIZE,.atlas=f->atlas};
    return true;
}
bool CustomFont_DrawByte(custom_font_role_t role, float x, float y, int code, int cell_w, int cell_h)
{
    if (role < 0 || role >= CUSTOM_FONT_COUNT || cell_w <= 0 || cell_h <= 0) return false;
    custom_font_t *f = &fonts[role];
    if (!f->mode || f->mode->integer < 2 || f->mode->integer > 3) return false;
    int b = code & 255;
    if (b < 32 || b == 127) return false; /* Existing control/icon glyphs. */
    if (f->dirty) build(role, f);
    if (!f->atlas) return false;
    const native_menu_glyph_t *g = &f->glyphs[b];
    float span = max(g->adv, g->xoff + g->w) - min(0, g->xoff);
    /* A wide W/ligature must not shrink the height of the entire font. Keep
     * one baseline/vertical scale; fit only this glyph horizontally if needed.
     * This is the same fixed-cell contract as the bundled interface atlases. */
    float sy = cell_h / f->height;
    float sx = min(sy, cell_w / max(1, span));
    float left = (cell_w - span * sx) * .5f - min(0, g->xoff) * sx;
    float top = -f->top * sy;
    if (g->w && g->h)
        R_DrawStretchPicUV(x + left + g->xoff * sx, y + top + g->yoff * sy,
                          g->w * sx, g->h * sy, g->s / (float)MENU_FONT_ATLAS_SIZE,
                          g->t / (float)MENU_FONT_ATLAS_SIZE, (g->s + g->w) / (float)MENU_FONT_ATLAS_SIZE,
                          (g->t + g->h) / (float)MENU_FONT_ATLAS_SIZE, f->atlas);
    return true;
}
