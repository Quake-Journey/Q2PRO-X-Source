/* Console-only presentation. Input bytes and log/protocol text stay untouched.
 * Included after Con_ConsumeDisplayByte's declaration; no renderer dependency. */
#pragma once
#include "common/print.h"

enum {
    CON_STYLE_INHERIT, CON_STYLE_BODY, CON_STYLE_CHAT,
    CON_STYLE_CHAT_NAME, CON_STYLE_EVENT_NAME, CON_STYLE_ENGINE,
    CON_STYLE_STATUS, CON_STYLE_FRAG_OPPONENT
};
#define CON_STYLE_COLOR_BASE 16
#define CON_STYLE_BOLD 2
#define CON_STYLE_TINT 4
#define CON_STYLE_BACKDROP 8

typedef struct {
    unsigned short glyph[MAXPRINTMSG];
    int offset[MAXPRINTMSG + 1];
    int count;
} con_style_text_t;

static void ConStyle_Decode(const char *s, con_style_text_t *out)
{
    const char *start = s;
    q2px_text_cursor_t cursor = {0};
    out->count = 0;
    while (*s && out->count < MAXPRINTMSG - 1 && s - start < MAXPRINTMSG - 1) {
        bool ru;
        out->offset[out->count] = (int)(s - start);
        int b = Con_ConsumeDisplayByte(&s, true, &ru, &cursor);
        /* Quake alternate ASCII compares as the same name; Russian remains
         * a separate alphabet. Graphic cells must not become control bytes. */
        out->glyph[out->count++] = ru ? 0x100 | b :
            ((b & 127) < 32 || (b & 127) == 127) ? 0x200 | b : b & 127;
    }
    out->offset[out->count] = (int)(s - start);
}

static bool ConStyle_Word(unsigned c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || (c >= 0x100 && c < 0x200);
}

static void ConStyle_Mark(byte *style, int begin, int end, byte role)
{
    if (end > MAXPRINTMSG) end = MAXPRINTMSG;
    if (begin < end) memset(style + begin, role, end - begin);
}

static void ConStyle_Build(const char *text, bool server, bool chat,
                           const char *const *names, int num_names,
                           const print_metadata_t *metadata, byte *style)
{
    /* Alternate color alone is not chat: map titles and other local prints
     * also use it. Only server chat gets nickname/body/backdrop styling. */
    chat = server && chat;
    size_t len = strlen(text);
    if (len > MAXPRINTMSG) len = MAXPRINTMSG;
    memset(style, chat ? CON_STYLE_CHAT : CON_STYLE_INHERIT, MAXPRINTMSG);

    if (!server && !chat) {
        /* Explicit metadata from the local print emitter. Message contents,
         * case, language and colons do not select a category. */
        if (metadata && metadata->prefix_bytes) {
            byte role = metadata->category == PRINT_CATEGORY_ENGINE ? CON_STYLE_ENGINE :
                        metadata->category == PRINT_CATEGORY_STATUS ? CON_STYLE_STATUS :
                        CON_STYLE_INHERIT;
            size_t end = metadata->prefix_bytes < len ? metadata->prefix_bytes : len;
            ConStyle_Mark(style, 0, (int)end, role);
        }
        return;
    }

    con_style_text_t msg, name;
    ConStyle_Decode(text, &msg);
    int matches[MAXPRINTMSG] = {0};
    /* Decode each roster entry once, not once per character of every print. */
    for (int n = 0; n < num_names; n++) {
        if (!names[n] || !*names[n]) continue;
        ConStyle_Decode(names[n], &name);
        int size = name.count;
        if (!size) continue;
        for (int pos = 0; pos + size <= msg.count; pos++) {
            if (size <= matches[pos]) continue;
            if (pos && ConStyle_Word(msg.glyph[pos - 1]) && ConStyle_Word(name.glyph[0])) continue;
            if (pos + size < msg.count && ConStyle_Word(msg.glyph[pos + size]) && ConStyle_Word(name.glyph[size - 1])) continue;
            if (memcmp(msg.glyph + pos, name.glyph, size * sizeof(name.glyph[0]))) continue;
            if (chat) {
                int end = pos + size;
                if (end < msg.count && msg.glyph[end] == ')') end++;
                /* Only the sender, never arbitrary names quoted in the body. */
                if (pos > 32 || end >= msg.count || msg.glyph[end] != ':') continue;
                bool in_body = false;
                for (int k = 0; k < pos; k++)
                    if (msg.glyph[k] == ':' || msg.glyph[k] == (0x200 | '\n')) in_body = true;
                if (in_body) continue;
            }
            matches[pos] = size;
        }
    }
    bool found = false;
    for (int pos = 0; pos < msg.count; pos++) {
        int longest = matches[pos];
        if (longest) {
            if (!chat && !found) memset(style, CON_STYLE_BODY, len);
            ConStyle_Mark(style, msg.offset[pos], msg.offset[pos + longest],
                          chat ? CON_STYLE_CHAT_NAME : CON_STYLE_EVENT_NAME);
            found = true;
            pos += longest - 1;
            if (chat) break;
        }
    }
    /* Spectator chat may refer to a sender outside the visible roster. Only
     * PRINT_TALK's conventional bounded "sender: " envelope is a fallback;
     * a generic console line never enters this branch. */
    if (!found && chat) {
        const char *colon = strstr(text, ": ");
        if (colon && colon > text && colon - text <= MAX_CLIENT_NAME * 3 &&
            !memchr(text, '\n', colon - text)) {
            int start = text[0] == '(' ? 1 : 0;
            int end = (int)(colon - text);
            if (start && text[end - 1] == ')') end--;
            ConStyle_Mark(style, start, end, CON_STYLE_CHAT_NAME);
        }
    }
    /* A join/leave print may precede/clear its configstring. These exact event
     * suffixes provide a bounded fallback; never guess names from any first word. */
    if (!found && server && !chat) {
        static const char *const suffixes[] = {
            " entered the game", " disconnected", " connected", " joined the game",
            " left the game", " has disconnected"
        };
        for (size_t n = 0; n < q_countof(suffixes); n++) {
            const char *p = strstr(text, suffixes[n]);
            if (!p || p == text || p - text > MAX_CLIENT_NAME * 3) continue;
            if (memchr(text, '\n', p - text) || memchr(text, ':', p - text)) continue;
            memset(style, CON_STYLE_BODY, len);
            ConStyle_Mark(style, 0, (int)(p - text), CON_STYLE_EVENT_NAME);
            break;
        }
    }
}
