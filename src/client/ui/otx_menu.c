/*
Copyright (C) 2026 Q2PRO-X

OpenTDM-X menus, built at runtime from the installed package's ui/menu.json
and settings/catalog.json (integration contract v1, §4). The client owns the
widgets only: sections, links, typed editors bound to cl_otx_cfg_<id>, map and
roster pickers, the per-map style table, the rotation editor, preset
administration, typed host actions and read-only status lines. Pages cannot
run console text, programs or URLs.
*/

#include "ui.h"
#include "../client.h"
#include "../otx_host.h"
#include "client/ru_input.h"

#define OTX_POOL        12
#define OTX_PAGE_ROWS   14
#define OTX_MAX_ROWS    160

typedef enum { PG_DOC, PG_MAPSTYLES, PG_MAPS, PG_PRESET, PG_NAME, PG_CONFIRM, PG_UPDATES, PG_TEXT } pg_kind_t;

typedef struct {
    menuCommon_t *it;
    const oj_node_t *visible, *enabled;
    int param;                  // bound catalog parameter, -1
    int status_src;             // >= 0: refreshed status line
    int list_index;             // row in a table editor
    int dyn;                    // DYN_*: label summarises values
    char **alloc[3];            // owned spin labels/values
    char text[200];             // status line buffer
    char label_en[64], label_ru[64];
    char fmt[32];               // slider value format
} otx_row_t;

typedef struct otx_page_s {
    menuFrameWork_t m;
    bool used, indexing;
    pg_kind_t kind;
    const oj_node_t *doc;       // PG_DOC page node
    int entry, param, preset, page;
    char title[96], title_ru[96];
    otx_row_t rows[OTX_MAX_ROWS];
    int nrows;
    unsigned seen_generation, seen_invalidate, seen_presets;
    bool lists_presets;         // shows preset names: rebuild when they change
    char preset_id[32];         // PG_PRESET: the preset itself, its index can move
    int signature;              // visible-condition results at build time
    char message[256];
    // confirm / name entry
    void (*on_yes)(struct otx_page_s *);
    char ask_en[200], ask_ru[200];
    menuField_t *name_field;
    int name_target;            // preset index to rename, -1 new
} otx_page_t;

static otx_page_t otx_root;
static otx_page_t otx_pool[OTX_POOL];
static unsigned otx_invalidate_count;

enum { ST_INSTALLED, ST_UPDATE, ST_SESSION, ST_PENDING, ST_PRESET, ST_NEXT_CHECK, ST_MESSAGE };
enum { DYN_NONE, DYN_ROSTER, DYN_TABLE, DYN_PRESET };

static bool ru(void)
{
    return OTX_RussianUI();
}

void UI_OTXInvalidate(void)
{
    otx_invalidate_count++;
}

// ---------------------------------------------------------------- page lifecycle

static void page_clear(otx_page_t *p)
{
    menuFrameWork_t *m = &p->m;
    if (uis.mouseTracker && uis.mouseTracker->parent == m)
        uis.mouseTracker = NULL;
    for (int i = 0; i < m->nitems; i++) {
        menuCommon_t *it = m->items[i];
        Z_Free(it->name);
        Z_Free(it->name_ru);
        Z_Free(it->status);
        Z_Free(it->status_ru);
        if (it->type == MTYPE_ACTION)
            Z_Free(((menuAction_t *)it)->cmd);
        Z_Free(it);
    }
    for (int r = 0; r < p->nrows; r++)
        for (int k = 0; k < 3; k++)
            if (p->rows[r].alloc[k]) {
                for (char **s = p->rows[r].alloc[k]; *s; s++)
                    Z_Free(*s);
                Z_Free(p->rows[r].alloc[k]);
            }
    Z_Free(m->items);
    m->items = NULL;
    m->nitems = 0;
    p->nrows = 0;
    p->name_field = NULL;
}

static otx_page_t *page_new(pg_kind_t kind)
{
    for (int k = 0; k < OTX_POOL; k++) {
        bool on_stack = false;
        for (int i = 0; i < uis.menuDepth; i++)
            on_stack |= uis.layers[i] == &otx_pool[k].m;
        if (!on_stack) {
            otx_page_t *p = &otx_pool[k];
            page_clear(p);
            p->kind = kind;
            p->m.book_page = kind != PG_CONFIRM && kind != PG_NAME && kind != PG_TEXT;
            p->doc = NULL;
            p->entry = p->param = p->preset = -1;
            p->page = 0;
            p->message[0] = 0;
            p->on_yes = NULL;
            p->name_target = -1;
            return p;
        }
    }
    return NULL;
}

static otx_row_t *row_of(otx_page_t *p, menuCommon_t *it)
{
    for (int r = 0; r < p->nrows; r++)
        if (p->rows[r].it == it)
            return &p->rows[r];
    return NULL;
}

static otx_page_t *page_of(menuCommon_t *it)
{
    return (otx_page_t *)it->parent;   // menuFrameWork_t is the first member
}

// ---------------------------------------------------------------- item helpers

static char *compose(const char *a, const char *b)
{
    if (!a || !*a)
        return b && *b ? UI_CopyString(b) : NULL;
    if (!b || !*b)
        return UI_CopyString(a);
    return UI_CopyString(va("%s\\n%s", a, b));
}

static otx_row_t *add_row(otx_page_t *p, size_t size, menuType_t type, const char *en, const char *rus,
                          const char *help_en, const char *help_ru)
{
    menuCommon_t *it;
    otx_row_t *row;
    if (p->nrows >= OTX_MAX_ROWS)
        return NULL;
    it = UI_Mallocz(size);
    it->type = type;
    it->name = UI_CopyString(en ? en : "");
    it->name_ru = rus && *rus ? UI_CopyString(rus) : NULL;
    it->status = help_en && *help_en ? UI_CopyString(help_en) : NULL;
    it->status_ru = help_ru && *help_ru ? UI_CopyString(help_ru) : NULL;
    if (type == MTYPE_ACTION)
        it->uiFlags = UI_CENTER;
    Menu_AddItem(&p->m, it);
    row = &p->rows[p->nrows++];
    memset(row, 0, sizeof(*row));
    row->it = it;
    row->param = -1;
    row->status_src = -1;
    row->list_index = -1;
    return row;
}

static otx_row_t *add_action(otx_page_t *p, const char *en, const char *rus, const char *help_en,
                             const char *help_ru, menuSound_t (*fn)(menuCommon_t *), int id)
{
    otx_row_t *row = add_row(p, sizeof(menuAction_t), MTYPE_ACTION, en, rus, help_en, help_ru);
    if (row) {
        row->it->activate = fn;
        row->it->id = id;
    }
    return row;
}

static void add_section(otx_page_t *p, const char *en, const char *rus)
{
    otx_row_t *row = add_row(p, sizeof(menuSeparator_t), MTYPE_SEPARATOR, en, rus, NULL, NULL);
    if (row && en && *en)
        row->it->flags |= QMF_SECTION_HEADER;
}

static void add_note(otx_page_t *p, const char *en, const char *rus)
{
    otx_row_t *row = add_row(p, sizeof(menuSeparator_t), MTYPE_SEPARATOR, en, rus, NULL, NULL);
    if (row) {
        row->it->flags |= QMF_EXPLANATION | QMF_CUSTOM_COLOR;
        row->it->color.u32 = MakeColor(160, 184, 205, 255);
        row->it->uiFlags = UI_CENTER;
    }
}

static menuSound_t act_back(menuCommon_t *it)
{
    (void)it;
    UI_PopMenu();
    return QMS_OUT;
}

static void add_back(otx_page_t *p)
{
    add_action(p, "Back", "Назад", "Return to the previous page.", "Вернуться на предыдущую страницу.", act_back, 0);
}

// Spin control with owned label/value arrays.
static otx_row_t *add_spin(otx_page_t *p, menuType_t type, const char *en, const char *rus, const char *help_en,
                           const char *help_ru, char **names, char **names_ru, char **values)
{
    otx_row_t *row = add_row(p, sizeof(menuSpinControl_t), type, en, rus, help_en, help_ru);
    menuSpinControl_t *s;
    if (!row)
        return NULL;
    s = (menuSpinControl_t *)row->it;
    s->itemnames = names;
    s->itemnames_ru = names_ru;
    s->itemvalues = values;
    row->alloc[0] = names;
    row->alloc[1] = names_ru;
    row->alloc[2] = values;
    s->numItems = 0;
    while (names[s->numItems])
        s->numItems++;
    return row;
}

static char **strv_new(int n)
{
    return UI_Mallocz(sizeof(char *) * (n + 1));
}

// ---------------------------------------------------------------- conditions

static bool host_fact(const char *name)
{
    if (!strcmp(name, "session_running"))
        return OTX_SessionRunning();
    if (!strcmp(name, "pending_changes"))
        return OTX_SessionPending();
    if (!strcmp(name, "update_available"))
        return OTX_UpdateAvailable();
    if (!strcmp(name, "update_staged"))
        return OTX_UpdateStaged();
    return false;
}

static bool cond_eval(const oj_node_t *c, int entry)
{
    const oj_node_t *n;
    if (!c)
        return true;
    if ((n = OJ_Get(c, "all"))) {
        for (int k = 0; k < OJ_Len(n); k++)
            if (!cond_eval(OJ_At(n, k), entry))
                return false;
        return true;
    }
    if ((n = OJ_Get(c, "any"))) {
        for (int k = 0; k < OJ_Len(n); k++)
            if (cond_eval(OJ_At(n, k), entry))
                return true;
        return false;
    }
    if ((n = OJ_Get(c, "not")))
        return !cond_eval(n, entry);
    if (OJ_Get(c, "host"))
        return host_fact(OJ_GetStr(c, "host", ""));
    {
        int i = OJ_Get(c, "field") ? OTX_RosterField(entry, OJ_GetStr(c, "field", "")) :
                OTX_ParamIndex(OJ_GetStr(c, "param", ""));
        const char *op = OJ_GetStr(c, "op", "eq"), *want = OJ_GetStr(c, "value", "");
        const char *have;
        char *e1, *e2;
        double a, b;
        int cmp;
        if (i < 0)
            return false;
        have = OTX_ParamValue(i);
        a = strtod(have, &e1);
        b = strtod(want, &e2);
        cmp = !*e1 && !*e2 && *have && *want ? (a > b) - (a < b) : strcmp(have, want);
        if (!strcmp(op, "eq")) return cmp == 0;
        if (!strcmp(op, "ne")) return cmp != 0;
        if (!strcmp(op, "lt")) return cmp < 0;
        if (!strcmp(op, "le")) return cmp <= 0;
        if (!strcmp(op, "gt")) return cmp > 0;
        if (!strcmp(op, "ge")) return cmp >= 0;
    }
    return false;
}

// ---------------------------------------------------------------- texts

static const char *unit_text(const char *unit, bool rus)
{
    static const char *const units[][3] = {
        { "s", "s", "с" }, { "ms", "ms", "мс" }, { "u", "u", "ед." }, { "deg", "°", "°" }, { "%", "%", "%" },
    };
    if (!unit)
        return "";
    for (int k = 0; k < q_countof(units); k++)
        if (!strcmp(unit, units[k][0]))
            return units[k][rus ? 2 : 1];
    return unit;
}

static const char *phase_text(const char *phase, bool rus)
{
    if (!strcmp(phase, "next_spawn"))
        return rus ? "Действует после ближайшего возрождения." : "Takes effect after the next respawn.";
    if (!strcmp(phase, "next_match"))
        return rus ? "Действует со следующего матча." : "Takes effect from the next match.";
    if (!strcmp(phase, "next_map"))
        return rus ? "Действует со следующей карты." : "Takes effect from the next map.";
    if (!strcmp(phase, "session"))
        return rus ? "Действует при следующем запуске игры." : "Takes effect at the next local game start.";
    return NULL;
}

// Help line of a parameter: catalog help + default + phase + behaviour-model notes.
static char *param_help(const otx_param_t *p, bool rus)
{
    char buf[1024];
    const char *phase = phase_text(p->phase, rus);
    char def[96];
    Q_snprintf(def, sizeof(def), rus ? "По умолчанию: %s%s%s." : "Default: %s%s%s.",
               OTX_OptionLabel(p, p->def, rus), p->unit && p->type != OTXT_ENUM ? " " : "",
               p->type == OTXT_ENUM ? "" : unit_text(p->unit, rus));
    Q_snprintf(buf, sizeof(buf), "%s", OJ_Lang(p->help, rus, ""));
    if (p->model_overrides) {
        for (int k = 0; k < OJ_Len(p->model_overrides); k++) {
            const oj_node_t *o = OJ_At(p->model_overrides, k);
            Q_strlcat(buf, va(rus ? " Модель поведения %s: %s." : " Behaviour model %s: %s.", o->key, OJ_Str(o, "")),
                      sizeof(buf));
        }
    }
    if (!*p->def || p->type == OTXT_MAPLIST || p->type == OTXT_MAPSTYLES)
        def[0] = 0;
    return compose(buf, va("%s%s%s", def, def[0] && phase ? " " : "", phase ? phase : ""));
}

static void label_of(const otx_param_t *p, bool rus, char *out, size_t size)
{
    Q_strlcpy(out, OJ_Lang(p->label, rus, p->id), size);
}

// ---------------------------------------------------------------- param widgets

static menuSound_t field_changed(menuCommon_t *it);

static void bind_common(otx_row_t *row, int i, const oj_node_t *item)
{
    const otx_param_t *p = &otx.params[i];
    row->param = i;
    row->enabled = OJ_Get(item, "enabled_if");
    row->visible = OJ_Get(item, "visible_if");
    Z_Free(row->it->status);
    Z_Free(row->it->status_ru);
    row->it->status = param_help(p, false);
    row->it->status_ru = param_help(p, true);
}

static void add_param(otx_page_t *p, int i, const oj_node_t *item)
{
    const otx_param_t *par = &otx.params[i];
    char en[64], rus[64];
    otx_row_t *row = NULL;
    const char *cur = OTX_ParamValue(i);
    label_of(par, false, en, sizeof(en));
    label_of(par, true, rus, sizeof(rus));

    // The search catalog only needs the row identity, labels and parameter.
    if (p->indexing) {
        row = add_action(p, en, rus, NULL, NULL, NULL, 0);
        if (row) row->param = i;
        return;
    }

    if (par->type == OTXT_BOOL) {
        char **n = strv_new(2), **r = strv_new(2), **v = strv_new(2);
        n[0] = UI_CopyString("Off"); n[1] = UI_CopyString("On");
        r[0] = UI_CopyString("Выкл"); r[1] = UI_CopyString("Вкл");
        v[0] = UI_CopyString("0"); v[1] = UI_CopyString("1");
        row = add_spin(p, MTYPE_PAIRS, en, rus, NULL, NULL, n, r, v);
    } else if (par->type == OTXT_ENUM || par->type == OTXT_MAP || par->num_special ||
               ((par->type == OTXT_INT || par->type == OTXT_FLOAT) && par->num_options)) {
        // options: enum values, or special values + the numeric grid
        int count = 0, max = par->num_options + par->num_special + 256 + 2;
        char **n = strv_new(max), **r = strv_new(max), **v = strv_new(max);
        bool have = false;
        if (par->type == OTXT_MAP) {
            for (int k = 0; k < otx.num_maps; k++) {

                n[count] = UI_CopyString(otx.maps[k].name);
                r[count] = UI_CopyString(otx.maps[k].name);
                v[count++] = UI_CopyString(otx.maps[k].id);
                have |= !strcmp(otx.maps[k].id, cur);
            }
        } else {
            for (int k = 0; k < par->num_special; k++) {
                n[count] = UI_CopyString(OJ_Lang(par->special[k].label, false, par->special[k].value));
                r[count] = UI_CopyString(OJ_Lang(par->special[k].label, true, par->special[k].value));
                v[count++] = UI_CopyString(par->special[k].value);
                have |= !strcmp(par->special[k].value, cur);
            }
            for (int k = 0; k < par->num_options; k++) {
                n[count] = UI_CopyString(OJ_Lang(par->options[k].label, false, par->options[k].value));
                r[count] = UI_CopyString(OJ_Lang(par->options[k].label, true, par->options[k].value));
                v[count++] = UI_CopyString(par->options[k].value);
                have |= !strcmp(par->options[k].value, cur);
            }
            if ((par->type == OTXT_INT || par->type == OTXT_FLOAT) && par->has_min && par->has_max) {
                double step = par->step > 0 ? par->step : 1;
                while ((par->max - par->min) / step > 200)
                    step *= 2;
                for (double x = par->min; x <= par->max + step / 1000 && count < max - 2; x += step) {
                    char num[32];
                    Q_snprintf(num, sizeof(num), "%g", x);
                    n[count] = UI_CopyString(va("%s%s%s", num, par->unit ? " " : "", unit_text(par->unit, false)));
                    r[count] = UI_CopyString(va("%s%s%s", num, par->unit ? " " : "", unit_text(par->unit, true)));
                    v[count++] = UI_CopyString(num);
                    have |= !strcmp(num, cur);
                }
            }
        }
        char unused[64];
        if (!have && (par->type == OTXT_INT || par->type == OTXT_FLOAT) &&
            OTX_ParamValidate(i, cur, NULL, unused, sizeof(unused))) {
            // a valid number between the picker steps: shown as itself, in order
            int at = count;
            for (int k = par->num_special; k < count; k++)
                if (atof(v[k]) > atof(cur)) {
                    at = k;
                    break;
                }
            for (int k = count; k > at; k--) {
                n[k] = n[k - 1];
                r[k] = r[k - 1];
                v[k] = v[k - 1];
            }
            n[at] = UI_CopyString(va("%s%s%s", cur, par->unit ? " " : "", unit_text(par->unit, false)));
            r[at] = UI_CopyString(va("%s%s%s", cur, par->unit ? " " : "", unit_text(par->unit, true)));
            v[at] = UI_CopyString(cur);
            count++;
        } else if (!have) {
            // keep a value this version does not offer, visibly
            n[count] = UI_CopyString(va("%s (not available)", cur));
            r[count] = UI_CopyString(va("%s (недоступно)", cur));
            v[count++] = UI_CopyString(cur);
        }
        row = add_spin(p, MTYPE_PAIRS, en, rus, NULL, NULL, n, r, v);
    } else if ((par->type == OTXT_INT || par->type == OTXT_FLOAT) && par->has_min && par->has_max &&
               (!par->widget || strcmp(par->widget, "number")) &&
               (par->max - par->min) / (par->step > 0 ? par->step : 1) <= 400) {
        row = add_row(p, sizeof(menuSlider_t), MTYPE_SLIDER, en, rus, NULL, NULL);
        if (row) {
            menuSlider_t *s = (menuSlider_t *)row->it;
            s->cvar = par->cvar;
            s->minvalue = par->min;
            s->maxvalue = par->max;
            s->step = par->step > 0 ? par->step : 1;
            s->valueprecision = -1;
            // The value column ends after the widest formatted value in
            // bytes; a fixed byte length puts every slider's value in one
            // column whatever the unit (leading spaces do not show).
            const char *unit = par->unit ? unit_text(par->unit, ru()) : "";
            bool pct = par->unit && !strcmp(par->unit, "%");
            int width = 12 - (int)strlen(unit) - (*unit && !pct && strcmp(par->unit, "deg") ? 1 : 0);
            Q_snprintf(row->fmt, sizeof(row->fmt), "%%%dg%s%s", width, *unit && !pct && strcmp(par->unit, "deg") ? " " : "",
                       pct ? "%%" : unit);
            s->valuefmt = row->fmt;
        }
    } else {
        // validated number or text, applied when the page is left or Enter is pressed
        row = add_row(p, sizeof(menuField_t), MTYPE_FIELD, en, rus, NULL, NULL);
        if (row) {
            menuField_t *f = (menuField_t *)row->it;
            f->width = par->type == OTXT_STRING ? 24 : 12;
            IF_Init(&f->field, f->width, OTX_VALUE_MAX - 1);
            IF_TextEvent(&f->field, cur);
            row->it->change = field_changed;
        }
    }
    if (!row)
        return;
    if (row->it->type == MTYPE_PAIRS)
        ((menuSpinControl_t *)row->it)->cvar = par->cvar;
    if (row->it->type != MTYPE_FIELD)
        row->it->flags |= QMF_LIVEUPDATE;
    bind_common(row, i, item);
    Q_strlcpy(row->label_en, en, sizeof(row->label_en));
    Q_strlcpy(row->label_ru, rus, sizeof(row->label_ru));
}

static void commit_field(otx_page_t *p, otx_row_t *row)
{
    char why[160];
    menuField_t *f = (menuField_t *)row->it;
    if (row->param < 0 || row->it->type != MTYPE_FIELD)
        return;
    if (!strcmp(f->field.text, OTX_ParamValue(row->param)))
        return;
    if (!OTX_ParamSet(row->param, f->field.text, why, sizeof(why))) {
        Q_snprintf(p->message, sizeof(p->message), ru() ? "%s: не сохранено (%s)" : "%s: not saved (%s)",
                   ru() ? row->label_ru : row->label_en, why);
        IF_Replace(&f->field, OTX_ParamValue(row->param));
    }
}

static menuSound_t field_changed(menuCommon_t *it)
{
    (void)it;
    return QMS_NOTHANDLED;
}

// ---------------------------------------------------------------- navigation actions

static void build_page(otx_page_t *p);
static int param_for(const otx_page_t *p, const oj_node_t *item);
static int visible_signature(const otx_page_t *p);
static void roster_label(int entry, bool rus, char *out, size_t size);

static void push_page(otx_page_t *p)
{
    if (!p)
        return;
    UI_PushMenu(&p->m);
}

static menuSound_t act_link(menuCommon_t *it)
{
    otx_page_t *from = page_of(it);
    otx_row_t *row = row_of(from, it);
    const char *target = row ? row->label_en : "";
    otx_page_t *p;
    (void)target;
    if (!strcmp(from->rows[it->id].label_en, "host:updates")) {
        p = page_new(PG_UPDATES);
    } else {
        const oj_node_t *pages = OJ_Get(otx.menu, "pages");
        p = page_new(PG_DOC);
        if (!p)
            return QMS_BEEP;
        for (int k = 0; k < OJ_Len(pages); k++)
            if (!strcmp(OJ_GetStr(OJ_At(pages, k), "id", ""), from->rows[it->id].label_en))
                p->doc = OJ_At(pages, k);
        if (!p->doc)
            return QMS_BEEP;
    }
    push_page(p);
    return QMS_IN;
}

static menuSound_t act_page(menuCommon_t *it)
{
    otx_page_t *p = page_of(it);
    p->page += it->id;
    build_page(p);
    Menu_Init(&p->m);
    return QMS_MOVE;
}

static menuSound_t act_roster(menuCommon_t *it)
{
    otx_page_t *from = page_of(it), *p = page_new(PG_DOC);
    const oj_node_t *pages = OJ_Get(otx.menu, "pages");
    otx_row_t *row = row_of(from, it);
    if (!p || !row)
        return QMS_BEEP;
    for (int k = 0; k < OJ_Len(pages); k++)
        if (!strcmp(OJ_GetStr(OJ_At(pages, k), "id", ""), row->label_en))
            p->doc = OJ_At(pages, k);
    p->entry = row->list_index;
    if (!p->doc)
        return QMS_BEEP;
    push_page(p);
    return QMS_IN;
}

static menuSound_t act_table(menuCommon_t *it)
{
    otx_page_t *from = page_of(it);
    otx_row_t *row = row_of(from, it);
    otx_page_t *p = page_new(it->id == 1 ? PG_MAPSTYLES : PG_MAPS);
    if (!p || !row)
        return QMS_BEEP;
    p->param = row->param;
    p->entry = from->entry;
    push_page(p);
    return QMS_IN;
}

// ---------------------------------------------------------------- confirm / name pages

static void ask(otx_page_t *from, const char *en, const char *rus, void (*on_yes)(otx_page_t *), int preset)
{
    otx_page_t *p = page_new(PG_CONFIRM);
    if (!p)
        return;
    Q_strlcpy(p->ask_en, en, sizeof(p->ask_en));
    Q_strlcpy(p->ask_ru, rus, sizeof(p->ask_ru));
    p->on_yes = on_yes;
    p->preset = preset;
    p->entry = from ? from->entry : -1;
    p->param = from ? from->param : -1;
    p->doc = from ? from->doc : NULL;
    push_page(p);
}

static menuSound_t act_yes(menuCommon_t *it)
{
    // the confirm page is freed by the pop: keep what the callback needs
    static otx_page_t args;
    otx_page_t *p = page_of(it);
    void (*fn)(otx_page_t *) = p->on_yes;
    args.preset = p->preset;
    args.entry = p->entry;
    args.param = p->param;
    args.doc = p->doc;
    UI_PopMenu();
    if (fn)
        fn(&args);
    return QMS_IN;
}

static void set_message(const char *text)
{
    if (uis.menuDepth > 0) {
        menuFrameWork_t *top = uis.layers[uis.menuDepth - 1];
        for (int k = 0; k < OTX_POOL; k++)
            if (top == &otx_pool[k].m)
                Q_strlcpy(otx_pool[k].message, text, sizeof(otx_pool[k].message));
        if (top == &otx_root.m)
            Q_strlcpy(otx_root.message, text, sizeof(otx_root.message));
    }
}

static void do_apply_preset(otx_page_t *p)
{
    char why[200];
    if (OTX_PresetApply(p->preset, why, sizeof(why)))
        set_message(va(ru() ? "Пресет «%s» применён." : "Preset \"%s\" applied.",
                       ru() ? otx.presets[p->preset].name_ru : otx.presets[p->preset].name_en));
    else
        set_message(va(ru() ? "Пресет не применён: %s" : "Preset not applied: %s", why));
    UI_OTXInvalidate();
}

static void do_overwrite_preset(otx_page_t *p)
{
    char why[200];
    if (!OTX_PresetSaveUser(otx.presets[p->preset].name_en, p->preset, why, sizeof(why)))
        set_message(why);
    else
        set_message(ru() ? "Пресет перезаписан текущими настройками." : "Preset overwritten with the current settings.");
}

static void do_delete_preset(otx_page_t *p)
{
    char why[200];
    if (OTX_PresetDelete(p->preset, why, sizeof(why))) {
        // leave the administration page of the removed preset
        if (uis.menuDepth > 0)
            UI_PopMenu();
        set_message(ru() ? "Пресет удалён." : "Preset deleted.");
    } else {
        set_message(why);
    }
}

// Every parameter shown on the asking page returns to the version default.
static void do_reset_page(otx_page_t *p)
{
    const oj_node_t *items = OJ_Get(p->doc, "items");
    int reset = 0;
    // reset values follow the defaults of later versions again
    for (int k = 0; k < OJ_Len(items); k++) {
        const oj_node_t *item = OJ_At(items, k);
        const char *kind = OJ_GetStr(item, "kind", "");
        if (!strcmp(kind, "group")) {
            for (int i = 0; i < otx.num_params; i++)
                if (!strcmp(otx.params[i].group, OJ_GetStr(item, "group", ""))) {
                    OTX_ParamReset(i);
                    reset++;
                }
        } else if (OJ_Get(item, "id") || OJ_Get(item, "field")) {
            int i = param_for(p, item);
            if (i >= 0) {
                OTX_ParamReset(i);
                reset++;
            }
        }
    }
    set_message(va(ru() ? "Сброшено значений: %d." : "%d values reset.", reset));
}

static void do_stop(otx_page_t *p)
{
    (void)p;
    OTX_SessionStop();
}

// Cyrillic menu fields hold CP1251; preset names are stored as UTF-8.
static void utf8_to_field(const char *s, char *out, size_t size)
{
    size_t n = 0;
    while (*s && n + 1 < size) {
        uint32_t c = (byte)*s++;
        int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
        c &= more ? 0x3f >> more : 0x7f;
        for (; more && ((byte)*s & 0xc0) == 0x80; more--)
            c = c << 6 | ((byte)*s++ & 0x3f);
        if (c < 0x80)
            out[n++] = (char)c;
        else if (Q2PROX_Cp1251FromCodepoint(c))
            out[n++] = (char)Q2PROX_Cp1251FromCodepoint(c);
    }
    out[n] = 0;
}

static menuSound_t act_name_save(menuCommon_t *it)
{
    otx_page_t *p = page_of(it);
    char why[200], name[MAX_FIELD_TEXT * 3];
    bool ok;
    Q2PROX_Cp1251ToUtf8(p->name_field->field.text, name, sizeof(name));
    ok = p->name_target >= 0 ? OTX_PresetRename(p->name_target, name, why, sizeof(why)) :
         OTX_PresetSaveUser(name, -1, why, sizeof(why));
    if (!ok) {
        Q_strlcpy(p->message, why, sizeof(p->message));
        return QMS_BEEP;
    }
    UI_PopMenu();
    set_message(ru() ? "Сохранено." : "Saved.");
    return QMS_IN;
}

static menuSound_t name_key(menuFrameWork_t *m, int key)
{
    otx_page_t *p = (otx_page_t *)m;
    menuCommon_t *it = Menu_ItemAtCursor(m);
    otx_row_t *row = it ? row_of(p, it) : NULL;
    if ((key == K_ENTER || key == K_KP_ENTER) && p->name_field && it == &p->name_field->generic)
        return act_name_save(&p->name_field->generic);
    if ((key == K_ENTER || key == K_KP_ENTER || key == K_MOUSE1) && row && row->dyn == DYN_TABLE &&
        !(it->flags & QMF_GRAYED))
        return act_table(it);
    return QMS_NOTHANDLED;
}

static void ask_name(int target)
{
    otx_page_t *p = page_new(PG_NAME);
    if (!p)
        return;
    p->name_target = target;
    push_page(p);
}

// ---------------------------------------------------------------- preset actions

static menuSound_t act_preset_factory(menuCommon_t *it)
{
    const otx_preset_t *pr = &otx.presets[it->id];
    ask(page_of(it), va("Apply \"%s\"? All gameplay settings take its values.", pr->name_en),
        va("Применить «%s»? Все игровые настройки примут его значения.", pr->name_ru), do_apply_preset, it->id);
    return QMS_IN;
}

static menuSound_t act_preset_user(menuCommon_t *it)
{
    otx_page_t *p = page_new(PG_PRESET);
    if (!p)
        return QMS_BEEP;
    p->preset = it->id;
    Q_strlcpy(p->preset_id, otx.presets[it->id].id, sizeof(p->preset_id));
    push_page(p);
    return QMS_IN;
}

// Native catalog pages share a framework name. Match the actual catalog
// destination so a console-opened page need not rely on the cursor position.
static void page_draw(menuFrameWork_t *m);

static bool otx_book_row(menuCommon_t *item)
{
    return item->parent && item->parent->draw == page_draw;
}

const char *UI_OTXBookTarget(menuCommon_t *item)
{
    if (!otx_book_row(item))
        return NULL;
    otx_row_t *row = row_of(page_of(item), item);
    return row && (item->activate == act_link || item->activate == act_roster ||
                   item->activate == act_preset_user || row->dyn == DYN_TABLE) ? "otx_page" : NULL;
}

bool UI_OTXBookMatches(menuCommon_t *item, const menuFrameWork_t *next)
{
    if (!next || next->draw != page_draw) return false;
    const otx_page_t *child = (const otx_page_t *)next;
    otx_row_t *row = row_of(page_of(item), item);
    if (row->dyn == DYN_TABLE)
        return (child->kind == PG_MAPS || child->kind == PG_MAPSTYLES) &&
               child->param == row->param && child->entry == page_of(item)->entry;
    if (item->activate == act_preset_user)
        return child->kind == PG_PRESET && child->preset == item->id;
    if (!strcmp(row->label_en, "host:updates"))
        return child->kind == PG_UPDATES;
    return child->kind == PG_DOC && child->doc &&
           !strcmp(row->label_en, OJ_GetStr(child->doc, "id", "")) &&
           (item->activate != act_roster || child->entry == row->list_index);
}

bool UI_OTXBookOpenTable(menuCommon_t *item)
{
    if (!otx_book_row(item))
        return false;
    otx_row_t *row = row_of(page_of(item), item);
    if (!row || row->dyn != DYN_TABLE)
        return false;
    UI_StartSound(act_table(item));
    return true;
}

static menuSound_t act_preset_new(menuCommon_t *it)
{
    (void)it;
    ask_name(-1);
    return QMS_IN;
}

static menuSound_t act_preset_admin(menuCommon_t *it)
{
    otx_page_t *p = page_of(it);
    const otx_preset_t *pr = &otx.presets[p->preset];
    char why[200];
    switch (it->id) {
    case 0:
        ask(p, va("Apply \"%s\"? All gameplay settings take its values.", pr->name_en),
            va("Применить «%s»? Все игровые настройки примут его значения.", pr->name_ru), do_apply_preset, p->preset);
        break;
    case 1:
        ask(p, va("Overwrite \"%s\" with the current settings?", pr->name_en),
            va("Перезаписать «%s» текущими настройками?", pr->name_ru), do_overwrite_preset, p->preset);
        break;
    case 2:
        ask_name(p->preset);
        break;
    case 3:
        if (OTX_PresetDuplicate(p->preset, why, sizeof(why)))
            Q_strlcpy(p->message, ru() ? "Копия создана." : "Copy created.", sizeof(p->message));
        else
            Q_strlcpy(p->message, why, sizeof(p->message));
        break;
    case 4:
        ask(p, va("Delete \"%s\"? This cannot be undone.", pr->name_en),
            va("Удалить «%s»? Отменить это нельзя.", pr->name_ru), do_delete_preset, p->preset);
        break;
    }
    return QMS_IN;
}

// ---------------------------------------------------------------- typed host actions

static menuSound_t act_host(menuCommon_t *it)
{
    otx_page_t *p = page_of(it);
    otx_row_t *row = row_of(p, it);
    const char *action = row ? row->label_en : "";
    char why[256];
    if (!strcmp(action, "play_start")) {
        if (!OTX_SessionStart(why, sizeof(why))) {
            Q_strlcpy(p->message, why, sizeof(p->message));
            otx_page_t *notice = page_new(PG_TEXT);
            if (notice) {
                Q_strlcpy(notice->ask_en, why, sizeof(notice->ask_en));
                push_page(notice);
            }
            return QMS_BEEP;
        } else
            Q_strlcpy(p->message, ru() ? "Запуск сервера ботов..." : "Starting the bot server...", sizeof(p->message));
    } else if (!strcmp(action, "play_return")) {
        OTX_SessionReturn();
    } else if (!strcmp(action, "session_stop")) {
        ask(p, "Stop the local game?", "Остановить свою игру?", do_stop, -1);
    } else if (!strcmp(action, "session_apply_now")) {
        OTX_SessionApplyNow();
    } else if (!strcmp(action, "settings_reset_page")) {
        ask(p, "Reset this page to the version defaults?", "Сбросить эту страницу к значениям версии?", do_reset_page, -1);
    } else if (!strcmp(action, "update_check")) {
        OTX_UpdateCheckNow(true);
    } else if (!strcmp(action, "update_download")) {
        OTX_UpdateDownload();
        UI_OTXUpdateDialogOpen();
    } else if (!strcmp(action, "update_cancel")) {
        OTX_UpdateCancel();
    } else if (!strcmp(action, "update_restart")) {
        OTX_UpdateRestart();
    } else {
        Q_strlcpy(p->message, ru() ? "Действие недоступно в этой версии клиента." :
                  "This action is not available in this client.", sizeof(p->message));
        return QMS_BEEP;
    }
    UI_OTXInvalidate();
    return QMS_IN;
}

static void add_host_action(otx_page_t *p, const char *action, const char *en, const char *rus,
                            const char *help_en, const char *help_ru, const oj_node_t *item)
{
    otx_row_t *row = add_action(p, en, rus, help_en, help_ru, act_host, 0);
    if (row) {
        Q_strlcpy(row->label_en, action, sizeof(row->label_en));
        row->visible = OJ_Get(item, "visible_if");
        row->enabled = OJ_Get(item, "enabled_if");
    }
}

// ---------------------------------------------------------------- status lines

static void status_value(int src, char *out, size_t size)
{
    bool r = ru();
    switch (src) {
    case ST_INSTALLED:
        if (otx.loaded)
            Q_snprintf(out, size, "%s (%s)", otx.version, otx.date);
        else
            Q_strlcpy(out, otx.error, size);
        break;
    case ST_UPDATE:
        OTX_UpdateStateText(out, size);
        break;
    case ST_SESSION:
        OTX_SessionStatusText(out, size);
        break;
    case ST_PENDING:
        OTX_SessionPendingText(out, size);
        break;
    case ST_PRESET:
        if (otx.loaded)
            OTX_PresetState(out, size);
        else
            *out = 0;
        break;
    case ST_NEXT_CHECK:
        OTX_UpdateNextCheckText(out, size);
        break;
    default:
        *out = 0;
    }
    (void)r;
}

static int status_source(const char *s)
{
    static const char *const names[] = { "installed_version", "update_state", "session_state", "pending_changes",
                                         "preset_state", "next_update_check" };
    for (int k = 0; k < q_countof(names); k++)
        if (!strcmp(s, names[k]))
            return k;
    return -1;
}

static void add_status(otx_page_t *p, int src, const char *en, const char *rus, const oj_node_t *item)
{
    otx_row_t *row = add_row(p, sizeof(menuSeparator_t), MTYPE_SEPARATOR, "", NULL, NULL, NULL);
    if (!row)
        return;
    row->status_src = src;
    row->visible = OJ_Get(item, "visible_if");
    Q_strlcpy(row->label_en, en ? en : "", sizeof(row->label_en));
    Q_strlcpy(row->label_ru, rus ? rus : "", sizeof(row->label_ru));
    row->it->flags |= QMF_EXPLANATION | QMF_CUSTOM_COLOR;
    row->it->color.u32 = MakeColor(200, 212, 224, 255);
    row->it->uiFlags = UI_CENTER;
}

// Refreshes status texts in place; returns true when a text changed length.
static bool refresh_status(otx_page_t *p)
{
    bool relayout = false;
    for (int r = 0; r < p->nrows; r++) {
        otx_row_t *row = &p->rows[r];
        char value[160], text[200];
        if (row->status_src < 0)
            continue;
        status_value(row->status_src, value, sizeof(value));
        Q_snprintf(text, sizeof(text), "%s%s%s", ru() ? row->label_ru : row->label_en,
                   (ru() ? row->label_ru : row->label_en)[0] ? ": " : "", value);
        if (strcmp(text, row->text)) {
            relayout |= strlen(text) != strlen(row->text);
            Q_strlcpy(row->text, text, sizeof(row->text));
            Z_Free(row->it->name);
            row->it->name = UI_CopyString(text);
            Z_Free(row->it->name_ru);
            row->it->name_ru = NULL;
        }
    }
    return relayout;
}

// ---------------------------------------------------------------- document pages

static int param_for(const otx_page_t *p, const oj_node_t *item)
{
    if (OJ_Get(item, "field"))
        return OTX_RosterField(p->entry, OJ_GetStr(item, "field", ""));
    return OTX_ParamIndex(OJ_GetStr(item, "id", ""));
}

static void roster_label(int entry, bool rus, char *out, size_t size)
{
    int profile = OTX_RosterField(entry, "profile"), skill = OTX_RosterField(entry, "skill");
    int style = OTX_RosterField(entry, "style"), online = OTX_RosterField(entry, "online");
    Q_snprintf(out, size, "%s: %s %s, %s%s", OJ_Lang(otx.roster[entry].label, rus, otx.roster[entry].id),
               profile >= 0 ? OTX_OptionLabel(&otx.params[profile], OTX_ParamValue(profile), rus) : "?",
               skill >= 0 ? OTX_ParamValue(skill) : "",
               style >= 0 ? OTX_OptionLabel(&otx.params[style], OTX_ParamValue(style), rus) : "",
               online >= 0 && !strcmp(OTX_ParamValue(online), "0") ? (rus ? ", по выбору" : ", on demand") : "");
}

// Short value of a list setting for its summary row.
static void table_summary(int i, bool rus, char *out, size_t size)
{
    const otx_param_t *par = &otx.params[i];
    const char *v = OTX_ParamValue(i);
    char buf[OTX_VALUE_MAX];
    size_t n = 0;
    if (!*v) {
        Q_strlcpy(out, par->type == OTXT_MAPSTYLES ? (rus ? "нет" : "none") : (rus ? "пусто" : "empty"), size);
        return;
    }
    // "a b c" / "a:x,b:y" -> "a, b, c" / "a: X, b: Y"
    buf[0] = 0;
    for (const char *s = v; *s && n + 8 < sizeof(buf); ) {
        size_t len = strcspn(s, par->type == OTXT_MAPSTYLES ? "," : " ");
        char tok[128];
        Q_strlcpy(tok, s, min(len + 1, sizeof(tok)));
        if (par->type == OTXT_MAPSTYLES && strchr(tok, ':')) {
            char *style = strchr(tok, ':');
            *style++ = 0;
            Q_strlcat(buf, va("%s%s: %s", n ? ", " : "", tok, OTX_OptionLabel(par, style, rus)), sizeof(buf));
        } else {
            Q_strlcat(buf, va("%s%s", n ? ", " : "", tok), sizeof(buf));
        }
        n = strlen(buf);
        s += len;
        while (*s == ',' || *s == ' ')
            s++;
    }
    if (strlen(buf) > 40) {
        // cut on a character boundary
        size_t cut = 37;
        while (cut && ((byte)buf[cut] & 0xc0) == 0x80)
            cut--;
        buf[cut] = 0;
        Q_strlcat(buf, "...", sizeof(buf));
    }
    Q_strlcpy(out, buf, size);
}

// One document item expands into zero or more rows; `count` advances for
// every row so pagination is stable, rows outside [lo, hi) are not built.
static void doc_item(otx_page_t *p, const oj_node_t *item, int *count, int lo, int hi, bool build)
{
    const char *kind = OJ_GetStr(item, "kind", "");
    bool in;
#define SLOT() (in = *count >= lo && *count < hi, (*count)++, in && build)
    if (!cond_eval(OJ_Get(item, "visible_if"), p->entry))
        return;
    if (!strcmp(kind, "section")) {
        if (SLOT())
            add_section(p, OTX_Text(OJ_Get(item, "label"), ""), OJ_Lang(OJ_Get(item, "label"), true, ""));
    } else if (!strcmp(kind, "link")) {
        if (SLOT()) {
            const char *target = OJ_GetStr(item, "page", "");
            otx_row_t *row = add_action(p, OJ_Lang(OJ_Get(item, "label"), false, target),
                                        OJ_Lang(OJ_Get(item, "label"), true, target),
                                        OJ_Lang(OJ_Get(item, "help"), false, "Opens the page."),
                                        OJ_Lang(OJ_Get(item, "help"), true, "Открывает страницу."), act_link, p->nrows);
            if (row) {
                row->it->id = p->nrows - 1;
                Q_strlcpy(row->label_en, target, sizeof(row->label_en));
                row->enabled = OJ_Get(item, "enabled_if");
            }
        }
    } else if (!strcmp(kind, "param") || !strcmp(kind, "map_pick")) {
        int i = param_for(p, item);
        if (i >= 0 && SLOT())
            add_param(p, i, item);
    } else if (!strcmp(kind, "group")) {
        const char *group = OJ_GetStr(item, "group", "");
        const oj_node_t *ex = OJ_Get(item, "exclude");
        for (int i = 0; i < otx.num_params; i++) {
            bool skip = strcmp(otx.params[i].group, group) != 0;
            for (int k = 0; k < OJ_Len(ex) && !skip; k++)
                skip = !strcmp(OJ_Str(OJ_At(ex, k), ""), otx.params[i].id);
            if (!skip && SLOT())
                add_param(p, i, item);
        }
    } else if (!strcmp(kind, "mapstyles") || !strcmp(kind, "maps")) {
        int i = param_for(p, item);
        if (i >= 0 && SLOT()) {
            // label | summary of the list; Enter opens the table editor
            const otx_param_t *par = &otx.params[i];
            char **n = strv_new(1), **r = strv_new(1), **v = strv_new(1), sum[160];
            table_summary(i, false, sum, sizeof(sum));
            n[0] = UI_CopyString(sum);
            table_summary(i, true, sum, sizeof(sum));
            r[0] = UI_CopyString(sum);
            v[0] = UI_CopyString("");
            otx_row_t *row = add_spin(p, MTYPE_PAIRS, OJ_Lang(par->label, false, par->id),
                                      OJ_Lang(par->label, true, par->id), NULL, NULL, n, r, v);
            if (row) {
                bind_common(row, i, item);
                row->it->id = !strcmp(kind, "mapstyles");
                row->dyn = DYN_TABLE;
                Z_Free(row->it->status);
                Z_Free(row->it->status_ru);
                row->it->status = compose(OJ_Lang(par->help, false, ""), "Press Enter to edit the list.");
                row->it->status_ru = compose(OJ_Lang(par->help, true, ""), "Enter - изменить список.");
            }
        }
    } else if (!strcmp(kind, "roster")) {
        for (int e = 0; e < otx.num_roster; e++) {
            if (SLOT()) {
                char en[128], rus[128];
                roster_label(e, false, en, sizeof(en));
                roster_label(e, true, rus, sizeof(rus));
                otx_row_t *row = add_action(p, en, rus, "Edit this bot: profile, skill, style, behaviour, presence.",
                                            "Настроить бота: профиль, уровень, стиль, поведение, присутствие.",
                                            act_roster, e);
                if (row) {
                    row->list_index = e;
                    row->dyn = DYN_ROSTER;
                    Q_strlcpy(row->label_en, OJ_GetStr(item, "editor", ""), sizeof(row->label_en));
                }
            }
        }
    } else if (!strcmp(kind, "presets")) {
        const char *scope = OJ_GetStr(item, "scope", "all");
        if (!strcmp(scope, "all")) {
            if (SLOT()) {
                char state[96];
                OTX_PresetState(state, sizeof(state));
                otx_row_t *row = add_action(p, va("%s: %s", OJ_Lang(OJ_Get(item, "label"), false, "Gameplay preset"), state),
                                            va("%s: %s", OJ_Lang(OJ_Get(item, "label"), true, "Пресет игры"), state),
                                            "Choose a factory preset or one of your own.",
                                            "Выбор заводского пресета или вашего собственного.", act_link, 0);
                if (row) {
                    row->it->id = p->nrows - 1;
                    Q_strlcpy(row->label_en, "presets", sizeof(row->label_en));
                    row->dyn = DYN_PRESET;
                }
            }
        } else {
            bool user = !strcmp(scope, "user");
            p->lists_presets = true;
            for (int k = user ? otx.num_factory : 0; k < (user ? otx.num_presets : otx.num_factory); k++) {
                if (SLOT())
                    add_action(p, otx.presets[k].name_en, otx.presets[k].name_ru,
                               user ? "Apply, overwrite, rename, copy or delete this preset." :
                                      "Apply this factory preset: every gameplay setting takes its value.",
                               user ? "Применить, перезаписать, переименовать, скопировать или удалить пресет." :
                                      "Применить заводской пресет: все игровые настройки примут его значения.",
                               user ? act_preset_user : act_preset_factory, k);
            }
            if (user && SLOT())
                add_action(p, "Save current settings as a new preset...", "Сохранить текущие настройки как новый пресет...",
                           "Stores every gameplay setting under a name of your choice (Cyrillic allowed).",
                           "Сохраняет все игровые настройки под выбранным именем (можно кириллицей).", act_preset_new, 0);
        }
    } else if (!strcmp(kind, "action")) {
        if (SLOT())
            add_host_action(p, OJ_GetStr(item, "action", ""), OJ_Lang(OJ_Get(item, "label"), false, "Action"),
                            OJ_Lang(OJ_Get(item, "label"), true, "Действие"), OJ_Lang(OJ_Get(item, "help"), false, NULL),
                            OJ_Lang(OJ_Get(item, "help"), true, NULL), item);
    } else if (!strcmp(kind, "status")) {
        int src = status_source(OJ_GetStr(item, "source", ""));
        if (src >= 0 && SLOT())
            add_status(p, src, OJ_Lang(OJ_Get(item, "label"), false, ""), OJ_Lang(OJ_Get(item, "label"), true, ""), item);
    } else if (SLOT()) {
        // unknown optional presentation: a disabled line, never an error
        otx_row_t *row = add_row(p, sizeof(menuSeparator_t), MTYPE_SEPARATOR,
                                 OJ_Lang(OJ_Get(item, "label"), false, kind), OJ_Lang(OJ_Get(item, "label"), true, kind),
                                 NULL, NULL);
        if (row)
            row->it->flags |= QMF_GRAYED;
    }
#undef SLOT
}

static void build_doc(otx_page_t *p)
{
    const oj_node_t *items = OJ_Get(p->doc, "items");
    int total = 0, lo, hi, dummy = 0;
    for (int k = 0; k < OJ_Len(items); k++)
        doc_item(p, OJ_At(items, k), &total, 0, 0, false);
    int pages = (total + OTX_PAGE_ROWS - 1) / OTX_PAGE_ROWS;
    p->page = Q_clip(p->page, 0, pages > 0 ? pages - 1 : 0);
    lo = p->page * OTX_PAGE_ROWS;
    hi = lo + OTX_PAGE_ROWS;
    for (int k = 0; k < OJ_Len(items); k++)
        doc_item(p, OJ_At(items, k), &dummy, lo, hi, true);
    if (pages > 1) {
        add_section(p, "", NULL);
        if (p->page > 0)
            add_action(p, "Previous page", "Предыдущая страница", "Shows the previous part of this page.",
                       "Показывает предыдущую часть страницы.", act_page, -1);
        if (p->page < pages - 1)
            add_action(p, "Next page", "Следующая страница", "Shows the next part of this page.",
                       "Показывает следующую часть страницы.", act_page, 1);
    }
    Q_strlcpy(p->title, OJ_Lang(OJ_Get(p->doc, "title"), false, "OpenTDM-X"), sizeof(p->title));
    Q_strlcpy(p->title_ru, OJ_Lang(OJ_Get(p->doc, "title"), true, "OpenTDM-X"), sizeof(p->title_ru));
    if (p->entry >= 0 && p->entry < otx.num_roster) {
        char en[128], rus[128];
        roster_label(p->entry, false, en, sizeof(en));
        roster_label(p->entry, true, rus, sizeof(rus));
        Q_strlcpy(p->title, en, sizeof(p->title));
        Q_strlcpy(p->title_ru, rus, sizeof(p->title_ru));
    }
    if (pages > 1) {
        Q_strlcat(p->title, va(" (%d/%d)", p->page + 1, pages), sizeof(p->title));
        Q_strlcat(p->title_ru, va(" (%d/%d)", p->page + 1, pages), sizeof(p->title_ru));
    }
}

// ---------------------------------------------------------------- table editors

typedef struct {
    char map[64], style[32];
} otx_pair_t;

static int split_pairs(const char *value, bool styles, otx_pair_t *out, int max)
{
    int n = 0;
    char buf[OTX_VALUE_MAX], *save = NULL;
    Q_strlcpy(buf, value, sizeof(buf));
    for (char *tok = strtok_r(buf, styles ? "," : " ", &save); tok && n < max; tok = strtok_r(NULL, styles ? "," : " ", &save)) {
        char *colon = styles ? strchr(tok, ':') : NULL;
        if (colon)
            *colon = 0;
        Q_strlcpy(out[n].map, tok, sizeof(out[n].map));
        Q_strlcpy(out[n].style, colon ? colon + 1 : "", sizeof(out[n].style));
        n++;
    }
    return n;
}

static void join_pairs(const otx_pair_t *in, int n, bool styles, char *out, size_t size)
{
    *out = 0;
    for (int k = 0; k < n; k++) {
        if (k)
            Q_strlcat(out, styles ? "," : " ", size);
        Q_strlcat(out, in[k].map, size);
        if (styles) {
            Q_strlcat(out, ":", size);
            Q_strlcat(out, in[k].style, size);
        }
    }
}

static menuSound_t table_change(menuCommon_t *it);
static menuSound_t table_action(menuCommon_t *it);

static otx_row_t *add_map_spin(otx_page_t *p, const char *current, int index)
{
    int count = 0;
    char **n = strv_new(otx.num_maps + 1), **r = strv_new(otx.num_maps + 1), **v = strv_new(otx.num_maps + 1);
    int cur = -1;
    for (int k = 0; k < otx.num_maps; k++) {

        if (!Q_stricmp(otx.maps[k].id, current))
            cur = count;
        n[count] = UI_CopyString(otx.maps[k].name);
        r[count] = UI_CopyString(otx.maps[k].name);
        v[count++] = UI_CopyString(otx.maps[k].id);
    }
    if (cur < 0) {
        // a reference this version does not offer stays visible and removable
        cur = count;
        n[count] = UI_CopyString(va("%s (not installed)", current));
        r[count] = UI_CopyString(va("%s (не установлена)", current));
        v[count++] = UI_CopyString(current);
    }
    otx_row_t *row = add_spin(p, MTYPE_SPINCONTROL, va("Map %d", index + 1), va("Карта %d", index + 1),
                              "Choose the map of this row.", "Выбор карты этой строки.", n, r, v);
    if (row) {
        ((menuSpinControl_t *)row->it)->curvalue = cur;
        row->it->change = table_change;
        row->list_index = index;
    }
    return row;
}

static void build_table(otx_page_t *p)
{
    const otx_param_t *par = &otx.params[p->param];
    bool styles = p->kind == PG_MAPSTYLES;
    otx_pair_t rows[32];
    int n = split_pairs(OTX_ParamValue(p->param), styles, rows, 32);
    Q_strlcpy(p->title, OJ_Lang(par->label, false, par->id), sizeof(p->title));
    Q_strlcpy(p->title_ru, OJ_Lang(par->label, true, par->id), sizeof(p->title_ru));
    if (p->entry >= 0 && p->entry < otx.num_roster) {
        Q_strlcat(p->title, va(" - %s", OJ_Lang(otx.roster[p->entry].label, false, "")), sizeof(p->title));
        Q_strlcat(p->title_ru, va(" - %s", OJ_Lang(otx.roster[p->entry].label, true, "")), sizeof(p->title_ru));
    }
    if (styles)
        add_note(p, "On these maps the style replaces the bot's base style.",
                 "На этих картах стиль заменяет основной стиль бота.");
    if (!n)
        add_note(p, styles ? "No exceptions." : "The list is empty.", styles ? "Исключений нет." : "Список пуст.");
    int first = p->page * 6, last = min(n, first + 6);
    for (int k = first; k < last; k++) {
        add_map_spin(p, rows[k].map, k);
        if (styles) {
            int count = 0, cur = 0;
            char **nn = strv_new(par->num_options + 1), **rr = strv_new(par->num_options + 1), **vv = strv_new(par->num_options + 1);
            for (int o = 0; o < par->num_options; o++) {
                if (!strcmp(par->options[o].value, rows[k].style))
                    cur = count;
                nn[count] = UI_CopyString(OJ_Lang(par->options[o].label, false, par->options[o].value));
                rr[count] = UI_CopyString(OJ_Lang(par->options[o].label, true, par->options[o].value));
                vv[count++] = UI_CopyString(par->options[o].value);
            }
            otx_row_t *row = add_spin(p, MTYPE_SPINCONTROL, "Style", "Стиль", "Style on this map.", "Стиль на этой карте.",
                                      nn, rr, vv);
            if (row) {
                ((menuSpinControl_t *)row->it)->curvalue = cur;
                row->it->change = table_change;
                row->list_index = 1000 + k;
            }
        } else {
            otx_row_t *up = add_action(p, "Move up", "Выше", "Plays this map earlier.", "Эта карта пойдёт раньше.", table_action, 100 + k);
            otx_row_t *down = add_action(p, "Move down", "Ниже", "Plays this map later.", "Эта карта пойдёт позже.", table_action, 200 + k);
            if (up && k == 0)
                up->it->flags |= QMF_GRAYED;
            if (down && k == n - 1)
                down->it->flags |= QMF_GRAYED;
        }
        otx_row_t *rm = add_action(p, "Remove", "Убрать", "Removes this row.", "Убирает эту строку.", table_action, 300 + k);
        if (rm && !styles && n == 1)
            rm->it->flags |= QMF_GRAYED;   // a rotation keeps at least one map
    }
    add_section(p, "", NULL);
    if (n < 32)
        add_action(p, styles ? "Add exception" : "Add map", styles ? "Добавить исключение" : "Добавить карту",
                   styles ? "Adds a map with its own style." : "Adds a map to the rotation.",
                   styles ? "Добавляет карту со своим стилем." : "Добавляет карту в ротацию.", table_action, 400);
    if (first > 0)
        add_action(p, "Previous rows", "Предыдущие строки", "Shows earlier rows.", "Показывает предыдущие строки.", act_page, -1);
    if (last < n)
        add_action(p, "Next rows", "Следующие строки", "Shows later rows.", "Показывает следующие строки.", act_page, 1);
}

static void table_store(otx_page_t *p, otx_pair_t *rows, int n)
{
    char value[OTX_VALUE_MAX], why[160];
    join_pairs(rows, n, p->kind == PG_MAPSTYLES, value, sizeof(value));
    if (!OTX_ParamSet(p->param, value, why, sizeof(why)))
        Q_snprintf(p->message, sizeof(p->message), ru() ? "Не сохранено: %s" : "Not saved: %s", why);
    else
        p->message[0] = 0;
}

static menuSound_t table_change(menuCommon_t *it)
{
    otx_page_t *p = page_of(it);
    otx_row_t *row = row_of(p, it);
    menuSpinControl_t *s = (menuSpinControl_t *)it;
    otx_pair_t rows[32];
    bool styles = p->kind == PG_MAPSTYLES;
    int n = split_pairs(OTX_ParamValue(p->param), styles, rows, 32);
    if (!row || s->curvalue < 0 || s->curvalue >= s->numItems)
        return QMS_NOTHANDLED;
    if (row->list_index >= 1000) {
        int k = row->list_index - 1000;
        if (k < n)
            Q_strlcpy(rows[k].style, s->itemvalues[s->curvalue], sizeof(rows[k].style));
    } else if (row->list_index < n) {
        Q_strlcpy(rows[row->list_index].map, s->itemvalues[s->curvalue], sizeof(rows[0].map));
    }
    table_store(p, rows, n);
    return QMS_MOVE;
}

static menuSound_t table_action(menuCommon_t *it)
{
    otx_page_t *p = page_of(it);
    otx_pair_t rows[33], tmp;
    bool styles = p->kind == PG_MAPSTYLES;
    int n = split_pairs(OTX_ParamValue(p->param), styles, rows, 32), k = it->id % 100, focus = p->m.nitems;
    for (int i = 0; i < p->m.nitems; i++)
        if (p->m.items[i] == it)
            focus = i;
    switch (it->id / 100) {
    case 1:
        if (k > 0 && k < n) {
            tmp = rows[k - 1]; rows[k - 1] = rows[k]; rows[k] = tmp;
        }
        break;
    case 2:
        if (k + 1 < n) {
            tmp = rows[k + 1]; rows[k + 1] = rows[k]; rows[k] = tmp;
        }
        break;
    case 3:
        if (k < n && (styles || n > 1)) {
            memmove(&rows[k], &rows[k + 1], sizeof(rows[0]) * (n - k - 1));
            n--;
        }
        break;
    case 4: {
        // the first supported map not yet used
        const char *pick = NULL;
        for (int m = 0; m < otx.num_maps && !pick; m++) {
            bool used = false;

            for (int r = 0; r < n; r++)
                used |= !Q_stricmp(rows[r].map, otx.maps[m].id);
            if (!used || !styles)
                pick = otx.maps[m].id;
        }
        if (!pick)
            return QMS_BEEP;
        Q_strlcpy(rows[n].map, pick, sizeof(rows[n].map));
        Q_strlcpy(rows[n].style, otx.params[p->param].num_options ? otx.params[p->param].options[0].value : "default",
                  sizeof(rows[n].style));
        n++;
        p->page = (n - 1) / 6;
        break;
    }
    }
    table_store(p, rows, n);
    build_page(p);
    Menu_Init(&p->m);
    if (focus < p->m.nitems && UI_IsItemSelectable((menuCommon_t *)p->m.items[focus]))
        Menu_SetFocus(p->m.items[focus]);
    return QMS_MOVE;
}

// ---------------------------------------------------------------- update / preset / name / confirm pages

static void add_host_cvar_spin(otx_page_t *p, const char *cvar, const char *en, const char *rus, const char *help_en,
                               const char *help_ru, const char *const *values, const char *const *names,
                               const char *const *names_ru)
{
    int n = 0;
    while (values[n])
        n++;
    char **nn = strv_new(n), **rr = strv_new(n), **vv = strv_new(n);
    for (int k = 0; k < n; k++) {
        nn[k] = UI_CopyString(names[k]);
        rr[k] = UI_CopyString(names_ru[k]);
        vv[k] = UI_CopyString(values[k]);
    }
    otx_row_t *row = add_spin(p, MTYPE_PAIRS, en, rus, help_en, help_ru, nn, rr, vv);
    if (row) {
        ((menuSpinControl_t *)row->it)->cvar = Cvar_FindVar(cvar);
        row->it->flags |= QMF_LIVEUPDATE;
    }
}

static void build_updates(otx_page_t *p)
{
    static const char *const mode_v[] = { "0", "1", NULL }, *const mode_n[] = { "Manually", "On schedule" },
                      *const mode_r[] = { "Вручную", "По расписанию" };
    static const char *const off_v[] = { "0", "1", NULL }, *const off_n[] = { "Off", "On" }, *const off_r[] = { "Выкл", "Вкл" };
    static const char *const freq_v[] = { "0", "1", "2", NULL }, *const freq_n[] = { "Daily", "Selected weekdays", "Every N days" },
                      *const freq_r[] = { "Ежедневно", "По выбранным дням", "Раз в N дней" };
    static const char *const chan_v[] = { "0", "1", NULL }, *const chan_n[] = { "Released versions", "Released and previews" },
                      *const chan_r[] = { "Выпущенные версии", "Выпущенные и предварительные" };
    static const char *const days_n[] = { "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday" };
    static const char *const days_r[] = { "Понедельник", "Вторник", "Среда", "Четверг", "Пятница", "Суббота", "Воскресенье" };
    static char time_v[49][8];
    static const char *time_vp[49];
    for (int k = 0; k < 48; k++) {
        Q_snprintf(time_v[k], sizeof(time_v[k]), "%02d:%02d", k / 2, k % 2 ? 30 : 0);
        time_vp[k] = time_v[k];
    }
    time_vp[48] = NULL;
    Q_strlcpy(p->title, "OpenTDM-X updates", sizeof(p->title));
    Q_strlcpy(p->title_ru, "Обновления OpenTDM-X", sizeof(p->title_ru));
    add_status(p, ST_INSTALLED, "Installed", "Установлено", NULL);
    add_status(p, ST_UPDATE, "State", "Состояние", NULL);
    add_status(p, ST_NEXT_CHECK, "Next automatic check", "Следующая проверка", NULL);
    add_section(p, "", NULL);
    otx_row_t *row = add_action(p, "Check now", "Проверить сейчас", "Asks GitHub for a newer OpenTDM-X package now, outside the schedule.",
                                "Проверяет наличие нового пакета OpenTDM-X сейчас, вне расписания.", act_host, 0);
    if (row) Q_strlcpy(row->label_en, "update_check", sizeof(row->label_en));
    row = add_action(p, "Download update", "Загрузить обновление", "Downloads and checks the available package; it installs on the next restart.",
                     "Загружает и проверяет доступный пакет; он установится при следующем перезапуске.", act_host, 0);
    if (row) { Q_strlcpy(row->label_en, "update_download", sizeof(row->label_en)); if (!OTX_UpdateAvailable()) row->it->flags |= QMF_GRAYED; }
    row = add_action(p, "Cancel", "Отменить", "Stops the running check or download.", "Останавливает проверку или загрузку.", act_host, 0);
    if (row) { Q_strlcpy(row->label_en, "update_cancel", sizeof(row->label_en)); if (!OTX_UpdateBusy()) row->it->flags |= QMF_GRAYED; }
    row = add_action(p, "Restart to install", "Перезапустить и установить",
                     "Stops your local bot game, restarts Q2PRO-X and installs the prepared version. Your settings stay.",
                     "Останавливает свою игру с ботами, перезапускает Q2PRO-X и ставит подготовленную версию. Настройки сохранятся.", act_host, 0);
    if (row) { Q_strlcpy(row->label_en, "update_restart", sizeof(row->label_en)); if (!OTX_UpdateStaged()) row->it->flags |= QMF_GRAYED; }
    add_section(p, "Schedule", "Расписание");
    add_host_cvar_spin(p, "cl_otx_update_mode", "Check for updates", "Проверять обновления",
                       "Manually only, or automatically once in each chosen interval inside the time window.",
                       "Только вручную или автоматически раз в выбранный период в заданное время.", mode_v, mode_n, mode_r);
    add_host_cvar_spin(p, "cl_otx_update_auto_download", "Download automatically", "Загружать автоматически",
                       "Prepares a found update in the background. It is never installed during a game: you choose when to restart.",
                       "Готовит найденное обновление в фоне. Во время игры оно не ставится: вы сами выбираете момент перезапуска.",
                       off_v, off_n, off_r);
    add_host_cvar_spin(p, "cl_otx_update_frequency", "How often", "Как часто", "Daily, on selected weekdays, or every N days.",
                       "Ежедневно, по выбранным дням недели или раз в N дней.", freq_v, freq_n, freq_r);
    if (Cvar_VariableInteger("cl_otx_update_frequency") == 1) {
        for (int d = 0; d < 7; d++) {
            char **nn = strv_new(2), **rr = strv_new(2);
            nn[0] = UI_CopyString("Off"); nn[1] = UI_CopyString("On");
            rr[0] = UI_CopyString("Выкл"); rr[1] = UI_CopyString("Вкл");
            otx_row_t *b = add_spin(p, MTYPE_BITFIELD, days_n[d], days_r[d], "Check on this day of the week.",
                                    "Проверять в этот день недели.", nn, rr, NULL);
            if (b) {
                ((menuSpinControl_t *)b->it)->cvar = Cvar_FindVar("cl_otx_update_weekdays");
                ((menuSpinControl_t *)b->it)->mask = 1 << d;
                b->it->flags |= QMF_LIVEUPDATE;
            }
        }
    } else if (Cvar_VariableInteger("cl_otx_update_frequency") == 2) {
        otx_row_t *s = add_row(p, sizeof(menuSlider_t), MTYPE_SLIDER, "Every N days", "Раз в N дней",
                               "Interval between automatic checks.", "Промежуток между автоматическими проверками.");
        if (s) {
            menuSlider_t *sl = (menuSlider_t *)s->it;
            sl->cvar = Cvar_FindVar("cl_otx_update_every_days");
            sl->minvalue = 1; sl->maxvalue = 30; sl->step = 1; sl->valuefmt = "%g"; sl->valueprecision = -1;
            s->it->flags |= QMF_LIVEUPDATE;
        }
    }
    add_host_cvar_spin(p, "cl_otx_update_window_start", "From", "С",
                       "Start of the local-time window for automatic checks. Equal start and end mean all day.",
                       "Начало времени для автоматических проверок (местное время). Одинаковые начало и конец - весь день.",
                       time_vp, time_vp, time_vp);
    add_host_cvar_spin(p, "cl_otx_update_window_end", "To", "До",
                       "End of the window; a window past midnight (e.g. 22:00 to 06:00) is allowed.",
                       "Конец времени; можно через полночь (например, 22:00 - 06:00).", time_vp, time_vp, time_vp);
    add_host_cvar_spin(p, "cl_otx_update_channel", "Versions", "Версии",
                       "Released versions only, or also preview builds.", "Только выпущенные версии или также предварительные сборки.",
                       chan_v, chan_n, chan_r);
}

static void build_preset_admin(otx_page_t *p)
{
    const otx_preset_t *pr;
    for (int k = otx.num_factory; k < otx.num_presets; k++)
        if (!strcmp(otx.presets[k].id, p->preset_id))
            p->preset = k;
    pr = &otx.presets[p->preset];
    p->lists_presets = true;
    Q_strlcpy(p->title, pr->name_en, sizeof(p->title));
    Q_strlcpy(p->title_ru, pr->name_ru, sizeof(p->title_ru));
    add_action(p, "Apply", "Применить", "Every gameplay setting takes the preset's value.",
               "Все игровые настройки примут значения пресета.", act_preset_admin, 0);
    add_action(p, "Save current settings into it", "Записать в него текущие настройки",
               "Replaces the preset's values with the current settings.", "Заменяет значения пресета текущими настройками.",
               act_preset_admin, 1);
    add_action(p, "Rename...", "Переименовать...", "Gives the preset a new name.", "Даёт пресету новое имя.", act_preset_admin, 2);
    add_action(p, "Duplicate", "Копировать", "Creates a copy you can change separately.",
               "Создаёт копию, которую можно менять отдельно.", act_preset_admin, 3);
    add_action(p, "Delete...", "Удалить...", "Deletes this preset after confirmation.", "Удаляет пресет после подтверждения.",
               act_preset_admin, 4);
}

static void build_name(otx_page_t *p)
{
    otx_row_t *row;
    bool rename = p->name_target >= 0;
    Q_strlcpy(p->title, rename ? "Rename preset" : "New preset", sizeof(p->title));
    Q_strlcpy(p->title_ru, rename ? "Переименовать пресет" : "Новый пресет", sizeof(p->title_ru));
    row = add_row(p, sizeof(menuField_t), MTYPE_FIELD, "Name", "Имя", "Type the name and press Enter (Cyrillic allowed).",
                  "Введите имя и нажмите Enter (можно кириллицей).");
    if (row) {
        p->name_field = (menuField_t *)row->it;
        p->name_field->width = 28;
        row->it->flags |= QMF_CYRILLIC_FIELD;
        char text[MAX_FIELD_TEXT];
        utf8_to_field(rename ? (ru() ? otx.presets[p->name_target].name_ru : otx.presets[p->name_target].name_en) : "",
                      text, sizeof(text));
        IF_Init(&p->name_field->field, 28, 63);
        IF_TextEvent(&p->name_field->field, text);
    }
    add_action(p, "Save", "Сохранить", "Saves under this name.", "Сохраняет под этим именем.", act_name_save, 0);
}

static void build_confirm(otx_page_t *p)
{
    Q_strlcpy(p->title, "Confirm", sizeof(p->title));
    Q_strlcpy(p->title_ru, "Подтверждение", sizeof(p->title_ru));
    add_note(p, p->ask_en, p->ask_ru);
    add_action(p, "Yes", "Да", "Confirms the action.", "Подтверждает действие.", act_yes, 0);
}

// ---------------------------------------------------------------- build / hooks

static void build_page(otx_page_t *p)
{
    page_clear(p);
    p->seen_generation = otx.generation;
    p->seen_invalidate = otx_invalidate_count;
    p->seen_presets = otx.preset_list;
    p->lists_presets = false;
    add_row(p, sizeof(menuSeparator_t), MTYPE_SEPARATOR, "", NULL, NULL, NULL);   // room for the title
    if (p == &otx_root && !otx.loaded) {
        Q_strlcpy(p->title, "OpenTDM-X", sizeof(p->title));
        Q_strlcpy(p->title_ru, "OpenTDM-X", sizeof(p->title_ru));
        add_note(p, otx.error, otx.error);
        add_note(p, "Bot games, settings and maps come with the OpenTDM-X package.",
                 "Игры с ботами, настройки и карты приходят с пакетом OpenTDM-X.");
        otx_row_t *row = add_action(p, "Updates and installation...", "Обновления и установка...",
                                    "Find, download and install the OpenTDM-X package.",
                                    "Поиск, загрузка и установка пакета OpenTDM-X.", act_link, 0);
        if (row) {
            row->it->id = p->nrows - 1;
            Q_strlcpy(row->label_en, "host:updates", sizeof(row->label_en));
        }
    } else {
        switch (p->kind) {
        case PG_DOC: build_doc(p); break;
        case PG_MAPSTYLES:
        case PG_MAPS: build_table(p); break;
        case PG_UPDATES: build_updates(p); break;
        case PG_PRESET: build_preset_admin(p); break;
        case PG_NAME: build_name(p); break;
        case PG_CONFIRM: build_confirm(p); break;
        case PG_TEXT:
            Q_strlcpy(p->title, "Cannot start the game", sizeof(p->title));
            Q_strlcpy(p->title_ru, "Не удалось начать игру", sizeof(p->title_ru));
            add_note(p, p->ask_en, p->ask_en); // The host localizes the reason at launch.
            break;
        default: break;
        }
    }
    add_back(p);
    refresh_status(p);
    p->signature = visible_signature(p);
    p->m.title = p->title;
    p->m.title_ru = p->title_ru;
    // enabled_if
    for (int r = 0; r < p->nrows; r++)
        if (p->rows[r].enabled && !cond_eval(p->rows[r].enabled, p->entry))
            p->rows[r].it->flags |= QMF_GRAYED;
    Menu_Push(&p->m);   // pull current cvar values into the widgets
}

static bool page_push(menuFrameWork_t *m)
{
    otx_page_t *p = (otx_page_t *)m;
    if (p == &otx_root) {
        p->kind = PG_DOC;
        p->entry = -1;
        p->doc = NULL;
        const oj_node_t *pages = OJ_Get(otx.menu, "pages");
        const char *root = OJ_GetStr(otx.menu, "root_id", "opentdm_x");
        for (int k = 0; k < OJ_Len(pages); k++)
            if (!strcmp(OJ_GetStr(OJ_At(pages, k), "id", ""), root))
                p->doc = OJ_At(pages, k);
        if (!p->doc && otx.loaded) {
            Q_snprintf(otx.error, sizeof(otx.error), "menu has no root page");
            otx.loaded = false;
        }
    }
    p->used = true;
    build_page(p);
    return true;
}

static void page_pop(menuFrameWork_t *m)
{
    otx_page_t *p = (otx_page_t *)m;
    Menu_Pop(m);
    for (int r = 0; r < p->nrows; r++)
        commit_field(p, &p->rows[r]);
    if (p != &otx_root) {
        page_clear(p);
        p->used = false;
    }
}

static void page_free(menuFrameWork_t *m)
{
    page_clear((otx_page_t *)m);
}

// Labels that summarise values (roster rows, table summaries, preset state).
static bool refresh_dynamic(otx_page_t *p)
{
    bool relayout = false;
    for (int r = 0; r < p->nrows; r++) {
        otx_row_t *row = &p->rows[r];
        char en[160], rus[160];
        if (!row->dyn)
            continue;
        if (row->dyn == DYN_ROSTER) {
            roster_label(row->list_index, false, en, sizeof(en));
            roster_label(row->list_index, true, rus, sizeof(rus));
        } else if (row->dyn == DYN_TABLE) {
            menuSpinControl_t *s = (menuSpinControl_t *)row->it;
            table_summary(row->param, false, en, sizeof(en));
            table_summary(row->param, true, rus, sizeof(rus));
            if (strcmp(en, s->itemnames[0]) || strcmp(rus, s->itemnames_ru[0])) {
                Z_Free(s->itemnames[0]);
                Z_Free(s->itemnames_ru[0]);
                s->itemnames[0] = UI_CopyString(en);
                s->itemnames_ru[0] = UI_CopyString(rus);
            }
            continue;
        } else {
            char state[96];
            OTX_PresetState(state, sizeof(state));
            Q_snprintf(en, sizeof(en), "%s: %s", row->label_ru[0] ? "Gameplay preset" : "Gameplay preset", state);
            Q_snprintf(rus, sizeof(rus), "Пресет игры: %s", state);
        }
        if (strcmp(en, row->it->name) || strcmp(rus, row->it->name_ru ? row->it->name_ru : "")) {
            Z_Free(row->it->name);
            Z_Free(row->it->name_ru);
            row->it->name = UI_CopyString(en);
            row->it->name_ru = UI_CopyString(rus);
            relayout = true;
        }
    }
    return relayout;
}

static int visible_signature(const otx_page_t *p)
{
    int sig = 0;
    for (int r = 0; r < p->nrows; r++)
        if (p->rows[r].visible)
            sig = sig * 2 + cond_eval(p->rows[r].visible, p->entry);
    if (p->kind == PG_UPDATES)
        sig = sig * 4 + Cvar_VariableInteger("cl_otx_update_frequency");
    return sig;
}

static void page_draw(menuFrameWork_t *m)
{
    otx_page_t *p = (otx_page_t *)m;
    bool relayout = false;
    if (p->seen_generation != otx.generation || visible_signature(p) != p->signature ||
        (p->lists_presets && p->seen_presets != otx.preset_list)) {
        // the set of rows changed: rebuild, keep the focused row and typed text
        int focus = -1;
        for (int i = 0; i < m->nitems; i++)
            if (((menuCommon_t *)m->items[i])->flags & QMF_HASFOCUS)
                focus = i;
        for (int r = 0; r < p->nrows; r++)
            commit_field(p, &p->rows[r]);
        build_page(p);
        Menu_Init(m);
        if (focus >= 0 && focus < m->nitems && UI_IsItemSelectable((menuCommon_t *)m->items[focus]))
            Menu_SetFocus(m->items[focus]);
    } else if (p->seen_invalidate != otx_invalidate_count) {
        // values changed: refresh enabled state and summaries in place
        p->seen_invalidate = otx_invalidate_count;
        for (int r = 0; r < p->nrows; r++) {
            otx_row_t *row = &p->rows[r];
            if (row->enabled) {
                if (cond_eval(row->enabled, p->entry))
                    row->it->flags &= ~QMF_GRAYED;
                else
                    row->it->flags |= QMF_GRAYED;
            }
        }
        relayout |= refresh_dynamic(p);
    }
    if (p->kind == PG_UPDATES)
        for (int r = 0; r < p->nrows; r++) {
            otx_row_t *row = &p->rows[r];
            bool off = (!strcmp(row->label_en, "update_download") && !OTX_UpdateAvailable()) ||
                       (!strcmp(row->label_en, "update_cancel") && !OTX_UpdateBusy()) ||
                       (!strcmp(row->label_en, "update_restart") && !OTX_UpdateStaged());
            if (row->it->type == MTYPE_ACTION && row->it->activate == act_host)
                row->it->flags = off ? row->it->flags | QMF_GRAYED : row->it->flags & ~QMF_GRAYED;
        }
    relayout |= refresh_status(p);
    if (relayout)
        Menu_Init(m);
    m->status = p->message[0] ? p->message : NULL;
    Menu_Draw(m);
}

static void page_setup(otx_page_t *p, const char *name)
{
    menuFrameWork_t *m = &p->m;
    m->name = (char *)name;
    m->push = page_push;
    m->pop = page_pop;
    m->free = page_free;
    m->book_page = true;
    m->draw = page_draw;
    m->image = uis.backgroundHandle;
    m->color = uis.color.background;
    m->transparent = uis.transparent;
    m->compact = true;
    m->keydown = name_key;
}

// Console only: opens a page by id (doc page [roster entry], host:updates,
// table:<maplist id>, styles:<mapstyles id>), above the root so Back works.
static void UI_OTXPage_f(void)
{
    const char *id = Cmd_Argv(1);
    otx_page_t *p = NULL;
    if (Cmd_From() == FROM_STUFFTEXT)
        return;
    if (Cmd_Argc() < 2) {
        // without arguments: the bot page on top of the menu stack, if any
        const menuFrameWork_t *top = uis.menuDepth ? uis.layers[uis.menuDepth - 1] : NULL;
        const otx_page_t *t = NULL;
        if (top == &otx_root.m)
            t = &otx_root;
        for (int k = 0; k < OTX_POOL; k++)
            if (top == &otx_pool[k].m)
                t = &otx_pool[k];
        Com_Printf("Usage: otx_page <page id> [roster entry]\n");
        if (!t)
            Com_Printf("OpenTDM-X page on screen: none\n");
        else if (t->kind == PG_DOC)
            Com_Printf("OpenTDM-X page on screen: %s (%d rows)\n", OJ_GetStr(t->doc, "id", "?"), t->nrows);
        else if (t->kind == PG_MAPS || t->kind == PG_MAPSTYLES)
            Com_Printf("OpenTDM-X page on screen: %s:%s (%d rows)\n", t->kind == PG_MAPS ? "table" : "styles",
                       t->param >= 0 ? otx.params[t->param].id : "?", t->nrows);
        else
            Com_Printf("OpenTDM-X page on screen: %s (%d rows)\n", t->kind == PG_UPDATES ? "host:updates" : "dialog",
                       t->nrows);
        return;
    }
    if (!otx.loaded && strcmp(id, "host:updates")) {
        Com_Printf("OpenTDM-X: %s\n", otx.error);
        return;
    }
    if (!uis.menuDepth)
        UI_PushMenu(&otx_root.m);
    if (!strcmp(id, "host:updates")) {
        p = page_new(PG_UPDATES);
    } else if (!strncmp(id, "table:", 6) || !strncmp(id, "styles:", 7)) {
        int i = OTX_ParamIndex(strchr(id, ':') + 1);
        if (i >= 0 && (p = page_new(id[0] == 's' ? PG_MAPSTYLES : PG_MAPS))) {
            p->param = i;
            p->entry = otx.params[i].roster_entry;
        }
    } else {
        const oj_node_t *pages = OJ_Get(otx.menu, "pages"), *doc = NULL;
        for (int k = 0; k < OJ_Len(pages) && !doc; k++)
            if (!strcmp(OJ_GetStr(OJ_At(pages, k), "id", ""), id))
                doc = OJ_At(pages, k);
        if (doc && (p = page_new(PG_DOC))) {
            p->doc = doc;
            p->entry = Cmd_Argc() > 2 && otx.num_roster ? Q_clip(atoi(Cmd_Argv(2)), 0, otx.num_roster - 1) : -1;
        }
    }
    if (!p) {
        Com_Printf("OpenTDM-X: no page %s\n", id);
        return;
    }
    push_page(p);
}

static void otx_search_open(ui_search_location_t loc, const char *name)
{
    if (loc.revision != otx.generation) return;
    const oj_node_t *doc = loc.page >= 0 ? OJ_At(OJ_Get(otx.menu, "pages"), loc.page) : NULL;
    UI_PushMenu(&otx_root.m);
    if (uis.activeMenu != &otx_root.m) return;
    bool updates = loc.page < 0;
    if (!updates && !doc) return;
    otx_page_t *p = &otx_root;
    if (updates || doc != p->doc) {
        p = page_new(updates ? PG_UPDATES : PG_DOC);
        if (!p) return;
        p->doc = doc;
        p->page = loc.part;
        p->entry = loc.subject;
        push_page(p);
    } else if (loc.part != p->page) {
        p->page = loc.part;
        build_page(p);
        Menu_Init(&p->m);
    }
    if (loc.row < 0 || uis.activeMenu != &p->m) return;
    // The live page adds its own heading and may regenerate visible rows.
    // Resolve the catalog parameter again after the page has been built.
    for (int i = 0; i < p->nrows; i++) {
        const otx_row_t *row = &p->rows[(loc.row + i) % p->nrows];
        menuCommon_t *it = row->it;
        if (loc.param_key ? row->param + 1 != loc.param_key : strcmp(it->name, name)) continue;
        if (!UI_IsItemSelectable(it)) return;
        Menu_SetFocus(it);
        if (UI_OTXBookTarget(it)) Menu_SelectItem(&p->m);
        return;
    }
}

static void otx_search_rows(otx_page_t *temp, const char *section, ui_search_location_t loc)
{
    for (int i = 0; i < temp->nrows; i++) {
        const otx_row_t *row = &temp->rows[i];
        if (!UI_IsItemSelectable(row->it) || !cond_eval(row->enabled, loc.subject)) continue;
        loc.row = i;
        loc.param_key = row->param + 1;
        const char *key = row->param >= 0 ? otx.params[row->param].id : NULL;
        UI_SearchCatalogRow(section, row->it->name, row->it->name_ru, key, loc, otx_search_open);
    }
    page_clear(temp);
}

void UI_OTXSearchCatalog(void)
{
    bool ru = CL_MenuRussianDisplayEnabled();
    ui_search_location_t loc = {.page = -1, .row = -1, .subject = -1, .revision = otx.generation};
    UI_SearchCatalogRow("OpenTDM-X", "OpenTDM-X updates", "Обновления OpenTDM-X", NULL, loc, otx_search_open);
    otx_page_t *temp = Z_Mallocz(sizeof(*temp));
    temp->indexing = true;
    temp->entry = -1;
    build_updates(temp);
    otx_search_rows(temp, ru ? "Обновления OpenTDM-X" : "OpenTDM-X updates", loc);
    const oj_node_t *pages = OJ_Get(otx.menu, "pages");
    for (int d = 0; otx.loaded && d < OJ_Len(pages); d++) {
        const oj_node_t *doc = OJ_At(pages,d), *items = OJ_Get(doc,"items");
        const oj_node_t *title = OJ_Get(doc,"title");
        const char *id = OJ_GetStr(doc,"id","");
        bool roster_editor = false;
        for (int k = 0; k < OJ_Len(pages) && !roster_editor; k++) {
            const oj_node_t *rows = OJ_Get(OJ_At(pages,k),"items");
            for (int r = 0; r < OJ_Len(rows); r++) {
                const oj_node_t *item = OJ_At(rows,r);
                if (!strcmp(OJ_GetStr(item,"kind",""),"roster") &&
                    !strcmp(OJ_GetStr(item,"editor",""),id)) { roster_editor = true; break; }
            }
        }
        for (int e = roster_editor ? 0 : -1; e < (roster_editor ? otx.num_roster : 0); e++) {
            char en[160], rus[160], section[200];
            if (e >= 0) { roster_label(e,false,en,sizeof(en)); roster_label(e,true,rus,sizeof(rus)); }
            else {
                Q_strlcpy(en,OJ_Lang(title,false,id),sizeof(en));
                Q_strlcpy(rus,OJ_Lang(title,true,en),sizeof(rus));
            }
            Q_snprintf(section,sizeof(section),"OpenTDM-X / %s",ru ? rus : en);
            loc = (ui_search_location_t){.page=d,.subject=e,.row=-1,.revision=otx.generation};
            UI_SearchCatalogRow("OpenTDM-X",en,rus,NULL,loc,otx_search_open);
            temp->entry = e;
            temp->doc = doc;
            int count = 0;
            for (int r=0;r<OJ_Len(items);r++) doc_item(temp,OJ_At(items,r),&count,0,0,false);
            for (int first=0;first<count;first+=OTX_PAGE_ROWS) {
                int cursor = 0;
                for (int r=0;r<OJ_Len(items);r++)
                    doc_item(temp,OJ_At(items,r),&cursor,first,first+OTX_PAGE_ROWS,true);
                loc.part = first / OTX_PAGE_ROWS;
                otx_search_rows(temp,section,loc);
            }
        }
    }
    Z_Free(temp);
}

void UI_OTXInit(void)
{
    static char root_name[] = "opentdm_x";
    page_setup(&otx_root, root_name);
    List_Append(&ui_menus, &otx_root.m.entry);
    for (int k = 0; k < OTX_POOL; k++)
        page_setup(&otx_pool[k], "otx_page");
    Cmd_AddCommand("otx_page", UI_OTXPage_f);
    UI_OTXUpdateDialogInit();
}

void UI_OTXShutdown(void)
{
    Cmd_RemoveCommand("otx_page");
    page_clear(&otx_root);
    for (int k = 0; k < OTX_POOL; k++)
        page_clear(&otx_pool[k]);
}
