/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
===========================================================================
modcfg_presets.c — Q2PRO-X 1.5 mod-config presets UI

Contract: TO-DO/active/tz_2026-08-03_q2prox_1_5_safe_legacy_migration_and_mod_config_presets.md
section 8.

Menu graph (all C-built, because every label comes from the live catalog):

    q2prox_modcfg              BaseQ2... / OpenTDM... / OpenFFA...
      q2prox_modcfg_baseq2     4 file profiles + 4 saved-settings snapshots
      q2prox_modcfg_opentdm
      q2prox_modcfg_openffa
        q2prox_modcfg_slot     load now / save / rename / set default / delete
          q2prox_modcfg_dialog compact modal: fields, confirm, error

The UI is never the authority.  Names, paths, the one-default-per-mod rule and
the atomic save all live in the pure catalog core; this file only collects the
player's input and reports what the core answered.

After any confirmed catalog mutation every open page is rebuilt in full
(Menu_Init), not merely marked for refresh, and each previous cursor position
is restored.  Thus a changed default is already visible after Esc returns from
the slot page to the target page and then to the root mod list.
===========================================================================
*/

#include "ui.h"
#include "dialog_style.h"
#include "menu_font.h"
#include "client/ru_input.h"
#include "client/video.h"
#include "client/q2prox_modcfg.h"

#define MP_NAME_MAX     Q2PX_MODCFG_NAME_SIZE
#define MP_PATH_MAX     Q2PX_MODCFG_PATH_SIZE
#define MP_LINE_BUF     320
#define MP_MAX_LINES 64

#define MP_W            520
#define MP_MARGIN        24
#define MP_X_SIZE UI_DialogCloseSize()
#define MP_BTN_W         96
#define MP_BTN_H UI_DialogButtonHeight()
#define MP_BTN_GAP       22
#define MP_BODY_TOP UI_DialogBodyTop()
#define MP_CONTENT_GAP   14
#define MP_BOTTOM_PAD    14
#define MP_FIELD_H UI_DialogFieldHeight()
#define MP_FIELD_GAP     12

static bool mp_ru(void)
{
    return CL_MenuRussianDisplayEnabled();
}

static const char *mp_result_text(q2px_modcfg_result_t result)
{
    if (!mp_ru())
        return Q2PROX_ModCfgResultName(result);

    switch (result) {
    case Q2PX_MODCFG_OK:                 return "Готово";
    case Q2PX_MODCFG_ERR_TARGET:         return "Неизвестный мод";
    case Q2PX_MODCFG_ERR_SLOT:           return "Неверный номер ячейки";
    case Q2PX_MODCFG_ERR_NAME_EMPTY:     return "Название не заполнено";
    case Q2PX_MODCFG_ERR_NAME_CHARS:     return "Название содержит недопустимые символы";
    case Q2PX_MODCFG_ERR_NAME_LONG:      return "Название слишком длинное";
    case Q2PX_MODCFG_ERR_NAME_DUPLICATE: return "В этом моде уже есть настройка с таким названием";
    case Q2PX_MODCFG_ERR_PATH_EMPTY:     return "Путь к файлу не заполнен";
    case Q2PX_MODCFG_ERR_PATH_UNSAFE:    return "Файл должен находиться внутри папки мода";
    case Q2PX_MODCFG_ERR_PATH_LONG:      return "Путь к файлу слишком длинный";
    case Q2PX_MODCFG_ERR_NOT_CONFIGURED: return "Эта ячейка пока не настроена";
    case Q2PX_MODCFG_ERR_FORMAT:         return "Файл настроек повреждён или имеет неверный формат";
    case Q2PX_MODCFG_ERR_READONLY:       return "Сохранение конфигов отключено для этого запуска";
    case Q2PX_MODCFG_ERR_STORAGE:        return "Не удалось безопасно сохранить файл настроек";
    default:                             return "Неизвестная ошибка";
    }
}

/* ------------------------------------------------------------------ */
/* Modal dialog                                                        */
/* ------------------------------------------------------------------ */

typedef enum {
    MP_DLG_NONE,
    MP_DLG_EDIT,        /* name + path, two fields                     */
    MP_DLG_SNAPSHOT_SAVE,/* name + Q2PRO-X-owned generated file        */
    MP_DLG_RENAME,      /* name only, prefilled                        */
    MP_DLG_CONFIRM_SAVE,/* an occupied slot: old vs new metadata       */
    MP_DLG_CONFIRM_DEFAULT,
    MP_DLG_CONFIRM_CLEAR_DEFAULT,
    MP_DLG_CONFIRM_DELETE,
    MP_DLG_ERROR
} mp_dlg_mode_t;

typedef enum {
    MP_FOCUS_NAME, MP_FOCUS_PATH, MP_FOCUS_OK, MP_FOCUS_CANCEL
} mp_focus_t;

typedef struct {
    vrect_t panel, close, name, path, ok, cancel;
    int body_y, body_width;
} mp_layout_t;

static menuFrameWork_t  s_dlg;
static menuField_t      s_name_field;
static menuField_t      s_path_field;
static void            *s_dlg_items[1];
static mp_dlg_mode_t    s_dlg_mode;
static mp_focus_t       s_dlg_focus;
static char             s_dlg_error[256];
static char             s_dlg_body[640];

/* What the pending action applies to. */
static q2px_modcfg_target_t s_target;
static int                  s_slot;
/* The metadata the confirm modal is about to write. */
static char             s_pending_name[MP_NAME_MAX];
static char             s_pending_path[MP_PATH_MAX];

static void MP_RebuildSlotPage(void);
static void MP_RebuildTargetPage(q2px_modcfg_target_t target);
static void MP_RebuildRootPage(void);

/* inputField_t is intentionally CP1251-backed, while the catalog owns UTF-8.
 * Keep this boundary in one place so prefill, typing, paste and validation all
 * round-trip Russian text instead of treating one encoding as the other. */
static void mp_field_replace_utf8(menuField_t *field, const char *utf8)
{
    IF_Replace(&field->field, "");
    if (utf8 && *utf8)
        IF_TextEvent(&field->field, utf8);
}

static void mp_field_to_utf8(const menuField_t *field, char *out,
                             size_t out_size)
{
    Q2PROX_Cp1251ToUtf8(field->field.text, out, out_size);
}

static q2px_modcfg_result_t mp_validate_name_field(char *out, size_t out_size)
{
    char utf8[MP_NAME_MAX * 4];

    mp_field_to_utf8(&s_name_field, utf8, sizeof(utf8));
    return Q2PROX_ModCfgValidateName(utf8, out, out_size);
}

static q2px_modcfg_result_t mp_validate_path_field(char *out, size_t out_size)
{
    char utf8[MP_PATH_MAX * 4];

    mp_field_to_utf8(&s_path_field, utf8, sizeof(utf8));
    return Q2PROX_ModCfgValidatePath(utf8, out, out_size);
}

/* ---- text helpers (same wrapping the accepted AVFX modal uses) ------ */

static int mp_utf8_seq_len(byte b)
{
    if (b < 0x80) return 1;
    if ((b & 0xE0) == 0xC0) return 2;
    if ((b & 0xF0) == 0xE0) return 3;
    if ((b & 0xF8) == 0xF0) return 4;
    return 1;
}

static const char *mp_fill_line(const char *src, int max_width, char *out)
{
    int len = 0, last_space_len = -1;
    const char *last_space_src = NULL;

    while (*src == ' ') src++;
    while (*src) {
        int n = mp_utf8_seq_len((byte)*src);
        const char *seq = src;
        char first = *src;
        if (len + n >= MP_LINE_BUF - 1) break;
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

static int mp_wrap(const char *text, int max_width, char lines[][MP_LINE_BUF])
{
    const char *p = text;
    int count = 0;

    while (*p && count < MP_MAX_LINES) {
        while (*p == ' ') p++;
        if (!*p) break;
        p = mp_fill_line(p, max_width, lines[count++]);
    }
    return count;
}

static bool mp_dlg_has_name_field(void)
{
    return s_dlg_mode == MP_DLG_EDIT ||
           s_dlg_mode == MP_DLG_SNAPSHOT_SAVE ||
           s_dlg_mode == MP_DLG_RENAME;
}

static bool mp_dlg_has_path_field(void)
{
    return s_dlg_mode == MP_DLG_EDIT;
}

static bool mp_dlg_has_cancel(void)
{
    return s_dlg_mode != MP_DLG_ERROR;
}

static void mp_layoutRaw(mp_layout_t *l)
{
    char lines[MP_MAX_LINES][MP_LINE_BUF];
    int w = min(MP_W, uis.width - 24);
    const int body_width = max(96, w - 2 * MP_MARGIN);
    const int body_lines = max(1, mp_wrap(s_dlg_body, body_width, lines));
    int next_y = MP_BODY_TOP + body_lines * UI_DialogRowHeight();

    /* Each field carries a caption drawn ONE row above its box, so the layout
     * has to reserve that row.  Without it the caption of the second field is
     * painted straight over the first field's box (PO bug, 2026-08-03). */
    const int caption_h = UI_DialogRowHeight() + 4;
    int name_y = 0, path_y = 0;
    if (mp_dlg_has_name_field()) {
        name_y = next_y + MP_CONTENT_GAP + caption_h;
        next_y = name_y + MP_FIELD_H;
    }
    if (mp_dlg_has_path_field()) {
        path_y = next_y + MP_FIELD_GAP + caption_h;
        next_y = path_y + MP_FIELD_H;
    }
    const int button_y = next_y + MP_CONTENT_GAP;
    int h = button_y + MP_BTN_H + MP_BOTTOM_PAD;

    l->panel = (vrect_t){ (uis.width - w) / 2, (uis.height - h) / 2, w, h };
    l->close = (vrect_t){ l->panel.x + w - MP_X_SIZE - 6, l->panel.y + 6,
                          MP_X_SIZE, MP_X_SIZE };
    l->body_y = l->panel.y + MP_BODY_TOP;
    l->body_width = body_width;
    l->name = (vrect_t){ l->panel.x + MP_MARGIN, l->panel.y + name_y,
                         w - 2 * MP_MARGIN, MP_FIELD_H };
    l->path = (vrect_t){ l->panel.x + MP_MARGIN, l->panel.y + path_y,
                         w - 2 * MP_MARGIN, MP_FIELD_H };

    int buttons = mp_dlg_has_cancel() ? 2 * MP_BTN_W + MP_BTN_GAP : MP_BTN_W;
    int bx = l->panel.x + (w - buttons) / 2;
    int by = l->panel.y + button_y;
    l->ok = (vrect_t){ bx, by, MP_BTN_W, MP_BTN_H };
    l->cancel = (vrect_t){ bx + MP_BTN_W + MP_BTN_GAP, by, MP_BTN_W, MP_BTN_H };
}

static void mp_layout(mp_layout_t *l)
{
    ui_dialog_fit=1;
    for(int attempt=0;attempt<24;attempt++) {
        mp_layoutRaw(l);
        if(l->panel.height<=uis.height-20) break;
        ui_dialog_fit*=.9f;
    }
}

static void mp_draw_rect(const vrect_t *r, uint32_t color)
{
    R_DrawFill32(r->x, r->y, r->width, 1, color);
    R_DrawFill32(r->x, r->y + r->height - 1, r->width, 1, color);
    R_DrawFill32(r->x, r->y, 1, r->height, color);
    R_DrawFill32(r->x + r->width - 1, r->y, 1, r->height, color);
}

static void mp_draw_button(const vrect_t *r, const char *label, bool selected)
{
    const bool hover = UI_CursorInRect(r);
    uint32_t fill = selected || hover ? MenuColors_Get(MENU_COLOR_DIALOG_SELECTED, MakeColor(42, 92, 118, 240))
                                      : MenuColors_Get(MENU_COLOR_DIALOG_BUTTON, MakeColor(30, 54, 70, 230));
    uint32_t rim = selected ? MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(205, 235, 255, 255))
                 : hover ? MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(145, 195, 225, 240))
                         : MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(85, 125, 150, 220));

    R_DrawFill32(r->x, r->y, r->width, r->height, fill);
    mp_draw_rect(r, rim);
    R_SetColor(MenuColors_Get((selected || hover) ? MENU_COLOR_DIALOG_SELECTED_TEXT : MENU_COLOR_DIALOG_BUTTON_TEXT, MakeColor(238, 247, 255, 255)));
    UI_DialogButtonText(r, label);
    R_ClearColor();
}

static int mp_field_substring_width(const char *text, size_t begin, size_t end)
{
    char bytes[MP_NAME_MAX * 2];
    char utf8[MP_NAME_MAX * 8];
    size_t len = strlen(text ? text : "");

    begin = min(begin, len);
    end = min(max(end, begin), len);
    size_t count = min(end - begin, sizeof(bytes) - 1);
    memcpy(bytes, text + begin, count);
    bytes[count] = '\0';
    Q2PROX_Cp1251ToUtf8(bytes, utf8, sizeof(utf8));
    return UI_DialogTextWidth(utf8);
}

static size_t mp_field_visible_start(const inputField_t *field, int available)
{
    size_t len = strlen(field->text);
    size_t cursor = min(field->cursorPos, len);
    size_t start = 0;

    while (start < cursor &&
           mp_field_substring_width(field->text, start, cursor) > available)
        start++;
    return start;
}

static size_t mp_field_cursor_from_x(const inputField_t *field, int pixel_x,
                                     int available)
{
    size_t len = strlen(field->text);
    size_t start = mp_field_visible_start(field, available);
    int previous = 0;

    if (pixel_x <= 0)
        return start;
    for (size_t pos = start + 1; pos <= len; pos++) {
        int current = mp_field_substring_width(field->text, start, pos);
        if (pixel_x < (previous + current) / 2)
            return pos - 1;
        previous = current;
    }
    return len;
}

static void mp_draw_field(const vrect_t *rect, menuField_t *mf,
                          const char *label, bool focused)
{
    const int pad = 7;
    const int available = max(1, rect->width - 2 * pad);
    size_t len = strlen(mf->field.text);
    size_t cursor = min(mf->field.cursorPos, len);
    size_t start = mp_field_visible_start(&mf->field, available);
    char utf8[MP_NAME_MAX * 8];

    /* The caption sits in the row the layout reserved above the box. */
    R_SetColor(MenuColors_Get(MENU_COLOR_DIALOG_TEXT, MakeColor(160, 182, 200, 255)));
    UI_DialogText(rect->x, rect->y - UI_DialogRowHeight() - 4, UI_LEFT, label);
    R_ClearColor();

    R_DrawFill32(rect->x, rect->y, rect->width, rect->height,
                 MenuColors_Get(MENU_COLOR_DIALOG_FIELD, MakeColor(7, 11, 16, 245)));
    mp_draw_rect(rect, focused ? MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(170, 220, 250, 255))
                               : MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(75, 115, 140, 220)));

    Q2PROX_Cp1251ToUtf8(mf->field.text + start, utf8, sizeof(utf8));
    clipRect_t clip = {
        .left = rect->x + pad,
        .right = rect->x + rect->width - pad - 1,
        .top = rect->y + 1,
        .bottom = rect->y + rect->height - 2,
    };
    int text_y = rect->y + (rect->height - UI_DialogRowHeight()) / 2;
    R_SetClipRect(&clip);
    R_SetColor(MenuColors_Get(MENU_COLOR_DIALOG_FIELD_TEXT, MakeColor(235, 248, 255, 255)));
    UI_DialogText(rect->x + pad, text_y, UI_LEFT, utf8);
    if (focused && ((uis.realtime >> 8) & 1)) {
        int cursor_x = rect->x + pad +
            mp_field_substring_width(mf->field.text, start, cursor);
        R_DrawFill32(cursor_x, text_y, 1, UI_DialogRowHeight(),
                     MenuColors_Get(MENU_COLOR_DIALOG_FIELD_TEXT, MakeColor(220, 245, 255, 255)));
    }
    R_ClearColor();
    R_SetClipRect(NULL);
}

static const char *mp_dlg_title(void)
{
    bool ru = mp_ru();

    switch (s_dlg_mode) {
    case MP_DLG_EDIT:
        return ru ? "Настройка конфига" : "Configure preset";
    case MP_DLG_SNAPSHOT_SAVE:
        return ru ? "Сохранить настройки" : "Save settings";
    case MP_DLG_RENAME:
        return ru ? "Переименовать" : "Rename";
    case MP_DLG_CONFIRM_SAVE:
        return ru ? "Заменить настройку?" : "Replace this preset?";
    case MP_DLG_CONFIRM_DEFAULT:
        return ru ? "Конфиг по умолчанию" : "Default config";
    case MP_DLG_CONFIRM_CLEAR_DEFAULT:
        return ru ? "Отключить автозагрузку?" : "Disable automatic loading?";
    case MP_DLG_CONFIRM_DELETE:
        return ru ? "Удалить настройку?" : "Delete this preset?";
    case MP_DLG_ERROR:
        return ru ? "Не получилось" : "That did not work";
    default:
        return "";
    }
}

static menuSound_t mp_dlg_activate_ok(void);

static void mp_dlg_set_focus(mp_focus_t focus)
{
    s_dlg_focus = focus;
    s_name_field.generic.flags &= ~QMF_HASFOCUS;
    s_path_field.generic.flags &= ~QMF_HASFOCUS;

    if (focus == MP_FOCUS_NAME && mp_dlg_has_name_field()) {
        s_name_field.generic.flags |= QMF_HASFOCUS;
        s_dlg_items[0] = &s_name_field;
        s_dlg.nitems = 1;
    } else if (focus == MP_FOCUS_PATH && mp_dlg_has_path_field()) {
        s_path_field.generic.flags |= QMF_HASFOCUS;
        s_dlg_items[0] = &s_path_field;
        s_dlg.nitems = 1;
    } else {
        s_dlg.nitems = 0;
    }
    s_dlg.items = s_dlg_items;
}

static void mp_dlg_open(mp_dlg_mode_t mode, const char *body,
                        const char *name_initial, const char *path_initial)
{
    s_dlg_mode = mode;
    s_dlg_error[0] = '\0';
    Q_strlcpy(s_dlg_body, body ? body : "", sizeof(s_dlg_body));

    IF_Init(&s_name_field.field, 40, MP_NAME_MAX - 1);
    mp_field_replace_utf8(&s_name_field, name_initial);
    IF_Init(&s_path_field.field, 40, MP_PATH_MAX - 1);
    mp_field_replace_utf8(&s_path_field, path_initial);

    mp_dlg_set_focus(mp_dlg_has_name_field() ? MP_FOCUS_NAME : MP_FOCUS_OK);
    UI_PushMenu(&s_dlg);
}

/* Replace the CURRENT modal's contents without stacking a second one: an
 * error must leave the modal open and focus the field that was wrong. */
static void mp_dlg_set_mode(mp_dlg_mode_t mode, const char *body,
                            mp_focus_t focus)
{
    s_dlg_mode = mode;
    Q_strlcpy(s_dlg_body, body ? body : "", sizeof(s_dlg_body));
    mp_dlg_set_focus(focus);
}

static void mp_dlg_draw(menuFrameWork_t *self)
{
    mp_layout_t l;
    char lines[MP_MAX_LINES][MP_LINE_BUF];
    bool ru = mp_ru();

    (void)self;
    if (uis.menuDepth >= 2) {
        menuFrameWork_t *parent = uis.layers[uis.menuDepth - 2];
        if (parent->draw) parent->draw(parent); else Menu_Draw(parent);
    }
    R_ClearColor();
    R_DrawFill32(0, 0, uis.width, uis.height, MakeColor(0, 0, 0, 155));

    mp_layout(&l);
    s_name_field.generic.rect = l.name;
    s_path_field.generic.rect = l.path;

    R_DrawFill32(l.panel.x, l.panel.y, l.panel.width, l.panel.height,
                 MenuColors_Get(MENU_COLOR_DIALOG_PANEL, MakeColor(17, 22, 29, 244)));
    R_DrawFill32(l.panel.x, l.panel.y, l.panel.width, 2,
                 MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(120, 205, 245, 255)));
    mp_draw_rect(&l.panel, MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(70, 125, 165, 235)));

    R_SetColor(MenuColors_Get(MENU_COLOR_DIALOG_TITLE, MakeColor(238, 247, 255, 255)));
    UI_DialogTitle(l.panel.x + l.panel.width / 2, l.panel.y + 15, UI_CENTER, mp_dlg_title(), l.panel.width - 2 * (MP_X_SIZE + 12));
    R_ClearColor();

    int count = mp_wrap(s_dlg_body, l.body_width, lines);
    R_SetColor(s_dlg_error[0] ? MenuColors_Get(MENU_COLOR_DIALOG_ERROR, MakeColor(255, 185, 150, 255))
                              : MenuColors_Get(MENU_COLOR_DIALOG_TEXT, MakeColor(200, 218, 232, 255)));
    for (int i = 0; i < count; i++)
        UI_DialogText(l.panel.x + l.panel.width / 2,
                        l.body_y + i * UI_DialogRowHeight(), UI_CENTER, lines[i]);
    R_ClearColor();

    if (mp_dlg_has_name_field())
        mp_draw_field(&l.name, &s_name_field, ru ? "Название" : "Name",
                      s_dlg_focus == MP_FOCUS_NAME);
    if (mp_dlg_has_path_field())
        mp_draw_field(&l.path, &s_path_field,
                      ru ? "Файл внутри мода" : "File inside the mod",
                      s_dlg_focus == MP_FOCUS_PATH);

    mp_draw_button(&l.ok, s_dlg_mode == MP_DLG_ERROR ? "OK"
                        : (ru ? "Готово" : "Apply"),
                   s_dlg_focus == MP_FOCUS_OK);
    if (mp_dlg_has_cancel())
        mp_draw_button(&l.cancel, ru ? "Отмена" : "Cancel",
                       s_dlg_focus == MP_FOCUS_CANCEL);

    bool hx = UI_CursorInRect(&l.close);
    R_DrawFill32(l.close.x, l.close.y, l.close.width, l.close.height,
                 hx ? MenuColors_Get(MENU_COLOR_DIALOG_SELECTED, MakeColor(132, 55, 60, 240)) : MenuColors_Get(MENU_COLOR_DIALOG_BUTTON, MakeColor(58, 39, 44, 230)));
    mp_draw_rect(&l.close, hx ? MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(240, 175, 175, 255))
                              : MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(120, 95, 105, 220)));
    R_SetColor(MenuColors_Get(MENU_COLOR_DIALOG_BUTTON_TEXT, MakeColor(245, 225, 225, 255)));
    UI_DialogButtonText(&l.close, "X");
    R_ClearColor();
}

static bool mp_paste_clipboard(menuField_t *mf)
{
    char *clipboard;
    bool pasted;

    if (!vid || !vid->get_clipboard_data)
        return false;
    clipboard = vid->get_clipboard_data();
    if (!clipboard)
        return false;
    pasted = IF_TextEvent(&mf->field, clipboard);
    Z_Free(clipboard);
    return pasted;
}

static menuField_t *mp_focused_field(void)
{
    if (s_dlg_focus == MP_FOCUS_NAME && mp_dlg_has_name_field())
        return &s_name_field;
    if (s_dlg_focus == MP_FOCUS_PATH && mp_dlg_has_path_field())
        return &s_path_field;
    return NULL;
}

/* Tab / arrows walk the whole modal: fields first, then the buttons. */
static void mp_dlg_focus_next(int dir)
{
    mp_focus_t order[4];
    int n = 0, at = 0;

    if (mp_dlg_has_name_field()) order[n++] = MP_FOCUS_NAME;
    if (mp_dlg_has_path_field()) order[n++] = MP_FOCUS_PATH;
    order[n++] = MP_FOCUS_OK;
    if (mp_dlg_has_cancel()) order[n++] = MP_FOCUS_CANCEL;

    for (int i = 0; i < n; i++)
        if (order[i] == s_dlg_focus) at = i;
    at = (at + dir + n) % n;
    mp_dlg_set_focus(order[at]);
}

static menuSound_t mp_dlg_keydown(menuFrameWork_t *self, int key)
{
    menuField_t *mf;

    (void)self;
    if (key == K_ESCAPE || key == K_MOUSE2) {
        UI_PopMenu();
        return QMS_OUT;
    }

    mf = mp_focused_field();
    if (mf && (((key == 'v' || key == 'V') && Key_IsDown(K_CTRL)) ||
               (key == K_INS && Key_IsDown(K_SHIFT))))
        return mp_paste_clipboard(mf) ? QMS_SILENT : QMS_BEEP;

    if (key == K_TAB || key == K_DOWNARROW || key == K_KP_DOWNARROW) {
        mp_dlg_focus_next(1);
        return QMS_MOVE;
    }
    if (key == K_UPARROW || key == K_KP_UPARROW) {
        mp_dlg_focus_next(-1);
        return QMS_MOVE;
    }
    if ((key == K_LEFTARROW || key == K_KP_LEFTARROW ||
         key == K_RIGHTARROW || key == K_KP_RIGHTARROW) && !mf) {
        if (mp_dlg_has_cancel())
            mp_dlg_set_focus(s_dlg_focus == MP_FOCUS_OK ? MP_FOCUS_CANCEL
                                                        : MP_FOCUS_OK);
        return QMS_MOVE;
    }
    if (key == K_ENTER || key == K_KP_ENTER) {
        if (s_dlg_focus == MP_FOCUS_CANCEL) {
            UI_PopMenu();
            return QMS_OUT;
        }
        return mp_dlg_activate_ok();
    }
    if (key == K_MOUSE1) {
        mp_layout_t l;
        mp_layout(&l);
        if (UI_CursorInRect(&l.close) ||
            (mp_dlg_has_cancel() && UI_CursorInRect(&l.cancel))) {
            UI_PopMenu();
            return QMS_OUT;
        }
        if (UI_CursorInRect(&l.ok)) {
            mp_dlg_set_focus(MP_FOCUS_OK);
            return mp_dlg_activate_ok();
        }
        if (mp_dlg_has_name_field() && UI_CursorInRect(&l.name)) {
            mp_dlg_set_focus(MP_FOCUS_NAME);
            s_name_field.field.cursorPos = mp_field_cursor_from_x(
                &s_name_field.field, uis.mouseCoords[0] - l.name.x - 7,
                l.name.width - 14);
            return QMS_IN;
        }
        if (mp_dlg_has_path_field() && UI_CursorInRect(&l.path)) {
            mp_dlg_set_focus(MP_FOCUS_PATH);
            s_path_field.field.cursorPos = mp_field_cursor_from_x(
                &s_path_field.field, uis.mouseCoords[0] - l.path.x - 7,
                l.path.width - 14);
            return QMS_IN;
        }
        return QMS_SILENT;
    }
    return QMS_NOTHANDLED;
}

static void mp_dlg_pop(menuFrameWork_t *self)
{
    (void)self;
    s_dlg_mode = MP_DLG_NONE;
    s_dlg.nitems = 0;
}

static void mp_dlg_size(menuFrameWork_t *self) { (void)self; }

/* ------------------------------------------------------------------ */
/* Actions the modal commits                                           */
/* ------------------------------------------------------------------ */

static void mp_report_error(q2px_modcfg_result_t result, const char *reason)
{
    char body[512];
    bool ru = mp_ru();
    const char *detail = ru ? mp_result_text(result) : reason;

    Q_snprintf(body, sizeof(body), "%s%s",
               ru ? "Изменение не применено: " : "Nothing was changed: ",
               detail ? detail : (ru ? "неизвестная ошибка" : "unknown error"));
    Q_strlcpy(s_dlg_error, body, sizeof(s_dlg_error));
    mp_dlg_set_mode(MP_DLG_ERROR, body, MP_FOCUS_OK);
}

/* Rebuild the full open ancestry after a mutation.  UI_PopMenu returns to the
 * existing framework instances and does not invoke their push callbacks again,
 * so leaving the root untouched would keep its default-profile summary stale
 * after Slot -> Target -> Root navigation with Esc. */
static void mp_after_mutation(void)
{
    MP_RebuildRootPage();
    MP_RebuildTargetPage(s_target);
    MP_RebuildSlotPage();
}

static menuSound_t mp_commit_save(void)
{
    const char *reason = NULL;
    q2px_modcfg_result_t r;

    if (Q2PROX_ModCfgIsSnapshotSlot(s_slot))
        r = Q2PROX_ModCfg_SaveSnapshot(s_target, s_slot, s_pending_name,
                                       &reason);
    else
        r = Q2PROX_ModCfg_SaveSlot(s_target, s_slot, s_pending_name,
                                   s_pending_path, &reason);
    if (r != Q2PX_MODCFG_OK) {
        mp_report_error(r, reason);
        return QMS_BEEP;
    }
    mp_after_mutation();
    UI_PopMenu();
    return QMS_IN;
}

static menuSound_t mp_dlg_activate_ok(void)
{
    const char *reason = NULL;
    bool ru = mp_ru();

    switch (s_dlg_mode) {
    case MP_DLG_ERROR:
        UI_PopMenu();
        return QMS_OUT;

    case MP_DLG_EDIT: {
        const q2px_modcfg_catalog_t *cat = Q2PROX_ModCfg_Catalog();
        const q2px_modcfg_slot_t *sl = &cat->targets[s_target].slots[s_slot - 1];
        char name[MP_NAME_MAX], path[MP_PATH_MAX];

        /* The core validates; the UI only reports.  A rejected name or path
         * leaves the modal open with the offending field focused. */
        q2px_modcfg_result_t rn = mp_validate_name_field(name, sizeof(name));
        if (rn != Q2PX_MODCFG_OK) {
            Q_strlcpy(s_dlg_error, mp_result_text(rn),
                      sizeof(s_dlg_error));
            mp_dlg_set_mode(MP_DLG_EDIT, mp_result_text(rn),
                            MP_FOCUS_NAME);
            return QMS_BEEP;
        }
        q2px_modcfg_result_t rp = mp_validate_path_field(path, sizeof(path));
        if (rp != Q2PX_MODCFG_OK) {
            Q_strlcpy(s_dlg_error, mp_result_text(rp),
                      sizeof(s_dlg_error));
            mp_dlg_set_mode(MP_DLG_EDIT, mp_result_text(rp),
                            MP_FOCUS_PATH);
            return QMS_BEEP;
        }
        Q_strlcpy(s_pending_name, name, sizeof(s_pending_name));
        Q_strlcpy(s_pending_path, path, sizeof(s_pending_path));

        /* An occupied slot is only ever replaced after the player has seen
         * BOTH the old and the new metadata.  Another slot is never touched
         * because the slot number is the identity here, not the name. */
        if (sl->configured &&
            (strcmp(sl->name, name) || strcmp(sl->path, path))) {
            char body[512];
            Q_snprintf(body, sizeof(body), ru
                ? "Сейчас в этой ячейке «%s» (%s). Заменить на «%s» (%s)?"
                : "This slot currently holds \"%s\" (%s). Replace it with \"%s\" (%s)?",
                sl->name, sl->path, name, path);
            mp_dlg_set_mode(MP_DLG_CONFIRM_SAVE, body, MP_FOCUS_OK);
            s_dlg_error[0] = '\0';
            return QMS_IN;
        }
        return mp_commit_save();
    }

    case MP_DLG_CONFIRM_SAVE:
        return mp_commit_save();

    case MP_DLG_SNAPSHOT_SAVE: {
        const q2px_modcfg_catalog_t *cat = Q2PROX_ModCfg_Catalog();
        const q2px_modcfg_slot_t *sl = &cat->targets[s_target].slots[s_slot - 1];
        char name[MP_NAME_MAX];
        q2px_modcfg_result_t rn = mp_validate_name_field(name, sizeof(name));
        if (rn != Q2PX_MODCFG_OK) {
            Q_strlcpy(s_dlg_error, mp_result_text(rn),
                      sizeof(s_dlg_error));
            mp_dlg_set_mode(MP_DLG_SNAPSHOT_SAVE,
                            mp_result_text(rn), MP_FOCUS_NAME);
            return QMS_BEEP;
        }
        Q_strlcpy(s_pending_name, name, sizeof(s_pending_name));
        Q_strlcpy(s_pending_path, Q2PROX_ModCfgSnapshotPath(s_slot),
                  sizeof(s_pending_path));
        if (sl->configured) {
            char body[512];
            Q_snprintf(body, sizeof(body), ru
                ? "Перезаписать сохранённые настройки «%s» текущими настройками %s? Предыдущая версия останется в резервной копии."
                : "Replace saved settings \"%s\" with the current %s settings? The previous version remains in a backup.",
                sl->name, Q2PROX_ModCfgTargetName(s_target));
            mp_dlg_set_mode(MP_DLG_CONFIRM_SAVE, body, MP_FOCUS_OK);
            s_dlg_error[0] = 0;
            return QMS_IN;
        }
        return mp_commit_save();
    }

    case MP_DLG_RENAME: {
        char name[MP_NAME_MAX];
        q2px_modcfg_result_t rn = mp_validate_name_field(name, sizeof(name));
        if (rn != Q2PX_MODCFG_OK) {
            Q_strlcpy(s_dlg_error, mp_result_text(rn),
                      sizeof(s_dlg_error));
            mp_dlg_set_mode(MP_DLG_RENAME, mp_result_text(rn),
                            MP_FOCUS_NAME);
            return QMS_BEEP;
        }
        q2px_modcfg_result_t r = Q2PROX_ModCfg_RenameSlot(s_target, s_slot,
                                                          name, &reason);
        if (r != Q2PX_MODCFG_OK) {
            mp_report_error(r, reason);
            return QMS_BEEP;
        }
        mp_after_mutation();
        UI_PopMenu();
        return QMS_IN;
    }

    case MP_DLG_CONFIRM_DEFAULT: {
        q2px_modcfg_result_t r = Q2PROX_ModCfg_SetDefault(s_target, s_slot,
                                                          &reason);
        if (r != Q2PX_MODCFG_OK) {
            mp_report_error(r, reason);
            return QMS_BEEP;
        }
        mp_after_mutation();
        UI_PopMenu();
        return QMS_IN;
    }

    case MP_DLG_CONFIRM_CLEAR_DEFAULT: {
        q2px_modcfg_result_t r = Q2PROX_ModCfg_SetDefault(s_target, 0,
                                                          &reason);
        if (r != Q2PX_MODCFG_OK) {
            mp_report_error(r, reason);
            return QMS_BEEP;
        }
        mp_after_mutation();
        UI_PopMenu();
        return QMS_IN;
    }

    case MP_DLG_CONFIRM_DELETE: {
        q2px_modcfg_result_t r = Q2PROX_ModCfg_ClearSlot(s_target, s_slot,
                                                         &reason);
        if (r != Q2PX_MODCFG_OK) {
            mp_report_error(r, reason);
            return QMS_BEEP;
        }
        mp_after_mutation();
        UI_PopMenu();
        return QMS_IN;
    }

    default:
        UI_PopMenu();
        return QMS_OUT;
    }
}

/* ------------------------------------------------------------------ */
/* Slot page                                                           */
/* ------------------------------------------------------------------ */

typedef enum {
    MP_ACT_LOAD = 1, MP_ACT_SAVE, MP_ACT_RENAME, MP_ACT_DEFAULT,
    MP_ACT_CLEAR_DEFAULT, MP_ACT_DELETE
} mp_action_t;

static menuFrameWork_t s_slot_menu;

static void mp_free_items(menuFrameWork_t *menu)
{
    for (int i = 0; i < menu->nitems; i++) {
        menuCommon_t *item = menu->items[i];
        if (!item)
            continue;
        Z_Free(item->name);
        Z_Free(item->status);
        Z_Free(item->status_ru);
        if (item->type == MTYPE_ACTION)
            Z_Free(((menuAction_t *)item)->cmd);
        Z_Free(item);
    }
    Z_Free(menu->items);
    menu->items = NULL;
    menu->nitems = 0;
}

static menuSound_t mp_slot_activate(menuCommon_t *self);

static void mp_add_action_hint(menuFrameWork_t *menu, const char *label, int id,
                               menuSound_t (*activate)(menuCommon_t *),
                               const char *status_en, const char *status_ru)
{
    menuAction_t *a = UI_Mallocz(sizeof(*a));

    a->generic.type     = MTYPE_ACTION;
    a->generic.name     = UI_CopyString(label);
    a->generic.id       = id;
    a->generic.activate = activate;
    a->generic.uiFlags  = UI_CENTER;
    if (status_en)
        a->generic.status = UI_CopyString(status_en);
    if (status_ru)
        a->generic.status_ru = UI_CopyString(status_ru);
    Menu_AddItem(menu, a);
}

/*
 * Section header and spacer, exactly the widgets the script menus use, so a
 * C-built page reads like the rest of the game instead of like a bare list.
 * A caption is ALWAYS a section header or a spacer — never a stray centred
 * MTYPE_STATIC row, which sits on a different axis than the action rows and
 * looks skewed next to them (PO bug, 2026-08-03).
 */
static void mp_add_section(menuFrameWork_t *menu, const char *label)
{
    menuSeparator_t *s = UI_Mallocz(sizeof(*s));

    s->generic.type  = MTYPE_SEPARATOR;
    s->generic.name  = UI_CopyString(label);
    s->generic.flags = QMF_SECTION_HEADER;
    Menu_AddItem(menu, s);
}

static void mp_add_section_id(menuFrameWork_t *menu, const char *label, int id)
{
    menuSeparator_t *s = UI_Mallocz(sizeof(*s));
    s->generic.type  = MTYPE_SEPARATOR;
    s->generic.name  = UI_CopyString(label);
    s->generic.flags = QMF_SECTION_HEADER;
    s->generic.id    = id;
    Menu_AddItem(menu, s);
}

static void mp_add_blank(menuFrameWork_t *menu)
{
    menuSeparator_t *s = UI_Mallocz(sizeof(*s));

    s->generic.type = MTYPE_SEPARATOR;
    Menu_AddItem(menu, s);
}

static void MP_BuildSlotPage(void)
{
    const q2px_modcfg_catalog_t *cat = Q2PROX_ModCfg_Catalog();
    const q2px_modcfg_target_state_t *ts = &cat->targets[s_target];
    const q2px_modcfg_slot_t *sl = &ts->slots[s_slot - 1];
    q2px_modcfg_target_t current;
    bool ru = mp_ru();
    bool active_mod = Q2PROX_ModCfg_CurrentTarget(&current) && current == s_target;
    bool snapshot = Q2PROX_ModCfgIsSnapshotSlot(s_slot);
    int display_slot = snapshot ? Q2PROX_ModCfgSnapshotIndex(s_slot) : s_slot;
    char line[320];

    mp_free_items(&s_slot_menu);

    /* What this slot IS — one section, whose header carries the whole state,
     * so there is no second text axis to misalign against. */
    if (sl->configured) {
        const char *why = NULL;
        bool exists = Q2PROX_ModCfg_SlotFileExists(s_target, s_slot, &why);

        Q_snprintf(line, sizeof(line), "%d. %s", display_slot, sl->name);
        mp_add_section(&s_slot_menu, line);
        if (snapshot)
            Q_snprintf(line, sizeof(line), "%s",
                       ru ? "Снимок текущих настроек хранится автоматически"
                          : "The current-settings snapshot is stored automatically");
        else
            Q_snprintf(line, sizeof(line), "%s/%s",
                       Q2PROX_ModCfgTargetName(s_target), sl->path);
        mp_add_section(&s_slot_menu, line);
        if (ts->default_slot == s_slot)
            mp_add_section(&s_slot_menu,
                           ru ? "Загружается автоматически при входе в мод"
                              : "Applied automatically when you enter this mod");
        if (!exists) {
            Q_snprintf(line, sizeof(line), "%s%s",
                       ru ? "Файл не найден: " : "File not found: ",
                       why ? why : "");
            mp_add_section(&s_slot_menu, line);
        }
    } else {
        Q_snprintf(line, sizeof(line), "%d. %s", display_slot,
                   ru ? Q2PROX_ModCfgEmptySlotNameRU(s_slot)
                      : Q2PROX_ModCfgEmptySlotNameEN(s_slot));
        mp_add_section(&s_slot_menu, line);
        mp_add_section(&s_slot_menu, ru ? "Ячейка пока не настроена"
                                        : "This slot is not set up yet");
    }

    mp_add_blank(&s_slot_menu);

    if (sl->configured && active_mod)
        mp_add_action_hint(&s_slot_menu, ru ? "Загрузить сейчас" : "Load now",
                           MP_ACT_LOAD, mp_slot_activate,
                           "Apply this profile to the running game now. Saved Q2PRO-X configs are not overwritten by the profile itself.",
                           "Применяет этот профиль к запущенной игре. Сам профиль не перезаписывает сохранённые конфиги Q2PRO-X.");
    if (!snapshot) {
        mp_add_action_hint(&s_slot_menu,
                           sl->configured ? (ru ? "Изменить название и файл"
                                                : "Change the name and file")
                                          : (ru ? "Настроить" : "Set it up"),
                           MP_ACT_SAVE, mp_slot_activate,
                           "Choose a display name and a cfg path relative to this mod. The file must already exist.",
                           "Задаёт понятное имя и путь к cfg относительно этого мода. Файл уже должен существовать.");
    } else if (active_mod) {
        mp_add_action_hint(&s_slot_menu,
                           sl->configured ? (ru ? "Обновить текущими настройками"
                                                : "Update from current settings")
                                          : (ru ? "Сохранить текущие настройки"
                                                : "Save current settings"),
                           MP_ACT_SAVE, mp_slot_activate,
                           "Save the effective settings and bindings of the current mod into this Q2PRO-X-owned profile.",
                           "Сохраняет текущие настройки и привязки этого мода в профиль, которым управляет Q2PRO-X.");
    } else {
        mp_add_section(&s_slot_menu,
                       ru ? "Чтобы сохранить снимок, сначала войди в этот мод"
                          : "Enter this mod before saving a snapshot");
    }
    if (sl->configured) {
        mp_add_action_hint(&s_slot_menu, ru ? "Переименовать" : "Rename",
                           MP_ACT_RENAME, mp_slot_activate,
                           "Change only the display name of this profile.",
                           "Меняет только отображаемое имя этого профиля.");
        if (ts->default_slot != s_slot) {
            mp_add_action_hint(&s_slot_menu,
                               ru ? "Сделать профилем по умолчанию"
                                  : "Make it the default profile",
                               MP_ACT_DEFAULT, mp_slot_activate,
                               "Apply this profile automatically whenever you enter this mod.",
                               "Автоматически применяет этот профиль при каждом входе в данный мод.");
        } else {
            mp_add_action_hint(&s_slot_menu,
                               ru ? "Не загружать автоматически"
                                  : "Do not load automatically",
                               MP_ACT_CLEAR_DEFAULT, mp_slot_activate,
                               "Keep this profile for manual use, but stop applying it automatically when entering the mod.",
                               "Оставляет профиль для ручной загрузки, но больше не применяет его автоматически при входе в мод.");
        }
        mp_add_blank(&s_slot_menu);
        mp_add_action_hint(&s_slot_menu, ru ? "Удалить профиль" : "Delete profile",
                           MP_ACT_DELETE, mp_slot_activate,
                           snapshot
                             ? "Delete this settings profile and its Q2PRO-X-owned snapshot file."
                             : "Remove this profile from the menu. The player-owned cfg file stays on disk.",
                           snapshot
                             ? "Удаляет профиль и принадлежащий Q2PRO-X файл снимка настроек."
                             : "Убирает профиль из меню. Пользовательский cfg-файл остаётся на диске.");
    }

    Menu_Init(&s_slot_menu);
}

/* Rebuild in full and put the cursor back where it was, so a confirmed
 * change is visible immediately without leaving the page. */
static void MP_RebuildSlotPage(void)
{
    int focused = -1;

    for (int i = 0; i < s_slot_menu.nitems; i++) {
        menuCommon_t *item = s_slot_menu.items[i];
        if (item && (item->flags & QMF_HASFOCUS))
            focused = item->id;
    }
    MP_BuildSlotPage();
    if (focused > 0) {
        for (int i = 0; i < s_slot_menu.nitems; i++) {
            menuCommon_t *item = s_slot_menu.items[i];
            if (item && item->id == focused && UI_IsItemSelectable(item)) {
                Menu_SetFocus(item);
                break;
            }
        }
    }
}

static menuSound_t mp_slot_activate(menuCommon_t *self)
{
    const q2px_modcfg_catalog_t *cat = Q2PROX_ModCfg_Catalog();
    const q2px_modcfg_target_state_t *ts = &cat->targets[s_target];
    const q2px_modcfg_slot_t *sl = &ts->slots[s_slot - 1];
    const char *reason = NULL;
    bool ru = mp_ru();
    char body[512];

    switch (self->id) {
    case MP_ACT_LOAD: {
        q2px_modcfg_result_t r = Q2PROX_ModCfg_LoadSlot(s_target, s_slot,
                                                        &reason);
        if (r != Q2PX_MODCFG_OK) {
            Q_snprintf(body, sizeof(body), "%s%s",
                       ru ? "Конфиг не загружен: " : "The config was not loaded: ",
                       reason ? reason : "");
            Q_strlcpy(s_dlg_error, body, sizeof(s_dlg_error));
            mp_dlg_open(MP_DLG_ERROR, body, NULL, NULL);
            return QMS_BEEP;
        }
        return QMS_IN;
    }

    case MP_ACT_SAVE:
        if (Q2PROX_ModCfgIsSnapshotSlot(s_slot)) {
            const char *prefill = sl->configured ? sl->name
                : (ru ? Q2PROX_ModCfgEmptySlotNameRU(s_slot)
                      : Q2PROX_ModCfgEmptySlotNameEN(s_slot));
            Q_snprintf(body, sizeof(body), ru
                ? "Сохранить видимые сейчас настройки %s в эту ячейку. Путь и безопасную запись Q2PRO-X выберет сам."
                : "Save the currently effective %s settings in this slot. Q2PRO-X owns the path and safe write.",
                Q2PROX_ModCfgTargetName(s_target));
            mp_dlg_open(MP_DLG_SNAPSHOT_SAVE, body, prefill, NULL);
            return QMS_IN;
        }
        Q_snprintf(body, sizeof(body), ru
            ? "Название видно только тебе. Путь — файл внутри папки мода %s, например duel.cfg или configs/duel.cfg."
            : "The name is only for you. The path is a file inside the %s folder, for example duel.cfg or configs/duel.cfg.",
            Q2PROX_ModCfgTargetName(s_target));
        mp_dlg_open(MP_DLG_EDIT, body,
                    sl->configured ? sl->name : "",
                    sl->configured ? sl->path : "");
        return QMS_IN;

    case MP_ACT_RENAME:
        Q_snprintf(body, sizeof(body), ru
            ? "Новое название для «%s» (%s)."
            : "A new name for \"%s\" (%s).", sl->name, sl->path);
        /* Prefilled with the CURRENT name, as the contract requires. */
        mp_dlg_open(MP_DLG_RENAME, body, sl->name, NULL);
        return QMS_IN;

    case MP_ACT_DEFAULT:
        if (ts->default_slot) {
            const q2px_modcfg_slot_t *old = &ts->slots[ts->default_slot - 1];
            Q_snprintf(body, sizeof(body), ru
                ? "Сейчас для %s по умолчанию выбран «%s» (%s). Заменить его на «%s» (%s)?"
                : "The current default for %s is \"%s\" (%s). Replace it with \"%s\" (%s)?",
                Q2PROX_ModCfgTargetName(s_target), old->name, old->path,
                sl->name, sl->path);
        } else {
            Q_snprintf(body, sizeof(body), ru
                ? "Сделать «%s» (%s) конфигом %s по умолчанию?"
                : "Make \"%s\" (%s) the default config for %s?",
                sl->name, sl->path, Q2PROX_ModCfgTargetName(s_target));
        }
        mp_dlg_open(MP_DLG_CONFIRM_DEFAULT, body, NULL, NULL);
        return QMS_IN;

    case MP_ACT_CLEAR_DEFAULT:
        Q_snprintf(body, sizeof(body), ru
            ? "Больше не загружать «%s» автоматически при входе в %s? Профиль и его файл останутся на месте. Уже применённые настройки текущего сеанса не изменятся."
            : "Stop loading \"%s\" automatically when entering %s? The profile and its file will remain available. Settings already applied in the current session will not change.",
            sl->name, Q2PROX_ModCfgTargetName(s_target));
        mp_dlg_open(MP_DLG_CONFIRM_CLEAR_DEFAULT, body, NULL, NULL);
        return QMS_IN;

    case MP_ACT_DELETE:
        if (ts->default_slot == s_slot) {
            Q_snprintf(body, sizeof(body), ru
                ? "Удалить «%s» (%s)? Это конфиг по умолчанию — после удаления автоматическая загрузка для %s будет выключена."
                : "Delete \"%s\" (%s)?  It is the default, so automatic loading for %s will be switched off.",
                sl->name, sl->path, Q2PROX_ModCfgTargetName(s_target));
        } else {
            if (Q2PROX_ModCfgIsSnapshotSlot(s_slot))
                Q_snprintf(body, sizeof(body), ru
                    ? "Удалить сохранённые настройки «%s»? Файл снимка также будет удалён."
                    : "Delete saved settings \"%s\"? The snapshot file will be removed too.",
                    sl->name);
            else
                Q_snprintf(body, sizeof(body), ru
                    ? "Удалить «%s» (%s)? Сам файл конфига останется на диске."
                    : "Delete \"%s\" (%s)? The config file itself stays on disk.",
                    sl->name, sl->path);
        }
        mp_dlg_open(MP_DLG_CONFIRM_DELETE, body, NULL, NULL);
        return QMS_IN;

    default:
        return QMS_NOTHANDLED;
    }
}

static bool MP_SlotPush(menuFrameWork_t *self)
{
    (void)self;
    MP_BuildSlotPage();
    return true;
}

static void MP_SlotFree(menuFrameWork_t *self)
{
    mp_free_items(self);
}

/* ------------------------------------------------------------------ */
/* Target pages                                                        */
/* ------------------------------------------------------------------ */

static menuFrameWork_t s_target_menu[Q2PX_MODCFG_TARGET_COUNT];

enum {
    MP_TARGET_HEAD_FILES = -101,
    MP_TARGET_HEAD_SAVED = -102,
    MP_TARGET_FOOTER     = -103
};

static int mp_target_col_width(void)
{
    return min(340, max(220, (uis.width - 72) / 2));
}

static void MP_TargetSize(menuFrameWork_t *menu)
{
    const int center = uis.width / 2;
    const int col_w = mp_target_col_width();
    const int gap = 20;
    const int left = center - (col_w + gap) / 2;
    const int right = center + (col_w + gap) / 2;
    const int section_h = max(UI_MenuRowHeight() + 16, MENU_SPACING);
    const int total_h = section_h + 4 * MENU_SPACING + section_h + MENU_SPACING;
    const int top = (uis.height - total_h) / 2;
    const int row_top = top + section_h;
    const int footer_y = row_top + 4 * MENU_SPACING + MENU_SPACING;

    menu->y1 = 0;
    menu->y2 = uis.height;
    for (int i = 0; i < menu->nitems; i++) {
        menuCommon_t *item = menu->items[i];
        if (!item)
            continue;
        if (item->id == MP_TARGET_HEAD_FILES) {
            item->x = left; item->y = top; item->width = col_w;
        } else if (item->id == MP_TARGET_HEAD_SAVED) {
            item->x = right; item->y = top; item->width = col_w;
        } else if (item->id == MP_TARGET_FOOTER) {
            item->x = center; item->y = footer_y; item->width = 2 * col_w + gap;
        } else if (item->type == MTYPE_ACTION && item->id >= 1 && item->id <= 8) {
            const bool saved = item->id > Q2PX_MODCFG_FILE_SLOTS;
            const int row = saved ? item->id - Q2PX_MODCFG_FILE_SLOTS - 1
                                  : item->id - 1;
            item->x = saved ? right : left;
            item->y = row_top + row * MENU_SPACING;
        } else {
            item->x = center;
            item->y = footer_y;
        }
    }
}

static menuSound_t mp_target_row_activate(menuCommon_t *self)
{
    for (int t = 0; t < Q2PX_MODCFG_TARGET_COUNT; t++)
        if (self->parent == &s_target_menu[t])
            s_target = (q2px_modcfg_target_t)t;
    s_slot = self->id;
    UI_PushMenu(&s_slot_menu);
    return QMS_IN;
}

static void MP_BuildTargetPage(q2px_modcfg_target_t target)
{
    const q2px_modcfg_catalog_t *cat = Q2PROX_ModCfg_Catalog();
    const q2px_modcfg_target_state_t *ts = &cat->targets[target];
    menuFrameWork_t *menu = &s_target_menu[target];
    bool ru = mp_ru();
    char line[320];

    mp_free_items(menu);

    mp_add_section_id(menu, ru ? "Файловые конфиги" : "Config files",
                      MP_TARGET_HEAD_FILES);
    mp_add_section_id(menu, ru ? "Профили настроек" : "Settings profiles",
                      MP_TARGET_HEAD_SAVED);

    for (int slot = 1; slot <= Q2PX_MODCFG_SLOTS; slot++) {
        const q2px_modcfg_slot_t *sl = &ts->slots[slot - 1];

        if (!sl->configured) {
            int shown = Q2PROX_ModCfgIsSnapshotSlot(slot)
                      ? Q2PROX_ModCfgSnapshotIndex(slot) : slot;
            Q_snprintf(line, sizeof(line), "%d. %s — %s", shown,
                       ru ? Q2PROX_ModCfgEmptySlotNameRU(slot)
                          : Q2PROX_ModCfgEmptySlotNameEN(slot),
                       ru ? "не настроен" : "not set up");
            mp_add_action_hint(menu, line, slot, mp_target_row_activate,
                               Q2PROX_ModCfgIsSnapshotSlot(slot)
                                 ? "Open this empty settings-profile slot to save the current mod settings."
                                 : "Open this empty file-profile slot and point it to an existing cfg file.",
                               Q2PROX_ModCfgIsSnapshotSlot(slot)
                                 ? "Открывает пустой профиль, чтобы сохранить текущие настройки мода."
                                 : "Открывает пустой файловый профиль, чтобы указать существующий cfg-файл.");
            continue;
        }

        /* One self-contained row per slot.  Space-padded pseudo-columns look
         * ragged in a proportional font, and a second text row on its own axis
         * looks skewed next to the action rows (PO bug, 2026-08-03).
         *
         * Exactly ONE default marker per page — the catalog core guarantees at
         * most one default per mod, so this cannot print twice. */
        const char *why = NULL;
        bool exists = Q2PROX_ModCfg_SlotFileExists(target, slot, &why);
        const char *mark = ts->default_slot == slot
                         ? (ru ? "  -  ПО УМОЛЧАНИЮ" : "  -  DEFAULT") : "";
        const char *miss = exists ? ""
                         : (ru ? "  -  файл не найден" : "  -  file not found");

        int shown = Q2PROX_ModCfgIsSnapshotSlot(slot)
                  ? Q2PROX_ModCfgSnapshotIndex(slot) : slot;
        Q_snprintf(line, sizeof(line), "%d. %s%s%s", shown, sl->name,
                   mark, miss);
        mp_add_action_hint(menu, line, slot, mp_target_row_activate,
                           Q2PROX_ModCfgIsSnapshotSlot(slot)
                             ? "Open this saved settings profile: load, update, rename, make default or delete."
                             : "Open this cfg-file profile: load, edit, rename, make default or remove.",
                           Q2PROX_ModCfgIsSnapshotSlot(slot)
                             ? "Открывает профиль настроек: загрузить, обновить, переименовать, назначить по умолчанию или удалить."
                             : "Открывает файловый профиль: загрузить, изменить, переименовать, назначить по умолчанию или убрать.");
    }

    mp_add_blank(menu);
    mp_add_section_id(menu, ru
        ? "Один профиль из любой колонки можно назначить по умолчанию"
        : "One profile from either column can be the default",
        MP_TARGET_FOOTER);

    Menu_Init(menu);
}

static void MP_RebuildTargetPage(q2px_modcfg_target_t target)
{
    menuFrameWork_t *menu = &s_target_menu[target];
    int focused = -1;

    for (int i = 0; i < menu->nitems; i++) {
        menuCommon_t *item = menu->items[i];
        if (item && (item->flags & QMF_HASFOCUS))
            focused = item->id;
    }
    MP_BuildTargetPage(target);
    if (focused > 0) {
        for (int i = 0; i < menu->nitems; i++) {
            menuCommon_t *item = menu->items[i];
            if (item && item->id == focused && UI_IsItemSelectable(item)) {
                Menu_SetFocus(item);
                break;
            }
        }
    }
}

static bool MP_TargetPush(menuFrameWork_t *self)
{
    for (int t = 0; t < Q2PX_MODCFG_TARGET_COUNT; t++) {
        if (self != &s_target_menu[t])
            continue;
        s_target = (q2px_modcfg_target_t)t;
        MP_BuildTargetPage(s_target);
        return true;
    }
    return false;
}

static void MP_TargetFree(menuFrameWork_t *self)
{
    mp_free_items(self);
}

/* ------------------------------------------------------------------ */
/* Root page                                                           */
/* ------------------------------------------------------------------ */

static menuFrameWork_t s_root_menu;

static menuSound_t mp_root_activate(menuCommon_t *self)
{
    if (self->id < 0 || self->id >= Q2PX_MODCFG_TARGET_COUNT)
        return QMS_NOTHANDLED;
    s_target = (q2px_modcfg_target_t)self->id;
    UI_PushMenu(&s_target_menu[self->id]);
    return QMS_IN;
}

static void MP_BuildRootPage(void)
{
    const q2px_modcfg_catalog_t *cat = Q2PROX_ModCfg_Catalog();
    q2px_modcfg_target_t current;
    bool have_current = Q2PROX_ModCfg_CurrentTarget(&current);
    bool ru = mp_ru();
    char line[320];

    mp_free_items(&s_root_menu);

    mp_add_section(&s_root_menu, ru ? "Выбери мод"
                                    : "Pick a mod");

    for (int t = 0; t < Q2PX_MODCFG_TARGET_COUNT; t++) {
        const q2px_modcfg_target_state_t *ts = &cat->targets[t];
        const char *label = t == Q2PX_MODCFG_TARGET_BASEQ2 ? "BaseQ2"
                          : t == Q2PX_MODCFG_TARGET_OPENTDM ? "OpenTDM"
                          : t == Q2PX_MODCFG_TARGET_OPENTDM_X ? "OpenTDM-X"
                                                            : "OpenFFA";
        bool here = have_current && current == (q2px_modcfg_target_t)t;

        /* Everything about the mod on ONE row: the "you are here" note used to
         * be a separate centred line, which sat on a different axis than the
         * rows and looked skewed (PO bug, 2026-08-03). */
        Q_snprintf(line, sizeof(line), "%s%s — %s", label,
                   here ? (ru ? " (ты сейчас здесь)" : " (you are here)") : "",
                   ts->default_slot
                     ? ts->slots[ts->default_slot - 1].name
                     : (ru ? "нет конфига по умолчанию" : "no default config"));
        mp_add_action_hint(&s_root_menu, line, t, mp_root_activate,
                           "Open the file and settings profiles for this mod.",
                           "Открывает файловые профили и профили настроек этого мода.");
    }

    mp_add_blank(&s_root_menu);
    mp_add_section(&s_root_menu, ru
        ? "У каждого мода: 4 файловых конфига и 4 снимка текущих настроек"
        : "Every mod has 4 config files and 4 current-settings snapshots");

    Menu_Init(&s_root_menu);
}

/* Refresh the hidden root instance immediately while retaining the selected
 * mod.  Root action IDs are zero-based target IDs, hence >= 0 rather than the
 * > 0 test used by slot pages. */
static void MP_RebuildRootPage(void)
{
    int focused = -1;

    for (int i = 0; i < s_root_menu.nitems; i++) {
        menuCommon_t *item = s_root_menu.items[i];
        if (item && (item->flags & QMF_HASFOCUS))
            focused = item->id;
    }
    MP_BuildRootPage();
    if (focused >= 0) {
        for (int i = 0; i < s_root_menu.nitems; i++) {
            menuCommon_t *item = s_root_menu.items[i];
            if (item && item->id == focused && UI_IsItemSelectable(item)) {
                Menu_SetFocus(item);
                break;
            }
        }
    }
}

static bool MP_RootPush(menuFrameWork_t *self)
{
    (void)self;
    MP_BuildRootPage();
    return true;
}

static void MP_RootFree(menuFrameWork_t *self)
{
    mp_free_items(self);
}

/* ------------------------------------------------------------------ */
/* Registration                                                        */
/* ------------------------------------------------------------------ */

static void mp_setup_page(menuFrameWork_t *menu, const char *name,
                          const char *title, const char *title_ru,
                          bool (*push)(menuFrameWork_t *),
                          void (*freefn)(menuFrameWork_t *))
{
    memset(menu, 0, sizeof(*menu));
    menu->name        = (char *)name;
    menu->title       = (char *)title;
    menu->title_ru    = (char *)title_ru;
    menu->push        = push;
    menu->free        = freefn;
    menu->image       = uis.backgroundHandle;
    menu->color.u32   = uis.color.background.u32;
    menu->transparent = uis.transparent;
    List_Append(&ui_menus, &menu->entry);
}

void M_Menu_ModCfgPresets(void)
{
    mp_setup_page(&s_root_menu, "q2prox_modcfg",
                  "Q2PRO-X / Mod configs", "Q2PRO-X / Конфиги модов",
                  MP_RootPush, MP_RootFree);
    mp_setup_page(&s_target_menu[Q2PX_MODCFG_TARGET_BASEQ2],
                  "q2prox_modcfg_baseq2",
                  "Mod configs / BaseQ2", "Конфиги модов / BaseQ2",
                  MP_TargetPush, MP_TargetFree);
    s_target_menu[Q2PX_MODCFG_TARGET_BASEQ2].size = MP_TargetSize;
    mp_setup_page(&s_target_menu[Q2PX_MODCFG_TARGET_OPENTDM],
                  "q2prox_modcfg_opentdm",
                  "Mod configs / OpenTDM", "Конфиги модов / OpenTDM",
                  MP_TargetPush, MP_TargetFree);
    s_target_menu[Q2PX_MODCFG_TARGET_OPENTDM].size = MP_TargetSize;
    mp_setup_page(&s_target_menu[Q2PX_MODCFG_TARGET_OPENFFA],
                  "q2prox_modcfg_openffa",
                  "Mod configs / OpenFFA", "Конфиги модов / OpenFFA",
                  MP_TargetPush, MP_TargetFree);
    s_target_menu[Q2PX_MODCFG_TARGET_OPENFFA].size = MP_TargetSize;
    mp_setup_page(&s_target_menu[Q2PX_MODCFG_TARGET_OPENTDM_X],
                  "q2prox_modcfg_opentdm-x",
                  "Mod configs / OpenTDM-X", "Конфиги модов / OpenTDM-X",
                  MP_TargetPush, MP_TargetFree);
    s_target_menu[Q2PX_MODCFG_TARGET_OPENTDM_X].size = MP_TargetSize;
    mp_setup_page(&s_slot_menu, "q2prox_modcfg_slot",
                  "Mod configs / Preset", "Конфиги модов / Настройка",
                  MP_SlotPush, MP_SlotFree);

    memset(&s_dlg, 0, sizeof(s_dlg));
    memset(&s_name_field, 0, sizeof(s_name_field));
    memset(&s_path_field, 0, sizeof(s_path_field));
    s_dlg.name        = "q2prox_modcfg_dialog";
    s_dlg.transparent = true;
    s_dlg.items       = s_dlg_items;
    s_dlg.pop         = mp_dlg_pop;
    s_dlg.size        = mp_dlg_size;
    s_dlg.draw        = mp_dlg_draw;
    s_dlg.keydown     = mp_dlg_keydown;
    s_name_field.generic.type   = MTYPE_FIELD;
    s_name_field.generic.parent = &s_dlg;
    s_name_field.width          = 40;
    s_path_field.generic.type   = MTYPE_FIELD;
    s_path_field.generic.parent = &s_dlg;
    s_path_field.width          = 40;
    s_dlg_items[0] = &s_name_field;
    List_Append(&ui_menus, &s_dlg.entry);
}
