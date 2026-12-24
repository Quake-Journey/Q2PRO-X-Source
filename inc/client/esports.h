#pragma once
#include "shared/shared.h"

typedef enum { ESPORTS_OFF, ESPORTS_BALANCED, ESPORTS_MAXIMUM } esports_mode_t;
/* Only the connected server's profile selects this value. Renderers read it
 * independently of archived cvars, including while a config is being saved. */
extern esports_mode_t cl_esports_mode;
const char *CL_EsportsActiveModeName(void);
void CL_EsportsInit(void);
void CL_EsportsServer(const char *gamedir);
void CL_EsportsDisconnect(void);
void CL_EsportsInput(void);
void CL_EsportsBeginFrame(void);
unsigned CL_EsportsMeterEpoch(void);
void CL_EsportsGpu(float milliseconds);
void R_EsportsStatus(void);
void CL_EsportsPresent(bool success, uint64_t finished);
void CL_EsportsDraw(qhandle_t font);

bool CL_EsportsEditing(void);
void CL_EsportsEditorClose(void);
void CL_EsportsEditorMouse(int content_x, int content_y);
void CL_EsportsEditorKey(int key, bool down, bool inside);
void CL_EsportsEditorDraw(qhandle_t font);
