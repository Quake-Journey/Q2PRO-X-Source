#include "ui.h"
#include "common/files.h"
#include "../menu_colors.h"
#include "system/system.h"

// Store only data. A saved link is resolved against selectable rows in the
// current menu definitions, including native pages that share a framework name.
#define FAV_MAX 64
#define FAV_PATH "q2pro-x/screen_favorites.dat"
#define FAV_TEST_PATH "q2pro-x/qualification/screen_favorites.dat"
static const char signature[] = "Q2PRO-X screen favorites 1\n";
typedef struct {
    char target[MAX_QPATH], name[192];
} fav_link_t;
typedef struct {
    byte x[2], y[2], depth;
    char root[MAX_QPATH], en[192], ru[192];
    fav_link_t path[MAX_MENU_DEPTH];
} favorite_t;

static favorite_t pins[FAV_MAX];
static int count;
static unsigned revision;
static cvar_t *enabled;
static const char *storage;
static bool writable;
static struct {
    bool held, moved;
    int pin, tab, start_x, start_y;
    float grip;
    favorite_t entry;
} drag;
static int popup = -1, first;
static int trace_pin = -1;
static menuFrameWork_t *shelf_menu;
static int shelf_width, shelf_height, shelf_book;
static vrect_t boxes[FAV_MAX], bounds, obstacles[FAV_MAX + 12], prev, next;
static int blocked, visible, page_end;
static char notice[128];
static unsigned notice_until;

static const char *tr(const char *en, const char *ru)
{
    return CL_MenuRussianDisplayEnabled() ? ru : en;
}

static const char *caption(const favorite_t *pin)
{
    return CL_MenuRussianDisplayEnabled() && pin->ru[0] ? pin->ru : pin->en;
}

static void message(const char *en, const char *ru)
{
    Q_strlcpy(notice, tr(en, ru), sizeof(notice));
    notice_until = uis.realtime + 2400;
    UI_StartSound(QMS_BEEP);
}

static bool valid(const favorite_t *p)
{
    if (!p->depth || p->depth > MAX_MENU_DEPTH || !p->root[0] || !p->en[0] ||
        !memchr(p->root, 0, sizeof(p->root)) || !memchr(p->en, 0, sizeof(p->en)) ||
        !memchr(p->ru, 0, sizeof(p->ru))) return false;
    for (int i = 0; i < p->depth; i++) {
        const fav_link_t *s = &p->path[i];
        if (!s->target[0] || !memchr(s->target, 0, sizeof(s->target)) ||
            !memchr(s->name, 0, sizeof(s->name))) return false;
    }
    return true;
}

static void load(void)
{
    revision++;
    void *file = NULL;
    count = 0;
    int n = FS_LoadFileEx(storage, NULL, FS_TYPE_REAL | FS_PATH_BASE, TAG_UI);
    writable = n == Q_ERR(ENOENT);
    if (n < (int)sizeof(signature) || (size_t)n > sizeof(signature) + sizeof(pins) ||
        (n - sizeof(signature)) % sizeof(favorite_t)) return;
    int read = FS_LoadFileEx(storage, &file, FS_TYPE_REAL | FS_PATH_BASE, TAG_UI);
    if (read == n && !memcmp(file, signature, sizeof(signature))) {
        int total = (n - sizeof(signature)) / sizeof(favorite_t);
        const favorite_t *data = (const favorite_t *)((byte *)file + sizeof(signature));
        writable = true;
        for (int i = 0; i < total; i++) writable &= valid(&data[i]);
        if (writable) {
            memcpy(pins, data, total * sizeof(*pins));
            count = total;
        }
    }
    FS_FreeFile(file);
}

// Publish a complete snapshot via a private temporary file. A failed write
// leaves the previous snapshot in place. Read-only sessions keep changes in RAM.
static bool save(void)
{
    if (!writable) return false;
    if (strcmp(storage, FAV_TEST_PATH) && Cvar_VariableInteger("q2prox_config_readonly")) return true;
    char temp[MAX_QPATH + 32];
    qhandle_t file = 0;
    Q_snprintf(temp, sizeof(temp), "%s.%08x.tmp", storage, Q_rand());
    if (FS_OpenFile(temp, &file, FS_MODE_WRITE | FS_PATH_BASE | FS_FLAG_EXCL) < 0) return false;
    int size = count * sizeof(*pins);
    bool ok = FS_Write(signature, sizeof(signature), file) == sizeof(signature) &&
              (!size || FS_Write(pins, size, file) == size);
    if (FS_CloseFile(file) < 0) ok = false;
    if (ok && FS_ReplaceFileEx(temp, storage, FS_PATH_BASE) >= 0) return true;
    FS_RemoveFileEx(temp, FS_PATH_BASE);
    return false;
}

static void test_store(void)
{
    if (!S_QualificationFixtures() || Cmd_From() == FROM_STUFFTEXT) return;
    storage = FAV_TEST_PATH;
    trace_pin = -1;
    UI_FavoritesCancel();
    load();
}

void UI_FavoritesInit(void)
{
    enabled = Cvar_Get("cl_menu_favorites", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    storage = FAV_PATH;
    load();
    if (S_QualificationFixtures()) Cmd_AddCommand("_ui_test_favorites_store", test_store);
}

void UI_FavoritesCancel(void)
{
    revision++;
    drag.held = false;
    popup = -1;
    shelf_menu = NULL;
    first = 0;
}

static fav_link_t link_key(menuCommon_t *it)
{
    fav_link_t key = {0};
    const char *target = it ? UI_MenuLinkTarget(it) : NULL;
    if (target) {
        Q_strlcpy(key.target, target, sizeof(key.target));
        Q_strlcpy(key.name, it->name ? it->name : "", sizeof(key.name));
    }
    return key;
}

static bool matches(menuCommon_t *it, const fav_link_t *key)
{
    fav_link_t found = link_key(it);
    return !strcmp(key->target, found.target) && !strcmp(key->name, found.name);
}

static bool capture(favorite_t *p, int level, menuCommon_t *it)
{
    memset(p, 0, sizeof(*p));
    for (int i = 0; i <= level; i++) {
        // A hotkey can open a page without a link from the prior layer.
        // Start the remaining trail at that named page.
        if (!p->depth && uis.layers[i]->name)
            Q_strlcpy(p->root, uis.layers[i]->name, sizeof(p->root));
        menuCommon_t *row = i == level ? it : UI_BookSelectedLink(i);
        if (!row) { p->depth = 0; continue; }
        p->path[p->depth++] = link_key(row);
    }
    Q_strlcpy(p->en, it->name ? it->name : Menu_ResolveName(it), sizeof(p->en));
    if (it->name_ru) Q_strlcpy(p->ru, it->name_ru, sizeof(p->ru));
    return valid(p);
}

static bool same(const favorite_t *a, const favorite_t *b)
{
    return a->depth == b->depth && !strcmp(a->root, b->root) &&
           !memcmp(a->path, b->path, a->depth * sizeof(a->path[0]));
}

static bool home(const char *s) { return s && (!strcmp(s, "main") || !strcmp(s, "game")); }

static menuCommon_t *resolve(menuFrameWork_t *page, const fav_link_t *key)
{
    for (int i = 0; i < page->nitems; i++)
        if (matches(page->items[i], key)) return page->items[i];
    return NULL;
}

// Profiles can expose the same page under a different parent. Find a real
// link in this profile, then replay the remaining native/catalog links.
static bool current_route(menuFrameWork_t *root, const favorite_t *saved, favorite_t *out)
{
    typedef struct { menuFrameWork_t *menu; menuCommon_t *row; int parent, depth; } node_t;
    int capacity = 1 + List_Count(&ui_menus);
    node_t *nodes = UI_Malloc(capacity * sizeof(*nodes));
    nodes[0] = (node_t){root,NULL,-1,0};
    int used = 1, best = -1, parent = -1;
    menuCommon_t *last = NULL;
    for (int i=0; i<used && best+1 < saved->depth; i++) {
        menuFrameWork_t *m = nodes[i].menu;
        for (int j=0; j<m->nitems; j++) {
            menuCommon_t *row = m->items[j];
            const char *target = UI_ScriptMenuTarget(row);
            if (!target) continue;
            for (int k=saved->depth-1; k>best; k--) {
                if (strcmp(target,saved->path[k].target) || nodes[i].depth + saved->depth-k > MAX_MENU_DEPTH) continue;
                best = k; parent = i; last = row; break;
            }
            menuFrameWork_t *child = UI_FindMenu(target);
            if (!child || nodes[i].depth+1 >= MAX_MENU_DEPTH) continue;
            int v = 0;
            while (v<used && nodes[v].menu != child) v++;
            if (v == used && used < capacity) nodes[used++] = (node_t){child,row,i,nodes[i].depth+1};
        }
    }
    if (last) {
        *out = *saved;
        Q_strlcpy(out->root,root->name,sizeof(out->root));
        int n = nodes[parent].depth;
        out->depth = n + saved->depth-best;
        out->path[n] = link_key(last);
        memcpy(&out->path[n+1], &saved->path[best+1], (saved->depth-best-1)*sizeof(fav_link_t));
        for (int i=parent; nodes[i].parent >= 0; i=nodes[i].parent)
            out->path[--n] = link_key(nodes[i].row);
    }
    Z_Free(nodes);
    return last != NULL;
}

static vrect_t favorite_trace_source(void)
{
    return enabled->integer && trace_pin >= 0 && trace_pin < count
        ? boxes[trace_pin] : (vrect_t){0};
}

static void open_pin(int index)
{
    const favorite_t *saved = &pins[index];
    favorite_t alternate;
    const favorite_t *p = saved;
    menuFrameWork_t *root = UI_FindMenu(p->root);
    menuFrameWork_t *current = uis.layers[0];
    if (home(p->root) && home(current->name)) {
        if (resolve(current, &p->path[0])) root = current;
        else if (current_route(current,p,&alternate)) { p = &alternate; root = current; }
    }
    if (!root) goto unavailable;
replay:;
    int start = 0;
    while (start < uis.menuDepth && uis.layers[start] != root) start++;
    if (start == uis.menuDepth) {
        while (uis.menuDepth > 1) UI_PopMenu();
        UI_PushMenu(root);
        if (uis.activeMenu != root) goto unavailable;
        start = uis.menuDepth - 1;
    }
    int step = 0;
    while (step < p->depth && start + step + 1 < uis.menuDepth &&
           matches(UI_BookSelectedLink(start + step), &p->path[step])) step++;
    while (uis.menuDepth > start + step + 1) UI_PopMenu();
    for (; step < p->depth; step++) {
        menuFrameWork_t *owner = uis.activeMenu;
        menuCommon_t *row = resolve(owner, &p->path[step]);
        if (!row) {
            if (p == saved && current_route(root,p,&alternate)) { p = &alternate; goto replay; }
            goto unavailable;
        }
        Menu_SetFocus(row);
        if (step + 1 == p->depth) {
            trace_pin = index;
            UI_TraceLink(favorite_trace_source,p->path[step].target);
            if (!UI_OTXBookOpenTable(row)) UI_StartSound(Menu_SelectItem(owner));
            return;
        }
        // Script links are pure pushmenu commands. Native rows need their
        // callback to select the correct group, material or catalog object.
        if (UI_OTXBookTarget(row) || UI_CoveringsBookTarget(row) || UI_PersonalMenuLink(row)) {
            if (!UI_OTXBookOpenTable(row)) Menu_SelectItem(owner);
        } else {
            UI_PushMenu(UI_FindMenu(p->path[step].target));
        }
        if (uis.activeMenu == owner || !uis.activeMenu || !uis.activeMenu->name ||
            strcmp(uis.activeMenu->name, p->path[step].target)) goto unavailable;
    }
    // The selected favorite may already own the open page.
    trace_pin = index;
    UI_TraceStart(favorite_trace_source, NULL);
    return;
unavailable:
    message("This menu is unavailable", "Это меню сейчас недоступно");
}

static int screen_width(void) { return Q_rint(scr_present.width * uis.scale); }
static int screen_height(void) { return Q_rint(scr_present.height * uis.scale); }
static int mouse_x(void) { return uis.mouseCoords[0] + UI_MenuBookViewport().x; }
static int mouse_y(void) { return uis.mouseCoords[1] + UI_MenuBookViewport().y; }
static const char *remove_label(void) { return tr("Delete", "Удалить"); }

static float remove_scale(void)
{
    // The favorite itself is drawn at the ordinary item size, even when hovered.
    return MenuColors_Size(MENU_SIZE_ITEM) - 4 * 0.05f;
}

static int button_height(float scale)
{
    int font = UI_MenuFont_Enabled() ? UI_MenuFont_LineHeight() : CONCHAR_HEIGHT;
    return (int)ceilf(font * scale) + 8;
}
static int line_height(void) { return button_height(MenuColors_Size(MENU_SIZE_ITEM)); }
static int pin_width(const char *s)
{
    return Q_clip(UI_MenuFont_TextWidthScale(s, MenuColors_Size(MENU_SIZE_ITEM)) + 14, 55, 170);
}

int UI_FavoritesFooter(void)
{
    return enabled && enabled->integer && count && shelf_menu && shelf_menu == uis.activeMenu &&
           shelf_width == screen_width() && shelf_height == screen_height() &&
           shelf_book == UI_MenuBookLayoutKey() ? line_height() + 6 : 0;
}

static bool inside(vrect_t r)
{
    return r.width > 0 && uis.mouseInside && mouse_x() >= r.x && mouse_y() >= r.y &&
           mouse_x() < r.x+r.width && mouse_y() < r.y+r.height;
}

static void block_local(vrect_t r)
{
    vrect_t canvas = UI_MenuBookViewport();
    r.x += canvas.x; r.y += canvas.y;
    obstacles[blocked++] = r;
}

static bool overlaps(vrect_t a, vrect_t b, int gap)
{
    return a.x < b.x+b.width+gap && a.x+a.width+gap > b.x &&
           a.y < b.y+b.height+gap && a.y+a.height+gap > b.y;
}

static bool fits(vrect_t r)
{
    if (r.x < bounds.x || r.y < bounds.y || r.x+r.width > bounds.x+bounds.width ||
        r.y+r.height > bounds.y+bounds.height) return false;
    for (int i=0; i<blocked; i++)
        if (overlaps(r,obstacles[i],2)) return false;
    return true;
}

static int decode(const byte coord[2], int span)
{
    return Q_rint((coord[0] + 256 * coord[1]) * (span / 65535.f));
}

static void encode(byte coord[2], int value, int span)
{
    unsigned n = Q_clip(Q_rint(65535.f * value / max(1,span)), 0, 65535);
    coord[0] = n & 255;
    coord[1] = n >> 8;
}

// The closest legal rectangle touches either its preferred coordinate, the
// screen margin, or an obstacle edge on each axis. Reflow never edits the saved anchor.
static bool place(vrect_t *out)
{
    const vrect_t anchor = *out;
    if (fits(anchor)) return true;
    int xs[2*(FAV_MAX+12)+3], ys[q_countof(xs)];
    int nx = 0, ny = 0;
    xs[nx++] = anchor.x; ys[ny++] = anchor.y;
    xs[nx++] = bounds.x; ys[ny++] = bounds.y;
    xs[nx++] = bounds.x+bounds.width-anchor.width; ys[ny++] = bounds.y+bounds.height-anchor.height;
    for (int i = 0; i < blocked; i++) {
        vrect_t b = obstacles[i];
        xs[nx++] = b.x-anchor.width-2; xs[nx++] = b.x+b.width+2;
        ys[ny++] = b.y-anchor.height-2; ys[ny++] = b.y+b.height+2;
    }
    int64_t best = INT64_MAX;
    for (int i=0; i<nx; i++) for (int j=0; j<ny; j++) {
        int64_t dx = xs[i]-anchor.x, dy = ys[j]-anchor.y, distance = dx*dx+dy*dy;
        vrect_t r = {xs[i],ys[j],anchor.width,anchor.height};
        if (distance < best && fits(r)) { *out = r; best = distance; }
    }
    return best != INT64_MAX;
}

static int base_blocks;
static void layout(void)
{
    const int sw = screen_width(), sh = screen_height(), h = line_height();
    const int footer = UI_FavoritesFooter();
    bounds = (vrect_t){3,3,sw-6,sh-footer-6};
    blocked = UI_BookObstacles(obstacles);
    // With a modal over a page, reserve both panels. Native menu layout keeps
    // the current parent underneath several confirmation and editing dialogs.
    int layer = uis.menuDepth - 1;
    while (layer > 0 && uis.layers[layer]->inherit_parent_scale) layer--;
    vrect_t r;
    for (int i = layer; i < uis.menuDepth && blocked < 8; i++) {
        menuFrameWork_t *m = uis.layers[i];
        if (!UI_IsMenuPage(m)) {
            // Custom dialogs own their entire viewport, including controls
            // outside ordinary menu row bounds. Use the separate strip here.
            block_local((vrect_t){0,0,uis.width,uis.height});
        } else if (Menu_PanelRect(m, &r)) {
            // Allow for the two decorative page leaves behind the panel.
            r.x -= 6; r.width += 12; r.height += 6;
            block_local(r);
        }
    }
    if (Menu_LogoObstacle(uis.layers[layer], &r)) block_local(r);
    if (UI_SearchObstacle(&r)) block_local(r);
    if (uis.activeMenu->title || uis.activeMenu->title_ru) {
        const char *title = uis.activeMenu->title;
        if (CL_MenuRussianDisplayEnabled() && uis.activeMenu->title_ru) title = uis.activeMenu->title_ru;
        int width = UI_MenuFont_TextWidthScale(title ? title : "", MenuColors_Size(MENU_SIZE_TITLE)) + 12;
        block_local((vrect_t){(uis.width-width)/2,0,width,h+6});
    }
    int status = Menu_StatusHeightForWidth(uis.activeMenu, uis.width);
    if (status) block_local((vrect_t){0,uis.height-status,uis.width,status});
    base_blocks = blocked;

    static struct {
        vrect_t obstacles[12], bounds;
        int n, h, first, footer;
        unsigned revision, style;
        bool ru;
        menuFrameWork_t *menu;
    } cache;
    unsigned style = MenuColors_LayoutRevision() + UI_MenuFont_Revision();
    bool ru = CL_MenuRussianDisplayEnabled();
    if (cache.menu == uis.activeMenu && cache.n == blocked && cache.h == h && cache.ru == ru &&
        cache.style == style && cache.first == first && cache.footer == footer && cache.revision == revision &&
        !memcmp(&cache.bounds,&bounds,sizeof(bounds)) && !memcmp(cache.obstacles,obstacles,blocked*sizeof(r))) return;
    cache.n = blocked; cache.bounds = bounds; cache.h = h; cache.first = first; cache.footer = footer;
    cache.revision = revision; cache.style = style; cache.ru = ru; cache.menu = uis.activeMenu;
    memcpy(cache.obstacles, obstacles, blocked*sizeof(r));
    memset(boxes, 0, sizeof(boxes)); prev = next = (vrect_t){0};
    visible = 0;
    page_end = count;
    if (footer) {
        // When even a compact label cannot fit, keep every shortcut reachable
        // in a paged strip outside the page, its status text and the bookmarks.
        int y = sh-footer+2, x = h+5;
        prev = (vrect_t){3,y,h,h};
        next = (vrect_t){sw-h-3,y,h,h};
        for (int i = first; i < count; i++) {
            int w = min(pin_width(caption(&pins[i])), max(1,sw-2*h-12));
            if (x+w > next.x-2) { page_end = i; break; }
            boxes[i] = (vrect_t){x,y,w,h}; x += w+3; visible++;
        }
        return;
    }
    for (int i=0; i<count; i++) {
        int w = pin_width(caption(&pins[i]));
        r = (vrect_t){decode(pins[i].x,sw-w),decode(pins[i].y,sh-h),w,h};
        if (!place(&r)) {
            r.width = min(w,55);
            if (!place(&r)) {
                shelf_menu = uis.activeMenu; shelf_width = sw; shelf_height = sh;
                shelf_book = UI_MenuBookLayoutKey(); first = 0;
                break;
            }
        }
        boxes[i] = obstacles[blocked++] = r;
        visible++;
    }
    blocked = base_blocks;
}

static bool drop_position(vrect_t *r)
{
    int w = pin_width(caption(&drag.entry)), h = line_height();
    *r = (vrect_t){Q_clip(mouse_x() - Q_rint(w*drag.grip), 3, max(3,screen_width()-3-w)),
                   Q_clip(mouse_y()-h/2, 3, max(3,screen_height()-3-h)), w, h};
    if (!uis.mouseInside || !fits(*r)) return false;
    for (int i = 0; i < count; i++) {
        vrect_t other = boxes[i];
        if (i != drag.pin && other.width && r->x < other.x+other.width+2 && r->x+r->width+2 > other.x &&
            r->y < other.y+other.height+2 && r->y+r->height+2 > other.y) return false;
    }
    return true;
}

static void changed(void)
{
    revision++;
    shelf_menu = NULL;
    first = 0;
    popup = -1;
}

static void save_error(void)
{
    message("Could not save favorites", "Не удалось сохранить избранное");
}

static void pin_drop(vrect_t r)
{
    int index = drag.pin < 0 ? count : drag.pin;
    if (index == FAV_MAX) {
        message("Favorites are full", "В избранном больше нет места");
        return;
    }
    favorite_t old = pins[index];
    bool added = index == count;
    pins[index] = drag.entry;
    encode(pins[index].x,r.x,screen_width()-r.width);
    encode(pins[index].y,r.y,screen_height()-r.height);
    if (added) count++;
    if (!save()) {
        if (added) count--;
        pins[index] = old;
        save_error();
        return;
    }
    changed();
    UI_StartSound(QMS_IN);
}

static void remove_pin(int index)
{
    favorite_t old = pins[index];
    size_t tail = (count-index-1) * sizeof(*pins);
    memmove(&pins[index], &pins[index+1], tail);
    count--;
    if (!save()) {
        memmove(&pins[index+1], &pins[index], tail);
        pins[index] = old;
        count++;
        save_error();
        return;
    }
    if (trace_pin == index) trace_pin = -1;
    else if (trace_pin > index) trace_pin--;
    changed();
    UI_StartSound(QMS_OUT);
}

static void begin(int pin, int tab, float grip)
{
    drag.held = true;
    drag.moved = false;
    drag.pin = pin;
    drag.tab = tab;
    drag.start_x = mouse_x(); drag.start_y = mouse_y();
    drag.grip = grip;
    popup = -1;
}

bool UI_FavoritesStartTab(int index, int level, menuCommon_t *item)
{
    if (!enabled->integer || !capture(&drag.entry, level, item)) return false;
    int existing = -1;
    for (int i=0; i<count; i++)
        if (same(&drag.entry,&pins[i])) { existing = i; break; }
    begin(existing,index,.5f);
    return true;
}

bool UI_FavoritesMouse(void)
{
    if (!enabled || !enabled->integer) {
        if (drag.held || popup >= 0) UI_FavoritesCancel();
        return false;
    }
    if (!drag.held) return popup >= 0;
    if (abs(mouse_x()-drag.start_x) >= 4 || abs(mouse_y()-drag.start_y) >= 4) drag.moved = true;
    return true;
}

static vrect_t context_rect(void)
{
    const vrect_t pin = boxes[popup];
    const int sw = screen_width(), sh = screen_height(), margin = 3, gap = 2;
    const float scale = remove_scale();
    const int w = min(sw - 2*margin, UI_MenuFont_TextWidthScale(remove_label(),scale) + 14);
    const int h = button_height(scale);
    if (pin.width <= 0 || w <= 0) return (vrect_t){0};

    // Keep the source visible. Other rows may sit underneath the popup.
    int x = Q_clip(pin.x, margin, sw - margin - w);
    int below = pin.y + pin.height + gap;
    int above = pin.y - gap - h;
    if (below + h <= sh - margin) return (vrect_t){x,below,w,h};
    if (above >= margin) return (vrect_t){x,above,w,h};

    // On a very short viewport, use the space to either side of the source.
    int right = pin.x + pin.width + gap, left = pin.x - gap - w;
    int y = Q_clip(pin.y, margin, max(margin,sh - margin - h));
    if (right + w <= sw - margin) return (vrect_t){right,y,w,h};
    if (left >= margin) return (vrect_t){left,y,w,h};
    int room_above = pin.y - gap - margin, room_below = sh - margin - below;
    if (room_above > room_below) return (vrect_t){x,margin,w,max(0,room_above)};
    return (vrect_t){x,below,w,max(0,room_below)};
}

bool UI_FavoritesOwnInput(void)
{
    return enabled && enabled->integer && (drag.held || popup >= 0);
}

bool UI_FavoritesKey(int key, bool down)
{
    if (!enabled || !enabled->integer || !uis.activeMenu || uis.activeMenu->keywait) {
        if (drag.held || popup >= 0) UI_FavoritesCancel();
        return false;
    }
    if (drag.held) {
        if (!down && key == K_MOUSE1) {
            UI_FavoritesMouse();
            drag.held = false;
            layout();
            if (drag.moved) {
                vrect_t r;
                if (drop_position(&r)) pin_drop(r);
                else message("Choose a free spot", "Выбери свободное место");
            } else if (drag.tab >= 0) UI_BookClickTab(drag.tab);
            else if (inside(boxes[drag.pin])) open_pin(drag.pin);
        } else if (down && (key == K_ESCAPE || key == K_MOUSE2)) drag.held = false;
        return true;
    }
    if (!down || !count) return false;
    if (popup >= 0) {
        if (key == K_ESCAPE || key == K_MOUSE2) { popup = -1; return true; }
        if (key == K_MOUSE1 || key == K_ENTER) {
            layout();
            vrect_t command = context_rect();
            int index = popup;
            popup = -1;
            if (command.width && command.height && (key == K_ENTER || inside(command))) remove_pin(index);
        }
        return true;
    }
    if (key != K_MOUSE1 && key != K_MOUSE2) return false;
    layout();
    if (UI_FavoritesFooter() && key == K_MOUSE1) {
        if (inside(prev)) { first = max(0,first-max(1,visible)); return true; }
        if (inside(next)) { if (page_end < count) first = page_end; return true; }
    }
    for (int i=0; i<count; i++) if (inside(boxes[i])) {
        UI_MenuSearchReset();
        if (key == K_MOUSE2) popup = i;
        else {
            drag.entry = pins[i];
            begin(i,-1,(mouse_x()-boxes[i].x)/(float)boxes[i].width);
        }
        return true;
    }
    return false;
}

void UI_FavoritesDraw(void)
{
    if (!enabled->integer && (drag.held || popup >= 0)) UI_FavoritesCancel();
    if (!enabled->integer || (!count && !drag.held && uis.realtime >= notice_until)) {
        if (UI_TraceActive()) {
            layout();
            UI_TraceDraw(obstacles,base_blocks);
        }
        return;
    }
    layout();
    float item_scale = MenuColors_Size(MENU_SIZE_ITEM);
    if (UI_FavoritesFooter() && visible < count) {
        UI_BookDrawButton(prev,"<",false,inside(prev),item_scale);
        UI_BookDrawButton(next,">",false,inside(next),item_scale);
    }
    for (int i=0; i<count; i++) {
        if (!boxes[i].width) continue;
        bool hot = popup >= 0 ? i == popup : inside(boxes[i]);
        UI_BookDrawButton(boxes[i],caption(&pins[i]),false,hot,item_scale);
    }
    if (UI_TraceActive()) {
        int n = base_blocks;
        for (int i=0; i<count; i++) if (boxes[i].width) obstacles[n++] = boxes[i];
        UI_TraceDraw(obstacles,n);
    }
    if (drag.held && drag.moved) {
        vrect_t r;
        if (drop_position(&r)) {
            UI_FavoriteGuides(r,boxes,count,drag.pin);
            UI_BookDrawButton(r,caption(&drag.entry),true,true,MenuColors_Size(MENU_SIZE_SELECTED));
        }
        else UI_DrawString(mouse_x()+5,mouse_y()+4,UI_LEFT,"×");
    }
    if (uis.realtime < notice_until)
        UI_DrawString(screen_width()/2,screen_height()-CONCHAR_HEIGHT-2,UI_CENTER,notice);
    if (popup >= 0) {
        vrect_t r = context_rect();
        if (r.width < 6 || r.height < 7) { popup = -1; return; }
        // The themed button is translucent. Give its face a solid backing so
        // text from underlying rows cannot show through the command.
        R_DrawFill32(r.x+1,r.y,r.width-2,r.height-2,
                     MenuColors_Get(MENU_COLOR_PANEL, MakeColor(18,22,30,255)));
        UI_BookDrawButton(r,remove_label(),true,inside(r),remove_scale());
    }
}

void UI_FavoritesInfo(void)
{
    if (!S_QualificationFixtures() || !uis.activeMenu) return;
    layout();
    Com_Printf("UI_FAVORITES enabled=%d count=%d held=%d moved=%d shelf=%d popup=%d\n",
               !!enabled->integer,count,drag.held,drag.moved,UI_FavoritesFooter(),popup);
    for (int i=0; i<count; i++)
        Com_Printf("UI_FAVORITE %d rect=%d,%d,%d,%d target=%s\n",i,boxes[i].x,boxes[i].y,
                   boxes[i].width,boxes[i].height,pins[i].path[pins[i].depth-1].target);
    if (popup >= 0) {
        vrect_t remove_box = context_rect();
        Com_Printf("UI_FAVORITE_REMOVE rect=%d,%d,%d,%d\n",remove_box.x,remove_box.y,remove_box.width,remove_box.height);
        Com_Printf("UI_FAVORITE_REMOVE_TEXT scale=%.2f width=%d label=%s\n",remove_scale(),
                   UI_MenuFont_TextWidthScale(remove_label(),remove_scale()),remove_label());
    }
    if (!strcmp(Cmd_Argv(1),"favorites"))
        for (int i=0; i<base_blocks; i++) {
            vrect_t r = obstacles[i];
            Com_Printf("UI_FAVORITE_BLOCK %d,%d,%d,%d\n",r.x,r.y,r.width,r.height);
        }
}
