/* Personal frag feedback: server event -> bounded state -> local presentation.
 * No game commands, score writes, prediction hooks or network requests. */
#include "client.h"
#include "arena_hud.h"
#include "frag_feed.h"
#include "frag_feed_parser.h"
#include "console_font.h"
#include "opentdm_team_hud.h"
#include "ui/ui.h"

enum { FF_HIGHLIGHT, FF_NAMECOLOR, FF_KILLS, FF_DEATHS, FF_WEAPON,
       FF_X, FF_Y, FF_SCALE, FF_TIME, FF_LINES, FF_COLOR, FF_BG, FF_BG_ALPHA, FF_ALPHA,
       FF_CVARS };
static const struct { const char *name, *value; } ff_defaults[FF_CVARS] = {
    {"cl_fragfeed_highlight", "1"}, {"cl_fragfeed_name_color", "#8FE38B"},
    {"cl_fragfeed_kills", "0"}, {"cl_fragfeed_deaths", "0"},
    {"cl_fragfeed_weapon", "1"}, {"cl_fragfeed_x", "0"},
    {"cl_fragfeed_y", "48"}, {"cl_fragfeed_scale", "1"},
    {"cl_fragfeed_time", "2"}, {"cl_fragfeed_lines", "3"},
    {"cl_fragfeed_color", "#E7EDF2"}, {"cl_fragfeed_background", "1"},
    {"cl_fragfeed_background_alpha", "0.65"}, {"cl_fragfeed_alpha", "1"}
};
static cvar_t *ff_cv[FF_CVARS];
typedef struct {
    char name[MAX_QPATH];
    q2px_obit_weapon_t weapon;
    unsigned time;
    int frame;
    bool active, death, teamkill, dead_seen, neutral;
} ff_event_t;
static ff_event_t ff_kills[3], ff_death;
static byte ff_highlight[FF_TEXT];
static unsigned ff_preview_start;
static bool ff_preview;
static struct { int frame, victim, killer; } ff_seen[32];
static int ff_seen_count;
static int ff_teamflags;
static bool ff_teamflags_known;
static bool server_coop;

void FragFeed_OnServerStatus(const netadr_t *from, const char *info)
{
    /* Passive consumer of an already validated status response. Never sends a
     * query, and never trusts data about a neighbouring/browser-only server. */
    if (cls.state < ca_connected || !from ||
        !NET_IsEqualAdr(from, &cls.serverAddress)) return;
    server_coop = !strcmp(Info_ValueForKey(info,"coop"),"1") || !strcmp(Info_ValueForKey(info,"deathmatch"),"0");
    const char *value = Info_ValueForKey(info, "dmflags");
    if (!value || !*value) return;
    char *end;
    long flags = strtol(value, &end, 10);
    if (*end || flags < 0 || flags > INT_MAX) return;
    ff_teamflags = flags;
    ff_teamflags_known = true;
}

static bool FF_Playing(void)
{
    return cls.state == ca_active && !cls.demo.playback &&
        cl.serverstate != ss_broadcast && cl.clientNum >= 0 &&
        cl.clientNum < MAX_CLIENTS &&
        !cl.frame.ps.stats[STAT_SPECTATOR] && !cl.frame.ps.stats[STAT_CHASE] &&
        cl.frame.ps.pmove.pm_type != PM_SPECTATOR &&
        !(info_spectator && info_spectator->integer);
}

void FragFeed_Clear(void)
{
    memset(ff_kills, 0, sizeof(ff_kills));
    memset(&ff_death, 0, sizeof(ff_death));
    memset(ff_highlight, 0, sizeof(ff_highlight));
    ff_seen_count = 0;
    ff_teamflags_known = false;
    server_coop = false;
    ff_preview = false;
}

void FragFeed_EndPrint(void)
{
    memset(ff_highlight, 0, sizeof(ff_highlight));
}

bool FragFeed_HighlightByte(size_t offset)
{
    return offset < sizeof(ff_highlight) && ff_highlight[offset] &&
        ff_cv[FF_HIGHLIGHT] && ff_cv[FF_HIGHLIGHT]->integer;
}

static uint32_t FF_Color(int var, float alpha)
{
    color_t c;
    if (!ff_cv[var] || !SCR_ParseColor(ff_cv[var]->string, &c))
        SCR_ParseColor(ff_defaults[var].value, &c);
    c.u8[3] = Q_rint(255 * alpha);
    return c.u32;
}

uint32_t FragFeed_NameColor(void)
{
    if (!ff_cv[FF_HIGHLIGHT] || !ff_cv[FF_HIGHLIGHT]->integer)
        return MakeColor(255, 241, 176, 255);
    return FF_Color(FF_NAMECOLOR, 1);
}

static bool FF_TeamKill(const ff_obituary_t *o)
{
    if (o->teamkill) return true;
    char a[64], b[64];
    if (OTH_IsOpenTDMRuntime())
        return OTH_GetTeamLabelForSlot(o->killer, a, sizeof(a)) &&
            OTH_GetTeamLabelForSlot(o->victim, b, sizeof(b)) && !strcmp(a, b);
    /* Stock and OpenFFA use the server's model/skin team flags. Do not infer
     * team membership from equal skins in an ordinary FFA match. */
    int flags = cls.serverAddress.type == NA_LOOPBACK ?
        Cvar_VariableInteger("dmflags") : ff_teamflags_known ? ff_teamflags : 0;
    if (!(flags & (DF_MODELTEAMS | DF_SKINTEAMS))) return false;
    const char *sa = strchr(cl.configstrings[cl.csr.playerskins + o->killer], '\\');
    const char *sb = strchr(cl.configstrings[cl.csr.playerskins + o->victim], '\\');
    if (!sa || !sb) return false;
    Q_strlcpy(a, sa + 1, sizeof(a)); Q_strlcpy(b, sb + 1, sizeof(b));
    char *ea = strchr(a, '/'), *eb = strchr(b, '/');
    if (!ea || !eb) return false;
    if (flags & DF_MODELTEAMS) { *ea = 0; *eb = 0; return !strcmp(a, b); }
    return !strcmp(ea + 1, eb + 1);
}

bool CL_PresentationOpponents(int me, int other)
{
    if (me<0 || other<0 || me==other || me>=cl.maxclients || other>=cl.maxclients) return false;
    if (OTH_IsOpenTDMRuntime() || !Q_stricmp(cl.gamedir,"opentdm-x")) {
        char a[64], b[64];
        return OTH_GetTeamLabelForSlot(me,a,sizeof(a)) && OTH_GetTeamLabelForSlot(other,b,sizeof(b)) && Q_stricmp(a,b);
    }
    if (cls.serverAddress.type==NA_LOOPBACK ? Cvar_VariableInteger("coop") : server_coop) return false;
    ff_obituary_t peers={.killer=me,.victim=other};
    return !FF_TeamKill(&peers);
}

static bool FF_Duplicate(const ff_obituary_t *o)
{
    for (int i = 0; i < min(ff_seen_count, (int)q_countof(ff_seen)); i++)
        if (ff_seen[i].frame == cl.frame.number &&
            ff_seen[i].victim == o->victim && ff_seen[i].killer == o->killer)
            return true;
    int i = ff_seen_count++ % q_countof(ff_seen);
    ff_seen[i].frame = cl.frame.number;
    ff_seen[i].victim = o->victim;
    ff_seen[i].killer = o->killer;
    return false;
}

void FragFeed_BeginPrint(int level, const char *text)
{
    FragFeed_EndPrint();
    /* OpenFFA personal prints are PRINT_HIGH; other supported mods MEDIUM.
     * Never parse chat, console echoes, centerprint or arbitrary debug text. */
    if ((level != PRINT_MEDIUM && level != PRINT_HIGH) || !FF_Playing()) return;
    ff_name_t names[MAX_CLIENTS] = {0};
    char roster[MAX_CLIENTS][MAX_QPATH] = {{0}};
    int count = min(cl.maxclients, MAX_CLIENTS);
    if (cl.csr.playerskins <= 0) return;
    bool tdm = OTH_IsOpenTDMRuntime();
    for (int i = 0; i < count; i++) {
        if (tdm && OTH_GetPlayerNameForSlot(i, roster[i], sizeof(roster[i]))) {
            FF_Name(roster[i], &names[i]);
            continue;
        }
        const char *s = cl.configstrings[cl.csr.playerskins + i];
        const char *end = strchr(s, '\\');
        if (!end || end == s || end - s >= MAX_QPATH) continue;
        memcpy(roster[i], s, end - s);
        FF_Name(roster[i], &names[i]);
    }
    for (const char *s = text; *s;) {
        const char *end = strchr(s, '\n');
        size_t len = end ? (size_t)(end - s) : strlen(s);
        char line[FF_TEXT];
        ff_obituary_t o;
        if (len < sizeof(line)) {
            memcpy(line, s, len); line[len] = 0;
            if (len && line[len - 1] == '\r') line[--len] = 0;
            if (FF_Parse(line, names, count, &o) &&
                (o.killer == cl.clientNum || o.victim == cl.clientNum)) {
                bool death = o.victim == cl.clientNum;
                bool tk = o.killer >= 0 && FF_TeamKill(&o);
                int peer = death ? o.killer : o.victim;
                if (peer >= 0) {
                    size_t a = s - text + (death ? o.killer_begin : 0);
                    size_t b = s - text + (death ? o.killer_end : o.victim_end);
                    if (a < b && b <= sizeof(ff_highlight))
                        memset(ff_highlight + a, 1, b - a);
                }
                if (!FF_Duplicate(&o) && ff_cv[death ? FF_DEATHS : FF_KILLS]->integer) {
                    ff_event_t event = {.weapon = o.weapon, .time = cls.realtime,
                        .frame = cl.frame.number, .active = true, .death = death,
                        .teamkill = tk, .dead_seen = false,
                        .neutral = !tk && !OTH_IsOpenTDMRuntime() &&
                            cls.serverAddress.type != NA_LOOPBACK && !ff_teamflags_known};
                    if (peer >= 0) Q_strlcpy(event.name, roster[peer], sizeof(event.name));
                    if (death) ff_death = event;
                    else {
                        memmove(ff_kills + 1, ff_kills, sizeof(ff_kills) - sizeof(*ff_kills));
                        ff_kills[0] = event;
                    }
                }
            }
        }
        if (!end) break;
        s = end + 1;
    }
}

void FragFeed_Frame(void)
{
    if (!ff_cv[0]) return;
    if (!FF_Playing()) {
        memset(ff_kills, 0, sizeof(ff_kills));
        memset(&ff_death, 0, sizeof(ff_death));
        return;
    }
    if (!ff_cv[FF_DEATHS]->integer) ff_death.active = false;
    if (!ff_cv[FF_KILLS]->integer) memset(ff_kills, 0, sizeof(ff_kills));
    if (ff_death.active) {
        bool dead = cl.frame.ps.pmove.pm_type == PM_DEAD ||
                    cl.frame.ps.pmove.pm_type == PM_GIB;
        if (dead) ff_death.dead_seen = true;
        /* Print may precede the death snapshot. Do not clear against the
         * old living frame. Actual alive snapshot after death means respawn. */
        else if ((ff_death.dead_seen || cl.frame.number > ff_death.frame) &&
                 cl.frame.ps.pmove.pm_type == PM_NORMAL &&
                 cl.frame.ps.stats[STAT_HEALTH] > 0)
            ff_death.active = false;
    }
}

static void FF_Preview_f(void)
{
    ff_preview_start = cls.realtime;
    ff_preview = true;
}

static void FF_Reset_f(void)
{
    for (int i = 0; i < FF_CVARS; i++)
        Cvar_SetByVar(ff_cv[i], ff_defaults[i].value, FROM_CONSOLE);
}

void FragFeed_Init(void)
{
    for (int i = 0; i < FF_CVARS; i++)
        ff_cv[i] = Cvar_Get(ff_defaults[i].name, ff_defaults[i].value,
                           CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cmd_AddCommand("fragfeed_preview", FF_Preview_f);
    Cmd_AddCommand("fragfeed_reset", FF_Reset_f);
    FragFeed_Clear();
}

void FragFeed_Shutdown(void)
{
    Cmd_RemoveCommand("fragfeed_preview");
    Cmd_RemoveCommand("fragfeed_reset");
    FragFeed_Clear();
}

static const char *FF_Weapon(q2px_obit_weapon_t weapon, bool ru)
{
    static const char *const en[] = {"", "Blaster", "Shotgun", "Super Shotgun",
        "Machinegun", "Chaingun", "Hand grenade", "Grenade Launcher",
        "Rocket Launcher", "Hyperblaster", "Railgun", "BFG10K"};
    static const char *const rus[] = {"", "бластер", "дробовик", "супердробовик",
        "пулемёт", "чейнган", "ручная граната", "гранатомёт", "ракетница",
        "гипербластер", "рейлган", "BFG10K"};
    return weapon >= 0 && weapon < q_countof(en) ? (ru ? rus[weapon] : en[weapon]) : "";
}

static int FF_Cells(const char *text)
{
    ff_text_t t;
    FF_Decode(text, &t);
    return t.length;
}

static void FF_ShortName(char *name, int cells)
{
    ff_text_t t;
    FF_Decode(name, &t);
    if (t.length <= cells) return;
    int n = t.byte_offset[max(cells - 3, 0)];
    Q_strlcpy(name + n, "...", MAX_QPATH - n);
}

static void FF_DrawEvent(const ff_event_t *event, int width, int height, int y, int xoff,
                         float alpha, bool ru)
{
    const char *prefix = event->death ?
        (event->name[0] ? (ru ? "Тебя убил " : "Killed by ") : (ru ? "Ты погиб" : "You died")) :
        (event->teamkill ? (ru ? "Убит союзник " : "Teammate killed ") :
         event->neutral ? (ru ? "Погиб " : "Died: ") : (ru ? "Убит " : "Killed "));
    char suffix[96] = "", name[MAX_QPATH];
    Q_strlcpy(name, event->name, sizeof(name));
    if (ff_cv[FF_WEAPON]->integer && event->weapon)
        Q_snprintf(suffix, sizeof(suffix), " · %s", FF_Weapon(event->weapon, ru));
    int available = max(width / Con_FontW() - 4, 4);
    if (FF_Cells(prefix) + FF_Cells(suffix) + 4 > available) suffix[0] = 0;
    FF_ShortName(name, max(available - FF_Cells(prefix) - FF_Cells(suffix), 3));
    int w = (FF_Cells(prefix) + FF_Cells(name) + FF_Cells(suffix)) * Con_FontW();
    int x = max(4, min((width - w) / 2 + xoff, width - w - 4));
    if (alpha>0)
        AH_PickBox(event->death ? AH_DEATH : AH_FEED,(vrect_t){x-4,y-3,w+8,Con_FontH()+6},width,height);
    if (ff_cv[FF_BG]->integer)
        R_DrawFill32(x - 4, y - 3, w + 8, Con_FontH() + 6,
            MakeColor(72, 80, 90, Q_rint(255 * alpha * Cvar_ClampValue(ff_cv[FF_BG_ALPHA], 0, 1))));
    R_SetColor(FF_Color(FF_COLOR, alpha));
    if (event->death || event->teamkill)
        R_SetColor(MakeColor(240, 163, 154, Q_rint(alpha * 255)));
    x = Con_DrawText(x, y, UI_IGNORECOLOR, prefix);
    R_SetColor(FF_Color(FF_NAMECOLOR, alpha));
    /* Same glyphs, metrics and subtle bold weight as console names. */
    x = Con_DrawText(x, y, UI_IGNORECOLOR | UI_CONSOLE_BOLD, name);
    R_SetColor(FF_Color(FF_COLOR, alpha));
    Con_DrawText(x, y, UI_IGNORECOLOR, suffix);
}

void FragFeed_Draw(int width, int height, float hud_scale,
                   float alpha, bool preview)
{
    if (!ff_cv[0]) return;
    if (preview) {
        if (!ff_preview || cls.realtime - ff_preview_start >= 6000) return;
    } else if (!FF_Playing()) return;
    float saved_alpha=alpha;
    alpha = Cvar_ClampValue(ff_cv[FF_ALPHA],0,1);
    if (alpha<=0) return;
    float scale = Cvar_ClampValue(ff_cv[FF_SCALE], 0.5f, 3);
    /* Keep even the largest requested text below the crosshair and inside a
     * small HUD workspace. A tiny viewport takes precedence over scale. */
    scale = min(scale, min(width / 320.0f, height / 200.0f));
    if (scale <= 0) return;
    R_SetScale(hud_scale / scale);
    width /= scale; height /= scale;
    int y = height / 2 + max(16, Cvar_ClampInteger(ff_cv[FF_Y], 16, 300) / scale);
    int xoff = Cvar_ClampInteger(ff_cv[FF_X], -600, 600) / scale;
    int limit = Cvar_ClampInteger(ff_cv[FF_LINES], 1, 3);
    int stride = Con_FontH() + 9;
    y = min(y, height - stride * (preview ? 4 : limit) - 4);
    if (!preview) {
        int w=min(width,184), left=(width-w)/2+xoff;
        if (AH_Position(AH_FEED,width,height,w,limit*stride,&left,&y))
            xoff=left-(width-w)/2;
    }
    if (preview && (cls.key_dest & KEY_MENU)) {
        /* A menu sample has its own panel above the status/help footer. The
         * normal game position remains independently adjustable. */
        y = height - stride * 4 - 30;
        xoff = 0;
        R_DrawFill32(8, y - 6, width - 16, stride * 4 + 4,
                     MakeColor(28, 36, 46, Q_rint(alpha * 245)));
    }
    bool ru = Cvar_VariableInteger("cl_console_utf8_ru") != 0;
    if (preview) {
        R_SetColor(FF_Color(FF_COLOR, alpha));
        const char *title = ru ? "Предпросмотр · демонстрационные имена" : "Preview · sample names";
        Con_DrawText(max(4, (width - FF_Cells(title) * Con_FontW()) / 2), y, UI_IGNORECOLOR, title);
        const char *console = ru ? "Консоль: " : "Console: ";
        const char *ending = " was railed by You";
        int cx = (width - (FF_Cells(console) + 7 + FF_Cells(ending)) * Con_FontW()) / 2;
        cx = Con_DrawText(cx, y + stride, UI_IGNORECOLOR, console);
        R_SetColor(FragFeed_NameColor());
        R_SetAlpha(alpha);
        cx = Con_DrawText(cx, y + stride, UI_IGNORECOLOR | UI_CONSOLE_BOLD, "Example");
        R_SetColor(FF_Color(FF_COLOR, alpha));
        Con_DrawText(cx, y + stride, UI_IGNORECOLOR, ending);
        ff_event_t sample = {.weapon = Q2PX_OBIT_WEAPON_RAILGUN};
        Q_strlcpy(sample.name, "Example Player", sizeof(sample.name));
        FF_DrawEvent(&sample, width, height, y + stride * 2, xoff, alpha, ru);
        sample.death = true; sample.weapon = Q2PX_OBIT_WEAPON_ROCKET_LAUNCHER;
        Q_strlcpy(sample.name, ru ? "Пример игрока" : "Sample Player", sizeof(sample.name));
        FF_DrawEvent(&sample, width, height, y + stride * 3, xoff, alpha, ru);
    } else {
        float life = Cvar_ClampValue(ff_cv[FF_TIME], 0.5f, 10) * 1000;
        int row = 0;
        if (ff_death.active && ff_cv[FF_DEATHS]->integer) {
            FF_DrawEvent(&ff_death, width, height, y, xoff, alpha, ru);
            row++;
        }
        for (int i = 0; i < 3 && row < limit; i++) {
            ff_event_t *event = &ff_kills[i];
            unsigned age = cls.realtime - event->time;
            if (!event->active || !ff_cv[FF_KILLS]->integer || age >= life) continue;
            float fade = min(1.0f, (life - age) / 400);
            FF_DrawEvent(event, width, height, y + row++ * stride, xoff, alpha * fade, ru);
        }
    }
    R_SetScale(hud_scale);
    R_ClearColor();
    R_SetAlpha(saved_alpha);
}
