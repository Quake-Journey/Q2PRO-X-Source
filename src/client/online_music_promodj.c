/*
Copyright (C) 2026 Q2PRO-X

online_music_promodj.c — PROMODJ provider HTML parser for the online music
feature.  Phase M0: parse genres / listings / search results and resolve a
track page to a seekable MP3 stream URL.  No playback here.

Ported from the validated Node probe (research/promodj_online_player_probe).
Parsing is intentionally tolerant string scanning, not a real HTML parser; the
PROMODJ catalog pages are simple and unauthenticated.  All network goes through
OnlineMusic_HttpGetText (blocking, size-capped) — M0 diagnostics only.
*/

#include "client.h"
#include "online_music.h"

extern cvar_t *cl_music_online_debug;
extern cvar_t *cl_music_online_console_status;

#define OM_CONSOLE (cl_music_online_console_status && cl_music_online_console_status->integer)
#define OM_DBG(level) (OM_CONSOLE && cl_music_online_debug && cl_music_online_debug->integer >= (level))

// ---- small string helpers ------------------------------------------------

static char om_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

// case-insensitive substring search (NUL-terminated haystack)
static const char *ci_strstr(const char *hay, const char *needle)
{
    if (!*needle)
        return hay;
    for (; *hay; hay++) {
        const char *h = hay, *n = needle;
        while (*h && *n && om_lower(*h) == om_lower(*n)) {
            h++;
            n++;
        }
        if (!*n)
            return hay;
    }
    return NULL;
}

static bool ci_prefix(const char *s, const char *prefix)
{
    while (*prefix) {
        if (om_lower(*s++) != om_lower(*prefix++))
            return false;
    }
    return true;
}

// decode a handful of HTML entities in place (shrinks or keeps length)
static void decode_entities(char *s)
{
    char *r = s, *w = s;
    while (*r) {
        if (*r != '&') {
            *w++ = *r++;
            continue;
        }
        if (ci_prefix(r, "&amp;"))       { *w++ = '&';  r += 5; }
        else if (ci_prefix(r, "&quot;")) { *w++ = '"';  r += 6; }
        else if (ci_prefix(r, "&apos;")) { *w++ = '\''; r += 6; }
        else if (ci_prefix(r, "&#039;")) { *w++ = '\''; r += 6; }
        else if (ci_prefix(r, "&lt;"))   { *w++ = '<';  r += 4; }
        else if (ci_prefix(r, "&gt;"))   { *w++ = '>';  r += 4; }
        else if (ci_prefix(r, "&nbsp;")) { *w++ = ' ';  r += 6; }
        else if (r[1] == '#') {
            // numeric entity &#NNN; or &#xHH;  -> UTF-8
            int base = 10, cp = 0;
            char *p = r + 2;
            if (*p == 'x' || *p == 'X') { base = 16; p++; }
            char *digits = p;
            while (*p && *p != ';') p++;
            if (*p == ';' && p > digits) {
                cp = (int)strtol(digits, NULL, base);
                if (cp > 0 && cp < 0x110000) {
                    // minimal UTF-8 encode
                    if (cp < 0x80) {
                        *w++ = (char)cp;
                    } else if (cp < 0x800) {
                        *w++ = (char)(0xC0 | (cp >> 6));
                        *w++ = (char)(0x80 | (cp & 0x3F));
                    } else if (cp < 0x10000) {
                        *w++ = (char)(0xE0 | (cp >> 12));
                        *w++ = (char)(0x80 | ((cp >> 6) & 0x3F));
                        *w++ = (char)(0x80 | (cp & 0x3F));
                    } else {
                        *w++ = (char)(0xF0 | (cp >> 18));
                        *w++ = (char)(0x80 | ((cp >> 12) & 0x3F));
                        *w++ = (char)(0x80 | ((cp >> 6) & 0x3F));
                        *w++ = (char)(0x80 | (cp & 0x3F));
                    }
                    r = p + 1;
                    continue;
                }
            }
            *w++ = *r++;  // malformed, keep '&'
        } else {
            *w++ = *r++;
        }
    }
    *w = 0;
}

// strip tags from [src,src+len), collapse whitespace, decode entities -> dst
static void strip_tags(char *dst, size_t dstsz, const char *src, size_t len)
{
    size_t w = 0;
    bool in_tag = false, prev_space = true;
    for (size_t i = 0; i < len && w + 1 < dstsz; i++) {
        char c = src[i];
        if (c == '<') { in_tag = true; continue; }
        if (c == '>') { in_tag = false; continue; }
        if (in_tag)
            continue;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (prev_space)
                continue;
            dst[w++] = ' ';
            prev_space = true;
        } else {
            dst[w++] = c;
            prev_space = false;
        }
    }
    // trim trailing space
    while (w > 0 && dst[w - 1] == ' ')
        w--;
    dst[w] = 0;
    decode_entities(dst);
}

// URL-encode (RFC3986 unreserved kept, rest %XX). src is UTF-8 bytes.
static void url_encode(char *dst, size_t dstsz, const char *src)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t w = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p && w + 4 < dstsz; p++) {
        unsigned char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            dst[w++] = (char)c;
        } else {
            dst[w++] = '%';
            dst[w++] = hex[c >> 4];
            dst[w++] = hex[c & 15];
        }
    }
    dst[w] = 0;
}

// origin ("https://promodj.com") from a base URL; falls back to default host
static void url_origin(char *dst, size_t dstsz, const char *base)
{
    const char *scheme_end = strstr(base, "://");
    if (scheme_end) {
        const char *host = scheme_end + 3;
        char host_lc[256];
        size_t hw = 0;
        const char *h = host;
        while (*h && *h != '/' && *h != ':' && *h != '?' && hw + 1 < sizeof(host_lc)) {
            char c = *h++;
            host_lc[hw++] = om_lower(c);
        }
        host_lc[hw] = 0;
        if (!strcmp(host_lc, "pdj.cc") || !strcmp(host_lc, "www.pdj.cc")) {
            Q_strlcpy(dst, "https://promodj.com", dstsz);
            return;
        }
        const char *slash = strchr(host, '/');
        size_t n = slash ? (size_t)(slash - base) : strlen(base);
        if (n + 1 < dstsz) {
            memcpy(dst, base, n);
            dst[n] = 0;
            return;
        }
    }
    Q_strlcpy(dst, "https://promodj.com", dstsz);
}

// canonical track url: absolutize against host, strip query/hash
static void canonical_track_url(char *dst, size_t dstsz, const char *href, const char *origin)
{
    char tmp[1024];
    if (ci_prefix(href, "http://") || ci_prefix(href, "https://"))
        Q_strlcpy(tmp, href, sizeof(tmp));
    else
        Q_snprintf(tmp, sizeof(tmp), "%s%s%s", origin, href[0] == '/' ? "" : "/", href);
    char *q = strpbrk(tmp, "?#");
    if (q)
        *q = 0;
    Q_strlcpy(dst, tmp, dstsz);
}

static void split_artist_title(const char *display, char *artist, size_t asz, char *title, size_t tsz)
{
    const char *sep = strstr(display, " - ");
    if (sep && sep > display) {
        size_t an = (size_t)(sep - display);
        if (an >= asz) an = asz - 1;
        memcpy(artist, display, an);
        artist[an] = 0;
        Q_strlcpy(title, sep + 3, tsz);
    } else {
        artist[0] = 0;
        Q_strlcpy(title, display, tsz);
    }
}

static const char *const KNOWN_STYLES[] = {
    "Progressive House", "Progressive Trance", "Melodic Techno", "Hard Techno",
    "Electro House", "Club House", "Deep House", "Afro House", "Slap House",
    "Russian Pop", "Hip-hop/Rap", "Drum & Bass", "Nu Jazz", "Downtempo",
    "Trance", "House", "Techno", "Dubstep", "Pop", "Instrumental", "Ambient",
    "Chillout", "Rock", "Jazz", "Lo-Fi",
};

static void guess_styles(char *dst, size_t dstsz, const char *text)
{
    dst[0] = 0;
    int found = 0;
    for (size_t i = 0; i < q_countof(KNOWN_STYLES) && found < 4; i++) {
        if (ci_strstr(text, KNOWN_STYLES[i])) {
            if (dst[0])
                Q_strlcat(dst, ", ", dstsz);
            Q_strlcat(dst, KNOWN_STYLES[i], dstsz);
            found++;
        }
    }
}

// best-effort "M:SS" or "H:MM:SS" duration scan within text
static void scan_duration(char *dst, size_t dstsz, const char *text)
{
    dst[0] = 0;
    for (const char *p = text; *p; p++) {
        if (p[0] >= '0' && p[0] <= '9') {
            const char *s = p;
            int colons = 0, digits = 0;
            while ((*p >= '0' && *p <= '9') || *p == ':') {
                if (*p == ':') colons++;
                else digits++;
                p++;
            }
            size_t n = (size_t)(p - s);
            if (colons >= 1 && colons <= 2 && digits >= 3 && n < dstsz) {
                memcpy(dst, s, n);
                dst[n] = 0;
                return;
            }
            if (!*p)
                break;
        }
    }
}

// "M:SS" / "H:MM:SS" -> milliseconds (0 if unparseable)
static int om_duration_to_ms(const char *s)
{
    int parts[3] = { 0, 0, 0 }, n = 0;
    const char *p = s;
    while (*p && n < 3) {
        parts[n++] = atoi(p);
        const char *c = strchr(p, ':');
        if (!c)
            break;
        p = c + 1;
    }
    int secs = (n == 3) ? parts[0] * 3600 + parts[1] * 60 + parts[2]
             : (n == 2) ? parts[0] * 60 + parts[1]
             : parts[0];
    return secs * 1000;
}

// ---- anchor tokenizer ----------------------------------------------------

// find next <a ...>inner</a>; returns pointer just past </a> or NULL.
// fills href (raw attr value) and a pointer/len to inner html (not copied).
static const char *next_anchor(const char *p, char *href, size_t hrefsz,
                               const char **inner, size_t *inner_len)
{
    while ((p = ci_strstr(p, "<a")) != NULL) {
        const char *tag = p;
        // ensure it's an <a> tag (next char is space or >)
        char after = p[2];
        if (after != ' ' && after != '\t' && after != '\n' && after != '\r' && after != '>') {
            p += 2;
            continue;
        }
        const char *tag_end = strchr(tag, '>');
        if (!tag_end) {
            return NULL;
        }
        // find href= inside the tag
        href[0] = 0;
        const char *h = ci_strstr(tag, "href");
        if (h && h < tag_end) {
            h += 4;
            while (*h == ' ' || *h == '=' || *h == '\t') h++;
            char quote = 0;
            if (*h == '"' || *h == '\'') { quote = *h; h++; }
            size_t w = 0;
            while (*h && w + 1 < hrefsz) {
                if (quote ? (*h == quote) : (*h == ' ' || *h == '>'))
                    break;
                href[w++] = *h++;
            }
            href[w] = 0;
        }
        const char *close = ci_strstr(tag_end + 1, "</a>");
        if (!close) {
            return NULL;
        }
        *inner = tag_end + 1;
        *inner_len = (size_t)(close - (tag_end + 1));
        return close + 4;
    }
    return NULL;
}

// match "/music/<slug>" optionally with host; slug = [a-z0-9_-], no extra '/'
static bool match_genre_slug(const char *href, char *slug, size_t slugsz)
{
    const char *m = ci_strstr(href, "/music/");
    if (!m)
        return false;
    m += 7;
    size_t w = 0;
    while (*m && w + 1 < slugsz) {
        char c = *m;
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
            slug[w++] = c;
            m++;
        } else {
            break;
        }
    }
    slug[w] = 0;
    // reject if followed by another path char (means deeper path, not a genre)
    if (*m == '/' )
        return false;
    return w > 0;
}

// match "/tracks/<id>/"; capture id
static bool match_track_id(const char *href, char *id, size_t idsz)
{
    const char *m = ci_strstr(href, "/tracks/");
    if (!m)
        return false;
    m += 8;
    size_t w = 0;
    while (*m >= '0' && *m <= '9' && w + 1 < idsz)
        id[w++] = *m++;
    id[w] = 0;
    return w > 0 && *m == '/';
}

/* promodj gives every track three anchors: the title, a "?play=1" link whose
 * text is the play counter, and a "#comments" link whose text is an icon.  The
 * query and fragment are stripped before the dedupe, so normally the title link
 * wins - but only because it comes first.  A row that arrives the other way
 * round would be listed as a track called "67". */
static bool plausible_track_title(const char *s)
{
    int letters = 0, len = 0;
    for (const char *p = s; *p; p++, len++) {
        unsigned char c = (unsigned char)*p;
        if (c > 127 || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))
            letters++;
    }
    return len >= 3 && letters > 0;
}

// ---- listing / genre parsing ---------------------------------------------

static void parse_genres(const char *html, const char *base, online_music_genres_t *out)
{
    char origin[256];
    url_origin(origin, sizeof(origin), base);
    const char *p = html, *inner;
    size_t inner_len;
    char href[1024];
    out->count = 0;
    while (out->count < ONLINE_MUSIC_MAX_GENRES &&
           (p = next_anchor(p, href, sizeof(href), &inner, &inner_len)) != NULL) {
        char slug[64];
        if (!match_genre_slug(href, slug, sizeof(slug)))
            continue;
        // dedupe
        bool dup = false;
        for (int i = 0; i < out->count; i++) {
            if (!strcmp(out->items[i].slug, slug)) { dup = true; break; }
        }
        if (dup)
            continue;
        char name[96];
        strip_tags(name, sizeof(name), inner, inner_len);
        if (!name[0])
            continue;
        Q_strlcpy(out->items[out->count].slug, slug, sizeof(out->items[0].slug));
        Q_strlcpy(out->items[out->count].name, name, sizeof(out->items[0].name));
        out->count++;
    }
}

static void parse_tracks(const char *html, const char *base, online_music_list_t *out)
{
    char origin[256];
    url_origin(origin, sizeof(origin), base);
    const char *p = html, *inner;
    size_t inner_len;
    char href[1024];
    out->count = 0;
    while (out->count < ONLINE_MUSIC_MAX_TRACKS) {
        const char *next = next_anchor(p, href, sizeof(href), &inner, &inner_len);
        if (!next)
            break;
        char id[32];
        if (!match_track_id(href, id, sizeof(id))) {
            p = next;
            continue;
        }
        char url[512];
        canonical_track_url(url, sizeof(url), href, origin);
        // dedupe by canonical url
        bool dup = false;
        for (int i = 0; i < out->count; i++) {
            if (!strcmp(out->tracks[i].page_url, url)) { dup = true; break; }
        }
        if (dup) {
            p = next;
            continue;
        }
        char display[256];
        strip_tags(display, sizeof(display), inner, inner_len);
        if (!plausible_track_title(display)) {
            p = next;
            continue;
        }
        online_music_track_t *t = &out->tracks[out->count];
        memset(t, 0, sizeof(*t));
        Q_strlcpy(t->provider, ONLINE_MUSIC_PROVIDER_ID, sizeof(t->provider));
        Q_strlcpy(t->track_id, id, sizeof(t->track_id));
        Q_strlcpy(t->page_url, url, sizeof(t->page_url));
        split_artist_title(display, t->artist, sizeof(t->artist), t->title, sizeof(t->title));
        // duration/styles from a stripped window after this anchor
        char window[4096];
        size_t wlen = strlen(next);
        if (wlen > 4000) wlen = 4000;
        strip_tags(window, sizeof(window), next, wlen);
        char dur[16];
        scan_duration(dur, sizeof(dur), window);
        if (dur[0])
            t->duration_ms = om_duration_to_ms(dur);
        guess_styles(t->styles, sizeof(t->styles), window);
        out->count++;
        p = next;
    }
}

// ---- resolve track page to a stream URL ----------------------------------

static bool find_mp3_url_kind(const char *html, const char *origin,
                              const char *kind, char *out, size_t outsz)
{
    const char *best = NULL;
    size_t best_len = 0;
    bool best_hq = true;
    const char *p = html;
    while ((p = ci_strstr(p, kind)) != NULL) {
        // must be followed by digits/ and end with .mp3
        const char *s = p;
        // back up not needed; capture until a delimiter
        const char *e = s;
        while (*e && *e != '"' && *e != '\'' && *e != '<' && *e != '>' && *e != ' ' && *e != '\\')
            e++;
        size_t len = (size_t)(e - s);
        // require ".mp3" within
        bool is_mp3 = (len > 4) && ci_strstr(s, ".mp3") && (ci_strstr(s, ".mp3") < e);
        if (is_mp3 && len < 900) {
            bool hq = ci_strstr(s, "?hq=1") && (ci_strstr(s, "?hq=1") < e);
            if (!best || (best_hq && !hq)) {
                best = s;
                best_len = len;
                best_hq = hq;
                if (!hq)
                    break; // prefer first non-hq
            }
        }
        p = e > p ? e : p + 1;
    }
    if (!best)
        return false;
    char raw[1024];
    if (best_len >= sizeof(raw)) best_len = sizeof(raw) - 1;
    memcpy(raw, best, best_len);
    raw[best_len] = 0;
    if (ci_prefix(raw, "http://") || ci_prefix(raw, "https://"))
        Q_strlcpy(out, raw, outsz);
    else
        Q_snprintf(out, outsz, "%s/%s", origin, raw);
    return true;
}

// find first "download/<id>/...mp3"; absolutize.  Only real page-provided
// download links are valid; fabricated filenames can return HTML.
static bool find_download_mp3(const char *html, const char *origin, char *out, size_t outsz)
{
    return find_mp3_url_kind(html, origin, "download/", out, outsz);
}

// find first "prelisten/<id>/...mp3" (prefer without ?hq=1); absolutize
static bool find_prelisten(const char *html, const char *origin, char *out, size_t outsz)
{
    return find_mp3_url_kind(html, origin, "prelisten/", out, outsz);
}

static bool find_prelisten_m3u(const char *html, const char *origin, char *out, size_t outsz)
{
    const char *s = ci_strstr(html, "prelisten_m3u/");
    if (!s)
        return false;
    const char *e = s;
    while (*e && *e != '"' && *e != '\'' && *e != '<' && *e != '>' && *e != ' ' && *e != '\\')
        e++;
    if (!ci_strstr(s, ".m3u") || ci_strstr(s, ".m3u") >= e)
        return false;
    char raw[1024];
    size_t len = (size_t)(e - s);
    if (len >= sizeof(raw)) len = sizeof(raw) - 1;
    memcpy(raw, s, len);
    raw[len] = 0;
    if (ci_prefix(raw, "http://") || ci_prefix(raw, "https://"))
        Q_strlcpy(out, raw, outsz);
    else
        Q_snprintf(out, outsz, "%s/%s", origin, raw);
    return true;
}

// extract <meta property="og:title" content="...">
static void parse_meta(const char *html, const char *prop, char *out, size_t outsz)
{
    out[0] = 0;
    const char *p = html;
    while ((p = ci_strstr(p, "<meta")) != NULL) {
        const char *tag_end = strchr(p, '>');
        if (!tag_end)
            return;
        if (ci_strstr(p, prop) && ci_strstr(p, prop) < tag_end) {
            const char *c = ci_strstr(p, "content");
            if (c && c < tag_end) {
                c += 7;
                while (*c == ' ' || *c == '=' || *c == '\t') c++;
                char quote = (*c == '"' || *c == '\'') ? *c++ : 0;
                size_t w = 0;
                while (*c && w + 1 < outsz && (quote ? *c != quote : (*c != ' ' && *c != '>'))) {
                    out[w++] = *c++;
                }
                out[w] = 0;
                decode_entities(out);
                return;
            }
        }
        p = tag_end + 1;
    }
}

// ---- public provider entry points ----------------------------------------

bool OnlineMusic_PromodjFetchGenres(const char *base_url, online_music_genres_t *out)
{
    out->count = 0;
    char *html = OnlineMusic_HttpGetText(base_url, ONLINE_MUSIC_MAX_HTML_BYTES, NULL);
    if (!html) {
        if (OM_DBG(OM_DBG_PROVIDER))
            Com_Printf("[online_music] genre fetch failed: %s\n", base_url);
        return false;
    }
    parse_genres(html, base_url, out);
    OnlineMusic_FreeText(html);
    return out->count > 0;
}

/* Menu fields also accept readable names such as "Dark ambient". PROMODJ's
 * path is /music/dark_ambient; a raw space is not a valid curl URL. Restrict
 * this component so malformed input cannot escape into an unfiltered query. */
static bool normalize_genre_slug(const char *input, char *out, size_t size)
{
    size_t n = 0;
    bool separator = false;
    for (; *input; input++) {
        unsigned char c = (unsigned char)*input;
        if (c == ' ' || c == '\t' || c == '_') {
            separator = n > 0;
            continue;
        }
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
            return false;
        if (n + (separator ? 2 : 1) >= size)
            return false;
        if (separator)
            out[n++] = '_';
        separator = false;
        out[n++] = (char)c;
    }
    out[n] = 0;
    return n > 0;
}

bool OnlineMusic_PromodjFetchListing(const char *base_url, const char *genre_slug, online_music_list_t *out)
{
    out->count = 0;
    char origin[256];
    url_origin(origin, sizeof(origin), base_url);
    char url[640];
    if (genre_slug && genre_slug[0]) {
        char normalized[64];
        if (!normalize_genre_slug(genre_slug, normalized, sizeof(normalized)))
            return false;
        Q_snprintf(url, sizeof(url), "%s/music/%s", origin, normalized);
    } else
        Q_strlcpy(url, base_url, sizeof(url));
    char *html = OnlineMusic_HttpGetText(url, ONLINE_MUSIC_MAX_HTML_BYTES, NULL);
    if (!html)
        return false;
    parse_tracks(html, base_url, out);
    OnlineMusic_FreeText(html);
    return out->count > 0;
}

bool OnlineMusic_PromodjSearch(const char *base_url, const char *query, online_music_list_t *out)
{
    out->count = 0;
    char origin[256];
    url_origin(origin, sizeof(origin), base_url);
    char enc[512];
    url_encode(enc, sizeof(enc), query ? query : "");
    char url[768];
    Q_snprintf(url, sizeof(url), "%s/music?kind=music&styleID=&searchfor=%s", origin, enc);
    char *html = OnlineMusic_HttpGetText(url, ONLINE_MUSIC_MAX_HTML_BYTES, NULL);
    if (!html)
        return false;
    parse_tracks(html, base_url, out);
    OnlineMusic_FreeText(html);
    if (out->count == 0) {
        // fallback: /search?searchfor=  (diagnostic only)
        Q_snprintf(url, sizeof(url), "%s/search?searchfor=%s", origin, enc);
        html = OnlineMusic_HttpGetText(url, ONLINE_MUSIC_MAX_HTML_BYTES, NULL);
        if (html) {
            parse_tracks(html, base_url, out);
            OnlineMusic_FreeText(html);
        }
    }
    return out->count > 0;
}

bool OnlineMusic_PromodjResolveTrack(const char *page_url, online_music_track_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!OnlineMusic_UrlAllowed(page_url) || !OnlineMusic_HostIsPromodj(page_url)) {
        if (OM_DBG(OM_DBG_LIFECYCLE))
            Com_Printf("[online_music] resolve rejected (host/scheme): %s\n", page_url);
        return false;
    }
    char origin[256];
    url_origin(origin, sizeof(origin), page_url);
    char *html = OnlineMusic_HttpGetText(page_url, ONLINE_MUSIC_MAX_HTML_BYTES, NULL);
    if (!html)
        return false;

    Q_strlcpy(out->provider, ONLINE_MUSIC_PROVIDER_ID, sizeof(out->provider));
    Q_strlcpy(out->page_url, page_url, sizeof(out->page_url));
    Q_strlcpy(out->format, "mp3", sizeof(out->format));
    match_track_id(page_url, out->track_id, sizeof(out->track_id));

    char og[512];
    parse_meta(html, "og:title", og, sizeof(og));
    if (og[0])
        split_artist_title(og, out->artist, sizeof(out->artist), out->title, sizeof(out->title));

    parse_meta(html, "og:video:duration", og, sizeof(og));
    if (og[0]) {
        double secs = atof(og);
        if (secs > 0)
            out->duration_ms = (int)(secs * 1000.0);
    }

    // styles from <span ... styles ...>...</span>, with a code-sanity reject and
    // a KNOWN_STYLES guess fallback — the bare word "styles" also appears in the
    // page's inline JS, so a naive first-match grabs script text.
    out->styles[0] = 0;
    for (const char *p = html; (p = ci_strstr(p, "<span")) != NULL; ) {
        const char *gt = strchr(p, '>');
        if (!gt)
            break;
        bool in_class = false;
        for (const char *q = p; q + 6 <= gt; q++) {
            if (ci_prefix(q, "styles")) { in_class = true; break; }
        }
        if (in_class) {
            const char *end = ci_strstr(gt, "</span>");
            if (end && end > gt) {
                strip_tags(out->styles, sizeof(out->styles), gt + 1, (size_t)(end - gt - 1));
                if (out->styles[0] && !strpbrk(out->styles, ";{}()=<"))
                    break;              // looks like real style text
                out->styles[0] = 0;     // JS/markup leaked -> reject, keep scanning
            }
        }
        p = gt + 1;
    }
    if (!out->styles[0]) {
        char head[8192];
        size_t hl = strlen(html);
        strip_tags(head, sizeof(head), html, hl > 65536 ? 65536 : hl);
        guess_styles(out->styles, sizeof(out->styles), head);
    }

    bool ok = false;
    if (find_download_mp3(html, origin, out->stream_url, sizeof(out->stream_url))) {
        ok = true;
        if (OM_DBG(OM_DBG_PROVIDER))
            Com_Printf("[online_music] resolved fast download stream: %s\n", out->stream_url);
    }

    if (!ok) {
        ok = find_prelisten(html, origin, out->stream_url, sizeof(out->stream_url));
        if (ok && OM_DBG(OM_DBG_PROVIDER))
            Com_Printf("[online_music] resolved prelisten stream: %s\n", out->stream_url);
    }
    char m3u[1024];
    if (!ok && find_prelisten_m3u(html, origin, m3u, sizeof(m3u))) {
        OnlineMusic_FreeText(html);
        // fetch m3u, take first http(s) line, must be promodj host
        char *m3u_text = OnlineMusic_HttpGetText(m3u, ONLINE_MUSIC_MAX_M3U_BYTES, NULL);
        if (m3u_text) {
            char *save = NULL;
            for (char *line = strtok_r(m3u_text, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
                while (*line == ' ' || *line == '\t') line++;
                if (ci_prefix(line, "http://") || ci_prefix(line, "https://")) {
                    if (OnlineMusic_HostIsPromodj(line)) {
                        Q_strlcpy(out->stream_url, line, sizeof(out->stream_url));
                        ok = true;
                    }
                    break;
                }
            }
            OnlineMusic_FreeText(m3u_text);
        }
        return ok && out->stream_url[0];
    }

    OnlineMusic_FreeText(html);
    return ok && out->stream_url[0];
}
