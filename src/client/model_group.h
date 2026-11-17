// model_group.h — semantic model groups for gl_modulate_group_* (renderer
// metadata only; see model_group_registry.h for the pose rules).
#pragma once

#include "client.h"

void          CL_ModelGroup_BuildCache(void);          // after configstring load
void          CL_ModelGroup_UpdateModel(int modelindex); // single late model change
model_group_t CL_ModelGroup_Classify(const centity_state_t *s);
const char   *CL_ModelGroup_Name(model_group_t group);
void          CL_ModelGroup_Init(void);
void          CL_ModelGroup_Shutdown(void);
