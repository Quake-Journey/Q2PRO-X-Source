/* Player-authored console chat capture for the translation overlay. */
#pragma once

#define CCT_MAX_VISIBLE_MESSAGES 32
#define CCT_HISTORY_MESSAGES     1024
#define CCT_BODY_BYTES           1024

typedef struct {
    uint64_t id;
    char sender[MAX_QPATH];
    char body[CCT_BODY_BYTES];
} cct_message_t;

/* Returns a non-zero logical message id only for a strict live-roster sender. */
uint64_t CCT_CapturePlayerChat(const char *raw);

/* Resolves visible logical ids in their supplied visual order. */
int CCT_ResolveVisible(const uint64_t *ids, int num_ids,
                       cct_message_t *out, int out_cap);

/* False only for exact, well-known game courtesy phrases which should not
 * consume a paid translation request. Short meaningful chat stays eligible. */
bool CCT_ShouldTranslateBody(const char *body);

/* Converts incoming ASCII/UTF-8/legacy Latin chat to valid UTF-8. */
bool CCT_ToUtf8(const char *raw, const char *source_language,
                char *out, size_t out_size);
bool CCT_IsValidUtf8(const char *raw);

/* Deterministic parser/encoding fixture; does not touch network or renderer. */
bool CCT_RunFixture(void);

