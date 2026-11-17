/*
 * Q2PRO-X 1.5 — Game Statistics persistent layout state.  See the header for
 * what is persisted and, more importantly, what deliberately is not.
 *
 * Serialized form (one line, space-separated, version first):
 *
 *   1 t:<tab>:<detail_open><detail_frac>:<sort_col>:<sort_desc>:<c1,c2,...>
 *     ... g:<collapsed bitmask>
 *
 * Fractions are written with three decimals, which is finer than any splitter
 * drag a person can perform and coarse enough to round-trip exactly.
 */

#include "client.h"
#include "game_stats_layout.h"

void GSL_Defaults(gsl_state_t *st)
{
    if (!st)
        return;
    memset(st, 0, sizeof(*st));
    for (int t = 0; t < GSL_MAX_TABS; t++) {
        st->detail_open[t] = true;      /* the pane is useful; the user may close it */
        st->detail_frac[t] = 0.25f;
        st->sort_col[t] = -1;           /* -1 = the tab's own natural order */
        st->sort_desc[t] = true;
    }
    for (int m = 0; m < DLI_MODE_COUNT; m++)
        st->collapsed[m] = true;        /* sections start closed, as specified */
}

void GSL_Sanitize(gsl_state_t *st)
{
    if (!st)
        return;
    for (int t = 0; t < GSL_MAX_TABS; t++) {
        if (st->num_col[t] < 0 || st->num_col[t] > GSL_MAX_COLS)
            st->num_col[t] = 0;
        float sum = 0.0f;
        for (int c = 0; c < st->num_col[t]; c++) {
            if (!isfinite(st->col[t][c]))
                st->col[t][c] = 0.0f;
            st->col[t][c] = Q_clipf(st->col[t][c], GSL_COL_MIN, GSL_COL_MAX);
            sum += st->col[t][c];
        }
        /* Proportions that do not add up describe no layout at all.  Rather
         * than silently drawing a table with a gap or an overflow, drop the
         * whole tab back to its computed defaults. */
        if (st->num_col[t] > 0) {
            if (sum <= 0.0f) {
                st->num_col[t] = 0;
            } else {
                for (int c = 0; c < st->num_col[t]; c++)
                    st->col[t][c] /= sum;
            }
        }
        if (!isfinite(st->detail_frac[t]))
            st->detail_frac[t] = 0.25f;
        st->detail_frac[t] = Q_clipf(st->detail_frac[t],
                                     GSL_DETAIL_MIN, GSL_DETAIL_MAX);
        if (st->sort_col[t] < -1 || st->sort_col[t] >= GSL_MAX_COLS)
            st->sort_col[t] = -1;
    }
}

bool GSL_Parse(const char *text, gsl_state_t *st)
{
    if (!st)
        return false;
    GSL_Defaults(st);
    if (!text || !text[0])
        return false;               /* nothing saved yet: defaults, no error */

    gsl_state_t tmp;
    GSL_Defaults(&tmp);

    const char *p = text;
    char tok[512];
    int version = -1;
    bool saw_any = false;

    while (*p) {
        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p)
            break;
        size_t len = 0;
        while (p[len] && p[len] != ' ' && p[len] != '\t')
            len++;
        if (len >= sizeof(tok))
            return false;           /* a token that long is not ours */
        memcpy(tok, p, len);
        tok[len] = 0;
        p += len;

        if (version < 0) {
            char *end;
            long parsed = strtol(tok, &end, 10);
            /* An unknown version is not upgraded by guesswork.  Defaults are
             * an honest answer; a misread layout is not. */
            if (end == tok || *end || parsed != GSL_VERSION)
                return false;
            version = (int)parsed;
            continue;
        }

        if (tok[0] == 'g' && tok[1] == ':') {
            char *end;
            unsigned long parsed = strtoul(tok + 2, &end, 10);
            const unsigned allowed = (1u << DLI_MODE_COUNT) - 1u;
            if (end == tok + 2 || *end || parsed > allowed)
                return false;
            unsigned mask = (unsigned)parsed;
            for (int m = 0; m < DLI_MODE_COUNT; m++)
                tmp.collapsed[m] = (mask & (1u << m)) != 0;
            saw_any = true;
            continue;
        }

        if (tok[0] != 't' || tok[1] != ':')
            return false;

        /* t:<tab>:<open>:<frac>:<sortcol>:<sortdesc>:<c,c,c> */
        char *f = tok + 2;
        char *end;
        long tab = strtol(f, &end, 10);
        if (end == f || *end != ':' || tab < 0 || tab >= GSL_MAX_TABS)
            return false;
        f = end + 1;
        long open = strtol(f, &end, 10);
        if (end == f || *end != ':' || (open != 0 && open != 1))
            return false;
        f = end + 1;
        double frac = strtod(f, &end);
        if (end == f || *end != ':')
            return false;
        f = end + 1;
        long sort_col = strtol(f, &end, 10);
        if (end == f || *end != ':')
            return false;
        f = end + 1;
        long sort_desc = strtol(f, &end, 10);
        if (end == f || (sort_desc != 0 && sort_desc != 1) ||
            (*end && *end != ':'))
            return false;

        tmp.detail_open[tab] = open != 0;
        tmp.detail_frac[tab] = (float)frac;
        tmp.sort_col[tab] = (int)sort_col;
        tmp.sort_desc[tab] = sort_desc != 0;
        tmp.num_col[tab] = 0;

        if (*end == ':') {
            f = end + 1;
            if (!*f)
                return false;
            while (*f && tmp.num_col[tab] < GSL_MAX_COLS) {
                double v = strtod(f, &end);
                if (end == f)
                    return false;
                tmp.col[tab][tmp.num_col[tab]++] = (float)v;
                f = end;
                if (*f == ',') {
                    f++;
                    if (!*f)
                        return false;
                } else {
                    break;
                }
            }
            if (*f)
                return false;       /* trailing junk means we misread it */
        }
        saw_any = true;
    }

    if (version != GSL_VERSION || !saw_any)
        return false;

    GSL_Sanitize(&tmp);
    *st = tmp;
    return true;
}

void GSL_Serialize(const gsl_state_t *st, char *out, size_t out_size)
{
    if (!out || !out_size)
        return;
    out[0] = 0;
    if (!st)
        return;

    gsl_state_t s = *st;
    GSL_Sanitize(&s);

    char buf[1024];
    Q_snprintf(buf, sizeof(buf), "%d", GSL_VERSION);
    Q_strlcpy(out, buf, out_size);

    for (int t = 0; t < GSL_MAX_TABS; t++) {
        char cols[256] = "";
        for (int c = 0; c < s.num_col[t]; c++) {
            char one[24];
            Q_snprintf(one, sizeof(one), "%s%.3f", c ? "," : "", s.col[t][c]);
            Q_strlcat(cols, one, sizeof(cols));
        }
        Q_snprintf(buf, sizeof(buf), " t:%d:%d:%.3f:%d:%d%s%s",
                   t, s.detail_open[t] ? 1 : 0, s.detail_frac[t],
                   s.sort_col[t], s.sort_desc[t] ? 1 : 0,
                   cols[0] ? ":" : "", cols);
        Q_strlcat(out, buf, out_size);
    }

    unsigned mask = 0;
    for (int m = 0; m < DLI_MODE_COUNT; m++)
        if (s.collapsed[m])
            mask |= 1u << m;
    Q_snprintf(buf, sizeof(buf), " g:%u", mask);
    Q_strlcat(out, buf, out_size);
}
