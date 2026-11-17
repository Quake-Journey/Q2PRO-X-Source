/*
Q2PRO-X 1.6 Final HF1 - optional 32-bit audio helper (client side).

The helper (baseq2/q2pro-x/utils/q2pro-x-openal32.exe) is a separate x86
process that owns the real 32-bit OpenAL driver.  This module binds the QAL
function pointers to typed stubs that talk to it through shared memory; no
stub waits on the helper during a game frame.  It is used ONLY when the
player selects al_provider 3; Auto never starts it.

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#pragma once

#include "qal.h"

void        QALB_RegisterCvars(void);

/* QAL_Init for al_provider 3.  Returns QAL_RESULT_PENDING while the helper is
 * starting (S_Init then leaves without touching saved settings), >= 0 when the
 * ready helper was bound and `accept` succeeded, QAL_RESULT_FAIL with `err`
 * when the helper failed. */
int         QALB_Init(qal_accept_t accept, qal_active_t *active, char *err, size_t errlen);

/* QAL_Shutdown for the bridge: unbinds the stubs and asks the helper to close
 * its device.  The helper process stays for the next sound start. */
void        QALB_Unbind(void);

/* Terminates the helper process (leaving value 3, sound off, quit). */
void        QALB_Stop(void);

/* Every S_Update, also while sound is down.  Returns true when exactly one
 * snd_restart should be queued (the helper became ready, or failed). */
bool        QALB_Service(void);

/* End of the sound frame: wake the helper for the commands of this frame. */
void        QALB_EndFrame(void);

bool        QALB_FallbackEnabled(void);
const char *QALB_RequestedDevice(void);
const char *QALB_WantedDevice(void);
const char *QALB_DeviceList(void);
int         QALB_SampleRate(void);
bool        QALB_Running(void);
unsigned    QALB_FailedAtMs(void);  // when the helper last failed (Sys_Milliseconds)
const char *QALB_StateName(void);

/* Diagnostics for soundinfo and the sound report. */
void        QALB_PrintInfo(void (*print)(const char *fmt, ...));

/* Facade additions used by al.c (native providers keep the old calls). */
void        QAL_SetStreamGain(ALuint src, ALfloat gain);
void        QAL_EndInit(void);  // end of AL_Init: alGetError stops waiting
void        QAL_CopySampleOffset(ALuint from, ALuint to);
/* HF1 round 5 (Defect 5): the driver refused a source while the game took its
 * sources at start (exact errors).  ForgetFailedSource drops the name the
 * 32-bit transport had handed out for it; NoteSourceCapacity records how many
 * sources the driver holds, so a later alGenSources beyond that fails for the
 * caller at once instead of returning a name the driver never created.  Both
 * do nothing for a 64-bit provider (its alGenSources is exact anyway). */
void        QAL_ForgetFailedSource(ALuint name);
void        QAL_NoteSourceCapacity(int count);
/* snd_report on a 64-bit provider (al.c): the same silent probes the helper
 * runs on open, on an idle game source, every changed value restored.  Each
 * result is the AL error (0 = accepted) or -1 when the probe could not run. */
void        AL_ReportProbes(int *linear_err, int *offset_err, int *max_gain_err);
/* QueryPerformanceCounter in ms - the clock of the helper's log (D2 oracle). */
double      QALB_QpcMs(void);
