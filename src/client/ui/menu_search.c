#include "ui.h"
#include "../menu_colors.h"
#include "../cvar_browser_search.h"
#include "client/ru_input.h"

typedef struct {
    menuFrameWork_t *menu;
    int parent;
    char caption[160];
} search_page_t;

typedef struct {
    int page, row, rank;
} search_hit_t;

typedef struct {
    ui_search_location_t where;
    ui_search_open_t open;
    char *section, *en, *ru, *key;
} catalog_row_t;

static cvar_t *search_enabled, *search_wave;
static int reserved_header;
static struct {
    inputField_t field;
    cb_query_t query;
    search_page_t *pages;
    search_hit_t *hits;
    int num_pages, num_hits, pages_alloc, hits_alloc;
    int selected, first;
    bool editing, have_catalog;
    catalog_row_t *catalog;
    int catalog_count, catalog_alloc;
} search;

void UI_MenuSearchReset(void)
{
    CBQ_Clear(&search.query);
    for (int i = 0; i < search.catalog_count; i++) {
        catalog_row_t *r = &search.catalog[i];
        Z_Free(r->section); Z_Free(r->en); Z_Free(r->ru); Z_Free(r->key);
    }
    Z_Free(search.catalog);
    Z_Free(search.pages);
    Z_Free(search.hits);
    memset(&search, 0, sizeof(search));
    IF_Init(&search.field, 48, 96);
}

void UI_MenuSearchInit(void)
{
    search_enabled = Cvar_Get("cl_menu_search", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    search_wave = Cvar_Get("cl_menu_search_frame_wave", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    UI_MenuSearchReset();
}

bool UI_MenuSearchEnabled(const menuFrameWork_t *menu)
{
    return search_enabled && search_enabled->integer && UI_IsMenuPage(menu) && menu->name;
}

static menuFrameWork_t *Search_Root(void)
{
    for (int i = 0; i < uis.menuDepth; i++) {
        menuFrameWork_t *m = uis.layers[i];
        if (m->name && (!strcmp(m->name, "main") || !strcmp(m->name, "game"))) return m;
    }
    return UI_FindMenu("main");
}

static void Search_ReturnTo(menuFrameWork_t *menu)
{
    while (uis.menuDepth > 1 && uis.activeMenu != menu)
        UI_PopMenu();
    if (uis.activeMenu != menu) UI_PushMenu(menu);
}

static void Search_AddPage(menuFrameWork_t *menu, int parent, const char *caption)
{
    for (int i = 0; i < search.num_pages; i++)
        if (search.pages[i].menu == menu) return;

    if (search.num_pages == search.pages_alloc) {
        search.pages_alloc = max(32, search.pages_alloc * 2);
        search.pages = Z_Realloc(search.pages, search.pages_alloc * sizeof(*search.pages));
    }
    search_page_t *page = &search.pages[search.num_pages++];
    page->menu = menu;
    page->parent = parent;
    Q_strlcpy(page->caption, caption ? caption : "", sizeof(page->caption));
}

static void Search_OpenPath(menuFrameWork_t **path,int n)
{
    UI_MenuSearchReset();
    // Retain the common branch, including drafts on the current page.
    int shared = 0;
    while (shared < n && shared < uis.menuDepth && uis.layers[shared] == path[n-1-shared])
        shared++;
    int ancestor = n - max(1, shared);
    Search_ReturnTo(path[ancestor]);
    if (uis.activeMenu != path[ancestor]) return;
    for (int i = ancestor - 1; i >= 0; i--) {
        menuFrameWork_t *parent = uis.activeMenu;
        for (int j = 0; j < parent->nitems; j++) {
            menuCommon_t *it = parent->items[j];
            const char *dest = UI_MenuLinkTarget(it);
            if (dest && !strcmp(dest, path[i]->name)) { Menu_SetFocus(it); break; }
        }
        UI_PushMenu(path[i]);
        if (uis.activeMenu != path[i]) return;
    }
}

// Reuse the search catalogue's shortest visible link chain. Only visit
// ordinary pages here: dynamic slots are composed when their owner opens.
void UI_PushMenuPath(menuFrameWork_t *dest, const char *setting)
{
    menuFrameWork_t *root=Search_Root(), *path[MAX_MENU_DEPTH];
    int n=0;
    // Keep va() and command arguments valid across visibility and page callbacks.
    const cvar_t *cv=setting && *setting ? Cvar_FindVar(setting) : NULL;
    UI_MenuSearchReset();
    if (root && Cvar_VariableInteger("cl_menu_book_layout") && (!uis.menuDepth || uis.layers[0]==root)) {
        Search_AddPage(root,-1,"");
        for (int p=0;p<search.num_pages;p++) {
            menuFrameWork_t *m=search.pages[p].menu;
            if (m==dest) {
                for (int i=p;i>=0;i=search.pages[i].parent) {
                    if (n==MAX_MENU_DEPTH) { n=0; break; }
                    path[n++]=search.pages[i].menu;
                }
                break;
            }
            if (!m->name || !strcmp(m->name,"opentdm_x") || !strncmp(m->name,"q2prox_personal",strlen("q2prox_personal")))
                continue;
            if (Menu_UpdateVisibility(m) && m==uis.activeMenu) Menu_Init(m);
            for (int row=0;row<m->nitems;row++) {
                const char *target=UI_MenuLinkTarget(m->items[row]);
                menuFrameWork_t *child=target ? UI_FindMenu(target) : NULL;
                if (child) Search_AddPage(child,p,"");
            }
        }
    }
    if (n) Search_OpenPath(path,n);
    else UI_PushMenu(dest);
    if (uis.activeMenu!=dest || !cv) return;
    for (int i=0;i<dest->nitems;i++) {
        menuCommon_t *item=dest->items[i];
        if (UI_IsItemSelectable(item) && UI_ItemBoundCvar(item)==cv) {
            Menu_SetFocus(item);
            UI_TraceStart(NULL,item);
            return;
        }
    }
}

menuCommon_t *UI_FindSettingItem(const char *name)
{
    const cvar_t *cv = name ? Cvar_FindVar(name) : NULL;
    if (!cv) return NULL;
    menuFrameWork_t *page;
    LIST_FOR_EACH(menuFrameWork_t, page, &ui_menus, entry) {
        if (!UI_IsMenuPage(page) || !page->name || !strcmp(page->name, "opentdm_x") ||
            !strncmp(page->name, "q2prox_personal", strlen("q2prox_personal"))) continue;
        for (int i = 0; i < page->nitems; i++) {
            if (UI_ItemBoundCvar(page->items[i]) == cv)
                return page->items[i];
        }
    }
    return NULL;
}

bool UI_ConsoleSetting(const char *name, bool open)
{
    menuCommon_t *item = UI_FindSettingItem(name);
    if (!item) return false;
    if (open) UI_PushMenuPath(item->parent, name);
    return true;
}

static int Search_Match(const char *s)
{
    if (!s || !*s) return 0;
    int best = 0;
    for (int i = -1; i < search.query.count; i++) {
        const char *query = i < 0 ? search.query.query : search.query.alternates[i];
        if (!CBQ_ContainsCI(s, query)) continue;
        int rank = strlen(query) == strlen(s) ? 6 : 2;
        if (!Q_strncasecmp(s, query, strlen(query))) rank = max(rank, 4);
        if (i < 0) rank++;
        best = max(best, rank);
    }
    return best;
}

static int Search_Compare(const void *lhs, const void *rhs)
{
    const search_hit_t *a = lhs, *b = rhs;
    if (a->rank != b->rank) return b->rank - a->rank;
    if ((a->page < 0) != (b->page < 0)) return a->page < 0 ? 1 : -1;
    if (a->page != b->page) return a->page - b->page;
    return a->row - b->row;
}

void UI_SearchCatalogRow(const char *section, const char *en, const char *ru, const char *key,
                         ui_search_location_t where, ui_search_open_t open)
{
    if (!en || !en[0]) return;
    if (search.catalog_count == search.catalog_alloc) {
        search.catalog_alloc = max(64, search.catalog_alloc * 2);
        search.catalog = Z_Realloc(search.catalog, search.catalog_alloc * sizeof(*search.catalog));
    }
    search.catalog[search.catalog_count++] = (catalog_row_t){where, open,
        Z_CopyString(section), Z_CopyString(en), ru && *ru ? Z_CopyString(ru) : NULL,
        key && *key ? Z_CopyString(key) : NULL};
}

static void Search_AddHit(int page, int row, int rank)
{
    if (search.num_hits == search.hits_alloc) {
        search.hits_alloc = max(64, search.hits_alloc * 2);
        search.hits = Z_Realloc(search.hits, search.hits_alloc * sizeof(*search.hits));
    }
    search.hits[search.num_hits++] = (search_hit_t){page, row, rank};
}

static void Search_Update(void)
{
    char text[MAX_FIELD_TEXT * 3];
    Q2PROX_Cp1251ToUtf8(search.field.text, text, sizeof(text));
    search.num_pages = search.num_hits = search.selected = search.first = 0;
    if (!*text) { CBQ_Clear(&search.query); return; }
    CBQ_Build(&search.query, text);
    CBQ_AddRussian(&search.query);
    menuFrameWork_t *root = Search_Root();
    if (!root) return;
    Search_AddPage(root, -1, CL_MenuRussianDisplayEnabled() ? "Главное меню" : "Main menu");
    for (int p = 0; p < search.num_pages; p++) {
        menuFrameWork_t *menu = search.pages[p].menu;
        if (menu->name && (!strcmp(menu->name, "opentdm_x") || !strncmp(menu->name, "q2prox_personal", strlen("q2prox_personal"))))
            continue; // Shared dynamic pages are indexed by their owners, including unvisited pages.
        // Inactive pages may still carry visibility flags from their last visit.
        // The active page also needs its normal relayout if input precedes draw.
        if (Menu_UpdateVisibility(menu) && menu == uis.activeMenu)
            Menu_Init(menu);
        for (int row = 0; row < menu->nitems; row++) {
            menuCommon_t *item = menu->items[row];
            // The same contextual shortcut appears on every AVFX preset page.
            if (!UI_IsItemSelectable(item) || (item->flags & QMF_AVFX_ESPORTS_LINK)) continue;
            const char *label = Menu_ResolveName(item);
            if (!label || !*label) continue;
            const char *target = UI_MenuLinkTarget(item);
            menuFrameWork_t *child = target ? UI_FindMenu(target) : NULL;
            if (child) Search_AddPage(child, p, label);
            int rank = Search_Match(item->name);
            int ru = Search_Match(item->name_ru);
            int shown = Search_Match(label);
            rank = max(rank, max(ru, shown));
            if (child) {
                int en_title = Search_Match(child->title);
                int ru_title = Search_Match(child->title_ru);
                rank = max(rank, max(en_title, ru_title));
            }
            if (rank == 0) {
                const cvar_t *var = UI_ItemBoundCvar(item);
                if (var) rank = Search_Match(var->name);
            }
            if (rank == 0) continue;
            Search_AddHit(p, row, rank * 2 + !!target);
        }
    }
    if (!search.have_catalog) {
        UI_PersonalSearchCatalog();
        UI_OTXSearchCatalog();
        search.have_catalog = true;
    }
    for (int i = 0; i < search.catalog_count; i++) {
        catalog_row_t *r = &search.catalog[i];
        int en = Search_Match(r->en), ru = Search_Match(r->ru), key = Search_Match(r->key);
        int rank = max(en, max(ru, key));
        if (rank) Search_AddHit(-1, i, rank * 2 + (r->where.row < 0));
    }
    if (search.num_hits > 1)
        qsort(search.hits, search.num_hits, sizeof(*search.hits), Search_Compare);
}

static menuCommon_t *Search_Item(search_hit_t hit)
{
    menuFrameWork_t *menu = search.pages[hit.page].menu;
    return hit.row < menu->nitems ? menu->items[hit.row] : NULL;
}

static const char *Search_Label(search_hit_t hit)
{
    if (hit.page >= 0) return Menu_ResolveName(Search_Item(hit));
    catalog_row_t *r = &search.catalog[hit.row];
    return CL_MenuRussianDisplayEnabled() && r->ru ? r->ru : r->en;
}

static const char *Search_Section(search_hit_t hit)
{
    return hit.page < 0 ? search.catalog[hit.row].section : search.pages[hit.page].caption;
}

static void Search_Open(void)
{
    if (!search.num_hits) return;
    search_hit_t hit = search.hits[search.selected];
    if (hit.page < 0) {
        catalog_row_t *r = &search.catalog[hit.row];
        ui_search_location_t where = r->where;
        ui_search_open_t open = r->open;
        char name[MAX_STRING_CHARS];
        Q_strlcpy(name, r->en, sizeof(name));
        menuFrameWork_t *root = search.pages[0].menu;
        UI_MenuSearchReset();
        Search_ReturnTo(root);
        open(where, name);
        if (uis.activeMenu) UI_TraceStart(NULL,Menu_ItemAtCursor(uis.activeMenu));
        return;
    }
    menuCommon_t *found = Search_Item(hit);
    if (!found) return;
    menuFrameWork_t *path[MAX_MENU_DEPTH];
    int n = 0;
    for (int i = hit.page; i >= 0; i = search.pages[i].parent) {
        if (n == MAX_MENU_DEPTH) return;
        path[n++] = search.pages[i].menu;
    }
    char name[MAX_STRING_CHARS];
    Q_strlcpy(name, found->name ? found->name : "", sizeof(name));
    Search_OpenPath(path,n);
    menuFrameWork_t *menu = uis.activeMenu;
    if (!menu || menu != path[0]) return;
    for (int j = 0; j < menu->nitems; j++) {
        int idx = (j + hit.row) % menu->nitems;
        menuCommon_t *it = menu->items[idx];
        if (!UI_IsItemSelectable(it) || !it->name || strcmp(name, it->name)) continue;
        Menu_SetFocus(it);
        const char *target=UI_MenuLinkTarget(it);
        if (target) {
            UI_TraceLink(NULL,target);
            Menu_SelectItem(menu);
        } else UI_TraceStart(NULL,it);
        return;
    }
}

typedef struct { vrect_t field; int line, step, rows; } search_layout_t;

static int Search_Line(void)
{
    return UI_MenuFont_Enabled() ? UI_MenuFont_LineHeight() : CONCHAR_HEIGHT;
}

int UI_MenuSearchTop(const menuFrameWork_t *menu, int first_row)
{
    if (!UI_MenuSearchEnabled(menu)) return first_row;
    int height = Search_Line() + 6;
    int y = first_row - height - 3;
    const char *title = Menu_ResolveTitle(menu);
    if (title && *title && strcmp(menu->name, "main") &&
        menu->y1 < first_row && menu->y1 + (int)ceilf(Search_Line()*MenuColors_Size(MENU_SIZE_TITLE)) + 2 > y)
        y = menu->y1 - height - 3;
    return y;
}

int UI_MenuSearchHeader(const menuFrameWork_t *menu)
{
    int x0, y0, x1, y1;
    reserved_header = 0;
    if (UI_MenuSearchEnabled(menu) && Menu_GetModernContentBounds(menu, &x0, &y0, &x1, &y1) &&
        UI_MenuSearchTop(menu, y0) < 3 && uis.height > Search_Line() * 3 + 16)
        reserved_header = Search_Line() + 12;
    return reserved_header;
}

static bool Search_Layout(search_layout_t *layout)
{
    int x0, y0, x1, y1;
    vrect_t panel;
    if (!UI_MenuSearchEnabled(uis.activeMenu) || uis.activeMenu->keywait || !Menu_PanelRect(uis.activeMenu, &panel) ||
        !Menu_GetModernContentBounds(uis.activeMenu, &x0, &y0, &x1, &y1)) return false;
    int line = Search_Line();
    int h = line + 6;
    int w = min(uis.width - 8, max(110, panel.width - 12));
    int y = reserved_header ? 3 - reserved_header : max(1, UI_MenuSearchTop(uis.activeMenu, y0));
    layout->field = (vrect_t){(uis.width - w) / 2, y, w, h};
    UI_PersonalFitSearch(uis.activeMenu, &layout->field);
    if (layout->field.width < 12) return false;
    layout->line = line;
    layout->step = line * 2 + 4;
    layout->rows = min(6, max(1, (uis.height - layout->field.y - h - 2) / layout->step));
    return true;
}

bool UI_SearchObstacle(vrect_t *rect)
{
    search_layout_t l;
    if (!Search_Layout(&l)) return false;
    *rect = l.field;
    if (search.editing && search.field.text[0])
        rect->height += max(1, min(search.num_hits - search.first, l.rows)) * l.step;
    return true;
}

static void Search_Select(int idx, int rows)
{
    search.selected = Q_clip(idx, 0, max(0, search.num_hits - 1));
    if (search.first > search.selected) search.first = search.selected;
    if (search.selected >= search.first + rows) search.first = search.selected - rows + 1;
}

bool UI_MenuSearchText(const char *utf8)
{
    if (!UI_MenuSearchEnabled(uis.activeMenu) || uis.activeMenu->keywait || !utf8 || (byte)*utf8 < ' ') return false;
    // Some window backends emit a printable event along with the shortcut.
    if (Key_IsDown(K_CTRL) && !Key_IsDown(K_ALT)) return search.editing;
    menuCommon_t *item = Menu_ItemAtCursor(uis.activeMenu);
    if (!search.editing && (Key_IsDown(K_ALT) || UI_MenuBookTabFocus() ||
                            (item && (item->type == MTYPE_FIELD || item->type == MTYPE_LIST))))
        return false;
    search_layout_t layout;
    if (!search.editing && !Search_Layout(&layout)) return false;
    if (!IF_TextEvent(&search.field, utf8)) return false;
    search.editing = true;
    Search_Update();
    return true;
}

bool UI_MenuSearchKey(int key)
{
    bool shortcut = key == 'f' && Key_IsDown(K_CTRL);
    if (!search.editing && key != K_MOUSE1 && !shortcut) return false;
    search_layout_t l;
    if (!Search_Layout(&l)) return false;
    vrect_t f = l.field;
    int x = uis.mouseCoords[0], y = uis.mouseCoords[1];
    if (shortcut) {
        search.editing = true;
        return true;
    }
    if (key == K_MOUSE1) {
        if (x >= f.x && x < f.x + f.width && y >= f.y && y < f.y + f.height) {
            search.editing = true;
            return true;
        }
        if (search.editing && x >= f.x && x < f.x + f.width && y >= f.y + f.height) {
            int i = (y - f.y - f.height) / l.step;
            if (i < l.rows && search.first + i < search.num_hits) {
                search.selected = search.first + i;
                Search_Open();
                return true;
            }
        }
        UI_MenuSearchReset();
        return false;
    }
    if (!search.editing) return false;
    switch (key) {
    case K_ESCAPE: case K_MOUSE2: UI_MenuSearchReset(); return true;
    case K_UPARROW: case K_MWHEELUP: Search_Select(search.selected - 1, l.rows); return true;
    case K_DOWNARROW: case K_MWHEELDOWN: Search_Select(search.selected + 1, l.rows); return true;
    case K_PGUP: Search_Select(search.selected - l.rows, l.rows); return true;
    case K_PGDN: Search_Select(search.selected + l.rows, l.rows); return true;
    case K_ENTER: case K_KP_ENTER: Search_Open(); return true;
    default: {
        char before[MAX_FIELD_TEXT];
        Q_strlcpy(before, search.field.text, sizeof(before));
        if (IF_KeyEvent(&search.field, key) && strcmp(before, search.field.text)) Search_Update();
        return true;
    }
    }
}

static void Search_Text(int x, int y, int right, int line, const char *s, menu_color_role_t role, uint32_t color)
{
    clipRect_t clip = {.left=x, .top=y, .right=right, .bottom=y+line+2};
    R_SetClipRect(&clip);
    R_SetColor(MenuColors_Get(role, color));
    UI_DrawStyledMenuText(x, y, UI_LEFT, s, 1);
    R_ClearColor();
    R_SetClipRect(NULL);
}

void UI_MenuSearchMouse(void)
{
    search_layout_t layout;
    if (!search.editing || !uis.mouseInside || !Search_Layout(&layout)) return;
    const int x = uis.mouseCoords[0], y = uis.mouseCoords[1];
    vrect_t f = layout.field;
    if (x < f.x || x >= f.x + f.width || y < f.y + f.height) return;
    int row = (y - f.y - f.height) / layout.step;
    if (row < layout.rows && search.first + row < search.num_hits)
        search.selected = search.first + row;
}

// Paint a short clockwise run, splitting it at corners and the wrap point.
static void Search_BorderSpan(vrect_t f, int pos, int length, uint32_t color)
{
    int w = f.width - 1, h = f.height - 1;
    int perimeter = 2 * (w + h);
    pos %= perimeter;
    while (length > 0) {
        int n;
        if (pos < w) {
            n = min(length, w - pos);
            R_DrawFill32(f.x + pos, f.y, n, 1, color);
        } else if (pos < w + h) {
            n = min(length, w + h - pos);
            R_DrawFill32(f.x + w, f.y + pos - w, 1, n, color);
        } else if (pos < 2 * w + h) {
            n = min(length, 2 * w + h - pos);
            R_DrawFill32(f.x + 2*w+h-pos-n+1, f.y + h, n, 1, color);
        } else {
            n = min(length, perimeter - pos);
            R_DrawFill32(f.x, f.y + perimeter-pos-n+1, 1, n, color);
        }
        length -= n;
        pos = (pos + n) % perimeter;
    }
}

static void Search_DrawField(vrect_t f)
{
    uint32_t panel = MenuColors_Get(MENU_COLOR_PANEL, MakeColor(18,22,30,235));
    uint32_t tint = MenuColors_Get(MENU_COLOR_SECTION, MakeColor(38,70,105,95));
    color_t accent = {.u32 = MenuColors_Get(MENU_COLOR_ACCENT, MakeColor(140,200,255,255))};
    R_DrawFill32(f.x + 1, f.y + 2, f.width, f.height, MakeColor(0,0,0,100));
    R_DrawFill32(f.x, f.y, f.width, f.height, panel);
    R_DrawFill32(f.x + 1, f.y + 1, f.width - 2, f.height - 2, tint);
    R_DrawFill32(f.x + 1, f.y + 1, f.width - 2, 1, MakeColor(0,0,0,75));
    int perimeter = 2 * (f.width + f.height - 2);
    accent.u8[3] = search.editing ? 160 : 95;
    Search_BorderSpan(f, 0, perimeter, accent.u32);
    if (search_wave->integer) {
        const int period = 3200;
        int start = (uis.realtime % period) * perimeter / period;
        int step = max(1, min(12, perimeter / 64));
        for (int i = 0; i < 10; i++) {
            accent.u8[3] = 18 + i * 26;
            Search_BorderSpan(f, start + i * step, step, accent.u32);
        }
    }
}

void UI_MenuSearchDraw(void)
{
    search_layout_t l;
    if (!Search_Layout(&l)) return;
    vrect_t f = l.field;
    vrect_t canvas = UI_MenuBookViewport();
    f.x += canvas.x;
    f.y += canvas.y;
    bool ru = CL_MenuRussianDisplayEnabled();
    Search_DrawField(f);
    char value[MAX_FIELD_TEXT * 3 + 4];
    char prefix[MAX_FIELD_TEXT];
    Q_strlcpy(prefix, search.field.text, min(sizeof(prefix), search.field.cursorPos + 1));
    Q2PROX_Cp1251ToUtf8(prefix, value, sizeof(value));
    if (search.editing && (uis.realtime / 500) % 2 == 0) Q_strlcat(value, "|", sizeof(value));
    size_t used = strlen(value);
    Q2PROX_Cp1251ToUtf8(search.field.text + search.field.cursorPos, value + used, sizeof(value) - used);
    Search_Text(f.x+5, f.y+2, f.x+f.width-3, l.line, search.editing ? value :
                (ru ? "Поиск по меню…" : "Search menus…"), MENU_COLOR_TEXT, U32_WHITE);
    if (!search.editing || !search.field.text[0]) return;
    int y = f.y + f.height;
    int rows = min(search.num_hits-search.first, l.rows);
    R_DrawFill32(f.x,y,f.width,max(rows,1)*l.step,MenuColors_Get(MENU_COLOR_PANEL, MakeColor(18,22,30,255)));
    if (!rows)
        Search_Text(f.x+5,y+2,f.x+f.width-3,l.line,ru ? "Ничего не найдено" : "No matches", MENU_COLOR_TEXT,U32_WHITE);
    for (int i = 0; i < rows; i++) {
        int k = i + search.first;
        search_hit_t hit = search.hits[k];
        const char *label = Search_Label(hit);
        if (!label) continue;
        if (k == search.selected)
            R_DrawFill32(f.x+1,y,f.width-2,l.step,MenuColors_Get(MENU_COLOR_SELECTION,MakeColor(51,84,105,255)));
        Search_Text(f.x+5,y+1,f.x+f.width-3,l.line,label,
                        k == search.selected ? MENU_COLOR_SELECTED_TEXT : MENU_COLOR_TEXT,U32_WHITE);
        Search_Text(f.x+8,y+l.line+2,f.x+f.width-3,l.line,Search_Section(hit),
                    MENU_COLOR_HINT,MakeColor(181,197,207,255));
        y += l.step;
    }
}

void UI_MenuSearchInfo(void)
{
    search_layout_t l;
    if (!Search_Layout(&l)) return;
    Com_Printf("UI_SEARCH editing=%d results=%d field=%d,%d,%d,%d\n",search.editing,search.num_hits,
               l.field.x,l.field.y,l.field.width,l.field.height);
    for (int i=0;i<min(search.num_hits,6);i++) {
        search_hit_t hit=search.hits[i];
        const char *label = Search_Label(hit);
        if (label) Com_Printf("UI_SEARCH_RESULT %s | %s | %s\n",Search_Section(hit),
                              hit.page < 0 ? search.catalog[hit.row].en : Search_Item(hit)->name,label);
    }
}
