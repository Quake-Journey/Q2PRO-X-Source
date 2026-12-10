/*
Copyright (C) 1997-2001 Id Software, Inc.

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

#include "g_local.h"
#include "shared/files.h"
#ifdef _WIN32
#include <windows.h>
#include <process.h>
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#endif
#include "q2prox_sp_free_world.h"
#include "q2prox_sp_snake_combat.h"
#include "q2prox_sp_mutator.h"

static void Svcmd_Test_f(void)
{
    gi.cprintf(NULL, PRINT_HIGH, "Svcmd_Test_f()\n");
}

/*
==============================================================================

PACKET FILTERING

You can add or remove addresses from the filter list with:

addip <ip>
removeip <ip>

The ip address is specified in dot format, and any unspecified digits will match any value, so you can specify an entire class C network with "addip 192.246.40".

Removeip will only remove an address specified exactly the same way.  You cannot addip a subnet, then removeip a single host.

listip
Prints the current list of filters.

writeip
Dumps "addip <ip>" commands to listip.cfg so it can be execed at a later date.  The filter lists are not saved and restored by default, because I believe it would cause too much confusion.

filterban <0 or 1>

If 1 (the default), then ip addresses matching the current list will be prohibited from entering the game.  This is the default setting.

If 0, then only addresses matching the list will be allowed.  This lets you easily set up a private game, or a game that only allows players from your local network.

==============================================================================
*/

typedef struct {
    unsigned    mask;
    unsigned    compare;
} ipfilter_t;

#define MAX_IPFILTERS   1024

static ipfilter_t   ipfilters[MAX_IPFILTERS];
static int          numipfilters;

/*
=================
StringToFilter
=================
*/
static bool StringToFilter(char *s, ipfilter_t *f)
{
    char    num[128];
    int     i, j;
    union {
        byte bytes[4];
        unsigned u32;
    } b, m;

    b.u32 = m.u32 = 0;

    for (i = 0; i < 4; i++) {
        if (*s < '0' || *s > '9') {
            gi.cprintf(NULL, PRINT_HIGH, "Bad filter address: %s\n", s);
            return false;
        }

        j = 0;
        while (*s >= '0' && *s <= '9') {
            num[j++] = *s++;
        }
        num[j] = 0;
        b.bytes[i] = Q_atoi(num);
        if (b.bytes[i] != 0)
            m.bytes[i] = 255;

        if (!*s)
            break;
        s++;
    }

    f->mask = m.u32;
    f->compare = b.u32;

    return true;
}

/*
=================
SV_FilterPacket
=================
*/
bool SV_FilterPacket(char *from)
{
    int     i;
    unsigned    in;
    union {
        byte b[4];
        unsigned u32;
    } m;
    char *p;

    m.u32 = 0;

    i = 0;
    p = from;
    while (*p && i < 4) {
        m.b[i] = 0;
        while (*p >= '0' && *p <= '9') {
            m.b[i] = m.b[i] * 10 + (*p - '0');
            p++;
        }
        if (!*p || *p == ':')
            break;
        i++, p++;
    }

    in = m.u32;

    for (i = 0; i < numipfilters; i++)
        if ((in & ipfilters[i].mask) == ipfilters[i].compare)
            return (int)filterban->value;

    return (int)!filterban->value;
}

/*
=================
SV_AddIP_f
=================
*/
static void SVCmd_AddIP_f(void)
{
    int     i;

    if (gi.argc() < 3) {
        gi.cprintf(NULL, PRINT_HIGH, "Usage:  addip <ip-mask>\n");
        return;
    }

    for (i = 0; i < numipfilters; i++)
        if (ipfilters[i].compare == 0xffffffff)
            break;      // free spot
    if (i == numipfilters) {
        if (numipfilters == MAX_IPFILTERS) {
            gi.cprintf(NULL, PRINT_HIGH, "IP filter list is full\n");
            return;
        }
        numipfilters++;
    }

    if (!StringToFilter(gi.argv(2), &ipfilters[i]))
        ipfilters[i].compare = 0xffffffff;
}

/*
=================
SV_RemoveIP_f
=================
*/
static void SVCmd_RemoveIP_f(void)
{
    ipfilter_t  f;
    int         i, j;

    if (gi.argc() < 3) {
        gi.cprintf(NULL, PRINT_HIGH, "Usage:  sv removeip <ip-mask>\n");
        return;
    }

    if (!StringToFilter(gi.argv(2), &f))
        return;

    for (i = 0; i < numipfilters; i++)
        if (ipfilters[i].mask == f.mask
            && ipfilters[i].compare == f.compare) {
            for (j = i + 1; j < numipfilters; j++)
                ipfilters[j - 1] = ipfilters[j];
            numipfilters--;
            gi.cprintf(NULL, PRINT_HIGH, "Removed.\n");
            return;
        }
    gi.cprintf(NULL, PRINT_HIGH, "Didn't find %s.\n", gi.argv(2));
}

/*
=================
SV_ListIP_f
=================
*/
static void SVCmd_ListIP_f(void)
{
    int     i;
    union {
        byte    b[4];
        unsigned u32;
    } b;

    gi.cprintf(NULL, PRINT_HIGH, "Filter list:\n");
    for (i = 0; i < numipfilters; i++) {
        b.u32 = ipfilters[i].compare;
        gi.cprintf(NULL, PRINT_HIGH, "%3i.%3i.%3i.%3i\n", b.b[0], b.b[1], b.b[2], b.b[3]);
    }
}

// The Windows CRT used by older Quake II engines does not implement fopen("wbx").
static FILE *OpenExclusiveIPList(const char *path)
{
#ifdef _WIN32
    int fd = _open(path, _O_BINARY | _O_WRONLY | _O_CREAT | _O_EXCL, _S_IREAD | _S_IWRITE);
    if (fd < 0)
        return NULL;
    FILE *f = _fdopen(fd, "wb");
    if (!f) {
        _close(fd);
        remove(path);
    }
    return f;
#else
    return fopen(path, "wbx");
#endif
}

/*
=================
SV_WriteIP_f
=================
*/
static void SVCmd_WriteIP_f(void)
{
    static const char name[] = "listip.cfg";
    char target[MAX_OSPATH], temp[MAX_OSPATH], leaf[64], line[64];
    qhandle_t handle = 0;
    FILE *stream = NULL;
    const char *root = gi.cvar("fs_gamedir", "", 0)->string;
    char fallback[MAX_OSPATH];
    if (!*root) {
        const char *home = gi.cvar("homedir", "", 0)->string;
        const char *game = gi.cvar("game", "", 0)->string;
        if (Q_snprintf(fallback, sizeof(fallback), "%s%s%s", home, *home ? "/" : "",
                       *game ? game : GAMEVERSION) >= sizeof(fallback))
            goto too_long;
        root = fallback;
    }
#ifdef _WIN32
    unsigned pid = (unsigned)_getpid();
#else
    unsigned pid = (unsigned)getpid();
#endif
    static unsigned serial;
    Q_snprintf(leaf, sizeof(leaf), "listip.cfg.%u.%u.tmp", pid, ++serial);
    if (Q_snprintf(temp, sizeof(temp), "%s/%s", root, leaf) >= sizeof(temp) ||
        Q_snprintf(target, sizeof(target), "%s/%s", root, name) >= sizeof(target))
        goto too_long;

    if (gi_fs) {
        int64_t result = gi_fs->OpenFile(leaf, &handle, FS_MODE_WRITE | FS_FLAG_EXCL);
        if (result < 0) {
            gi.cprintf(NULL, PRINT_HIGH, "Couldn't open %s: %s\n", temp, gi_fs->ErrorString(result));
            return;
        }
    } else if (!(stream = OpenExclusiveIPList(temp))) {
        gi.cprintf(NULL, PRINT_HIGH, "Couldn't create %s\n", temp);
        return;
    }
    bool ok = true;
    for (int i = -1; ok && i < numipfilters; i++) {
        int len;
        if (i < 0)
            len = Q_snprintf(line, sizeof(line), "set filterban %d\n", (int)filterban->value);
        else {
            const byte *ip = (const byte *)&ipfilters[i].compare;
            len = Q_snprintf(line, sizeof(line), "sv addip %u.%u.%u.%u\n", ip[0], ip[1], ip[2], ip[3]);
        }
        ok = stream ? fwrite(line, 1, len, stream) == (size_t)len :
                      gi_fs->WriteFile(line, len, handle) == len;
    }
    int closed = stream ? fclose(stream) : gi_fs->CloseFile(handle);
    if (ok && closed == 0) {
#ifdef _WIN32
        ok = MoveFileExA(temp, target, MOVEFILE_REPLACE_EXISTING) != 0;
#else
        ok = rename(temp, target) == 0;
#endif
    } else {
        ok = false;
    }
    if (!ok) {
        remove(temp);
        gi.cprintf(NULL, PRINT_HIGH, "Couldn't replace %s\n", target);
    } else {
        gi.cprintf(NULL, PRINT_HIGH, "Wrote %s.\n", target);
    }
    return;
too_long:
    gi.cprintf(NULL, PRINT_HIGH, "File name too long\n");
}

/*
=================
ServerCommand

ServerCommand will be called when an "sv" command is issued.
The game can issue gi.argc() / gi.argv() commands to get the rest
of the parameters
=================
*/
void    ServerCommand(void)
{
    char    *cmd;

    cmd = gi.argv(1);
    if (Q_stricmp(cmd, "test") == 0)
        Svcmd_Test_f();
    else if (Q_stricmp(cmd, "addip") == 0)
        SVCmd_AddIP_f();
    else if (Q_stricmp(cmd, "removeip") == 0)
        SVCmd_RemoveIP_f();
    else if (Q_stricmp(cmd, "listip") == 0)
        SVCmd_ListIP_f();
    else if (Q_stricmp(cmd, "writeip") == 0)
        SVCmd_WriteIP_f();
    else if (Q_stricmp(cmd, "sp_mutator_info") == 0)
        Q2PX_SpMutator_Info_f();
    else if (Q_stricmp(cmd, "sp_dm_restart") == 0)
        Q2PX_SpMutator_DmRestart_f();
    else if (Q_stricmp(cmd, "avfx_lightning_hit") == 0) {
        /* Q2PRO-X 2026-05-21 — AVFX lightning monster damage bridge
         * (TZ tz_2026-05-20_avfx_lightning_monster_damage.md, Codex Q1
         * binding).  Client AVFX strike commit site in
         * `src/client/avfx.c` issues `sv avfx_lightning_hit X Y Z` via
         * `Cbuf_AddText`.  Argument contract is exactly 3 floats: the
         * strike world origin.  amount/radius/los come from the game-
         * side `cv_avfx_ld_*` cvar handles inside
         * `Q2PX_AvfxLightning_ApplyRadial()` so the bridge cannot
         * bypass menu cvar limits (Codex additional binding).
         *
         * P1h.2 hotfix 2026-05-21 — argc was off-by-one.  For an
         * `sv` command, argv is `["sv","avfx_lightning_hit","X","Y","Z"]`
         * so argc = 5 and the float args live at argv(2..4), not
         * argv(1..3).  Original code rejected every strike as bad_args
         * (`events received: N, skipped bad_args: N, events applied: 0`
         * in PO's condump 4). */
        if (gi.argc() != 5) {
            Q2PX_AvfxLightning_NoteBadArgs();
            return;
        }
        vec3_t origin;
        origin[0] = (float)atof(gi.argv(2));
        origin[1] = (float)atof(gi.argv(3));
        origin[2] = (float)atof(gi.argv(4));
        if (!isfinite(origin[0]) || !isfinite(origin[1]) || !isfinite(origin[2])) {
            Q2PX_AvfxLightning_NoteBadArgs();
            return;
        }
        Q2PX_AvfxLightning_ApplyRadial(origin);
    }
    else if (Q_stricmp(cmd, "avfx_meteor_impact_hit") == 0) {
        /* Q2PRO-X 2026-06-04 — AVFX impact-meteor radial damage bridge
         * (Codex M2.7 follow-up after end-of-TZ M1+M2 review).  Client
         * AVFX impact-fire site in `src/client/avfx.c` issues
         * `sv avfx_meteor_impact_hit X Y Z SCALE EVENT_ID` via
         * `Cbuf_AddText` once per accepted impact event.
         *
         * Argument contract: 5 floats — strike world origin (X Y Z),
         * per-impact size scale, stable event_id for duplicate guard.
         *
         * For an `sv` command, argv is
         *   ["sv","avfx_meteor_impact_hit","X","Y","Z","SCALE","EVENT_ID"]
         * so argc = 7 and the args live at argv(2..6).  Same off-by-one
         * footgun the lightning P1h.2 hotfix called out — count from
         * argv(2) not argv(1). */
        if (gi.argc() != 7) {
            Q2PX_AvfxMeteorImpact_NoteBadArgs();
            return;
        }
        vec3_t   origin;
        origin[0] = (float)atof(gi.argv(2));
        origin[1] = (float)atof(gi.argv(3));
        origin[2] = (float)atof(gi.argv(4));
        float    scale    = (float)atof(gi.argv(5));
        uint32_t event_id = (uint32_t)strtoul(gi.argv(6), NULL, 10);
        if (!isfinite(origin[0]) || !isfinite(origin[1]) || !isfinite(origin[2])
         || !isfinite(scale) || scale <= 0.0f) {
            Q2PX_AvfxMeteorImpact_NoteBadArgs();
            return;
        }
        Q2PX_AvfxMeteorImpact_ApplyRadial(origin, scale, event_id);
    }
    /* ------------------------------------------------------------------ *
     * Q2PRO-X 1.5 local-SP Snake combat bridge.
     *
     * Three commands plus one diagnostic, all with EXACT argument counts, all
     * treated as untrusted input.  For an `sv` command argv is ["sv", <name>,
     * ...], so the arguments start at argv(2) - the off-by-one the AVFX
     * lightning bridge already recorded as a footgun.  Nothing here decides
     * policy: the module validates version, token, generation, sequence,
     * bounds, decode, finiteness and rate, and applies a complete Service Epoch
     * atomically or not at all.
     * ------------------------------------------------------------------ */
    else if (Q_stricmp(cmd, "q2px_snake_hello") == 0) {
        if (gi.argc() != 5) {
            Q2PX_SnakeCombat_NoteBadArgs();
            return;
        }
        Q2PX_SnakeCombat_Hello(atoi(gi.argv(2)),
                               (uint32_t)strtoul(gi.argv(3), NULL, 10),
                               (uint32_t)strtoul(gi.argv(4), NULL, 10));
    }
    else if (Q_stricmp(cmd, "q2px_snake_bye") == 0) {
        if (gi.argc() != 5) {
            Q2PX_SnakeCombat_NoteBadArgs();
            return;
        }
        Q2PX_SnakeCombat_Bye(atoi(gi.argv(2)),
                             (uint32_t)strtoul(gi.argv(3), NULL, 10),
                             (uint32_t)strtoul(gi.argv(4), NULL, 10));
    }
    else if (Q_stricmp(cmd, "q2px_snake_pose") == 0) {
        /* sv q2px_snake_pose <ver> <token> <gen> <seq> <chunk> <count> <recs>
         *                    <payload>      ->  argc == 10 */
        if (gi.argc() != 10) {
            Q2PX_SnakeCombat_NoteBadArgs();
            return;
        }
        Q2PX_SnakeCombat_PoseChunk(atoi(gi.argv(2)),
                                   (uint32_t)strtoul(gi.argv(3), NULL, 10),
                                   (uint32_t)strtoul(gi.argv(4), NULL, 10),
                                   (uint32_t)strtoul(gi.argv(5), NULL, 10),
                                   atoi(gi.argv(6)), atoi(gi.argv(7)),
                                   atoi(gi.argv(8)), gi.argv(9));
    }
    else if (Q_stricmp(cmd, "q2px_free_world_info") == 0) {
        Q2PX_FreeWorld_Info();
    }
    else if (Q_stricmp(cmd, "q2px_snake_info") == 0) {
        Q2PX_SnakeCombat_Info_f();
    }
    else if (Q_stricmp(cmd, "q2px_aiguard_fixture") == 0) {
        Q2PX_SnakeCombat_AiGuardFixture_f();
    }
    else if (Q_stricmp(cmd, "q2px_aiguard") == 0) {
        /* How many times stock AI was about to dereference a missing enemy. */
        Q2PX_AiGuard_Info();
    }
    else if (Q_stricmp(cmd, "q2px_monsters") == 0) {
        /* The one-line answer to "are those monsters alive?" */
        Q2PX_SnakeCombat_Monsters_f();
    }
    else if (Q_stricmp(cmd, "q2px_snake_setpos") == 0) {
        /* Diagnostic: put the local player at a world position, so a route the
         * PO recorded in a demo can be reproduced exactly instead of by blind
         * scripted movement.  Local SP with the Q2PRO-X game only; it is an
         * `sv` command, so it is never reachable from a client cmd. */
        Q2PX_SnakeCombat_SetPos_f();
    }
    else if (Q_stricmp(cmd, "q2px_snake_fixture") == 0) {
        Q2PX_SnakeCombat_Fixture_f();
    }
    else
        gi.cprintf(NULL, PRINT_HIGH, "Unknown server command \"%s\"\n", cmd);
}
