/*
 * Q2PRO-X 1.5 — Demo Library query layer.
 *
 * Everything here is a pure, allocation-free read of the ONE immutable
 * snapshot.  Two different projections are produced from that same snapshot,
 * and the difference between them is the whole point:
 *
 *   the full overlay   counts `Observed sessions / Зафиксированные сеансы`
 *                      honestly — every deduplicated connection epoch the
 *                      corpus recorded, including test runs, movement-only
 *                      visits, spectating and warmup.  None of those ever
 *                      enters a match denominator.
 *
 *   the Intro          sees only `meaningful_personal_matches`: an unambiguous
 *                      real match of the CURRENT player with at least one
 *                      proven positive contribution.  No session count, no
 *                      other player's statistics, and no zero-filled cards
 *                      when nothing qualifies.
 *
 * Switching between them is a query.  It never reparses a demo, never opens a
 * file, and never touches the worker.
 */

#include "client.h"
#include "client/demo_library.h"
#include "client/demo_match_facts.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* Alias matching                                                      */
/* ------------------------------------------------------------------ */

static bool dliq_track_matches(const dli_track_t *t, const dli_alias_set_t *set)
{
    for (int a = 0; a < t->alias_count; a++)
        for (int k = 0; k < set->count; k++)
            if (!strcmp(t->aliases[a], set->keys[k]))
                return true;
    return false;
}

/* Does the tracked identity appear anywhere in this segment?  Used only for
 * the honest activity counter, never to pick a track for an epoch. */
static bool dliq_segment_has_identity(const dli_snapshot_t *s,
                                      const dli_segment_t *seg,
                                      const dli_alias_set_t *set)
{
    for (int i = 0; i < seg->num_tracks; i++)
        if (dliq_track_matches(&s->tracks[seg->first_track + i], set))
            return true;
    return false;
}

/* Resolve the tracked identity for ONE interval.
 *
 * Resolving per segment was wrong: a player who leaves and rejoins gets two
 * slots, so a single segment-wide choice silently discarded every epoch that
 * belonged to the other track.  Identity is therefore resolved against the
 * interval in question, and only tracks that actually overlap it are
 * candidates.  Two overlapping candidates are genuinely ambiguous; two
 * sequential ones are the same person twice.
 *
 * Returns a snapshot-global track index, -1 for none, -2 for ambiguous. */
static int dliq_track_for_interval(const dli_snapshot_t *s,
                                   const dli_segment_t *seg,
                                   const dli_alias_set_t *set,
                                   int start_ms, int end_ms)
{
    int found = -1;
    for (int i = 0; i < seg->num_tracks; i++) {
        int idx = seg->first_track + i;
        const dli_track_t *t = &s->tracks[idx];
        if (!dliq_track_matches(t, set))
            continue;
        /* Overlap against the interval, using the IDENTITY window: once a
         * slot is released the person is gone, even though the slot itself
         * may keep appearing in the stream. */
        int t_end = t->identity_end_ms ? t->identity_end_ms : t->last_seen_ms;
        if (t_end < start_ms || t->first_seen_ms > end_ms)
            continue;
        if (found >= 0) {
            const dli_track_t *f = &s->tracks[found];
            int f_end = f->identity_end_ms ? f->identity_end_ms : f->last_seen_ms;
            /* Strict comparison: a slot released at the same instant another
             * is claimed is a rejoin, not two people at once.  Only windows
             * that genuinely overlap are ambiguous. */
            if (f_end > t->first_seen_ms && t_end > f->first_seen_ms)
                return -2;
            /* Sequential: keep the one that starts inside the interval. */
            if (t->first_seen_ms > f->first_seen_ms)
                found = idx;
            continue;
        }
        found = idx;
    }
    return found;
}

static const dli_part_t *dliq_part_of(const dli_snapshot_t *s,
                                      const dli_epoch_t *ep, int track_index)
{
    for (int i = 0; i < ep->num_parts; i++) {
        const dli_part_t *p = &s->parts[ep->first_part + i];
        if (p->track_index == track_index)
            return p;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Classification                                                      */
/* ------------------------------------------------------------------ */

static dli_class_t dliq_classify(const dli_snapshot_t *s,
                                 const dli_epoch_t *ep,
                                 const dli_track_t *tr,
                                 const dli_part_t *part)
{
    if (!part) {
        /* The identity exists in the segment but was never observed inside
         * this live interval: warmup / countdown activity, or presence only. */
        if (tr->spectator_seen && !tr->active_seen)
            return DLI_CLASS_SPECTATED;
        if (tr->active_seen || tr->combat_seen)
            return DLI_CLASS_WARMUP_ONLY;
        return DLI_CLASS_NONE;
    }

    if (part->spectator_in_epoch && !part->active_in_epoch)
        return DLI_CLASS_SPECTATED;

    if (!part->active_in_epoch)
        return DLI_CLASS_NONE;

    /* A recognized FINAL scoreboard that lists this player is itself proof a
     * scored match ran and that they were in it — it is the server's own
     * closing statement.  This does not touch Intro eligibility, which still
     * demands a positive personal contribution. */
    if (ep->have_final_scoreboard && part->rank_from_scoreboard &&
        part->rank_conf == DLI_CONF_AUTHORITATIVE)
        return DLI_CLASS_REAL_MATCH;

    bool live_proven = ep->start_conf == DLI_CONF_AUTHORITATIVE ||
                       ep->start_conf == DLI_CONF_INFERRED;

    if (live_proven) {
        /* A mod-authoritative live interval plus a mod-authoritative active
         * player IS a real match.  Zero personal frags does not undo that —
         * OpenTDM builds its participant snapshot from team membership and
         * OpenFFA ranks every spawned client, both independently of score. */
        if (part->score_authoritative)
            return DLI_CLASS_REAL_MATCH;
        return DLI_CLASS_UNVERIFIABLE;
    }

    /* No phase truth from the mod.  Fall back to the conservative rule: an
     * authoritative score transition proves a scored match, combat without
     * one is warmup, and no score authority at all stays unverifiable. */
    if (!part->score_authoritative)
        return DLI_CLASS_UNVERIFIABLE;
    if (part->ever_score_changed)
        return DLI_CLASS_REAL_MATCH;
    if (part->kills || part->deaths)
        return DLI_CLASS_WARMUP_ONLY;
    /* Zero contribution is NOT spectator evidence.  Calling it spectated
     * would be inventing a role the stream never recorded; without a live
     * phase to lean on, the honest answer is that we cannot verify it. */
    return DLI_CLASS_UNVERIFIABLE;
}

/* ------------------------------------------------------------------ */
/* Result resolution                                                   */
/* ------------------------------------------------------------------ */

static dli_result_t dliq_result(const dli_snapshot_t *s,
                                const dli_epoch_t *ep,
                                const dli_track_t *tr,
                                const dli_part_t *part,
                                dli_conf_t *out_conf,
                                int *out_opponents)
{
    *out_conf = DLI_CONF_UNKNOWN;
    *out_opponents = 0;

    /* Team modes need explicit membership AND an authoritative team result.
     * A personal score never implies a team win. */
    if (tr->team == 1 || tr->team == 2) {
        if (ep->team_conf != DLI_CONF_AUTHORITATIVE)
            return DLI_RESULT_UNKNOWN;
        int mine  = ep->team_score[tr->team];
        int other = ep->team_score[3 - tr->team];
        for (int i = 0; i < ep->num_parts; i++) {
            const dli_part_t *p = &s->parts[ep->first_part + i];
            const dli_track_t *o = &s->tracks[p->track_index];
            if (o == tr || !p->active_in_epoch)
                continue;
            if (o->team && o->team != tr->team)
                (*out_opponents)++;
        }
        /* A client demo tracks one client, so the loop above answers zero for
         * every DM2 team match.  The final table names the other side; when it
         * is the evidence the result came from, it is also the honest count. */
        if (part->rank_from_scoreboard &&
            part->rank_conf == DLI_CONF_AUTHORITATIVE &&
            part->rank_opponents > *out_opponents)
            *out_opponents = part->rank_opponents;
        *out_conf = DLI_CONF_AUTHORITATIVE;
        if (mine > other) return DLI_RESULT_WIN;
        if (mine < other) return DLI_RESULT_LOSS;
        return DLI_RESULT_DRAW;
    }

    /* Free-for-all / duel.
     *
     * Ranking evidence comes from the epoch's recognized final scoreboard
     * when there is one — that is the only arena-wide truth a client demo
     * carries, and it is why almost every locally recorded match used to
     * report `unknown`.  Failing that, MVD2 supplies authoritative scores for
     * every captured slot.  The two are never mixed in one comparison. */
    /* A recognized final scoreboard already ranked this player against the
     * only opponents a client demo ever contains — the other rows of that
     * table.  Use that verdict directly; there is no second playerstate to
     * compare with, which is exactly why this used to be unknown. */
    if (part->rank_from_scoreboard &&
        part->rank_conf == DLI_CONF_AUTHORITATIVE &&
        part->rank_result != DLI_RESULT_UNKNOWN) {
        *out_conf = DLI_CONF_AUTHORITATIVE;
        *out_opponents = part->rank_opponents;
        return (dli_result_t)part->rank_result;
    }

    int best = 0, best_count = 0, others = 0;
    bool have_other = false;
    bool ranked = false;

    for (int i = 0; i < ep->num_parts; i++) {
        const dli_part_t *p = &s->parts[ep->first_part + i];
        if (!p->active_in_epoch)
            continue;
        if (p != part)
            others++;

        int sc;
        if (ranked) {
            if (!p->rank_from_scoreboard ||
                p->rank_conf != DLI_CONF_AUTHORITATIVE)
                continue;
            sc = p->rank_score;
        } else {
            if (!p->score_authoritative)
                continue;
            sc = p->final_score;
        }

        if (p != part)
            have_other = true;
        if (!best_count || sc > best) { best = sc; best_count = 1; }
        else if (sc == best)          { best_count++; }
    }
    *out_opponents = others;

    int mine = ranked ? part->rank_score : part->final_score;
    if (!ranked && !part->score_authoritative)
        return DLI_RESULT_UNKNOWN;
    if (!have_other)
        return DLI_RESULT_UNKNOWN;   /* nobody to be ranked against */

    *out_conf = DLI_CONF_AUTHORITATIVE;
    if (mine == best)
        return best_count > 1 ? DLI_RESULT_DRAW : DLI_RESULT_WIN;
    return DLI_RESULT_LOSS;
}

/* ------------------------------------------------------------------ */
/* Aggregate helpers                                                   */
/* ------------------------------------------------------------------ */

static dli_named_bucket_t *dliq_bucket(dli_named_bucket_t *arr, int *count,
                                       const char *key, int mode)
{
    if (!key || !key[0])
        return NULL;
    for (int i = 0; i < *count; i++)
        if (arr[i].mode == mode && !Q_stricmp(arr[i].key, key))
            return &arr[i];
    if (*count >= DLI_MAX_LIST_ROWS)
        return NULL;
    dli_named_bucket_t *b = &arr[*count];
    memset(b, 0, sizeof(*b));
    Q_strlcpy(b->key, key, sizeof(b->key));
    b->mode = mode;
    (*count)++;
    return b;
}

static void dliq_bucket_add(dli_named_bucket_t *b, dli_result_t r,
                            int frags, int deaths, int64_t date)
{
    if (!b)
        return;
    /* Newest wins: the overlay sorts a section by when it last happened, and
     * "when did I last play this map" is a question the tab should answer. */
    if (date > b->last_date)
        b->last_date = date;
    if (!b->first_date || date < b->first_date)
        b->first_date = date;
    b->b.count++;
    b->b.frags  += frags;
    b->b.deaths += deaths;
    switch (r) {
    case DLI_RESULT_WIN:  b->b.wins++;   break;
    case DLI_RESULT_LOSS: b->b.losses++; break;
    case DLI_RESULT_DRAW: b->b.draws++;  break;
    default: break;
    }
}

/* ------------------------------------------------------------------ */
/* Main query                                                          */
/* ------------------------------------------------------------------ */

/* One real match, as the walk sees it.  Both the summary and the detail
 * projection consume exactly this — no second classification, no second
 * result semantics, no second definition of "opponent". */
typedef struct {
    const dli_snapshot_t *s;
    const dli_file_t     *f;
    const dli_segment_t  *seg;
    const dli_epoch_t    *ep;
    const dli_track_t    *tr;
    const dli_part_t     *part;
    int             file_index;
    int             segment_index;
    int             epoch_index;
    dli_result_t    result;
    dli_conf_t      rconf;
    int             opponents;
    int             frags, deaths, kills, delta;
    int             row_index;      /* index in out->rows, or -1 if truncated */
} dliq_match_t;

typedef void (*dliq_match_fn)(const dliq_match_t *m, void *ud);

static void dliq_pickup_add(dli_pickup_stat_t *items, int *num_items,
                            int *truncated, const char *name, int count)
{
    if (!name || !name[0] || count <= 0)
        return;
    for (int i = 0; i < *num_items; i++) {
        if (!Q_stricmp(items[i].name, name)) {
            items[i].count += count;
            return;
        }
    }
    if (*num_items >= DLI_MAX_PICKUP_TYPES) {
        if (truncated) (*truncated)++;
        return;
    }
    Q_strlcpy(items[*num_items].name, name, sizeof(items[0].name));
    items[*num_items].count = count;
    (*num_items)++;
}

static void dliq_part_facts_add(const dli_snapshot_t *s,
                                const dli_part_t *part,
                                dli_weapon_stat_t weapons[DLI_WEAPON_COUNT],
                                dli_pickup_stat_t *pickups, int *num_pickups,
                                int *pickups_total, int *pickups_truncated)
{
    if (!s || !part)
        return;
    int guard = 0;
    for (int i = part->first_weapon_fact;
         i >= 0 && s->weapon_facts && guard++ <= s->num_weapon_facts;
         i = s->weapon_facts[i].next) {
        if (i >= s->num_weapon_facts)
            break;
        const dli_weapon_fact_t *f = &s->weapon_facts[i];
        if (f->weapon > DLI_WEAPON_UNKNOWN && f->weapon < DLI_WEAPON_COUNT) {
            weapons[f->weapon].kills += f->kills;
            weapons[f->weapon].deaths += f->deaths;
        }
    }
    guard = 0;
    for (int i = part->first_pickup_fact;
         i >= 0 && s->pickup_facts && guard++ <= s->num_pickup_facts;
         i = s->pickup_facts[i].next) {
        if (i >= s->num_pickup_facts)
            break;
        const dli_pickup_fact_t *f = &s->pickup_facts[i];
        if (pickups_total)
            *pickups_total += f->count;
        dliq_pickup_add(pickups, num_pickups, pickups_truncated,
                        f->name, f->count);
    }
}

static void dliq_part_summary(const dli_snapshot_t *s, const dli_part_t *part,
                              dli_weapon_t *favorite, int *favorite_count,
                              dli_weapon_t *deadliest, int *deadliest_count,
                              int *pickups_total)
{
    *favorite = DLI_WEAPON_UNKNOWN;
    *favorite_count = 0;
    *deadliest = DLI_WEAPON_UNKNOWN;
    *deadliest_count = 0;
    *pickups_total = 0;
    if (!s || !part)
        return;
    int guard = 0;
    for (int i = part->first_weapon_fact;
         i >= 0 && s->weapon_facts && guard++ <= s->num_weapon_facts;
         i = s->weapon_facts[i].next) {
        if (i >= s->num_weapon_facts)
            break;
        const dli_weapon_fact_t *f = &s->weapon_facts[i];
        if (f->kills > *favorite_count) {
            *favorite = f->weapon;
            *favorite_count = f->kills;
        }
        if (f->deaths > *deadliest_count) {
            *deadliest = f->weapon;
            *deadliest_count = f->deaths;
        }
    }
    guard = 0;
    for (int i = part->first_pickup_fact;
         i >= 0 && s->pickup_facts && guard++ <= s->num_pickup_facts;
         i = s->pickup_facts[i].next) {
        if (i >= s->num_pickup_facts)
            break;
        *pickups_total += s->pickup_facts[i].count;
    }
}

/* Which triple a per-opponent line actually carries in this mode. */
static int dliq_relation_kind(int mode)
{
    switch (mode) {
    case DLI_MODE_DUEL:      return DLI_REL_HEAD_TO_HEAD;
    case DLI_MODE_TDM:
    case DLI_MODE_INSTA_TDM: return DLI_REL_TEAM;
    case DLI_MODE_FFA:       return DLI_REL_PLACED;
    default:                 return DLI_REL_UNKNOWN;
    }
}

/* My authoritative final-table score, or false when the table did not rank me.
 * Placement against one opponent is only meaningful when BOTH sides of the
 * comparison came from the same authoritative table. */
static bool dliq_my_rank_score(const dli_part_t *part, int *out_score)
{
    if (!part->rank_from_scoreboard ||
        part->rank_conf != DLI_CONF_AUTHORITATIVE)
        return false;
    *out_score = part->rank_score;
    return true;
}

/* The outcome ONE opponent line records, under the relation its mode implies.
 * FFA never restates a whole-match loss as a personal loss to everybody. */
static dli_result_t dliq_relation_outcome(int relation, dli_result_t match,
                                          const dli_part_t *part,
                                          bool have_their_score,
                                          int their_score)
{
    switch (relation) {
    case DLI_REL_HEAD_TO_HEAD:
    case DLI_REL_TEAM:
        return match;
    case DLI_REL_PLACED: {
        int mine;
        if (!have_their_score || !dliq_my_rank_score(part, &mine))
            return DLI_RESULT_UNKNOWN;
        if (mine > their_score) return DLI_RESULT_WIN;      /* finished above */
        if (mine < their_score) return DLI_RESULT_LOSS;     /* finished below */
        return DLI_RESULT_DRAW;                             /* level */
    }
    default:
        return DLI_RESULT_UNKNOWN;
    }
}

static void dliq_opponent_add(dli_named_bucket_t *b, int relation,
                              dli_result_t outcome, int64_t date)
{
    if (!b)
        return;
    if (date > b->last_date)
        b->last_date = date;
    if (!b->first_date || date < b->first_date)
        b->first_date = date;
    b->relation = relation;
    b->b.count++;
    switch (outcome) {
    case DLI_RESULT_WIN:  b->b.wins++;   break;
    case DLI_RESULT_LOSS: b->b.losses++; break;
    case DLI_RESULT_DRAW: b->b.draws++;  break;
    default:              b->unknown++;  break;
    }
}

static bool dliq_query_walk(const dli_snapshot_t *s, const dli_stats_query_t *q,
                            dli_stats_result_t *out,
                            dliq_match_fn on_match, void *ud);

bool DLI_QueryGameStats(const dli_snapshot_t *s, const dli_stats_query_t *q,
                        dli_stats_result_t *out)
{
    return dliq_query_walk(s, q, out, NULL, NULL);
}

static bool dliq_query_walk(const dli_snapshot_t *s, const dli_stats_query_t *q,
                            dli_stats_result_t *out,
                            dliq_match_fn on_match, void *ud)
{
    if (!s || !q || !out)
        return false;

    memset(out, 0, sizeof(*out));
    out->generation = s->generation;
    DLI_NoteQuery();
    if (!q->aliases.count)
        return true;        /* nothing tracked yet — an honest empty result */

    for (int fi = 0; fi < s->num_files; fi++) {
        const dli_file_t *f = &s->files[fi];

        /* Statistics sees real, uncompressed, physical .dm2/.mvd2 only.  The
         * catalog still holds the compressed and packed sources for the
         * Browser; this is a filter over the same records, not a second walk. */
        if (!(f->flags & DLI_F_STATS_ELIGIBLE))
            continue;
        if (f->flags & DLI_F_BROKEN) { out->broken_files++; continue; }
        if (f->mtime < q->cutoff)
            continue;
        /* Counted, not silently dropped: a corpus that quietly shrank is a
         * statistic that lies about what it looked at. */
        if (q->min_size > 0 && f->size < q->min_size) {
            out->excluded_too_small++;
            continue;
        }
        if (f->duplicate_of >= 0) {
            out->observed_sessions_dedup_dropped += f->num_segments;
            if (f->flags & DLI_F_DUPLICATE_MAYBE)
                out->duplicate_candidates++;
            continue;
        }
        if (f->flags & DLI_F_PARTIAL)
            out->partial_files++;

        for (int si = 0; si < f->num_segments; si++) {
            const dli_segment_t *seg = &s->segments[f->first_segment + si];
            if (!dliq_segment_has_identity(s, seg, &q->aliases))
                continue;

            /* An observed session is a decoded connection epoch in which the
             * tracked identity actually appears.  It is activity history, not
             * a match, and never enters a denominator below. */
            out->observed_sessions++;

            if (f->type == DLI_TYPE_MVD2) out->mvd2_epochs++;
            else                          out->dm2_epochs++;

            bool counted_any = false;

            for (int ei = 0; ei < seg->num_epochs; ei++) {
                const dli_epoch_t *ep = &s->epochs[seg->first_epoch + ei];
                int track_index = dliq_track_for_interval(s, seg, &q->aliases,
                                                          ep->start_ms,
                                                          ep->end_ms);
                if (track_index == -1)
                    continue;
                if (track_index == -2) {
                    out->ambiguous_epochs++;
                    continue;
                }
                const dli_track_t *tr = &s->tracks[track_index];
                const dli_part_t *part = dliq_part_of(s, ep, track_index);
                dli_class_t cls = dliq_classify(s, ep, tr, part);

                switch (cls) {
                case DLI_CLASS_SPECTATED:    out->spectated_epochs++;    continue;
                case DLI_CLASS_WARMUP_ONLY:  out->warmup_epochs++;
                                             counted_any = true;         continue;
                case DLI_CLASS_UNVERIFIABLE: out->unverifiable_epochs++; continue;
                case DLI_CLASS_AMBIGUOUS:    out->ambiguous_epochs++;    continue;
                case DLI_CLASS_ACTIVE_PLAY:  out->active_play_epochs++;  continue;
                case DLI_CLASS_REAL_MATCH:   break;
                default: continue;
                }

                counted_any = true;

                dli_conf_t rconf;
                int opponents = 0;
                dli_result_t result = dliq_result(s, ep, tr, part, &rconf, &opponents);

                /* A recognized match and an unknown result are mutually
                 * exclusive.  Active/scored play without authoritative final
                 * standings remains visible as an unverifiable candidate, but
                 * it must not enter any match, W/L/D, map, mode, opponent or
                 * Intro denominator. */
                if (result == DLI_RESULT_UNKNOWN) {
                    out->unresolved_candidates++;
                    out->unverifiable_epochs++;
                    if (ep->result_reason > 0 &&
                        ep->result_reason < DLI_RR_COUNT)
                        out->reasons[ep->result_reason]++;
                    continue;
                }

                int frags  = part->frags_earned;
                int deaths = part->deaths;
                int kills  = part->kills;
                int delta  = part->final_score - part->baseline_score;

                /* Intro asks for a strictly stronger thing than "a match
                 * happened": a proven positive personal contribution. */
                if (q->intro_projection) {
                    bool positive = frags > 0 || kills > 0 ||
                                    (part->score_authoritative && delta > 0);
                    if (!positive)
                        continue;
                }

                if (!out->first_match_date || f->mtime < out->first_match_date)
                    out->first_match_date = f->mtime;
                if (f->mtime > out->last_match_date)
                    out->last_match_date = f->mtime;

                out->real_matches++;
                out->frags     += frags;
                out->penalties += part->penalties;
                out->kills     += kills;
                out->deaths    += deaths;
                out->score_delta += delta;
                dliq_part_facts_add(s, part, out->weapons,
                                    out->pickups, &out->num_pickups,
                                    &out->pickups_total,
                                    &out->pickup_types_truncated);

                if (ep->have_final_scoreboard)
                    out->results_from_scoreboard++;

                switch (result) {
                case DLI_RESULT_WIN:  out->wins++;   break;
                case DLI_RESULT_LOSS: out->losses++; break;
                case DLI_RESULT_DRAW: out->draws++;  break;
                default:              continue;      /* filtered above */
                }

                dliq_bucket_add(dliq_bucket(out->maps, &out->num_maps,
                                            seg->map, seg->mode),
                                result, frags, deaths, f->mtime);
                /* Mods are not grouped anywhere, so they stay whole. */
                dliq_bucket_add(dliq_bucket(out->mods, &out->num_mods,
                                            seg->mod, -1),
                                result, frags, deaths, f->mtime);

                if (seg->mode >= 0 && seg->mode < DLI_MODE_COUNT) {
                    dli_bucket_t *mb = &out->modes[seg->mode];
                    mb->count++;
                    mb->frags  += frags;
                    mb->deaths += deaths;
                    if (result == DLI_RESULT_WIN)  mb->wins++;
                    if (result == DLI_RESULT_LOSS) mb->losses++;
                    if (result == DLI_RESULT_DRAW) mb->draws++;
                }

                /* Who this match was actually played against.
                 *
                 * The epoch's participants are the identities the DEMO
                 * recorded, and a client demo records one: the recorder.  So
                 * this list used to come out empty for every DM2 while the
                 * wins and losses derived from the final table piled up — a
                 * win over nobody.  The table names them, and it is the same
                 * evidence the result itself came from. */
                const int relation = dliq_relation_kind(seg->mode);
                bool named_from_board = false;
                if (ep->num_board_rows > 0 && s->board_rows) {
                    char me[DLI_NAME_SIZE] = "";
                    if (tr->alias_count)
                        DMF_NormalizeName(me, sizeof(me),
                                          tr->aliases[tr->alias_count - 1]);
                    for (int bi = 0; bi < ep->num_board_rows; bi++) {
                        const dli_board_row_t *br =
                            &s->board_rows[ep->first_board_row + bi];
                        if (!br->name[0])
                            continue;   /* a row with no identity names nobody */
                        char key[DLI_NAME_SIZE];
                        DMF_NormalizeName(key, sizeof(key), br->name);
                        if (me[0] && !strcmp(key, me))
                            continue;   /* that row is the tracked player */
                        /* baseq2 names come from the playerskin bound to the
                         * row's slot at layout time, so the slot answers the
                         * same question even when two people share a name. */
                        if (br->slot >= 0 && tr->slot >= 0 &&
                            br->slot == tr->slot)
                            continue;
                        if (tr->team && br->team && br->team == tr->team)
                            continue;   /* team-mates are not opponents */
                        dliq_opponent_add(dliq_bucket(out->opponents,
                                                      &out->num_opponents,
                                                      br->name, seg->mode),
                                          relation,
                                          dliq_relation_outcome(relation, result,
                                                                part, true,
                                                                br->score),
                                          f->mtime);
                        named_from_board = true;
                    }
                }

                /* An MVD2 really does carry the other players, and it has no
                 * scoreboard rows to fall back on. */
                if (!named_from_board) {
                    for (int pi = 0; pi < ep->num_parts; pi++) {
                        const dli_part_t *op = &s->parts[ep->first_part + pi];
                        if (op == part || !op->active_in_epoch)
                            continue;
                        const dli_track_t *ot = &s->tracks[op->track_index];
                        if (tr->team && ot->team && ot->team == tr->team)
                            continue;   /* team-mates are not opponents */
                        if (!ot->alias_count)
                            continue;
                        int their = 0;
                        bool have_their =
                            op->rank_from_scoreboard &&
                            op->rank_conf == DLI_CONF_AUTHORITATIVE;
                        if (have_their)
                            their = op->rank_score;
                        dliq_opponent_add(dliq_bucket(out->opponents,
                                                      &out->num_opponents,
                                                      ot->aliases[ot->alias_count - 1],
                                                      seg->mode),
                                          relation,
                                          dliq_relation_outcome(relation, result,
                                                                part, have_their,
                                                                their),
                                          f->mtime);
                    }
                }

                int emitted_row = -1;
                if (out->num_rows < DLI_MAX_LIST_ROWS) {
                    emitted_row = out->num_rows;
                    dli_match_row_t *row = &out->rows[out->num_rows++];
                    memset(row, 0, sizeof(*row));
                    row->date          = f->mtime;
                    row->file_index    = fi;
                    row->segment_index = f->first_segment + si;
                    row->epoch_index   = seg->first_epoch + ei;
                    row->result        = result;
                    row->result_conf   = rconf;
                    row->mode          = seg->mode;
                    row->mode_conf     = seg->mode_conf;
                    Q_strlcpy(row->map, seg->map, sizeof(row->map));
                    Q_strlcpy(row->mod, seg->mod, sizeof(row->mod));
                    row->file_size = f->size;
                    row->opponents  = opponents;
                    row->frags      = frags;
                    row->deaths     = deaths;
                    row->penalties  = part->penalties;
                    row->score_delta = delta;
                    dliq_part_summary(s, part,
                                      &row->favorite_kill_weapon,
                                      &row->favorite_kill_weapon_count,
                                      &row->deadliest_weapon,
                                      &row->deadliest_weapon_count,
                                      &row->pickups_total);
                    row->type       = f->type;
                    row->cls        = DLI_CLASS_REAL_MATCH;
                    row->duplicate_candidate =
                        (f->flags & DLI_F_DUPLICATE_MAYBE) != 0;
                } else {
                    out->rows_truncated++;
                }

                if (on_match) {
                    dliq_match_t m = {
                        .s = s, .f = f, .seg = seg, .ep = ep,
                        .tr = tr, .part = part,
                        .file_index = fi,
                        .segment_index = f->first_segment + si,
                        .epoch_index = seg->first_epoch + ei,
                        .result = result, .rconf = rconf,
                        .opponents = opponents,
                        .frags = frags, .deaths = deaths,
                        .kills = kills, .delta = delta,
                        .row_index = emitted_row,
                    };
                    on_match(&m, ud);
                }
            }

            if (!counted_any && !seg->num_epochs) {
                /* A segment with no live interval at all: an aborted OpenTDM
                 * countdown, a pure warmup visit, or a movement-only test run.
                 * Visible as activity, never as a match. */
                int ti = dliq_track_for_interval(s, seg, &q->aliases,
                                                 seg->start_ms, seg->end_ms);
                const dli_track_t *tr = ti >= 0 ? &s->tracks[ti] : NULL;
                if (ti == -2)
                    out->ambiguous_epochs++;
                else if (tr && tr->spectator_seen && !tr->active_seen)
                    out->spectated_epochs++;
                else if (tr && (tr->active_seen || tr->combat_seen))
                    out->warmup_epochs++;
                else
                    out->unverifiable_epochs++;
            }
        }
    }

    /* Newest first. */
    for (int i = 1; i < out->num_rows; i++) {
        dli_match_row_t tmp = out->rows[i];
        int j = i - 1;
        while (j >= 0 && out->rows[j].date < tmp.date) {
            out->rows[j + 1] = out->rows[j];
            j--;
        }
        out->rows[j + 1] = tmp;
    }

    /* Most collected first; names break ties so the Summary never shuffles
     * between runs because fact-chain insertion order changed. */
    for (int i = 1; i < out->num_pickups; i++) {
        dli_pickup_stat_t tmp = out->pickups[i];
        int j = i - 1;
        while (j >= 0 && (out->pickups[j].count < tmp.count ||
               (out->pickups[j].count == tmp.count &&
                Q_stricmp(out->pickups[j].name, tmp.name) > 0))) {
            out->pickups[j + 1] = out->pickups[j];
            j--;
        }
        out->pickups[j + 1] = tmp;
    }

    return true;
}

/* ------------------------------------------------------------------ */
/* Detail projection                                                   */
/*                                                                     */
/* The pane must be USEFUL rather than a second printing of the row it  */
/* is next to, and it must never invent semantics of its own.  So it     */
/* rides the same walk: identical eligibility, identical classification, */
/* identical result and relation, and the draw function only formats     */
/* what arrives here.                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    dli_detail_t     *out;
    dli_detail_kind_t kind;
    char              key[MAX_QPATH];
    int               mode;         /* -1 = across every mode */
    int64_t           want_date;    /* MATCH: identify the selected epoch */
    int               want_file;
    int               want_epoch;
} dliq_detail_ctx_t;

static void dliq_detail_name(dli_detail_t *d, const char *name)
{
    if (!name || !name[0])
        return;
    for (int i = 0; i < d->num_names; i++)
        if (!Q_stricmp(d->names[i], name)) {
            d->name_count[i]++;
            return;
        }
    if (d->num_names >= DLI_DETAIL_NAMES_MAX)
        return;
    Q_strlcpy(d->names[d->num_names], name, sizeof(d->names[0]));
    d->name_count[d->num_names] = 1;
    d->num_names++;
}

/* Keep the newest N, in order.  A bounded insert beats collecting everything
 * and sorting it: the pane shows ten rows and the corpus can hold thousands. */
static void dliq_detail_recent(dli_detail_t *d, const dli_detail_recent_t *r)
{
    int at = d->num_recent;
    if (at >= DLI_DETAIL_RECENT_MAX) {
        if (r->date <= d->recent[DLI_DETAIL_RECENT_MAX - 1].date)
            return;
        at = DLI_DETAIL_RECENT_MAX - 1;
    } else {
        d->num_recent++;
    }
    while (at > 0 && d->recent[at - 1].date < r->date) {
        d->recent[at] = d->recent[at - 1];
        at--;
    }
    d->recent[at] = *r;
}

static void dliq_detail_agg(dli_detail_t *d, dli_result_t outcome,
                            int frags, int deaths, int64_t date)
{
    d->agg.count++;
    d->agg.frags  += frags;
    d->agg.deaths += deaths;
    switch (outcome) {
    case DLI_RESULT_WIN:  d->agg.wins++;   break;
    case DLI_RESULT_LOSS: d->agg.losses++; break;
    case DLI_RESULT_DRAW: d->agg.draws++;  break;
    default:              d->unknown++;    break;
    }
    if (date > d->last_date)
        d->last_date = date;
    if (!d->first_date || date < d->first_date)
        d->first_date = date;
}

static void dliq_detail_facts(dli_detail_t *d, const dliq_match_t *m)
{
    dliq_part_facts_add(m->s, m->part, d->weapons,
                        d->pickups, &d->num_pickups,
                        &d->pickups_total, &d->pickup_types_truncated);
}

/* Did the tracked player meet `name` in this match, and on what score? */
static bool dliq_detail_meeting(const dliq_match_t *m, const char *want,
                                bool *have_score, int *score)
{
    const dli_snapshot_t *s = m->s;
    const dli_epoch_t *ep = m->ep;
    char wkey[DLI_NAME_SIZE];
    DMF_NormalizeName(wkey, sizeof(wkey), want);

    char me[DLI_NAME_SIZE] = "";
    if (m->tr->alias_count)
        DMF_NormalizeName(me, sizeof(me), m->tr->aliases[m->tr->alias_count - 1]);

    *have_score = false;
    *score = 0;

    if (ep->num_board_rows > 0 && s->board_rows) {
        for (int bi = 0; bi < ep->num_board_rows; bi++) {
            const dli_board_row_t *br = &s->board_rows[ep->first_board_row + bi];
            if (!br->name[0])
                continue;
            char key[DLI_NAME_SIZE];
            DMF_NormalizeName(key, sizeof(key), br->name);
            if (me[0] && !strcmp(key, me))
                continue;
            if (br->slot >= 0 && m->tr->slot >= 0 && br->slot == m->tr->slot)
                continue;
            if (m->tr->team && br->team && br->team == m->tr->team)
                continue;
            if (strcmp(key, wkey))
                continue;
            *have_score = true;
            *score = br->score;
            return true;
        }
        return false;
    }

    for (int pi = 0; pi < ep->num_parts; pi++) {
        const dli_part_t *op = &s->parts[ep->first_part + pi];
        if (op == m->part || !op->active_in_epoch)
            continue;
        const dli_track_t *ot = &s->tracks[op->track_index];
        if (m->tr->team && ot->team && ot->team == m->tr->team)
            continue;
        if (!ot->alias_count)
            continue;
        char key[DLI_NAME_SIZE];
        DMF_NormalizeName(key, sizeof(key), ot->aliases[ot->alias_count - 1]);
        if (strcmp(key, wkey))
            continue;
        if (op->rank_from_scoreboard && op->rank_conf == DLI_CONF_AUTHORITATIVE) {
            *have_score = true;
            *score = op->rank_score;
        }
        return true;
    }
    return false;
}

static void dliq_detail_visit(const dliq_match_t *m, void *ud)
{
    dliq_detail_ctx_t *ctx = ud;
    dli_detail_t *d = ctx->out;

    dli_detail_recent_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.date = m->f->mtime;
    Q_strlcpy(rec.map, m->seg->map, sizeof(rec.map));
    rec.mode = m->seg->mode;
    rec.result = m->result;
    rec.relation_outcome = m->result;
    rec.file_index = m->file_index;
    rec.segment_index = m->segment_index;
    rec.epoch_index = m->epoch_index;
    rec.row_index = -1;

    switch (ctx->kind) {
    case DLI_DETAIL_MATCH:
        if (m->file_index != ctx->want_file || m->epoch_index != ctx->want_epoch)
            return;
        d->have_match = true;
        d->duration_ms = m->ep->end_ms > m->ep->start_ms
                       ? m->ep->end_ms - m->ep->start_ms : 0;
        /* The final table exactly as recorded, including rows the grammar
         * could not name.  A blank pseudo-player is never printed; the pane
         * says the rows exist and carry no identity instead. */
        if (m->ep->num_board_rows > 0 && m->s->board_rows) {
            for (int bi = 0; bi < m->ep->num_board_rows &&
                             d->num_board < DLI_DETAIL_BOARD_MAX; bi++) {
                const dli_board_row_t *br =
                    &m->s->board_rows[m->ep->first_board_row + bi];
                if (!br->name[0]) {
                    d->board_names_unknown = true;
                    continue;
                }
                dli_detail_board_t *o = &d->board[d->num_board++];
                Q_strlcpy(o->name, br->name, sizeof(o->name));
                o->slot  = br->slot;
                o->score = br->score;
                o->team  = br->team;
            }
        }
        if (m->result == DLI_RESULT_UNKNOWN &&
            m->ep->result_reason > 0 && m->ep->result_reason < DLI_RR_COUNT)
            d->reasons[m->ep->result_reason]++;
        dliq_detail_agg(d, m->result, m->frags, m->deaths, m->f->mtime);
        dliq_detail_facts(d, m);
        return;

    case DLI_DETAIL_OPPONENT: {
        if (ctx->mode >= 0 && m->seg->mode != ctx->mode)
            return;
        bool have_score = false;
        int their = 0;
        if (!dliq_detail_meeting(m, ctx->key, &have_score, &their))
            return;
        d->relation = dliq_relation_kind(m->seg->mode);
        rec.relation_outcome = dliq_relation_outcome(d->relation, m->result,
                                                     m->part, have_score, their);
        dliq_detail_agg(d, (dli_result_t)rec.relation_outcome,
                        m->frags, m->deaths, m->f->mtime);
        dliq_detail_facts(d, m);
        dliq_detail_name(d, m->seg->map);
        if (m->seg->mode >= 0 && m->seg->mode < DLI_MODE_COUNT)
            d->modes_seen[m->seg->mode]++;
        dliq_detail_recent(d, &rec);
        return;
    }

    case DLI_DETAIL_MAP:
        if (Q_stricmp(m->seg->map, ctx->key))
            return;
        if (ctx->mode >= 0 && m->seg->mode != ctx->mode)
            return;
        dliq_detail_agg(d, m->result, m->frags, m->deaths, m->f->mtime);
        dliq_detail_facts(d, m);
        if (m->result == DLI_RESULT_UNKNOWN &&
            m->ep->result_reason > 0 && m->ep->result_reason < DLI_RR_COUNT)
            d->reasons[m->ep->result_reason]++;
        if (m->seg->mode >= 0 && m->seg->mode < DLI_MODE_COUNT)
            d->modes_seen[m->seg->mode]++;
        dliq_detail_recent(d, &rec);
        return;

    case DLI_DETAIL_MODE:
        if (m->seg->mode != ctx->mode)
            return;
        dliq_detail_agg(d, m->result, m->frags, m->deaths, m->f->mtime);
        dliq_detail_facts(d, m);
        if (m->result == DLI_RESULT_UNKNOWN &&
            m->ep->result_reason > 0 && m->ep->result_reason < DLI_RR_COUNT)
            d->reasons[m->ep->result_reason]++;
        dliq_detail_name(d, m->seg->map);
        dliq_detail_recent(d, &rec);
        return;

    default:
        return;
    }
}

bool DLI_BuildDetail(const dli_snapshot_t *s, const dli_stats_query_t *q,
                     const dli_stats_result_t *res,
                     dli_detail_kind_t kind, const char *key, int mode,
                     int row_index, dli_detail_t *out)
{
    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    out->kind = DLI_DETAIL_NONE;
    out->mode = mode;
    out->relation = DLI_REL_UNKNOWN;
    if (!s || !q || kind == DLI_DETAIL_NONE)
        return false;

    dliq_detail_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.out  = out;
    ctx.kind = kind;
    ctx.mode = mode;
    ctx.want_file = -1;
    ctx.want_epoch = -1;

    if (kind == DLI_DETAIL_MATCH) {
        if (!res || row_index < 0 || row_index >= res->num_rows)
            return false;
        out->match = res->rows[row_index];
        ctx.want_file  = out->match.file_index;
        ctx.want_epoch = out->match.epoch_index;
        ctx.want_date  = out->match.date;
        Q_strlcpy(ctx.key, out->match.map, sizeof(ctx.key));
    } else {
        if (!key || !key[0])
            return false;
        Q_strlcpy(ctx.key, key, sizeof(ctx.key));
    }
    Q_strlcpy(out->key, ctx.key, sizeof(out->key));

    static dli_stats_result_t scratch;  /* main thread only, draw-path free */
    if (!dliq_query_walk(s, q, &scratch, dliq_detail_visit, &ctx))
        return false;

    for (int i = 1; i < out->num_pickups; i++) {
        dli_pickup_stat_t tmp = out->pickups[i];
        int j = i - 1;
        while (j >= 0 && (out->pickups[j].count < tmp.count ||
               (out->pickups[j].count == tmp.count &&
                Q_stricmp(out->pickups[j].name, tmp.name) > 0))) {
            out->pickups[j + 1] = out->pickups[j];
            j--;
        }
        out->pickups[j + 1] = tmp;
    }

    out->kind = kind;

    /* Resolve every recent row against the SORTED result rows, so "play this
     * one" opens the demo the user is looking at rather than a row index that
     * was valid before the sort. */
    if (res) {
        for (int i = 0; i < out->num_recent; i++) {
            out->recent[i].row_index = -1;
            for (int r = 0; r < res->num_rows; r++) {
                if (res->rows[r].file_index == out->recent[i].file_index &&
                    res->rows[r].epoch_index == out->recent[i].epoch_index) {
                    out->recent[i].row_index = r;
                    break;
                }
            }
        }
    }
    return kind != DLI_DETAIL_MATCH || out->have_match;
}

/* ------------------------------------------------------------------ */
/* Discovered POV names                                                */
/* ------------------------------------------------------------------ */

int DLI_DiscoverPovNames(const dli_snapshot_t *s,
                         dli_discovered_name_t *out, int max_out)
{
    if (!s || !out || max_out <= 0)
        return 0;

    int count = 0;
    for (int fi = 0; fi < s->num_files; fi++) {
        const dli_file_t *f = &s->files[fi];
        /* Only demos this machine recorded itself carry a recorder POV.  An
         * MVD2 is a server's view of other people and can never suggest who
         * YOU are. */
        if (f->type != DLI_TYPE_DM2)
            continue;
        if (!(f->flags & DLI_F_STATS_ELIGIBLE) || (f->flags & DLI_F_BROKEN))
            continue;
        if (f->duplicate_of >= 0)
            continue;

        /* One demo counts a name once, however many segments it has: the
         * question is "how many recordings", not "how many connections". */
        char seen[DLI_MAX_DISCOVERED][DLI_NAME_SIZE];
        int  seen_n = 0;

        for (int si = 0; si < f->num_segments; si++) {
            const dli_segment_t *seg = &s->segments[f->first_segment + si];
            for (int ti = 0; ti < seg->num_tracks; ti++) {
                const dli_track_t *tr = &s->tracks[seg->first_track + ti];
                if (!tr->is_recorder_pov || !tr->alias_count)
                    continue;
                for (int ai = 0; ai < tr->alias_count; ai++) {
                    const char *name = tr->aliases[ai];
                    if (!name[0])
                        continue;
                    bool dup = false;
                    for (int k = 0; k < seen_n; k++)
                        if (!Q_stricmp(seen[k], name)) { dup = true; break; }
                    if (dup)
                        continue;
                    if (seen_n < DLI_MAX_DISCOVERED)
                        Q_strlcpy(seen[seen_n++], name, DLI_NAME_SIZE);

                    int at = -1;
                    for (int k = 0; k < count; k++)
                        if (!Q_stricmp(out[k].name, name)) { at = k; break; }
                    if (at < 0) {
                        if (count >= max_out)
                            continue;
                        at = count++;
                        memset(&out[at], 0, sizeof(out[at]));
                        Q_strlcpy(out[at].name, name, sizeof(out[at].name));
                    }
                    out[at].count++;
                    if (f->mtime > out[at].last_date)
                        out[at].last_date = f->mtime;
                }
            }
        }
    }

    /* Most recorded first, newest breaking a tie: the name you actually play
     * under should be the first thing offered. */
    for (int i = 1; i < count; i++) {
        dli_discovered_name_t tmp = out[i];
        int j = i - 1;
        while (j >= 0 && (out[j].count < tmp.count ||
                          (out[j].count == tmp.count &&
                           out[j].last_date < tmp.last_date))) {
            out[j + 1] = out[j];
            j--;
        }
        out[j + 1] = tmp;
    }
    return count;
}

/* ------------------------------------------------------------------ */
/* Intro projection                                                    */
/* ------------------------------------------------------------------ */

/* Strategic pickups worth a cinematic line.  Ordinary health, ammo and
 * weapon pickups remain fully visible in the overlay, but do not drown the
 * Intro in hundreds of routine events.  Specific forms precede aliases. */
static int dli_intro_pickup_rank(const char *name)
{
    static const char *const primary[] = {
        "Mega Health", "Quad", "Invulner", "Adrenaline",
        "Power Shield", "Power Screen",
        "Body Armor", "Red Armor", "Combat Armor", "Yellow Armor",
        "Jacket Armor", "Green Armor", "Ancient Head",
        "Silencer", "Rebreather", "Environment Suit",
        "Bandolier", "Ammo Pack",
    };
    for (size_t i = 0; i < q_countof(primary); i++)
        if (Q_stristr(name, primary[i]))
            return (int)i;
    return -1;
}

/* The heavy half: a full corpus query.  It runs at a main-thread module
 * stage, never in a draw path — DLI_GetIntroProjection() only copies the
 * value this produced. */
void DLI_BuildIntroProjection(dli_intro_projection_t *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));

    const dli_snapshot_t *s = DLI_GetSnapshot();
    if (!s)
        return;

    out->generation = s->generation;
    out->valid = true;

    dli_stats_query_t q;
    memset(&q, 0, sizeof(q));
    /* Intro always follows the CURRENT player, never a manually tracked alias
     * list belonging to someone else's history. */
    DLI_NormalizeAliasSet(NULL, Cvar_VariableString("name"), &q.aliases);
    q.cutoff = DLI_LocalCalendarCutoff(cl_game_stats_days
                                       ? cl_game_stats_days->integer : 7);
    out->period_end_date = s->built_at > 0 ? s->built_at : (int64_t)time(NULL);
    /* The Intro counts the same demos the overlay does; a card that disagrees
     * with the tab it summarises is worse than no card. */
    q.min_size = DLI_MinDemoSizeBytes();
    q.intro_projection = true;

    static dli_stats_result_t res;      /* main-thread only, draw-path free */
    if (!DLI_QueryGameStats(s, &q, &res)) {
        out->valid = false;
        return;
    }

    /* Defence in depth for the user-facing Intro: future query changes may
     * never revive the contradictory `25 matches, 7 wins, 9 losses` state. */
    if (res.real_matches != res.wins + res.losses + res.draws) {
        out->valid = false;
        return;
    }

    Q_strlcpy(out->player_name, Cvar_VariableString("name"),
              sizeof(out->player_name));
    out->first_match_date = res.first_match_date;
    out->last_match_date = res.last_match_date;

    out->matches = res.real_matches;
    out->wins    = res.wins;
    out->losses  = res.losses;
    out->draws   = res.draws;
    out->frags   = res.frags;
    out->deaths  = res.deaths;
    out->pickups_total = res.pickups_total;

    for (int w = DLI_WEAPON_UNKNOWN + 1; w < DLI_WEAPON_COUNT; w++) {
        if (res.weapons[w].kills > out->favorite_kill_weapon_count) {
            out->favorite_kill_weapon = (dli_weapon_t)w;
            out->favorite_kill_weapon_count = res.weapons[w].kills;
        }
        if (res.weapons[w].deaths > out->deadliest_weapon_count) {
            out->deadliest_weapon = (dli_weapon_t)w;
            out->deadliest_weapon_count = res.weapons[w].deaths;
        }
    }

    /* Every strategic pickup that actually occurred gets its own Intro scene
     * on every launch.  No random top-four subset and no rotation. */
    for (int rank = 0; rank < 18 &&
         out->num_pickup_highlights < DLI_INTRO_MAX_PICKUPS; rank++) {
        for (int i = 0; i < res.num_pickups &&
             out->num_pickup_highlights < DLI_INTRO_MAX_PICKUPS; i++) {
            if (res.pickups[i].count > 0 &&
                dli_intro_pickup_rank(res.pickups[i].name) == rank)
                out->pickup_highlights[out->num_pickup_highlights++] =
                    res.pickups[i];
        }
    }

    int best = 0;
    for (int i = 0; i < res.num_maps; i++) {
        /* Buckets are per mode now; the favourite MAP is the sum of them. */
        int total = 0;
        for (int j = 0; j < res.num_maps; j++)
            if (!Q_stricmp(res.maps[j].key, res.maps[i].key))
                total += res.maps[j].b.count;
        if (total > best) {
            best = total;
            Q_strlcpy(out->favorite_map, res.maps[i].key,
                      sizeof(out->favorite_map));
        }
    }

    best = 0;
    for (int i = 0; i < res.num_mods; i++) {
        if (res.mods[i].b.count > best) {
            best = res.mods[i].b.count;
            Q_strlcpy(out->favorite_mod, res.mods[i].key,
                      sizeof(out->favorite_mod));
        }
    }

    best = 0;
    out->favorite_mode = DLI_MODE_UNKNOWN;
    for (int m = 0; m < DLI_MODE_COUNT; m++)
        if (res.modes[m].count > best) {
            best = res.modes[m].count;
            out->favorite_mode = (dli_mode_t)m;
        }

    best = 0;
    for (int i = 0; i < res.num_opponents; i++) {
        /* Same reasoning as the favourite map: the person you have met most
         * is the sum over the modes you met them in. */
        int total = 0;
        for (int j = 0; j < res.num_opponents; j++)
            if (!Q_stricmp(res.opponents[j].key, res.opponents[i].key))
                total += res.opponents[j].b.count;
        if (total > best) {
            best = total;
            Q_strlcpy(out->common_opponent, res.opponents[i].key,
                      sizeof(out->common_opponent));
        }
    }
}
