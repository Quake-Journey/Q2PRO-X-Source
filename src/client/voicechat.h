/*
 * Q2PRO-X Voice: client-side voice chat subsystem — public interface.
 */

#pragma once

#include <stdbool.h>

void   VC_Init(void);
void   VC_Shutdown(void);
void   VC_Frame(int msec);
void   VC_OnServerActive(void);
void   VC_OnDisconnect(void);
bool   VC_IsConnected(void);
const char *VC_GetStatusString(void);
bool   VC_IsSpeaking(const char *identity);
/* HF1 R8: the sound backend going down / coming up (OpenAL only). */
void   VC_SoundBackendDown(void);
void   VC_SoundBackendUp(void);
/* HF1 round 6: voice chat is switched on (sound keeps sources free for it). */
bool   VC_WantsSoundSources(void);
