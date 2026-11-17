/*
Copyright (C) 2003-2006 Andrey Nazarov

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

//
// cl_demo.c - demo recording and playback
//

#include "client.h"
#include "common/demo_path.h"
#include "demo_playlist.h"

static byte     demo_buffer[MAX_MSGLEN];

static cvar_t   *cl_demosnaps;
static cvar_t   *cl_demomsglen;
static cvar_t   *cl_demowait;
static cvar_t   *cl_demosuspendtoggle;

// =========================================================================

/*
====================
CL_WriteDemoMessage

Dumps the current demo message, prefixed by the length.
Stops demo recording and returns false on write error.
====================
*/
bool CL_WriteDemoMessage(sizebuf_t *buf)
{
    uint32_t msglen;
    int ret;

    if (buf->overflowed) {
        SZ_Clear(buf);
        Com_WPrintf("Demo message overflowed (should never happen).\n");
        return true;
    }

    if (!buf->cursize)
        return true;

    msglen = LittleLong(buf->cursize);
    ret = FS_Write(&msglen, 4, cls.demo.recording);
    if (ret != 4)
        goto fail;
    ret = FS_Write(buf->data, buf->cursize, cls.demo.recording);
    if (ret != buf->cursize)
        goto fail;

    Com_DDPrintf("%s: wrote %u bytes\n", __func__, buf->cursize);

    SZ_Clear(buf);
    return true;

fail:
    SZ_Clear(buf);
    Com_EPrintf("Couldn't write demo: %s\n", Q_ErrorString(ret));
    CL_Stop_f();
    return false;
}

void CL_PackEntity(entity_packed_t *out, const centity_state_t *in)
{
    MSG_PackEntity(out, &in->s, cl.csr.extended ? &in->x : NULL);

    // repack solid 32 to 16
    if (!cl.csr.extended && cl.esFlags & MSG_ES_LONGSOLID && in->solid && in->solid != PACKED_BSP) {
        vec3_t mins, maxs;
        MSG_UnpackSolid32_Ver1(in->solid, mins, maxs);
        out->solid = MSG_PackSolid16(mins, maxs);
    }
}

// writes a delta update of an entity_state_t list to the message.
static void emit_packet_entities(const server_frame_t *from, const server_frame_t *to)
{
    entity_packed_t oldpack, newpack;
    centity_state_t *oldent, *newent;
    int     oldindex, newindex;
    int     oldnum, newnum;
    int     i, from_num_entities;

    if (!from)
        from_num_entities = 0;
    else
        from_num_entities = from->numEntities;

    newindex = 0;
    oldindex = 0;
    oldent = newent = NULL;
    while (newindex < to->numEntities || oldindex < from_num_entities) {
        if (newindex >= to->numEntities) {
            newnum = MAX_EDICTS;
        } else {
            i = (to->firstEntity + newindex) & PARSE_ENTITIES_MASK;
            newent = &cl.entityStates[i];
            newnum = newent->number;
        }

        if (oldindex >= from_num_entities) {
            oldnum = MAX_EDICTS;
        } else {
            i = (from->firstEntity + oldindex) & PARSE_ENTITIES_MASK;
            oldent = &cl.entityStates[i];
            oldnum = oldent->number;
        }

        if (newnum == oldnum) {
            // Delta update from old position. Because the force param is false,
            // this will not result in any bytes being emitted if the entity has
            // not changed at all. Note that players are always 'newentities',
            // this updates their old_origin always and prevents warping in case
            // of packet loss.
            msgEsFlags_t flags = cls.demo.esFlags;
            if (newent->number <= cl.maxclients)
                flags |= MSG_ES_NEWENTITY;
            CL_PackEntity(&oldpack, oldent);
            CL_PackEntity(&newpack, newent);
            MSG_WriteDeltaEntity(&oldpack, &newpack, flags);
            oldindex++;
            newindex++;
            continue;
        }

        if (newnum < oldnum) {
            // this is a new entity, send it from the baseline
            CL_PackEntity(&oldpack, &cl.baselines[newnum]);
            CL_PackEntity(&newpack, newent);
            MSG_WriteDeltaEntity(&oldpack, &newpack, cls.demo.esFlags | MSG_ES_FORCE | MSG_ES_NEWENTITY);
            newindex++;
            continue;
        }

        if (newnum > oldnum) {
            // the old entity isn't present in the new message
            CL_PackEntity(&oldpack, oldent);
            MSG_WriteDeltaEntity(&oldpack, NULL, MSG_ES_FORCE);
            oldindex++;
            continue;
        }
    }

    MSG_WriteShort(0);      // end of packetentities
}

static void emit_delta_frame(const server_frame_t *from, const server_frame_t *to,
                             int fromnum, int tonum)
{
    player_packed_t oldpack, newpack;

    MSG_WriteByte(svc_frame);
    MSG_WriteLong(tonum);
    MSG_WriteLong(fromnum); // what we are delta'ing from
    if (cls.serverProtocol != PROTOCOL_VERSION_OLD)
        MSG_WriteByte(cl.suppress_count);   // rate dropped packets

    // send over the areabits
    MSG_WriteByte(to->areabytes);
    MSG_WriteData(to->areabits, to->areabytes);

    // delta encode the playerstate
    MSG_WriteByte(svc_playerinfo);
    MSG_PackPlayerNew(&newpack, &to->ps);
    if (from) {
        MSG_PackPlayerNew(&oldpack, &from->ps);
        MSG_WriteDeltaPlayerstate_Default(&oldpack, &newpack, cls.demo.psFlags);
    } else {
        MSG_WriteDeltaPlayerstate_Default(NULL, &newpack, cls.demo.psFlags);
    }

    // delta encode the entities
    MSG_WriteByte(svc_packetentities);
    emit_packet_entities(from, to);
}

// frames_written counter starts at 0, but we add 1 to every frame number
// because frame 0 can't be used due to protocol limitation (hack).
#define FRAME_PRE   (cls.demo.frames_written)
#define FRAME_CUR   (cls.demo.frames_written + 1)

/*
====================
CL_EmitDemoFrame

Writes delta from the last frame we got to the current frame.
====================
*/
void CL_EmitDemoFrame(void)
{
    server_frame_t  *oldframe;
    int             lastframe;

    if (!cl.frame.valid)
        return;

    // the first frame is delta uncompressed
    if (cls.demo.last_server_frame == -1) {
        oldframe = NULL;
        lastframe = -1;
    } else {
        oldframe = &cl.frames[cls.demo.last_server_frame & UPDATE_MASK];
        lastframe = FRAME_PRE;
        if (oldframe->number != cls.demo.last_server_frame || !oldframe->valid ||
            cl.numEntityStates - oldframe->firstEntity > MAX_PARSE_ENTITIES) {
            oldframe = NULL;
            lastframe = -1;
        }
    }

    // emit and flush frame
    emit_delta_frame(oldframe, &cl.frame, lastframe, FRAME_CUR);

    /* Q2PRO-X Beta12.1: messages of several variable-rate packets may already
     * fill the block; write them as their own block so the frame still fits. */
    if (!msg_write.overflowed && cls.demo.buffer.cursize &&
        cls.demo.buffer.cursize + msg_write.cursize > cls.demo.buffer.maxsize &&
        (!CL_WriteDemoMessage(&cls.demo.buffer) || !cls.demo.recording)) {
        SZ_Clear(&msg_write);
        return;
    }

    if (msg_write.overflowed) {
        Com_WPrintf("%s: message buffer overflowed\n", __func__);
    } else if (cls.demo.buffer.cursize + msg_write.cursize > cls.demo.buffer.maxsize) {
        Com_DPrintf("Demo frame overflowed (%u + %u > %u)\n",
                    cls.demo.buffer.cursize, msg_write.cursize, cls.demo.buffer.maxsize);
        cls.demo.frames_dropped++;

        // warn the user if drop rate is too high
        if (cls.demo.frames_written < 10 && !(cls.demo.frames_dropped % 50)) {
            Com_WPrintf("Too many demo frames don't fit into %u bytes!\n", cls.demo.buffer.maxsize);
            if (cls.demo.frames_dropped == 50)
                Com_WPrintf("Try to increase 'cl_demomsglen' value and restart recording.\n");
        }
    } else {
        SZ_Write(&cls.demo.buffer, msg_write.data, msg_write.cursize);
        cls.demo.last_server_frame = cl.frame.number;
        cls.demo.frames_written++;
    }

    SZ_Clear(&msg_write);
}

static size_t format_demo_size(char *buffer, size_t size)
{
    return Com_FormatSizeLong(buffer, size, FS_Tell(cls.demo.recording));
}

static size_t format_demo_status(char *buffer, size_t size)
{
    size_t len = format_demo_size(buffer, size);
    int min, sec, frames = cls.demo.frames_written;

    sec = frames / BASE_FRAMERATE; frames %= BASE_FRAMERATE;
    min = sec / 60; sec %= 60;

    len += Q_scnprintf(buffer + len, size - len, ", %d:%02d.%d",
                       min, sec, frames);

    if (cls.demo.frames_dropped) {
        len += Q_scnprintf(buffer + len, size - len, ", %d frame%s dropped",
                           cls.demo.frames_dropped,
                           cls.demo.frames_dropped == 1 ? "" : "s");
    }

    if (cls.demo.others_dropped) {
        len += Q_scnprintf(buffer + len, size - len, ", %d message%s dropped",
                           cls.demo.others_dropped,
                           cls.demo.others_dropped == 1 ? "" : "s");
    }

    return len;
}

/*
====================
CL_Stop_f

stop recording a demo
====================
*/
void CL_Stop_f(void)
{
    uint32_t msglen;
    char buffer[MAX_QPATH];

    if (!cls.demo.recording) {
        Com_Printf("Not recording a demo.\n");
        return;
    }

// finish up
    msglen = (uint32_t)-1;
    FS_Write(&msglen, 4, cls.demo.recording);

    format_demo_size(buffer, sizeof(buffer));

// close demofile
    FS_CloseFile(cls.demo.recording);
    cls.demo.recording = 0;
    cls.demo.paused = false;
    cls.demo.frames_written = 0;
    cls.demo.frames_dropped = 0;
    cls.demo.others_dropped = 0;

// print some statistics
    Com_Printf("Stopped demo (%s).\n", buffer);

// tell the server we finished recording
    CL_UpdateRecordingSetting();
}

static const cmd_option_t o_record[] = {
    { "h", "help", "display this message" },
    { "z", "compress", "compress demo with gzip" },
    { "e", "extended", "use extended packet size" },
    { "s", "standard", "use standard packet size" },
    { NULL }
};

/*
====================
CL_Record_f

record <demoname>

Begins recording a demo from the current position
====================
*/
static void CL_Record_f(void)
{
    char    buffer[MAX_OSPATH];
    int     i, c;
    size_t  len;
    centity_state_t *ent;
    entity_packed_t pack;
    char            *s;
    qhandle_t       f;
    unsigned        mode = FS_MODE_WRITE;
    size_t          size = Cvar_ClampInteger(
                               cl_demomsglen,
                               MIN_PACKETLEN,
                               MAX_MSGLEN);

    while ((c = Cmd_ParseOptions(o_record)) != -1) {
        switch (c) {
        case 'h':
            Cmd_PrintUsage(o_record, "<filename>");
            Com_Printf("Begin client demo recording.\n");
            Cmd_PrintHelp(o_record);
            return;
        case 'z':
            mode |= FS_FLAG_GZIP;
            break;
        case 'e':
            size = MAX_PACKETLEN_WRITABLE;
            break;
        case 's':
            size = MAX_PACKETLEN_WRITABLE_DEFAULT;
            break;
        default:
            return;
        }
    }

    if (cls.demo.recording) {
        format_demo_status(buffer, sizeof(buffer));
        Com_Printf("Already recording (%s).\n", buffer);
        return;
    }

    if (!cmd_optarg[0]) {
        Com_Printf("Missing filename argument.\n");
        Cmd_PrintHint();
        return;
    }

    if (cls.state != ca_active) {
        Com_Printf("You must be in a level to record.\n");
        return;
    }

    //
    // open the demo file
    //
    f = FS_EasyOpenFile(buffer, sizeof(buffer), mode,
                        "demos/", cmd_optarg, ".dm2");
    if (!f) {
        return;
    }

    Com_Printf("Recording client demo to %s.\n", buffer);

    cls.demo.recording = f;
    cls.demo.paused = false;

    // the first frame will be delta uncompressed
    cls.demo.last_server_frame = -1;

    if (cl.csr.extended)
        size = MAX_MSGLEN;

    SZ_InitWrite(&cls.demo.buffer, demo_buffer, size);

    // clear dirty configstrings
    memset(cl.dcs, 0, sizeof(cl.dcs));

    // tell the server we are recording
    CL_UpdateRecordingSetting();

    //
    // write out messages to hold the startup information
    //

    // send the serverdata
    MSG_WriteByte(svc_serverdata);
    if (cl.csr.extended)
        MSG_WriteLong(PROTOCOL_VERSION_EXTENDED_CURRENT);
    else
        MSG_WriteLong(min(cls.serverProtocol, PROTOCOL_VERSION_DEFAULT));
    MSG_WriteLong(cl.servercount);
    MSG_WriteByte(1);      // demos are always attract loops
    MSG_WriteString(cl.gamedir);
    MSG_WriteShort(cl.clientNum);
    MSG_WriteString(cl.configstrings[CS_NAME]);

    // configstrings
    for (i = 0; i < cl.csr.end; i++) {
        s = cl.configstrings[i];
        if (!*s)
            continue;

        len = Q_strnlen(s, MAX_QPATH);
        if (msg_write.cursize + len + 4 > size) {
            if (!CL_WriteDemoMessage(&msg_write))
                return;
        }

        MSG_WriteByte(svc_configstring);
        MSG_WriteShort(i);
        MSG_WriteData(s, len);
        MSG_WriteByte(0);
    }

    // baselines
    for (i = 1; i < cl.csr.max_edicts; i++) {
        ent = &cl.baselines[i];
        if (!ent->number)
            continue;

        if (msg_write.cursize + MAX_PACKETENTITY_BYTES > size) {
            if (!CL_WriteDemoMessage(&msg_write))
                return;
        }

        MSG_WriteByte(svc_spawnbaseline);
        CL_PackEntity(&pack, ent);
        MSG_WriteDeltaEntity(NULL, &pack, cls.demo.esFlags | MSG_ES_FORCE);
    }

    MSG_WriteByte(svc_stufftext);
    MSG_WriteString("precache\n");

    // write it to the demo file
    CL_WriteDemoMessage(&msg_write);

    // the rest of the demo file will be individual frames
}

// resumes demo recording after pause or seek. tries to fit flushed
// configstrings and frame into single packet for seamless 'stitch'
static void resume_record(void)
{
    int i, j, index;
    size_t len;
    char *s;

    // write dirty configstrings
    for (i = 0; i < q_countof(cl.dcs); i++) {
        if (cl.dcs[i] == 0)
            continue;

        index = i * BC_BITS;
        for (j = 0; j < BC_BITS; j++, index++) {
            if (!Q_IsBitSet(cl.dcs, index))
                continue;

            s = cl.configstrings[index];

            len = Q_strnlen(s, MAX_QPATH);
            if (cls.demo.buffer.cursize + len + 4 > cls.demo.buffer.maxsize) {
                if (!CL_WriteDemoMessage(&cls.demo.buffer))
                    return;
                // multiple packets = not seamless
            }

            SZ_WriteByte(&cls.demo.buffer, svc_configstring);
            SZ_WriteShort(&cls.demo.buffer, index);
            SZ_Write(&cls.demo.buffer, s, len);
            SZ_WriteByte(&cls.demo.buffer, 0);
        }
    }

    // write delta uncompressed frame
    //cls.demo.last_server_frame = -1;
    CL_EmitDemoFrame();

    // FIXME: write layout if it fits? most likely it won't

    // write it to the demo file
    CL_WriteDemoMessage(&cls.demo.buffer);
}

static void CL_Resume_f(void)
{
    if (!cls.demo.recording) {
        Com_Printf("Not recording a demo.\n");
        return;
    }

    if (!cls.demo.paused) {
        Com_Printf("Demo recording is already resumed.\n");
        return;
    }

    resume_record();

    if (!cls.demo.recording)
        // write failed
        return;

    Com_Printf("Resumed demo recording.\n");

    cls.demo.paused = false;

    // clear dirty configstrings
    memset(cl.dcs, 0, sizeof(cl.dcs));
}

static void CL_Suspend_f(void)
{
    if (!cls.demo.recording) {
        Com_Printf("Not recording a demo.\n");
        return;
    }

    if (!cls.demo.paused) {
        Com_Printf("Suspended demo recording.\n");
        cls.demo.paused = true;
        return;
    }

    // only resume if cl_demosuspendtoggle is enabled
    if (!cl_demosuspendtoggle->integer) {
        Com_Printf("Demo recording is already suspended.\n");
        return;
    }

    CL_Resume_f();
}

static int read_first_message(qhandle_t f)
{
    uint32_t    ul;
    uint16_t    us;
    size_t      msglen;
    int         read, type;

    // read magic/msglen
    read = FS_Read(&ul, 4, f);
    if (read != 4) {
        return read < 0 ? read : Q_ERR_UNEXPECTED_EOF;
    }

    // determine demo type
    if (ul == MVD_MAGIC) {
        read = FS_Read(&us, 2, f);
        if (read != 2) {
            return read < 0 ? read : Q_ERR_UNEXPECTED_EOF;
        }
        if (!us) {
            return Q_ERR_UNEXPECTED_EOF;
        }
        msglen = LittleShort(us);
        type = 1;
    } else {
        if (ul == (uint32_t)-1) {
            return Q_ERR_UNEXPECTED_EOF;
        }
        msglen = LittleLong(ul);
        type = 0;
    }

    if (msglen > sizeof(msg_read_buffer)) {
        return Q_ERR_INVALID_FORMAT;
    }

    // read packet data
    read = FS_Read(msg_read_buffer, msglen, f);
    if (read != msglen) {
        return read < 0 ? read : Q_ERR_UNEXPECTED_EOF;
    }

    SZ_InitRead(&msg_read, msg_read_buffer, msglen);
    return type;
}

static int read_next_message(qhandle_t f)
{
    uint32_t msglen;
    int read;

    // read msglen
    read = FS_Read(&msglen, 4, f);
    if (read != 4) {
        return read < 0 ? read : Q_ERR_UNEXPECTED_EOF;
    }

    // check for EOF packet
    if (msglen == (uint32_t)-1) {
        return 0;
    }

    msglen = LittleLong(msglen);
    if (msglen > sizeof(msg_read_buffer)) {
        return Q_ERR_INVALID_FORMAT;
    }

    // read packet data
    read = FS_Read(msg_read_buffer, msglen, f);
    if (read != msglen) {
        return read < 0 ? read : Q_ERR_UNEXPECTED_EOF;
    }

    SZ_InitRead(&msg_read, msg_read_buffer, msglen);
    return 1;
}

static void finish_demo(int ret)
{
    const char *s = Cvar_VariableString("nextserver");

    if (!s[0]) {
        if (ret == 0) {
            Com_Error(ERR_DISCONNECT, "Demo finished");
        } else {
            Com_Error(ERR_DROP, "Couldn't read demo: %s", Q_ErrorString(ret));
        }
    }

    CL_Disconnect(ERR_RECONNECT);

    Cbuf_AddText(&cmd_buffer, s);
    Cbuf_AddText(&cmd_buffer, "\n");

    Cvar_Set("nextserver", "");
}

static void update_status(void)
{
    if (cls.demo.file_size) {
        int64_t pos = FS_Tell(cls.demo.playback);

        if (pos > cls.demo.file_offset)
            cls.demo.file_progress = (float)(pos - cls.demo.file_offset) / cls.demo.file_size;
        else
            cls.demo.file_progress = 0.0f;
    }
}

static int parse_next_message(int wait)
{
    int ret;

    ret = read_next_message(cls.demo.playback);
    if (ret < 0 || (ret == 0 && wait == 0)) {
        finish_demo(ret);
        return -1;
    }

    update_status();

    if (ret == 0) {
        cls.demo.eof = true;
        return -1;
    }

    CL_ParseServerMessage();

    // if recording demo, write the message out
    if (cls.demo.recording && !cls.demo.paused && CL_FRAMESYNC) {
        CL_WriteDemoMessage(&cls.demo.buffer);
    }

    // if running GTV server, transmit to client
    CL_GTV_Transmit();

    // save a snapshot once the full packet is parsed
    CL_EmitDemoSnapshot();

    return 0;
}

/*
====================
CL_PlayDemo_f
====================
*/
/* Q2PRO-X Patch-3b: does the given gamedir have enough player
 * assets on disk for the MVD demo to resolve non-male skins?
 * Tests `<base>/<gd>/players/female/tris.md2` and
 * `<base>/<gd>/players/cyborg/tris.md2` — if either is on disk
 * we trust the mod has usable player assets. Cost: two
 * `os_access` calls, cheap enough to do once per demo start.
 *
 * `baseq2` is treated separately in `demo_baseq2_has_player_assets`
 * because it's the FS fallback — even if the chosen mod lacks
 * female, `baseq2/players/female/` would still be searched and
 * resolve. Only when NEITHER the chosen mod NOR baseq2 has the
 * assets do we fall through to the installed-mod scan. */
static bool demo_gamedir_has_player_assets(const char *gamedir)
{
    if (!gamedir || !*gamedir) return false;
    const char *base = sys_basedir ? sys_basedir->string : ".";
    char path[MAX_OSPATH];
    Q_snprintf(path, sizeof(path), "%s/%s/players/female/tris.md2", base, gamedir);
    if (os_access(path, F_OK) == 0) return true;
    Q_snprintf(path, sizeof(path), "%s/%s/players/cyborg/tris.md2", base, gamedir);
    if (os_access(path, F_OK) == 0) return true;
    return false;
}

static bool demo_baseq2_has_player_assets(void)
{
    return demo_gamedir_has_player_assets("baseq2");
}

/* Q2PRO-X Patch-3b: bounded installed-mod scan. Only invoked
 * when the chosen gamedir (stream + path inference) lacks
 * player assets AND baseq2 doesn't cover them either. Tries a
 * small fixed list of common mods that typically ship full
 * player trees (openffa / opentdm / ctf / rocket2 / q2rpg2);
 * picks the first one present on disk. Honest logging so the
 * user sees we're playing a demo from mod X under mod Y's FS
 * — that's a degraded path, not a hidden override. */
static bool demo_find_fallback_mod(char *out, size_t out_size)
{
    static const char *const candidates[] = {
        "opentdm", "openffa", "ctf", "action", "rocket2",
        "q2rpg2", "action2", "brazen", NULL
    };
    for (int i = 0; candidates[i]; i++) {
        if (demo_gamedir_has_player_assets(candidates[i])) {
            Q_strlcpy(out, candidates[i], out_size);
            return true;
        }
    }
    return false;
}

/* Q2PRO-X Patch-3a: path-based gamedir inference. When the MVD
 * stream header carries an empty or unusable gamedir (some mods
 * record with it blank), we can still often tell which mod the
 * demo belongs to by looking at its physical path: demos stored
 * under `<mod>/demos/...` name the mod at the head of the
 * relpath. Returns true on match + fills `out`; false otherwise.
 *
 * Strictly path-shaped — if the demo is in `baseq2/demos/` or
 * any non-`<mod>/demos/` location the inference gives up. It's
 * paired with (deliberately not replaced by) the stream-gamedir
 * trust path so the policy order is:
 *
 *   1. stream gamedir   (authoritative, from the demo header)
 *   2. path inference   (this helper — structural hint)
 *   3. no switch        (diagnostic line tells the user why)
 */
static bool demo_infer_gamedir_from_path(const char *path,
                                         char *out, size_t out_size)
{
    if (out && out_size) out[0] = 0;
    if (!path || !*path || !out || out_size == 0) return false;

    /* Skip a leading "./" or "/" so paths like "./opentdm/demos/..."
     * or "/openffa/demos/..." collapse to "opentdm/demos/..." /
     * "openffa/demos/...". */
    const char *p = path;
    if (p[0] == '.' && p[1] == '/') p += 2;
    if (p[0] == '/')                p += 1;

    /* Find first `/demos/` segment. Everything before it is a
     * candidate mod name. A leading `baseq2/demos/...` or just
     * `demos/...` (no mod prefix) yields no useful inference. */
    const char *slash_demos = Q_stristr(p, "/demos/");
    if (!slash_demos || slash_demos == p) return false;

    size_t mod_len = (size_t)(slash_demos - p);
    if (mod_len == 0 || mod_len >= out_size) return false;

    /* Reject segments that contain another path separator — we
     * want a SINGLE directory name, not `demos/foo/demos/...`. */
    for (size_t i = 0; i < mod_len; i++)
        if (p[i] == '/' || p[i] == '\\')
            return false;

    /* Reject "baseq2" / "demos" — these are not mod names. */
    char buf[MAX_QPATH];
    memcpy(buf, p, mod_len);
    buf[mod_len] = 0;
    if (!Q_stricmp(buf, "baseq2") || !Q_stricmp(buf, "demos"))
        return false;

    Q_strlcpy(out, buf, out_size);
    return true;
}

/* Q2PRO-X: peek the MVD server-data message for its gamedir
 * string. Message is already in `msg_read` from
 * `read_first_message`; we read a copy of the fixed-size header
 * prefix, extract the gamedir, and rewind `msg_read.readcount`
 * so the rest of the pipeline is undisturbed. Returns true on
 * successful decode, false on anything unexpected (in which case
 * `out_gamedir` is left empty and the caller falls through to
 * the regular MVD dispatch without trying to switch fs_game). */
static bool demo_peek_mvd_gamedir(char *out_gamedir, size_t out_size)
{
    if (out_gamedir && out_size)
        out_gamedir[0] = 0;

    int save = msg_read.readcount;
    int cmd  = MSG_ReadByte();
    int real_cmd = cmd & SVCMD_MASK;
    if (real_cmd != mvd_serverdata) {
        msg_read.readcount = save;
        return false;
    }
    int protocol = MSG_ReadLong();
    if (protocol != PROTOCOL_VERSION_MVD) {
        msg_read.readcount = save;
        return false;
    }
    int version = MSG_ReadWord();
    /* Mirrors MVD_ParseServerData's version-conditional flag
     * read — extended-limits-2 streams have flags inline
     * instead of encoding them in cmd's extrabits. */
    if (version >= PROTOCOL_VERSION_MVD_EXTENDED_LIMITS_2)
        MSG_ReadWord();     /* flags */
    MSG_ReadLong();         /* servercount */
    if (MSG_ReadString(out_gamedir, out_size) >= out_size) {
        if (out_gamedir) out_gamedir[0] = 0;
    }
    msg_read.readcount = save;
    return out_gamedir && out_gamedir[0] != 0;
}

static void CL_PlayDemo_f(void)
{
    char name[MAX_OSPATH];
    qhandle_t f;
    int type;

    static const cmd_option_t options[] = {
        { "h", "help", "display this message" },
        { "g:mod", "mod", "read only this mod's demos (disambiguates subfolders)" },
        { NULL }
    };
    const char *forced_mod = NULL;
    int option;
    while ((option = Cmd_ParseOptions(options)) != -1) {
        if (option == 'g') forced_mod = cmd_optarg;
        else {
            if (option == 'h') {
                Cmd_PrintUsage(options, "[mod/]<filename> [compat]");
                Cmd_PrintHelp(options);
                Com_Printf("Search: current mod, baseq2, then other local mod directories.\n"
                           "Nested folders and PAK/PKZ/ZIP members are searched on a miss.\n"
                           "Absolute disk paths are read directly; Far partial quotes are supported.\n"
                           "Examples: demo match; demo opentdm/match; demo \"O:/Demos/match.mvd2\"\n");
            }
            return;
        }
    }
    int file_arg = cmd_optind;
    char requested[MAX_OSPATH], extra[16];
    const char *tail;
    if (file_arg >= Cmd_Argc() ||
        !Demo_ParsePathArgument(Cmd_RawArgsFrom(file_arg), requested, sizeof(requested), &tail)) {
        Cmd_PrintUsage(options, "[mod/]<filename> | <absolute-path> [compat]");
        return;
    }
    bool compat = false;
    if (*tail) {
        if (!Demo_ParsePathArgument(tail, extra, sizeof(extra), &tail) ||
            strcmp(extra, "compat") || *tail) {
            Cmd_PrintUsage(options, "[mod/]<filename> | <absolute-path> [compat]");
            return;
        }
        compat = true;
    }
    f = FS_OpenDemoFile(name, sizeof(name), requested, forced_mod,
                        false, FS_MODE_READ | FS_FLAG_GZIP);
    if (!f) return;

    type = read_first_message(f);
    if (type < 0) {
        Com_Printf("Couldn't read %s: %s\n", name, Q_ErrorString(type));
        FS_CloseFile(f);
        return;
    }

    if (type == 1) {
#if USE_MVD_CLIENT
        /* Q2PRO-X: switch fs_game to the demo's recorded
         * gamedir BEFORE dispatching mvdplay. The MVD local
         * broadcast server sets sv_running = ss_broadcast as
         * soon as it spawns (MVD_Spawn), and once sv_running
         * is non-zero the `game` cvar's CVAR_LATCH semantic
         * kicks in and every set just shows "game will be
         * changed for next game" without actually switching.
         *
         * Doing it here — before mvdplay's cbuf command
         * dispatches, while we're still in a clean "no local
         * server" state — lets fs_game_changed fire its full
         * CL_RestartFilesystem sequence cleanly, so every
         * subsequent R_RegisterModel / CL_LoadClientinfo
         * (including the playerskin configstrings that will
         * come from the MVD broadcast) uses the correct mod
         * search path. Without this, demos from mods like
         * opentdm / openffa rendered every chased player as
         * male/grunt because female / cyborg player assets
         * live only in the mod's players/ dir. */
        char stream_gd[MAX_QPATH] = "";
        char path_gd[MAX_QPATH]   = "";
        char chosen_gd[MAX_QPATH] = "";
        char fallback_gd[MAX_QPATH] = "";
        bool used_fallback = false;
        demo_peek_mvd_gamedir(stream_gd, sizeof(stream_gd));
        demo_infer_gamedir_from_path(name, path_gd, sizeof(path_gd));
        /* Close the peek handle before FS_Restart — otherwise
         * the restart's free_game_paths can drop the searchpath
         * entry that this handle references. mvdplay reopens
         * the file by path after the switch. */
        FS_CloseFile(f);

        /* Resolution order (from TZ): trust the stream first,
         * then fall back to path inference. No mystery broad
         * search-path unions. */
        if (stream_gd[0])
            Q_strlcpy(chosen_gd, stream_gd, sizeof(chosen_gd));
        else if (path_gd[0])
            Q_strlcpy(chosen_gd, path_gd, sizeof(chosen_gd));

        /* Patch-3b: if the chosen mod has no on-disk player assets
         * AND baseq2 doesn't cover them either, the FS search would
         * resolve every female/cyborg reference to 0 and every
         * player would fall back to baseclientinfo (male/grunt).
         * Bounded scan: try a small list of common installed mods
         * and pick one that ships the assets. Still ends with one
         * chosen gamedir — the TZ rule against arbitrary extra
         * search roots stays intact. */
        bool chosen_viable = chosen_gd[0] &&
                             demo_gamedir_has_player_assets(chosen_gd);
        bool baseq2_viable = demo_baseq2_has_player_assets();
        if (!chosen_viable && !baseq2_viable &&
            demo_find_fallback_mod(fallback_gd, sizeof(fallback_gd))) {
            Q_strlcpy(chosen_gd, fallback_gd, sizeof(chosen_gd));
            used_fallback = true;
        }

        /* Concise diagnostic line. Covers:
         *   - demo path being opened
         *   - gamedir decoded by the peek (stream-trust source)
         *   - gamedir inferred from physical path (fallback)
         *   - installed-mod scan result (if any)
         *   - which one we actually picked
         * A second line fires after the switch showing the final
         * `game` cvar value + `fs_gamedir` so the user can verify
         * the FS lane actually changed. */
        Com_Printf("mvd: path=\"%s\" stream=\"%s\" path_hint=\"%s\" "
                   "fallback=\"%s\" chosen=\"%s\"%s\n",
                   name,
                   stream_gd[0]   ? stream_gd   : "(empty)",
                   path_gd[0]     ? path_gd     : "(empty)",
                   fallback_gd[0] ? fallback_gd : "(empty)",
                   chosen_gd[0]   ? chosen_gd   : "(none)",
                   used_fallback  ? " [installed-mod fallback]" : "");

        if (chosen_gd[0]) {
            cvar_t *game = Cvar_FindVar("game");
            if (!game || Q_stricmp(game->string, chosen_gd) != 0) {
                /* Shut down any in-flight local server first so
                 * the fs_game CVAR_LATCH gate doesn't latch
                 * our set. Safe no-op when nothing is running. */
                SV_Shutdown("Switching game directory.\n", ERR_DISCONNECT);
                CL_Disconnect(ERR_RECONNECT);
                Cvar_UserSet("game", chosen_gd);

                cvar_t *g2 = Cvar_FindVar("game");
                cvar_t *fsgd = Cvar_FindVar("fs_gamedir");
                Com_Printf("mvd: switched game=\"%s\" fs_gamedir=\"%s\"\n",
                           g2   ? g2->string   : "",
                           fsgd ? fsgd->string : "");
            } else if (MVD_IsDemoPlaying()) {
                /* Same gamedir, but an MVD demo is currently
                 * running. Force a full SV_Shutdown + CL_Disconnect
                 * so `mvdplay --replace` below starts from a clean
                 * slate: the old mvd_t struct with its stale
                 * clientNum / maxclients / players array is torn
                 * down, and the new demo's serverdata arrives in
                 * a freshly-spawned channel. Without this the
                 * previous demo's client state can carry over and
                 * trigger "Invalid client num" / "bad clientNum"
                 * when the new demo's playernum doesn't fit the
                 * stale shape. Demo visual Leave fires directly
                 * inside this CL_Disconnect call (guarded by
                 * snapshot_taken); per-frame polling in CL_Frame
                 * then picks up Enter again once the new MVD
                 * broadcast server has actually started playing. */
                SV_Shutdown("Switching MVD demo.\n", ERR_DISCONNECT);
                CL_Disconnect(ERR_RECONNECT);
                Com_Printf("mvd: game already \"%s\", previous MVD demo torn down for clean switch\n",
                           chosen_gd);
            } else {
                Com_Printf("mvd: game already \"%s\", no switch needed\n",
                           chosen_gd);
            }
        }
        /* Q2PRO-X demo visual: polling in CL_Frame handles Enter
         * once MVD_IsDemoPlaying() actually goes true. Calling Enter
         * inline here would be undone by the SV_InitGame →
         * CL_Disconnect that mvdplay triggers internally. */
        Cbuf_InsertText(&cmd_buffer, va("mvdplay --replace @@ \"/%s\"\n", name));
#else
        Com_Printf("MVD support was not compiled in.\n");
        FS_CloseFile(f);
#endif
        return;
    }

    // if running a local server, kill it and reissue
    SV_Shutdown("Server was killed.\n", ERR_DISCONNECT);

    CL_Disconnect(ERR_RECONNECT);

    cls.demo.playback = f;
    Q_strlcpy(cls.demo.source_path, name, sizeof(cls.demo.source_path));
    cls.demo.compat = compat;
    cls.state = ca_connected;
    Q_strlcpy(cls.servername, COM_SkipPath(name), sizeof(cls.servername));
    cls.serverAddress.type = NA_LOOPBACK;
    cl.csr = cs_remap_old;
    cl.max_stats = MAX_STATS_OLD;

    /* Q2PRO-X demo visual Enter/Leave is driven by polling in
     * CL_Frame (edge detection on cls.demo.playback || MVD_IsDemoPlaying()).
     * We don't call Enter inline here because for .mvd2 the mvdplay
     * cbuf dispatch triggers SV_InitGame → CL_Disconnect AFTER this
     * point, which would undo any pre-dispatch state change. The poll
     * picks up the transition on the next frame — reliable for both
     * .dm2 and .mvd2 without racing the async cbuf. */

    /* Q2PRO-X Patch-2 playlist hook: notify the playlist module
     * that a .dm2 playback is starting. If we dispatched this
     * ourselves (queue advance) the module clears its advancing
     * latch; if the user typed `demo <path>` externally, the
     * module resets its queue. */
    PL_NotifyPlaybackStarting(name);

    Con_Popup(true);
    SCR_UpdateScreen();

    // parse the first message just read
    CL_ParseServerMessage();

    // read and parse messages util `precache' command
    for (int i = 0; cls.state == ca_connected && i < 1000; i++) {
        Cbuf_Execute(&cl_cmdbuf);
        parse_next_message(0);
    }
}

static void CL_Demo_c(genctx_t *ctx, int argnum)
{
    if (argnum == 1) {
        FS_File_g("demos", ".dm2;.dm2.gz;.mvd2;.mvd2.gz", FS_SEARCH_RECURSIVE, ctx);
    }
}

#define MIN_SNAPSHOTS   64
#define MAX_SNAPSHOTS   250000000

/*
====================
CL_EmitDemoSnapshot

Periodically builds a fake demo packet used to reconstruct delta compression
state, configstrings and layouts at the given server frame.
====================
*/
void CL_EmitDemoSnapshot(void)
{
    demosnap_t *snap;
    int64_t pos;
    char *from, *to;
    size_t len;
    server_frame_t *lastframe, *frame;
    int i, j, lastnum;

    if (cl_demosnaps->integer <= 0)
        return;

    if (cls.demo.frames_read < cls.demo.last_snapshot + cl_demosnaps->integer * BASE_FRAMERATE)
        return;

    if (cls.demo.numsnapshots >= MAX_SNAPSHOTS)
        return;

    if (!cl.frame.valid)
        return;

    if (!cls.demo.file_size)
        return;

    pos = FS_Tell(cls.demo.playback);
    if (pos < cls.demo.file_offset)
        return;

    // write all the backups, since we can't predict what frame the next
    // delta will come from
    lastframe = NULL;
    lastnum = -1;
    for (i = 0; i < UPDATE_BACKUP; i++) {
        j = cl.frame.number - (UPDATE_BACKUP - 1) + i;
        frame = &cl.frames[j & UPDATE_MASK];
        if (frame->number != j || !frame->valid ||
            cl.numEntityStates - frame->firstEntity > MAX_PARSE_ENTITIES) {
            continue;
        }

        emit_delta_frame(lastframe, frame, lastnum, j);
        lastframe = frame;
        lastnum = frame->number;
    }

    // write configstrings
    for (i = 0; i < cl.csr.end; i++) {
        from = cl.baseconfigstrings[i];
        to = cl.configstrings[i];

        if (!strcmp(from, to))
            continue;

        len = Q_strnlen(to, MAX_QPATH);
        MSG_WriteByte(svc_configstring);
        MSG_WriteShort(i);
        MSG_WriteData(to, len);
        MSG_WriteByte(0);
    }

    // write layout
    MSG_WriteByte(svc_layout);
    MSG_WriteString(cl.layout);

    if (msg_write.overflowed) {
        Com_DWPrintf("%s: message buffer overflowed\n", __func__);
    } else {
        snap = Z_Malloc(sizeof(*snap) + msg_write.cursize - 1);
        snap->framenum = cls.demo.frames_read;
        snap->filepos = pos;
        snap->msglen = msg_write.cursize;
        memcpy(snap->data, msg_write.data, msg_write.cursize);

        cls.demo.snapshots = Z_Realloc(cls.demo.snapshots, sizeof(cls.demo.snapshots[0]) * Q_ALIGN(cls.demo.numsnapshots + 1, MIN_SNAPSHOTS));
        cls.demo.snapshots[cls.demo.numsnapshots++] = snap;

        Com_DPrintf("[%d] snaplen %u\n", cls.demo.frames_read, msg_write.cursize);
    }

    SZ_Clear(&msg_write);

    cls.demo.last_snapshot = cls.demo.frames_read;
}

static demosnap_t *find_snapshot(int64_t dest, bool byte_seek)
{
    int l = 0;
    int r = cls.demo.numsnapshots - 1;

    if (r < 0)
        return NULL;

    do {
        int m = (l + r) / 2;
        demosnap_t *snap = cls.demo.snapshots[m];
        int64_t pos = byte_seek ? snap->filepos : snap->framenum;
        if (pos < dest)
            l = m + 1;
        else if (pos > dest)
            r = m - 1;
        else
            return snap;
    } while (l <= r);

    return cls.demo.snapshots[max(r, 0)];
}

/*
====================
CL_FirstDemoFrame

Called after the first valid frame is parsed from the demo.
====================
*/
void CL_FirstDemoFrame(void)
{
    int64_t len, ofs;

    Com_DPrintf("[%d] first frame\n", cl.frame.number);

    // save base configstrings
    memcpy(cl.baseconfigstrings, cl.configstrings, sizeof(cl.baseconfigstrings[0]) * cl.csr.end);

    // obtain file length and offset of the second frame
    len = FS_Length(cls.demo.playback);
    ofs = FS_Tell(cls.demo.playback);
    if (ofs > 0 && ofs < len) {
        cls.demo.file_offset = ofs;
        cls.demo.file_size = len - ofs;
    }

    // begin timedemo
    if (com_timedemo->integer) {
        cls.demo.time_frames = 0;
        cls.demo.time_start = Sys_Milliseconds();
    }

    // force initial snapshot
    cls.demo.last_snapshot = INT_MIN;
}

/*
====================
CL_FreeDemoSnapshots
====================
*/
void CL_FreeDemoSnapshots(void)
{
    for (int i = 0; i < cls.demo.numsnapshots; i++)
        Z_Free(cls.demo.snapshots[i]);
    cls.demo.numsnapshots = 0;

    Z_Freep(&cls.demo.snapshots);
}

/*
====================
CL_Seek_f
====================
*/
static void CL_Seek_f(void)
{
    demosnap_t *snap;
    int i, j, ret, index, frames, prev;
    int64_t dest;
    bool byte_seek, back_seek;
    char *from, *to;

    if (Cmd_Argc() < 2) {
        Com_Printf("Usage: %s [+-]<timespec|percent>[%%]\n", Cmd_Argv(0));
        return;
    }

#if USE_MVD_CLIENT
    if (sv_running->integer == ss_broadcast) {
        Cbuf_InsertText(&cmd_buffer, va("mvdseek \"%s\" @@\n", Cmd_Argv(1)));
        return;
    }
#endif

    if (!cls.demo.playback) {
        Com_Printf("Not playing a demo.\n");
        return;
    }

    to = Cmd_Argv(1);

    if (strchr(to, '%')) {
        char *suf;
        float percent = strtof(to, &suf);
        if (suf == to || strcmp(suf, "%") || !isfinite(percent)) {
            Com_Printf("Invalid percentage.\n");
            return;
        }

        if (!cls.demo.file_size) {
            Com_Printf("Unknown file size, can't seek.\n");
            return;
        }

        percent = Q_clipf(percent, 0, 100);
        dest = cls.demo.file_offset + cls.demo.file_size * percent / 100;

        byte_seek = true;
        back_seek = dest < FS_Tell(cls.demo.playback);
    } else {
        if (*to == '-' || *to == '+') {
            // relative to current frame
            if (!Com_ParseTimespec(to + 1, &frames)) {
                Com_Printf("Invalid relative timespec.\n");
                return;
            }
            if (*to == '-')
                frames = -frames;
            dest = cls.demo.frames_read + frames;
        } else {
            // relative to first frame
            if (!Com_ParseTimespec(to, &i)) {
                Com_Printf("Invalid absolute timespec.\n");
                return;
            }
            dest = i;
            frames = i - cls.demo.frames_read;
        }

        if (!frames)
            return; // already there

        byte_seek = false;
        back_seek = frames < 0;
    }

    if (!back_seek && cls.demo.eof && cl_demowait->integer)
        return; // already at end

    // disable effects processing
    cls.demo.seeking = true;

    // clear dirty configstrings
    memset(cl.dcs, 0, sizeof(cl.dcs));

    // stop sounds
    S_StopAllSounds();

    // save previous server frame number
    prev = cl.frame.number;

    Com_DPrintf("[%d] seeking to %"PRId64"\n", cls.demo.frames_read, dest);

    // seek to the previous most recent snapshot
    if (back_seek || cls.demo.last_snapshot > cls.demo.frames_read) {
        snap = find_snapshot(dest, byte_seek);

        if (snap) {
            Com_DPrintf("found snap at %d\n", snap->framenum);
            ret = FS_Seek(cls.demo.playback, snap->filepos, SEEK_SET);
            if (ret < 0) {
                Com_EPrintf("Couldn't seek demo: %s\n", Q_ErrorString(ret));
                goto done;
            }

            // clear end-of-file flag
            cls.demo.eof = false;

            // reset configstrings
            for (i = 0; i < cl.csr.end; i++) {
                from = cl.baseconfigstrings[i];
                to = cl.configstrings[i];

                if (!strcmp(from, to))
                    continue;

                Q_SetBit(cl.dcs, i);
                strcpy(to, from);
            }

            SZ_InitRead(&msg_read, snap->data, snap->msglen);

            CL_SeekDemoMessage();
            cls.demo.frames_read = snap->framenum;
            Com_DPrintf("[%d] after snap parse %d\n", cls.demo.frames_read, cl.frame.number);
        } else if (back_seek) {
            Com_Printf("Couldn't seek backwards without snapshots!\n");
            goto done;
        }
    }

    // skip forward to destination frame/position
    while (1) {
        int64_t pos = byte_seek ? FS_Tell(cls.demo.playback) : cls.demo.frames_read;
        if (pos >= dest)
            break;

        ret = read_next_message(cls.demo.playback);
        if (ret == 0 && cl_demowait->integer) {
            cls.demo.eof = true;
            break;
        }
        if (ret <= 0) {
            finish_demo(ret);
            return;
        }

        if (CL_SeekDemoMessage())
            goto done;
        CL_EmitDemoSnapshot();
    }

    Com_DPrintf("[%d] after skip %d\n", cls.demo.frames_read, cl.frame.number);

    // update dirty configstrings
    for (i = 0; i < q_countof(cl.dcs); i++) {
        if (cl.dcs[i] == 0)
            continue;

        index = i * BC_BITS;
        for (j = 0; j < BC_BITS; j++, index++) {
            if (Q_IsBitSet(cl.dcs, index))
                CL_UpdateConfigstring(index);
        }
    }

    // don't lerp to old
    memset(&cl.oldframe, 0, sizeof(cl.oldframe));
#if USE_FPS
    memset(&cl.oldkeyframe, 0, sizeof(cl.oldkeyframe));
#endif

    // clear old effects
    CL_ClearEffects();
    CL_ClearTEnts();

    // fix time delta
    cl.serverdelta += cl.frame.number - prev;

    // fire up destination frame
    CL_DeltaFrame();

    if (cls.demo.recording && !cls.demo.paused)
        resume_record();

    update_status();

    cl.frameflags = 0;

done:
    cls.demo.seeking = false;
}

/* Q2PRO-X 2026-04-28 demo metadata v2: comma-joined ordered-unique
 * append.  Skips empty tokens and duplicates (exact match between
 * commas).  Matches the format used by `info->players` so the same
 * conventions apply to `maps` / `mods` / `pov_keys`.  Truncates
 * safely (won't write a half-token) when the buffer is full. */
static void v2_csv_append_unique(char *dst, size_t dst_size, const char *tok)
{
    if (!dst || dst_size == 0 || !tok || !*tok) return;
    size_t tok_len = strlen(tok);
    /* Already present? */
    const char *p = dst;
    while (*p) {
        const char *e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len == tok_len && !memcmp(p, tok, tok_len))
            return;
        if (!e) break;
        p = e + 1;
    }
    size_t cur = strlen(dst);
    size_t need = (cur ? 1 : 0) + tok_len;
    if (cur + need + 1 > dst_size) return;
    if (cur) dst[cur++] = ',';
    memcpy(dst + cur, tok, tok_len);
    dst[cur + tok_len] = '\0';
}

static void parse_info_string(demoInfo_t *info, int clientNum, int index, const cs_remap_t *csr)
{
    char string[MAX_QPATH], *p;

    MSG_ReadString(string, sizeof(string));

    if (index >= csr->playerskins && index < csr->playerskins + MAX_CLIENTS) {
        /* Cut the configstring at the first backslash — the raw form is
         * `name\skin` and the Q2PRO-X demo index only wants the name. */
        char name[MAX_CLIENT_NAME];
        Q_strlcpy(name, string, sizeof(name));
        p = strchr(name, '\\');
        if (p)
            *p = 0;

        if (index - csr->playerskins == clientNum) {
            /* Q2PRO-X 2026-04-28 review tail #2: last NON-EMPTY-wins
             * for primary `pov`.  A later playerskin update on the
             * recorder slot overrides the initial transient name
             * (Pacifist demo slot 3 starts as `-q2e-freak` and later
             * becomes `Pacifist_(AVB)`); but a slot CLEAR (empty
             * configstring, e.g. when the recorder leaves before the
             * stream ends) must NOT erase the final `pov`.  The
             * post-parse fallback would then promote whatever's in
             * `pov_keys[0]` and could regress to an early transient
             * alias. */
            if (name[0])
                Q_strlcpy(info->pov, name, sizeof(info->pov));
            /* DM2 aggregate POV keys — release-safe fallback per the
             * review-tail follow-up: do NOT append historical
             * recorder-slot aliases to `pov_keys`.  The early
             * transient name (e.g. `-q2e-freak`) is not a real POV
             * the user could ever have been viewing — it's just the
             * recorder's slot before they took control.  Listing it
             * under By POV would create a fake group while the real
             * early visual POVs (`Player-345`, `>purri` for the
             * Pacifist demo, resolved via `STAT_CHASE`) stay
             * deferred.  `pov_keys` for DM2 is therefore left to
             * the post-parse fallback, which seeds it from the
             * final `pov` so DM2 demos appear under exactly one
             * By POV group: the recorder's final play name. */
        }
        if (info->mvd && name[0]) {
            /* MVD2 aggregate POV keys.  HONEST wording per the
             * review-tail follow-up: the single-pass header scan
             * appends every non-empty playerskin name from the
             * initial configstring run.  This is NOT the same as
             * the live `MVD_GetPlayerList` filter — that helper
             * also skips the dummy observer slot, but during the
             * scan we don't have access to MVD-stream-internal
             * "dummy slot" identification (the dummy slot's
             * playerskin can be empty and would already be filtered
             * by the `name[0]` guard, but a mod that names it would
             * leak through).  A real-equivalent
             * `MVD_PreScanDemoMetadata` helper using the scratch
             * mvd_t pattern is the deferred follow-up. */
            v2_csv_append_unique(info->pov_keys,
                                 sizeof(info->pov_keys), name);
        }

        /* Q2PRO-X demo index: collect every non-empty player name. The
         * buffer is comma-joined; we append only if there's room left
         * after reserving one byte for the possible trailing comma the
         * next insert would write. Legacy callers that never look at
         * info->players are not affected. */
        if (name[0]) {
            size_t used = strlen(info->players);
            size_t add  = strlen(name);
            size_t left = sizeof(info->players) - used;
            if (left > add + 2) {
                if (used) {
                    info->players[used++] = ',';
                    info->players[used]   = 0;
                    left--;
                }
                memcpy(info->players + used, name, add);
                info->players[used + add] = 0;
                info->players_count++;
            }
        }
    } else if (index == csr->models + 1) {
        Com_ParseMapName(info->map, string, sizeof(info->map));
        /* v2: aggregate map keys.  Same map repeated across segments
         * collapses to one entry; multi-map demos accumulate distinct
         * map names in stream order. */
        v2_csv_append_unique(info->maps, sizeof(info->maps), info->map);
    }
}

/*
====================
CL_GetDemoInfo
====================
*/
bool CL_GetDemoInfo(const char *path, demoInfo_t *info)
{
    qhandle_t f;
    int c, index, clientNum, version, flags, type;
    const cs_remap_t *csr = &cs_remap_old;

    /* Patch-1 honesty pass: three possible outcomes now.
     *
     *   unreadable  — FS_OpenFile fails, or read_first_message
     *                 fails to produce even a first message. We
     *                 return false; indexer marks DI_FLAG_BROKEN.
     *   partial     — first message read, but a downstream field
     *                 or message was malformed / truncated. We
     *                 return true with `info->partial = true` and
     *                 whatever fields we managed to fill before
     *                 the stream gave up. Indexer marks
     *                 DI_FLAG_PARTIAL and the entry stays playable.
     *   full        — everything parsed cleanly. Return true,
     *                 partial=false. The entry is fully populated.
     *
     * The difference that matters: a real-world recording with a
     * mid-stream oddity isn't an "unplayable demo"; engine playback
     * tolerates many stream-level quirks that the one-shot metadata
     * scrubber does not. Mapping both failure modes to BROKEN made
     * playable demos look dead in the browser. */

    memset(info, 0, sizeof(*info));

    if (!strncmp(path, "@disk/", 6)) {
        FS_OpenDemoPath(path, &f, FS_MODE_READ | FS_FLAG_GZIP);
        if (!f) return false;
    } else FS_OpenFile(path, &f, FS_MODE_READ | FS_FLAG_GZIP);
    if (!f) {
        /* Fall back to the trusted real-file opener for paths the
         * generic quake-path route rejected. This catches real
         * on-disk demos under non-ASCII directory names — the
         * file exists, FS_ListFiles enumerated it, but
         * FS_ValidatePath bounced the reopen because bytes
         * outside Q_isprint() are rejected. The trusted opener
         * skips that gate for real-disk sources only. */
        FS_OpenFileTrustedReal(path, &f, FS_MODE_READ | FS_FLAG_GZIP);
        if (!f)
            return false;
    }

    type = read_first_message(f);
    if (type < 0) {
        FS_CloseFile(f);
        return false;
    }

    info->mvd = type;

    if (type == 0) {
        /* Q2PRO-X 2026-04-28 demo metadata v2 deep scan.
         *
         * The first segment is parsed as before — read the svc_serverdata
         * header, then drain every svc_configstring update until the
         * first non-configstring command.
         *
         * After the first segment we keep reading messages and look for
         * additional svc_serverdata blocks at message starts.  Each
         * subsequent serverdata starts a new segment: re-parse header,
         * append its map / mod / increment segment_count, then drain its
         * configstring run.  Messages that don't start with svc_serverdata
         * or svc_configstring are discarded — without a full delta
         * playerstate parser we can't safely advance past svc_frame /
         * svc_packetentities, and adding one inside this scan would
         * roughly double the scan path.  Limitation: mid-stream
         * playerskin updates that arrive inside frame messages won't be
         * picked up; see the landed report for how this affects
         * pov_keys for spec-then-play DM2 recordings. */
        bool first_segment = true;
        char seg_mod[MAX_QPATH];

        if (MSG_ReadByte() != svc_serverdata) {
            info->partial = true;
            goto done;
        }

parse_dm2_segment:
        c = MSG_ReadLong();
        if (EXTENDED_SUPPORTED(c)) {
            csr = &cs_remap_new;
        } else if (c < PROTOCOL_VERSION_OLD || c > PROTOCOL_VERSION_DEFAULT) {
            info->partial = true;
            goto done;
        }
        MSG_ReadLong();
        MSG_ReadByte();
        MSG_ReadString(seg_mod, sizeof(seg_mod));
        clientNum = MSG_ReadShort();
        MSG_ReadString(NULL, 0);

        if (first_segment) {
            Q_strlcpy(info->mod, seg_mod, sizeof(info->mod));
        }
        v2_csv_append_unique(info->mods, sizeof(info->mods),
                             seg_mod[0] ? seg_mod : "baseq2");
        info->segment_count++;
        first_segment = false;

        /* Q2PRO-X 2026-04-28 v2 follow-up: parse every reachable
         * svc_configstring across the whole demo, not just the
         * initial run.  Critical for the OpenTDM spec-then-play
         * recording pattern (Pacifist demo): the recorder's slot
         * playerskin transitions from a transient name (e.g.
         * `-q2e-Freak`) to the final play name (`Pacifist_(AVB)`)
         * AFTER the initial configstring block.  Earlier the loop
         * abandoned the entire message on the first non-cs byte
         * and only resumed on a future svc_serverdata at message
         * start, which silently dropped the slot-3 update.
         *
         * New behavior: at every byte read point, branch on
         * svc_serverdata (new segment), svc_configstring (parse
         * the cs), or anything else (abandon THIS message and
         * keep scanning subsequent messages — but each new
         * message is re-checked for both svc_serverdata AND
         * svc_configstring at its first byte).
         *
         * Still no full svc_frame parser — we cannot safely
         * advance past a frame mid-message — but a configstring
         * update that arrives in a configstring-only message OR
         * as the FIRST byte of a mixed message is now caught. */
        while (1) {
            c = MSG_ReadByte();
            if (c == -1) {
                if (read_next_message(f) <= 0)
                    goto dm2_done;
                continue;
            }
            if (c == svc_serverdata) {
                goto parse_dm2_segment;
            }
            if (c == svc_configstring) {
                index = MSG_ReadWord();
                if (index < 0 || index >= csr->end) {
                    info->partial = true;
                    goto done;
                }
                parse_info_string(info, clientNum, index, csr);
                continue;
            }
            /* Unknown opcode — we can't safely advance past it
             * inside this message.  Abandon THIS message and try
             * the next. */
            if (read_next_message(f) <= 0)
                goto dm2_done;
        }

dm2_done:
        ;
    } else {
        c = MSG_ReadByte();
        if ((c & SVCMD_MASK) != mvd_serverdata) {
            info->partial = true;
            goto done;
        }
        if (MSG_ReadLong() != PROTOCOL_VERSION_MVD) {
            info->partial = true;
            goto done;
        }
        version = MSG_ReadWord();
        if (!MVD_SUPPORTED(version)) {
            info->partial = true;
            goto done;
        }
        if (version >= PROTOCOL_VERSION_MVD_EXTENDED_LIMITS_2) {
            flags = MSG_ReadWord();
        } else {
            flags = c >> SVCMD_BITS;
        }
        if (flags & MVF_EXTLIMITS) {
            csr = &cs_remap_new;
        }
        MSG_ReadLong();
        /* Q2PRO-X demo index: MVD svc also carries a gamedir field here. */
        MSG_ReadString(info->mod, sizeof(info->mod));
        clientNum = MSG_ReadShort();

        /* Q2PRO-X 2026-04-28 v2: count this MVD2 header as one segment.
         * Multi-segment MVD2 metadata (additional maps + chaseable
         * player aggregation across map transitions) lives in the
         * dedicated MVD pre-scan helper — see Phase 3 below.  This
         * path is the legacy header-only fast scan kept for callers
         * that don't run through DI_Rebuild. */
        v2_csv_append_unique(info->mods, sizeof(info->mods),
                             info->mod[0] ? info->mod : "baseq2");
        info->segment_count = 1;

        while (1) {
            index = MSG_ReadWord();
            if (index == csr->end) {
                break;
            }
            if (index < 0 || index >= csr->end) {
                info->partial = true;
                goto done;
            }
            parse_info_string(info, clientNum, index, csr);
        }
    }

done:
    FS_CloseFile(f);

    /* Q2PRO-X 2026-04-28 v2 aggregate-field fallbacks per TZ §6.1:
     *   maps     — fallback to single `map`;
     *   mods     — fallback to `mod` or "baseq2";
     *   pov_keys — fallback to single `pov`;
     *   pov      — if pov is empty but pov_keys has exactly one token,
     *              promote it.
     * Also: ensure segment_count is at least 1 if the first message
     * was readable. */
    if (info->maps[0] == 0 && info->map[0])
        Q_strlcpy(info->maps, info->map, sizeof(info->maps));
    if (info->mods[0] == 0)
        Q_strlcpy(info->mods, info->mod[0] ? info->mod : "baseq2",
                  sizeof(info->mods));
    if (info->pov_keys[0] == 0 && info->pov[0])
        Q_strlcpy(info->pov_keys, info->pov, sizeof(info->pov_keys));
    if (info->pov[0] == 0 && info->pov_keys[0]) {
        char first[MAX_CLIENT_NAME];
        const char *comma = strchr(info->pov_keys, ',');
        size_t flen = comma ? (size_t)(comma - info->pov_keys)
                            : strlen(info->pov_keys);
        if (flen >= sizeof(first)) flen = sizeof(first) - 1;
        memcpy(first, info->pov_keys, flen);
        first[flen] = '\0';
        Q_strlcpy(info->pov, first, sizeof(info->pov));
    }
    if (info->segment_count <= 0)
        info->segment_count = 1;

    /* Recompute counts from CSV strings for the reader's benefit. */
    {
        int n = 0;
        for (const char *p = info->maps; *p; ) {
            n++;
            const char *e = strchr(p, ',');
            p = e ? e + 1 : p + strlen(p);
        }
        info->map_count = n;
    }
    {
        int n = 0;
        for (const char *p = info->mods; *p; ) {
            n++;
            const char *e = strchr(p, ',');
            p = e ? e + 1 : p + strlen(p);
        }
        info->mod_count = n;
    }
    {
        int n = 0;
        for (const char *p = info->pov_keys; *p; ) {
            n++;
            const char *e = strchr(p, ',');
            p = e ? e + 1 : p + strlen(p);
        }
        info->pov_key_count = n;
    }

    return true;
}

// =========================================================================

void CL_CleanupDemos(void)
{
    if (cls.demo.recording) {
        CL_Stop_f();
    }

    if (cls.demo.playback) {
        FS_CloseFile(cls.demo.playback);

        if (com_timedemo->integer && cls.demo.time_frames) {
            unsigned msec = Sys_Milliseconds();

            if (msec > cls.demo.time_start) {
                float sec = (msec - cls.demo.time_start) * 0.001f;
                float fps = cls.demo.time_frames / sec;

                Com_Printf("%u frames, %3.1f seconds: %3.1f fps\n",
                           cls.demo.time_frames, sec, fps);
            }
        }

        // clear whatever stufftext remains
        if (!cls.demo.compat)
            Cbuf_Clear(&cl_cmdbuf);
    }

    CL_FreeDemoSnapshots();

    memset(&cls.demo, 0, sizeof(cls.demo));
}

/*
====================
CL_DemoFrame
====================
*/
void CL_DemoFrame(void)
{
    if (!cls.demo.playback) {
        return;
    }

    if (cls.state != ca_active) {
        parse_next_message(0);
        return;
    }

    if (com_timedemo->integer) {
        parse_next_message(0);
        cl.time = cl.servertime;
        cls.demo.time_frames++;
        return;
    }

    // wait at the end of demo
    if (cls.demo.eof) {
        if (!cl_demowait->integer)
            finish_demo(0);
        return;
    }

    // cl.time has already been advanced for this client frame
    // read the next frame to start lerp cycle again
    while (cl.servertime < cl.time) {
        if (parse_next_message(cl_demowait->integer))
            break;
        if (cls.state != ca_active)
            break;
    }
}

static const cmdreg_t c_demo[] = {
    { "demo", CL_PlayDemo_f, CL_Demo_c },
    { "record", CL_Record_f, CL_Demo_c },
    { "stop", CL_Stop_f },
    { "suspend", CL_Suspend_f },
    { "resume", CL_Resume_f },
    { "seek", CL_Seek_f },

    { NULL }
};

/*
====================
CL_InitDemos
====================
*/
void CL_InitDemos(void)
{
    cl_demosnaps = Cvar_Get("cl_demosnaps", "10", 0);
    cl_demomsglen = Cvar_Get("cl_demomsglen", va("%d", MAX_PACKETLEN_WRITABLE_DEFAULT), 0);
    cl_demowait = Cvar_Get("cl_demowait", "0", 0);
    cl_demosuspendtoggle = Cvar_Get("cl_demosuspendtoggle", "1", 0);

    Cmd_Register(c_demo);
}
