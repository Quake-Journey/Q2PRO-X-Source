/* Q2PRO-X Beta11: documentation enriches the live registry; it does not hide it. */
#include "client.h"
#include "cvar_browser_registry.h"

static const q2prox_cvar_info_t **entries;
static q2prox_cvar_info_t *extra_cvars;
static q2px_cmdcat_entry_t *extra_commands;
static int entry_count, extra_cvar_count, extra_command_count;
static unsigned cvar_generation, command_generation;
static bool initialized;

static int compare_info(const void *a, const void *b)
{
    const q2prox_cvar_info_t *const *x = a, *const *y = b;
    return Q_stricmp((*x)->name, (*y)->name);
}

static bool has_documented_cvar(const char *name, int count)
{
    int lo = 0, hi = count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        int order = Q_stricmp(name, entries[mid]->name);
        if (!order) return true;
        if (order < 0) hi = mid;
        else lo = mid + 1;
    }
    return false;
}

static void count_command(const char *name, void *opaque)
{
    (void)name;
    ++*(int *)opaque;
}

static void add_command(const char *name, void *opaque)
{
    (void)opaque;
    for (int i = 0; i < Q2PX_CmdCatalog_Count(); i++) {
        const q2px_cmdcat_entry_t *entry = Q2PX_CmdCatalog_Get(i);
        if (!Q_stricmp(name, entry->name)) return;
    }
    const char *en = NULL, *ru = NULL, *usage = NULL, *ru_usage = NULL;
    Q2PX_CmdCatalog_Describe(name, false, &en, &usage);
    Q2PX_CmdCatalog_Describe(name, true, &ru, &ru_usage);
    char *copy = Z_CopyString(name);
    extra_commands[extra_command_count++] = (q2px_cmdcat_entry_t){
        .id = copy, .name = copy,
        .group = Q2PX_CMDCAT_GROUP_RUNTIME,
        .risk = Q2PX_CMDCAT_RISK_UNSPECIFIED,
        .action = Q2PX_CMDCAT_ACTION_PREFILL_CONSOLE,
        .en_title = copy, .ru_title = copy,
        .en_desc = en ? en : "Registered command without detailed reference. Selecting it only prefills the console; it does not execute the command.",
        .ru_desc = ru ? ru : "Зарегистрированная команда без подробной справки. При выборе её имя переносится в консоль без выполнения.",
        .syntax = usage && *usage ? usage : copy,
        .example = "", .variants = "", .en_options = "", .ru_options = "",
    };
}

void CBR_Shutdown(void)
{
    for (int i = 0; i < extra_cvar_count; i++) Z_Free((void *)extra_cvars[i].name);
    for (int i = 0; i < extra_command_count; i++) Z_Free((void *)extra_commands[i].name);
    Z_Free(entries); Z_Free(extra_cvars); Z_Free(extra_commands);
    entries = NULL; extra_cvars = NULL; extra_commands = NULL;
    entry_count = extra_cvar_count = extra_command_count = 0;
    initialized = false;
}

bool CBR_Refresh(void)
{
    unsigned cv = Cvar_RegistryGeneration(), cmd = Cmd_RegistryGeneration();
    if (initialized && cv == cvar_generation && cmd == command_generation)
        return false;
    CBR_Shutdown();
    int live_count = 0, command_count = 0;
    for (cvar_t *v = cvar_vars; v; v = v->next) live_count++;
    Cmd_ForEach(count_command, &command_count);
    int documented = q2prox_cvar_info_q2pro_count + q2prox_cvar_info_q2prox_count;
    entries = Z_Malloc((documented + live_count + 1) * sizeof(*entries));
    extra_cvars = Z_Malloc((live_count + 1) * sizeof(*extra_cvars));
    extra_commands = Z_Malloc((command_count + 1) * sizeof(*extra_commands));
    for (int i = 0; i < q2prox_cvar_info_q2pro_count; i++)
        entries[entry_count++] = &q2prox_cvar_info_q2pro[i];
    for (int i = 0; i < q2prox_cvar_info_q2prox_count; i++)
        entries[entry_count++] = &q2prox_cvar_info_q2prox[i];
    qsort(entries, documented, sizeof(*entries), compare_info);
    for (cvar_t *v = cvar_vars; v; v = v->next) {
        if (has_documented_cvar(v->name, documented)) continue;
        q2prox_cvar_info_t *entry = &extra_cvars[extra_cvar_count++];
        const q2prox_cvar_info_t *info = Q2PROX_CvarInfo_Find(v->name);
        *entry = info ? *info : (q2prox_cvar_info_t){
            .desc = "Registered variable without detailed reference. Current and default values are shown separately.",
            .values = "The owning subsystem defines the accepted values.",
            .source = Q2PROX_CVAR_RUNTIME,
            .desc_ru = "Зарегистрированная переменная без подробной справки. Текущее значение и значение по умолчанию показаны отдельно.",
            .values_ru = "Допустимые значения определяет подсистема, зарегистрировавшая переменную.",
        };
        entry->name = Z_CopyString(v->name);
        entries[entry_count++] = entry;
    }
    Cmd_ForEach(add_command, NULL);
    cvar_generation = cv; command_generation = cmd; initialized = true;
    return true;
}

int CBR_CvarCount(void) { return entry_count; }
const q2prox_cvar_info_t *CBR_CvarAt(int index)
{
    return index >= 0 && index < entry_count ? entries[index] : NULL;
}
int CBR_CommandCount(void) { return Q2PX_CmdCatalog_Count() + extra_command_count; }
const q2px_cmdcat_entry_t *CBR_CommandAt(int index)
{
    int base = Q2PX_CmdCatalog_Count();
    if (index < 0) return NULL;
    if (index < base) return Q2PX_CmdCatalog_Get(index);
    index -= base;
    return index < extra_command_count ? &extra_commands[index] : NULL;
}
