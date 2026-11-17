/*
Copyright (C) 2026 Q2PRO-X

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

// mods.c -- guided "Mods..." menu. Lists locally installed mod folders that
// contain a game DLL (native 64-bit, or legacy 32-bit via the bridge) and lets
// the user switch to one. Rows come from the runtime scanner (q2prox_modscan),
// so this is a code-built menu. It is built from MTYPE_ACTION rows (one per mod)
// added in the push hook, so the standard guided-menu chrome centers and frames
// it exactly like every other menu (Play offline.../Options...). Row 0 is always
// "baseq2 (local)".

#include "ui.h"
#include "client/q2prox_modscan.h"

static menuFrameWork_t  m_mods;

static void FreeItems(void)
{
    for (int i = 0; i < m_mods.nitems; i++) {
        menuAction_t *a = m_mods.items[i];
        Z_Free(a->generic.name);
        Z_Free(a->generic.name_ru);
        Z_Free(a->generic.status);
        Z_Free(a->generic.status_ru);
        Z_Free(a->cmd);
        Z_Free(a);
    }
    m_mods.nitems = 0;
    // Menu_AddItem reallocs items only while nitems>0; once we reset nitems to 0
    // it would UI_Malloc a fresh array on the next Push and orphan this one. Free
    // it here so re-opening the menu doesn't leak the items array (544 bytes).
    Z_Free(m_mods.items);
    m_mods.items = NULL;
}

static menuSound_t ModActivate(menuCommon_t *self)
{
    menuAction_t *a = (menuAction_t *)self;
    if (a->cmd) {
        Cbuf_AddText(&cmd_buffer, a->cmd);
        Cbuf_AddText(&cmd_buffer, "\n");
    }
    return QMS_SILENT;
}

static bool Push(menuFrameWork_t *self)
{
    // rebuild rows from the current scan (cheap: cache size+mtime fast path).
    FreeItems();
    CL_ModScan_Refresh(false);

    int n = CL_ModScan_Count();
    for (int i = 0; i < n; i++) {
        q2x_mod_view_t v;
        if (!CL_ModScan_Get(i, &v))
            continue;

        char label[160];
        char label_ru[160];
        if (v.is_base) {
            Q_snprintf(label,    sizeof(label),    "%s (local)", v.display);
            Q_snprintf(label_ru, sizeof(label_ru), "%s (локально)", v.display);
        } else if (v.kind == Q2X_MOD_BRIDGE32) {
            Q_snprintf(label,    sizeof(label),    "%s (bridge)", v.display);
            Q_snprintf(label_ru, sizeof(label_ru), "%s (мост)", v.display);
        } else {
            Q_strlcpy(label,    v.display, sizeof(label));
            Q_strlcpy(label_ru, v.display, sizeof(label_ru));
        }

        // Switch the gamedir: `disconnect` first because `game` is a latched
        // cvar and can't change while a map/server is running ("game may be set
        // from command line only"); a no-op when not connected. Setting `game`
        // then fires fs_game_changed, which restarts the FS and reloads that
        // mod's configs (baseq2/q2pro-x then <gamedir>/q2pro-x). No map is
        // started; the mod's native/bridge DLL loads when a map next starts.
        char cmd[320];
        Q_snprintf(cmd, sizeof(cmd),
                   "forcemenuoff; disconnect; wait; game \"%s\"; echo \"[mods] %s loaded (config reloaded)\"",
                   v.folder, v.folder);

        menuAction_t *a = UI_Mallocz(sizeof(*a));
        a->generic.type     = MTYPE_ACTION;
        a->generic.name     = UI_CopyString(label);
        a->generic.name_ru  = UI_CopyString(label_ru);
        a->generic.activate = ModActivate;
        a->generic.uiFlags  = UI_CENTER;
        a->generic.status   = UI_CopyString(v.is_base
            ? "Switch to baseq2 (local)."
            : (v.kind == Q2X_MOD_BRIDGE32
               ? "Switch to this 32-bit mod (runs via the bridge); reloads its config."
               : "Switch to this mod; reloads its config."));
        a->generic.status_ru = UI_CopyString(v.is_base
            ? "Переключиться на baseq2 (локальный)."
            : (v.kind == Q2X_MOD_BRIDGE32
               ? "Переключиться на этот 32-битный мод (работает через мост); перезагружает его конфиг."
               : "Переключиться на этот мод; перезагружает его конфиг."));
        a->cmd = UI_CopyString(cmd);

        Menu_AddItem(&m_mods, a);
    }

    return true;
}

static void Free(menuFrameWork_t *self)
{
    FreeItems();
    Z_Free(m_mods.items);
    memset(&m_mods, 0, sizeof(m_mods));
}

void M_Menu_Mods(void)
{
    m_mods.name        = "mods";
    m_mods.title       = "Mods";
    m_mods.title_ru    = "Моды";   // submenu title in Russian UI (row is "Моды...")
    m_mods.push        = Push;          // build rows before Menu_Init/Menu_Size
    m_mods.free        = Free;
    m_mods.image       = uis.backgroundHandle;
    m_mods.color.u32   = uis.color.background.u32;
    m_mods.transparent = uis.transparent;
    // no custom size hook -> default Menu_Size centers + frames the action rows,
    // exactly like the other guided menus.

    List_Append(&ui_menus, &m_mods.entry);
}
