/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
*/

/*
 * MAPGEN-1 - the client's end of the Seam, in three calls.
 *
 *   CL_InitLocal -> Q2PROX_MapGen_Init       cvars and commands; starts nothing
 *   CL_Frame     -> Q2PROX_MapGen_Frame      one bounded pump, idle is free
 *   CL_Shutdown  -> Q2PROX_MapGen_Shutdown   stops any worker it owns
 *
 * The generator itself is in another process by contract 5.3; what this side
 * links is the Controller that owns that process, and nothing that builds a
 * map.
 */
#pragma once

void Q2PROX_MapGen_Init(void);
void Q2PROX_MapGen_Frame(void);
/* Declared in client/client.h as well, because Com_Quit lives in common and
   asks the question there. */
void Q2PROX_MapGen_Shutdown(void);
