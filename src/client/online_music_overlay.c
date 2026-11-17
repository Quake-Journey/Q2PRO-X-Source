/*
Copyright (C) 2026 Q2PRO-X

online_music_overlay.c — Q2PRO-X online music overlay (TZ 2026-06-12), phase M2.

M2a (this slice): the overlay window + now-playing block, demo_browser-style.
Opens via music_online_open/toggle, draws the current track (artist/title/styles/
state/time) read from the M1 stream core, closes via Esc.  Search field, results
list, genre chips, queue/seek controls land in M2b/M2c.  Mouse drag/resize is
added next; M2a is keyboard-driven so it is visible/testable immediately.

Text uses the shared Iskra interface font (IFaceFont_DrawStringSized) so RU+EN
track metadata renders correctly.
*/

#include "menu_colors.h"
#include "client.h"
#include "online_music.h"
#include "health_ambient.h"
#include "interface_font.h"
#include "ui/ui.h"
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>

extern cvar_t *cl_music_online_enable;
extern cvar_t *cl_music_online_volume;     // music-only level (NOT global s_volume)
extern cvar_t *cl_music_online_autoplay;          // §9: auto-start on launch
extern cvar_t *cl_music_online_autopause_game;    // §9: pause while a map is active
extern cvar_t *cl_music_online_resume_after_game; // §9: resume on return to menu
// demo-player online-music profile (only the master/autoplay/pause flags are read
// directly here; the rest go through the OnlineMusic_Eff* accessors)
extern cvar_t *cl_demoplayer_music_online_enable;
extern cvar_t *cl_demoplayer_music_online_autoplay;
extern cvar_t *cl_demoplayer_music_online_pause_with_demo;
extern cvar_t *cl_music_online_overlay_alpha;
extern cvar_t *cl_music_online_overlay_scale;
extern cvar_t *cl_music_online_overlay_x;
extern cvar_t *cl_music_online_overlay_y;
extern cvar_t *cl_music_online_overlay_w;
extern cvar_t *cl_music_online_overlay_h;
extern cvar_t *cl_music_online_overlay_show_styles;
extern cvar_t *cl_music_online_base_url;
extern cvar_t *cl_music_online_queue_mode;
extern cvar_t *cl_music_online_end_mode;
extern cvar_t *cl_music_online_lucky_continuous;
extern cvar_t *cl_music_online_lucky_scope;
extern cvar_t *cl_music_online_preferred_genres;
extern cvar_t *cl_music_online_genre_mode;
extern cvar_t *cl_music_online_console_status;

#define OM_CONSOLE (cl_music_online_console_status && cl_music_online_console_status->integer)

#define OMO_UNSET           INT_MIN
#define OMO_DEF_W           460
#define OMO_DEF_H           300

static bool om_is_ru(void);                                 // fwd (localization)
static const char *om_tr(const char *en, const char *ru);  // fwd (localization)

static bool om_visible;
static int  om_hud_w, om_hud_h;     // last hud extents (set in Draw)

// ---- M2b: search field (UTF-8) + async search/resolve jobs + results -----
#define OM_SEARCH_MAX   128
static char  om_search[OM_SEARCH_MAX];  // UTF-8: ASCII via CharEvent, RU via TextEvent
static int   om_search_len;
static int   om_search_cursor;          // byte offset of the edit caret
static bool  om_search_focused = true;

static online_music_list_t om_results;  // displayed results (main thread)
static int   om_sel = -1;               // selected row
static int   om_scroll;                 // first visible row
static char  om_status[160];

typedef enum { OM_JOB_NONE, OM_JOB_SEARCH, OM_JOB_RESOLVE, OM_JOB_LISTING, OM_JOB_GENRES } om_job_t;
static pthread_t     om_job_thread;
static bool          om_job_running;
static atomic_int    om_job_done;
static atomic_int    om_job_ok;
static om_job_t      om_job_type;
/* A decoder stop cannot cancel a PROMODJ worker safely.  Instead every
 * in-flight job has a main-thread serial.  Stop marks the current serial
 * stale, and the completion path discards it before it can call PlayTrack.
 * A musical preset is stop+play, so one replacement URL may wait behind that
 * stale worker without blocking the frame or being rejected as busy. */
static unsigned      om_job_serial;
static unsigned      om_job_discard_serial;
static bool          om_play_after_cancel_pending;
static char          om_play_after_cancel_url[512];
static char          om_job_base[512];
static char          om_job_query[512];        // search text OR ;-separated genre slugs
static char          om_job_url[512];
static online_music_list_t   om_job_results;   // worker staging (search/listing)
static online_music_track_t  om_job_track;     // worker staging (resolve)
static online_music_list_t   om_job_one;       // worker scratch (per-genre listing)
static online_music_genres_t om_job_genres;    // worker staging (genre list)
static online_music_genres_t om_genres;        // applied genre list (main thread)

/* A separate one-slot worker for musical-preset URL validation.  Keeping it
 * independent means an open music browser/search cannot steal or overwrite a
 * preset-save request, and validation never starts playback. */
static pthread_t  om_validate_thread;
static bool       om_validate_running;
static atomic_int om_validate_done;
static atomic_int om_validate_ok;
static unsigned   om_validate_ticket;
static char       om_validate_url[512];

static void *om_validate_worker(void *arg)
{
    (void)arg;
    online_music_track_t track;
    const bool ok = OnlineMusic_PromodjResolveTrack(om_validate_url, &track) &&
                    track.stream_url[0];
    atomic_store(&om_validate_ok, ok ? 1 : 0);
    atomic_store(&om_validate_done, 1);
    return NULL;
}

static void om_validate_reap(void)
{
    if (!om_validate_running || !atomic_load(&om_validate_done))
        return;
    pthread_join(om_validate_thread, NULL);
    om_validate_running = false;
}

unsigned OnlineMusic_ValidateTrackUrlAsync(const char *page_url)
{
    om_validate_reap();
    if (om_validate_running || !page_url || !page_url[0] ||
        !OnlineMusic_UrlAllowed(page_url) ||
        !OnlineMusic_HostIsPromodj(page_url))
        return 0;

    Q_strlcpy(om_validate_url, page_url, sizeof(om_validate_url));
    atomic_store(&om_validate_done, 0);
    atomic_store(&om_validate_ok, 0);
    if (pthread_create(&om_validate_thread, NULL, om_validate_worker, NULL))
        return 0;
    om_validate_running = true;
    if (++om_validate_ticket == 0)
        ++om_validate_ticket;
    return om_validate_ticket;
}

int OnlineMusic_PollTrackUrlValidation(unsigned ticket)
{
    if (!ticket || ticket != om_validate_ticket)
        return -1;
    if (om_validate_running && !atomic_load(&om_validate_done))
        return 0;
    om_validate_reap();
    return atomic_load(&om_validate_ok) ? 1 : -1;
}

// queue/lucky state needed by the async-job tick below (defined here so the
// tick can pick+play a lucky track as soon as a search/listing/genre job lands)
static bool om_lucky_active;        // continuous "lucky" loop is engaged
/* Consecutive tracks that would not open.  Bounded so a dead listing cannot
 * turn into an endless walk. */
static int  om_resolve_failures;
#define OM_RESOLVE_MAX_SKIPS 4
static bool om_lucky_pending;       // async lucky: pick+play once the pool arrives
static void om_play_index_track(int idx);   // fwd
static int  om_play_index = -1;     // index in om_results currently playing

// working set of selected genres (chips edit this; menu edits the saved cvar
// cl_music_online_preferred_genres; "Restore" pulls the saved set back in).
static char om_active_genres[512];
static bool om_active_init;
static char om_active_saved[512];
static cvar_t *om_active_profile;
static int om_active_mode;
static void om_active_sync(void)
{
    cvar_t *pg = OnlineMusic_EffPreferredGenres();   // normal or demo profile
    Q_strlcpy(om_active_genres, pg ? pg->string : "", sizeof(om_active_genres));
    Q_strlcpy(om_active_saved, om_active_genres, sizeof(om_active_saved));
    om_active_profile = pg;
    om_active_init = true;
}

/* Autoplay runs before the overlay is opened. The working chips must already
 * reflect the effective profile; never reuse a pool from another selection.
 * Preserve chip edits while the saved setting/profile itself is unchanged. */
static void om_active_ensure(void)
{
    cvar_t *pg = OnlineMusic_EffPreferredGenres();
    cvar_t *gm = OnlineMusic_EffGenreMode();
    int mode = gm ? gm->integer : 0;
    bool changed = !om_active_init || pg != om_active_profile ||
                   strcmp(om_active_saved, pg ? pg->string : "");
    if (!changed && mode == om_active_mode)
        return;
    if (changed)
        om_active_sync();
    om_active_mode = mode;
    /* Retire asynchronous selections too, but leave explicitly requested URLs
     * (including musical AVFX presets) under their existing lifecycle owner. */
    if (om_job_running && (om_job_type == OM_JOB_LISTING ||
        om_job_type == OM_JOB_SEARCH ||
        (om_job_type == OM_JOB_RESOLVE && om_play_index >= 0)))
        om_job_discard_serial = om_job_serial;
    om_lucky_pending = false;
    om_results.count = 0;
    om_sel = om_play_index = -1;
    om_scroll = 0;
}

// multi-genre chips (constraint #7): selected slugs live in
// cl_music_online_preferred_genres (";"-separated); chips are drawn from it.
#define OM_MAX_CHIPS 16
static int  om_chip_n;
static int  om_chip_x[OM_MAX_CHIPS], om_chip_y[OM_MAX_CHIPS];
static int  om_chip_w[OM_MAX_CHIPS], om_chip_h[OM_MAX_CHIPS];
static char om_chip_slug[OM_MAX_CHIPS][64];

// runs on the worker thread — only touches its own inputs/staging + the
// provider parser (thread-safe: libcurl easy + malloc + fixed structs).
static void *om_job_worker(void *arg)
{
    (void)arg;
    bool ok = false;
    if (om_job_type == OM_JOB_SEARCH) {
        ok = OnlineMusic_PromodjSearch(om_job_base, om_job_query, &om_job_results);
    } else if (om_job_type == OM_JOB_RESOLVE) {
        ok = OnlineMusic_PromodjResolveTrack(om_job_url, &om_job_track);
    } else if (om_job_type == OM_JOB_GENRES) {
        ok = OnlineMusic_PromodjFetchGenres(om_job_base, &om_job_genres);
    } else if (om_job_type == OM_JOB_LISTING) {
        om_job_results.count = 0;
        if (!om_job_query[0]) {
            ok = OnlineMusic_PromodjFetchListing(om_job_base, "", &om_job_results);
        } else {
            // combine each selected genre's listing, dedup by canonical page URL
            char tmp[512];
            Q_strlcpy(tmp, om_job_query, sizeof(tmp));
            char *save = NULL;
            for (char *slug = strtok_r(tmp, ";", &save); slug; slug = strtok_r(NULL, ";", &save)) {
                while (*slug == ' ')
                    slug++;
                if (!*slug)
                    continue;
                if (!OnlineMusic_PromodjFetchListing(om_job_base, slug, &om_job_one))
                    continue;
                for (int i = 0; i < om_job_one.count && om_job_results.count < ONLINE_MUSIC_MAX_TRACKS; i++) {
                    const char *url = om_job_one.tracks[i].page_url;
                    bool dup = false;
                    for (int j = 0; j < om_job_results.count; j++)
                        if (!strcmp(om_job_results.tracks[j].page_url, url)) { dup = true; break; }
                    if (!dup)
                        om_job_results.tracks[om_job_results.count++] = om_job_one.tracks[i];
                }
            }
            ok = om_job_results.count > 0;
        }
    }
    atomic_store(&om_job_ok, ok ? 1 : 0);
    atomic_store(&om_job_done, 1);
    return NULL;
}

// start one async job (ignored while one is in flight — keeps the UI thread
// non-blocking; no join-on-start).
static bool om_start_job(om_job_t type, const char *arg)
{
    if (type==OM_JOB_RESOLVE && HealthAmbient_InhibitOnline() && !OnlineMusic_ExplicitPlaybackActive()) return false;
    if (om_job_running) {
        Q_strlcpy(om_status, om_tr("busy, wait...", "занято, подождите..."), sizeof(om_status));
        return false;
    }
    cvar_t *burl = OnlineMusic_EffBaseUrl();
    const char *base = (burl && burl->string[0]) ? burl->string : ONLINE_MUSIC_DEFAULT_BASE;
    Q_strlcpy(om_job_base, base, sizeof(om_job_base));
    om_job_type = type;
    if (type == OM_JOB_SEARCH || type == OM_JOB_LISTING) {
        Q_strlcpy(om_job_query, arg, sizeof(om_job_query));
        if (!om_lucky_pending)   // don't clobber the "finding a random track" notice
            Q_strlcpy(om_status,
                      type == OM_JOB_SEARCH ? om_tr("Searching...", "Поиск...")
                                            : om_tr("Loading...", "Загрузка..."),
                      sizeof(om_status));
    } else {
        Q_strlcpy(om_job_url, arg, sizeof(om_job_url));
        Q_strlcpy(om_status,
                  type == OM_JOB_GENRES ? om_tr("Loading genres...", "Загрузка жанров...")
                                        : om_tr("Resolving...", "Открываю трек..."),
                  sizeof(om_status));
    }
    atomic_store(&om_job_done, 0);
    atomic_store(&om_job_ok, 0);
    if (++om_job_serial == 0)
        ++om_job_serial;
    if (pthread_create(&om_job_thread, NULL, om_job_worker, NULL)) {
        Q_strlcpy(om_status, "job start failed", sizeof(om_status));
        return false;
    }
    om_job_running = true;
    return true;
}

static void om_allow_explicit_playback(void);

bool OnlineMusic_PlayUrlAsync(const char *page_url)
{
    if (!page_url || !page_url[0])
        return false;
    if (!OnlineMusic_UrlAllowed(page_url) || !OnlineMusic_HostIsPromodj(page_url)) {
        if (OM_CONSOLE)
            Com_Printf("usage: music_online_play <promodj track-page URL>  (or no arg to resume)\n");
        return false;
    }

    om_lucky_active = false;
    om_lucky_pending = false;
    om_play_index = -1;

    if (om_job_running && om_job_serial == om_job_discard_serial) {
        Q_strlcpy(om_play_after_cancel_url, page_url,
                  sizeof(om_play_after_cancel_url));
        om_play_after_cancel_pending = true;
        om_allow_explicit_playback();
        Q_strlcpy(om_status,
                  om_tr("Waiting for the previous request to close...",
                        "Закрываю предыдущий запрос..."),
                  sizeof(om_status));
        return true;
    }

    if (!om_start_job(OM_JOB_RESOLVE, page_url)) {
        if (OM_CONSOLE)
            Com_Printf("online music: busy, track request ignored\n");
        return false;
    }
    om_allow_explicit_playback();
    return true;
}

// poll the async job from the main thread (called from Draw); applies results
// or starts playback once the worker has finished.
static void om_overlay_tick(void)
{
    if (!om_job_running || !atomic_load(&om_job_done))
        return;
    const unsigned finished_serial = om_job_serial;
    pthread_join(om_job_thread, NULL);
    om_job_running = false;
    if (finished_serial == om_job_discard_serial) {
        om_job_type = OM_JOB_NONE;
        if (om_play_after_cancel_pending) {
            char replacement[sizeof(om_play_after_cancel_url)];
            Q_strlcpy(replacement, om_play_after_cancel_url,
                      sizeof(replacement));
            om_play_after_cancel_pending = false;
            om_play_after_cancel_url[0] = '\0';
            // Already accepted explicit URL: retry work, not user intent. The
            // already accepted selection retains playback ownership.
            om_start_job(OM_JOB_RESOLVE, replacement);
        }
        return;
    }
    bool ok = atomic_load(&om_job_ok) != 0;
    if (HealthAmbient_InhibitOnline() && !OnlineMusic_ExplicitPlaybackActive()) {
        om_lucky_pending = false;
        if (om_job_type==OM_JOB_RESOLVE) { om_job_type=OM_JOB_NONE; return; }
    }
    if (om_job_type == OM_JOB_SEARCH || om_job_type == OM_JOB_LISTING) {
        if (ok) {
            om_results = om_job_results;
            om_sel = om_results.count > 0 ? 0 : -1;
            om_scroll = 0;
            om_search_focused = (om_results.count == 0);
            Q_snprintf(om_status, sizeof(om_status), "%d result%s",
                       om_results.count, om_results.count == 1 ? "" : "s");
            if (om_lucky_pending && om_results.count > 0) {
                om_play_index_track(rand() % om_results.count);   // lucky: play one now
            } else if (om_job_type == OM_JOB_SEARCH && om_results.count > 0) {
                cvar_t *apr = OnlineMusic_EffAutoplayResults();   // auto-play first result
                if (apr && apr->integer)
                    om_play_index_track(0);
            }
            om_lucky_pending = false;
        } else {
            om_lucky_pending = false;
            om_results.count = 0;
            om_sel = om_play_index = -1;
            om_scroll = 0;
            Q_strlcpy(om_status, om_tr("no results", "ничего не найдено"), sizeof(om_status));
        }
    } else if (om_job_type == OM_JOB_GENRES) {
        if (ok) {
            om_genres = om_job_genres;
            Q_snprintf(om_status, sizeof(om_status), "%d genres", om_genres.count);
            if (om_lucky_pending && om_genres.count > 0)
                om_start_job(OM_JOB_LISTING,                       // lucky random-genre: list it next
                             om_genres.items[rand() % om_genres.count].slug);
            else
                om_lucky_pending = false;
        } else {
            om_lucky_pending = false;
            Q_strlcpy(om_status, om_tr("genre list failed", "не удалось получить жанры"), sizeof(om_status));
        }
    } else if (om_job_type == OM_JOB_RESOLVE) {
        if (ok && om_job_track.stream_url[0]) {
            om_resolve_failures = 0;
            OnlineMusic_PlayTrack(&om_job_track);
            Q_strlcpy(om_status, om_tr("playing", "играет"), sizeof(om_status));
        } else {
            /* Say WHICH url would not open.  Without this the only evidence a
             * report can carry is the word "ошибка". */
            if (OM_CONSOLE)
                Com_Printf("[online_music] could not open %s\n", om_job_url);
            /* And do not stand there pointing at it.  A track can simply be
             * gone - promodj answers a removed track with the author's page,
             * which is why the "open track page" link led him there.  Move on,
             * but bounded, so a listing full of dead links cannot spin. */
            if (!OnlineMusic_ExplicitPlaybackActive() &&
                ++om_resolve_failures <= OM_RESOLVE_MAX_SKIPS &&
                om_play_index >= 0 && om_results.count > 1) {
                Q_strlcpy(om_status,
                          om_tr("track unavailable - trying another",
                                "трек недоступен — беру следующий"),
                          sizeof(om_status));
                int next_idx = om_play_index + 1;
                if (next_idx >= om_results.count)
                    next_idx = 0;
                om_play_index_track(next_idx);
            } else {
                om_resolve_failures = 0;
                Q_strlcpy(om_status, om_tr("resolve failed", "не удалось открыть трек"), sizeof(om_status));
                if (OnlineMusic_StreamState()!=2 && OnlineMusic_StreamState()!=3)
                    OnlineMusic_ReleaseExplicitPlayback();
            }
        }
    }
    if (!om_job_running)        // a lucky chain may have started a new job — keep its type
        om_job_type = OM_JOB_NONE;
}

static int om_u8_prev(const char *s, int pos)
{
    if (pos <= 0) return 0;
    pos--;
    while (pos > 0 && ((uint8_t)s[pos] & 0xC0) == 0x80) pos--;
    return pos;
}
static int om_u8_next(const char *s, int pos, int len)
{
    if (pos >= len) return len;
    pos++;
    while (pos < len && ((uint8_t)s[pos] & 0xC0) == 0x80) pos++;
    return pos;
}
static int om_glyphs(const char *s)
{
    int n = 0;
    for (const char *p = s; *p; p++)
        if (((uint8_t)*p & 0xC0) != 0x80) n++;
    return n;
}
static int om_glyphs_upto(const char *s, int bytepos)
{
    int n = 0;
    for (int i = 0; i < bytepos && s[i]; i++)
        if (((uint8_t)s[i] & 0xC0) != 0x80) n++;
    return n;
}
static void om_search_clampcur(void)
{
    if (om_search_cursor < 0) om_search_cursor = 0;
    if (om_search_cursor > om_search_len) om_search_cursor = om_search_len;
}
static void om_search_insert(const char *s)   // insert UTF-8 chunk at the caret
{
    int n = (int)strlen(s);
    if (n <= 0 || om_search_len + n >= OM_SEARCH_MAX - 1)
        return;
    om_search_clampcur();
    memmove(om_search + om_search_cursor + n, om_search + om_search_cursor,
            om_search_len - om_search_cursor + 1);
    memcpy(om_search + om_search_cursor, s, n);
    om_search_len += n;
    om_search_cursor += n;
}
static void om_search_backspace(void)         // delete the codepoint before the caret
{
    om_search_clampcur();
    if (om_search_cursor <= 0)
        return;
    int p = om_u8_prev(om_search, om_search_cursor);
    memmove(om_search + p, om_search + om_search_cursor, om_search_len - om_search_cursor + 1);
    om_search_len -= (om_search_cursor - p);
    om_search_cursor = p;
}
static void om_search_del(void)               // delete the codepoint at the caret
{
    om_search_clampcur();
    if (om_search_cursor >= om_search_len)
        return;
    int nx = om_u8_next(om_search, om_search_cursor, om_search_len);
    memmove(om_search + om_search_cursor, om_search + nx, om_search_len - nx + 1);
    om_search_len -= (nx - om_search_cursor);
}

// ---- M2c: playlist queue / auto-advance / lucky --------------------------
static int  om_last_state;        // ENDED-edge detection
// (om_lucky_active / om_lucky_pending declared up top, before om_overlay_tick)

// ---- M2c: mouse / drag / resize / hit-test rects (stored each Draw) -------
#define OMO_MIN_W  220
#define OMO_MIN_H  140
static int  om_mouse_px, om_mouse_py;
static bool om_dragging, om_resizing;
static int  om_drag_mx, om_drag_my, om_drag_wx, om_drag_wy;
static int  om_rsz_mx, om_rsz_my, om_rsz_w, om_rsz_h;
static int  om_r_win_x, om_r_win_y, om_r_win_w, om_r_win_h, om_r_header_h, om_r_grip;
static int  om_r_close_x, om_r_close_y, om_r_close_w, om_r_close_h;
static int  om_r_gear_x, om_r_gear_y, om_r_gear_w, om_r_gear_h;
static int  om_r_search_x, om_r_search_y, om_r_search_w, om_r_search_h;
static int  om_r_search_textx, om_r_search_fw;   // search text origin + glyph width (cursor hit-test)
static int  om_r_list_x, om_r_list_y, om_r_list_w, om_r_row_h, om_r_rows;
// results-list scrollbar (cvar-browser style): track + draggable thumb
static int  om_r_sb_x, om_r_sb_y, om_r_sb_w, om_r_sb_h;
static int  om_r_sb_thumb_y, om_r_sb_thumb_h;
static bool om_sb_dragging;
static int  om_sb_drag_off;       // cursor offset inside the thumb when grabbed
static bool om_scroll_follow;     // keep selection visible (set by keyboard nav only)
#define OMO_SCROLLBAR_W 10
static int  om_r_bar_x, om_r_bar_y, om_r_bar_w, om_r_bar_h, om_r_bar_dur;  // seek bar
static int  om_r_vol_x, om_r_vol_y, om_r_vol_w, om_r_vol_h;                // volume slider
static bool om_vol_dragging;
static int  om_r_page_x, om_r_page_y, om_r_page_w, om_r_page_h;            // track-page link
static int  om_r_en_x, om_r_en_y, om_r_en_w, om_r_en_h;                    // En button
static int  om_r_ru_x, om_r_ru_y, om_r_ru_w, om_r_ru_h;                    // Ru button
// transport buttons: <<30 <10 play/pause stop 10>> 30>>
static int  om_r_tb_x[6], om_r_tb_y, om_r_tb_w, om_r_tb_h, om_r_tb_n;
// genre options: restore + use-genres checkbox
static int  om_r_grestore_x, om_r_grestore_y, om_r_grestore_w, om_r_grestore_h;
static int  om_r_guse_x, om_r_guse_y, om_r_guse_w, om_r_guse_h;
static int  om_r_lucky_x, om_r_lucky_y, om_r_lucky_w, om_r_lucky_h;   // "I'm feeling lucky"

static void om_play_index_track(int idx)
{
    if (idx < 0 || idx >= om_results.count)
        return;
    om_play_index = idx;
    om_sel = idx;
    om_start_job(OM_JOB_RESOLVE, om_results.tracks[idx].page_url);
}

static int om_next_index(void)
{
    cvar_t *qmc = OnlineMusic_EffQueueMode();
    cvar_t *emc = OnlineMusic_EffEndMode();
    cvar_t *rndc = OnlineMusic_EffRandom();
    int qmode = qmc ? qmc->integer : 0;
    int emode = emc ? emc->integer : 0;
    bool random = rndc && rndc->integer;     // shuffle next track
    if (om_results.count <= 0)
        return -1;
    if (emode == 2)                          // repeat one
        return om_play_index;
    if (qmode == 1 || random) {              // roulette OR random mode
        if (om_results.count == 1)
            return 0;
        int idx = om_play_index;
        for (int g = 0; g < 20 && idx == om_play_index; g++)
            idx = rand() % om_results.count;
        return idx;
    }
    int n = om_play_index + 1;               // sequential
    if (n < om_results.count)
        return n;
    return (emode == 1) ? 0 : -1;            // repeat all / stop
}

static void om_lucky_pick(void)
{
    om_active_ensure();
    if (om_job_running)
        return;
    om_lucky_active = true;
    /* HF1 round 5 qualification fixture (G2): the pick resolves at once to the
     * local file; everything after the pick is the ordinary playback path. */
    if (OnlineMusic_FixtureFile()) {
        online_music_track_t t;
        memset(&t, 0, sizeof(t));
        Q_strlcpy(t.provider, "promodj", sizeof(t.provider));
        Q_strlcpy(t.title, "HF1 fixture track", sizeof(t.title));
        Q_strlcpy(t.stream_url, "fixture", sizeof(t.stream_url));
        OnlineMusic_PlayTrack(&t);
        Q_strlcpy(om_status, om_tr("playing", "играет"), sizeof(om_status));
        return;
    }
    cvar_t *lsc = OnlineMusic_EffLuckyScope();
    int scope = lsc ? lsc->integer : 0;
    if (scope == 0 && om_results.count > 0) {        // current pool ready -> pick now
        om_play_index_track(rand() % om_results.count);
        return;
    }
    om_lucky_pending = true;
    Q_strlcpy(om_status, om_tr("Finding a random track...", "Ищу случайный трек..."), sizeof(om_status));
    if (scope == 1) {                                // random genre
        if (om_genres.count > 0)
            om_start_job(OM_JOB_LISTING, om_genres.items[rand() % om_genres.count].slug);
        else
            om_start_job(OM_JOB_GENRES, "");         // fetch genres first; tick continues
    } else if (scope == 2) {                          // all music
        om_start_job(OM_JOB_LISTING, "");
    } else {                                          // scope 0 with empty pool
        cvar_t *gmc = OnlineMusic_EffGenreMode();
        int gm = gmc ? gmc->integer : 0;
        om_start_job(OM_JOB_LISTING, gm != 0 ? om_active_genres : "");
    }
}

// per-frame, main thread (CL_Frame): poll async job + auto-advance on track end.
// TZ §9: autopause online music while a map/game session is active, resume on
// return to the menu/disconnected. Tracks om_auto_paused so a USER-paused stream
// is never auto-resumed. Default-off => zero work (no state transitions).
/* Visible in music_online_info: autoplay has not fired yet because the startup
 * Intro is still playing.  "Autoplay did nothing" and "autoplay is waiting its
 * turn" are different states and looked identical from the menu. */
static bool om_autoplay_waiting_for_intro;
/* The one-shot was given up because something was already being loaded or
 * connected to, rather than because it played. */
static bool om_autoplay_spent_on_load;

bool OnlineMusic_AutoplayWaitingForIntro(void)
{
    return om_autoplay_waiting_for_intro;
}

bool OnlineMusic_AutoplaySpentOnLoad(void)
{
    return om_autoplay_spent_on_load;
}

// The two autopause latches sit at file scope because the map-load fade can now
// take the pause during the LOAD (OnlineMusic_ConsumeMapLoadFade below) rather
// than on the first active frame.  Both writers must see the same latch, or the
// return to the menu would not resume what the load paused.
static bool om_ambient_paused;
static bool om_explicit_playback;       // explicit URL/preset owns playback until Stop
static bool om_auto_paused;            // normal-profile game autopause reason
static bool om_autopause_pending;      // waiting for the map-load ramp to finish
static bool om_was_game_active;
static bool om_autoplay_done;           // normal one-shot autoplay latch
static bool om_demo_auto_paused;        // demo pause-with-demo reason
static bool om_was_demo;
static bool om_demo_autoplay_done;      // demo one-shot autoplay latch (per session)
/* Regression-only state injection.  Negative means the production stream;
 * the fixture uses loading -> playing without network or decoder work. */
static int om_fixture_stream_state = -1;

static int om_autopause_stream_state(void)
{
    return om_fixture_stream_state >= 0 ? om_fixture_stream_state
                                        : OnlineMusic_StreamState();
}

static void om_autopause_stream_pause(bool paused)
{
    if (om_fixture_stream_state >= 0) {
        om_fixture_stream_state = paused ? 3 : 2;
        return;
    }
    OnlineMusic_StreamPause(paused);
}

bool OnlineMusic_ExplicitPlaybackActive(void)
{
    return om_explicit_playback;
}

static void om_allow_explicit_playback(void)
{
    // Musical presets explicitly select their track and take priority over
    // automatic startup/game/demo policies, without rewriting preferences.
    om_ambient_paused = false;
    om_explicit_playback = true;
    om_autoplay_done = true;
    om_demo_autoplay_done = true;
    om_auto_paused = false;
    om_demo_auto_paused = false;
    om_autopause_pending = false;
    S_Q2PX_MapLoadFadeReset();
}

void OnlineMusic_ReleaseExplicitPlayback(void) { om_explicit_playback=false; }

void OnlineMusic_ClaimExplicitPlayback(void) { om_allow_explicit_playback(); }

void OnlineMusic_StopAll(void)
{
    /* Never join here: Stop is used while a preset transaction runs on the
     * main thread, and a network timeout must not turn preset loading into a
     * stall.  The worker completes normally, but its serial is dead. */
    if (om_job_running)
        om_job_discard_serial = om_job_serial;
    om_play_after_cancel_pending = false;
    om_play_after_cancel_url[0] = '\0';

    om_lucky_active = false;
    om_lucky_pending = false;
    om_play_index = -1;
    om_resolve_failures = 0;
    om_last_state = 0;

    /* An explicit Stop means "stay stopped" for this session.  In particular,
     * a not-yet-fired autoplay shot must not resurrect music one frame after an
     * ordinary AVFX preset stopped it.  Explicit Play/Lucky still works. */
    om_autoplay_done = true;
    om_demo_autoplay_done = true;
    om_autoplay_waiting_for_intro = false;
    om_autoplay_spent_on_load = false;
    om_auto_paused = false;
    om_ambient_paused = false;
    om_explicit_playback = false;
    om_demo_auto_paused = false;
    om_autopause_pending = false;

    OnlineMusic_StreamStop();
    Q_strlcpy(om_status, om_tr("stopped", "остановлено"), sizeof(om_status));
}

static void om_update_autopause(void)
{
    if (HealthAmbient_InhibitOnline() && !OnlineMusic_ExplicitPlaybackActive()) {
        if (!HA_MusicMixing() && S_Q2PX_MapLoadFadeActive()) {
            if (S_Q2PX_MapLoadFadeDone() && S_Q2PX_MapLoadFadeGain() <= 0.0f) {
                if (om_autopause_stream_state()==2) {
                    om_autopause_stream_pause(true); om_ambient_paused=true;
                }
                S_Q2PX_MapLoadFadeReset();
            }
            return;
        }
        if (HA_OnlineSilent() && om_autopause_stream_state()==2) {
            om_autopause_stream_pause(true); om_ambient_paused=true;
        }
        return;
    }
    if (om_ambient_paused) {
        bool game = cls.state > ca_disconnected;
        bool allow = game ? !(cl_music_online_autopause_game && cl_music_online_autopause_game->integer) :
            (cl_music_online_resume_after_game && cl_music_online_resume_after_game->integer);
        if (allow && om_autopause_stream_state()==3) om_autopause_stream_pause(false);
        else if (game) { om_auto_paused=true; om_was_game_active=true; }
        om_ambient_paused=false;
    }
    bool demo_playing = OnlineMusic_DemoPlaying();
    /* Use the same session predicate in every policy branch. Demo visual
     * settings can enable the normal player after ca_active was reached with
     * it disabled. Recording that demo as a game manufactured a menu-return
     * edge on the next frame and cancelled the still-running intro fade. */
    bool game_active = (cls.state == ca_active) && !OnlineMusic_DemoProfileActive();
    if (om_explicit_playback) {
        om_was_game_active = game_active;
        om_was_demo = demo_playing;
        return; // only explicit transport/another selection may control this track
    }

    // demo-session edges: reset the demo autoplay latch + clear demo pause reason
    if (demo_playing && !om_was_demo) {
        om_demo_autoplay_done = false;
    } else if (!demo_playing && om_was_demo) {
        om_demo_auto_paused = false;
        om_demo_autoplay_done = false;
    }

    // ---- DEMO online-music profile (separate from the normal game profile) ----
    if (OnlineMusic_DemoProfileActive()) {
        // edge-driven one-shot autoplay for this demo session (opt-in)
        if (!om_demo_autoplay_done && !CL_StartupIntro_HoldsMusic() &&
            cl_demoplayer_music_online_autoplay && cl_demoplayer_music_online_autoplay->integer) {
            om_demo_autoplay_done = true;
            int s = om_autopause_stream_state();
            if (s == 0 || s == 4 || s == 5)
                om_lucky_pick();        // uses the effective (demo) profile
        }
        // pause-with-demo: follow the demo pause state only (not SP/menu pause)
        if (cl_demoplayer_music_online_pause_with_demo &&
            cl_demoplayer_music_online_pause_with_demo->integer) {
            bool dpaused = OnlineMusic_DemoPaused();
            if (dpaused && om_autopause_stream_state() == 2 /*playing*/) {
                om_autopause_stream_pause(true);
                om_demo_auto_paused = true;
            } else if (!dpaused && om_demo_auto_paused &&
                       om_autopause_stream_state() == 3 /*paused*/) {
                om_autopause_stream_pause(false);
                om_demo_auto_paused = false;   // never auto-resume user-paused
            }
        }
        om_was_demo = demo_playing;
        om_was_game_active = game_active;
        return;                         // demo profile does not use normal autopause
    }
    om_demo_auto_paused = false;        // demo profile not active -> drop its reason

    // ---- NORMAL game profile (also demos without their own music profile) ----
    if (!cl_music_online_enable || !cl_music_online_enable->integer) {
        /* A profile switch can disable autoplay while the previous profile's
         * stream is still alive. Skip starting work, not the game pause policy. */
        goto skip_autoplay;
    }

    /* An explicit startup demo is not an idle menu. While it is opening (or
     * after a filename error), ca_disconnected alone must not start the normal
     * online player. A later deliberate menu visit may still use autoplay;
     * the separate demo profile and explicit Play have already been handled. */
    if (!om_autoplay_done && Com_CheckParm("+demo") && !(cls.key_dest & KEY_MENU))
        goto skip_autoplay;

    // one-shot autoplay on the first eligible frame at the menu (opt-in; default 0)
    //
    // The startup Intro comes FIRST and is never talked over.  The latch is
    // deliberately not taken while it plays: the first eligible frame at the
    // menu is the frame the Intro starts on, so latching there both started a
    // track over the Intro and spent the one shot, and turning the Intro off
    // was the only way to hear autoplay properly.  Waiting costs nothing - the
    // moment the Intro ends this fires on the next frame.
    /* HF1 round 5: also while the Intro waits for the 32-bit helper to start
     * (CL_StartupIntro_HoldsMusic) - the first frames with 32-bit sound. */
    if (!om_autoplay_done && CL_StartupIntro_HoldsMusic()) {
        om_autoplay_waiting_for_intro = true;
        goto skip_autoplay;
    }
    om_autoplay_waiting_for_intro = false;

    /* A map is loading, or already loaded, or we are connected to something.
     * The shot is spent WITHOUT playing: an autoplay that starts because a map
     * load happened to end the Intro is exactly the "с какого хуя запустилась
     * онлайн музыка" he reported.  `!game_active` was not enough - during a
     * load `cls.state` is only `ca_loading`, which that test read as "at the
     * menu". */
    if (!om_autoplay_done && cls.state > ca_disconnected) {
        /* POSTPONED, not spent.  Spending it here meant that loading a map
         * before the music ever played killed autoplay for the rest of the
         * session - he disconnected back to the menu and nothing started,
         * which is worse than the bug it was meant to fix.  The shot is simply
         * not taken while anything is loaded or connected; it waits for a real
         * idle menu. */
        om_autoplay_spent_on_load = true;
        goto skip_autoplay;
    }
    om_autoplay_spent_on_load = false;

    if (!om_autoplay_done && !game_active && !demo_playing &&
        cl_music_online_autoplay && cl_music_online_autoplay->integer) {
        om_autoplay_done = true;
        int s = om_autopause_stream_state();
        if (s == 0 /*stopped*/ || s == 4 /*ended*/ || s == 5 /*error*/)
            om_lucky_pick();            // auto-find + play a track
    }
skip_autoplay:

    if (game_active && !om_was_game_active) {
        // entered an active map: auto-pause if currently playing
        if (cl_music_online_autopause_game && cl_music_online_autopause_game->integer &&
            om_autopause_stream_state() == 2 /*playing*/) {
            /* ...but not until the map-load ramp has taken it to silence.
             * Pausing on the first in-game frame is the hard cut he asked to
             * be rid of; the flag is held so this is retried each frame. */
            if (S_Q2PX_MapLoadFadeGain() > 0.0f) {
                om_autopause_pending = true;
                if (Cvar_VariableInteger("s_q2px_fade_trace"))
                    Com_Printf("[FADE] autopause deferred, stream still playing at gain %.3f\n",
                               S_Q2PX_MapLoadFadeGain());
            } else {
                om_autopause_stream_pause(true);
                om_auto_paused = true;
                S_Q2PX_MapLoadFadeReset();
            }
        }
    } else if (game_active && om_autopause_pending) {
        /* Silent, OR there is no ramp to wait for.
         *
         * The ramp only starts if something was playing when the load began; a
         * track that finished loading DURING the load was never one of its
         * reasons, so nothing would ever take this gain to zero and the pause
         * stayed deferred for the whole match with the music still playing.
         * Seen in a load trace as "autopause deferred, stream still playing at
         * gain 1.000" followed by nothing. */
        if (S_Q2PX_MapLoadFadeGain() <= 0.0f || !S_Q2PX_MapLoadFadeActive()) {
            om_autopause_pending = false;
            if (Cvar_VariableInteger("s_q2px_fade_trace"))
                Com_Printf("[FADE] autopause taken after the ramp reached silence\n");
            if (om_autopause_stream_state() == 2 /*playing*/) {
                om_autopause_stream_pause(true);
                om_auto_paused = true;
            }
            S_Q2PX_MapLoadFadeReset();
        }
    } else if (game_active
               && cl_music_online_autopause_game
               && cl_music_online_autopause_game->integer
               && om_autopause_stream_state() == 2 /*playing*/) {
        /* The resolver/decoder may finish AFTER the ca_active entry edge.
         * Edge-only autopause then never saw a playing stream and the late
         * result became audible inside single player.  Autopause is a state
         * invariant for background playback while a game is active. A previous
         * auto-pause is a resume reason, not proof the current stream is paused.
         * Explicit
         * URL playback has already bypassed automatic policies above. */
        om_autopause_stream_pause(true);
        om_auto_paused = true;
        om_autopause_pending = false;
        S_Q2PX_MapLoadFadeReset();
    } else if (cls.state <= ca_disconnected && om_was_game_active) {
        om_autopause_pending = false;
        S_Q2PX_MapLoadFadeReset();   /* back at the menu: full volume again */
        // returned to the menu: resume ONLY if we auto-paused and it is still paused
        if (om_auto_paused && cl_music_online_enable && cl_music_online_enable->integer &&
            cl_music_online_resume_after_game &&
            cl_music_online_resume_after_game->integer &&
            om_autopause_stream_state() == 3 /*paused*/)
            om_autopause_stream_pause(false);
        om_auto_paused = false;         // never auto-resume user-paused music
    }
    om_was_game_active = game_active;
    om_was_demo = demo_playing;
}

static void om_sync_playback_status(int state)
{
    // The request-status line must agree with transport after autopause/resume.
    // Preserve search/error/progress messages, which carry different information.
    const char *playing = om_tr("playing", "играет");
    const char *paused = om_tr("paused", "пауза");
    if (state == 3 && !strcmp(om_status, playing))
        Q_strlcpy(om_status, paused, sizeof(om_status));
    else if (state == 2 && !strcmp(om_status, paused))
        Q_strlcpy(om_status, playing, sizeof(om_status));
}

void OnlineMusic_OverlayFrame(void)
{
    om_active_ensure();
    /* Consume a completed async resolve/decode first, then enforce the active
     * game invariant in the SAME frame; otherwise one audible frame leaks. */
    om_overlay_tick();
    om_update_autopause();
    int st = OnlineMusic_StreamState();
    om_sync_playback_status(st);
    if (st == 4 /* ended */ && om_last_state != 4 &&
        (!HealthAmbient_InhibitOnline() || OnlineMusic_ExplicitPlaybackActive())) {
        cvar_t *lcc = OnlineMusic_EffLuckyContinuous();
        if (om_lucky_active && (!lcc || lcc->integer)) {
            om_lucky_pick();
        } else if (om_play_index >= 0) {
            int nx = om_next_index();
            if (nx >= 0) {
                om_play_index_track(nx);
            } else {
                om_play_index = -1;
                Q_strlcpy(om_status, om_tr("playlist finished", "плейлист завершён"), sizeof(om_status));
            }
        } else {
            cvar_t *emc = OnlineMusic_EffEndMode();
            const online_music_track_t *t = OnlineMusic_CurrentTrack();
            if (emc && emc->integer == 2 && t && t->page_url[0]) {
                Q_strlcpy(om_status, om_tr("Repeating current track...", "Повторяю текущий трек..."), sizeof(om_status));
                om_start_job(OM_JOB_RESOLVE, t->page_url);
            }
        }
    }
    if (om_explicit_playback && (st==4 || st==5) && !om_job_running &&
        !om_play_after_cancel_pending) {
        om_explicit_playback=false;
        om_lucky_active=om_lucky_pending=false;
    }
    om_last_state = st;
}

// ---- small draw helpers --------------------------------------------------

static uint32_t omo_color(int r, int g, int b, int a)
{
    return MakeColor((uint8_t)Q_clip(r, 0, 255), (uint8_t)Q_clip(g, 0, 255),
                     (uint8_t)Q_clip(b, 0, 255), (uint8_t)Q_clip(a, 0, 255));
}

static void omo_text(int x, int y, const char *s, uint32_t color, int fw, int fh, int font_pic)
{
    if (!s || !*s)
        return;
    R_SetColor(color);
    IFaceFont_DrawStringSized(x, y, 0, strlen(s), s, fw, fh, font_pic);
    R_ClearColor();
    R_SetAlpha(1.0f);
}

static void omo_fmt_time(char *buf, size_t n, int ms)
{
    if (ms < 0)
        ms = 0;
    int t = ms / 1000;
    int h = t / 3600, m = (t % 3600) / 60, s = t % 60;
    if (h > 0)
        Q_snprintf(buf, n, "%d:%02d:%02d", h, m, s);
    else
        Q_snprintf(buf, n, "%02d:%02d", m, s);
}

static bool om_is_ru(void);   // fwd (defined with the localization helpers below)
static const char *omo_state_str(int st)
{
    bool ru = om_is_ru();
    switch (st) {
    case 1:  return ru ? "загрузка"  : "loading";
    case 2:  return ru ? "играет"    : "playing";
    case 3:  return ru ? "пауза"     : "paused";
    case 4:  return ru ? "завершено" : "ended";
    case 5:  return ru ? "ошибка"    : "error";
    default: return ru ? "стоп"      : "stopped";
    }
}

static bool om_pt_in(int x, int y, int rx, int ry, int rw, int rh)
{
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

static void om_get_hud_mouse(int *hx, int *hy)
{
    int cw = scr_present.width  > 0 ? scr_present.width  : r_config.width;
    int ch = scr_present.height > 0 ? scr_present.height : r_config.height;
    int cx, cy;
    SCR_WindowToContent(om_mouse_px, om_mouse_py, &cx, &cy);
    if (om_hud_w > 0 && cw > 0) {
        *hx = cx * om_hud_w / cw;
        *hy = cy * om_hud_h / ch;
    } else {
        *hx = cx;
        *hy = cy;
    }
}

static void om_set_int(cvar_t *v, int n)
{
    if (v)
        Cvar_SetValue(v, (float)n, FROM_CONSOLE);
}

static void om_set_volume_from_x(int mx)   // music-only volume from a slider click/drag
{
    cvar_t *vc = OnlineMusic_EffVolume();
    if (om_r_vol_w <= 0 || !vc)
        return;
    float v = (float)(mx - om_r_vol_x) / (float)om_r_vol_w;
    if (v < 0.0f) v = 0.0f;
    if (v > 1.0f) v = 1.0f;
    Cvar_SetValue(vc, v, FROM_CONSOLE);   // active profile (normal or demo)
}

// localization — follows the shared Russian-display flag like the cvar/demo
// browsers; EN/RU buttons in the header flip cl_console_utf8_ru.
extern bool CL_RussianDisplayEnabled(void);
static bool om_is_ru(void) { return CL_RussianDisplayEnabled(); }
static const char *om_tr(const char *en, const char *ru) { return om_is_ru() ? ru : en; }

// gear icon — pixel-identical to demo_browser/server-browser gear.
static void om_draw_gear(int x, int y, int w, int h, uint32_t color)
{
    int size = (w < h ? w : h) - 6;
    if (size < 7) size = (w < h ? w : h) - 2;
    if (size < 5) return;
    int gx = x + (w - size) / 2, gy = y + (h - size) / 2;
    int tooth = size / 5 < 1 ? 1 : size / 5;
    int core  = size / 3 < 2 ? 2 : size / 3;
    int ccx = gx + (size - core) / 2, ccy = gy + (size - core) / 2;
    R_DrawFill32(ccx, gy, core, tooth, color);
    R_DrawFill32(ccx, gy + size - tooth, core, tooth, color);
    R_DrawFill32(gx, ccy, tooth, core, color);
    R_DrawFill32(gx + size - tooth, ccy, tooth, core, color);
    R_DrawFill32(gx + tooth, gy + tooth, tooth, tooth, color);
    R_DrawFill32(gx + size - tooth * 2, gy + tooth, tooth, tooth, color);
    R_DrawFill32(gx + tooth, gy + size - tooth * 2, tooth, tooth, color);
    R_DrawFill32(gx + size - tooth * 2, gy + size - tooth * 2, tooth, tooth, color);
    R_DrawFill32(ccx, ccy, core, core, color);
}

// open the online-music settings menu and return to the overlay on back —
// same flow as the demo/server browser gear button.
static void om_open_settings_menu(void)
{
    om_visible = false;
    om_dragging = om_resizing = false;
    UI_OpenMenu(UIMENU_NONE);
    UI_SetCloseReturnCommand("music_online_open\n");
    Cbuf_AddText(&cmd_buffer, "pushmenu q2prox_online_music\n");
}

// ---- public overlay API --------------------------------------------------

bool OnlineMusic_OverlayIsActive(void)
{
    return om_visible;
}

static void omo_open(void)
{
    if (cl_music_online_enable && !cl_music_online_enable->integer)
        Cvar_Set("cl_music_online_enable", "1");
    om_active_ensure();
    // Take clean input ownership so the overlay behaves the same wherever it is
    // opened. Branch on the ENTRY key destination (not on intermediate state, or
    // the menu backdrop we open below would be torn right back down):
    //  - opened from a menu link (KEY_MENU) -> drop the menu (and the console if
    //    it was also up) so input goes straight to the overlay;
    //  - console up with no menu -> hide it, exactly like the cvar browser; keep
    //    a main-menu backdrop only when there is no game to render behind.
    int entry_dest = cls.key_dest;
    if (entry_dest & KEY_MENU) {
        UI_ForceMenuOff();
        if (entry_dest & KEY_CONSOLE)
            Con_Close(true);
    } else if (entry_dest & KEY_CONSOLE) {
        if (cls.state < ca_active)
            UI_OpenMenu(UIMENU_MAIN);   // backdrop; clears KEY_CONSOLE, sets KEY_MENU
        else
            Con_Close(true);            // in-game: just hide the console
    }
    om_visible = true;
    IN_Activate();   // re-evaluate the mouse grab NOW so the cursor works in-game
}

static void omo_close(void)
{
    om_visible    = false;
    om_dragging   = false;
    om_resizing   = false;
    om_sb_dragging = false;
    om_vol_dragging = false;
    IN_Activate();   // restore the game mouse grab
}

static void OnlineMusic_Open_f(void)   { omo_open(); }
static void OnlineMusic_Close_f(void)  { omo_close(); }
static void OnlineMusic_Toggle_f(void) { if (om_visible) omo_close(); else omo_open(); }

static void OnlineMusic_Search_f(void)
{
    if (Cmd_Argc() < 2) {
        if (OM_CONSOLE)
            Com_Printf("usage: music_online_search <query>\n");
        return;
    }
    omo_open();
    Q_strlcpy(om_search, Cmd_ArgsFrom(1), sizeof(om_search));
    om_search_len = (int)strlen(om_search);
    om_search_cursor = om_search_len;
    om_search_focused = true;
    om_start_job(OM_JOB_SEARCH, om_search);
}

static void OnlineMusic_PlayResults_f(void)
{
    om_allow_explicit_playback();
    if (om_results.count <= 0) {
        if (OM_CONSOLE)
            Com_Printf("no results — search first\n");
        return;
    }
    om_lucky_active = false;
    omo_open();
    cvar_t *qmc = OnlineMusic_EffQueueMode();
    int idx = (qmc && qmc->integer == 1) ? rand() % om_results.count : 0;
    om_play_index_track(idx);
}

static void OnlineMusic_Next_f(void)
{
    om_allow_explicit_playback();
    if (om_play_index < 0) {
        OnlineMusic_PlayResults_f();
        return;
    }
    int nx = om_next_index();
    if (nx >= 0)
        om_play_index_track(nx);
}

static void OnlineMusic_Prev_f(void)
{
    om_allow_explicit_playback();
    if (om_play_index > 0)
        om_play_index_track(om_play_index - 1);
}

static void OnlineMusic_Lucky_f(void)
{
    om_allow_explicit_playback();
    omo_open();
    om_lucky_pick();
}

static void OnlineMusic_Seek_f(void)
{
    if (Cmd_Argc() < 2) {
        if (OM_CONSOLE)
            Com_Printf("usage: music_online_seek <seconds>\n");
        return;
    }
    int s = atoi(Cmd_Argv(1));
    OnlineMusic_StreamSeekMs(s < 0 ? 0 : s * 1000);
}

static void om_open_track_page(void)
{
    const online_music_track_t *t = OnlineMusic_CurrentTrack();
    if (t && t->page_url[0] && OnlineMusic_HostIsPromodj(t->page_url))
        Sys_OpenURL(t->page_url);       // opens the PROMODJ page, never the stream/CDN url
    else if (OM_CONSOLE)
        Com_Printf("no current track page\n");
}

static void OnlineMusic_OpenPage_f(void) { om_open_track_page(); }

// toggle a genre slug in cl_music_online_preferred_genres (";"-separated)
static void om_genres_toggle(const char *slug)
{
    if (!slug || !*slug)
        return;
    om_active_ensure();
    char out[512] = "";
    char tmp[512];
    Q_strlcpy(tmp, om_active_genres, sizeof(tmp));
    bool found = false;
    char *save = NULL;
    for (char *s = strtok_r(tmp, ";", &save); s; s = strtok_r(NULL, ";", &save)) {
        while (*s == ' ')
            s++;
        if (!*s)
            continue;
        if (!Q_stricmp(s, slug)) { found = true; continue; }  // present -> remove
        if (out[0]) Q_strlcat(out, ";", sizeof(out));
        Q_strlcat(out, s, sizeof(out));
    }
    if (!found) {                                              // absent -> add
        if (out[0]) Q_strlcat(out, ";", sizeof(out));
        Q_strlcat(out, slug, sizeof(out));
    }
    Q_strlcpy(om_active_genres, out, sizeof(om_active_genres));   // working set, not the saved cvar
}

static void om_load_genres(void)
{
    omo_open();
    cvar_t *gmc = OnlineMusic_EffGenreMode();
    int gm = gmc ? gmc->integer : 0;
    om_start_job(OM_JOB_LISTING, gm != 0 ? om_active_genres : "");   // gm 0 = ignore genres (base)
}

static void OnlineMusic_Genre_f(void)
{
    if (Cmd_Argc() < 2) {
        if (OM_CONSOLE)
            Com_Printf("usage: music_online_genre <slug>  (toggles a preferred genre and loads)\n");
        return;
    }
    om_genres_toggle(Cmd_Argv(1));
    om_load_genres();
}

static void OnlineMusic_LoadGenres_f(void) { om_load_genres(); }
static void OnlineMusic_Genres_f(void) { omo_open(); om_start_job(OM_JOB_GENRES, ""); }

static void OnlineMusic_Refresh_f(void)
{
    omo_open();
    if (om_search_len > 0)
        om_start_job(OM_JOB_SEARCH, om_search);
    else
        om_load_genres();
}

void OnlineMusic_OverlayDraw(int hud_w, int hud_h, int font_pic)
{
    if (!om_visible)
        return;
    om_hud_w = hud_w;
    om_hud_h = hud_h;

    float scale = cl_music_online_overlay_scale ? cl_music_online_overlay_scale->value : 1.2f;
    scale = Q_clipf(scale, 0.5f, 4.0f);
    float alpha = cl_music_online_overlay_alpha ? cl_music_online_overlay_alpha->value : 0.9f;
    alpha = Q_clipf(alpha, 0.1f, 1.0f);
    int a8 = (int)(alpha * 255.0f);

    int fw = (int)(8.0f * scale + 0.5f);
    int fh = (int)(10.0f * scale + 0.5f);
    int pad = (int)(8.0f * scale + 0.5f);
    int row = fh + (int)(4.0f * scale + 0.5f);

    int win_w = (cl_music_online_overlay_w && cl_music_online_overlay_w->integer > 0)
                ? cl_music_online_overlay_w->integer : (int)(OMO_DEF_W * scale);
    int win_h = (cl_music_online_overlay_h && cl_music_online_overlay_h->integer > 0)
                ? cl_music_online_overlay_h->integer : (int)(OMO_DEF_H * scale);
    if (win_w > hud_w) win_w = hud_w;
    if (win_h > hud_h) win_h = hud_h;

    int win_x = (cl_music_online_overlay_x && cl_music_online_overlay_x->integer != OMO_UNSET)
                ? cl_music_online_overlay_x->integer : (hud_w - win_w) / 2;
    int win_y = (cl_music_online_overlay_y && cl_music_online_overlay_y->integer != OMO_UNSET)
                ? cl_music_online_overlay_y->integer : (hud_h - win_h) / 2;
    // allow dragging partly off-edge like the server/demo browsers, but keep a
    // strip on-screen so the window stays grabbable.
    int keep = (int)(40 * scale);
    win_x = Q_clip(win_x, keep - win_w, hud_w - keep);
    win_y = Q_clip(win_y, 0, hud_h - keep);

    R_ClearColor();
    R_SetAlpha(1.0f);

    // background + border
    R_DrawFill32(win_x, win_y, win_w, win_h, MenuColors_Get(MENU_COLOR_WINDOW_PANEL, omo_color(16, 20, 28, a8)));
    R_DrawFill32(win_x, win_y, win_w, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, omo_color(80, 96, 120, a8)));
    R_DrawFill32(win_x, win_y + win_h - 1, win_w, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, omo_color(80, 96, 120, a8)));
    R_DrawFill32(win_x, win_y, 1, win_h, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, omo_color(80, 96, 120, a8)));
    R_DrawFill32(win_x + win_w - 1, win_y, 1, win_h, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, omo_color(80, 96, 120, a8)));

    // header bar
    int header_h = fh + pad;
    om_r_win_x = win_x; om_r_win_y = win_y; om_r_win_w = win_w; om_r_win_h = win_h;
    om_r_header_h = header_h;
    R_DrawFill32(win_x + 1, win_y + 1, win_w - 2, header_h, MenuColors_Get(MENU_COLOR_WINDOW_HEADER, omo_color(28, 40, 60, a8)));
    int hy_txt = win_y + (header_h - fh) / 2 + 1;
    omo_text(win_x + pad, hy_txt, om_tr("Online Music", "Онлайн музыка"),
             MenuColors_Get(MENU_COLOR_WINDOW_TITLE, omo_color(220, 230, 255, 255)), fw, fh, font_pic);
    // close [X]
    om_r_close_w = fw * 3; om_r_close_h = header_h;
    om_r_close_x = win_x + win_w - pad - om_r_close_w; om_r_close_y = win_y;
    omo_text(om_r_close_x, hy_txt, "[X]", MenuColors_Get(MENU_COLOR_WINDOW_ERROR, omo_color(255, 180, 180, 255)), fw, fh, font_pic);
    // settings gear icon (same look as the server/demo browsers)
    om_r_gear_w = header_h; om_r_gear_h = header_h;
    om_r_gear_x = om_r_close_x - fw - om_r_gear_w; om_r_gear_y = win_y;
    R_DrawFill32(om_r_gear_x, om_r_gear_y, om_r_gear_w, om_r_gear_h, MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, omo_color(40, 45, 65, a8)));
    om_draw_gear(om_r_gear_x, om_r_gear_y, om_r_gear_w, om_r_gear_h, MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, omo_color(200, 220, 255, 255)));
    // En / Ru language buttons (toggle the shared Russian-display flag)
    bool ru = om_is_ru();
    om_r_ru_w = fw * 3; om_r_ru_h = header_h;
    om_r_ru_x = om_r_gear_x - fw - om_r_ru_w; om_r_ru_y = win_y;
    R_DrawFill32(om_r_ru_x, om_r_ru_y, om_r_ru_w, om_r_ru_h,
                 ru ? MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, omo_color(50, 75, 50, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, omo_color(35, 42, 56, a8)));
    omo_text(om_r_ru_x + (om_r_ru_w - fw * 2) / 2, hy_txt, "Ru",
             ru ? MenuColors_Get(MENU_COLOR_WINDOW_SUCCESS, omo_color(200, 255, 200, 255)) : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, omo_color(170, 180, 200, 255)), fw, fh, font_pic);
    om_r_en_w = fw * 3; om_r_en_h = header_h;
    om_r_en_x = om_r_ru_x - fw - om_r_en_w; om_r_en_y = win_y;
    R_DrawFill32(om_r_en_x, om_r_en_y, om_r_en_w, om_r_en_h,
                 !ru ? MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, omo_color(50, 75, 50, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, omo_color(35, 42, 56, a8)));
    omo_text(om_r_en_x + (om_r_en_w - fw * 2) / 2, hy_txt, "En",
             !ru ? MenuColors_Get(MENU_COLOR_WINDOW_SUCCESS, omo_color(200, 255, 200, 255)) : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, omo_color(170, 180, 200, 255)), fw, fh, font_pic);

    int cx = win_x + pad;
    int cy = win_y + header_h + pad;
    int inner_w = win_w - pad * 2;

    // transport / seek / volume are drawn at ~half the player width so they don't
    // stretch awkwardly on a large window; clamped to a usable minimum so the 6
    // transport buttons still fit on a small window.
    int ctl_w = inner_w / 2;
    int ctl_min = 6 * (fw * 4) + 5 * (int)(4 * scale);
    if (ctl_min > inner_w) ctl_min = inner_w;
    if (ctl_w < ctl_min) ctl_w = ctl_min;

    const online_music_track_t *t = OnlineMusic_CurrentTrack();
    int st = OnlineMusic_StreamState();
    om_r_bar_dur = 0;   // re-armed below only when a seekable bar is drawn
    om_r_page_h = 0;
    om_chip_n = 0;

    // state line
    char line[512];
    Q_snprintf(line, sizeof(line), "%s %s", om_tr("State:", "Состояние:"), omo_state_str(st));
    omo_text(cx, cy, line, MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, omo_color(150, 200, 255, 255)), fw, fh, font_pic);
    cy += row;

    if (t) {
        // artist - title
        Q_snprintf(line, sizeof(line), "%s%s%s",
                   t->artist[0] ? t->artist : "", t->artist[0] ? " - " : "", t->title);
        omo_text(cx, cy, line, MenuColors_Get(MENU_COLOR_WINDOW_TEXT, omo_color(255, 255, 255, 255)), fw, fh, font_pic);
        cy += row;

        if (t->styles[0] &&
            (!cl_music_online_overlay_show_styles || cl_music_online_overlay_show_styles->integer)) {
            Q_snprintf(line, sizeof(line), "%s %s", om_tr("Styles:", "Стили:"), t->styles);
            omo_text(cx, cy, line, MenuColors_Get(MENU_COLOR_WINDOW_TEXT, omo_color(170, 180, 200, 255)), fw, fh, font_pic);
            cy += row;
        }

        // time + progress bar
        int pos = OnlineMusic_StreamPositionMs();
        int dur = OnlineMusic_StreamDurationMs();
        if (dur <= 0 && t->duration_ms > 0)
            dur = t->duration_ms;
        char tp[24], td[24], tr[24];
        omo_fmt_time(tp, sizeof(tp), pos);
        omo_fmt_time(td, sizeof(td), dur);
        omo_fmt_time(tr, sizeof(tr), dur > pos ? dur - pos : 0);
        Q_snprintf(line, sizeof(line), "%s / %s  (-%s)", tp, td, tr);
        omo_text(cx, cy, line, MenuColors_Get(MENU_COLOR_WINDOW_TEXT, omo_color(200, 210, 225, 255)), fw, fh, font_pic);
        cy += row;

        int bar_h = (int)(6.0f * scale + 0.5f);
        om_r_bar_x = cx; om_r_bar_y = cy; om_r_bar_w = ctl_w; om_r_bar_h = bar_h; om_r_bar_dur = dur;
        R_DrawFill32(cx, cy, ctl_w, bar_h, MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, omo_color(40, 48, 60, a8)));
        if (dur > 0) {
            int fillw = (int)((int64_t)ctl_w * Q_clip(pos, 0, dur) / dur);
            R_DrawFill32(cx, cy, fillw, bar_h, MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, omo_color(90, 170, 240, a8)));
        }
        cy += bar_h + pad;

        // transport buttons: <<30  <10  play/pause  stop  10>>  30>>
        {
            const char *labels[6] = { "<<30", "<10", (st == 2 ? "||" : ">"), "[]", "10>", "30>" };
            int bw = (ctl_w - 5 * (int)(4 * scale)) / 6;
            if (bw < fw * 3) bw = fw * 3;
            int bh = fh + (int)(6 * scale);
            om_r_tb_n = 6; om_r_tb_y = cy; om_r_tb_w = bw; om_r_tb_h = bh;
            for (int i = 0; i < 6; i++) {
                int bx = cx + i * (bw + (int)(4 * scale));
                om_r_tb_x[i] = bx;
                R_DrawFill32(bx, cy, bw, bh, MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, omo_color(45, 58, 78, a8)));
                int tw = (int)strlen(labels[i]) * fw;
                omo_text(bx + (bw - tw) / 2, cy + (bh - fh) / 2, labels[i],
                         MenuColors_Get(MENU_COLOR_WINDOW_TEXT, omo_color(220, 230, 245, 255)), fw, fh, font_pic);
            }
            cy += bh + pad;
        }

        // clickable link to the PROMODJ track page (opens in OS browser)
        om_r_page_x = cx; om_r_page_y = cy; om_r_page_w = inner_w; om_r_page_h = fh;
        omo_text(cx, cy, om_tr("> Open track page in browser", "> Открыть страницу трека в браузере"),
                 MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, omo_color(120, 200, 255, 255)), fw, fh, font_pic);
        cy += row;
    } else {
        omo_text(cx, cy, om_tr("No track playing.", "Трек не выбран."),
                 MenuColors_Get(MENU_COLOR_WINDOW_MUTED, omo_color(180, 180, 180, 255)), fw, fh, font_pic);
        cy += row;
    }

    // --- music volume slider (cl_music_online_volume only — NOT global s_volume) ---
    {
        cvar_t *vc = OnlineMusic_EffVolume();
        float vol = vc ? vc->value : 0.7f;
        if (vol < 0.0f) vol = 0.0f;
        if (vol > 1.0f) vol = 1.0f;
        char vlabel[64];
        Q_snprintf(vlabel, sizeof(vlabel), "%s %d%%",
                   om_tr("Volume:", "Громкость:"), (int)(vol * 100.0f + 0.5f));
        omo_text(cx, cy, vlabel, MenuColors_Get(MENU_COLOR_WINDOW_TEXT, omo_color(170, 190, 215, 255)), fw, fh, font_pic);
        cy += row;
        int vb_h = (int)(7.0f * scale + 0.5f);
        om_r_vol_x = cx; om_r_vol_y = cy; om_r_vol_w = ctl_w; om_r_vol_h = vb_h;
        R_DrawFill32(cx, cy, ctl_w, vb_h, MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, omo_color(40, 48, 60, a8)));              // track
        int fillw = (int)(ctl_w * vol + 0.5f);
        R_DrawFill32(cx, cy, fillw, vb_h, MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, omo_color(90, 200, 130, a8)));            // fill
        int knob_w = (int)(4 * scale + 1.0f);
        int knob_x = cx + fillw - knob_w / 2;
        if (knob_x < cx) knob_x = cx;
        if (knob_x > cx + ctl_w - knob_w) knob_x = cx + ctl_w - knob_w;
        R_DrawFill32(knob_x, cy - 1, knob_w, vb_h + 2, MenuColors_Get(MENU_COLOR_WINDOW_TEXT, omo_color(225, 240, 230, 255)));  // knob
        cy += vb_h + pad;
    }

    // --- separator ---
    cy += (int)(2 * scale);
    R_DrawFill32(cx, cy, inner_w, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, omo_color(60, 70, 90, a8)));
    cy += pad;

    // --- genre chips (multi-genre, constraint #7): click a chip to remove ---
    // chips reflect the working set (om_active_genres); the menu edits the saved
    // cvar, "Restore genres" pulls it back in.
    om_chip_n = 0;
    if (om_active_genres[0]) {
        char gtmp[512];
        Q_strlcpy(gtmp, om_active_genres, sizeof(gtmp));
        int chx = cx, chy = cy, ch_h = fh + (int)(4 * scale);
        char *gsave = NULL;
        for (char *s = strtok_r(gtmp, ";", &gsave); s && om_chip_n < OM_MAX_CHIPS;
             s = strtok_r(NULL, ";", &gsave)) {
            while (*s == ' ')
                s++;
            if (!*s)
                continue;
            char label[80];
            Q_snprintf(label, sizeof(label), "%s x", s);
            int cwid = (int)strlen(label) * fw + (int)(8 * scale);   // ASCII slugs: byte==glyph
            if (chx + cwid > cx + inner_w) { chx = cx; chy += ch_h + (int)(3 * scale); }
            R_DrawFill32(chx, chy, cwid, ch_h, MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, omo_color(45, 60, 80, a8)));
            omo_text(chx + (int)(4 * scale), chy + (int)(2 * scale), label,
                     MenuColors_Get(MENU_COLOR_WINDOW_TEXT, omo_color(210, 225, 245, 255)), fw, fh, font_pic);
            om_chip_x[om_chip_n] = chx; om_chip_y[om_chip_n] = chy;
            om_chip_w[om_chip_n] = cwid; om_chip_h[om_chip_n] = ch_h;
            Q_strlcpy(om_chip_slug[om_chip_n], s, sizeof(om_chip_slug[0]));
            om_chip_n++;
            chx += cwid + (int)(6 * scale);
        }
        cy = chy + ch_h + (int)(3 * scale);
    }

    // --- genre options: Restore (pull saved menu genres) + Use-genres toggle ---
    {
        int oh = fh + (int)(4 * scale);
        om_r_grestore_x = cx; om_r_grestore_y = cy; om_r_grestore_w = fw * 16; om_r_grestore_h = oh;
        R_DrawFill32(om_r_grestore_x, cy, om_r_grestore_w, oh, MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, omo_color(45, 60, 80, a8)));
        omo_text(om_r_grestore_x + (int)(4 * scale), cy + (oh - fh) / 2,
                 om_tr("Restore genres", "Вернуть жанры"), MenuColors_Get(MENU_COLOR_WINDOW_TEXT, omo_color(210, 225, 245, 255)), fw, fh, font_pic);
        cvar_t *gmc = OnlineMusic_EffGenreMode();
        int gm = gmc ? gmc->integer : 0;
        om_r_guse_x = om_r_grestore_x + om_r_grestore_w + (int)(8 * scale); om_r_guse_y = cy;
        om_r_guse_w = fw * 24; om_r_guse_h = oh;
        char ub[96];
        Q_snprintf(ub, sizeof(ub), "[%s] %s", gm != 0 ? "x" : " ", om_tr("Use genres", "Искать по жанрам"));
        R_DrawFill32(om_r_guse_x, cy, om_r_guse_w, oh, MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, omo_color(35, 45, 60, a8)));
        omo_text(om_r_guse_x + (int)(4 * scale), cy + (oh - fh) / 2, ub,
                 MenuColors_Get(MENU_COLOR_WINDOW_TEXT, omo_color(210, 225, 245, 255)), fw, fh, font_pic);
        cy += oh + (int)(3 * scale);
    }

    // --- search field ---
    int sf_h = fh + (int)(6 * scale + 0.5f);
    om_r_search_x = cx; om_r_search_y = cy; om_r_search_w = inner_w; om_r_search_h = sf_h;
    R_DrawFill32(cx, cy, inner_w, sf_h,
                 om_search_focused ? MenuColors_Get(MENU_COLOR_WINDOW_FIELD, omo_color(40, 52, 70, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_FIELD, omo_color(28, 34, 46, a8)));
    {
        const char *slabel = om_tr("Search: ", "Поиск: ");
        int ty = cy + (sf_h - fh) / 2;
        omo_text(cx + (int)(3 * scale), ty, slabel,
                 MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, omo_color(160, 180, 210, 255)), fw, fh, font_pic);
        om_r_search_textx = cx + (int)(3 * scale) + om_glyphs(slabel) * fw;
        om_r_search_fw = fw;
        omo_text(om_r_search_textx, ty, om_search,
                 MenuColors_Get(MENU_COLOR_WINDOW_FIELD_TEXT, omo_color(230, 235, 245, 255)), fw, fh, font_pic);
        if (om_search_focused) {                                   // blink-free caret at the byte cursor
            int caret_x = om_r_search_textx + om_glyphs_upto(om_search, om_search_cursor) * fw;
            R_DrawFill32(caret_x, ty, max(1, (int)(scale + 0.5f)), fh, MenuColors_Get(MENU_COLOR_WINDOW_FIELD_TEXT, omo_color(255, 255, 255, 255)));
        }
    }
    cy += sf_h + (int)(2 * scale);

    // --- "I'm feeling lucky" button (search by scope + auto-play a random track) ---
    {
        int lh = fh + (int)(6 * scale + 0.5f);
        om_r_lucky_x = cx; om_r_lucky_y = cy; om_r_lucky_w = ctl_w; om_r_lucky_h = lh;
        R_DrawFill32(cx, cy, ctl_w, lh, MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, omo_color(55, 72, 52, a8)));
        const char *ll = om_tr("I'm feeling lucky", "Мне повезёт");
        int lw = om_glyphs(ll) * fw;
        omo_text(cx + (ctl_w - lw) / 2, cy + (lh - fh) / 2, ll,
                 MenuColors_Get(MENU_COLOR_WINDOW_TEXT, omo_color(210, 240, 200, 255)), fw, fh, font_pic);
        cy += lh + (int)(2 * scale);
    }

    if (om_status[0]) {
        omo_text(cx, cy, om_status, MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, omo_color(150, 200, 255, 255)), fw, fh, font_pic);
        cy += row;
    }

    // --- results list ---
    int footer_h = fh + pad;
    int list_top = cy;
    int list_bottom = win_y + win_h - footer_h;
    int rows = (list_bottom - list_top) / row;
    if (rows < 1) rows = 1;
    int total = om_results.count;
    bool has_sb = total > rows;                       // scrollbar lane only when overflowing
    int sb_w = has_sb ? (int)(OMO_SCROLLBAR_W * scale + 0.5f) : 0;
    int list_w = inner_w - sb_w;
    om_r_list_x = cx; om_r_list_y = list_top; om_r_list_w = list_w; om_r_row_h = row; om_r_rows = rows;

    int maxs = total - rows; if (maxs < 0) maxs = 0;
    if (om_scroll_follow && om_sel >= 0) {            // keyboard nav keeps the cursor on screen
        if (om_sel < om_scroll) om_scroll = om_sel;
        if (om_sel >= om_scroll + rows) om_scroll = om_sel - rows + 1;
        om_scroll_follow = false;
    }
    if (om_scroll > maxs) om_scroll = maxs;           // wheel/drag scroll stays in range
    if (om_scroll < 0) om_scroll = 0;

    for (int i = 0; i < rows; i++) {
        int idx = om_scroll + i;
        if (idx >= total)
            break;
        const online_music_track_t *rt = &om_results.tracks[idx];
        int ry = list_top + i * row;
        if (idx == om_sel)
            R_DrawFill32(cx, ry, list_w, row, MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, omo_color(50, 70, 100, a8)));
        char rl[640];
        if (rt->duration_ms > 0)
            Q_snprintf(rl, sizeof(rl), "%s%s%s  (%d:%02d)  %s",
                       rt->artist[0] ? rt->artist : "", rt->artist[0] ? " - " : "", rt->title,
                       rt->duration_ms / 60000, (rt->duration_ms / 1000) % 60, rt->styles);
        else
            Q_snprintf(rl, sizeof(rl), "%s%s%s  %s",
                       rt->artist[0] ? rt->artist : "", rt->artist[0] ? " - " : "", rt->title, rt->styles);
        omo_text(cx + (int)(2 * scale), ry + (row - fh) / 2, rl,
                 (idx == om_sel) ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTED_TEXT, omo_color(255, 255, 255, 255)) : MenuColors_Get(MENU_COLOR_WINDOW_SELECTED_TEXT, omo_color(200, 210, 225, 255)),
                 fw, fh, font_pic);
    }

    // results-list scrollbar (cvar-browser style: track + draggable thumb)
    if (has_sb) {
        int sbx = cx + list_w;
        int sbh = rows * row;
        om_r_sb_x = sbx; om_r_sb_y = list_top; om_r_sb_w = sb_w; om_r_sb_h = sbh;
        R_DrawFill32(sbx, list_top, sb_w, sbh, MenuColors_Get(MENU_COLOR_WINDOW_HEADER, omo_color(24, 30, 42, a8)));   // track
        int thumb_h = sbh * rows / total;
        if (thumb_h < (int)(12 * scale)) thumb_h = (int)(12 * scale);
        if (thumb_h > sbh) thumb_h = sbh;
        int thumb_y = list_top + (sbh - thumb_h) * om_scroll / maxs;
        if (thumb_y < list_top) thumb_y = list_top;
        if (thumb_y + thumb_h > list_top + sbh) thumb_y = list_top + sbh - thumb_h;
        om_r_sb_thumb_y = thumb_y; om_r_sb_thumb_h = thumb_h;
        int hmx, hmy; om_get_hud_mouse(&hmx, &hmy);
        bool hover = om_sb_dragging || om_pt_in(hmx, hmy, sbx, thumb_y, sb_w, thumb_h);
        R_DrawFill32(sbx + 1, thumb_y, sb_w - 2, thumb_h,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_SCROLLBAR, omo_color(110, 130, 175, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_SCROLLBAR, omo_color(70, 88, 120, a8)));
    } else {
        om_r_sb_h = 0;
    }

    // resize grip (bottom-right) — drag to resize like the server/demo browsers
    int grip = (int)(12 * scale);
    om_r_grip = grip;
    R_DrawFill32(win_x + win_w - grip, win_y + win_h - grip, grip, grip, MenuColors_Get(MENU_COLOR_WINDOW_MUTED, omo_color(90, 110, 140, a8)));
    R_DrawFill32(win_x + win_w - grip, win_y + win_h - grip, grip, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, omo_color(150, 170, 200, a8)));

    // footer hint
    omo_text(cx, win_y + win_h - footer_h + (footer_h - fh) / 2,
             om_tr("Type=search  Enter  Up/Down  Mouse  Resize-corner  Esc",
                   "Ввод=поиск  Enter  Вверх/Вниз  Мышь  Угол=размер  Esc"),
             MenuColors_Get(MENU_COLOR_WINDOW_MUTED, omo_color(120, 130, 145, 255)), fw, fh, font_pic);
}

bool OnlineMusic_OverlayKeyEvent(int key, bool down)
{
    if (!om_visible)
        return false;
    if (!down) {
        if (key == K_MOUSE1) {
            om_dragging = false;
            om_resizing = false;
            om_sb_dragging = false;
            om_vol_dragging = false;
        }
        return true;            // swallow up-events while open
    }

    switch (key) {
    case K_ESCAPE:
        omo_close();
        return true;
    case K_MOUSE1: {
        int mx, my;
        om_get_hud_mouse(&mx, &my);
        if (om_pt_in(mx, my, om_r_close_x, om_r_close_y, om_r_close_w, om_r_close_h)) {
            omo_close();
            return true;
        }
        if (om_pt_in(mx, my, om_r_gear_x, om_r_gear_y, om_r_gear_w, om_r_gear_h)) {
            om_open_settings_menu();
            return true;
        }
        if (om_pt_in(mx, my, om_r_en_x, om_r_en_y, om_r_en_w, om_r_en_h)) {
            Cvar_Set("cl_console_utf8_ru", "0");
            return true;
        }
        if (om_pt_in(mx, my, om_r_ru_x, om_r_ru_y, om_r_ru_w, om_r_ru_h)) {
            Cvar_Set("cl_console_utf8_ru", "1");
            return true;
        }
        for (int ti = 0; ti < om_r_tb_n; ti++) {
            if (om_pt_in(mx, my, om_r_tb_x[ti], om_r_tb_y, om_r_tb_w, om_r_tb_h)) {
                int pos = OnlineMusic_StreamPositionMs();
                switch (ti) {
                case 0: OnlineMusic_StreamSeekMs(pos > 30000 ? pos - 30000 : 0); break;
                case 1: OnlineMusic_StreamSeekMs(pos > 10000 ? pos - 10000 : 0); break;
                case 2: om_allow_explicit_playback(); OnlineMusic_StreamTogglePause(); break;
                case 3: OnlineMusic_StopAll();   // stop is a full lifecycle barrier
                        break;
                case 4: OnlineMusic_StreamSeekMs(pos + 10000); break;
                case 5: OnlineMusic_StreamSeekMs(pos + 30000); break;
                }
                return true;
            }
        }
        if (om_pt_in(mx, my, om_r_search_x, om_r_search_y, om_r_search_w, om_r_search_h)) {
            om_search_focused = true;
            int gl = om_r_search_fw > 0 ? (mx - om_r_search_textx + om_r_search_fw / 2) / om_r_search_fw : 0;
            if (gl < 0) gl = 0;
            int bp = 0, g = 0;                       // glyph index -> byte offset
            while (bp < om_search_len && g < gl) { bp = om_u8_next(om_search, bp, om_search_len); g++; }
            om_search_cursor = bp;
            return true;
        }
        if (om_r_lucky_h > 0 &&
            om_pt_in(mx, my, om_r_lucky_x, om_r_lucky_y, om_r_lucky_w, om_r_lucky_h)) {
            om_lucky_pick();                          // search by scope + auto-play a random track
            return true;
        }
        if (om_r_bar_dur > 0 &&
            om_pt_in(mx, my, om_r_bar_x, om_r_bar_y - 3, om_r_bar_w, om_r_bar_h + 6)) {
            int ms = (int)((int64_t)(mx - om_r_bar_x) * om_r_bar_dur /
                           (om_r_bar_w > 0 ? om_r_bar_w : 1));
            OnlineMusic_StreamSeekMs(ms < 0 ? 0 : ms);
            return true;
        }
        if (om_r_vol_h > 0 &&
            om_pt_in(mx, my, om_r_vol_x, om_r_vol_y - 4, om_r_vol_w, om_r_vol_h + 8)) {
            om_vol_dragging = true;            // click + drag to set music volume
            om_set_volume_from_x(mx);
            return true;
        }
        if (om_r_page_h > 0 &&
            om_pt_in(mx, my, om_r_page_x, om_r_page_y, om_r_page_w, om_r_page_h)) {
            om_open_track_page();
            return true;
        }
        for (int ci = 0; ci < om_chip_n; ci++) {
            if (om_pt_in(mx, my, om_chip_x[ci], om_chip_y[ci], om_chip_w[ci], om_chip_h[ci])) {
                om_genres_toggle(om_chip_slug[ci]);   // click a chip to remove that genre
                om_load_genres();
                return true;
            }
        }
        if (om_r_grestore_h > 0 &&
            om_pt_in(mx, my, om_r_grestore_x, om_r_grestore_y, om_r_grestore_w, om_r_grestore_h)) {
            om_active_sync();          // pull the saved (menu) genres back into the working set
            om_load_genres();
            return true;
        }
        if (om_r_guse_h > 0 &&
            om_pt_in(mx, my, om_r_guse_x, om_r_guse_y, om_r_guse_w, om_r_guse_h)) {
            cvar_t *gmc = OnlineMusic_EffGenreMode();
            int gm = gmc ? gmc->integer : 0;
            om_set_int(gmc, gm != 0 ? 0 : 1);   // toggle genre filtering (active profile)
            om_load_genres();
            return true;
        }
        if (om_r_sb_h > 0 &&
            om_pt_in(mx, my, om_r_sb_x, om_r_sb_y, om_r_sb_w, om_r_sb_h)) {
            int maxs = om_results.count - om_r_rows; if (maxs < 0) maxs = 0;
            int range = om_r_sb_h - om_r_sb_thumb_h;
            if (om_pt_in(mx, my, om_r_sb_x, om_r_sb_thumb_y, om_r_sb_w, om_r_sb_thumb_h)) {
                om_sb_drag_off = my - om_r_sb_thumb_y;        // grab the thumb
            } else {
                om_scroll = range > 0                          // click the track: jump here
                    ? (my - om_r_sb_thumb_h / 2 - om_r_sb_y) * maxs / range : 0;
                if (om_scroll < 0) om_scroll = 0;
                if (om_scroll > maxs) om_scroll = maxs;
                om_sb_drag_off = om_r_sb_thumb_h / 2;
            }
            om_sb_dragging = true;
            return true;
        }
        if (om_r_rows > 0 &&
            om_pt_in(mx, my, om_r_list_x, om_r_list_y, om_r_list_w, om_r_row_h * om_r_rows)) {
            int idx = om_scroll + (my - om_r_list_y) / om_r_row_h;
            if (idx >= 0 && idx < om_results.count) {
                om_sel = idx;
                om_search_focused = false;
                om_allow_explicit_playback();
                om_play_index_track(idx);   // click a row to play it
            }
            return true;
        }
        if (om_pt_in(mx, my, om_r_win_x + om_r_win_w - om_r_grip,
                     om_r_win_y + om_r_win_h - om_r_grip, om_r_grip, om_r_grip)) {
            om_resizing = true;
            om_rsz_mx = mx; om_rsz_my = my;
            om_rsz_w = om_r_win_w; om_rsz_h = om_r_win_h;
            return true;
        }
        if (om_pt_in(mx, my, om_r_win_x, om_r_win_y, om_r_win_w, om_r_header_h)) {
            om_dragging = true;
            om_drag_mx = mx; om_drag_my = my;
            om_drag_wx = om_r_win_x; om_drag_wy = om_r_win_y;
            return true;
        }
        return true;
    }
    case K_MOUSE2:
    case K_MOUSE3:
        return true;
    case K_BACKSPACE:
        om_search_focused = true;
        om_search_backspace();
        return true;
    case K_DEL:
        if (om_search_focused)
            om_search_del();
        return true;
    case K_LEFTARROW:
        if (om_search_focused)
            om_search_cursor = om_u8_prev(om_search, om_search_cursor);
        return true;
    case K_RIGHTARROW:
        if (om_search_focused)
            om_search_cursor = om_u8_next(om_search, om_search_cursor, om_search_len);
        return true;
    case K_HOME:
        if (om_search_focused)
            om_search_cursor = 0;
        return true;
    case K_END:
        if (om_search_focused)
            om_search_cursor = om_search_len;
        return true;
    case K_ENTER:
    case K_KP_ENTER:
        if (om_search_focused) {
            if (om_search_len > 0)
                om_start_job(OM_JOB_SEARCH, om_search);
        } else if (om_sel >= 0 && om_sel < om_results.count) {
            om_allow_explicit_playback();
            om_start_job(OM_JOB_RESOLVE, om_results.tracks[om_sel].page_url);
        }
        return true;
    case K_DOWNARROW:
        if (om_search_focused) {
            if (om_results.count > 0) {
                om_search_focused = false;
                if (om_sel < 0)
                    om_sel = 0;
            }
        } else if (om_sel + 1 < om_results.count) {
            om_sel++;
        }
        om_scroll_follow = true;
        return true;
    case K_UPARROW:
        if (!om_search_focused) {
            if (om_sel > 0)
                om_sel--;
            else
                om_search_focused = true;
        }
        om_scroll_follow = true;
        return true;
    case K_MWHEELUP:
        om_scroll -= 3;                  // free wheel scroll (selection unchanged)
        if (om_scroll < 0) om_scroll = 0;
        return true;
    case K_MWHEELDOWN: {
        int maxs = om_results.count - om_r_rows;
        if (maxs < 0) maxs = 0;
        om_scroll += 3;
        if (om_scroll > maxs) om_scroll = maxs;
        return true;
    }
    case K_TAB:
        if (om_results.count > 0)
            om_search_focused = !om_search_focused;
        return true;
    case K_SPACE:
        if (!om_search_focused) {
            om_allow_explicit_playback(); OnlineMusic_StreamTogglePause();
        }
        return true;            // search-focused: ' ' arrives via Char/TextEvent
    default:
        break;
    }
    return true;                // modal: consume keys while open
}

bool OnlineMusic_OverlayCharEvent(int ch)
{
    if (!om_visible)
        return false;
    if (ch < 32 || ch > 126)
        return false;
#ifdef _WIN32
    extern bool Q2PROX_Win32_TextEventsActive(void);
    if (Q2PROX_Win32_TextEventsActive())
        return true;            // Win32 WM_CHAR -> Key_TextEvent does the append
#endif
    om_search_focused = true;
    char b[2] = { (char)ch, 0 };
    om_search_insert(b);
    return true;
}

void OnlineMusic_OverlayTextEvent(const char *utf8)
{
    if (!om_visible || !utf8 || !*utf8)
        return;
    uint8_t lead = (uint8_t)utf8[0];
    if (lead < 0x20)
        return;
    size_t n = strlen(utf8);
    if (n == 0 || n > 4)
        return;                 // one codepoint at a time
    om_search_focused = true;
    om_search_insert(utf8);
}

void OnlineMusic_OverlayMouseEvent(int x, int y)
{
    om_mouse_px = x;
    om_mouse_py = y;
    if (!om_visible)
        return;
    int mx, my;
    om_get_hud_mouse(&mx, &my);
    if (om_vol_dragging) {
        om_set_volume_from_x(mx);
    } else if (om_sb_dragging) {
        int maxs = om_results.count - om_r_rows; if (maxs < 0) maxs = 0;
        int range = om_r_sb_h - om_r_sb_thumb_h;
        om_scroll = range > 0 ? (my - om_sb_drag_off - om_r_sb_y) * maxs / range : 0;
        if (om_scroll < 0) om_scroll = 0;
        if (om_scroll > maxs) om_scroll = maxs;
    } else if (om_dragging) {
        // no screen clamp — drag partly off-edge like the browsers
        om_set_int(cl_music_online_overlay_x, om_drag_wx + (mx - om_drag_mx));
        om_set_int(cl_music_online_overlay_y, om_drag_wy + (my - om_drag_my));
    } else if (om_resizing) {
        int nw = om_rsz_w + (mx - om_rsz_mx);
        int nh = om_rsz_h + (my - om_rsz_my);
        if (nw < OMO_MIN_W) nw = OMO_MIN_W;
        if (nh < OMO_MIN_H) nh = OMO_MIN_H;
        om_set_int(cl_music_online_overlay_w, nw);
        om_set_int(cl_music_online_overlay_h, nh);
    }
}

/* Deterministic, network-free lifecycle regression.  It uses the real Stop
 * and Play entrypoints while faking only the existence of an in-flight worker;
 * the fake flag is restored before control returns to the frame loop, so no
 * pthread join can ever observe it. */
static void OnlineMusic_Fixture_f(void)
{
    int asserted = 0, failed = 0;
    if (Cmd_Argc() == 2 && !strcmp(Cmd_Argv(1), "sp_reentry")) {
        const connstate_t saved_state = cls.state;
        const int saved_override = om_fixture_stream_state;
        const bool saved_was_active = om_was_game_active;
        const bool saved_was_demo = om_was_demo;
        const bool saved_auto_paused = om_auto_paused;
        const bool saved_game_play_requested = om_explicit_playback;
        const bool saved_pending = om_autopause_pending;
        const bool saved_autoplay_done = om_autoplay_done;

#define OM_SP_CHECK(expr, label) do {                                      \
            asserted++;                                                    \
            if (!(expr)) {                                                 \
                failed++;                                                  \
                Com_Printf("ONLINE_MUSIC_FIXTURE FAIL: %s\n", label);     \
            }                                                              \
        } while (0)

        /* Exact PO sequence, minimised to the load-bearing transition: the
         * first SP entry leaves an asynchronous online track LOADING; after
         * Disconnect and immediate re-entry the worker publishes PLAYING
         * after the ca_active edge has already passed. */
        om_autoplay_done = true;       /* no real autoplay/network work */
        om_was_demo = false;
        om_was_game_active = false;
        om_auto_paused = false;
        om_explicit_playback = false;
        om_autopause_pending = false;
        cls.state = ca_active;
        om_fixture_stream_state = 1;   /* worker is still loading at entry */
        om_update_autopause();
        OM_SP_CHECK(!om_auto_paused && om_was_game_active,
                    "SP entry records the active edge while the track loads");

        om_fixture_stream_state = 2;   /* it becomes audible one frame later */
        om_update_autopause();
        OM_SP_CHECK(om_auto_paused && om_fixture_stream_state == 3,
                    "a track that becomes playing inside SP is auto-paused");

        /* A map/playlist transition must not turn the saved pause reason into
         * an exemption for a newly playing stream. */
        om_fixture_stream_state = 2;
        om_update_autopause();
        OM_SP_CHECK(om_fixture_stream_state == 3,
                    "a restarted stream is paused even with an old pause reason");

        const int saved_enabled = cl_music_online_enable->integer;
        cl_music_online_enable->integer = 0; /* fixture only; no archive write */
        om_fixture_stream_state = 2;
        om_update_autopause();
        OM_SP_CHECK(om_fixture_stream_state == 3,
                    "a disabled mod profile cannot leak the previous stream into play");
        cl_music_online_enable->integer = saved_enabled;

        cls.state = saved_state;
        om_fixture_stream_state = saved_override;
        om_was_game_active = saved_was_active;
        om_was_demo = saved_was_demo;
        om_auto_paused = saved_auto_paused;
        om_explicit_playback = saved_game_play_requested;
        om_autopause_pending = saved_pending;
        om_autoplay_done = saved_autoplay_done;
        S_Q2PX_MapLoadFadeReset();
#undef OM_SP_CHECK
        Com_Printf("ONLINE_MUSIC_FIXTURE RESULT: %d asserted, %d failed\n",
                   asserted, failed);
        return;
    }
    if (Cmd_Argc() != 2 || strcmp(Cmd_Argv(1), "stop_barrier")) {
        Com_Printf("usage: music_online_fixture <stop_barrier|sp_reentry>\n");
        Com_Printf("ONLINE_MUSIC_FIXTURE RESULT: 0 asserted, 1 failed\n");
        return;
    }
    if (om_job_running || OnlineMusic_StreamState() != 0) {
        Com_Printf("ONLINE_MUSIC_FIXTURE refused: music worker/stream is active\n");
        Com_Printf("ONLINE_MUSIC_FIXTURE RESULT: 0 asserted, 1 failed\n");
        return;
    }

    const unsigned saved_serial = om_job_serial;
    const unsigned saved_discard = om_job_discard_serial;
    const bool saved_after_pending = om_play_after_cancel_pending;
    char saved_after_url[sizeof(om_play_after_cancel_url)];
    Q_strlcpy(saved_after_url, om_play_after_cancel_url,
              sizeof(saved_after_url));
    const bool saved_lucky_active = om_lucky_active;
    const bool saved_lucky_pending = om_lucky_pending;
    const int saved_play_index = om_play_index;
    const int saved_resolve_failures = om_resolve_failures;
    const int saved_last_state = om_last_state;
    const bool saved_autoplay_done = om_autoplay_done;
    const bool saved_demo_autoplay_done = om_demo_autoplay_done;
    const bool saved_waiting = om_autoplay_waiting_for_intro;
    const bool saved_spent = om_autoplay_spent_on_load;
    const bool saved_auto_paused = om_auto_paused;
    const bool saved_demo_auto_paused = om_demo_auto_paused;
    const bool saved_autopause_pending = om_autopause_pending;
    const bool saved_game_play_requested = om_explicit_playback;
    const connstate_t saved_conn = cls.state;
    const bool saved_was_active = om_was_game_active;
    const int saved_stream_override = om_fixture_stream_state;
    const bool saved_was_demo = om_was_demo;
    char saved_status[sizeof(om_status)];
    Q_strlcpy(saved_status, om_status, sizeof(saved_status));

#define OM_FX_CHECK(expr, label) do {                                      \
        asserted++;                                                        \
        if (!(expr)) {                                                     \
            failed++;                                                      \
            Com_Printf("ONLINE_MUSIC_FIXTURE FAIL: %s\n", label);         \
        }                                                                  \
    } while (0)

    /* Simulate exactly the race: a musical preset has a resolve in flight,
     * then an ordinary preset executes music_online_stop. */
    om_job_running = true;
    om_job_serial = 0x4D53u;
    om_job_discard_serial = 0;
    om_play_after_cancel_pending = true;
    Q_strlcpy(om_play_after_cancel_url, "stale", sizeof(om_play_after_cancel_url));
    om_lucky_active = true;
    om_lucky_pending = true;
    om_play_index = 7;
    om_resolve_failures = 3;
    om_autoplay_done = false;
    om_demo_autoplay_done = false;
    om_autoplay_waiting_for_intro = true;
    om_autoplay_spent_on_load = true;
    om_auto_paused = true;
    om_explicit_playback = true;
    om_demo_auto_paused = true;
    om_autopause_pending = true;

    OnlineMusic_StopAll();
    OM_FX_CHECK(om_job_discard_serial == om_job_serial,
                "Stop invalidates the in-flight worker serial");
    OM_FX_CHECK(!om_lucky_active && !om_lucky_pending && om_play_index == -1,
                "Stop clears lucky and playlist intents");
    OM_FX_CHECK(!om_play_after_cancel_pending && !om_play_after_cancel_url[0],
                "Stop clears an older queued replacement");
    OM_FX_CHECK(om_autoplay_done && om_demo_autoplay_done,
                "Stop spends both pending autoplay shots");
    OM_FX_CHECK(!om_autopause_pending && !om_auto_paused && !om_demo_auto_paused,
                "Stop clears automatic pause/resume reasons");

    /* A musical preset immediately follows Stop with Play.  It must queue the
     * new URL behind the stale worker, without starting network work here. */
    cls.state = ca_active;
    om_was_game_active = true;
    const bool accepted = OnlineMusic_PlayUrlAsync(
        "https://promodj.com/music/q2prox-fixture");
    OM_FX_CHECK(accepted && om_play_after_cancel_pending,
                "stop+play accepts one replacement behind the stale worker");
    OM_FX_CHECK(!strcmp(om_play_after_cancel_url,
                        "https://promodj.com/music/q2prox-fixture"),
                "the queued replacement URL is exact");

    om_fixture_stream_state = 1;
    om_update_autopause();
    om_fixture_stream_state = 2;
    om_update_autopause();
    OM_FX_CHECK(om_explicit_playback && !om_auto_paused,
                "explicit musical preset stays playing after async completion in map");
    Q_strlcpy(om_status, om_tr("playing", "играет"), sizeof(om_status));
    om_sync_playback_status(3);
    OM_FX_CHECK(!strcmp(om_status, om_tr("paused", "пауза")),
                "request status agrees with paused transport");
    om_sync_playback_status(2);
    OM_FX_CHECK(!strcmp(om_status, om_tr("playing", "играет")),
                "request status follows resume");
    cls.state = ca_loading;
    om_update_autopause();
    OM_FX_CHECK(om_explicit_playback,
                "musical preset keeps priority across map transitions");

    /* Restore every touched main-thread field before the next frame observes
     * the deliberately fake om_job_running state. */
    om_job_running = false;
    om_job_serial = saved_serial;
    om_job_discard_serial = saved_discard;
    om_play_after_cancel_pending = saved_after_pending;
    Q_strlcpy(om_play_after_cancel_url, saved_after_url,
              sizeof(om_play_after_cancel_url));
    om_lucky_active = saved_lucky_active;
    om_lucky_pending = saved_lucky_pending;
    om_play_index = saved_play_index;
    om_resolve_failures = saved_resolve_failures;
    om_last_state = saved_last_state;
    om_autoplay_done = saved_autoplay_done;
    om_demo_autoplay_done = saved_demo_autoplay_done;
    om_autoplay_waiting_for_intro = saved_waiting;
    om_autoplay_spent_on_load = saved_spent;
    om_auto_paused = saved_auto_paused;
    om_demo_auto_paused = saved_demo_auto_paused;
    om_autopause_pending = saved_autopause_pending;
    om_explicit_playback = saved_game_play_requested;
    cls.state = saved_conn;
    om_was_game_active = saved_was_active;
    om_fixture_stream_state = saved_stream_override;
    om_was_demo = saved_was_demo;
    Q_strlcpy(om_status, saved_status, sizeof(om_status));

#undef OM_FX_CHECK
    Com_Printf("ONLINE_MUSIC_FIXTURE RESULT: %d asserted, %d failed\n",
               asserted, failed);
}

static const cmdreg_t om_overlay_cmds[] = {
    { "music_online_open",   OnlineMusic_Open_f },
    { "music_online_close",  OnlineMusic_Close_f },
    { "music_online_toggle", OnlineMusic_Toggle_f },
    { "music_online_search", OnlineMusic_Search_f },
    { "music_online_play_results", OnlineMusic_PlayResults_f },
    { "music_online_next",  OnlineMusic_Next_f },
    { "music_online_prev",  OnlineMusic_Prev_f },
    { "music_online_lucky", OnlineMusic_Lucky_f },
    { "music_online_seek",  OnlineMusic_Seek_f },
    { "music_online_open_track_page", OnlineMusic_OpenPage_f },
    { "music_online_genre", OnlineMusic_Genre_f },
    { "music_online_load_genres", OnlineMusic_LoadGenres_f },
    { "music_online_genres", OnlineMusic_Genres_f },
    { "music_online_refresh", OnlineMusic_Refresh_f },
    { "music_online_fixture", OnlineMusic_Fixture_f },
    { NULL }
};

void OnlineMusic_OverlayInit(void)
{
    srand((unsigned)Sys_Milliseconds());
    Cmd_Register(om_overlay_cmds);
}

void OnlineMusic_OverlayShutdown(void)
{
    om_visible = false;
    if (om_job_running) {
        pthread_join(om_job_thread, NULL);   // bounded by network timeouts
        om_job_running = false;
    }
    if (om_validate_running) {
        pthread_join(om_validate_thread, NULL);
        om_validate_running = false;
    }
}
