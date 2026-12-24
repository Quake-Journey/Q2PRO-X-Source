/* HF3: bounded, paged pickers; default menus are never rewritten. */
#include "ui.h"
#include "menu_font.h"
#include "menu_font_native.h"
#include "../menu_colors.h"
#include "../custom_font.h"

#define FONT_PAGE_SIZE 12
typedef struct {
    menuFrameWork_t menu;
    native_font_entry_t *names;
    int count, page, source;
    char title_en[96], title_ru[128];
    char mode[64], family[64], file[64], bold[64], menu_name[80];
} font_picker_t;


static void font_label(const native_font_entry_t *font, char *out, size_t size)
{
    const char *languages = font->languages == (NATIVE_FONT_EN | NATIVE_FONT_RU) ? "EN, RU" :
                            font->languages & NATIVE_FONT_RU ? "RU" : "EN";
    Q_snprintf(out, size, "%s (%s)", font->name, languages);
}

/* One page atlas, not one resident texture per installed font. Names only:
 * at most 12 x 128 glyphs. Rebuilt on page/font/device change, never on hover. */
#define PREVIEW_GLYPHS 128
typedef struct {
    native_menu_glyph_t glyphs[PREVIEW_GLYPHS];
    int count;
    float width, height;
} font_preview_t;
static struct {
    font_picker_t *owner;
    int page;
    unsigned revision;
    qhandle_t atlas;
    font_preview_t rows[FONT_PAGE_SIZE];
} preview;

static int name_glyphs(const char *name, native_menu_glyph_t *out)
{
    int n = 0;
    const byte *s = (const byte *)name;
    while (*s && n < PREVIEW_GLYPHS) {
        uint32_t cp = *s++;
        int extra = cp < 0x80 ? 0 : (cp & 0xe0) == 0xc0 ? 1 :
                    (cp & 0xf0) == 0xe0 ? 2 : (cp & 0xf8) == 0xf0 ? 3 : 0;
        if (extra) {
            cp &= (1u << (6-extra)) - 1;
            while (extra-- && *s && (*s & 0xc0) == 0x80) cp = (cp << 6) | (*s++ & 63);
        }
        out[n++] = (native_menu_glyph_t){.cp = cp};
    }
    return n;
}

static void prepare_preview(font_picker_t *p)
{
    unsigned revision = UI_MenuFont_Revision() + CustomFont_Revision();
    if (preview.owner == p && preview.page == p->page && preview.revision == revision) return;
    memset(&preview, 0, sizeof(preview));
    preview.owner = p; preview.page = p->page; preview.revision = revision;
    byte *page = Z_Mallocz(MENU_FONT_ATLAS_SIZE * MENU_FONT_ATLAS_SIZE * 4);
    for (int i=0;i<MENU_FONT_ATLAS_SIZE*MENU_FONT_ATLAS_SIZE;i++)
        page[i*4]=page[i*4+1]=page[i*4+2]=255;
    int x=2,y=2,line_h=0;
    int begin=p->page*FONT_PAGE_SIZE, end=min(p->count,begin+FONT_PAGE_SIZE);
    for (int row=0;row<end-begin;row++) {
        font_preview_t *r=&preview.rows[row];
        char label[544];
        font_label(&p->names[begin+row], label, sizeof(label));
        r->count=name_glyphs(label,r->glyphs);
        byte *pixels=NULL; float ascent;
        if (!UI_NativeFont_Build(p->source,p->names[begin+row].name,
                Cvar_VariableInteger(p->bold)!=0,
                r->glyphs,r->count,&pixels,&ascent,&r->height)) { r->count=0; continue; }
        for (int i=0;i<r->count;i++) {
            native_menu_glyph_t *g=&r->glyphs[i];
            if(x+g->w+2>MENU_FONT_ATLAS_SIZE){x=2;y+=line_h+4;line_h=0;}
            if(y+g->h+2>MENU_FONT_ATLAS_SIZE){r->count=0;break;}
            for(int yy=0;yy<g->h;yy++)
                memcpy(page+((y+yy)*MENU_FONT_ATLAS_SIZE+x)*4,
                       pixels+((g->t+yy)*MENU_FONT_ATLAS_SIZE+g->s)*4,g->w*4);
            g->s=x;g->t=y;x+=g->w+4;line_h=max(line_h,g->h);
            r->width+=g->adv;
        }
        Z_Free(pixels);
    }
    preview.atlas=R_UpdateMenuFontPreviewAtlas(MENU_FONT_ATLAS_SIZE,MENU_FONT_ATLAS_SIZE,page);
    Z_Free(page);
}

static bool preview_label(menuCommon_t *it,int x,int y,int flags)
{
    font_picker_t *p=(font_picker_t *)it->parent;
    int row=it->id-p->page*FONT_PAGE_SIZE;
    if(row<0 || row>=FONT_PAGE_SIZE)return false;
    prepare_preview(p);
    font_preview_t *r=&preview.rows[row];
    if(!preview.atlas || !r->count || r->height<=0 || r->width<=0)return false;
    float scale=min(UI_MenuRowHeight()/r->height,max(1,it->rect.width)/r->width);
    float pen=x-r->width*scale*.5f;
    menu_color_role_t role=(it->flags & QMF_HASFOCUS)?MENU_COLOR_SELECTED_TEXT:MENU_COLOR_TEXT;
    R_SetColor(MenuColors_Get(role,U32_WHITE));
    for(int i=0;i<r->count;i++) {
        const native_menu_glyph_t *g=&r->glyphs[i];
        if(g->w && g->h) R_DrawStretchPicUV(pen+g->xoff*scale,y+g->yoff*scale,
            g->w*scale,g->h*scale,g->s/(float)MENU_FONT_ATLAS_SIZE,g->t/(float)MENU_FONT_ATLAS_SIZE,
            (g->s+g->w)/(float)MENU_FONT_ATLAS_SIZE,(g->t+g->h)/(float)MENU_FONT_ATLAS_SIZE,preview.atlas);
        pen+=g->adv*scale;
    }
    R_ClearColor();
    return true;
}

static void clear_rows(menuFrameWork_t *m)
{
    for (int i = 0; i < m->nitems; i++) {
        menuCommon_t *it = m->items[i];
        Z_Free(it->name); Z_Free(it->name_ru);
        Z_Free(it->status); Z_Free(it->status_ru); Z_Free(it);
    }
    Z_Free(m->items); m->items = NULL; m->nitems = 0;
}
static void clear_names(font_picker_t *p)
{
    for (int i = 0; i < p->count; i++) Z_Free(p->names[i].name);
    Z_Free(p->names); p->names = NULL; p->count = 0;
}
static void build_rows(font_picker_t *p);
static menuSound_t change_page(font_picker_t *p, int direction)
{
    int pages = max(1, (p->count + FONT_PAGE_SIZE - 1) / FONT_PAGE_SIZE);
    int next = p->page + direction;
    if (next < 0 || next >= pages) return QMS_BEEP;
    p->page = next;
    build_rows(p); Menu_Init(&p->menu); Menu_Size(&p->menu);
    return QMS_MOVE;
}
static menuSound_t picker_key(menuFrameWork_t *m, int key)
{
    switch (key) {
    case K_LEFTARROW: case K_KP_LEFTARROW: return change_page((font_picker_t *)m, -1);
    case K_RIGHTARROW: case K_KP_RIGHTARROW: return change_page((font_picker_t *)m, 1);
    default: return QMS_NOTHANDLED;
    }
}
static menuSound_t choose(menuCommon_t *it)
{
    font_picker_t *p = (font_picker_t *)it->parent;
    if (it->id < 0) {
        if (it->id == -3) { UI_PopMenu(); return QMS_OUT; }
        return change_page(p, it->id == -1 ? -1 : 1);
    }
    if (it->id >= p->count) return QMS_BEEP;
    /* A picker is a user edit: invalidate the atlas/layout and mark the
     * global settings dirty even when the source mode stays the same. */
    Cvar_SetEx(p->source == 2 ? p->family : p->file,
               p->names[it->id].name, FROM_MENU);
    Cvar_SetEx(p->mode, p->source == 2 ? "2" : "3", FROM_MENU);
    UI_PopMenu();
    return QMS_OUT;
}
static void row(font_picker_t *p, const char *name, const char *ru, int id, bool disabled)
{
    menuAction_t *a = UI_Mallocz(sizeof(*a));
    a->generic.type = MTYPE_ACTION;
    a->generic.name = UI_CopyString(name);
    a->generic.name_ru = ru ? UI_CopyString(ru) : NULL;
    a->generic.uiFlags = UI_CENTER;
    a->generic.activate = choose;
    a->generic.id = id;
    if (id >= 0 && !disabled) a->draw_label = preview_label;
    if (disabled) a->generic.flags |= QMF_GRAYED;
    a->generic.status = UI_CopyString("Left / Right: pages. EN: English, RU: Russian alphabet in this font. Missing letters use a fallback. Enter: select.");
    a->generic.status_ru = UI_CopyString("Влево / Вправо — страницы. EN — английский, RU — русский алфавит в этом шрифте. Недостающие буквы — из резервного. Enter — выбрать.");
    Menu_AddItem(&p->menu, a);
}
static void build_rows(font_picker_t *p)
{
    preview.owner = NULL;
    clear_rows(&p->menu);
    int pages = max(1, (p->count + FONT_PAGE_SIZE - 1) / FONT_PAGE_SIZE);
    Q_snprintf(p->title_en, sizeof(p->title_en), "%s (%d / %d)",
               p->source == 2 ? "Windows fonts" : "TTF / OTF fonts", p->page + 1, pages);
    Q_snprintf(p->title_ru, sizeof(p->title_ru), "%s (%d / %d)",
               p->source == 2 ? "Шрифты Windows" : "Шрифты TTF / OTF", p->page + 1, pages);
    p->menu.title = p->title_en; p->menu.title_ru = p->title_ru;
    int begin = p->page * FONT_PAGE_SIZE;
    int end = min(p->count, begin + FONT_PAGE_SIZE);
    if (!p->count) row(p, "No fonts found", "Шрифты не найдены", 0, true);
    const char *current = Cvar_VariableString(p->source == 2 ? p->family : p->file);
    for (int i = begin; i < end; i++) {
        char label[544];
        font_label(&p->names[i], label, sizeof(label));
        row(p, label, NULL, i, false);
        if (!strcmp(current, p->names[i].name)) ((menuCommon_t *)p->menu.items[p->menu.nitems - 1])->flags |= QMF_HASFOCUS;
    }
    row(p, "Previous page", "Предыдущая страница", -1, p->page == 0);
    row(p, "Next page", "Следующая страница", -2, end == p->count);
    row(p, "Back", "Назад", -3, false);
}
static bool push(menuFrameWork_t *m)
{
    font_picker_t *p = (font_picker_t *)m;
    clear_names(p);
    p->names = UI_NativeFont_List(p->source, Cvar_VariableInteger(p->bold) != 0, &p->count);
    p->page = 0;
    const char *current = Cvar_VariableString(p->source == 2 ? p->family : p->file);
    for (int i = 0; i < p->count; i++) if (!strcmp(current, p->names[i].name)) { p->page = i / FONT_PAGE_SIZE; break; }
    build_rows(p);
    return true;
}
static void free_picker(menuFrameWork_t *m)
{
    font_picker_t *p = (font_picker_t *)m;
    clear_rows(m); clear_names(p); memset(p, 0, sizeof(*p));
}
void M_Menu_FontPickers(void)
{
    static const char *targets[] = {"menu", "console", "browser", "hud",
        "modui_opentdm_score", "modui_opentdm_hud",
        "modui_opentdm_x_score", "modui_opentdm_x_hud",
        "modui_openffa_score", "modui_openffa_hud",
        "esports_baseq2", "esports_opentdm", "esports_openffa", "esports_opentdm_x", "loadout", "draw", "timers", "suggestions"};
    static font_picker_t pickers[q_countof(targets) * 2];
    for (int i = 0; i < q_countof(pickers); i++) {
        font_picker_t *p = &pickers[i];
        const char *target = targets[i / 2];
        p->source = (i % 2) + 2;
        Q_snprintf(p->mode, sizeof(p->mode), "cl_%s_font_mode", target);
        Q_snprintf(p->family, sizeof(p->family), "cl_%s_font_family", target);
        Q_snprintf(p->file, sizeof(p->file), "cl_%s_font_file", target);
        Q_snprintf(p->bold, sizeof(p->bold), "cl_%s_font_bold", target);
        Q_snprintf(p->menu_name, sizeof(p->menu_name), "q2prox_%s_font_%s_pick",
                   target, p->source == 2 ? "windows" : "file");
        p->menu.name = p->menu_name;
        p->menu.title = "Fonts"; p->menu.title_ru = "Шрифты";
        p->menu.push = push; p->menu.free = free_picker; p->menu.keydown = picker_key;
        p->menu.image = uis.backgroundHandle; p->menu.color = uis.color.background;
        p->menu.transparent = uis.transparent;
        List_Append(&ui_menus, &p->menu.entry);
    }
}
