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

//
// cl_precache.c
//

#include "client.h"
#include "avfx.h"
#include "emissive_lights.h"
#include "ghost.h"
#include "q2prox_pickup_icons.h"
#include "live_item_timers.h"
#include "predict_player.h"
#include "vis_items.h"
#include "arena_hud.h"
#include "model_group.h"

/*
================
CL_ParsePlayerSkin

Breaks up playerskin into name (optional), model and skin components.
If model or skin are found to be invalid, replaces them with sane defaults.
================
*/
void CL_ParsePlayerSkin(char *name, char *model, char *skin, const char *s)
{
    size_t len;
    char *t;

    len = strlen(s);
    Q_assert(len < MAX_QPATH);

    // isolate the player's name
    t = strchr(s, '\\');
    if (t) {
        len = t - s;
        strcpy(model, t + 1);
    } else {
        len = 0;
        strcpy(model, s);
    }

    // copy the player's name
    if (name) {
        memcpy(name, s, len);
        name[len] = 0;
    }

    // isolate the model name
    t = strchr(model, '/');
    if (!t)
        t = strchr(model, '\\');
    if (!t)
        goto default_model;
    *t = 0;

    // isolate the skin name
    strcpy(skin, t + 1);

    // fix empty model to male
    if (t == model)
        strcpy(model, "male");

    // apply restrictions on skins — CL_EffectiveNoskinsLevel
    // factors in the Q2PRO-X demo-playback override
    // `cl_demoplayer_noskins` when a demo is playing, so the
    // user can watch demos with a different skin policy without
    // touching their live-play `cl_noskins`.
    int noskins_level = CL_EffectiveNoskinsLevel();
    if (noskins_level == 2 || !COM_IsPath(skin))
        goto default_skin;

    if (noskins_level || !COM_IsPath(model))
        goto default_model;

    return;

default_skin:
    if (!Q_stricmp(model, "female")) {
        strcpy(model, "female");
        strcpy(skin, "athena");
    } else {
default_model:
        strcpy(model, "male");
        strcpy(skin, "grunt");
    }
}

/*
================
CL_LoadClientinfo

================
*/
void CL_LoadClientinfo(clientinfo_t *ci, const char *s)
{
    int         i;
    char        model_name[MAX_QPATH];
    char        skin_name[MAX_QPATH];
    char        model_filename[MAX_QPATH];
    char        skin_filename[MAX_QPATH];
    char        weapon_filename[MAX_QPATH];
    char        icon_filename[MAX_QPATH];

    CL_ParsePlayerSkin(ci->name, model_name, skin_name, s);

    // model file
    Q_concat(model_filename, sizeof(model_filename),
             "players/", model_name, "/tris.md2");
    ci->model = R_RegisterModel(model_filename);
    if (!ci->model && Q_stricmp(model_name, "male")) {
        strcpy(model_name, "male");
        strcpy(model_filename, "players/male/tris.md2");
        ci->model = R_RegisterModel(model_filename);
    }

    // skin file
    Q_concat(skin_filename, sizeof(skin_filename),
             "players/", model_name, "/", skin_name, ".pcx");
    ci->skin = R_RegisterSkin(skin_filename);

    // if we don't have the skin and the model was female,
    // see if athena skin exists
    if (!ci->skin && !Q_stricmp(model_name, "female")) {
        strcpy(skin_name, "athena");
        strcpy(skin_filename, "players/female/athena.pcx");
        ci->skin = R_RegisterSkin(skin_filename);
    }

    // if we don't have the skin and the model wasn't male,
    // see if the male has it (this is for CTF's skins)
    if (!ci->skin && Q_stricmp(model_name, "male")) {
        // change model to male
        strcpy(model_name, "male");
        strcpy(model_filename, "players/male/tris.md2");
        ci->model = R_RegisterModel(model_filename);

        // see if the skin exists for the male model
        Q_concat(skin_filename, sizeof(skin_filename),
                 "players/male/", skin_name, ".pcx");
        ci->skin = R_RegisterSkin(skin_filename);
    }

    // if we still don't have a skin, it means that the male model
    // didn't have it, so default to grunt
    if (!ci->skin) {
        // see if the skin exists for the male model
        strcpy(skin_name, "grunt");
        strcpy(skin_filename, "players/male/grunt.pcx");
        ci->skin = R_RegisterSkin(skin_filename);
    }

    // weapon file
    for (i = 0; i < cl.numWeaponModels; i++) {
        Q_concat(weapon_filename, sizeof(weapon_filename),
                 "players/", model_name, "/", cl.weaponModels[i]);
        ci->weaponmodel[i] = R_RegisterModel(weapon_filename);
        if (!ci->weaponmodel[i] && !Q_stricmp(model_name, "cyborg")) {
            // try male
            Q_concat(weapon_filename, sizeof(weapon_filename),
                     "players/male/", cl.weaponModels[i]);
            ci->weaponmodel[i] = R_RegisterModel(weapon_filename);
        }
    }

    // icon file
    Q_concat(icon_filename, sizeof(icon_filename),
             "/players/", model_name, "/", skin_name, "_i.pcx");
    ci->icon = R_RegisterTempPic(icon_filename);

    strcpy(ci->model_name, model_name);
    strcpy(ci->skin_name, skin_name);

    // base info should be at least partially valid
    if (ci == &cl.baseclientinfo)
        return;

    /* Q2PRO-X: relaxed "clientinfo is usable" check. Vanilla Q2
     * invalidated the WHOLE clientinfo (model + skin + weapon +
     * icon all zeroed → CL_AddPacketEntities falls back to
     * `cl.baseclientinfo` which is male/grunt) whenever ANY of
     * the four asset handles failed.
     *
     * In practice, MVD demos from mods often ship a custom
     * model+skin combo without a matching `_i.pcx` scoreboard
     * icon or without `players/<model>/w_*.md2` attachments.
     * Those are peripheral assets — the icon is only used on the
     * scoreboard, and missing weapon attachments just mean
     * players appear to be waving their hands mid-air. Losing
     * the whole player skin (so everyone looks like male/grunt)
     * because of them is far worse.
     *
     * New rule: the clientinfo is invalid only when we can't
     * render the player at all — i.e. BOTH the model and the
     * skin are missing. Every other combination keeps what it
     * could resolve and the renderer draws with that. Fixes
     * the "all players look like male grunts" regression in
     * MVD demos where q2pro_m worked. */
    if (!ci->model || !ci->skin) {
        ci->skin = 0;
        ci->icon = 0;
        ci->model = 0;
        ci->weaponmodel[0] = 0;
        ci->model_name[0] = 0;
        ci->skin_name[0] = 0;
    }
}

/*
=================
CL_RegisterSounds
=================
*/
void CL_RegisterSounds(void)
{
    int i;
    char    *s;

    S_BeginRegistration();
    CL_RegisterTEntSounds();
    /* Q2PRO-X 2026-04-29: AVFX optional ambient/event sounds (Phase 1
     * registers thunder + raindrop one-shots).  Missing assets are
     * silent-OK; nothing crashes / spams. */
    CL_AVFX_RegisterSounds();
    Ghost_RegisterAssets();
    PredictPlayer_RegisterSounds();
    LiveIT_RegisterSounds();    /* Q2PRO-X 1.5 — optional live-timer warn sfx (silent-OK) */
    for (i = 1; i < cl.csr.max_sounds; i++) {
        s = cl.configstrings[cl.csr.sounds + i];
        if (!s[0])
            break;
        cl.sound_precache[i] = S_RegisterSound(s);
        S_Q2PX_MapLoadFadeApply();
    }
    S_EndRegistration();
}

/*
=================
CL_RegisterBspModels

Registers main BSP file and inline models
=================
*/
void CL_RegisterBspModels(void)
{
    char *name = cl.configstrings[cl.csr.models + 1];
    int i, ret;

    if (!name[0]) {
        Com_Error(ERR_DROP, "%s: no map set", __func__);
    }
    ret = BSP_Load(name, &cl.bsp);
    if (cl.bsp == NULL) {
        Com_Error(ERR_DROP, "Couldn't load %s: %s", name, BSP_ErrorString(ret));
    }

    if (cl.bsp->checksum != Q_atoi(cl.configstrings[cl.csr.mapchecksum])) {
        if (cls.demo.playback) {
            Com_WPrintf("Local map version differs from demo: %i != %s\n",
                        cl.bsp->checksum, cl.configstrings[cl.csr.mapchecksum]);
        } else {
            Com_Error(ERR_DROP, "Local map version differs from server: %i != %s",
                      cl.bsp->checksum, cl.configstrings[cl.csr.mapchecksum]);
        }
    }

    for (i = 2; i < cl.csr.max_models; i++) {
        name = cl.configstrings[cl.csr.models + i];
        if (!name[0] && i != MODELINDEX_PLAYER) {
            break;
        }
        if (name[0] == '*')
            cl.model_clip[i] = BSP_InlineModel(cl.bsp, name);
        else
            cl.model_clip[i] = NULL;
    }

    /* Q2PRO-X 1.4 TZ #2 (E0) 2026-05-27 — build emissive light source cache
     * (SURF_LIGHT faces + light/info_player_* entities) for this map.
     * No-op when `gl_emissive_lights 0`, but the cache is built regardless
     * so toggling the cvar at runtime doesn't require a map reload. */
    CL_EmissiveLights_RebuildCache();
}

/*
=================
CL_RegisterVWepModels

Builds a list of visual weapon models
=================
*/
void CL_RegisterVWepModels(void)
{
    int         i;
    char        *name;

    cl.numWeaponModels = 1;
    strcpy(cl.weaponModels[0], "weapon.md2");

    // only default model when vwep is off
    if (!cl_vwep->integer) {
        return;
    }

    for (i = 2; i < cl.csr.max_models; i++) {
        name = cl.configstrings[cl.csr.models + i];
        if (!name[0] && i != MODELINDEX_PLAYER) {
            break;
        }
        if (name[0] != '#') {
            continue;
        }

        // special player weapon model
        Q_strlcpy(cl.weaponModels[cl.numWeaponModels++], name + 1, sizeof(cl.weaponModels[0]));

        if (cl.numWeaponModels == MAX_CLIENTWEAPONMODELS) {
            break;
        }
    }
}

/*
=================
CL_SetSky

=================
*/
void CL_SetSky(void)
{
    float       rotate = 0;
    int         autorotate = 1;
    vec3_t      axis;

    if (cl.csr.extended)
        sscanf(cl.configstrings[CS_SKYROTATE], "%f %d", &rotate, &autorotate);
    else
        rotate = Q_atof(cl.configstrings[CS_SKYROTATE]);

    if (sscanf(cl.configstrings[CS_SKYAXIS], "%f %f %f",
               &axis[0], &axis[1], &axis[2]) != 3) {
        Com_DPrintf("Couldn't parse CS_SKYAXIS\n");
        VectorClear(axis);
    }

    R_SetSky(cl.configstrings[CS_SKY], rotate, autorotate, axis);
}

/*
=================
CL_RegisterImage

Hack to handle RF_CUSTOMSKIN for remaster
=================
*/
static qhandle_t CL_RegisterImage(const char *s)
{
    // if it's in a subdir and has an extension, it's either a sprite or a skin
    // allow /some/pic.pcx escape syntax
    if (cl.csr.extended && *s != '/' && *s != '\\' && *COM_FileExtension(s)) {
        if (!FS_pathcmpn(s, CONST_STR_LEN("sprites/psx_flare")))
            return R_RegisterImage(s, IT_SPRITE, IF_DEFAULT_FLARE);

        if (!FS_pathcmpn(s, CONST_STR_LEN("sprites/")))
            return R_RegisterSprite(s);

        if (strchr(s, '/'))
            return R_RegisterSkin(s);
    }

    return R_RegisterTempPic(s);
}

/*
=================
CL_PrepRefresh

Call before entering a new level, or after changing dlls
=================
*/
void CL_PrepRefresh(void)
{
    int         i;
    char        *name;

    if (!cls.ref_initialized)
        return;
    if (!cl.mapname[0])
        return;     // no map loaded

    /* Q2PRO-X 1.5 AVFX Surface Materials — publish the resolved snapshot BEFORE
     * R_BeginRegistration so the refresh's load-time material prewarm (named
     * step 17) sees the requested state and links the evaluator inside the
     * prewarm window, never as a first-draw hitch. */
    {
        extern void CL_AVFX_SurfaceMaterials_PublishFrame(void);
        CL_AVFX_SurfaceMaterials_PublishFrame();
    }
    /* Q2PRO-X 1.5 AVFX Surface Volumes — the same ordering, and for the same
     * reason: Frame() resolves the generation for the new identity (it may do
     * nothing yet if the BSP is not up), then PublishFrame() hands the refresh
     * the requested state so named prewarm step 18 prepares inside the loading
     * window instead of on the first gameplay frame. */
    {
        extern void CL_AvfxSurfaceVolumes_Frame(void);
        extern void CL_AvfxSurfaceVolumes_PublishFrame(void);
        extern void CL_AvfxSurfaceVolumes_PrecacheReport(void);
        CL_AvfxSurfaceVolumes_Frame();
        CL_AvfxSurfaceVolumes_PublishFrame();
        /* One line per map load, mirroring the materials print above: the
         * cold-load contract is that a SAVED document is already requested
         * HERE, before registration, so named step 18 prepares under the
         * loading UI (PO 2026-08-15). */
        CL_AvfxSurfaceVolumes_PrecacheReport();
    }

    // register models, pics, and skins
    R_BeginRegistration(cl.mapname);

    CL_LoadState(LOAD_MODELS);

    CL_RegisterTEntModels();

    for (i = 2; i < cl.csr.max_models; i++) {
        name = cl.configstrings[cl.csr.models + i];
        if (!name[0] && i != MODELINDEX_PLAYER) {
            break;
        }
        if (name[0] == '#') {
            continue;
        }
        cl.model_draw[i] = R_RegisterModel(name);
        /* Registration is one long stretch with no frame in it, and the
         * music fade can only move when something calls it.  One gain write
         * per item is free next to loading a model. */
        S_Q2PX_MapLoadFadeApply();
    }

    /* TZ 2026-07-07 — cache the AVFX sky-spaceship MD2 handles here, inside the
     * R_BeginRegistration..R_EndRegistration window, so they survive the model
     * registration_sequence GC (a lazy per-frame register would be reaped). */
    CL_AVFX_RegisterModels();

    // Registration reclaims unreferenced images even on same-map
    // reconnects and consecutive demos, without restarting the renderer.
    AH_RegisterMedia();
    VI_BuildCache();
    CL_ModelGroup_BuildCache();

    CL_LoadState(LOAD_IMAGES);
    for (i = 1; i < cl.csr.max_images; i++) {
        name = cl.configstrings[cl.csr.images + i];
        if (!name[0]) {
            break;
        }
        cl.image_precache[i] = CL_RegisterImage(name);
        S_Q2PX_MapLoadFadeApply();
    }

    /* Q2PRO-X 2026-05-02 — register optional client-side pickup icon
     * overrides (i_armorshard / i_smallhealth / i_largehealth /
     * i_megahealth / w_grenades).  Missing assets are silent-OK
     * (IF_OPTIONAL); helper falls back to server-supplied pic. */
    Q2PROX_PickupIcons_RegisterMedia();
    LiveIT_RegisterMedia();     /* Q2PRO-X 1.5 — cache 2D item pics for the live strip */

    CL_LoadState(LOAD_CLIENTS);
    for (i = 0; i < MAX_CLIENTS; i++) {
        name = cl.configstrings[cl.csr.playerskins + i];
        if (!name[0]) {
            continue;
        }
        CL_LoadClientinfo(&cl.clientinfo[i], name);
    }

    CL_LoadClientinfo(&cl.baseclientinfo, "unnamed\\male/grunt");

    /* Q2PRO-X 2026-05-15 — rebuild the mod-local skin override
     * caches now that the renderer has registered every model and
     * skin for the current map / mod.  Override values resolved
     * outside a precache window would miss the actual handle
     * registration. */
    extern void MSO_RefreshCaches(void);
    MSO_RefreshCaches();

    // set sky textures and speed
    CL_SetSky();

    /* Map-load preparation is deliberately stock-only.  The AVFX effective
     * master remains closed until the first valid server frame, so HDR/stock
     * postprocess programs may settle here without constructing any AVFX CPU
     * or GPU resources against a transitioning color surface. */
    {
        extern int  R_ShaderPrewarmBegin(const char *reason);
        extern bool R_ShaderPrewarmStep(void);
        extern void R_ShaderPrewarmEnd(void);
        extern bool R_ShaderPrewarmProgressEnabled(void);
        extern bool R_ShaderPrewarmShouldRepaint(void);
        int total = R_ShaderPrewarmBegin("map_load");
        if (total > 0) {
            bool show = R_ShaderPrewarmProgressEnabled();
            /* P3 2026-06-07 — paint the bar at 0% / "Preparing shaders..."
             * BEFORE the first expensive compile/resource step.  The D4-F
             * restart fix removed the pre-loop repaint, so on a cold cache the
             * green bar only appeared once the late heavy named steps repainted
             * (~95%) — a frozen-looking load.  This restores the immediate 0%
             * paint so the bar is visible from the start. */
            if (show)
                CL_LoadState(LOAD_SHADERS);
            while (R_ShaderPrewarmStep()) {
                /* Shader prewarm is the longest stretch of a cold load - his
                 * log shows 2131 ms - and it repaints only occasionally, so
                 * the music fade would sit at one value across all of it and
                 * then jump.  One gain write per step costs nothing. */
                S_Q2PX_MapLoadFadeApply();
                if (show && R_ShaderPrewarmShouldRepaint())
                    CL_LoadState(LOAD_SHADERS);    // repaint with updated progress
            }
            /* The last named warmup returns false, so the loop body cannot
             * repaint its completed state.  Present one clean 100% loading
             * frame after all real warm draws have restored GL state and before
             * End deactivates the progress source.  This prevents EGL from
             * exposing a black handoff while sound/final registration finishes. */
            if (show)
                CL_LoadState(LOAD_SHADERS);
            R_ShaderPrewarmEnd();
        }
    }

    // the renderer can now free unneeded stuff
    R_EndRegistration();

    // clear any lines of console text
    Con_ClearNotify_f();

    SCR_UpdateScreen();

    // start the cd track
    OGG_Play();
}

/*
=================
CL_UpdateConfigstring

A configstring update has been parsed.
=================
*/
void CL_UpdateConfigstring(int index)
{
    const char *s = cl.configstrings[index];

    LiveIT_Configstring(index, s);

    if (index == cl.csr.maxclients) {
        cl.maxclients = Q_atoi(s);
        return;
    }

    if (index == cl.csr.airaccel) {
        cl.pmp.airaccelerate = cl.pmp.qwmode || Q_atoi(s);
        return;
    }

    if (index == cl.csr.models + 1) {
        if (!Com_ParseMapName(cl.mapname, s, sizeof(cl.mapname)))
            Com_Error(ERR_DROP, "%s: bad world model: %s", __func__, s);
        return;
    }

    if (index >= cl.csr.lights && index < cl.csr.lights + MAX_LIGHTSTYLES) {
        CL_SetLightStyle(index - cl.csr.lights, s);
        return;
    }

    if (cls.state < ca_precached) {
        return;
    }

    if (index >= cl.csr.models + 2 && index < cl.csr.models + cl.csr.max_models) {
        int i = index - cl.csr.models;

        cl.model_draw[i] = R_RegisterModel(s);
        if (*s == '*')
            cl.model_clip[i] = BSP_InlineModel(cl.bsp, s);
        else
            cl.model_clip[i] = NULL;
        VI_UpdateModelClass(i);
        CL_ModelGroup_UpdateModel(i);
        return;
    }

    if (index >= cl.csr.sounds && index < cl.csr.sounds + cl.csr.max_sounds) {
        cl.sound_precache[index - cl.csr.sounds] = S_RegisterSound(s);
        return;
    }

    if (index >= cl.csr.images && index < cl.csr.images + cl.csr.max_images) {
        cl.image_precache[index - cl.csr.images] = CL_RegisterImage(s);
        return;
    }

    if (index >= cl.csr.playerskins && index < cl.csr.playerskins + MAX_CLIENTS) {
        CL_LoadClientinfo(&cl.clientinfo[index - cl.csr.playerskins], s);
        return;
    }

    if (index == CS_CDTRACK) {
        OGG_Play();
        return;
    }

    if (index == CS_SKYROTATE || index == CS_SKYAXIS) {
        CL_SetSky();
        return;
    }
}
