// vis_items.h — client-side item visibility highlighting
#pragma once

#include "client.h"

// Item highlight class enum.
typedef enum {
    VI_NONE = 0,
    VI_HEALTH_SMALL,
    VI_HEALTH_MEDIUM,
    VI_HEALTH_LARGE,
    VI_HEALTH_MEGA,
    VI_ARMOR_SHARD,
    VI_ARMOR_JACKET,
    VI_ARMOR_COMBAT,
    VI_ARMOR_BODY,
    VI_ARMOR_SCREEN,
    VI_ARMOR_SHIELD,
    VI_WEAPON_SHOTGUN,
    VI_WEAPON_SSHOTGUN,
    VI_WEAPON_MACHINEGUN,
    VI_WEAPON_CHAINGUN,
    VI_WEAPON_GRENADE,
    VI_WEAPON_ROCKET,
    VI_WEAPON_HYPERBLASTER,
    VI_WEAPON_RAILGUN,
    VI_WEAPON_BFG,
    VI_AMMO,
    VI_POWERUP,
    VI_KEY,
    VI_COUNT
} vis_item_class_t;

// Highlight style.
#define VIS_STYLE_OFF        0
#define VIS_STYLE_SHELL      1
#define VIS_STYLE_TINT       2
#define VIS_STYLE_SHELL_TINT 3

void VI_Init(void);
bool VI_ApplySymbol(entity_t *ent, int number, int modelindex, vis_item_class_t cls);
void VI_Shutdown(void);
void VI_BuildCache(void);           // rebuild after configstring load
void VI_UpdateModelClass(int idx);  // refresh single model after late update
vis_item_class_t VI_Classify(int modelindex);
bloom_category_t VI_BloomCategory(vis_item_class_t cls);
bool VI_IsEnabled(void);
bool VI_ShouldHighlight(vis_item_class_t cls);
/* Q2PRO-X 2026-04-26 perf-debug: roll the per-frame highlight counters
 * (current → last + accumulator).  Call once per CL_AddPacketEntities,
 * BEFORE the entity loop runs.  See `vis_perf` console command. */
void VI_FrameBegin(void);

/* Q2PRO-X: read the configured RGB color for a highlight class.
 * Returns false for VI_NONE / out-of-range / null output.
 * Does NOT require VI_ShouldHighlight(cls) to be true — adaptive
 * timer/analytics colors borrow the highlight palette even when
 * the user has the highlight rendering itself disabled.
 * Alpha is left at 255; caller sets render alpha at draw site. */
bool VI_GetItemClassColor(vis_item_class_t cls, color_t *out);

/* Q2PRO-X: read the player-highlight colour for a client slot.
 * Mirrors VI_AddPlayerHighlight()'s mode dispatch (team / duel /
 * FFA / model / all) without actually emitting any draw entity.
 * Used by demo analytics adaptive-mode trail rendering so player
 * traffic samples can be coloured by the same palette the player
 * highlight system uses. Returns false when the active mode has
 * no committed colour for this slot (e.g. team mode with the
 * adapter not committed); caller falls back. Alpha stays 255. */
bool VI_GetPlayerSlotColor(int slot, color_t *out);
/* Submit semantic item-highlight intent.  The renderer-side composer owns
 * capability resolution; the client never suppresses a fill in anticipation
 * of a fold or batch path. */
void VI_AddHighlightEntity(const entity_t *original, vis_item_class_t cls);
void VI_AddHighlightFixture(void);
float VI_GetItemScale(vis_item_class_t cls);
float VI_GetPlayerScale(void);
void VI_UpdateDuelTracker(void);
void VI_UpdateTeamSource(void);
bool VI_ShouldHighlightPlayer(int entnum);
bool VI_PlayerPartTintWanted(void);
void VI_AddPlayerHighlight(const entity_t *original, int entnum);
void VI_AddPlayerWeaponPartHighlight(const entity_t *original, int entnum, int weapon_index);
void VI_ItemsInfo_f(void);

// Q2PRO-X player-model color overrides (mode 6 = model).
bool VI_PlayerModelColorCvarName(const char *model, char *out, size_t size);
bool VI_GetPlayerModelColor(const char *model, color_t *out_color, bool *has_override);
void VI_SetPlayerModelColor(const char *model, const char *color_str, from_t from);
void VI_ResetPlayerModelColor(const char *model, from_t from);

/* Upgrade cfg-loaded `cl_vis_player_model_color_*` cvars to
 * CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL so they survive the next
 * autosave. Idempotent. Callers: VI_Init, menu push sites, and
 * the Q2PROX writer entry points in main.c. */
void VI_UpgradeLoadedModelColorCvars(void);

/* Clear dynamic prefix cvars that were created during demo_visual cfg
 * apply (i.e. not in the pre-demo snapshot). Caller passes a predicate
 * so vis_items.c doesn't need to know the snapshot layout. Cleared via
 * FROM_CODE (no dirty). Used by Q2PROX_DemoVisualLeave to prevent
 * demo-only model-color overrides from leaking into mod-local cfg. */
void VI_ClearDemoCreatedModelColorCvars(
    bool (*was_in_snapshot)(const char *name, void *ctx),
    void *ctx);

// Preset palette shared with the menu editor.
int         VI_PlayerModelPresetCount(void);
const char *VI_PlayerModelPresetNameByIndex(int idx);
const char *VI_PlayerModelPresetValueByIndex(int idx);
int         VI_PlayerModelPresetIndexByValue(const char *hex);
