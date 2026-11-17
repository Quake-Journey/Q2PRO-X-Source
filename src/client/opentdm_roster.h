/* OpenTDM publishes names separately from per-viewer skin overrides. */
#pragma once

static bool OTH_ParseRosterName(const char *published, const char *skin, const char *team_a,
                                const char *team_b, char *out, size_t size)
{
    if (!published || !*published || !out || !size) return false;
    size_t len = strlen(published);
    const char *sep = skin ? strchr(skin, '\\') : NULL;
    bool exact_name = sep && (size_t)(sep - skin) == len && !memcmp(skin, published, len);
    const char *teams[] = {team_a, team_b};
    for (size_t i = 0; !exact_name && i < q_countof(teams); i++) {
        const char *team = teams[i];
        if (!team) continue;
        while (*team == ' ' || *team == '\t') team++;
        size_t n = strlen(team);
        while (n && (team[n-1] == ' ' || team[n-1] == '\t')) n--;
        /* Strip only the mod's exact current " (team)" suffix. Parentheses
         * inside real names, e.g. Pacifist_(AVB), are part of the name. */
        if (n && len > n + 3 && published[len-1] == ')' &&
            published[len-n-2] == '(' && published[len-n-3] == ' ' &&
            !memcmp(published + len-n-1, team, n)) {
            len -= n + 3;
            break;
        }
    }
    if (!len || len >= size) return false;
    memcpy(out, published, len);
    out[len] = 0;
    return true;
}
