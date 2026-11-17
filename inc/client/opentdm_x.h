#ifndef CLIENT_OPENTDM_X_H
#define CLIENT_OPENTDM_X_H
#include <stdbool.h>
#include "shared/q2px_otx_control.h"
void CL_OTX_Init(void);
int CL_OTX_GetState(q2px_otx_state_t *state);
void CL_OTX_StageState(const q2px_otx_state_t *state);
bool CL_OTX_HasRemoteServer(void);
void CL_OTX_RemoteCommand(const q2px_otx_request_t *request);
void CL_OTX_ConsoleActivity(void);
#endif
