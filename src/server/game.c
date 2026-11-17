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
// sv_game.c -- interface to the game dll

#include "server.h"
#include "game32_bridge.h"     /* Win64 legacy 32-bit game-DLL bridge */
#include "common/q2prox_snake_combat.h"
#if USE_CLIENT
#include "../client/q2prox_sp_snake_combat_bridge.h"
#endif

const game_export_t     *ge;
const game_export_ex_t  *gex;

static void PF_configstring(int index, const char *val);

/*
================
PF_FindIndex

================
*/
static int PF_FindIndex(const char *name, int start, int max, int skip, const char *func)
{
    char *string;
    int i;

    if (!name || !name[0])
        return 0;

    for (i = 1; i < max; i++) {
        if (i == skip) {
            continue;
        }
        string = sv.configstrings[start + i];
        if (!string[0]) {
            break;
        }
        if (!strcmp(string, name)) {
            return i;
        }
    }

    if (i == max) {
        if (g_features->integer & GMF_ALLOW_INDEX_OVERFLOW) {
            Com_DPrintf("%s(%s): overflow\n", func, name);
            return 0;
        }
        Com_Error(ERR_DROP, "%s(%s): overflow", func, name);
    }

    PF_configstring(i + start, name);

    return i;
}

static int PF_ModelIndex(const char *name)
{
    return PF_FindIndex(name, svs.csr.models, svs.csr.max_models, MODELINDEX_PLAYER, __func__);
}

static int PF_SoundIndex(const char *name)
{
    return PF_FindIndex(name, svs.csr.sounds, svs.csr.max_sounds, 0, __func__);
}

static int PF_ImageIndex(const char *name)
{
    return PF_FindIndex(name, svs.csr.images, svs.csr.max_images, 0, __func__);
}

/*
===============
PF_Unicast

Sends the contents of the mutlicast buffer to a single client.
Archived in MVD stream.
===============
*/
static void PF_Unicast(edict_t *ent, qboolean reliable)
{
    client_t    *client;
    int         cmd, flags, clientNum;

    if (!ent) {
        goto clear;
    }

    if (msg_write.overflowed)
        Com_Error(ERR_DROP, "%s: message buffer overflowed", __func__);

    clientNum = NUM_FOR_EDICT(ent) - 1;
    if (clientNum < 0 || clientNum >= svs.maxclients) {
        Com_DWPrintf("%s to a non-client %d\n", __func__, clientNum);
        goto clear;
    }

    client = svs.client_pool + clientNum;
    if (client->state <= cs_zombie) {
        Com_DWPrintf("%s to a free/zombie client %d\n", __func__, clientNum);
        goto clear;
    }

    if (!msg_write.cursize) {
        Com_DPrintf("%s with empty data\n", __func__);
        goto clear;
    }

    cmd = msg_write.data[0];

    flags = 0;
    if (reliable) {
        flags |= MSG_RELIABLE;
    }

    if (cmd == svc_layout || (cmd == svc_configstring && RL16(&msg_write.data[1]) == CS_STATUSBAR)) {
        flags |= MSG_COMPRESS_AUTO;
    }

    SV_ClientAddMessage(client, flags);

    // fix anti-kicking exploit for broken mods
    if (cmd == svc_disconnect) {
        client->drop_hack = true;
        goto clear;
    }

    SV_MvdUnicast(ent, clientNum, reliable);

clear:
    SZ_Clear(&msg_write);
}

/*
=================
PF_bprintf

Sends text to all active clients.
Archived in MVD stream.
=================
*/
static void PF_bprintf(int level, const char *fmt, ...)
{
    va_list     argptr;
    char        string[MAX_STRING_CHARS];
    client_t    *client;
    size_t      len;
    int         i;

    va_start(argptr, fmt);
    len = Q_vsnprintf(string, sizeof(string), fmt, argptr);
    va_end(argptr);

    if (len >= sizeof(string)) {
        Com_DWPrintf("%s: overflow\n", __func__);
        return;
    }

    SV_MvdBroadcastPrint(level, string);

    MSG_WriteByte(svc_print);
    MSG_WriteByte(level);
    MSG_WriteData(string, len + 1);

    // echo to console
    if (COM_DEDICATED) {
        // mask off high bits
        for (i = 0; i < len; i++)
            string[i] &= 127;
        Com_Printf("%s", string);
    }

    FOR_EACH_CLIENT(client) {
        if (client->state != cs_spawned)
            continue;
        if (level >= client->messagelevel) {
            SV_ClientAddMessage(client, MSG_RELIABLE);
        }
    }

    SZ_Clear(&msg_write);
}

/*
===============
PF_dprintf

Debug print to server console.
===============
*/
static void PF_dprintf(const char *fmt, ...)
{
    char        msg[MAXPRINTMSG];
    va_list     argptr;

#if USE_SAVEGAMES
    // detect YQ2 game lib by unique first two messages
    if (!svs.gamedetecthack)
        svs.gamedetecthack = 1 + !strcmp(fmt, "Game is starting up.\n");
    else if (svs.gamedetecthack == 2)
        svs.gamedetecthack = 3 + !strcmp(fmt, "Game is %s built on %s.\n");
#endif

    va_start(argptr, fmt);
    Q_vsnprintf(msg, sizeof(msg), fmt, argptr);
    va_end(argptr);

    Con_SkipNotify(true);
    Com_Printf("%s", msg);
    Con_SkipNotify(false);
}

/*
===============
PF_cprintf

Print to a single client if the level passes.
Archived in MVD stream.
===============
*/
static void PF_cprintf(edict_t *ent, int level, const char *fmt, ...)
{
    char        msg[MAX_STRING_CHARS];
    va_list     argptr;
    int         clientNum;
    size_t      len;
    client_t    *client;

    va_start(argptr, fmt);
    len = Q_vsnprintf(msg, sizeof(msg), fmt, argptr);
    va_end(argptr);

    if (len >= sizeof(msg)) {
        Com_DWPrintf("%s: overflow\n", __func__);
        return;
    }

    if (!ent) {
        Com_LPrintf(level == PRINT_CHAT ? PRINT_TALK : PRINT_ALL, "%s", msg);
        return;
    }

    clientNum = NUM_FOR_EDICT(ent) - 1;
    if (clientNum < 0 || clientNum >= svs.maxclients) {
        Com_DWPrintf("%s to a non-client %d\n", __func__, clientNum);
        return;
    }

    client = svs.client_pool + clientNum;
    if (client->state <= cs_zombie) {
        Com_DWPrintf("%s to a free/zombie client %d\n", __func__, clientNum);
        return;
    }

    MSG_WriteByte(svc_print);
    MSG_WriteByte(level);
    MSG_WriteData(msg, len + 1);

    if (level >= client->messagelevel) {
        SV_ClientAddMessage(client, MSG_RELIABLE);
    }

    SV_MvdUnicast(ent, clientNum, true);

    SZ_Clear(&msg_write);
}

/*
===============
PF_centerprintf

Centerprint to a single client.
Archived in MVD stream.
===============
*/
static void PF_centerprintf(edict_t *ent, const char *fmt, ...)
{
    char        msg[MAX_STRING_CHARS];
    va_list     argptr;
    int         n;
    size_t      len;

    if (!ent) {
        return;
    }

    n = NUM_FOR_EDICT(ent);
    if (n < 1 || n > svs.maxclients) {
        Com_DWPrintf("%s to a non-client %d\n", __func__, n - 1);
        return;
    }

    va_start(argptr, fmt);
    len = Q_vsnprintf(msg, sizeof(msg), fmt, argptr);
    va_end(argptr);

    if (len >= sizeof(msg)) {
        Com_DWPrintf("%s: overflow\n", __func__);
        return;
    }

    MSG_WriteByte(svc_centerprint);
    MSG_WriteData(msg, len + 1);

    PF_Unicast(ent, true);
}

/*
===============
PF_error

Abort the server with a game error
===============
*/
static q_noreturn void PF_error(const char *fmt, ...)
{
    char        msg[MAXERRORMSG];
    va_list     argptr;

    va_start(argptr, fmt);
    Q_vsnprintf(msg, sizeof(msg), fmt, argptr);
    va_end(argptr);

    Com_Error(ERR_DROP, "Game Error: %s", msg);
}

/*
=================
PF_setmodel

Also sets mins and maxs for inline bmodels
=================
*/
static void PF_setmodel(edict_t *ent, const char *name)
{
    if (!ent || !name)
        Com_Error(ERR_DROP, "PF_setmodel: NULL");

    ent->s.modelindex = PF_ModelIndex(name);

// if it is an inline model, get the size information for it
    if (name[0] == '*') {
        const mmodel_t *mod = CM_InlineModel(&sv.cm, name);
        VectorCopy(mod->mins, ent->mins);
        VectorCopy(mod->maxs, ent->maxs);
        PF_LinkEdict(ent);
    }
}

/*
===============
PF_configstring

If game is actively running, broadcasts configstring change.
Archived in MVD stream.
===============
*/
static void PF_configstring(int index, const char *val)
{
    size_t len, maxlen;
    client_t *client;
    char *dst;

    if (index < 0 || index >= svs.csr.end)
        Com_Error(ERR_DROP, "%s: bad index: %d", __func__, index);

    if (sv.state == ss_dead) {
        Com_DWPrintf("%s: not yet initialized\n", __func__);
        return;
    }

    if (!val)
        val = "";

    // error out entirely if it exceedes array bounds
    len = strlen(val);
    maxlen = (svs.csr.end - index) * MAX_QPATH;
    if (len >= maxlen) {
        Com_Error(ERR_DROP,
                  "%s: index %d overflowed: %zu > %zu",
                  __func__, index, len, maxlen - 1);
    }

    // print a warning and truncate everything else
    maxlen = Com_ConfigstringSize(&svs.csr, index);
    if (len >= maxlen) {
        Com_DWPrintf(
            "%s: index %d overflowed: %zu > %zu\n",
            __func__, index, len, maxlen - 1);
        len = maxlen - 1;
    }

    dst = sv.configstrings[index];
    if (!strncmp(dst, val, maxlen)) {
        return;
    }

    // change the string in sv
    memcpy(dst, val, len);
    dst[len] = 0;

    if (sv.state == ss_loading) {
        return;
    }

    SV_MvdConfigstring(index, val, len);

    // send the update to everyone
    MSG_WriteByte(svc_configstring);
    MSG_WriteShort(index);
    MSG_WriteData(val, len);
    MSG_WriteByte(0);

    FOR_EACH_CLIENT(client) {
        if (client->state < cs_primed) {
            continue;
        }
        SV_ClientAddMessage(client, MSG_RELIABLE);
    }

    SZ_Clear(&msg_write);
}

static const char *PF_GetConfigstring(int index)
{
    if (index < 0 || index >= svs.csr.end)
        Com_Error(ERR_DROP, "%s: bad index: %d", __func__, index);

    return sv.configstrings[index];
}

static void PF_WriteFloat(float f)
{
    Com_Error(ERR_DROP, "PF_WriteFloat not implemented");
}

static void PF_WritePos(const vec3_t pos)
{
    MSG_WritePos(pos, svs.csr.extended && IS_NEW_GAME_API);
}

static qboolean PF_inVIS(const vec3_t p1, const vec3_t p2, vis_t vis)
{
    const mleaf_t *leaf1, *leaf2;
    visrow_t mask;

    leaf1 = CM_PointLeaf(&sv.cm, p1);
    BSP_ClusterVis(sv.cm.cache, &mask, leaf1->cluster, vis & VIS_PHS);

    leaf2 = CM_PointLeaf(&sv.cm, p2);
    if (leaf2->cluster == -1)
        return false;
    if (!Q_IsBitSet(mask.b, leaf2->cluster))
        return false;
    if (vis & VIS_NOAREAS)
        return true;
    if (!CM_AreasConnected(&sv.cm, leaf1->area, leaf2->area))
        return false;       // a door blocks it
    return true;
}

/*
=================
PF_inPVS

Also checks portalareas so that doors block sight
=================
*/
static qboolean PF_inPVS(const vec3_t p1, const vec3_t p2)
{
    return PF_inVIS(p1, p2, VIS_PVS);
}

/*
=================
PF_inPHS

Also checks portalareas so that doors block sound
=================
*/
static qboolean PF_inPHS(const vec3_t p1, const vec3_t p2)
{
    return PF_inVIS(p1, p2, VIS_PHS);
}

/*
==================
SV_StartSound

Each entity can have eight independent sound sources, like voice,
weapon, feet, etc.

If channel & 8, the sound will be sent to everyone, not just
things in the PHS.

FIXME: if entity isn't in PHS, they must be forced to be sent or
have the origin explicitly sent.

Channel 0 is an auto-allocate channel, the others override anything
already running on that entity/channel pair.

An attenuation of 0 will play full volume everywhere in the level.
Larger attenuations will drop off.  (max 4 attenuation)

Timeofs can range from 0.0 to 0.1 to cause sounds to be started
later in the frame than they normally would.

If origin is NULL, the origin is determined from the entity origin
or the midpoint of the entity box for bmodels.
==================
*/
static void SV_StartSound(const vec3_t origin, edict_t *edict,
                          int channel, int soundindex, float volume,
                          float attenuation, float timeofs)
{
    int         i, ent, vol, att, ofs, flags, sendchan;
    vec3_t      origin_v;
    client_t    *client;
    visrow_t    mask;
    const mleaf_t       *leaf1, *leaf2;
    message_packet_t    *msg;
    bool        force_pos;

    if (!edict)
        Com_Error(ERR_DROP, "%s: edict = NULL", __func__);
    if (volume < 0 || volume > 1)
        Com_Error(ERR_DROP, "%s: volume = %f", __func__, volume);
    if (attenuation < 0 || attenuation > 4)
        Com_Error(ERR_DROP, "%s: attenuation = %f", __func__, attenuation);
    if (timeofs < 0 || timeofs > 0.255f)
        Com_Error(ERR_DROP, "%s: timeofs = %f", __func__, timeofs);
    if (soundindex < 0 || soundindex >= svs.csr.max_sounds)
        Com_Error(ERR_DROP, "%s: soundindex = %d", __func__, soundindex);

    vol = volume * 255;
    att = attenuation * 64;
    ofs = timeofs * 1000;

    // need to clip due to faulty range check above
    att = min(att, 255);

    ent = NUM_FOR_EDICT(edict);

    sendchan = (ent << 3) | (channel & 7);

    // always send the entity number for channel overrides
    flags = SND_ENT;
    if (vol != 255)
        flags |= SND_VOLUME;
    if (att != 64)
        flags |= SND_ATTENUATION;
    if (ofs)
        flags |= SND_OFFSET;
    if (soundindex > 255)
        flags |= SND_INDEX16;

    // send origin for invisible entities
    // the origin can also be explicitly set
    force_pos = (edict->svflags & SVF_NOCLIENT) || origin;

    // use the entity origin unless it is a bmodel or explicitly specified
    if (!origin) {
        if (edict->solid == SOLID_BSP) {
            VectorAvg(edict->mins, edict->maxs, origin_v);
            VectorAdd(origin_v, edict->s.origin, origin_v);
            origin = origin_v;
        } else {
            origin = edict->s.origin;
        }
    }

    // prepare multicast message
    MSG_WriteByte(svc_sound);
    MSG_WriteByte(flags | SND_POS);
    if (flags & SND_INDEX16)
        MSG_WriteShort(soundindex);
    else
        MSG_WriteByte(soundindex);

    if (flags & SND_VOLUME)
        MSG_WriteByte(vol);
    if (flags & SND_ATTENUATION)
        MSG_WriteByte(att);
    if (flags & SND_OFFSET)
        MSG_WriteByte(ofs);

    MSG_WriteShort(sendchan);
    PF_WritePos(origin);

    // if the sound doesn't attenuate, send it to everyone
    // (global radio chatter, voiceovers, etc)
    if (attenuation == ATTN_NONE)
        channel |= CHAN_NO_PHS_ADD;

    // multicast if force sending origin
    if (force_pos) {
        multicast_t to = MULTICAST_PHS;
        if (channel & CHAN_NO_PHS_ADD)
            to = MULTICAST_ALL;
        if (channel & CHAN_RELIABLE)
            to += MULTICAST_ALL_R;
        SV_Multicast(origin, to);
        return;
    }

    leaf1 = NULL;
    if (!(channel & CHAN_NO_PHS_ADD)) {
        leaf1 = CM_PointLeaf(&sv.cm, origin);
        BSP_ClusterVis(sv.cm.cache, &mask, leaf1->cluster, DVIS_PHS);
    }

    // decide per client if origin needs to be sent
    FOR_EACH_CLIENT(client) {
        // do not send sounds to connecting clients
        if (!CLIENT_ACTIVE(client)) {
            continue;
        }

        // PHS cull this sound
        if (!(channel & CHAN_NO_PHS_ADD)) {
            leaf2 = CM_PointLeaf(&sv.cm, client->edict->s.origin);
            if (!CM_AreasConnected(&sv.cm, leaf1->area, leaf2->area))
                continue;
            if (leaf2->cluster == -1)
                continue;
            if (!Q_IsBitSet(mask.b, leaf2->cluster))
                continue;
        }

        // reliable sounds will always have position explicitly set,
        // as no one guarantees reliables to be delivered in time
        if (channel & CHAN_RELIABLE) {
            SV_ClientAddMessage(client, MSG_RELIABLE);
            continue;
        }

        // default client doesn't know that bmodels have weird origins
        if (edict->solid == SOLID_BSP && client->protocol == PROTOCOL_VERSION_DEFAULT) {
            SV_ClientAddMessage(client, 0);
            continue;
        }

        if (LIST_EMPTY(&client->msg_free_list)) {
            Com_DWPrintf("%s to %s: out of message slots\n",
                         __func__, client->name);
            continue;
        }

        msg = LIST_FIRST(message_packet_t, &client->msg_free_list, entry);

        msg->cursize = SOUND_PACKET;
        msg->flags = flags;
        msg->index = soundindex;
        msg->volume = vol;
        msg->attenuation = att;
        msg->timeofs = ofs;
        msg->sendchan = sendchan;
        for (i = 0; i < 3; i++) {
            msg->pos[i] = COORD2SHORT(origin[i]);
        }

        List_Remove(&msg->entry);
        List_Append(&client->msg_unreliable_list, &msg->entry);
        client->msg_unreliable_bytes += msg_write.cursize;
    }

    // clear multicast buffer
    SZ_Clear(&msg_write);

    SV_MvdStartSound(ent, channel, flags, soundindex, vol, att, ofs);
}

static void PF_StartSound(edict_t *entity, int channel,
                          int soundindex, float volume,
                          float attenuation, float timeofs)
{
    if (!entity)
        return;
    SV_StartSound(NULL, entity, channel, soundindex, volume, attenuation, timeofs);
}

// TODO: support origin/entity/volume/attenuation/timeofs
static void PF_LocalSound(edict_t *target, const vec3_t origin,
                          edict_t *entity, int channel,
                          int soundindex, float volume,
                          float attenuation, float timeofs)
{
    int entnum = NUM_FOR_EDICT(target);
    int sendchan = (entnum << 3) | (channel & 7);
    int flags = SND_ENT;

    if (svs.csr.extended && soundindex > 255)
        flags |= SND_INDEX16;

    MSG_WriteByte(svc_sound);
    MSG_WriteByte(flags);
    if (flags & SND_INDEX16)
        MSG_WriteShort(soundindex);
    else
        MSG_WriteByte(soundindex);
    MSG_WriteShort(sendchan);

    PF_Unicast(target, !!(channel & CHAN_RELIABLE));
}

void PF_Pmove(void *pm)
{
    const pmoveParams_t *pmp = sv_client ? &sv_client->pmp : &svs.pmp;

    if (IS_NEW_GAME_API)
        PmoveNew(pm, pmp);
    else
        PmoveOld(pm, pmp);
}

static cvar_t *PF_cvar(const char *name, const char *value, int flags)
{
    if (flags & CVAR_EXTENDED_MASK) {
        Com_WPrintf("Game attempted to set extended flags on '%s', masked out.\n", name);
        flags &= ~CVAR_EXTENDED_MASK;
    }

    return Cvar_Get(name, value, flags | CVAR_GAME);
}

/* Q2PRO-X 1.6 Final HF1: a listen server's game module sets cvars in the
 * player's own client.  "Servers cannot control sound" covers it: the sound
 * owner refuses what a server could not set either. */
static bool PF_SoundLocked(const char *name)
{
#if USE_CLIENT
    if (!COM_DEDICATED) {
        cvar_t *var = Cvar_FindVar(name);
        return CL_SoundCvarRejects(name, var ? var->flags : 0, FROM_STUFFTEXT);
    }
#endif
    (void)name;
    return false;
}

/* Round 4 (Codex review B2): command text a listen server's module stores in
 * the player's client (cl_beginmapcmd, nextserver, ...) is server text: it is
 * recorded with the server's authority, so it runs as remote text and is
 * never exported as the player's configuration. */
static bool PF_ModuleCommandText(const char *name)
{
#if USE_CLIENT
    return !COM_DEDICATED && Cvar_IsCommandTextName(name);
#else
    (void)name;
    return false;
#endif
}

/* Round 5: the listen server's game module is the server too. */
static bool PF_PlayerOnly(const char *name)
{
#if USE_CLIENT
    return !COM_DEDICATED && Cvar_PlayerOnlyName(name);
#else
    (void)name;
    return false;
#endif
}

static cvar_t *PF_cvar_set(const char *name, const char *value)
{
    if (PF_SoundLocked(name) || PF_PlayerOnly(name))
        return Cvar_FindVar(name);
    if (PF_ModuleCommandText(name))
        return Cvar_SetEx(name, value, FROM_STUFFTEXT);
    return Cvar_UserSet(name, value);
}

static cvar_t *PF_cvar_forceset(const char *name, const char *value)
{
    if (PF_SoundLocked(name) || PF_PlayerOnly(name))
        return Cvar_FindVar(name);
    if (PF_ModuleCommandText(name))
        return Cvar_SetEx(name, value, FROM_STUFFTEXT);
    return Cvar_Set(name, value);
}

static void PF_AddCommandString(const char *string)
{
#if USE_CLIENT
    if (!strcmp(string, "menu_loadgame\n"))
        string = "pushmenu loadgame\n";
    /* Q2PRO-X 1.6 Final HF1: the game module of a listen server is server
     * text inside the player's client: it keeps a remote origin there, so
     * "Servers cannot control sound" covers a mod as well. */
    if (!COM_DEDICATED) {
        Cbuf_AddTextFrom(&cmd_buffer, string, CMD_ORIGIN_REMOTE);
        return;
    }
#endif
    Cbuf_AddText(&cmd_buffer, string);
}

static void PF_SetAreaPortalState(int portalnum, qboolean open)
{
    CM_SetAreaPortalState(&sv.cm, portalnum, open);
}

static qboolean PF_AreasConnected(int area1, int area2)
{
    return CM_AreasConnected(&sv.cm, area1, area2);
}

static void *PF_TagMalloc(unsigned size, unsigned tag)
{
    if (tag > UINT16_MAX - TAG_MAX) {
        Com_Error(ERR_DROP, "%s: bad tag", __func__);
    }
    return Z_TagMallocz(size, tag + TAG_MAX);
}

static void PF_FreeTags(unsigned tag)
{
    if (tag > UINT16_MAX - TAG_MAX) {
        Com_Error(ERR_DROP, "%s: bad tag", __func__);
    }
    Z_FreeTags(tag + TAG_MAX);
}

static int PF_LoadFile(const char *path, void **buffer, unsigned flags, unsigned tag)
{
    if (tag > UINT16_MAX - TAG_MAX) {
        Com_Error(ERR_DROP, "%s: bad tag", __func__);
    }
    return FS_LoadFileEx(path, buffer, flags, tag + TAG_MAX);
}

static void *PF_TagRealloc(void *ptr, size_t size)
{
    if (!ptr && size) {
        Com_Error(ERR_DROP, "%s: untagged allocation not allowed", __func__);
    }
    return Z_Realloc(ptr, size);
}

//==============================================

static const game_import_t game_import = {
    .multicast = SV_Multicast,
    .unicast = PF_Unicast,
    .bprintf = PF_bprintf,
    .dprintf = PF_dprintf,
    .cprintf = PF_cprintf,
    .centerprintf = PF_centerprintf,
    .error = PF_error,

    .linkentity = PF_LinkEdict,
    .unlinkentity = PF_UnlinkEdict,
    .BoxEdicts = SV_AreaEdicts,
    .trace = SV_Trace,
    .pointcontents = SV_PointContents,
    .setmodel = PF_setmodel,
    .inPVS = PF_inPVS,
    .inPHS = PF_inPHS,
    .Pmove = PF_Pmove,

    .modelindex = PF_ModelIndex,
    .soundindex = PF_SoundIndex,
    .imageindex = PF_ImageIndex,

    .configstring = PF_configstring,
    .sound = PF_StartSound,
    .positioned_sound = SV_StartSound,

    .WriteChar = MSG_WriteChar,
    .WriteByte = MSG_WriteByte,
    .WriteShort = MSG_WriteShort,
    .WriteLong = MSG_WriteLong,
    .WriteFloat = PF_WriteFloat,
    .WriteString = MSG_WriteString,
    .WritePosition = PF_WritePos,
    .WriteDir = MSG_WriteDir,
    .WriteAngle = MSG_WriteAngle,

    .TagMalloc = PF_TagMalloc,
    .TagFree = Z_Free,
    .FreeTags = PF_FreeTags,

    .cvar = PF_cvar,
    .cvar_set = PF_cvar_set,
    .cvar_forceset = PF_cvar_forceset,

    .argc = Cmd_Argc,
    .argv = Cmd_Argv,
    .args = Cmd_RawArgs,
    .AddCommandString = PF_AddCommandString,

    .DebugGraph = SCR_DebugGraph,
    .SetAreaPortalState = PF_SetAreaPortalState,
    .AreasConnected = PF_AreasConnected,
};

static const filesystem_api_v1_t filesystem_api_v1 = {
    .OpenFile = FS_OpenFile,
    .CloseFile = FS_CloseFile,
    .LoadFile = PF_LoadFile,

    .ReadFile = FS_Read,
    .WriteFile = FS_Write,
    .FlushFile = FS_Flush,
    .TellFile = FS_Tell,
    .SeekFile = FS_Seek,
    .ReadLine = FS_ReadLine,

    .ListFiles = FS_ListFiles,
    .FreeFileList = FS_FreeList,

    .ErrorString = Q_ErrorString,
};

#if USE_REF && USE_DEBUG
static const debug_draw_api_v1_t debug_draw_api_v1 = {
    .ClearDebugLines = R_ClearDebugLines,
    .AddDebugLine = R_AddDebugLine,
    .AddDebugPoint = R_AddDebugPoint,
    .AddDebugAxis = R_AddDebugAxis,
    .AddDebugBounds = R_AddDebugBounds,
    .AddDebugSphere = R_AddDebugSphere,
    .AddDebugCircle = R_AddDebugCircle,
    .AddDebugCylinder = R_AddDebugCylinder,
    .AddDebugArrow = R_AddDebugArrow,
    .AddDebugCurveArrow = R_AddDebugCurveArrow,
    .AddDebugText = R_AddDebugText,
};
#endif

/* ------------------------------------------------------------------------- *
 * Q2PRO-X 1.5 — private local-SP Snake combat extension.
 *
 * `gameext.h` sanctions exactly this: "Only upstream Q2PRO engine may define
 * new extended API versions.  Mods should never do this on their own, but may
 * implement private extensions obtainable via GetExtension()."  So the channel
 * is NOT a console command: it cannot be reached from a demo, from a network
 * stufftext, or from a remote server, and `cl_ignore_stufftext` has no bearing
 * on it.  The whole extension is refused on a dedicated server.
 * ------------------------------------------------------------------------- */

#if USE_CLIENT
static bool PF_Q2PX_SnakeSetSession(bool active)
{
    return SV_Q2PX_SnakeCombat_SetSession(active);
}

static bool PF_Q2PX_SnakeOutcome(const void *record, unsigned size)
{
#if USE_CLIENT
    /* Only the loopback client of the very session the engine latched, and
     * only a record of exactly the expected size and magic.  Everything else
     * is dropped without touching client state. */
    if (!record || size != sizeof(q2px_snake_outcome_t))
        return false;
    if (!SV_Q2PX_SnakeCombat_SessionActive())
        return false;
    const q2px_snake_outcome_t *out = record;
    if (out->magic != Q2PX_SNAKE_OUTCOME_MAGIC)
        return false;
    return CL_Q2PX_SnakeCombat_Outcome(out);
#else
    (void)record; (void)size;
    return false;
#endif
}

static unsigned PF_Q2PX_SnakeMicros(void)
{
    return Sys_Microseconds();
}

static void PF_Q2PX_SnakeInterest(const float (*points)[3], int count)
{
#if USE_CLIENT
    /* A candidate-selection hint only.  Refused unless the engine itself still
     * holds the latched local-SP session, so a foreign game DLL cannot steer
     * the renderer's subset. */
    if (!SV_Q2PX_SnakeCombat_SessionActive()) {
        CL_Q2PX_SnakeCombat_Interest(NULL, 0);
        return;
    }
    if (count < 0)
        count = 0;
    if (count > Q2PX_SNAKE_INTEREST_MAX)
        count = Q2PX_SNAKE_INTEREST_MAX;
    CL_Q2PX_SnakeCombat_Interest(points, points ? count : 0);
#else
    (void)points; (void)count;
#endif
}

static const q2px_snake_combat_api_v1_t q2px_snake_combat_api_v1 = {
    .set_session = PF_Q2PX_SnakeSetSession,
    .outcome     = PF_Q2PX_SnakeOutcome,
    .micros      = PF_Q2PX_SnakeMicros,
    .interest    = PF_Q2PX_SnakeInterest,
};
#endif  /* USE_CLIENT: no local client on a dedicated server, so the
         * private extension does not exist there at all. */

#include "shared/q2px_bot_host.h"
extern const q2px_bot_host_v1_t sv_bot_host_v1;
extern const q2px_bot_pmove_v1_t sv_bot_pmove_v1;

static void *PF_GetExtension(const char *name)
{
    if (!name)
        return NULL;

    if (!strcmp(name, Q2PX_BOT_HOST_V1))
        return (void *)&sv_bot_host_v1;

    if (!strcmp(name, Q2PX_BOT_PMOVE_V1) && !IS_NEW_GAME_API)
        return (void *)&sv_bot_pmove_v1;

    if (!strcmp(name, FILESYSTEM_API_V1))
        return (void *)&filesystem_api_v1;

#if USE_CLIENT
    if (!strcmp(name, Q2PX_SNAKE_COMBAT_API_V2) && !dedicated->integer)
        return (void *)&q2px_snake_combat_api_v1;
#endif

#if USE_REF && USE_DEBUG
    if (!strcmp(name, DEBUG_DRAW_API_V1) && !dedicated->integer)
        return (void *)&debug_draw_api_v1;
#endif

    return NULL;
}

static const game_import_ex_t game_import_ex = {
    .apiversion = GAME_API_VERSION_EX,
    .structsize = sizeof(game_import_ex),

    .local_sound = PF_LocalSound,
    .get_configstring = PF_GetConfigstring,
    .clip = SV_Clip,
    .inVIS = PF_inVIS,

    .GetExtension = PF_GetExtension,
    .TagRealloc = PF_TagRealloc,
};

static void *game_library;

/*
===============
SV_ShutdownGameProgs

Called when either the entire server is being killed, or
it is changing to a different game directory.
===============
*/
void SV_ShutdownGameProgs(void)
{
    /* A game-DLL switch invalidates the Snake combat session on BOTH sides.
     * Dropping the engine latch first means the very next trace behaves as if
     * the feature had never existed, even if the module forgot to withdraw. */
    SV_Q2PX_SnakeCombat_ClearSession();
    gex = NULL;
    if (ge) {
        ge->Shutdown();
        ge = NULL;
    }
#ifdef _WIN64
    /* Tear down the 32-bit bridge helper + proxy edicts (no-op if not bridged).
     * Done after ge->Shutdown() so the mod's own Shutdown ran in the helper. */
    SV_Game32Bridge_Shutdown();
#endif
    if (game_library) {
        Sys_FreeLibrary(game_library);
        game_library = NULL;
    }
    Cvar_Set("g_features", "0");
    Cvar_Set("q2prox_game_dll_active", "0");

    Z_LeakTest(TAG_FREE);
}

static void *SV_LoadGameLibraryFrom(const char *path)
{
    void *entry;

    entry = Sys_LoadLibrary(path, "GetGameAPI", &game_library);
    if (!entry)
        Com_EPrintf("Failed to load game library: %s\n", Com_GetLastError());
    else
        Com_Printf("Loaded game library from %s\n", path);

    return entry;
}

static void *SV_LoadGameLibrary(const char *libdir, const char *gamedir)
{
    char path[MAX_OSPATH];

    /* Q2PRO-X 2026-05-17 — prefer a Q2PRO-X-flavoured game DLL deployed
     * to `<libdir>/<gamedir>/q2pro-x/game<cpu>.<lib>` over the stock
     * DLL at `<libdir>/<gamedir>/game<cpu>.<lib>`.  This keeps the
     * user's existing stock / Q2PRO-mainline game DLL untouched at
     * the standard path; our Q2PRO-X build with SP mutator hooks
     * (and any future P2/P3 game-side changes) ships under the
     * `q2pro-x/` subdir, same convention as menu / cfg / cvar info
     * assets.  Falls back transparently when the subdir DLL is
     * absent — release archives that don't bundle the Q2PRO-X game
     * DLL keep loading the user's stock one. */
    if (Q_concat(path, sizeof(path), libdir,
                 PATH_SEP_STRING, gamedir, PATH_SEP_STRING,
                 "q2pro-x", PATH_SEP_STRING,
                 "game" CPUSTRING LIBSUFFIX) < sizeof(path)
     && os_access(path, X_OK) == 0) {
        return SV_LoadGameLibraryFrom(path);
    }

    if (Q_concat(path, sizeof(path), libdir,
                 PATH_SEP_STRING, gamedir, PATH_SEP_STRING,
                 "game" CPUSTRING LIBSUFFIX) >= sizeof(path)) {
        Com_EPrintf("Game library path length exceeded\n");
        return NULL;
    }

    if (os_access(path, X_OK)) {
        Com_Printf("Can't access %s: %s\n", path, strerror(errno));
        return NULL;
    }

    return SV_LoadGameLibraryFrom(path);
}

#ifdef _WIN64
/* ====================================================================
 * Q2PRO-X 2026-06-22 — Win64 fallback bridge for legacy 32-bit game DLLs.
 *
 * Phase 0 (this commit): detection + diagnostics + cvars only.  A 64-bit
 * process cannot LoadLibrary a 32-bit `gamex86.dll`; running such a mod needs a
 * separate x86 helper process + IPC bridge (Phases 1-4).  P0 detects the legacy
 * DLL after the native search fails and reports it; the bridge itself lands in a
 * later phase.  The native 64-bit path (incl. baseq2 / `q2pro-x/gamex86_64.dll`)
 * is untouched — this code only runs when NO native DLL was found.
 * ==================================================================== */
static cvar_t *sys_game32_bridge;
static cvar_t *sys_game32_bridge_debug;
static cvar_t *sys_game32_bridge_timeout_ms;

static void SV_Game32_RegisterCvars_(void)
{
    if (!sys_game32_bridge)
        sys_game32_bridge = Cvar_Get("sys_game32_bridge", "1", 0);
    if (!sys_game32_bridge_debug)
        sys_game32_bridge_debug = Cvar_Get("sys_game32_bridge_debug", "0", 0);
    if (!sys_game32_bridge_timeout_ms)
        sys_game32_bridge_timeout_ms = Cvar_Get("sys_game32_bridge_timeout_ms", "5000", 0);
}

/* Find a legacy 32-bit `gamex86.dll` for <gamedir> under <libdir> (the
 * `q2pro-x/` subdir first, then the gamedir root), mirroring the native search
 * order.  Fills out_path and returns true when a file exists; does not inspect
 * the PE header (caller does via Sys_GetPEMachine). */
static bool SV_FindGame32Dll_(const char *libdir, const char *gamedir,
                              char *out_path, size_t out_size)
{
    if (Q_concat(out_path, out_size, libdir, PATH_SEP_STRING, gamedir,
                 PATH_SEP_STRING, "q2pro-x", PATH_SEP_STRING,
                 "gamex86" LIBSUFFIX) < out_size
     && os_access(out_path, X_OK) == 0)
        return true;

    if (Q_concat(out_path, out_size, libdir, PATH_SEP_STRING, gamedir,
                 PATH_SEP_STRING, "gamex86" LIBSUFFIX) < out_size
     && os_access(out_path, X_OK) == 0)
        return true;

    return false;
}

/* Try the Win64 legacy 32-bit fallback for ONE gamedir, called only after that
 * gamedir's native 64-bit search returned NULL — and, for a mod, BEFORE the
 * baseq2 native fallback, so a mod that ships only gamex86.dll bridges its own
 * game instead of silently running baseq2's game DLL under the mod's gamedir.
 * Returns the proxy game_export_t* on success (the helper is now running the
 * mod), or NULL so the caller continues its normal search/error path. */
static game_export_t *SV_TryLoadGame32Bridge_(const char *gamedir)
{
    SV_Game32_RegisterCvars_();

    char path[MAX_OSPATH];
    bool found = false;

    if (sys_homedir->string[0])
        found = SV_FindGame32Dll_(sys_homedir->string, gamedir, path, sizeof(path));
    if (!found)
        found = SV_FindGame32Dll_(sys_libdir->string, gamedir, path, sizeof(path));
    if (!found)
        return NULL;

    unsigned machine = Sys_GetPEMachine(path);

    Com_Printf("No native 64-bit game DLL found for \"%s\".\n",
               gamedir[0] ? gamedir : BASEGAME);
    Com_Printf("Found legacy 32-bit game DLL: %s (PE machine 0x%04X)\n",
               path, machine);

    if (machine != SYS_PE_MACHINE_I386) {
        Com_Printf("That image is not 32-bit x86 (expected 0x%04X); not bridging.\n",
                   SYS_PE_MACHINE_I386);
        return NULL;
    }
    if (!sys_game32_bridge->integer) {
        Com_Printf("sys_game32_bridge is 0 — 32-bit fallback disabled. "
                   "Set sys_game32_bridge 1 to enable the bridge.\n");
        return NULL;
    }

    /* Spawn q2pro-x-bridge32.exe (x86), keep it alive, and get a proxy
     * game_export_t.  The helper's import table captured `game_import` via the
     * bridge; the proxy edict array is allocated inside the returned ge->Init()
     * which the server calls right after this returns. */
    Com_Printf("Starting Q2PRO-X game32 bridge...\n");
    return (game_export_t *)SV_Game32Bridge_Load(&game_import, &svs.pmp, (int)sizeof(svs.pmp),
               path, sys_game32_bridge_timeout_ms->integer,
               sys_game32_bridge_debug->integer);
}
#endif  // _WIN64

/*
===============
SV_InitGameProgs

Init the game subsystem for a new map
===============
*/
void SV_InitGameProgs(void)
{
    game_import_t   import;
    game_entry_t    entry = NULL;
    game_export_t  *bridge_ge = NULL;   /* non-NULL when a 32-bit DLL is bridged (Win64) */

    // unload anything we have now
    SV_ShutdownGameProgs();

    // for debugging or `proxy' mods
    if (sys_forcegamelib->string[0])
        entry = SV_LoadGameLibraryFrom(sys_forcegamelib->string);

    // try game first (native 64-bit)
    if (!entry && fs_game->string[0]) {
        if (sys_homedir->string[0])
            entry = SV_LoadGameLibrary(sys_homedir->string, fs_game->string);
        if (!entry)
            entry = SV_LoadGameLibrary(sys_libdir->string, fs_game->string);
    }

#ifdef _WIN64
    /* Q2PRO-X 2026-06-22 — Win64 legacy 32-bit fallback for the MOD, tried after
     * the mod's native 64-bit search fails but BEFORE the baseq2 native fallback
     * below.  Otherwise a mod that ships only gamex86.dll would silently load
     * baseq2's native game DLL under the mod's gamedir (the wrong game).  Native
     * 64-bit mods + baseq2 (q2pro-x/gamex86_64.dll) are unaffected — this only
     * runs when the mod has no native 64-bit DLL.  P1 proves the handshake and
     * returns without an `entry` (the persistent bridge lands in a later phase). */
    if (!entry && fs_game->string[0])
        bridge_ge = SV_TryLoadGame32Bridge_(fs_game->string);
#endif

    // then try baseq2 (native 64-bit) — skip if the mod was already bridged
    if (!entry && !bridge_ge) {
        if (sys_homedir->string[0])
            entry = SV_LoadGameLibrary(sys_homedir->string, BASEGAME);
        if (!entry)
            entry = SV_LoadGameLibrary(sys_libdir->string, BASEGAME);
    }

#ifdef _WIN64
    /* baseq2 32-bit fallback (only if baseq2 itself had no native 64-bit DLL —
     * not the case for a normal Q2PRO-X install, which ships q2pro-x/gamex86_64.dll). */
    if (!entry && !bridge_ge)
        bridge_ge = SV_TryLoadGame32Bridge_(BASEGAME);
#endif

    // all paths failed
    if (!entry && !bridge_ge)
        Com_Error(ERR_DROP, "Failed to load game library");

    if (bridge_ge) {
        // 32-bit game running in the helper process.  The bridge already
        // captured the engine import table; there is no native entry() and no
        // GetGameAPIEx for a bridged legacy DLL (gex stays NULL per the TZ).
        ge = bridge_ge;
        gex = NULL;
    } else {
        // load a new game dll
        import = game_import;
        ge = entry(&import);
        if (!ge)
            Com_Error(ERR_DROP, "Game library returned NULL exports");
    }

    Com_DPrintf("Game API version: %d\n", ge->apiversion);

    if (ge->apiversion != GAME_API_VERSION_OLD && ge->apiversion != GAME_API_VERSION_NEW) {
        Com_Error(ERR_DROP, "Game library is version %d, expected %d or %d",
                  ge->apiversion, GAME_API_VERSION_OLD, GAME_API_VERSION_NEW);
    }

    // get extended api if present (native DLLs only)
    if (!bridge_ge) {
        game_entry_ex_t entry_ex = Sys_GetProcAddress(game_library, "GetGameAPIEx");
        if (entry_ex) {
            gex = entry_ex(&game_import_ex);
            if (gex && gex->apiversion >= GAME_API_VERSION_EX_MINIMUM)
                Com_DPrintf("Game supports Q2PRO extended API version %d.\n", gex->apiversion);
            else
                gex = NULL;
        }
    }

    // initialize
    ge->Init();

    if (g_features->integer & GMF_PROTOCOL_EXTENSIONS) {
        Com_Printf("Game supports Q2PRO protocol extensions.\n");
        svs.csr = cs_remap_new;
    }

    // sanitize maxclients
    if (sv_maxclients->integer != svs.maxclients || sv_maxclients->value != svs.maxclients) {
        Com_Error(ERR_DROP, "Game library corrupted maxclients value");
    }

    // sanitize edict_size
    unsigned min_size = svs.csr.extended ? sizeof(edict_t) : offsetof(edict_t, x);
    unsigned max_size = INT_MAX / svs.csr.max_edicts;

    if (ge->edict_size < min_size || ge->edict_size > max_size || ge->edict_size % q_alignof(edict_t)) {
        Com_Error(ERR_DROP, "Game library returned bad size of edict_t");
    }

    // sanitize max_edicts
    if (ge->max_edicts <= svs.maxclients || ge->max_edicts > svs.csr.max_edicts) {
        Com_Error(ERR_DROP, "Game library returned bad number of max_edicts");
    }
}
