/*
===========================================================================
Q2PRO-X AVFX custom-preset dialog controller.

One modal state machine owns every guided custom-preset operation:
missing/load and save-success notices, overwrite confirmation, duplicate-name
repair, and async PROMODJ validation for musical presets.  Keeping these paths
behind one controller prevents the four preset categories from drifting apart.
===========================================================================
*/

#include "ui.h"
#include "dialog_style.h"
#include "../avfx.h"
#include "../avfx_contact_preset.h"
#include "../lighting_preset.h"
#include "../visibility_preset.h"
#include "../appearance_preset.h"
#include "../online_music.h"
#include "client/ru_input.h"
#include "client/video.h"

#define DLG_W             500
#define DLG_MARGIN        18
#define DLG_X_SIZE UI_DialogCloseSize()
#define DLG_BTN_W         92
#define DLG_BTN_H UI_DialogButtonHeight()
#define DLG_BTN_GAP       22
#define DLG_BODY_TOP UI_DialogBodyTop()
#define DLG_CONTENT_GAP   16
#define DLG_BOTTOM_PAD    14
#define DLG_MAX_LINES 64
#define DLG_LINE_BUF      320
#define DLG_NAME_MAX       96
#define DLG_URL_MAX       512

typedef enum {
    DLG_NONE,
    DLG_STYLE_PREVIEW,
    DLG_INFO_MISSING,
    DLG_INFO_SAVED,
    DLG_INFO_ERROR,
    DLG_OVERWRITE,
    DLG_DUPLICATE_NAME,
    DLG_RENAME,
    DLG_MUSIC_URL
} dialog_mode_t;

typedef enum { DLG_OP_NONE, DLG_OP_SAVE, DLG_OP_RENAME } dialog_op_t;
typedef enum { DLG_FOCUS_FIELD, DLG_FOCUS_OK, DLG_FOCUS_CANCEL } dialog_focus_t;

typedef struct {
    vrect_t panel, close, field, ok, cancel;
    int body_y, body_width;
} dialog_layout_t;

static menuFrameWork_t s_menu;
static menuField_t s_field;
static void *s_items[1];
static dialog_mode_t s_mode;
static dialog_op_t s_op;
static dialog_focus_t s_focus;
static avfx_custom_preset_scope_t s_scope;
static int s_slot;

/* Q2PRO-X 1.6 — the SAME modal state machine now serves two DISJOINT preset
 * domains: the ordinary AVFX custom slots and the Player Contact global slots.
 * Everything domain-specific goes through this one small vtable, so the two
 * domains cannot drift apart and the accepted ordinary behaviour is unchanged
 * (the ordinary domain's function pointers are the exact calls that used to be
 * inlined here).  A domain is chosen once when the dialog opens. */
typedef struct {
    bool        (*exists)(avfx_custom_preset_scope_t scope, int slot);
    bool        (*loadable)(avfx_custom_preset_scope_t scope, int slot);
    bool        (*display_name)(avfx_custom_preset_scope_t scope, int slot,
                                char *out, size_t size);
    int         (*name_duplicate)(avfx_custom_preset_scope_t scope, int slot,
                                  const char *name);
    void        (*commit_name)(avfx_custom_preset_scope_t scope, int slot,
                               const char *name);
    bool        (*save)(avfx_custom_preset_scope_t scope, int slot,
                        bool overwrite, const char *music_url);
    const char *(*name_cvar)(avfx_custom_preset_scope_t scope, int slot);
    int         (*slot_count)(avfx_custom_preset_scope_t scope);
    bool        (*musical)(avfx_custom_preset_scope_t scope);
    const char *(*load_command)(avfx_custom_preset_scope_t scope);
    void (*load_slot)(int slot); /* Optional synchronous category loader. */
} dlg_domain_t;

static const dlg_domain_t *s_domain;
static bool s_lighting_name_failed;
static bool s_visibility_name_failed;
static bool s_appearance_name_failed;
static bool s_active;
static bool s_registered;
static char s_error[256];
static char s_music_url[DLG_URL_MAX];
static char s_original_name[DLG_NAME_MAX];
static bool s_name_changed_pending;
static unsigned s_validation_ticket;

/* ---- the ordinary AVFX custom-preset domain (accepted behaviour) ---- */

static bool DomAvfx_Exists(avfx_custom_preset_scope_t scope, int slot)
{
    return CL_AVFX_CustomPresetExistsScoped(scope, slot);
}

static bool DomAvfx_Loadable(avfx_custom_preset_scope_t scope, int slot)
{
    return CL_AVFX_CustomPresetLoadableScoped(scope, slot);
}

static bool DomAvfx_DisplayName(avfx_custom_preset_scope_t scope, int slot,
                                char *out, size_t size)
{
    return CL_AVFX_CustomPresetDisplayNameScoped(scope, slot, out, size);
}

static int DomAvfx_NameDuplicate(avfx_custom_preset_scope_t scope, int slot,
                                 const char *name)
{
    return CL_AVFX_FindCustomPresetNameDuplicate(scope, slot, name);
}

static void DomAvfx_CommitName(avfx_custom_preset_scope_t scope, int slot,
                               const char *name)
{
    CL_AVFX_CommitCustomPresetNameScoped(scope, slot, name);
}

static bool DomAvfx_Save(avfx_custom_preset_scope_t scope, int slot,
                         bool overwrite, const char *music_url)
{
    if (CL_AVFX_CustomPresetScopeIsMusical(scope))
        return CL_AVFX_SaveMusicCustomPresetScoped(scope, slot, overwrite,
                                                   music_url);
    return CL_AVFX_SaveCustomPresetScoped(scope, slot, overwrite);
}

static const char *DomAvfx_NameCvar(avfx_custom_preset_scope_t scope, int slot)
{
    return CL_AVFX_CustomPresetNameCvarScoped(scope, slot);
}

static int DomAvfx_SlotCount(avfx_custom_preset_scope_t scope)
{
    return CL_AVFX_CustomPresetSlotCount(scope);
}

static bool DomAvfx_Musical(avfx_custom_preset_scope_t scope)
{
    return CL_AVFX_CustomPresetScopeIsMusical(scope);
}

static const char *DomAvfx_LoadCommand(avfx_custom_preset_scope_t scope)
{
    switch (scope) {
    case AVFX_CUSTOM_PRESET_GLOBAL:       return "cl_avfx_preset_load_global_custom";
    case AVFX_CUSTOM_PRESET_MUSIC_MOD:    return "cl_avfx_preset_load_music_custom";
    case AVFX_CUSTOM_PRESET_MUSIC_GLOBAL: return "cl_avfx_preset_load_global_music_custom";
    default:                              return "cl_avfx_preset_load_custom";
    }
}

static const dlg_domain_t s_domain_avfx = {
    DomAvfx_Exists, DomAvfx_Loadable, DomAvfx_DisplayName,
    DomAvfx_NameDuplicate, DomAvfx_CommitName, DomAvfx_Save,
    DomAvfx_NameCvar, DomAvfx_SlotCount, DomAvfx_Musical, DomAvfx_LoadCommand, NULL
};

/* ---- the Player Contact preset domain (Q2PRO-X 1.6) ---- */

static bool DomContact_Exists(avfx_custom_preset_scope_t scope, int slot)
{
    (void)scope;
    return CL_AVFX_ContactPreset_SlotExists(slot);
}

static bool DomContact_Loadable(avfx_custom_preset_scope_t scope, int slot)
{
    (void)scope;
    return CL_AVFX_ContactPreset_SlotLoadable(slot);
}

static bool DomContact_DisplayName(avfx_custom_preset_scope_t scope, int slot,
                                   char *out, size_t size)
{
    (void)scope;
    return CL_AVFX_ContactPreset_SlotDisplayName(slot, out, size);
}

static int DomContact_NameDuplicate(avfx_custom_preset_scope_t scope, int slot,
                                    const char *name)
{
    (void)scope;
    return CL_AVFX_ContactPreset_FindNameDuplicate(slot, name);
}

static void DomContact_CommitName(avfx_custom_preset_scope_t scope, int slot,
                                  const char *name)
{
    (void)scope;
    CL_AVFX_ContactPreset_CommitSlotName(slot, name);
}

static bool DomContact_Save(avfx_custom_preset_scope_t scope, int slot,
                            bool overwrite, const char *music_url)
{
    (void)scope;
    (void)music_url;    /* no musical Player Contact preset family exists */
    return CL_AVFX_ContactPreset_SaveSlot(slot, overwrite);
}

static const char *DomContact_NameCvar(avfx_custom_preset_scope_t scope,
                                       int slot)
{
    (void)scope;
    return CL_AVFX_ContactPreset_SlotNameCvar(slot);
}

static int DomContact_SlotCount(avfx_custom_preset_scope_t scope)
{
    (void)scope;
    return CL_AVFX_ContactPreset_SlotCount();
}

static bool DomContact_Musical(avfx_custom_preset_scope_t scope)
{
    (void)scope;
    return false;
}

static const char *DomContact_LoadCommand(avfx_custom_preset_scope_t scope)
{
    (void)scope;
    return "cl_avfx_contact_preset_load_global_custom";
}

static const dlg_domain_t s_domain_contact = {
    DomContact_Exists, DomContact_Loadable, DomContact_DisplayName,
    DomContact_NameDuplicate, DomContact_CommitName, DomContact_Save,
    DomContact_NameCvar, DomContact_SlotCount, DomContact_Musical,
    DomContact_LoadCommand, NULL
};

static bool DomLighting_Exists(avfx_custom_preset_scope_t scope, int slot)
{
    (void)scope;
    return CL_LightingPreset_SlotExists(slot);
}

static bool DomLighting_Loadable(avfx_custom_preset_scope_t scope, int slot)
{
    (void)scope;
    return CL_LightingPreset_SlotLoadable(slot);
}

static bool DomLighting_DisplayName(avfx_custom_preset_scope_t scope, int slot,
                                   char *out, size_t size)
{
    (void)scope;
    return CL_LightingPreset_SlotDisplayName(slot, out, size);
}

static int DomLighting_NameDuplicate(avfx_custom_preset_scope_t scope, int slot,
                                    const char *name)
{
    (void)scope;
    return CL_LightingPreset_FindNameDuplicate(slot, name);
}

static void DomLighting_CommitName(avfx_custom_preset_scope_t scope, int slot,
                                  const char *name)
{
    (void)scope;
    s_lighting_name_failed = !CL_LightingPreset_CommitSlotName(slot, name);
}

static bool DomLighting_Save(avfx_custom_preset_scope_t scope, int slot,
                            bool overwrite, const char *music_url)
{
    (void)scope;
    (void)music_url;    /* no musical Lighting preset family exists */
    return CL_LightingPreset_SaveSlot(slot, overwrite);
}

static const char *DomLighting_NameCvar(avfx_custom_preset_scope_t scope,
                                       int slot)
{
    (void)scope;
    return CL_LightingPreset_SlotNameCvar(slot);
}

static int DomLighting_SlotCount(avfx_custom_preset_scope_t scope)
{
    (void)scope;
    return CL_LightingPreset_SlotCount();
}

static bool DomLighting_Musical(avfx_custom_preset_scope_t scope)
{
    (void)scope;
    return false;
}

static const char *DomLighting_LoadCommand(avfx_custom_preset_scope_t scope)
{
    (void)scope;
    return "cl_lighting_preset_load_global_custom";
}

static const dlg_domain_t s_domain_lighting = {
    DomLighting_Exists, DomLighting_Loadable, DomLighting_DisplayName,
    DomLighting_NameDuplicate, DomLighting_CommitName, DomLighting_Save,
    DomLighting_NameCvar, DomLighting_SlotCount, DomLighting_Musical,
    DomLighting_LoadCommand, CL_LightingPreset_LoadSlot
};

static bool DomAppearance_Exists(avfx_custom_preset_scope_t scope, int slot)
{
    (void)scope;
    return CL_AppearancePreset_SlotExists(slot);
}

static bool DomAppearance_Loadable(avfx_custom_preset_scope_t scope, int slot)
{
    (void)scope;
    return CL_AppearancePreset_SlotLoadable(slot);
}

static bool DomAppearance_DisplayName(avfx_custom_preset_scope_t scope, int slot,
                                   char *out, size_t size)
{
    (void)scope;
    return CL_AppearancePreset_SlotDisplayName(slot, out, size);
}

static int DomAppearance_NameDuplicate(avfx_custom_preset_scope_t scope, int slot,
                                    const char *name)
{
    (void)scope;
    return CL_AppearancePreset_FindNameDuplicate(slot, name);
}

static void DomAppearance_CommitName(avfx_custom_preset_scope_t scope, int slot,
                                  const char *name)
{
    (void)scope;
    s_appearance_name_failed = !CL_AppearancePreset_CommitSlotName(slot, name);
}

static bool DomAppearance_Save(avfx_custom_preset_scope_t scope, int slot,
                            bool overwrite, const char *music_url)
{
    (void)scope;
    (void)music_url;    /* no musical Lighting preset family exists */
    return CL_AppearancePreset_SaveSlot(slot, overwrite);
}

static const char *DomAppearance_NameCvar(avfx_custom_preset_scope_t scope,
                                       int slot)
{
    (void)scope;
    return CL_AppearancePreset_SlotNameCvar(slot);
}

static int DomAppearance_SlotCount(avfx_custom_preset_scope_t scope)
{
    (void)scope;
    return Q2PX_APPEARANCE_SLOTS;
}

static bool DomAppearance_Musical(avfx_custom_preset_scope_t scope)
{
    (void)scope;
    return false;
}

static const char *DomAppearance_LoadCommand(avfx_custom_preset_scope_t scope)
{
    (void)scope;
    return "ui_appearance_load_custom";
}

static const dlg_domain_t s_domain_appearance = {
    DomAppearance_Exists, DomAppearance_Loadable, DomAppearance_DisplayName,
    DomAppearance_NameDuplicate, DomAppearance_CommitName, DomAppearance_Save,
    DomAppearance_NameCvar, DomAppearance_SlotCount, DomAppearance_Musical,
    DomAppearance_LoadCommand, CL_AppearancePreset_LoadSlot
};

static bool DomVisibility_Exists(avfx_custom_preset_scope_t scope, int slot)
{
    (void)scope;
    return CL_VisibilityPreset_SlotExists(slot);
}

static bool DomVisibility_Loadable(avfx_custom_preset_scope_t scope, int slot)
{
    (void)scope;
    return CL_VisibilityPreset_SlotLoadable(slot);
}

static bool DomVisibility_DisplayName(avfx_custom_preset_scope_t scope, int slot,
                                   char *out, size_t size)
{
    (void)scope;
    return CL_VisibilityPreset_SlotDisplayName(slot, out, size);
}

static int DomVisibility_NameDuplicate(avfx_custom_preset_scope_t scope, int slot,
                                    const char *name)
{
    (void)scope;
    return CL_VisibilityPreset_FindNameDuplicate(slot, name);
}

static void DomVisibility_CommitName(avfx_custom_preset_scope_t scope, int slot,
                                  const char *name)
{
    (void)scope;
    s_visibility_name_failed = !CL_VisibilityPreset_CommitSlotName(slot, name);
}

static bool DomVisibility_Save(avfx_custom_preset_scope_t scope, int slot,
                            bool overwrite, const char *music_url)
{
    (void)scope;
    (void)music_url;    /* no musical Visibility preset family exists */
    return CL_VisibilityPreset_SaveSlot(slot, overwrite);
}

static const char *DomVisibility_NameCvar(avfx_custom_preset_scope_t scope,
                                       int slot)
{
    (void)scope;
    return CL_VisibilityPreset_SlotNameCvar(slot);
}

static int DomVisibility_SlotCount(avfx_custom_preset_scope_t scope)
{
    (void)scope;
    return CL_VisibilityPreset_SlotCount();
}

static bool DomVisibility_Musical(avfx_custom_preset_scope_t scope)
{
    (void)scope;
    return false;
}

static const char *DomVisibility_LoadCommand(avfx_custom_preset_scope_t scope)
{
    (void)scope;
    return "cl_visibility_preset_load_global_custom";
}

static const dlg_domain_t s_domain_visibility = {
    DomVisibility_Exists, DomVisibility_Loadable, DomVisibility_DisplayName,
    DomVisibility_NameDuplicate, DomVisibility_CommitName, DomVisibility_Save,
    DomVisibility_NameCvar, DomVisibility_SlotCount, DomVisibility_Musical,
    DomVisibility_LoadCommand, CL_VisibilityPreset_LoadSlot
};

static const dlg_domain_t *Dialog_Domain(void)
{
    return s_domain ? s_domain : &s_domain_avfx;
}

static void Dialog_PollValidation(void);
static void Dialog_Body(char *out, size_t size, bool ru);
static bool Dialog_HasField(void);

static void Dialog_RestorePendingName(void)
{
    if (!s_name_changed_pending)
        return;
    Cvar_Set(Dialog_Domain()->name_cvar(s_scope, s_slot), s_original_name);
    s_name_changed_pending = false;
}

static bool Dialog_Ru(void)
{
    return CL_MenuRussianDisplayEnabled();
}

static int Dialog_Utf8SeqLen(byte b)
{
    if (b < 0x80) return 1;
    if ((b & 0xE0) == 0xC0) return 2;
    if ((b & 0xF0) == 0xE0) return 3;
    if ((b & 0xF8) == 0xF0) return 4;
    return 1;
}

static const char *Dialog_FillLine(const char *src, int max_width, char *out)
{
    int len = 0, last_space_len = -1;
    const char *last_space_src = NULL;
    while (*src == ' ') src++;
    while (*src) {
        int n = Dialog_Utf8SeqLen((byte)*src);
        const char *seq = src;
        char first = *src;
        if (len + n >= DLG_LINE_BUF - 1) break;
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

static int Dialog_Wrap(const char *text, int max_width,
                       char lines[][DLG_LINE_BUF])
{
    const char *p = text;
    int count = 0;
    while (*p && count < DLG_MAX_LINES) {
        while (*p == ' ') p++;
        if (!*p) break;
        p = Dialog_FillLine(p, max_width, lines[count++]);
    }
    return count;
}

static int Dialog_BodyLineCount(int body_width)
{
    char body[640], lines[DLG_MAX_LINES][DLG_LINE_BUF];
    Dialog_Body(body, sizeof(body), Dialog_Ru());
    return max(1, Dialog_Wrap(body, body_width, lines));
}

static void Dialog_LayoutRaw(dialog_layout_t *l)
{
    int w = min(DLG_W, uis.width - 24);
    const int body_width = max(96, w - 2 * DLG_MARGIN);
    const int body_lines = Dialog_BodyLineCount(body_width);
    int next_y = DLG_BODY_TOP + body_lines * UI_DialogRowHeight();

    int field_y = 0;
    if (Dialog_HasField()) {
        field_y = next_y + DLG_CONTENT_GAP;
        next_y = field_y + UI_DialogFieldHeight();
    }
    const int button_y = next_y + DLG_CONTENT_GAP;
    int h = button_y + DLG_BTN_H + DLG_BOTTOM_PAD;
    l->panel = (vrect_t){ (uis.width - w) / 2, (uis.height - h) / 2, w, h };
    l->close = (vrect_t){ l->panel.x + w - DLG_X_SIZE - 6,
                          l->panel.y + 6, DLG_X_SIZE, DLG_X_SIZE };
    l->body_y = l->panel.y + DLG_BODY_TOP;
    l->body_width = body_width;
    l->field = (vrect_t){ l->panel.x + DLG_MARGIN,
                          l->panel.y + field_y,
                          w - 2 * DLG_MARGIN, UI_DialogFieldHeight() };
    int buttons = (s_mode == DLG_INFO_MISSING || s_mode == DLG_INFO_SAVED ||
                   s_mode == DLG_INFO_ERROR)
                ? DLG_BTN_W : 2 * DLG_BTN_W + DLG_BTN_GAP;
    int bx = l->panel.x + (w - buttons) / 2;
    int by = l->panel.y + button_y;
    l->ok = (vrect_t){ bx, by, DLG_BTN_W, DLG_BTN_H };
    l->cancel = (vrect_t){ bx + DLG_BTN_W + DLG_BTN_GAP, by,
                           DLG_BTN_W, DLG_BTN_H };
}

static void Dialog_Layout(dialog_layout_t *l)
{
    ui_dialog_fit=1;
    for(int attempt=0;attempt<24;attempt++) {
        Dialog_LayoutRaw(l);
        if(l->panel.height<=uis.height-20) break;
        ui_dialog_fit*=.9f;
    }
}

static void Dialog_DrawRect(const vrect_t *r, uint32_t color)
{
    R_DrawFill32(r->x, r->y, r->width, 1, color);
    R_DrawFill32(r->x, r->y + r->height - 1, r->width, 1, color);
    R_DrawFill32(r->x, r->y, 1, r->height, color);
    R_DrawFill32(r->x + r->width - 1, r->y, 1, r->height, color);
}

static void Dialog_DrawButton(const vrect_t *r, const char *label,
                              bool selected, bool enabled)
{
    const bool hover = UI_CursorInRect(r);
    uint32_t fill = !enabled ? MenuColors_Get(MENU_COLOR_DIALOG_BUTTON, MakeColor(38, 42, 48, 225))
                  : selected || hover ? MenuColors_Get(MENU_COLOR_DIALOG_SELECTED, MakeColor(42, 92, 118, 240))
                                      : MenuColors_Get(MENU_COLOR_DIALOG_BUTTON, MakeColor(30, 54, 70, 230));
    uint32_t rim = selected ? MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(205, 235, 255, 255))
                 : hover ? MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(145, 195, 225, 240))
                         : MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(85, 125, 150, 220));
    R_DrawFill32(r->x, r->y, r->width, r->height, fill);
    Dialog_DrawRect(r, rim);
    R_SetColor(enabled ? MenuColors_Get((selected || hover) ? MENU_COLOR_DIALOG_SELECTED_TEXT : MENU_COLOR_DIALOG_BUTTON_TEXT, MakeColor(238, 247, 255, 255))
                       : MenuColors_Get(MENU_COLOR_DIALOG_TEXT, MakeColor(125, 135, 145, 255)));
    UI_DialogButtonText(r, label);
    R_ClearColor();
}

static int Dialog_FieldSubstringWidth(const char *text, size_t begin,
                                      size_t end)
{
    char bytes[DLG_URL_MAX];
    char utf8[DLG_URL_MAX * 4];
    size_t len = strlen(text ? text : "");
    begin = min(begin, len);
    end = min(max(end, begin), len);
    size_t count = min(end - begin, sizeof(bytes) - 1);
    memcpy(bytes, text + begin, count);
    bytes[count] = '\0';
    Q2PROX_Cp1251ToUtf8(bytes, utf8, sizeof(utf8));
    return UI_DialogTextWidth(utf8);
}

static size_t Dialog_FieldVisibleStart(const inputField_t *field,
                                       int available_width)
{
    size_t len = strlen(field->text);
    size_t cursor = min(field->cursorPos, len);
    size_t start = 0;
    while (start < cursor &&
           Dialog_FieldSubstringWidth(field->text, start, cursor) >
               available_width)
        start++;
    return start;
}

static size_t Dialog_FieldCursorFromX(const inputField_t *field, int pixel_x,
                                      int available_width)
{
    size_t len = strlen(field->text);
    size_t start = Dialog_FieldVisibleStart(field, available_width);
    if (pixel_x <= 0)
        return start;

    int previous = 0;
    for (size_t pos = start + 1; pos <= len; pos++) {
        int current = Dialog_FieldSubstringWidth(field->text, start, pos);
        if (pixel_x < (previous + current) / 2)
            return pos - 1;
        previous = current;
    }
    return len;
}

static void Dialog_DrawFieldText(const vrect_t *rect, bool focused)
{
    const int pad = 7;
    const int available = max(1, rect->width - 2 * pad);
    size_t len = strlen(s_field.field.text);
    size_t cursor = min(s_field.field.cursorPos, len);
    size_t start = Dialog_FieldVisibleStart(&s_field.field, available);
    char utf8[DLG_URL_MAX * 4];
    Q2PROX_Cp1251ToUtf8(s_field.field.text + start, utf8, sizeof(utf8));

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
            Dialog_FieldSubstringWidth(s_field.field.text, start, cursor);
        R_DrawFill32(cursor_x, text_y, 1, UI_DialogRowHeight(),
                     MenuColors_Get(MENU_COLOR_DIALOG_FIELD_TEXT, MakeColor(220, 245, 255, 255)));
    }
    R_ClearColor();
    R_SetClipRect(NULL);
}

static const char *Dialog_Title(bool ru)
{
    switch (s_mode) {
    case DLG_STYLE_PREVIEW: return ru ? "Пример диалогового окна" : "Dialog preview";
    case DLG_INFO_MISSING:  return ru ? "Пресет не существует" : "Preset does not exist";
    case DLG_INFO_SAVED:    return ru ? "Пресет сохранён" : "Preset saved";
    case DLG_INFO_ERROR:    return ru ? "Ошибка сохранения" : "Save error";
    case DLG_OVERWRITE:     return ru ? "Перезаписать пресет?" : "Overwrite preset?";
    case DLG_RENAME: return ru ? "Переименовать пресет" : "Rename preset";
    case DLG_DUPLICATE_NAME:return ru ? "Такое имя уже используется" : "Name already in use";
    case DLG_MUSIC_URL:     return ru ? "Музыкальный пресет" : "Musical preset";
    default:                return "";
    }
}

static void Dialog_Body(char *out, size_t size, bool ru)
{
    if (s_mode == DLG_STYLE_PREVIEW) {
        Q_strlcpy(out, ru ? "Так выглядят заголовок, текст, поле ввода и кнопки с выбранным оформлением. Этот пример ничего не сохраняет." : "This is how headings, text, input fields and buttons look with your settings. This preview saves nothing.", size);
        return;
    }

    char raw[DLG_NAME_MAX], name[DLG_NAME_MAX * 4];
    char original_name[DLG_NAME_MAX * 4];
    Dialog_Domain()->display_name(s_scope, s_slot, raw, sizeof(raw));
    Q2PROX_Cp1251ToUtf8(raw, name, sizeof(name));
    Q2PROX_Cp1251ToUtf8(s_original_name, original_name,
                        sizeof(original_name));
    switch (s_mode) {
    case DLG_INFO_MISSING:
        Q_snprintf(out, size, ru
            ? "Пресет «%s» ещё не сохранён. Сначала сохрани настройки в этот слот, затем загрузи его."
            : "Preset '%s' has not been saved yet. Save settings to this slot before loading it.", name);
        break;
    case DLG_INFO_SAVED:
        Q_snprintf(out, size, ru
            ? "Пресет «%s» успешно сохранён."
            : "Preset '%s' was saved successfully.", name);
        break;
    case DLG_INFO_ERROR:
        Q_strlcpy(out, s_error, size);
        break;
    case DLG_OVERWRITE:
        if (s_name_changed_pending) {
            Q_snprintf(out, size, ru
                ? "В слоте %d уже сохранён пресет «%s». Перезаписать его текущими настройками под новым именем «%s»?"
                : "Slot %d already contains preset '%s'. Replace it with the current settings under the new name '%s'?",
                s_slot, original_name, name);
        } else {
            Q_snprintf(out, size, ru
                ? "В слоте %d уже сохранён пресет «%s». Перезаписать этот слот текущими настройками?"
                : "Slot %d already contains preset '%s'. Replace this slot with the current settings?",
                s_slot, name);
        }
        break;
    case DLG_RENAME:
        Q_strlcpy(out,ru ? "Введи название для этого пресета." : "Enter a name for this preset.",size);
        break;
    case DLG_DUPLICATE_NAME:
        Q_strlcpy(out, s_error[0] ? s_error : (ru
            ? "Пресет с таким именем уже существует в этой категории. Введи другое название."
            : "A preset with this name already exists in this category. Enter a different name."), size);
        break;
    case DLG_MUSIC_URL:
        Q_strlcpy(out, s_error[0] ? s_error : (ru
            ? "Укажи ссылку на существующую страницу трека PROMODJ. Ссылка обязательна и будет проверена без остановки игры."
            : "Enter an existing PROMODJ track-page URL. The required link is checked without blocking the game."), size);
        break;
    default:
        out[0] = '\0';
        break;
    }
}

static bool Dialog_HasField(void)
{
    return s_mode == DLG_STYLE_PREVIEW || s_mode == DLG_RENAME || s_mode == DLG_DUPLICATE_NAME || s_mode == DLG_MUSIC_URL;
}

static void Dialog_SetFocus(dialog_focus_t focus)
{
    s_focus = focus;
    s_menu.nitems = (focus == DLG_FOCUS_FIELD && Dialog_HasField()) ? 1 : 0;
    s_menu.items = s_items;
    s_field.generic.flags &= ~QMF_HASFOCUS;
    if (focus == DLG_FOCUS_FIELD)
        s_field.generic.flags |= QMF_HASFOCUS;
}

static void Dialog_Draw(menuFrameWork_t *self)
{
    (void)self;
    Dialog_PollValidation();

    if (uis.menuDepth >= 2) {
        menuFrameWork_t *parent = uis.layers[uis.menuDepth - 2];
        if (parent->draw) parent->draw(parent); else Menu_Draw(parent);
    }
    R_ClearColor();
    R_DrawFill32(0, 0, uis.width, uis.height, MakeColor(0, 0, 0, 155));

    dialog_layout_t l;
    Dialog_Layout(&l);
    s_field.generic.rect = l.field;
    R_DrawFill32(l.panel.x, l.panel.y, l.panel.width, l.panel.height,
                 MenuColors_Get(MENU_COLOR_DIALOG_PANEL, MakeColor(17, 22, 29, 244)));
    R_DrawFill32(l.panel.x, l.panel.y, l.panel.width, 2,
                 MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(120, 205, 245, 255)));
    Dialog_DrawRect(&l.panel, MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(70, 125, 165, 235)));

    bool ru = Dialog_Ru();
    R_SetColor(MenuColors_Get(MENU_COLOR_DIALOG_TITLE, MakeColor(238, 247, 255, 255)));
    UI_DialogTitle(l.panel.x + l.panel.width / 2, l.panel.y + 15, UI_CENTER, Dialog_Title(ru), l.panel.width - 2 * (DLG_X_SIZE + 12));
    R_ClearColor();

    char body[640], lines[DLG_MAX_LINES][DLG_LINE_BUF];
    Dialog_Body(body, sizeof(body), ru);
    int count = Dialog_Wrap(body, l.body_width, lines);
    R_SetColor(s_error[0] ? MenuColors_Get(MENU_COLOR_DIALOG_ERROR, MakeColor(255, 185, 150, 255))
                          : MenuColors_Get(MENU_COLOR_DIALOG_TEXT, MakeColor(200, 218, 232, 255)));
    for (int i = 0; i < count; i++)
        UI_DialogText(l.panel.x + l.panel.width / 2,
                        l.body_y + i * UI_DialogRowHeight(),
                        UI_CENTER, lines[i]);
    R_ClearColor();

    if (Dialog_HasField()) {
        R_DrawFill32(l.field.x, l.field.y, l.field.width, l.field.height,
                     MenuColors_Get(MENU_COLOR_DIALOG_FIELD, MakeColor(7, 11, 16, 245)));
        Dialog_DrawRect(&l.field, s_focus == DLG_FOCUS_FIELD
            ? MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(170, 220, 250, 255)) : MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(75, 115, 140, 220)));
        Dialog_DrawFieldText(&l.field, s_focus == DLG_FOCUS_FIELD);
    }

    const bool pending = s_validation_ticket != 0;
    Dialog_DrawButton(&l.ok, pending ? (ru ? "Проверка..." : "Checking...")
                                     : "OK",
                      s_focus == DLG_FOCUS_OK, !pending);
    if (s_mode != DLG_INFO_MISSING && s_mode != DLG_INFO_SAVED &&
        s_mode != DLG_INFO_ERROR)
        Dialog_DrawButton(&l.cancel, ru ? "Отмена" : "Cancel",
                          s_focus == DLG_FOCUS_CANCEL, true);

    bool hx = UI_CursorInRect(&l.close);
    R_DrawFill32(l.close.x, l.close.y, l.close.width, l.close.height,
                 hx ? MenuColors_Get(MENU_COLOR_DIALOG_SELECTED, MakeColor(132, 55, 60, 240)) : MenuColors_Get(MENU_COLOR_DIALOG_BUTTON, MakeColor(58, 39, 44, 230)));
    Dialog_DrawRect(&l.close, hx ? MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(240, 175, 175, 255))
                                 : MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(120, 95, 105, 220)));
    R_SetColor(MenuColors_Get(MENU_COLOR_DIALOG_BUTTON_TEXT, MakeColor(245, 225, 225, 255)));
    UI_DialogButtonText(&l.close, "X");
    R_ClearColor();
}

static void Dialog_Open(dialog_mode_t mode, dialog_op_t op,
                        avfx_custom_preset_scope_t scope, int slot,
                        const char *initial)
{
    if (s_active) {
        UI_StartSound(QMS_BEEP);
        return;
    }
    s_mode = mode;
    s_op = op;
    s_scope = scope;
    s_slot = slot;
    s_error[0] = '\0';
    s_music_url[0] = '\0';
    s_original_name[0] = '\0';
    s_name_changed_pending = false;
    s_validation_ticket = 0;
    if (op == DLG_OP_SAVE)
        Dialog_Domain()->display_name(scope, slot, s_original_name,
                                      sizeof(s_original_name));
    IF_Init(&s_field.field, mode == DLG_MUSIC_URL ? 52 : 42,
            mode == DLG_MUSIC_URL ? DLG_URL_MAX - 1 : DLG_NAME_MAX - 1);
    IF_Replace(&s_field.field, initial ? initial : "");
    Dialog_SetFocus(Dialog_HasField() ? DLG_FOCUS_FIELD : DLG_FOCUS_OK);
    UI_PushMenu(&s_menu);
}

static void Dialog_SetMode(dialog_mode_t mode, const char *initial)
{
    s_mode = mode;
    s_error[0] = '\0';
    s_validation_ticket = 0;
    IF_Init(&s_field.field, mode == DLG_MUSIC_URL ? 52 : 42,
            mode == DLG_MUSIC_URL ? DLG_URL_MAX - 1 : DLG_NAME_MAX - 1);
    IF_Replace(&s_field.field, initial ? initial : "");
    Dialog_SetFocus(Dialog_HasField() ? DLG_FOCUS_FIELD : DLG_FOCUS_OK);
}

static void Dialog_SaveNow(bool overwrite)
{
    bool ok = Dialog_Domain()->save(s_scope, s_slot, overwrite, s_music_url);
    if (ok) {
        s_name_changed_pending = false;
        uis.pendingRefresh = true;
        Dialog_SetMode(DLG_INFO_SAVED, NULL);
    } else {
        Dialog_RestorePendingName();
        Dialog_SetMode(DLG_INFO_ERROR, NULL);
        Q_strlcpy(s_error, Dialog_Ru()
            ? "Не удалось сохранить пресет. Старый файл не повреждён; подробности есть в консоли."
            : "Could not save the preset. The previous file is intact; see the console for details.",
            sizeof(s_error));
    }
}

static void Dialog_ContinueSave(void)
{
    char name[DLG_NAME_MAX];
    Dialog_Domain()->display_name(s_scope, s_slot, name, sizeof(name));
    if (Dialog_Domain()->name_duplicate(s_scope, s_slot, name) > 0) {
        Dialog_SetMode(DLG_DUPLICATE_NAME, name);
        return;
    }
    if (Dialog_Domain()->exists(s_scope, s_slot)) {
        Dialog_SetMode(DLG_OVERWRITE, NULL);
        return;
    }
    Dialog_SaveNow(false);
}

static bool Dialog_InputBlank(const char *s)
{
    if (!s) return true;
    while (*s && (unsigned char)*s <= 32) s++;
    return !*s;
}

static void Dialog_ActivateOk(void)
{
    if(s_mode==DLG_STYLE_PREVIEW) { UI_PopMenu(); return; }

    if (s_validation_ticket)
        return;
    if (s_mode == DLG_INFO_MISSING || s_mode == DLG_INFO_SAVED ||
        s_mode == DLG_INFO_ERROR) {
        UI_PopMenu();
        return;
    }
    if (s_mode == DLG_OVERWRITE) {
        Dialog_SaveNow(true);
        return;
    }
    if (s_mode == DLG_RENAME || s_mode == DLG_DUPLICATE_NAME) {
        if (Dialog_InputBlank(s_field.field.text)) {
            Q_strlcpy(s_error, Dialog_Ru() ? "Введи непустое название пресета."
                                           : "Enter a non-empty preset name.",
                       sizeof(s_error));
            Dialog_SetFocus(DLG_FOCUS_FIELD);
            return;
        }
        int duplicate = Dialog_Domain()->name_duplicate(s_scope, s_slot,
                                                               s_field.field.text);
        if (duplicate > 0) {
            Q_snprintf(s_error, sizeof(s_error), Dialog_Ru()
                ? "Это имя уже использует пресет %d. Введи другое название."
                : "Preset %d already uses this name. Enter a different name.",
                duplicate);
            Dialog_SetFocus(DLG_FOCUS_FIELD);
            return;
        }
        if (s_op == DLG_OP_RENAME) {
            Dialog_Domain()->commit_name(s_scope, s_slot,
                                                  s_field.field.text);
            if ((s_domain == &s_domain_lighting && s_lighting_name_failed) ||
                (s_domain == &s_domain_visibility && s_visibility_name_failed) ||
                (s_domain == &s_domain_appearance && s_appearance_name_failed)) {
                Dialog_SetMode(DLG_INFO_ERROR, NULL);
                Q_strlcpy(s_error, Dialog_Ru() ? "Не удалось сохранить имя пресета."
                    : "Could not save the preset name.", sizeof(s_error));
                return;
            }
            uis.pendingRefresh = true;
            UI_PopMenu();
        } else {
            Cvar_Set(Dialog_Domain()->name_cvar(s_scope, s_slot),
                     s_field.field.text);
            s_name_changed_pending = true;
            Dialog_ContinueSave();
        }
        return;
    }
    if (s_mode == DLG_MUSIC_URL) {
        if (Dialog_InputBlank(s_field.field.text)) {
            Q_strlcpy(s_error, Dialog_Ru() ? "Ссылка на трек PROMODJ обязательна."
                                           : "A PROMODJ track URL is required.",
                       sizeof(s_error));
            Dialog_SetFocus(DLG_FOCUS_FIELD);
            return;
        }
        unsigned ticket = OnlineMusic_ValidateTrackUrlAsync(s_field.field.text);
        if (!ticket) {
            Q_strlcpy(s_error, Dialog_Ru()
                ? "Нужна корректная ссылка на страницу трека promodj.com. Если проверка уже идёт, подожди и повтори."
                : "Enter a valid promodj.com track-page URL. If a check is already running, wait and retry.",
                sizeof(s_error));
            Dialog_SetFocus(DLG_FOCUS_FIELD);
            return;
        }
        s_error[0] = '\0';
        s_validation_ticket = ticket;
        Dialog_SetFocus(DLG_FOCUS_OK);
    }
}

static void Dialog_PollValidation(void)
{
    if (s_mode != DLG_MUSIC_URL || !s_validation_ticket)
        return;
    int result = OnlineMusic_PollTrackUrlValidation(s_validation_ticket);
    if (!result)
        return;
    s_validation_ticket = 0;
    if (result < 0) {
        Q_strlcpy(s_error, Dialog_Ru()
            ? "Трек по этой ссылке не найден. Проверь ссылку PROMODJ и попробуй снова."
            : "No playable track was found at this URL. Check the PROMODJ link and try again.",
            sizeof(s_error));
        Dialog_SetFocus(DLG_FOCUS_FIELD);
        return;
    }
    Q_strlcpy(s_music_url, s_field.field.text, sizeof(s_music_url));
    Dialog_ContinueSave();
}

static bool Dialog_PasteClipboard(void)
{
    if (!vid || !vid->get_clipboard_data)
        return false;

    char *clipboard = vid->get_clipboard_data();
    if (!clipboard)
        return false;

    bool pasted = IF_TextEvent(&s_field.field, clipboard);
    Z_Free(clipboard);
    return pasted;
}

static menuSound_t Dialog_Keydown(menuFrameWork_t *self, int key)
{
    (void)self;
    Dialog_PollValidation();
    if (key == K_ESCAPE || key == K_MOUSE2) {
        Dialog_RestorePendingName();
        UI_PopMenu();
        return QMS_OUT;
    }
    if (Dialog_HasField() && s_focus == DLG_FOCUS_FIELD &&
        (((key == 'v' || key == 'V') && Key_IsDown(K_CTRL)) ||
         (key == K_INS && Key_IsDown(K_SHIFT)))) {
        return Dialog_PasteClipboard() ? QMS_SILENT : QMS_BEEP;
    }
    if (key == K_TAB || key == K_DOWNARROW || key == K_KP_DOWNARROW) {
        if (Dialog_HasField() && s_focus == DLG_FOCUS_FIELD)
            Dialog_SetFocus(DLG_FOCUS_OK);
        else if (s_mode != DLG_INFO_MISSING && s_mode != DLG_INFO_SAVED &&
                 s_mode != DLG_INFO_ERROR &&
                 s_focus == DLG_FOCUS_OK)
            Dialog_SetFocus(DLG_FOCUS_CANCEL);
        else
            Dialog_SetFocus(Dialog_HasField() ? DLG_FOCUS_FIELD : DLG_FOCUS_OK);
        return QMS_MOVE;
    }
    if (key == K_UPARROW || key == K_KP_UPARROW) {
        if (s_focus == DLG_FOCUS_CANCEL) Dialog_SetFocus(DLG_FOCUS_OK);
        else if (Dialog_HasField() && s_focus == DLG_FOCUS_OK)
            Dialog_SetFocus(DLG_FOCUS_FIELD);
        else Dialog_SetFocus((s_mode == DLG_INFO_MISSING || s_mode == DLG_INFO_SAVED ||
                              s_mode == DLG_INFO_ERROR)
                             ? DLG_FOCUS_OK : DLG_FOCUS_CANCEL);
        return QMS_MOVE;
    }
    if ((key == K_LEFTARROW || key == K_KP_LEFTARROW ||
         key == K_RIGHTARROW || key == K_KP_RIGHTARROW) &&
        s_focus != DLG_FOCUS_FIELD) {
        if (s_mode != DLG_INFO_MISSING && s_mode != DLG_INFO_SAVED &&
            s_mode != DLG_INFO_ERROR)
            Dialog_SetFocus(s_focus == DLG_FOCUS_OK ? DLG_FOCUS_CANCEL
                                                    : DLG_FOCUS_OK);
        return QMS_MOVE;
    }
    if (key == K_ENTER || key == K_KP_ENTER) {
        if (s_focus == DLG_FOCUS_CANCEL) {
            Dialog_RestorePendingName();
            UI_PopMenu();
        }
        else Dialog_ActivateOk();
        return QMS_IN;
    }
    if (key == K_MOUSE1) {
        dialog_layout_t l;
        Dialog_Layout(&l);
        if (UI_CursorInRect(&l.close) || UI_CursorInRect(&l.cancel)) {
            Dialog_RestorePendingName();
            UI_PopMenu();
            return QMS_OUT;
        }
        if (UI_CursorInRect(&l.ok)) {
            Dialog_SetFocus(DLG_FOCUS_OK);
            Dialog_ActivateOk();
            return QMS_IN;
        }
        if (Dialog_HasField() && UI_CursorInRect(&l.field)) {
            Dialog_SetFocus(DLG_FOCUS_FIELD);
            s_field.field.cursorPos = Dialog_FieldCursorFromX(
                &s_field.field, uis.mouseCoords[0] - l.field.x - 7,
                l.field.width - 14);
            return QMS_IN;
        }
        return QMS_SILENT;
    }
    return QMS_NOTHANDLED;
}

static bool Dialog_Push(menuFrameWork_t *self)
{
    (void)self;
    s_active = true;
    return true;
}

static void Dialog_Pop(menuFrameWork_t *self)
{
    (void)self;
    Dialog_RestorePendingName();
    s_active = false;
    s_mode = DLG_NONE;
    s_op = DLG_OP_NONE;
    s_slot = 0;
    s_validation_ticket = 0; /* worker may finish; its ticket is intentionally ignored */
    s_menu.nitems = 0;
}

static void Dialog_Size(menuFrameWork_t *self) { (void)self; }

static void Dialog_Build(void)
{
    memset(&s_menu, 0, sizeof(s_menu));
    memset(&s_field, 0, sizeof(s_field));
    s_menu.name = "q2prox_avfx_preset_dialog";
    s_menu.transparent = true;
    s_menu.items = s_items;
    s_menu.push = Dialog_Push;
    s_menu.pop = Dialog_Pop;
    s_menu.size = Dialog_Size;
    s_menu.draw = Dialog_Draw;
    s_menu.keydown = Dialog_Keydown;
    s_field.generic.type = MTYPE_FIELD;
    s_field.generic.parent = &s_menu;
    s_field.width = 52;
    s_items[0] = &s_field;
}

static avfx_custom_preset_scope_t Dialog_CommandScope(bool global, bool music)
{
    if (music)
        return global ? AVFX_CUSTOM_PRESET_MUSIC_GLOBAL
                      : AVFX_CUSTOM_PRESET_MUSIC_MOD;
    return global ? AVFX_CUSTOM_PRESET_GLOBAL : AVFX_CUSTOM_PRESET_MOD;
}

void UI_AVFX_RequestCustomPresetLoadScoped(avfx_custom_preset_scope_t scope,
                                           int slot)
{
    if (!uis.initialized || slot < 1 ||
        slot > Dialog_Domain()->slot_count(scope)) {
        UI_StartSound(QMS_BEEP);
        return;
    }
    if (!Dialog_Domain()->loadable(scope, slot)) {
        Dialog_Open(DLG_INFO_MISSING, DLG_OP_NONE, scope, slot, NULL);
        return;
    }
    if (Dialog_Domain()->load_slot)
        Dialog_Domain()->load_slot(slot);
    else
        Cbuf_AddText(&cmd_buffer, va("%s %d\n",
                                     Dialog_Domain()->load_command(scope), slot));
    uis.pendingRefresh = true;
}

void UI_AVFX_RequestCustomPresetSaveCategory(avfx_custom_preset_scope_t scope,
                                             int slot)
{
    if (!uis.initialized || slot < 1 ||
        slot > Dialog_Domain()->slot_count(scope) || s_active) {
        UI_StartSound(QMS_BEEP);
        return;
    }
    if (Dialog_Domain()->musical(scope)) {
        char url[DLG_URL_MAX];
        CL_AVFX_CustomPresetMusicUrlScoped(scope, slot, url, sizeof(url));
        Dialog_Open(DLG_MUSIC_URL, DLG_OP_SAVE, scope, slot, url);
        return;
    }
    char name[DLG_NAME_MAX];
    Dialog_Domain()->display_name(scope, slot, name, sizeof(name));
    if (Dialog_Domain()->name_duplicate(scope, slot, name) > 0) {
        Dialog_Open(DLG_DUPLICATE_NAME, DLG_OP_SAVE, scope, slot, name);
        return;
    }
    if (Dialog_Domain()->exists(scope, slot))
        Dialog_Open(DLG_OVERWRITE, DLG_OP_SAVE, scope, slot, NULL);
    else {
        Dialog_Open(DLG_INFO_SAVED, DLG_OP_SAVE, scope, slot, NULL);
        Dialog_SaveNow(false);
    }
}

static bool Dialog_TryCommitRename(avfx_custom_preset_scope_t scope,
                                         int slot, const char *name)
{
    if (Dialog_Domain()->name_duplicate(scope, slot, name) > 0) {
        Dialog_Open(DLG_DUPLICATE_NAME, DLG_OP_RENAME, scope, slot, name);
        return false;
    }
    Dialog_Domain()->commit_name(scope, slot, name);
    if ((s_domain == &s_domain_lighting && s_lighting_name_failed) ||
                (s_domain == &s_domain_visibility && s_visibility_name_failed) ||
                (s_domain == &s_domain_appearance && s_appearance_name_failed)) {
        Dialog_Open(DLG_INFO_ERROR, DLG_OP_NONE, scope, slot, NULL);
        Q_strlcpy(s_error, Dialog_Ru() ? "Не удалось сохранить имя пресета."
            : "Could not save the preset name.", sizeof(s_error));
        return false;
    }
    return true;
}

bool UI_AVFX_TryCommitCustomPresetRename(avfx_custom_preset_scope_t scope,
                                         int slot, const char *name)
{
    /* Inline/double-click rename can bypass the explicit Rename command. */
    s_domain = &s_domain_avfx;
    return Dialog_TryCommitRename(scope, slot, name);
}

void UI_AVFX_RequestCustomPresetSaveScoped(bool global_scope, int slot)
{
    UI_AVFX_RequestCustomPresetSaveCategory(
        Dialog_CommandScope(global_scope, false), slot);
}

void UI_AVFX_RequestCustomPresetSave(int slot)
{
    UI_AVFX_RequestCustomPresetSaveScoped(false, slot);
}

static void Dialog_Command(bool global, bool music, bool save, bool rename)
{
    if (Cmd_Argc() != 2) {
        Com_Printf("usage: %s <slot>\n", Cmd_Argv(0));
        return;
    }
    s_domain = &s_domain_avfx;
    avfx_custom_preset_scope_t scope = Dialog_CommandScope(global, music);
    int slot = atoi(Cmd_Argv(1));
    if (rename) {
        if (!UI_AVFX_BeginCustomPresetRenameCategory(scope, slot))
            UI_StartSound(QMS_BEEP);
    } else if (save) {
        UI_AVFX_RequestCustomPresetSaveCategory(scope, slot);
    } else {
        UI_AVFX_RequestCustomPresetLoadScoped(scope, slot);
    }
}

#define DLG_CMD(name, g, m, s, r) \
    static void name(void) { Dialog_Command(g, m, s, r); }
DLG_CMD(Dialog_LoadMod_f, false, false, false, false)
DLG_CMD(Dialog_LoadGlobal_f, true, false, false, false)
DLG_CMD(Dialog_LoadMusicMod_f, false, true, false, false)
DLG_CMD(Dialog_LoadMusicGlobal_f, true, true, false, false)
DLG_CMD(Dialog_SaveMod_f, false, false, true, false)
DLG_CMD(Dialog_SaveGlobal_f, true, false, true, false)
DLG_CMD(Dialog_SaveMusicMod_f, false, true, true, false)
DLG_CMD(Dialog_SaveMusicGlobal_f, true, true, true, false)
DLG_CMD(Dialog_RenameMod_f, false, false, false, true)
DLG_CMD(Dialog_RenameGlobal_f, true, false, false, true)
DLG_CMD(Dialog_RenameMusicMod_f, false, true, false, true)
DLG_CMD(Dialog_RenameMusicGlobal_f, true, true, false, true)
#undef DLG_CMD

/* The Player Contact global slots.  Same modal, same palette, same
 * overwrite / duplicate-name / missing-slot behaviour — a DIFFERENT domain. */
static void Dialog_ContactCommand(bool save, bool rename)
{
    int slot;

    if (Cmd_Argc() != 2) {
        Com_Printf("usage: %s <slot>\n", Cmd_Argv(0));
        return;
    }
    s_domain = &s_domain_contact;
    slot = atoi(Cmd_Argv(1));
    if (rename) {
        if (!UI_AVFX_BeginContactPresetRename(slot))
            UI_StartSound(QMS_BEEP);
    } else if (save) {
        UI_AVFX_RequestCustomPresetSaveCategory(AVFX_CUSTOM_PRESET_GLOBAL, slot);
    } else {
        UI_AVFX_RequestCustomPresetLoadScoped(AVFX_CUSTOM_PRESET_GLOBAL, slot);
    }
}

static void Dialog_ContactLoad_f(void)   { Dialog_ContactCommand(false, false); }
static void Dialog_ContactSave_f(void)   { Dialog_ContactCommand(true, false); }
static void Dialog_ContactRename_f(void) { Dialog_ContactCommand(false, true); }

bool UI_Lighting_TryCommitPresetRename(int slot, const char *name)
{
    s_domain = &s_domain_lighting;
    return Dialog_TryCommitRename(AVFX_CUSTOM_PRESET_GLOBAL, slot, name);
}

static void Dialog_LightingCommand(bool save, bool rename)
{
    int slot;

    if (Cmd_Argc() != 2) {
        Com_Printf("usage: %s <slot>\n", Cmd_Argv(0));
        return;
    }
    s_domain = &s_domain_lighting;
    slot = atoi(Cmd_Argv(1));
    if (rename) {
        if (!UI_Lighting_BeginPresetRename(slot))
            UI_StartSound(QMS_BEEP);
    } else if (save) {
        UI_AVFX_RequestCustomPresetSaveCategory(AVFX_CUSTOM_PRESET_GLOBAL, slot);
    } else {
        UI_AVFX_RequestCustomPresetLoadScoped(AVFX_CUSTOM_PRESET_GLOBAL, slot);
    }
}

static void Dialog_LightingLoad_f(void)   { Dialog_LightingCommand(false, false); }
static void Dialog_LightingSave_f(void)   { Dialog_LightingCommand(true, false); }
static void Dialog_LightingRename_f(void) { Dialog_LightingCommand(false, true); }

bool UI_Visibility_TryCommitPresetRename(int slot, const char *name)
{
    s_domain = &s_domain_visibility;
    return Dialog_TryCommitRename(AVFX_CUSTOM_PRESET_GLOBAL, slot, name);
}

static void Dialog_VisibilityCommand(bool save, bool rename)
{
    int slot;

    if (Cmd_Argc() != 2) {
        Com_Printf("usage: %s <slot>\n", Cmd_Argv(0));
        return;
    }
    s_domain = &s_domain_visibility;
    slot = atoi(Cmd_Argv(1));
    if (rename) {
        if (!UI_Visibility_BeginPresetRename(slot))
            UI_StartSound(QMS_BEEP);
    } else if (save) {
        UI_AVFX_RequestCustomPresetSaveCategory(AVFX_CUSTOM_PRESET_GLOBAL, slot);
    } else {
        UI_AVFX_RequestCustomPresetLoadScoped(AVFX_CUSTOM_PRESET_GLOBAL, slot);
    }
}

static void Dialog_VisibilityLoad_f(void)   { Dialog_VisibilityCommand(false, false); }
static void Dialog_VisibilitySave_f(void)   { Dialog_VisibilityCommand(true, false); }
static void Dialog_VisibilityRename_f(void) { Dialog_VisibilityCommand(false, true); }

static void Dialog_AppearanceCommand(bool save, bool rename)
{
    if(Cmd_Argc()!=2)return;
    int slot=atoi(Cmd_Argv(1));
    if(slot<1 || slot>Q2PX_APPEARANCE_SLOTS)return;
    s_domain=&s_domain_appearance;
    if(rename) {
        char name[DLG_NAME_MAX];CL_AppearancePreset_SlotDisplayName(slot,name,sizeof(name));
        Dialog_Open(DLG_RENAME,DLG_OP_RENAME,AVFX_CUSTOM_PRESET_GLOBAL,slot,name);
    } else if(save) UI_AVFX_RequestCustomPresetSaveCategory(AVFX_CUSTOM_PRESET_GLOBAL,slot);
    else UI_AVFX_RequestCustomPresetLoadScoped(AVFX_CUSTOM_PRESET_GLOBAL,slot);
}
static void Dialog_AppearanceLoad_f(void) {Dialog_AppearanceCommand(false,false);}
static void Dialog_AppearanceSave_f(void) {Dialog_AppearanceCommand(true,false);}
static void Dialog_AppearanceRename_f(void) {Dialog_AppearanceCommand(false,true);}

static void Dialog_StylePreview_f(void)
{
    Dialog_Open(DLG_STYLE_PREVIEW,DLG_OP_NONE,AVFX_CUSTOM_PRESET_GLOBAL,0,"Q2PRO-X");
}

void UI_AVFX_PresetConfirm_Init(void)
{
    Dialog_Build();
    if (s_registered)
        return;
    Cmd_AddCommand("ui_dialog_preview",Dialog_StylePreview_f);
    Cmd_AddCommand("ui_avfx_load_custom", Dialog_LoadMod_f);
    Cmd_AddCommand("ui_avfx_load_global_custom", Dialog_LoadGlobal_f);
    Cmd_AddCommand("ui_avfx_load_music_custom", Dialog_LoadMusicMod_f);
    Cmd_AddCommand("ui_avfx_load_global_music_custom", Dialog_LoadMusicGlobal_f);
    Cmd_AddCommand("ui_avfx_save_custom", Dialog_SaveMod_f);
    Cmd_AddCommand("ui_avfx_save_global_custom", Dialog_SaveGlobal_f);
    Cmd_AddCommand("ui_avfx_save_music_custom", Dialog_SaveMusicMod_f);
    Cmd_AddCommand("ui_avfx_save_global_music_custom", Dialog_SaveMusicGlobal_f);
    Cmd_AddCommand("ui_avfx_rename_custom", Dialog_RenameMod_f);
    Cmd_AddCommand("ui_avfx_rename_global_custom", Dialog_RenameGlobal_f);
    Cmd_AddCommand("ui_avfx_rename_music_custom", Dialog_RenameMusicMod_f);
    Cmd_AddCommand("ui_avfx_rename_global_music_custom", Dialog_RenameMusicGlobal_f);
    Cmd_AddCommand("ui_avfx_contact_load_global_custom", Dialog_ContactLoad_f);
    Cmd_AddCommand("ui_avfx_contact_save_global_custom", Dialog_ContactSave_f);
    Cmd_AddCommand("ui_avfx_contact_rename_global_custom", Dialog_ContactRename_f);
    s_domain = &s_domain_avfx;
    Cmd_AddCommand("ui_lighting_load_custom", Dialog_LightingLoad_f);
    Cmd_AddCommand("ui_visibility_load_custom", Dialog_VisibilityLoad_f);
    Cmd_AddCommand("ui_lighting_save_custom", Dialog_LightingSave_f);
    Cmd_AddCommand("ui_visibility_save_custom", Dialog_VisibilitySave_f);
    Cmd_AddCommand("ui_lighting_rename_custom", Dialog_LightingRename_f);
    Cmd_AddCommand("ui_visibility_rename_custom", Dialog_VisibilityRename_f);
    Cmd_AddCommand("ui_appearance_load_custom",Dialog_AppearanceLoad_f);
    Cmd_AddCommand("ui_appearance_save_custom",Dialog_AppearanceSave_f);
    Cmd_AddCommand("ui_appearance_rename_custom",Dialog_AppearanceRename_f);
    s_registered = true;
}
