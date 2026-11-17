/*
 * modhelp — in-game mod command overlay (Phase 3 + Phase 4-6)
 *
 * Interactive paged overlay with exec/prompt entry types, external file
 * loading (q2pro.modhelp), row selection, inline prompt input, fullscreen
 * toggle button, status line, context-aware role filtering, and dangerous
 * command confirmation.
 *
 * Phase 4-6 additions:
 *   - Smart prompt suggestions (player/map/config/skin/team providers)
 *   - Search mode across all pages (/ key or modhelp_search)
 *   - Pinned commands (P key to pin, * key to toggle pinned page)
 *   - Local override file (q2pro.modhelp.local)
 *   - Context badges, row badges, footer role reasons
 *   - arg= attribute in modhelp file format
 *
 * Supported mods: OpenTDM, OpenFFA (extensible via q2pro.modhelp).
 */

#include "client.h"
#include "ui/ui.h"
#include "dialog_pixels.h"
#include "interface_font.h"   /* Q2PRO-X 2026-04-28: cl_browser_font_mode chrome gate */
#include "modhelp.h"

/* Q2PRO-X 2026-04-28 typography Phase 3 closeout: every R_DrawString
 * site in modhelp draws either a fixed local UI label (title bar,
 * Cancel/Execute/Confirm buttons, search prompt, badge text,
 * scroll arrows, status footer) or a mod-supplied entry label /
 * description loaded from the local .modhelp file.  Both are
 * trusted local UI text and safe to route through the Iskra
 * atlas when `cl_browser_font_mode == 1`.  ASCII bytes render
 * identically through Iskra; Cyrillic in mod-supplied descriptions
 * becomes readable instead of legacy high-byte mojibake.  Dropping
 * back to legacy is a one-cvar flip.
 *
 * Q2PRO-X 2026-04-29: mh_cell_w / mh_cell_h / mh_advance_w are set
 * from `cl_modhelp_scale` at the top of MH_Draw, so the per-byte
 * text path stretches Iskra (and the legacy fallback atlas) into
 * the scaled cell.  Column math / hitbox / search caret position
 * follow because every layout site reads the same scaled CW / CH
 * locals derived from these statics. */
static int mh_cell_w    = CONCHAR_WIDTH;
static int mh_cell_h    = CONCHAR_HEIGHT;
static int mh_advance_w = CONCHAR_WIDTH;

static int mh_draw_text(int x, int y, int flags, size_t len,
                        const char *s, int font_pic)
{
    if (!s || len == 0)
        return x;
    bool modern = IFaceFont_BrowserEnabled();
    const char *p = s;
    size_t drawn = 0;
    while (*p && drawn < len) {
        uint8_t c = (uint8_t)*p++;
        if (modern)
            IFaceFont_DrawByteSized(x, y, c, mh_cell_w, mh_cell_h, font_pic);
        else
            R_DrawCharStretch(x, y, mh_cell_w, mh_cell_h, flags, c, font_pic);
        x += mh_advance_w;
        drawn++;
    }
    return x;
}

// =========================================================================
// Data model
// =========================================================================

typedef enum {
    MH_ENTRY_EXEC,      // immediate command execution
    MH_ENTRY_PROMPT     // opens inline text input with prefix
} mh_entry_type_t;

// Role enum for context-aware behavior
typedef enum {
    MH_ROLE_AUTO      = 0,  // auto-detect from game state
    MH_ROLE_PLAYER    = 1,
    MH_ROLE_SPECTATOR = 2,
    MH_ROLE_CASTER    = 3,
    MH_ROLE_CAPTAIN   = 4,
    MH_ROLE_ADMIN     = 5,
    MH_ROLE_COUNT
} mh_role_t;

// Role bitmask bits for entry filtering
#define MH_ROLEMASK_PLAYER      BIT(MH_ROLE_PLAYER)
#define MH_ROLEMASK_SPECTATOR   BIT(MH_ROLE_SPECTATOR)
#define MH_ROLEMASK_CASTER      BIT(MH_ROLE_CASTER)
#define MH_ROLEMASK_CAPTAIN     BIT(MH_ROLE_CAPTAIN)
#define MH_ROLEMASK_ADMIN       BIT(MH_ROLE_ADMIN)

// Argument provider types for smart prompt suggestions
typedef enum {
    MH_ARG_NONE,        // no suggestions (exec commands, or empty arg=)
    MH_ARG_FREE,        // free text, no suggestions panel
    MH_ARG_PLAYER,      // player names from cl.clientinfo[]
    MH_ARG_MAP,         // map names from curated list
    MH_ARG_CONFIG,      // config names (e.g. 2v2, 3v3, etc.)
    MH_ARG_SKIN,        // skin names (male/grunt, etc.)
    MH_ARG_TEAM,        // team numbers (1, 2)
    MH_ARG_NUMBER       // numeric input, no suggestions panel
} mh_arg_type_t;

typedef struct {
    mh_entry_type_t type;
    char        label[64];      // display label
    char        command[128];   // command to execute (exec) or prefix (prompt)
    char        desc[128];      // description / aliases text
    uint32_t    roles_mask;     // bitmask of roles (0 = available to all)
    bool        dangerous;      // requires confirmation before execute
    mh_arg_type_t arg_type;     // suggestion provider type (Phase 4)
} mh_entry_t;

typedef enum {
    MH_SEC_GENERAL,
    MH_SEC_SPECTATOR,
    MH_SEC_TEAM,
    MH_SEC_STATS,
    MH_SEC_VOTING,
    MH_SEC_ADMIN,
    MH_SEC_BOTS,
    MH_SEC_COUNT
} mh_section_t;

#define MH_MAX_ENTRIES_PER_PAGE 64

typedef struct {
    mh_section_t    section;
    char            title[64];
    mh_entry_t      entries[MH_MAX_ENTRIES_PER_PAGE];
    int             num_entries;
} mh_page_t;

#define MH_MAX_PAGES_PER_PACK 16

typedef struct {
    char        id[32];
    char        name[64];
    mh_page_t   pages[MH_MAX_PAGES_PER_PACK];
    int         num_pages;
} mh_modpack_t;

#define MH_MAX_PACKS 8

// =========================================================================
// Built-in data helpers
// =========================================================================

static mh_entry_t *mh_add_entry(mh_page_t *p, mh_entry_type_t type,
                                const char *label, const char *cmd, const char *desc)
{
    if (p->num_entries >= MH_MAX_ENTRIES_PER_PAGE)
        return NULL;
    mh_entry_t *e = &p->entries[p->num_entries++];
    e->type = type;
    Q_strlcpy(e->label, label, sizeof(e->label));
    Q_strlcpy(e->command, cmd, sizeof(e->command));
    Q_strlcpy(e->desc, desc ? desc : "", sizeof(e->desc));
    e->roles_mask = 0;     // default: available to all
    e->dangerous = false;  // default: not dangerous
    e->arg_type = MH_ARG_NONE; // default: no suggestions
    return e;
}

static void mh_add_exec(mh_page_t *p, const char *label, const char *cmd, const char *desc)
{
    mh_add_entry(p, MH_ENTRY_EXEC, label, cmd, desc);
}

// Extended versions with role/dangerous metadata
static void mh_add_exec_ex(mh_page_t *p, const char *label, const char *cmd,
                           const char *desc, uint32_t roles, bool dangerous)
{
    mh_entry_t *e = mh_add_entry(p, MH_ENTRY_EXEC, label, cmd, desc);
    if (e) {
        e->roles_mask = roles;
        e->dangerous = dangerous;
    }
}

static void mh_add_prompt_ex(mh_page_t *p, const char *label, const char *prefix,
                             const char *desc, uint32_t roles, bool dangerous)
{
    mh_entry_t *e = mh_add_entry(p, MH_ENTRY_PROMPT, label, prefix, desc);
    if (e) {
        e->roles_mask = roles;
        e->dangerous = dangerous;
    }
}

// Extended prompt with arg provider type (Phase 4)
static void mh_add_prompt_arg(mh_page_t *p, const char *label, const char *prefix,
                              const char *desc, uint32_t roles, bool dangerous,
                              mh_arg_type_t arg)
{
    mh_entry_t *e = mh_add_entry(p, MH_ENTRY_PROMPT, label, prefix, desc);
    if (e) {
        e->roles_mask = roles;
        e->dangerous = dangerous;
        e->arg_type = arg;
    }
}

// =========================================================================
// Built-in OpenFFA data
// =========================================================================

static void MH_BuildOpenFFA(mh_modpack_t *pack)
{
    memset(pack, 0, sizeof(*pack));
    Q_strlcpy(pack->id, "openffa", sizeof(pack->id));
    Q_strlcpy(pack->name, "OpenFFA", sizeof(pack->name));

    mh_page_t *p;

    // Page 0: Play (general)
    p = &pack->pages[pack->num_pages++];
    p->section = MH_SEC_GENERAL;
    Q_strlcpy(p->title, "Play", sizeof(p->title));
    mh_add_exec(p, "Open server menu",      "menu",      "");
    mh_add_exec_ex(p, "Join the game",      "join",      "", 0, false);
    mh_add_exec_ex(p, "Ready up",           "ready",     "", 0, false);
    mh_add_exec_ex(p, "Not ready",          "notready",  "unready, noready", 0, false);
    mh_add_exec(p, "Show scoreboard",       "score",     "");
    mh_add_exec(p, "Previous match scores", "oldscore",  "oldscores, lastscore");
    mh_add_exec(p, "Message of the day",    "motd",      "");

    // Page 1: Spectator
    p = &pack->pages[pack->num_pages++];
    p->section = MH_SEC_SPECTATOR;
    Q_strlcpy(p->title, "Spectator", sizeof(p->title));
    mh_add_exec_ex(p, "Switch to spectator",   "observe",      "", MH_ROLEMASK_PLAYER, false);
    mh_add_exec_ex(p, "Enter chasecam mode",   "chase",        "", MH_ROLEMASK_SPECTATOR | MH_ROLEMASK_CASTER, false);
    mh_add_exec_ex(p, "Autocam - Frag Leader", "chase leader", "", MH_ROLEMASK_SPECTATOR | MH_ROLEMASK_CASTER, false);
    mh_add_exec_ex(p, "Autocam - Quad Runner", "chase quad",   "", MH_ROLEMASK_SPECTATOR | MH_ROLEMASK_CASTER, false);
    mh_add_exec_ex(p, "Autocam - Pent Runner", "chase pent",   "", MH_ROLEMASK_SPECTATOR | MH_ROLEMASK_CASTER, false);
    mh_add_exec(p, "Identify player",          "id",           "");
    mh_add_prompt_arg(p, "Chase player...",     "chase ",       "Enter player name", MH_ROLEMASK_SPECTATOR | MH_ROLEMASK_CASTER, false, MH_ARG_PLAYER);

    // Page 2: Info / Stats
    p = &pack->pages[pack->num_pages++];
    p->section = MH_SEC_STATS;
    Q_strlcpy(p->title, "Info / Stats", sizeof(p->title));
    mh_add_exec(p, "Server settings",       "settings",    "");
    mh_add_exec(p, "List players",          "players",     "playerlist");
    mh_add_exec(p, "High scores",           "highscores",  "highscore");
    mh_add_exec(p, "Accuracy stats",        "stats",       "accuracy");
    mh_add_exec(p, "Available commands",    "commands",    "");

    // Page 3: Voting
    p = &pack->pages[pack->num_pages++];
    p->section = MH_SEC_VOTING;
    Q_strlcpy(p->title, "Voting", sizeof(p->title));
    mh_add_exec_ex(p, "Vote help",          "vote help",       "", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false);
    mh_add_prompt_arg(p, "Vote fraglimit...", "vote fraglimit ", "vote fl N", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false, MH_ARG_NUMBER);
    mh_add_prompt_arg(p, "Vote timelimit...", "vote timelimit ", "vote tl N", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false, MH_ARG_NUMBER);
    mh_add_prompt_arg(p, "Vote map...",       "vote map ",       "Propose map change", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false, MH_ARG_MAP);
    mh_add_prompt_arg(p, "Vote kick...",      "vote kick ",      "Kick a player", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, true, MH_ARG_PLAYER);
    mh_add_prompt_arg(p, "Vote mute...",      "vote mute ",      "Mute a player", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false, MH_ARG_PLAYER);
    mh_add_prompt_ex(p, "Vote items...",     "vote items ",     "Item settings", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false);
    mh_add_exec_ex(p, "Vote weapon stay",    "vote weaponstay", "", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false);
    mh_add_exec_ex(p, "Vote protection",     "vote protection", "", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false);
    mh_add_exec_ex(p, "Vote telemode",       "vote telemode",   "", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false);
    mh_add_exec_ex(p, "Vote YES",            "yes",             "", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false);
    mh_add_exec_ex(p, "Vote NO",             "no",              "", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false);

    // Page 4: Admin
    p = &pack->pages[pack->num_pages++];
    p->section = MH_SEC_ADMIN;
    Q_strlcpy(p->title, "Admin", sizeof(p->title));
    mh_add_prompt_arg(p, "Enter admin mode...", "admin ",          "referee", MH_ROLEMASK_ADMIN, false, MH_ARG_FREE);
    mh_add_exec_ex(p, "List admin commands",   "acommands",       "", MH_ROLEMASK_ADMIN, false);
    mh_add_prompt_arg(p, "Mute player...",      "mute ",           "", MH_ROLEMASK_ADMIN, false, MH_ARG_PLAYER);
    mh_add_prompt_arg(p, "Unmute player...",    "unmute ",         "", MH_ROLEMASK_ADMIN, false, MH_ARG_PLAYER);
    mh_add_exec_ex(p, "Mute all",              "muteall",         "", MH_ROLEMASK_ADMIN, true);
    mh_add_exec_ex(p, "Unmute all",            "unmuteall",       "", MH_ROLEMASK_ADMIN, false);
    mh_add_prompt_arg(p, "Kick player...",      "kick ",           "boot", MH_ROLEMASK_ADMIN, true, MH_ARG_PLAYER);
    mh_add_prompt_arg(p, "Kickban player...",   "kickban ",        "", MH_ROLEMASK_ADMIN, true, MH_ARG_PLAYER);
    mh_add_prompt_arg(p, "Ban IP...",           "ban ",            "", MH_ROLEMASK_ADMIN, true, MH_ARG_FREE);
    mh_add_prompt_arg(p, "Unban IP...",         "unban ",          "", MH_ROLEMASK_ADMIN, true, MH_ARG_FREE);
    mh_add_exec_ex(p, "List bans",             "bans",            "", MH_ROLEMASK_ADMIN, false);
    mh_add_exec_ex(p, "Force all ready",       "readyall",        "allready, forceready", MH_ROLEMASK_ADMIN, true);
    mh_add_exec_ex(p, "Force all not ready",   "unreadyall",      "allnotready, notreadyall", MH_ROLEMASK_ADMIN, true);
}

// =========================================================================
// Built-in OpenTDM data
// =========================================================================

static void MH_BuildOpenTDM(mh_modpack_t *pack)
{
    memset(pack, 0, sizeof(*pack));
    Q_strlcpy(pack->id, "opentdm", sizeof(pack->id));
    Q_strlcpy(pack->name, "OpenTDM", sizeof(pack->name));

    mh_page_t *p;

    // Page 0: General
    p = &pack->pages[pack->num_pages++];
    p->section = MH_SEC_GENERAL;
    Q_strlcpy(p->title, "General", sizeof(p->title));
    mh_add_exec(p, "Open server menu",      "menu",        "");
    mh_add_exec(p, "Join Hometeam",         "join 1",      "");
    mh_add_exec(p, "Join Visitors",         "join 2",      "");
    mh_add_exec_ex(p, "Choose/switch team", "team",        "", 0, false);
    mh_add_exec_ex(p, "Ready up",           "ready",       "", 0, false);
    mh_add_exec_ex(p, "Not ready",          "notready",    "unready", 0, false);
    mh_add_exec(p, "Show match settings",   "settings",    "");
    mh_add_exec(p, "Match info",            "matchinfo",   "");
    mh_add_exec(p, "List commands",         "commands",    "");

    // Page 1: Spectator
    p = &pack->pages[pack->num_pages++];
    p->section = MH_SEC_SPECTATOR;
    Q_strlcpy(p->title, "Spectator", sizeof(p->title));
    mh_add_exec_ex(p, "Switch to spectator",    "observer",      "spectate, spec, obs", MH_ROLEMASK_PLAYER, false);
    mh_add_exec_ex(p, "Free spectator camera",  "chase none",    "", MH_ROLEMASK_SPECTATOR | MH_ROLEMASK_CASTER, false);
    mh_add_exec_ex(p, "Chase frag leader",      "chase leader",  "", MH_ROLEMASK_SPECTATOR | MH_ROLEMASK_CASTER, false);
    mh_add_exec_ex(p, "Chase last killer",      "chase killer",  "", MH_ROLEMASK_SPECTATOR | MH_ROLEMASK_CASTER, false);
    mh_add_exec_ex(p, "Chase quad runner",      "chase quad",    "", MH_ROLEMASK_SPECTATOR | MH_ROLEMASK_CASTER, false);
    mh_add_exec_ex(p, "Chase invul runner",     "chase invul",   "", MH_ROLEMASK_SPECTATOR | MH_ROLEMASK_CASTER, false);
    mh_add_exec(p, "Call timeout",              "time",          "calltime, pause, ctime, hold");
    mh_add_exec(p, "Ghost rejoin",              "ghost",         "restore, recover, rejoin");
    mh_add_exec_ex(p, "Team talk as spec",      "talk",          "", MH_ROLEMASK_SPECTATOR | MH_ROLEMASK_CASTER, false);
    mh_add_exec(p, "Identify player",           "id",            "ident");
    mh_add_exec_ex(p, "Toggle spec chat",       "obsmode",       "chat", MH_ROLEMASK_SPECTATOR | MH_ROLEMASK_CASTER, false);
    mh_add_exec(p, "Message of the day",        "motd",          "");
    mh_add_prompt_arg(p, "Chase player...",      "chase ",        "Enter player name", MH_ROLEMASK_SPECTATOR | MH_ROLEMASK_CASTER, false, MH_ARG_PLAYER);

    // Page 2: Team / Captain
    p = &pack->pages[pack->num_pages++];
    p->section = MH_SEC_TEAM;
    Q_strlcpy(p->title, "Team / Captain", sizeof(p->title));
    mh_add_exec_ex(p, "Become captain",     "captain",         "", MH_ROLEMASK_PLAYER | MH_ROLEMASK_CAPTAIN, false);
    mh_add_exec(p, "Show captains",         "captains",        "");
    mh_add_prompt_arg(p, "Invite player...", "invite ",         "", MH_ROLEMASK_PLAYER | MH_ROLEMASK_CAPTAIN, false, MH_ARG_PLAYER);
    mh_add_exec_ex(p, "Accept invitation",  "accept",          "", MH_ROLEMASK_PLAYER, false);
    mh_add_prompt_arg(p, "Pick player...",   "pickplayer ",     "pick", MH_ROLEMASK_PLAYER | MH_ROLEMASK_CAPTAIN, false, MH_ARG_PLAYER);
    mh_add_exec_ex(p, "Lock team",          "lockteam",        "lock", MH_ROLEMASK_PLAYER | MH_ROLEMASK_CAPTAIN, false);
    mh_add_exec_ex(p, "Unlock team",        "unlockteam",      "unlock", MH_ROLEMASK_PLAYER | MH_ROLEMASK_CAPTAIN, false);
    mh_add_prompt_arg(p, "Set team skin...", "teamskin ",       "tskin", MH_ROLEMASK_PLAYER | MH_ROLEMASK_CAPTAIN, false, MH_ARG_SKIN);
    mh_add_prompt_arg(p, "Set team name...", "teamname ",       "", MH_ROLEMASK_PLAYER | MH_ROLEMASK_CAPTAIN, false, MH_ARG_FREE);
    mh_add_exec_ex(p, "Team ready",         "teamready",       "readyteam", MH_ROLEMASK_PLAYER | MH_ROLEMASK_CAPTAIN, false);
    mh_add_exec_ex(p, "Team not ready",     "teamnotready",    "notreadyteam", MH_ROLEMASK_PLAYER | MH_ROLEMASK_CAPTAIN, false);
    mh_add_exec_ex(p, "Lock spectators",    "speclock",        "", MH_ROLEMASK_PLAYER | MH_ROLEMASK_CAPTAIN, false);
    mh_add_prompt_arg(p, "Invite spectator...","specinvite ",   "", MH_ROLEMASK_PLAYER | MH_ROLEMASK_CAPTAIN, false, MH_ARG_PLAYER);
    mh_add_prompt_arg(p, "Set enemy skin...", "eskin ",         "", MH_ROLEMASK_PLAYER | MH_ROLEMASK_CAPTAIN, false, MH_ARG_SKIN);

    // Page 3: Stats
    p = &pack->pages[pack->num_pages++];
    p->section = MH_SEC_STATS;
    Q_strlcpy(p->title, "Stats", sizeof(p->title));
    mh_add_exec(p, "Your stats",            "stats",           "");
    mh_add_exec(p, "Kill breakdown",        "kills",           "");
    mh_add_exec(p, "Weapon accuracy",       "accuracy",        "");
    mh_add_exec(p, "Damage dealt/taken",    "damage",          "");
    mh_add_exec(p, "Weapon pickups",        "weapons",         "");
    mh_add_exec(p, "Item pickups",          "items",           "");
    mh_add_exec(p, "Team stats",            "teamstats",       "");
    mh_add_exec(p, "Team kills",            "teamkills",       "");
    mh_add_exec(p, "Team accuracy",         "teamaccuracy",    "");
    mh_add_exec(p, "Best accuracy",         "topshots",        "");
    mh_add_exec(p, "Worst accuracy",        "bottomshots",     "");
    mh_add_exec(p, "Previous match stats",  "oldstats",        "laststats");
    mh_add_exec(p, "Previous match scores", "oldscores",       "oldscore, lastscore");
    mh_add_exec(p, "Powerup info",          "powerups",        "");

    // Page 4: Voting
    p = &pack->pages[pack->num_pages++];
    p->section = MH_SEC_VOTING;
    Q_strlcpy(p->title, "Voting", sizeof(p->title));
    mh_add_prompt_arg(p, "Vote map...",         "vote map ",       "Propose map change", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false, MH_ARG_MAP);
    mh_add_prompt_arg(p, "Vote timelimit...",   "vote timelimit ", "vote tl N", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false, MH_ARG_NUMBER);
    mh_add_prompt_ex(p, "Vote weapons...",     "vote weapons ",   "Weapon settings", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false);
    mh_add_prompt_arg(p, "Vote powerups...",     "vote powerups ",  "+/-quad,invul,ps,..", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false, MH_ARG_FREE);
    mh_add_prompt_ex(p, "Vote gamemode...",    "vote gamemode ",  "vote mode", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false);
    mh_add_prompt_arg(p, "Vote config...",      "vote config ",    "Load server config", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false, MH_ARG_CONFIG);
    mh_add_exec_ex(p, "Vote restart",          "vote restart",    "", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false);
    mh_add_exec_ex(p, "Vote abort",            "vote abort",      "", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false);
    mh_add_prompt_arg(p, "Vote kick...",        "vote kick ",      "Kick a player", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, true, MH_ARG_PLAYER);
    mh_add_exec_ex(p, "Vote shuffle",          "vote shuffle",    "vote randomize", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false);
    mh_add_prompt_arg(p, "Vote overtime...",    "vote overtime ",  "vote ot, vote tiemode", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false, MH_ARG_NUMBER);
    mh_add_exec_ex(p, "Vote telemode",         "vote telemode",   "", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false);
    mh_add_exec_ex(p, "Vote chat",             "vote chat",       "", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false);
    mh_add_exec_ex(p, "Vote YES",              "yes",             "", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false);
    mh_add_exec_ex(p, "Vote NO",               "no",              "", MH_ROLEMASK_PLAYER | MH_ROLEMASK_SPECTATOR, false);

    // Page 5: Admin / Ref
    p = &pack->pages[pack->num_pages++];
    p->section = MH_SEC_ADMIN;
    Q_strlcpy(p->title, "Admin / Ref", sizeof(p->title));
    mh_add_prompt_arg(p, "Enter admin mode...", "admin ",          "", MH_ROLEMASK_ADMIN, false, MH_ARG_FREE);
    mh_add_exec_ex(p, "List admin commands",   "acommands",       "", MH_ROLEMASK_ADMIN, false);
    mh_add_exec_ex(p, "Force all ready",       "forceready",      "readyall, allready", MH_ROLEMASK_ADMIN, true);
    mh_add_exec_ex(p, "Force all not ready",   "unreadyall",      "notreadyall", MH_ROLEMASK_ADMIN, true);
    mh_add_exec_ex(p, "Start countdown",       "startcountdown",  "", MH_ROLEMASK_ADMIN, false);
    mh_add_prompt_arg(p, "Kick player...",      "kick ",           "boot, kickplayer", MH_ROLEMASK_ADMIN, true, MH_ARG_PLAYER);
    mh_add_prompt_arg(p, "Kickban player...",   "kickban ",        "", MH_ROLEMASK_ADMIN, true, MH_ARG_PLAYER);
    mh_add_prompt_arg(p, "Ban IP...",           "ban ",            "", MH_ROLEMASK_ADMIN, true, MH_ARG_FREE);
    mh_add_prompt_arg(p, "Unban IP...",         "unban ",          "", MH_ROLEMASK_ADMIN, true, MH_ARG_FREE);
    mh_add_exec_ex(p, "List bans",             "bans",            "", MH_ROLEMASK_ADMIN, false);
    mh_add_exec_ex(p, "Break match",           "break",           "", MH_ROLEMASK_ADMIN, true);
    mh_add_prompt_arg(p, "Change map...",       "changemap ",      "", MH_ROLEMASK_ADMIN, true, MH_ARG_MAP);
    mh_add_exec_ex(p, "Shuffle teams",         "shuffle",         "", MH_ROLEMASK_ADMIN, true);
    mh_add_prompt_arg(p, "Force team...",       "forceteam ",      "forceteam PLAYER TEAM", MH_ROLEMASK_ADMIN, true, MH_ARG_PLAYER);
}

// =========================================================================
// Dynamic pack storage
// =========================================================================

/* HF5: extend the shared OpenTDM catalogue; server permissions remain authoritative. */
static void MH_BuildOpenTDMX(mh_modpack_t *pack)
{
    MH_BuildOpenTDM(pack);
    Q_strlcpy(pack->id, "opentdm-x", sizeof(pack->id));
    Q_strlcpy(pack->name, "OpenTDM-X", sizeof(pack->name));
    mh_page_t *p = &pack->pages[pack->num_pages++];
    p->section = MH_SEC_BOTS;
    Q_strlcpy(p->title, "Bots / Боты", sizeof(p->title));
    mh_add_exec(p, "Bot help / Справка ботов", "h", "");
    mh_add_exec(p, "Available opponents / Список соперников", "opponent", "");
    mh_add_prompt_arg(p, "Choose opponent / Выбрать соперника...", "opponent ",
        "Server checks warmup and participation / Сервер проверяет разминку и участие", 0, false, MH_ARG_FREE);
    mh_add_prompt_arg(p, "Bot skill / Сложность...", "vote skill ",
        "1..250; limited by bot profile / Ограничено профилем бота", MH_ROLEMASK_PLAYER, false, MH_ARG_NUMBER);
    mh_add_exec_ex(p, "Ping adaptation: on / Адаптация пинга: вкл.", "vote pa 1", "", MH_ROLEMASK_PLAYER, false);
    mh_add_exec_ex(p, "Ping adaptation: off / Адаптация пинга: выкл.", "vote pa 0", "", MH_ROLEMASK_PLAYER, false);
    static const char *styles[] = {"default", "arcade", "defence", "chaotic"};
    for (int i=0; i<q_countof(styles); i++) {
        char label[96], cmd[64];
        Q_snprintf(label,sizeof(label),"Bot style / Стиль: %s",styles[i]);
        Q_snprintf(cmd,sizeof(cmd),"vote style %s",styles[i]);
        mh_add_exec_ex(p,label,cmd,"Server vote / Голосование сервера",MH_ROLEMASK_PLAYER,false);
    }
    static const char *presets[] = {"regular","hardcore","training","training_hardcore","max_aggression","max_defence","max_chaos"};
    for (int i=0; i<q_countof(presets); i++) {
        char label[96], cmd[64];
        Q_snprintf(label,sizeof(label),"Bot gameplay / Режим: %s",presets[i]);
        Q_snprintf(cmd,sizeof(cmd),"vote gameplay %s",presets[i]);
        mh_add_exec_ex(p,label,cmd,"Duel session only / Только на сессию дуэли",MH_ROLEMASK_PLAYER,false);
    }
}

static mh_modpack_t mh_packs[MH_MAX_PACKS];
static int          mh_num_packs;
static bool         mh_packs_from_file;   // true if loaded from external file

// =========================================================================
// Map list data (Phase 4 - providers)
// =========================================================================

#define MH_MAX_MAPS_PER_PACK  64
#define MH_MAX_MAP_PACKS      8

typedef struct {
    char    pack_id[32];    // matches mh_modpack_t.id (e.g. "opentdm")
    char    maps[MH_MAX_MAPS_PER_PACK][32];
    int     num_maps;
} mh_maplist_t;

static mh_maplist_t mh_maplists[MH_MAX_MAP_PACKS];
static int          mh_num_maplists;

// Config list data
#define MH_MAX_CONFIGS_PER_PACK 16
typedef struct {
    char    pack_id[32];
    char    configs[MH_MAX_CONFIGS_PER_PACK][32];
    int     num_configs;
} mh_configlist_t;

static mh_configlist_t mh_configlists[MH_MAX_MAP_PACKS];
static int             mh_num_configlists;

// Static skin list
static const char *mh_skins[] = {
    "male/grunt", "female/athena", "cyborg/ps9000",
    "male/claymore", "male/flak", "male/howitzer",
    "female/brianna", "female/cobalt", "female/lotus",
    NULL
};

// Static team list
static const char *mh_teams[] = { "1", "2", NULL };

// Built-in fallback map lists
static void MH_BuildFallbackMaps(void)
{
    mh_num_maplists = 0;

    // OpenTDM maps
    mh_maplist_t *ml = &mh_maplists[mh_num_maplists++];
    memset(ml, 0, sizeof(*ml));
    Q_strlcpy(ml->pack_id, "opentdm", sizeof(ml->pack_id));
    static const char *tdm_maps[] = {
        "q2dm1", "q2dm2", "q2dm3", "q2dm4", "q2dm5", "q2dm6", "q2dm7", "q2dm8",
        "q2rdm2", "q2rdm14", "ztn2dm2", "ztn2dm3", NULL
    };
    for (int i = 0; tdm_maps[i]; i++) {
        Q_strlcpy(ml->maps[ml->num_maps], tdm_maps[i], 32);
        ml->num_maps++;
    }

    // OpenFFA maps
    ml = &mh_maplists[mh_num_maplists++];
    memset(ml, 0, sizeof(*ml));
    Q_strlcpy(ml->pack_id, "openffa", sizeof(ml->pack_id));
    static const char *ffa_maps[] = {
        "q2dm1", "q2dm2", "q2dm3", "q2dm4", "q2dm5", "q2dm6", "q2dm7", "q2dm8",
        NULL
    };
    for (int i = 0; ffa_maps[i]; i++) {
        Q_strlcpy(ml->maps[ml->num_maps], ffa_maps[i], 32);
        ml->num_maps++;
    }
}

// Built-in fallback config lists
static void MH_BuildFallbackConfigs(void)
{
    mh_num_configlists = 0;

    mh_configlist_t *cl_ = &mh_configlists[mh_num_configlists++];
    memset(cl_, 0, sizeof(*cl_));
    Q_strlcpy(cl_->pack_id, "opentdm", sizeof(cl_->pack_id));
    static const char *tdm_configs[] = { "2v2", "3v3", "4v4", "tdm", "duel", "public", NULL };
    for (int i = 0; tdm_configs[i]; i++) {
        Q_strlcpy(cl_->configs[cl_->num_configs], tdm_configs[i], 32);
        cl_->num_configs++;
    }
}

// Find map list for a given pack id
static const mh_maplist_t *MH_FindMapList(const char *pack_id)
{
    for (int i = 0; i < mh_num_maplists; i++) {
        if (!Q_stricmp(mh_maplists[i].pack_id, pack_id))
            return &mh_maplists[i];
    }
    return NULL;
}

// Find config list for a given pack id
static const mh_configlist_t *MH_FindConfigList(const char *pack_id)
{
    for (int i = 0; i < mh_num_configlists; i++) {
        if (!Q_stricmp(mh_configlists[i].pack_id, pack_id))
            return &mh_configlists[i];
    }
    return NULL;
}

// =========================================================================
// Suggestion system (Phase 4 - Step 2)
// =========================================================================

#define MH_MAX_SUGGESTIONS  64

static char     mh_suggestions[MH_MAX_SUGGESTIONS][64];
static int      mh_num_suggestions;
static int      mh_suggestion_sel;      // -1 = no selection
static int      mh_sugg_scroll;         // scroll offset for suggestion panel
static mh_arg_type_t mh_prompt_arg_type; // arg type of current prompt entry

// Suggestion panel hit rects
static int mh_sugg_y[MH_MAX_SUGGESTIONS];
static int mh_sugg_h[MH_MAX_SUGGESTIONS];
static int mh_sugg_panel_x, mh_sugg_panel_y, mh_sugg_panel_w, mh_sugg_panel_h;

// =========================================================================
// Search mode (Phase 4 - Step 4)
// =========================================================================

static bool     mh_search_active;
static char     mh_search_buf[64];
static int      mh_search_len;
static int      mh_search_cursor;

#define MH_MAX_SEARCH_RESULTS 64
typedef struct {
    int page_idx;       // index into mh_mod->pages
    int entry_idx;      // index into page->entries
} mh_search_result_t;

static mh_search_result_t mh_search_results[MH_MAX_SEARCH_RESULTS];
static int      mh_num_search_results;
static int      mh_search_selected;
static int      mh_search_scroll;

// =========================================================================
// Pinned commands (Phase 4 - Step 5)
// =========================================================================

#define MH_MAX_PINS 16

typedef struct {
    char mod_id[32];
    char section[16];   // section name (general/spectator/team/stats/voting/admin)
    char type[8];       // "exec" or "prompt"
    char command[128];
} mh_pin_t;

static mh_pin_t mh_pins[MH_MAX_PINS];
static int       mh_num_pins;
static bool      mh_pinned_page_active;  // viewing the pseudo pinned page

// =========================================================================
// External file parser
// =========================================================================

static mh_section_t MH_ParseSection(const char *s)
{
    if (!Q_stricmp(s, "general"))   return MH_SEC_GENERAL;
    if (!Q_stricmp(s, "spectator")) return MH_SEC_SPECTATOR;
    if (!Q_stricmp(s, "team"))      return MH_SEC_TEAM;
    if (!Q_stricmp(s, "stats"))     return MH_SEC_STATS;
    if (!Q_stricmp(s, "voting"))    return MH_SEC_VOTING;
    if (!Q_stricmp(s, "admin"))     return MH_SEC_ADMIN;
    if (!Q_stricmp(s, "bots"))      return MH_SEC_BOTS;
    return MH_SEC_GENERAL;
}

/*
 * Parse a comma-separated roles value string into a bitmask.
 * E.g. "player,spectator,caster" -> MH_ROLEMASK_PLAYER|MH_ROLEMASK_SPECTATOR|MH_ROLEMASK_CASTER
 * "all" or empty -> 0 (available to all).
 */
static uint32_t MH_ParseRoles(const char *s)
{
    if (!s || !*s || !Q_stricmp(s, "all"))
        return 0;

    uint32_t mask = 0;
    char buf[256];
    Q_strlcpy(buf, s, sizeof(buf));

    char *tok = strtok(buf, ",");
    while (tok) {
        while (*tok == ' ') tok++;
        if (!Q_stricmp(tok, "player"))          mask |= MH_ROLEMASK_PLAYER;
        else if (!Q_stricmp(tok, "spectator"))  mask |= MH_ROLEMASK_SPECTATOR;
        else if (!Q_stricmp(tok, "caster"))     mask |= MH_ROLEMASK_CASTER;
        else if (!Q_stricmp(tok, "captain"))    mask |= MH_ROLEMASK_CAPTAIN;
        else if (!Q_stricmp(tok, "admin"))      mask |= MH_ROLEMASK_ADMIN;
        tok = strtok(NULL, ",");
    }
    return mask;
}

/*
 * Parse trailing key=value attributes after the 3 quoted fields of exec/prompt.
 * Recognized: roles=<comma-list>  dangerous=yes|no
 * Modifies the entry in-place.
 */
static mh_arg_type_t MH_ParseArgType(const char *s)
{
    if (!s || !*s)              return MH_ARG_NONE;
    if (!Q_stricmp(s, "free"))   return MH_ARG_FREE;
    if (!Q_stricmp(s, "player")) return MH_ARG_PLAYER;
    if (!Q_stricmp(s, "map"))    return MH_ARG_MAP;
    if (!Q_stricmp(s, "config")) return MH_ARG_CONFIG;
    if (!Q_stricmp(s, "skin"))   return MH_ARG_SKIN;
    if (!Q_stricmp(s, "team"))   return MH_ARG_TEAM;
    if (!Q_stricmp(s, "number")) return MH_ARG_NUMBER;
    return MH_ARG_FREE;
}

static void MH_ParseEntryAttrs(const char **pp, mh_entry_t *e)
{
    char token[128];
    while (COM_ParseToken(pp, token, sizeof(token)) > 0) {
        if (!Q_stricmpn(token, "roles=", 6)) {
            e->roles_mask = MH_ParseRoles(token + 6);
        } else if (!Q_stricmpn(token, "dangerous=", 10)) {
            e->dangerous = (!Q_stricmp(token + 10, "yes") ||
                            !Q_stricmp(token + 10, "1") ||
                            !Q_stricmp(token + 10, "true"));
        } else if (!Q_stricmpn(token, "arg=", 4)) {
            e->arg_type = MH_ParseArgType(token + 4);
        }
    }
}

/*
 * Parse q2pro.modhelp file format.
 * Returns true on success, false on error (caller should fallback to built-in).
 */
static bool MH_ParseFile(const char *data)
{
    mh_modpack_t *cur_pack = NULL;
    mh_page_t    *cur_page = NULL;
    int linenum = 0;

    while (data && *data) {
        // Read one line
        char line[512];
        int li = 0;
        while (*data && *data != '\n' && li < (int)sizeof(line) - 1) {
            if (*data != '\r')
                line[li++] = *data;
            data++;
        }
        line[li] = '\0';
        if (*data == '\n')
            data++;
        linenum++;

        // Skip blank lines and comments
        const char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '\0' || *s == '#')
            continue;

        // Parse tokens from this line
        const char *p = s;
        char token[128];
        size_t tlen;

        tlen = COM_ParseToken(&p, token, sizeof(token));
        if (tlen == 0)
            continue;

        if (!Q_stricmp(token, "pack")) {
            if (mh_num_packs >= MH_MAX_PACKS) {
                Com_WPrintf("q2pro.modhelp:%d: too many packs\n", linenum);
                return false;
            }
            cur_pack = &mh_packs[mh_num_packs++];
            memset(cur_pack, 0, sizeof(*cur_pack));
            cur_page = NULL;

            // pack <id> "<display name>"
            tlen = COM_ParseToken(&p, token, sizeof(token));
            if (tlen == 0) {
                Com_WPrintf("q2pro.modhelp:%d: pack missing id\n", linenum);
                return false;
            }
            Q_strlcpy(cur_pack->id, token, sizeof(cur_pack->id));

            tlen = COM_ParseToken(&p, token, sizeof(token));
            if (tlen > 0)
                Q_strlcpy(cur_pack->name, token, sizeof(cur_pack->name));
            else
                Q_strlcpy(cur_pack->name, cur_pack->id, sizeof(cur_pack->name));

        } else if (!Q_stricmp(token, "endpack")) {
            cur_pack = NULL;
            cur_page = NULL;

        } else if (!Q_stricmp(token, "page")) {
            if (!cur_pack) {
                Com_WPrintf("q2pro.modhelp:%d: page outside pack\n", linenum);
                return false;
            }
            if (cur_pack->num_pages >= MH_MAX_PAGES_PER_PACK) {
                Com_WPrintf("q2pro.modhelp:%d: too many pages\n", linenum);
                return false;
            }
            cur_page = &cur_pack->pages[cur_pack->num_pages++];
            memset(cur_page, 0, sizeof(*cur_page));

            // page <section_id> "<title>" section <section_type>
            // section_id is just a tag, we only use the section type
            tlen = COM_ParseToken(&p, token, sizeof(token)); // section_id (skip)

            tlen = COM_ParseToken(&p, token, sizeof(token)); // title
            if (tlen > 0)
                Q_strlcpy(cur_page->title, token, sizeof(cur_page->title));

            tlen = COM_ParseToken(&p, token, sizeof(token)); // "section" keyword
            if (tlen > 0 && !Q_stricmp(token, "section")) {
                tlen = COM_ParseToken(&p, token, sizeof(token));
                if (tlen > 0)
                    cur_page->section = MH_ParseSection(token);
            }

        } else if (!Q_stricmp(token, "endpage")) {
            cur_page = NULL;

        } else if (!Q_stricmp(token, "exec")) {
            if (!cur_page) {
                Com_WPrintf("q2pro.modhelp:%d: exec outside page\n", linenum);
                return false;
            }
            if (cur_page->num_entries >= MH_MAX_ENTRIES_PER_PAGE) {
                Com_WPrintf("q2pro.modhelp:%d: too many entries\n", linenum);
                continue;
            }
            char label[64], cmd[128], desc[128];
            label[0] = cmd[0] = desc[0] = '\0';

            tlen = COM_ParseToken(&p, label, sizeof(label));
            tlen = COM_ParseToken(&p, cmd, sizeof(cmd));
            COM_ParseToken(&p, desc, sizeof(desc));

            mh_entry_t *entry = mh_add_entry(cur_page, MH_ENTRY_EXEC, label, cmd, desc);
            if (entry)
                MH_ParseEntryAttrs(&p, entry);

        } else if (!Q_stricmp(token, "prompt")) {
            if (!cur_page) {
                Com_WPrintf("q2pro.modhelp:%d: prompt outside page\n", linenum);
                return false;
            }
            if (cur_page->num_entries >= MH_MAX_ENTRIES_PER_PAGE) {
                Com_WPrintf("q2pro.modhelp:%d: too many entries\n", linenum);
                continue;
            }
            char label[64], prefix[128], desc[128];
            label[0] = prefix[0] = desc[0] = '\0';

            tlen = COM_ParseToken(&p, label, sizeof(label));
            tlen = COM_ParseToken(&p, prefix, sizeof(prefix));
            COM_ParseToken(&p, desc, sizeof(desc));

            mh_entry_t *entry = mh_add_entry(cur_page, MH_ENTRY_PROMPT, label, prefix, desc);
            if (entry)
                MH_ParseEntryAttrs(&p, entry);

        } else if (!Q_stricmp(token, "maps")) {
            // maps <pack_id> <map1> <map2> ...
            char pack_id[32];
            tlen = COM_ParseToken(&p, pack_id, sizeof(pack_id));
            if (tlen == 0) {
                Com_WPrintf("q2pro.modhelp:%d: maps missing pack id\n", linenum);
                continue;
            }
            // Find or create maplist for this pack
            mh_maplist_t *ml = NULL;
            for (int i = 0; i < mh_num_maplists; i++) {
                if (!Q_stricmp(mh_maplists[i].pack_id, pack_id)) {
                    ml = &mh_maplists[i];
                    break;
                }
            }
            if (!ml && mh_num_maplists < MH_MAX_MAP_PACKS) {
                ml = &mh_maplists[mh_num_maplists++];
                memset(ml, 0, sizeof(*ml));
                Q_strlcpy(ml->pack_id, pack_id, sizeof(ml->pack_id));
            }
            if (ml) {
                char mapname[32];
                while (COM_ParseToken(&p, mapname, sizeof(mapname)) > 0) {
                    if (ml->num_maps < MH_MAX_MAPS_PER_PACK) {
                        Q_strlcpy(ml->maps[ml->num_maps], mapname, 32);
                        ml->num_maps++;
                    }
                }
            }

        } else if (!Q_stricmp(token, "configs")) {
            // configs <pack_id> <config1> <config2> ...
            char pack_id[32];
            tlen = COM_ParseToken(&p, pack_id, sizeof(pack_id));
            if (tlen == 0) {
                Com_WPrintf("q2pro.modhelp:%d: configs missing pack id\n", linenum);
                continue;
            }
            mh_configlist_t *cl_ = NULL;
            for (int i = 0; i < mh_num_configlists; i++) {
                if (!Q_stricmp(mh_configlists[i].pack_id, pack_id)) {
                    cl_ = &mh_configlists[i];
                    break;
                }
            }
            if (!cl_ && mh_num_configlists < MH_MAX_MAP_PACKS) {
                cl_ = &mh_configlists[mh_num_configlists++];
                memset(cl_, 0, sizeof(*cl_));
                Q_strlcpy(cl_->pack_id, pack_id, sizeof(cl_->pack_id));
            }
            if (cl_) {
                char cfgname[32];
                while (COM_ParseToken(&p, cfgname, sizeof(cfgname)) > 0) {
                    if (cl_->num_configs < MH_MAX_CONFIGS_PER_PACK) {
                        Q_strlcpy(cl_->configs[cl_->num_configs], cfgname, 32);
                        cl_->num_configs++;
                    }
                }
            }

        } else {
            Com_WPrintf("q2pro.modhelp:%d: unknown directive '%s'\n", linenum, token);
        }
    }

    return mh_num_packs > 0;
}

static void MH_LoadBuiltIn(void)
{
    mh_num_packs = 0;
    mh_packs_from_file = false;

    MH_BuildOpenTDM(&mh_packs[mh_num_packs++]);
    MH_BuildOpenFFA(&mh_packs[mh_num_packs++]);
    MH_BuildOpenTDMX(&mh_packs[mh_num_packs++]);

    MH_BuildFallbackMaps();
    MH_BuildFallbackConfigs();
}

/*
 * Merge local override data into existing packs (Step 6).
 * Same pack id + same page section + same command -> replace entry.
 * New entries append to matching page. New pages append. New packs append.
 */
static void MH_MergeLocal(const char *data)
{
    mh_modpack_t *cur_pack = NULL;
    mh_page_t    *cur_page = NULL;
    int linenum = 0;

    while (data && *data) {
        char line[512];
        int li = 0;
        while (*data && *data != '\n' && li < (int)sizeof(line) - 1) {
            if (*data != '\r')
                line[li++] = *data;
            data++;
        }
        line[li] = '\0';
        if (*data == '\n')
            data++;
        linenum++;

        const char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '\0' || *s == '#')
            continue;

        const char *p = s;
        char token[128];
        size_t tlen;

        tlen = COM_ParseToken(&p, token, sizeof(token));
        if (tlen == 0)
            continue;

        if (!Q_stricmp(token, "pack")) {
            char id[32];
            tlen = COM_ParseToken(&p, id, sizeof(id));
            if (tlen == 0) continue;

            // Find existing pack or create new
            cur_pack = NULL;
            for (int i = 0; i < mh_num_packs; i++) {
                if (!Q_stricmp(mh_packs[i].id, id)) {
                    cur_pack = &mh_packs[i];
                    break;
                }
            }
            if (!cur_pack && mh_num_packs < MH_MAX_PACKS) {
                cur_pack = &mh_packs[mh_num_packs++];
                memset(cur_pack, 0, sizeof(*cur_pack));
                Q_strlcpy(cur_pack->id, id, sizeof(cur_pack->id));
                tlen = COM_ParseToken(&p, token, sizeof(token));
                if (tlen > 0)
                    Q_strlcpy(cur_pack->name, token, sizeof(cur_pack->name));
                else
                    Q_strlcpy(cur_pack->name, id, sizeof(cur_pack->name));
            }
            cur_page = NULL;

        } else if (!Q_stricmp(token, "endpack")) {
            cur_pack = NULL;
            cur_page = NULL;

        } else if (!Q_stricmp(token, "page")) {
            if (!cur_pack) continue;

            char section_id[32];
            tlen = COM_ParseToken(&p, section_id, sizeof(section_id)); // section_id
            char title[64] = "";
            tlen = COM_ParseToken(&p, title, sizeof(title));

            mh_section_t sec = MH_SEC_GENERAL;
            tlen = COM_ParseToken(&p, token, sizeof(token));
            if (tlen > 0 && !Q_stricmp(token, "section")) {
                tlen = COM_ParseToken(&p, token, sizeof(token));
                if (tlen > 0)
                    sec = MH_ParseSection(token);
            }

            // Find existing page with matching section in this pack
            cur_page = NULL;
            for (int i = 0; i < cur_pack->num_pages; i++) {
                if (cur_pack->pages[i].section == sec) {
                    cur_page = &cur_pack->pages[i];
                    break;
                }
            }
            if (!cur_page && cur_pack->num_pages < MH_MAX_PAGES_PER_PACK) {
                cur_page = &cur_pack->pages[cur_pack->num_pages++];
                memset(cur_page, 0, sizeof(*cur_page));
                cur_page->section = sec;
                Q_strlcpy(cur_page->title, title, sizeof(cur_page->title));
            }

        } else if (!Q_stricmp(token, "endpage")) {
            cur_page = NULL;

        } else if (!Q_stricmp(token, "exec") || !Q_stricmp(token, "prompt")) {
            if (!cur_page) continue;

            bool is_prompt = !Q_stricmp(token, "prompt");
            char label[64], cmd[128], desc[128];
            label[0] = cmd[0] = desc[0] = '\0';
            COM_ParseToken(&p, label, sizeof(label));
            COM_ParseToken(&p, cmd, sizeof(cmd));
            COM_ParseToken(&p, desc, sizeof(desc));

            // Find existing entry with same command in this page -> replace
            mh_entry_t *entry = NULL;
            for (int i = 0; i < cur_page->num_entries; i++) {
                if (!Q_stricmp(cur_page->entries[i].command, cmd)) {
                    entry = &cur_page->entries[i];
                    break;
                }
            }
            if (entry) {
                // Replace in place
                entry->type = is_prompt ? MH_ENTRY_PROMPT : MH_ENTRY_EXEC;
                Q_strlcpy(entry->label, label, sizeof(entry->label));
                Q_strlcpy(entry->desc, desc, sizeof(entry->desc));
                entry->roles_mask = 0;
                entry->dangerous = false;
                entry->arg_type = MH_ARG_NONE;
                MH_ParseEntryAttrs(&p, entry);
            } else {
                // Append new entry
                entry = mh_add_entry(cur_page,
                    is_prompt ? MH_ENTRY_PROMPT : MH_ENTRY_EXEC,
                    label, cmd, desc);
                if (entry)
                    MH_ParseEntryAttrs(&p, entry);
            }

        } else if (!Q_stricmp(token, "maps")) {
            // Local maps directive: fully replaces shipped map list for this pack
            char pack_id[32];
            if (COM_ParseToken(&p, pack_id, sizeof(pack_id)) == 0)
                continue;
            // Find existing or create new maplist
            mh_maplist_t *ml = NULL;
            for (int i = 0; i < mh_num_maplists; i++) {
                if (!Q_stricmp(mh_maplists[i].pack_id, pack_id)) {
                    ml = &mh_maplists[i];
                    ml->num_maps = 0;  // replace: clear shipped list
                    break;
                }
            }
            if (!ml && mh_num_maplists < MH_MAX_MAP_PACKS) {
                ml = &mh_maplists[mh_num_maplists++];
                memset(ml, 0, sizeof(*ml));
                Q_strlcpy(ml->pack_id, pack_id, sizeof(ml->pack_id));
            }
            if (ml) {
                char mapname[32];
                while (COM_ParseToken(&p, mapname, sizeof(mapname)) > 0) {
                    if (ml->num_maps < MH_MAX_MAPS_PER_PACK) {
                        Q_strlcpy(ml->maps[ml->num_maps], mapname, 32);
                        ml->num_maps++;
                    }
                }
            }

        } else if (!Q_stricmp(token, "configs")) {
            // Local configs directive: fully replaces shipped config list for this pack
            char pack_id[32];
            if (COM_ParseToken(&p, pack_id, sizeof(pack_id)) == 0)
                continue;
            mh_configlist_t *cl_ = NULL;
            for (int i = 0; i < mh_num_configlists; i++) {
                if (!Q_stricmp(mh_configlists[i].pack_id, pack_id)) {
                    cl_ = &mh_configlists[i];
                    cl_->num_configs = 0;  // replace: clear shipped list
                    break;
                }
            }
            if (!cl_ && mh_num_configlists < MH_MAX_MAP_PACKS) {
                cl_ = &mh_configlists[mh_num_configlists++];
                memset(cl_, 0, sizeof(*cl_));
                Q_strlcpy(cl_->pack_id, pack_id, sizeof(cl_->pack_id));
            }
            if (cl_) {
                char cfgname[32];
                while (COM_ParseToken(&p, cfgname, sizeof(cfgname)) > 0) {
                    if (cl_->num_configs < MH_MAX_CONFIGS_PER_PACK) {
                        Q_strlcpy(cl_->configs[cl_->num_configs], cfgname, 32);
                        cl_->num_configs++;
                    }
                }
            }
        }
    }
}

// Forward declarations for cvars used in loader
static cvar_t *cl_modhelp_use_local;

static void MH_LoadFromFile(void)
{
    void *raw = NULL;
    int len = FS_LoadFile(COM_Q2PROX_MODHELP, &raw);
    if (len < 0 || !raw) {
        MH_LoadBuiltIn();
        goto try_local;
    }

    // Null-terminate the file data
    char *text = Z_Malloc(len + 1);
    memcpy(text, raw, len);
    text[len] = '\0';
    FS_FreeFile(raw);

    mh_num_packs = 0;
    mh_num_maplists = 0;
    mh_num_configlists = 0;
    memset(mh_packs, 0, sizeof(mh_packs));

    if (!MH_ParseFile(text)) {
        Com_WPrintf("q2pro.modhelp: parse error, falling back to built-in data\n");
        Z_Free(text);
        MH_LoadBuiltIn();
        goto try_local;
    }

    Z_Free(text);
    mh_packs_from_file = true;
    Com_Printf("Loaded mod help data from %s (%d pack%s)\n", COM_Q2PROX_MODHELP,
               mh_num_packs, mh_num_packs == 1 ? "" : "s");

    // Fallback maps/configs if file didn't provide any
    if (mh_num_maplists == 0)
        MH_BuildFallbackMaps();
    if (mh_num_configlists == 0)
        MH_BuildFallbackConfigs();

try_local:
    /* The inherited voting pages need the same argument providers too. */
    {
        mh_maplist_t *src=NULL; bool found=false;
        for(int i=0;i<mh_num_maplists;i++) {
            if(!Q_stricmp(mh_maplists[i].pack_id,"opentdm")) src=&mh_maplists[i];
            if(!Q_stricmp(mh_maplists[i].pack_id,"opentdm-x")) found=true;
        }
        if(!found && src && mh_num_maplists<MH_MAX_MAP_PACKS) {
            mh_maplists[mh_num_maplists]=*src;
            Q_strlcpy(mh_maplists[mh_num_maplists++].pack_id,"opentdm-x",sizeof(src->pack_id));
        }
        mh_configlist_t *cfg=NULL; found=false;
        for(int i=0;i<mh_num_configlists;i++) {
            if(!Q_stricmp(mh_configlists[i].pack_id,"opentdm")) cfg=&mh_configlists[i];
            if(!Q_stricmp(mh_configlists[i].pack_id,"opentdm-x")) found=true;
        }
        if(!found && cfg && mh_num_configlists<MH_MAX_MAP_PACKS) {
            mh_configlists[mh_num_configlists]=*cfg;
            Q_strlcpy(mh_configlists[mh_num_configlists++].pack_id,"opentdm-x",sizeof(cfg->pack_id));
        }
    }
    /* Old external catalogues must not hide the newly bundled pack. Local
     * overrides merge afterwards and therefore retain their existing priority. */
    {
        bool found = false;
        for (int i=0;i<mh_num_packs;i++)
            if (!Q_stricmp(mh_packs[i].id,"opentdm-x")) found = true;
        if (!found && mh_num_packs < MH_MAX_PACKS)
            MH_BuildOpenTDMX(&mh_packs[mh_num_packs++]);
    }
    // Step 6: Local override file
    if (cl_modhelp_use_local && cl_modhelp_use_local->integer) {
        void *lraw = NULL;
        int llen = FS_LoadFile(COM_Q2PROX_MODHELP_LOCAL, &lraw);
        if (llen > 0 && lraw) {
            char *ltext = Z_Malloc(llen + 1);
            memcpy(ltext, lraw, llen);
            ltext[llen] = '\0';
            FS_FreeFile(lraw);
            MH_MergeLocal(ltext);
            Z_Free(ltext);
            Com_Printf("Merged local overrides from q2pro.modhelp.local\n");
        }
    }
}

// =========================================================================
// Runtime state
// =========================================================================

static bool     mh_visible;
static int      mh_page_idx;            // index into filtered list
static mh_modpack_t *mh_mod;            // current active mod pack (pointer into mh_packs[])

// Filtered page list (indices into mh_mod->pages)
#define MH_MAX_FILTERED 16
static int  mh_filtered[MH_MAX_FILTERED];
static int  mh_num_filtered;

// Scroll offset for long pages
static int  mh_scroll;

// Row selection
static int  mh_selected_row;            // -1 = no selection
static int  mh_num_visible_rows;        // number of rows drawn last frame

// Inline prompt state
static bool mh_prompt_active;
static char mh_prompt_buf[256];
static int  mh_prompt_prefix_len;
static int  mh_prompt_cursor;
static int  mh_prompt_len;

// Status line
static char mh_status_text[128];
static unsigned mh_status_time;         // cls.realtime when set

// Mouse state (raw pixel coords, converted to HUD coords in draw)
static int  mh_mouse_x, mh_mouse_y;
// Q2PRO-X: false when last mouse position was in pillarbox black bars.
// Default true so the very first click after toggling MH on (before any
// motion event arrives) is processed normally. MH_MouseEvent updates it.
static bool mh_mouse_inside = true;
static int  mh_hud_scale_w, mh_hud_scale_h;

// Last drawn window rect (HUD coords, for hit-testing)
static int  mh_win_x, mh_win_y, mh_win_w, mh_win_h;
// Button rects (HUD coords)
static int  mh_close_x, mh_close_y, mh_close_w, mh_close_h;
static int  mh_cfg_x, mh_cfg_y, mh_cfg_w, mh_cfg_h;
static int  mh_fs_x, mh_fs_y, mh_fs_w, mh_fs_h;       // fullscreen button
static int  mh_search_btn_x, mh_search_btn_y, mh_search_btn_w, mh_search_btn_h;
static int  mh_prev_x, mh_prev_y, mh_prev_w, mh_prev_h;
static int  mh_next_x, mh_next_y, mh_next_w, mh_next_h;
// Prompt Execute/Cancel button rects
static int  mh_pexec_x, mh_pexec_y, mh_pexec_w, mh_pexec_h;
static int  mh_pcancel_x, mh_pcancel_y, mh_pcancel_w, mh_pcancel_h;

// Row hit rects (for mouse interaction)
#define MH_MAX_VISIBLE_ROWS 128
static int  mh_row_y[MH_MAX_VISIBLE_ROWS];
static int  mh_row_h[MH_MAX_VISIBLE_ROWS];
static int  mh_row_entry_idx[MH_MAX_VISIBLE_ROWS]; // index into page->entries

// Body area for row hit-testing
static int  mh_body_x, mh_body_y, mh_body_w, mh_body_h;

// Resize drag state
static bool mh_resizing;
static int  mh_resize_start_mx, mh_resize_start_my;
static int  mh_resize_start_w, mh_resize_start_h;
// User-overridden window size (0 = use default)
static int  mh_user_w, mh_user_h;

// Move drag state (title bar drag)
static bool mh_moving;
static int  mh_move_start_mx, mh_move_start_my;
static int  mh_move_start_x, mh_move_start_y;
// User-overridden position (INT_MIN = use default centered)
#define MH_POS_DEFAULT INT_MIN
static int  mh_user_x = MH_POS_DEFAULT, mh_user_y = MH_POS_DEFAULT;

// Dangerous command confirmation state
static bool     mh_confirm_active;
static bool     mh_confirm_from_prompt; // confirm was triggered from prompt submit
static char     mh_confirm_cmd[256];    // pending command to confirm
// Confirm bar button rects
static int      mh_conf_ok_x, mh_conf_ok_y, mh_conf_ok_w, mh_conf_ok_h;
static int      mh_conf_no_x, mh_conf_no_y, mh_conf_no_w, mh_conf_no_h;

// CVARs
static cvar_t *cl_modhelp_alpha;
static cvar_t *cl_modhelp_scale;
static cvar_t *cl_modhelp_compact;

/* Q2PRO-X 2026-04-29: list/desc splitter state.  `mh_label_w_override`
 * is the user-chosen width of the LEFT command-label region in HUD
 * pixels.  When < 0, layout falls back to the default 40 % rule.
 * `mh_split_x/y/h` are recorded each draw so MH_KeyEvent's mouse-down
 * hit-test knows where the splitter actually rendered. */
static int  mh_label_w_override = -1;
static bool mh_split_dragging;
static int  mh_split_drag_start_mx;
static int  mh_split_drag_start_w;
static int  mh_split_x, mh_split_y, mh_split_h;
static cvar_t *cl_modhelp_fullscreen;
static cvar_t *cl_modhelp_show_aliases;
static cvar_t *cl_modhelp_show[MH_SEC_COUNT];

// Phase 3 CVARs
static cvar_t *cl_modhelp_role;
static cvar_t *cl_modhelp_unavailable;
static cvar_t *cl_modhelp_confirm_dangerous;
static cvar_t *cl_modhelp_prefer_context_page;

// Phase 4-6 CVARs
static cvar_t *cl_modhelp_show_badges;
static cvar_t *cl_modhelp_keep_page;
static cvar_t *cl_modhelp_show_pinned;
// cl_modhelp_use_local declared above (forward declaration for loader)
static cvar_t *cl_modhelp_pins;

// Remembered page between close/reopen (Step 7)
static int mh_last_page_idx = -1;


// =========================================================================
// Runtime context detection (Phase 3)
// =========================================================================

/*
 * Get the effective role for entry filtering.
 * If cl_modhelp_role is non-zero (manual override), use that.
 * If auto (0), derive from game state: spectator or player.
 */
static mh_role_t MH_GetEffectiveRole(void)
{
    int manual = cl_modhelp_role ? cl_modhelp_role->integer : 0;
    if (manual > 0 && manual < MH_ROLE_COUNT)
        return (mh_role_t)manual;

    // Auto-detect from game state
    if (cls.state == ca_active) {
        if (cl.frame.ps.pmove.pm_type == PM_SPECTATOR ||
            cl.frame.ps.pmove.pm_type == PM_FREEZE ||
            cl.frame.ps.stats[STAT_CHASE])
            return MH_ROLE_SPECTATOR;
    }
    return MH_ROLE_PLAYER;
}

/*
 * Check if an entry is available for the given role.
 * roles_mask == 0 means available to all.
 */
static bool MH_EntryAvailable(const mh_entry_t *e, mh_role_t role)
{
    if (e->roles_mask == 0)
        return true;
    return (e->roles_mask & BIT(role)) != 0;
}

// =========================================================================
// Mod detection
// =========================================================================

static mh_modpack_t *MH_DetectMod(void)
{
    for (int i = 0; i < mh_num_packs; i++) {
        if (!Q_stricmp(cl.gamedir, mh_packs[i].id))
            return &mh_packs[i];
    }
    return NULL;
}

// =========================================================================
// Page filtering
// =========================================================================

static void MH_RebuildFiltered(void)
{
    mh_num_filtered = 0;
    if (!mh_mod)
        return;

    for (int i = 0; i < mh_mod->num_pages && mh_num_filtered < MH_MAX_FILTERED; i++) {
        int sec = mh_mod->pages[i].section;
        if (sec < MH_SEC_COUNT && cl_modhelp_show[sec] && cl_modhelp_show[sec]->integer)
            mh_filtered[mh_num_filtered++] = i;
    }

    // Step 7: If current page is empty (all entries hidden), auto-advance
    if (mh_num_filtered > 0 && mh_page_idx < mh_num_filtered) {
        int unavail_policy = cl_modhelp_unavailable ? cl_modhelp_unavailable->integer : 1;
        if (unavail_policy == 2) {
            mh_role_t role = MH_GetEffectiveRole();
            const mh_page_t *pg = &mh_mod->pages[mh_filtered[mh_page_idx]];
            bool any_visible = false;
            for (int i = 0; i < pg->num_entries; i++) {
                if (MH_EntryAvailable(&pg->entries[i], role)) {
                    any_visible = true;
                    break;
                }
            }
            if (!any_visible) {
                // Try to find next page with visible entries
                for (int attempt = 0; attempt < mh_num_filtered; attempt++) {
                    mh_page_idx = (mh_page_idx + 1) % mh_num_filtered;
                    pg = &mh_mod->pages[mh_filtered[mh_page_idx]];
                    for (int i = 0; i < pg->num_entries; i++) {
                        if (MH_EntryAvailable(&pg->entries[i], role)) {
                            any_visible = true;
                            break;
                        }
                    }
                    if (any_visible) break;
                }
            }
        }
    }

    // Clamp current page index
    if (mh_page_idx >= mh_num_filtered)
        mh_page_idx = 0;
    mh_scroll = 0;
}

// =========================================================================
// Suggestion providers (Phase 4 - Step 3)
// =========================================================================

static bool mh_substr_match(const char *haystack, const char *needle)
{
    if (!needle[0])
        return true;
    int nlen = (int)strlen(needle);
    int hlen = (int)strlen(haystack);
    for (int i = 0; i <= hlen - nlen; i++) {
        bool match = true;
        for (int j = 0; j < nlen; j++) {
            char a = haystack[i + j];
            char b = needle[j];
            if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
            if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
            if (a != b) { match = false; break; }
        }
        if (match) return true;
    }
    return false;
}

static void MH_BuildSuggestions(const char *typed_suffix)
{
    mh_num_suggestions = 0;
    mh_suggestion_sel = -1;
    mh_sugg_scroll = 0;

    if (mh_prompt_arg_type == MH_ARG_NONE ||
        mh_prompt_arg_type == MH_ARG_FREE ||
        mh_prompt_arg_type == MH_ARG_NUMBER)
        return;

    if (mh_prompt_arg_type == MH_ARG_PLAYER) {
        // Build from cl.clientinfo[]
        for (int i = 0; i < MAX_CLIENTS && mh_num_suggestions < MH_MAX_SUGGESTIONS; i++) {
            if (cl.clientinfo[i].name[0] != '\0') {
                if (mh_substr_match(cl.clientinfo[i].name, typed_suffix)) {
                    Q_strlcpy(mh_suggestions[mh_num_suggestions],
                              cl.clientinfo[i].name,
                              sizeof(mh_suggestions[0]));
                    mh_num_suggestions++;
                }
            }
        }
    } else if (mh_prompt_arg_type == MH_ARG_MAP) {
        const mh_maplist_t *ml = mh_mod ? MH_FindMapList(mh_mod->id) : NULL;
        if (ml) {
            for (int i = 0; i < ml->num_maps && mh_num_suggestions < MH_MAX_SUGGESTIONS; i++) {
                if (mh_substr_match(ml->maps[i], typed_suffix)) {
                    Q_strlcpy(mh_suggestions[mh_num_suggestions],
                              ml->maps[i], sizeof(mh_suggestions[0]));
                    mh_num_suggestions++;
                }
            }
        }
    } else if (mh_prompt_arg_type == MH_ARG_CONFIG) {
        const mh_configlist_t *cl_ = mh_mod ? MH_FindConfigList(mh_mod->id) : NULL;
        if (cl_) {
            for (int i = 0; i < cl_->num_configs && mh_num_suggestions < MH_MAX_SUGGESTIONS; i++) {
                if (mh_substr_match(cl_->configs[i], typed_suffix)) {
                    Q_strlcpy(mh_suggestions[mh_num_suggestions],
                              cl_->configs[i], sizeof(mh_suggestions[0]));
                    mh_num_suggestions++;
                }
            }
        }
    } else if (mh_prompt_arg_type == MH_ARG_SKIN) {
        for (int i = 0; mh_skins[i] && mh_num_suggestions < MH_MAX_SUGGESTIONS; i++) {
            if (mh_substr_match(mh_skins[i], typed_suffix)) {
                Q_strlcpy(mh_suggestions[mh_num_suggestions],
                          mh_skins[i], sizeof(mh_suggestions[0]));
                mh_num_suggestions++;
            }
        }
    } else if (mh_prompt_arg_type == MH_ARG_TEAM) {
        for (int i = 0; mh_teams[i] && mh_num_suggestions < MH_MAX_SUGGESTIONS; i++) {
            if (mh_substr_match(mh_teams[i], typed_suffix)) {
                Q_strlcpy(mh_suggestions[mh_num_suggestions],
                          mh_teams[i], sizeof(mh_suggestions[0]));
                mh_num_suggestions++;
            }
        }
    }
}

// Get the typed suffix portion of the prompt (text after the prefix)
static const char *MH_GetPromptSuffix(void)
{
    if (mh_prompt_len > mh_prompt_prefix_len)
        return mh_prompt_buf + mh_prompt_prefix_len;
    return "";
}

// Fill a suggestion into the prompt buffer
static void MH_FillSuggestion(int idx)
{
    if (idx < 0 || idx >= mh_num_suggestions)
        return;

    // Replace user input portion with suggestion
    Q_strlcpy(mh_prompt_buf + mh_prompt_prefix_len,
              mh_suggestions[idx],
              sizeof(mh_prompt_buf) - mh_prompt_prefix_len);
    mh_prompt_len = (int)strlen(mh_prompt_buf);
    mh_prompt_cursor = mh_prompt_len;
    mh_num_suggestions = 0;
    mh_suggestion_sel = -1;
}

// =========================================================================
// Search mode (Phase 4 - Step 4)
// =========================================================================

static void MH_SearchRebuild(void)
{
    mh_num_search_results = 0;
    if (!mh_mod || !mh_search_buf[0])
        return;

    for (int pi = 0; pi < mh_mod->num_pages; pi++) {
        const mh_page_t *page = &mh_mod->pages[pi];
        for (int ei = 0; ei < page->num_entries; ei++) {
            const mh_entry_t *e = &page->entries[ei];
            if (mh_substr_match(e->label, mh_search_buf) ||
                mh_substr_match(e->command, mh_search_buf) ||
                mh_substr_match(e->desc, mh_search_buf)) {
                if (mh_num_search_results < MH_MAX_SEARCH_RESULTS) {
                    mh_search_results[mh_num_search_results].page_idx = pi;
                    mh_search_results[mh_num_search_results].entry_idx = ei;
                    mh_num_search_results++;
                }
            }
        }
    }
    if (mh_search_selected >= mh_num_search_results)
        mh_search_selected = mh_num_search_results > 0 ? 0 : -1;
}

static void MH_SearchOpen(void)
{
    mh_search_active = true;
    mh_search_buf[0] = '\0';
    mh_search_len = 0;
    mh_search_cursor = 0;
    mh_num_search_results = 0;
    mh_search_selected = -1;
    mh_search_scroll = 0;
}

static void MH_SearchClose(void)
{
    mh_search_active = false;
    mh_search_buf[0] = '\0';
    mh_search_len = 0;
    mh_num_search_results = 0;
    mh_search_selected = -1;
}

// Forward declarations for search activation
static void MH_TryExecute(const char *cmd, bool dangerous);
static void MH_PromptOpen(const mh_entry_t *entry);

static void MH_SearchActivateResult(int idx)
{
    if (idx < 0 || idx >= mh_num_search_results)
        return;

    const mh_search_result_t *sr = &mh_search_results[idx];
    const mh_page_t *page = &mh_mod->pages[sr->page_idx];
    const mh_entry_t *e = &page->entries[sr->entry_idx];

    mh_role_t role = MH_GetEffectiveRole();
    if (!MH_EntryAvailable(e, role)) {
        Q_strlcpy(mh_status_text, "not available for current role", sizeof(mh_status_text));
        mh_status_time = cls.realtime;
        return;
    }

    MH_SearchClose();

    if (e->type == MH_ENTRY_EXEC) {
        MH_TryExecute(e->command, e->dangerous);
    } else if (e->type == MH_ENTRY_PROMPT) {
        MH_PromptOpen(e);
    }
}

// =========================================================================
// Pinned commands (Phase 4 - Step 5)
// =========================================================================

static void MH_SavePins(void);  // forward declaration

static const char *mh_section_to_str(mh_section_t s)
{
    switch (s) {
    case MH_SEC_GENERAL:   return "general";
    case MH_SEC_SPECTATOR: return "spectator";
    case MH_SEC_TEAM:      return "team";
    case MH_SEC_STATS:     return "stats";
    case MH_SEC_VOTING:    return "voting";
    case MH_SEC_ADMIN:     return "admin";
    case MH_SEC_BOTS:      return "bots";
    default:               return "general";
    }
}

static void MH_LoadPins(void)
{
    mh_num_pins = 0;
    if (!cl_modhelp_pins || !cl_modhelp_pins->string[0])
        return;

    char buf[2048];
    Q_strlcpy(buf, cl_modhelp_pins->string, sizeof(buf));
    bool needs_resave = false;

    char *tok = strtok(buf, ";");
    while (tok && mh_num_pins < MH_MAX_PINS) {
        while (*tok == ' ') tok++;
        // New format: mod|section|type|command
        // Old format: mod:command (backward compat)
        char *pipe1 = strchr(tok, '|');
        if (pipe1) {
            // New format
            *pipe1 = '\0';
            char *pipe2 = strchr(pipe1 + 1, '|');
            if (pipe2) {
                *pipe2 = '\0';
                char *pipe3 = strchr(pipe2 + 1, '|');
                if (pipe3) {
                    *pipe3 = '\0';
                    Q_strlcpy(mh_pins[mh_num_pins].mod_id,  tok,       sizeof(mh_pins[0].mod_id));
                    Q_strlcpy(mh_pins[mh_num_pins].section, pipe1 + 1, sizeof(mh_pins[0].section));
                    Q_strlcpy(mh_pins[mh_num_pins].type,    pipe2 + 1, sizeof(mh_pins[0].type));
                    Q_strlcpy(mh_pins[mh_num_pins].command, pipe3 + 1, sizeof(mh_pins[0].command));
                    mh_num_pins++;
                }
            }
        } else {
            // Old format: mod:command — import with defaults
            char *colon = strchr(tok, ':');
            if (colon) {
                *colon = '\0';
                Q_strlcpy(mh_pins[mh_num_pins].mod_id,  tok,       sizeof(mh_pins[0].mod_id));
                Q_strlcpy(mh_pins[mh_num_pins].section, "general", sizeof(mh_pins[0].section));
                Q_strlcpy(mh_pins[mh_num_pins].type,    "exec",    sizeof(mh_pins[0].type));
                Q_strlcpy(mh_pins[mh_num_pins].command, colon + 1, sizeof(mh_pins[0].command));
                mh_num_pins++;
                needs_resave = true;
            }
        }
        tok = strtok(NULL, ";");
    }

    // Re-save in new format if old pins were imported
    if (needs_resave)
        MH_SavePins();
}

static void MH_SavePins(void)
{
    char buf[2048];
    buf[0] = '\0';
    for (int i = 0; i < mh_num_pins; i++) {
        char entry[256];
        Q_snprintf(entry, sizeof(entry), "%s%s|%s|%s|%s",
                   i > 0 ? ";" : "",
                   mh_pins[i].mod_id, mh_pins[i].section,
                   mh_pins[i].type, mh_pins[i].command);
        Q_strlcat(buf, entry, sizeof(buf));
    }
    if (cl_modhelp_pins)
        Cvar_SetByVar(cl_modhelp_pins, buf, FROM_CODE);
}

static bool MH_IsPinned(const char *mod_id, const char *section, const char *type, const char *cmd)
{
    for (int i = 0; i < mh_num_pins; i++) {
        if (!Q_stricmp(mh_pins[i].mod_id, mod_id) &&
            !Q_stricmp(mh_pins[i].section, section) &&
            !Q_stricmp(mh_pins[i].type, type) &&
            !Q_stricmp(mh_pins[i].command, cmd))
            return true;
    }
    return false;
}

static void MH_TogglePin(const char *mod_id, const char *section, const char *type, const char *cmd)
{
    // Check if already pinned -> remove
    for (int i = 0; i < mh_num_pins; i++) {
        if (!Q_stricmp(mh_pins[i].mod_id, mod_id) &&
            !Q_stricmp(mh_pins[i].section, section) &&
            !Q_stricmp(mh_pins[i].type, type) &&
            !Q_stricmp(mh_pins[i].command, cmd)) {
            memmove(&mh_pins[i], &mh_pins[i + 1],
                    (mh_num_pins - i - 1) * sizeof(mh_pin_t));
            mh_num_pins--;
            MH_SavePins();
            Q_strlcpy(mh_status_text, "unpinned", sizeof(mh_status_text));
            mh_status_time = cls.realtime;
            return;
        }
    }

    // Add pin
    if (mh_num_pins < MH_MAX_PINS) {
        Q_strlcpy(mh_pins[mh_num_pins].mod_id,  mod_id,  sizeof(mh_pins[0].mod_id));
        Q_strlcpy(mh_pins[mh_num_pins].section, section, sizeof(mh_pins[0].section));
        Q_strlcpy(mh_pins[mh_num_pins].type,    type,    sizeof(mh_pins[0].type));
        Q_strlcpy(mh_pins[mh_num_pins].command, cmd,     sizeof(mh_pins[0].command));
        mh_num_pins++;
        MH_SavePins();
        Q_strlcpy(mh_status_text, "pinned", sizeof(mh_status_text));
        mh_status_time = cls.realtime;
    }
}

// Count pins for current mod
static int MH_CountModPins(void)
{
    if (!mh_mod) return 0;
    int c = 0;
    for (int i = 0; i < mh_num_pins; i++) {
        if (!Q_stricmp(mh_pins[i].mod_id, mh_mod->id))
            c++;
    }
    return c;
}

// =========================================================================
// Command execution
// =========================================================================

static void MH_ExecuteCommand(const char *cmd)
{
    Cbuf_AddText(&cmd_buffer, cmd);
    Cbuf_AddText(&cmd_buffer, "\n");

    // Set status line
    Q_snprintf(mh_status_text, sizeof(mh_status_text), "sent: %s", cmd);
    mh_status_time = cls.realtime;
}

/*
 * Begin dangerous command confirmation flow.
 * Stores the command and activates the confirm bar.
 */
static void MH_PromptClose(void);  // forward declaration

static void MH_BeginConfirm(const char *cmd)
{
    mh_confirm_active = true;
    Q_strlcpy(mh_confirm_cmd, cmd, sizeof(mh_confirm_cmd));
}

static void MH_ConfirmAccept(void)
{
    if (mh_confirm_active && mh_confirm_cmd[0]) {
        MH_ExecuteCommand(mh_confirm_cmd);
    }
    mh_confirm_active = false;
    mh_confirm_from_prompt = false;
    mh_confirm_cmd[0] = '\0';
    // Close prompt if it was still open from dangerous prompt flow
    if (mh_prompt_active)
        MH_PromptClose();
}

static void MH_ConfirmCancel(void)
{
    mh_confirm_active = false;
    mh_confirm_cmd[0] = '\0';
    if (mh_confirm_from_prompt) {
        // Return to prompt with text preserved — prompt is still open
        mh_confirm_from_prompt = false;
    } else {
        Q_strlcpy(mh_status_text, "cancelled", sizeof(mh_status_text));
        mh_status_time = cls.realtime;
    }
}

/*
 * Try to execute a command, with dangerous-check interception.
 * If the entry is dangerous and cl_modhelp_confirm_dangerous is set,
 * enter confirmation mode instead of executing immediately.
 */
static void MH_TryExecute(const char *cmd, bool dangerous)
{
    if (dangerous && cl_modhelp_confirm_dangerous && cl_modhelp_confirm_dangerous->integer) {
        MH_BeginConfirm(cmd);
    } else {
        MH_ExecuteCommand(cmd);
    }
}

// =========================================================================
// Inline prompt
// =========================================================================

// Track whether current prompt entry is dangerous (for confirm-after-submit)
static bool mh_prompt_dangerous;

static void MH_PromptOpen(const mh_entry_t *entry)
{
    mh_prompt_active = true;
    mh_prompt_dangerous = entry->dangerous;
    mh_prompt_arg_type = entry->arg_type;
    Q_strlcpy(mh_prompt_buf, entry->command, sizeof(mh_prompt_buf));
    mh_prompt_prefix_len = (int)strlen(entry->command);
    mh_prompt_len = mh_prompt_prefix_len;
    mh_prompt_cursor = mh_prompt_len;

    // Build initial suggestions
    MH_BuildSuggestions("");
}

static void MH_PromptClose(void)
{
    mh_prompt_active = false;
    mh_prompt_dangerous = false;
    mh_prompt_arg_type = MH_ARG_NONE;
    mh_prompt_buf[0] = '\0';
    mh_prompt_len = 0;
    mh_prompt_cursor = 0;
    mh_prompt_prefix_len = 0;
    mh_num_suggestions = 0;
    mh_suggestion_sel = -1;
}

static void MH_PromptSubmit(void)
{
    if (mh_prompt_len > mh_prompt_prefix_len) {
        MH_TryExecute(mh_prompt_buf, mh_prompt_dangerous);
        // If dangerous confirm was activated, keep prompt open so Cancel returns to it
        if (mh_confirm_active) {
            mh_confirm_from_prompt = true;
            return;
        }
    }
    MH_PromptClose();
}

// =========================================================================
// Row activation
// =========================================================================

static void MH_ActivateRow(int row)
{
    if (!mh_mod)
        return;

    // Handle pinned page activation (Step 5)
    if (mh_pinned_page_active) {
        if (row < 0 || row >= mh_num_visible_rows)
            return;
        int pin_idx = mh_row_entry_idx[row];
        if (pin_idx < 0 || pin_idx >= mh_num_pins)
            return;
        // Find the entry in pack data
        const mh_entry_t *found_e = NULL;
        for (int pg = 0; pg < mh_mod->num_pages && !found_e; pg++) {
            for (int ei = 0; ei < mh_mod->pages[pg].num_entries; ei++) {
                if (!Q_stricmp(mh_mod->pages[pg].entries[ei].command, mh_pins[pin_idx].command)) {
                    found_e = &mh_mod->pages[pg].entries[ei];
                    break;
                }
            }
        }
        if (!found_e) {
            // Fallback: execute command directly
            MH_ExecuteCommand(mh_pins[pin_idx].command);
            return;
        }
        mh_role_t role = MH_GetEffectiveRole();
        if (!MH_EntryAvailable(found_e, role)) {
            Q_strlcpy(mh_status_text, "not available for current role", sizeof(mh_status_text));
            mh_status_time = cls.realtime;
            return;
        }
        if (found_e->type == MH_ENTRY_EXEC)
            MH_TryExecute(found_e->command, found_e->dangerous);
        else if (found_e->type == MH_ENTRY_PROMPT)
            MH_PromptOpen(found_e);
        return;
    }

    if (mh_page_idx >= mh_num_filtered)
        return;

    const mh_page_t *page = &mh_mod->pages[mh_filtered[mh_page_idx]];
    if (row < 0 || row >= mh_num_visible_rows)
        return;

    int entry_idx = mh_row_entry_idx[row];
    if (entry_idx < 0 || entry_idx >= page->num_entries)
        return;

    const mh_entry_t *e = &page->entries[entry_idx];

    // Check availability based on role
    mh_role_t role = MH_GetEffectiveRole();
    if (!MH_EntryAvailable(e, role)) {
        Q_strlcpy(mh_status_text, "not available for current role", sizeof(mh_status_text));
        mh_status_time = cls.realtime;
        return;
    }

    if (e->type == MH_ENTRY_EXEC) {
        MH_TryExecute(e->command, e->dangerous);
    } else if (e->type == MH_ENTRY_PROMPT) {
        MH_PromptOpen(e);
    }
}

// =========================================================================
// Commands
// =========================================================================

/*
 * Find the filtered page index for a given section preference.
 * Returns -1 if not found.
 */
static int MH_FindFilteredPageBySection(mh_section_t sec)
{
    if (!mh_mod)
        return -1;
    for (int i = 0; i < mh_num_filtered; i++) {
        if (mh_mod->pages[mh_filtered[i]].section == sec)
            return i;
    }
    return -1;
}

/*
 * Choose preferred page based on effective role (context page preference).
 */
static int MH_PreferredPage(void)
{
    mh_role_t role = MH_GetEffectiveRole();
    mh_section_t pref;

    switch (role) {
    case MH_ROLE_SPECTATOR:
    case MH_ROLE_CASTER:
        pref = MH_SEC_SPECTATOR;
        break;
    case MH_ROLE_CAPTAIN:
        pref = MH_SEC_TEAM;
        break;
    case MH_ROLE_ADMIN:
        pref = MH_SEC_ADMIN;
        break;
    case MH_ROLE_PLAYER:
    default:
        pref = MH_SEC_GENERAL;
        break;
    }

    int idx = MH_FindFilteredPageBySection(pref);
    return idx >= 0 ? idx : 0;
}

static void MH_Toggle_f(void)
{
    if (mh_visible) {
        // Save page for keep_page (Step 7)
        mh_last_page_idx = mh_page_idx;
        mh_visible = false;
        mh_resizing = false;
        mh_moving = false;
        mh_confirm_active = false;
        mh_search_active = false;
        mh_pinned_page_active = false;
        MH_PromptClose();
        IN_Activate();
        return;
    }

    // Reload data each time we open
    MH_LoadFromFile();

    // Load pins
    MH_LoadPins();

    mh_mod = MH_DetectMod();
    if (!mh_mod) {
        Com_Printf("Mod overlay: no supported mod detected (game=\"%s\").\n"
                    "Supported: opentdm, opentdm-x, openffa.\n", cl.gamedir);
        return;
    }

    MH_RebuildFiltered();
    if (mh_num_filtered == 0) {
        Com_Printf("Mod overlay: all sections disabled. Enable in Q2PRO-X / Mod Overlay.\n");
        return;
    }

    // Step 7: keep_page — restore last page if enabled
    bool restored = false;
    if (cl_modhelp_keep_page && cl_modhelp_keep_page->integer && mh_last_page_idx >= 0) {
        if (mh_last_page_idx < mh_num_filtered) {
            mh_page_idx = mh_last_page_idx;
            restored = true;
        }
    }

    // Context page preference (Phase 3)
    if (!restored) {
        if (cl_modhelp_prefer_context_page && cl_modhelp_prefer_context_page->integer)
            mh_page_idx = MH_PreferredPage();
        else
            mh_page_idx = 0;
    }

    // Step 5: Start on pinned page if enabled and pins exist
    if (cl_modhelp_show_pinned && cl_modhelp_show_pinned->integer && !restored) {
        if (MH_CountModPins() > 0)
            mh_pinned_page_active = true;
        else
            mh_pinned_page_active = false;
    } else {
        mh_pinned_page_active = false;
    }

    mh_scroll = 0;
    mh_selected_row = -1;
    mh_prompt_active = false;
    mh_confirm_active = false;
    mh_search_active = false;
    mh_status_text[0] = '\0';
    mh_visible = true;
    IN_Activate();
}

static void MH_OpenSettingsMenu(void)
{
    mh_last_page_idx = mh_page_idx;
    mh_visible = false;
    mh_resizing = false;
    mh_moving = false;
    mh_confirm_active = false;
    mh_search_active = false;
    mh_pinned_page_active = false;
    MH_PromptClose();
    IN_Activate();
    UI_OpenMenu(UIMENU_NONE);
    UI_SetCloseReturnCommand("modhelp_toggle\n");
    Cbuf_AddText(&cmd_buffer, "pushmenu q2prox_modhelp\n");
}

static void MH_Search_f(void)
{
    if (mh_visible && !mh_prompt_active && !mh_confirm_active)
        MH_SearchOpen();
}

static void MH_Next_f(void)
{
    if (!mh_visible || mh_num_filtered == 0)
        return;
    mh_pinned_page_active = false;
    mh_search_active = false;
    mh_page_idx = (mh_page_idx + 1) % mh_num_filtered;
    mh_scroll = 0;
    mh_selected_row = -1;
    MH_PromptClose();
}

static void MH_Prev_f(void)
{
    if (!mh_visible || mh_num_filtered == 0)
        return;
    mh_pinned_page_active = false;
    mh_search_active = false;
    mh_page_idx = (mh_page_idx - 1 + mh_num_filtered) % mh_num_filtered;
    mh_scroll = 0;
    mh_selected_row = -1;
    MH_PromptClose();
}

static void MH_Page_f(void)
{
    if (!mh_visible || mh_num_filtered == 0)
        return;
    int n = atoi(Cmd_Argv(1));
    if (n >= 0 && n < mh_num_filtered) {
        mh_page_idx = n;
        mh_scroll = 0;
        mh_selected_row = -1;
        MH_PromptClose();
    }
}

static void MH_ScrollDown_f(void)
{
    if (mh_visible)
        mh_scroll++;
}

static void MH_ScrollUp_f(void)
{
    if (mh_visible && mh_scroll > 0)
        mh_scroll--;
}

static void MH_Reload_f(void)
{
    MH_LoadFromFile();
    if (mh_visible && mh_mod) {
        // Re-detect in case packs changed
        mh_mod = MH_DetectMod();
        if (mh_mod)
            MH_RebuildFiltered();
        else {
            mh_visible = false;
            IN_Activate();
        }
    }
}

// =========================================================================
// Input helpers
// =========================================================================

static bool mh_point_in_rect(int px, int py, int rx, int ry, int rw, int rh)
{
    return px >= rx && px < rx + rw && py >= ry && py < ry + rh;
}

static void mh_draw_gear_icon(int x, int y, int w, int h, uint32_t color)
{
    int size = min(w, h) - 6;
    if (size < 7)
        size = min(w, h) - 2;
    if (size < 5)
        return;

    int gx = x + (w - size) / 2;
    int gy = y + (h - size) / 2;
    int tooth = max(1, size / 5);
    int core = max(2, size / 3);
    int cx = gx + (size - core) / 2;
    int cy = gy + (size - core) / 2;

    R_DrawFill32(cx, gy, core, tooth, color);
    R_DrawFill32(cx, gy + size - tooth, core, tooth, color);
    R_DrawFill32(gx, cy, tooth, core, color);
    R_DrawFill32(gx + size - tooth, cy, tooth, core, color);
    R_DrawFill32(gx + tooth, gy + tooth, tooth, tooth, color);
    R_DrawFill32(gx + size - tooth * 2, gy + tooth, tooth, tooth, color);
    R_DrawFill32(gx + tooth, gy + size - tooth * 2, tooth, tooth, color);
    R_DrawFill32(gx + size - tooth * 2, gy + size - tooth * 2, tooth, tooth, color);
    R_DrawFill32(cx, cy, core, core, color);
}

static void mh_get_hud_mouse(int *hx, int *hy)
{
    // Q2PRO-X: window-pixel mouse → content-local pixel → HUD-space, so the
    // overlay cursor stays accurate inside an aspect-preserved content rect.
    // Coordinates from SCR_WindowToContent are clamped to the content edge
    // when the cursor is in the bars; mh_mouse_inside (set by MH_MouseEvent)
    // gates click handlers in MH_KeyEvent so a clamped edge position can
    // never activate a MH control.
    int cw = scr_present.width  > 0 ? scr_present.width  : r_config.width;
    int ch = scr_present.height > 0 ? scr_present.height : r_config.height;
    int cx, cy;
    SCR_WindowToContent(mh_mouse_x, mh_mouse_y, &cx, &cy);

    if (mh_hud_scale_w > 0 && cw > 0) {
        *hx = cx * mh_hud_scale_w / cw;
        *hy = cy * mh_hud_scale_h / ch;
    } else {
        *hx = cx;
        *hy = cy;
    }
}

// Find which visible row the mouse is hovering over (-1 if none)
static int mh_get_hovered_row(int hx, int hy)
{
    if (hx < mh_body_x || hx >= mh_body_x + mh_body_w)
        return -1;
    for (int i = 0; i < mh_num_visible_rows; i++) {
        if (hy >= mh_row_y[i] && hy < mh_row_y[i] + mh_row_h[i])
            return i;
    }
    return -1;
}

// =========================================================================
// Input capture
// =========================================================================

bool MH_IsActive(void)
{
    return mh_visible;
}

bool MH_CharEvent(int ch)
{
    if (!mh_visible)
        return false;

    // Consume all chars during confirm mode
    if (mh_confirm_active)
        return true;

    if (!mh_prompt_active)
        return false;

    // Only accept printable ASCII
    if (ch < 32 || ch > 126)
        return true;

    if (mh_prompt_len < (int)sizeof(mh_prompt_buf) - 1) {
        // Insert at cursor
        if (mh_prompt_cursor < mh_prompt_len) {
            memmove(&mh_prompt_buf[mh_prompt_cursor + 1],
                    &mh_prompt_buf[mh_prompt_cursor],
                    mh_prompt_len - mh_prompt_cursor);
        }
        mh_prompt_buf[mh_prompt_cursor] = (char)ch;
        mh_prompt_cursor++;
        mh_prompt_len++;
        mh_prompt_buf[mh_prompt_len] = '\0';

        // Rebuild suggestions on input change
        MH_BuildSuggestions(MH_GetPromptSuffix());
    }
    return true;
}

bool MH_KeyEvent(int key, bool down)
{
    if (!mh_visible)
        return false;

    // Handle mouse-up to end resize/move
    if (!down) {
        if (key == K_MOUSE1) {
            mh_resizing = false;
            mh_moving = false;
            mh_split_dragging = false;
        }
        return true;
    }

    // Q2PRO-X: reject mouse-down clicks/wheel that originated in the
    // pillarbox black bars. mh_get_hud_mouse clamps to the content edge,
    // which without this gate could activate edge controls. Drags continue
    // because release is processed above unconditionally.
    if (key >= K_MOUSEFIRST && key <= K_MOUSELAST && !mh_mouse_inside)
        return true;

    // ---- Dangerous command confirmation mode ----
    if (mh_confirm_active) {
        switch (key) {
        case K_ESCAPE:
        case K_MOUSE2:
            MH_ConfirmCancel();
            return true;
        case K_ENTER:
        case K_KP_ENTER:
        case 'y':
        case 'Y':
            MH_ConfirmAccept();
            return true;
        case 'n':
        case 'N':
            MH_ConfirmCancel();
            return true;
        case K_MOUSE1: {
            int hx, hy;
            mh_get_hud_mouse(&hx, &hy);
            if (mh_conf_ok_w > 0 && mh_point_in_rect(hx, hy, mh_conf_ok_x, mh_conf_ok_y, mh_conf_ok_w, mh_conf_ok_h)) {
                MH_ConfirmAccept();
                return true;
            }
            if (mh_conf_no_w > 0 && mh_point_in_rect(hx, hy, mh_conf_no_x, mh_conf_no_y, mh_conf_no_w, mh_conf_no_h)) {
                MH_ConfirmCancel();
                return true;
            }
            // Close button still works during confirm
            if (mh_point_in_rect(hx, hy, mh_close_x, mh_close_y, mh_close_w, mh_close_h)) {
                mh_confirm_active = false;
                mh_visible = false;
                mh_resizing = false;
                mh_moving = false;
                IN_Activate();
                return true;
            }
            if (mh_point_in_rect(hx, hy, mh_cfg_x, mh_cfg_y, mh_cfg_w, mh_cfg_h)) {
                mh_confirm_active = false;
                MH_OpenSettingsMenu();
                return true;
            }
            return true;
        }
        default:
            return true;
        }
    }

    // ---- Search mode input ----
    if (mh_search_active) {
        switch (key) {
        case K_ESCAPE:
            MH_SearchClose();
            return true;
        case K_ENTER:
        case K_KP_ENTER:
            if (mh_search_selected >= 0)
                MH_SearchActivateResult(mh_search_selected);
            return true;
        case K_BACKSPACE:
            if (mh_search_len > 0) {
                mh_search_buf[--mh_search_len] = '\0';
                MH_SearchRebuild();
            }
            return true;
        case K_UPARROW:
        case K_KP_UPARROW:
            if (mh_search_selected > 0)
                mh_search_selected--;
            return true;
        case K_DOWNARROW:
        case K_KP_DOWNARROW:
            if (mh_search_selected < mh_num_search_results - 1)
                mh_search_selected++;
            return true;
        case K_MOUSE1: {
            int hx, hy;
            mh_get_hud_mouse(&hx, &hy);
            if (mh_point_in_rect(hx, hy, mh_close_x, mh_close_y, mh_close_w, mh_close_h)) {
                MH_SearchClose();
                mh_visible = false;
                IN_Activate();
                return true;
            }
            if (mh_point_in_rect(hx, hy, mh_cfg_x, mh_cfg_y, mh_cfg_w, mh_cfg_h)) {
                MH_SearchClose();
                MH_OpenSettingsMenu();
                return true;
            }
            // Check search result clicks
            for (int i = 0; i < mh_num_search_results && i < MH_MAX_SUGGESTIONS; i++) {
                if (mh_sugg_h[i] > 0 && mh_point_in_rect(hx, hy, mh_body_x, mh_sugg_y[i], mh_body_w, mh_sugg_h[i])) {
                    mh_search_selected = i;
                    MH_SearchActivateResult(i);
                    return true;
                }
            }
            return true;
        }
        default: {
            // Insert typed character into search buffer
            int ch = key;
            switch (ch) {
            case K_KP_SLASH:     ch = '/'; break;
            case K_KP_MULTIPLY:  ch = '*'; break;
            case K_KP_MINUS:     ch = '-'; break;
            case K_KP_PLUS:      ch = '+'; break;
            case K_KP_HOME:      ch = '7'; break;
            case K_KP_UPARROW:   ch = '8'; break;
            case K_KP_PGUP:      ch = '9'; break;
            case K_KP_LEFTARROW: ch = '4'; break;
            case K_KP_5:         ch = '5'; break;
            case K_KP_RIGHTARROW:ch = '6'; break;
            case K_KP_END:       ch = '1'; break;
            case K_KP_DOWNARROW: ch = '2'; break;
            case K_KP_PGDN:      ch = '3'; break;
            case K_KP_INS:       ch = '0'; break;
            case K_KP_DEL:       ch = '.'; break;
            }
            if (ch >= 32 && ch < 127 && mh_search_len < (int)sizeof(mh_search_buf) - 1) {
                if (Key_IsDown(K_SHIFT) && ch >= 'a' && ch <= 'z')
                    ch = ch - 'a' + 'A';
                mh_search_buf[mh_search_len++] = (char)ch;
                mh_search_buf[mh_search_len] = '\0';
                MH_SearchRebuild();
            }
            return true;
        }
        }
    }

    // ---- Inline prompt input mode ----
    if (mh_prompt_active) {
        switch (key) {
        case K_ESCAPE:
            MH_PromptClose();
            return true;
        case K_ENTER:
        case K_KP_ENTER:
            // If a suggestion is selected, fill it first
            if (mh_suggestion_sel >= 0 && mh_num_suggestions > 0) {
                MH_FillSuggestion(mh_suggestion_sel);
                return true;
            }
            MH_PromptSubmit();
            return true;
        case K_UPARROW:
        case K_KP_UPARROW:
            // Navigate suggestions up
            if (mh_num_suggestions > 0) {
                if (mh_suggestion_sel > 0)
                    mh_suggestion_sel--;
                else
                    mh_suggestion_sel = 0;
                return true;
            }
            return true;
        case K_DOWNARROW:
        case K_KP_DOWNARROW:
            // Navigate suggestions down
            if (mh_num_suggestions > 0) {
                if (mh_suggestion_sel < mh_num_suggestions - 1)
                    mh_suggestion_sel++;
                return true;
            }
            return true;
        case K_TAB:
            // Auto-complete first suggestion
            if (mh_num_suggestions > 0) {
                int idx = mh_suggestion_sel >= 0 ? mh_suggestion_sel : 0;
                MH_FillSuggestion(idx);
            }
            return true;
        case K_MOUSE1: {
            int hx, hy;
            mh_get_hud_mouse(&hx, &hy);
            if (mh_point_in_rect(hx, hy, mh_cfg_x, mh_cfg_y, mh_cfg_w, mh_cfg_h)) {
                MH_PromptClose();
                MH_OpenSettingsMenu();
                return true;
            }
            if (mh_pexec_w > 0 && mh_point_in_rect(hx, hy, mh_pexec_x, mh_pexec_y, mh_pexec_w, mh_pexec_h)) {
                MH_PromptSubmit();
                return true;
            }
            if (mh_pcancel_w > 0 && mh_point_in_rect(hx, hy, mh_pcancel_x, mh_pcancel_y, mh_pcancel_w, mh_pcancel_h)) {
                MH_PromptClose();
                return true;
            }
            // Check suggestion clicks (visual index → actual index with scroll)
            if (mh_num_suggestions > 0 && mh_sugg_panel_h > 0) {
                int sp_visible = min(mh_num_suggestions, 8);
                for (int vi = 0; vi < sp_visible; vi++) {
                    if (mh_sugg_h[vi] > 0 && mh_point_in_rect(hx, hy, mh_sugg_panel_x, mh_sugg_y[vi], mh_sugg_panel_w, mh_sugg_h[vi])) {
                        MH_FillSuggestion(vi + mh_sugg_scroll);
                        return true;
                    }
                }
            }
            // Close button still works during prompt
            if (mh_point_in_rect(hx, hy, mh_close_x, mh_close_y, mh_close_w, mh_close_h)) {
                mh_visible = false;
                mh_resizing = false;
                mh_moving = false;
                MH_PromptClose();
                IN_Activate();
                return true;
            }
            return true;
        }
        case K_BACKSPACE:
            if (mh_prompt_cursor > mh_prompt_prefix_len) {
                memmove(&mh_prompt_buf[mh_prompt_cursor - 1],
                        &mh_prompt_buf[mh_prompt_cursor],
                        mh_prompt_len - mh_prompt_cursor + 1);
                mh_prompt_cursor--;
                mh_prompt_len--;
                MH_BuildSuggestions(MH_GetPromptSuffix());
            }
            return true;
        case K_DEL:
            if (mh_prompt_cursor < mh_prompt_len) {
                memmove(&mh_prompt_buf[mh_prompt_cursor],
                        &mh_prompt_buf[mh_prompt_cursor + 1],
                        mh_prompt_len - mh_prompt_cursor);
                mh_prompt_len--;
                MH_BuildSuggestions(MH_GetPromptSuffix());
            }
            return true;
        case K_LEFTARROW:
            if (mh_prompt_cursor > mh_prompt_prefix_len)
                mh_prompt_cursor--;
            return true;
        case K_RIGHTARROW:
            if (mh_prompt_cursor < mh_prompt_len)
                mh_prompt_cursor++;
            return true;
        case K_HOME:
            mh_prompt_cursor = mh_prompt_prefix_len;
            return true;
        case K_END:
            mh_prompt_cursor = mh_prompt_len;
            return true;
        default: {
            // Insert printable chars directly into prompt buffer.
            // Can't rely on keys.c char event path — Key_Event returns
            // from game bind dispatch before reaching char generation.
            // Replicate the same keypad→ascii and shift mapping from keys.c.
            int ch = key;
            switch (ch) {
            case K_KP_SLASH:     ch = '/'; break;
            case K_KP_MULTIPLY:  ch = '*'; break;
            case K_KP_MINUS:     ch = '-'; break;
            case K_KP_PLUS:      ch = '+'; break;
            case K_KP_HOME:      ch = '7'; break;
            case K_KP_UPARROW:   ch = '8'; break;
            case K_KP_PGUP:      ch = '9'; break;
            case K_KP_LEFTARROW: ch = '4'; break;
            case K_KP_5:         ch = '5'; break;
            case K_KP_RIGHTARROW:ch = '6'; break;
            case K_KP_END:       ch = '1'; break;
            case K_KP_DOWNARROW: ch = '2'; break;
            case K_KP_PGDN:      ch = '3'; break;
            case K_KP_INS:       ch = '0'; break;
            case K_KP_DEL:       ch = '.'; break;
            }
            if (ch >= 32 && ch < 127) {
                if (Key_IsDown(K_SHIFT)) {
                    if (ch >= 'a' && ch <= 'z')
                        ch = ch - 'a' + 'A';
                    else switch (ch) {
                    case '1': ch = '!'; break; case '2': ch = '@'; break;
                    case '3': ch = '#'; break; case '4': ch = '$'; break;
                    case '5': ch = '%'; break; case '6': ch = '^'; break;
                    case '7': ch = '&'; break; case '8': ch = '*'; break;
                    case '9': ch = '('; break; case '0': ch = ')'; break;
                    case '-': ch = '_'; break; case '=': ch = '+'; break;
                    case ',': ch = '<'; break; case '.': ch = '>'; break;
                    case '/': ch = '?'; break; case ';': ch = ':'; break;
                    case '\'':ch = '"'; break; case '[': ch = '{'; break;
                    case ']': ch = '}'; break; case '`': ch = '~'; break;
                    case '\\':ch = '|'; break;
                    }
                }
                MH_CharEvent(ch);
            }
            return true;
        }
        }
    }

    // ---- Normal overlay mode ----
    switch (key) {
    case K_ESCAPE:
    case K_MOUSE2:
        mh_visible = false;
        mh_resizing = false;
        mh_moving = false;
        MH_PromptClose();
        IN_Activate();
        return true;

    case K_MOUSE1: {
        int hx, hy;
        mh_get_hud_mouse(&hx, &hy);

        // Close button
        if (mh_point_in_rect(hx, hy, mh_close_x, mh_close_y, mh_close_w, mh_close_h)) {
            mh_visible = false;
            mh_resizing = false;
            mh_moving = false;
            IN_Activate();
            return true;
        }
        // Settings button
        if (mh_point_in_rect(hx, hy, mh_cfg_x, mh_cfg_y, mh_cfg_w, mh_cfg_h)) {
            MH_OpenSettingsMenu();
            return true;
        }
        // Fullscreen button
        if (mh_point_in_rect(hx, hy, mh_fs_x, mh_fs_y, mh_fs_w, mh_fs_h)) {
            Cvar_SetByVar(cl_modhelp_fullscreen,
                          cl_modhelp_fullscreen->integer ? "0" : "1", FROM_CODE);
            return true;
        }
        // Search button
        if (mh_point_in_rect(hx, hy, mh_search_btn_x, mh_search_btn_y, mh_search_btn_w, mh_search_btn_h)) {
            MH_Search_f();
            return true;
        }
        // Prev page button
        if (mh_point_in_rect(hx, hy, mh_prev_x, mh_prev_y, mh_prev_w, mh_prev_h)) {
            MH_Prev_f();
            return true;
        }
        // Next page button
        if (mh_point_in_rect(hx, hy, mh_next_x, mh_next_y, mh_next_w, mh_next_h)) {
            MH_Next_f();
            return true;
        }
        /* Q2PRO-X 2026-04-29: list / desc splitter — check BEFORE
         * row click so the narrow vertical hit-zone always wins. */
        if (mh_split_h > 0) {
            int split_hit = max(3, 6);
            if (hx >= mh_split_x - split_hit && hx <= mh_split_x + split_hit + 1 &&
                hy >= mh_split_y && hy <  mh_split_y + mh_split_h) {
                mh_split_dragging      = true;
                mh_split_drag_start_mx = hx;
                /* Capture the live label width — match either the
                 * override or the default 40 % rule the layout used. */
                mh_split_drag_start_w  = (mh_label_w_override > 0)
                                       ? mh_label_w_override
                                       : (mh_split_x - mh_body_x);
                return true;
            }
        }
        // Row click
        {
            int row = mh_get_hovered_row(hx, hy);
            if (row >= 0) {
                mh_selected_row = row;
                MH_ActivateRow(row);
                return true;
            }
        }
        // Resize grip (bottom-right 16x16 area)
        if (!cl_modhelp_fullscreen->integer &&
            mh_point_in_rect(hx, hy, mh_win_x + mh_win_w - 16, mh_win_y + mh_win_h - 16, 16, 16)) {
            mh_resizing = true;
            mh_resize_start_mx = mh_mouse_x;
            mh_resize_start_my = mh_mouse_y;
            mh_resize_start_w = mh_win_w;
            mh_resize_start_h = mh_win_h;
            return true;
        }
        // Title bar drag
        {
            int hdr_h = CONCHAR_HEIGHT + 4;
            if (!cl_modhelp_fullscreen->integer &&
                mh_point_in_rect(hx, hy, mh_win_x, mh_win_y, mh_win_w, hdr_h)) {
                mh_moving = true;
                mh_move_start_mx = mh_mouse_x;
                mh_move_start_my = mh_mouse_y;
                mh_move_start_x = mh_win_x;
                mh_move_start_y = mh_win_y;
                return true;
            }
        }
        return true;
    }

    case K_ENTER:
    case K_KP_ENTER:
        if (mh_selected_row >= 0)
            MH_ActivateRow(mh_selected_row);
        return true;

    case K_UPARROW:
    case K_KP_UPARROW:
        if (mh_selected_row > 0)
            mh_selected_row--;
        else if (mh_selected_row < 0 && mh_num_visible_rows > 0)
            mh_selected_row = 0;
        return true;

    case K_DOWNARROW:
    case K_KP_DOWNARROW:
        if (mh_selected_row < mh_num_visible_rows - 1)
            mh_selected_row++;
        else if (mh_selected_row < 0 && mh_num_visible_rows > 0)
            mh_selected_row = 0;
        return true;

    case K_PGDN:
    case K_RIGHTARROW:
    case K_TAB:
        MH_Next_f();
        return true;

    case K_PGUP:
    case K_LEFTARROW:
        MH_Prev_f();
        return true;

    case K_MWHEELDOWN:
        mh_scroll++;
        return true;

    case K_MWHEELUP:
        if (mh_scroll > 0)
            mh_scroll--;
        return true;

    case K_HOME:
        mh_scroll = 0;
        mh_selected_row = mh_num_visible_rows > 0 ? 0 : -1;
        return true;

    case K_END:
        if (mh_mod && mh_page_idx < mh_num_filtered) {
            const mh_page_t *p = &mh_mod->pages[mh_filtered[mh_page_idx]];
            mh_scroll = p->num_entries;
        }
        mh_selected_row = mh_num_visible_rows > 0 ? mh_num_visible_rows - 1 : -1;
        return true;

    case '/':
        // Open search mode (Step 4)
        MH_SearchOpen();
        return true;

    case 'p':
    case 'P':
        // Toggle pin on selected row (Step 5)
        if (mh_mod && mh_selected_row >= 0 && !mh_pinned_page_active) {
            if (mh_page_idx < mh_num_filtered) {
                const mh_page_t *page = &mh_mod->pages[mh_filtered[mh_page_idx]];
                int ei = mh_row_entry_idx[mh_selected_row];
                if (ei >= 0 && ei < page->num_entries) {
                    const mh_entry_t *e = &page->entries[ei];
                    MH_TogglePin(mh_mod->id,
                                 mh_section_to_str(page->section),
                                 e->type == MH_ENTRY_PROMPT ? "prompt" : "exec",
                                 e->command);
                }
            }
        } else if (mh_mod && mh_selected_row >= 0 && mh_pinned_page_active) {
            int ei = mh_row_entry_idx[mh_selected_row];
            if (ei >= 0 && ei < mh_num_pins) {
                if (!Q_stricmp(mh_pins[ei].mod_id, mh_mod->id)) {
                    MH_TogglePin(mh_mod->id,
                                 mh_pins[ei].section,
                                 mh_pins[ei].type,
                                 mh_pins[ei].command);
                }
            }
        }
        return true;

    case '*':
        // Toggle pinned page view (Step 5)
        if (mh_mod && MH_CountModPins() > 0) {
            mh_pinned_page_active = !mh_pinned_page_active;
            mh_scroll = 0;
            mh_selected_row = -1;
        }
        return true;

    default:
        return true;
    }
}

// =========================================================================
// Mouse handling
// =========================================================================

void MH_MouseEvent(int x, int y)
{
    mh_mouse_x = x;
    mh_mouse_y = y;
    // Q2PRO-X: track whether the cursor is inside the content rect; the
    // result gates fresh clicks in MH_KeyEvent so a click in the pillarbox
    // bars cannot activate an edge control. Drags continue regardless
    // because release is processed unconditionally.
    {
        int dummy_cx, dummy_cy;
        mh_mouse_inside = SCR_WindowToContent(x, y, &dummy_cx, &dummy_cy);
    }

    // Q2PRO-X: drag deltas are in window pixels; convert to HUD pixels using
    // the presentation rect (one window pixel == one content pixel; only the
    // origin differs in pillarbox).
    int cw = scr_present.width  > 0 ? scr_present.width  : r_config.width;
    int ch = scr_present.height > 0 ? scr_present.height : r_config.height;

    if (mh_hud_scale_w <= 0 || cw <= 0)
        return;

    float sx = (float)mh_hud_scale_w / cw;
    float sy = (float)mh_hud_scale_h / ch;

    // Handle resize drag
    if (mh_resizing) {
        int dx = (int)((x - mh_resize_start_mx) * sx);
        int dy = (int)((y - mh_resize_start_my) * sy);
        mh_user_w = mh_resize_start_w + dx;
        mh_user_h = mh_resize_start_h + dy;
        if (mh_user_w < 200) mh_user_w = 200;
        if (mh_user_h < 120) mh_user_h = 120;
    }

    // Handle move drag
    if (mh_moving) {
        int dx = (int)((x - mh_move_start_mx) * sx);
        int dy = (int)((y - mh_move_start_my) * sy);
        mh_user_x = mh_move_start_x + dx;
        mh_user_y = mh_move_start_y + dy;
    }

    /* Q2PRO-X 2026-04-29: list / desc splitter drag.  The hit-test
     * branch in MH_KeyEvent compared HUD-space `hx` against
     * `mh_split_x`, so we compare against current HUD-space mouse
     * here too.  Drag right grows the label column (and shrinks the
     * description); drag left does the opposite.  The layout block
     * clamps so neither side can be made unusable. */
    if (mh_split_dragging) {
        int hx_now, hy_now;
        mh_get_hud_mouse(&hx_now, &hy_now);
        int dx = hx_now - mh_split_drag_start_mx;
        mh_label_w_override = mh_split_drag_start_w + dx;
    }

    // Update hover selection (only when not dragging or in modal mode)
    if (!mh_resizing && !mh_moving && !mh_split_dragging && !mh_prompt_active && !mh_confirm_active) {
        int hx, hy;
        mh_get_hud_mouse(&hx, &hy);
        int row = mh_get_hovered_row(hx, hy);
        if (row >= 0)
            mh_selected_row = row;
    }
}

// =========================================================================
// Drawing
// =========================================================================

void MH_Draw(int hud_width, int hud_height, int font_pic)
{
    if (!mh_visible)
        return;

    // Auto-close when leaving active game
    if (cls.state != ca_active) {
        mh_visible = false;
        MH_PromptClose();
        IN_Activate();
        return;
    }

    if (!mh_mod || mh_num_filtered == 0)
        return;

    // Re-filter in case cvars changed while open
    MH_RebuildFiltered();
    if (mh_num_filtered == 0) {
        mh_visible = false;
        return;
    }

    /* Q2PRO-X 2026-04-29: scale / compact actually drive runtime
     * dimensions now.  Floor lowered from 0.5 to 0.1 per TZ §4 so
     * users can pack the overlay densely on small HUDs.  Compact
     * tightens the chrome paddings without changing scale, matching
     * the server-browser convention. */
    float scale = cl_modhelp_scale ? cl_modhelp_scale->value : 1.0f;
    if (scale < 0.1f) scale = 0.1f;
    if (scale > 2.0f) scale = 2.0f;
    bool compact = cl_modhelp_compact && cl_modhelp_compact->integer;
    bool show_aliases = cl_modhelp_show_aliases && cl_modhelp_show_aliases->integer;

    /* Cell dimensions used by mh_draw_text.  Iskra renders crisp at
     * native 8x8; smaller scales bilinearly downsample, larger ones
     * upsample.  Advance stays at ~62.5% of cell so adjacent glyphs
     * share their built-in padding columns (same trick demo_browser
     * and cvar_browser use). */
    mh_cell_w    = (int)(CONCHAR_WIDTH  * scale + 0.5f);
    mh_cell_h    = (int)(CONCHAR_HEIGHT * scale + 0.5f);
    if (mh_cell_w < 1) mh_cell_w = 1;
    if (mh_cell_h < 1) mh_cell_h = 1;
    mh_advance_w = (mh_cell_w * 5 + 7) / 8;
    if (mh_advance_w < 1) mh_advance_w = 1;

    int chrome_pad = compact ? 3 : 6;
    int hdr_pad    = compact ? 2 : 4;
    int prompt_pad = compact ? 4 : 8;

    const int CW = mh_cell_w;
    const int CH = mh_cell_h;
    const int PAD = (int)(chrome_pad * scale + 0.5f) > 2
                  ? (int)(chrome_pad * scale + 0.5f) : 2;
    const int HEADER_H = CH + hdr_pad;
    const int FOOTER_H = CH + hdr_pad;
    const int PROMPT_H = CH + prompt_pad;

    // Save HUD dimensions for mouse coord conversion
    mh_hud_scale_w = hud_width;
    mh_hud_scale_h = hud_height;

    // Window geometry
    int win_w, win_h, win_x, win_y;
    if (cl_modhelp_fullscreen && cl_modhelp_fullscreen->integer) {
        win_x = 0;
        win_y = 0;
        win_w = hud_width;
        win_h = hud_height;
    } else {
        if (mh_user_w > 0 && mh_user_h > 0) {
            win_w = mh_user_w;
            win_h = mh_user_h;
        } else {
            win_w = hud_width * 2 / 3;
            win_h = hud_height * 3 / 4;
        }
        if (win_w < 200) win_w = 200;
        if (win_h < 120) win_h = 120;
        if (win_w > hud_width) win_w = hud_width;
        if (win_h > hud_height) win_h = hud_height;
        if (mh_user_x != MH_POS_DEFAULT && mh_user_y != MH_POS_DEFAULT) {
            win_x = mh_user_x;
            win_y = mh_user_y;
            if (win_x + win_w > hud_width) win_x = hud_width - win_w;
            if (win_y + win_h > hud_height) win_y = hud_height - win_h;
            if (win_x < 0) win_x = 0;
            if (win_y < 0) win_y = 0;
        } else {
            win_x = (hud_width - win_w) / 2;
            win_y = (hud_height - win_h) / 2;
        }
    }

    // Save for hit-testing
    mh_win_x = win_x;
    mh_win_y = win_y;
    mh_win_w = win_w;
    mh_win_h = win_h;

    // Alpha
    float alpha = cl_modhelp_alpha ? cl_modhelp_alpha->value : 0.85f;
    if (alpha < 0.0f) alpha = 0.0f;
    if (alpha > 1.0f) alpha = 1.0f;
    uint8_t a8 = (uint8_t)(alpha * 255);

    // Current page (or pinned pseudo-page)
    const mh_page_t *page = mh_pinned_page_active ? NULL : &mh_mod->pages[mh_filtered[mh_page_idx]];

    // Mouse pos in HUD coords
    int hx, hy;
    mh_get_hud_mouse(&hx, &hy);

    // -- Background --
    R_DrawFill32(win_x, win_y, win_w, win_h, MenuColors_Get(MENU_COLOR_WINDOW_PANEL, MakeColor(10, 10, 15, a8)));
    // Border
    R_DrawFill32(win_x, win_y, win_w, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(80, 80, 100, a8)));
    R_DrawFill32(win_x, win_y + win_h - 1, win_w, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(80, 80, 100, a8)));
    R_DrawFill32(win_x, win_y, 1, win_h, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(80, 80, 100, a8)));
    R_DrawFill32(win_x + win_w - 1, win_y, 1, win_h, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(80, 80, 100, a8)));

    // -- Header bar --
    R_DrawFill32(win_x + 1, win_y + 1, win_w - 2, HEADER_H, MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(30, 30, 50, a8)));

    // Step 7: Context badge in header
    char buf[256];
    const char *page_title = mh_pinned_page_active ? "Pinned" :
                             mh_search_active ? "Search" :
                             (page ? page->title : "?");
    mh_role_t eff_role = MH_GetEffectiveRole();
    const char *role_names[] = { "auto", "player", "spectator", "caster", "captain", "admin" };
    const char *role_str = (eff_role > 0 && eff_role < MH_ROLE_COUNT) ? role_names[eff_role] : "auto";
    Q_snprintf(buf, sizeof(buf), "%s / %s / %s", mh_mod->name, page_title, role_str);
    R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_TITLE, MakeColor(120, 200, 255, 255)));
    mh_draw_text(win_x + PAD, win_y + 3, 0, MAX_STRING_CHARS, buf, font_pic);

    // Close button [X] at top-right
    mh_close_w = CW * 3;
    mh_close_h = HEADER_H;
    mh_close_x = win_x + win_w - mh_close_w - 2;
    mh_close_y = win_y + 1;
    {
        bool hover = mh_point_in_rect(hx, hy, mh_close_x, mh_close_y, mh_close_w, mh_close_h);
        R_DrawFill32(mh_close_x, mh_close_y, mh_close_w, mh_close_h,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(180, 50, 50, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(80, 30, 30, a8)));
        R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, U32_WHITE));
        mh_draw_text(mh_close_x + CW, mh_close_y + 2, 0, 1, "X", font_pic);
    }

    // Settings button [gear] next to [X]
    mh_cfg_w = CW * 3;
    mh_cfg_h = HEADER_H;
    mh_cfg_x = mh_close_x - mh_cfg_w - 2;
    mh_cfg_y = win_y + 1;
    {
        bool hover = mh_point_in_rect(hx, hy, mh_cfg_x, mh_cfg_y, mh_cfg_w, mh_cfg_h);
        R_DrawFill32(mh_cfg_x, mh_cfg_y, mh_cfg_w, mh_cfg_h,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(60, 70, 100, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(40, 45, 65, a8)));
        mh_draw_gear_icon(mh_cfg_x, mh_cfg_y, mh_cfg_w, mh_cfg_h,
                          hover ? MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, MakeColor(255, 255, 255, 255))
                                : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, MakeColor(200, 220, 255, 255)));
    }

    // Fullscreen button [F] next to [X]
    mh_fs_w = CW * 3;
    mh_fs_h = HEADER_H;
    mh_fs_x = mh_cfg_x - mh_fs_w - 2;
    mh_fs_y = win_y + 1;
    {
        bool hover = mh_point_in_rect(hx, hy, mh_fs_x, mh_fs_y, mh_fs_w, mh_fs_h);
        bool fs_on = cl_modhelp_fullscreen && cl_modhelp_fullscreen->integer;
        uint32_t bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(60, 80, 60, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(35, 50, 35, a8));
        if (fs_on)
            bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(80, 100, 60, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(50, 70, 35, a8));
        R_DrawFill32(mh_fs_x, mh_fs_y, mh_fs_w, mh_fs_h, bg);
        R_SetColor(fs_on ? MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, MakeColor(200, 255, 200, 255)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, MakeColor(180, 200, 180, 255)));
        mh_draw_text(mh_fs_x + CW, mh_fs_y + 2, 0, 1, "F", font_pic);
    }

    // Search button [S] next to [F]
    mh_search_btn_w = CW * 3;
    mh_search_btn_h = HEADER_H;
    mh_search_btn_x = mh_fs_x - mh_search_btn_w - 2;
    mh_search_btn_y = win_y + 1;
    {
        bool hover = mh_point_in_rect(hx, hy, mh_search_btn_x, mh_search_btn_y, mh_search_btn_w, mh_search_btn_h);
        bool s_on = mh_search_active;
        uint32_t bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(60, 60, 90, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(35, 35, 55, a8));
        if (s_on)
            bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(70, 80, 100, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(50, 60, 80, a8));
        R_DrawFill32(mh_search_btn_x, mh_search_btn_y, mh_search_btn_w, mh_search_btn_h, bg);
        R_SetColor(s_on ? MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, MakeColor(200, 220, 255, 255)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, MakeColor(180, 180, 200, 255)));
        mh_draw_text(mh_search_btn_x + CW, mh_search_btn_y + 2, 0, 1, "S", font_pic);
    }

    // Page navigation: [<] page_idx/total [>]
    int nav_right = mh_search_btn_x - PAD;
    // [>] next button
    mh_next_w = CW * 3;
    mh_next_h = HEADER_H;
    mh_next_x = nav_right - mh_next_w;
    mh_next_y = win_y + 1;
    {
        bool hover = mh_point_in_rect(hx, hy, mh_next_x, mh_next_y, mh_next_w, mh_next_h);
        R_DrawFill32(mh_next_x, mh_next_y, mh_next_w, mh_next_h,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(60, 60, 90, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(40, 40, 60, a8)));
        R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, MakeColor(200, 200, 200, 255)));
        mh_draw_text(mh_next_x + CW, mh_next_y + 2, 0, 1, ">", font_pic);
    }
    // Page counter
    Q_snprintf(buf, sizeof(buf), "%d/%d", mh_page_idx + 1, mh_num_filtered);
    int counter_w = (int)strlen(buf) * CW;
    R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(180, 180, 180, 255)));
    mh_draw_text(mh_next_x - counter_w - 4, win_y + 3, 0, MAX_STRING_CHARS, buf, font_pic);
    // [<] prev button
    mh_prev_w = CW * 3;
    mh_prev_h = HEADER_H;
    mh_prev_x = mh_next_x - counter_w - 4 - mh_prev_w;
    mh_prev_y = win_y + 1;
    {
        bool hover = mh_point_in_rect(hx, hy, mh_prev_x, mh_prev_y, mh_prev_w, mh_prev_h);
        R_DrawFill32(mh_prev_x, mh_prev_y, mh_prev_w, mh_prev_h,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(60, 60, 90, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(40, 40, 60, a8)));
        R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, MakeColor(200, 200, 200, 255)));
        mh_draw_text(mh_prev_x + CW, mh_prev_y + 2, 0, 1, "<", font_pic);
    }

    // -- Body area --
    int sugg_area = (mh_prompt_active && mh_num_suggestions > 0) ?
        (min(mh_num_suggestions, 8) * (CH + 2) + 4) : 0;
    const int dialog_row=MenuDialog_PixelRow(PROMPT_H,CH);
    int confirm_area = mh_confirm_active ? dialog_row*2 + 4 : 0;
    int prompt_area = mh_prompt_active ? PROMPT_H + 2 : 0;
    int body_x = win_x + PAD;
    int body_y_start = win_y + HEADER_H + PAD + 2;
    int body_h_total = win_h - HEADER_H - FOOTER_H - PAD * 2 - 4
                       - prompt_area - sugg_area - confirm_area;
    int body_w_total = win_w - PAD * 2;

    mh_body_x = body_x;
    mh_body_y = body_y_start;
    mh_body_w = body_w_total;
    mh_body_h = body_h_total;

    // Column layout
    /* Q2PRO-X 2026-04-29: list / description splitter.  When the user
     * has dragged the splitter (mh_label_w_override > 0) layout uses
     * that; otherwise the legacy 40 % default rule applies.  Both
     * panes get a minimum width so the splitter can't make either
     * side unusable. */
    int min_label_w = max(mh_advance_w * 8, 64);
    int min_desc_w  = max(mh_advance_w * 8, 64);
    int label_col_w;
    if (mh_label_w_override > 0)
        label_col_w = mh_label_w_override;
    else
        label_col_w = body_w_total * 2 / 5;
    if (label_col_w < min_label_w)                       label_col_w = min_label_w;
    if (label_col_w > body_w_total - min_desc_w)         label_col_w = body_w_total - min_desc_w;
    if (label_col_w < min_label_w)                       label_col_w = min_label_w;
    int desc_x = body_x + label_col_w;
    int desc_col_w = body_w_total - label_col_w;
    /* Capacity uses mh_advance_w (the actual per-glyph X step) so
     * truncation matches what's drawn — same convention demo_browser
     * uses. */
    int desc_max_chars = desc_col_w / mh_advance_w;
    if (desc_max_chars < 1) desc_max_chars = 1;
    int label_max_chars = label_col_w / mh_advance_w;
    if (label_max_chars < 1) label_max_chars = 1;

    /* Record splitter geometry for MH_KeyEvent / MH_MouseEvent.  The
     * vertical strip sits at the column boundary and spans the body
     * area (search bar to footer). */
    mh_split_x = desc_x;
    mh_split_y = body_y_start;
    mh_split_h = body_h_total;

    /* Draw the splitter handle.  Brighter highlight while hovered or
     * actively dragging so the affordance is discoverable; the hit
     * zone in MH_KeyEvent is wider than the visible strip for easier
     * grab. */
    {
        int split_hit = max(3, PAD);
        bool split_hover = mh_point_in_rect(hx, hy,
                                            mh_split_x - split_hit, mh_split_y,
                                            split_hit * 2 + 2, mh_split_h);
        uint32_t split_col = (split_hover || mh_split_dragging)
                           ? MenuColors_Get(MENU_COLOR_WINDOW_SCROLLBAR, MakeColor(120, 160, 220, a8))
                           : MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(60, 60, 80, a8));
        R_DrawFill32(mh_split_x - 1, mh_split_y, 2, mh_split_h, split_col);
    }

    // Effective role for availability check
    int unavail_policy = cl_modhelp_unavailable ? cl_modhelp_unavailable->integer : 1;
    bool show_badges = cl_modhelp_show_badges && cl_modhelp_show_badges->integer;

    // ---- SEARCH MODE DRAWING (Step 4) ----
    if (mh_search_active) {
        // Draw search input bar
        int search_bar_y = body_y_start;
        R_DrawFill32(body_x - 2, search_bar_y, body_w_total + 4, CH + 6,
                     MenuColors_Get(MENU_COLOR_WINDOW_FIELD, MakeColor(20, 25, 40, a8)));
        R_DrawFill32(body_x - 2, search_bar_y + CH + 5, body_w_total + 4, 1,
                     MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(60, 80, 120, a8)));

        R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(80, 180, 220, 255)));
        mh_draw_text(body_x, search_bar_y + 3, 0, 7, "Search:", font_pic);
        R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_FIELD_TEXT, U32_WHITE));
        if (mh_search_len > 0)
            mh_draw_text(body_x + CW * 8, search_bar_y + 3, 0, mh_search_len, mh_search_buf, font_pic);
        // Cursor blink
        if ((cls.realtime / 300) & 1) {
            int cx = body_x + CW * 8 + mh_search_len * CW;
            R_DrawFill32(cx, search_bar_y + 3, 1, CH, MenuColors_Get(MENU_COLOR_WINDOW_FIELD_TEXT, U32_WHITE));
        }

        // Draw search results below
        int res_y = search_bar_y + CH + 8;
        int res_bottom = body_y_start + body_h_total;
        int res_drawn = 0;
        mh_num_visible_rows = 0;

        for (int i = mh_search_scroll; i < mh_num_search_results && res_y + CH + 2 <= res_bottom; i++) {
            const mh_search_result_t *sr = &mh_search_results[i];
            const mh_page_t *sp = &mh_mod->pages[sr->page_idx];
            const mh_entry_t *se = &sp->entries[sr->entry_idx];

            int rh = CH + 2;
            bool sel = (i == mh_search_selected);

            // Track for hit-testing (reuse sugg arrays, limited by array size)
            if (res_drawn < MH_MAX_SUGGESTIONS) {
                mh_sugg_y[res_drawn] = res_y;
                mh_sugg_h[res_drawn] = rh;
            }

            if (sel) {
                R_DrawFill32(body_x - 2, res_y, body_w_total + 4, rh,
                             MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(40, 50, 80, a8)));
            } else if (res_drawn & 1) {
                R_DrawFill32(body_x - 2, res_y, body_w_total + 4, rh,
                             MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(25, 25, 35, a8 / 2)));
            }

            uint32_t lc = se->type == MH_ENTRY_PROMPT ?
                MakeColor(255, 200, 100, 255) : MakeColor(100, 255, 100, 255);
            R_SetColor(lc);
            mh_draw_text(body_x, res_y, 0, label_max_chars, se->label, font_pic);

            // Page name in dim
            R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(120, 120, 140, 200)));
            mh_draw_text(desc_x, res_y, 0, desc_max_chars, sp->title, font_pic);

            res_y += rh;
            res_drawn++;
        }
        mh_num_visible_rows = 0; // search mode doesn't use normal rows
        goto draw_footer;
    }

    // ---- PINNED PAGE DRAWING (Step 5) ----
    if (mh_pinned_page_active) {
        int y = body_y_start;
        int body_bottom = body_y_start + body_h_total;
        int drawn = 0;
        mh_num_visible_rows = 0;

        for (int pi = 0; pi < mh_num_pins && y + CH + 4 <= body_bottom; pi++) {
            if (Q_stricmp(mh_pins[pi].mod_id, mh_mod->id))
                continue;

            // Find the entry in the pack data
            const mh_entry_t *found_e = NULL;
            for (int pg = 0; pg < mh_mod->num_pages && !found_e; pg++) {
                for (int ei = 0; ei < mh_mod->pages[pg].num_entries; ei++) {
                    if (!Q_stricmp(mh_mod->pages[pg].entries[ei].command, mh_pins[pi].command)) {
                        found_e = &mh_mod->pages[pg].entries[ei];
                        break;
                    }
                }
            }

            int eh = CH + 4;
            bool is_selected = (drawn == mh_selected_row);

            if (drawn < MH_MAX_VISIBLE_ROWS) {
                mh_row_y[drawn] = y;
                mh_row_h[drawn] = eh;
                mh_row_entry_idx[drawn] = pi; // pin index
                mh_num_visible_rows = drawn + 1;
            }

            if (is_selected) {
                R_DrawFill32(body_x - 2, y - 1, body_w_total + 4, eh + 1,
                             MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(40, 50, 80, a8)));
            } else if (drawn & 1) {
                R_DrawFill32(body_x - 2, y - 1, body_w_total + 4, eh + 1,
                             MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(25, 25, 35, a8 / 2)));
            }

            const char *lbl = found_e ? found_e->label : mh_pins[pi].command;
            bool is_prompt = found_e && found_e->type == MH_ENTRY_PROMPT;
            uint32_t lc = is_prompt ? MakeColor(255, 200, 100, 255) : MakeColor(100, 255, 100, 255);
            R_SetColor(lc);
            mh_draw_text(body_x, y, 0, label_max_chars, lbl, font_pic);

            // Pin indicator
            R_SetColor(MakeColor(255, 220, 80, 200));
            mh_draw_text(body_x + body_w_total - CW * 2, y, 0, 1, "*", font_pic);

            y += eh;
            drawn++;
        }
        goto draw_prompt;
    }

    // ---- NORMAL PAGE DRAWING ----
    {
    // Compute entry heights and availability
    int total = page->num_entries;
    int entry_heights[MH_MAX_ENTRIES_PER_PAGE];
    bool entry_avail[MH_MAX_ENTRIES_PER_PAGE];
    if (total > MH_MAX_ENTRIES_PER_PAGE) total = MH_MAX_ENTRIES_PER_PAGE;
    for (int i = 0; i < total; i++) {
        const mh_entry_t *e = &page->entries[i];
        int lines = 1;
        int desc_len = (int)strlen(e->desc);
        if (desc_len > desc_max_chars)
            lines += (desc_len - 1) / desc_max_chars;
        entry_heights[i] = lines * CH + (compact ? 1 : 4);
        entry_avail[i] = MH_EntryAvailable(e, eff_role);
    }

    // Scroll clamping
    if (mh_scroll > total - 1)
        mh_scroll = total - 1;
    if (mh_scroll < 0)
        mh_scroll = 0;

    // Draw entries
    int y = body_y_start;
    int body_bottom = body_y_start + body_h_total;
    int drawn = 0;
    mh_num_visible_rows = 0;

    for (int i = mh_scroll; i < total; i++) {
        // Hide unavailable rows when policy is "hide" (2)
        bool avail = entry_avail[i];
        if (!avail && unavail_policy == 2)
            continue;

        int eh = entry_heights[i];
        if (y + eh > body_bottom)
            break;

        const mh_entry_t *e = &page->entries[i];
        int vis_row = drawn;  // visible row index

        // Track row geometry for hit-testing
        if (vis_row < MH_MAX_VISIBLE_ROWS) {
            mh_row_y[vis_row] = y;
            mh_row_h[vis_row] = eh;
            mh_row_entry_idx[vis_row] = i;
            mh_num_visible_rows = vis_row + 1;
        }

        // Row background: selection highlight or alternating
        bool is_selected = (vis_row == mh_selected_row);
        if (is_selected) {
            R_DrawFill32(body_x - 2, y - 1, body_w_total + 4, eh + 1,
                         MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(40, 50, 80, a8)));
        } else if (drawn & 1) {
            R_DrawFill32(body_x - 2, y - 1, body_w_total + 4, eh + 1,
                         MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(25, 25, 35, a8 / 2)));
        }

        // Type indicator and label color (dimmed when unavailable+gray)
        bool is_gray = !avail && unavail_policy == 1;
        uint32_t label_color;
        const char *type_prefix;
        if (is_gray) {
            label_color = MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(100, 100, 100, 180));  // grayed out
            type_prefix = NULL;
        } else if (e->type == MH_ENTRY_PROMPT) {
            label_color = MakeColor(255, 200, 100, 255);   // amber for prompts
            type_prefix = NULL; // The "..." in label already indicates prompt
        } else {
            label_color = MakeColor(100, 255, 100, 255);   // green for exec
            type_prefix = NULL;
        }

        // Label
        R_SetColor(label_color);
        mh_draw_text(body_x, y, 0, label_max_chars, e->label, font_pic);

        // Description / aliases (light gray, or dim when grayed)
        if (e->desc[0]) {
            if (is_gray) {
                R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(80, 80, 80, 150)));
            } else if (show_aliases || e->type == MH_ENTRY_PROMPT) {
                R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(160, 160, 180, 255)));
            } else {
                R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(200, 200, 200, 255)));
            }
            int desc_len = (int)strlen(e->desc);
            int desc_y_cur = y;
            int doff = 0;
            while (doff < desc_len) {
                int chunk = desc_len - doff;
                if (chunk > desc_max_chars) chunk = desc_max_chars;
                mh_draw_text(desc_x, desc_y_cur, 0, chunk, e->desc + doff, font_pic);
                doff += chunk;
                desc_y_cur += CH;
            }
        }

        // Row badges (Step 7) — drawn at right edge of selected row
        if (is_selected && show_badges && !is_gray) {
            int badge_x = body_x + body_w_total - CW * 8;
            if (e->dangerous) {
                R_DrawFill32(badge_x, y, CW * 7, CH, MakeColor(140, 40, 40, 200));
                R_SetColor(MakeColor(255, 180, 180, 255));
                mh_draw_text(badge_x + 2, y, 0, 6, "DANGER", font_pic);
                badge_x -= CW * 8;
            }
            if (e->roles_mask & MH_ROLEMASK_ADMIN) {
                R_DrawFill32(badge_x, y, CW * 6, CH, MakeColor(120, 60, 120, 200));
                R_SetColor(MakeColor(255, 180, 255, 255));
                mh_draw_text(badge_x + 2, y, 0, 5, "ADMIN", font_pic);
                badge_x -= CW * 7;
            }
            if ((e->roles_mask & MH_ROLEMASK_SPECTATOR) && !(e->roles_mask & MH_ROLEMASK_PLAYER)) {
                R_DrawFill32(badge_x, y, CW * 5, CH, MakeColor(50, 90, 120, 200));
                R_SetColor(MakeColor(180, 220, 255, 255));
                mh_draw_text(badge_x + 2, y, 0, 4, "SPEC", font_pic);
            }
        }

        // Step 7: Footer reason for unavailable selected row
        if (is_selected && is_gray) {
            const char *reason = "requires specific role";
            if (e->roles_mask & MH_ROLEMASK_ADMIN)
                reason = "requires admin role";
            else if (e->roles_mask & MH_ROLEMASK_CAPTAIN)
                reason = "requires captain role";
            else if ((e->roles_mask & MH_ROLEMASK_SPECTATOR) && !(e->roles_mask & MH_ROLEMASK_PLAYER))
                reason = "requires spectator role";
            else if ((e->roles_mask & MH_ROLEMASK_PLAYER) && !(e->roles_mask & MH_ROLEMASK_SPECTATOR))
                reason = "requires player role";
            Q_strlcpy(mh_status_text, reason, sizeof(mh_status_text));
            mh_status_time = cls.realtime;
        }

        // Dangerous indicator on selected row
        if (is_selected && e->dangerous && !is_gray && !show_badges) {
            R_SetColor(MakeColor(255, 80, 80, 200));
            int warn_x = body_x + label_col_w - CW * 2;
            if (warn_x > body_x)
                mh_draw_text(warn_x, y, 0, 1, "!", font_pic);
        }

        // Pin indicator
        if (mh_mod && page && MH_IsPinned(mh_mod->id,
                mh_section_to_str(page->section),
                e->type == MH_ENTRY_PROMPT ? "prompt" : "exec",
                e->command)) {
            R_SetColor(MakeColor(255, 220, 80, 200));
            mh_draw_text(body_x + body_w_total - CW * 2, y, 0, 1, "*", font_pic);
        }

        // Command text in dim on selected row (shows what will be executed)
        if (is_selected && e->command[0] && !is_gray) {
            R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(100, 100, 120, 255)));
            int cmd_y = y + CH;
            if (cmd_y + CH <= y + eh) {
                char cmd_hint[128];
                if (e->type == MH_ENTRY_PROMPT)
                    Q_snprintf(cmd_hint, sizeof(cmd_hint), "> %s...", e->command);
                else
                    Q_snprintf(cmd_hint, sizeof(cmd_hint), "> %s", e->command);
                mh_draw_text(desc_x, cmd_y, 0, desc_max_chars, cmd_hint, font_pic);
            }
        }

        (void)type_prefix;

        y += eh;
        drawn++;
    }

    // Scroll indicators
    if (mh_scroll > 0) {
        R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(200, 200, 100, 255)));
        mh_draw_text(win_x + win_w - PAD - CW * 3, body_y_start, 0, 3, "^^^", font_pic);
    }
    if (y >= body_bottom && mh_scroll + drawn < total) {
        R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(200, 200, 100, 255)));
        mh_draw_text(win_x + win_w - PAD - CW * 3, body_bottom - CH, 0, 3, "vvv", font_pic);
    }
    } // end normal page block

draw_prompt:
    // -- Inline prompt bar --
    if (mh_prompt_active) {
        int prompt_y = body_y_start + body_h_total + 2;
        R_DrawFill32(win_x + 1, prompt_y, win_w - 2, PROMPT_H,
                     MenuColors_Get(MENU_COLOR_WINDOW_FIELD, MakeColor(20, 25, 40, a8)));
        R_DrawFill32(win_x + 1, prompt_y, win_w - 2, 1,
                     MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(60, 80, 120, a8)));

        // Draw prefix in cyan, user input in white
        int px = win_x + PAD;
        int py = prompt_y + 4;
        int max_chars = (win_w - PAD * 2) / CW;
        if (max_chars < 1) max_chars = 1;

        // Prefix portion
        R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(80, 180, 220, 255)));
        mh_draw_text(px, py, 0, mh_prompt_prefix_len, mh_prompt_buf, font_pic);

        // User input portion
        R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_FIELD_TEXT, U32_WHITE));
        if (mh_prompt_len > mh_prompt_prefix_len) {
            int input_x = px + mh_prompt_prefix_len * CW;
            int input_chars = mh_prompt_len - mh_prompt_prefix_len;
            if (input_chars > max_chars - mh_prompt_prefix_len)
                input_chars = max_chars - mh_prompt_prefix_len;
            mh_draw_text(input_x, py, 0, input_chars,
                         mh_prompt_buf + mh_prompt_prefix_len, font_pic);
        }

        // Cursor blink
        if ((cls.realtime / 300) & 1) {
            int cursor_x = px + mh_prompt_cursor * CW;
            R_DrawFill32(cursor_x, py, 1, CH, MenuColors_Get(MENU_COLOR_WINDOW_FIELD_TEXT, U32_WHITE));
        }

        // Execute / Cancel mouse buttons at right side of prompt bar
        mh_pcancel_w = CW * 8;  // "Cancel"
        mh_pcancel_h = CH + 4;
        mh_pcancel_x = win_x + win_w - PAD - mh_pcancel_w;
        mh_pcancel_y = prompt_y + 2;
        {
            bool hover = mh_point_in_rect(hx, hy, mh_pcancel_x, mh_pcancel_y, mh_pcancel_w, mh_pcancel_h);
            R_DrawFill32(mh_pcancel_x, mh_pcancel_y, mh_pcancel_w, mh_pcancel_h,
                         hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(120, 50, 50, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(60, 30, 30, a8)));
            R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, MakeColor(220, 180, 180, 255)));
            mh_draw_text(mh_pcancel_x + CW, mh_pcancel_y + 2, 0, 6, "Cancel", font_pic);
        }

        mh_pexec_w = CW * 9;  // "Execute"
        mh_pexec_h = CH + 4;
        mh_pexec_x = mh_pcancel_x - mh_pexec_w - 4;
        mh_pexec_y = prompt_y + 2;
        {
            bool hover = mh_point_in_rect(hx, hy, mh_pexec_x, mh_pexec_y, mh_pexec_w, mh_pexec_h);
            R_DrawFill32(mh_pexec_x, mh_pexec_y, mh_pexec_w, mh_pexec_h,
                         hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(50, 120, 50, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(30, 60, 30, a8)));
            R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, MakeColor(180, 255, 180, 255)));
            mh_draw_text(mh_pexec_x + CW, mh_pexec_y + 2, 0, 7, "Execute", font_pic);
        }
    } else {
        // Clear prompt button rects when prompt not active
        mh_pexec_x = mh_pexec_y = mh_pexec_w = mh_pexec_h = 0;
        mh_pcancel_x = mh_pcancel_y = mh_pcancel_w = mh_pcancel_h = 0;
    }

    // -- Suggestion panel (Step 2) with scroll --
    mh_sugg_panel_x = mh_sugg_panel_y = mh_sugg_panel_w = mh_sugg_panel_h = 0;
    if (mh_prompt_active && mh_num_suggestions > 0) {
        int sp_y = body_y_start + body_h_total + prompt_area + 2;
        int sp_visible = min(mh_num_suggestions, 8);
        int sp_h = sp_visible * (CH + 2) + 4;

        // Auto-scroll to keep selection visible
        if (mh_suggestion_sel >= 0) {
            if (mh_suggestion_sel < mh_sugg_scroll)
                mh_sugg_scroll = mh_suggestion_sel;
            if (mh_suggestion_sel >= mh_sugg_scroll + sp_visible)
                mh_sugg_scroll = mh_suggestion_sel - sp_visible + 1;
        }
        if (mh_sugg_scroll > mh_num_suggestions - sp_visible)
            mh_sugg_scroll = mh_num_suggestions - sp_visible;
        if (mh_sugg_scroll < 0)
            mh_sugg_scroll = 0;

        mh_sugg_panel_x = win_x + 1;
        mh_sugg_panel_y = sp_y;
        mh_sugg_panel_w = win_w - 2;
        mh_sugg_panel_h = sp_h;

        R_DrawFill32(mh_sugg_panel_x, sp_y, mh_sugg_panel_w, sp_h,
                     MenuColors_Get(MENU_COLOR_WINDOW_FIELD, MakeColor(15, 20, 30, a8)));
        R_DrawFill32(mh_sugg_panel_x, sp_y, mh_sugg_panel_w, 1,
                     MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(50, 70, 100, a8)));

        int sy = sp_y + 2;
        for (int vi = 0; vi < sp_visible; vi++) {
            int i = vi + mh_sugg_scroll;  // actual index
            if (i >= mh_num_suggestions) break;
            int sh = CH + 2;
            mh_sugg_y[vi] = sy;
            mh_sugg_h[vi] = sh;

            bool sel = (i == mh_suggestion_sel);
            bool hover = mh_point_in_rect(hx, hy, mh_sugg_panel_x, sy, mh_sugg_panel_w, sh);

            if (sel) {
                R_DrawFill32(mh_sugg_panel_x + 2, sy, mh_sugg_panel_w - 4, sh,
                             MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(50, 60, 90, a8)));
            } else if (hover) {
                R_DrawFill32(mh_sugg_panel_x + 2, sy, mh_sugg_panel_w - 4, sh,
                             MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(35, 40, 55, a8)));
            }

            R_SetColor(sel ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTED_TEXT, MakeColor(255, 255, 200, 255)) : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(200, 200, 200, 255)));
            mh_draw_text(mh_sugg_panel_x + PAD, sy + 1, 0,
                         (mh_sugg_panel_w - PAD * 2) / CW,
                         mh_suggestions[i], font_pic);
            sy += sh;
        }

        // Scroll indicators
        if (mh_sugg_scroll > 0) {
            R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(200, 200, 100, 255)));
            mh_draw_text(mh_sugg_panel_x + mh_sugg_panel_w - PAD - CW * 2,
                         sp_y + 2, 0, 2, "^^", font_pic);
        }
        if (mh_sugg_scroll + sp_visible < mh_num_suggestions) {
            R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(200, 200, 100, 255)));
            mh_draw_text(mh_sugg_panel_x + mh_sugg_panel_w - PAD - CW * 2,
                         sp_y + sp_h - CH - 2, 0, 2, "vv", font_pic);
        }

        // Scrollbar (visual track + thumb on right edge)
        if (mh_num_suggestions > sp_visible) {
            int sb_w = 4;
            int sb_x = mh_sugg_panel_x + mh_sugg_panel_w - sb_w - 2;
            int sb_track_y = sp_y + 2;
            int sb_track_h = sp_h - 4;

            // Track
            R_DrawFill32(sb_x, sb_track_y, sb_w, sb_track_h, MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(30, 35, 50, a8)));

            // Thumb
            int thumb_h = max(sb_track_h * sp_visible / mh_num_suggestions, 6);
            int thumb_y = sb_track_y + (sb_track_h - thumb_h) * mh_sugg_scroll / (mh_num_suggestions - sp_visible);
            R_DrawFill32(sb_x, thumb_y, sb_w, thumb_h, MenuColors_Get(MENU_COLOR_WINDOW_SCROLLBAR, MakeColor(120, 140, 180, a8)));
        }

        // Count indicator
        {
            char cnt[32];
            Q_snprintf(cnt, sizeof(cnt), "%d/%d",
                       mh_suggestion_sel >= 0 ? mh_suggestion_sel + 1 : 0,
                       mh_num_suggestions);
            int cw = (int)strlen(cnt) * CW;
            R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(120, 120, 140, 255)));
            mh_draw_text(mh_sugg_panel_x + mh_sugg_panel_w - cw - PAD - CW * 3,
                         sp_y + 2, 0, 10, cnt, font_pic);
        }
    }

    // Confirmation uses the shared dialog palette and independently sized text.
    if (mh_confirm_active) {
        int conf_y=body_y_start+body_h_total+prompt_area+sugg_area+2;
        R_DrawFill32(win_x+1,conf_y,win_w-2,dialog_row*2+2,
            MenuColors_Get(MENU_COLOR_DIALOG_PANEL,MakeColor(40,15,15,a8)));
        R_DrawFill32(win_x+1,conf_y,win_w-2,1,
            MenuColors_Get(MENU_COLOR_DIALOG_ACCENT,MakeColor(180,60,60,a8)));
        char conf_text[256];
        Q_snprintf(conf_text,sizeof(conf_text),"Execute: %s ?",mh_confirm_cmd);
        MenuDialog_PixelText(win_x+PAD,conf_y+2,win_w-PAD*2,CW,CH,MENU_DIALOG_TEXT,
            MENU_COLOR_DIALOG_TEXT,MakeColor(255,180,100,255),conf_text,font_pic);
        mh_conf_no_w=min((win_w-PAD*2-4)/2,MenuDialog_PixelCell(CW,MENU_DIALOG_BUTTON)*8);
        mh_conf_no_h=dialog_row;
        mh_conf_no_x=win_x+win_w-PAD-mh_conf_no_w;
        mh_conf_no_y=conf_y+dialog_row;
        mh_conf_ok_w=min((win_w-PAD*2-4)/2,MenuDialog_PixelCell(CW,MENU_DIALOG_BUTTON)*9);
        mh_conf_ok_h=dialog_row;
        mh_conf_ok_x=mh_conf_no_x-mh_conf_ok_w-4;
        mh_conf_ok_y=mh_conf_no_y;
        for(int i=0;i<2;i++) {
            int x=i?mh_conf_no_x:mh_conf_ok_x,w=i?mh_conf_no_w:mh_conf_ok_w;
            bool hover=mh_point_in_rect(hx,hy,x,mh_conf_ok_y,w,dialog_row);
            R_DrawFill32(x,mh_conf_ok_y,w,dialog_row,
                MenuColors_Get(hover?MENU_COLOR_DIALOG_SELECTED:MENU_COLOR_DIALOG_BUTTON,
                               MakeColor(60,30,30,a8)));
            MenuDialog_PixelText(x+2,mh_conf_ok_y+2,w-4,CW,CH,MENU_DIALOG_BUTTON,
                hover?MENU_COLOR_DIALOG_SELECTED_TEXT:MENU_COLOR_DIALOG_BUTTON_TEXT,
                MakeColor(220,180,180,255),i?"Cancel":"Confirm",font_pic);
        }
    } else {
        mh_conf_ok_x = mh_conf_ok_y = mh_conf_ok_w = mh_conf_ok_h = 0;
        mh_conf_no_x = mh_conf_no_y = mh_conf_no_w = mh_conf_no_h = 0;
    }

draw_footer:
    // -- Footer bar --
    int footer_y = win_y + win_h - FOOTER_H - 1;
    R_DrawFill32(win_x + 1, footer_y, win_w - 2, FOOTER_H, MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(30, 30, 50, a8)));

    // Status line or key hints
    {
        int footer_chars = (win_w - PAD * 2) / CW;
        if (footer_chars < 1) footer_chars = 1;

        // Show status message for ~2 seconds after command
        if (mh_status_text[0] && (cls.realtime - mh_status_time) < 2000) {
            R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_SUCCESS, MakeColor(100, 255, 100, 255)));
            mh_draw_text(win_x + PAD, footer_y + 3, 0, footer_chars, mh_status_text, font_pic);
        } else {
            mh_status_text[0] = '\0';
            const char *hint;
            if (mh_confirm_active) {
                hint = "ENTER/Y: confirm   ESC/N: cancel";
            } else if (mh_search_active) {
                hint = "Type to search   Up/Dn: select   ENTER: activate   ESC: back";
            } else if (mh_prompt_active) {
                if (mh_num_suggestions > 0)
                    hint = "Up/Dn: suggestions   TAB: complete   ENTER: send   ESC: cancel";
                else
                    hint = "ENTER: send   ESC: cancel";
            } else if (footer_chars >= 72) {
                hint = "Up/Down: select  Enter: go  PgUp/Dn: pages  /: search  P: pin  ESC: close";
            } else if (footer_chars >= 50) {
                hint = "Arrows  Enter  PgUp/Dn  /: search  P: pin  ESC";
            } else if (footer_chars >= 24) {
                hint = "Arrows  Enter  PgUp/Dn  ESC";
            } else {
                hint = "ESC";
            }
            R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(150, 150, 170, 255)));
            mh_draw_text(win_x + PAD, footer_y + 3, 0, footer_chars, hint, font_pic);
        }
    }

    // Resize grip (bottom-right corner) -- only in windowed mode
    if (!cl_modhelp_fullscreen->integer) {
        int gx = win_x + win_w - 12;
        int gy = win_y + win_h - 12;
        bool grip_hover = mh_point_in_rect(hx, hy, win_x + win_w - 16, win_y + win_h - 16, 16, 16);
        uint32_t gc = grip_hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(150, 150, 180, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(80, 80, 100, a8));
        R_DrawFill32(gx + 8, gy + 8, 3, 3, gc);
        R_DrawFill32(gx + 4, gy + 8, 3, 3, gc);
        R_DrawFill32(gx + 8, gy + 4, 3, 3, gc);
        R_DrawFill32(gx,     gy + 8, 3, 3, gc);
        R_DrawFill32(gx + 8, gy,     3, 3, gc);
        R_DrawFill32(gx + 4, gy + 4, 3, 3, gc);
    }

    R_ClearColor();
}

// =========================================================================
// Init / Shutdown
// =========================================================================

static const cmdreg_t mh_cmds[] = {
    { "modhelp_toggle",     MH_Toggle_f },
    { "modhelp_next",       MH_Next_f },
    { "modhelp_prev",       MH_Prev_f },
    { "modhelp_page",       MH_Page_f },
    { "modhelp_scrolldown", MH_ScrollDown_f },
    { "modhelp_scrollup",   MH_ScrollUp_f },
    { "modhelp_reload",     MH_Reload_f },
    { "modhelp_search",     MH_Search_f },
    { NULL }
};

void MH_Init(void)
{
    cl_modhelp_alpha = Cvar_Get("cl_modhelp_alpha", "0.85", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_modhelp_scale = Cvar_Get("cl_modhelp_scale", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_modhelp_compact = Cvar_Get("cl_modhelp_compact", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_modhelp_fullscreen = Cvar_Get("cl_modhelp_fullscreen", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_modhelp_show_aliases = Cvar_Get("cl_modhelp_show_aliases", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    cl_modhelp_show[MH_SEC_GENERAL]   = Cvar_Get("cl_modhelp_show_general",   "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_modhelp_show[MH_SEC_SPECTATOR] = Cvar_Get("cl_modhelp_show_spectator", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_modhelp_show[MH_SEC_TEAM]      = Cvar_Get("cl_modhelp_show_team",      "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_modhelp_show[MH_SEC_STATS]     = Cvar_Get("cl_modhelp_show_stats",     "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_modhelp_show[MH_SEC_VOTING]    = Cvar_Get("cl_modhelp_show_voting",    "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_modhelp_show[MH_SEC_BOTS]      = Cvar_Get("cl_modhelp_show_bots", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_modhelp_show[MH_SEC_ADMIN]     = Cvar_Get("cl_modhelp_show_admin",     "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    // Phase 3: context-aware CVARs
    cl_modhelp_role              = Cvar_Get("cl_modhelp_role",              "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_modhelp_unavailable       = Cvar_Get("cl_modhelp_unavailable",       "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_modhelp_confirm_dangerous = Cvar_Get("cl_modhelp_confirm_dangerous", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_modhelp_prefer_context_page = Cvar_Get("cl_modhelp_prefer_context_page", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    // Phase 4-6 CVARs
    cl_modhelp_show_badges  = Cvar_Get("cl_modhelp_show_badges",  "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_modhelp_keep_page    = Cvar_Get("cl_modhelp_keep_page",    "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_modhelp_show_pinned  = Cvar_Get("cl_modhelp_show_pinned",  "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_modhelp_use_local    = Cvar_Get("cl_modhelp_use_local",    "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_modhelp_pins         = Cvar_Get("cl_modhelp_pins",         "",  CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    Cmd_Register(mh_cmds);

    // Load built-in data at init; file loading happens on toggle
    MH_LoadBuiltIn();
}

void MH_Shutdown(void)
{
    Cmd_Deregister(mh_cmds);
    mh_visible = false;
    mh_confirm_active = false;
    mh_search_active = false;
    mh_pinned_page_active = false;
    MH_PromptClose();
}
