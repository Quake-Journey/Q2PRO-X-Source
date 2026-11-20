/*
===========================================================================
sounddriver.c - "Sound driver and device" page (q2prox_sound_driver), HF1.

Shows what the player selected and what actually runs (driver, bitness,
device, rate, 32-bit helper state, a pending restart, the last 32-bit
failure), lists the output devices of the running driver family, and offers
the apply / refresh / report actions.  Built on every push and refreshed while
open, like the microphone picker.  Selecting a device is an explicit choice:
it is saved (al_device for 64-bit drivers, al_bridge_device for the 32-bit
helper) and applied with one sound restart.
===========================================================================
*/

#include "ui.h"
#include "../sound/qal.h"
#include "../sound/qal_bridge.h"
#include "system/system.h"
#include "common/utils.h"   // UTF8_TranslitBuffer (S4)

#define SD_DEFAULT  "(default)"
#define SD_STATUS_LINES 6

static struct {
    menuFrameWork_t     menu;
    menuSeparator_t     *status[SD_STATUS_LINES];
    unsigned            refreshed_at;
    bool                rebuild;
    int                 built_provider;
    bool                built_bridge_list;
} m_sd;

static const char *const provider_ru[] = {
    "Автоматически (64-битный звук)", "OpenAL Soft (64 бит)",
    "Системный OpenAL (64 бит)", "Системный OpenAL (32 бита, через мост)"
};

static const char *kind_ru(qal_kind_t k)
{
    switch (k) {
    case QAL_KIND_SOFT:     return "OpenAL Soft (комплектный, 64 бит)";
    case QAL_KIND_LOCAL:    return "OpenAL32.dll рядом с игрой (64 бит)";
    case QAL_KIND_SYSTEM:   return "Системный OpenAL (64 бит)";
    case QAL_KIND_TEST:     return "Тестовая библиотека разработчика";
    case QAL_KIND_BRIDGE:   return "Системный OpenAL (32 бита, через мост)";
    default:                return "нет";
    }
}

static int provider(void)
{
    return Q_clip(Cvar_VariableInteger("al_provider"), 0, 3);
}

static void set_line(int i, const char *en, const char *ru)
{
    menuSeparator_t *s = m_sd.status[i];
    if (!s)
        return;
    if (!s->generic.name || strcmp(s->generic.name, en)) {
        Z_Free(s->generic.name);
        s->generic.name = UI_CopyString(en);
    }
    if (!s->generic.name_ru || strcmp(s->generic.name_ru, ru)) {
        Z_Free(s->generic.name_ru);
        s->generic.name_ru = UI_CopyString(ru);
        /* HF1 round 8 gate H1: the page's text, readable in a test log (only
         * with +set snd_qualification 1, like the device rows of gate S4). */
        if (S_QualificationFixtures())
            Com_Printf("sound driver page: line %d: %s | %s\n", i, en, ru);
    }
}

static void update_status(void)
{
    char en[512], ru[512];
    int p = provider();
    const qal_active_t *a = QAL_Active();
    const qal_selection_t *sel = QAL_Selection();

    Q_snprintf(en, sizeof(en), "Selected: %s", QAL_ProviderName(p));
    Q_snprintf(ru, sizeof(ru), "Выбрано: %s", provider_ru[p]);
    set_line(0, en, ru);

    if (S_BackendPending()) {
        Q_strlcpy(en, "Running: waiting for the 32-bit helper to start", sizeof(en));
        Q_strlcpy(ru, "Работает: ждём запуска 32-битного помощника", sizeof(ru));
    } else if (a->kind == QAL_KIND_NONE) {
        Q_strlcpy(en, "Running: no OpenAL (software engine or sound off)", sizeof(en));
        Q_strlcpy(ru, "Работает: не OpenAL (программный движок или звук выключен)", sizeof(ru));
    } else {
        Q_snprintf(en, sizeof(en), "Running: %s, %d Hz", QAL_KindName(a->kind), QAL_GetSampleRate());
        Q_snprintf(ru, sizeof(ru), "Работает: %s, %d Гц", kind_ru(a->kind), QAL_GetSampleRate());
    }
    set_line(1, en, ru);

    if (a->kind != QAL_KIND_NONE) {
        Q_snprintf(en, sizeof(en), "Device: %s%s", a->device, a->device_fallback ? " (saved device missing: default used)" : "");
        Q_snprintf(ru, sizeof(ru), "Устройство: %s%s", a->device, a->device_fallback ? " (сохранённое не найдено: по умолчанию)" : "");
    } else {
        Q_strlcpy(en, "Device: -", sizeof(en));
        Q_strlcpy(ru, "Устройство: -", sizeof(ru));
    }
    set_line(2, en, ru);

    if (p == 3 || strcmp(QALB_StateName(), "off")) {
        Q_snprintf(en, sizeof(en), "32-bit helper: %s", QALB_StateName());
        Q_snprintf(ru, sizeof(ru), "32-битный помощник: %s",
                   !strcmp(QALB_StateName(), "running") ? "работает" :
                   !strcmp(QALB_StateName(), "off") ? "выключен" :
                   !strcmp(QALB_StateName(), "failed") ? "сбой" :
                   !strcmp(QALB_StateName(), "ready") ? "готов" : "запускается");
    } else {
        Q_strlcpy(en, "32-bit helper: not used", sizeof(en));
        Q_strlcpy(ru, "32-битный помощник: не используется", sizeof(ru));
    }
    set_line(3, en, ru);

    /* HF1 round 7: a driver choice applies by itself (one sound restart, after
     * a map load when one is running); this line only says where it stands.
     * HF1 round 8 (Codex r10 review P1): read from what actually runs, so a
     * failed start - first of the session or after an earlier good one - says
     * so instead of "Selection applied". */
    int want = provider();
    if (Cvar_VariableInteger("s_enable") < 2) {
        Q_strlcpy(en, "Sound engine is not OpenAL: the driver applies when OpenAL is selected", sizeof(en));
        Q_strlcpy(ru, "Звуковой движок не OpenAL: драйвер применится, когда будет выбран OpenAL", sizeof(ru));
    } else if (S_BackendPending()) {
        Q_strlcpy(en, "Applying: the 32-bit helper is starting", sizeof(en));
        Q_strlcpy(ru, "Применяется: запускается 32-битный помощник", sizeof(ru));
    } else if (a->kind == QAL_KIND_NONE) {
        Q_strlcpy(en, "The selected driver did not start (reason in the console)", sizeof(en));
        Q_strlcpy(ru, "Выбранный драйвер не запустился (причина - в консоли)", sizeof(ru));
    } else if (sel->fallback_from_bridge && want == 3) {
        Q_strlcpy(en, "32-bit sound failed: 64-bit sound is used this session", sizeof(en));
        Q_strlcpy(ru, "32-битный звук не запустился: в этом сеансе 64-битный звук", sizeof(ru));
    } else if (sel->fallback_from_bridge || !QAL_RunningMatchesChoice()) {
        Q_strlcpy(en, "Applying: sound restarts with the selected driver", sizeof(en));
        Q_strlcpy(ru, "Применяется: звук перезапускается с выбранным драйвером", sizeof(ru));
    } else {
        Q_strlcpy(en, "Selection applied", sizeof(en));
        Q_strlcpy(ru, "Выбор применён", sizeof(ru));
    }
    set_line(4, en, ru);

    const char *fail = QAL_BridgeFailure();
    if (fail) {
        Q_snprintf(en, sizeof(en), "Last 32-bit failure: %s", fail);
        Q_snprintf(ru, sizeof(ru), "Последний сбой 32-бит: %s", fail);
    } else {
        en[0] = ru[0] = 0;
    }
    set_line(5, en, ru);
}

/* English label for a device name (Fable review round 2, S4).  Every ASCII
 * part of the name is kept and only the characters the English font cannot
 * draw are transliterated ("Generic Software on Динамики (2- Creative SB
 * X-Fi)" -> "Generic Software on Dinamiki (2- Creative SB X-Fi)"), so the
 * driver kind and the card stay readable.  A label already used on this
 * page gets " #2", " #3", ...: two devices never look the same.  The row's
 * command keeps the exact name, so the choice opens exactly that device. */
#define SD_MAX_LABELS 64
static char sd_labels[SD_MAX_LABELS][256];
static int  sd_nlabels;

static bool en_label_used(const char *label)
{
    for (int i = 0; i < sd_nlabels; i++)
        if (!Q_stricmp(sd_labels[i], label))
            return true;
    return false;
}

static void en_label(const char *raw, char *out, size_t size)
{
    char base[256];
    if (CL_MenuRussianDisplayEnabled())
        Q_strlcpy(base, raw, sizeof(base));
    else
        UTF8_TranslitBuffer(base, raw, sizeof(base));
    Q_strlcpy(out, base, size);
    for (int n = 2; en_label_used(out) && n < 1000; n++)
        Q_snprintf(out, size, "%s #%d", base, n);
    if (sd_nlabels < SD_MAX_LABELS)
        Q_strlcpy(sd_labels[sd_nlabels++], out, sizeof(sd_labels[0]));
}

static menuSound_t device_activate(menuCommon_t *self)
{
    menuAction_t *a = (menuAction_t *)self;
    const char *raw = a->cmd ? a->cmd : "";
    const char *value = !strcmp(raw, SD_DEFAULT) ? "" : raw;
    Cvar_Set(provider() == 3 ? "al_bridge_device" : "al_device", value);
    Cbuf_AddText(&cmd_buffer, "snd_restart\n");
    m_sd.rebuild = true;
    return QMS_IN;
}

static menuSound_t command_activate(menuCommon_t *self)
{
    menuAction_t *a = (menuAction_t *)self;
    if (a->cmd && *a->cmd) {
        Cbuf_AddText(&cmd_buffer, a->cmd);
        Cbuf_AddText(&cmd_buffer, "\n");
    }
    m_sd.rebuild = true;
    return QMS_IN;
}

static void add_separator(const char *en, const char *ru, bool section, menuSeparator_t **keep)
{
    menuSeparator_t *s = UI_Mallocz(sizeof(*s));
    s->generic.type = MTYPE_SEPARATOR;
    if (en)
        s->generic.name = UI_CopyString(en);
    if (ru)
        s->generic.name_ru = UI_CopyString(ru);
    if (section)
        s->generic.flags |= QMF_SECTION_HEADER;
    if (keep)
        *keep = s;
    Menu_AddItem(&m_sd.menu, s);
}

static void add_action(const char *en, const char *ru, const char *status, const char *status_ru,
                       const char *cmd, menuSound_t (*fn)(menuCommon_t *), bool focus)
{
    menuAction_t *a = UI_Mallocz(sizeof(*a));
    a->generic.type = MTYPE_ACTION;
    a->generic.name = UI_CopyString(en);
    if (ru)
        a->generic.name_ru = UI_CopyString(ru);
    if (status)
        a->generic.status = UI_CopyString(status);
    if (status_ru)
        a->generic.status_ru = UI_CopyString(status_ru);
    a->cmd = UI_CopyString(cmd ? cmd : "");
    a->generic.activate = fn;
    a->generic.uiFlags = UI_CENTER;
    if (focus)
        a->generic.flags |= QMF_HASFOCUS;
    Menu_AddItem(&m_sd.menu, a);
}

static void clear_items(void)
{
    for (int i = 0; i < m_sd.menu.nitems; i++) {
        menuCommon_t *c = m_sd.menu.items[i];
        Z_Free(c->name);
        Z_Free(c->name_ru);
        Z_Free(c->status);
        Z_Free(c->status_ru);
        if (c->type == MTYPE_ACTION)
            Z_Free(((menuAction_t *)c)->cmd);
        Z_Free(c);
    }
    Z_Free(m_sd.menu.items);
    m_sd.menu.items = NULL;
    m_sd.menu.nitems = 0;
    memset(m_sd.status, 0, sizeof(m_sd.status));
}

static void build(void)
{
    clear_items();
    int p = provider();
    bool bridge = p == 3;
    const qal_active_t *a = QAL_Active();

    add_separator("Current state", "Текущее состояние", true, NULL);
    for (int i = 0; i < SD_STATUS_LINES; i++)
        add_separator("", "", false, &m_sd.status[i]);
    update_status();

    add_separator("Output device", "Устройство вывода", true, NULL);
    const char *saved = Cvar_VariableString(bridge ? "al_bridge_device" : "al_device");
    bool on_default = !saved[0];
    add_action(SD_DEFAULT, "(по умолчанию)",
               bridge ? "Use the 32-bit driver's default device; applies with one sound restart."
                      : "Use the default output of the selected 64-bit driver; applies with one sound restart.",
               bridge ? "Устройство по умолчанию 32-битного драйвера; применяется одним перезапуском звука."
                      : "Устройство по умолчанию выбранного 64-битного драйвера; применяется одним перезапуском звука.",
               SD_DEFAULT, device_activate, on_default);

    /* Lists come from the RUNNING driver family; another family's names
     * would never open. */
    const char *list = NULL;
    bool family_runs = bridge ? (a->kind == QAL_KIND_BRIDGE || QALB_DeviceList() != NULL)
                              : (a->kind != QAL_KIND_NONE && a->kind != QAL_KIND_BRIDGE);
    if (bridge)
        list = QALB_DeviceList();
    else if (family_runs)
        list = QAL_GetDeviceList();
    m_sd.built_bridge_list = bridge && list;
    sd_nlabels = 0;
    if (list && *list) {
        for (const char *d = list; *d; d += strlen(d) + 1) {
            char label[256];
            en_label(d, label, sizeof(label));
            if (S_QualificationFixtures())  // only with +set snd_qualification 1 (gate S4)
                Com_Printf("sound driver page: device row \"%s\"\n", label);
            add_action(label, d, "Use this output device; applies with one sound restart.",
                       "Использовать это устройство; применяется одним перезапуском звука.",
                       d, device_activate, !on_default && !strcmp(d, saved));
        }
    } else if (bridge) {
        add_separator("Press Refresh to list the 32-bit devices.",
                      "Нажмите «Обновить», чтобы увидеть 32-битные устройства.", false, NULL);
    } else {
        add_separator("The list appears when the selected driver runs.",
                      "Список появится, когда выбранный драйвер заработает.", false, NULL);
    }

    add_separator("Actions", "Действия", true, NULL);
    add_action("Restart sound", "Перезапустить звук",
               "Restart sound now. The driver and the device apply by themselves when chosen.",
               "Перезапустить звук сейчас. Драйвер и устройство применяются сами, когда их выбирают.",
               "snd_restart", command_activate, false);
    if (bridge) {
        add_action("Refresh 32-bit devices", "Обновить 32-битные устройства",
                   "Ask the 32-bit helper for its device list (starts the helper if needed).",
                   "Запросить у 32-битного помощника список устройств (при необходимости запускает его).",
                   "al_bridge_refresh_devices", command_activate, false);
        add_action("Retry 32-bit sound", "Повторить запуск 32-битного звука",
                   "Clear the last 32-bit failure and start the helper again.",
                   "Сбросить последний сбой 32-битного звука и запустить помощник заново.",
                   "al_bridge_retry", command_activate, false);
    }
    add_action("32-bit audio settings...", "Настройки 32-битного звука...",
               "Fallback, timing and diagnostics of the 32-bit helper.",
               "Резерв, тайминги и диагностика 32-битного помощника.",
               "pushmenu q2prox_sound_bridge", command_activate, false);
    add_action("Save sound report", "Сохранить отчёт о звуке",
               "Write the running driver, device, capabilities and statistics to a new text file (path in the console).",
               "Записать работающий драйвер, устройство, возможности и статистику в новый текстовый файл (путь в консоли).",
               "snd_report", command_activate, false);

    m_sd.built_provider = p;
    m_sd.rebuild = false;
    m_sd.refreshed_at = Sys_Milliseconds();
}

static bool SoundDriver_Push(menuFrameWork_t *self)
{
    (void)self;
    m_sd.menu.title = CL_MenuRussianDisplayEnabled() ? "Звуковой драйвер и устройство" : "Sound driver and device";
    build();
    return true;
}

static void SoundDriver_Draw(menuFrameWork_t *self)
{
    unsigned now = Sys_Milliseconds();
    if (now - m_sd.refreshed_at > 500) {
        /* Structure changes (another driver family, a device list that just
         * arrived) rebuild the page; otherwise only the status text moves. */
        bool list_now = provider() == 3 && QALB_DeviceList() != NULL;
        if (m_sd.rebuild || m_sd.built_provider != provider() || list_now != m_sd.built_bridge_list) {
            build();
            Menu_Init(&m_sd.menu);
        } else {
            update_status();
            m_sd.refreshed_at = now;
        }
    }
    Menu_Draw(self);
}

static void SoundDriver_Free(menuFrameWork_t *self)
{
    (void)self;
    clear_items();
    memset(&m_sd, 0, sizeof(m_sd));
}

void M_Menu_SoundDriver(void)
{
    m_sd.menu.name        = "q2prox_sound_driver";
    m_sd.menu.title       = "Sound driver and device";
    m_sd.menu.push        = SoundDriver_Push;
    m_sd.menu.book_page = true;
    m_sd.menu.draw        = SoundDriver_Draw;
    m_sd.menu.free        = SoundDriver_Free;
    m_sd.menu.image       = uis.backgroundHandle;
    m_sd.menu.color.u32   = uis.color.background.u32;
    m_sd.menu.transparent = uis.transparent;
    List_Append(&ui_menus, &m_sd.menu.entry);
}
