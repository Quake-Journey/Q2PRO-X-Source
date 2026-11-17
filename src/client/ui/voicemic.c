/*
===========================================================================
voicemic.c — microphone picker submenu (q2prox_voice_mic_pick)

Pushed from the Voice Chat page's "mic device..." action. Rebuilds its
rows on every push from the current OpenAL ALC_EXT_CAPTURE enumeration,
so freshly plugged / unplugged USB mics show up without a restart.

First row is "(default)" — the product-locked default that follows the
Windows system default mic. Remaining rows are each enumerated capture
device. Selecting a row writes vc_mic_device and pops back to Voice Chat.

Console commands voice_mic_list / voice_mic_pick remain available as
advanced fallback.

This menu is registered at UI_Init time, but its items are populated on
Push — QAL is not loaded until S_Init, which runs after UI_Init. Building
on Push also lets the list reflect hot-plugged devices.
===========================================================================
*/

#include "ui.h"
#include "../sound/qal.h"

#define VOICEMIC_DEFAULT_NAME  "(default)"

static struct {
    menuFrameWork_t menu;
} m_voicemic;

static menuSound_t VoiceMic_Activate(menuCommon_t *self)
{
    // Backend identity is the raw UTF-8 OpenAL device string, stored in
    // `cmd` so OpenAL / vc_mic_device receive the exact byte sequence
    // the OS enumerated — regardless of what display-label we're
    // showing. Display label (`generic.name`) may be a translated
    // English-facing form in EN mode.
    menuAction_t *a = (menuAction_t *)self;
    const char *target = (a->cmd && *a->cmd) ? a->cmd
                                             : (self->name ? self->name : "");
    if (!*target)
        return QMS_BEEP;
    Cvar_Set("vc_mic_device", target);
    Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "vc_mic_device = \"%s\"\n", target);
    UI_PopMenu();
    return QMS_OUT;
}

/* Build an English-facing display label from a raw UTF-8 OpenAL device
 * string. Strategy: if the device-name prefix before the first "(" is
 * Cyrillic (localized OS label like "Микрофон" / "Набор микрофонов" /
 * "Наушники"), replace it with the generic English word "Microphone".
 * Everything from "(" onwards — which is typically the ASCII hardware
 * identifier (Realtek / NVIDIA / HyperX / ...) — is preserved
 * verbatim.
 *
 *   "Микрофон (NVIDIA Broadcast)"          -> "Microphone (NVIDIA Broadcast)"
 *   "Набор микрофонов (Pico Streaming)"    -> "Microphone (Pico Streaming)"
 *   "Microphone (Realtek Audio)"           -> (unchanged)
 *   "(default)"                            -> (unchanged)
 *
 * Not transliteration — the Russian OS prefix is replaced with a real
 * English word. Backend identity (vc_mic_device, Cvar_Set target) is
 * kept separately in a->cmd, so device selection is exact regardless
 * of what the user sees.
 *
 * Pure ASCII inputs (including the "(default)" row) pass through
 * untouched. If the name has no "(" at all but contains Cyrillic, the
 * entire thing becomes "Microphone" — acceptable fallback; it means
 * we couldn't recover an ASCII hardware identifier. */
static void vm_make_en_label(const char *raw, char *out, size_t out_size)
{
    if (!out || out_size == 0)
        return;
    if (!raw) {
        out[0] = '\0';
        return;
    }

    const char *paren = strchr(raw, '(');
    const char *prefix_end = paren ? paren : raw + strlen(raw);

    bool has_cyr = false;
    for (const char *p = raw; p < prefix_end; p++) {
        if ((byte)*p >= 0x80) {
            has_cyr = true;
            break;
        }
    }

    size_t off = 0;
    if (has_cyr) {
        // Replace localized prefix with the generic English word.
        const char *repl = paren ? "Microphone " : "Microphone";
        while (*repl && off + 1 < out_size)
            out[off++] = *repl++;
    } else {
        // ASCII prefix — keep verbatim.
        for (const char *p = raw; p < prefix_end && off + 1 < out_size; p++)
            out[off++] = *p;
    }

    // Append the parenthesized detail portion unchanged.
    if (paren) {
        for (const char *p = paren; *p && off + 1 < out_size; p++)
            out[off++] = *p;
    }

    out[off] = '\0';
}

// Drop all action rows previously added by a prior Push. Idempotent.
static void VoiceMic_ClearItems(menuFrameWork_t *self)
{
    for (int i = 0; i < self->nitems; i++) {
        menuAction_t *a = self->items[i];
        Z_Free(a->generic.name);
        Z_Free(a->generic.status);
        Z_Free(a->generic.status_ru);
        Z_Free(a->cmd);
        Z_Free(a);
    }
    Z_Free(self->items);
    self->items = NULL;
    self->nitems = 0;
}

/* `raw_device` is the exact UTF-8 OpenAL device string (or the literal
 * "(default)" for the first row). In Russian mode the menu renderer's
 * dual-font path shows that string verbatim with real Cyrillic. In
 * English mode the display label is transformed via vm_make_en_label
 * so the user sees "Microphone (..)"-style English-facing rows
 * instead of raw OS Russian. Either way, a->cmd always holds the
 * unchanged raw OpenAL string so vc_mic_device and device selection
 * receive the exact byte sequence OpenAL enumerated. */
static void VoiceMic_AddAction(const char *raw_device, const char *status,
                               const char *status_ru, bool focus)
{
    menuAction_t *a = UI_Mallocz(sizeof(*a));
    a->generic.type     = MTYPE_ACTION;

    if (CL_RussianDisplayEnabled()) {
        a->generic.name = UI_CopyString(raw_device);
    } else {
        char label[160];
        vm_make_en_label(raw_device, label, sizeof(label));
        a->generic.name = UI_CopyString(label);
    }
    a->cmd = UI_CopyString(raw_device);

    if (status)
        a->generic.status = UI_CopyString(status);
    if (status_ru)
        a->generic.status_ru = UI_CopyString(status_ru);
    a->generic.activate = VoiceMic_Activate;
    a->generic.uiFlags  = UI_CENTER;
    if (focus)
        a->generic.flags |= QMF_HASFOCUS;
    Menu_AddItem(&m_voicemic.menu, a);
}

static bool VoiceMic_Push(menuFrameWork_t *self)
{
    VoiceMic_ClearItems(self);

    // Localize the picker title. Menu renderer's dual-font path handles
    // the Cyrillic bytes through the supplementary atlas, so we can
    // just swap the pointer. Both strings are compile-time literals;
    // menu->title is not Z_Free'd by VoiceMic_Free (C-built menu with
    // its own free callback), so lifetime is safe.
    self->title = CL_RussianDisplayEnabled() ? "Выбор микрофона"
                                             : "Select microphone";

    // Identify the currently-selected device so we can focus the matching
    // row on open. Empty / "(default)" both map to the default row.
    cvar_t *cur = Cvar_FindVar("vc_mic_device");
    const char *cur_name = (cur && cur->string[0]) ? cur->string : VOICEMIC_DEFAULT_NAME;
    bool on_default = !strcmp(cur_name, VOICEMIC_DEFAULT_NAME);

    // Row 1 — default, always present. Status shows what Windows currently
    // resolves it to so the user understands what "(default)" means here.
    const char *sysdef = QAL_GetDefaultCaptureDevice();
    char default_status[256];
    char default_status_ru[256];
    if (sysdef && *sysdef) {
        Q_snprintf(default_status, sizeof(default_status),
                   "Follow the Windows default mic (currently: %s)", sysdef);
        Q_snprintf(default_status_ru, sizeof(default_status_ru),
                   "Следовать Windows default-мик (сейчас: %s)", sysdef);
    } else {
        Q_strlcpy(default_status,
                  "Follow the Windows default mic",
                  sizeof(default_status));
        Q_strlcpy(default_status_ru,
                  "Следовать Windows default-мик",
                  sizeof(default_status_ru));
    }
    VoiceMic_AddAction(VOICEMIC_DEFAULT_NAME, default_status,
                       default_status_ru, on_default);

    // Enumerated capture devices (null-separated, double-null terminated).
    // The raw UTF-8 OpenAL string is used verbatim as the row label —
    // UI_DrawString's dual-font path renders Cyrillic correctly when RU
    // display is effective, and Activate writes the same string into
    // vc_mic_device so backend identity stays exact.
    bool found_selection = on_default;
    const char *list = QAL_EnumerateCaptureDevices();
    if (list && *list) {
        while (*list) {
            bool focus = !found_selection && !strcmp(list, cur_name);
            if (focus)
                found_selection = true;
            VoiceMic_AddAction(list,
                               "Select this microphone (overrides Windows default)",
                               "Выбрать этот микрофон (переопределяет Windows default)",
                               focus);
            list += strlen(list) + 1;
        }
    }

    // If stored selection matched nothing (e.g. mic unplugged between
    // sessions), focus the default row so the user doesn't land on an
    // unresponsive first row.
    if (!found_selection && self->nitems > 0)
        ((menuCommon_t *)self->items[0])->flags |= QMF_HASFOCUS;

    return true;
}

static void VoiceMic_Free(menuFrameWork_t *self)
{
    VoiceMic_ClearItems(self);
    memset(&m_voicemic, 0, sizeof(m_voicemic));
}

void M_Menu_VoiceMicPick(void)
{
    m_voicemic.menu.name        = "q2prox_voice_mic_pick";
    m_voicemic.menu.title       = "Select microphone";
    m_voicemic.menu.push        = VoiceMic_Push;
    m_voicemic.menu.free        = VoiceMic_Free;
    m_voicemic.menu.image       = uis.backgroundHandle;
    m_voicemic.menu.color.u32   = uis.color.background.u32;
    m_voicemic.menu.transparent = uis.transparent;

    // Items are (re)built on every Push so the list reflects current
    // enumeration state, including hot-plugged devices.

    List_Append(&ui_menus, &m_voicemic.menu.entry);
}
