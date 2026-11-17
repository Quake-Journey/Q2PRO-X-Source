/*
===========================================================================
Q2PRO-X 1.6 MAPGEN-1 — the generator's modal notice.

The generator refuses work for reasons a player can act on: a map they named
is not installed, a fidelity this build cannot honour. Printing that to the
console is not telling them - the console is behind the menu they are standing
in - so the refusal is shown where the decision was made, with one OK button
and nothing else to decide.

It is a NOTICE and never a question. Whatever it reports has already been
refused by the time it appears; dismissing it changes nothing, which is why
there is no Cancel to weigh against the OK.

Its own file, and its own state, because the accepted AVFX and Network God
modals are the confirmations of other features and generalising one of them
into a shared widget would put this feature's failures inside theirs.
===========================================================================
*/

#include "ui.h"
#include "dialog_style.h"
#include "client/ru_input.h"

#define MGN_W             560
#define MGN_MARGIN         18
#define MGN_X_SIZE UI_DialogCloseSize()
#define MGN_BTN_W         128
#define MGN_BTN_H UI_DialogButtonHeight()
#define MGN_BODY_TOP UI_DialogBodyTop()
#define MGN_CONTENT_GAP    16
#define MGN_BOTTOM_PAD     14
#define MGN_MAX_LINES 64
#define MGN_LINE_BUF      320
#define MGN_TEXT_MAX     1024

typedef struct {
    vrect_t panel, close, ok, cancel;
    int body_y, body_width, body_lines;
} mgn_layout_t;

static menuFrameWork_t s_menu;
static bool s_active;
static bool s_registered;
static char s_title[128];
static char s_body[MGN_TEXT_MAX];
static bool MGN_Ru(void)
{
    return CL_MenuRussianDisplayEnabled();
}

/*
 * Where the body comes from when it is not a fixed string.
 *
 * A build takes minutes, so a panel that showed the words it was opened with
 * would be a panel that lies for most of the time it is up. When this is set
 * the body is asked for again on every frame that draws it.
 */
static mapgen_notice_body_t s_live;
/*
 * What to do if the player says yes, and what to call the button.
 *
 * NULL for every notice: those report something already settled, and a second
 * button would be asking about a decision that has been made. A confirmation
 * is the other case - the build is alive and only the player can say whether
 * ending it is what they meant.
 */
static mapgen_notice_confirm_fn s_confirm;
static char s_confirm_label[64];
static bool s_focus_confirm;

/*
 * The list mode.
 *
 * Rows come from whoever opened it, on every frame that draws - a map being
 * built has to move from "generating 40%" to "ready" while the list is open,
 * and a snapshot taken at open time could not.
 */
#define MGN_ROWS_VISIBLE   10

static mapgen_notice_rows_fn   s_rows;
static mapgen_notice_choose_fn s_choose;
static int  s_selected;
static int  s_scroll;
static int  s_row_count;
static unsigned s_last_click_ms;
static int  s_last_click_row = -1;

static const char *MGN_Body(char *scratch, size_t size)
{
    if (!s_live)
        return s_body;
    scratch[0] = '\0';
    s_live(scratch, size, MGN_Ru());
    return scratch;
}

static int MGN_Utf8SeqLen(byte b)
{
    if (b < 0x80) return 1;
    if ((b & 0xE0) == 0xC0) return 2;
    if ((b & 0xF0) == 0xE0) return 3;
    if ((b & 0xF8) == 0xF0) return 4;
    return 1;
}

/*
 * One line's worth of a paragraph, broken on a space where there is one.
 *
 * The same routine the accepted modals use, because a map name is often long
 * enough to need it and a line that runs off the panel is a line nobody can
 * read.
 */
static const char *MGN_FillLine(const char *src, int max_width, char *out)
{
    int len = 0, last_space_len = -1;
    const char *last_space_src = NULL;

    while (*src == ' ') src++;
    while (*src) {
        int n = MGN_Utf8SeqLen((byte)*src);
        const char *seq = src;
        char first = *src;
        if (len + n >= MGN_LINE_BUF - 1) break;
        for (int i = 0; i < n && *src; i++) out[len++] = *src++;
        out[len] = '\0';
        if (UI_DialogTextWidth(out) > max_width && len > n) {
            len -= n;
            out[len] = '\0';
            src = seq;
            break;
        }
        if (first == ' ') {
            last_space_len = len;
            last_space_src = src;
        }
    }
    out[len] = '\0';
    if (*src && *src != ' ' && last_space_src) {
        out[last_space_len] = '\0';
        src = last_space_src;
    }
    while (len > 0 && out[len - 1] == ' ') out[--len] = '\0';
    return src;
}

/* The body is one string with newlines: the caller composes it, because only
   the caller knows which maps were missing. */
static int MGN_Wrap(int max_width, char lines[][MGN_LINE_BUF])
{
    char scratch[MGN_TEXT_MAX];
    int count = 0;
    const char *p = MGN_Body(scratch, sizeof(scratch));

    while (*p && count < MGN_MAX_LINES) {
        const char *nl = strchr(p, '\n');
        char paragraph[MGN_TEXT_MAX];
        const size_t len = nl ? (size_t)(nl - p) : strlen(p);
        const size_t take = len < sizeof(paragraph) ? len : sizeof(paragraph) - 1;
        memcpy(paragraph, p, take);
        paragraph[take] = '\0';
        p = nl ? nl + 1 : p + len;

        if (!paragraph[0]) {                /* a deliberate blank separator */
            lines[count++][0] = '\0';
            continue;
        }
        const char *at = paragraph;
        while (*at && count < MGN_MAX_LINES) {
            while (*at == ' ') at++;
            if (!*at) break;
            at = MGN_FillLine(at, max_width, lines[count++]);
        }
    }
    return count;
}

static void MGN_LayoutRaw(mgn_layout_t *l)
{
    char lines[MGN_MAX_LINES][MGN_LINE_BUF];
    int w = min(MGN_W, uis.width - 24);
    const int body_width = max(96, w - 2 * MGN_MARGIN);
    /* A list is as tall as the rows it shows, plus the line above them that
       says what to do with one. */
    const int body_lines = s_rows ? (MGN_ROWS_VISIBLE + 2)
                                  : max(1, MGN_Wrap(body_width, lines));
    const int button_y = MGN_BODY_TOP + body_lines * UI_DialogRowHeight()
                       + MGN_CONTENT_GAP;
    int h = button_y + MGN_BTN_H + MGN_BOTTOM_PAD;

    l->panel = (vrect_t){ (uis.width - w) / 2, (uis.height - h) / 2, w, h };
    l->close = (vrect_t){ l->panel.x + w - MGN_X_SIZE - 6,
                          l->panel.y + 6, MGN_X_SIZE, MGN_X_SIZE };
    l->body_y = l->panel.y + MGN_BODY_TOP;
    l->body_width = body_width;
    l->body_lines = body_lines;
    if (s_confirm || s_rows) {
        const int gap = 22;
        const int pair = 2 * MGN_BTN_W + gap;
        const int bx = l->panel.x + (w - pair) / 2;
        l->ok = (vrect_t){ bx, l->panel.y + button_y, MGN_BTN_W, MGN_BTN_H };
        l->cancel = (vrect_t){ bx + MGN_BTN_W + gap, l->panel.y + button_y,
                               MGN_BTN_W, MGN_BTN_H };
    } else {
        l->ok = (vrect_t){ l->panel.x + (w - MGN_BTN_W) / 2,
                           l->panel.y + button_y, MGN_BTN_W, MGN_BTN_H };
        l->cancel = (vrect_t){ 0, 0, 0, 0 };
    }
}

static void MGN_Layout(mgn_layout_t *l)
{
    ui_dialog_fit=1;
    for(int attempt=0;attempt<24;attempt++) {
        MGN_LayoutRaw(l);
        if(l->panel.height<=uis.height-20) break;
        ui_dialog_fit*=.9f;
    }
}

static void MGN_DrawRect(const vrect_t *r, uint32_t color)
{
    R_DrawFill32(r->x, r->y, r->width, 1, color);
    R_DrawFill32(r->x, r->y + r->height - 1, r->width, 1, color);
    R_DrawFill32(r->x, r->y, 1, r->height, color);
    R_DrawFill32(r->x + r->width - 1, r->y, 1, r->height, color);
}

static void MGN_DrawButton(const vrect_t *r, const char *label, bool selected)
{
    const bool hover = UI_CursorInRect(r);
    const uint32_t fill = selected || hover ? MenuColors_Get(MENU_COLOR_DIALOG_SELECTED, MakeColor(42, 92, 118, 240))
                                            : MenuColors_Get(MENU_COLOR_DIALOG_BUTTON, MakeColor(30, 54, 70, 230));
    const uint32_t rim = selected ? MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(205, 235, 255, 255))
                       : hover ? MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(145, 195, 225, 240))
                               : MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(85, 125, 150, 220));

    R_DrawFill32(r->x, r->y, r->width, r->height, fill);
    MGN_DrawRect(r, rim);
    R_SetColor(MenuColors_Get((selected || hover) ? MENU_COLOR_DIALOG_SELECTED_TEXT : MENU_COLOR_DIALOG_BUTTON_TEXT, MakeColor(238, 247, 255, 255)));
    UI_DialogButtonText(r, label);
    R_ClearColor();
}

/*
 * The rows, with the selection under a bar and the scroll kept around it.
 *
 * Asked for again every frame: a map being built moves along while the list is
 * open, and a list that froze at the moment it was opened would be a list that
 * lies about the one row somebody is watching.
 */
static void MGN_DrawRows(const mgn_layout_t *l)
{
    mapgen_notice_row_t rows[MGN_ROWS_MAX];
    const bool ru = MGN_Ru();
    const int row_h = UI_DialogRowHeight();

    s_row_count = s_rows(rows, MGN_ROWS_MAX);
    if (s_selected >= s_row_count)
        s_selected = s_row_count - 1;
    if (s_selected < 0)
        s_selected = 0;
    if (s_scroll > s_selected)
        s_scroll = s_selected;
    if (s_selected >= s_scroll + MGN_ROWS_VISIBLE)
        s_scroll = s_selected - MGN_ROWS_VISIBLE + 1;
    if (s_scroll > s_row_count - MGN_ROWS_VISIBLE)
        s_scroll = s_row_count - MGN_ROWS_VISIBLE;
    if (s_scroll < 0)
        s_scroll = 0;

    if (!s_row_count) {
        R_SetColor(MenuColors_Get(MENU_COLOR_DIALOG_TEXT, MakeColor(200, 218, 232, 255)));
        UI_DialogText(l->panel.x + MGN_MARGIN, l->body_y, UI_LEFT,
                        ru ? "Ты ещё ничего не построил."
                           : "You have not built anything yet.");
        R_ClearColor();
        return;
    }

    for (int i = 0; i < MGN_ROWS_VISIBLE; i++) {
        const int index = s_scroll + i;
        if (index >= s_row_count)
            break;
        const int y = l->body_y + i * row_h;
        if (index == s_selected)
            R_DrawFill32(l->panel.x + MGN_MARGIN - 4, y - 1,
                         l->body_width + 8, row_h,
                         MenuColors_Get(MENU_COLOR_DIALOG_SELECTED, MakeColor(42, 92, 118, 235)));
        R_SetColor(index == s_selected ? MenuColors_Get(MENU_COLOR_DIALOG_SELECTED_TEXT, MakeColor(238, 247, 255, 255))
                                       : MenuColors_Get(MENU_COLOR_DIALOG_TEXT, MakeColor(200, 218, 232, 255)));
        UI_DialogText(l->panel.x + MGN_MARGIN, y, UI_LEFT, rows[index].name);
        if (rows[index].status[0]) {
            R_SetColor(rows[index].building
                           ? MenuColors_Get(MENU_COLOR_DIALOG_ERROR, MakeColor(255, 210, 140, 255))
                           : MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(160, 205, 175, 255)));
            UI_DialogText(l->panel.x + l->panel.width - MGN_MARGIN, y,
                            UI_RIGHT, rows[index].status);
        }
    }
    R_ClearColor();

    /* How much of the list is off-screen, said in words rather than by a bar
       nobody can grab. */
    if (s_row_count > MGN_ROWS_VISIBLE) {
        char more[96];
        Q_snprintf(more, sizeof(more),
                   ru ? "%d из %d — крути колесом или стрелками"
                      : "%d of %d - wheel or arrows",
                   s_selected + 1, s_row_count);
        R_SetColor(MenuColors_Get(MENU_COLOR_DIALOG_TEXT, MakeColor(150, 170, 190, 255)));
        UI_DialogText(l->panel.x + MGN_MARGIN,
                        l->body_y + (MGN_ROWS_VISIBLE + 1) * row_h,
                        UI_LEFT, more);
        R_ClearColor();
    }
}

static void MGN_Draw(menuFrameWork_t *self)
{
    char lines[MGN_MAX_LINES][MGN_LINE_BUF];
    mgn_layout_t l;
    (void)self;

    if (uis.menuDepth >= 2) {
        menuFrameWork_t *parent = uis.layers[uis.menuDepth - 2];
        if (parent->draw) parent->draw(parent); else Menu_Draw(parent);
    }
    R_ClearColor();
    R_DrawFill32(0, 0, uis.width, uis.height, MakeColor(0, 0, 0, 155));

    MGN_Layout(&l);
    R_DrawFill32(l.panel.x, l.panel.y, l.panel.width, l.panel.height,
                 MenuColors_Get(MENU_COLOR_DIALOG_PANEL, MakeColor(17, 22, 29, 244)));
    R_DrawFill32(l.panel.x, l.panel.y, l.panel.width, 2,
                 MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(120, 205, 245, 255)));
    MGN_DrawRect(&l.panel, MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(70, 125, 165, 235)));

    R_SetColor(MenuColors_Get(MENU_COLOR_DIALOG_TITLE, MakeColor(238, 247, 255, 255)));
    UI_DialogTitle(l.panel.x + l.panel.width / 2, l.panel.y + 15, UI_CENTER, s_title, l.panel.width - 2 * (MGN_X_SIZE + 12));
    R_ClearColor();

    if (s_rows) {
        MGN_DrawRows(&l);
    } else {
        const int count = MGN_Wrap(l.body_width, lines);
        R_SetColor(MenuColors_Get(MENU_COLOR_DIALOG_TEXT, MakeColor(255, 200, 165, 255)));
        for (int i = 0; i < count; i++) {
            if (!lines[i][0])
                continue;
            UI_DialogText(l.panel.x + MGN_MARGIN,
                            l.body_y + i * UI_DialogRowHeight(),
                            UI_LEFT, lines[i]);
        }
        R_ClearColor();
    }

    if (s_rows) {
        MGN_DrawButton(&l.ok, MGN_Ru() ? "Играть" : "Play", true);
        MGN_DrawButton(&l.cancel, MGN_Ru() ? "Отмена" : "Cancel", false);
    } else if (s_confirm) {
        MGN_DrawButton(&l.ok, s_confirm_label, s_focus_confirm);
        MGN_DrawButton(&l.cancel, MGN_Ru() ? "Отмена" : "Cancel",
                       !s_focus_confirm);
    } else {
        MGN_DrawButton(&l.ok, MGN_Ru() ? "ОК" : "OK", true);
    }

    const bool hx = UI_CursorInRect(&l.close);
    R_DrawFill32(l.close.x, l.close.y, l.close.width, l.close.height,
                 hx ? MenuColors_Get(MENU_COLOR_DIALOG_SELECTED, MakeColor(132, 55, 60, 240)) : MenuColors_Get(MENU_COLOR_DIALOG_BUTTON, MakeColor(58, 39, 44, 230)));
    MGN_DrawRect(&l.close, hx ? MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(240, 175, 175, 255))
                              : MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(120, 95, 105, 220)));
    R_SetColor(MenuColors_Get(MENU_COLOR_DIALOG_BUTTON_TEXT, MakeColor(245, 225, 225, 255)));
    UI_DialogButtonText(&l.close, "X");
    R_ClearColor();
}

/*
 * A notice has one way out because there is nothing to decide; a confirmation
 * has two, and the safe one has the focus.
 */
static void MGN_Confirm(void)
{
    const mapgen_notice_confirm_fn go = s_confirm;
    UI_PopMenu();               /* the panel is gone before the deed */
    if (go)
        go();
}

/* Start the selected map. The panel closes first: what happens next is a
   map load, and a modal over it would be a modal over nothing. */
static void MGN_ChooseSelected(void)
{
    mapgen_notice_row_t rows[MGN_ROWS_MAX];
    const mapgen_notice_choose_fn choose = s_choose;
    char name[MAX_QPATH];

    if (!s_rows || !choose)
        return;
    const int count = s_rows(rows, MGN_ROWS_MAX);
    if (s_selected < 0 || s_selected >= count)
        return;
    Q_strlcpy(name, rows[s_selected].name, sizeof(name));

    UI_PopMenu();
    choose(name);
}

/* Which row the cursor is over, or -1. */
static int MGN_RowAtCursor(const mgn_layout_t *l)
{
    const int row_h = UI_DialogRowHeight();
    for (int i = 0; i < MGN_ROWS_VISIBLE; i++) {
        const int index = s_scroll + i;
        if (index >= s_row_count)
            break;
        const vrect_t r = { l->panel.x + MGN_MARGIN - 4,
                            l->body_y + i * row_h - 1,
                            l->body_width + 8, row_h };
        if (UI_CursorInRect(&r))
            return index;
    }
    return -1;
}

static menuSound_t MGN_Keydown(menuFrameWork_t *self, int key)
{
    (void)self;

    if (key == K_ESCAPE || key == K_MOUSE2) {
        UI_PopMenu();
        return QMS_OUT;
    }

    if (s_rows) {
        switch (key) {
        case K_UPARROW: case K_KP_UPARROW:
            if (s_selected > 0) s_selected--;
            return QMS_MOVE;
        case K_DOWNARROW: case K_KP_DOWNARROW:
            if (s_selected + 1 < s_row_count) s_selected++;
            return QMS_MOVE;
        case K_PGUP: case K_KP_PGUP:
            s_selected -= MGN_ROWS_VISIBLE;
            if (s_selected < 0) s_selected = 0;
            return QMS_MOVE;
        case K_PGDN: case K_KP_PGDN:
            s_selected += MGN_ROWS_VISIBLE;
            if (s_selected >= s_row_count) s_selected = s_row_count - 1;
            return QMS_MOVE;
        case K_HOME: case K_KP_HOME:
            s_selected = 0;
            return QMS_MOVE;
        case K_END: case K_KP_END:
            s_selected = s_row_count - 1;
            return QMS_MOVE;
        case K_MWHEELUP:
            if (s_selected > 0) s_selected--;
            return QMS_SILENT;
        case K_MWHEELDOWN:
            if (s_selected + 1 < s_row_count) s_selected++;
            return QMS_SILENT;
        case K_ENTER: case K_KP_ENTER:
            MGN_ChooseSelected();
            return QMS_IN;
        default:
            break;
        }
    }
    if (s_confirm && (key == K_TAB || key == K_LEFTARROW || key == K_RIGHTARROW
                      || key == K_KP_LEFTARROW || key == K_KP_RIGHTARROW
                      || key == K_UPARROW || key == K_DOWNARROW)) {
        s_focus_confirm = !s_focus_confirm;
        return QMS_MOVE;
    }
    if (key == K_ENTER || key == K_KP_ENTER) {
        if (s_confirm && s_focus_confirm)
            MGN_Confirm();
        else
            UI_PopMenu();
        return QMS_OUT;
    }
    if (key == K_MOUSE1 && s_rows) {
        mgn_layout_t l;
        MGN_Layout(&l);
        const int row = MGN_RowAtCursor(&l);
        if (row >= 0) {
            const unsigned now = (unsigned)uis.realtime;
            const bool second = row == s_last_click_row
                             && now - s_last_click_ms < 400u;
            s_selected = row;
            s_last_click_row = row;
            s_last_click_ms = now;
            if (second)
                MGN_ChooseSelected();    /* a double click starts it */
            return QMS_IN;
        }
        if (UI_CursorInRect(&l.ok)) {
            MGN_ChooseSelected();
            return QMS_IN;
        }
        if (UI_CursorInRect(&l.close) || UI_CursorInRect(&l.cancel)) {
            UI_PopMenu();
            return QMS_OUT;
        }
        return QMS_SILENT;
    }

    if (key == K_MOUSE1) {
        mgn_layout_t l;
        MGN_Layout(&l);
        if (s_confirm && UI_CursorInRect(&l.ok)) {
            MGN_Confirm();
            return QMS_OUT;
        }
        if (UI_CursorInRect(&l.close)
            || UI_CursorInRect(s_confirm ? &l.cancel : &l.ok)) {
            UI_PopMenu();
            return QMS_OUT;
        }
        return QMS_SILENT;
    }
    return QMS_NOTHANDLED;
}

static bool MGN_Push(menuFrameWork_t *self)
{
    (void)self;
    s_active = true;
    return true;
}

static void MGN_Pop(menuFrameWork_t *self)
{
    (void)self;
    s_active = false;
    s_live = NULL;
    s_confirm = NULL;
    s_rows = NULL;
    s_choose = NULL;
    s_menu.nitems = 0;
}

static void MGN_Size(menuFrameWork_t *self) { (void)self; }

void UI_MapGen_NoticeInit(void)
{
    if (s_registered)
        return;
    memset(&s_menu, 0, sizeof(s_menu));
    s_menu.name = "q2prox_mapgen_notice";
    s_menu.transparent = true;
    s_menu.push = MGN_Push;
    s_menu.pop = MGN_Pop;
    s_menu.size = MGN_Size;
    s_menu.draw = MGN_Draw;
    s_menu.keydown = MGN_Keydown;
    s_registered = true;
}

/*
 * Show a refusal where it was asked for.
 *
 * Silent when there is no menu to show it in - a console run says the same
 * thing on the console and does not need a modal nobody is looking at - and
 * silent when one is already up, because a second notice over the first would
 * hide the reason the first one appeared.
 */
void UI_MapGen_Notice(const char *title, const char *body)
{
    if (!uis.initialized || !uis.activeMenu || s_active)
        return;
    if (!title || !body)
        return;

    UI_MapGen_NoticeInit();
    s_live = NULL;
    Q_strlcpy(s_title, title, sizeof(s_title));
    Q_strlcpy(s_body, body, sizeof(s_body));
    UI_PushMenu(&s_menu);
}

/*
 * The same panel, kept current.
 *
 * `body` is called on every frame that draws it, so a build that takes ten
 * minutes is a window somebody can watch rather than a sentence that was true
 * once. Closing it stops nothing; opening it again shows where the build is
 * now.
 */
void UI_MapGen_LiveNotice(const char *title, mapgen_notice_body_t body)
{
    if (!uis.initialized || !uis.activeMenu || s_active)
        return;
    if (!title || !body)
        return;

    UI_MapGen_NoticeInit();
    s_body[0] = '\0';
    s_live = body;
    s_confirm = NULL;
    Q_strlcpy(s_title, title, sizeof(s_title));
    UI_PushMenu(&s_menu);
}

/*
 * The question that has to be asked wherever the player is.
 *
 * `activeMenu` is whatever they left on screen - in a game or at the console,
 * nothing - so a question that waits for a menu is a question usually not
 * asked. This one decides whether ten minutes of building survives, so it
 * opens what it needs.
 *
 * Only for that kind. Asking "shall I start a build?" of somebody who just
 * typed the command is asking a question whose answer they already gave, and
 * opening a menu over their console to ask it is how `mapgen_start` stopped
 * starting anything.
 */
bool UI_MapGen_ConfirmUrgent(const char *title, const char *body,
                             const char *confirm_label,
                             mapgen_notice_confirm_fn on_confirm)
{
    if (!uis.initialized)
        return false;
    if (!title || !body || !confirm_label || !on_confirm)
        return false;

    /*
     * Pushed with nothing underneath it, if that is where the player is.
     *
     * Asking the engine for its default menu first does not work and should
     * not have been asked: that is a startup preference, and it declines for
     * any game that was launched with a command line. This panel is a menu in
     * its own right - pushing it makes it the active one, and its draw already
     * copes with being the only layer.
     */
    const bool replacing = s_active;

    UI_MapGen_NoticeInit();
    s_live = NULL;
    s_rows = NULL;
    s_choose = NULL;
    s_confirm = on_confirm;
    s_focus_confirm = false;
    Q_strlcpy(s_confirm_label, confirm_label, sizeof(s_confirm_label));
    Q_strlcpy(s_title, title, sizeof(s_title));
    Q_strlcpy(s_body, body, sizeof(s_body));
    if (!replacing)
        UI_PushMenu(&s_menu);
    return true;
}

/*
 * The maps you built, newest first.
 *
 * The rows are asked for on every frame that draws, so a map still being built
 * moves from "generating" to "ready" while the list is open. Choosing one
 * closes the panel and hands the name back: what happens next is a map load,
 * and a modal over that would be a modal over nothing.
 */
bool UI_MapGen_MapList(const char *title, mapgen_notice_rows_fn rows,
                       mapgen_notice_choose_fn choose)
{
    if (!uis.initialized || !uis.activeMenu || s_active)
        return false;
    if (!title || !rows || !choose)
        return false;

    UI_MapGen_NoticeInit();
    s_live = NULL;
    s_confirm = NULL;
    s_body[0] = '\0';
    s_rows = rows;
    s_choose = choose;
    s_selected = 0;
    s_scroll = 0;
    s_row_count = 0;
    s_last_click_row = -1;
    Q_strlcpy(s_title, title, sizeof(s_title));
    UI_PushMenu(&s_menu);
    return true;
}

/*
 * Ask, rather than tell.
 *
 * The cancel keeps the focus, because the confirm here ends something the
 * player has been waiting on and a stray Enter should not do that. False when
 * there was no menu to ask in - the caller then has to decide for itself, and
 * must not assume it was asked.
 */
bool UI_MapGen_Confirm(const char *title, const char *body,
                       const char *confirm_label,
                       mapgen_notice_confirm_fn on_confirm)
{
    if (!uis.initialized || !uis.activeMenu)
        return false;
    if (!title || !body || !confirm_label || !on_confirm)
        return false;

    /*
     * Over our own panel, in place.
     *
     * The progress window is open for the whole of a build, and a build is
     * exactly when the player has to be asked whether closing the game is
     * meant. Declining because a panel was already up meant the question was
     * never asked at the one time it mattered - and the caller took that for
     * "there was nowhere to ask" and quit.
     */
    const bool replacing = s_active;

    UI_MapGen_NoticeInit();
    s_live = NULL;
    s_rows = NULL;
    s_choose = NULL;
    s_confirm = on_confirm;
    s_focus_confirm = false;
    Q_strlcpy(s_confirm_label, confirm_label, sizeof(s_confirm_label));
    Q_strlcpy(s_title, title, sizeof(s_title));
    Q_strlcpy(s_body, body, sizeof(s_body));
    if (!replacing)
        UI_PushMenu(&s_menu);
    return true;
}
