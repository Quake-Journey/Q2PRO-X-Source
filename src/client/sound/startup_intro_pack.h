/* Optional user-replaceable startup-intro PAK reader with bounded audio entries. */
#pragma once

#include "sound.h"
#include "q2prox_startup_intro_manifest.h"

typedef struct {
    qhandle_t file;
    int64_t entry_offset, entry_length, position, pak_length;
    uint32_t track_index;
    uint32_t pool_index, pool_count;
    char track_name[56];
    uint64_t session_seed;
    bool russian;
    bool pak_open, directory_valid, pak_missing;
    char reason[128];
} q2prox_startup_intro_source_t;

bool Q2PROX_StartupIntroSelectWords(const uint32_t *words, size_t count,
                                    uint32_t bound, uint32_t *out_index);
bool Q2PROX_StartupIntroSourceOpen(q2prox_startup_intro_source_t *source,
                                   bool russian);
int Q2PROX_StartupIntroSourceRead(q2prox_startup_intro_source_t *source,
                                  uint8_t *buffer, int size);
int64_t Q2PROX_StartupIntroSourceSeek(q2prox_startup_intro_source_t *source,
                                      int64_t offset, int whence);
void Q2PROX_StartupIntroSourceClose(q2prox_startup_intro_source_t *source);
