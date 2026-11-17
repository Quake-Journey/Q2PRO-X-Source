/*
 * avfx_contact_preset.h -- Q2PRO-X 1.6 Player Contact Effects preset domain.
 *
 * One descriptor registry (src/client/avfx_contact_preset_data.inc) is the
 * single source of truth for every contact cvar: name, Factory default, type,
 * range, menu group and preset ownership.  Registration, defaults, the schema
 * dump, the Factory catalog, the global-slot writer/loader, the live
 * configuration snapshot and every coverage guard read THAT table.  A second
 * name list anywhere is a contract violation (TZ 2026-08-25 section 4.4).
 *
 * The domain is disjoint from the ordinary AVFX preset domain in BOTH
 * directions:
 *   - `avfx_preset_cvar_name_()` in avfx.c explicitly rejects the whole
 *     cl_avfx_contact namespace, so no ordinary snapshot, defaults walk,
 *     compatibility reset or Preset Generator output can touch it;
 *   - nothing here collects, writes or resets an ordinary AVFX cvar, music,
 *     mod policy, Surface Volumes or Surface Drawing state.
 *
 * `cl_avfx` itself stays owned by the ordinary domain.  A contact preset may
 * issue `set cl_avfx "1"` as an activation prerequisite, but never claims it.
 */

#ifndef Q2PROX_AVFX_CONTACT_PRESET_H
#define Q2PROX_AVFX_CONTACT_PRESET_H

#include "avfx_contact_core.h"

#define Q2PX_CONTACT_GLOBAL_SLOTS       12
#define Q2PX_CONTACT_PRESET_NAME_MAX    96

/* Menu groups.  Drive the settings pages and the menu-coverage guard. */
typedef enum {
    Q2PX_CPG_GENERAL = 0,
    Q2PX_CPG_BLOOD,
    Q2PX_CPG_DECALS,
    Q2PX_CPG_DEBRIS,
    Q2PX_CPG_REFLECTION,
    Q2PX_CPG_VAPOR,
    Q2PX_CPG_BUDGET,
    Q2PX_CPG_WEAPON,
    Q2PX_CPG_COUNT
} q2px_contact_group_t;

typedef enum {
    Q2PX_CPT_BOOL = 0,
    Q2PX_CPT_INT,
    Q2PX_CPT_FLOAT
} q2px_contact_type_t;

typedef struct {
    const char          *name;
    const char          *def;
    q2px_contact_type_t  type;
    float                min_value;
    float                max_value;
    q2px_contact_group_t group;
    bool                 preset_owned;
    /* For a per-weapon descriptor: the owning weapon id, else Q2PX_CW_COUNT. */
    q2px_contact_weapon_t weapon;
} q2px_contact_desc_t;

/* Register every contact cvar exactly once.  Idempotent. */
void CL_AVFX_ContactPreset_Register(void);

/* Register the console commands of TZ section 9.3. */
void CL_AVFX_ContactPreset_RegisterCommands(void);

/* The descriptor registry. */
int  CL_AVFX_ContactPreset_DescCount(void);
const q2px_contact_desc_t *CL_AVFX_ContactPreset_Desc(int index);
const q2px_contact_desc_t *CL_AVFX_ContactPreset_FindDesc(const char *name);

/* Resolve the live cvar values into one clamped configuration snapshot for the
 * pure core.  Invalid / NaN values fall back to the Factory default. */
void CL_AVFX_ContactPreset_Config(q2px_contact_config_t *out);

/* Reset every preset-owned contact cvar to its Factory default. */
void CL_AVFX_ContactPreset_Defaults(void);

/* Typed, clamped reads of the values the Adapter needs every frame.  Going
 * through the Module keeps the registry the single source of truth for the
 * value AND its clamp; the Adapter never names a cvar. */
void CL_AVFX_ContactPreset_BloodColor(float *r, float *g, float *b, float *a);
void CL_AVFX_ContactPreset_SprayScales(float *velocity, float *spread,
                                       float *size);
void CL_AVFX_ContactPreset_PhysicsScales(float *gravity, float *drag);
void CL_AVFX_ContactPreset_DecalScales(float *size, float *alpha,
                                       float *roughness);
void CL_AVFX_ContactPreset_VaporScales(float *residue, float *smoke,
                                       float *height);
float CL_AVFX_ContactPreset_Viscosity(void);
bool  CL_AVFX_ContactPreset_HeatHazeWanted(void);
/* Contact-owned reflection gates.  The renderer reuses its shared snapshot
 * and mirror machinery, but never reads ordinary water/puddle settings. */
bool CL_AVFX_ContactSceneReflectWanted(void);
void CL_AVFX_ContactSceneReflectParams(float out[4]);
bool CL_AVFX_ContactModelReflectWanted(void);
void CL_AVFX_ContactModelReflectParams(float out[4]);

/* Global custom slots (1..12).  Real baseq2 files, mod-independent. */
bool CL_AVFX_ContactPreset_SlotValid(int slot);
bool CL_AVFX_ContactPreset_SlotExists(int slot);
bool CL_AVFX_ContactPreset_SlotLoadable(int slot);
bool CL_AVFX_ContactPreset_SlotDisplayName(int slot, char *out, size_t size);
void CL_AVFX_ContactPreset_RefreshSlotNames(void);
int  CL_AVFX_ContactPreset_SlotCount(void);
const char *CL_AVFX_ContactPreset_SlotNameCvar(int slot);
/* The slot whose display name already equals `name`, or 0.  Two slots may not
 * share a name: the modal repairs it instead of silently overwriting. */
int  CL_AVFX_ContactPreset_FindNameDuplicate(int slot, const char *name);
void CL_AVFX_ContactPreset_CommitSlotName(int slot, const char *name);
/* Atomic save.  `allow_overwrite` false fails closed when the slot exists. */
bool CL_AVFX_ContactPreset_SaveSlot(int slot, bool allow_overwrite);

/* Factory catalog. */
int  CL_AVFX_ContactPreset_FactoryCount(void);
const char *CL_AVFX_ContactPreset_FactoryId(int index);
const char *CL_AVFX_ContactPreset_FactoryPath(int index);

#endif /* Q2PROX_AVFX_CONTACT_PRESET_H */
