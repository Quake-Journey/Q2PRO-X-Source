/*
Copyright (C) 2026 Q2PRO-X

OpenTDM-X integration host (contract v1, doc/design/otx_integration_v1.md).
The client knows the mechanisms only; pages, settings, presets, maps and the
roster come from the installed bot package generation.
*/

#pragma once

#include "shared/shared.h"
#include "common/cvar.h"
#include "otx_json.h"

#define OTX_HOST_UI         1
#define OTX_HOST_CATALOG    1
#define OTX_HOST_IPC        1
#define OTX_HOST_PACKAGE    1
#define OTX_CVAR_PREFIX     "cl_otx_cfg_"
#define OTX_MAX_PARAMS      1024
#define OTX_VALUE_MAX       1024

typedef enum {
    OTXT_BOOL, OTXT_INT, OTXT_FLOAT, OTXT_ENUM, OTXT_STRING, OTXT_MAPLIST, OTXT_MAPSTYLES, OTXT_MAP
} otx_type_t;

typedef struct {
    const char *value;
    const oj_node_t *label;
} otx_option_t;

typedef struct {
    const char *id, *server_cvar, *group, *unit, *widget, *phase, *def;
    otx_type_t type;
    bool has_min, has_max, preset;
    double min, max, step;
    otx_option_t *options;      // enum options; mapstyles: styles
    int num_options;
    otx_option_t *special;      // values accepted outside the numeric range (Auto)
    int num_special;
    int pair_le;                // index or -1
    int limit_param;            // index or -1
    const oj_node_t *limits;    // {"value": "max", "*": "max"}
    const oj_node_t *label, *help, *model_overrides;
    int roster_entry;           // -1 or entry index
    const char *roster_field;
    int explicit_change;        // 1 add, -1 remove, 0 untouched
    cvar_t *cvar;               // cl_otx_cfg_<id>
} otx_param_t;

typedef struct {
    const char *id;
    const oj_node_t *label;
    const oj_node_t *fields;    // {"profile": "<param id>", ...}
} otx_roster_entry_t;

typedef struct {
    const char *id, *name;
    char reason[96];
    bool session_available;
} otx_map_t;

typedef struct {
    char *id;                   // factory id or user file stem
    char *path;                 // user preset file (NULL for factory)
    char *name_en, *name_ru;    // user: same text in both
    oj_node_t *doc;
    bool user;
} otx_preset_t;

typedef struct {
    bool loaded;
    char error[256];
    char root[MAX_OSPATH];      // .../baseq2/q2pro-x/otx
    char dir[MAX_OSPATH];       // active generation directory
    const char *package_id, *version, *channel, *date;
    int release_seq;
    oj_node_t *manifest, *catalog, *menu;
    otx_param_t *params;
    int num_params;
    otx_roster_entry_t *roster;
    int num_roster;
    otx_map_t *maps;
    int num_maps;
    otx_preset_t *presets;      // factory first, then user
    int num_presets, num_factory;
    unsigned generation;        // bumps on every reload (menus rebuild)
    unsigned preset_list;       // bumps when the user presets change (preset pages rebuild)
} otx_host_t;

extern otx_host_t otx;

// ---- host core (otx_host.c)
void OTX_HostInit(void);
void OTX_HostShutdown(void);
void OTX_HostReload(void);
void OTX_HostFrame(void);
bool OTX_RootPath(char *out, size_t size, const char *rel);   // root + "/" + rel
bool OTX_StateWritable(void);
intptr_t OTX_TryLock(const char *file, char *why, size_t size);
void OTX_Unlock(intptr_t lock);
bool OTX_ReadRecord(const char *path, size_t limit, oj_node_t **out, char *why, size_t size);
bool OTX_WriteAtomic(const char *path, const char *data, size_t len, char *why, size_t size);
bool OTX_HostValidateDir(const char *dir, char *why, size_t size);
int OTX_ParamIndex(const char *id);
const char *OTX_ParamValue(int i);
bool OTX_ParamValidate(int i, const char *value, const char *const *proposed, char *why, size_t size);
bool OTX_ParamSet(int i, const char *value, char *why, size_t size);
void OTX_ParamReset(int i);
int OTX_RosterField(int entry, const char *field);           // param index or -1
const char *OTX_OptionLabel(const otx_param_t *p, const char *value, bool ru);
const char *OTX_Text(const oj_node_t *labels, const char *def);   // current UI language
bool OTX_RussianUI(void);
int OTX_InvalidParams(char *first_id, size_t size);
// presets
bool OTX_PresetApply(int index, char *why, size_t size);
bool OTX_PresetSaveUser(const char *name, int overwrite_index, char *why, size_t size);
bool OTX_PresetRename(int index, const char *name, char *why, size_t size);
bool OTX_PresetDelete(int index, char *why, size_t size);
bool OTX_PresetDuplicate(int index, char *why, size_t size);
void OTX_PresetState(char *out, size_t size);
void OTX_ReloadUserPresets(void);
// maps
int OTX_MapIndex(const char *id);
bool OTX_MapEnsureClient(int i, char *why, size_t size);
bool OTX_PrepareSessionMaps(const char *home, int start, char *why, size_t size);
const char *OTX_SessionParamValue(int i, char rotation[OTX_VALUE_MAX]);
// snapshot of every native value for a session
bool OTX_WriteSnapshot(const char *ospath, const char *session, char *why, size_t size);

// ---- local session controller (otx_session.c)
typedef enum { OTXS_NONE, OTXS_STARTING, OTXS_RUNNING, OTXS_STOPPING, OTXS_FAILED } otx_session_state_t;
void OTX_SessionInit(void);
void OTX_SessionShutdown(void);
void OTX_SessionFrame(void);
bool OTX_SessionStart(char *why, size_t size);
void OTX_SessionStop(void);
bool OTX_SessionRunning(void);
otx_session_state_t OTX_SessionState(void);
void OTX_SessionStatusText(char *out, size_t size);
bool OTX_SessionPending(void);
void OTX_SessionPendingText(char *out, size_t size);
void OTX_SessionPendingIds(char *out, size_t size);
const char *OTX_SessionPhase(void);
void OTX_SessionApplyNow(void);
void OTX_SessionReturn(void);
void OTX_SessionDesiredChanged(void);
bool OTX_SessionOwnsAddress(const char *address);
bool OTX_SessionOwnedProcessRunning(void);

// ---- updater (otx_update.c)
void OTX_UpdateInit(void);          // runs a pending activation before the host loads
void OTX_UpdateShutdown(void);
void OTX_UpdateFrame(void);
void OTX_UpdateCheckNow(bool manual);
void OTX_UpdateDownload(void);
void OTX_UpdateCancel(void);
void OTX_UpdateRestart(void);
void OTX_UpdateStateText(char *out, size_t size);
float OTX_UpdateProgress(void); // 0..1 download, -1 unknown / verification
void UI_OTXUpdateDialogOpen(void);
void UI_OTXUpdateDialogInit(void);
void OTX_UpdateNextCheckText(char *out, size_t size);
bool OTX_UpdateAvailable(void);
bool OTX_UpdateStaged(void);
bool OTX_UpdateBusy(void);       // a check or a download is running
bool OTX_UpdateHandshakeResult(const char *id, bool ok, const char *reason);   // first session of a new generation
bool OTX_UpdateRecoverLoadFailure(const char *why);   // true: current.json now names the fallback

// ---- menus (ui/otx_menu.c)
void UI_OTXInit(void);
void UI_OTXShutdown(void);
void UI_OTXInvalidate(void);
