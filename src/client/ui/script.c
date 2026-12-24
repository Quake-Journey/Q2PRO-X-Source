/*
Copyright (C) 2008 Andrey Nazarov

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

#include "ui.h"
#include "common/files.h"
#include "common/common.h"
#include "common/cvar.h"
#include "../avfx.h"
#include "../avfx_contact_preset.h"
#include "client/esports.h"
#include "../lighting_preset.h"
#include "../visibility_preset.h"
#include "../menu_colors.h"

static menuSound_t Activate(menuCommon_t *self)
{
    switch (self->type) {
    case MTYPE_ACTION:
        Cbuf_AddText(&cmd_buffer, ((menuAction_t *)self)->cmd);
        Cbuf_AddText(&cmd_buffer, "\n");
        if (((menuAction_t *)self)->refresh)
            uis.pendingRefresh = true;
        break;
    case MTYPE_BITMAP:
        Cbuf_AddText(&cmd_buffer, ((menuBitmap_t *)self)->cmd);
        Cbuf_AddText(&cmd_buffer, "\n");
        break;
    case MTYPE_SAVEGAME:
        Cbuf_AddText(&cmd_buffer, va("save \"%s\"; forcemenuoff\n", ((menuAction_t *)self)->cmd));
        break;
    case MTYPE_LOADGAME:
        Cbuf_AddText(&cmd_buffer, va("load \"%s\"\n", ((menuAction_t *)self)->cmd));
        break;
    default:
        break;
    }

    return QMS_NOTHANDLED;
}

// `--q2prox` short char chosen as 'x'; not used by any other option in
// the per-type tables below. Sets QMF_Q2PROX_BADGE on the item; the
// draw layer renders a green "(X)" suffix only when uis.guided_mode_active
// is true, so classic mode never sees this flag.
// Q2PRO-X: `--status-ru` / `-R` carries the optional Russian translation of
// the bottom status/help text. Picked up by Menu_ResolveStatus() at draw
// time when CL_MenuRussianDisplayEnabled() is true. Chose short char 'R' so
// no collision with 's' (English status), 'l' (live), or 'x' (q2prox).
// Q2PRO-X 2026-04-26: `--name-ru` / `-N` carries the Russian
// translation of the visible item label.  Picked up by
// Menu_ResolveName() at draw / init time. Short char 'N' (not used
// elsewhere).  `--items-ru` / `-I` carries a `|`-delimited Russian
// label list for spin / pairs / values / strings rows; count must
// match `numItems` of the row, otherwise the RU list is dropped
// with a warning. `--q2prox-game` marks rows that only work when the
// local Q2PRO-X game DLL is active; menu.c hides them otherwise.
static const cmd_option_t o_common[] = {
    { "s:", "status" },
    { "R:", "status-ru" },
    { "N:", "name-ru" },
    { "I:", "items-ru" },
    { "P", "palette" },
    { "l",  "live" },
    { "x",  "q2prox" },
    { "G",  "q2prox-game" },
    { "V:", "show-if" },
    { "r",  "refresh" },
    { "Q",  "refresh-page" },
    { NULL }
};

static void apply_q2prox_flags(menuCommon_t *item, bool q2prox,
                               bool q2prox_game)
{
    if (!item)
        return;

    if (q2prox || (q2prox_game && item->type != MTYPE_SEPARATOR))
        item->flags |= QMF_Q2PROX_BADGE;
    if (q2prox_game)
        item->flags |= QMF_Q2PROX_GAME_ONLY;
}

/* `--show-if "<cvar> <value> [value ...]"`: the row is shown only while the
 * cvar's integer value is one of the listed values (0..31).  Used to hide the
 * controls a selected mode does not use without touching their values. */
static void apply_show_if(menuCommon_t *item, const char *spec)
{
    char name[MAX_QPATH];
    const char *p;
    unsigned mask = 0;
    size_t n;

    if (!item || !spec)
        return;
    p = spec + strspn(spec, " ");
    if (*p == '~') {
        /* HF1: grey instead of hide - the row stays readable. */
        item->show_if_grey = true;
        p++;
    }
    n = strcspn(p, " ");
    if (!n || n >= sizeof(name)) {
        Com_Printf("Bad --show-if \"%s\"\n", spec);
        return;
    }
    memcpy(name, p, n);
    name[n] = 0;
    for (p += n; *p; ) {
        char *end;
        long v;

        p += strspn(p, " ");
        if (!*p)
            break;
        v = strtol(p, &end, 10);
        if (end == p || v < 0 || v > 31) {
            Com_Printf("Bad --show-if \"%s\"\n", spec);
            return;
        }
        mask |= 1u << v;
        p = end;
    }
    if (!mask) {
        Com_Printf("Bad --show-if \"%s\"\n", spec);
        return;
    }
    item->show_if_cvar = Cvar_WeakGet(name);
    item->show_if_mask = mask;
}

static void apply_text_style(menuCommon_t *item, const char *color,
                             bool bold, const char *keyword)
{
    if (bold)
        item->flags |= QMF_BOLD;
    if (!color)
        return;
    if (SCR_ParseColor(color, &item->color)) {
        item->flags |= QMF_CUSTOM_COLOR;
    } else {
        Com_WPrintf("%s: invalid text color '%s'; using the normal menu color\n",
                    keyword, color);
    }
}

/* Q2PRO-X 2026-04-26: parse a `|`-delimited Russian label list for
 * spin / pairs / strings / toggle rows.  `expected` MUST equal the
 * row's numItems; on mismatch the function warns and returns NULL
 * so the row keeps using English labels.  Caller owns the returned
 * char** (and each char* slot inside) — both go through the
 * standard Z_Free path in the matching SpinControl/Pairs/Strings/
 * BitField _Free function. */
static char **parse_items_ru_list(const char *list, int expected,
                                  const char *cmd_name)
{
    if (!list || !*list) return NULL;
    int count = 1;
    for (const char *p = list; *p; p++)
        if (*p == '|') count++;
    if (count != expected) {
        Com_Printf("Q2PRO-X menu: %s: --items-ru count %d != numItems %d, "
                   "RU labels dropped for this row.\n",
                   cmd_name, count, expected);
        return NULL;
    }
    char **arr = UI_Mallocz(sizeof(char *) * (expected + 1));
    const char *start = list;
    int idx = 0;
    for (const char *p = list; ; p++) {
        if (*p == '|' || *p == 0) {
            int len = (int)(p - start);
            char *s = UI_Malloc(len + 1);
            memcpy(s, start, len);
            s[len] = 0;
            arr[idx++] = s;
            if (*p == 0) break;
            start = p + 1;
        }
    }
    return arr;
}

static void add_string(menuSpinControl_t *s, const char *tok)
{
    if (s->numItems < MAX_MENU_ITEMS) {
        s->itemnames = Z_Realloc(s->itemnames, Q_ALIGN(s->numItems + 2, MIN_MENU_ITEMS) * sizeof(char *));
        s->itemnames[s->numItems++] = UI_CopyString(tok);
    }
}

static void add_expand(menuSpinControl_t *s, const char *tok)
{
    char buf[MAX_STRING_CHARS], *temp = NULL;
    const char *data;

    cmd_macro_t *macro = Cmd_FindMacro(tok);
    if (macro) {
        size_t len = macro->function(buf, sizeof(buf));
        if (len < sizeof(buf)) {
            data = buf;
        } else if (len < INT_MAX) {
            data = temp = UI_Malloc(len + 1);
            macro->function(temp, len + 1);
        } else {
            Com_Printf("Expanded line exceeded %i chars, discarded.\n", INT_MAX);
            return;
        }
    } else {
        cvar_t *var = Cvar_FindVar(tok);
        if (var && !(var->flags & CVAR_PRIVATE))
            data = var->string;
        else
            return;
    }

    while (1) {
        tok = COM_Parse(&data);
        if (!data)
            break;
        add_string(s, tok);
    }

    Z_Free(temp);
}

static void long_args_hack(menuSpinControl_t *s, int argc)
{
    int i;

    s->itemnames = UI_Malloc(MIN_MENU_ITEMS * sizeof(char *));

    for (i = 0; i < argc; i++) {
        char *tok = Cmd_Argv(cmd_optind + i);
        if (*tok == '$') {
            tok++;
            if (*tok == '$')
                add_string(s, tok);
            else
                add_expand(s, tok);
        } else {
            add_string(s, tok);
        }
    }

    s->itemnames[s->numItems] = NULL;
}

static void Parse_Spin(menuFrameWork_t *menu, menuType_t type)
{
    menuSpinControl_t *s;
    int c, i, numItems;
    char *status = NULL;
    char *status_ru = NULL;
    char *name_ru = NULL;
    char *items_ru = NULL;
    bool liveupdate = false;
    bool q2prox = false;
    bool q2prox_game = false;
    char *show_if = NULL;
    bool refresh_on_change = false;
    bool refresh_page = false;      /* HF1 round 9: --refresh-page */

    while ((c = Cmd_ParseOptions(o_common)) != -1) {
        switch (c) {
        case 's':
            status = cmd_optarg;
            break;
        case 'R':
            status_ru = cmd_optarg;
            break;
        case 'N':
            name_ru = cmd_optarg;
            break;
        case 'I':
            items_ru = cmd_optarg;
            break;
        case 'l':
            liveupdate = true;
            break;
        case 'x':
            q2prox = true;
            break;
        case 'G':
            q2prox_game = true;
            break;
        case 'V':
            show_if = cmd_optarg;
            break;
        case 'r':
            refresh_on_change = true;
            break;
        case 'Q':
            refresh_page = true;
            break;
        default:
            return;
        }
    }

    numItems = Cmd_Argc() - (cmd_optind + 2);
    if (numItems < 1) {
        Com_Printf("Usage: %s <name> <cvar> <desc1> [...]\n", Cmd_Argv(0));
        return;
    }

    s = UI_Mallocz(sizeof(*s));
    s->generic.type = type;
    s->generic.name = UI_CopyString(Cmd_Argv(cmd_optind));
    if (name_ru)
        s->generic.name_ru = UI_CopyString(name_ru);
    s->generic.status = UI_CopyString(status);
    if (status_ru)
        s->generic.status_ru = UI_CopyString(status_ru);
    s->cvar = Cvar_WeakGet(Cmd_Argv(cmd_optind + 1));

    cmd_optind += 2;
    if (strchr(Cmd_ArgsFrom(cmd_optind), '$')) {
        long_args_hack(s, numItems);
    } else {
        s->itemnames = UI_Mallocz(sizeof(char *) * (numItems + 1));
        for (i = 0; i < numItems; i++) {
            s->itemnames[i] = UI_CopyString(Cmd_Argv(cmd_optind + i));
        }
        s->numItems = numItems;
    }
    /* Q2PRO-X 2026-04-26: parse `--items-ru "a|b|c"` after numItems
     * is locked so the count check is meaningful. Cvar-expanded
     * lists (long_args_hack) skip RU labels — those are dynamic and
     * the static label list wouldn't match shape anyway. */
    if (items_ru && s->numItems > 0)
        s->itemnames_ru = parse_items_ru_list(items_ru, s->numItems, Cmd_Argv(0));
    if (liveupdate) {
        s->generic.flags |= QMF_LIVEUPDATE;
    }
    apply_q2prox_flags(&s->generic, q2prox, q2prox_game);
    apply_show_if(&s->generic, show_if);
    if (refresh_on_change)
        s->generic.flags |= QMF_REFRESH_ON_CHANGE;
    if (refresh_page) {
        s->generic.flags |= QMF_REFRESH_PAGE_ON_CHANGE;
        s->generic.refresh_home = menu;
    }

    Menu_AddItem(menu, s);
}

static void Parse_Pairs(menuFrameWork_t *menu)
{
    menuSpinControl_t *s;
    int c, i, numItems;
    char *status = NULL;
    char *status_ru = NULL;
    char *name_ru = NULL;
    char *items_ru = NULL;
    bool liveupdate = false, palette = false;
    bool q2prox = false;
    bool q2prox_game = false;
    char *show_if = NULL;
    bool refresh_on_change = false;
    bool refresh_page = false;      /* HF1 round 9: --refresh-page */

    while ((c = Cmd_ParseOptions(o_common)) != -1) {
        switch (c) {
        case 'P': palette = true; break;
        case 's':
            status = cmd_optarg;
            break;
        case 'R':
            status_ru = cmd_optarg;
            break;
        case 'N':
            name_ru = cmd_optarg;
            break;
        case 'I':
            items_ru = cmd_optarg;
            break;
        case 'l':
            liveupdate = true;
            break;
        case 'x':
            q2prox = true;
            break;
        case 'G':
            q2prox_game = true;
            break;
        case 'V':
            show_if = cmd_optarg;
            break;
        case 'r':
            refresh_on_change = true;
            break;
        case 'Q':
            refresh_page = true;
            break;
        default:
            return;
        }
    }

    numItems = Cmd_Argc() - (cmd_optind + 2);
    if ((!palette && (numItems < 2 || (numItems & 1))) || (palette && (numItems < 0 || (numItems & 1)))) {
        Com_Printf("Usage: %s <name> <cvar> <desc1> <value1> [...]\n", Cmd_Argv(0));
        return;
    }

    s = UI_Mallocz(sizeof(*s));
    s->generic.type = MTYPE_PAIRS;
    s->generic.name = UI_CopyString(Cmd_Argv(cmd_optind));
    if (name_ru)
        s->generic.name_ru = UI_CopyString(name_ru);
    s->generic.status = UI_CopyString(status);
    if (status_ru)
        s->generic.status_ru = UI_CopyString(status_ru);
    s->cvar = Cvar_WeakGet(Cmd_Argv(cmd_optind + 1));
    if (palette) {
        int count;
        const menu_named_color_t *choices = MenuColors_Palette(&count);
        /* Factory value stays available even when absent from the common
         * palette; the last entry follows arbitrary console/preset RGB. */
        int extras = numItems / 2;
        s->numItems = count + 2 + extras;
        s->color_palette = true;
        s->itemnames = UI_Mallocz(sizeof(char *) * (s->numItems + 1));
        s->itemnames_ru = UI_Mallocz(sizeof(char *) * (s->numItems + 1));
        s->itemvalues = UI_Mallocz(sizeof(char *) * (s->numItems + 1));
        for (i = 0; i < count+2; i++) {
            s->itemnames[i] = UI_CopyString(i == 0 ? "Original" : i == count+1 ? "Custom" : choices[i-1].en);
            s->itemnames_ru[i] = UI_CopyString(i == 0 ? "Исходный" : i == count+1 ? "Свой" : choices[i-1].ru);
            s->itemvalues[i] = UI_CopyString(i == 0 ? s->cvar->default_string : i == count+1 ? s->cvar->string : choices[i-1].value);
        }
        char **extra_ru = items_ru && extras ? parse_items_ru_list(items_ru, extras, Cmd_Argv(0)) : NULL;
        /* Keep the special "custom"/"global" semantics of existing menus. */
        for (i=0; i<extras; i++) {
            int at=count+1+i;
            if (i==0) { Z_Free(s->itemnames[at]); Z_Free(s->itemnames_ru[at]); Z_Free(s->itemvalues[at]); }
            s->itemnames[at]=UI_CopyString(Cmd_Argv(cmd_optind+2+i*2));
            s->itemnames_ru[at]=UI_CopyString(extra_ru ? extra_ru[i] : s->itemnames[at]);
            s->itemvalues[at]=UI_CopyString(Cmd_Argv(cmd_optind+3+i*2));
        }
        if (extra_ru) { for(i=0;i<extras;i++) Z_Free(extra_ru[i]); Z_Free(extra_ru); }
        if (extras) {
            int at=s->numItems-1;
            s->itemnames[at]=UI_CopyString("Custom RGB");
            s->itemnames_ru[at]=UI_CopyString("Свой RGB");
            s->itemvalues[at]=UI_CopyString(s->cvar->string);
        }
    } else {
        numItems /= 2;
        s->itemnames = UI_Mallocz(sizeof(char *) * (numItems + 1));
        s->itemvalues = UI_Mallocz(sizeof(char *) * (numItems + 1));
        for (i = 0; i < numItems; i++) {
            s->itemnames[i] = UI_CopyString(Cmd_Argv(cmd_optind + 2 + i * 2));
            s->itemvalues[i] = UI_CopyString(Cmd_Argv(cmd_optind + 3 + i * 2));
        }
        s->numItems = numItems;
        if (items_ru && s->numItems > 0)
            s->itemnames_ru = parse_items_ru_list(items_ru, s->numItems, Cmd_Argv(0));
    }
    if (liveupdate) {
        s->generic.flags |= QMF_LIVEUPDATE;
    }
    apply_q2prox_flags(&s->generic, q2prox, q2prox_game);
    apply_show_if(&s->generic, show_if);
    if (refresh_on_change)
        s->generic.flags |= QMF_REFRESH_ON_CHANGE;
    if (refresh_page) {
        s->generic.flags |= QMF_REFRESH_PAGE_ON_CHANGE;
        s->generic.refresh_home = menu;
    }

    Menu_AddItem(menu, s);
}

static void Parse_Range(menuFrameWork_t *menu)
{
    static const cmd_option_t o_range[] = {
        { "s:", "status" },
        { "R:", "status-ru" },
        { "N:", "name-ru" },
        { "f:", "format" },
        { "p:", "precision" },
        { "S:", "display-scale" },
        { "H",  "hide-value" },
        { "l",  "live" },
        { "x",  "q2prox" },
        { "G",  "q2prox-game" },
        { "V:", "show-if" },
        { "r",  "refresh" },
        { "Q",  "refresh-page" },
        { "z:", "zero-label" },
        { "Z:", "zero-label-ru" },
        { NULL }
    };
    menuSlider_t *s;
    char *status = NULL;
    char *status_ru = NULL;
    char *name_ru = NULL;
    char *valuefmt = NULL;
    int precision = -1;
    float displayscale = 0;
    bool hidevalue = false;
    bool liveupdate = false;
    bool q2prox = false;
    bool q2prox_game = false;
    char *show_if = NULL;
    bool refresh_on_change = false;
    bool refresh_page = false;      /* HF1 round 9: --refresh-page */
    char *zerolabel = NULL;
    char *zerolabel_ru = NULL;
    int c;

    while ((c = Cmd_ParseOptions(o_range)) != -1) {
        switch (c) {
        case 's':
            status = cmd_optarg;
            break;
        case 'R':
            status_ru = cmd_optarg;
            break;
        case 'N':
            name_ru = cmd_optarg;
            break;
        case 'f':
            valuefmt = cmd_optarg;
            break;
        case 'p':
            precision = atoi(cmd_optarg);
            break;
        case 'S':
            displayscale = Q_atof(cmd_optarg);
            break;
        case 'H':
            hidevalue = true;
            break;
        case 'l':
            liveupdate = true;
            break;
        case 'x':
            q2prox = true;
            break;
        case 'G':
            q2prox_game = true;
            break;
        case 'V':
            show_if = cmd_optarg;
            break;
        case 'r':
            refresh_on_change = true;
            break;
        case 'Q':
            refresh_page = true;
            break;
        case 'z':
            zerolabel = cmd_optarg;
            break;
        case 'Z':
            zerolabel_ru = cmd_optarg;
            break;
        default:
            return;
        }
    }

    if (Cmd_Argc() - cmd_optind < 4) {
        Com_Printf("Usage: %s <name> <cvar> <min> <max> [step]\n", Cmd_Argv(0));
        return;
    }

    s = UI_Mallocz(sizeof(*s));
    s->generic.type = MTYPE_SLIDER;
    s->generic.name = UI_CopyString(Cmd_Argv(cmd_optind));
    if (name_ru)
        s->generic.name_ru = UI_CopyString(name_ru);
    s->generic.status = UI_CopyString(status);
    if (status_ru)
        s->generic.status_ru = UI_CopyString(status_ru);
    s->cvar = Cvar_WeakGet(Cmd_Argv(cmd_optind + 1));
    s->minvalue = Q_atof(Cmd_Argv(cmd_optind + 2));
    s->maxvalue = Q_atof(Cmd_Argv(cmd_optind + 3));
    if (Cmd_Argc() - cmd_optind > 4) {
        s->step = Q_atof(Cmd_Argv(cmd_optind + 4));
    } else {
        s->step = (s->maxvalue - s->minvalue) / SLIDER_RANGE;
    }
    s->valuefmt = UI_CopyString(valuefmt);
    s->valueprecision = precision;
    s->displayscale = displayscale;
    s->hidevalue = hidevalue;
    if (zerolabel)
        s->zerolabel = UI_CopyString(zerolabel);
    if (zerolabel_ru)
        s->zerolabel_ru = UI_CopyString(zerolabel_ru);
    if (liveupdate) {
        s->generic.flags |= QMF_LIVEUPDATE;
    }
    apply_q2prox_flags(&s->generic, q2prox, q2prox_game);
    apply_show_if(&s->generic, show_if);
    if (refresh_on_change)
        s->generic.flags |= QMF_REFRESH_ON_CHANGE;
    if (refresh_page) {
        s->generic.flags |= QMF_REFRESH_PAGE_ON_CHANGE;
        s->generic.refresh_home = menu;
    }

    Menu_AddItem(menu, s);
}

static menuSound_t OpenEsportsMode(menuCommon_t *self)
{
    menuCommon_t *mode = UI_FindSettingItem(CL_EsportsActiveModeName());
    if (!mode || cl_esports_mode == ESPORTS_OFF)
        return QMS_BEEP;

    /* Keep this AVFX page on the stack, including any unsaved slot names. */
    menuFrameWork_t *profile = mode->parent;
    UI_PushMenu(profile);
    if (uis.activeMenu != profile)
        return QMS_BEEP;
    Menu_SetFocus(mode);
    UI_TraceStart(NULL, mode);
    return QMS_SILENT;
}

static void AddAVFXEsportsLink(menuFrameWork_t *menu)
{
    const char *name = menu->name;
    if (strcmp(name, "q2prox_presets") && strcmp(name, "q2prox_avfx") &&
        strcmp(name, "q2prox_avfx_generator") &&
        strncmp(name, "q2prox_avfx_presets", strlen("q2prox_avfx_presets")) &&
        strncmp(name, "q2prox_avfx_contact_", strlen("q2prox_avfx_contact_")))
        return;

    menuAction_t *link = UI_Mallocz(sizeof(*link));
    link->generic.type = MTYPE_ACTION;
    link->generic.activate = OpenEsportsMode;
    link->generic.uiFlags = UI_CENTER;
    link->generic.flags = QMF_AVFX_ESPORTS_LINK | QMF_HIDDEN | QMF_CUSTOM_COLOR;
    link->generic.color.u32 = MakeColor(255, 202, 102, 255);
    link->generic.name = UI_CopyString("AVFX is off in competitive mode. Settings...");
    link->generic.name_ru = UI_CopyString("AVFX отключены в киберспортивном режиме. Настройки...");
    link->generic.status = UI_CopyString("To restore AVFX, set Session mode to Off for this mod.");
    link->generic.status_ru = UI_CopyString("Чтобы вернуть AVFX, в строке «Режим игры» выбери «Выключено».");
    Menu_AddItem(menu, link);
}

static void Parse_Action(menuFrameWork_t *menu)
{
    static const cmd_option_t o_action[] = {
        { "a", "align" },
        { "L", "align-label" },
        { "B", "bold" },
        { "C:", "color" },
        { "r", "refresh" },
        { "s:", "status" },
        { "R:", "status-ru" },
        { "N:", "name-ru" },
        { "l", "live" },
        { "x", "q2prox" },
        { "G", "q2prox-game" },
        { "V:", "show-if" },
        { NULL }
    };
    menuAction_t *a;
    int uiFlags = UI_CENTER;
    char *status = NULL;
    char *status_ru = NULL;
    char *name_ru = NULL;
    char *text_color = NULL;
    bool bold = false;
    bool refresh = false;
    bool q2prox = false;
    bool q2prox_game = false;
    char *show_if = NULL;
    int c;

    while ((c = Cmd_ParseOptions(o_action)) != -1) {
        switch (c) {
        case 'a':
            uiFlags = UI_LEFT | UI_ALTCOLOR;
            break;
        case 'L':
            /* Q2PRO-X 2026-05-15 — `--align-label`: render the action
             * row's text at the same x-column as range/slider row
             * labels (right-anchored at x + LCOLUMN_OFFSET in
             * Action_Draw).  Use for inline "value-button" rows that
             * sit between range rows and must line up with their
             * labels (e.g. "Масштаб HUD: авто" reset rows in
             * g_interface_size).  Default action rows still centre. */
            uiFlags = UI_RIGHT | UI_ALTCOLOR;
            break;
        case 'B':
            bold = true;
            break;
        case 'C':
            text_color = cmd_optarg;
            break;
        case 'r':
            refresh = true;
            break;
        case 's':
            status = cmd_optarg;
            break;
        case 'R':
            status_ru = cmd_optarg;
            break;
        case 'N':
            name_ru = cmd_optarg;
            break;
        case 'l':
            /* Action rows have no continuous cvar value to refresh, but
             * accepting --live keeps menu scripts robust if a row is copied
             * from range/toggle syntax. */
            break;
        case 'x':
            q2prox = true;
            break;
        case 'G':
            q2prox_game = true;
            break;
        case 'V':
            show_if = cmd_optarg;
            break;
        default:
            return;
        }
    }

    if (Cmd_Argc() - cmd_optind < 2) {
        Com_Printf("Usage: %s <name> <command>\n", Cmd_Argv(0));
        return;
    }

#if !USE_MAPGEN
    /* Preserve the shared menu files, but do not advertise an excluded
     * distribution feature. AVFX preset generation is unrelated. */
    if (!strcmp(Cmd_Argv(cmd_optind + 1), "pushmenu") &&
        !strcmp(Cmd_Argv(cmd_optind + 2), "q2prox_mapgen"))
        return;
#endif

    a = UI_Mallocz(sizeof(*a));
    a->generic.type = MTYPE_ACTION;
    a->generic.name = UI_CopyString(Cmd_Argv(cmd_optind));
    if (name_ru)
        a->generic.name_ru = UI_CopyString(name_ru);
    a->generic.activate = Activate;
    a->generic.uiFlags = uiFlags;
    a->generic.status = UI_CopyString(status);
    if (status_ru)
        a->generic.status_ru = UI_CopyString(status_ru);
    a->cmd = UI_CopyString(Cmd_ArgsFrom(cmd_optind + 1));
    a->refresh = refresh;
    apply_text_style(&a->generic, text_color, bold, Cmd_Argv(0));
    apply_q2prox_flags(&a->generic, q2prox, q2prox_game);
    apply_show_if(&a->generic, show_if);

    Menu_AddItem(menu, a);
}

static void Parse_Bitmap(menuFrameWork_t *menu)
{
    static const cmd_option_t o_bitmap[] = {
        { "s:", "status" },
        { "R:", "status-ru" },
        { "N:", "altname" },
        { NULL }
    };
    menuBitmap_t *b;
    /* Bitmap items don't carry a visible text label — `name-ru` is
     * not applicable here.  `altname` (the alt-image filename) keeps
     * the existing short char 'N'. */
    char *status = NULL, *status_ru = NULL, *altname = NULL;
    int c;

    while ((c = Cmd_ParseOptions(o_bitmap)) != -1) {
        switch (c) {
        case 's':
            status = cmd_optarg;
            break;
        case 'R':
            status_ru = cmd_optarg;
            break;
        case 'N':
            altname = cmd_optarg;
            break;
        default:
            return;
        }
    }

    if (Cmd_Argc() - cmd_optind < 2) {
        Com_Printf("Usage: %s <name> <command>\n", Cmd_Argv(0));
        return;
    }

    b = UI_Mallocz(sizeof(*b));
    b->generic.type = MTYPE_BITMAP;
    b->generic.activate = Activate;
    b->generic.status = UI_CopyString(status);
    if (status_ru)
        b->generic.status_ru = UI_CopyString(status_ru);
    b->cmd = UI_CopyString(Cmd_ArgsFrom(cmd_optind + 1));
    b->pics[0] = R_RegisterPic(Cmd_Argv(cmd_optind));
    if (!altname)
        altname = va("%s_sel", Cmd_Argv(cmd_optind));
    b->pics[1] = R_RegisterPic(altname);
    R_GetPicSize(&b->generic.width, &b->generic.height, b->pics[0]);

    Menu_AddItem(menu, b);
}

static void Parse_Bind(menuFrameWork_t *menu)
{
    static const cmd_option_t o_bind[] = {
        { "s:", "status" },
        { "H:", "show-if" },
        { "R:", "status-ru" },
        { "N:", "name-ru" },
        { "S:", "altstatus" },
        /* Q2PRO-X: Russian counterpart for the keybind capture prompt
         * shown while waiting for the user to press a key. Picked up
         * by Keybind_DoEnter() when CL_RussianDisplayEnabled() is true. */
        { "T:", "altstatus-ru" },
        /* Q2PRO-X: bind rows carry --q2prox like every other row.  Without it
         * Cmd_ParseOptions rejected the option and Parse_Bind returned, which
         * dropped the whole row - the Performance HUD toggle key has never
         * been in the menu, and the console said so on every start. */
        { "x",  "q2prox" },
        { NULL }
    };
    menuKeybind_t *k;
    const char *show_if = NULL;
    bool q2prox = false;
    const char *status = "Press Enter to change, Backspace to clear";
    const char *status_ru = NULL;
    const char *name_ru = NULL;
    const char *altstatus = "Press the desired key, Escape to cancel";
    const char *altstatus_ru = NULL;
    int c;

    while ((c = Cmd_ParseOptions(o_bind)) != -1) {
        switch (c) {
        case 'H':
            show_if = cmd_optarg;
            break;
        case 's':
            status = cmd_optarg;
            break;
        case 'R':
            status_ru = cmd_optarg;
            break;
        case 'N':
            name_ru = cmd_optarg;
            break;
        case 'S':
            altstatus = cmd_optarg;
            break;
        case 'T':
            altstatus_ru = cmd_optarg;
            break;
        case 'x':
            q2prox = true;
            break;
        default:
            return;
        }
    }

    if (Cmd_Argc() - cmd_optind < 2) {
        Com_Printf("Usage: %s <name> <command>\n", Cmd_Argv(0));
        return;
    }

    k = UI_Mallocz(sizeof(*k));
    k->generic.type = MTYPE_KEYBIND;
    k->generic.name = UI_CopyString(Cmd_Argv(cmd_optind));
    if (name_ru)
        k->generic.name_ru = UI_CopyString(name_ru);
    k->generic.uiFlags = UI_CENTER;
    k->generic.status = UI_CopyString(status);
    if (status_ru)
        k->generic.status_ru = UI_CopyString(status_ru);
    k->cmd = UI_CopyString(Cmd_ArgsFrom(cmd_optind + 1));
    k->altstatus = UI_CopyString(altstatus);
    if (altstatus_ru)
        k->altstatus_ru = UI_CopyString(altstatus_ru);
    apply_q2prox_flags(&k->generic, q2prox, false);
    apply_show_if(&k->generic, show_if);

    Menu_AddItem(menu, k);
}

/* A cvar-backed key chord. Unlike an ordinary `bind`, modifier presses are
 * accumulated and capture finishes only when the principal key is pressed. */
static void Parse_Chord(menuFrameWork_t *menu)
{
    static const cmd_option_t o_chord[] = {
        { "s:", "status" },
        { "R:", "status-ru" },
        { "N:", "name-ru" },
        { "S:", "altstatus" },
        { "T:", "altstatus-ru" },
        { "x",  "q2prox" },
        { NULL }
    };
    menuKeybind_t *k;
    bool q2prox = false;
    const char *status = "Press Enter to change, Backspace to clear";
    const char *status_ru = NULL;
    const char *name_ru = NULL;
    const char *altstatus = "Press a key combination, Escape to cancel";
    const char *altstatus_ru = NULL;
    int c;

    while ((c = Cmd_ParseOptions(o_chord)) != -1) {
        switch (c) {
        case 's': status = cmd_optarg; break;
        case 'R': status_ru = cmd_optarg; break;
        case 'N': name_ru = cmd_optarg; break;
        case 'S': altstatus = cmd_optarg; break;
        case 'T': altstatus_ru = cmd_optarg; break;
        case 'x': q2prox = true; break;
        default: return;
        }
    }

    if (Cmd_Argc() - cmd_optind < 2) {
        Com_Printf("Usage: %s <name> <cvar>\n", Cmd_Argv(0));
        return;
    }

    k = UI_Mallocz(sizeof(*k));
    k->generic.type = MTYPE_KEYBIND;
    k->generic.name = UI_CopyString(Cmd_Argv(cmd_optind));
    if (name_ru)
        k->generic.name_ru = UI_CopyString(name_ru);
    k->generic.uiFlags = UI_CENTER;
    k->generic.status = UI_CopyString(status);
    if (status_ru)
        k->generic.status_ru = UI_CopyString(status_ru);
    k->chord_cvar = Cvar_WeakGet(Cmd_Argv(cmd_optind + 1));
    k->altstatus = UI_CopyString(altstatus);
    if (altstatus_ru)
        k->altstatus_ru = UI_CopyString(altstatus_ru);
    apply_q2prox_flags(&k->generic, q2prox, false);

    Menu_AddItem(menu, k);
}

static void Parse_Savegame(menuFrameWork_t *menu, menuType_t type)
{
    menuAction_t *a;
    char *status = NULL;
    char *status_ru = NULL;
    char *name_ru = NULL;
    int c;

    while ((c = Cmd_ParseOptions(o_common)) != -1) {
        switch (c) {
        case 'Q':
            Com_WPrintf("%s: --refresh-page applies to value rows only; ignored\n", Cmd_Argv(0));
            break;
        case 's':
            status = cmd_optarg;
            break;
        case 'R':
            status_ru = cmd_optarg;
            break;
        case 'N':
            name_ru = cmd_optarg;
            break;
        case 'I':
            /* --items-ru is meaningless for savegame slots (slot
             * names are user data); accept-and-ignore so the parser
             * doesn't reject the option. */
            break;
        default:
            return;
        }
    }

    if (Cmd_Argc() - cmd_optind < 1) {
        Com_Printf("Usage: %s <dir>\n", Cmd_Argv(0));
        return;
    }

    a = UI_Mallocz(sizeof(*a));
    a->generic.type = type;
    a->generic.name = UI_CopyString("<EMPTY>");
    a->generic.activate = Activate;
    a->generic.uiFlags = UI_CENTER;
    a->generic.status = UI_CopyString(status);
    if (status_ru)
        a->generic.status_ru = UI_CopyString(status_ru);
    /* Q2PRO-X: savegame slot names are runtime-refreshed user data,
     * not localizable — accept --name-ru to keep parser uniform but
     * deliberately drop the value. */
    (void)name_ru;
    a->cmd = UI_CopyString(Cmd_Argv(cmd_optind));

    if (type == MTYPE_LOADGAME)
        a->generic.flags |= QMF_GRAYED;

    Menu_AddItem(menu, a);
}

static void Parse_Toggle(menuFrameWork_t *menu)
{
    static const char *const yes_no_names[] = { "no", "yes", NULL };
    menuSpinControl_t *s;
    bool negate = false;
    bool liveupdate = false;
    bool q2prox = false;
    bool q2prox_game = false;
    char *show_if = NULL;
    bool refresh_on_change = false;
    bool refresh_page = false;      /* HF1 round 9: --refresh-page */
    menuType_t type = MTYPE_TOGGLE;
    int c, bit = 0;
    char *b, *status = NULL, *status_ru = NULL, *name_ru = NULL;
    char *items_ru = NULL;

    while ((c = Cmd_ParseOptions(o_common)) != -1) {
        switch (c) {
        case 's':
            status = cmd_optarg;
            break;
        case 'R':
            status_ru = cmd_optarg;
            break;
        case 'N':
            name_ru = cmd_optarg;
            break;
        case 'I':
            items_ru = cmd_optarg;
            break;
        case 'l':
            liveupdate = true;
            break;
        case 'x':
            q2prox = true;
            break;
        case 'G':
            q2prox_game = true;
            break;
        case 'V':
            show_if = cmd_optarg;
            break;
        case 'r':
            refresh_on_change = true;
            break;
        case 'Q':
            refresh_page = true;
            break;
        default:
            return;
        }
    }

    if (Cmd_Argc() - cmd_optind < 2) {
        Com_Printf("Usage: %s <name> <cvar> [~][bit]\n", Cmd_Argv(0));
        return;
    }

    b = Cmd_Argv(cmd_optind + 2);
    if (*b == '~') {
        negate = true;
        b++;
    }
    if (*b) {
        bit = Q_atoi(b);
        if (bit < 0 || bit >= 32) {
            Com_Printf("Invalid bit number: %d\n", bit);
            return;
        }
        type = MTYPE_BITFIELD;
    }

    s = UI_Mallocz(sizeof(*s));
    s->generic.type = type;
    s->generic.name = UI_CopyString(Cmd_Argv(cmd_optind));
    if (name_ru)
        s->generic.name_ru = UI_CopyString(name_ru);
    s->generic.status = UI_CopyString(status);
    if (status_ru)
        s->generic.status_ru = UI_CopyString(status_ru);
    s->cvar = Cvar_WeakGet(Cmd_Argv(cmd_optind + 1));
    s->itemnames = (char **)yes_no_names;
    s->numItems = 2;
    if (items_ru)
        s->itemnames_ru = parse_items_ru_list(items_ru, 2, Cmd_Argv(0));
    s->negate = negate;
    s->mask = 1U << bit;
    if (liveupdate) {
        s->generic.flags |= QMF_LIVEUPDATE;
    }
    apply_q2prox_flags(&s->generic, q2prox, q2prox_game);
    apply_show_if(&s->generic, show_if);
    if (refresh_on_change)
        s->generic.flags |= QMF_REFRESH_ON_CHANGE;
    if (refresh_page) {
        s->generic.flags |= QMF_REFRESH_PAGE_ON_CHANGE;
        s->generic.refresh_home = menu;
    }

    Menu_AddItem(menu, s);
}

static void Parse_Field(menuFrameWork_t *menu)
{
    /* Q2PRO-X 2026-05-18 — accept `--q2prox` / `-x` on `field` widgets
     * (lights the `(X)` badge in guided mode).  Previously absent from
     * o_field[], which made `Cmd_ParseOptions` return '?' on the flag
     * and the parser's `default: return;` silently dropped the entire
     * field row from the menu.  The other widget parsers
     * (action / toggle / range / pairs / strings / values / bind /
     * loadgame / blank / bitmap) all carry `--q2prox` already; field
     * was the lone holdout. */
    static const cmd_option_t o_field[] = {
        { "c", "center" },
        { "i", "integer" },
        { "n", "numeric" },
        { "s:", "status" },
        { "R:", "status-ru" },
        { "N:", "name-ru" },
        { "w:", "width" },
        { "x", "q2prox" },
        { "G", "q2prox-game" },
        { NULL }
    };
    menuField_t *f;
    bool center = false;
    bool q2prox = false;
    bool q2prox_game = false;
    char *show_if = NULL;
    bool refresh_on_change = false;
    int flags = 0;
    char *status = NULL;
    char *status_ru = NULL;
    char *name_ru = NULL;
    int width = 16;
    int c;

    while ((c = Cmd_ParseOptions(o_field)) != -1) {
        switch (c) {
        case 'c':
            center = true;
            break;
        case 'i':
        case 'n':
            flags |= QMF_NUMBERSONLY;
            break;
        case 's':
            status = cmd_optarg;
            break;
        case 'R':
            status_ru = cmd_optarg;
            break;
        case 'N':
            name_ru = cmd_optarg;
            break;
        case 'w':
            width = Q_atoi(cmd_optarg);
            if (width < 1 || width > 32) {
                Com_Printf("Invalid width\n");
                return;
            }
            break;
        case 'x':
            q2prox = true;
            break;
        case 'G':
            q2prox_game = true;
            break;
        case 'V':
            show_if = cmd_optarg;
            break;
        case 'r':
            refresh_on_change = true;
            break;
        default:
            return;
        }
    }

    f = UI_Mallocz(sizeof(*f));
    f->generic.type = MTYPE_FIELD;
    f->generic.name = center ? NULL : UI_CopyString(Cmd_Argv(cmd_optind));
    if (name_ru && !center)
        f->generic.name_ru = UI_CopyString(name_ru);
    f->generic.status = UI_CopyString(status);
    if (status_ru)
        f->generic.status_ru = UI_CopyString(status_ru);
    f->generic.flags = flags;
    apply_q2prox_flags(&f->generic, q2prox, q2prox_game);
    apply_show_if(&f->generic, show_if);
    (void)refresh_on_change;
    f->cvar = Cvar_WeakGet(Cmd_Argv(center ? cmd_optind : cmd_optind + 1));
    f->width = width;

    Menu_AddItem(menu, f);
}

static void Parse_CustomPresetName(menuFrameWork_t *menu)
{
    static const cmd_option_t o_custom_name[] = {
        { "s:", "status" },
        { "R:", "status-ru" },
        { "B",  "bold" },
        { "C:", "color" },
        { "g",  "global" },
        { "m",  "musical" },
        { "k",  "contact" },
        { "L",  "lighting" },
        { "V",  "visibility" },
        { NULL }
    };
    char *status = NULL;
    char *status_ru = NULL;
    char *text_color = "#a9c7db";
    bool bold = true;
    bool global_scope = false;
    bool musical = false;
    /* Q2PRO-X 1.6 — the Player Contact preset domain is DISJOINT from the
     * ordinary AVFX one: its own registry, its own files, its own name cvars.
     * It reuses this widget only for the shared look and the rename field. */
    bool contact = false;
    bool lighting = false;
    bool visibility = false;
    int c;

    while ((c = Cmd_ParseOptions(o_custom_name)) != -1) {
        switch (c) {
        case 's':
            status = cmd_optarg;
            break;
        case 'R':
            status_ru = cmd_optarg;
            break;
        case 'B':
            bold = true;
            break;
        case 'C':
            text_color = cmd_optarg;
            break;
        case 'g':
            global_scope = true;
            break;
        case 'm':
            musical = true;
            break;
        case 'k':
            contact = true;
            break;
        case 'V':
            visibility = true;
            break;
        case 'L':
            lighting = true;
            break;
        default:
            return;
        }
    }

    if (Cmd_Argc() - cmd_optind < 1) {
        Com_Printf("Usage: %s [--global] [--musical] [--contact] <slot>\n",
                   Cmd_Argv(0));
        return;
    }

    const int slot = Q_atoi(Cmd_Argv(cmd_optind));
    if ((lighting && visibility) || ((lighting || visibility) && (contact || musical || global_scope)))
        return;
    const int max_slots = visibility ? Q2PX_VISIBILITY_SLOTS : lighting ? Q2PX_LIGHTING_SLOTS : contact ? Q2PX_CONTACT_GLOBAL_SLOTS
                        : musical ? AVFX_CUSTOM_PRESET_MUSIC_SLOTS
                                  : AVFX_CUSTOM_PRESET_REGULAR_SLOTS;
    if (slot < 1 || slot > max_slots) {
        Com_Printf("%s: slot must be 1..%d\n", Cmd_Argv(0), max_slots);
        return;
    }

    menuField_t *f = UI_Mallocz(sizeof(*f));
    f->generic.type = MTYPE_FIELD;
    f->generic.id = slot;
    f->generic.name = UI_CopyString(va((lighting || visibility) ? "User %d" : contact ? "Contact %d"
        : musical ? (global_scope ? "Global Music %d" : "Music %d")
        : (global_scope ? "Global %d" : "Custom %d"), slot));
    f->generic.name_ru = UI_CopyString(va((lighting || visibility) ? "Пользовательский %d" : contact ? "Контакты %d"
        : musical ? (global_scope ? "Глобальный музыкальный %d" : "Музыкальный %d")
        : (global_scope ? "Глобальный %d" : "Пользовательский %d"), slot));
    f->generic.status = UI_CopyString(status ? status :
        "Choose Rename (or double-click the title), edit it, then press Enter to save the name into this user preset cfg.");
    f->generic.status_ru = UI_CopyString(status_ru ? status_ru :
        "Выберите «Переименовать» (или дважды кликните по названию), отредактируйте имя и нажмите Enter для сохранения в cfg пресета.");
    f->generic.flags = QMF_SECTION_HEADER | QMF_AVFX_CUSTOM_PRESET_NAME;
    if (global_scope || contact || lighting || visibility)
        f->generic.flags |= QMF_AVFX_CUSTOM_PRESET_GLOBAL;
    if (musical)
        f->generic.flags |= QMF_AVFX_CUSTOM_PRESET_MUSICAL;
    if (visibility)
        f->generic.flags |= QMF_VISIBILITY_PRESET_NAME;
    if (lighting)
        f->generic.flags |= QMF_LIGHTING_PRESET_NAME;
    if (contact)
        f->generic.flags |= QMF_AVFX_CONTACT_PRESET_NAME;
    apply_text_style(&f->generic, text_color, bold, Cmd_Argv(0));
    const avfx_custom_preset_scope_t scope = musical
        ? (global_scope ? AVFX_CUSTOM_PRESET_MUSIC_GLOBAL
                        : AVFX_CUSTOM_PRESET_MUSIC_MOD)
        : (global_scope ? AVFX_CUSTOM_PRESET_GLOBAL : AVFX_CUSTOM_PRESET_MOD);
    f->cvar = Cvar_WeakGet(visibility ? CL_VisibilityPreset_SlotNameCvar(slot) : lighting ? CL_LightingPreset_SlotNameCvar(slot) : contact
        ? CL_AVFX_ContactPreset_SlotNameCvar(slot)
        : CL_AVFX_CustomPresetNameCvarScoped(scope, slot));
    f->width = 32;

    Menu_AddItem(menu, f);
}

static void Parse_Blank(menuFrameWork_t *menu, bool section)
{
    static const cmd_option_t o_blank[] = {
        { "s:", "status" },
        { "R:", "status-ru" },
        { "N:", "name-ru" },
        { "I:", "items-ru" },
        { "B",  "bold" },
        { "C:", "color" },
        { "l",  "live" },
        { "x",  "q2prox" },
        { "G",  "q2prox-game" },
        { "V:", "show-if" },
        { NULL }
    };
    menuSeparator_t *s;
    char *name_ru = NULL;
    char *text_color = NULL;
    bool bold = false;
    bool q2prox = false;
    bool q2prox_game = false;
    char *show_if = NULL;
    bool refresh_on_change = false;
    int c;

    while ((c = Cmd_ParseOptions(o_blank)) != -1) {
        switch (c) {
        case 'N':
            name_ru = cmd_optarg;
            break;
        case 'x':
            q2prox = true;
            break;
        case 'G':
            q2prox_game = true;
            break;
        case 'C':
            text_color = cmd_optarg;
            break;
        case 'B':
            bold = true;
            break;
        case 'V':
            show_if = cmd_optarg;
            break;
        case 's':
        case 'R':
        case 'I':
        case 'l':
            break;
        default:
            return;
        }
    }

    s = UI_Mallocz(sizeof(*s));
    s->generic.type = MTYPE_SEPARATOR;

    // Optional inline label argument: `blank "some legend text"` renders a
    // non-interactive right-aligned text row (Separator_Draw shows
    // generic.name when it's set). Used by the guided menu to drop a small
    // `Green (X) = Q2PRO-X feature` legend on `main` and `options` without
    // adding a clickable item or a new menu keyword. `blank` with no
    // argument keeps the historical "blank vertical space" behavior.
    if (Cmd_Argc() > cmd_optind)
        s->generic.name = UI_CopyString(Cmd_Argv(cmd_optind));
    if (name_ru)
        s->generic.name_ru = UI_CopyString(name_ru);
    if (section)
        s->generic.flags |= QMF_SECTION_HEADER;
    apply_text_style(&s->generic, text_color, bold, Cmd_Argv(0));
    apply_q2prox_flags(&s->generic, q2prox, q2prox_game);
    apply_show_if(&s->generic, show_if);
    if (refresh_on_change)
        s->generic.flags |= QMF_REFRESH_ON_CHANGE;

    Menu_AddItem(menu, s);
}

static void Parse_Background(menuFrameWork_t *menu)
{
    char *s = Cmd_Argv(1);

    if (SCR_ParseColor(s, &menu->color)) {
        menu->image = 0;
        menu->transparent = menu->color.u8[3] != 255;
    } else {
        menu->image = R_RegisterPic(s);
        menu->transparent = R_GetPicSize(NULL, NULL, menu->image);
    }
}

static void Parse_Style(menuFrameWork_t *menu)
{
    static const cmd_option_t o_style[] = {
        { "c", "compact" },
        { "C", "no-compact" },
        { "t", "transparent" },
        { "T", "no-transparent" },
        { NULL }
    };
    int c;

    while ((c = Cmd_ParseOptions(o_style)) != -1) {
        switch (c) {
        case 'c':
            menu->compact = true;
            break;
        case 'C':
            menu->compact = false;
            break;
        case 't':
            menu->transparent = true;
            break;
        case 'T':
            menu->transparent = false;
            break;
        default:
            return;
        }
    }
}

static void Parse_Color(void)
{
    char *s, *c;

    if (Cmd_Argc() < 3) {
        Com_Printf("Usage: %s <state> <color>\n", Cmd_Argv(0));
        return;
    }

    s = Cmd_Argv(1);
    c = Cmd_Argv(2);

    if (!strcmp(s, "normal")) {
        SCR_ParseColor(c, &uis.color.normal);
    } else if (!strcmp(s, "active")) {
        SCR_ParseColor(c, &uis.color.active);
    } else if (!strcmp(s, "selection")) {
        SCR_ParseColor(c, &uis.color.selection);
    } else if (!strcmp(s, "disabled")) {
        SCR_ParseColor(c, &uis.color.disabled);
    } else {
        Com_Printf("Unknown state '%s'\n", s);
    }
}

static void Parse_Plaque(menuFrameWork_t *menu)
{
    if (Cmd_Argc() < 2) {
        Com_Printf("Usage: %s <plaque> [logo]\n", Cmd_Argv(0));
        return;
    }

    menu->plaque = R_RegisterPic(Cmd_Argv(1));
    if (menu->plaque) {
        R_GetPicSize(&menu->plaque_rc.width,
                     &menu->plaque_rc.height, menu->plaque);
    }

    if (Cmd_Argc() > 2) {
        menu->logo = R_RegisterPic(Cmd_Argv(2));
        if (menu->logo) {
            R_GetPicSize(&menu->logo_rc.width,
                         &menu->logo_rc.height, menu->logo);
        }
    }
}

static void Parse_Banner(menuFrameWork_t *menu)
{
    if (Cmd_Argc() < 2) {
        Com_Printf("Usage: %s <banner>\n", Cmd_Argv(0));
        return;
    }

    menu->banner = R_RegisterPic(Cmd_Argv(1));
    if (menu->banner) {
        R_GetPicSize(&menu->banner_rc.width,
                     &menu->banner_rc.height, menu->banner);
    }
}

static bool Parse_File(const char *path, int depth);
static void Parse_InjectBlock(const char *parent, int order, char **data_ptr);

static bool Parse_File_Ext(const char *path, int depth)
{
    char *raw, *data, *p, *cmd;
    int argc;
    menuFrameWork_t *menu = NULL;
#if !USE_MAPGEN
    bool skip_mapgen = false;
#endif
    int ret;

    ret = FS_LoadFile(path, (void **)&raw);
    if (!raw) {
        if (ret != Q_ERR(ENOENT) || depth) {
            Com_WPrintf("Couldn't %s %s: %s\n", depth ? "include" : "load",
                        path, Q_ErrorString(ret));
        }
        return false;
    }

    data = raw;
    COM_Compress(data);

    /* Q2PRO-X 2026-05-23 — menu line tokenization is bounded by
     * `MAX_STRING_CHARS` (1024) in `Cmd_TokenizeString`.  Lines that
     * exceed this were SILENTLY DROPPED by the engine before this
     * pre-check, leaving the affected menu row missing and the only
     * symptom a quiet `Line exceeded 1024 chars, discarded.` in the
     * dev console — easy to miss and very hard to root-cause from a
     * user-facing perspective.  Print a LOUD warning that quotes the
     * file path, line number, and the TRAILING token (which is the
     * cvar name for `toggle` / `range` / `pairs` / `values`).  The
     * line itself still cannot be parsed; this is purely a diagnostic
     * so PO/dev can shorten the status text in source. */
    int avfx_line_no = 0;
    while (*data) {
        avfx_line_no++;
        p = strchr(data, '\n');
        if (p) {
            *p = 0;
        }
        size_t avfx_line_len = strlen(data);
        if (avfx_line_len >= MAX_STRING_CHARS) {
            /* Try to recover the LAST whitespace-delimited token from the
             * line — for `toggle` / `range` / `pairs` / `values` the
             * trailing token is the cvar name, which is the most useful
             * identifier to put in the warning. */
            const char *cvar_hint = data + avfx_line_len;
            while (cvar_hint > data && cvar_hint[-1] > ' ')
                cvar_hint--;
            Com_WPrintf("Menu line in %s:%d is %zu chars (limit %d) — "
                        "ROW DROPPED.  Trailing token: %s\n",
                        path, avfx_line_no, avfx_line_len,
                        MAX_STRING_CHARS - 1,
                        *cvar_hint ? cvar_hint : "(unknown)");
        }

        Cmd_TokenizeString(data, true);

        argc = Cmd_Argc();
#if !USE_MAPGEN
        if (argc) {
            cmd = Cmd_Argv(0);
            if (!menu && !strcmp(cmd, "begin") &&
                !strcmp(Cmd_Argv(1), "q2prox_mapgen"))
                skip_mapgen = true;
            if (skip_mapgen) {
                if (!strcmp(cmd, "end"))
                    skip_mapgen = false;
                /* Use the ordinary cursor-advance path below, not continue. */
                argc = 0;
            }
        }
#endif
        if (argc) {
            cmd = Cmd_Argv(0);
            if (menu) {
                if (!strcmp(cmd, "end")) {
                    if (menu->nitems) {
                        List_Append(&ui_menus, &menu->entry);
                    } else {
                        Com_WPrintf("Menu entry without items\n");
                        menu->free(menu);
                    }
                    menu = NULL;
                } else if (!strcmp(cmd, "title")) {
                    Z_Free(menu->title);
                    menu->title = UI_CopyString(Cmd_Argv(1));
                } else if (!strcmp(cmd, "title-ru")) {
                    /* Q2PRO-X 2026-04-26: Russian menu title.  Picked
                     * up by Menu_ResolveTitle() at draw time when
                     * CL_MenuRussianDisplayEnabled() is true. */
                    Z_Free(menu->title_ru);
                    menu->title_ru = UI_CopyString(Cmd_Argv(1));
                } else if (!strcmp(cmd, "plaque")) {
                    Parse_Plaque(menu);
                } else if (!strcmp(cmd, "banner")) {
                    Parse_Banner(menu);
                } else if (!strcmp(cmd, "background")) {
                    Parse_Background(menu);
                } else if (!strcmp(cmd, "style")) {
                    Parse_Style(menu);
                } else if (!strcmp(cmd, "values")) {
                    Parse_Spin(menu, MTYPE_SPINCONTROL);
                } else if (!strcmp(cmd, "strings")) {
                    Parse_Spin(menu, MTYPE_STRINGS);
                } else if (!strcmp(cmd, "pairs")) {
                    Parse_Pairs(menu);
                } else if (!strcmp(cmd, "range")) {
                    Parse_Range(menu);
                } else if (!strcmp(cmd, "action")) {
                    Parse_Action(menu);
                } else if (!strcmp(cmd, "bitmap")) {
                    Parse_Bitmap(menu);
                } else if (!strcmp(cmd, "bind")) {
                    Parse_Bind(menu);
                } else if (!strcmp(cmd, "chord")) {
                    Parse_Chord(menu);
                } else if (!strcmp(cmd, "savegame")) {
                    Parse_Savegame(menu, MTYPE_SAVEGAME);
                } else if (!strcmp(cmd, "loadgame")) {
                    Parse_Savegame(menu, MTYPE_LOADGAME);
                } else if (!strcmp(cmd, "toggle")) {
                    Parse_Toggle(menu);
                } else if (!strcmp(cmd, "field")) {
                    Parse_Field(menu);
                } else if (!strcmp(cmd, "custompresetname")) {
                    Parse_CustomPresetName(menu);
                } else if (!strcmp(cmd, "blank")) {
                    Parse_Blank(menu, false);
                } else if (!strcmp(cmd, "section")) {
                    Parse_Blank(menu, true);
                } else {
                    Com_WPrintf("Unknown keyword '%s'\n", cmd);
                }
            } else {
                if (!strcmp(cmd, "begin")) {
                    char *s = Cmd_Argv(1);
                    if (!*s) {
                        Com_WPrintf("Expected menu name after '%s'\n", cmd);
                        break;
                    }
                    menu = UI_FindMenu(s);
                    if (menu) {
                        List_Remove(&menu->entry);
                        if (menu->free) {
                            menu->free(menu);
                        }
                    }
                    menu = UI_Mallocz(sizeof(*menu));
                    menu->name = UI_CopyString(s);
                    menu->push = Menu_Push;
                    menu->pop = Menu_Pop;
                    menu->free = Menu_Free;
                    menu->image = uis.backgroundHandle;
                    menu->color.u32 = uis.color.background.u32;
                    menu->transparent = uis.transparent;
                    if (!COM_CompareExtension(path, ".menu2"))
                        AddAVFXEsportsLink(menu);
                } else if (!strcmp(cmd, "inject")) {
                    char *parent_name = Cmd_Argv(1);
                    int order = Q_atoi(Cmd_Argv(2));
                    if (!*parent_name) {
                        Com_WPrintf("Expected menu name after 'inject'\n");
                    } else if (p) {
                        data = p + 1;
                        Parse_InjectBlock(parent_name, order, &data);
                        // data already advanced past endinject
                        continue;
                    }
                } else if (!strcmp(cmd, "include")) {
                    char *s = Cmd_Argv(1);
                    if (!*s) {
                        Com_WPrintf("Expected file name after '%s'\n", cmd);
                        break;
                    }
                    if (depth == 16) {
                        Com_WPrintf("Includes too deeply nested\n");
                    } else {
                        Parse_File_Ext(s, depth + 1);
                    }
                } else if (!strcmp(cmd, "color")) {
                    Parse_Color();
                } else if (!strcmp(cmd, "background")) {
                    char *s = Cmd_Argv(1);

                    if (SCR_ParseColor(s, &uis.color.background)) {
                        uis.backgroundHandle = 0;
                        uis.transparent = uis.color.background.u8[3] != 255;
                    } else {
                        uis.backgroundHandle = R_RegisterPic(s);
                        uis.transparent = R_GetPicSize(NULL, NULL, uis.backgroundHandle);
                    }
                } else if (!strcmp(cmd, "font")) {
                    uis.fontHandle = R_RegisterFont(Cmd_Argv(1));
                } else if (!strcmp(cmd, "cursor")) {
                    uis.cursorHandle = R_RegisterPic(Cmd_Argv(1));
                    R_GetPicSize(&uis.cursorWidth,
                                 &uis.cursorHeight, uis.cursorHandle);
                } else if (!strcmp(cmd, "weapon")) {
                    Cmd_ArgvBuffer(1, uis.weaponModel, sizeof(uis.weaponModel));
                } else {
                    Com_WPrintf("Unknown keyword '%s'\n", cmd);
                    break;
                }
            }
        }

        if (!p) {
            break;
        }

        data = p + 1;
    }

    FS_FreeFile(raw);

    if (menu) {
        Com_WPrintf("Menu entry without 'end' terminator\n");
        menu->free(menu);
    }

    return true;
}

static bool Parse_File(const char *path, int depth)
{
    return Parse_File_Ext(path, depth);
}

/*
============
Inject system: allows secondary .menu files to insert items into
menus defined in the primary q2pro.menu.

Syntax in .menu files:
    inject <parent_menu_name> <order>
        <menu items...>
    endinject

Items are collected, then after all files are loaded,
UI_ProcessInjections() inserts them into the named parent menus.
============
*/

#define MAX_INJECTS 64

typedef struct {
    char parent[64];
    int order;
    // Collected items stored in a temporary menu framework.
    menuFrameWork_t *temp_menu;
} inject_entry_t;

static inject_entry_t s_injects[MAX_INJECTS];
static int s_num_injects;

static void Parse_InjectBlock(const char *parent, int order, char **data_ptr)
{
    if (s_num_injects >= MAX_INJECTS) {
        Com_WPrintf("Too many inject blocks (max %d)\n", MAX_INJECTS);
        return;
    }

    inject_entry_t *inj = &s_injects[s_num_injects];
    Q_strlcpy(inj->parent, parent, sizeof(inj->parent));
    inj->order = order;

    menuFrameWork_t *menu = UI_Mallocz(sizeof(*menu));
    menu->name = UI_CopyString("_inject_temp");
    menu->push = Menu_Push;
    menu->pop = Menu_Pop;
    menu->free = Menu_Free;
    menu->image = uis.backgroundHandle;
    menu->color.u32 = uis.color.background.u32;
    menu->transparent = uis.transparent;
    inj->temp_menu = menu;

    char *data = *data_ptr;
    while (data && *data) {
        char *p = strchr(data, '\n');
        if (p)
            *p = 0;

        Cmd_TokenizeString(data, true);
        int argc = Cmd_Argc();
        if (argc) {
            char *cmd = Cmd_Argv(0);
            if (!strcmp(cmd, "endinject")) {
                if (p) data = p + 1;
                else data = NULL;
                break;
            }
            // Parse menu items just like inside a begin/end block
            if (!strcmp(cmd, "values")) {
                Parse_Spin(menu, MTYPE_SPINCONTROL);
            } else if (!strcmp(cmd, "strings")) {
                Parse_Spin(menu, MTYPE_STRINGS);
            } else if (!strcmp(cmd, "pairs")) {
                Parse_Pairs(menu);
            } else if (!strcmp(cmd, "range")) {
                Parse_Range(menu);
            } else if (!strcmp(cmd, "action")) {
                Parse_Action(menu);
            } else if (!strcmp(cmd, "bitmap")) {
                Parse_Bitmap(menu);
            } else if (!strcmp(cmd, "bind")) {
                Parse_Bind(menu);
            } else if (!strcmp(cmd, "chord")) {
                Parse_Chord(menu);
            } else if (!strcmp(cmd, "toggle")) {
                Parse_Toggle(menu);
            } else if (!strcmp(cmd, "field")) {
                Parse_Field(menu);
            } else if (!strcmp(cmd, "custompresetname")) {
                Parse_CustomPresetName(menu);
            } else if (!strcmp(cmd, "blank")) {
                Parse_Blank(menu, false);
            } else if (!strcmp(cmd, "section")) {
                Parse_Blank(menu, true);
            } else {
                Com_WPrintf("Unknown keyword '%s' in inject block\n", cmd);
            }
        }

        if (!p) {
            data = NULL;
            break;
        }
        data = p + 1;
    }

    *data_ptr = data;
    s_num_injects++;
}

static void UI_ProcessInjections(void)
{
    // Track total items injected per parent menu, so later inject blocks
    // with the same order don't reverse earlier ones.
    int total_injected[MAX_INJECTS] = {0};

    for (int i = 0; i < s_num_injects; i++) {
        inject_entry_t *inj = &s_injects[i];
        menuFrameWork_t *parent = UI_FindMenu(inj->parent);
        if (!parent) {
            Com_WPrintf("inject: menu '%s' not found\n", inj->parent);
            if (inj->temp_menu->free)
                inj->temp_menu->free(inj->temp_menu);
            continue;
        }

        menuFrameWork_t *temp = inj->temp_menu;
        if (!temp->nitems) {
            if (temp->free)
                temp->free(temp);
            continue;
        }

        // Count items already injected by earlier blocks at the SAME parent
        // AND same or lower order. This ensures:
        // - same parent + same order: stable file-load order (no reversal)
        // - different order: respects the order value correctly
        int prev_injected = 0;
        for (int k = 0; k < i; k++) {
            if (!Q_stricmp(s_injects[k].parent, inj->parent) &&
                s_injects[k].order <= inj->order)
                prev_injected += total_injected[k];
        }

        int pos = inj->order + prev_injected;
        if (pos < 0) pos = 0;
        if (pos > parent->nitems) pos = parent->nitems;

        // Insert items from temp menu into parent at position 'pos'.
        for (int j = 0; j < temp->nitems; j++) {
            menuCommon_t *item = temp->items[j];
            item->parent = parent;

            // Grow parent items array
            int new_count = parent->nitems + 1;
            parent->items = Z_Realloc(parent->items,
                Q_ALIGN(new_count, 8) * sizeof(void *));

            // Shift items after insertion point
            for (int k = parent->nitems; k > pos; k--)
                parent->items[k] = parent->items[k - 1];

            parent->items[pos] = item;
            parent->nitems = new_count;
            pos++;
        }

        total_injected[i] = temp->nitems;

        // Don't free individual items since they now belong to parent.
        // Free the temp menu shell and its items array.
        Z_Free(temp->items);
        Z_Free(temp->name);
        Z_Free(temp);
    }

    s_num_injects = 0;
}

// Standalone (guided) menu filename, loaded only in mode 1.
#define Q2PROX_MENU2_NAME   "q2pro-x.menu2"
#define Q2PROX_MENU2_PATH   COM_Q2PROX_DIR "/" Q2PROX_MENU2_NAME

// Q2PRO-X 1.5 (TZ 2026-07-06): simplified standalone multiplayer menu
// profile, selected when cl_q2prox_menu_profile == "multiplayer".
// Same COM_Q2PROX_DIR base as the full guided file, so the runtime path
// is baseq2/q2pro-x/q2pro-x-mp.menu2.
#define Q2PROX_MENU2_MP_NAME   "q2pro-x-mp.menu2"
#define Q2PROX_MENU2_MP_PATH   COM_Q2PROX_DIR "/" Q2PROX_MENU2_MP_NAME

// Returns true iff `path` is present on the real filesystem (FS_LoadFile
// returns >= 0). Used to detect old menu files we intentionally ignore
// in guided mode, and to probe the standalone file before loading it.
static bool ui_menu_file_exists(const char *path)
{
    void *raw;
    int ret = FS_LoadFile(path, &raw);
    if (ret >= 0) {
        FS_FreeFile(raw);
        return true;
    }
    return false;
}

/*
 * Q2PRO-X 2026-04-26 menu localization sidecar.
 *
 * The base `q2pro.menu` is upstream-style and must not be edited for
 * the Russian-menu task; its legacy menus are localized via this
 * sidecar override loaded last.  Q2PRO-X-owned menu files
 * (q2pro-x.menu, q2pro-x.menu2) carry inline `--name-ru` /
 * `title-ru` / `--items-ru` directly.
 *
 * Sidecar syntax (one block per target menu):
 *
 *     localize <menu_name>
 *         title-ru "RU title"
 *         item-ru "EN label" "RU label"
 *         items-ru "EN label" "RU1|RU2|RU3"
 *     endlocalize
 *
 * Match-by-name semantics:
 *   - menu name lookup via UI_FindMenu();
 *   - item lookup via case-sensitive Q_strcmp on item->name (the EN
 *     label in the menu file);
 *   - items-ru: target item must be a Spin / Pairs / Toggle whose
 *     numItems matches the RU label list count, otherwise warn and
 *     skip (keep EN labels).
 *
 * Missing target menu / item warns once; never errors out the loader.
 * Never modifies the English label or the source menu file.
 */
static char **dup_items_ru_list(const char *list, int expected,
                                const char *target)
{
    return parse_items_ru_list(list, expected, target);
}

static menuCommon_t *find_item_by_name(menuFrameWork_t *menu, const char *name)
{
    if (!menu || !menu->items || !name) return NULL;
    for (int i = 0; i < menu->nitems; i++) {
        menuCommon_t *it = menu->items[i];
        if (it && it->name && !strcmp(it->name, name))
            return it;
    }
    return NULL;
}

static void Localize_Apply(menuFrameWork_t *menu, const char *cmd)
{
    if (!cmd || !*cmd) return;
    if (!strcmp(cmd, "title-ru")) {
        if (Cmd_Argc() < 2) return;
        Z_Free(menu->title_ru);
        menu->title_ru = UI_CopyString(Cmd_Argv(1));
        return;
    }
    if (!strcmp(cmd, "item-ru")) {
        if (Cmd_Argc() < 3) return;
        const char *en = Cmd_Argv(1);
        const char *ru = Cmd_Argv(2);
        menuCommon_t *it = find_item_by_name(menu, en);
        if (!it) {
            Com_DPrintf("Q2PRO-X menu: localize %s: item-ru \"%s\" "
                        "not found\n", menu->name, en);
            return;
        }
        Z_Free(it->name_ru);
        it->name_ru = UI_CopyString(ru);
        return;
    }
    bool range = !strcmp(cmd, "items-ru-from");
    if (range || !strcmp(cmd, "items-ru")) {
        if (Cmd_Argc() < 3) return;
        const char *en = Cmd_Argv(1);
        const char *ru_list = Cmd_Argv(range ? 3 : 2);
        menuCommon_t *it = find_item_by_name(menu, en);
        if (!it) {
            Com_DPrintf("Q2PRO-X menu: localize %s: items-ru \"%s\" "
                        "not found\n", menu->name, en);
            return;
        }
        if (it->type != MTYPE_SPINCONTROL && it->type != MTYPE_PAIRS
            && it->type != MTYPE_TOGGLE && it->type != MTYPE_BITFIELD
            && it->type != MTYPE_VALUES) {
            Com_DPrintf("Q2PRO-X menu: localize %s: items-ru \"%s\" "
                        "target is not a spin/pairs/toggle\n",
                        menu->name, en);
            return;
        }
        menuSpinControl_t *s = (menuSpinControl_t *)it;
        // A long bilingual selector may span several localization lines.
        if (range) {
            char *end;
            long first = strtol(Cmd_Argv(2), &end, 10);
            if (Cmd_Argc() != 4 || !*Cmd_Argv(2) || *end || first < 0 ||
                first >= s->numItems || !*ru_list) return;
            int count = 1;
            for (const char *p = ru_list; *p; p++)
                if (*p == '|') count++;
            if (count > s->numItems - first) return;
            char **labels = parse_items_ru_list(ru_list, count, en);
            if (!labels) return;
            if (!s->itemnames_ru)
                s->itemnames_ru = UI_Mallocz((s->numItems + 1) * sizeof(*labels));
            for (int i = 0; i < count; i++) {
                Z_Free(s->itemnames_ru[first+i]);
                s->itemnames_ru[first+i] = labels[i];
            }
            Z_Free(labels);
            return;
        }
        if (s->itemnames_ru) {
            for (int i = 0; i < s->numItems; i++)
                Z_Free(s->itemnames_ru[i]);
            Z_Free(s->itemnames_ru);
            s->itemnames_ru = NULL;
        }
        s->itemnames_ru = dup_items_ru_list(ru_list, s->numItems, en);
        return;
    }
    Com_DPrintf("Q2PRO-X menu: localize %s: unknown directive '%s'\n",
                menu->name, cmd);
}

static bool Parse_LocalizationFile(const char *path)
{
    void *raw = NULL;
    int len = FS_LoadFile(path, &raw);
    if (len <= 0 || !raw) {
        if (raw) FS_FreeFile(raw);
        return false;
    }

    char *data = (char *)raw;
    menuFrameWork_t *current = NULL;
    int line_no = 0;

    /* Walk lines. */
    char *p = data;
    while (p && *p) {
        char *line_start = p;
        while (*p && *p != '\n' && *p != '\r') p++;
        if (*p) { *p++ = 0; while (*p == '\n' || *p == '\r') p++; }
        line_no++;

        /* Strip leading whitespace. */
        char *t = line_start;
        while (*t == ' ' || *t == '\t') t++;
        if (!*t || *t == '#' || *t == '/') continue;

        /* Use the existing tokeniser by feeding the line through Cmd. */
        Cmd_TokenizeString(t, false);
        if (Cmd_Argc() == 0) continue;
        const char *cmd = Cmd_Argv(0);

        if (!strcmp(cmd, "localize")) {
            if (Cmd_Argc() < 2) {
                Com_WPrintf("Q2PRO-X menu localize: line %d: missing menu name\n",
                            line_no);
                continue;
            }
            current = UI_FindMenu(Cmd_Argv(1));
            if (!current)
                Com_DPrintf("Q2PRO-X menu localize: line %d: menu '%s' not found\n",
                            line_no, Cmd_Argv(1));
            continue;
        }
        if (!strcmp(cmd, "endlocalize")) {
            current = NULL;
            continue;
        }
        if (current)
            Localize_Apply(current, cmd);
    }

    FS_FreeFile(raw);
    return true;
}

/* Path of the Q2PRO-X menu localization sidecar.  Loaded LAST so it
 * patches RU metadata onto already-parsed menu objects. */
#define Q2PROX_MENU_RU_PATH  COM_Q2PROX_DIR "/q2pro-x.menu.ru"

/*
 * Classic/additive menu load path — the historical menu loader.  In
 * Q2PRO-X 1.4 this is NO LONGER a selectable mode: it runs ONLY as the
 * automatic emergency fallback when the guided standalone file
 * `q2pro-x.menu2` is missing or unreadable. (Script-level syntax errors
 * inside a present-but-malformed `q2pro-x.menu2` are NOT caught —
 * `Parse_File_Ext` tolerates unknown keywords / malformed lines and still
 * returns true. See the more detailed note in `UI_LoadScript_Guided()`
 * above.)
 * See `UI_LoadScript()` for the forced-guided + emergency-fallback flow.
 */
static void UI_LoadScript_Classic(void)
{
    s_num_injects = 0;

    // Load the primary menu file.
    Com_Printf("Loading menu: q2pro.menu\n");
    Parse_File_Ext("q2pro.menu", 0);

    // Load additional .menu files from q2pro-x/ directory (sorted).
    int count = 0;
    void **list = FS_ListFiles(COM_Q2PROX_DIR, ".menu", FS_TYPE_REAL | FS_PATH_BASE, &count);
    if (list) {
        for (int i = 0; i < count; i++) {
            const char *name = (const char *)list[i];
            char path[MAX_QPATH];
            Q_snprintf(path, sizeof(path), COM_Q2PROX_DIR "/%s", name);
            Com_Printf("Loading menu overlay: %s\n", path);
            Parse_File_Ext(path, 0);
        }
        FS_FreeList(list);
    }

    // Apply all inject blocks.
    if (s_num_injects > 0)
        Com_Printf("Processing %d menu inject(s)\n", s_num_injects);
    UI_ProcessInjections();

    /* Q2PRO-X 2026-04-26: load RU localization sidecar last so it
     * can patch RU metadata onto every menu (q2pro.menu legacy +
     * Q2PRO-X overlays).  Optional file — silently skip if absent. */
    if (ui_menu_file_exists(Q2PROX_MENU_RU_PATH)) {
        Com_Printf("Q2PRO-X: loading menu localization sidecar: %s\n",
                   Q2PROX_MENU_RU_PATH);
        Parse_LocalizationFile(Q2PROX_MENU_RU_PATH);
    }
}

/*
 * Guided/standalone menu load path.  Q2PRO-X 1.4 forces this for every
 * normal launch (cl_q2prox_menu_mode is deprecated/ignored; -q2proxmenu2
 * is a no-op explicit request).  Detects and logs the classic files as
 * ignored — they are NOT parsed — then loads only `q2pro-x/q2pro-x.menu2`.
 *
 * Returns true when the standalone file is present and opened. The
 * automatic-fallback-to-classic path triggers on MISSING or UNREADABLE
 * `q2pro-x.menu2` — i.e. when `FS_LoadFile` itself cannot deliver the
 * bytes, caught by the probe below and also by `Parse_File_Ext`
 * returning false. Script-level syntax errors inside a present-but-
 * malformed file are not caught here: `Parse_File_Ext` tolerates
 * unknown keywords / malformed lines and still returns true, so a
 * broken-but-readable menu2 will load partially rather than fall back.
 * A real parse-status propagation pass through the menu parser would
 * be its own follow-up task.
 */
static bool UI_LoadScript_Guided(void)
{
    s_num_injects = 0;

    Com_Printf("Q2PRO-X: guided menu mode forced for 1.4 (cl_q2prox_menu_mode is deprecated and ignored)\n");

    // Detect classic files and explicitly log that they are legacy and
    // ignored. We do NOT parse them — no inject blocks run, no classic
    // menus enter the ui_menus graph from them.
    if (ui_menu_file_exists("q2pro.menu"))
        Com_Printf("Q2PRO-X: classic q2pro.menu is legacy, ignored while q2pro-x.menu2 is present\n");
    if (ui_menu_file_exists(COM_Q2PROX_DIR "/q2pro-x.menu"))
        Com_Printf("Q2PRO-X: classic " COM_Q2PROX_DIR "/q2pro-x.menu is legacy, "
                   "ignored while q2pro-x.menu2 is present\n");

    /* Q2PRO-X 1.5 (TZ 2026-07-06): select the standalone menu file by
     * cl_q2prox_menu_profile.  "full" (default) -> q2pro-x.menu2;
     * "multiplayer" -> q2pro-x-mp.menu2, falling back to the full guided
     * file when the MP file is missing/unreadable.  Any other value
     * normalizes to "full".  The cvar is registered early in main.c; read
     * it idempotently via Cvar_Get so the loader is robust even if init
     * order changes (Cvar_Get returns the already-registered pointer and
     * never NULL, unlike a bare Cvar_FindVar). */
    cvar_t *profile = Cvar_Get("cl_q2prox_menu_profile", "full",
                               CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    bool want_mp = profile->string && !Q_stricmp(profile->string, "multiplayer");
    if (profile->string &&
        Q_stricmp(profile->string, "full") &&
        Q_stricmp(profile->string, "multiplayer")) {
        Com_WPrintf("Q2PRO-X: cl_q2prox_menu_profile \"%s\" is not "
                    "\"full\" or \"multiplayer\" - using the full menu\n",
                    profile->string);
    }

    // ui_menu_file_exists() returns true only when FS_LoadFile >= 0, so a
    // single probe rejects BOTH a missing and an unreadable file. When the
    // multiplayer profile is requested but its file cannot be delivered,
    // warn once and fall back to the full guided file here (NOT to the
    // emergency classic menu, which only fires if the full file is also
    // missing/unreadable below).
    const char *menu_path = Q2PROX_MENU2_PATH;
    if (want_mp) {
        if (ui_menu_file_exists(Q2PROX_MENU2_MP_PATH)) {
            menu_path = Q2PROX_MENU2_MP_PATH;
        } else {
            Com_WPrintf("Q2PRO-X: multiplayer menu file %s not found - "
                        "falling back to full guided menu %s\n",
                        Q2PROX_MENU2_MP_PATH, Q2PROX_MENU2_PATH);
        }
    }

    if (!ui_menu_file_exists(menu_path)) {
        Com_WPrintf("Q2PRO-X: guided menu file %s not found, "
                    "falling back to classic menu mode\n", menu_path);
        return false;
    }

    Com_Printf("Q2PRO-X: loading standalone menu: %s\n", menu_path);
    // Parse_File_Ext only returns false when FS_LoadFile fails to
    // deliver the file contents (missing / unreadable). A race where
    // the file disappears between the existence probe and here is
    // possible — still fall back cleanly if it does.
    if (!Parse_File_Ext(menu_path, 0)) {
        Com_WPrintf("Q2PRO-X: could not read %s, "
                    "falling back to classic menu mode\n", menu_path);
        return false;
    }

    // No sibling overlays, no inject processing in guided mode — the
    // standalone file is the whole tree. Discard any inject blocks that
    // may have slipped in (defensive; the file shouldn't contain any).
    s_num_injects = 0;

    /* Q2PRO-X 2026-04-26: same RU localization sidecar applies in
     * guided mode too (in case the user has overrides for guided-
     * mode menus they want stored in the sidecar rather than inline). */
    if (ui_menu_file_exists(Q2PROX_MENU_RU_PATH)) {
        Com_Printf("Q2PRO-X: loading menu localization sidecar: %s\n",
                   Q2PROX_MENU_RU_PATH);
        Parse_LocalizationFile(Q2PROX_MENU_RU_PATH);
    }
    return true;
}

void UI_LoadScript(void)
{
    /* Q2PRO-X 1.4 (TZ 2026-06-09) — guided/standalone is the ONLY normal
     * menu content path.  cl_q2prox_menu_mode is deprecated and its value is
     * IGNORED here: an old archived `0` no longer selects the classic menu.
     * -q2proxmenu2 is accepted only as a harmless no-op explicit guided
     * request (guided is already forced).  Classic loads ONLY as an
     * emergency fallback when the guided file is missing/unreadable
     * (UI_LoadScript_Guided returns false) — never as a user-selectable mode. */
    if (UI_LoadScript_Guided()) {
        // Mark the UI as guided so the draw layer can render the
        // per-item "(X)" Q2PRO-X feature badge for items flagged with
        // QMF_Q2PROX_BADGE. Cleared on the emergency classic load below so a
        // mid-session reload (vid_restart) starts fresh.
        uis.guided_mode_active = true;
        return;
    }

    // Emergency classic fallback ONLY — the guided file q2pro-x.menu2 is
    // missing or unreadable (UI_LoadScript_Guided already logged the
    // reason). This is NOT a supported/user-selectable mode in 1.4. Make
    // sure the guided badge is OFF so classic renders exactly as before.
    Com_WPrintf("Q2PRO-X: guided menu unavailable — loading classic menu as "
                "emergency fallback only (not a supported 1.4 menu mode)\n");
    uis.guided_mode_active = false;
    UI_LoadScript_Classic();
}
