/*
 * Q2PRO-X RECON-1: one global, typed, bounded recent-server history.
 * Callers consume semantic snapshots and never parse or execute persisted text.
 */
#pragma once

#include "common/net/net.h"

#define RH_MAX_ENTRIES 100
#define RH_UTC_SIZE     21

typedef enum {
    RH_CONTEXT_NONE,
    RH_CONTEXT_REMOTE,
    RH_CONTEXT_LOCAL,
    RH_CONTEXT_DEMO
} rh_context_t;

typedef struct {
    netadr_t address;
    char endpoint[MAX_QPATH];
    char gamedir[MAX_QPATH];
    char last_played_utc[RH_UTC_SIZE];
    char last_played_local[32];
} rh_entry_t;

typedef struct {
    uint64_t revision;
    rh_context_t last_context;
    int limit;
    int count;
    bool authoritative;
    rh_entry_t entries[RH_MAX_ENTRIES];
} rh_snapshot_t;

void RH_Init(void);
void RH_Shutdown(void);
void RH_ObserveActiveSession(bool demo, bool local, const netadr_t *address,
                             const char *gamedir);
void RH_GetSnapshot(rh_snapshot_t *out);
bool RH_GetNewestRemote(netadr_t *address, char *endpoint, size_t endpoint_size);
bool RH_ResolveColdStart(void);
bool RH_TakePendingColdStart(netadr_t *address, char *endpoint,
                             size_t endpoint_size);
const char *RH_ContextName(rh_context_t context);
