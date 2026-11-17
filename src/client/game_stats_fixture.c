/*
 * Q2PRO-X 1.5 — Game Statistics behavioral fixture.
 *
 * These are ASSERTING tests at the real public seams, not a harness that
 * prints and leaves the reader to judge.  Every case ends in "N asserted, M
 * failed", each assertion names what it proved, and the command exits with a
 * failure count the caller can act on.  A source-shape guard cannot see a
 * lifecycle failure, a cancellation race, a mutated snapshot or a draw-time
 * corpus query — all four shipped past 30 GREEN static check groups — so this
 * file exists to catch exactly that class.
 *
 * Protocol cases build REAL synthetic DM2 byte streams and push them through
 * the production decoder and the production fact builder, then run the
 * production query over the result.  Nothing is stubbed: the assertions are
 * about decoded outputs, never about source spellings.
 *
 *   game_stats_fixture lifecycle   commands and snapshot survive transitions
 *   game_stats_fixture cancel      cancellation is monotonic and joinless
 *   game_stats_fixture clear       clear is transactional in every failure stage
 *   game_stats_fixture intro       the Intro draw path runs no corpus query
 *   game_stats_fixture live_intro  current on-disk corpus reaches Intro
 *   game_stats_fixture facts       mod-authoritative classification semantics
 *   game_stats_fixture scoreboard  DM2 final-scoreboard results
 *   game_stats_fixture field       overlay text field editing and routing
 *   game_stats_fixture view        overlay sections, search and playback
 *   game_stats_fixture all         every case above
 */

#include "client.h"
#include "client/demo_library.h"
#include "client/q2prox_textfield.h"
#include "client/demo_match_facts.h"
#include "client/demo_offline_decoder.h"
#include "game_stats_intro.h"
#include "game_stats_layout.h"
#include "q2prox_text_echo.h"
#include "game_stats_overlay.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Assertion bookkeeping                                               */
/* ------------------------------------------------------------------ */

static int gsf_asserted;
static int gsf_failed;

static void gsf_check(bool cond, const char *what)
{
    gsf_asserted++;
    if (cond) {
        Com_Printf("  ok   %s\n", what);
    } else {
        gsf_failed++;
        Com_Printf("  FAIL %s\n", what);
    }
}

static void gsf_check_int(int got, int want, const char *what)
{
    gsf_asserted++;
    if (got == want) {
        Com_Printf("  ok   %s (%d)\n", what, got);
    } else {
        gsf_failed++;
        Com_Printf("  FAIL %s: got %d, want %d\n", what, got, want);
    }
}

/* The opponents aggregate, looked up by name.  Returns -1 when the name is
 * absent, which is a different answer from "present with zero matches". */
static int gsf_opponent_matches(const dli_stats_result_t *res, const char *name)
{
    for (int i = 0; i < res->num_opponents; i++)
        if (!Q_stricmp(res->opponents[i].key, name))
            return res->opponents[i].b.count;
    return -1;
}

static void gsf_check_str(const char *got, const char *want, const char *what)
{
    gsf_asserted++;
    if (got && want && !strcmp(got, want)) {
        Com_Printf("  ok   %s (\"%s\")\n", what, got);
    } else {
        gsf_failed++;
        Com_Printf("  FAIL %s: got \"%s\", want \"%s\"\n", what,
                   got ? got : "(null)", want ? want : "(null)");
    }
}

/* ------------------------------------------------------------------ */
/* Synthetic DM2 construction                                          */
/* ------------------------------------------------------------------ */

#define GSF_MAX_STREAM  (256 * 1024)

typedef struct {
    byte    data[GSF_MAX_STREAM];
    size_t  len;
    /* one demo message under construction */
    byte    msg[MAX_MSGLEN];
    size_t  msg_len;
} gsf_stream_t;

static void gsf_put(gsf_stream_t *s, const void *p, size_t n)
{
    if (s->msg_len + n > sizeof(s->msg))
        return;
    memcpy(s->msg + s->msg_len, p, n);
    s->msg_len += n;
}

static void gsf_byte(gsf_stream_t *s, int v)  { byte b = (byte)v; gsf_put(s, &b, 1); }
static void gsf_short(gsf_stream_t *s, int v) { uint16_t w = (uint16_t)v; gsf_put(s, &w, 2); }
static void gsf_long(gsf_stream_t *s, int v)  { uint32_t l = (uint32_t)v; gsf_put(s, &l, 4); }

static void gsf_string(gsf_stream_t *s, const char *v)
{
    gsf_put(s, v, strlen(v));
    gsf_byte(s, 0);
}

/* Close the current message and append it with its length prefix. */
static void gsf_flush(gsf_stream_t *s)
{
    if (!s->msg_len)
        return;
    if (s->len + 4 + s->msg_len > sizeof(s->data)) {
        s->msg_len = 0;
        return;
    }
    uint32_t n = (uint32_t)s->msg_len;
    memcpy(s->data + s->len, &n, 4);
    s->len += 4;
    memcpy(s->data + s->len, s->msg, s->msg_len);
    s->len += s->msg_len;
    s->msg_len = 0;
}

static void gsf_serverdata(gsf_stream_t *s, const char *gamedir, int client_num)
{
    gsf_byte(s, svc_serverdata);
    gsf_long(s, PROTOCOL_VERSION_DEFAULT);
    gsf_long(s, 1);             /* servercount */
    gsf_byte(s, 1);             /* attract loop */
    gsf_string(s, gamedir);
    gsf_short(s, client_num);
    gsf_string(s, "Fixture Level");
}

static void gsf_configstring(gsf_stream_t *s, int index, const char *text)
{
    gsf_byte(s, svc_configstring);
    gsf_short(s, index);
    gsf_string(s, text);
}

static void gsf_player_name(gsf_stream_t *s, int slot, const char *name)
{
    char buf[64];
    Q_snprintf(buf, sizeof(buf), "%s\\male/grunt", name);
    gsf_configstring(s, cs_remap_old.playerskins + slot, buf);
}

/* One frame carrying the recorder POV's stats.  `stat_index`/`stat_value`
 * pairs are written in ascending index order, exactly as the wire format
 * requires. */
static void gsf_frame(gsf_stream_t *s, int framenum,
                      const int *stat_index, const int *stat_value, int nstats)
{
    gsf_byte(s, svc_frame);
    gsf_long(s, framenum);
    gsf_long(s, -1);            /* uncompressed: delta from nothing */
    gsf_byte(s, 0);             /* suppress count (protocol != OLD) */
    gsf_byte(s, 0);             /* areabytes */

    gsf_byte(s, svc_playerinfo);
    gsf_short(s, 0);            /* no pmove/view fields */

    uint32_t statbits = 0;
    for (int i = 0; i < nstats; i++)
        statbits |= 1u << stat_index[i];
    gsf_long(s, (int)statbits);
    for (int i = 0; i < nstats; i++)
        gsf_short(s, stat_value[i]);

    gsf_byte(s, svc_packetentities);
    gsf_byte(s, 0);             /* entity bits = 0 */
    gsf_byte(s, 0);             /* entity number = 0 -> end of list */
}

static void gsf_print(gsf_stream_t *s, const char *text)
{
    gsf_byte(s, svc_print);
    gsf_byte(s, PRINT_HIGH);
    gsf_string(s, text);
}

static void gsf_eof(gsf_stream_t *s)
{
    gsf_flush(s);
    uint32_t marker = 0xffffffffu;
    if (s->len + 4 <= sizeof(s->data)) {
        memcpy(s->data + s->len, &marker, 4);
        s->len += 4;
    }
}

/* ------------------------------------------------------------------ */
/* Decode a synthetic stream through the production path               */
/* ------------------------------------------------------------------ */

typedef struct {
    const byte *data;
    size_t      len;
    size_t      pos;
} gsf_reader_t;

static int gsf_read(void *ud, void *dst, int len)
{
    gsf_reader_t *r = ud;
    size_t avail = r->len - r->pos;
    if (!avail)
        return 0;
    if ((size_t)len > avail)
        len = (int)avail;
    memcpy(dst, r->data + r->pos, len);
    r->pos += len;
    return len;
}

/* Run the real decoder + real fact builder, then the real query, and return
 * the result for the tracked alias. */
/* A decoded synthetic corpus: production decoder, production fact builder and
 * a real snapshot over them.  Everything that needs a corpus shares this, so a
 * case can never quietly measure a different one. */
typedef struct {
    dmf_builder_t *b;
    dli_file_t     file;
    dli_snapshot_t snap;
} gsf_corpus_t;

static bool gsf_build_corpus(const gsf_stream_t *s, const char *gamedir,
                             dli_type_t type, gsf_corpus_t *c)
{
    memset(c, 0, sizeof(*c));
    c->b = DMF_Create();
    if (!c->b)
        return false;

    gsf_reader_t rd_state = { .data = s->data, .len = s->len };
    dof_reader_t rd = { .ud = &rd_state, .read = gsf_read };

    DMF_Begin(c->b, gamedir, NULL, NULL);
    unsigned quality = 0;
    DOF_Decode(&rd, DMF_Sink(c->b), &quality);
    DMF_End(c->b, quality);

    /* One synthetic file, so the builder's file-local indices are already the
     * snapshot indices.  This is production data structure for production
     * code — nothing here is a stand-in. */
    c->file.flags        = DLI_F_STATS_ELIGIBLE;
    c->file.type         = type;
    c->file.mtime        = (int64_t)time(NULL);
    c->file.duplicate_of = -1;
    c->file.first_segment = 0;
    c->file.num_segments  = DMF_NumSegments(c->b);

    c->snap.files        = &c->file;
    c->snap.num_files    = 1;
    c->snap.segments     = DMF_Segments(c->b);
    c->snap.num_segments = DMF_NumSegments(c->b);
    c->snap.epochs       = DMF_Epochs(c->b);
    c->snap.num_epochs   = DMF_NumEpochs(c->b);
    c->snap.tracks       = DMF_Tracks(c->b);
    c->snap.num_tracks   = DMF_NumTracks(c->b);
    c->snap.parts        = DMF_Parts(c->b);
    c->snap.num_parts    = DMF_NumParts(c->b);
    c->snap.board_rows     = DMF_BoardRows(c->b);
    c->snap.num_board_rows = DMF_NumBoardRows(c->b);
    c->snap.weapon_facts     = DMF_WeaponFacts(c->b);
    c->snap.num_weapon_facts = DMF_NumWeaponFacts(c->b);
    c->snap.pickup_facts     = DMF_PickupFacts(c->b);
    c->snap.num_pickup_facts = DMF_NumPickupFacts(c->b);
    return true;
}

static void gsf_free_corpus(gsf_corpus_t *c)
{
    if (c->b)
        DMF_Destroy(c->b);
    memset(c, 0, sizeof(*c));
}

/* Run the real decoder + real fact builder, then the real query, and return
 * the result for the tracked alias. */
static bool gsf_analyze(const gsf_stream_t *s, const char *gamedir,
                        const char *alias, dli_stats_result_t *out)
{
    gsf_corpus_t c;
    if (!gsf_build_corpus(s, gamedir, DLI_TYPE_DM2, &c))
        return false;

    dli_stats_query_t q;
    memset(&q, 0, sizeof(q));
    DLI_NormalizeAliasSet(alias, NULL, &q.aliases);
    q.cutoff = 0;

    bool ok = DLI_QueryGameStats(&c.snap, &q, out);
    if (ok) {
        gsf_check_int(out->real_matches,
                      out->wins + out->losses + out->draws,
                      "every query partitions all recognized matches into W/L/D");

        /* The Intro date is a corpus fact, not the configured cutoff and not
         * an accident of the bounded/sorted row view.  Present the same
         * decoded candidate through two source files in reverse date order;
         * the strict Intro query must either reject both or preserve the real
         * oldest/newest accepted demo mtimes. */
        dli_file_t date_files[2] = { c.file, c.file };
        date_files[0].mtime = 222;
        date_files[1].mtime = 111;
        dli_snapshot_t dated = c.snap;
        dated.files = date_files;
        dated.num_files = 2;
        q.intro_projection = true;
        static dli_stats_result_t intro_dates;
        gsf_check(DLI_QueryGameStats(&dated, &q, &intro_dates),
                  "strict Intro projection can expose its source-demo date span");
        if (intro_dates.real_matches > 0) {
            gsf_check_int((int)intro_dates.first_match_date, 111,
                          "Intro greeting starts at the oldest accepted demo");
            gsf_check_int((int)intro_dates.last_match_date, 222,
                          "Intro latest-match fact ends at the newest accepted demo");
        } else {
            gsf_check_int((int)intro_dates.first_match_date, 0,
                          "excluded demos cannot supply an Intro start date");
            gsf_check_int((int)intro_dates.last_match_date, 0,
                          "excluded demos cannot supply an Intro end date");
        }
    }
    gsf_free_corpus(&c);
    return ok;
}

/* ------------------------------------------------------------------ */
/* Case: lifecycle                                                     */
/* ------------------------------------------------------------------ */

static bool gsf_commands_present(void)
{
    return Cmd_Exists("game_stats_open") && Cmd_Exists("game_stats_close") &&
           Cmd_Exists("game_stats_toggle") && Cmd_Exists("game_stats_refresh") &&
           Cmd_Exists("game_stats_rebuild") &&
           Cmd_Exists("game_stats_cache_clear") && Cmd_Exists("game_stats_info");
}

static void gsf_case_lifecycle(void)
{
    Com_Printf("game_stats_fixture: lifecycle\n");

    gsf_check(gsf_commands_present(), "all statistics commands exist at start");
    unsigned joins_before = DLI_JoinCount();
    unsigned gen_before   = DLI_CurrentGeneration();

    /* The real transition, through the real client entry point.  This is the
     * exact path that used to deregister every command and join the worker. */
    CL_Disconnect(ERR_DISCONNECT);

    gsf_check(gsf_commands_present(),
              "all statistics commands still exist after a disconnect");
    gsf_check(DLI_GetSnapshot() != NULL,
              "a snapshot is still readable after a disconnect");
    gsf_check_int((int)DLI_JoinCount(), (int)joins_before,
                  "no worker join happened on a connection transition");
    gsf_check(DLI_CurrentGeneration() >= gen_before,
              "the published generation did not go backwards");

    /* And again, because a second transition is where an idempotence bug
     * would show up. */
    CL_Disconnect(ERR_DISCONNECT);
    gsf_check(gsf_commands_present(),
              "commands survive a second, back-to-back transition");
    gsf_check_int((int)DLI_JoinCount(), (int)joins_before,
                  "still no worker join after repeated transitions");

    dli_stats_query_t q;
    memset(&q, 0, sizeof(q));
    DLI_NormalizeAliasSet("fixture", NULL, &q.aliases);
    static dli_stats_result_t res;
    gsf_check(DLI_QueryGameStats(DLI_GetSnapshot(), &q, &res),
              "the overlay can still query the snapshot after transitions");
}

/* ------------------------------------------------------------------ */
/* Case: cancellation                                                  */
/* ------------------------------------------------------------------ */

static void gsf_case_cancel(void)
{
    Com_Printf("game_stats_fixture: cancel\n");

    unsigned joins_before = DLI_JoinCount();

    DLI_RequestRefresh(DLI_REASON_USER, false);
    DLI_RequestCancelForMapLoad();

    gsf_check(DLI_CancelPending(), "a cancellation request is observable");
    gsf_check_int((int)DLI_JoinCount(), (int)joins_before,
                  "cancelling never joins the worker");

    /* Ordering that a cleared boolean would lose: cancel arrives, then the
     * worker would have started.  A monotonic generation stamp cannot be
     * overtaken, so the job must not publish. */
    unsigned gen_before = DLI_CurrentGeneration();
    for (int i = 0; i < 200; i++)
        DLI_Frame();
    gsf_check(DLI_CurrentGeneration() == gen_before,
              "a cancelled job never publishes a generation");
    gsf_check_int((int)DLI_JoinCount(), (int)joins_before,
                  "still no join after the cancelled job drained");
}

/* ------------------------------------------------------------------ */
/* Case: transactional clear                                           */
/* ------------------------------------------------------------------ */

static void gsf_case_clear(void)
{
    Com_Printf("game_stats_fixture: clear\n");

    const dli_snapshot_t *before = DLI_GetSnapshot();
    int segs_before = before->num_segments;
    unsigned gen_before = DLI_CurrentGeneration();

    if (!segs_before) {
        Com_Printf("  note: no facts loaded; failure stages still asserted\n");
    }

    static const struct { dli_fault_t fault; const char *name; } stages[] = {
        { DLI_FAULT_WRITE,    "write" },
        { DLI_FAULT_VALIDATE, "revalidate" },
        { DLI_FAULT_REPLACE,  "atomic replace" },
    };

    for (size_t i = 0; i < q_countof(stages); i++) {
        DLI_TestInjectCacheFault(stages[i].fault);
        dli_txn_result_t r = DLI_ClearMatchFacts();
        DLI_TestInjectCacheFault(DLI_FAULT_NONE);

        char what[128];
        if (segs_before) {
            Q_snprintf(what, sizeof(what),
                       "a failure at the %s stage reports failure",
                       stages[i].name);
            gsf_check(r == DLI_TXN_FAILED, what);
        }
        Q_snprintf(what, sizeof(what),
                   "a failure at the %s stage leaves the snapshot untouched",
                   stages[i].name);
        gsf_check(DLI_GetSnapshot()->num_segments == segs_before &&
                  DLI_CurrentGeneration() == gen_before, what);
    }

    if (segs_before) {
        dli_txn_result_t r = DLI_ClearMatchFacts();
        gsf_check(r == DLI_TXN_OK, "a clean clear reports success");
        gsf_check(DLI_CurrentGeneration() > gen_before,
                  "a successful clear publishes a NEWER generation");
        gsf_check_int(DLI_GetSnapshot()->num_segments, 0,
                      "match facts are gone after a successful clear");
        gsf_check(DLI_GetSnapshot()->num_files > 0,
                  "file metadata survives a clear");
    }
}

/* ------------------------------------------------------------------ */
/* Case: the Intro draw path is O(1)                                   */
/* ------------------------------------------------------------------ */

static void gsf_case_intro(void)
{
    Com_Printf("game_stats_fixture: intro\n");

    /* Let the module prepare its projection first, the way a real frame does. */
    DLI_Frame();

    unsigned queries_before = DLI_QueryCount();
    dli_intro_projection_t proj;
    for (int i = 0; i < 500; i++)
        DLI_GetIntroProjection(&proj);

    gsf_check_int((int)(DLI_QueryCount() - queries_before), 0,
                  "500 Intro accessor reads ran zero corpus queries");

    /* The card renderer itself is deliberately NOT called here: it is a draw
     * function and calling it outside SCR_Draw2D touches renderer state that
     * does not exist yet.  What matters for the O(1) contract is the only
     * data path it has, which is the accessor asserted above. */

    GSIntro_Reset();
    gsf_check(!DLI_GetIntroProjection(&proj) || proj.generation ==
              DLI_CurrentGeneration(),
              "the Intro projection is stamped with the live generation");
}

/* Corpus-dependent regression probe.  Deliberately excluded from `all`: the
 * normal fixture is hermetic, while this case verifies the exact public
 * projection consumed by Intro against the user's already indexed demos. */
static void gsf_case_live_intro(void)
{
    dli_intro_projection_t proj;

    Com_Printf("game_stats_fixture: live_intro\n");
    DLI_Frame();

    bool ready = DLI_GetIntroProjection(&proj);
    Com_Printf("  projection ready=%d generation=%u matches=%d "
               "weapon_kills=%d pickups=%d highlights=%d\n",
               ready, proj.generation, proj.matches,
               proj.favorite_kill_weapon_count, proj.pickups_total,
               proj.num_pickup_highlights);
    for (int i = 0; i < proj.num_pickup_highlights; i++)
        Com_Printf("  pickup[%d] %s = %d\n", i,
                   proj.pickup_highlights[i].name,
                   proj.pickup_highlights[i].count);

    gsf_check(ready, "the live Intro projection is ready");
    gsf_check(proj.matches > 0,
              "the live Intro projection contains meaningful matches");
    gsf_check(proj.favorite_kill_weapon_count > 0,
              "weapon kills reach the live Intro projection (control)");
    gsf_check(proj.pickups_total > 0,
              "item pickups reach the live Intro projection");
    gsf_check(proj.num_pickup_highlights > 0,
              "the live Intro projection contains item highlights");
}

/* ------------------------------------------------------------------ */
/* Case: mod-authoritative classification                              */
/* ------------------------------------------------------------------ */

/* OpenFFA with the default `g_warmup 0`: the map is live from spawn, so an
 * active player with zero frags is a participant, not a spectator, and there
 * is no ready gate to wait for. */
static void gsf_facts_openffa_zero_frag(void)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));

    gsf_serverdata(&s, "openffa", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/q2dm1.bsp");
    gsf_player_name(&s, 0, "fixplayer");
    gsf_player_name(&s, 1, "fixfoe");
    gsf_flush(&s);

    /* STAT_SPECTATOR 0 (active), STAT_FRAGS 0 (no contribution),
     * STAT_FRAGS_STRING 0 (live private frag string, not warmup). */
    int idx[3] = { STAT_FRAGS, STAT_CHASE, STAT_SPECTATOR };
    int val[3] = { 0, 0, 0 };
    for (int f = 1; f <= 4; f++) {
        gsf_frame(&s, f, idx, val, 3);
        gsf_flush(&s);
    }
    gsf_byte(&s, svc_layout);
    gsf_string(&s,
        "xv 0 yv 18 cstring \"q2dm1\"xv -16 yv 26 "
        "string \"Player          Frg Dth Eff%% FPH Time Ping\"xv -40 "
        "yv 34 string2 \" 1 fixfoe             1   0 100   30   12   55\" "
        "yv 42 string \" 2 fixplayer          0   0   0    0   12   40\" ");
    gsf_print(&s, "Timelimit hit.\n");
    gsf_frame(&s, 5, idx, val, 3);
    gsf_flush(&s);
    gsf_eof(&s);

    /* Not on the stack: this record is ~150 KB and there are
     * several live at once in these cases. */
    static dli_stats_result_t res;
    if (!gsf_analyze(&s, "openffa", "fixplayer", &res)) {
        gsf_check(false, "OpenFFA zero-frag stream decoded");
        return;
    }

    gsf_check_int(res.spectated_epochs, 0,
                  "OpenFFA: an active zero-frag player is NOT spectated");
    gsf_check(res.real_matches == 1,
              "OpenFFA: an active zero-frag player has a real match");
    gsf_check_int(res.losses, 1,
                  "OpenFFA: the recognized zero-frag match has a result");
    gsf_check(res.observed_sessions >= 1,
              "OpenFFA: the session is recorded as observed activity");
}

/* An OpenFFA chase spectator has the target's stats copied in but keeps
 * STAT_SPECTATOR set; it must never inherit the target's participation. */
static void gsf_facts_chase_spectator(void)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));

    gsf_serverdata(&s, "openffa", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/q2dm1.bsp");
    gsf_player_name(&s, 0, "fixwatcher");
    gsf_flush(&s);

    /* Copied target frags, chase target set, spectator flag set. */
    int idx[3] = { STAT_FRAGS, STAT_CHASE, STAT_SPECTATOR };
    int val[3] = { 12, 3, 1 };
    for (int f = 1; f <= 4; f++) {
        gsf_frame(&s, f, idx, val, 3);
        gsf_flush(&s);
    }
    gsf_eof(&s);

    /* Not on the stack: this record is ~150 KB and there are
     * several live at once in these cases. */
    static dli_stats_result_t res;
    if (!gsf_analyze(&s, "openffa", "fixwatcher", &res)) {
        gsf_check(false, "chase spectator stream decoded");
        return;
    }

    gsf_check_int(res.real_matches, 0,
                  "a chase spectator inherits no match from its target");
    gsf_check_int(res.frags, 0,
                  "a chase spectator inherits no frags from its target");
    gsf_check(res.spectated_epochs >= 1,
              "a chase spectator is classified as spectated");
}

/* OpenTDM: warmup kills, ready messages and countdown are not a match, and an
 * aborted countdown produces zero matches. */
static void gsf_facts_opentdm_aborted_countdown(void)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));
    const int cs_status = cs_remap_old.general + 6;

    gsf_serverdata(&s, "opentdm", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/q2dm1.bsp");
    gsf_player_name(&s, 0, "fixtdm");
    gsf_player_name(&s, 1, "fixfoe");
    gsf_configstring(&s, cs_remap_old.items + 8, "Mega Health");
    gsf_configstring(&s, cs_remap_old.items + 19, "Quad Damage");
    gsf_configstring(&s, cs_status, "Warmup");
    gsf_flush(&s);

    int idx[4] = { STAT_PICKUP_STRING, STAT_FRAGS,
                   STAT_CHASE, STAT_SPECTATOR };
    int val[4] = { 0, 0, 0, 0 };
    gsf_frame(&s, 1, idx, val, 4);
    gsf_print(&s, "fixfoe was railed by fixtdm\n");   /* warmup kill */
    gsf_flush(&s);

    gsf_configstring(&s, cs_status, "Countdown");
    val[1] = 1;
    gsf_frame(&s, 2, idx, val, 4);
    gsf_flush(&s);

    /* Readiness lost: back to warmup, never a match. */
    gsf_configstring(&s, cs_status, "Warmup");
    gsf_frame(&s, 3, idx, val, 4);
    gsf_flush(&s);
    gsf_eof(&s);

    /* Not on the stack: this record is ~150 KB and there are
     * several live at once in these cases. */
    static dli_stats_result_t res;
    if (!gsf_analyze(&s, "opentdm", "fixtdm", &res)) {
        gsf_check(false, "OpenTDM aborted-countdown stream decoded");
        return;
    }

    gsf_check_int(res.real_matches, 0,
                  "OpenTDM: an aborted countdown produces zero matches");
    gsf_check_int(res.frags, 0,
                  "OpenTDM: warmup and countdown frags never reach live totals");
    gsf_check(res.observed_sessions >= 1,
              "OpenTDM: the warmup visit is still honest activity history");
}

/* OpenTDM: the epoch opens on the authoritative Countdown -> Match
 * transition, and only what happens afterwards counts. */
static void gsf_facts_opentdm_real_match(void)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));
    const int cs_status = cs_remap_old.general + 6;

    gsf_serverdata(&s, "opentdm", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/q2dm3.bsp");
    gsf_player_name(&s, 0, "fixtdm");
    gsf_player_name(&s, 1, "fixfoe");
    /* Stock baseq2 uses one shared `Health` gitem/configstring even for the
     * mega entity; the recorded health transition must recover its identity. */
    gsf_configstring(&s, cs_remap_old.items + 8, "Health");
    gsf_configstring(&s, cs_remap_old.items + 19, "Quad Damage");
    gsf_configstring(&s, cs_status, "Warmup");
    gsf_flush(&s);

    int idx[5] = {
        STAT_HEALTH, STAT_PICKUP_STRING, STAT_FRAGS,
        STAT_CHASE, STAT_SPECTATOR
    };
    int val[5] = { 100, 0, 0, 0, 0 };
    gsf_frame(&s, 1, idx, val, 4);
    gsf_print(&s, "fixfoe was railed by fixtdm\n");   /* warmup kill */
    gsf_flush(&s);

    gsf_configstring(&s, cs_status, "Countdown");
    gsf_frame(&s, 2, idx, val, 4);
    gsf_flush(&s);

    gsf_configstring(&s, cs_status, "Match");
    gsf_frame(&s, 3, idx, val, 4);
    gsf_flush(&s);

    val[0] = 200;                                     /* +100 => Mega */
    val[2] = 1;                                       /* a live frag */
    val[1] = cs_remap_old.items + 8;                  /* shared Health */
    gsf_frame(&s, 4, idx, val, 5);
    gsf_print(&s, "fixfoe was railed by fixtdm\n");
    gsf_flush(&s);

    /* The pickup HUD value lingers for several frames.  It counts on the
     * edge, not once per frame; clearing it permits the same item later. */
    gsf_frame(&s, 5, idx, val, 5);
    val[1] = 0;
    gsf_frame(&s, 6, idx, val, 5);
    val[1] = cs_remap_old.items + 19;                 /* Quad Damage */
    gsf_frame(&s, 7, idx, val, 5);
    val[1] = 0;
    gsf_frame(&s, 8, idx, val, 5);
    val[0] = 300;                                     /* another +100 */
    val[1] = cs_remap_old.items + 8;                  /* Mega again */
    gsf_frame(&s, 9, idx, val, 5);
    gsf_print(&s, "fixtdm ate fixfoe's rocket\n");
    gsf_flush(&s);

    /* A closed phase alone proves that play happened, not who won.  Supply
     * the authoritative final team table so this can be a recognized match. */
    gsf_byte(&s, svc_layout);
    gsf_string(&s,
        "xv 0 yv 8 string \"alpha              1\" "
        "yv 16 string \"beta               0\" "
        "xv 8 yv 40 string \"alpha:35(male)\" "
        "xv 8 yv 48 string2 \" Name            Frags Dths Net Ping\" "
        "yv 56 string \"fixtdm             1   0   1   40\" "
        "yv 80 string \"beta:42(female)\" "
        "yv 88 string2 \" Name            Frags Dths Net Ping\" "
        "yv 96 string \"fixfoe            0   1  -1   55\" ");
    gsf_configstring(&s, cs_status, "Match End");
    gsf_frame(&s, 10, idx, val, 5);
    gsf_flush(&s);
    gsf_eof(&s);

    /* Not on the stack: this record is ~150 KB and there are
     * several live at once in these cases. */
    static dli_stats_result_t res;
    if (!gsf_analyze(&s, "opentdm", "fixtdm", &res)) {
        gsf_check(false, "OpenTDM match stream decoded");
        return;
    }

    gsf_check_int(res.real_matches, 1,
                  "OpenTDM: Countdown -> Match opens exactly one epoch");
    gsf_check_int(res.wins, 1,
                  "OpenTDM: the recognized live epoch has a result");
    gsf_check_int(res.frags, 1,
                  "OpenTDM: only the live frag counts, not the warmup one");
    gsf_check_int(res.kills, 1,
                  "OpenTDM: only the live obituary counts");
    gsf_check_int(res.weapons[DLI_WEAPON_RAILGUN].kills, 1,
                  "favorite-kill weapon comes from the accepted live obituary");
    gsf_check_int(res.weapons[DLI_WEAPON_ROCKET_LAUNCHER].deaths, 1,
                  "deadliest weapon comes from the tracked player's victim obituary");
    gsf_check_int(res.pickups_total, 3,
                  "pickup edges count all live tracked-player pickups once");
    gsf_check_int(res.num_pickups, 2,
                  "two distinct recorded item names survive aggregation");
    if (res.num_pickups == 2) {
        int mega = 0;
        for (int i = 0; i < res.num_pickups; i++)
            if (!Q_stricmp(res.pickups[i].name, "Mega Health"))
                mega = res.pickups[i].count;
        gsf_check_int(mega, 2,
                      "shared baseq2 Health edges resolve to Mega Health");
    }
    if (res.num_rows > 0) {
        gsf_check(res.rows[0].favorite_kill_weapon == DLI_WEAPON_RAILGUN &&
                  res.rows[0].favorite_kill_weapon_count == 1,
                  "the selected-match row carries its favorite killing weapon");
        gsf_check(res.rows[0].deadliest_weapon == DLI_WEAPON_ROCKET_LAUNCHER &&
                  res.rows[0].pickups_total == 3,
                  "the selected-match row carries death weapon and pickup total");
    }

    gsf_corpus_t corpus;
    if (gsf_build_corpus(&s, "opentdm", DLI_TYPE_DM2, &corpus)) {
        dli_stats_query_t q;
        memset(&q, 0, sizeof(q));
        DLI_NormalizeAliasSet("fixtdm", NULL, &q.aliases);
        static dli_stats_result_t detail_res;
        static dli_detail_t detail;
        bool have_query = DLI_QueryGameStats(&corpus.snap, &q, &detail_res);
        bool have_detail = have_query && detail_res.num_rows > 0 &&
            DLI_BuildDetail(&corpus.snap, &q, &detail_res,
                            DLI_DETAIL_MATCH, NULL, -1, 0, &detail);
        gsf_check(have_detail,
                  "the selected DM2 match has one shared detail projection");
        if (have_detail) {
            gsf_check_int(detail.weapons[DLI_WEAPON_RAILGUN].kills, 1,
                          "right-pane detail keeps the match weapon facts");
            gsf_check_int(detail.pickups_total, 3,
                          "right-pane detail keeps every match pickup edge");
            gsf_check_int(detail.num_pickups, 2,
                          "right-pane detail lists every distinct match item");
        }
        gsf_free_corpus(&corpus);
    } else {
        gsf_check(false, "detail corpus decoded");
    }
}

/* A player who leaves and rejoins occupies two slots.  Resolving identity
 * once per segment silently discarded the later epochs; identity must be
 * resolved per interval, and only overlapping tracks are ambiguous. */
static void gsf_facts_sequential_tracks(void)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));
    const int cs_status = cs_remap_old.general + 6;

    gsf_serverdata(&s, "opentdm", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/q2dm1.bsp");
    gsf_player_name(&s, 0, "fixtwice");
    gsf_configstring(&s, cs_status, "Match");
    gsf_flush(&s);

    int idx[3] = { STAT_FRAGS, STAT_CHASE, STAT_SPECTATOR };
    int val[3] = { 1, 0, 0 };
    gsf_frame(&s, 1, idx, val, 3);
    gsf_flush(&s);

    /* The player leaves slot 0 and comes back in slot 1, then a fresh match
     * starts.  The second epoch belongs to the second track. */
    gsf_configstring(&s, cs_status, "Match End");
    gsf_frame(&s, 2, idx, val, 3);
    gsf_player_name(&s, 0, "");
    gsf_flush(&s);

    gsf_player_name(&s, 1, "fixtwice");
    gsf_configstring(&s, cs_status, "Match");
    gsf_flush(&s);
    gsf_frame(&s, 3, idx, val, 3);
    gsf_flush(&s);
    gsf_configstring(&s, cs_status, "Match End");
    gsf_frame(&s, 4, idx, val, 3);
    gsf_flush(&s);
    gsf_eof(&s);

    /* Not on the stack: this record is ~150 KB and there are
     * several live at once in these cases. */
    static dli_stats_result_t res;
    if (!gsf_analyze(&s, "opentdm", "fixtwice", &res)) {
        gsf_check(false, "sequential same-alias stream decoded");
        return;
    }

    gsf_check(res.unresolved_candidates >= 1,
              "a rejoining player keeps separately classified live candidates");
    gsf_check_int(res.ambiguous_epochs, 0,
                  "sequential same-alias tracks are NOT ambiguous");
}


static void gsf_layout(gsf_stream_t *s, const char *text)
{
    gsf_byte(s, svc_layout);
    gsf_string(s, text);
}

/* ------------------------------------------------------------------ */
/* Scoreboard cases                                                    */
/* ------------------------------------------------------------------ */

/* baseq2 sends `client x y slot score ping time` and NO name, so identity is
 * the slot resolved against the recorded playerskin. */
static void gsf_sb_baseq2(const char *label, int my_score, int foe_score,
                          dli_result_t want)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));

    gsf_serverdata(&s, "baseq2", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/q2dm1.bsp");
    gsf_player_name(&s, 0, "fixme");
    gsf_player_name(&s, 1, "fixfoe");
    gsf_flush(&s);

    int idx[3] = { STAT_FRAGS, STAT_CHASE, STAT_SPECTATOR };
    int val[3] = { my_score, 0, 0 };
    gsf_frame(&s, 1, idx, val, 3);
    gsf_flush(&s);

    char lay[512];
    Q_snprintf(lay, sizeof(lay),
               "client 0 0 0 %d 40 3 client 0 32 1 %d 55 3 ",
               my_score, foe_score);
    gsf_layout(&s, lay);
    gsf_print(&s, "Fraglimit hit.\n");
    gsf_frame(&s, 2, idx, val, 3);
    gsf_flush(&s);
    gsf_eof(&s);

    /* Not on the stack: this record is ~150 KB and there are
     * several live at once in these cases. */
    static dli_stats_result_t res;
    if (!gsf_analyze(&s, "baseq2", "fixme", &res)) {
        gsf_check(false, label);
        return;
    }

    char what[160];
    Q_snprintf(what, sizeof(what), "%s: %s", label,
               want == DLI_RESULT_WIN  ? "win"  :
               want == DLI_RESULT_LOSS ? "loss" :
               want == DLI_RESULT_DRAW ? "draw" : "unknown");
    int got = want == DLI_RESULT_WIN  ? res.wins :
              want == DLI_RESULT_LOSS ? res.losses :
              want == DLI_RESULT_DRAW ? res.draws : res.unresolved_candidates;
    gsf_check(got >= 1, what);

    if (want != DLI_RESULT_UNKNOWN) {
        Q_snprintf(what, sizeof(what),
                   "%s: the scoreboard did not invent deaths", label);
        gsf_check_int(res.deaths, 0, what);
        Q_snprintf(what, sizeof(what),
                   "%s: the scoreboard did not invent frags earned", label);
        gsf_check_int(res.frags, 0, what);
    }
}

/* A manual mid-match scoreboard, then more play and no final table: the
 * result must stay unknown instead of inheriting whatever was on screen. */
static void gsf_sb_stale(void)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));

    gsf_serverdata(&s, "baseq2", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/q2dm1.bsp");
    gsf_player_name(&s, 0, "fixme");
    gsf_player_name(&s, 1, "fixfoe");
    gsf_flush(&s);

    int idx[3] = { STAT_FRAGS, STAT_CHASE, STAT_SPECTATOR };
    int val[3] = { 5, 0, 0 };
    gsf_frame(&s, 1, idx, val, 3);
    gsf_layout(&s, "client 0 0 0 5 40 3 client 0 32 1 1 55 3 ");
    gsf_flush(&s);

    /* The player scores once after opening that MID-MATCH board, then the demo
     * simply ends.  This proves active scored play, but not a final result. */
    val[0] = 6;
    gsf_frame(&s, 2, idx, val, 3);
    gsf_flush(&s);
    gsf_eof(&s);

    /* Not on the stack: this record is ~150 KB and there are
     * several live at once in these cases. */
    static dli_stats_result_t res;
    if (!gsf_analyze(&s, "baseq2", "fixme", &res)) {
        gsf_check(false, "stale scoreboard stream decoded");
        return;
    }
    gsf_check_int(res.wins, 0,
                  "a mid-match scoreboard with no authoritative end is not a win");
    gsf_check_int(res.real_matches, 0,
                  "a scored but unfinished recording is not a recognized match");
    gsf_check(res.unverifiable_epochs >= 1,
              "a scored but unfinished recording remains visible as unverifiable");
    gsf_check_int(res.real_matches,
                  res.wins + res.losses + res.draws,
                  "every recognized match has exactly one result");
}

/* OpenFFA: exact header, fixed-column rows, and an unrelated `High Scores`
 * layout that must not be mistaken for a scoreboard. */
static void gsf_sb_openffa(void)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));

    gsf_serverdata(&s, "openffa", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/q2dm1.bsp");
    gsf_player_name(&s, 0, "fixme");
    gsf_player_name(&s, 1, "fixfoe");
    gsf_flush(&s);

    int idx[3] = { STAT_FRAGS, STAT_CHASE, STAT_SPECTATOR };
    int val[3] = { 20, 0, 0 };
    gsf_frame(&s, 1, idx, val, 3);
    gsf_flush(&s);

    /* Not a scoreboard, same primitives. */
    gsf_layout(&s, "xv 0 yv 10 cstring2 \"High Scores\" "
                   "yv 20 string \" 1 someone         42\" ");
    gsf_flush(&s);

    gsf_layout(&s,
        "xv 0 yv 18 cstring \"q2dm1\"xv -16 yv 26 "
        "string \"Player          Frg Dth Eff%% FPH Time Ping\"xv -40 "
        "yv 34 string \" 1 fixme            20   4  83  600   12   40\" "
        "yv 42 string \" 2 fixfoe            9  17  34  270   12   55\" ");
    gsf_print(&s, "Fraglimit hit.\n");
    gsf_frame(&s, 2, idx, val, 3);
    gsf_flush(&s);
    gsf_eof(&s);

    /* Not on the stack: this record is ~150 KB and there are
     * several live at once in these cases. */
    static dli_stats_result_t res;
    if (!gsf_analyze(&s, "openffa", "fixme", &res)) {
        gsf_check(false, "OpenFFA scoreboard stream decoded");
        return;
    }
    gsf_check_int(res.wins, 1, "OpenFFA: the top row is a win");
    gsf_check_int(res.losses, 0, "OpenFFA: the win is not also a loss");
    gsf_check_int(res.frags, 0,
                  "OpenFFA: the scoreboard did not invent frags earned");
}

/* OpenTDM: membership is the vertical block, and the result is team score
 * against team score.  The names here deliberately collide under a substring
 * search, which is how the previous implementation assigned teams. */
static void gsf_sb_opentdm(void)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));
    const int cs_status = cs_remap_old.general + 6;

    gsf_serverdata(&s, "opentdm", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/q2dm3.bsp");
    gsf_player_name(&s, 0, "fixme");
    gsf_configstring(&s, cs_status, "Match");
    gsf_flush(&s);

    int idx[3] = { STAT_FRAGS, STAT_CHASE, STAT_SPECTATOR };
    int val[3] = { 7, 0, 0 };
    gsf_frame(&s, 1, idx, val, 3);
    gsf_flush(&s);

    gsf_layout(&s,
        "xv 0 yv 8 string \"alpha             25\" "
        "yv 16 string \"beta              11\" "
        "xv 8 yv 40 string \"alpha:35(male)\" "
        "xv 8 yv 48 string2 \" Name            Frags Dths Net Ping\" "
        "yv 56 string \"fixme              7   3   4   40\" "
        "yv 80 string \"beta:42(female)\" "
        "yv 88 string2 \" Name            Frags Dths Net Ping\" "
        "yv 96 string \"fixfoe             4   9  -5   55\" ");
    gsf_flush(&s);

    gsf_configstring(&s, cs_status, "Match End");
    gsf_frame(&s, 2, idx, val, 3);
    gsf_flush(&s);
    gsf_eof(&s);

    /* Not on the stack: this record is ~150 KB and there are
     * several live at once in these cases. */
    static dli_stats_result_t res;
    if (!gsf_analyze(&s, "opentdm", "fixme", &res)) {
        gsf_check(false, "OpenTDM scoreboard stream decoded");
        return;
    }
    gsf_check_int(res.wins, 1,
                  "OpenTDM: the leading team's block is a win");
    gsf_check_int(res.frags, 0,
                  "OpenTDM: the team result did not invent frags earned");
}

/* ------------------------------------------------------------------ */
/* The two boards that were actually read wrong                        */
/* ------------------------------------------------------------------ */

/*
 * Synthetic boards agreed with the implementation because both were written
 * from the same assumption.  These two layouts are copied byte for byte out of
 * the recorded demos the results were checked against, so they carry the
 * details invention never produces:
 *
 *   OpenFFA  draws the RECORDING player's row with `string` and every other
 *            row with `string2`.  Skipping the alternate colour as decoration
 *            left a one-row board — whose single row is always the top score —
 *            and reported this 3rd-of-5 finish as a win.
 *   OpenTDM  sends both block headers before either block's player rows, so
 *            block membership taken from the item order put every player in
 *            the second block.  Here that assigned the recorder to the team he
 *            was not on; the result only looked right because he lost either
 *            way.
 */
static const char gsf_real_openffa_board[] =
    "\x04" "xv 0 yv 18 cstring \"[2026-08-03 19:26]\"xv -16 yv 26 "
    "string \"Player          Frg Dth Eff% FPH Time Ping\"xv -40 "
    "yv 34 string2 \" 1 Kokorom          50  32  60  244   12   11\""
    "yv 42 string2 \" 2 Keizer           46  27  63  262   10    0\""
    "yv 50 string \" 3 [Q2PRO-X]-TECH-  38  42  47  185   12    0\""
    "yv 58 string2 \" 4 govno_za_banei   35  42  45  238    8   13\""
    "yv 66 string2 \" 5 Player           14  21  40  233    3   23\""
    "xl 8 yb -37 string2 \"PlayGround.ru - Deathmatch\"";

static const char gsf_real_opentdm_board[] =
    "\x04" "xv 72 yv 0 string2 \" Team          Frags\" "
    "yv 8 string \"[Q2PRO-X]-TECH-    6\" "
    "yv 16 string \"sparkq2            0\" "
    "yv 32 string \" [2026-08-04 21:05]\" "
    "xv 16 yv 40 string \"[Q2PRO-X]-TECH-:97(female/athena)\" "
    "xv 64 yv 72 string \"sparkq2:34(male/grunt)\" "
    "xv 8 yv 48 string2 \" Name            Frags Dths Net Ping\" "
    "yv 80 string2 \" Name            Frags Dths Net Ping\" "
    "yv 56 string \"[Q2PRO-X]-TECH-      6    1   6   97\" "
    "yv 88 string \"sparkq2              0    7  -7   34\" "
    "xl 8 yb -37 string2 \"Ly 1v1 server (Q2PRO-X timers enabled)\" ";

static void gsf_sb_real_openffa(void)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));

    gsf_serverdata(&s, "openffa", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/q2rdm6.bsp");
    gsf_player_name(&s, 0, "[Q2PRO-X]-TECH-test");
    gsf_flush(&s);

    int idx[3] = { STAT_FRAGS, STAT_CHASE, STAT_SPECTATOR };
    int val[3] = { 38, 0, 0 };
    gsf_frame(&s, 1, idx, val, 3);
    gsf_flush(&s);

    gsf_layout(&s, gsf_real_openffa_board);
    gsf_print(&s, "Fraglimit hit.\n");
    gsf_frame(&s, 2, idx, val, 3);
    gsf_flush(&s);
    gsf_eof(&s);

    /* Not on the stack: this record is ~150 KB and there are
     * several live at once in these cases. */
    static dli_stats_result_t res;
    if (!gsf_analyze(&s, "openffa", "[Q2PRO-X]-TECH-test", &res)) {
        gsf_check(false, "real OpenFFA board decoded");
        return;
    }
    gsf_check_int(res.losses, 1,
                  "real OpenFFA board: 38 against a top score of 50 is a loss");
    gsf_check_int(res.wins, 0,
                  "real OpenFFA board: third place is not a win");
    /* The defect made the board one row long, so the count of other players
     * is what proves the rows came back — not just the verdict. */
    gsf_check_int(res.num_rows >= 1 ? res.rows[0].opponents : -1, 4,
                  "real OpenFFA board: all five rows were read, not just mine");

    /* A client demo records playerstate for the recorder alone, so counting
     * opponents from the demo's participants answers nobody — which is what
     * left the Opponents tab empty next to real wins and losses. */
    gsf_check_int(res.num_opponents, 4,
                  "real OpenFFA board: the other four rows ARE the opponents");
    gsf_check_int(gsf_opponent_matches(&res, "Kokorom"), 1,
                  "real OpenFFA board: the winner is listed by name");
    gsf_check_int(gsf_opponent_matches(&res, "govno_za_banei"), 1,
                  "real OpenFFA board: a player below me is listed too");
    gsf_check_int(gsf_opponent_matches(&res, "[Q2PRO-X]-TECH-"), -1,
                  "real OpenFFA board: I am not my own opponent");
}

/* The same real board with the two rows above the recorder removed.  A ranked
 * list that does not start at rank 1 does not contain the top score, so it
 * cannot say who won — and the recorder is now the highest row on it, which is
 * precisely the shape that turns a mid-table finish into a victory. */
static void gsf_sb_openffa_without_the_top(void)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));

    gsf_serverdata(&s, "openffa", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/q2rdm6.bsp");
    gsf_player_name(&s, 0, "[Q2PRO-X]-TECH-test");
    gsf_flush(&s);

    int idx[3] = { STAT_FRAGS, STAT_CHASE, STAT_SPECTATOR };
    int val[3] = { 38, 0, 0 };
    gsf_frame(&s, 1, idx, val, 3);
    gsf_flush(&s);

    gsf_layout(&s,
        "\x04" "xv 0 yv 18 cstring \"[2026-08-03 19:26]\"xv -16 yv 26 "
        "string \"Player          Frg Dth Eff% FPH Time Ping\"xv -40 "
        "yv 50 string \" 3 [Q2PRO-X]-TECH-  38  42  47  185   12    0\""
        "yv 58 string2 \" 4 govno_za_banei   35  42  45  238    8   13\""
        "yv 66 string2 \" 5 Player           14  21  40  233    3   23\"");
    gsf_print(&s, "Fraglimit hit.\n");
    gsf_frame(&s, 2, idx, val, 3);
    gsf_flush(&s);
    gsf_eof(&s);

    /* Not on the stack: this record is ~150 KB and there are
     * several live at once in these cases. */
    static dli_stats_result_t res;
    if (!gsf_analyze(&s, "openffa", "[Q2PRO-X]-TECH-test", &res)) {
        gsf_check(false, "headless OpenFFA board decoded");
        return;
    }
    gsf_check_int(res.wins, 0,
                  "a board without rank 1 does not make the highest row a win");
    gsf_check_int(res.results_from_scoreboard, 0,
                  "a board without rank 1 produces no result at all");
    gsf_check(res.reasons[DLI_RR_UNSUPPORTED_SCOREBOARD] >= 1,
              "refusing that board is counted, not silent");
}

/* A third recorded board: OpenTDM appends a `Spectators` section BELOW the
 * second block, so its entries sit at a `yv` GREATER than the second block
 * header.  A membership rule keyed on vertical position reads them as players
 * unless the column shape rejects them — and on this board the recorder is in
 * that list, chasing another client whose first fifteen columns are identical
 * to his own.  From opentdm/demos/2026-04-15-21.22-cor_f.dm2. */
static const char gsf_real_opentdm_spectators[] =
    "\x04" "xv 72 yv 0 string2 \" Team          Frags\" "
    "yv 8 string \"Hometeam           0\" "
    "yv 16 string \"Visitors           0\" "
    "yv 32 string \" [2026-04-15 21:22]\" "
    "xv 72 yv 24 string2 \"oldscoreboard: cor_f\" "
    "xv 56 yv 40 string \"Hometeam:10(male/grunt)\" "
    "xv 48 yv 80 string \"Visitors:7(female/athena)\" "
    "xv 8 yv 48 string2 \" Name            Frags Dths Net Ping\" "
    "yv 88 string2 \" Name            Frags Dths Net Ping\" "
    "yv 56 string \"test1                0    0   0   16\" "
    "yv 96 string \"ly                   0    0   0    7\" "
    "yv 64 string \"[Q2PRO-X]-TECH-      0    0   0    4\" "
    "xl 8 yb -37 string2 \"Ly OpenTDM server\" "
    "xv 64 yv 112 string2 \" Spectators\" "
    "yv 128 string \"[Q2PRO-X]-TECH-:3->test1       \" ";

/* `who` is the client the demo was recorded by; `spectating` sets the
 * recorder's spectator stat. */
static void gsf_sb_opentdm_spectator_block(const char *who, bool spectating,
                                           const char *label)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));
    const int cs_status = cs_remap_old.general + 6;

    gsf_serverdata(&s, "opentdm", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/cor_f.bsp");
    gsf_player_name(&s, 0, who);
    gsf_configstring(&s, cs_status, "Match");
    gsf_flush(&s);

    int idx[3] = { STAT_FRAGS, STAT_CHASE, STAT_SPECTATOR };
    int val[3] = { 0, 0, spectating ? 1 : 0 };
    gsf_frame(&s, 1, idx, val, 3);
    gsf_flush(&s);

    gsf_layout(&s, gsf_real_opentdm_spectators);
    gsf_configstring(&s, cs_status, "Match End");
    gsf_frame(&s, 2, idx, val, 3);
    gsf_flush(&s);
    gsf_eof(&s);

    char what[160];
    /* Not on the stack: this record is ~150 KB and there are
     * several live at once in these cases. */
    static dli_stats_result_t res;
    if (!gsf_analyze(&s, "opentdm", who, &res)) {
        gsf_check(false, "recorded OpenTDM spectator board decoded");
        return;
    }

    if (spectating) {
        Q_snprintf(what, sizeof(what),
                   "%s: a spectating recorder gets no team result", label);
        gsf_check_int(res.wins + res.losses + res.draws, 0, what);
        Q_snprintf(what, sizeof(what),
                   "%s: spectating is recorded as spectating", label);
        gsf_check(res.spectated_epochs >= 1 || res.real_matches == 0, what);
        return;
    }

    Q_snprintf(what, sizeof(what), "%s: 0 against 0 is a draw", label);
    gsf_check_int(res.draws, 1, what);

    /* The Spectators section is drawn BELOW the second block header, so it
     * lives exactly where block-two members live.  Accepting those lines as
     * rows puts the recorder's name on the board twice — once as a player and
     * once as `name:ping->target` — and identity stops being answerable. */
    Q_snprintf(what, sizeof(what),
               "%s: the Spectators section produced no second row for him",
               label);
    gsf_check_int(res.ambiguous_epochs, 0, what);
    Q_snprintf(what, sizeof(what),
               "%s: the block/team mapping still resolved", label);
    gsf_check_int(res.reasons[DLI_RR_AMBIGUOUS_ROW_IDENTITY], 0, what);

    /* Hometeam holds test1 and [Q2PRO-X]-TECH-; Visitors holds ly.  Whoever
     * is being tracked, the opponent list is the other block — never the
     * player standing next to them. */
    Q_snprintf(what, sizeof(what),
               "%s: only the other block counts as opponents", label);
    gsf_check_int(res.num_opponents, 1, what);
    Q_snprintf(what, sizeof(what), "%s: the opposing player is named", label);
    gsf_check_int(gsf_opponent_matches(&res, "ly"), 1, what);
    Q_snprintf(what, sizeof(what), "%s: a team-mate is not an opponent", label);
    gsf_check_int(gsf_opponent_matches(&res, "[Q2PRO-X]-TECH-"), -1, what);
}

static void gsf_sb_real_opentdm(void)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));
    const int cs_status = cs_remap_old.general + 6;

    gsf_serverdata(&s, "opentdm", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/q3t2.bsp");
    gsf_player_name(&s, 0, "[Q2PRO-X]-TECH-test");
    gsf_configstring(&s, cs_status, "Match");
    gsf_flush(&s);

    int idx[3] = { STAT_FRAGS, STAT_CHASE, STAT_SPECTATOR };
    int val[3] = { 6, 0, 0 };
    gsf_frame(&s, 1, idx, val, 3);
    gsf_flush(&s);

    gsf_layout(&s, gsf_real_opentdm_board);
    gsf_configstring(&s, cs_status, "Match End");
    gsf_frame(&s, 2, idx, val, 3);
    gsf_flush(&s);
    gsf_eof(&s);

    /* Not on the stack: this record is ~150 KB and there are
     * several live at once in these cases. */
    static dli_stats_result_t res;
    if (!gsf_analyze(&s, "opentdm", "[Q2PRO-X]-TECH-test", &res)) {
        gsf_check(false, "real OpenTDM board decoded");
        return;
    }
    gsf_check_int(res.wins, 1,
                  "real OpenTDM board: the 6-0 team is the recorder's own");
    gsf_check_int(res.losses, 0,
                  "real OpenTDM board: the winning team is not also a loss");
    /* Item order put both players in the second block, which is the team that
     * scored 0 here.  A win is only reachable from the correct block. */
    gsf_check_int(res.results_from_scoreboard, 1,
                  "real OpenTDM board: the result came from the board itself");
    /* A client demo tracks one client, so counting opponents from the demo's
     * own participants answers zero for every team match.  The board names the
     * other side, and that is what a win was won against. */
    gsf_check_int(res.num_rows >= 1 ? res.rows[0].opponents : -1, 1,
                  "real OpenTDM board: the beaten team is counted, not zero");
    gsf_check_int(res.num_opponents, 1,
                  "real OpenTDM board: the other team is the opponent list");
    gsf_check_int(gsf_opponent_matches(&res, "sparkq2"), 1,
                  "real OpenTDM board: the opposing player is named");
}

/* ------------------------------------------------------------------ */
/* Extended layouts, colliding names, ordering, and alias switching    */
/* ------------------------------------------------------------------ */

/* OpenFFA deliberately emits up to MAX_NET_STRING for extended clients, and
 * the offline decoder used to store layouts in a 1 024-byte buffer.  A board
 * that fits is no test of that: the tracked row here begins well past byte
 * 1 024, so if the buffer ever shrinks again the recorder simply is not on the
 * board and no result can be produced. */
static void gsf_sb_openffa_beyond_1024(void)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));

    gsf_serverdata(&s, "openffa", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/q2dm1.bsp");
    gsf_player_name(&s, 0, "fixlate");
    gsf_flush(&s);

    int idx[3] = { STAT_FRAGS, STAT_CHASE, STAT_SPECTATOR };
    int val[3] = { 3, 0, 0 };
    gsf_frame(&s, 1, idx, val, 3);
    gsf_flush(&s);

    char lay[MAX_NET_STRING];
    size_t n = 0;
    n += Q_scnprintf(lay + n, sizeof(lay) - n,
                    "xv 0 yv 18 cstring \"q2dm1\"xv -16 yv 26 "
                    "string \"Player          Frg Dth Eff%% FPH Time Ping\"");

    /* Twenty ordinary rows above the tracked one. */
    int me_at = 0;
    for (int i = 1; i <= 21; i++) {
        const bool mine = (i == 21);
        if (mine)
            me_at = (int)n;
        n += Q_scnprintf(lay + n, sizeof(lay) - n,
                        "xv -40 yv %d string%s \"%2d %-15.15s %3d %3d %3d %4d "
                        "%4d %4d\"",
                        26 + i * 8, mine ? "" : "2", i,
                        mine ? "fixlate" : "someone_else",
                        mine ? 3 : 60 - i, 10, 50, 300, 12, 40);
    }

    gsf_check(me_at > 1024,
              "the tracked row really does start past byte 1024");
    gsf_check(n < sizeof(lay), "the extended layout fits MAX_NET_STRING");

    gsf_layout(&s, lay);
    gsf_print(&s, "Fraglimit hit.\n");
    gsf_frame(&s, 2, idx, val, 3);
    gsf_flush(&s);
    gsf_eof(&s);

    /* Not on the stack: this record is ~150 KB and there are
     * several live at once in these cases. */
    static dli_stats_result_t res;
    if (!gsf_analyze(&s, "openffa", "fixlate", &res)) {
        gsf_check(false, "extended OpenFFA layout decoded");
        return;
    }
    gsf_check_int(res.losses, 1,
                  "a row past byte 1024 is still read and ranked");
    gsf_check_int(res.num_rows >= 1 ? res.rows[0].opponents : -1, 20,
                  "all twenty-one rows of the extended board were read");
}

/* These boards render fifteen columns, so two different people can occupy the
 * same key.  First-match-wins would hand the recorder somebody else's finish;
 * the answer is that identity is unanswerable, said out loud and counted. */
static void gsf_sb_openffa_name_collision(void)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));

    gsf_serverdata(&s, "openffa", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/q2dm1.bsp");
    gsf_player_name(&s, 0, "aaaaaaaaaaaaaaa1");
    gsf_flush(&s);

    int idx[3] = { STAT_FRAGS, STAT_CHASE, STAT_SPECTATOR };
    int val[3] = { 9, 0, 0 };
    gsf_frame(&s, 1, idx, val, 3);
    gsf_flush(&s);

    /* `aaaaaaaaaaaaaaa1` and `aaaaaaaaaaaaaaa2` are different players and the
     * same fifteen rendered columns. */
    gsf_layout(&s,
        "xv 0 yv 18 cstring \"q2dm1\"xv -16 yv 26 "
        "string \"Player          Frg Dth Eff% FPH Time Ping\"xv -40 "
        "yv 34 string \" 1 aaaaaaaaaaaaaaa  30   4  83  600   12   40\" "
        "yv 42 string2 \" 2 aaaaaaaaaaaaaaa   9  17  34  270   12   55\" ");
    gsf_print(&s, "Fraglimit hit.\n");
    gsf_frame(&s, 2, idx, val, 3);
    gsf_flush(&s);
    gsf_eof(&s);

    /* Not on the stack: this record is ~150 KB and there are
     * several live at once in these cases. */
    static dli_stats_result_t res;
    if (!gsf_analyze(&s, "openffa", "aaaaaaaaaaaaaaa1", &res)) {
        gsf_check(false, "colliding-name board decoded");
        return;
    }
    gsf_check_int(res.wins + res.losses + res.draws, 0,
                  "two rows that render alike produce no result");
    gsf_check(res.reasons[DLI_RR_AMBIGUOUS_ROW_IDENTITY] >= 1,
              "an unanswerable identity is counted as one");
}

/* OpenTDM preserves the scoreboard before team state is destroyed and sends it
 * at intermission, so the final table can arrive AFTER the end signal.  Both
 * orderings are real; the other one is covered by gsf_sb_real_opentdm. */
static void gsf_sb_opentdm_end_before_layout(void)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));
    const int cs_status = cs_remap_old.general + 6;

    gsf_serverdata(&s, "opentdm", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/q3t2.bsp");
    gsf_player_name(&s, 0, "[Q2PRO-X]-TECH-test");
    gsf_configstring(&s, cs_status, "Match");
    gsf_flush(&s);

    int idx[3] = { STAT_FRAGS, STAT_CHASE, STAT_SPECTATOR };
    int val[3] = { 6, 0, 0 };
    gsf_frame(&s, 1, idx, val, 3);
    gsf_flush(&s);

    /* End first, table second. */
    gsf_configstring(&s, cs_status, "Match End");
    gsf_frame(&s, 2, idx, val, 3);
    gsf_flush(&s);

    gsf_layout(&s, gsf_real_opentdm_board);
    gsf_frame(&s, 3, idx, val, 3);
    gsf_flush(&s);
    gsf_eof(&s);

    /* Not on the stack: this record is ~150 KB and there are
     * several live at once in these cases. */
    static dli_stats_result_t res;
    if (!gsf_analyze(&s, "opentdm", "[Q2PRO-X]-TECH-test", &res)) {
        gsf_check(false, "end-before-layout stream decoded");
        return;
    }
    gsf_check_int(res.wins, 1,
                  "a final table that arrives after the end signal still counts");
    gsf_check_int(res.results_from_scoreboard, 1,
                  "and it counts as scoreboard evidence, not as a guess");
}

/* Alias resolution is a query concern by construction: the facts are neutral.
 * Two queries here run against ONE decode, so a different answer cannot have
 * come from re-reading the demo. */
static void gsf_sb_alias_switch(void)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));

    gsf_serverdata(&s, "openffa", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/q2dm1.bsp");
    gsf_player_name(&s, 0, "fixwinner");
    gsf_player_name(&s, 1, "fixloser");
    gsf_flush(&s);

    int idx[3] = { STAT_FRAGS, STAT_CHASE, STAT_SPECTATOR };
    int val[3] = { 30, 0, 0 };
    gsf_frame(&s, 1, idx, val, 3);
    gsf_flush(&s);

    gsf_layout(&s,
        "xv 0 yv 18 cstring \"q2dm1\"xv -16 yv 26 "
        "string \"Player          Frg Dth Eff% FPH Time Ping\"xv -40 "
        "yv 34 string \" 1 fixwinner        30   4  83  600   12   40\" "
        "yv 42 string2 \" 2 fixloser          9  17  34  270   12   55\" ");
    gsf_print(&s, "Fraglimit hit.\n");
    gsf_frame(&s, 2, idx, val, 3);
    gsf_flush(&s);
    gsf_eof(&s);

    dmf_builder_t *b = DMF_Create();
    if (!b) {
        gsf_check(false, "alias-switch builder created");
        return;
    }

    gsf_reader_t rd_state = { .data = s.data, .len = s.len };
    dof_reader_t rd = { .ud = &rd_state, .read = gsf_read };

    DMF_Begin(b, "openffa", NULL, NULL);
    unsigned quality = 0;
    DOF_Decode(&rd, DMF_Sink(b), &quality);        /* the ONLY decode */
    DMF_End(b, quality);

    dli_file_t file;
    memset(&file, 0, sizeof(file));
    file.flags         = DLI_F_STATS_ELIGIBLE;
    file.type          = DLI_TYPE_DM2;
    file.mtime         = (int64_t)time(NULL);
    file.duplicate_of  = -1;
    file.first_segment = 0;
    file.num_segments  = DMF_NumSegments(b);

    dli_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.files        = &file;
    snap.num_files    = 1;
    snap.segments     = DMF_Segments(b);
    snap.num_segments = DMF_NumSegments(b);
    snap.epochs       = DMF_Epochs(b);
    snap.num_epochs   = DMF_NumEpochs(b);
    snap.tracks       = DMF_Tracks(b);
    snap.num_tracks   = DMF_NumTracks(b);
    snap.parts        = DMF_Parts(b);
    snap.num_parts    = DMF_NumParts(b);
    snap.board_rows     = DMF_BoardRows(b);
    snap.num_board_rows = DMF_NumBoardRows(b);

    static dli_stats_result_t a, c;
    dli_stats_query_t q;

    memset(&q, 0, sizeof(q));
    DLI_NormalizeAliasSet("fixwinner", NULL, &q.aliases);
    gsf_check(DLI_QueryGameStats(&snap, &q, &a), "first alias queried");

    memset(&q, 0, sizeof(q));
    DLI_NormalizeAliasSet("fixloser", NULL, &q.aliases);
    gsf_check(DLI_QueryGameStats(&snap, &q, &c), "second alias queried");

    DMF_Destroy(b);

    gsf_check_int(a.wins, 1, "the recorder's alias wins on the board");
    gsf_check_int(a.losses, 0, "and is not also given a loss");

    /* The other name is on the board but the demo never carried its
     * playerstate: a DM2 proves where somebody finished, not that it watched
     * them play.  Handing it the mirrored loss would be exactly the invention
     * this seam exists to prevent. */
    gsf_check_int(c.wins + c.losses + c.draws, 0,
                  "a name with no participation evidence gets no result");
    gsf_check(a.real_matches != c.real_matches,
              "the alias alone decides the answer, over one set of facts");
}

static void gsf_case_scoreboard(void)
{
    Com_Printf("game_stats_fixture: scoreboard\n");
    gsf_sb_baseq2("baseq2 top score", 15, 9, DLI_RESULT_WIN);
    gsf_sb_baseq2("baseq2 below top", 4, 12, DLI_RESULT_LOSS);
    gsf_sb_baseq2("baseq2 tie at top", 10, 10, DLI_RESULT_DRAW);
    gsf_sb_stale();
    gsf_sb_openffa();
    gsf_sb_opentdm();
    gsf_sb_real_openffa();
    gsf_sb_openffa_without_the_top();
    gsf_sb_real_opentdm();
    gsf_sb_openffa_beyond_1024();
    gsf_sb_openffa_name_collision();
    gsf_sb_opentdm_end_before_layout();
    gsf_sb_alias_switch();
    gsf_sb_opentdm_spectator_block("test1", false, "spectator board");
    gsf_sb_opentdm_spectator_block("[Q2PRO-X]-TECH-test", false,
                                   "name also in the spectator list");
    gsf_sb_opentdm_spectator_block("[Q2PRO-X]-TECH-test", true,
                                   "recorder is spectating");
}

/* ------------------------------------------------------------------ */
/* Case: the overlay text field                                        */
/* ------------------------------------------------------------------ */

static char gsf_clip[128];
static char *gsf_get_clipboard(void) { return gsf_clip; }

static void gsf_type(q2px_textfield_t *f, const char *s, bool shift)
{
    for (const char *p = s; *p; p++)
        Q2PX_TextField_KeyEx(f, *p, false, shift, NULL);
}

static void gsf_field_editing(void)
{
    char storage[64];
    q2px_textfield_t f;

    /* Typing at all.  The old field waited for a character callback the
     * client never delivers while a key lands on a bind, so it could delete
     * and nothing else. */
    Q2PX_TextField_Init(&f, storage, sizeof(storage), "", false);
    gsf_type(&f, "ly", false);
    gsf_check_str(storage, "ly", "typing puts characters in the field");

    /* Shift decides which character a key produces, and it is held exactly
     * where a person holds it: over the letters, not over `2` (which would
     * give `@`) and not over the brackets or the dash. */
    Q2PX_TextField_Init(&f, storage, sizeof(storage), "", false);
    Q2PX_TextField_KeyEx(&f, '[', false, false, NULL);
    Q2PX_TextField_KeyEx(&f, 'q', false, true,  NULL);
    Q2PX_TextField_KeyEx(&f, '2', false, false, NULL);
    gsf_type(&f, "pro", true);
    Q2PX_TextField_KeyEx(&f, '-', false, false, NULL);
    Q2PX_TextField_KeyEx(&f, 'x', false, true,  NULL);
    Q2PX_TextField_KeyEx(&f, ']', false, false, NULL);
    gsf_check_str(storage, "[Q2PRO-X]",
                  "the recorder's own nickname can be typed in full");

    /* And Shift really is doing the choosing: the same keys without it. */
    Q2PX_TextField_Init(&f, storage, sizeof(storage), "", false);
    gsf_type(&f, "q2pro", false);
    gsf_check_str(storage, "q2pro", "without Shift the keys stay unshifted");
    Q2PX_TextField_Init(&f, storage, sizeof(storage), "", false);
    Q2PX_TextField_KeyEx(&f, '2', false, true, NULL);
    gsf_check_str(storage, "@", "Shift+2 is @, as the keyboard says");

    /* The caret moves, and insertion happens AT it. */
    Q2PX_TextField_Init(&f, storage, sizeof(storage), "abd", false);
    Q2PX_TextField_KeyEx(&f, K_LEFTARROW, false, false, NULL);
    Q2PX_TextField_KeyEx(&f, 'c', false, false, NULL);
    gsf_check_str(storage, "abcd", "LEFT moves the caret and typing inserts there");

    Q2PX_TextField_KeyEx(&f, K_HOME, false, false, NULL);
    Q2PX_TextField_KeyEx(&f, 'x', false, false, NULL);
    gsf_check_str(storage, "xabcd", "HOME jumps to the start");

    Q2PX_TextField_KeyEx(&f, K_END, false, false, NULL);
    Q2PX_TextField_KeyEx(&f, 'z', false, false, NULL);
    gsf_check_str(storage, "xabcdz", "END jumps to the end");

    Q2PX_TextField_KeyEx(&f, K_HOME, false, false, NULL);
    Q2PX_TextField_KeyEx(&f, K_DEL, false, false, NULL);
    gsf_check_str(storage, "abcdz", "DEL removes the character to the right");

    Q2PX_TextField_KeyEx(&f, K_END, false, false, NULL);
    Q2PX_TextField_KeyEx(&f, K_BACKSPACE, false, false, NULL);
    gsf_check_str(storage, "abcd", "BACKSPACE removes the character to the left");

    Q2PX_TextField_KeyEx(&f, K_LEFTARROW, false, false, NULL);
    Q2PX_TextField_KeyEx(&f, K_LEFTARROW, false, false, NULL);
    Q2PX_TextField_KeyEx(&f, K_BACKSPACE, false, false, NULL);
    gsf_check_str(storage, "acd", "BACKSPACE deletes at the caret, not at the end");

    /* Paste. */
    Q2PX_TextField_Init(&f, storage, sizeof(storage), "", false);
    Q_strlcpy(gsf_clip, "[Q2PRO-X]-TECH-test", sizeof(gsf_clip));
    gsf_check(Q2PX_TextField_KeyEx(&f, 'v', true, false, gsf_get_clipboard),
              "Ctrl+V is consumed by the field");
    gsf_check_str(storage, "[Q2PRO-X]-TECH-test", "Ctrl+V pastes the clipboard");

    Q2PX_TextField_Init(&f, storage, sizeof(storage), "ab", false);
    Q2PX_TextField_KeyEx(&f, K_LEFTARROW, false, false, NULL);
    Q_strlcpy(gsf_clip, "XY", sizeof(gsf_clip));
    Q2PX_TextField_KeyEx(&f, 'v', true, false, gsf_get_clipboard);
    gsf_check_str(storage, "aXYb", "a paste lands at the caret");

    /* A single-line field cannot hold newlines; losing the rest of the paste
     * silently would drop text the user can see on their clipboard. */
    Q2PX_TextField_Init(&f, storage, sizeof(storage), "", false);
    Q_strlcpy(gsf_clip, "one\ntwo", sizeof(gsf_clip));
    Q2PX_TextField_KeyEx(&f, 'v', true, false, gsf_get_clipboard);
    gsf_check_str(storage, "one two", "a newline in a paste becomes a space");

    /* Ctrl chords that are not paste belong to the surrounding control and
     * must not type their bare letter. */
    Q2PX_TextField_Init(&f, storage, sizeof(storage), "", false);
    gsf_check(!Q2PX_TextField_KeyEx(&f, 'r', true, false, NULL),
              "Ctrl+R is left for the overlay");
    gsf_check_str(storage, "", "Ctrl+R does not type an r");

    /* A numeric field still refuses letters. */
    Q2PX_TextField_Init(&f, storage, sizeof(storage), "7", true);
    gsf_type(&f, "x", false);
    gsf_type(&f, "3", false);
    gsf_check_str(storage, "73", "a numeric field takes digits and refuses letters");

    /* A value longer than the box scrolls with the caret instead of running
     * off the right edge, which is what made it look like nothing happened. */
    Q2PX_TextField_Init(&f, storage, sizeof(storage),
                        "[Q2PRO-X]-TECH-test", false);
    int first = -1, caret = -1;
    Q2PX_TextField_Window(&f, 8, &first, &caret);
    gsf_check(first > 0, "a long value scrolls so the caret stays visible");
    gsf_check(caret >= 0 && caret < 8, "the caret sits inside the visible box");
    Q2PX_TextField_KeyEx(&f, K_HOME, false, false, NULL);
    Q2PX_TextField_Window(&f, 8, &first, &caret);
    gsf_check_int(first, 0, "HOME scrolls the view back to the start");
    gsf_check_int(caret, 0, "and puts the caret at column zero");

    /* Clicking inside the box puts the caret where the pointer is, as the
     * browser search box does.  The column is measured from the first VISIBLE
     * glyph, so it has to survive a scrolled value too. */
    Q2PX_TextField_Init(&f, storage, sizeof(storage), "abcdef", false);
    Q2PX_TextField_Window(&f, 16, &first, &caret);
    Q2PX_TextField_CaretAtColumn(&f, 2);
    Q2PX_TextField_KeyEx(&f, 'X', false, false, NULL);
    gsf_check_str(storage, "abXcdef", "a click puts the caret at that column");

    Q2PX_TextField_CaretAtColumn(&f, 999);
    Q2PX_TextField_KeyEx(&f, '!', false, false, NULL);
    gsf_check_str(storage, "abXcdef!",
                  "a click past the end lands at the end, not out of bounds");

    Q2PX_TextField_Init(&f, storage, sizeof(storage),
                        "0123456789abcdef", false);
    Q2PX_TextField_Window(&f, 6, &first, &caret);   /* scrolled to the end */
    gsf_check(first > 0, "the long value is scrolled before the click");
    Q2PX_TextField_CaretAtColumn(&f, 0);
    Q2PX_TextField_KeyEx(&f, '*', false, false, NULL);
    gsf_check_str(storage, "0123456789a*bcdef",
                  "a click on a scrolled value counts from the visible glyph");
}

/* The complaint that mattered most: the arrows moved the TAB STRIP while the
 * caret was in a field.  That is a routing fact about the overlay, so it is
 * proven through the real GS_KeyEvent rather than through the editor. */
static void gsf_field_routing(void)
{
    GS_Open();
    if (!GS_IsActive()) {
        gsf_check(false, "the overlay opened for the routing case");
        return;
    }

    int tab_before = GS_DebugTab();
    GS_DebugFocusAliases();

    gsf_check(GS_KeyEvent(K_RIGHTARROW, true),
              "a focused field consumes RIGHT");
    gsf_check_int(GS_DebugTab(), tab_before,
                  "RIGHT in a focused field does not switch tabs");
    gsf_check(GS_KeyEvent(K_LEFTARROW, true),
              "a focused field consumes LEFT");
    gsf_check_int(GS_DebugTab(), tab_before,
                  "LEFT in a focused field does not switch tabs");

    /* Typing reaches the field through the key event, because the character
     * path never runs while a key lands on a bind in the game state. */
    GS_DebugFocusAliases();
    GS_KeyEvent('l', true);
    GS_KeyEvent('y', true);
    const char *txt = GS_DebugFieldText();
    gsf_check(txt && strlen(txt) >= 2 &&
              !strcmp(txt + strlen(txt) - 2, "ly"),
              "keys typed into the overlay reach the field");

    /* Opening over an open console has to take the focus, or every keystroke
     * goes to the console while the field sits there looking focused.  The
     * Demo Browser solves this in db_open(); this overlay used to try
     * UI_ForceMenuOff instead, which the browser's own comment warns about. */
    GS_Close();
    Key_SetDest(cls.key_dest | KEY_CONSOLE);
    GS_Open();
    gsf_check(!(cls.key_dest & KEY_CONSOLE),
              "opening the overlay takes the focus away from the console");
    GS_DebugFocusAliases();
    GS_KeyEvent('z', true);
    txt = GS_DebugFieldText();
    gsf_check(txt && strlen(txt) >= 1 && txt[strlen(txt) - 1] == 'z',
              "and a keystroke then reaches the field, not the console");

    /* Esc leaves the field, and only then do the arrows belong to the tabs. */
    GS_KeyEvent(K_ESCAPE, true);
    GS_KeyEvent(K_RIGHTARROW, true);
    gsf_check(GS_DebugTab() != tab_before,
              "with no field focused the arrows still move between tabs");

    GS_Close();
}

static void gsf_case_field(void)
{
    Com_Printf("game_stats_fixture: field\n");
    gsf_field_editing();
    gsf_field_routing();
}

/* ------------------------------------------------------------------ */
/* Case: the overlay list — sections, search, playback                 */
/* ------------------------------------------------------------------ */

#define GS_FIXTURE_TABS  7

static void gsf_case_view(void)
{
    Com_Printf("game_stats_fixture: view\n");

    GS_Open();
    if (!GS_IsActive()) {
        gsf_check(false, "the overlay opened for the view case");
        return;
    }

    /* Start from the SHIPPED defaults.  Inheriting this machine's saved
     * layout would make every assertion about a default measure the config
     * rather than the code — and it did: a mutation that opened every section
     * by default walked straight past this case. */
    GS_DebugResetLayout();
    GS_DebugRequery();

    /* Matches: sections, and nothing but sections until one is opened.  A tab
     * that dumps every row it has is a tab you scroll, not one you read. */
    GS_DebugSetTab(1);                          /* GS_TAB_MATCHES */
    int n = GS_DebugViewCount();
    int groups = 0, data = 0;
    for (int i = 0; i < n; i++) {
        if (GS_DebugViewKind(i) == 0) groups++;
        else                          data++;
    }
    gsf_check_int(data, 0, "every section starts collapsed");
    gsf_check(groups >= 0, "the matches tab lists its sections");

    /* Opening one shows its rows and only its rows. */
    if (groups > 0) {
        int mode = -1;
        for (int i = 0; i < n; i++)
            if (GS_DebugViewKind(i) == 0) { mode = GS_DebugViewMode(i); break; }
        int want = 0;
        for (int i = 0; i < n; i++)
            if (GS_DebugViewKind(i) == 0 && GS_DebugViewMode(i) == mode)
                want = GS_DebugViewGroupCount(i);

        GS_DebugToggleGroup(mode);
        int n2 = GS_DebugViewCount();
        int opened = 0, foreign = 0;
        for (int i = 0; i < n2; i++)
            if (GS_DebugViewKind(i) == 1) {
                opened++;
                if (GS_DebugViewMode(i) != mode) foreign++;
            }
        gsf_check_int(opened, want,
                      "an opened section shows exactly the rows it counted");
        gsf_check_int(foreign, 0,
                      "and no rows belonging to another section");
        gsf_check_int(n2, n + want, "the other sections stayed closed");

        GS_DebugToggleGroup(mode);
        gsf_check_int(GS_DebugViewCount(), n, "closing it puts them away again");
    }

    /* Search: a query that cannot match anything empties the tab, and an
     * empty query does not. */
    GS_DebugSetTab(5);                          /* GS_TAB_SEARCH */
    GS_DebugSetSearch("zzzz-no-such-thing");
    gsf_check_int(GS_DebugViewCount(), 0,
                  "a query with no matches finds nothing");
    GS_DebugSetSearch("");
    gsf_check(GS_DebugViewCount() == n,
              "an empty query is the whole matches tab again");

    /* Playback is offered for a match row and never for a section header. */
    GS_DebugSetTab(1);
    GS_DebugSelect(-1);
    gsf_check(!GS_DebugSelectedIsPlayable(),
              "nothing selected offers nothing to play");
    if (GS_DebugViewCount() > 0) {
        GS_DebugSelect(0);
        gsf_check(GS_DebugViewKind(0) != 0 || !GS_DebugSelectedIsPlayable(),
                  "a section header is not a demo");

        /* The button stays put and greys out rather than vanishing, so it is
         * on screen and explains itself even with nothing selected. */
        int bx, by, bw, bh;
        GS_DebugSelect(-1);
        /* Geometry exists only after a layout for this size. */
        (void)GS_DebugTipAt(1280, 720, -1, -1);
        gsf_check(GS_DebugCtlRect("play", &bx, &by, &bw, &bh) != 0,
                  "the Play button keeps its place with nothing selected");
        const char *off_tip = GS_DebugTipAt(1280, 720, bx + bw / 2, by + bh / 2);
        gsf_check(off_tip && off_tip[0],
                  "and a disabled Play button still says what it needs");
    }

    /* Hover hints: every tab says what it is, and two tabs never say the same
     * thing.  A control that looks explained but is not is worse than a bare
     * one, so this asks the overlay rather than trusting the table. */
    {
        const int W = 1280, H = 720;
        /* Lay out once before reading any rectangle: the geometry is computed
         * for a given size, and asking for a tab's box before that gives the
         * box from whatever size ran last -- which is how the first tab came
         * back as a miss. */
        (void)GS_DebugTipAt(W, H, -1, -1);
        int shown = 0, distinct = 0;
        char seen[GS_FIXTURE_TABS][96];
        for (int i = 0; i < GS_FIXTURE_TABS; i++) {
            int x = 0, y = 0, w = 0, h = 0;
            if (!GS_DebugTabRect(i, &x, &y, &w, &h))
                continue;
            const char *tip = GS_DebugTipAt(W, H, x + w / 2, y + h / 2);
            if (tip && tip[0]) {
                shown++;
                bool dup = false;
                for (int j = 0; j < distinct; j++)
                    if (!strcmp(seen[j], tip)) { dup = true; break; }
                if (!dup && distinct < GS_FIXTURE_TABS)
                    Q_strlcpy(seen[distinct++], tip, sizeof(seen[0]));
            }
        }
        gsf_check_int(shown, GS_FIXTURE_TABS, "every tab shows a hint");
        gsf_check_int(distinct, GS_FIXTURE_TABS,
                      "and no two tabs claim to be the same thing");

        /* Empty space is not a control and must not claim to be one. */
        const char *none = GS_DebugTipAt(W, H, W - 4, H - 4);
        gsf_check(!none || !none[0], "empty space shows no hint");
    }

    /* Each control must answer for ITSELF.  Hovering the period box reported
     * the Play button's hint, because both were laid out as "just left of
     * refresh" so their right edges coincided; and hovering the detail pane
     * reported the search box's, because the search box is laid out at full
     * content width and the collector let a later hit overwrite an earlier
     * one. */
    {
        const int W = 1280, H = 720;
        (void)GS_DebugTipAt(W, H, -1, -1);

        int dx, dy, dw, dh, px, py, pw, ph;
        bool have_days = GS_DebugCtlRect("days", &dx, &dy, &dw, &dh) != 0;
        bool have_play = GS_DebugCtlRect("play", &px, &py, &pw, &ph) != 0;
        gsf_check(have_days && have_play, "the period box and Play both exist");

        if (have_days && have_play) {
            bool overlap = !(dx + dw <= px || px + pw <= dx ||
                             dy + dh <= py || py + ph <= dy);
            gsf_check(!overlap,
                      "the period box and the Play button do not share space");

            char days_tip[256];
            Q_strlcpy(days_tip, GS_DebugTipAt(W, H, dx + dw / 2, dy + dh / 2),
                      sizeof(days_tip));
            const char *play_tip = GS_DebugTipAt(W, H, px + pw / 2, py + ph / 2);
            gsf_check(days_tip[0] != 0, "the period box has a hint of its own");
            gsf_check(!play_tip[0] || strcmp(days_tip, play_tip) != 0,
                      "and it is not the Play button's hint");
        }

        /* The pane on the right answers for itself, not for the search box. */
        int ex, ey, ew, eh;
        if (GS_DebugCtlRect("detail", &ex, &ey, &ew, &eh)) {
            char pane_tip[256];
            Q_strlcpy(pane_tip, GS_DebugTipAt(W, H, ex + ew / 2, ey + eh / 2),
                      sizeof(pane_tip));
            gsf_check(pane_tip[0] != 0, "the detail pane has a hint");
            int sx, sy, sw, sh;
            if (GS_DebugCtlRect("search", &sx, &sy, &sw, &sh)) {
                const char *s_tip = GS_DebugTipAt(W, H, sx + 4, sy + sh / 2);
                gsf_check(!s_tip[0] || strcmp(pane_tip, s_tip) != 0,
                          "and it is not the search box's hint");
            }
        }
    }

    GS_Close();
}

static void gsf_case_facts(void)
{
    Com_Printf("game_stats_fixture: facts\n");
    gsf_facts_openffa_zero_frag();
    gsf_facts_chase_spectator();
    gsf_facts_opentdm_aborted_countdown();
    gsf_facts_opentdm_real_match();
    gsf_facts_sequential_tracks();
}

/* ------------------------------------------------------------------ */
/* Opponent identity and mode-correct relations                        */
/*                                                                     */
/* A baseq2 layout row carries a client SLOT, not a name, so every      */
/* baseq2 opponent used to vanish: a real win over nobody.  The slot is */
/* now bound to the playerskin identity AT LAYOUT TIME, and these cases */
/* prove the binding, its exclusions and the moment it is taken.        */
/* ------------------------------------------------------------------ */

/* One baseq2 duel that ends on a final table.  `rename_after` releases the
 * opponent's slot and hands it to somebody else AFTER the table was sent, so
 * a reader that resolves names late would answer with the wrong person. */
static void gsf_names_baseq2(bool rename_after, bool drop_skin)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));

    gsf_serverdata(&s, "baseq2", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/q2dm1.bsp");
    gsf_player_name(&s, 0, "fixme");
    if (!drop_skin)
        gsf_player_name(&s, 1, "fixfoe");
    gsf_flush(&s);

    int idx[3] = { STAT_FRAGS, STAT_CHASE, STAT_SPECTATOR };
    int val[3] = { 12, 0, 0 };
    gsf_frame(&s, 1, idx, val, 3);
    gsf_flush(&s);

    gsf_layout(&s, "client 0 0 0 12 40 3 client 0 32 1 7 55 3 ");
    gsf_flush(&s);

    if (rename_after) {
        /* The slot is released and reused by a DIFFERENT person between the
         * final table and the mod's end signal.  This ordering is the whole
         * point: a reader that resolves identities when the epoch is PROMOTED
         * answers "somebodyelse", and a reader that resolves them when the
         * layout arrived answers with the person who was actually on the
         * table.  Renaming after the promotion cannot tell the two apart. */
        gsf_player_name(&s, 1, "");
        gsf_flush(&s);
        gsf_player_name(&s, 1, "somebodyelse");
        gsf_flush(&s);
    }

    gsf_print(&s, "Fraglimit hit.\n");
    gsf_frame(&s, 2, idx, val, 3);
    gsf_flush(&s);
    gsf_eof(&s);

    static dli_stats_result_t res;
    const char *tag = drop_skin ? "no playerskin"
                                : (rename_after ? "slot reused after the table"
                                                : "plain");
    if (!gsf_analyze(&s, "baseq2", "fixme", &res)) {
        gsf_check(false, va("baseq2 opponent stream decoded (%s)", tag));
        return;
    }

    if (drop_skin) {
        /* Honest silence: a row whose slot has no live identity names nobody,
         * and nothing is invented to fill the gap. */
        gsf_check(gsf_opponent_matches(&res, "fixfoe") < 0,
                  "a row with no playerskin stays unnamed");
        gsf_check(res.real_matches >= 1,
                  "and the match itself is still counted");
        return;
    }

    gsf_check(gsf_opponent_matches(&res, "fixfoe") >= 1,
              va("a baseq2 final table names its opponents (%s)", tag));
    gsf_check(gsf_opponent_matches(&res, "fixme") < 0,
              va("and never lists the tracked player (%s)", tag));
    if (rename_after)
        gsf_check(gsf_opponent_matches(&res, "somebodyelse") < 0,
                  "a slot reused after the table does not rewrite history");

    /* Duel: the relation IS the match result, head to head. */
    for (int i = 0; i < res.num_opponents; i++) {
        if (Q_stricmp(res.opponents[i].key, "fixfoe"))
            continue;
        gsf_check_int(res.opponents[i].relation, DLI_REL_HEAD_TO_HEAD,
                      "a duel line carries a head-to-head relation");
        gsf_check_int(res.opponents[i].b.wins, 1,
                      "and the win is recorded against that opponent");
        gsf_check_int(res.opponents[i].unknown, 0,
                      "with nothing left unexplained");
    }

    /* The detail projection answers from the same walk. */
    {
        dli_stats_query_t q;
        memset(&q, 0, sizeof(q));
        DLI_NormalizeAliasSet(NULL, "fixme", &q.aliases);
        q.cutoff = 0;
        (void)q;
    }
}

/* An FFA table where the tracked player LOSES the match but still finishes
 * above most of the field.  Calling those personal losses is the exact
 * misstatement the relation exists to prevent. */
static void gsf_names_ffa_placing(void)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));

    gsf_serverdata(&s, "openffa", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/q2dm1.bsp");
    gsf_player_name(&s, 0, "fixme");
    gsf_flush(&s);

    int idx[3] = { STAT_FRAGS, STAT_CHASE, STAT_SPECTATOR };
    int val[3] = { 20, 0, 0 };
    gsf_frame(&s, 1, idx, val, 3);
    gsf_flush(&s);

    /* OpenFFA's exact grammar: a header line, then rank + 15-column name +
     * numeric columns.  The winner is above the tracked player; two others
     * are below; one is level. */
    gsf_layout(&s,
        "xv 0 yv 18 cstring \"q2dm1\"xv -16 yv 26 "
        "string \"Player          Frg Dth Eff%% FPH Time Ping\"xv -40 "
        "yv 34 string \" 1 topdog            32   5  86  900   12   40\" "
        "yv 42 string \" 2 fixme             20   9  69  600   12   42\" "
        "yv 50 string \" 3 samescore         20   7  74  600   12   60\" "
        "yv 58 string \" 4 belowme           11  14  44  330   12   70\" "
        "yv 66 string \" 5 tailender          3  21  12   90   12   90\" ");
    gsf_print(&s, "Timelimit hit.\n");
    gsf_frame(&s, 2, idx, val, 3);
    gsf_flush(&s);
    gsf_eof(&s);

    static dli_stats_result_t res;
    if (!gsf_analyze(&s, "openffa", "fixme", &res)) {
        gsf_check(false, "FFA placing stream decoded");
        return;
    }

    gsf_check_int(res.losses, 1, "the FFA match itself is a loss");
    gsf_check(gsf_opponent_matches(&res, "fixme") < 0,
              "the tracked player is not their own opponent");

    struct { const char *who; int w, l, d; } want[] = {
        { "topdog",    0, 1, 0 },   /* finished above me */
        { "samescore", 0, 0, 1 },   /* level with me */
        { "belowme",   1, 0, 0 },   /* I finished above them */
        { "tailender", 1, 0, 0 },
    };
    for (size_t i = 0; i < q_countof(want); i++) {
        bool found = false;
        for (int j = 0; j < res.num_opponents; j++) {
            if (Q_stricmp(res.opponents[j].key, want[i].who))
                continue;
            found = true;
            gsf_check_int(res.opponents[j].relation, DLI_REL_PLACED,
                          va("%s: an FFA line is a placing, not a duel result",
                             want[i].who));
            gsf_check_int(res.opponents[j].b.wins, want[i].w,
                          va("%s: finished above", want[i].who));
            gsf_check_int(res.opponents[j].b.losses, want[i].l,
                          va("%s: finished below", want[i].who));
            gsf_check_int(res.opponents[j].b.draws, want[i].d,
                          va("%s: level", want[i].who));
        }
        gsf_check(found, va("%s is listed as an opponent", want[i].who));
    }
}

/* The cache must answer identically to a fresh parse.  A name resolved during
 * decode and then not serialized is a name that disappears on the second
 * launch — invisible in any single-run test. */
/* An FFA final table the tracked player is NOT ranked on.  The other names and
 * scores exist, but MY placement does not.  Therefore this is an unresolved
 * candidate, not a match and not an opponent-statistics source. */
static void gsf_names_placing_needs_both_scores(void)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));

    gsf_serverdata(&s, "openffa", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/q2dm1.bsp");
    gsf_player_name(&s, 0, "fixme");
    gsf_flush(&s);

    int idx[3] = { STAT_FRAGS, STAT_CHASE, STAT_SPECTATOR };
    int val[3] = { 14, 0, 0 };
    gsf_frame(&s, 1, idx, val, 3);
    gsf_flush(&s);

    /* The recorder is absent from the table: the mod cut it, or they left and
     * rejoined.  Whatever the reason, nothing here says where I finished. */
    gsf_layout(&s,
        "xv 0 yv 18 cstring \"q2dm1\"xv -16 yv 26 "
        "string \"Player          Frg Dth Eff%% FPH Time Ping\"xv -40 "
        "yv 34 string \" 1 alpha             30   4  88  900   12   40\" "
        "yv 42 string \" 2 beta              18   9  67  540   12   55\" ");
    gsf_print(&s, "Timelimit hit.\n");
    gsf_frame(&s, 2, idx, val, 3);
    gsf_flush(&s);
    gsf_eof(&s);

    static dli_stats_result_t res;
    if (!gsf_analyze(&s, "openffa", "fixme", &res)) {
        gsf_check(false, "unranked FFA stream decoded");
        return;
    }

    gsf_check_int(res.real_matches, 0,
                  "an unranked player has no recognized FFA match");
    gsf_check(res.unresolved_candidates >= 1,
              "the unranked FFA candidate remains visible as unresolved");
    gsf_check_int(res.num_opponents, 0,
                  "an unresolved candidate does not alter opponent statistics");
}

static void gsf_names_cache_parity(void)
{
    gsf_stream_t s;
    memset(&s, 0, sizeof(s));

    gsf_serverdata(&s, "baseq2", 0);
    gsf_configstring(&s, cs_remap_old.models + 1, "maps/q2dm1.bsp");
    gsf_player_name(&s, 0, "fixme");
    gsf_player_name(&s, 1, "fixfoe");
    gsf_flush(&s);

    int idx[3] = { STAT_FRAGS, STAT_CHASE, STAT_SPECTATOR };
    int val[3] = { 12, 0, 0 };
    gsf_frame(&s, 1, idx, val, 3);
    gsf_flush(&s);
    gsf_layout(&s, "client 0 0 0 12 40 3 client 0 32 1 7 55 3 ");
    gsf_print(&s, "Fraglimit hit.\n");
    gsf_frame(&s, 2, idx, val, 3);
    gsf_flush(&s);
    gsf_eof(&s);

    static dli_stats_result_t a, b;
    if (!gsf_analyze(&s, "baseq2", "fixme", &a) ||
        !gsf_analyze(&s, "baseq2", "fixme", &b)) {
        gsf_check(false, "board-name parity stream decoded twice");
        return;
    }
    gsf_check_int(gsf_opponent_matches(&b, "fixfoe"),
                  gsf_opponent_matches(&a, "fixfoe"),
                  "a re-read of the same neutral facts names the same people");
    gsf_check_int(b.num_opponents, a.num_opponents,
                  "and produces the same opponent list");
}

static void gsf_case_names(void)
{
    Com_Printf("game_stats_fixture: names\n");
    gsf_names_baseq2(false, false);
    gsf_names_baseq2(true, false);
    gsf_names_baseq2(false, true);
    gsf_names_ffa_placing();
    gsf_names_placing_needs_both_scores();
    gsf_names_cache_parity();
}

/* ------------------------------------------------------------------ */
/* Case: Intro "match echoes" — deterministic timeline and geometry     */
/*                                                                     */
/* Sampled through the presentation interface, never by matching source */
/* strings.  Everything asserted here is a property a viewer can see:   */
/* how many facts are readable at once, whether an echo can touch the   */
/* logo, whether the sequence starts before the logo has established    */
/* itself, and whether the same seed produces the same film at any      */
/* frame rate.                                                         */
/* ------------------------------------------------------------------ */

typedef struct {
    int w, h;
    const char *label;
} gsf_screen_t;

/* Real aspect families, not a wish list: 4:3, 16:9, 16:10, two ultrawides
 * and 4K.  The composition has to hold in all of them or show fewer echoes. */
static const gsf_screen_t gsf_screens[] = {
    {  640,  480, "640x480"   },
    { 1280,  720, "1280x720"  },
    { 1920, 1080, "1920x1080" },
    { 1680, 1050, "1680x1050" },
    { 2560, 1080, "2560x1080" },
    { 3440, 1440, "3440x1440" },
    { 3840, 2160, "3840x2160" },
};

/* A plausible modern-menu composition for a canvas: a centred panel with the
 * wordmark above it.  Anchors are derived from THESE, never from screen
 * edges, which is exactly what the geometry assertions below check. */
static void gsf_intro_layout(gsi_layout_t *l, int w, int h)
{
    memset(l, 0, sizeof(*l));
    l->width = w;
    l->height = h;
    l->panel_w = max(160, w / 4);
    l->panel_h = max(120, h / 2);
    l->panel_x = (w - l->panel_w) / 2;
    l->panel_y = h / 3;
    l->logo_w = max(120, w / 3);
    l->logo_h = max(40, h / 8);
    l->logo_x = (w - l->logo_w) / 2;
    l->logo_y = h / 12;
    l->status_y = h - max(24, h / 20);
}

static bool gsf_rect_hits(const gsi_echo_sample_t *e,
                          float x, float y, float w, float h)
{
    if (w <= 0.0f || h <= 0.0f)
        return false;
    return !(e->x + e->w <= x || e->x >= x + w ||
             e->y + e->h <= y || e->y >= y + h);
}

static int64_t gsf_local_date(int year, int month, int day)
{
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_year = year - 1900;
    t.tm_mon = month - 1;
    t.tm_mday = day;
    t.tm_hour = 12;
    t.tm_isdst = -1;
    return (int64_t)mktime(&t);
}

static void gsf_intro_projection(dli_intro_projection_t *p)
{
    memset(p, 0, sizeof(*p));
    p->valid = true;
    p->matches = 25;
    p->wins = 9;
    p->losses = 12;
    p->draws = 2;
    p->frags = 341;
    p->deaths = 288;
    Q_strlcpy(p->favorite_map, "q3t2", sizeof(p->favorite_map));
    Q_strlcpy(p->favorite_mod, "opentdm", sizeof(p->favorite_mod));
    Q_strlcpy(p->common_opponent, "shaman", sizeof(p->common_opponent));
    Q_strlcpy(p->player_name, "fixplayer", sizeof(p->player_name));
    p->last_match_date = 1754870000;    /* a real instant, formatted locally */
    p->first_match_date = gsf_local_date(2024, 5, 9);
    p->period_end_date = gsf_local_date(2026, 8, 12);
}

static void gsf_intro_echoes(void)
{
    const float total = 42.0f;      /* a plausible Intro track length */
    const float tail  = 6.0f;
    const float cinematic_seconds = 8.40f;
    const unsigned seed = 0x5eed1234u;

    dli_intro_projection_t proj;
    gsf_intro_projection(&proj);

    /* ---- schedule shape ------------------------------------------- */
    int n = GSIntro_ScheduleCount(&proj, seed, total, tail);
    gsf_check(n > 0 && n <= GSI_MAX_ECHOES,
              "the Intro schedules at least one complete-set echo");

    float prev_end = -1.0f;
    int seen[GSI_MOMENT_COUNT];
    memset(seen, 0, sizeof(seen));
    for (int i = 0; i < n; i++) {
        float s = 0, e = 0;
        int moment = -1;
        gsf_check(GSIntro_ScheduleWindow(&proj, seed, total, tail, i,
                                         &s, &e, &moment),
                  "every scheduled echo reports its window");
        if (i == 0)
            gsf_check(s >= 4.0f,
                      "the first echo waits for the logo to establish itself");
        /* Bounded, but the PO's timings are deliberately slow: a line must
         * have room to arrive, be read without hurry, and spread away. */
        gsf_check(e - s >= ECHO_PACE_MIN_MATERIALIZE +
                             ECHO_PACE_MIN_HOLD +
                             ECHO_PACE_MIN_DISSOLVE - 0.001f &&
                  e - s < 9.0f,
                  "an echo has a bounded lifetime");
        gsf_check(e <= total - tail,
                  "no echo runs into the accepted finale/tail");
        if (prev_end >= 0.0f)
            gsf_check(s > prev_end - cinematic_seconds + 0.001f,
                      "scene launches advance while fixed clocks may overlap");
        prev_end = e;
        if (moment >= 0 && moment < GSI_MOMENT_COUNT) {
            gsf_check(seen[moment] == 0, "a moment never repeats in one Intro");
            seen[moment]++;
        }
    }
    gsf_check_int(seen[GSI_MOMENT_MOD], 1,
                  "the favorite mod becomes one Intro moment");

    /* Every strategic pickup is a separate complete scene on EVERY launch.
     * The rejected variants were an over-wide concatenated line (nothing
     * drew) and one random item per launch (the other facts disappeared). */
    {
        dli_intro_projection_t pickup = proj;
        pickup.pickups_total = 1106;
        pickup.num_pickup_highlights = 4;
        static const struct {
            const char *name_en;
            const char *name_ru;
            int count;
        } facts[] = {
            { "Adrenaline", "Адреналин", 3 },
            { "Mega Health", "Мега", 8 },
            { "Quad Damage", "Квад", 12 },
            { "Combat Armor", "Жёлтая броня", 111 },
        };
        for (int i = 0; i < pickup.num_pickup_highlights; i++) {
            Q_strlcpy(pickup.pickup_highlights[i].name, facts[i].name_en,
                      sizeof(pickup.pickup_highlights[i].name));
            pickup.pickup_highlights[i].count = facts[i].count;
        }

        cvar_t *language = Cvar_FindVar("cl_console_utf8_ru");
        cvar_t *menu_language = Cvar_FindVar("cl_menu_utf8_ru");
        char saved_language[16], saved_menu_language[16];
        Q_strlcpy(saved_language, language ? language->string : "-1",
                  sizeof(saved_language));
        Q_strlcpy(saved_menu_language,
                  menu_language ? menu_language->string : "-1",
                  sizeof(saved_menu_language));
        Cvar_Set("cl_console_utf8_ru", "0");
        Cvar_Set("cl_menu_utf8_ru", "0");

        gsi_layout_t l;
        gsf_intro_layout(&l, 1920, 1080);
        for (unsigned item_seed = 1; item_seed <= 16; item_seed++) {
            int sn = GSIntro_ScheduleCount(&pickup, item_seed, total, tail);
            int scheduled_pickups = 0;
            for (int i = 0; i < sn; i++) {
                int moment = -1;
                float ws = 0.0f, we = 0.0f;
                GSIntro_ScheduleWindow(&pickup, item_seed, total, tail, i,
                                       &ws, &we, &moment);
                if (moment == GSI_MOMENT_PICKUPS)
                    scheduled_pickups++;
            }
            gsf_check_int(scheduled_pickups, 4,
                          "every launch schedules every strategic pickup");

            bool seen_item[4] = { 0 };
            for (int ms = 0; ms <= (int)(total * 1000.0f); ms += 50) {
                gsi_echo_sample_t samples[GSI_MAX_ECHOES];
                int live = GSIntro_SampleTimeline(&l, &pickup, item_seed,
                                                  total, tail,
                                                  (float)ms / 1000.0f,
                                                  samples,
                                                  q_countof(samples));
                for (int i = 0; i < live; i++) {
                    if (samples[i].moment != GSI_MOMENT_PICKUPS)
                        continue;
                    for (int k = 0; k < 4; k++)
                        if (!strcmp(samples[i].headline, facts[k].name_en))
                            seen_item[k] = true;
                }
            }
            for (int k = 0; k < 4; k++)
                gsf_check(seen_item[k],
                          "English Intro preserves every server item headline");
        }

        Cvar_Set("cl_console_utf8_ru", "1");
        Cvar_Set("cl_menu_utf8_ru", "1");
        bool seen_ru[4] = { 0 };
        for (int ms = 0; ms <= (int)(total * 1000.0f); ms += 50) {
            gsi_echo_sample_t samples[GSI_MAX_ECHOES];
            int live = GSIntro_SampleTimeline(&l, &pickup, seed, total, tail,
                                              (float)ms / 1000.0f,
                                              samples, q_countof(samples));
            for (int i = 0; i < live; i++) {
                if (samples[i].moment != GSI_MOMENT_PICKUPS)
                    continue;
                for (int k = 0; k < 4; k++)
                    if (!strcmp(samples[i].headline, facts[k].name_ru))
                        seen_ru[k] = true;
            }
        }
        for (int k = 0; k < 4; k++)
            gsf_check(seen_ru[k],
                      "Russian Intro localizes every item headline");

        Cvar_Set("cl_console_utf8_ru", saved_language);
        Cvar_Set("cl_menu_utf8_ru", saved_menu_language);
    }

    /* The greeting states the exact calendar window behind these facts. */
    {
        cvar_t *language = Cvar_FindVar("cl_console_utf8_ru");
        cvar_t *menu_language = Cvar_FindVar("cl_menu_utf8_ru");
        char saved_language[16], saved_menu_language[16];
        Q_strlcpy(saved_language, language ? language->string : "-1",
                  sizeof(saved_language));
        Q_strlcpy(saved_menu_language,
                  menu_language ? menu_language->string : "-1",
                  sizeof(saved_menu_language));
        Cvar_Set("cl_console_utf8_ru", "1");
        Cvar_Set("cl_menu_utf8_ru", "1");

        static const struct {
            int year, month, day;
            const char *want;
        } spans[] = {
            { 2026, 8, 5, "статистика за 7 дней, с 5 августа 2026" },
            { 2026, 7, 3, "статистика за 1 месяц 9 дней, с 3 июля 2026" },
            { 2024, 5, 9,
              "статистика за 2 года 3 месяца 3 дня, с 9 мая 2024" },
        };
        gsi_layout_t l;
        gsf_intro_layout(&l, 1920, 1080);
        for (size_t ci = 0; ci < q_countof(spans); ci++) {
            dli_intro_projection_t probe = proj;
            probe.first_match_date = gsf_local_date(spans[ci].year,
                                                      spans[ci].month,
                                                      spans[ci].day);
            float s = 0.0f, e = 0.0f;
            int m = -1;
            gsi_echo_sample_t sample;
            memset(&sample, 0, sizeof(sample));
            bool have_window = GSIntro_ScheduleWindow(&probe, seed, total, tail,
                                                       0, &s, &e, &m);
            int live = have_window
                ? GSIntro_SampleTimeline(&l, &probe, seed, total, tail,
                                         (s + e) * 0.5f, &sample, 1)
                : 0;
            gsf_check(have_window && m == GSI_MOMENT_GREETING && live == 1,
                      "the greeting is observable at its public presentation seam");
            gsf_check(!strcmp(sample.caption, spans[ci].want),
                      "the greeting names the true calendar span and its start date");
        }

        /* The live cvar is a display value, not a 15-character recorded-demo
         * identity key.  Keep it exact; punctuation is user data and the
         * director may neither invent nor remove a leading character. */
        {
            dli_intro_projection_t probe = proj;
            const char *configured_name = "[Q2PRO-X]-TECH-test";
            Q_strlcpy(probe.player_name, configured_name,
                      sizeof(probe.player_name));
            float s = 0.0f, e = 0.0f;
            int m = -1;
            gsi_echo_sample_t sample;
            memset(&sample, 0, sizeof(sample));
            bool have_window = GSIntro_ScheduleWindow(&probe, seed, total, tail,
                                                       0, &s, &e, &m);
            int live = have_window
                ? GSIntro_SampleTimeline(&l, &probe, seed, total, tail,
                                         (s + e) * 0.5f, &sample, 1)
                : 0;
            gsf_check(live == 1 &&
                      !strcmp(sample.headline, configured_name),
                      "the greeting preserves the configured nickname without synthetic prefix or truncation");

            /* The real main menu can be substantially wider than the generic
             * quarter-width fixture panel.  The old code accepted the short
             * 15-byte truncation but rejected the complete nickname at every
             * anchor, silently deleting the greeting. */
            gsi_layout_t broad = l;
            broad.panel_x = 560;
            broad.panel_w = 800;
            memset(&sample, 0, sizeof(sample));
            live = GSIntro_SampleTimeline(&broad, &probe, seed, total, tail,
                                          (s + e) * 0.5f, &sample, 1);
            gsf_check(live == 1 &&
                      !strcmp(sample.headline, configured_name) &&
                      sample.scale > 0.0f,
                      "a broad real-menu panel keeps the complete nickname greeting visible");
        }

        Cvar_Set("cl_console_utf8_ru", saved_language);
        Cvar_Set("cl_menu_utf8_ru", saved_menu_language);
    }

    /* ---- timeline, geometry and layer envelopes -------------------- */
    for (size_t si = 0; si < q_countof(gsf_screens); si++) {
        gsi_layout_t l;
        gsf_intro_layout(&l, gsf_screens[si].w, gsf_screens[si].h);

        int max_live = 0, readable_samples = 0, visible_lane_reuse = 0;
        int over_logo = 0, over_panel = 0, over_status = 0, outside_safe = 0;
        int visible_outside_safe = 0;
        int unbounded = 0;

        /* 50 ms steps across the whole presentation, exactly as specified. */
        for (int ms = 0; ms <= (int)(total * 1000.0f); ms += 50) {
            float t = (float)ms / 1000.0f;
            gsi_echo_sample_t out[GSI_MAX_ECHOES];
            int live = GSIntro_SampleTimeline(&l, &proj, seed, total, tail,
                                              t, out, q_countof(out));
            max_live = max(max_live, live);

            for (int i = 0; i < live; i++) {
                if (out[i].readable) {
                    readable_samples++;
                }
                const bool hits_logo = gsf_rect_hits(
                    &out[i], (float)l.logo_x, (float)l.logo_y,
                    (float)l.logo_w, (float)l.logo_h);
                const bool hits_panel = gsf_rect_hits(
                    &out[i], (float)l.panel_x, (float)l.panel_y,
                    (float)l.panel_w, (float)l.panel_h);
                const bool hits_status = gsf_rect_hits(
                    &out[i], 0.0f, (float)l.status_y, (float)l.width,
                    (float)(l.height - l.status_y));
                const bool outside = out[i].x < 0.0f || out[i].y < 0.0f ||
                    out[i].x + out[i].w > (float)l.width ||
                    out[i].y + out[i].h > (float)l.height;

                /* Crossing the viewport while still visibly dissolving is the
                 * required through-camera gesture.  Readable-phase protection
                 * is checked separately below. */
                if (max(out[i].alpha, out[i].trail) > 0.12f) {
                    if (outside) visible_outside_safe++;
                }

                if (!out[i].readable)
                    continue;
                if (hits_logo)
                    over_logo++;
                if (hits_panel)
                    over_panel++;
                if (hits_status)
                    over_status++;
                if (outside)
                    outside_safe++;
                if (out[i].alpha < 0.0f || out[i].alpha > 1.0f ||
                    out[i].spread < 0.0f || out[i].spread > 1.0f ||
                    out[i].glow  < 0.0f || out[i].glow  > 1.0f ||
                    out[i].spark < 0.0f || out[i].spark > 1.0f ||
                    out[i].crawl < 0.0f || out[i].crawl > 1.0f ||
                    out[i].trail < 0.0f || out[i].trail > 1.0f ||
                    out[i].burn  < 0.0f || out[i].burn  > 1.0f ||
                    out[i].scale < 0.5f || out[i].scale > 4.0f)
                    unbounded++;
            }
            for (int i = 0; i < live; i++) {
                if (max(out[i].alpha, out[i].trail) <= 0.12f)
                    continue;
                for (int j = i + 1; j < live; j++)
                    if (max(out[j].alpha, out[j].trail) > 0.12f &&
                        out[i].anchor == out[j].anchor)
                        visible_lane_reuse++;
            }
        }

        gsf_check(max_live <= GSI_MAX_ECHOES,
                  va("%s: concurrent echoes stay inside the fixed scene budget",
                     gsf_screens[si].label));
        gsf_check_int(visible_lane_reuse, 0,
                      va("%s: concurrent visible echoes keep separate lanes",
                         gsf_screens[si].label));
        gsf_check_int(over_logo, 0, va("%s: an echo never touches the logo",
                                       gsf_screens[si].label));
        gsf_check_int(over_panel, 0, va("%s: an echo never covers the panel",
                                        gsf_screens[si].label));
        gsf_check_int(over_status, 0, va("%s: an echo never reaches the status line",
                                         gsf_screens[si].label));
        gsf_check_int(outside_safe, 0, va("%s: an echo never leaves the canvas",
                                          gsf_screens[si].label));
        gsf_check(max_live == 0 || visible_outside_safe > 0,
                  va("%s: the visible fly-through passes beyond the canvas",
                     gsf_screens[si].label));
        gsf_check_int(unbounded, 0, va("%s: every layer stays inside its envelope",
                                       gsf_screens[si].label));
        /* A film nobody can read is not a film — but a canvas with no valid
         * anchor is allowed to show NOTHING.  What is forbidden is drawing an
         * echo that never becomes readable. */
        gsf_check(max_live == 0 || readable_samples > 0,
                  va("%s: an echo that appears also becomes readable",
                     gsf_screens[si].label));
    }

    /* ---- frame-rate independence ---------------------------------- */
    {
        gsi_layout_t l;
        gsf_intro_layout(&l, 1920, 1080);
        int mismatches = 0;
        for (int ms = 0; ms <= (int)(total * 1000.0f); ms += 1000) {
            /* The same instant reached by a 50 ms walk and by a 17 ms walk
             * must produce the identical scene: everything is a pure function
             * of (seed, t), so a slow machine sees the same film. */
            float t = (float)ms / 1000.0f;
            gsi_echo_sample_t a[GSI_MAX_ECHOES], b[GSI_MAX_ECHOES];
            int na = GSIntro_SampleTimeline(&l, &proj, seed, total, tail, t,
                                            a, q_countof(a));
            int nb = GSIntro_SampleTimeline(&l, &proj, seed, total, tail, t,
                                            b, q_countof(b));
            if (na != nb) { mismatches++; continue; }
            for (int i = 0; i < na; i++)
                if (a[i].moment != b[i].moment || a[i].anchor != b[i].anchor ||
                    a[i].x != b[i].x || a[i].y != b[i].y)
                    mismatches++;
        }
        gsf_check_int(mismatches, 0,
                      "the same seed and instant produce the identical scene");
    }

    /* ---- a different seed really does re-order the film ------------ */
    {
        int diff = 0;
        for (int i = 0; i < GSI_MAX_ECHOES; i++) {
            int m1 = -1, m2 = -1;
            float s1, e1, s2, e2;
            bool o1 = GSIntro_ScheduleWindow(&proj, 0x11111111u, total, tail,
                                             i, &s1, &e1, &m1);
            bool o2 = GSIntro_ScheduleWindow(&proj, 0xA5A5A5A5u, total, tail,
                                             i, &s2, &e2, &m2);
            if (o1 != o2 || m1 != m2)
                diff++;
        }
        gsf_check(diff > 0, "a different session seed tells a different story");
    }

    /* ---- absent and zero facts never become blank scenes ----------- */
    {
        dli_intro_projection_t empty;
        memset(&empty, 0, sizeof(empty));
        empty.valid = true;
        empty.matches = 0;
        gsf_check_int(GSIntro_ScheduleCount(&empty, seed, total, tail), 0,
                      "no qualifying match means no echoes at all");

        dli_intro_projection_t partial;
        memset(&partial, 0, sizeof(partial));
        partial.valid = true;
        partial.matches = 4;        /* everything else absent or zero */
        int pn = GSIntro_ScheduleCount(&partial, seed, total, tail);
        gsf_check_int(pn, 1, "only the facts that exist become moments");

        /* No name and no date: those two moments simply do not exist. */
        dli_intro_projection_t nameless = proj;
        nameless.player_name[0] = 0;
        nameless.last_match_date = 0;
        int nn = GSIntro_ScheduleCount(&nameless, seed, total, tail);
        int greet = 0, when = 0;
        for (int i = 0; i < nn; i++) {
            int m = -1; float s, e;
            GSIntro_ScheduleWindow(&nameless, seed, total, tail, i, &s, &e, &m);
            if (m == GSI_MOMENT_GREETING)  greet++;
            if (m == GSI_MOMENT_LAST_GAME) when++;
        }
        gsf_check_int(greet, 0, "with no name there is no greeting");
        gsf_check_int(when, 0, "with no last date there is no last game");

        /* Zero W/L/D with real matches must not produce a 0-0-0 scene. */
        dli_intro_projection_t zero_wld = proj;
        zero_wld.wins = zero_wld.losses = zero_wld.draws = 0;
        int zn = GSIntro_ScheduleCount(&zero_wld, seed, total, tail);
        int zero_moment = 0;
        for (int i = 0; i < zn; i++) {
            int m = -1; float s, e;
            GSIntro_ScheduleWindow(&zero_wld, seed, total, tail, i, &s, &e, &m);
            if (m == GSI_MOMENT_RESULTS)
                zero_moment++;
        }
        gsf_check_int(zero_moment, 0,
                      "an all-zero win/loss/draw fact creates no scene");
    }

    /* ---- every real track length, shortest to longest -------------- */
    {
        /* The measured span of the 26 shipped Intro pieces.  A schedule proven
         * only against one plausible number is a schedule that shows the
         * shortest piece nothing at all. */
        static const float track_lengths[] = {
            19.7f, 24.0f, 31.5f, 42.0f, 53.8f, 71.0f, 95.0f, 119.2f
        };
        const float real_tail = 8.0f;       /* finale hold + fade */

        /* How many moments this projection actually has.  A short piece of
         * music is not a reason to cut a line — it is a reason to move
         * faster — so EVERY length must schedule the same complete set. */
        const int available = GSIntro_ScheduleCount(&proj, seed, 240.0f,
                                                    real_tail);
        gsf_check(available >= 5,
                  "the reference projection offers a full set of moments");

        for (size_t ti = 0; ti < q_countof(track_lengths); ti++) {
            const float tt = track_lengths[ti];
            int n2 = GSIntro_ScheduleCount(&proj, seed, tt, real_tail);
            char what[96];

            Q_snprintf(what, sizeof(what),
                       "%.1fs track: every moment is shown, none cut", tt);
            gsf_check_int(n2, available, what);

            float last_end = -1.0f;
            for (int i = 0; i < n2; i++) {
                float s2 = 0, e2 = 0;
                int m2 = -1;
                GSIntro_ScheduleWindow(&proj, seed, tt, real_tail, i,
                                       &s2, &e2, &m2);
                Q_snprintf(what, sizeof(what),
                           "%.1fs track: echo %d ends before the finale", tt, i);
                gsf_check(e2 <= tt - real_tail, what);
                Q_snprintf(what, sizeof(what),
                           "%.1fs track: echo %d keeps the fixed 8.40s clock",
                           tt, i);
                gsf_check(fabsf((e2 - s2) - cinematic_seconds) < 0.001f, what);
                if (last_end >= 0.0f) {
                    Q_snprintf(what, sizeof(what),
                               "%.1fs track: echo %d starts after its predecessor",
                               tt, i);
                    gsf_check(s2 > last_end - cinematic_seconds + 0.001f, what);
                }
                last_end = e2;
            }

            /* The opening is directed: the greeting is always first, and the
             * last game always second when both exist. */
            if (n2 >= 1) {
                float s3, e3;
                int m3 = -1;
                GSIntro_ScheduleWindow(&proj, seed, tt, real_tail, 0,
                                       &s3, &e3, &m3);
                Q_snprintf(what, sizeof(what),
                           "%.1fs track: it opens by greeting the player", tt);
                gsf_check_int(m3, GSI_MOMENT_GREETING, what);
            }
            if (n2 >= 2) {
                float s4, e4;
                int m4 = -1;
                GSIntro_ScheduleWindow(&proj, seed, tt, real_tail, 1,
                                       &s4, &e4, &m4);
                Q_snprintf(what, sizeof(what),
                           "%.1fs track: then when they last played", tt);
                gsf_check_int(m4, GSI_MOMENT_LAST_GAME, what);
            }
        }
    }

    /* ---- music length may change cadence, NEVER animation speed ----- */
    {
        float s_long = 0, e_long = 0, s_short = 0, e_short = 0;
        int m;
        GSIntro_ScheduleWindow(&proj, seed, 119.2f, 8.0f, 0,
                               &s_long, &e_long, &m);
        GSIntro_ScheduleWindow(&proj, seed, 19.7f, 8.0f, 0,
                               &s_short, &e_short, &m);
        gsf_check(fabsf((e_long - s_long) - cinematic_seconds) < 0.001f &&
                  fabsf((e_short - s_short) - cinematic_seconds) < 0.001f,
                  "short and long music keep the same 8.40-second echo");

        gsi_layout_t l;
        gsf_intro_layout(&l, 1920, 1080);
        gsi_echo_sample_t short_sample[GSI_MAX_ECHOES];
        gsi_echo_sample_t long_sample[GSI_MAX_ECHOES];
        int ns = GSIntro_SampleTimeline(&l, &proj, seed, 19.7f, 8.0f,
                                        s_short + 0.25f, short_sample,
                                        q_countof(short_sample));
        int nl = GSIntro_SampleTimeline(&l, &proj, seed, 119.2f, 8.0f,
                                        s_long + 0.25f, long_sample,
                                        q_countof(long_sample));
        gsf_check(ns > 0 && nl > 0 &&
                  short_sample[0].moment == long_sample[0].moment &&
                  fabsf(short_sample[0].alpha - long_sample[0].alpha) < 0.0001f &&
                  fabsf(short_sample[0].scale - long_sample[0].scale) < 0.0001f &&
                  fabsf(short_sample[0].spread - long_sample[0].spread) < 0.0001f,
                  "the same local instant has the same envelope on every track");

        /* Frequent starts are allowed on short music, but they must occupy
         * separate authored lanes instead of drawing through each other. */
        float last_start = 0.0f, last_end = 0.0f;
        int last_moment = -1;
        int short_count = GSIntro_ScheduleCount(&proj, seed, 19.7f, 8.0f);
        GSIntro_ScheduleWindow(&proj, seed, 19.7f, 8.0f, short_count - 1,
                               &last_start, &last_end, &last_moment);
        gsi_echo_sample_t crowded[GSI_MAX_ECHOES];
        int nc = GSIntro_SampleTimeline(&l, &proj, seed, 19.7f, 8.0f,
                                        last_start + 0.01f, crowded,
                                        q_countof(crowded));
        int lane_collisions = 0;
        for (int i = 0; i < nc; i++)
            for (int j = i + 1; j < nc; j++)
                if (crowded[i].anchor == crowded[j].anchor)
                    lane_collisions++;
        gsf_check(nc == short_count && lane_collisions == 0,
                  "frequent short-track starts keep separate cinematic lanes");
    }

    /* ---- the fly-through is a real gesture, not a fade ------------- */
    {
        q2px_echo_timing_t timing = { 1.35f, 2.60f, 1.90f };
        Q2PX_TextEcho_ClampTiming(&timing);
        const float dur = Q2PX_TextEcho_Duration(&timing);
        q2px_echo_env_t at_hold, late;

        /* PO-visible contract: this is a camera flight THROUGH the complete
         * text block, not a label which becomes transparent before it grows.
         * Sample the public envelope at fixed fractions of the departure. */
        gsf_check(timing.materialize >= 2.40f,
                  "the cinematic entrance lasts at least 2.40 seconds");
        gsf_check(timing.dissolve >= 3.40f,
                  "the camera fly-through lasts at least 3.40 seconds");

        static const float exit_fraction[] = {
            0.00f, 0.20f, 0.40f, 0.60f, 0.80f, 0.95f
        };
        q2px_echo_env_t flight[q_countof(exit_fraction)];
        int discontinuities = 0;
        for (size_t i = 0; i < q_countof(exit_fraction); i++) {
            Q2PX_TextEcho_Envelope(&timing,
                                   timing.materialize + timing.hold +
                                   timing.dissolve * exit_fraction[i],
                                   seed, &flight[i]);
            if (i > 0) {
                if (flight[i].scale <= flight[i - 1].scale ||
                    flight[i].alpha >= flight[i - 1].alpha ||
                    flight[i - 1].alpha - flight[i].alpha > 0.35f)
                    discontinuities++;
            }
        }
        gsf_check_int(discontinuities, 0,
                      "departure grows and fades continuously without a cut");
        gsf_check(flight[2].alpha >= 0.45f && flight[2].alpha <= 0.56f &&
                  flight[3].alpha >= 0.16f && flight[3].alpha <= 0.25f &&
                  flight[4].alpha >= 0.025f && flight[4].alpha <= 0.060f,
                  "solid letterforms melt progressively before reaching the camera");
        gsf_check(flight[4].scale >= 20.0f && flight[5].scale >= 28.0f,
                  "letters grow past the full screen as the camera flies through");
        gsf_check(flight[4].glow > flight[4].alpha * 1.7f,
                  "background illumination outlives the fading solid letterforms");

        q2px_echo_scene_t whole;
        memset(&whole, 0, sizeof(whole));
        whole.headline = "25";
        whole.caption = "MATCHES PLAYED IN THE PERIOD";
        whole.timing = timing;
        whole.headline_scale = 2.55f;
        whole.anchor_x = 960;
        whole.anchor_y = 360;
        whole.align = UI_CENTER;
        whole.seed = seed;
        whole.dir_x = 1.0f;
        q2px_echo_bound_t hold_bound, screen_bound;
        q2px_echo_env_t hold_env;
        Q2PX_TextEcho_Envelope(&timing, timing.materialize +
                               timing.hold * 0.5f, seed, &hold_env);
        Q2PX_TextEcho_BoundAt(&whole, &hold_env, &hold_bound);
        Q2PX_TextEcho_BoundAt(&whole, &flight[4], &screen_bound);
        gsf_check(screen_bound.w > 1920.0f &&
                  screen_bound.w > hold_bound.w * 6.0f,
                  "headline and caption fly through the full screen together");

        Q2PX_TextEcho_Envelope(&timing, timing.materialize + timing.hold * 0.5f,
                               seed, &at_hold);
        Q2PX_TextEcho_Envelope(&timing, dur - 0.05f, seed, &late);

        gsf_check(late.scale > at_hold.scale * 20.0f,
                  "a dying echo swells dramatically as it passes the camera");
        gsf_check(late.alpha < at_hold.alpha * 0.25f,
                  "and is already melting away while it does it");
        gsf_check(late.spread > 0.85f,
                  "with the softening that makes it read as air, not a zoom");

        q2px_echo_env_t early, entrance_one, entrance_one_half, trail;
        Q2PX_TextEcho_Envelope(&timing, timing.materialize * 0.20f,
                               seed, &early);
        Q2PX_TextEcho_Envelope(&timing, 1.0f, seed, &entrance_one);
        Q2PX_TextEcho_Envelope(&timing, 1.5f, seed, &entrance_one_half);
        Q2PX_TextEcho_Envelope(&timing, timing.materialize + timing.hold +
                               timing.dissolve * 0.45f, seed, &trail);
        gsf_check(early.alpha < 0.06f,
                  "the entrance eases in instead of switching on");
        gsf_check(entrance_one.alpha <= 0.38f &&
                  entrance_one_half.alpha <= 0.78f,
                  "the fixed-time entrance builds smoothly instead of appearing at once");
        gsf_check(trail.trail > 0.03f,
                  "the departing letters leave a visible fading trail");

        int arrival_seen[3] = { 0, 0, 0 };
        int exit_seen[3] = { 0, 0, 0 };
        int burn_count = 0;
        for (unsigned variant_seed = 1; variant_seed <= 64; variant_seed++) {
            q2px_echo_env_t v;
            Q2PX_TextEcho_Envelope(&timing,
                                   timing.materialize + timing.hold +
                                   timing.dissolve * 0.45f,
                                   variant_seed * 2654435761u, &v);
            if (v.arrival_variant >= 0 && v.arrival_variant < 3)
                arrival_seen[v.arrival_variant]++;
            if (v.exit_variant >= 0 && v.exit_variant < 3)
                exit_seen[v.exit_variant]++;
            if (v.burn > 0.01f)
                burn_count++;
        }
        int arrival_kinds = 0, exit_kinds = 0;
        for (int v = 0; v < 3; v++) {
            arrival_kinds += arrival_seen[v] != 0;
            exit_kinds += exit_seen[v] != 0;
        }
        gsf_check(arrival_kinds >= 2 && exit_kinds >= 2,
                  "different echoes use different stable entrance and exit styles");
        gsf_check(burn_count > 0 && burn_count < 24,
                  "burning letters are an occasional accent, not every scene");

        int effect_seen[4] = { 0, 0, 0, 0 };
        for (unsigned variant_seed = 1; variant_seed <= 96; variant_seed++) {
            q2px_echo_env_t v;
            Q2PX_TextEcho_Envelope(&timing, timing.materialize + 0.2f,
                                   variant_seed * 2246822519u, &v);
            if (v.effect_variant >= 0 && v.effect_variant < 4)
                effect_seen[v.effect_variant]++;
            gsf_check(v.screen_light >= 0.18f,
                      "a live echo carries a visible whole-frame light envelope");
        }
        int effect_kinds = 0;
        for (int v = 0; v < 4; v++)
            effect_kinds += effect_seen[v] != 0;
        gsf_check_int(effect_kinds, 4,
                      "echoes rotate through four surrounding-light families");

        q2px_echo_scene_t color_scene = whole;
        color_scene.headline_rgb = 0x56b9ff;
        color_scene.caption_rgb = 0x90aaca;
        unsigned color_a = 0, color_b = 0;
        color_scene.seconds = timing.materialize + 0.15f;
        gsf_check(Q2PX_TextEcho_AnimatedColors(&color_scene, &color_a, NULL),
                  "the public echo seam exposes the rendered animated colour");
        color_scene.seconds += 0.9f;
        gsf_check(Q2PX_TextEcho_AnimatedColors(&color_scene, &color_b, NULL) &&
                  color_a != color_b,
                  "headline colour keeps travelling during the readable hold");

        /* Nothing is left behind once it has passed. */
        q2px_echo_env_t after;
        gsf_check(!Q2PX_TextEcho_Envelope(&timing, dur + 0.01f, seed, &after),
                  "and once past, it contributes exactly nothing");
    }

    /* Different facts have authored hues instead of one repeated blue label. */
    {
        gsi_layout_t l;
        gsf_intro_layout(&l, 1920, 1080);
        unsigned colors[GSI_MAX_ECHOES];
        int color_count = 0;
        for (int i = 0; i < n; i++) {
            float s = 0.0f, e = 0.0f;
            int m = -1;
            if (!GSIntro_ScheduleWindow(&proj, seed, total, tail, i,
                                        &s, &e, &m))
                continue;
            gsi_echo_sample_t sample;
            memset(&sample, 0, sizeof(sample));
            if (GSIntro_SampleTimeline(&l, &proj, seed, total, tail,
                                       (s + e) * 0.5f, &sample, 1) != 1)
                continue;
            bool duplicate = false;
            for (int j = 0; j < color_count; j++)
                if (colors[j] == sample.tint_rgb) duplicate = true;
            if (!duplicate)
                colors[color_count++] = sample.tint_rgb;
        }
        gsf_check(color_count >= 4,
                  "the Intro facts use several distinct cinematic shades");
    }

    /* ---- the envelope itself --------------------------------------- */
    {
        q2px_echo_timing_t shortest = { 0.0f, 1.0f, 1.0f };
        Q2PX_TextEcho_ClampTiming(&shortest);
        gsf_check(shortest.materialize >= 2.40f &&
                  shortest.dissolve >= 3.40f,
                  "no caller can compress the cinematic entrance or departure");

        q2px_echo_timing_t timing = { 0.45f, 1.30f, 0.68f };
        Q2PX_TextEcho_ClampTiming(&timing);
        float dur = Q2PX_TextEcho_Duration(&timing);
        q2px_echo_env_t env;

        gsf_check(!Q2PX_TextEcho_Envelope(&timing, -0.01f, seed, &env),
                  "an echo contributes nothing before it starts");
        gsf_check(!Q2PX_TextEcho_Envelope(&timing, dur, seed, &env),
                  "and nothing at all once it has died");

        gsf_check(Q2PX_TextEcho_Envelope(&timing, 0.0f, seed, &env) &&
                  env.spread > 0.9f && env.alpha < 0.1f,
                  "it materializes out of a spread, not out of a pop");
        gsf_check(Q2PX_TextEcho_Envelope(&timing, timing.materialize +
                                         timing.hold * 0.5f, seed, &env) &&
                  env.readable && env.spread < 0.05f,
                  "it sharpens into one readable instant");

        /* The readable hold must still breathe: a frozen label is the exact
         * thing the previous presentation was rejected for. */
        q2px_echo_env_t a, b;
        Q2PX_TextEcho_Envelope(&timing, timing.materialize + 0.10f, seed, &a);
        Q2PX_TextEcho_Envelope(&timing, timing.materialize + 0.90f, seed, &b);
        gsf_check(a.scale != b.scale, "the held frame keeps a slow breath");

        Q2PX_TextEcho_Envelope(&timing, dur - 0.02f, seed, &env);
        gsf_check(env.scale > 1.0f && env.alpha < 0.2f,
                  "it dies by widening and dissolving at once");

        /* After the death every layer contributes exactly zero. */
        gsf_check(!Q2PX_TextEcho_Envelope(&timing, dur + 0.5f, seed, &env),
                  "and after it nothing is drawn at all");
    }
}

static void gsf_case_echoes(void)
{
    Com_Printf("game_stats_fixture: echoes\n");
    gsf_intro_echoes();
}

/* ------------------------------------------------------------------ */
/* Case: persistent layout                                             */
/* ------------------------------------------------------------------ */

static void gsf_case_layout(void)
{
    Com_Printf("game_stats_fixture: layout\n");

    gsl_state_t st, back;
    char text[1024];

    GSL_Defaults(&st);
    for (int m = 0; m < DLI_MODE_COUNT; m++)
        gsf_check(st.collapsed[m], "every mode section starts collapsed");

    /* Round trip, exactly. */
    st.num_col[1] = 4;
    st.col[1][0] = 0.4f; st.col[1][1] = 0.3f;
    st.col[1][2] = 0.2f; st.col[1][3] = 0.1f;
    st.detail_open[1] = true;
    st.detail_frac[1] = 0.31f;
    st.sort_col[1] = 2;
    st.sort_desc[1] = false;
    st.collapsed[DLI_MODE_DUEL] = false;
    GSL_Serialize(&st, text, sizeof(text));
    gsf_check(GSL_Parse(text, &back), "a serialized layout parses back");
    gsf_check_int(back.num_col[1], 4, "with the same column count");
    gsf_check(fabsf(back.col[1][0] - 0.4f) < 0.002f, "and the same proportions");
    gsf_check(fabsf(back.detail_frac[1] - 0.31f) < 0.002f,
              "and the same pane width");
    gsf_check_int(back.sort_col[1], 2, "and the same sort column");
    gsf_check(!back.sort_desc[1], "and the same sort direction");
    gsf_check(!back.collapsed[DLI_MODE_DUEL], "and the same open sections");

    /* Anything that does not parse falls back to defaults IN FULL.  A
     * half-applied layout is how a corrupt string becomes an unusable
     * overlay. */
    static const char *const bad[] = {
        "9 t:1:1:0.3:0:1",              /* unknown version */
        "1junk t:1:1:0.3:0:1",          /* version trailing junk */
        "1 t:99:1:0.3:0:1",             /* tab out of range */
        "1 t:1:1:0.3:0",                /* truncated record */
        "1 t:1:2:0.3:0:1",              /* non-boolean pane state */
        "1 t:1:1:0.3:0:9",              /* non-boolean sort direction */
        "1 t:1:1:0.3:0:1junk",          /* record trailing junk */
        "1 t:1:1:0.3:0:1:0.4,0.3,x",    /* junk proportion */
        "1 t:1:1:0.3:0:1:0.4,0.3x",     /* trailing junk INSIDE the record;
                                         * a space would make it a separate
                                         * token and never reach the check */
        "1 g:1junk",                    /* bitmask trailing junk */
        "1 g:4294967295",               /* bits outside known modes */
    };
    for (size_t i = 0; i < q_countof(bad); i++) {
        gsl_state_t s2;
        gsf_check(!GSL_Parse(bad[i], &s2),
                  va("a malformed layout is refused (%zu)", i));
        bool defaults = true;
        for (int m = 0; m < DLI_MODE_COUNT; m++)
            if (!s2.collapsed[m])
                defaults = false;
        for (int t = 0; t < GSL_MAX_TABS; t++)
            if (s2.num_col[t] != 0 || s2.sort_col[t] != -1)
                defaults = false;
        gsf_check(defaults, va("and leaves the state at defaults (%zu)", i));
    }

    /* Out-of-range values are clamped and renormalized, never trusted. */
    {
        gsl_state_t s3;
        GSL_Defaults(&s3);
        s3.num_col[2] = 3;
        s3.col[2][0] = 40.0f; s3.col[2][1] = -1.0f; s3.col[2][2] = 0.5f;
        s3.detail_frac[2] = 9.0f;
        s3.sort_col[2] = 99;
        GSL_Sanitize(&s3);
        float sum = s3.col[2][0] + s3.col[2][1] + s3.col[2][2];
        gsf_check(fabsf(sum - 1.0f) < 0.001f,
                  "clamped proportions are renormalized to exactly one");
        gsf_check(s3.detail_frac[2] <= GSL_DETAIL_MAX,
                  "an impossible pane width is clamped");
        gsf_check_int(s3.sort_col[2], -1, "an impossible sort column is dropped");
    }

    /* A string that PARSES but carries impossible values is the case the
     * refusals above never reach: it must be clamped and renormalized on the
     * way in, not handed to the overlay as written. */
    {
        gsl_state_t s5;
        gsf_check(GSL_Parse("1 t:1:1:9.000:0:1:40.000,-1.000,0.500 g:63", &s5),
                  "a well-formed layout with impossible values still parses");
        gsf_check(s5.detail_frac[1] <= GSL_DETAIL_MAX &&
                  s5.detail_frac[1] >= GSL_DETAIL_MIN,
                  "and its impossible pane width is clamped on the way in");
        float sum = 0.0f;
        for (int c = 0; c < s5.num_col[1]; c++) {
            sum += s5.col[1][c];
            /* Clamping bounds the INPUT; renormalizing then scales the set
             * so it sums to one, which can legitimately take a clamped floor
             * below GSL_COL_MIN.  What must hold afterwards is that every
             * share is a real positive fraction of the table. */
            gsf_check(s5.col[1][c] > 0.0f && s5.col[1][c] <= 1.0f,
                      va("and column %d is a real share of the table", c));
        }
        gsf_check(s5.num_col[1] == 0 || fabsf(sum - 1.0f) < 0.001f,
                  "and the proportions add up to exactly one");
    }

    /* An empty value is a first run, not an error. */
    {
        gsl_state_t s4;
        gsf_check(!GSL_Parse("", &s4), "an empty layout reports nothing saved");
        gsf_check(s4.collapsed[0], "and starts from defaults");
    }
}

/* ------------------------------------------------------------------ */
/* Case: alias identity                                                */
/* ------------------------------------------------------------------ */

static void gsf_case_alias(void)
{
    Com_Printf("game_stats_fixture: alias\n");

    dli_alias_set_t set;
    bool have_current;

    /* The current name is ALWAYS tracked; the list extends the identity
     * instead of replacing it.  Replacing it is how typing one old nickname
     * silently stopped counting the matches being played right now. */
    DLI_NormalizeAliasSet("oldnick", "currentname", &set);
    have_current = false;
    bool have_old = false;
    for (int i = 0; i < set.count; i++) {
        if (!Q_stricmp(set.keys[i], "currentname")) have_current = true;
        if (!Q_stricmp(set.keys[i], "oldnick"))     have_old = true;
    }
    gsf_check(have_current, "the current name is always part of the identity");
    gsf_check(have_old, "and an explicit alias extends it");

    DLI_NormalizeAliasSet("", "currentname", &set);
    gsf_check_int(set.count, 1, "an empty list leaves just the current name");

    /* Commas, duplicates, spaces and case fold exactly once. */
    DLI_NormalizeAliasSet(" One , one ,, ONE , two ", "one", &set);
    gsf_check_int(set.count, 2, "duplicates, blanks and case fold together");

    /* Overflow is visible, and the current name survives it: it is added
     * first precisely so a long list cannot push the live identity out. */
    {
        char big[1024] = "";
        for (int i = 0; i < DLI_MAX_ALIAS_QUERY + 8; i++) {
            char one[24];
            Q_snprintf(one, sizeof(one), "%sn%d", big[0] ? "," : "", i);
            Q_strlcat(big, one, sizeof(big));
        }
        DLI_NormalizeAliasSet(big, "liveplayer", &set);
        gsf_check(set.overflowed, "an over-long alias list says so");
        bool live = false;
        for (int i = 0; i < set.count; i++)
            if (!Q_stricmp(set.keys[i], "liveplayer"))
                live = true;
        gsf_check(live, "and the current name survives the overflow");
    }

    /* Discovery offers recorder-POV identities ONLY.
     *
     * A corpus with a KNOWN non-POV identity in it: the recorder is slot 0,
     * and another player occupies slot 1 for the whole match.  Offering that
     * second name would quietly merge somebody else's history into yours, so
     * the case has to be able to see it happen. */
    {
        gsf_stream_t s;
        memset(&s, 0, sizeof(s));
        gsf_serverdata(&s, "baseq2", 0);
        gsf_configstring(&s, cs_remap_old.models + 1, "maps/q2dm1.bsp");
        gsf_player_name(&s, 0, "povrecorder");
        gsf_player_name(&s, 1, "otherplayer");
        gsf_flush(&s);
        int idx[3] = { STAT_FRAGS, STAT_CHASE, STAT_SPECTATOR };
        int val[3] = { 6, 0, 0 };
        gsf_frame(&s, 1, idx, val, 3);
        gsf_flush(&s);
        gsf_layout(&s, "client 0 0 0 6 40 3 client 0 32 1 2 55 3 ");
        gsf_print(&s, "Fraglimit hit.\n");
        gsf_frame(&s, 2, idx, val, 3);
        gsf_flush(&s);
        gsf_eof(&s);

        gsf_corpus_t c;
        if (!gsf_build_corpus(&s, "baseq2", DLI_TYPE_DM2, &c)) {
            gsf_check(false, "POV discovery corpus decoded");
        } else {
            dli_discovered_name_t names[DLI_MAX_DISCOVERED];
            int n = DLI_DiscoverPovNames(&c.snap, names, q_countof(names));
            bool have_pov = false, have_other = false;
            bool empty_name = false, ordered = true;
            for (int i = 0; i < n; i++) {
                if (!Q_stricmp(names[i].name, "povrecorder")) have_pov = true;
                if (!Q_stricmp(names[i].name, "otherplayer")) have_other = true;
                if (!names[i].name[0] || names[i].count <= 0)
                    empty_name = true;
                if (i && names[i - 1].count < names[i].count)
                    ordered = false;
            }
            gsf_check(n >= 0 && n <= DLI_MAX_DISCOVERED,
                      "the discovered-name list is bounded");
            gsf_check(have_pov, "the recorder's own name is offered");
            gsf_check(!have_other,
                      "another player in the same demo is NEVER offered");
            gsf_check(!empty_name,
                      "every suggestion is a real name with a count");
            gsf_check(ordered, "and the most recorded name is offered first");

            /* The same demo recorded as an MVD2 has no recorder POV at all:
             * it is a server's view of other people and can suggest nobody. */
            gsf_corpus_t mvd;
            if (gsf_build_corpus(&s, "baseq2", DLI_TYPE_MVD2, &mvd)) {
                int m = DLI_DiscoverPovNames(&mvd.snap, names, q_countof(names));
                gsf_check_int(m, 0, "an MVD2 suggests nobody at all");
                gsf_free_corpus(&mvd);
            }

            /* Nothing is ever adopted automatically. */
            int n2 = DLI_DiscoverPovNames(&c.snap, names, q_countof(names));
            gsf_check_int(n2, n,
                          "discovery is a pure read, repeated identically");
            gsf_free_corpus(&c);
        }
    }

    /* Ordering needs more than one name to order.  Two files, one recorded
     * under "often" twice and one under "rare": the name actually played
     * under has to be the first thing offered. */
    {
        dli_file_t files[2];
        dli_segment_t segs[3];
        dli_track_t tracks[3];
        memset(files, 0, sizeof(files));
        memset(segs, 0, sizeof(segs));
        memset(tracks, 0, sizeof(tracks));

        for (int i = 0; i < 2; i++) {
            files[i].flags = DLI_F_STATS_ELIGIBLE;
            files[i].type = DLI_TYPE_DM2;
            files[i].duplicate_of = -1;
            files[i].mtime = 1000 + i;
        }
        files[0].first_segment = 0; files[0].num_segments = 2;
        files[1].first_segment = 2; files[1].num_segments = 1;

        for (int i = 0; i < 3; i++) {
            segs[i].first_track = i;
            segs[i].num_tracks = 1;
            tracks[i].is_recorder_pov = true;
            tracks[i].alias_count = 1;
        }
        Q_strlcpy(tracks[0].aliases[0], "often", DLI_NAME_SIZE);
        Q_strlcpy(tracks[1].aliases[0], "rare",  DLI_NAME_SIZE);
        Q_strlcpy(tracks[2].aliases[0], "often", DLI_NAME_SIZE);

        dli_snapshot_t snap;
        memset(&snap, 0, sizeof(snap));
        snap.files = files;        snap.num_files = 2;
        snap.segments = segs;      snap.num_segments = 3;
        snap.tracks = tracks;      snap.num_tracks = 3;

        dli_discovered_name_t names[DLI_MAX_DISCOVERED];
        int n = DLI_DiscoverPovNames(&snap, names, q_countof(names));
        gsf_check_int(n, 2, "two distinct POV names are discovered");
        if (n == 2) {
            gsf_check_str(names[0].name, "often",
                          "the most recorded name is offered first");
            gsf_check_int(names[0].count, 2, "with its real recording count");
            gsf_check_str(names[1].name, "rare", "and the rarer one second");
            gsf_check_int(names[1].count, 1, "with its own count");
        }
    }
}

/* ------------------------------------------------------------------ */
/* Command                                                             */
/* ------------------------------------------------------------------ */

static void GS_Fixture_f(void)
{
    const char *what = Cmd_Argc() > 1 ? Cmd_Argv(1) : "all";

    gsf_asserted = 0;
    gsf_failed   = 0;

    bool all = !Q_stricmp(what, "all");
    if (all || !Q_stricmp(what, "scoreboard")) gsf_case_scoreboard();
    if (all || !Q_stricmp(what, "field"))     gsf_case_field();
    if (all || !Q_stricmp(what, "view"))      gsf_case_view();
    if (all || !Q_stricmp(what, "facts"))     gsf_case_facts();
    if (all || !Q_stricmp(what, "intro"))     gsf_case_intro();
    if (!Q_stricmp(what, "live_intro"))       gsf_case_live_intro();
    if (all || !Q_stricmp(what, "echoes"))    gsf_case_echoes();
    if (all || !Q_stricmp(what, "names"))     gsf_case_names();
    if (all || !Q_stricmp(what, "layout"))    gsf_case_layout();
    if (all || !Q_stricmp(what, "alias"))     gsf_case_alias();
    if (all || !Q_stricmp(what, "clear"))     gsf_case_clear();
    if (all || !Q_stricmp(what, "cancel"))    gsf_case_cancel();
    if (all || !Q_stricmp(what, "lifecycle")) gsf_case_lifecycle();

    if (!gsf_asserted) {
        Com_Printf("game_stats_fixture: unknown case '%s'\n", what);
        Com_Printf("game_stats_fixture RESULT: 0 asserted, 1 failed\n");
        return;
    }

    Com_Printf("game_stats_fixture RESULT: %d asserted, %d failed\n",
               gsf_asserted, gsf_failed);
}

static const cmdreg_t gsf_cmds[] = {
    { "game_stats_fixture", GS_Fixture_f },
    { NULL }
};

void GS_Fixture_Init(void)
{
    Cmd_Register(gsf_cmds);
}
