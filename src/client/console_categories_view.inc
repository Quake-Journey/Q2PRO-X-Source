/* Private console implementation: one provenance/filter/layout path, no copy of
 * the scrollback. Included after the console font and drawing helpers. */
static int Con_CategoryMode(void)
{
    return con_categories ? Q_clip(con_categories->integer, 0, 2) : 0;
}

bool Con_TranslatorAllowed(void)
{
    return ConTabs_TranslatorAllowed(Con_CategoryMode(), con_tab);
}

static void Con_CategoriesChanged(cvar_t *self)
{
    Con_ResetInteraction();
    Cvar_ClampInteger(self, 0, 2);
    memset(con_tab_rects, 0, sizeof(con_tab_rects));
    memset(&con_categories_button, 0, sizeof(con_categories_button));
    memset(&con_suggestions_button, 0, sizeof(con_suggestions_button));
    con_text_left = con_text_top = 0;
    if (!Con_TranslatorAllowed()) CTO_OnConsoleClosed();
}

static const char *const con_tab_en[CON_TAB_COUNT] = {
    "All", "Player chat", "Player events", "Server messages", "System events",
    "Entered commands", "Warnings / errors", "Debug"
};
static const char *const con_tab_ru[CON_TAB_COUNT] = {
    "Всё", "Сообщения чата", "События игроков", "Сообщения сервера",
    "Системные события", "Введённые команды", "Ошибки и предупреждения", "Отладка"
};

/* Trusted UI labels only, not nicknames or untrusted server bytes. */
static void Con_LabelText(const char *s, char *out, size_t size)
{
    q2px_text_cursor_t cursor = {0};
    size_t n = 0;
    while (*s && n + 1 < size) {
        bool ru;
        out[n++] = Con_ConsumeDisplayByte(&s, true, &ru, &cursor);
    }
    out[n] = 0;
}

// Anchor to the Categories button. Keep the hit area stable when toggled.
static con_tab_rect_t Con_SuggestionsButtonRect(con_tab_rect_t categories, char *out, size_t size)
{
    bool ru = CL_RussianDisplayEnabled();
    bool enabled = con_suggestions->integer != 0;
    int right = categories.x - CON_BUTTON_GAP;
    const char *on = ru ? "Подсказки: вкл." : "Suggestions: on";
    const char *off = ru ? "Подсказки: выкл." : "Suggestions: off";
    Con_LabelText(off, out, size);
    int w = ConButtons_Width(strlen(out), Con_FontW(), CON_TOOLBAR_TEXT_ZOOM);
    if (w > right) {
        on = ru ? "Подск. +" : "Hints +";
        off = ru ? "Подск. -" : "Hints -";
        Con_LabelText(off, out, size);
        w = ConButtons_Width(strlen(out), Con_FontW(), CON_TOOLBAR_TEXT_ZOOM);
        if (w > right) return (con_tab_rect_t){0};
    }
    if (enabled) Con_LabelText(on, out, size);
    return (con_tab_rect_t){right - w, categories.y, w, categories.h};
}

static void Con_TabLabel(int tab, char *out, size_t size)
{
    Con_LabelText(CL_RussianDisplayEnabled() ? con_tab_ru[tab] : con_tab_en[tab], out, size);
}

/* Natural sidebar geometry is shared by the height limit and the renderer;
 * changing fonts, language or con_scale cannot desynchronize the two. */
static int Con_LayoutSidebar(int width, con_tab_rect_t *rects, int *strip_width)
{
    int fw = Con_FontW(), fh = Con_FontH(), gap = CON_BUTTON_GAP;
    int toolbar = ConButtons_Height(fh,CON_TOOLBAR_TEXT_ZOOM,1)+4;
    int widest = 0;
    for (int t = 0; t < CON_TAB_COUNT; t++) {
        char label[64]; Con_TabLabel(t,label,sizeof(label));
        widest = max(widest,ConButtons_Width(strlen(label),fw,CON_TAB_TEXT_ZOOM));
    }
    int strip = max(1,min(widest+gap,width*2/5));
    int y = toolbar;
    for (int t = 0; t < CON_TAB_COUNT; t++) {
        char label[64]; Con_TabLabel(t,label,sizeof(label));
        int lines = ConButtons_Lines(strlen(label),strip-gap,fw,CON_TAB_TEXT_ZOOM);
        int h = ConButtons_Height(fh, CON_TAB_TEXT_ZOOM, lines);
        if (rects) rects[t]=(con_tab_rect_t){gap,y,max(0,strip-gap),h};
        y += h+gap;
    }
    if (strip_width) *strip_width=strip;
    return y+con_prestep();
}

static float Con_CategoryMinHeight(void)
{
    if (Con_CategoryMode()!=2 || con.vidHeight<=0) return 0;
    int needed=Con_LayoutSidebar(max(1,con.vidWidth),NULL,NULL);
    /* One pixel guards the float -> integer viewport rounding. Fullscreen is
     * the physical upper limit; the saved con_height itself is never raised. */
    return min(1.0f,(needed+1.0f)/con.vidHeight);
}

static float Con_FadeAlpha(void)
{
    float full=max(0.1f,max(con_height->value,Con_CategoryMinHeight()));
    return 0.5f+0.5f*(con.currentHeight/full);
}

/* Shared by drawing and picking. Top tabs wrap; the sidebar leaves a distinct
 * log viewport. The toolbar is always above the tabs, so its buttons never
 * obscure a label or a log row in either categorization mode. */
static void Con_LayoutCategories(int vislines)
{
    int fw = Con_FontW(), fh = Con_FontH();
    int mode = Con_CategoryMode();
    memset(con_tab_rects, 0, sizeof(con_tab_rects));
    con_text_left = con_text_top = 0;
    if (!mode) return;
    int width = max(1, con.vidWidth);
    int bottom = max(0, vislines - con_prestep());
    int toolbar = ConButtons_Height(fh, CON_TOOLBAR_TEXT_ZOOM, 1) + 4;
    int gap = CON_BUTTON_GAP;
    if (mode == 2) {
        int strip;
        Con_LayoutSidebar(width,con_tab_rects,&strip);
        for (int t=0;t<CON_TAB_COUNT;t++)
            con_tab_rects[t].h=max(0,min(con_tab_rects[t].h,bottom-con_tab_rects[t].y));
        con_text_left = strip + gap;
        con_text_top = min(bottom, toolbar);
    } else {
        int x = gap, y = toolbar;
        int h = ConButtons_Height(fh, CON_TAB_TEXT_ZOOM, 1);
        for (int t = 0; t < CON_TAB_COUNT; t++) {
            char label[64]; Con_TabLabel(t, label, sizeof(label));
            int w = max(1, min(width - gap * 2,
                ConButtons_Width(strlen(label), fw, CON_TAB_TEXT_ZOOM)));
            if (x + w > width - gap && x > gap) { x = gap; y += h + gap; }
            con_tab_rects[t] = (con_tab_rect_t){x, y, w, max(0, min(h, bottom - y))};
            x += w + gap;
        }
        con_text_top = min(bottom, y + h + gap);
    }
}

/* One compact beveled button renderer for tabs AND the console toolbar.
 * Heights come from text metrics, never from the free console area. */
static void Con_DrawButton(con_tab_rect_t r, const char *label, float zoom,
                           const byte *color, bool selected, float alpha)
{
    int glyph_h = ConButtons_Cell(Con_FontH(), zoom);
    if (r.w < 2 * CON_BUTTON_PAD_X + 1 || r.h < glyph_h + 2 * CON_BUTTON_PAD_Y)
        return;
    color_t tint={.u32=(selected ? MenuColors_Get(MENU_COLOR_CON_SELECTED,
        MakeColor(color[0],color[1],color[2],255)) : MakeColor(color[0],color[1],color[2],255))};
    color=tint.u8;
    alpha = ConButtons_Alpha(alpha);
    int a = (int)(255 * alpha);
    int light = selected ? -25 : 38, dark = selected ? 38 : -35;
    uint32_t top = MakeColor(Q_clip(color[0]+light,0,255), Q_clip(color[1]+light,0,255),
                             Q_clip(color[2]+light,0,255), a);
    uint32_t edge = MakeColor(Q_clip(color[0]+dark,0,255), Q_clip(color[1]+dark,0,255),
                              Q_clip(color[2]+dark,0,255), a);
    R_DrawFill32(r.x+1, r.y+1, r.w, r.h, MakeColor(0,0,0,a/3));
    R_DrawFill32(r.x, r.y, r.w, r.h,
        MakeColor(color[0],color[1],color[2],a));
    R_DrawFill32(r.x+1, r.y+1, r.w-2, max(1,r.h/2-1),
        MakeColor(min(255,color[0]+12),min(255,color[1]+12),min(255,color[2]+12),a));
    R_DrawFill32(r.x, r.y, r.w, 1, top);
    R_DrawFill32(r.x, r.y, 1, r.h, top);
    R_DrawFill32(r.x, r.y+r.h-1, r.w, 1, edge);
    R_DrawFill32(r.x+r.w-1, r.y, 1, r.h, edge);
    if (selected) {
        uint32_t accent = MenuColors_Get(MENU_COLOR_CON_ACCENT,MakeColor(255,222,114,a));
        R_DrawFill32(r.x+1, r.y+r.h-2, r.w-2, 1, accent);
        R_DrawFill32(r.x+1, r.y+1, 1, r.h-2, accent);
    }
    int columns = max(1, (r.w-2*CON_BUTTON_PAD_X)/ConButtons_Cell(Con_FontW(),zoom));
    int lines = min(ConButtons_Lines(strlen(label),r.w,Con_FontW(),zoom),
                    max(1,(r.h-2*CON_BUTTON_PAD_Y)/glyph_h));
    int text_y = r.y + (r.h - lines*glyph_h)/2;
    R_SetScale(con.scale / zoom);
    R_SetColor(MenuColors_Get(selected ? MENU_COLOR_CON_SELECTED_TEXT : MENU_COLOR_CON_TEXT, selected ? U32_WHITE : MakeColor(230,235,242,255)));
    R_SetAlpha(alpha);
    int at = 0, len = strlen(label);
    for (int n = 0; n < lines && at < len; n++) {
        int count = min(columns,len-at);
        char part[64];
        memcpy(part,label+at,count); part[count]=0; at+=count;
        if (n == lines-1 && at < len && count >= 3) memcpy(part+count-3,"...",3);
        con_draw_cstring((int)((r.x+CON_BUTTON_PAD_X)/zoom),
            (int)(text_y/zoom)+n*Con_FontH(),UI_CONSOLE_BOLD,part);
    }
    R_SetScale(con.scale);
    R_ClearColor();
}

static void Con_DrawCategories(float alpha)
{
    static const byte colors[CON_TAB_COUNT][3] = {
        {62,72,92},{36,100,62},{104,79,32},{38,74,112},
        {80,55,108},{39,93,100},{130,48,40},{86,86,86}
    };
    if (!Con_CategoryMode()) return;
    for (int t = 0; t < CON_TAB_COUNT; t++) {
        con_tab_rect_t r = con_tab_rects[t];
        char label[64]; Con_TabLabel(t, label, sizeof(label));
        color_t color={.u32=MenuColors_Get(MENU_COLOR_CON_ALL+t,MakeColor(colors[t][0],colors[t][1],colors[t][2],255))};
        Con_DrawButton(r,label,CON_TAB_TEXT_ZOOM,color.u8,con_tab==t,alpha);
    }
    R_ClearColor();
}

void Con_MouseEvent(int x, int y)
{
    int cx = 0, cy = 0;
    con_mouse_inside = SCR_WindowToContent(x, y, &cx, &cy);
    con_mouse_x = (int)(cx * con.scale);
    con_mouse_y = (int)(cy * con.scale);
    if (con_sel.dragging && (cls.key_dest & KEY_CONSOLE) && !Key_ConsoleCovered()) Con_SelectionMove();
}

static bool Con_InRect(con_tab_rect_t r)
{
    return r.w > 0 && r.h > 0 && con_mouse_x >= r.x && con_mouse_y >= r.y &&
           con_mouse_x < r.x + r.w && con_mouse_y < r.y + r.h;
}

bool Con_CategoriesKeyEvent(int key, bool down)
{
    if (!(cls.key_dest & KEY_CONSOLE) || !con_mouse_inside || key != K_MOUSE1)
        return false;
    if (Con_InRect(con_suggestions_button)) {
        if (down) {
            Cvar_SetInteger(con_suggestions, !con_suggestions->integer, FROM_MENU);
            Con_ResetInteraction();
        }
        return true;
    }
    if (Con_InRect(con_categories_button)) {
        if (down) Cvar_SetInteger(con_categories, (Con_CategoryMode() + 1) % 3, FROM_MENU);
        return true;
    }
    if (!Con_CategoryMode()) return false;
    for (int t = 0; t < CON_TAB_COUNT; t++) {
        if (!Con_InRect(con_tab_rects[t])) continue;
        if (down && con_tab != t) {
            Con_ResetInteraction();
            con_tab = t;
            con.display = con.current;
            if (!Con_TranslatorAllowed()) CTO_OnConsoleClosed();
        }
        return true;
    }
    return false;
}

typedef struct { int row, start, columns; } con_visible_row_t;
/* Newest slice first. Rendering and translation use exactly the same rows.
 * Left-strip reflow slices existing stored glyph/colour/provenance arrays;
 * the scrollback itself is never rewritten or shortened by a UI mode change. */
static int Con_BuildVisibleRows(con_visible_row_t *out, int capacity)
{
    int vislines = min(con.vidHeight, (int)(con.vidHeight * con.currentHeight));
    Con_LayoutCategories(vislines);
    int y = vislines - con_prestep();
    int rows = (y < con_text_top || (Con_CategoryMode() && y == con_text_top))
        ? 0 : (y - con_text_top) / Con_FontH() + 1;
    if (con.display != con.current) rows--;
    rows = min(rows, capacity);
    int oldest = max(0, con.current - CON_TOTALLINES + 1);
    int columns = Con_CategoryMode()
        ? Q_clip((con.vidWidth - con_text_left) / Con_FontW() - 2, 1, CON_LINEWIDTH)
        : max(1, con.linewidth);
    int count = 0;
    for (int row = con.display; row >= oldest && count < rows; row--) {
        const consoleLine_t *line = &con.text[row & CON_TOTALLINES_MASK];
        if (!ConTabs_Matches(line->categories, Con_CategoryMode(), con_tab)) continue;
        int slices = Con_CategoryMode() ? max(1, ((int)strnlen(line->text, CON_LINEWIDTH) + columns - 1) / columns) : 1;
        for (int n = slices - 1; n >= 0 && count < rows; n--)
            out[count++] = (con_visible_row_t){row, n * columns, columns};
    }
    return count;
}

static bool Con_RowMatches(int row)
{
    return ConTabs_Matches(con.text[row & CON_TOTALLINES_MASK].categories,
                           Con_CategoryMode(), con_tab);
}

static void Con_ScrollRows(int delta)
{
    int oldest = max(0, con.current - CON_TOTALLINES + 1);
    int step = delta < 0 ? -1 : 1;
    int remaining = abs(delta), found = con.display;
    for (int row = con.display + step; row >= oldest && row <= con.current; row += step) {
        if (!Con_RowMatches(row)) continue;
        found = row;
        if (!--remaining) break;
    }
    con.display = step > 0 && remaining ? con.current : found;
}

/* Mechanical, in-process test only: no HTTP, screenshots, sounds or server.
 * Saves and restores the real console buffer and global preference. */
static void Con_CategoriesFixture_f(void)
{
    console_t *saved = Z_Malloc(sizeof(con));
    memcpy(saved, &con, sizeof(con));
    int old_mode = con_categories->integer;
    int old_timestamps = con_timestamps->integer;
    con_tab_t old_tab = con_tab;
    keydest_t old_dest = cls.key_dest;
    bool old_server = con_server_print, old_prompt = con_prompt_echo, old_chat_prompt = con_prompt_chat;
    bool old_output = Cmd_SetConsoleOutput(false);
    uint64_t old_chat = con_chat_message_id;
    int checks = 0, failures = 0;
#define CC_CHECK(x) do { checks++; if (!(x)) failures++; } while (0)
    memset(con.text, 0, sizeof(con.text));
    con.current = con.display = con.x = 0;
    con.newline = '\r'; con.linewidth = 40;
    con.currentHeight = 1; con.vidWidth = 1280; con.vidHeight = 1200;
    con_server_print = con_prompt_echo = con_prompt_chat = false;
    con_chat_message_id = 0; con.color = COLOR_NONE;
    cls.key_dest = KEY_CONSOLE;
    Cvar_SetInteger(con_categories, 0, FROM_MENU);
    Cvar_SetInteger(con_timestamps, 0, FROM_MENU);
    CC_CHECK((con_categories->flags & (CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL)) ==
             (CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL));
    CC_CHECK(Con_SelectionFixture());
    Con_Print("engine output\n");
    con_server_print = true;
    con_chat_message_id = 77; con.color = COLOR_ALT;
    Con_Print("master: hello, friends\n");
    con_chat_message_id = 78;
    Con_Print("other: long chat wraps across several physical stored rows and must keep every fragment and the sender identity.\n");
    con_chat_message_id = 0;
    Con_Print("Welcome to the server: not a player\n");
    con.color = COLOR_NONE;
    Con_Print("Rookie entered the game\n");
    con_server_print = false;
    print_metadata_t meta = { PRINT_CATEGORY_ENGINE, 0, PRINT_SEVERITY_WARNING };
    Con_PrintTagged("warning output\n", &meta);
    meta.severity = PRINT_SEVERITY_ERROR;
    Con_PrintTagged("error output\n", &meta);
    meta.severity = PRINT_SEVERITY_DEBUG;
    Con_PrintTagged("debug output\n", &meta);
    con_prompt_echo = true; Con_Print("]/status\n"); con_prompt_echo = false;
    Con_Print("system partial ");
    con_server_print = true; con_chat_message_id = 99;
    Con_Print("mixed chat tail\n");
    con_server_print = false; con_chat_message_id = 0;
    con.display = con.current;
    uint64_t ids[16]; int omitted;
    con_visible_row_t visible[CON_TOTALLINES];
    for (int mode = 0; mode <= 2; mode++) {
        Cvar_SetInteger(con_categories, mode, FROM_MENU);
        for (int tab = 0; tab < CON_TAB_COUNT; tab++) {
            con_tab = tab;
            bool allowed = !mode || tab == CON_TAB_CHAT;
            CC_CHECK(Con_TranslatorAllowed() == allowed);
            int count = Con_BuildVisibleRows(visible, q_countof(visible));
            CC_CHECK(count > 0);
            for (int n = 0; n < count; n++) {
                consoleLine_t *line = &con.text[visible[n].row & CON_TOTALLINES_MASK];
                CC_CHECK(ConTabs_Matches(line->categories, mode, tab));
                CC_CHECK(visible[n].start >= 0 && visible[n].start < CON_LINEWIDTH);
            }
            int chat_count = Con_GetVisibleChatIds(ids, q_countof(ids), &omitted);
            CC_CHECK(chat_count == (allowed ? 2 : 0));
            if (allowed) CC_CHECK(ids[0] == 77 && ids[1] == 78);
            Cmd_ExecuteString(&cmd_buffer, "console_translate_toggle");
            CC_CHECK(CTO_IsActive() == allowed);
            CTO_OnConsoleClosed();
        }
    }
    Cvar_SetInteger(con_categories, 1, FROM_MENU);
    con_tab = CON_TAB_ALERTS;
    int count = Con_BuildVisibleRows(visible, q_countof(visible));
    CC_CHECK(count == 2);
    con_tab = CON_TAB_SERVER;
    count = Con_BuildVisibleRows(visible, q_countof(visible));
    CC_CHECK(count == 1); /* Welcome is not translatable player chat. */
    con_tab = CON_TAB_PLAYERS;
    CC_CHECK(Con_BuildVisibleRows(visible, q_countof(visible)) == 1);
    con_tab = CON_TAB_DEBUG;
    CC_CHECK(Con_BuildVisibleRows(visible, q_countof(visible)) == 1);
    con_tab = CON_TAB_COMMANDS;
    CC_CHECK(Con_BuildVisibleRows(visible, q_countof(visible)) == 1);
    /* Filtered scrolling moves through matching rows, not hidden system text. */
    con_tab = CON_TAB_CHAT;
    con.display = con.current;
    Con_ScrollRows(-2);
    CC_CHECK(Con_RowMatches(con.display));
    int earlier = con.display;
    Con_ScrollRows(2);
    CC_CHECK(con.display > earlier);
    con.display = con.current;
    /* Geometry/mouse use the same rects for each layout and UI language. */
    for (int mode = 1; mode <= 2; mode++) {
        Cvar_SetInteger(con_categories, mode, FROM_MENU);
        Con_LayoutCategories(con.vidHeight);
        for (int t = 0; t < CON_TAB_COUNT; t++) {
            con_tab_rect_t r = con_tab_rects[t];
            CC_CHECK(r.w > 0 && r.h > 0 && r.x >= 0 && r.x + r.w <= con.vidWidth);
            con_mouse_inside = true; con_mouse_x = r.x + r.w/2; con_mouse_y = r.y + r.h/2;
            CC_CHECK(Con_CategoriesKeyEvent(K_MOUSE1, true));
            CC_CHECK(con_tab == t);
        }
    }
    Cvar_SetInteger(con_categories, 0, FROM_MENU);
    // Route a press and release through the same rectangles as the toolbar.
    int old_hints = con_suggestions->integer;
    IF_Replace(&con.prompt.inputLine, "rail");
    for (int mode = 0; mode <= 2; mode++) {
        Cvar_SetInteger(con_categories, mode, FROM_MENU);
        con_categories_button = (con_tab_rect_t){300, 2, 100, 18};
        char label[48];
        for (int pressed = 0; pressed < 2; pressed++) {
            con_suggestions_button = Con_SuggestionsButtonRect(con_categories_button, label, sizeof(label));
            con_tab_rect_t r = con_suggestions_button;
            CC_CHECK(r.w > 0 && r.x >= 0 && r.x + r.w < con_categories_button.x);
            con_mouse_x = r.x + r.w / 2;
            con_mouse_y = r.y + r.h / 2;
            con_mouse_inside = true;
            bool prior = con_suggestions->integer != 0;
            CC_CHECK(Con_InteractionKey(K_MOUSE1, true));
            CC_CHECK(Con_InteractionKey(K_MOUSE1, false));
            CC_CHECK(con_suggestions->integer == !prior && Con_CategoryMode() == mode);
            CC_CHECK(!strcmp(con.prompt.inputLine.text, "rail"));
        }
    }
    Cvar_SetInteger(con_suggestions, old_hints, FROM_MENU);
    Cvar_SetInteger(con_categories, 0, FROM_MENU);
    for (int expected = 1; expected <= 3; expected++) {
        con_categories_button = (con_tab_rect_t){1,1,200,24};
        con_mouse_x = con_mouse_y = 2; con_mouse_inside = true;
        CC_CHECK(Con_CategoriesKeyEvent(K_MOUSE1, true));
        CC_CHECK(Con_CategoryMode() == expected % 3);
    }
    CTO_OnConsoleClosed();
    Cvar_SetInteger(con_categories, old_mode, FROM_MENU);
    Cvar_SetInteger(con_timestamps, old_timestamps, FROM_MENU);
    memcpy(&con, saved, sizeof(con)); Z_Free(saved);
    con_tab = old_tab; cls.key_dest = old_dest;
    con_server_print = old_server; con_prompt_echo = old_prompt;
    con_prompt_chat = old_chat_prompt;
    Cmd_SetConsoleOutput(old_output);
    con_chat_message_id = old_chat;
    memset(con_tab_rects, 0, sizeof(con_tab_rects));
    memset(&con_categories_button, 0, sizeof(con_categories_button));
    memset(&con_suggestions_button, 0, sizeof(con_suggestions_button));
    Com_Printf("console_categories_fixture: checks=%d failures=%d result=%s\n",
               checks, failures, failures ? "FAIL" : "PASS");
#undef CC_CHECK
}
