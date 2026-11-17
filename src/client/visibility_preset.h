/* Visibility presets apply a fixed scope; cvar save ownership stays unchanged. */
#ifndef Q2PROX_VISIBILITY_PRESET_H
#define Q2PROX_VISIBILITY_PRESET_H
#define Q2PX_VISIBILITY_SLOTS 4
#define Q2PX_VISIBILITY_NAME_MAX 96
void CL_VisibilityPreset_Init(void);
void CL_VisibilityPreset_LoadSlot(int slot);
bool CL_VisibilityPreset_SlotValid(int slot);
bool CL_VisibilityPreset_SlotExists(int slot);
bool CL_VisibilityPreset_SlotLoadable(int slot);
bool CL_VisibilityPreset_SlotDisplayName(int slot, char *out, size_t size);
void CL_VisibilityPreset_RefreshSlotNames(void);
int CL_VisibilityPreset_SlotCount(void);
const char *CL_VisibilityPreset_SlotNameCvar(int slot);
int CL_VisibilityPreset_FindNameDuplicate(int slot, const char *name);
bool CL_VisibilityPreset_CommitSlotName(int slot, const char *name);
bool CL_VisibilityPreset_SaveSlot(int slot, bool allow_overwrite);
#endif
