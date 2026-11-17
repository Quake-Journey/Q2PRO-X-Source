/* Private, versioned engine/mod interface. No engine-private structures cross it. */
#ifndef Q2PX_BOT_HOST_H
#define Q2PX_BOT_HOST_H
#include <stdint.h>
#define Q2PX_BOT_HOST_V1 "Q2PX_BOT_HOST_V1"
typedef struct {
    uint8_t msec, buttons;
    int16_t angles[3];
    int16_t forwardmove, sidemove, upmove;
    uint8_t impulse, lightlevel;
} q2px_bot_cmd_t;
typedef struct {
    uint32_t version, size;
    /* Slots are zero based; -1 means refusal. Engine owns allocation and identity.
     * A map change destroys slots; the mod recreates its configured roster.
     * Calls are synchronous on the server thread, never from ClientThink. */
    int (*create)(const char *name, const char *skin);
    int (*remove)(int slot);
    int (*is_bot)(int slot);
    /* Commands share the real player's movement path and game-time budget. */
    int (*submit)(int slot, const q2px_bot_cmd_t *cmd);
    /* Optional appended capability; update both game and public status identity. */
    int (*rename)(int slot, const char *name);
} q2px_bot_host_v1_t;

#define Q2PX_BOT_PMOVE_V1 "Q2PX_BOT_PMOVE_V1"
typedef struct {
    uint32_t version, size;
    /* ABI-3 public pmove_t, with caller-owned state and trace callbacks.
     * Uses this bot's real movement parameters without executing ClientThink,
     * spending command time, touching entities or modifying the client's state.
     * Synchronous server-thread calls only; bounded per server frame.
     * Refused for a different game ABI or an invalid/unspawned bot. */
    int (*predict)(int slot, void *public_pmove);
} q2px_bot_pmove_v1_t;
#endif
