/* Server PMenu decoder and acknowledged navigation; no engine/UI dependencies. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#define MODUI_ROWS 64
#define MODUI_TEXT 512
typedef struct { int x, y; bool alternate; char text[MODUI_TEXT]; } modui_row_t;
typedef struct {
    modui_row_t rows[MODUI_ROWS];
    int count, selected;
    uint32_t identity;
} modui_snapshot_t;
typedef enum { MODUI_IDLE, MODUI_NEXT, MODUI_USE, MODUI_CANCEL } modui_action_t;
typedef struct {
    bool pending;
    int target, last;
    uint64_t visited;
    uint32_t identity, deadline;
} modui_navigation_t;
bool ModUI_Decode(const char *layout, modui_snapshot_t *out);
modui_action_t ModUI_Select(modui_navigation_t *nav, const modui_snapshot_t *s,
                           int target, uint32_t now);
modui_action_t ModUI_Confirm(modui_navigation_t *nav, const modui_snapshot_t *s,
                            uint32_t now);
void ModUI_Cancel(modui_navigation_t *nav);
/* UTF-8 letters and raw Quake atlas bytes remain distinct, including MVD. */
typedef struct { unsigned char byte; bool letter, alternate; } modui_glyph_t;
int ModUI_TextGlyphs(const char *text,bool byte_exact,modui_glyph_t *out,int cap);
/* Known server information rows are not clickable. Unknown actions still
 * require cursor confirmation; this hint never grants execution rights. */
bool ModUI_TeamPicker(const char *title);
bool ModUI_RowActionHint(const modui_snapshot_t *s,int row);
/* Display only: never rewrite the server snapshot or navigation identity. */
void ModUI_PresentRow(const modui_snapshot_t *s,int row,bool russian,
                      char *label,size_t label_size,char *hint,size_t hint_size);

/* Recognized text scoreboards only. Unknown layout operations fall back to
 * the engine layout renderer; server values and row order are never changed. */
typedef struct {
    int x,y,columns;
    bool header,footer,skip,spectator;
    char text[MODUI_TEXT],cells[8][MODUI_TEXT];
} modui_score_row_t;
typedef struct {
    int count;
    bool highscores;
    char map[MODUI_TEXT];
    modui_score_row_t rows[MODUI_ROWS];
} modui_score_t;
bool ModUI_DecodeScore(const char *layout,modui_score_t *out);
