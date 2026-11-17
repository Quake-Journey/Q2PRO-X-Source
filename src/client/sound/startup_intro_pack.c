/* Optional, user-replaceable startup-intro PAK with bounded entry reads. */
#include "startup_intro_pack.h"
#include "common/intreadwrite.h"


#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#ifndef STATUS_SUCCESS
#define STATUS_SUCCESS ((NTSTATUS)0)
#endif
#endif

#define INTRO_PAK_HEADER_SIZE 12
#define INTRO_PAK_DIRENT_SIZE 64
#define INTRO_PAK_NAME_SIZE   56
#define INTRO_ENTROPY_WORDS    8

static void intro_reason_(q2prox_startup_intro_source_t *s, const char *reason)
{
    Q_strlcpy(s->reason, reason ? reason : "unknown", sizeof(s->reason));
}

static bool intro_entropy_(uint8_t *out, size_t size)
{
#ifdef _WIN32
    if (size <= ULONG_MAX &&
        BCryptGenRandom(NULL, out, (ULONG)size,
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) == STATUS_SUCCESS)
        return true;
#endif
    /* Process-local fallback only; never consume Q_rand/gameplay state. */
    uint64_t x = Sys_Microseconds() ^ ((uint64_t)(uintptr_t)out << 17)
               ^ ((uint64_t)Sys_Milliseconds() << 32);
    for (size_t i = 0; i < size; i++) {
        x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
        x *= UINT64_C(2685821657736338717);
        out[i] = (uint8_t)(x >> 56);
    }
    Com_WPrintf("Q2PRO-X startup intro: system RNG unavailable; using process-local fallback\n");
    return true;
}

bool Q2PROX_StartupIntroSelectWords(const uint32_t *words, size_t count,
                                    uint32_t bound, uint32_t *out_index)
{
    if (!words || !out_index || bound < 1)
        return false;
    const uint32_t threshold = (uint32_t)(0u - bound) % bound;
    for (size_t i = 0; i < count; i++) {
        if (words[i] >= threshold) {
            *out_index = words[i] % bound;
            return true;
        }
    }
    return false;
}

static bool intro_track_name_(const char *name, bool russian)
{
    const char *prefix = russian ? "music/q2prox_intro/ru/" : "music/q2prox_intro/en/";
    const size_t prefix_length = strlen(prefix), length = strlen(name);
    return length > prefix_length + 5 &&
           !Q_strncasecmp(name, prefix, prefix_length) &&
           !Q_stricmp(name + length - 5, ".flac") &&
           !strchr(name + prefix_length, '/') && !strchr(name, '\\');
}

static bool intro_validate_directory_(q2prox_startup_intro_source_t *s,
                                       const uint32_t *words)
{
    uint8_t header[INTRO_PAK_HEADER_SIZE];
    if (FS_Seek(s->file, 0, SEEK_SET) < 0 ||
        FS_Read(header, sizeof(header), s->file) != sizeof(header)) {
        intro_reason_(s, "truncated PAK header");
        return false;
    }
    if (memcmp(header, "PACK", 4)) {
        intro_reason_(s, "bad PAK magic");
        return false;
    }
    const uint32_t dir_offset = RL32(header + 4);
    const uint32_t dir_length = RL32(header + 8);
    if (dir_offset < INTRO_PAK_HEADER_SIZE ||
        dir_length % INTRO_PAK_DIRENT_SIZE ||
        (uint64_t)dir_offset + dir_length > (uint64_t)s->pak_length) {
        intro_reason_(s, "invalid PAK directory bounds");
        return false;
    }
    if (FS_Seek(s->file, dir_offset, SEEK_SET) < 0) {
        intro_reason_(s, "PAK directory seek failed");
        return false;
    }
    for (uint32_t i = 0; i < dir_length / INTRO_PAK_DIRENT_SIZE; i++) {
        uint8_t raw[INTRO_PAK_DIRENT_SIZE];
        if (FS_Read(raw, sizeof(raw), s->file) != sizeof(raw)) {
            intro_reason_(s, "truncated PAK directory");
            return false;
        }
        const uint32_t offset = RL32(raw + 56), length = RL32(raw + 60);
        const uint64_t end = (uint64_t)offset + length;
        if (!memchr(raw, 0, INTRO_PAK_NAME_SIZE) || (length && offset < INTRO_PAK_HEADER_SIZE) ||
            end > (uint64_t)s->pak_length ||
            (length && offset < (uint64_t)dir_offset + dir_length && end > dir_offset)) {
            intro_reason_(s, "invalid PAK entry bounds/name");
            return false;
        }
        if (length >= 4 && intro_track_name_((const char *)raw, s->russian))
            s->pool_count++;
    }
    s->directory_valid = true;
    if (!s->pool_count) {
        intro_reason_(s, "no tracks in selected language pool");
        return false;
    }
    if (!Q2PROX_StartupIntroSelectWords(words, INTRO_ENTROPY_WORDS,
                                       s->pool_count, &s->pool_index)) {
        intro_reason_(s, "random selection failed");
        return false;
    }
    /* Two bounded directory scans, no fixed playlist or per-track allocation.
     * Count first, then choose uniformly from the files actually supplied. */
    if (FS_Seek(s->file, dir_offset, SEEK_SET) < 0)
        return false;
    uint32_t candidate = 0;
    for (uint32_t i = 0; i < dir_length / INTRO_PAK_DIRENT_SIZE; i++) {
        uint8_t raw[INTRO_PAK_DIRENT_SIZE];
        if (FS_Read(raw, sizeof(raw), s->file) != sizeof(raw) ||
            !memchr(raw, 0, INTRO_PAK_NAME_SIZE)) {
            intro_reason_(s, "PAK directory changed during selection");
            return false;
        }
        if (RL32(raw + 60) < 4 || !intro_track_name_((const char *)raw, s->russian))
            continue;
        if (candidate++ != s->pool_index)
            continue;
        s->track_index = i;
        s->entry_offset = RL32(raw + 56);
        s->entry_length = RL32(raw + 60);
        Q_strlcpy(s->track_name, (const char *)raw, sizeof(s->track_name));
        return true;
    }
    intro_reason_(s, "selected PAK entry unavailable");
    return false;
}

bool Q2PROX_StartupIntroSourceOpen(q2prox_startup_intro_source_t *s,
                                   bool russian)
{
    if (!s)
        return false;
    memset(s, 0, sizeof(*s));
    s->track_index = UINT32_MAX;
    s->pool_index = UINT32_MAX;
    s->russian = russian;
    intro_reason_(s, "not attempted");

    union {
        uint8_t bytes[INTRO_ENTROPY_WORDS * sizeof(uint32_t) + sizeof(uint64_t)];
        uint32_t words[INTRO_ENTROPY_WORDS + 2];
    } entropy;
    if (!intro_entropy_(entropy.bytes, sizeof(entropy.bytes))) {
        intro_reason_(s, "random entropy unavailable");
        return false;
    }
    memcpy(&s->session_seed,
           entropy.bytes + INTRO_ENTROPY_WORDS * sizeof(uint32_t),
           sizeof(s->session_seed));

    const int64_t length = FS_OpenFile(Q2PROX_STARTUP_INTRO_PAK_REL, &s->file,
        FS_MODE_READ | FS_TYPE_REAL | FS_PATH_BASE | FS_DIR_BASE);
    if (length < 0) {
        if (s->file)
            FS_CloseFile(s->file);
        s->file = 0;
        s->pak_missing = length == Q_ERR(ENOENT);
        intro_reason_(s, "optional intro PAK unavailable");
        return false;
    }
    s->pak_open = true;
    s->pak_length = length;
    if (!intro_validate_directory_(s, entropy.words))
        goto fail;
    s->position = 0;
    if (FS_Seek(s->file, s->entry_offset, SEEK_SET) < 0) {
        intro_reason_(s, "selected entry seek failed");
        goto fail;
    }
    intro_reason_(s, "ready");
    return true;

fail:
    Q2PROX_StartupIntroSourceClose(s);
    return false;
}

int Q2PROX_StartupIntroSourceRead(q2prox_startup_intro_source_t *s,
                                  uint8_t *buffer, int size)
{
    if (!s || !s->file || !buffer || size < 0)
        return -1;
    const int64_t remaining = s->entry_length - s->position;
    if (remaining <= 0)
        return 0;
    const int want = (int)min((int64_t)size, remaining);
    const int got = FS_Read(buffer, (size_t)want, s->file);
    if (got < 0 || got > want)
        return -1;
    s->position += got;
    return got;
}

int64_t Q2PROX_StartupIntroSourceSeek(q2prox_startup_intro_source_t *s,
                                      int64_t offset, int whence)
{
    if (!s || !s->file)
        return -1;
    int64_t target;
    switch (whence) {
    case SEEK_SET: target = offset; break;
    case SEEK_CUR:
        if ((offset > 0 && s->position > INT64_MAX - offset) ||
            (offset < 0 && s->position < INT64_MIN - offset))
            return -1;
        target = s->position + offset;
        break;
    case SEEK_END:
        if ((offset > 0 && s->entry_length > INT64_MAX - offset) ||
            (offset < 0 && s->entry_length < INT64_MIN - offset))
            return -1;
        target = s->entry_length + offset;
        break;
    default: return -1;
    }
    if (target < 0 || target > s->entry_length ||
        s->entry_offset > INT64_MAX - target)
        return -1;
    if (FS_Seek(s->file, s->entry_offset + target, SEEK_SET) < 0)
        return -1;
    s->position = target;
    return target;
}

void Q2PROX_StartupIntroSourceClose(q2prox_startup_intro_source_t *s)
{
    if (!s)
        return;
    if (s->file)
        FS_CloseFile(s->file);
    s->file = 0;
    s->pak_open = false;
}
