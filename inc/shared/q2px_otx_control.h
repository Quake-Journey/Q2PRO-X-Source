#ifndef Q2PX_OTX_CONTROL_H
#define Q2PX_OTX_CONTROL_H
#include <stddef.h>
#include <stdint.h>
#define Q2PX_OTX_CONTROL_V3 "Q2PX_OPENTDM_X_CONTROL_V3"
#define Q2PX_OTX_SCHEMA 3u
#define Q2PX_OTX_BOT_MAX 5
#define Q2PX_OTX_PROFILE_MAX 12
#define Q2PX_OTX_MAPLIST_SIZE 256
#define Q2PX_OTX_CONFIG_BYTES 504
#define Q2PX_OTX_CONFIG_V2_BYTES 464
#define Q2PX_OTX_CONFIG_V1_BYTES 384
#define Q2PX_OTX_CS_ROWS 27
#define Q2PX_OTX_CS_MAPS 7
#define Q2PX_OTX_CS_PROFILES 13
#define Q2PX_OTX_CS_TEAMS 26
/* Reserved in OpenTDM-X's otherwise-unused final general configstrings.
 * Indices are relative to the connection's general configstring remap. */
#define Q2PX_OTX_CS_BASE 480
typedef struct { uint32_t skill, seed; char profile[32]; } q2px_otx_bot_config_t;
typedef struct {
    uint32_t schema, session, paused, warmup_seconds, grace_seconds;
    uint32_t idle_seconds, match_seconds;
    q2px_otx_bot_config_t bots[Q2PX_OTX_BOT_MAX];
    char maps[Q2PX_OTX_MAPLIST_SIZE];
} q2px_otx_config_t;
typedef struct {
    uint32_t schema, host_ready, motion_ready, nav_ready, phase;
    uint32_t profile_count, active_team[Q2PX_OTX_BOT_MAX], ready[Q2PX_OTX_BOT_MAX];
    char profiles[Q2PX_OTX_PROFILE_MAX][32];
    uint32_t has_pending;
    q2px_otx_config_t config;
    q2px_otx_config_t pending;
} q2px_otx_state_t;
typedef struct {
    uint32_t version,size;
    int (*snapshot)(q2px_otx_state_t *state, size_t size);
    /* The module validates all fields and installed map/profile data before
     * changing any setting. Busy/invalid requests keep active settings intact. */
    int (*apply)(const q2px_otx_config_t *config, char *reason, size_t reason_size);
    int (*reload)(char *reason, size_t reason_size);
    int (*session)(uint32_t count, uint32_t paused, char *reason, size_t reason_size);
} q2px_otx_control_v3_t;
typedef enum {
    OTX_CMD_STATUS=1, OTX_CMD_START, OTX_CMD_STOP, OTX_CMD_PAUSE, OTX_CMD_RESUME,
    OTX_CMD_BOT, OTX_CMD_TIMING, OTX_CMD_MAPS, OTX_CMD_PROFILES,
    OTX_CMD_SAVE, OTX_CMD_LOAD, OTX_CMD_RELOAD, OTX_CMD_IMPORT
} q2px_otx_op_t;
typedef struct {
    q2px_otx_op_t op;
    uint32_t numbers[4];
    char text[Q2PX_OTX_MAPLIST_SIZE];
    q2px_otx_config_t config;
} q2px_otx_request_t;
/* Input excludes the command name. Same parser is linked into the engine and
 * mod; it never executes a console string or accepts partial numbers. */
int Q2PX_OTX_Parse(int argc, const char *const *argv, q2px_otx_request_t *out,
                    char *reason, size_t reason_size);
int Q2PX_OTX_ValidateConfig(const q2px_otx_config_t *config, char *reason, size_t size);
int Q2PX_OTX_EditConfig(const q2px_otx_request_t *request, q2px_otx_config_t *config);
const char *Q2PX_OTX_Help(void);
int Q2PX_OTX_EncodeConfig(const q2px_otx_config_t *config, void *bytes, size_t length);
int Q2PX_OTX_DecodeConfig(const void *bytes, size_t length, q2px_otx_config_t *out);
int Q2PX_OTX_RequestText(const q2px_otx_request_t *request, char *text, size_t size);
int Q2PX_OTX_NormalizeMaps(const char *input, char *out, size_t size);
#endif
