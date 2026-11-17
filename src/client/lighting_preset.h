/* Lighting presets apply a fixed scope; cvar save ownership stays unchanged. */
#ifndef Q2PROX_LIGHTING_PRESET_H
#define Q2PROX_LIGHTING_PRESET_H
#define Q2PX_LIGHTING_SLOTS 4
#define Q2PX_LIGHTING_NAME_MAX 96
void CL_LightingPreset_Init(void);
void CL_LightingPreset_LoadSlot(int slot);
bool CL_LightingPreset_SlotValid(int slot);
bool CL_LightingPreset_SlotExists(int slot);
bool CL_LightingPreset_SlotLoadable(int slot);
bool CL_LightingPreset_SlotDisplayName(int slot, char *out, size_t size);
void CL_LightingPreset_RefreshSlotNames(void);
int CL_LightingPreset_SlotCount(void);
const char *CL_LightingPreset_SlotNameCvar(int slot);
int CL_LightingPreset_FindNameDuplicate(int slot, const char *name);
bool CL_LightingPreset_CommitSlotName(int slot, const char *name);
bool CL_LightingPreset_SaveSlot(int slot, bool allow_overwrite);
#endif
