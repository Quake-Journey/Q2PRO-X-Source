/* Console-only incoming player-chat translation overlay. */

#include "menu_colors.h"
#include "client.h"
#include "client/translate.h"
#include "client/ru_input.h"
#include "console_chat_translate.h"
#include "console_translate_overlay.h"
#include "overlay_window.h"
#include "scr_oled.h"
#include "ui/ui.h"

#define CTO_PAD             10
#define CTO_ROW_H           24
#define CTO_MIN_W          440
#define CTO_MIN_H          300
#define CTO_DEFAULT_POS (-1000000)
#define CTO_MAX_FRAGS       256
#define CTO_FRAG_TEXT_MAX  Q2PROX_TR_BATCH_RESULT

typedef struct {
    int x, y, w, h;
} cto_rect_t;

typedef struct {
    const char *code;
    const char *name_en;
    const char *name_ru;
} cto_language_t;

static const cto_language_t cto_languages[] = {
    { "en", "English",     "Английский" },
    { "de", "German",      "Немецкий" },
    { "fr", "French",      "Французский" },
    { "es", "Spanish",     "Испанский" },
    { "it", "Italian",     "Итальянский" },
    { "pt", "Portuguese",  "Португальский" },
    { "nl", "Dutch",       "Нидерландский" },
    { "pl", "Polish",      "Польский" },
    { "cs", "Czech",       "Чешский" },
    { "sk", "Slovak",      "Словацкий" },
    { "hu", "Hungarian",   "Венгерский" },
    { "ro", "Romanian",    "Румынский" },
    { "hr", "Croatian",    "Хорватский" },
    { "sl", "Slovenian",   "Словенский" },
    { "tr", "Turkish",     "Турецкий" },
    { "sv", "Swedish",     "Шведский" },
    { "no", "Norwegian",   "Норвежский" },
    { "da", "Danish",      "Датский" },
    { "fi", "Finnish",     "Финский" },
};

typedef enum {
    CTO_STATUS_IDLE,
    CTO_STATUS_EMPTY,
    CTO_STATUS_UNCHANGED,
    CTO_STATUS_TRANSLATING,
    CTO_STATUS_READY,
    CTO_STATUS_BUSY,
    CTO_STATUS_ERROR,
} cto_status_t;

typedef struct {
    bool valid;
    int count;
    char source[16];
    char target[16];
    char bodies[Q2PROX_TR_BATCH_MAX][Q2PROX_TR_BATCH_TEXT];
    q2prox_tr_batch_item_t translations[Q2PROX_TR_BATCH_MAX];
} cto_cache_t;

typedef struct {
    int x, y;
    int glyph_count;
    char text[CTO_FRAG_TEXT_MAX];
} cto_frag_t;

static cvar_t *cl_console_translate_auto;
static cvar_t *cl_console_translate_source;
static cvar_t *cl_console_translate_alpha;
static cvar_t *cl_console_translate_scale;
static cvar_t *cl_console_translate_fullscreen;
static cvar_t *cl_console_translate_hotkey;
static cvar_t *cl_console_translate_x, *cl_console_translate_y;
static cvar_t *cl_console_translate_w, *cl_console_translate_h;

static bool cto_visible;
static bool cto_dropdown;
static bool cto_moving;
static bool cto_resizing;
static bool cto_mouse_inside = true;
static int cto_mouse_x, cto_mouse_y;
static int cto_hud_w, cto_hud_h;
static int cto_user_x = CTO_DEFAULT_POS, cto_user_y = CTO_DEFAULT_POS;
static int cto_user_w, cto_user_h;
static int cto_drag_mouse_x, cto_drag_mouse_y;
static int cto_drag_x, cto_drag_y, cto_drag_w, cto_drag_h;
static int cto_scroll;
static int cto_font_pic;
static float cto_ui_alpha = 1.0f;

static cto_rect_t cto_console_button;
static cto_rect_t cto_window;
static cto_rect_t cto_close_button;
static cto_rect_t cto_settings_button;
static cto_rect_t cto_fullscreen_button;
static cto_rect_t cto_auto_button;
static cto_rect_t cto_source_button;
static cto_rect_t cto_translate_button;
static cto_rect_t cto_copy_button;
static cto_rect_t cto_results_rect;

static cto_status_t cto_status;
static char cto_error[160];
static cct_message_t cto_request_messages[Q2PROX_TR_BATCH_MAX];
static char cto_request_bodies[Q2PROX_TR_BATCH_MAX][Q2PROX_TR_BATCH_TEXT];
static const char *cto_request_ptrs[Q2PROX_TR_BATCH_MAX];
static int cto_request_count;
static uintptr_t cto_request_generation = 1;
static int cto_omitted_count;
static char cto_request_source[16];
static char cto_request_target[16];
static cct_message_t cto_result_messages[Q2PROX_TR_BATCH_MAX];
static q2prox_tr_batch_item_t cto_result_text[Q2PROX_TR_BATCH_MAX];
static int cto_result_count;
static cto_cache_t cto_cache;
static cto_frag_t cto_frags[CTO_MAX_FRAGS];
static int cto_frag_count;
static bool cto_sel_active;
static bool cto_sel_has;
static int cto_hotkey_down = -1;
static int cto_sel_anc_frag, cto_sel_anc_glyph;
static int cto_sel_foc_frag, cto_sel_foc_glyph;

static bool cto_ru(void)
{
    return CL_RussianDisplayEnabled();
}

static bool cto_inside(int x, int y, cto_rect_t r)
{
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

void CTO_SetConsoleButton(int x, int y, int w, int h, float console_scale)
{
    if (console_scale <= 0 || w <= 0 || h <= 0) {
        cto_console_button = (cto_rect_t){ 0 };
        return;
    }
    cto_console_button = (cto_rect_t){ Q_rint(x / console_scale),
        Q_rint(y / console_scale), Q_rint(w / console_scale),
        Q_rint(h / console_scale) };
}

static cto_rect_t cto_windowed_rect(int hud_width, int hud_height)
{
    int w = cto_user_w > 0 ? cto_user_w : hud_width * 4 / 5;
    int h = cto_user_h > 0 ? cto_user_h : hud_height * 4 / 5;
    w = Q_clip(w, min(CTO_MIN_W, hud_width), hud_width);
    h = Q_clip(h, min(CTO_MIN_H, hud_height), hud_height);
    int x = cto_user_x == CTO_DEFAULT_POS ? (hud_width - w) / 2 : cto_user_x;
    int y = cto_user_y == CTO_DEFAULT_POS ? (hud_height - h) / 2 : cto_user_y;
    return (cto_rect_t){ Q_clip(x, 0, max(0, hud_width - w)),
        Q_clip(y, 0, max(0, hud_height - h)), w, h };
}

static void cto_save_geometry(void)
{
    if ((!cto_moving && !cto_resizing) || cto_hud_w <= 0 || cto_hud_h <= 0)
        return;
    cto_rect_t rect = cto_windowed_rect(cto_hud_w, cto_hud_h);
    cto_user_x = rect.x; cto_user_y = rect.y;
    cto_user_w = rect.w; cto_user_h = rect.h;
    Cvar_SetInteger(cl_console_translate_x, rect.x, FROM_MENU);
    Cvar_SetInteger(cl_console_translate_y, rect.y, FROM_MENU);
    Cvar_SetInteger(cl_console_translate_w, rect.w, FROM_MENU);
    Cvar_SetInteger(cl_console_translate_h, rect.h, FROM_MENU);
}

static void cto_mouse_hud(int *x, int *y)
{
    int ws_w = scr_present.width > 0 ? scr_present.width : r_config.width;
    int ws_h = scr_present.height > 0 ? scr_present.height : r_config.height;
    int px = cto_mouse_x - scr_present.x;
    int py = cto_mouse_y - scr_present.y;
    if (px < 0) px = 0;
    if (py < 0) py = 0;
    if (px >= ws_w) px = ws_w - 1;
    if (py >= ws_h) py = ws_h - 1;
    *x = ws_w > 0 ? px * cto_hud_w / ws_w : px;
    *y = ws_h > 0 ? py * cto_hud_h / ws_h : py;
}

static const cto_language_t *cto_language_by_code(const char *code)
{
    for (size_t i = 0; i < q_countof(cto_languages); i++) {
        if (!Q_stricmp(code, cto_languages[i].code))
            return &cto_languages[i];
    }
    return &cto_languages[0];
}

static int cto_language_index(const char *code)
{
    for (size_t i = 0; i < q_countof(cto_languages); i++) {
        if (!Q_stricmp(code, cto_languages[i].code))
            return (int)i;
    }
    return 0;
}

static const char *cto_language_name(const cto_language_t *language)
{
    return cto_ru() ? language->name_ru : language->name_en;
}

static void cto_set_source_index(int index)
{
    int count = (int)q_countof(cto_languages);
    index = (index % count + count) % count;
    Cvar_SetByVar(cl_console_translate_source, cto_languages[index].code,
                  FROM_MENU);
}

static bool cto_batch_equal(int count, const char *source, const char *target,
                            char bodies[Q2PROX_TR_BATCH_MAX][Q2PROX_TR_BATCH_TEXT],
                            const cto_cache_t *cache)
{
    if (!cache->valid || cache->count != count ||
        Q_stricmp(cache->source, source) || Q_stricmp(cache->target, target))
        return false;
    for (int i = 0; i < count; i++) {
        if (strcmp(cache->bodies[i], bodies[i]))
            return false;
    }
    return true;
}

static bool cto_request_equal(int count, const char *source, const char *target,
                              char bodies[Q2PROX_TR_BATCH_MAX][Q2PROX_TR_BATCH_TEXT])
{
    if (cto_status != CTO_STATUS_TRANSLATING || cto_request_count != count ||
        Q_stricmp(cto_request_source, source) ||
        Q_stricmp(cto_request_target, target))
        return false;
    for (int i = 0; i < count; i++) {
        if (strcmp(cto_request_bodies[i], bodies[i]))
            return false;
    }
    return true;
}

static void cto_apply_cached_result(const cct_message_t *messages, int count)
{
    cto_result_count = count;
    for (int i = 0; i < count; i++) {
        cto_result_messages[i] = messages[i];
        cto_result_text[i] = cto_cache.translations[i];
    }
}

static void cto_clear_selection(void)
{
    cto_sel_active = cto_sel_has = false;
    cto_sel_anc_frag = cto_sel_anc_glyph = 0;
    cto_sel_foc_frag = cto_sel_foc_glyph = 0;
}

static void cto_name_utf8(const char *name, char *out, size_t out_size)
{
    bool high = false;
    for (const uint8_t *p = (const uint8_t *)(name ? name : ""); *p; p++) {
        if (*p >= 0x80) { high = true; break; }
    }
    if (high && CCT_IsValidUtf8(name))
        Q_strlcpy(out, name, out_size);
    else if (high)
        Q2PROX_Cp1251ToUtf8(name, out, out_size);
    else
        Q_strlcpy(out, name ? name : "", out_size);
}

static void cto_copy_all(void)
{
    if (!vid || !vid->set_clipboard_data || cto_result_count <= 0)
        return;
    size_t capacity = 1;
    for (int i = 0; i < cto_result_count; i++)
        capacity += strlen(cto_result_messages[i].sender) * 3 + 2 +
                    strlen(cto_result_text[i].text) + 1;
    char *buf = Z_Malloc(capacity);
    size_t used = 0;
    for (int i = 0; i < cto_result_count; i++) {
        char name[256];
        cto_name_utf8(cto_result_messages[i].sender, name, sizeof(name));
        int wrote = Q_snprintf(buf + used, capacity - used, "%s: %s%s",
                               name, cto_result_text[i].text,
                               i + 1 < cto_result_count ? "\n" : "");
        if (wrote < 0 || (size_t)wrote >= capacity - used)
            break;
        used += (size_t)wrote;
    }
    buf[min(used, capacity - 1)] = 0;
    if (buf[0])
        vid->set_clipboard_data(buf);
    Z_Free(buf);
}

static bool cto_selection_range(int *af, int *ag, int *ff, int *fg)
{
    if (!cto_sel_active && !cto_sel_has)
        return false;
    bool ordered = cto_sel_anc_frag < cto_sel_foc_frag ||
        (cto_sel_anc_frag == cto_sel_foc_frag &&
         cto_sel_anc_glyph <= cto_sel_foc_glyph);
    if (ordered) {
        *af = cto_sel_anc_frag; *ag = cto_sel_anc_glyph;
        *ff = cto_sel_foc_frag; *fg = cto_sel_foc_glyph;
    } else {
        *af = cto_sel_foc_frag; *ag = cto_sel_foc_glyph;
        *ff = cto_sel_anc_frag; *fg = cto_sel_anc_glyph;
    }
    return *af != *ff || *ag != *fg;
}

static bool cto_hit_fragment(int mx, int my, int *frag, int *glyph)
{
    if (cto_frag_count <= 0)
        return false;
    int best = -1, best_dist = INT_MAX;
    for (int i = 0; i < cto_frag_count; i++) {
        int bottom = cto_frags[i].y + CONCHAR_HEIGHT + 2;
        int dy = my < cto_frags[i].y ? cto_frags[i].y - my
               : my >= bottom ? my - bottom + 1 : 0;
        if (dy < best_dist) { best = i; best_dist = dy; }
    }
    if (best < 0)
        return false;
    *frag = best;
    int g = (mx - cto_frags[best].x + CONCHAR_WIDTH / 2) / CONCHAR_WIDTH;
    *glyph = Q_clip(g, 0, cto_frags[best].glyph_count);
    return true;
}

static void cto_copy_selection(void)
{
    if (!vid || !vid->set_clipboard_data)
        return;
    int af, ag, ff, fg;
    if (!cto_selection_range(&af, &ag, &ff, &fg)) {
        cto_copy_all();
        return;
    }
    size_t capacity = 1;
    for (int i = af; i <= ff && i < cto_frag_count; i++)
        capacity += strlen(cto_frags[i].text) + 1;
    char *out = Z_Malloc(capacity);
    size_t used = 0;
    int previous_y = -1;
    for (int i = af; i <= ff && i < cto_frag_count; i++) {
        const cto_frag_t *fragment = &cto_frags[i];
        int begin = i == af ? ag : 0;
        int end = i == ff ? fg : fragment->glyph_count;
        if (begin >= end)
            continue;
        if (previous_y >= 0 && fragment->y != previous_y && used + 1 < capacity)
            out[used++] = '\n';
        previous_y = fragment->y;
        const char *p = fragment->text;
        for (int g = 0; *p && g < begin; g++) {
            if ((uint8_t)*p < 0x80) p++; else (void)UTF8_ReadCodePoint(&p);
        }
        for (int g = begin; *p && g < end && used + 4 < capacity; g++) {
            const char *start = p;
            if ((uint8_t)*p < 0x80) p++; else (void)UTF8_ReadCodePoint(&p);
            size_t bytes = (size_t)(p - start);
            memcpy(out + used, start, bytes);
            used += bytes;
        }
    }
    out[used] = 0;
    if (used)
        vid->set_clipboard_data(out);
    Z_Free(out);
}

static void cto_select_all(void)
{
    if (cto_frag_count <= 0)
        return;
    cto_sel_anc_frag = 0;
    cto_sel_anc_glyph = 0;
    cto_sel_foc_frag = cto_frag_count - 1;
    cto_sel_foc_glyph = cto_frags[cto_frag_count - 1].glyph_count;
    cto_sel_has = true;
    cto_sel_active = false;
}

static void cto_batch_callback(bool success,
                               const q2prox_tr_batch_item_t *items,
                               int count, const char *error, void *user)
{
    if ((uintptr_t)user != cto_request_generation)
        return; /* A response from a disconnected server/session is obsolete. */
    if (!success || !items || count != cto_request_count) {
        cto_status = CTO_STATUS_ERROR;
        Q_strlcpy(cto_error, error && *error ? error : "translation failed",
                  sizeof(cto_error));
        return;
    }

    memset(&cto_cache, 0, sizeof(cto_cache));
    cto_cache.valid = true;
    cto_cache.count = count;
    Q_strlcpy(cto_cache.source, cto_request_source, sizeof(cto_cache.source));
    Q_strlcpy(cto_cache.target, cto_request_target, sizeof(cto_cache.target));
    cto_result_count = count;
    for (int i = 0; i < count; i++) {
        Q_strlcpy(cto_cache.bodies[i], cto_request_bodies[i],
                  sizeof(cto_cache.bodies[i]));
        cto_cache.translations[i] = items[i];
        cto_result_messages[i] = cto_request_messages[i];
        cto_result_text[i] = items[i];
    }
    cto_scroll = 0;
    cto_clear_selection();
    cto_error[0] = 0;
    cto_status = CTO_STATUS_READY;
}

static void cto_translate_visible(void)
{
    if (!Con_TranslatorAllowed()) {
        CTO_OnConsoleClosed();
        return;
    }
    uint64_t ids[CCT_MAX_VISIBLE_MESSAGES];
    cct_message_t messages[CCT_MAX_VISIBLE_MESSAGES];
    char bodies[Q2PROX_TR_BATCH_MAX][Q2PROX_TR_BATCH_TEXT];
    int id_count = Con_GetVisibleChatIds(ids, q_countof(ids), &cto_omitted_count);
    int count = CCT_ResolveVisible(ids, id_count, messages, q_countof(messages));
    cto_omitted_count += id_count - count;

    /* Drop only exact courtesy phrases before encoding, cache comparison and
     * the paid API path. Keep every other short message (for example yes/now). */
    int kept = 0;
    for (int i = 0; i < count; i++) {
        if (CCT_ShouldTranslateBody(messages[i].body))
            messages[kept++] = messages[i];
    }
    count = kept;
    if (count <= 0) {
        cto_status = CTO_STATUS_EMPTY;
        cto_result_count = 0;
        cto_clear_selection();
        return;
    }

    const char *source = cl_console_translate_auto->integer
        ? "auto" : cto_language_by_code(cl_console_translate_source->string)->code;
    const char *target = "ru";
    for (int i = 0; i < count; i++) {
        if (!CCT_ToUtf8(messages[i].body, source, bodies[i], sizeof(bodies[i]))) {
            cto_status = CTO_STATUS_ERROR;
            Q_strlcpy(cto_error, cto_ru()
                ? "Не удалось подготовить текст для перевода"
                : "Could not prepare text for translation", sizeof(cto_error));
            return;
        }
    }

    if (cto_batch_equal(count, source, target, bodies, &cto_cache)) {
        cto_apply_cached_result(messages, count);
        cto_status = CTO_STATUS_UNCHANGED;
        return;
    }
    if (cto_request_equal(count, source, target, bodies)) {
        cto_status = CTO_STATUS_TRANSLATING;
        return;
    }
    if (Q2PROX_Translate_IsBusy()) {
        cto_status = CTO_STATUS_BUSY;
        return;
    }

    cto_request_count = count;
    Q_strlcpy(cto_request_source, source, sizeof(cto_request_source));
    Q_strlcpy(cto_request_target, target, sizeof(cto_request_target));
    for (int i = 0; i < count; i++) {
        cto_request_messages[i] = messages[i];
        Q_strlcpy(cto_request_bodies[i], bodies[i],
                  sizeof(cto_request_bodies[i]));
        cto_request_ptrs[i] = cto_request_bodies[i];
    }
    cto_status = CTO_STATUS_TRANSLATING;
    cto_error[0] = 0;
    if (!Q2PROX_Translate_SubmitBatch(cto_request_ptrs, count, source, target,
                                      cto_batch_callback,
                                      (void *)cto_request_generation) &&
        cto_status == CTO_STATUS_TRANSLATING) {
        cto_status = CTO_STATUS_BUSY;
    }
}

static void cto_toggle(void)
{
    if (!(cls.key_dest & KEY_CONSOLE) || !Con_TranslatorAllowed()) {
        cto_visible = false;
        return;
    }
    cto_visible = !cto_visible;
    cto_dropdown = false;
}

static void CTO_Toggle_f(void)
{
    cto_toggle();
}

/* Use the same menu hand-off contract as the server/demo browsers.  The
 * translator's state (results, selection, geometry and request cache) stays
 * alive while the regular menu owns input.  Closing the menu calls the
 * private resume command below, which restores the console and this overlay. */
static void cto_open_settings_menu(void)
{
    cto_save_geometry();
    cto_visible = false;
    cto_dropdown = false;
    cto_moving = cto_resizing = false;
    cto_hotkey_down = -1;
    IN_Activate();
    UI_OpenMenu(UIMENU_NONE);
    UI_SetCloseReturnCommand("_console_translate_resume\n");
    Cbuf_AddText(&cmd_buffer, "pushmenu q2prox_console_translator\n");
}

static void CTO_Resume_f(void)
{
    /* UI_PushMenu closes the console after taking KEY_MENU.  Re-open the
     * normal console only when needed; unlike blindly toggling it, this is
     * safe if another path already restored KEY_CONSOLE. */
    if (!(cls.key_dest & KEY_CONSOLE))
        Con_ToggleConsole_f();

    if ((cls.key_dest & KEY_CONSOLE) && Con_TranslatorAllowed()) {
        cto_visible = true;
        cto_dropdown = false;
        cto_moving = cto_resizing = false;
        cto_hotkey_down = -1;
        IN_Activate();
    }
}

static void CTO_Fixture_f(void)
{
    cto_cache_t cache;
    char bodies[Q2PROX_TR_BATCH_MAX][Q2PROX_TR_BATCH_TEXT] = {{0}};
    char chord[32];
    int chord_key = -1;
    unsigned chord_modifiers = 0;
    memset(&cache, 0, sizeof(cache));
    cache.valid = true;
    cache.count = 2;
    Q_strlcpy(cache.source, "auto", sizeof(cache.source));
    Q_strlcpy(cache.target, "ru", sizeof(cache.target));
    Q_strlcpy(cache.bodies[0], "hello", sizeof(cache.bodies[0]));
    Q_strlcpy(cache.bodies[1], "friends", sizeof(cache.bodies[1]));
    Q_strlcpy(bodies[0], "hello", sizeof(bodies[0]));
    Q_strlcpy(bodies[1], "friends", sizeof(bodies[1]));

    bool cache_ok = cto_batch_equal(2, "auto", "ru", bodies, &cache) &&
        !cto_batch_equal(2, "en", "ru", bodies, &cache);
    Q_strlcpy(bodies[1], "updated", sizeof(bodies[1]));
    cache_ok = cache_ok &&
        !cto_batch_equal(2, "auto", "ru", bodies, &cache);

    bool chord_ok =
        Key_ParseChord("CTRL+T", &chord_key, &chord_modifiers) &&
        chord_key == 't' && chord_modifiers == KEY_CHORD_CTRL &&
        Key_FormatChord(chord, sizeof(chord), chord_key, chord_modifiers) &&
        !strcmp(chord, "CTRL+T") &&
        !Key_ParseChord("", NULL, NULL) &&
        !Key_ParseChord("CTRL", NULL, NULL) &&
        !Key_ParseChord("CTRL+ALT+", NULL, NULL);

    bool pass = CCT_RunFixture() &&
                Q2PROX_Translate_RunBatchFixture() && cache_ok && chord_ok;
    Com_Printf("console_translate_fixture: %s\n", pass ? "PASS" : "FAIL");
}

static const char *cto_status_text(void)
{
    bool ru = cto_ru();
    switch (cto_status) {
    case CTO_STATUS_EMPTY:       return ru ? "Нет данных для перевода" : "No data to translate";
    case CTO_STATUS_UNCHANGED:   return ru ? "Нет обновления" : "No updates";
    case CTO_STATUS_TRANSLATING: return ru ? "Перевод..." : "Translating...";
    case CTO_STATUS_READY:       return ru ? "Перевод готов" : "Translation ready";
    case CTO_STATUS_BUSY:        return ru ? "Переводчик занят — повторите позже" : "Translator is busy — try again";
    case CTO_STATUS_ERROR:       return ru ? "Ошибка перевода" : "Translation failed";
    default: return ru ? "Переводятся только видимые сообщения игроков"
                       : "Only visible player messages are translated";
    }
}

static void cto_draw_button(cto_rect_t rect, const char *label, bool active,
                            int mx, int my, uint8_t alpha)
{
    bool hover = cto_inside(mx, my, rect);
    uint32_t bg = active ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(45, 75, 65, alpha))
                         : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(35, 35, 55, alpha));
    if (hover)
        bg = active ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(60, 100, 80, alpha))
                    : MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(60, 60, 90, alpha));
    R_DrawFill32(rect.x, rect.y, rect.w, rect.h, bg);
    OW_SetColor(active ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTED_TEXT, MakeColor(210, 255, 225, 255))
                       : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, MakeColor(220, 220, 235, 255)));
    OW_DrawTextCenter(rect.x, rect.y + (rect.h - CONCHAR_HEIGHT) / 2,
                      rect.w, label, cto_font_pic);
}

static int cto_button_width(const char *label, int available)
{
    int wanted = max(CTO_ROW_H,
                     (OW_GlyphCount(label) + 2) * CONCHAR_WIDTH);
    return min(max(1, available), wanted);
}

static int cto_wrapped_height(const char *text, int width)
{
    int max_chars = max(1, width / CONCHAR_WIDTH);
    int lines = 0;
    const char *p = text;
    while (*p) {
        const char *q = p;
        const char *last_space = NULL;
        int glyphs = 0;
        while (*q && *q != '\n' && glyphs < max_chars) {
            if (*q == ' ')
                last_space = q;
            if ((uint8_t)*q < 0x80)
                q++;
            else
                (void)UTF8_ReadCodePoint(&q);
            glyphs++;
        }
        if (*q && *q != '\n' && last_space && last_space > p)
            q = last_space;
        if (q == p) {
            if (*q == '\n') {
                p = q + 1;
                lines++;
                continue;
            }
            break;
        }
        p = q;
        while (*p == ' ')
            p++;
        if (*p == '\n')
            p++;
        lines++;
    }
    return max(1, lines) * (CONCHAR_HEIGHT + 2);
}

static int cto_draw_wrapped_capture(int x, int y, int width, int max_h,
                                    const char *text)
{
    int max_chars = max(1, width / CONCHAR_WIDTH);
    int draw_y = y;
    const char *p = text;
    while (*p && draw_y + CONCHAR_HEIGHT <= y + max_h) {
        const char *q = p;
        const char *last_space = NULL;
        int glyphs = 0, glyphs_at_space = 0;
        while (*q && *q != '\n' && glyphs < max_chars) {
            if (*q == ' ') { last_space = q; glyphs_at_space = glyphs; }
            if ((uint8_t)*q < 0x80) q++; else (void)UTF8_ReadCodePoint(&q);
            glyphs++;
        }
        const char *end = q;
        int line_glyphs = glyphs;
        if (*q && *q != '\n' && last_space && last_space > p) {
            end = last_space;
            line_glyphs = glyphs_at_space;
        }
        if (line_glyphs <= 0) {
            if (*q == '\n') { p = q + 1; draw_y += CONCHAR_HEIGHT + 2; continue; }
            break;
        }
        OW_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(235, 235, 245, 255)));
        OW_DrawGlyphs(x, draw_y, line_glyphs, p, cto_font_pic);
        if (cto_frag_count < CTO_MAX_FRAGS) {
            cto_frag_t *fragment = &cto_frags[cto_frag_count++];
            fragment->x = x; fragment->y = draw_y;
            fragment->glyph_count = line_glyphs;
            size_t bytes = min((size_t)(end - p), sizeof(fragment->text) - 1);
            memcpy(fragment->text, p, bytes);
            fragment->text[bytes] = 0;
        }
        p = end;
        while (*p == ' ') p++;
        if (*p == '\n') p++;
        draw_y += CONCHAR_HEIGHT + 2;
    }
    return draw_y - y;
}

static void cto_draw_selection(void)
{
    int af, ag, ff, fg;
    if (!cto_selection_range(&af, &ag, &ff, &fg))
        return;
    for (int i = af; i <= ff && i < cto_frag_count; i++) {
        int begin = i == af ? ag : 0;
        int end = i == ff ? fg : cto_frags[i].glyph_count;
        if (begin < end)
            R_DrawFill32(cto_frags[i].x + begin * CONCHAR_WIDTH,
                         cto_frags[i].y,
                         (end - begin) * CONCHAR_WIDTH,
                         CONCHAR_HEIGHT + 1,
                         MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(60, 120, 210, 110)));
    }
}

static void cto_draw_results(int x, int y, int w, int h)
{
    R_DrawFill32(x, y, w, h,
                 MenuColors_Get(MENU_COLOR_WINDOW_FIELD, MakeColor(15, 15, 24, (uint8_t)(210 * cto_ui_alpha))));
    cto_results_rect = (cto_rect_t){ x, y, w, h };
    cto_frag_count = 0;
    int draw_y = y + 5;
    int first = min(cto_scroll, max(0, cto_result_count - 1));
    for (int i = first; i < cto_result_count; i++) {
        char name[256], combined[Q2PROX_TR_BATCH_RESULT + 320];
        cto_name_utf8(cto_result_messages[i].sender, name, sizeof(name));
        Q_snprintf(combined, sizeof(combined), "%s: %s", name,
                   cto_result_text[i].text);
        int text_h = cto_wrapped_height(combined, w - 16);
        int block_h = text_h + 7;
        if (draw_y + block_h > y + h)
            break;
        draw_y += cto_draw_wrapped_capture(x + 8, draw_y, w - 16,
                                           text_h, combined) + 5;
        R_DrawFill32(x + 6, draw_y, w - 12, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(50, 50, 70, 180)));
        draw_y += 2;
    }
    cto_draw_selection();
}

void CTO_Draw(int hud_width, int hud_height, int font_pic)
{
    if (!(cls.key_dest & KEY_CONSOLE) || !Con_TranslatorAllowed()) {
        CTO_OnConsoleClosed();
        return;
    }

    cto_hud_w = hud_width;
    cto_hud_h = hud_height;
    cto_font_pic = font_pic;
    int mx, my;
    cto_mouse_hud(&mx, &my);
    cto_ui_alpha = SCR_OledGetUiAlpha();
    float alpha_f = Q_clipf(cl_console_translate_alpha->value, 0.20f, 1.0f)
                  * cto_ui_alpha;
    uint8_t alpha = (uint8_t)(alpha_f * 255.0f);
    OW_SetTextAlpha(cto_ui_alpha);

    const char *translate_label = cto_ru() ? "Перевести" : "Translate";
    if (!cto_visible) {
        R_ClearColor();
        return;
    }

    int x, y, w, h;
    if (cl_console_translate_fullscreen->integer) {
        x = 0; y = 0; w = hud_width; h = hud_height;
    } else {
        if (!cto_moving && !cto_resizing) {
            cto_user_x = cl_console_translate_x->integer;
            cto_user_y = cl_console_translate_y->integer;
            cto_user_w = cl_console_translate_w->integer;
            cto_user_h = cl_console_translate_h->integer;
        }
        cto_rect_t rect = cto_windowed_rect(hud_width, hud_height);
        x = rect.x; y = rect.y; w = rect.w; h = rect.h;
    }
    cto_window = (cto_rect_t){ x, y, w, h };
    OW_DrawWindowFrame(x, y, w, h, alpha);

    OW_DrawText(x + CTO_PAD, y + 4, w - 130,
                cto_ru() ? "Перевод сообщений игроков" : "Player chat translation",
                MenuColors_Get(MENU_COLOR_WINDOW_TITLE, MakeColor(120, 200, 255, 255)), font_pic);
    cto_close_button = (cto_rect_t){ x + w - 26, y + 1, 24, OW_HEADER_H };
    cto_settings_button = (cto_rect_t){ x + w - 52, y + 1, 24, OW_HEADER_H };
    cto_fullscreen_button = (cto_rect_t){ x + w - 78, y + 1, 24, OW_HEADER_H };
    cto_draw_button(cto_close_button, "X", false, mx, my, alpha);
    cto_draw_button(cto_fullscreen_button, "F",
                    cl_console_translate_fullscreen->integer != 0, mx, my, alpha);
    {
        bool hover = cto_inside(mx, my, cto_settings_button);
        R_DrawFill32(cto_settings_button.x, cto_settings_button.y,
                     cto_settings_button.w, cto_settings_button.h,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(60, 60, 90, alpha))
                           : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(35, 35, 55, alpha)));
        OW_DrawGearIcon(cto_settings_button.x, cto_settings_button.y,
                        cto_settings_button.w, cto_settings_button.h,
                        MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, MakeColor(210, 220, 245, 255)));
    }

    int row_y = y + OW_HEADER_H + 10;
    int content_x = x + CTO_PAD;
    int content_w = max(1, w - CTO_PAD * 2);
    const int button_gap = 8;
    const char *auto_label = cl_console_translate_auto->integer
        ? (cto_ru() ? "[X] Автоматически определять язык"
                    : "[X] Detect language automatically")
        : (cto_ru() ? "[ ] Автоматически определять язык"
                    : "[ ] Detect language automatically");
    int auto_w = cto_button_width(auto_label, content_w);
    cto_auto_button = (cto_rect_t){ content_x, row_y, auto_w, CTO_ROW_H };
    cto_draw_button(cto_auto_button, auto_label,
                    cl_console_translate_auto->integer != 0, mx, my, alpha);

    const cto_language_t *selected = cto_language_by_code(cl_console_translate_source->string);
    char source_label[96];
    Q_snprintf(source_label, sizeof(source_label), "%s: %s",
               cto_ru() ? "Язык" : "Language", cto_language_name(selected));
    int source_w = cto_button_width(source_label, content_w);
    int source_x = cto_auto_button.x + cto_auto_button.w + button_gap;
    if (source_x + source_w > content_x + content_w) {
        row_y += CTO_ROW_H + 6;
        source_x = content_x;
    }
    cto_source_button = (cto_rect_t){ source_x, row_y, source_w, CTO_ROW_H };
    cto_draw_button(cto_source_button, source_label, !cl_console_translate_auto->integer,
                    mx, my, alpha);

    row_y += CTO_ROW_H + 6;
    OW_DrawText(x + CTO_PAD, row_y + 4, w - CTO_PAD * 2,
                cto_ru() ? "Целевой язык: Русский" : "Target language: Russian",
                MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(190, 190, 210, 255)), font_pic);
    row_y += CTO_ROW_H + 4;
    const char *copy_label = cto_ru() ? "Копировать всё" : "Copy all";
    int translate_w = cto_button_width(translate_label, content_w);
    int copy_w = cto_button_width(copy_label, content_w);
    cto_translate_button = (cto_rect_t){ content_x, row_y, translate_w, CTO_ROW_H };
    cto_draw_button(cto_translate_button, translate_label,
                    cto_status == CTO_STATUS_TRANSLATING, mx, my, alpha);
    int copy_x = cto_translate_button.x + cto_translate_button.w + button_gap;
    if (copy_x + copy_w > content_x + content_w) {
        row_y += CTO_ROW_H + 6;
        copy_x = content_x;
    }
    cto_copy_button = (cto_rect_t){ copy_x, row_y, copy_w, CTO_ROW_H };
    cto_draw_button(cto_copy_button, copy_label, false, mx, my, alpha);

    row_y += CTO_ROW_H + 7;
    char status[256];
    Q_strlcpy(status, cto_status_text(), sizeof(status));
    if (cto_omitted_count > 0) {
        char suffix[80];
        Q_snprintf(suffix, sizeof(suffix), cto_ru()
            ? " (+%d не переведено: лимит)" : " (+%d not translated: limit)",
            cto_omitted_count);
        Q_strlcat(status, suffix, sizeof(status));
    }
    OW_DrawText(x + CTO_PAD, row_y, w - CTO_PAD * 2, status,
                cto_status == CTO_STATUS_ERROR ? MenuColors_Get(MENU_COLOR_WINDOW_ERROR, MakeColor(255, 130, 120, 255))
                                               : MenuColors_Get(MENU_COLOR_WINDOW_SUCCESS, MakeColor(160, 210, 170, 255)),
                font_pic);
    row_y += CONCHAR_HEIGHT + 5;
    if (cto_status == CTO_STATUS_ERROR && cto_error[0]) {
        OW_DrawText(x + CTO_PAD, row_y, w - CTO_PAD * 2, cto_error,
                    MenuColors_Get(MENU_COLOR_WINDOW_ERROR, MakeColor(220, 170, 160, 255)), font_pic);
        row_y += CONCHAR_HEIGHT + 5;
    }
    OW_DrawText(x + CTO_PAD, row_y, w - CTO_PAD * 2,
                cto_ru() ? "Выделение мышью; Ctrl+C — копировать выделенное"
                         : "Drag to select; Ctrl+C copies the selection",
                MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(145, 155, 180, 255)), font_pic);
    row_y += CONCHAR_HEIGHT + 5;

    int result_h = y + h - CTO_PAD - row_y;
    if (result_h > 30)
        cto_draw_results(x + CTO_PAD, row_y, w - CTO_PAD * 2, result_h);

    if (cto_dropdown && !cl_console_translate_auto->integer) {
        int dropdown_h = min((int)q_countof(cto_languages) * CTO_ROW_H,
                             y + h - (cto_source_button.y + CTO_ROW_H) - CTO_PAD);
        int items = dropdown_h / CTO_ROW_H;
        int start = cto_language_index(cl_console_translate_source->string);
        if (start + items > (int)q_countof(cto_languages))
            start = max(0, (int)q_countof(cto_languages) - items);
        for (int n = 0; n < items; n++) {
            int i = start + n;
            cto_rect_t r = { cto_source_button.x,
                             cto_source_button.y + CTO_ROW_H + n * CTO_ROW_H,
                             cto_source_button.w, CTO_ROW_H };
            cto_draw_button(r, cto_language_name(&cto_languages[i]),
                            i == cto_language_index(cl_console_translate_source->string),
                            mx, my, 250);
        }
    }

    if (!cl_console_translate_fullscreen->integer)
        OW_DrawResizeGrip(x, y, w, h, alpha);
    R_ClearColor();
}

bool CTO_KeyEvent(int key, bool down)
{
    if (!(cls.key_dest & KEY_CONSOLE))
        return false;
    if (!Con_TranslatorAllowed()) {
        CTO_OnConsoleClosed();
        return false;
    }

    /* This cannot use an ordinary Quake bind: the open console owns text
     * input. Match the cvar-backed chord before either the console editor or
     * the visible translator window consumes the event. */
    int hotkey;
    unsigned modifiers;
    bool hotkey_valid = Key_ParseChord(cl_console_translate_hotkey->string,
                                       &hotkey, &modifiers);
    if (!down && key == cto_hotkey_down) {
        cto_hotkey_down = -1;
        return true;
    }
    if (down && hotkey_valid && key == hotkey &&
        Key_CurrentChordModifiers() == modifiers) {
        if (cto_hotkey_down != key) {
            cto_hotkey_down = key;
            cto_toggle();
        }
        return true;
    }

    if (!down) {
        if (key == K_MOUSE1) {
            cto_save_geometry();
            cto_moving = false;
            cto_resizing = false;
            if (cto_sel_active) {
                cto_sel_active = false;
                cto_sel_has = cto_sel_anc_frag != cto_sel_foc_frag ||
                    cto_sel_anc_glyph != cto_sel_foc_glyph;
            }
        }
        return cto_visible && key >= K_MOUSEFIRST && key <= K_MOUSELAST;
    }

    int mx, my;
    cto_mouse_hud(&mx, &my);
    if (key == K_MOUSE1 && cto_mouse_inside &&
        (!cto_visible || !cto_inside(mx, my, cto_window)) &&
        cto_inside(cto_mouse_x - scr_present.x,
                   cto_mouse_y - scr_present.y, cto_console_button)) {
        cto_toggle();
        return true;
    }
    if (!cto_visible)
        return false;

    if (Key_IsDown(K_CTRL) && (key == 'c' || key == 'C')) {
        cto_copy_selection();
        return true;
    }
    if (Key_IsDown(K_CTRL) && (key == 'a' || key == 'A')) {
        cto_select_all();
        return true;
    }

    if (key == K_ESCAPE) {
        cto_visible = false;
        cto_dropdown = false;
        return true;
    }
    if (key == K_MWHEELUP) {
        if (cto_scroll > 0) { cto_scroll--; cto_clear_selection(); }
        return true;
    }
    if (key == K_MWHEELDOWN) {
        if (cto_scroll + 1 < cto_result_count) {
            cto_scroll++;
            cto_clear_selection();
        }
        return true;
    }
    if (key != K_MOUSE1)
        return true;
    if (!cto_mouse_inside)
        return true;

    if (cto_inside(mx, my, cto_close_button)) {
        cto_visible = false;
    } else if (cto_inside(mx, my, cto_settings_button)) {
        cto_open_settings_menu();
    } else if (cto_inside(mx, my, cto_fullscreen_button)) {
        Cvar_SetInteger(cl_console_translate_fullscreen,
                        !cl_console_translate_fullscreen->integer, FROM_MENU);
    } else if (cto_inside(mx, my, cto_auto_button)) {
        Cvar_SetInteger(cl_console_translate_auto,
                        !cl_console_translate_auto->integer, FROM_MENU);
        cto_dropdown = false;
    } else if (cto_inside(mx, my, cto_source_button)) {
        if (!cl_console_translate_auto->integer)
            cto_dropdown = !cto_dropdown;
    } else if (cto_inside(mx, my, cto_translate_button)) {
        cto_translate_visible();
    } else if (cto_inside(mx, my, cto_copy_button)) {
        cto_copy_all();
    } else if (cto_dropdown && !cl_console_translate_auto->integer) {
        int first_y = cto_source_button.y + CTO_ROW_H;
        if (mx >= cto_source_button.x && mx < cto_source_button.x + cto_source_button.w &&
            my >= first_y) {
            int item = (my - first_y) / CTO_ROW_H;
            int visible_items = max(0, (cto_window.y + cto_window.h - CTO_PAD - first_y) / CTO_ROW_H);
            int start = cto_language_index(cl_console_translate_source->string);
            if (start + visible_items > (int)q_countof(cto_languages))
                start = max(0, (int)q_countof(cto_languages) - visible_items);
            if (item >= 0 && item < visible_items &&
                start + item < (int)q_countof(cto_languages)) {
                cto_set_source_index(start + item);
                cto_dropdown = false;
            }
        }
    } else if (cto_inside(mx, my, cto_results_rect)) {
        int fragment, glyph;
        if (cto_hit_fragment(mx, my, &fragment, &glyph)) {
            cto_sel_anc_frag = cto_sel_foc_frag = fragment;
            cto_sel_anc_glyph = cto_sel_foc_glyph = glyph;
            cto_sel_active = true;
            cto_sel_has = false;
        } else {
            cto_clear_selection();
        }
    } else if (!cl_console_translate_fullscreen->integer &&
               cto_inside(mx, my, (cto_rect_t){ cto_window.x + cto_window.w - OW_GRIP_SIZE,
                                                cto_window.y + cto_window.h - OW_GRIP_SIZE,
                                                OW_GRIP_SIZE, OW_GRIP_SIZE })) {
        cto_resizing = true;
        cto_drag_mouse_x = cto_mouse_x; cto_drag_mouse_y = cto_mouse_y;
        cto_drag_w = cto_window.w; cto_drag_h = cto_window.h;
    } else if (!cl_console_translate_fullscreen->integer &&
               cto_inside(mx, my, (cto_rect_t){ cto_window.x, cto_window.y,
                                                cto_window.w, OW_HEADER_H + 2 })) {
        cto_moving = true;
        cto_drag_mouse_x = cto_mouse_x; cto_drag_mouse_y = cto_mouse_y;
        cto_drag_x = cto_window.x; cto_drag_y = cto_window.y;
    }
    return true;
}

void CTO_MouseEvent(int x, int y)
{
    cto_mouse_x = x;
    cto_mouse_y = y;
    int ignored_x, ignored_y;
    cto_mouse_inside = SCR_WindowToContent(x, y, &ignored_x, &ignored_y);
    if (!cto_visible || cto_hud_w <= 0 || cto_hud_h <= 0)
        return;

    int ws_w = scr_present.width > 0 ? scr_present.width : r_config.width;
    int ws_h = scr_present.height > 0 ? scr_present.height : r_config.height;
    float sx = ws_w > 0 ? (float)cto_hud_w / ws_w : 1.0f;
    float sy = ws_h > 0 ? (float)cto_hud_h / ws_h : 1.0f;
    if (cto_resizing) {
        cto_user_w = cto_drag_w + (int)((x - cto_drag_mouse_x) * sx);
        cto_user_h = cto_drag_h + (int)((y - cto_drag_mouse_y) * sy);
        cto_user_w = max(min(CTO_MIN_W, cto_hud_w), cto_user_w);
        cto_user_h = max(min(CTO_MIN_H, cto_hud_h), cto_user_h);
    } else if (cto_moving) {
        cto_user_x = cto_drag_x + (int)((x - cto_drag_mouse_x) * sx);
        cto_user_y = cto_drag_y + (int)((y - cto_drag_mouse_y) * sy);
    } else if (cto_sel_active) {
        int mx, my, fragment, glyph;
        cto_mouse_hud(&mx, &my);
        if (cto_hit_fragment(mx, my, &fragment, &glyph)) {
            cto_sel_foc_frag = fragment;
            cto_sel_foc_glyph = glyph;
        }
    }
}

bool CTO_IsActive(void)
{
    return cto_visible && (cls.key_dest & KEY_CONSOLE) && Con_TranslatorAllowed();
}

float CTO_GetScale(void)
{
    float scale = Q_clipf(cl_console_translate_scale->value, 0.5f, 3.0f);
    return 1.0f / scale;
}

void CTO_OnConsoleClosed(void)
{
    cto_save_geometry();
    cto_visible = false;
    cto_dropdown = false;
    cto_moving = cto_resizing = false;
    cto_hotkey_down = -1;
}

void CTO_OnDisconnect(void)
{
    CTO_OnConsoleClosed();
    if (!++cto_request_generation)
        ++cto_request_generation;
    cto_request_count = cto_result_count = cto_omitted_count = 0;
    cto_status = CTO_STATUS_IDLE;
    cto_error[0] = 0;
    cto_scroll = 0;
    cto_clear_selection();
    memset(&cto_cache, 0, sizeof(cto_cache));
}

void CTO_RegisterMedia(void)
{
    OW_RegisterMedia();
}

static const cmdreg_t cto_commands[] = {
    { "console_translate_toggle", CTO_Toggle_f },
    { "_console_translate_resume", CTO_Resume_f },
    { "console_translate_fixture", CTO_Fixture_f },
    { NULL }
};

void CTO_Init(void)
{
    cl_console_translate_auto = Cvar_Get("cl_console_translate_auto", "1",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_console_translate_source = Cvar_Get("cl_console_translate_source", "en",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_console_translate_alpha = Cvar_Get("cl_console_translate_alpha", "0.85",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_console_translate_scale = Cvar_Get("cl_console_translate_scale", "1",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_console_translate_fullscreen = Cvar_Get("cl_console_translate_fullscreen", "0",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_console_translate_hotkey = Cvar_Get("cl_console_translate_hotkey", "",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_console_translate_x = Cvar_Get("cl_console_translate_x", "-1000000",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_console_translate_y = Cvar_Get("cl_console_translate_y", "-1000000",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_console_translate_w = Cvar_Get("cl_console_translate_w", "0",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_console_translate_h = Cvar_Get("cl_console_translate_h", "0",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cmd_Register(cto_commands);
}

void CTO_Shutdown(void)
{
    Cmd_Deregister(cto_commands);
    CTO_OnConsoleClosed();
    memset(&cto_cache, 0, sizeof(cto_cache));
}

