/*
===========================================================================
demo_item_timer_colors.c — Q2PRO-X demo item timer color editor

Menu name: `q2prox_demoitemtimers_colors`

Pushed from `Demo Item Timers` via the `items colors...` action row.
One toggle row at the top for `cl_demo_item_timers_adaptive_colors`,
followed by per-item text + ring colour rows.

Each colour row reads:

    <label>                 <preset-name | "inherit" | "custom">

Cycling rules mirror demo_analytics_colors:
    Enter / Right / mouse-click  next value
    Left                         previous value
    Backspace / Delete           reset to "inherit"

Pseudo value `inherit` always sits at the start of the cycle order
(index -1 conceptually). It preserves the legacy hardcoded colour for
its draw path, so users who toggle adaptive off + manual inherit see
the unchanged pre-2026-04-25 visuals.
===========================================================================
*/

#include "ui.h"
#include "../vis_items.h"

typedef struct {
    const char *cvar_name;
    const char *label;        /* EN */
    const char *label_ru;     /* RU — shown in RU display mode */
} ditc_row_def_t;

/* Two rows per item: text then ring. Order matches the patch order
 * spec: armor → powerups → weapons → mega health / power screen /
 * power shield. All defaults are "inherit" (set in DIT_Init).
 * Iconic Quake item names (Quad / BFG / Railgun) are kept as-is in RU. */
static const ditc_row_def_t ditc_rows[] = {
    { "cl_demo_item_timers_armor_jacket_text_color",  "Green armor text",  "Зел. броня: текст"   },
    { "cl_demo_item_timers_armor_jacket_ring_color",  "Green armor ring",  "Зел. броня: кольцо"  },
    { "cl_demo_item_timers_armor_combat_text_color",  "Yellow armor text", "Жёлт. броня: текст"  },
    { "cl_demo_item_timers_armor_combat_ring_color",  "Yellow armor ring", "Жёлт. броня: кольцо" },
    { "cl_demo_item_timers_armor_body_text_color",    "Red armor text",    "Красн. броня: текст" },
    { "cl_demo_item_timers_armor_body_ring_color",    "Red armor ring",    "Красн. броня: кольцо"},
    { "cl_demo_item_timers_quad_text_color",          "Quad text",         "Quad: текст"         },
    { "cl_demo_item_timers_quad_ring_color",          "Quad ring",         "Quad: кольцо"        },
    { "cl_demo_item_timers_invuln_text_color",        "Invuln text",       "Неуязв.: текст"      },
    { "cl_demo_item_timers_invuln_ring_color",        "Invuln ring",       "Неуязв.: кольцо"     },
    { "cl_demo_item_timers_silencer_text_color",      "Silencer text",     "Глушитель: текст"    },
    { "cl_demo_item_timers_silencer_ring_color",      "Silencer ring",     "Глушитель: кольцо"   },
    { "cl_demo_item_timers_breather_text_color",      "Rebreather text",   "Акваланг: текст"     },
    { "cl_demo_item_timers_breather_ring_color",      "Rebreather ring",   "Акваланг: кольцо"    },
    { "cl_demo_item_timers_enviro_text_color",        "Enviro suit text",  "Костюм: текст"       },
    { "cl_demo_item_timers_enviro_ring_color",        "Enviro suit ring",  "Костюм: кольцо"      },
    { "cl_demo_item_timers_adrenal_text_color",       "Adrenaline text",   "Адреналин: текст"    },
    { "cl_demo_item_timers_adrenal_ring_color",       "Adrenaline ring",   "Адреналин: кольцо"   },
    { "cl_demo_item_timers_rocket_launcher_text_color", "Rocket launcher text", "Ракетница: текст"  },
    { "cl_demo_item_timers_rocket_launcher_ring_color", "Rocket launcher ring", "Ракетница: кольцо" },
    { "cl_demo_item_timers_bfg_text_color",           "BFG text",          "BFG: текст"          },
    { "cl_demo_item_timers_bfg_ring_color",           "BFG ring",          "BFG: кольцо"         },
    { "cl_demo_item_timers_railgun_text_color",       "Railgun text",      "Railgun: текст"      },
    { "cl_demo_item_timers_railgun_ring_color",       "Railgun ring",      "Railgun: кольцо"     },
    { "cl_demo_item_timers_megahealth_text_color",    "Mega health text",  "Мега-HP: текст"      },
    { "cl_demo_item_timers_megahealth_ring_color",    "Mega health ring",  "Мега-HP: кольцо"     },
    { "cl_demo_item_timers_power_screen_text_color",  "Power screen text", "Энергоэкран: текст"  },
    { "cl_demo_item_timers_power_screen_ring_color",  "Power screen ring", "Энергоэкран: кольцо" },
    { "cl_demo_item_timers_power_shield_text_color",  "Power shield text", "Энергощит: текст"    },
    { "cl_demo_item_timers_power_shield_ring_color",  "Power shield ring", "Энергощит: кольцо"   },
};
#define DITC_ROW_COUNT  q_countof(ditc_rows)

static struct {
    menuFrameWork_t menu;
} m_ditc;

/* "Inherit" / "<preset-name>" / "Custom" — what the row reads.
 * Display labels only; the cvar storage token stays lower-case
 * "inherit" so save/load round-trips are unchanged. */
static const char *ditc_value_label_for_cvar(cvar_t *c)
{
    /* Display only — the stored cvar token stays lower-case "inherit". Palette
     * preset names are console command tokens (vis_items.c) so they stay
     * English; only the "inherit"/"custom" states are localized. */
    bool ru = CL_MenuRussianDisplayEnabled();
    if (!c || !c->string[0])
        return ru ? "Насл." : "Inherit";
    if (Q_stricmp(c->string, "inherit") == 0)
        return ru ? "Насл." : "Inherit";
    int pi = VI_PlayerModelPresetIndexByValue(c->string);
    if (pi >= 0)
        return VI_PlayerModelPresetNameByIndex(pi);
    return ru ? "Свои" : "Custom";
}

static char *ditc_format_row_label(const ditc_row_def_t *def)
{
    char buf[96];
    cvar_t *c = Cvar_FindVar(def->cvar_name);
    const char *label = CL_MenuRussianDisplayEnabled() ? def->label_ru : def->label;
    Q_snprintf(buf, sizeof(buf), "%-22s %s",
               label, ditc_value_label_for_cvar(c));
    return UI_CopyString(buf);
}

/* Adaptive toggle row reads `adaptive   on/off`.
 * Q2PRO-X 2026-04-26: localize the visible value when the menu is in
 * RU mode.  Cvar value (0/1) is unaffected. */
static char *ditc_format_toggle_label(void)
{
    cvar_t *c = Cvar_FindVar("cl_demo_item_timers_adaptive_colors");
    int v = c ? c->integer : 0;
    bool ru = CL_MenuRussianDisplayEnabled();
    const char *label = ru ? "Адаптивные цвета" : "Adaptive colors";
    const char *state = v ? (ru ? "Вкл." : "On") : (ru ? "Выкл." : "Off");
    char buf[64];
    Q_snprintf(buf, sizeof(buf), "%-22s %s", label, state);
    return UI_CopyString(buf);
}

static void ditc_refresh_item(menuAction_t *a)
{
    if (!a) return;
    if (!a->cmd || !a->cmd[0]) {
        /* Toggle row uses NULL/empty cmd — special case. */
        char *new_label = ditc_format_toggle_label();
        Z_Free(a->generic.name);
        a->generic.name = new_label;
        return;
    }
    for (int i = 0; i < (int)DITC_ROW_COUNT; i++) {
        if (Q_stricmp(a->cmd, ditc_rows[i].cvar_name) == 0) {
            char *new_label = ditc_format_row_label(&ditc_rows[i]);
            Z_Free(a->generic.name);
            a->generic.name = new_label;
            return;
        }
    }
}

static void ditc_refresh_all(menuFrameWork_t *self)
{
    for (int i = 0; i < self->nitems; i++) {
        menuAction_t *a = self->items[i];
        if (a) ditc_refresh_item(a);
    }
}

/* Cycle order: inherit → palette[0..n-1] → inherit. Custom values
 * step into palette[0] forward / palette[n-1] backward. */
static void ditc_cycle_row(menuAction_t *a, int direction)
{
    if (!a || !a->cmd || !a->cmd[0]) return;
    cvar_t *c = Cvar_FindVar(a->cmd);
    if (!c) return;

    int n = VI_PlayerModelPresetCount();
    if (n <= 0) return;

    /* -1 represents "inherit"; 0..n-1 represents palette indices. */
    int cur = -2;  /* sentinel — custom hex */
    if (Q_stricmp(c->string, "inherit") == 0) {
        cur = -1;
    } else {
        int pi = VI_PlayerModelPresetIndexByValue(c->string);
        if (pi >= 0) cur = pi;
    }

    int new_state;
    if (cur == -2) {
        /* custom — step into palette in requested direction */
        new_state = (direction > 0) ? 0 : (n - 1);
    } else {
        /* total positions = n + 1 (inherit + palette) */
        int pos = cur + 1;                 /* 0 = inherit, 1..n = palette */
        int total = n + 1;
        pos = ((pos + direction) % total + total) % total;
        new_state = pos - 1;
    }

    const char *val = (new_state < 0)
        ? "inherit"
        : VI_PlayerModelPresetValueByIndex(new_state);
    if (val)
        Cvar_SetByVar(c, val, FROM_MENU);

    ditc_refresh_item(a);
}

/* Reset row sets the cvar back to "inherit". */
static void ditc_reset_row(menuAction_t *a)
{
    if (!a || !a->cmd || !a->cmd[0]) return;
    cvar_t *c = Cvar_FindVar(a->cmd);
    if (c)
        Cvar_SetByVar(c, "inherit", FROM_MENU);
    ditc_refresh_item(a);
}

/* Toggle row activate: flips the integer adaptive cvar. */
static menuSound_t ditc_toggle_activate(menuCommon_t *self)
{
    cvar_t *c = Cvar_FindVar("cl_demo_item_timers_adaptive_colors");
    if (c) {
        int v = c->integer ? 0 : 1;
        char tmp[2] = { (char)('0' + v), 0 };
        Cvar_SetByVar(c, tmp, FROM_MENU);
    }
    /* Refresh both the toggle row and ALL colour rows: in adaptive
     * mode the value-column previews would otherwise look stale. */
    ditc_refresh_all(((menuAction_t *)self)->generic.parent);
    return QMS_MOVE;
}

static menuSound_t ditc_color_activate(menuCommon_t *self)
{
    ditc_cycle_row((menuAction_t *)self, +1);
    return QMS_MOVE;
}

static menuSound_t ditc_keydown(menuFrameWork_t *self, int key)
{
    if (Key_IsDown(key) > 1)
        return QMS_NOTHANDLED;

    menuCommon_t *sel = Menu_ItemAtCursor(self);
    if (!sel || sel->type != MTYPE_ACTION)
        return QMS_NOTHANDLED;
    menuAction_t *a = (menuAction_t *)sel;

    /* Toggle row (no cmd) only handles activate (Enter handled by core). */
    if (!a->cmd || !a->cmd[0])
        return QMS_NOTHANDLED;

    switch (key) {
    case K_LEFTARROW:
        ditc_cycle_row(a, -1);
        return QMS_MOVE;
    case K_RIGHTARROW:
        ditc_cycle_row(a, +1);
        return QMS_MOVE;
    case K_BACKSPACE:
    case K_DEL:
        ditc_reset_row(a);
        return QMS_MOVE;
    }
    return QMS_NOTHANDLED;
}

static void ditc_clear_items(menuFrameWork_t *self)
{
    for (int i = 0; i < self->nitems; i++) {
        menuAction_t *a = self->items[i];
        if (!a) continue;
        Z_Free(a->generic.name);
        Z_Free(a->cmd);
        Z_Free(a);
    }
    Z_Free(self->items);
    self->items = NULL;
    self->nitems = 0;
}

static bool ditc_push(menuFrameWork_t *self)
{
    ditc_clear_items(self);

    /* Adaptive toggle — empty cmd flags it as the toggle row. */
    {
        menuAction_t *a = UI_Mallocz(sizeof(*a));
        a->generic.type     = MTYPE_ACTION;
        a->generic.name     = ditc_format_toggle_label();
        a->cmd              = NULL;
        a->generic.activate = ditc_toggle_activate;
        a->generic.uiFlags  = UI_CENTER;
        a->generic.status   =
            "Adaptive colours: timer text/ring borrow item highlight palette";
        a->generic.status_ru =
            "Adaptive colours: цвета текста и кольца таймеров берутся из палитры подсветки предметов";
        Menu_AddItem(&m_ditc.menu, a);
    }

    for (int i = 0; i < (int)DITC_ROW_COUNT; i++) {
        menuAction_t *a = UI_Mallocz(sizeof(*a));
        a->generic.type     = MTYPE_ACTION;
        a->generic.name     = ditc_format_row_label(&ditc_rows[i]);
        a->cmd              = UI_CopyString(ditc_rows[i].cvar_name);
        a->generic.activate = ditc_color_activate;
        a->generic.uiFlags  = UI_CENTER;
        a->generic.status   =
            "Enter/Right: next  Left: previous  Backspace: inherit  "
            "(adaptive ON overrides)";
        a->generic.status_ru =
            "Enter/Right: следующий  Left: предыдущий  Backspace: inherit  "
            "(при включённом adaptive — приоритет за adaptive)";
        Menu_AddItem(&m_ditc.menu, a);
    }
    return true;
}

static void ditc_free(menuFrameWork_t *self)
{
    ditc_clear_items(self);
}

void M_Menu_DemoItemTimerColors(void)
{
    memset(&m_ditc, 0, sizeof(m_ditc));

    m_ditc.menu.name        = "q2prox_demoitemtimers_colors";
    m_ditc.menu.title       = "Demo Item Timer Colors";
    m_ditc.menu.title_ru    = "Цвета таймеров предметов (демо)";
    m_ditc.menu.push        = ditc_push;
    m_ditc.menu.keydown     = ditc_keydown;
    m_ditc.menu.free        = ditc_free;
    m_ditc.menu.status      = CL_RussianDisplayEnabled()
        ? "Верхняя строка — переключатель adaptive; строки ниже задают цвета текста/кольца по предметам"
        : "Top row toggles adaptive mode; rows below set per-item text/ring colours";
    m_ditc.menu.image       = uis.backgroundHandle;
    m_ditc.menu.color.u32   = uis.color.background.u32;
    m_ditc.menu.transparent = uis.transparent;

    List_Append(&ui_menus, &m_ditc.menu.entry);
}
