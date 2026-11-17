/*
Copyright (C) 2003-2006 Andrey Nazarov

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
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

#pragma once

//
// field.h -- line editing
//

#define MAX_FIELD_TEXT  256

typedef struct {
    char    text[MAX_FIELD_TEXT];
    size_t  maxChars;
    size_t  visibleChars;
    size_t  cursorPos;
} inputField_t;

bool        IF_KeyEvent(inputField_t *field, int key);
bool        IF_CharEvent(inputField_t *field, int key);
/* Q2PRO-X 2026-04-27: insert one Unicode codepoint as raw text into the
 * field. Codepoint is delivered as UTF-8 bytes by the caller (Win32
 * WM_CHAR plumbing or the legacy ASCII synth path). The field stores
 * CP1251 internally — ASCII passes through, Cyrillic block U+0410..U+04FF
 * (plus Ё/ё) is converted to its single CP1251 byte. Codepoints outside
 * those ranges are dropped. Returns true if any byte was inserted. */
bool        IF_TextEvent(inputField_t *field, const char *utf8);
void        IF_Init(inputField_t *field, size_t visibleChars, size_t maxChars);
void        IF_Clear(inputField_t *field);
void        IF_Replace(inputField_t *field, const char *text);
int         IF_Draw(const inputField_t *field, int x, int y, int flags, qhandle_t font);
