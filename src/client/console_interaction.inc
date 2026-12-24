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

typedef struct {
    char name[MAX_QPATH];
    int rank;
    bool command;
    int has_menu;
} con_match_t;

static struct {
    char query[MAX_FIELD_TEXT * 3];
    con_match_t *list;
    int count, capacity, selected, first, limit;
    bool descriptions, dismissed, explicit_avfx, rail_query, rai_prefix;
    con_tab_rect_t box;
} suggest;

static void Con_ResetInteraction(void)
{
    memset(&con_sel, 0, sizeof(con_sel));
    con_view.count = 0;
    Z_Free(suggest.list);
    memset(&suggest, 0, sizeof(suggest));
    suggest.selected = -1;
}

static bool Con_PublicVar(const cvar_t *cv)
{
    return cv && !(cv->flags & (CVAR_PRIVATE | CVAR_CUSTOM)) &&
        !Q_stristr(cv->name, "password") && !Q_stristr(cv->name, "token") &&
        !Q_stristr(cv->name, "secret") && !Q_stristr(cv->name, "apikey");
}

// Rows limit the viewport only. Keep owned names because registered commands
// and variables may disappear between a search and the next console draw.
enum {
    CON_MATCH_EXACT, CON_MATCH_PREFIX, CON_MATCH_COMPONENT,
    CON_MATCH_SUBSTRING = CON_MATCH_COMPONENT + MAX_QPATH,
    CON_MATCH_HELP
};

static int Con_MatchRank(const char *name)
{
    if (!Q_stricmp(name, suggest.query)) return CON_MATCH_EXACT;
    const char *term = suggest.rail_query ? "rail" : suggest.query;
    const char *hit = Q_stristr(name, term);
    if (!hit) return -1;
    if (hit == name) return CON_MATCH_PREFIX;
    // Prefer cl_rail... to cl_item_jelly_railgun... and incidental "trail".
    for (const char *p = hit; p; p = Q_stristr(p + 1, term)) {
        if (p[-1] == '_') return CON_MATCH_COMPONENT + (int)(p - name);
        if ((suggest.rail_query || suggest.rai_prefix) && p - name >= 2 && !Q_strncasecmp(p - 2, "fx", 2))
            return CON_MATCH_COMPONENT + (int)(p - name);
    }
    return (suggest.rail_query || suggest.rai_prefix) ? -1 : CON_MATCH_SUBSTRING;
}

static void Con_AddMatch(const char *name, bool command, bool help)
{
    if (strlen(name) >= sizeof(suggest.list[0].name) || strpbrk(name, " ;\"\r\n")) return;
    int rank = Con_MatchRank(name);
    if (rank < 0 && !help) return;
    if (rank < 0) rank = CON_MATCH_HELP;
    if (suggest.count == suggest.capacity) {
        suggest.capacity = suggest.capacity ? suggest.capacity * 2 : 64;
        suggest.list = Z_ReallocArray(suggest.list, suggest.capacity, sizeof(*suggest.list), TAG_GENERAL);
    }
    con_match_t *m = &suggest.list[suggest.count++];
    Q_strlcpy(m->name, name, sizeof(m->name));
    m->command = command;
    m->has_menu = -1;
    m->rank = rank;
    if (rank != CON_MATCH_EXACT && !suggest.explicit_avfx && Q_stristr(name, "avfx"))
        m->rank += CON_MATCH_HELP + 1;
}

static int Con_CompareMatches(const void *a, const void *b)
{
    const con_match_t *x = a, *y = b;
    if (x->rank != y->rank) return x->rank - y->rank;
    return Q_stricmp(x->name, y->name);
}

static void Con_MatchCommand(const char *name, void *unused)
{
    Con_AddMatch(name, true, false);
}

static bool Con_HelpMatch(const char *en, const char *ru)
{
    // Match rail, railgun and the two Russian stems, but not trail / трейл.
    if (suggest.rail_query || suggest.rai_prefix) {
        const char *term = suggest.rai_prefix ? "rai" : "rail";
        return CBQ_ContainsWordStartCI(en, term) || CBQ_ContainsWordStartCI(ru, term) ||
               CBQ_ContainsWordStartCI(ru, "рейл") || CBQ_ContainsWordStartCI(ru, "рельс");
    }
    return (en && CBQ_ContainsCI(en, suggest.query)) ||
           (ru && CBQ_ContainsCI(ru, suggest.query));
}

static void Con_MatchDescriptions(const q2prox_cvar_info_t *table, int count)
{
    for (int i = 0; i < count; i++) {
        const q2prox_cvar_info_t *info = &table[i];
        if (Con_HelpMatch(info->desc, info->desc_ru) && Con_PublicVar(Cvar_FindVar(info->name)))
            Con_AddMatch(info->name, false, true);
    }
}

static bool Con_RailAlias(const char *query)
{
    static const char *const names[] = {
        "рел", "рель", "рельс", "рельса", "рельсы", "рельсу", "рельсой",
        "рей", "рейл", "рейлг", "рейлга", "рейлган"
    };
    for (size_t i = 0; i < q_countof(names); i++)
        if (strlen(query) == strlen(names[i]) && CBQ_ContainsCI(query, names[i])) return true;
    return false;
}

static void Con_BuildMatches(void)
{
    const char *q = suggest.query;
    suggest.explicit_avfx = Q_stristr(q, "avfx") || Q_stristr("cl_avfx", q);
    // Russian help uses all three spellings (рельса, рейл, railgun).
    suggest.rail_query = !Q_stricmp(q, "rail") || (suggest.descriptions && Con_RailAlias(q));
    suggest.rai_prefix = !Q_stricmp(q, "rai");
    for (cvar_t *v = cvar_vars; v; v = v->next)
        if (Con_PublicVar(v)) Con_AddMatch(v->name, false, false);
    Cmd_ForEach(Con_MatchCommand, NULL);
    if (suggest.descriptions) {
        Con_MatchDescriptions(q2prox_cvar_info_q2prox, q2prox_cvar_info_q2prox_count);
        Con_MatchDescriptions(q2prox_cvar_info_q2pro, q2prox_cvar_info_q2pro_count);
        for (int i = 0; i < Q2PX_CmdCatalog_Count(); i++) {
            const q2px_cmdcat_entry_t *e = Q2PX_CmdCatalog_Get(i);
            if (Con_HelpMatch(e->en_desc, e->ru_desc) && Cmd_Exists(e->name))
                Con_AddMatch(e->name, true, true);
        }
    }
    // A name can also match its description. Both get the same name rank.
    if (suggest.count < 2) return;
    qsort(suggest.list, suggest.count, sizeof(*suggest.list), Con_CompareMatches);
    int n = 1;
    for (int i = 1; i < suggest.count; i++) {
        if (!Q_stricmp(suggest.list[n - 1].name, suggest.list[i].name)) continue;
        if (n != i) suggest.list[n] = suggest.list[i];
        n++;
    }
    suggest.count = n;
}

static void Con_RevealSelection(void)
{
    suggest.first = Q_clip(suggest.first, 0, max(0, suggest.count - suggest.limit));
    if (suggest.selected < 0) return;
    if (suggest.selected < suggest.first) suggest.first = suggest.selected;
    if (suggest.selected >= suggest.first + suggest.limit)
        suggest.first = suggest.selected - suggest.limit + 1;
}

// The popup uses its own font and palette, independent of scrollback and tabs.
enum { HINT_NAME, HINT_VALUE, HINT_TEXT, HINT_ACCENT, HINT_PANEL, HINT_SELECTION, HINT_COLORS };
static cvar_t *hint_size, *hint_colors[HINT_COLORS];
static uint32_t hint_rgb[HINT_COLORS];

static void Con_HintColorChanged(cvar_t *var)
{
    for (int i = 0; i < HINT_COLORS; i++) {
        if (hint_colors[i] != var) continue;
        color_t c = {.u32 = U32_WHITE};
        if (!SCR_ParseColor(var->string, &c))
            SCR_ParseColor(var->default_string, &c);
        c.u8[3] = 255;
        hint_rgb[i] = c.u32;
        return;
    }
}

static void Con_InitHintStyle(void)
{
    const int flags = CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL;
    hint_size = Cvar_Get("cl_suggestions_font_size", "100", flags);
    hint_colors[HINT_NAME] = Cvar_Get("con_suggestions_color_name", "#7CDEFF", flags);
    hint_colors[HINT_VALUE] = Cvar_Get("con_suggestions_color_value", "#FFD28A", flags);
    hint_colors[HINT_TEXT] = Cvar_Get("con_suggestions_color_text", "#D6E4F2", flags);
    hint_colors[HINT_ACCENT] = Cvar_Get("con_suggestions_color_accent", "#64DCCF", flags);
    hint_colors[HINT_PANEL] = Cvar_Get("con_suggestions_color_panel", "#101C2C", flags);
    hint_colors[HINT_SELECTION] = Cvar_Get("con_suggestions_color_selection", "#244C70", flags);
    for (int i = 0; i < HINT_COLORS; i++) {
        hint_colors[i]->changed = Con_HintColorChanged;
        Con_HintColorChanged(hint_colors[i]);
    }
}

enum { HINT_PAD = 2, HINT_SHADOW = 3 };
static int Con_HintCell(int base)
{
    return (base * Q_clip(hint_size->integer, 75, 150) + 50) / 100;
}

static int Con_HintHeader(int fh)
{
    return fh + 2 * HINT_PAD + 1;
}

static bool Con_UpdateSuggestions(void)
{
    const char *s = con.prompt.inputLine.text;
    bool prefix = *s == '/' || *s == '\\';
    if (prefix) s++;
    int fh = Con_HintCell(12);
    int available = con_view.bottom - max(con_text_top, 2 * Con_FontH());
    int limit = (available - Con_HintHeader(fh) - HINT_PAD - HINT_SHADOW) / fh;
    if (!(cls.key_dest & KEY_CONSOLE) || !con_suggestions->integer ||
        con.mode == CON_REMOTE || CTO_IsActive() || Key_ConsoleCovered() || limit < 1 ||
        (!prefix && cls.state == ca_active && (con_auto_chat->integer == CHAT_DEFAULT ||
                                                con_auto_chat->integer == CHAT_TEAM)) ||
        (int)strlen(s) < Q_clip(con_suggestions_min->integer, 3, 5) || strpbrk(s," \t;\"/\\\r\n")) {
        suggest.box.w = 0;
        suggest.query[0] = 0;
        suggest.selected = -1;
        suggest.count = 0;
        return false;
    }
    char query[MAX_FIELD_TEXT * 3];
    Q2PROX_Cp1251ToUtf8(s, query, sizeof(query));
    bool desc = con_suggestions_text->integer != 0;
    if (suggest.limit != limit) {
        suggest.limit = limit;
        Con_RevealSelection();
    }
    if (suggest.descriptions != desc || strcmp(query, suggest.query)) {
        Q_strlcpy(suggest.query, query, sizeof(suggest.query));
        suggest.count = 0;
        suggest.first = 0;
        suggest.selected = -1;
        suggest.descriptions = desc;
        suggest.dismissed = false;
        Con_BuildMatches();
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
    bool wheel = key == K_MWHEELUP || key == K_MWHEELDOWN;
    bool page = key == K_PGUP || key == K_PGDN;
    if (!wheel && !page && key != K_TAB && key != K_ENTER && key != K_KP_ENTER &&
        key != K_UPARROW && key != K_DOWNARROW && key != K_ESCAPE && key != K_F1)
        return false;
    if (!Con_UpdateSuggestions()) return false;
    if (wheel || page) {
        // Ctrl keeps the original console scrollback available while searching.
        if (Key_IsDown(K_CTRL) || suggest.count <= suggest.limit) return false;
        int step = page ? suggest.limit : 1;
        if (key == K_PGUP || key == K_MWHEELUP) step = -step;
        suggest.selected = Q_clip(max(0, suggest.selected) + step, 0, suggest.count - 1);
        suggest.first += step;
        Con_RevealSelection();
        return true;
    }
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
    Con_RevealSelection();
    return true;
}

static int Con_HintText(int x, int y, const char *s, int columns, uint32_t color, bool bold)
{
    if (!s || columns <= 0) return 0;
    int fw = Con_HintCell(8), fh = Con_HintCell(12);
    q2px_text_cursor_t cursor = {0};
    R_SetColor(color);
    int n = 0;
    while (*s && n < columns) {
        int b = Con_ConsumeDisplayByte(&s, true, NULL, &cursor);
        if (b == '\r' || b == '\n') break;
        Con_DrawHintGlyph(x, y, b, fw, fh);
        if (bold) Con_DrawHintGlyph(x + .5f, y, b, fw, fh);
        x += fw;
        n++;
    }
    return n;
}

static void Con_DrawSuggestions(int bottom)
{
    suggest.box.w = 0;
    if (!Con_UpdateSuggestions()) return;
    int fw = Con_HintCell(8), fh = Con_HintCell(12);
    int x = con_text_left + fw, w = con.vidWidth - x - fw;
    int cols = w / fw - 2;
    if (cols <= 0) return;
    int rows = min(suggest.count, suggest.limit);
    int header = Con_HintHeader(fh);
    int h = header + rows * fh + HINT_PAD;
    int y = bottom - HINT_SHADOW - h;
    suggest.box = (con_tab_rect_t){x, y, w, h};
    bool ru = CL_RussianDisplayEnabled(), more = suggest.count > rows;
    bool menu = false;
#if USE_UI
    con_match_t *active = &suggest.list[max(0, suggest.selected)];
    if (active->has_menu < 0)
        active->has_menu = !active->command && UI_ConsoleSetting(active->name, false);
    menu = active->has_menu;
#endif
    // Opaque face, offset shadow and a narrow highlight along the raised edge.
    R_ClearColor();
    for (int d = HINT_SHADOW; d > 0; d--)
        R_DrawFill32(x + d, y + d, w, h, MakeColor(0, 0, 0, 116 - d * 25));
    R_DrawFill32(x, y, w, h, hint_rgb[HINT_PANEL]);
    R_DrawFill32(x, y, w, header, MakeColor(255, 255, 255, 19));
    R_DrawFill32(x, y, w, 1, hint_rgb[HINT_ACCENT]);
    R_DrawFill32(x, y + 1, 1, h - 1, MakeColor(255, 255, 255, 60));
    R_DrawFill32(x, y + header - 1, w, 1, MakeColor(255, 255, 255, 36));
    R_DrawFill32(x, y + h - 1, w, 1, MakeColor(0, 0, 0, 160));
    R_DrawFill32(x + w - 1, y + 1, 1, h - 1, MakeColor(0, 0, 0, 116));

    char title[96], keys[256];
    Q_snprintf(title, sizeof(title), ru ? "ПОДСКАЗКИ   %d-%d из %d" : "SUGGESTIONS   %d-%d of %d",
               suggest.first + 1, suggest.first + rows, suggest.count);
    int left = x + fw;
    int used = Con_HintText(left, y + HINT_PAD, title, cols, hint_rgb[HINT_ACCENT], true);
    int space = cols - used - 2;
    Q_snprintf(keys, sizeof(keys), "%s%s%s",
               more && space >= 80 ? (ru ? "Колесо / PgUp PgDn   " : "Wheel / PgUp PgDn   ") : "",
               space >= 48 ? (ru ? "Tab выбор   Enter подставить   Esc скрыть" : "Tab select   Enter insert   Esc hide") :
               "Tab   Enter   Esc",
               menu ? (space >= 60 ? (ru ? "   F1 настройки" : "   F1 settings") : "   F1") : "");
    int key_cols = 0;
    for (const byte *p = (const byte *)keys; *p; p++)
        if ((*p & 0xC0) != 0x80) key_cols++;
    if (key_cols <= space)
        Con_HintText(left + (cols - key_cols) * fw, y + HINT_PAD, keys, key_cols, hint_rgb[HINT_TEXT], false);

    // Keep the columns aligned. Long identifiers take priority over their help.
    int names = 0;
    for (int i = suggest.first; i < suggest.first + rows; i++) {
        int len = (int)strlen(suggest.list[i].name);
        names = max(names, len);
    }
    names = min(names, cols / 2);
    int value_cells = con_suggestions_values->integer ? Q_clip(cols / 10, 6, 14) : 0;
    y += header;
    for (int i = suggest.first; i < suggest.first + rows; i++, y += fh) {
        const con_match_t *m = &suggest.list[i];
        const char *desc = NULL, *value = NULL, *usage = NULL;
        if (m->command) {
            Q2PX_CmdCatalog_Describe(m->name, ru, &desc, &usage);
        } else {
            const cvar_t *cv = Cvar_FindVar(m->name);
            const q2prox_cvar_info_t *info = Q2PROX_CvarInfo_Find(m->name);
            if (info) desc = ru && info->desc_ru ? info->desc_ru : info->desc;
            if (value_cells && Con_PublicVar(cv)) value = cv->string;
        }
        bool selected = i == suggest.selected;
        if (selected) {
            R_DrawFill32(x + 1, y, w - 2, fh, hint_rgb[HINT_SELECTION]);
            R_DrawFill32(x + 1, y, 2, fh, hint_rgb[HINT_ACCENT]);
        } else if (i & 1) {
            R_DrawFill32(x + 1, y, w - 2, fh, MakeColor(255, 255, 255, 8));
        }
        int n = Con_HintText(left, y, m->name, cols, hint_rgb[HINT_NAME], selected);
        int start = max(n, names) + 2;
        if (value_cells) {
            int value_len = Con_HintText(left + start * fw, y, value, min(cols - start, 48),
                                         hint_rgb[HINT_VALUE], false);
            start += max(value_cells, value_len) + 1;
        }
        Con_HintText(left + start * fw, y, desc, cols - start, hint_rgb[HINT_TEXT], false);
    }
    if (more) {
        int track = rows * fh, thumb = max(3, track * rows / suggest.count);
        int offset = (track - thumb) * suggest.first / (suggest.count - rows);
        R_DrawFill32(x + w - 3, y - track, 2, track, MakeColor(0, 0, 0, 90));
        R_DrawFill32(x + w - 3, y - track + offset, 2, thumb, hint_rgb[HINT_ACCENT]);
    }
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
        int fh = Con_HintCell(12);
        int dy = con_mouse_y - suggest.box.y - Con_HintHeader(fh);
        if (dy >= 0 && dy / fh < min(suggest.count, suggest.limit))
            Con_InsertMatch(suggest.first + dy / fh);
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
