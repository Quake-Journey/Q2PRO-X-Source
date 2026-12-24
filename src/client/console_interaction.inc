// Mouse positions refer to the rows actually drawn, even during reflow.
static struct {
    con_visible_row_t rows[CON_TOTALLINES];
    int count, bottom, display;
} con_view;

static void con_view_rebase(void)
{
    for (int i = 0; i < con_view.count; i++) con_view.rows[i].row -= CON_TOTALLINES;
}

static bool Con_SelectionBounds(con_point_t *lo, con_point_t *hi)
{
    *lo = con_sel.anchor;
    *hi = con_sel.focus;
    if (lo->row > hi->row || (lo->row == hi->row && lo->col > hi->col)) {
        *lo = con_sel.focus;
        *hi = con_sel.anchor;
    }
    return lo->row > con.current - CON_TOTALLINES && hi->row <= con.current &&
           (lo->row != hi->row || lo->col != hi->col);
}

static void Con_SelectionMove(void)
{
    if (!con_view.count || !con_mouse_inside) return;
    int fw = Con_FontW(), fh = Con_FontH();
    int index = Q_clip((con_view.bottom - 1 - con_mouse_y) / fh, 0, con_view.count - 1);
    con_visible_row_t slice = con_view.rows[index];
    const consoleLine_t *line = &con.text[slice.row & CON_TOTALLINES_MASK];
    int len = strnlen(line->text, CON_LINEWIDTH);
    int col = (con_mouse_x - con_text_left - fw + fw / 2) / fw;
    con_sel.focus = (con_point_t){slice.row, min(len, slice.start + Q_clip(col, 0, slice.columns))};
}

static void Con_SelectionDraw(int row, int start, int count, int x, int y)
{
    con_point_t lo, hi;
    if (!Con_SelectionBounds(&lo, &hi) || row < lo.row || row > hi.row) return;
    const consoleLine_t *line = &con.text[row & CON_TOTALLINES_MASK];
    int a = row == lo.row ? max(start, lo.col) : start;
    int b = min(start + count, (int)strnlen(line->text, CON_LINEWIDTH));
    if (row == hi.row) b = min(b, hi.col);
    if (b <= a) return;
    color_t fill = {.u32 = MenuColors_Get(MENU_COLOR_CON_SELECTED, MakeColor(49,113,184,255))};
    fill.u8[3] = 205;
    R_DrawFill32(x + (a - start) * Con_FontW(), y, (b - a) * Con_FontW(), Con_FontH(), fill.u32);
}

static char *Con_SelectionText(void)
{
    con_point_t lo, hi;
    if (!Con_SelectionBounds(&lo, &hi)) return NULL;
    char *result = Z_Malloc((hi.row - lo.row + 1) * (3 * CON_LINEWIDTH + 2) + 1);
    int out = 0, last = -1;
    for (int r = lo.row; r <= hi.row; r++) {
        if (!Con_RowMatches(r)) continue;
        const consoleLine_t *line = &con.text[r & CON_TOTALLINES_MASK];
        int start = r == lo.row ? lo.col : 0;
        int end = r == hi.row ? hi.col : CON_LINEWIDTH;
        if (last >= 0) {
            if (line->continuation && last + 1 == r) {
                start = line->ts_len;
            } else {
                result[out++] = '\r';
                result[out++] = '\n';
            }
        }
        out += Con_EncodeCells(line, start, end, result + out);
        last = r;
    }
    result[out] = 0;
    return result;
}

static bool Con_CopySelection(void)
{
    if (!vid || !vid->set_clipboard_data) return false;
    char *text = Con_SelectionText();
    if (!text) return false;
    if (*text) vid->set_clipboard_data(text);
    Z_Free(text);
    return true;
}

#define CON_SUGGEST_MAX 12
typedef struct {
    char name[MAX_QPATH];
    int rank;
    bool command;
    int has_menu;
} con_match_t;

static struct {
    char query[MAX_FIELD_TEXT * 3];
    con_match_t list[CON_SUGGEST_MAX];
    int count, selected, limit;
    bool descriptions, dismissed;
    con_tab_rect_t box;
} suggest;

static void Con_ResetInteraction(void)
{
    memset(&con_sel, 0, sizeof(con_sel));
    con_view.count = 0;
    memset(&suggest, 0, sizeof(suggest));
    suggest.selected = -1;
}

static bool Con_PublicVar(const cvar_t *cv)
{
    return cv && !(cv->flags & (CVAR_PRIVATE | CVAR_CUSTOM)) &&
        !Q_stristr(cv->name, "password") && !Q_stristr(cv->name, "token") &&
        !Q_stristr(cv->name, "secret") && !Q_stristr(cv->name, "apikey");
}

static void Con_AddMatch(const char *name, bool command, int rank)
{
    if (strlen(name) >= sizeof(suggest.list[0].name) || strpbrk(name, " ;\"\r\n")) return;
    int i;
    for (i = 0; i < suggest.count; i++) {
        con_match_t *m = &suggest.list[i];
        int cmp = Q_stricmp(name, m->name);
        if (!cmp) return;
        if (rank < m->rank || (rank == m->rank && cmp < 0)) break;
    }
    if (i >= suggest.limit) return;
    suggest.count = min(suggest.count + 1, suggest.limit);
    memmove(suggest.list + i + 1, suggest.list + i, (suggest.count - i - 1) * sizeof(con_match_t));
    con_match_t *m = &suggest.list[i];
    Q_strlcpy(m->name, name, sizeof(m->name));
    m->command = command;
    m->has_menu = -1;
    m->rank = rank;
}

static bool Con_SearchHelp(void)
{
    return suggest.descriptions && (suggest.count < suggest.limit ||
           suggest.list[suggest.count - 1].rank == 3);
}

static void Con_MatchName(const char *name, bool command)
{
    if (!Q_stricmp(name, suggest.query)) Con_AddMatch(name, command, 0);
    else if (Q_stristr(name, suggest.query) == name) Con_AddMatch(name, command, 1);
    else if (CBQ_ContainsCI(name, suggest.query)) Con_AddMatch(name, command, 2);
}

static void Con_MatchCommand(const char *name, void *unused)
{
    Con_MatchName(name, true);
    if (!Con_SearchHelp()) return;
    for (int lang = 0; lang < 2; lang++) {
        const char *desc = NULL, *usage = NULL;
        if (Q2PX_CmdCatalog_Describe(name, lang, &desc, &usage) &&
            desc && CBQ_ContainsCI(desc, suggest.query)) {
            Con_AddMatch(name, true, 3);
            return;
        }
    }
}

static void Con_MatchDescriptions(const q2prox_cvar_info_t *table, int count)
{
    for (int i = 0; i < count; i++) {
        const q2prox_cvar_info_t *info = &table[i];
        if (((info->desc && CBQ_ContainsCI(info->desc, suggest.query)) ||
             (info->desc_ru && CBQ_ContainsCI(info->desc_ru, suggest.query))) &&
            Con_PublicVar(Cvar_FindVar(info->name)))
            Con_AddMatch(info->name, false, 3);
    }
}

static bool Con_UpdateSuggestions(void)
{
    const char *s = con.prompt.inputLine.text;
    bool prefix = *s == '/' || *s == '\\';
    if (prefix) s++;
    int fit = (con_view.bottom - max(con_text_top, 2 * Con_FontH())) / Con_FontH() - 1;
    int limit = min(fit, Q_clip(con_suggestions_rows->integer, 2, CON_SUGGEST_MAX));
    if (!(cls.key_dest & KEY_CONSOLE) || !con_suggestions->integer ||
        con.mode == CON_REMOTE || CTO_IsActive() || Key_ConsoleCovered() || limit < 1 ||
        (!prefix && cls.state == ca_active && (con_auto_chat->integer == CHAT_DEFAULT ||
                                                con_auto_chat->integer == CHAT_TEAM)) ||
        (int)strlen(s) < Q_clip(con_suggestions_min->integer, 1, 5) || strpbrk(s," \t;\"/\\\r\n")) {
        suggest.query[0] = 0;
        suggest.selected = -1;
        suggest.count = 0;
        return false;
    }
    char query[MAX_FIELD_TEXT * 3];
    Q2PROX_Cp1251ToUtf8(s, query, sizeof(query));
    bool desc = con_suggestions_text->integer != 0;
    if (suggest.limit != limit || suggest.descriptions != desc || strcmp(query, suggest.query)) {
        Q_strlcpy(suggest.query, query, sizeof(suggest.query));
        suggest.count = 0;
        suggest.limit = limit;
        suggest.selected = -1;
        suggest.descriptions = desc;
        suggest.dismissed = false;
        for (cvar_t *v = cvar_vars; v; v = v->next)
            if (Con_PublicVar(v)) Con_MatchName(v->name, false);
        Cmd_ForEach(Con_MatchCommand, NULL);
        if (Con_SearchHelp()) {
            Con_MatchDescriptions(q2prox_cvar_info_q2prox, q2prox_cvar_info_q2prox_count);
            Con_MatchDescriptions(q2prox_cvar_info_q2pro, q2prox_cvar_info_q2pro_count);
        }
    }
    return suggest.count && !suggest.dismissed;
}

static bool Con_InsertMatch(int index)
{
    if (index < 0 || index >= suggest.count) return false;
    const con_match_t *m = &suggest.list[index];
    char line[MAX_FIELD_TEXT];
    Q_snprintf(line, sizeof(line), "/%s ", m->name);
    IF_Replace(&con.prompt.inputLine, line);
    Prompt_ClearState(&con.prompt);
    suggest.dismissed = true;
    suggest.box.w = 0;
    return true;
}

static bool Con_SuggestionKey(int key)
{
    if (key != K_TAB && key != K_ENTER && key != K_KP_ENTER &&
        key != K_UPARROW && key != K_DOWNARROW && key != K_ESCAPE && key != K_F1)
        return false;
    if (!Con_UpdateSuggestions()) return false;
    if (key == K_ESCAPE) {
        suggest.dismissed = true;
        suggest.box.w = 0;
        return true;
    }
    if (key == K_F1) {
#if USE_UI
        const con_match_t *m = &suggest.list[max(0, suggest.selected)];
        if (!m->command && UI_ConsoleSetting(m->name, true)) return true;
#endif
        return false;
    }
    if (key == K_ENTER || key == K_KP_ENTER) return Con_InsertMatch(suggest.selected);
    if (key != K_TAB && suggest.selected < 0) return false;
    bool back = key == K_UPARROW || (key == K_TAB && Key_IsDown(K_SHIFT));
    if (suggest.selected < 0) suggest.selected = back ? suggest.count - 1 : 0;
    else suggest.selected = (suggest.selected + (back ? -1 : 1) + suggest.count) % suggest.count;
    return true;
}

static void Con_SuggestionLine(int x, int y, const char *s, int columns)
{
    if (columns < 1) return;
    int len = 0;
    while (s[len] && columns-- > 0) {
        len++;
        while (((byte)s[len] & 0xC0) == 0x80) len++;
    }
    char temp[1024];
    if (len >= sizeof(temp)) len = sizeof(temp) - 1;
    memcpy(temp, s, len);
    temp[len] = 0;
    Con_DrawText(x, y, 0, temp);
}

static void Con_DrawSuggestions(int bottom)
{
    suggest.box.w = 0;
    if (!Con_UpdateSuggestions()) return;
    int fw = Con_FontW(), fh = Con_FontH(), x = con_text_left + fw;
    int cols = min(120, (con.vidWidth - x) / fw - 1);
    if (cols <= 0) return;
    int h = fh * (suggest.count + 1), y = bottom - h;
    suggest.box = (con_tab_rect_t){x, y, cols * fw, h};
    bool ru = CL_RussianDisplayEnabled();
    R_ClearColor();
    R_DrawFill32(x, y, cols * fw, h, MakeColor(12, 17, 24, 246));
    for (int i = 0; i < suggest.count; i++, y += fh) {
        const con_match_t *m = &suggest.list[i];
        const char *desc = NULL, *value = NULL, *usage = NULL;
        if (m->command) {
            Q2PX_CmdCatalog_Describe(m->name, ru, &desc, &usage);
        } else {
            const cvar_t *cv = Cvar_FindVar(m->name);
            const q2prox_cvar_info_t *info = Q2PROX_CvarInfo_Find(m->name);
            if (info) desc = ru && info->desc_ru ? info->desc_ru : info->desc;
            if (con_suggestions_values->integer && Con_PublicVar(cv)) value = cv->string;
        }
        if (i == suggest.selected)
            R_DrawFill32(x, y, cols * fw, fh, MenuColors_Get(MENU_COLOR_CON_SELECTED, MakeColor(45,76,108,255)));
        char row[1024];
        Q_snprintf(row, sizeof(row), " %s%s%.48s  %s", m->name, value ? " = " : "",
                   value ? value : "", desc ? desc : "");
        R_SetColor(MenuColors_Get(MENU_COLOR_CON_TEXT, U32_WHITE));
        Con_SuggestionLine(x, y, row, cols);
    }
    bool menu = false;
#if USE_UI
    con_match_t *active = &suggest.list[max(0, suggest.selected)];
    if (active->has_menu < 0)
        active->has_menu = !active->command && UI_ConsoleSetting(active->name, false);
    menu = active->has_menu;
#endif
    R_SetColor(MenuColors_Get(MENU_COLOR_CON_ACCENT, MakeColor(250,211,124,255)));
    Con_SuggestionLine(x, y, ru ?
        (menu ? " Tab  выбор   Enter  подставить   Esc  скрыть   F1  настройки" : " Tab  выбор   Enter  подставить   Esc  скрыть") :
        (menu ? " Tab  select   Enter  insert   Esc  dismiss   F1  settings" : " Tab  select   Enter  insert   Esc  dismiss"), cols);
    R_ClearColor();
}

bool Con_InteractionKey(int key, bool down)
{
    if (key == K_ESCAPE || key == K_F1) return down && Con_SuggestionKey(key);
    if (key != K_MOUSE1) return false;
    if (!down && con_sel.dragging) {
        Con_SelectionMove();
        con_sel.dragging = false;
        return true;
    }
    if (Con_CategoriesKeyEvent(key, down) || CTO_KeyEvent(key, down)) return true;
    if (!down || !con_mouse_inside) return false;
    memset(&con_sel, 0, sizeof(con_sel));
    if (Con_InRect(suggest.box) && Con_UpdateSuggestions()) {
        Con_InsertMatch((con_mouse_y - suggest.box.y) / Con_FontH());
        return true;
    }
    suggest.dismissed = true;
    suggest.box.w = 0;
    if (con_view.count && con_mouse_x >= con_text_left && con_mouse_y < con_view.bottom &&
        con_mouse_y >= con_view.bottom - con_view.count * Con_FontH()) {
        con_sel.dragging = true;
        Con_SelectionMove();
        con_sel.anchor = con_sel.focus;
    }
    return true;
}

// Used only inside the disconnected categories fixture. Exercise the exact
// UTF-8 bytes handed to the driver without touching the system clipboard.
static bool Con_SelectionFixture(void)
{
    static const char message[] = "Rail / Рейл, Ёж! abc 12345";
    con.linewidth = 13;
    Con_Print(message);
    Con_Print("\nQ2 \xC1\xC2");
    con_sel.focus = (con_point_t){0,0};
    con_sel.anchor = (con_point_t){con.current,5};
    char *result = Con_SelectionText();
    bool ok = result && !strcmp(result,"Rail / Рейл, Ёж! abc 12345\r\nQ2 AB");
    if (result) Z_Free(result);
    // Drag backward with the pointer over the oldest displayed row.
    int old_x = con_mouse_x, old_y = con_mouse_y;
    bool old_inside = con_mouse_inside;
    con_view.count = Con_BuildVisibleRows(con_view.rows, CON_TOTALLINES);
    con_view.bottom = con.vidHeight - con_prestep() + Con_FontH();
    con_mouse_inside = true;
    con_mouse_x = con_text_left + 5 * Con_FontW();
    con_mouse_y = con_view.bottom - con_view.count * Con_FontH() + 1;
    ok = ok && Con_InteractionKey(K_MOUSE1, true) && con_sel.dragging;
    con_mouse_x -= 3 * Con_FontW();
    ok = ok && Con_InteractionKey(K_MOUSE1, false) && !con_sel.dragging;
    con_mouse_inside = old_inside;
    con_mouse_x = old_x;
    con_mouse_y = old_y;
    result = Con_SelectionText();
    ok = ok && result && !strcmp(result,"ail");
    if (result) Z_Free(result);
    Con_Clear_f();
    con.linewidth = 40;
    return ok;
}
