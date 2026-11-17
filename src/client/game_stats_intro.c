/*
 * Q2PRO-X 1.5 — bounded read-only Game Statistics consumer inside the Intro.
 *
 * This is deliberately the smallest possible feature.  Past Intro defects are
 * architecture requirements here, not closed anecdotes, so the rules below are
 * structural rather than best-effort:
 *
 *   - it reads ONE immutable, generation-stamped projection from the Demo
 *     Library Interface and nothing else.  No worker pointer, no callback, no
 *     file handle, no mutable cache state;
 *   - it draws through ONE bounded text-effect primitive in the ordinary UI
 *     phase, AFTER the accepted compositor pass has finished and restored its
 *     state.  It never creates a shader, FBO, texture or program variant, and
 *     never changes draw ordering;
 *   - it never delays the first menu frame, the Intro, a skip, a map/connect/
 *     demo start or shutdown, and never touches the audio device, the session
 *     seed, the presentation clock, the deadline or the fade/tail phase;
 *   - a late result never restarts or extends the Intro, and a stale
 *     generation never survives a cancel/map/replay;
 *   - absent, late, empty, corrupt or cancelled data means NO echoes.
 *     Zero-filled facts, other players' data and the overall session count are
 *     all forbidden here — only `meaningful_personal_matches`.
 *
 * The presentation is a sequence of "match echoes" in designed lanes beside
 * the composition.  Short music may launch them more frequently, but every
 * echo keeps the same local clock.  There is no panel, fill, rectangle, border
 * or table-row silhouette anywhere.  There is no card.  A previous bordered-
 * strip presentation was rejected outright and must not come back in a
 * retuned form.
 */

#include "client.h"
#include "ui/ui.h"
#include "client/demo_library.h"
#include "client/sound/sound.h"
#include "game_stats_intro.h"
#include "q2prox_text_echo.h"

/* The logo has to establish itself before anything else speaks. */
#define GSI_FIRST_DELAY     6.5f
/* Stop well before the accepted finale/tail so the climax belongs to the
 * Intro alone.  This and the opening pause are surrendered before a fixed-
 * clock scene is ever shortened. */
#define GSI_TAIL_MARGIN     3.0f
#define GSI_FIRST_DELAY_MIN 1.50f
#define GSI_HEADLINE_SCALE  2.55f
#define GSI_GREETING_MIN_SCALE 0.70f
#define GSI_GREETING_SCALE_STEP 0.15f

/* Observed work, not intent: every field below is written by the draw path
 * itself, so a report of "nothing drawn" always carries the reason. */
static gsi_diag_t gsi_diag;

void GSIntro_NoteMenuFrame(bool is_main, bool have_panel)
{
    gsi_diag.menu_frames++;
    if (is_main)    gsi_diag.main_frames++;
    if (have_panel) gsi_diag.panel_frames++;
}

void GSIntro_GetDiagnostics(gsi_diag_t *out)
{
    if (!out)
        return;
    *out = gsi_diag;
    gsi_diag.drew = 0;
}

static dli_intro_projection_t gsi_proj;
static bool                   gsi_proj_valid;
static unsigned               gsi_proj_generation = (unsigned)-1;
static unsigned               gsi_session_seed;

void GSIntro_Reset(void)
{
    /* Called whenever the Intro lifecycle restarts or a map/connect/demo
     * cancels it.  Dropping the cached projection is what makes a stale
     * generation structurally unable to survive into a new run. */
    memset(&gsi_proj, 0, sizeof(gsi_proj));
    gsi_proj_valid      = false;
    gsi_proj_generation = (unsigned)-1;
    gsi_session_seed    = 0;
}

static bool gsi_enabled(void)
{
    if (!cl_game_stats_auto || !cl_game_stats_auto->integer)
        return false;
    if (!cl_game_stats_intro || !cl_game_stats_intro->integer)
        return false;
    return true;
}

static bool gsi_setting(cvar_t *cv)
{
    /* The module registers every selector with default 1 before Intro runs;
     * fail open during isolated fixtures so defaults remain defaults. */
    return !cv || cv->integer != 0;
}

static bool gsi_moment_enabled(int moment)
{
    switch (moment) {
    case GSI_MOMENT_GREETING:     return gsi_setting(cl_game_stats_intro_greeting);
    case GSI_MOMENT_LAST_GAME:    return gsi_setting(cl_game_stats_intro_last_game);
    case GSI_MOMENT_MATCHES:      return gsi_setting(cl_game_stats_intro_matches);
    case GSI_MOMENT_RESULTS:      return gsi_setting(cl_game_stats_intro_results);
    case GSI_MOMENT_COMBAT:       return gsi_setting(cl_game_stats_intro_combat);
    case GSI_MOMENT_KILL_WEAPON:  return gsi_setting(cl_game_stats_intro_kill_weapon);
    case GSI_MOMENT_DEATH_WEAPON: return gsi_setting(cl_game_stats_intro_death_weapon);
    case GSI_MOMENT_PICKUPS:      return gsi_setting(cl_game_stats_intro_items);
    case GSI_MOMENT_MAP:          return gsi_setting(cl_game_stats_intro_map);
    case GSI_MOMENT_MOD:          return gsi_setting(cl_game_stats_intro_mod);
    case GSI_MOMENT_OPPONENT:     return gsi_setting(cl_game_stats_intro_opponent);
    default:                      return false;
    }
}

/* Deterministic sequencing from the accepted Intro session seed, so the
 * running order and anchors are stable within a run and identical at every
 * frame rate. */
static unsigned gsi_rand(unsigned *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state >> 8;
}

/* ---------------------------------------------------------------------------
 * Moments
 *
 * A moment is a curated personal fact.  Typography carries the hierarchy: the
 * number or the name is the subject, its meaning is a quiet caption.  Nothing
 * here is ever written as "label: value" — that competes with the menu instead
 * of enriching it.  A missing or zero fact produces no moment at all, which is
 * how "never a blank or zero scene" becomes structural.
 * ------------------------------------------------------------------------- */
typedef struct {
    char headline[64];
    char caption[192];
} gsi_moment_text_t;

/* When the last game was, in the viewer's own timezone and language.
 *
 * Deliberately not strftime: its month names follow the C locale, not the
 * player's chosen game language, and its output encoding is not the one the
 * menu font reads.  A date the player cannot read is worse than no date. */
static void gsi_format_date(int64_t when, bool ru, char *out, size_t out_size)
{
    out[0] = 0;
    if (when <= 0)
        return;

    struct tm lt;
    time_t tt = (time_t)when;
#ifdef _WIN32
    if (localtime_s(&lt, &tt))
        return;
#else
    if (!localtime_r(&tt, &lt))
        return;
#endif

    static const char *const months_ru[12] = {
        "января", "февраля", "марта", "апреля", "мая", "июня",
        "июля", "августа", "сентября", "октября", "ноября", "декабря"
    };
    static const char *const months_en[12] = {
        "January", "February", "March", "April", "May", "June",
        "July", "August", "September", "October", "November", "December"
    };
    int mon = Q_clip(lt.tm_mon, 0, 11);

    if (ru)
        Q_snprintf(out, out_size, "%d %s, %02d:%02d",
                   lt.tm_mday, months_ru[mon], lt.tm_hour, lt.tm_min);
    else
        Q_snprintf(out, out_size, "%d %s, %02d:%02d",
                   lt.tm_mday, months_en[mon], lt.tm_hour, lt.tm_min);
}

static int gsi_date_cmp(const struct tm *a, const struct tm *b)
{
    if (a->tm_year != b->tm_year)
        return a->tm_year < b->tm_year ? -1 : 1;
    if (a->tm_mon != b->tm_mon)
        return a->tm_mon < b->tm_mon ? -1 : 1;
    if (a->tm_mday != b->tm_mday)
        return a->tm_mday < b->tm_mday ? -1 : 1;
    return 0;
}

static int gsi_days_in_month(int year, int month)
{
    static const int days[12] = {
        31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
    };
    int n = days[Q_clip(month, 0, 11)];
    if (month == 1 && (year % 4 == 0) &&
        (year % 100 != 0 || year % 400 == 0))
        n++;
    return n;
}

static void gsi_add_months(const struct tm *start, int months, struct tm *out)
{
    int absolute = (start->tm_year + 1900) * 12 + start->tm_mon + months;
    int year = absolute / 12;
    int month = absolute % 12;
    *out = *start;
    out->tm_year = year - 1900;
    out->tm_mon = month;
    out->tm_mday = min(start->tm_mday, gsi_days_in_month(year, month));
    out->tm_hour = 12;
    out->tm_min = out->tm_sec = 0;
    out->tm_isdst = -1;
    (void)mktime(out);
}

static const char *gsi_ru_form(int n, const char *one, const char *few,
                               const char *many)
{
    int n100 = n % 100;
    int n10 = n % 10;
    if (n10 == 1 && n100 != 11)
        return one;
    if (n10 >= 2 && n10 <= 4 && (n100 < 12 || n100 > 14))
        return few;
    return many;
}

static void gsi_span_add(char *out, size_t out_size, int n,
                         const char *unit)
{
    size_t used = strlen(out);
    if (used >= out_size)
        return;
    Q_snprintf(out + used, out_size - used, "%s%d %s",
               used ? " " : "", n, unit);
}

static bool gsi_format_period(int64_t start_when, int64_t end_when, bool ru,
                              char *out, size_t out_size)
{
    struct tm start, end;
    time_t st = (time_t)start_when;
    time_t et = (time_t)end_when;
    out[0] = 0;
    if (start_when <= 0 || end_when <= 0 || end_when < start_when)
        return false;
#ifdef _WIN32
    if (localtime_s(&start, &st) || localtime_s(&end, &et))
        return false;
#else
    if (!localtime_r(&st, &start) || !localtime_r(&et, &end))
        return false;
#endif
    if (gsi_date_cmp(&start, &end) > 0)
        return false;

    int total_months = (end.tm_year - start.tm_year) * 12 +
                       end.tm_mon - start.tm_mon;
    struct tm cursor;
    gsi_add_months(&start, total_months, &cursor);
    while (total_months > 0 && gsi_date_cmp(&cursor, &end) > 0) {
        total_months--;
        gsi_add_months(&start, total_months, &cursor);
    }

    int days = 0;
    while (gsi_date_cmp(&cursor, &end) < 0 && days < 32) {
        cursor.tm_mday++;
        cursor.tm_isdst = -1;
        (void)mktime(&cursor);
        days++;
    }
    if (gsi_date_cmp(&cursor, &end) != 0)
        return false;

    const int years = total_months / 12;
    const int months = total_months % 12;
    char span[112] = { 0 };
    if (years > 0)
        gsi_span_add(span, sizeof(span), years,
                     ru ? gsi_ru_form(years, "год", "года", "лет")
                        : (years == 1 ? "year" : "years"));
    if (months > 0)
        gsi_span_add(span, sizeof(span), months,
                     ru ? gsi_ru_form(months, "месяц", "месяца", "месяцев")
                        : (months == 1 ? "month" : "months"));
    if (days > 0 || (!years && !months))
        gsi_span_add(span, sizeof(span), days,
                     ru ? gsi_ru_form(days, "день", "дня", "дней")
                        : (days == 1 ? "day" : "days"));

    static const char *const months_ru[12] = {
        "января", "февраля", "марта", "апреля", "мая", "июня",
        "июля", "августа", "сентября", "октября", "ноября", "декабря"
    };
    static const char *const months_en[12] = {
        "January", "February", "March", "April", "May", "June",
        "July", "August", "September", "October", "November", "December"
    };
    char since[64];
    int mon = Q_clip(start.tm_mon, 0, 11);
    Q_snprintf(since, sizeof(since), "%d %s %d", start.tm_mday,
               ru ? months_ru[mon] : months_en[mon], start.tm_year + 1900);
    Q_snprintf(out, out_size, ru ? "статистика за %s, с %s"
                                 : "statistics for %s, since %s",
               span, since);
    return true;
}

/* Server/demo facts deliberately retain the original English configstring so
 * aggregation remains stable across UI languages.  Localization belongs only
 * at this presentation boundary.  Russian names match the accepted live item
 * timer menu; an unknown mod item is preserved byte-for-byte. */
static const char *gsi_pickup_label(const char *name, bool ru)
{
    static const struct {
        const char *english;
        const char *russian;
    } labels[] = {
        { "Mega Health",       "Мега" },
        { "Quad Damage",       "Квад" },
        { "Quad",              "Квад" },
        { "Invulnerability",   "Пента" },
        { "Adrenaline",        "Адреналин" },
        { "Power Shield",      "Пауэр-щит" },
        { "Power Screen",      "Силовой экран" },
        { "Body Armor",        "Красная броня" },
        { "Red Armor",         "Красная броня" },
        { "Combat Armor",      "Жёлтая броня" },
        { "Yellow Armor",      "Жёлтая броня" },
        { "Jacket Armor",      "Зелёная броня" },
        { "Green Armor",       "Зелёная броня" },
        { "Ancient Head",      "Древняя голова" },
        { "Silencer",          "Глушитель" },
        { "Rebreather",        "Акваланг" },
        { "Environment Suit",  "Защитный костюм" },
        { "Bandolier",         "Патронташ" },
        { "Ammo Pack",         "Рюкзак" },
    };

    if (!name || !name[0] || !ru)
        return name;
    for (size_t i = 0; i < q_countof(labels); i++)
        if (!Q_stricmp(name, labels[i].english))
            return labels[i].russian;
    return name;
}

static bool gsi_moment_text(const dli_intro_projection_t *p, int moment,
                            int pickup_index, gsi_moment_text_t *out)
{
    /* Use the same locale authority that selects the RU/EN Intro music pool.
     * A manual menu-language override must switch the captions and item names
     * with the Intro, independently of the console language. */
    const bool ru = CL_MenuRussianDisplayEnabled();
    out->headline[0] = 0;
    out->caption[0] = 0;

    switch (moment) {
    case GSI_MOMENT_GREETING: {
        /* Speak to the person, by the name they actually play under. */
        const char *who = p->player_name[0] ? p->player_name : NULL;
        if (!who)
            return false;
        Q_strlcpy(out->headline, who, sizeof(out->headline));
        if (!gsi_format_period(p->first_match_date, p->period_end_date, ru,
                               out->caption, sizeof(out->caption)))
            Q_strlcpy(out->caption, ru ? "твоя статистика игры"
                                       : "your game statistics",
                      sizeof(out->caption));
        return true;
    }

    case GSI_MOMENT_LAST_GAME: {
        if (p->last_match_date <= 0)
            return false;
        gsi_format_date(p->last_match_date, ru, out->headline,
                        sizeof(out->headline));
        if (!out->headline[0])
            return false;
        Q_strlcpy(out->caption, ru ? "последняя игра" : "last game",
                  sizeof(out->caption));
        return true;
    }

    case GSI_MOMENT_MATCHES:
        if (p->matches <= 0)
            return false;
        Q_snprintf(out->headline, sizeof(out->headline), "%d", p->matches);
        Q_strlcpy(out->caption, ru ? "сыгранных матчей" : "matches played",
                  sizeof(out->caption));
        return true;

    case GSI_MOMENT_RESULTS:
        /* A win/loss moment with nothing in it is noise.  When no result could
         * be established the moment simply does not exist. */
        if (p->wins <= 0 && p->losses <= 0 && p->draws <= 0)
            return false;
        Q_snprintf(out->headline, sizeof(out->headline), "%d", p->wins);
        if (p->draws > 0)
            Q_snprintf(out->caption, sizeof(out->caption),
                       ru ? "побед, %d поражений, %d ничьих"
                          : "wins, %d losses, %d draws",
                       p->losses, p->draws);
        else
            Q_snprintf(out->caption, sizeof(out->caption),
                       ru ? "побед, %d поражений" : "wins, %d losses",
                       p->losses);
        return true;

    case GSI_MOMENT_COMBAT:
        if (p->frags <= 0 && p->deaths <= 0)
            return false;
        Q_snprintf(out->headline, sizeof(out->headline), "%d", p->frags);
        Q_snprintf(out->caption, sizeof(out->caption),
                   ru ? "фрагов, %d смертей" : "frags, %d deaths",
                   p->deaths);
        return true;

    case GSI_MOMENT_KILL_WEAPON:
        if (p->favorite_kill_weapon <= DLI_WEAPON_UNKNOWN ||
            p->favorite_kill_weapon_count <= 0)
            return false;
        Q_strlcpy(out->headline,
                  DLI_WeaponLabel(p->favorite_kill_weapon, ru),
                  sizeof(out->headline));
        Q_snprintf(out->caption, sizeof(out->caption),
                   ru ? "любимое оружие — %d убийств"
                      : "favorite weapon — %d kills",
                   p->favorite_kill_weapon_count);
        return true;

    case GSI_MOMENT_DEATH_WEAPON:
        if (p->deadliest_weapon <= DLI_WEAPON_UNKNOWN ||
            p->deadliest_weapon_count <= 0)
            return false;
        Q_strlcpy(out->headline,
                  DLI_WeaponLabel(p->deadliest_weapon, ru),
                  sizeof(out->headline));
        Q_snprintf(out->caption, sizeof(out->caption),
                   ru ? "чаще всего убивало тебя — %d раз"
                      : "killed you most often — %d times",
                   p->deadliest_weapon_count);
        return true;

    case GSI_MOMENT_PICKUPS:
        if (p->pickups_total <= 0 || p->num_pickup_highlights <= 0)
            return false;
        if (pickup_index < 0 || pickup_index >= p->num_pickup_highlights)
            return false;
        const dli_pickup_stat_t *item = &p->pickup_highlights[pickup_index];
        Q_strlcpy(out->headline, gsi_pickup_label(item->name, ru),
                  sizeof(out->headline));
        Q_snprintf(out->caption, sizeof(out->caption),
                   ru ? "%d %s"
                      : "%d %s",
                   item->count,
                   ru ? gsi_ru_form(item->count, "подбор", "подбора", "подборов")
                      : (item->count == 1 ? "pickup" : "pickups"));
        return true;

    case GSI_MOMENT_MAP:
        if (!p->favorite_map[0])
            return false;
        Q_strlcpy(out->headline, p->favorite_map, sizeof(out->headline));
        Q_strlcpy(out->caption, ru ? "чаще всего" : "played most",
                  sizeof(out->caption));
        return true;

    case GSI_MOMENT_MOD:
        if (!p->favorite_mod[0])
            return false;
        Q_strlcpy(out->headline, p->favorite_mod, sizeof(out->headline));
        Q_strlcpy(out->caption, ru ? "любимый мод" : "favorite mod",
                  sizeof(out->caption));
        return true;

    case GSI_MOMENT_OPPONENT:
        if (!p->common_opponent[0])
            return false;
        Q_strlcpy(out->headline, p->common_opponent, sizeof(out->headline));
        Q_strlcpy(out->caption, ru ? "частый соперник" : "frequent opponent",
                  sizeof(out->caption));
        return true;

    default:
        return false;
    }
}

static unsigned gsi_moment_tint(int moment)
{
    switch (moment) {
    case GSI_MOMENT_GREETING:  return 0xBDEBFFu; /* open sky */
    case GSI_MOMENT_LAST_GAME: return 0xD8C7FFu; /* memory / violet */
    case GSI_MOMENT_MATCHES:   return 0x77D9FFu; /* electric cyan */
    case GSI_MOMENT_RESULTS:   return 0xFFD27Au; /* earned gold */
    case GSI_MOMENT_COMBAT:    return 0xFF978Cu; /* warm impact */
    case GSI_MOMENT_KILL_WEAPON:return 0xB8FF6Au; /* charged lime */
    case GSI_MOMENT_DEATH_WEAPON:return 0xFF5A9Du; /* danger magenta */
    case GSI_MOMENT_PICKUPS:   return 0x56FFE0u; /* item energy */
    case GSI_MOMENT_MAP:       return 0x88E6AEu; /* terrain green */
    case GSI_MOMENT_MOD:       return 0xC59CFFu; /* authored violet */
    case GSI_MOMENT_OPPONENT:  return 0x78E2D9u; /* cool teal */
    default:                   return 0xEEF8FFu;
    }
}

static unsigned gsi_caption_tint(unsigned rgb)
{
    const unsigned r = ((rgb >> 16) & 255u) * 3u / 5u;
    const unsigned g = ((rgb >> 8)  & 255u) * 3u / 5u;
    const unsigned b = ( rgb        & 255u) * 3u / 5u;
    return (r << 16) | (g << 8) | b;
}

/* ---------------------------------------------------------------------------
 * Schedule
 *
 * Available moments are collected in a fixed order, then permuted from the
 * session seed — a moment can therefore never repeat inside one Intro.  The
 * sequence starts late.  Music length may change only the launch CADENCE;
 * every echo keeps the same materialize/hold/dissolve clock on every track.
 * ------------------------------------------------------------------------- */
typedef struct {
    int   moment[GSI_MAX_ECHOES];
    int   pickup_index[GSI_MAX_ECHOES];
    float start[GSI_MAX_ECHOES];
    int   count;
    q2px_echo_timing_t timing;
} gsi_schedule_t;

static void gsi_build_schedule(const dli_intro_projection_t *proj,
                               unsigned session_seed, float total, float tail,
                               gsi_schedule_t *out)
{
    memset(out, 0, sizeof(*out));
    /* This clock is cinematic law, not a scheduling suggestion.  Never scale
     * any phase to make a short piece fit: start the scenes more frequently. */
    out->timing.materialize = ECHO_PACE_MATERIALIZE;
    out->timing.hold        = ECHO_PACE_HOLD;
    out->timing.dissolve    = ECHO_PACE_DISSOLVE;
    Q2PX_TextEcho_ClampTiming(&out->timing);

    if (!proj || proj->matches <= 0 || total <= 0.0f)
        return;

    /* The opening is DIRECTED, not drawn from a hat: greet the player, tell
     * them when they last played, and only then start quoting numbers.  A
     * greeting that sometimes arrives third is not a greeting. */
    int pool[GSI_MAX_ECHOES];
    int pool_pickup[GSI_MAX_ECHOES];
    int pool_n = 0;
    int fixed_n = 0;
    for (int m = 0; m < GSI_MOMENT_FIRST_SHUFFLED; m++) {
        gsi_moment_text_t txt;
        if (gsi_moment_enabled(m) && gsi_moment_text(proj, m, -1, &txt)) {
            pool[pool_n] = m;
            pool_pickup[pool_n++] = -1;
        }
    }
    fixed_n = pool_n;
    for (int m = GSI_MOMENT_FIRST_SHUFFLED; m < GSI_MOMENT_COUNT; m++) {
        if (!gsi_moment_enabled(m))
            continue;
        if (m == GSI_MOMENT_PICKUPS) {
            for (int pi = 0; pi < proj->num_pickup_highlights &&
                 pool_n < GSI_MAX_ECHOES; pi++) {
                gsi_moment_text_t txt;
                if (!gsi_moment_text(proj, m, pi, &txt))
                    continue;
                pool[pool_n] = m;
                pool_pickup[pool_n++] = pi;
            }
        } else {
            gsi_moment_text_t txt;
            if (gsi_moment_text(proj, m, -1, &txt)) {
                pool[pool_n] = m;
                pool_pickup[pool_n++] = -1;
            }
        }
    }
    if (!pool_n)
        return;

    unsigned rnd = session_seed ? session_seed : 1u;
    for (int i = pool_n - 1; i > fixed_n; i--) {
        int j = fixed_n + (int)(gsi_rand(&rnd) %
                                (unsigned)(i - fixed_n + 1));
        int tmp = pool[i]; pool[i] = pool[j]; pool[j] = tmp;
        tmp = pool_pickup[i]; pool_pickup[i] = pool_pickup[j];
        pool_pickup[j] = tmp;
    }

    /* EVERY moment is shown.  A short piece changes only how often a new scene
     * begins; it never accelerates the scene's own clock. */
    const int want = min(pool_n, GSI_MAX_ECHOES);

    /* Place the first and last complete fixed-duration scenes, then distribute
     * every other start between them.  This is the only quantity music length
     * controls. */
    float margin = min(GSI_TAIL_MARGIN, total * 0.08f);
    float delay  = min(GSI_FIRST_DELAY, total * 0.25f);
    const float duration = Q2PX_TextEcho_Duration(&out->timing);
    float latest_start = total - tail - margin - duration;

    /* On a short piece, give up silence around the sequence — never time inside
     * an echo. */
    if (latest_start < delay) {
        margin = 0.0f;
        delay = min(delay, GSI_FIRST_DELAY_MIN);
        latest_start = total - tail - duration;
    }
    if (latest_start < 0.0f)
        return;                     /* not even one complete scene can fit */
    delay = min(delay, latest_start);
    const float cadence = want > 1
        ? (latest_start - delay) / (float)(want - 1) : 0.0f;

    /* Long music breathes between starts; short music overlaps whole, smooth
     * scenes.  Neither path changes a scene's local time. */
    for (int i = 0; i < want; i++) {
        out->moment[out->count] = pool[i];
        out->pickup_index[out->count] = pool_pickup[i];
        out->start[out->count] = delay + cadence * (float)i;
        out->count++;
    }
}

int GSIntro_ScheduleCount(const dli_intro_projection_t *proj,
                          unsigned session_seed, float total, float tail)
{
    gsi_schedule_t s;
    gsi_build_schedule(proj, session_seed, total, tail, &s);
    return s.count;
}

bool GSIntro_ScheduleWindow(const dli_intro_projection_t *proj,
                            unsigned session_seed, float total, float tail,
                            int index, float *start, float *end, int *moment)
{
    gsi_schedule_t s;
    gsi_build_schedule(proj, session_seed, total, tail, &s);
    if (index < 0 || index >= s.count)
        return false;
    if (start)  *start = s.start[index];
    if (end)    *end = s.start[index] + Q2PX_TextEcho_Duration(&s.timing);
    if (moment) *moment = s.moment[index];
    return true;
}

/* ---------------------------------------------------------------------------
 * Anchors
 *
 * A small validated set beside the central composition.  The seed picks the
 * ORDER of candidates; it never invents a position.  Every candidate is then
 * proven against the panel, the logo, the status band and the safe area, and a
 * moment with no valid anchor is simply not shown — the answer is fewer
 * echoes, never a fallback to the screen edge.
 * ------------------------------------------------------------------------- */
#define GSI_ANCHOR_COUNT    8

static bool gsi_anchor_point(const gsi_layout_t *l, int anchor,
                             int *x, int *y, int *align)
{
    const int gap = max(l->width / 40, 8);
    switch (anchor) {
    case 0:                                     /* left of the panel, high */
        *x = l->panel_x - gap;
        *y = l->panel_y + (int)(l->panel_h * 0.08f);
        *align = UI_RIGHT;
        return l->panel_x > gap * 2;
    case 1:                                     /* right of the panel, high */
        *x = l->panel_x + l->panel_w + gap;
        *y = l->panel_y + (int)(l->panel_h * 0.08f);
        *align = UI_LEFT;
        return l->panel_x + l->panel_w + gap * 2 < l->width;
    case 2:                                     /* left of the panel, upper-mid */
        *x = l->panel_x - gap;
        *y = l->panel_y + (int)(l->panel_h * 0.26f);
        *align = UI_RIGHT;
        return l->panel_x > gap * 2;
    case 3:                                     /* right of the panel, upper-mid */
        *x = l->panel_x + l->panel_w + gap;
        *y = l->panel_y + (int)(l->panel_h * 0.26f);
        *align = UI_LEFT;
        return l->panel_x + l->panel_w + gap * 2 < l->width;
    case 4:                                     /* left of the panel, lower-mid */
        *x = l->panel_x - gap;
        *y = l->panel_y + (int)(l->panel_h * 0.44f);
        *align = UI_RIGHT;
        return l->panel_x > gap * 2;
    case 5:                                     /* right of the panel, lower-mid */
        *x = l->panel_x + l->panel_w + gap;
        *y = l->panel_y + (int)(l->panel_h * 0.44f);
        *align = UI_LEFT;
        return l->panel_x + l->panel_w + gap * 2 < l->width;
    case 6:                                     /* left of the panel, low */
        *x = l->panel_x - gap;
        *y = l->panel_y + (int)(l->panel_h * 0.62f);
        *align = UI_RIGHT;
        return l->panel_x > gap * 2;
    default:                                    /* right of the panel, low */
        *x = l->panel_x + l->panel_w + gap;
        *y = l->panel_y + (int)(l->panel_h * 0.62f);
        *align = UI_LEFT;
        return l->panel_x + l->panel_w + gap * 2 < l->width;
    }
}

static bool gsi_rects_overlap(const q2px_echo_bound_t *b,
                              float x, float y, float w, float h)
{
    if (w <= 0.0f || h <= 0.0f)
        return false;
    return !(b->x + b->w <= x || b->x >= x + w ||
             b->y + b->h <= y || b->y >= y + h);
}

static bool gsi_bound_valid(const gsi_layout_t *l, const q2px_echo_bound_t *b)
{
    /* Safe area, expressed as a fraction of the canvas so 4:3, 16:9, 16:10,
     * ultrawide and 4K all get a proportionate margin. */
    const float sx = (float)l->width * 0.035f;
    const float sy = (float)l->height * 0.045f;
    if (b->x < sx || b->y < sy ||
        b->x + b->w > (float)l->width - sx ||
        b->y + b->h > (float)l->height - sy)
        return false;

    if (gsi_rects_overlap(b, (float)l->panel_x - 4.0f, (float)l->panel_y - 4.0f,
                          (float)l->panel_w + 8.0f, (float)l->panel_h + 8.0f))
        return false;
    if (gsi_rects_overlap(b, (float)l->logo_x - 6.0f, (float)l->logo_y - 6.0f,
                          (float)l->logo_w + 12.0f, (float)l->logo_h + 12.0f))
        return false;
    if (l->status_y > 0 &&
        gsi_rects_overlap(b, 0.0f, (float)l->status_y,
                          (float)l->width, (float)(l->height - l->status_y)))
        return false;
    return true;
}

/* Fill a scene for echo `index` and prove its anchor.  Returns false when the
 * moment has no valid placement in this layout. */
static bool gsi_make_scene(const gsi_layout_t *l, const gsi_schedule_t *sched,
                           const dli_intro_projection_t *proj,
                           unsigned session_seed, int index,
                           gsi_moment_text_t *txt, q2px_echo_scene_t *scene,
                           int *anchor_out)
{
    if (index < 0 || index >= sched->count)
        return false;
    /* Per-echo deterministic stream, independent of how many echoes ran
     * before it, so one moment's placement cannot shift another's. */
    unsigned rnd = (session_seed ? session_seed : 1u) +
                   (unsigned)(index + 1) * 2654435761u;
    const unsigned h = gsi_rand(&rnd);
    if (!gsi_moment_text(proj, sched->moment[index],
                         sched->pickup_index[index], txt))
        return false;

    memset(scene, 0, sizeof(*scene));
    scene->headline = txt->headline;
    scene->caption  = txt->caption;
    scene->timing   = sched->timing;
    scene->headline_scale = GSI_HEADLINE_SCALE;
    scene->seed = h;
    scene->headline_rgb = gsi_moment_tint(sched->moment[index]);
    scene->caption_rgb = gsi_caption_tint(scene->headline_rgb);

    const float ang = (float)(h & 255u) * (6.2831853f / 256.0f);
    scene->dir_x = cosf(ang);
    scene->dir_y = sinf(ang);

    /* Music may start scenes more frequently, but it must never make one
     * scene jump into another's lane.  A single session permutation followed
     * by the scene index gives adjacent live scenes distinct authored lanes;
     * the scan remains only a layout-validation fallback. */
    unsigned lane_rnd = session_seed ? session_seed : 1u;
    const int lane_base = (int)(gsi_rand(&lane_rnd) % GSI_ANCHOR_COUNT);
    const int first = (lane_base + index) % GSI_ANCHOR_COUNT;
    const bool fit_greeting = sched->moment[index] == GSI_MOMENT_GREETING;
    for (;;) {
        for (int k = 0; k < GSI_ANCHOR_COUNT; k++) {
            int a = (first + k) % GSI_ANCHOR_COUNT;
            int x, y, align;
            if (!gsi_anchor_point(l, a, &x, &y, &align))
                continue;
            scene->anchor_x = x;
            scene->anchor_y = y;
            scene->align = align;

            q2px_echo_bound_t b;
            if (!Q2PX_TextEcho_MaxBound(scene, &b))
                continue;
            if (!gsi_bound_valid(l, &b))
                continue;
            if (anchor_out)
                *anchor_out = a;
            return true;
        }

        /* The greeting is the only headline whose width is controlled by
         * userinfo.  A legal long nickname must scale to the available lane,
         * never make the whole greeting disappear.  Other facts retain their
         * authored 2.55 scale exactly. */
        if (!fit_greeting ||
            scene->headline_scale <= GSI_GREETING_MIN_SCALE + 0.001f)
            break;
        scene->headline_scale = max(GSI_GREETING_MIN_SCALE,
            scene->headline_scale - GSI_GREETING_SCALE_STEP);
    }
    return false;
}

int GSIntro_SampleTimeline(const gsi_layout_t *layout,
                           const dli_intro_projection_t *proj,
                           unsigned session_seed, float total, float tail,
                           float t, gsi_echo_sample_t *out, int max_out)
{
    if (!layout || !proj || !out || max_out <= 0)
        return 0;

    gsi_schedule_t sched;
    gsi_build_schedule(proj, session_seed, total, tail, &sched);

    int live = 0;
    for (int i = 0; i < sched.count && live < max_out; i++) {
        const float local = t - sched.start[i];
        q2px_echo_env_t env;
        gsi_moment_text_t txt;
        q2px_echo_scene_t scene;
        int anchor = -1;

        if (!gsi_make_scene(layout, &sched, proj, session_seed, i,
                            &txt, &scene, &anchor))
            continue;
        if (!Q2PX_TextEcho_Envelope(&scene.timing, local, scene.seed, &env))
            continue;

        scene.seconds = local;
        q2px_echo_bound_t b;
        if (!Q2PX_TextEcho_BoundAt(&scene, &env, &b))
            continue;

        memset(&out[live], 0, sizeof(out[live]));
        out[live].moment   = sched.moment[i];
        out[live].anchor   = anchor;
        out[live].readable = env.readable;
        out[live].x = b.x; out[live].y = b.y;
        out[live].w = b.w; out[live].h = b.h;
        out[live].alpha  = env.alpha;
        out[live].scale  = env.scale;
        out[live].spread = env.spread;
        out[live].glow   = env.glow;
        out[live].spark  = env.spark;
        out[live].crawl  = env.crawl;
        out[live].trail  = env.trail;
        out[live].burn   = env.burn;
        out[live].screen_light = env.screen_light;
        out[live].arrival_variant = env.arrival_variant;
        out[live].exit_variant = env.exit_variant;
        out[live].effect_variant = env.effect_variant;
        Q2PX_TextEcho_AnimatedColors(&scene, &out[live].tint_rgb, NULL);
        Q_strlcpy(out[live].headline, txt.headline,
                  sizeof(out[live].headline));
        Q_strlcpy(out[live].caption, txt.caption,
                  sizeof(out[live].caption));
        live++;
    }
    return live;
}

void GSIntro_DrawEchoes(const gsi_layout_t *layout)
{
    if (!layout)
        return;

    gsi_diag.seen = true;
    gsi_diag.layout = *layout;
    gsi_diag.scheduled = 0;
    gsi_diag.anchor_rejects = 0;

    if (!gsi_enabled()) {
        gsi_diag.why = GSI_WHY_DISABLED;
        return;
    }

    /* The Intro master stays authoritative: no Intro means no echoes. */
    startup_intro_presentation_t pres;
    if (!CL_StartupIntro_GetPresentation(&pres)) {
        gsi_diag.why = GSI_WHY_NO_INTRO;
        GSIntro_Reset();
        return;
    }

    if (gsi_session_seed && pres.session_seed &&
        gsi_session_seed != pres.session_seed)
        GSIntro_Reset();        /* a replayed Intro starts from nothing */
    gsi_session_seed = pres.session_seed;

    /* An O(1) copy of a value the module prepared on the main thread.  This is
     * the guarantee, not an optimisation: the draw path can never grow into a
     * corpus scan, a sort, an allocation or a worker lock. */
    gsi_proj_valid      = DLI_GetIntroProjection(&gsi_proj);
    gsi_proj_generation = gsi_proj.generation;

    /* No qualifying personal match: show NOTHING.  Not `0 games`, not another
     * player's numbers, not the overall session count. */
    gsi_diag.matches = gsi_proj.matches;
    if (!gsi_proj_valid || gsi_proj.matches <= 0) {
        gsi_diag.why = GSI_WHY_NO_PROJECTION;
        return;
    }

    const float total = (float)pres.duration_seconds;
    const float tail  = (float)pres.tail_seconds;
    gsi_diag.visual_seconds = (float)pres.visual_seconds;
    gsi_diag.duration_seconds = total;
    gsi_diag.tail_seconds = tail;
    if (total <= 0.0f) {
        gsi_diag.why = GSI_WHY_NO_INTRO;
        return;
    }

    const float gain = Q_clipf(pres.presentation_gain, 0.0f, 1.0f);
    if (gain <= 0.01f) {
        gsi_diag.why = GSI_WHY_NO_GAIN;
        return;
    }

    gsi_schedule_t sched;
    gsi_build_schedule(&gsi_proj, pres.session_seed, total, tail, &sched);
    gsi_diag.scheduled = sched.count;
    if (!sched.count) {
        gsi_diag.why = GSI_WHY_EMPTY_SCHEDULE;
        return;
    }
    gsi_diag.why = GSI_WHY_BETWEEN_ECHOES;

    const float t = (float)pres.visual_seconds;
    for (int i = 0; i < sched.count; i++) {
        const float local = t - sched.start[i];
        if (local < 0.0f || local >= Q2PX_TextEcho_Duration(&sched.timing))
            continue;

        gsi_moment_text_t txt;
        q2px_echo_scene_t scene;
        if (!gsi_make_scene(layout, &sched, &gsi_proj, pres.session_seed, i,
                            &txt, &scene, NULL)) {
            gsi_diag.why = GSI_WHY_NO_VALID_ANCHOR;
            gsi_diag.anchor_rejects++;
            continue;
        }
        scene.seconds = local;
        scene.presentation_gain = gain;
        gsi_diag.why = GSI_WHY_DREW;
        gsi_diag.drew++;
        Q2PX_TextEcho_Draw(&scene);
        /* Fixed-clock scenes overlap on short music by starting more often.
         * Draw every live lane: hiding all but one would reveal a later scene
         * halfway through its own clock and look like a time jump. */
    }
}
