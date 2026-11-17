#pragma once

#include "q2prox_cvar_info.h"
#include "common/q2prox_cmd_catalog.h"

/* Read-only union of documented and live registrations. Refresh on the client
 * thread before reading; pointers remain valid until the next refresh. */
bool CBR_Refresh(void);
void CBR_Shutdown(void);
int CBR_CvarCount(void);
const q2prox_cvar_info_t *CBR_CvarAt(int index);
int CBR_CommandCount(void);
const q2px_cmdcat_entry_t *CBR_CommandAt(int index);
