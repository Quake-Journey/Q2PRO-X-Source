/*
 * Q2PRO-X Console Inline Cvar Info — dispatcher.
 *
 * Registry-based lookup with two companion tables (Q2PRO base and
 * Q2PRO-X) defined in `q2prox_cvar_info_q2pro.c` and
 * `q2prox_cvar_info_q2prox.c`. This translation unit only provides
 * the lookup and the colourised printer hook that `Cvar_Command`
 * calls from common/cvar.c.
 *
 * Six distinct console colours are used on one logical output block,
 * made possible by Q2PRO-X's per-character console colour extension
 * in `console.c`:
 *   - default       : standard `"name" is "value"` output
 *   - COLOR_GREEN   : desc: ...
 *   - COLOR_CYAN    : values: ...
 *   - COLOR_YELLOW  : [source: Q2PRO]                (documented in client.asciidoc only)
 *   - COLOR_RED     : [source: Q2PRO-server]         (documented in server.asciidoc only)
 *   - COLOR_BLUE    : [source: Q2PRO-client/server]  (documented in BOTH doc files)
 *   - COLOR_MAGENTA : [source: Q2PRO-X]              (our additions)
 *
 * The source colour differs per origin so each cvar family is visible
 * at a glance, per TZ §UX-format.
 *
 * When the cvar name is not in either registry, the function prints
 * nothing and `Cvar_Command` proceeds unchanged.
 */

#include "client.h"
#include "q2prox_cvar_info.h"

/* A row named "prefix<placeholder>" with ONE trailing placeholder documents a
 * lazily created family (cl_vis_player_model_color_<model>: one cvar per
 * player model, custom models included).  Placeholders in the middle of a
 * name never match. */
static const q2prox_cvar_info_t *q2prox_cvar_info_family(const q2prox_cvar_info_t *table,
                                                         int count, const char *name)
{
    for (int i = 0; i < count; i++) {
        const char *row = table[i].name;
        const char *ph = strchr(row, '<');
        size_t len;

        if (!ph || ph == row || strchr(ph + 1, '<'))
            continue;
        if (strchr(ph, '>') != row + strlen(row) - 1)
            continue;
        len = (size_t)(ph - row);
        if (!strncmp(name, row, len) && name[len])
            return &table[i];
    }
    return NULL;
}

static const q2prox_cvar_info_t *(*q2prox_cvar_info_dynamic)(const char *name);

void Q2PROX_CvarInfo_SetDynamicProvider(const q2prox_cvar_info_t *(*provider)(const char *name))
{
    q2prox_cvar_info_dynamic = provider;
}

static const q2prox_cvar_info_t *q2prox_cvar_info_find(const char *name)
{
    const q2prox_cvar_info_t *info;

    if (!name)
        return NULL;

    /* Q2PRO-X entries first — they win if a name somehow appears in
     * both tables (should not happen, but matters for stability as
     * the Q2PRO table grows). */
    for (int i = 0; i < q2prox_cvar_info_q2prox_count; i++) {
        if (!strcmp(q2prox_cvar_info_q2prox[i].name, name))
            return &q2prox_cvar_info_q2prox[i];
    }
    for (int i = 0; i < q2prox_cvar_info_q2pro_count; i++) {
        if (!strcmp(q2prox_cvar_info_q2pro[i].name, name))
            return &q2prox_cvar_info_q2pro[i];
    }
    info = q2prox_cvar_info_family(q2prox_cvar_info_q2prox, q2prox_cvar_info_q2prox_count, name);
    if (!info)
        info = q2prox_cvar_info_family(q2prox_cvar_info_q2pro, q2prox_cvar_info_q2pro_count, name);
    if (!info && q2prox_cvar_info_dynamic)
        info = q2prox_cvar_info_dynamic(name);
    return info;
}

/* Manual word-wrap: emit `text` split at space boundaries so each
 * emitted fragment fits within `max_width` characters. The first
 * fragment is printed with `prefix` (used for the label line), and
 * every subsequent fragment is prefixed with `cont_prefix` so the
 * continuation indentation stays aligned under the label. All
 * newlines and indent characters are produced explicitly here to
 * keep the lines intact — Con_Print's built-in word-wrap would
 * break continuations to column 0 and destroy the alignment. */
static void cb_emit_wrapped(const char *text,
                            const char *prefix,
                            const char *cont_prefix,
                            int max_width)
{
    int prefix_len = (int)strlen(prefix);
    int cont_len   = (int)strlen(cont_prefix);
    int first_room = max_width - prefix_len;
    int cont_room  = max_width - cont_len;
    if (first_room < 16) first_room = 16;   /* guard against tiny consoles */
    if (cont_room  < 16) cont_room  = 16;

    bool first = true;
    const char *p = text;
    int len = (int)strlen(p);
    while (len > 0) {
        int room = first ? first_room : cont_room;
        int take;
        if (len <= room) {
            take = len;
        } else {
            /* find last space at or before `room` */
            take = room;
            while (take > 0 && p[take] != ' ' && p[take - 1] != ' ')
                take--;
            if (take <= 0) take = room;   /* no space found — hard cut */
            /* include the trailing character exactly at `take` if it is
             * not a space; otherwise step back so the space is consumed */
            while (take > 0 && p[take - 1] == ' ')
                take--;
            if (take <= 0) take = room;
        }
        Com_Printf("%s%.*s", first ? prefix : cont_prefix, take, p);
        p   += take;
        len -= take;
        while (*p == ' ') { p++; len--; }   /* skip intervening spaces */
        /* No explicit "\n" here: the prefix / cont_prefix strings both
         * begin with "\n", so the next iteration naturally places the
         * new line break + indent. Emitting another "\n" would produce
         * a blank line between wrapped fragments. */
        first = false;
    }
}

static void cb_print_source(q2prox_cvar_source_t src)
{
    switch (src) {
    case Q2PROX_CVAR_Q2PRO:
        Com_SetColor(COLOR_YELLOW);
        Com_Printf("    [source: Q2PRO]");
        break;
    case Q2PROX_CVAR_Q2PRO_SERVER:
        Com_SetColor(COLOR_RED);
        Com_Printf("    [source: Q2PRO-server]");
        break;
    case Q2PROX_CVAR_Q2PRO_BOTH:
        Com_SetColor(COLOR_BLUE);
        Com_Printf("    [source: Q2PRO-client/server]");
        break;
    case Q2PROX_CVAR_Q2PROX:
        Com_SetColor(COLOR_MAGENTA);
        Com_Printf("    [source: Q2PRO-X]");
        break;
    case Q2PROX_CVAR_RUNTIME:
        Com_SetColor(COLOR_NONE);
        Com_Printf("    [source: runtime]");
        break;
    }
}

/* Q2PRO-X Russian display-localization baseline: pick RU metadata when
 * effectively enabled AND the entry carries a translation, otherwise
 * fall back to EN. NULL-safe on both sides — an empty RU string also
 * falls back to EN so a half-finished translation can't leave a blank
 * description or values block. */
static const char *q2prox_cvar_info_pick_desc(const q2prox_cvar_info_t *info)
{
    if (CL_RussianDisplayEnabled() && info->desc_ru && *info->desc_ru)
        return info->desc_ru;
    return info->desc;
}

static const char *q2prox_cvar_info_pick_values(const q2prox_cvar_info_t *info)
{
    if (CL_RussianDisplayEnabled() && info->values_ru && *info->values_ru)
        return info->values_ru;
    return info->values;
}

void Q2PROX_CvarInfo_PrintSuffix(const char *name)
{
    const q2prox_cvar_info_t *info = q2prox_cvar_info_find(name);
    if (!info)
        return;

    /* Unified multi-line layout for every cvar: the source tag stays
     * on line 1 (together with the default `"name" is "value"` output
     * that `Cvar_Command` already emitted), and the description + values
     * each get their own label-aligned block on the following lines.
     * This replaces the older `single-line vs multi-line` branch — the
     * single-line form looked bad whenever the combined content
     * exceeded the console width, so consistency across all cvars
     * wins. Short cvars cost one extra line but stay readable at any
     * screen width. */
    const char *desc   = q2prox_cvar_info_pick_desc(info);
    const char *values = q2prox_cvar_info_pick_values(info);
    bool has_enum_values = values && strstr(values, " | ") != NULL;

    cb_print_source(info->source);

    /* Consistent indent widths for the label block. */
    #define CB_LABEL_PREFIX "\n    desc:   "
    #define CB_CONT_INDENT  "\n            "
    #define CB_VAL_PREFIX   "\n    values: "

    int wrap_w = Con_GetLineWidth() - 2;   /* small margin */
    if (wrap_w < 60) wrap_w = 60;

    if (desc && *desc) {
        /* Split the description on sentence boundaries first (". "),
         * then inside each sentence fall back to word-wrap so it fits
         * within the current console line width. The leading "\n" lives
         * in the prefix strings so cb_emit_wrapped measures the label
         * visual width correctly (the indent after the newline is what
         * counts). */
        Com_SetColor(COLOR_GREEN);
        const char *p = desc;
        bool first = true;
        while (*p) {
            const char *end = strstr(p, ". ");
            int slen;
            if (end) slen = (int)(end - p) + 1;   /* include the period */
            else     slen = (int)strlen(p);

            char sentence[512];
            if (slen >= (int)sizeof(sentence))
                slen = (int)sizeof(sentence) - 1;
            memcpy(sentence, p, slen);
            sentence[slen] = '\0';

            cb_emit_wrapped(sentence,
                            first ? CB_LABEL_PREFIX : CB_CONT_INDENT,
                            CB_CONT_INDENT,
                            wrap_w);
            first = false;
            if (!end) break;
            p = end + 2;     /* skip ". " */
        }
    }

    if (values && *values) {
        Com_SetColor(COLOR_CYAN);
        if (has_enum_values) {
            /* Split on " | " so each enumerated value prints on its
             * own line — and each item then word-wraps inside its
             * own label-aligned indent block. */
            const char *p = values;
            bool first = true;
            while (*p) {
                const char *end = strstr(p, " | ");
                int ilen = end ? (int)(end - p) : (int)strlen(p);

                char item[384];
                if (ilen >= (int)sizeof(item))
                    ilen = (int)sizeof(item) - 1;
                memcpy(item, p, ilen);
                item[ilen] = '\0';

                cb_emit_wrapped(item,
                                first ? CB_VAL_PREFIX : CB_CONT_INDENT,
                                CB_CONT_INDENT,
                                wrap_w);
                first = false;
                if (!end) break;
                p = end + 3;
            }
        } else {
            cb_emit_wrapped(values, CB_VAL_PREFIX, CB_CONT_INDENT, wrap_w);
        }
    }

    Com_SetColor(COLOR_NONE);

    #undef CB_LABEL_PREFIX
    #undef CB_CONT_INDENT
    #undef CB_VAL_PREFIX
}

/* Q2PRO-X 2026-04-27 — Public helpers for menu hint composition.
 * See header file for behaviour.  Both follow the existing
 * `q2prox_cvar_info_pick_*` RU-fallback semantics (empty RU string
 * falls back to EN — half-translated entries don't blank the hint). */

const q2prox_cvar_info_t *Q2PROX_CvarInfo_Find(const char *name)
{
    return q2prox_cvar_info_find(name);
}

static const char *cvar_info_pick_desc_lang(const q2prox_cvar_info_t *info, bool ru)
{
    if (!info)
        return NULL;
    if (ru && info->desc_ru && *info->desc_ru)
        return info->desc_ru;
    return info->desc;
}

static const char *cvar_info_pick_values_lang(const q2prox_cvar_info_t *info, bool ru)
{
    if (!info)
        return NULL;
    if (ru && info->values_ru && *info->values_ru)
        return info->values_ru;
    return info->values;
}

size_t Q2PROX_CvarInfo_MenuHintLength(const char *name, bool ru)
{
    if (!name || !*name)
        return 0;

    const q2prox_cvar_info_t *info = Q2PROX_CvarInfo_Find(name);
    const char *vals = cvar_info_pick_values_lang(info, ru);
    const char *desc = cvar_info_pick_desc_lang(info, ru);
    const char *body = (vals && *vals) ? vals : desc;

    return strlen(name) + ((body && *body) ? 2 + strlen(body) : 0);
}

bool Q2PROX_CvarInfo_FormatMenuHint(const char *name, bool ru,
                                     char *dst, size_t dst_size)
{
    if (!dst || dst_size == 0)
        return false;
    dst[0] = '\0';

    if (!name || !*name)
        return false;

    const q2prox_cvar_info_t *info = Q2PROX_CvarInfo_Find(name);

    /* Prefer values (concise, e.g. "0|1 (0 = High, 1 = Performance)").
     * Fall back to desc when values are absent.  Either way the hint
     * starts with the canonical cvar name as a stable token so users
     * always see the exact identifier they can type in console. */
    const char *vals = cvar_info_pick_values_lang(info, ru);
    const char *desc = cvar_info_pick_desc_lang(info, ru);
    const char *body = (vals && *vals) ? vals : desc;

    if (body && *body)
        Q_snprintf(dst, dst_size, "%s: %s", name, body);
    else
        Q_snprintf(dst, dst_size, "%s", name);   // bare cvar name as stable token

    return dst[0] != '\0';
}
