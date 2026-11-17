#include "q2servers_cache.h"
#include "common/jsmn.h"
#include <string.h>
#include <stdio.h>

static bool address_ok(const q2sc_address_t *a)
{
    return a->ip[0] != 0 && a->ip[0] < 224 && a->port >= 1024 &&
        !(a->ip[0] == 255 && a->ip[1] == 255 && a->ip[2] == 255 && a->ip[3] == 255);
}

bool Q2SC_Binary(const unsigned char *data, size_t size, q2sc_address_t *out, int *count)
{
    *count = 0;
    if (!data || !size || size % 6 || size > Q2SC_MAX * 6) return false;
    for (size_t i = 0; i < size; i += 6) {
        q2sc_address_t a;
        memcpy(a.ip, data + i, 4); a.port = (data[i + 4] << 8) | data[i + 5];
        if (!address_ok(&a)) return false;
        bool duplicate = false;
        for (int j = 0; j < *count; j++)
            if (!memcmp(out[j].ip, a.ip, 4) && out[j].port == a.port) duplicate = true;
        if (!duplicate) out[(*count)++] = a;
    }
    return *count > 0;
}

static bool eq(const char *s, const jsmntok_t *t, const char *value)
{ return t->end - t->start == (int)strlen(value) && !memcmp(s + t->start, value, strlen(value)); }

bool Q2SC_JSON(const char *text, size_t size, q2sc_address_t *out, int *count)
{
    jsmn_parser p; jsmntok_t t[Q2SC_MAX + 16];
    *count = 0;
    if (!text || !size || size > 49152) return false;
    jsmn_init(&p); int n = jsmn_parse(&p, text, size, t, Q2SC_MAX + 16);
    if (n < 9 || t[0].type != JSMN_OBJECT || t[0].size != 4) return false;
    for (size_t i = t[0].end; i < size; i++)
        if (text[i] != ' ' && text[i] != '\r' && text[i] != '\n' && text[i] != '\t') return false;
    unsigned seen = 0;
    for (int i = 1; i < n;) {
        int key = i++, val = i++;
        if (val >= n || t[key].type != JSMN_STRING) return false;
        unsigned bit;
        if (eq(text, &t[key], "version")) {
            bit = 1; if (t[val].type != JSMN_PRIMITIVE || !eq(text, &t[val], "1")) return false;
        } else if (eq(text, &t[key], "source")) {
            bit = 2; if (t[val].type != JSMN_STRING || !eq(text, &t[val], "q2servers.com")) return false;
        } else if (eq(text, &t[key], "saved")) {
            bit = 4;
            if (t[val].type != JSMN_PRIMITIVE || t[val].end == t[val].start) return false;
            for (int k = t[val].start; k < t[val].end; k++) if (text[k] < '0' || text[k] > '9') return false;
        } else if (eq(text, &t[key], "servers")) {
            bit = 8;
            if (t[val].type != JSMN_ARRAY || t[val].size < 1 || t[val].size > Q2SC_MAX) return false;
            for (int j = 0; j < t[val].size; j++, i++) {
                if (*count >= Q2SC_MAX || i >= n || t[i].type != JSMN_STRING || t[i].end - t[i].start >= 32) return false;
                char value[32]; int len = t[i].end - t[i].start, used = 0;
                memcpy(value, text + t[i].start, len); value[len] = 0;
                unsigned a,b,c,d,port;
                if (sscanf(value, "%u.%u.%u.%u:%u%n", &a,&b,&c,&d,&port,&used) != 5 || used != len ||
                    a > 255 || b > 255 || c > 255 || d > 255 || port > 65535) return false;
                q2sc_address_t address = {{a,b,c,d},port};
                if (!address_ok(&address)) return false;
                out[(*count)++] = address;
            }
        } else return false;
        if (seen & bit) return false;
        seen |= bit;
    }
    return seen == 15 && *count > 0;
}
