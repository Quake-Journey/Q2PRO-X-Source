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
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
*/

/*
==============================================================================

MAPGEN-1 - the client's end of the Seam.

The generator does not live here and never will: contract 5.3 keeps it in a
separate process, and what the client links is the Controller that owns that
process, not the code that builds maps. This file is the whole of the client
side - four commands, a tick, and the printing of what came back.

--- Why a command and not only a menu -------------------------------------

Because a menu that drives something nobody can drive from the console is a
menu whose behaviour cannot be tested without a screen. The commands are the
product's own interface to the Seam; the menu will call them.

--- The off-state ---------------------------------------------------------

Contract 2.11: no worker, compiler or GPU context exists until the user starts
an operation. Creating the Controller starts nothing and ticking an idle one
does nothing, so this creates it once at startup and lets it sleep. What it
must NOT do is create it lazily on the first command, because then a failure to
create it would look like a failure of the command.

--- What it will not do ---------------------------------------------------

It does not decide whether a candidate is good. `MapGen_Observe` reports what
the Controller decided and this prints it. A client that second-guessed the
verdict would be a second oracle, and the two would disagree on the day it
mattered.

==============================================================================
*/

#include "client.h"

#if USE_MAPGEN

#include "common/mapgen.h"
#include "common/mapgen_process.h"
#include "common/mapgen_recipe.h"
#include "system/system.h"
#include "mapgen_client.h"

#include <stdio.h>
#include <stdlib.h>

static mapgen_t     *mapgen_seam;
/* Whether the end of the current job has been announced. One announcement per
   job: a window that reopened every frame could never be closed. */
static bool          mapgen_announced;
/* Below, beside the text it composes: the busy answer is given in three
   places and the first of them comes before the function. */
static void mapgen_say_running(void);
static void mapgen_show_progress(void);
/* What the running job is building, and when it was asked for: a player
   pressing the button again is asking about both. */
static char          mapgen_last_name[MAX_QPATH];
static unsigned      mapgen_started_ms;
static mapgen_job_id_t mapgen_watching;
static uint64_t      mapgen_seen;

/*
 * What the menu chooses, because a menu row cannot pass arguments.
 *
 * `mapgen_start` reads these and does exactly what typing the command with
 * arguments would do, which is what makes the button testable from a console.
 */
static cvar_t *mapgen_donor;
static cvar_t *mapgen_fidelity;
static cvar_t *mapgen_seed;

static cvar_t *mapgen_worker_path;
static cvar_t *mapgen_work_dir;
static cvar_t *mapgen_maps_dir;
static cvar_t *mapgen_snapshots_dir;
static cvar_t *mapgen_moddir;
static cvar_t *mapgen_compiler_path;

/*
 * The words a state has, for somebody reading a console.
 *
 * Not the enum's own spelling: `MAPGEN_STATE_DRAFT_VALIDATION` is a symbol and
 * "checking the draft" is what is happening.
 */
static const char *state_word(mapgen_state_t state)
{
    switch (state) {
    case MAPGEN_STATE_QUEUED:               return "queued";
    case MAPGEN_STATE_DISCOVERY:            return "looking at what is there";
    case MAPGEN_STATE_PREFLIGHT:            return "preflight";
    case MAPGEN_STATE_WARMUP:               return "warming up";
    case MAPGEN_STATE_ANALYSIS:             return "reading the donor";
    case MAPGEN_STATE_TRAINING:             return "training";
    case MAPGEN_STATE_SYNTHESIS:            return "building a candidate";
    case MAPGEN_STATE_DRAFT_COMPILE:        return "compiling the draft";
    case MAPGEN_STATE_DRAFT_VALIDATION:     return "checking the draft";
    case MAPGEN_STATE_FINAL_COMPILE:        return "compiling";
    case MAPGEN_STATE_FINAL_VALIDATION:     return "checking";
    case MAPGEN_STATE_VALIDATION:           return "validating";
    case MAPGEN_STATE_RECOVERING:           return "recovering";
    case MAPGEN_STATE_COMMITTING_SNAPSHOT:  return "committing the snapshot";
    case MAPGEN_STATE_COMMITTING_PROJECT:   return "committing the project";
    case MAPGEN_STATE_PUBLISHING_MAP:       return "publishing the map";
    case MAPGEN_STATE_FINALIZING_PROJECT:   return "finishing the project";
    case MAPGEN_STATE_COMMITTING_LIBRARY:   return "committing the library";
    case MAPGEN_STATE_DELETING_REVISION:    return "deleting the revision";
    case MAPGEN_STATE_FINALIZING_CATALOG:   return "finishing the catalog";
    case MAPGEN_STATE_CANCELLING:           return "cancelling";
    case MAPGEN_STATE_SUCCEEDED:            return "done";
    case MAPGEN_STATE_FAILED:               return "failed";
    case MAPGEN_STATE_CANCELLED:            return "cancelled";
    case MAPGEN_STATE_CRASHED:              return "the worker died";
    case MAPGEN_STATE_RECOVERY_REQUIRED:    return "needs recovery";
    case MAPGEN_STATE_COUNT:                break;
    }
    return "?";
}

/* Defined below, beside the command that first needed it. */
static bool lay_out_donor(const char *name);

/*
 * Make a directory and everything above it.
 *
 * A fresh install has never had a `q2pro-x/mapgen`, so creating
 * `mapgen/donors` in one call failed and the donor could not be written at
 * all - on the very map every anchor is measured on.
 */
static void make_path(const char *path)
{
    char work[MAX_OSPATH];
    Q_strlcpy(work, path, sizeof(work));
    for (char *at = work + 1; *at; at++) {
        if (*at != '/' && *at != '\\')
            continue;
        const char was = *at;
        *at = '\0';
        os_mkdir(work);
        *at = was;
    }
    os_mkdir(work);
}

/*
 * The lines of a summary worth reading out loud, in the order a player needs
 * them: what the verdict was, then what it was measured against, then where
 * the artifact is. The rest of the summary is counts for a report, and a
 * console that printed all eighteen would bury the one line that answers the
 * question.
 */
static const char *const mapgen_spoken_[] = {
    "result", "divergence", "target", "inband", "publishable", "bsp", NULL
};

static void mapgen_say_summary(const char *summary)
{
    for (const char *at = summary; at && *at; ) {
        const char *end = strchr(at, '\n');
        const size_t len = end ? (size_t)(end - at) : strlen(at);
        for (const char *const *key = mapgen_spoken_; *key; key++) {
            const size_t klen = strlen(*key);
            if (len > klen + 1 && !strncmp(at, *key, klen) && at[klen] == ' ') {
                Com_Printf("  %.*s\n", (int)len, at);
                break;
            }
        }
        if (!end)
            break;
        at = end + 1;
    }
}

static void mapgen_report(const mapgen_observation_t *o)
{
    Com_Printf("map generator: %s", state_word(o->view.state));
    if (o->view.percent)
        Com_Printf("  %u%%", o->view.percent);
    Com_Printf("\n");
    if (o->events_missed)
        Com_Printf("  (%u events were trimmed before this)\n",
                   o->events_missed);

    /*
     * What the Seam saw. A job that fails without staging a result has
     * nothing else to offer, and these were being retained and never read.
     */
    for (uint32_t i = 0; i < o->event_count; i++) {
        if (o->events[i].kind != MAPGEN_EVENT_DIAGNOSTIC)
            continue;
        const uint32_t code = o->events[i].code;
        if (code & MAPGEN_DIAG_WORKER_EXIT)
            Com_Printf("  the helper exited with %d\n",
                       (int)(int16_t)(code & 0xFFFF));
        else if (code == MAPGEN_DIAG_VERDICT_INCOMPLETE)
            Com_Printf("  the helper's verdict did not account for what it "
                       "did\n");
        else if (code == MAPGEN_DIAG_PUBLISH_FAILED)
            Com_Printf("  the map was built but could not be published into "
                       "the maps directory\n");
        else
            Com_Printf("  diagnostic %u\n", code);
    }

    /*
     * Why. A refusal that says only "failed" tells a player nothing about
     * whether their map was too close to its donor, trapped its spawns or
     * never compiled - and all three are in what the worker staged.
     */
    char summary[MAPGEN_SUMMARY_MAX];
    if (MapGen_Summary(mapgen_seam, o->view.id, summary, sizeof(summary)))
        mapgen_say_summary(summary);
}

/*
 * Ask for a map.
 *
 *   mapgen_generate <donor map> <fidelity> [seed] [name]
 *
 * The donor is a NAME, because the Controller resolves names under the
 * directories it was configured with and a command that took a path would be
 * a command that could name a file outside them.
 */
static void mapgen_generate_f(void)
{
    if (!mapgen_seam) {
        Com_Printf("the map generator is not available in this build\n");
        return;
    }
    if (Cmd_Argc() < 3) {
        Com_Printf("usage: mapgen_generate <donor map> <fidelity 0-100>"
                   " [seed] [name]\n"
                   "  fidelity 100 is the donor itself; 0 invents a map from"
                   " what was learned\n");
        return;
    }

    if (!lay_out_donor(Cmd_Argv(1)))
        return;

    mapgen_request_t request;
    memset(&request, 0, sizeof(request));
    request.kind = MAPGEN_REQ_GENERATE;
    Q_strlcpy(request.generate.donor_map, Cmd_Argv(1),
              sizeof(request.generate.donor_map));
    request.generate.fidelity = Q_atoi(Cmd_Argv(2));
    request.generate.seed = Cmd_Argc() > 3 ? (uint64_t)Q_atoi(Cmd_Argv(3)) : 1u;
    if (Cmd_Argc() > 4)
        Q_strlcpy(request.generate.map_name, Cmd_Argv(4),
                  sizeof(request.generate.map_name));
    else
        Q_snprintf(request.generate.map_name,
                   sizeof(request.generate.map_name), "q2mg_%08x",
                   (unsigned)(request.generate.seed & 0xFFFFFFFFu));
    request.generate.goal = 4;      /* free-for-all */

    mapgen_job_id_t id = MAPGEN_JOB_ID_NONE;
    const mapgen_submit_result_t r = MapGen_Submit(mapgen_seam, &request, &id);
    switch (r) {
    case MAPGEN_SUBMIT_ACCEPTED:
        mapgen_watching = id;
        mapgen_seen = 0;
        Q_strlcpy(mapgen_last_name, request.generate.map_name,
                  sizeof(mapgen_last_name));
        mapgen_started_ms = (unsigned)cls.realtime;
        mapgen_announced = false;
        Com_Printf("map generator: job %u, forking %s at fidelity %d\n",
                   (unsigned)id, request.generate.donor_map,
                   request.generate.fidelity);
        break;
    case MAPGEN_SUBMIT_BUSY:
        mapgen_say_running();
        break;
    default:
        Com_Printf("the map generator refused that request\n");
        break;
    }
}

/*
 * The anchors the contract names, and nothing between them.
 *
 * A fidelity of 63 is a number nobody has qualified: the schedule, the bands
 * and every measurement in the reports are about these six. Refusing the rest
 * is honest where rounding to the nearest would be a quiet lie about what was
 * run.
 */
static bool fidelity_is_an_anchor(int32_t f)
{
    return f == 100 || f == 90 || f == 75 || f == 50 || f == 25 || f == 0;
}

/*
 * Lay the donor out where a separate process can read it.
 *
 * The stock maps are inside pak0 and the worker is another process reading real
 * files, so a request naming q2dm1 - the map every anchor is measured on -
 * resolved to nothing. The client is the side whose filesystem knows about
 * paks, so it writes the map once into the work directory's `donors`, which is
 * the second place the Controller looks.
 *
 * Never into baseq2/maps: a generator that wrote into the install it reads
 * from would be changing its own donors.
 */
/*
 * `q2dm1` and `q2dm1.bsp` are the same map.
 *
 * One of them is what a person types and the other is what the filesystem
 * holds; refusing the first would be refusing the obvious spelling.
 */
static const char *donor_file_name(const char *name, char *out, size_t size)
{
    const size_t len = strlen(name);
    if (len > 4 && !Q_stricmp(name + len - 4, ".bsp"))
        return name;
    if (Q_snprintf(out, size, "%s.bsp", name) >= (int)size)
        return name;
    return out;
}

/* Is this map anywhere this installation can reach - loose beside the others,
   or inside a pak? */
static bool donor_exists(const char *file_name)
{
    char loose[MAX_OSPATH];
    if (Q_snprintf(loose, sizeof(loose), "%s/%s", mapgen_maps_dir->string,
                   file_name) < (int)sizeof(loose)
        && os_access(loose, F_OK) == 0)
        return true;

    char qpath[MAX_QPATH];
    if (Q_snprintf(qpath, sizeof(qpath), "maps/%s", file_name)
        >= (int)sizeof(qpath))
        return false;
    return FS_FileExists(qpath);
}

/*
 * The maps a request names, in order, with duplicates kept.
 *
 * Semicolons separate them and spaces around a name are not part of it. An
 * empty entry - `a;;b`, or a trailing separator - is skipped rather than
 * treated as a nameless map.
 */
#define MAPGEN_MAX_DONORS   32

static int donor_list(const char *text, char names[][MAX_QPATH], int max)
{
    int count = 0;
    const char *at = text;

    while (*at && count < max) {
        while (*at == ' ' || *at == ';')
            at++;
        if (!*at)
            break;
        const char *end = at;
        while (*end && *end != ';')
            end++;
        const char *last = end;
        while (last > at && last[-1] == ' ')
            last--;
        const size_t len = (size_t)(last - at);
        if (len && len < MAX_QPATH) {
            memcpy(names[count], at, len);
            names[count][len] = '\0';
            count++;
        }
        at = *end ? end + 1 : end;
    }
    return count;
}

/*
 * Every named map, or none of them.
 *
 * Checked before a job is submitted, because a list with one bad name in it is
 * a request nobody meant to make, and finding that out three states later -
 * after a compile has already run on the others - would be finding it out too
 * late. The refusal names the ones that are missing; it does not guess at what
 * was meant.
 */
static bool donors_are_installed(char names[][MAX_QPATH], int count)
{
    char missing[512];
    size_t at = 0;
    int absent = 0;

    missing[0] = '\0';
    for (int i = 0; i < count; i++) {
        char spelled[MAX_QPATH];
        const char *file = donor_file_name(names[i], spelled, sizeof(spelled));
        if (donor_exists(file))
            continue;
        absent++;
        if (at < sizeof(missing) - 1)
            at += Q_snprintf(missing + at, sizeof(missing) - at, "%s%s",
                             at ? ", " : "", names[i]);
    }
    if (!absent)
        return true;

    Com_Printf("not in this installation: %s\n", missing);

    const bool ru = CL_MenuRussianDisplayEnabled();
    char body[1024];
    Q_snprintf(body, sizeof(body),
               ru ? "%s\n\nЭтих карт нет в этой установке:\n%s\n\n"
                    "Ничего не запущено. Проверь имена и попробуй снова."
                  : "%s\n\nThese maps are not in this installation:\n%s\n\n"
                    "Nothing was started. Check the names and try again.",
               ru ? "Генерация не начата." : "The build did not start.",
               missing);
    UI_MapGen_Notice(ru ? "Карты не найдены" : "Maps not found", body);
    return false;
}

static bool lay_out_donor(const char *name)
{
    char loose[MAX_OSPATH];
    if (Q_snprintf(loose, sizeof(loose), "%s/%s", mapgen_maps_dir->string,
                   name) >= sizeof(loose))
        return false;
    if (os_access(loose, F_OK) == 0)
        return true;            /* already a file on disk; nothing to lay out */

    char qpath[MAX_QPATH];
    if (Q_snprintf(qpath, sizeof(qpath), "maps/%s", name) >= sizeof(qpath))
        return false;
    void *data = NULL;
    const int len = FS_LoadFile(qpath, &data);
    if (len <= 0 || !data) {
        Com_Printf("no map called %s in this installation\n", name);
        return false;
    }

    char target[MAX_OSPATH];
    if (Q_snprintf(target, sizeof(target), "%s/donors/%s",
                   mapgen_work_dir->string, name) >= sizeof(target)) {
        FS_FreeFile(data);
        return false;
    }
    /* The directory and everything above it, because nothing has been in it
       before. */
    char parent[MAX_OSPATH];
    Q_snprintf(parent, sizeof(parent), "%s/donors", mapgen_work_dir->string);
    make_path(parent);
    /* Written with the C library rather than the game's filesystem: this is a
       real path outside every search path, which is the whole point of it. */
    FILE *out = fopen(target, "wb");
    const bool wrote = out && fwrite(data, 1, (size_t)len, out) == (size_t)len;
    if (out)
        fclose(out);
    FS_FreeFile(data);
    if (!wrote)
        Com_Printf("could not lay %s out for the generator\n", name);
    return wrote;
}

/* The menu's start button: the same job, from the cvars it set. */
/*
 * Yes, start it.
 *
 * The answer re-enters the command with the question already answered, so the
 * checks above it - the donor list, the fidelity, the maps that must exist -
 * run exactly once and in one place.
 */
static bool mapgen_start_confirmed;

static void mapgen_start_anyway(void)
{
    mapgen_start_confirmed = true;
    Cbuf_AddText(&cmd_buffer, "mapgen_start\n");
}

static void mapgen_start_f(void)
{
    if (!mapgen_seam) {
        Com_Printf("the map generator is not available in this build\n");
        return;
    }
    if (!mapgen_donor->string[0]) {
        Com_Printf("choose a map to fork first (mapgen_donor)\n");
        return;
    }
    if (!mapgen_compiler_path->string[0]) {
        /* Said once, plainly, rather than as a failure three states later. */
        Com_Printf("the map compiler is not set: point mapgen_compiler at it"
                   " before building a map\n");
        return;
    }
    const int32_t fidelity = mapgen_fidelity->integer;
    if (!fidelity_is_an_anchor(fidelity)) {
        Com_Printf("fidelity %d is not one of the six the contract names"
                   " (100, 90, 75, 50, 25, 0)\n", fidelity);
        return;
    }

    /*
     * Fidelity zero invents a map out of what a corpus taught, so it needs a
     * snapshot - and this client names none, because nothing in the game can
     * train one yet. Submitted anyway it becomes "failed" three states later,
     * which tells the player nothing about the option they chose.
     */
    if (fidelity == 0) {
        Com_Printf("fidelity 0 invents a map from what was learned, and this "
                   "build cannot train a snapshot yet, so there is nothing to "
                   "invent from.\n"
                   "Choose 25 or higher to fork %s instead.\n",
                   mapgen_donor->string);
        return;
    }

    /*
     * Every map the box names, checked before anything runs.
     *
     * The box takes a list because an analysis learns from more than one map;
     * a fork uses the first, and says so rather than quietly ignoring the
     * rest.
     */
    /*
     * Ask before spending half an hour of the machine.
     *
     * After every check above, so the question is only ever asked about a
     * request that would actually run - being asked to confirm something that
     * is about to be refused would be worse than not asking.
     */
    const bool confirmed = mapgen_start_confirmed;
    mapgen_start_confirmed = false;

    char names[MAPGEN_MAX_DONORS][MAX_QPATH];
    const int count = donor_list(mapgen_donor->string, names,
                                 MAPGEN_MAX_DONORS);
    if (!count) {
        Com_Printf("choose a map to fork first (mapgen_donor)\n");
        return;
    }
    if (!donors_are_installed(names, count))
        return;
    if (count > 1)
        Com_Printf("this build forks ONE map at a time: using %s, and the "
                   "other %d will be used when several maps can be learned "
                   "from\n", names[0], count - 1);

    if (!confirmed) {
        const bool ru = CL_MenuRussianDisplayEnabled();
        char body[600];
        Q_snprintf(body, sizeof(body),
                   ru ? "Сборка %s с точностью %d может занять несколько "
                        "десятков минут.\n\nПожалуйста, подтверди, что хочешь "
                        "запустить процесс генерации."
                      : "Building from %s at fidelity %d can take tens of "
                        "minutes.\n\nPlease confirm that you want to start "
                        "the generation.",
                   names[0], fidelity);
        if (UI_MapGen_Confirm(ru ? "Запустить генерацию?"
                                 : "Start the generation?",
                              body, ru ? "Да" : "Yes", mapgen_start_anyway))
            return;                     /* the answer will come back here */
    }

    char spelled[MAX_QPATH];
    const char *donor = donor_file_name(names[0], spelled, sizeof(spelled));
    if (!lay_out_donor(donor))
        return;

    mapgen_request_t request;
    memset(&request, 0, sizeof(request));
    request.kind = MAPGEN_REQ_GENERATE;
    Q_strlcpy(request.generate.donor_map, donor,
              sizeof(request.generate.donor_map));
    request.generate.fidelity = fidelity;
    request.generate.seed = (uint64_t)(unsigned)mapgen_seed->integer;
    request.generate.goal = 4;
    Q_snprintf(request.generate.map_name, sizeof(request.generate.map_name),
               "q2mg_%08x", (unsigned)mapgen_seed->integer);

    mapgen_job_id_t id = MAPGEN_JOB_ID_NONE;
    const mapgen_submit_result_t r = MapGen_Submit(mapgen_seam, &request, &id);
    if (r == MAPGEN_SUBMIT_ACCEPTED) {
        mapgen_watching = id;
        mapgen_seen = 0;
        Q_strlcpy(mapgen_last_name, request.generate.map_name,
                  sizeof(mapgen_last_name));
        mapgen_started_ms = (unsigned)cls.realtime;
        mapgen_announced = false;
        Com_Printf("map generator: job %u, forking %s at fidelity %d\n",
                   (unsigned)id, request.generate.donor_map, fidelity);
        /* A build takes minutes. Somebody who pressed a button and saw nothing
           happen has no way to tell it started. */
        mapgen_show_progress();
    } else if (r == MAPGEN_SUBMIT_BUSY) {
        mapgen_say_running();
    } else {
        Com_Printf("the map generator refused that request\n");
    }
}

/*
 * The maps this generator has published.
 *
 * Found the way the `map` command finds them, so a map that is listed is a map
 * that will load; and found on disk rather than in this session's memory,
 * because a map built in an earlier session is no less yours.
 */
#define MAPGEN_PREFIX     "q2mg_"

static bool mapgen_has_certificates(const char *name)
{
    char path[MAX_OSPATH];
    if (Q_snprintf(path, sizeof(path), "%s/%s.certificates.txt",
                   mapgen_maps_dir->string, name) >= (int)sizeof(path))
        return false;
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    fclose(f);
    return true;
}

/* ---- the maps you built, as a list ---------------------------------------- */

/*
 * One row per map this generator published, newest first.
 *
 * Read from disk every time it is asked for - which is every frame the list is
 * drawn - so a map still being built moves along in front of whoever is
 * watching, and one built in an earlier session is there at all.
 */
static int mapgen_rows(mapgen_notice_row_t *out, int max)
{
    const bool ru = CL_MenuRussianDisplayEnabled();
    int64_t when[MGN_ROWS_MAX];
    int total = 0, n = 0;

    if (max > MGN_ROWS_MAX)
        max = MGN_ROWS_MAX;

    void **list = FS_ListFiles("maps", ".bsp",
                               FS_SEARCH_STRIPEXT | FS_SEARCH_EXTRAINFO,
                               &total);
    /* Newest first: the one somebody just built is the one they want. */
    for (int i = 0; i < total && n < max; i++) {
        const file_info_t *info = list[i];
        if (strncmp(info->name, MAPGEN_PREFIX, strlen(MAPGEN_PREFIX)))
            continue;
        Q_strlcpy(out[n].name, info->name, sizeof(out[n].name));
        out[n].building = false;
        Q_snprintf(out[n].status, sizeof(out[n].status), "%s",
                   mapgen_has_certificates(info->name)
                       ? (ru ? "готово" : "ready")
                       : (ru ? "готово, без сертификатов"
                             : "ready, no certificates"));
        when[n] = info->mtime;
        n++;
    }
    /* Newest first. Insertion sort over the times already in hand: the list is
       short, and a second pass over the file listing to look a time up again
       would be work for nothing. */
    for (int i = 1; i < n; i++) {
        mapgen_notice_row_t row = out[i];
        const int64_t t = when[i];
        int j = i - 1;
        while (j >= 0 && when[j] < t) {
            out[j + 1] = out[j];
            when[j + 1] = when[j];
            j--;
        }
        out[j + 1] = row;
        when[j + 1] = t;
    }
    FS_FreeList(list);

    /* And the one being built now, at the top, whether or not it has a file
       yet. */
    if (mapgen_seam && mapgen_last_name[0]) {
        mapgen_observation_t o;
        const mapgen_job_id_t id = MapGen_ActiveJob(mapgen_seam);
        if (id != MAPGEN_JOB_ID_NONE
            && MapGen_Observe(mapgen_seam, id, 0, &o) && !o.view.terminal) {
            for (int i = 0; i < n; i++)
                if (!strcmp(out[i].name, mapgen_last_name)) {
                    for (int j = i; j + 1 < n; j++)
                        out[j] = out[j + 1];
                    n--;
                    break;
                }
            if (n < max) {
                for (int i = n; i > 0; i--)
                    out[i] = out[i - 1];
                Q_strlcpy(out[0].name, mapgen_last_name, sizeof(out[0].name));
                Q_snprintf(out[0].status, sizeof(out[0].status),
                           ru ? "идёт, %u%%" : "building, %u%%",
                           (unsigned)o.view.percent);
                out[0].building = true;
                n++;
            }
        }
    }
    return n;
}

/* Chosen from the list: a map that is still being built has nothing to load
   yet, and says so rather than failing in the loader. */
static void mapgen_choose(const char *name)
{
    char path[MAX_OSPATH];
    if (Q_snprintf(path, sizeof(path), "%s/%s.bsp", mapgen_maps_dir->string,
                   name) < (int)sizeof(path)) {
        FILE *f = fopen(path, "rb");
        if (!f) {
            const bool ru = CL_MenuRussianDisplayEnabled();
            Com_Printf("%s is not finished yet\n", name);
            UI_MapGen_Notice(ru ? "Ещё не готово" : "Not finished yet",
                             ru ? "Эта карта ещё строится. Дождись, пока она "
                                  "станет готовой."
                                : "That map is still being built. Wait until "
                                  "it is ready.");
            return;
        }
        fclose(f);
    }
    Com_Printf("loading %s\n", name);
    Cbuf_AddText(&cmd_buffer, va("map %s\n", name));
}

static void mapgen_maps_f(void)
{
    if (!mapgen_maps_dir) {
        Com_Printf("the map generator is not available in this build\n");
        return;
    }

    int total = 0;
    void **list = FS_ListFiles("maps", ".bsp", FS_SEARCH_STRIPEXT, &total);
    int shown = 0;
    for (int i = 0; i < total; i++) {
        const char *name = list[i];
        if (strncmp(name, MAPGEN_PREFIX, strlen(MAPGEN_PREFIX)))
            continue;
        if (!shown)
            Com_Printf("maps built by this generator:\n");
        Com_Printf("  %s%s\n", name,
                   mapgen_has_certificates(name)
                       ? "" : "   (no certificates beside it)");
        shown++;
    }
    FS_FreeList(list);

    if (!shown) {
        Com_Printf("no maps have been built yet\n");
        return;
    }
    Com_Printf("play one with: mapgen_play <name>\n");

    /* And where the player is standing. The console keeps the same answer for
       a run that has no menu. */
    UI_MapGen_MapList(CL_MenuRussianDisplayEnabled() ? "Ваши карты"
                                                     : "Your maps",
                      mapgen_rows, mapgen_choose);
}

/*
 * Play one.
 *
 * With no argument it plays the one built most recently, because that is what
 * somebody who just watched a build finish is asking for.
 */
static void mapgen_play_f(void)
{
    if (!mapgen_maps_dir) {
        Com_Printf("the map generator is not available in this build\n");
        return;
    }

    const char *wanted = Cmd_Argc() > 1 ? Cmd_Argv(1) : NULL;
    char chosen[MAX_QPATH];
    chosen[0] = '\0';
    int64_t newest = 0;

    /* With the times, so "the one I just built" is a question the list can
       answer. */
    int total = 0;
    void **list = FS_ListFiles("maps", ".bsp",
                               FS_SEARCH_STRIPEXT | FS_SEARCH_EXTRAINFO,
                               &total);
    for (int i = 0; i < total; i++) {
        const file_info_t *info = list[i];
        const char *name = info->name;
        if (strncmp(name, MAPGEN_PREFIX, strlen(MAPGEN_PREFIX)))
            continue;
        if (wanted) {
            if (!Q_stricmp(name, wanted))
                Q_strlcpy(chosen, name, sizeof(chosen));
            continue;
        }
        if (!chosen[0] || info->mtime >= newest) {
            newest = info->mtime;
            Q_strlcpy(chosen, name, sizeof(chosen));
        }
    }
    FS_FreeList(list);

    if (!chosen[0]) {
        if (wanted)
            Com_Printf("%s is not one of the maps this generator built\n",
                       wanted);
        else
            Com_Printf("no maps have been built yet\n");
        return;
    }

    Com_Printf("loading %s\n", chosen);
    Cbuf_AddText(&cmd_buffer, va("map %s\n", chosen));
}

/*
 * Build that map again, from the record of how it was built.
 *
 * Not from the menu: the settings there are whatever they are now, and a
 * command that read them would produce a different map under the same name -
 * which is the exact thing contract 10 says a recipe exists to prevent.
 */
static void mapgen_again_f(void)
{
    if (!mapgen_seam) {
        Com_Printf("the map generator is not available in this build\n");
        return;
    }
    if (Cmd_Argc() < 2) {
        Com_Printf("usage: mapgen_again <name>   (mapgen_list shows them)\n");
        return;
    }

    const char *name = Cmd_Argv(1);
    char path[MAX_OSPATH];
    if (Q_snprintf(path, sizeof(path), "%s/%s.q2mgrec",
                   mapgen_maps_dir->string, name) >= (int)sizeof(path)) {
        Com_Printf("that name is too long\n");
        return;
    }

    FILE *f = fopen(path, "rb");
    if (!f) {
        Com_Printf("%s has no recipe beside it, so there is nothing to "
                   "repeat\n", name);
        return;
    }
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *bytes = size > 0 ? malloc((size_t)size) : NULL;
    const bool read = bytes && fread(bytes, 1, (size_t)size, f) == (size_t)size;
    fclose(f);
    if (!read) {
        free(bytes);
        Com_Printf("could not read the recipe for %s\n", name);
        return;
    }

    mapgen_recipe_t *recipe = NULL;
    const mapgen_recipe_result_t rr =
        MapGenRecipe_Open(bytes, (size_t)size, &recipe);
    free(bytes);
    if (rr != MAPGEN_RECIPE_OK) {
        Com_Printf("the recipe for %s is not one this build can read (%s)\n",
                   name, MapGenRecipe_ResultName(rr));
        return;
    }

    const char *donor = MapGenRecipe_Donor(recipe);
    if (!donor || !donor[0]) {
        Com_Printf("%s was not forked from a map, and this build can only "
                   "repeat forks\n", name);
        MapGenRecipe_Free(recipe);
        return;
    }

    /* The fidelity it was actually built at, from the recipe's own controls. */
    int fidelity = 100;
    const mapgen_recipe_control_t *control =
        MapGenRecipe_Control(recipe, "fidelity");
    if (control)
        fidelity = control->resolved;

    mapgen_request_t request;
    memset(&request, 0, sizeof(request));
    request.kind = MAPGEN_REQ_GENERATE;
    Q_strlcpy(request.generate.donor_map, donor,
              sizeof(request.generate.donor_map));
    request.generate.fidelity = fidelity;
    request.generate.seed = MapGenRecipe_Seed(recipe);
    request.generate.goal = (int32_t)MapGenRecipe_Goal(recipe);
    Q_strlcpy(request.generate.map_name, name,
              sizeof(request.generate.map_name));
    MapGenRecipe_Free(recipe);

    mapgen_job_id_t id = MAPGEN_JOB_ID_NONE;
    const mapgen_submit_result_t r = MapGen_Submit(mapgen_seam, &request, &id);
    if (r == MAPGEN_SUBMIT_ACCEPTED) {
        mapgen_watching = id;
        mapgen_seen = 0;
        Q_strlcpy(mapgen_last_name, request.generate.map_name,
                  sizeof(mapgen_last_name));
        mapgen_started_ms = (unsigned)cls.realtime;
        mapgen_announced = false;
        Com_Printf("map generator: job %u, rebuilding %s from its recipe "
                   "(%s at fidelity %d)\n", (unsigned)id, name, donor,
                   fidelity);
        mapgen_show_progress();
    } else if (r == MAPGEN_SUBMIT_BUSY) {
        mapgen_say_running();
    } else {
        Com_Printf("the map generator refused that request\n");
    }
}

/*
 * What this build is doing, in a player's terms.
 *
 * The stage, how far it says it has got, and how long it has been going - the
 * three things somebody watching is asking. The elapsed time is measured from
 * the submit rather than reported by the worker, because it is about waiting
 * rather than about work.
 *
 * It answers for a finished job too. The panel is live, so the moment the job
 * ends the window somebody left open says so instead of freezing on the last
 * stage it saw.
 */
static void mapgen_running_text(char *out, size_t size, bool ru)
{
    mapgen_observation_t o;
    mapgen_job_id_t id = MapGen_ActiveJob(mapgen_seam);
    if (id == MAPGEN_JOB_ID_NONE)
        id = mapgen_watching;

    if (id == MAPGEN_JOB_ID_NONE || !MapGen_Observe(mapgen_seam, id, 0, &o)) {
        Q_snprintf(out, size, "%s", ru ? "Сборка уже идёт."
                                       : "A build is already running.");
        return;
    }

    if (o.view.terminal) {
        const bool won = o.view.state == MAPGEN_STATE_SUCCEEDED;
        Q_snprintf(out, size,
                   won ? (ru ? "Карта готова: %s\n\n"
                               "Открой «Список построенных карт» или нажми "
                               "«Играть последнюю»."
                             : "The map is ready: %s\n\n"
                               "Open \"List the maps you built\" or press "
                               "\"Play the newest\".")
                       : (ru ? "Сборка %s не удалась.\n\n"
                               "Причина напечатана в консоли (~)."
                             : "The build of %s did not succeed.\n\n"
                               "The reason is printed on the console (~)."),
                   mapgen_last_name[0] ? mapgen_last_name : "?");
        return;
    }

    const unsigned seconds = mapgen_started_ms
        ? (unsigned)((cls.realtime - mapgen_started_ms) / 1000) : 0;
    char elapsed[64];
    if (seconds >= 60)
        Q_snprintf(elapsed, sizeof(elapsed), ru ? "%u мин %u с" : "%u min %u s",
                   seconds / 60, seconds % 60);
    else
        Q_snprintf(elapsed, sizeof(elapsed), ru ? "%u с" : "%u s", seconds);

    Q_snprintf(out, size,
               ru ? "Идёт сборка %s.\n\n"
                    "Этап: %s\n"
                    "Прогресс: %u%%\n"
                    "Идёт: %s\n\n"
                    "Это несколько минут. Можно закрыть это окно кнопкой ОК - "
                    "сборка продолжится, и когда закончится, окно вернётся "
                    "само."
                  : "Building %s.\n\n"
                    "Stage: %s\n"
                    "Progress: %u%%\n"
                    "Running for: %s\n\n"
                    "This takes a few minutes. You can close this with OK - "
                    "the build carries on, and the window comes back when it "
                    "is done.",
               mapgen_last_name[0] ? mapgen_last_name : "?",
               state_word(o.view.state), (unsigned)o.view.percent, elapsed);
}

/* The window, live. The console gets the same words for a run that has no
   menu to show them in. */
static void mapgen_show_progress(void)
{
    const bool ru = CL_MenuRussianDisplayEnabled();
    char text[512];
    mapgen_running_text(text, sizeof(text), ru);
    Com_Printf("%s\n", text);
    UI_MapGen_LiveNotice(ru ? "Генератор карт" : "Map generator",
                         mapgen_running_text);
}

/* Asking again while a build runs shows where it is now. */
static void mapgen_say_running(void)
{
    mapgen_show_progress();
}

/*
 * Quitting ends a running build, so it is asked about.
 *
 * The helper lives in a job object with KILL_ON_JOB_CLOSE: closing the game
 * kills it by design, and a build that has been running for ten minutes is
 * exactly the thing a player would not expect a window close to throw away.
 *
 * False means the quit was TAKEN OVER - the question is on screen and the
 * answer will finish the job. True means go ahead: no build, no menu to ask
 * in, or the player already said yes.
 */
static bool mapgen_quit_confirmed;

static void mapgen_quit_anyway(void)
{
    mapgen_quit_confirmed = true;
    Cbuf_AddText(&cmd_buffer, "quit\n");
}

bool Q2PROX_MapGen_MayQuit(void)
{
    if (mapgen_quit_confirmed || !mapgen_seam) {
        Com_DPrintf("mapgen: quit allowed (%s)\n",
                    mapgen_quit_confirmed ? "already confirmed"
                                          : "no generator");
        return true;
    }
    if (MapGen_ActiveJob(mapgen_seam) == MAPGEN_JOB_ID_NONE) {
        Com_DPrintf("mapgen: quit allowed (nothing is running)\n");
        return true;
    }

    const bool ru = CL_MenuRussianDisplayEnabled();
    char running[512], body[900];
    mapgen_running_text(running, sizeof(running), ru);
    Q_snprintf(body, sizeof(body),
               ru ? "%s\n\nЕсли закрыть игру сейчас, сборка прервётся и "
                    "карта не будет сохранена."
                  : "%s\n\nClosing the game now ends the build, and the map "
                    "is not saved.",
               running);

    Com_Printf("%s\n", body);
    /*
     * Asked where there is somewhere to ask.
     *
     * That is where a player who pressed Build is standing, and the answer
     * finishes the quit. Where there is none - a console, a bind, a window
     * closed during a map load - the reason is printed and the quit goes
     * through: holding a game open against somebody who typed `quit` is not a
     * decision this feature gets to make, and a refusal that came back every
     * frame would be a game that cannot be closed at all.
     */
    if (UI_MapGen_ConfirmUrgent(ru ? "Идёт сборка карты"
                                   : "A build is running",
                                body,
                                ru ? "Всё равно закрыть" : "Close anyway",
                                mapgen_quit_anyway)) {
        Com_DPrintf("mapgen: quit held for the answer\n");
        return false;                   /* the panel has it now */
    }
    Com_Printf(ru ? "Сборка прервана закрытием игры.\n"
                  : "The build is stopped by closing the game.\n");
    return true;
}

static void mapgen_status_f(void)
{
    if (!mapgen_seam) {
        Com_Printf("the map generator is not available in this build\n");
        return;
    }
    const mapgen_job_id_t id = mapgen_watching ? mapgen_watching
                                               : MapGen_ActiveJob(mapgen_seam);
    if (id == MAPGEN_JOB_ID_NONE) {
        Com_Printf("the map generator is idle\n");
        return;
    }
    mapgen_observation_t o;
    if (!MapGen_Observe(mapgen_seam, id, 0, &o)) {
        Com_Printf("job %u is not one this session knows\n", (unsigned)id);
        return;
    }
    mapgen_report(&o);
    /* The same window the build itself shows: two ways of asking the same
       question should not have two answers. */
    mapgen_show_progress();
}

static void mapgen_cancel_f(void)
{
    if (!mapgen_seam)
        return;
    const mapgen_job_id_t id = mapgen_watching ? mapgen_watching
                                               : MapGen_ActiveJob(mapgen_seam);
    if (id == MAPGEN_JOB_ID_NONE) {
        Com_Printf("nothing to cancel\n");
        return;
    }
    switch (MapGen_Cancel(mapgen_seam, id)) {
    case MAPGEN_CANCEL_ACCEPTED:
        Com_Printf("map generator: asked job %u to stop\n", (unsigned)id);
        break;
    case MAPGEN_CANCEL_TOO_LATE_COMMITTING:
        /* The honest answer, and the reason the result is typed: past the
           durable-commit boundary nothing can promise a rollback. */
        Com_Printf("too late: job %u is committing and cannot be undone\n",
                   (unsigned)id);
        break;
    default:
        Com_Printf("job %u is already over\n", (unsigned)id);
        break;
    }
}

void Q2PROX_MapGen_Init(void)
{
    if (mapgen_seam)
        return;

    /*
     * Where the product keeps the things a request names. Archived so a
     * packaged install can point them at itself, and defaulted to nothing
     * rather than to a guess: a Controller with no worker path refuses to
     * start one, which is better than starting the wrong one.
     */
    /*
     * Computed from the install, not left empty.
     *
     * The helper ships beside the executable and the maps are where the game
     * keeps its maps, so a person who opens the menu and presses Build gets a
     * generator rather than a Controller with no worker path.
     */
    /*
     * Absolute, because these are handed to another process.
     *
     * sys_basedir is "." and the worker runs with its own job directory as its
     * working directory, so a relative path that is right for the game points
     * at nothing for the process that has to open it.
     */
    char base[MAX_OSPATH];
#ifdef _WIN32
    if (!_fullpath(base, sys_basedir->string, sizeof(base)))
#else
    if (!realpath(sys_basedir->string, base))
#endif
        Q_strlcpy(base, sys_basedir->string, sizeof(base));
    char path[MAX_OSPATH];

    Q_snprintf(path, sizeof(path), "%s/q2pro-x-mapgen.exe", base);
    mapgen_worker_path = Cvar_Get("mapgen_worker", path, CVAR_NOSET);
    Q_snprintf(path, sizeof(path), "%s/" BASEGAME "/q2pro-x/mapgen", base);
    mapgen_work_dir = Cvar_Get("mapgen_workdir", path, CVAR_NOSET);
    Q_snprintf(path, sizeof(path), "%s/" BASEGAME "/maps", base);
    mapgen_maps_dir = Cvar_Get("mapgen_maps", path, CVAR_NOSET);
    Q_snprintf(path, sizeof(path), "%s/" BASEGAME "/q2pro-x/mapgen/snapshots",
               base);
    mapgen_snapshots_dir = Cvar_Get("mapgen_snapshots", path, CVAR_NOSET);
    Q_snprintf(path, sizeof(path), "%s/" BASEGAME, base);
    mapgen_moddir = Cvar_Get("mapgen_moddir", path, CVAR_NOSET);
    /*
     * The pinned compiler, built from the source this repository carries and
     * installed beside the other tools. Every divergence number and every
     * fidelity band is a statement about what THIS program does with a .map,
     * which is why it is built rather than downloaded.
     */
    Q_snprintf(path, sizeof(path), "%s/" BASEGAME "/q2pro-x/utils/q2tool.exe",
               base);
    mapgen_compiler_path = Cvar_Get("mapgen_compiler", path, CVAR_NOSET);

    mapgen_config_t config;
    memset(&config, 0, sizeof(config));
    config.worker_exe_path = mapgen_worker_path->string;
    config.work_dir = mapgen_work_dir->string;
    config.maps_dir = mapgen_maps_dir->string;
    config.snapshots_dir = mapgen_snapshots_dir->string;
    config.moddir = mapgen_moddir->string;
    config.compiler_path = mapgen_compiler_path->string;
    /* The worker's, not the engine's: this identifies the conversation, and
       a worker from another build of the protocol must not be trusted. */
    config.expected_build_id = MAPGEN_WORKER_BUILD_ID;

    /* Creating it starts NOTHING - no worker, no handle, no thread. That is
       contract 2.11 and it is why this can be done at startup. */
    mapgen_seam = MapGen_Create(&config);

    /* What the menu sets. Archived, because a person who chose a donor and a
       fidelity should find them there next time. */
    /* A map every installation has, so the page works the first time it is
       opened - and written the way a person writes it. The extension is the
       filesystem's business, not the player's. */
    mapgen_donor = Cvar_Get("mapgen_donor", "q2dm1", CVAR_ARCHIVE);
    mapgen_fidelity = Cvar_Get("mapgen_fidelity", "75", CVAR_ARCHIVE);
    mapgen_seed = Cvar_Get("mapgen_seed", "1", CVAR_ARCHIVE);

    Cmd_AddCommand("mapgen_start", mapgen_start_f);
    Cmd_AddCommand("mapgen_generate", mapgen_generate_f);
    Cmd_AddCommand("mapgen_status", mapgen_status_f);
    Cmd_AddCommand("mapgen_cancel", mapgen_cancel_f);
    /* NOT "mapgen_maps": that name is already the cvar holding the maps
   directory, and a command sharing a cvar's name is a command nobody
   can call - the console answers with the cvar. */
    Cmd_AddCommand("mapgen_list", mapgen_maps_f);
    Cmd_AddCommand("mapgen_play", mapgen_play_f);
    Cmd_AddCommand("mapgen_again", mapgen_again_f);
}

void Q2PROX_MapGen_Shutdown(void)
{
    Cmd_RemoveCommand("mapgen_start");
    Cmd_RemoveCommand("mapgen_generate");
    Cmd_RemoveCommand("mapgen_status");
    Cmd_RemoveCommand("mapgen_cancel");

    /* Destroying it stops any worker it owns; after this nothing it started is
       running, which is the promise the process teardown relies on. */
    MapGen_Destroy(mapgen_seam);
    mapgen_seam = NULL;
    mapgen_watching = MAPGEN_JOB_ID_NONE;
}

/*
 * One pump per client frame.
 *
 * Nonblocking by contract, and on an idle Controller it does nothing at all -
 * so this costs a call and a branch when nobody is generating anything.
 */
void Q2PROX_MapGen_Frame(void)
{
    if (!mapgen_seam)
        return;
    MapGen_Tick(mapgen_seam);

    if (mapgen_watching == MAPGEN_JOB_ID_NONE)
        return;

    mapgen_observation_t o;
    if (!MapGen_Observe(mapgen_seam, mapgen_watching, mapgen_seen, &o))
        return;
    for (uint32_t i = 0; i < o.event_count; i++) {
        mapgen_seen = o.events[i].sequence;
        if (o.events[i].kind == MAPGEN_EVENT_STATE)
            Com_Printf("map generator: %s\n",
                       state_word(o.events[i].state));
    }
    if (o.view.terminal) {
        mapgen_report(&o);
        /*
         * The finish comes back to the player.
         *
         * Whoever closed the progress window is exactly the person who would
         * otherwise never learn that the build ended or what the map is
         * called, and the console they would have to open for that is behind
         * the menu they are standing in.
         */
        if (!mapgen_announced) {
            mapgen_announced = true;
            const bool ru = CL_MenuRussianDisplayEnabled();
            char text[512];
            mapgen_running_text(text, sizeof(text), ru);
            UI_MapGen_Notice(o.view.state == MAPGEN_STATE_SUCCEEDED
                                 ? (ru ? "Карта готова" : "The map is ready")
                                 : (ru ? "Сборка не удалась"
                                       : "The build did not succeed"),
                             text);
        }
        mapgen_watching = MAPGEN_JOB_ID_NONE;
    }
}

#else

/* Distribution profile only. Keep the full implementation above for the
 * accepted MAPGEN integration; no commands, cvars or workers exist here. */
#include "mapgen_client.h"
void Q2PROX_MapGen_Init(void) {}
void Q2PROX_MapGen_Frame(void) {}
void Q2PROX_MapGen_Shutdown(void) {}
bool Q2PROX_MapGen_MayQuit(void) { return true; }

#endif
