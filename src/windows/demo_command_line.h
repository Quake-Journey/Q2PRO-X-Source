#pragma once

#include "common/demo_path.h"

/* Read a regular process argument using the Microsoft CRT quoting rules.
 * Kept separate from the filename rule: +set, URLs and other commands must
 * retain their existing backslash/quote semantics. cursor excludes argv[0]. */
static inline bool Win_ReadProcessArgument(const char **cursor, char *out, size_t size)
{
    const char *p = *cursor;
    size_t n = 0;
    bool quoted = false;
    while (*p == ' ' || *p == '\t') p++;
    while (*p && (quoted || (*p != ' ' && *p != '\t'))) {
        size_t slashes = 0;
        while (*p == '\\') { slashes++; p++; }
        size_t copies = *p == '"' ? slashes / 2 : slashes;
        while (copies--) {
            if (n + 1 >= size) return false;
            out[n++] = '\\';
        }
        if (*p == '"') {
            if (slashes & 1) {
                if (n + 1 >= size) return false;
                out[n++] = *p++;
            } else if (quoted && p[1] == '"') {
                if (n + 1 >= size) return false;
                out[n++] = '"'; p += 2;
                /* Our MinGW/MSVCRT build uses the pre-VC2008 rule: a doubled
                 * quote also leaves the quoted span. UCRT keeps it open.
                 * Match the linked CRT for all non-filename arguments. */
#if !defined(_UCRT) && (!defined(_MSC_VER) || _MSC_VER < 1500)
                quoted = false;
#endif
            } else {
                quoted = !quoted; p++;
            }
        } else if (*p && (quoted || (*p != ' ' && *p != '\t'))) {
            if (n + 1 >= size) return false;
            out[n++] = *p++;
        }
    }
    if (n >= size) return false;
    out[n] = 0;
    while (*p == ' ' || *p == '\t') p++;
    *cursor = p;
    return true;
}

/* WinMain's raw tail is the last place where Far's dir\\"filename" still
 * contains the directory separator. __argv has already lost it to CRT's
 * escaped-quote rule, sometimes swallowing following +commands as well.
 *
 * Only explicit +demo launches use this argv. All other launches keep __argv.
 * Demo filenames are parsed by the SAME rule as the console, then quoted for
 * Com_AddLateCommands (which otherwise joins argv without quoting spaces).
 * No fixed path/argument arrays; caller supplies process-lifetime storage.
 * Return 0 for an ordinary launch, -1 for invalid input/insufficient storage. */
static inline int Win_DemoCommandLine(const char *raw, char *executable,
                                     char **argv, size_t capacity,
                                     char *storage, size_t size)
{
    enum { OTHER, DEMO_OPTIONS, DEMO_MOD, DEMO_FILENAME } state = OTHER;
    const char *p = raw;
    size_t used = 0, argc = 1;
    unsigned set_arguments = 0;
    bool found = false;
    if (capacity < 2) return -1;
    argv[0] = executable;
    while (*p == ' ' || *p == '\t') p++;
    while (*p) {
        if (argc + 1 >= capacity || used >= size) return -1;
        char *arg = storage + used;
        bool path = state == DEMO_FILENAME ||
            (state == DEMO_OPTIONS && *p != '-' && *p != '+');
        if (path) {
            const char *tail;
            if (size - used < 4 ||
                !Demo_ParsePathArgument(p, arg + 1, size - used - 2, &tail))
                return -1;
            size_t len = strlen(arg + 1);
            arg[0] = '"'; arg[len + 1] = '"'; arg[len + 2] = 0;
            p = tail;
            state = OTHER;
        } else {
            if (!Win_ReadProcessArgument(&p, arg, size - used)) return -1;
            if (set_arguments) {
                set_arguments--;
            } else if (!strcmp(arg, "+set")) {
                set_arguments = 2;
                state = OTHER;
            } else if (!_stricmp(arg, "+demo")) {
                state = DEMO_OPTIONS;
                found = true;
            } else if (arg[0] == '+') {
                state = OTHER;
            } else if (state == DEMO_MOD) {
                state = DEMO_OPTIONS;
            } else if (state == DEMO_OPTIONS) {
                if (!strcmp(arg, "-g") || !strcmp(arg, "--mod"))
                    state = DEMO_MOD;
                else if (!strcmp(arg, "--"))
                    state = DEMO_FILENAME;
            }
        }
        argv[argc++] = arg;
        used += strlen(arg) + 1;
    }
    argv[argc] = NULL;
    return found ? (int)argc : 0;
}
