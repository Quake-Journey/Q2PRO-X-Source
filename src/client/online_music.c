/*
Copyright (C) 2026 Q2PRO-X

online_music.c — Q2PRO-X online music overlay/player core.

Phase M0 (this landing): cvar registration, shared HTTP/URL helpers, and the
diagnostic probe commands.  NO streaming/playback/overlay/menu yet — those are
M1..M4 per TZ 2026-06-12 §13.  Feature is OFF by default; with
cl_music_online_enable 0 the probe commands do zero network work.

s_volume always remains the master mixer level.  The (future M1) online player
will pass cl_music_online_volume to raw_samples; it never rewrites s_volume.
*/

#include "client.h"
#include "online_music.h"
#include "server/server.h"   // MVD_IsDemoPlaying / MVD_IsDemoPaused (macros=false w/o MVD)

#if USE_CURL
#include <curl/curl.h>
#endif

// ---- cvars (TZ §5) -------------------------------------------------------

// 5.1 core game/mod profile — CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL
cvar_t *cl_music_online_enable;
cvar_t *cl_music_online_provider;
cvar_t *cl_music_online_base_url;
cvar_t *cl_music_online_volume;
cvar_t *cl_music_online_autoplay;
bool OnlineMusic_AutoplayWaitingForIntro(void);
bool OnlineMusic_AutoplaySpentOnLoad(void);
#include "music_visualizer.h"
cvar_t *cl_music_online_autopause_game;
cvar_t *cl_music_online_resume_after_game;
cvar_t *cl_music_online_preferred_genres;
cvar_t *cl_music_online_genre_mode;
cvar_t *cl_music_online_random;
cvar_t *cl_music_online_autoplay_results;
cvar_t *cl_music_online_queue_mode;
cvar_t *cl_music_online_end_mode;
cvar_t *cl_music_online_lucky_scope;
cvar_t *cl_music_online_lucky_continuous;
cvar_t *cl_music_online_buffer_seconds;
cvar_t *cl_music_online_network_timeout_sec;
cvar_t *cl_music_online_connect_timeout_sec;
cvar_t *cl_music_online_max_track_minutes;
cvar_t *cl_music_online_allow_m3u_fallback;
cvar_t *cl_music_online_console_status;

// 5.2 overlay layout — CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL
cvar_t *cl_music_online_overlay_alpha;
cvar_t *cl_music_online_overlay_scale;
cvar_t *cl_music_online_overlay_x;
cvar_t *cl_music_online_overlay_y;
cvar_t *cl_music_online_overlay_w;
cvar_t *cl_music_online_overlay_h;
cvar_t *cl_music_online_overlay_compact;
cvar_t *cl_music_online_overlay_autohide_sec;
cvar_t *cl_music_online_overlay_show_styles;

// 5.3 demo player profile — CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL
cvar_t *cl_demoplayer_music_online_enable;
cvar_t *cl_demoplayer_music_online_provider;
cvar_t *cl_demoplayer_music_online_base_url;
cvar_t *cl_demoplayer_music_online_volume;
cvar_t *cl_demoplayer_music_online_autoplay;
cvar_t *cl_demoplayer_music_online_pause_with_demo;
cvar_t *cl_demoplayer_music_online_preferred_genres;
cvar_t *cl_demoplayer_music_online_genre_mode;
cvar_t *cl_demoplayer_music_online_random;
cvar_t *cl_demoplayer_music_online_autoplay_results;
cvar_t *cl_demoplayer_music_online_queue_mode;
cvar_t *cl_demoplayer_music_online_end_mode;
cvar_t *cl_demoplayer_music_online_lucky_scope;
cvar_t *cl_demoplayer_music_online_lucky_continuous;

// 5.4 diagnostics — global
cvar_t *cl_music_online_debug;

#define OM_CONSOLE (cl_music_online_console_status && cl_music_online_console_status->integer)
#define OM_DBG(level) (OM_CONSOLE && cl_music_online_debug && cl_music_online_debug->integer >= (level))

// most-recently-played track (metadata for the overlay now-playing block)
static online_music_track_t om_current;

const online_music_track_t *OnlineMusic_CurrentTrack(void)
{
    return om_current.provider[0] ? &om_current : NULL;
}

void OnlineMusic_PlayTrack(const online_music_track_t *t)
{
    if (!t || !t->stream_url[0])
        return;
    om_current = *t;
    if (OnlineMusic_StreamStart(om_current.stream_url))
        Com_DPrintf("[online_music] play: %s - %s\n", om_current.artist, om_current.title);
}

// ---- small helpers -------------------------------------------------------

static bool om_ci_prefix(const char *s, const char *prefix)
{
    while (*prefix) {
        char a = *s++, b = *prefix++;
        if (a >= 'A' && a <= 'Z') a += 32;
        if (b >= 'A' && b <= 'Z') b += 32;
        if (a != b)
            return false;
    }
    return true;
}

bool OnlineMusic_UrlAllowed(const char *url)
{
    if (!url || !*url)
        return false;
    if (strlen(url) > 1024)
        return false;
    return om_ci_prefix(url, "https://") || om_ci_prefix(url, "http://");
}

bool OnlineMusic_HostIsPromodj(const char *url)
{
    const char *p = strstr(url, "://");
    if (!p)
        return false;
    p += 3;
    char host[256];
    size_t w = 0;
    while (*p && *p != '/' && *p != ':' && *p != '?' && w + 1 < sizeof(host)) {
        char c = *p++;
        host[w++] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    host[w] = 0;
    if (!strcmp(host, "promodj.com"))
        return true;
    if (!strcmp(host, "pdj.cc") || !strcmp(host, "www.pdj.cc"))
        return true;
    size_t hl = strlen(host), sl = strlen(".promodj.com");
    return hl >= sl && !strcmp(host + hl - sl, ".promodj.com");
}

// ---- blocking HTTP text fetch (M0 metadata only) -------------------------

#if USE_CURL
typedef struct { char *buf; size_t len, cap, max; bool oom; } om_dlbuf_t;
static size_t om_dl_write(char *ptr, size_t sz, size_t nm, void *ud)
{
    om_dlbuf_t *b = ud;
    size_t add = sz * nm;
    if (b->max && b->len + add > b->max) { b->oom = true; return 0; }
    if (b->len + add + 1 > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 65536;
        while (nc < b->len + add + 1) nc *= 2;
        char *nb = realloc(b->buf, nc);
        if (!nb) { b->oom = true; return 0; }
        b->buf = nb; b->cap = nc;
    }
    memcpy(b->buf + b->len, ptr, add);
    b->len += add;
    return add;
}
#endif

// Blocking GET via libcurl directly (NOT HTTP_FetchFile) so a normal 404
// (e.g. unknown genre / no composition found) does NOT spam the console — it is
// a quiet expected result, logged only at cl_music_online_debug >= 2.  malloc
// buffer (thread-safe for the async worker; Z_* is not).
char *OnlineMusic_HttpGetText(const char *url, size_t max_bytes, int *out_len)
{
    if (out_len)
        *out_len = 0;
    if (!OnlineMusic_UrlAllowed(url)) {
        if (OM_DBG(OM_DBG_LIFECYCLE))
            Com_Printf("[online_music] blocked URL (scheme/length): %s\n", url);
        return NULL;
    }
#if USE_CURL
    CURL *curl = curl_easy_init();
    if (!curl)
        return NULL;
    om_dlbuf_t b = { 0 };
    b.max = max_bytes;
    long connect_to = cl_music_online_connect_timeout_sec ? cl_music_online_connect_timeout_sec->integer : 5;
    long total_to   = cl_music_online_network_timeout_sec ? cl_music_online_network_timeout_sec->integer : 10;
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, connect_to);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, total_to);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 1L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);   // 4xx/5xx -> CURLE error, no console spam
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_USERAGENT, com_version->string);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, om_dl_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &b);
    CURLcode ret = curl_easy_perform(curl);
    curl_easy_cleanup(curl);
    if (ret != CURLE_OK || b.oom || !b.buf) {
        if (OM_DBG(OM_DBG_PROVIDER))
            Com_Printf("[online_music] fetch failed (%s): %s\n",
                       b.oom ? "too large" : curl_easy_strerror(ret), url);
        free(b.buf);
        return NULL;
    }
    b.buf[b.len] = 0;
    if (out_len)
        *out_len = (int)b.len;
    if (OM_DBG(OM_DBG_PROVIDER))
        Com_Printf("[online_music] fetched %d bytes: %s\n", (int)b.len, url);
    return b.buf;   // freed by OnlineMusic_FreeText (free)
#else
    if (OM_CONSOLE)
        Com_Printf("[online_music] no HTTP support compiled in (USE_CURL)\n");
    return NULL;
#endif
}

void OnlineMusic_FreeText(char *text)
{
    if (text)
        free(text);     // matches malloc in OnlineMusic_HttpGetText
}

// ---- ranged probe (Range: bytes=0-127) -----------------------------------

#if USE_CURL
typedef struct {
    char range[160];
} om_range_hdr_t;

static size_t om_header_cb(char *buf, size_t sz, size_t n, void *ud)
{
    size_t total = sz * n;
    om_range_hdr_t *h = ud;
    if (total > 14 && om_ci_prefix(buf, "content-range:")) {
        const char *v = buf + 14;
        while (*v == ' ' || *v == '\t')
            v++;
        size_t w = 0;
        while ((size_t)(v - buf) < total && *v != '\r' && *v != '\n' && w + 1 < sizeof(h->range))
            h->range[w++] = *v++;
        h->range[w] = 0;
    }
    return total;
}

static size_t om_sink_cb(char *p, size_t sz, size_t n, void *ud)
{
    (void)p;
    (void)ud;
    return sz * n;
}
#endif

bool OnlineMusic_HttpProbeRange(const char *url, int *out_status,
                                char *out_range, size_t range_sz,
                                char *out_ctype, size_t ctype_sz)
{
    if (out_status)
        *out_status = 0;
    if (out_range && range_sz)
        out_range[0] = 0;
    if (out_ctype && ctype_sz)
        out_ctype[0] = 0;
    if (!OnlineMusic_UrlAllowed(url))
        return false;
#if USE_CURL
    CURL *curl = curl_easy_init();
    if (!curl)
        return false;
    om_range_hdr_t hdr;
    hdr.range[0] = 0;
    long connect_to = cl_music_online_connect_timeout_sec ? cl_music_online_connect_timeout_sec->integer : 5;
    long total_to = cl_music_online_network_timeout_sec ? cl_music_online_network_timeout_sec->integer : 10;
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_RANGE, "0-127");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, connect_to);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, total_to);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, com_version->string);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, om_sink_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, om_header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hdr);
    CURLcode ret = curl_easy_perform(curl);
    long code = 0;
    char *ctype = NULL;
    if (ret == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
        curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &ctype);
    }
    curl_easy_cleanup(curl);
    if (ret != CURLE_OK) {
        if (OM_DBG(OM_DBG_PROVIDER))
            Com_Printf("[online_music] range probe failed: %s (%s)\n", url, curl_easy_strerror(ret));
        return false;
    }
    if (out_status)
        *out_status = (int)code;
    if (out_range && range_sz)
        Q_strlcpy(out_range, hdr.range, range_sz);
    if (out_ctype && ctype_sz && ctype)
        Q_strlcpy(out_ctype, ctype, ctype_sz);
    return true;
#else
    return false;
#endif
}

// ---- diagnostic commands -------------------------------------------------

static bool om_enabled_or_hint(void)
{
    if (cl_music_online_enable && cl_music_online_enable->integer)
        return true;
    if (OM_CONSOLE)
        Com_Printf("Online music is disabled. Set 'cl_music_online_enable 1' first "
                   "(default off, no network until enabled).\n");
    return false;
}

static const char *om_base_url(void)
{
    if (cl_music_online_base_url && cl_music_online_base_url->string[0])
        return cl_music_online_base_url->string;
    return ONLINE_MUSIC_DEFAULT_BASE;
}

static void OnlineMusic_Probe_f(void)
{
    if (!om_enabled_or_hint())
        return;

    const char *base = om_base_url();
    Com_Printf("--- Online Music Probe (%s) ---\n", ONLINE_MUSIC_PROVIDER_NAME);
    Com_Printf("base URL : %s\n", base);
    Com_Printf("provider : %s\n", cl_music_online_provider ? cl_music_online_provider->string : ONLINE_MUSIC_PROVIDER_ID);

    static online_music_genres_t genres;   // large structs -> static, not stack
    static online_music_list_t   listing;
    static online_music_list_t   search;

    if (OnlineMusic_PromodjFetchGenres(base, &genres)) {
        Com_Printf("genres   : %d\n", genres.count);
        int show = genres.count < 8 ? genres.count : 8;
        for (int i = 0; i < show; i++)
            Com_Printf("           %s (%s)\n", genres.items[i].name, genres.items[i].slug);
    } else {
        Com_Printf("genres   : FAILED (offline / parser changed / no genres)\n");
    }

    const char *first_slug = genres.count > 0 ? genres.items[0].slug : "";
    if (OnlineMusic_PromodjFetchListing(base, first_slug, &listing)) {
        Com_Printf("listing  : %d tracks (genre '%s')\n", listing.count, first_slug[0] ? first_slug : "<base>");
        int show = listing.count < 5 ? listing.count : 5;
        for (int i = 0; i < show; i++) {
            const online_music_track_t *t = &listing.tracks[i];
            Com_Printf("           %s%s%s [%s]\n",
                       t->artist[0] ? t->artist : "", t->artist[0] ? " - " : "",
                       t->title, t->styles);
        }
    } else {
        Com_Printf("listing  : FAILED (no tracks parsed)\n");
    }

    if (OnlineMusic_PromodjSearch(base, "trance", &search))
        Com_Printf("search   : OK ('trance' -> %d tracks)\n", search.count);
    else
        Com_Printf("search   : FAILED (catalog search endpoint)\n");

    // resolve + range-test first listed track
    if (listing.count > 0) {
        static online_music_track_t resolved;
        if (OnlineMusic_PromodjResolveTrack(listing.tracks[0].page_url, &resolved)) {
            Com_Printf("resolve  : OK -> %s\n", resolved.stream_url);
            int status = 0;
            char range[160], ctype[96];
            if (OnlineMusic_HttpProbeRange(resolved.stream_url, &status, range, sizeof(range), ctype, sizeof(ctype)))
                Com_Printf("range    : HTTP %d  %s  [%s]%s\n", status, ctype, range,
                           status == 206 ? "  (byte-range OK)" : "");
            else
                Com_Printf("range    : probe failed\n");
        } else {
            Com_Printf("resolve  : FAILED (no prelisten/M3U found)\n");
        }
    }
    Com_Printf("(diagnostic only — no playback started)\n");
}

static void OnlineMusic_ProbeTrack_f(void)
{
    if (!om_enabled_or_hint())
        return;
    if (Cmd_Argc() < 2) {
        Com_Printf("usage: music_online_probe_track <track_page_url>\n");
        return;
    }
    const char *url = Cmd_Argv(1);
    if (!OnlineMusic_UrlAllowed(url) || !OnlineMusic_HostIsPromodj(url)) {
        Com_Printf("rejected: must be an http(s) promodj.com / *.promodj.com track page URL or pdj.cc shortlink\n");
        return;
    }
    static online_music_track_t t;
    if (!OnlineMusic_PromodjResolveTrack(url, &t)) {
        Com_Printf("resolve FAILED for %s\n", url);
        return;
    }
    Com_Printf("--- Track Resolve ---\n");
    Com_Printf("page   : %s\n", t.page_url);
    Com_Printf("artist : %s\n", t.artist);
    Com_Printf("title  : %s\n", t.title);
    Com_Printf("styles : %s\n", t.styles);
    if (t.duration_ms > 0)
        Com_Printf("dur    : %d:%02d\n", t.duration_ms / 60000, (t.duration_ms / 1000) % 60);
    Com_Printf("stream : %s\n", t.stream_url);
    int status = 0;
    char range[160], ctype[96];
    if (OnlineMusic_HttpProbeRange(t.stream_url, &status, range, sizeof(range), ctype, sizeof(ctype)))
        Com_Printf("range  : HTTP %d  %s  [%s]%s\n", status, ctype, range,
                   status == 206 ? "  (byte-range OK)" : "");
    else
        Com_Printf("range  : probe failed\n");
}

static void OnlineMusic_Info_f(void)
{
    Com_Printf("--- Online Music Info (M0: diagnostics only) ---\n");
    Com_Printf("enable=%d provider=%s\n",
               cl_music_online_enable ? cl_music_online_enable->integer : 0,
               cl_music_online_provider ? cl_music_online_provider->string : "");
    Com_Printf("base_url=%s\n", om_base_url());
    /* The startup Intro always plays first and autoplay takes its turn
     * afterwards.  Say which of the two is happening, because "autoplay is
     * broken" and "autoplay is waiting for the Intro" look identical. */
    /* Observed, not configured: the state of the stream itself and what is
     * on it.  Every setting below can be right while the player sits in an
     * error, and a settings dump cannot tell the two apart. */
    {
        static const char *const names[] = {
            "stopped", "loading", "playing", "paused", "ended", "error"
        };
        int st = OnlineMusic_StreamState();
        const online_music_track_t *cur = OnlineMusic_CurrentTrack();
        Com_Printf("stream=%s\n",
                   (st >= 0 && st < (int)q_countof(names)) ? names[st] : "?");
        Com_Printf("position_ms=%d duration_ms=%d  refused batches %u\n",
                   OnlineMusic_StreamPositionMs(), OnlineMusic_StreamDurationMs(),
                   OnlineMusic_StreamRefusedBatches());
        if (cur && cur->page_url[0])
            Com_Printf("track=%s%s%s  <%s>\n",
                       cur->artist[0] ? cur->artist : "",
                       cur->artist[0] ? " - " : "", cur->title, cur->page_url);
        else
            Com_Printf("track=(none)\n");
    }
    Com_Printf("autoplay=%d%s\n",
               cl_music_online_autoplay ? cl_music_online_autoplay->integer : 0,
               OnlineMusic_AutoplayWaitingForIntro()
                 ? "  (waiting: the startup intro is still playing)"
                 : OnlineMusic_AutoplaySpentOnLoad()
                   ? "  (postponed: a map is loaded - it will start at the menu)"
                   : "");
    Com_Printf("volume=%.2f (s_volume stays master)  autopause_game=%d resume_after_game=%d\n",
               cl_music_online_volume ? cl_music_online_volume->value : 0.0f,
               cl_music_online_autopause_game ? cl_music_online_autopause_game->integer : 0,
               cl_music_online_resume_after_game ? cl_music_online_resume_after_game->integer : 0);
    Com_Printf("genre_mode=%d queue_mode=%d end_mode=%d lucky_scope=%d lucky_continuous=%d random=%d\n",
               cl_music_online_genre_mode ? cl_music_online_genre_mode->integer : 0,
               cl_music_online_queue_mode ? cl_music_online_queue_mode->integer : 0,
               cl_music_online_end_mode ? cl_music_online_end_mode->integer : 0,
               cl_music_online_lucky_scope ? cl_music_online_lucky_scope->integer : 0,
               cl_music_online_lucky_continuous ? cl_music_online_lucky_continuous->integer : 0,
               cl_music_online_random ? cl_music_online_random->integer : 0);
    Com_Printf("preferred_genres='%s'\n",
               cl_music_online_preferred_genres ? cl_music_online_preferred_genres->string : "");
    Com_Printf("overlay: alpha=%.2f scale=%.2f compact=%d show_styles=%d\n",
               cl_music_online_overlay_alpha ? cl_music_online_overlay_alpha->value : 0.0f,
               cl_music_online_overlay_scale ? cl_music_online_overlay_scale->value : 0.0f,
               cl_music_online_overlay_compact ? cl_music_online_overlay_compact->integer : 0,
               cl_music_online_overlay_show_styles ? cl_music_online_overlay_show_styles->integer : 0);
    Com_Printf("demo profile: enable=%d volume=%.2f pause_with_demo=%d\n",
               cl_demoplayer_music_online_enable ? cl_demoplayer_music_online_enable->integer : 0,
               cl_demoplayer_music_online_volume ? cl_demoplayer_music_online_volume->value : 0.0f,
               cl_demoplayer_music_online_pause_with_demo ? cl_demoplayer_music_online_pause_with_demo->integer : 0);
    Com_Printf("console_status=%d debug=%d\n",
               cl_music_online_console_status ? cl_music_online_console_status->integer : 0,
               cl_music_online_debug ? cl_music_online_debug->integer : 0);
}

// ---- M1 playback commands ------------------------------------------------

static void OnlineMusic_Play_f(void)
{
    if (!om_enabled_or_hint())
        return;
    if (Cmd_Argc() >= 2) {
        const char *url = Cmd_Argv(1);
        if (!OnlineMusic_UrlAllowed(url) || !OnlineMusic_HostIsPromodj(url)) {
            if (OM_CONSOLE)
                Com_Printf("usage: music_online_play <promodj track-page URL or pdj.cc shortlink>  (or no arg to resume)\n");
            return;
        }
        if (OnlineMusic_PlayUrlAsync(url)) {
            if (OM_CONSOLE)
                Com_Printf("online music: resolving in background: %s\n", url);
        }
    } else {
        if (OnlineMusic_StreamState()==2 || OnlineMusic_StreamState()==3)
            OnlineMusic_ClaimExplicitPlayback();
        OnlineMusic_StreamPause(false);     // resume if paused
    }
}

static void OnlineMusic_Pause_f(void)
{
    OnlineMusic_ClaimExplicitPlayback();
    OnlineMusic_StreamTogglePause();
}

static void OnlineMusic_Stop_f(void)
{
    OnlineMusic_StopAll();
    if (OM_CONSOLE)
        Com_Printf("online music stopped\n");
}

static void OnlineMusic_Volume_f(void)
{
    if (Cmd_Argc() >= 2)
        Cvar_Set("cl_music_online_volume", Cmd_Argv(1));
    if (OM_CONSOLE)
        Com_Printf("cl_music_online_volume = %.2f (s_volume stays master)\n",
                   cl_music_online_volume ? cl_music_online_volume->value : 0.0f);
}

// TZ §6: named-value queue/end mode commands (also settable via the cvars/menu).
static void OnlineMusic_QueueMode_f(void)
{
    static const char *const names[] = { "sequential", "roulette" };
    if (Cmd_Argc() >= 2) {
        const char *a = Cmd_Argv(1);
        int v = -1;
        for (int i = 0; i < 2; i++) if (!Q_stricmp(a, names[i])) v = i;
        if (v < 0 && (a[0] == '0' || a[0] == '1') && !a[1]) v = a[0] - '0';
        if (v < 0) {
            if (OM_CONSOLE)
                Com_Printf("usage: music_online_queue_mode <sequential|roulette>\n");
            return;
        }
        if (cl_music_online_queue_mode) Cvar_SetValue(cl_music_online_queue_mode, (float)v, FROM_CONSOLE);
    }
    int cur = cl_music_online_queue_mode ? cl_music_online_queue_mode->integer : 0;
    if (cur < 0 || cur > 1) cur = 0;
    if (OM_CONSOLE)
        Com_Printf("cl_music_online_queue_mode = %d (%s)\n", cur, names[cur]);
}

static void OnlineMusic_EndMode_f(void)
{
    static const char *const names[] = { "stop", "repeat_all", "repeat_one" };
    if (Cmd_Argc() >= 2) {
        const char *a = Cmd_Argv(1);
        int v = -1;
        for (int i = 0; i < 3; i++) if (!Q_stricmp(a, names[i])) v = i;
        if (v < 0 && a[0] >= '0' && a[0] <= '2' && !a[1]) v = a[0] - '0';
        if (v < 0) {
            if (OM_CONSOLE)
                Com_Printf("usage: music_online_end_mode <stop|repeat_all|repeat_one>\n");
            return;
        }
        if (cl_music_online_end_mode) Cvar_SetValue(cl_music_online_end_mode, (float)v, FROM_CONSOLE);
    }
    int cur = cl_music_online_end_mode ? cl_music_online_end_mode->integer : 0;
    if (cur < 0 || cur > 2) cur = 0;
    if (OM_CONSOLE)
        Com_Printf("cl_music_online_end_mode = %d (%s)\n", cur, names[cur]);
}

// ---- effective profile (normal game vs demo-player online-music) ---------
// The demo profile is active during demo playback when its master is on; then
// the streaming + overlay read the cl_demoplayer_music_online_* cvars instead of
// the normal cl_music_online_* ones. This NEVER touches cl_demoplayer_volume
// (the unrelated demo playback audio volume).

bool OnlineMusic_DemoPlaying(void)
{
    return cls.demo.playback || MVD_IsDemoPlaying();
}

bool OnlineMusic_DemoProfileActive(void)
{
    return OnlineMusic_DemoPlaying() &&
           cl_demoplayer_music_online_enable && cl_demoplayer_music_online_enable->integer;
}

bool OnlineMusic_DemoPaused(void)
{
    // mirror CL_UpdateDemoAudioPause(): only while a demo is active, OR the demo
    // pause reasons (sv_paused for .dm2, MVD pause). Not ordinary SP/menu pause.
    static cvar_t *om_sv_paused;
    if (cls.state != ca_active || !OnlineMusic_DemoPlaying())
        return false;
    if (MVD_IsDemoPaused())
        return true;
    if (!om_sv_paused)
        om_sv_paused = Cvar_FindVar("sv_paused");
    return om_sv_paused && om_sv_paused->integer != 0;
}

#define OM_EFF(field) (OnlineMusic_DemoProfileActive() \
    ? cl_demoplayer_music_online_##field : cl_music_online_##field)

cvar_t *OnlineMusic_EffVolume(void)          { return OM_EFF(volume); }
cvar_t *OnlineMusic_EffBaseUrl(void)         { return OM_EFF(base_url); }
cvar_t *OnlineMusic_EffPreferredGenres(void) { return OM_EFF(preferred_genres); }
cvar_t *OnlineMusic_EffGenreMode(void)       { return OM_EFF(genre_mode); }
cvar_t *OnlineMusic_EffRandom(void)          { return OM_EFF(random); }
cvar_t *OnlineMusic_EffAutoplayResults(void) { return OM_EFF(autoplay_results); }
cvar_t *OnlineMusic_EffQueueMode(void)       { return OM_EFF(queue_mode); }
cvar_t *OnlineMusic_EffEndMode(void)
{
    // A musical preset supplies its normal-profile repeat mode explicitly.
    return OnlineMusic_ExplicitPlaybackActive() ? cl_music_online_end_mode : OM_EFF(end_mode);
}
cvar_t *OnlineMusic_EffLuckyScope(void)      { return OM_EFF(lucky_scope); }
cvar_t *OnlineMusic_EffLuckyContinuous(void) { return OM_EFF(lucky_continuous); }

float OnlineMusic_EffectiveVolume(void)
{
    cvar_t *v = OnlineMusic_EffVolume();
    return v ? v->value : 0.70f;
}

// ---- lifecycle -----------------------------------------------------------

void OnlineMusic_Init(void)
{
    const int local_flags  = CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL;
    const int global_flags = CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL;

    // 5.1 core game/mod profile (mod-local)
    cl_music_online_enable              = Cvar_Get("cl_music_online_enable", "0", local_flags);
    cl_music_online_provider            = Cvar_Get("cl_music_online_provider", ONLINE_MUSIC_PROVIDER_ID, local_flags);
    cl_music_online_base_url            = Cvar_Get("cl_music_online_base_url", ONLINE_MUSIC_DEFAULT_BASE, local_flags);
    cl_music_online_volume              = Cvar_Get("cl_music_online_volume", "0.70", local_flags);
    cl_music_online_autoplay            = Cvar_Get("cl_music_online_autoplay", "0", local_flags);
    MusicViz_Init();
    cl_music_online_autopause_game      = Cvar_Get("cl_music_online_autopause_game", "1", local_flags);
    cl_music_online_resume_after_game   = Cvar_Get("cl_music_online_resume_after_game", "1", local_flags);
    cl_music_online_preferred_genres    = Cvar_Get("cl_music_online_preferred_genres", "", local_flags);
    cl_music_online_genre_mode          = Cvar_Get("cl_music_online_genre_mode", "0", local_flags);
    cl_music_online_random              = Cvar_Get("cl_music_online_random", "0", local_flags);
    cl_music_online_autoplay_results    = Cvar_Get("cl_music_online_autoplay_results", "0", local_flags);
    cl_music_online_queue_mode          = Cvar_Get("cl_music_online_queue_mode", "0", local_flags);
    cl_music_online_end_mode            = Cvar_Get("cl_music_online_end_mode", "0", local_flags);
    cl_music_online_lucky_scope         = Cvar_Get("cl_music_online_lucky_scope", "0", local_flags);
    cl_music_online_lucky_continuous    = Cvar_Get("cl_music_online_lucky_continuous", "1", local_flags);
    cl_music_online_buffer_seconds      = Cvar_Get("cl_music_online_buffer_seconds", "12", local_flags);
    cl_music_online_network_timeout_sec = Cvar_Get("cl_music_online_network_timeout_sec", "10", local_flags);
    cl_music_online_connect_timeout_sec = Cvar_Get("cl_music_online_connect_timeout_sec", "5", local_flags);
    cl_music_online_max_track_minutes   = Cvar_Get("cl_music_online_max_track_minutes", "180", local_flags);
    cl_music_online_allow_m3u_fallback  = Cvar_Get("cl_music_online_allow_m3u_fallback", "1", local_flags);
    cl_music_online_console_status      = Cvar_Get("cl_music_online_console_status", "0", local_flags);

    // 5.2 overlay layout (global UI preference)
    cl_music_online_overlay_alpha       = Cvar_Get("cl_music_online_overlay_alpha", "0.90", global_flags);
    cl_music_online_overlay_scale       = Cvar_Get("cl_music_online_overlay_scale", "1.20", global_flags);
    cl_music_online_overlay_x           = Cvar_Get("cl_music_online_overlay_x", "-2147483648", global_flags);
    cl_music_online_overlay_y           = Cvar_Get("cl_music_online_overlay_y", "-2147483648", global_flags);
    cl_music_online_overlay_w           = Cvar_Get("cl_music_online_overlay_w", "0", global_flags);
    cl_music_online_overlay_h           = Cvar_Get("cl_music_online_overlay_h", "0", global_flags);
    cl_music_online_overlay_compact     = Cvar_Get("cl_music_online_overlay_compact", "0", global_flags);
    cl_music_online_overlay_autohide_sec = Cvar_Get("cl_music_online_overlay_autohide_sec", "0", global_flags);
    cl_music_online_overlay_show_styles = Cvar_Get("cl_music_online_overlay_show_styles", "1", global_flags);

    // 5.3 demo player profile (global, separate viewing workflow)
    cl_demoplayer_music_online_enable           = Cvar_Get("cl_demoplayer_music_online_enable", "0", global_flags);
    cl_demoplayer_music_online_provider         = Cvar_Get("cl_demoplayer_music_online_provider", ONLINE_MUSIC_PROVIDER_ID, global_flags);
    cl_demoplayer_music_online_base_url         = Cvar_Get("cl_demoplayer_music_online_base_url", ONLINE_MUSIC_DEFAULT_BASE, global_flags);
    cl_demoplayer_music_online_volume           = Cvar_Get("cl_demoplayer_music_online_volume", "0.70", global_flags);
    cl_demoplayer_music_online_autoplay         = Cvar_Get("cl_demoplayer_music_online_autoplay", "0", global_flags);
    cl_demoplayer_music_online_pause_with_demo  = Cvar_Get("cl_demoplayer_music_online_pause_with_demo", "0", global_flags);
    cl_demoplayer_music_online_preferred_genres = Cvar_Get("cl_demoplayer_music_online_preferred_genres", "", global_flags);
    cl_demoplayer_music_online_genre_mode       = Cvar_Get("cl_demoplayer_music_online_genre_mode", "0", global_flags);
    cl_demoplayer_music_online_random           = Cvar_Get("cl_demoplayer_music_online_random", "0", global_flags);
    cl_demoplayer_music_online_autoplay_results = Cvar_Get("cl_demoplayer_music_online_autoplay_results", "0", global_flags);
    cl_demoplayer_music_online_queue_mode       = Cvar_Get("cl_demoplayer_music_online_queue_mode", "0", global_flags);
    cl_demoplayer_music_online_end_mode         = Cvar_Get("cl_demoplayer_music_online_end_mode", "0", global_flags);
    cl_demoplayer_music_online_lucky_scope      = Cvar_Get("cl_demoplayer_music_online_lucky_scope", "0", global_flags);
    cl_demoplayer_music_online_lucky_continuous = Cvar_Get("cl_demoplayer_music_online_lucky_continuous", "1", global_flags);

    // 5.4 diagnostics (global)
    cl_music_online_debug = Cvar_Get("cl_music_online_debug", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    // M0 diagnostic commands only.  Playback/overlay/menu commands land in
    // M1..M4 — they are NOT registered here so nothing user-facing is a no-op.
    Cmd_AddCommand("music_online_probe", OnlineMusic_Probe_f);
    Cmd_AddCommand("music_online_probe_track", OnlineMusic_ProbeTrack_f);
    Cmd_AddCommand("music_online_info", OnlineMusic_Info_f);

    // M1 streaming playback commands (play a resolved track / pause / stop /
    // volume).  next/prev/results/lucky/overlay land in M2 (need result lists
    // + overlay), so they are NOT registered here — no user-facing no-ops.
    Cmd_AddCommand("music_online_play", OnlineMusic_Play_f);
    Cmd_AddCommand("music_online_pause", OnlineMusic_Pause_f);
    Cmd_AddCommand("music_online_stop", OnlineMusic_Stop_f);
    Cmd_AddCommand("music_online_volume", OnlineMusic_Volume_f);
    Cmd_AddCommand("music_online_queue_mode", OnlineMusic_QueueMode_f);  // TZ §6
    Cmd_AddCommand("music_online_end_mode", OnlineMusic_EndMode_f);      // TZ §6
}

void OnlineMusic_Shutdown(void)
{
    OnlineMusic_StreamShutdown();   // join worker, free decode + RAM buffer
}
