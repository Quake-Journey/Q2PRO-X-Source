#pragma once

/* Windows drive/UNC paths; device namespaces aren't demo sources. */
static inline bool Demo_IsAbsolutePath(const char *s)
{
    if (!s || !*s) return false;
    if (((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z')) &&
        s[1] == ':' && (s[2] == '/' || s[2] == '\\')) return true;
    return (s[0] == '/' || s[0] == '\\') && s[1] == s[0] &&
        s[2] && s[2] != '?' && s[2] != '.' && s[2] != '/' && s[2] != '\\';
}

/* ONE console path: concatenate quoted/unquoted spans copied by Far.
 * Backslashes remain path separators, never C-style escape sequences. */
static inline bool Demo_ParsePathArgument(const char *raw, char *out, size_t size,
                                          const char **tail)
{
    size_t count = 0;
    bool quoted = false;
    if (!size) return false;
    while (*raw == ' ' || *raw == '\t') raw++;
    for (; *raw; raw++) {
        unsigned char c = (unsigned char)*raw;
        if (c == '"') { quoted = !quoted; continue; }
        if (!quoted && (c == ' ' || c == '\t')) break;
        if (c < 32 || count + 1 >= size) { out[0] = 0; return false; }
        out[count++] = (char)c;
    }
    out[count] = 0;
    while (*raw == ' ' || *raw == '\t') raw++;
    *tail = raw;
    return count != 0 && !quoted;
}
