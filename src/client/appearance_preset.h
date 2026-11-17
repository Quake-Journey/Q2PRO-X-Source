#pragma once
#include "shared/shared.h"
#define Q2PX_APPEARANCE_SLOTS 6
void CL_AppearancePreset_Init(void);
bool CL_AppearancePreset_SlotExists(int slot);
bool CL_AppearancePreset_SlotLoadable(int slot);
bool CL_AppearancePreset_SlotDisplayName(int slot, char *out, size_t size);
const char *CL_AppearancePreset_SlotNameCvar(int slot);
int CL_AppearancePreset_FindNameDuplicate(int slot, const char *name);
bool CL_AppearancePreset_CommitSlotName(int slot, const char *name);
bool CL_AppearancePreset_SaveSlot(int slot, bool overwrite);
void CL_AppearancePreset_LoadSlot(int slot);
