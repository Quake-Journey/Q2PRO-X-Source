/*
 * Q2PRO-X 1.5 — one single-line text editor for overlay fields.
 *
 * The Demo Browser's search box is the accepted behaviour in this client:
 * LEFT/RIGHT move the caret, HOME/END jump, BACKSPACE deletes to the left,
 * DEL to the right, Ctrl+V pastes at the caret, Shift produces the shifted
 * character, and typing inserts AT the caret instead of appending.
 *
 * Every one of those has to be handled from the overlay's own key event.  The
 * client's character-synthesis step never runs while a key lands on a bind in
 * the KEY_GAME state, so an overlay that waits for a character callback gets
 * nothing at all — which is exactly how the Game Statistics alias box ended up
 * able to delete but not type, and why its arrow keys fell through to the tab
 * switcher.
 *
 * The Demo Browser keeps its own accepted implementation untouched; this is
 * that behaviour extracted so a second field does not have to rediscover it.
 * The caller owns the storage and draws the text: this module only owns the
 * edit state.
 */
#ifndef Q2PROX_TEXTFIELD_H
#define Q2PROX_TEXTFIELD_H

#include "shared/shared.h"

typedef struct {
    char   *buf;            /* caller-owned, always NUL-terminated */
    int     size;           /* capacity of buf in bytes */
    int     len;
    int     cursor;         /* 0 .. len */
    int     scroll;         /* first visible glyph, kept so the caret shows */
    bool    digits_only;    /* a numeric field refuses everything else */
} q2px_textfield_t;

/* Bind the field to caller storage and load an initial value.  The caret
 * lands at the end, which is where someone who just opened a box to edit an
 * existing value expects to continue typing. */
void Q2PX_TextField_Init(q2px_textfield_t *f, char *storage, int size,
                         const char *initial, bool digits_only);

/* One key press while the field has focus.  Returns true when the field
 * consumed it, which the caller MUST honour before its own navigation —
 * otherwise LEFT/RIGHT reach the surrounding UI and move something else.
 *
 * ESC and ENTER are deliberately NOT consumed: cancelling and committing
 * belong to the surrounding control, not to the editor.
 *
 * `get_clipboard` may be NULL; Ctrl+V is then simply not consumed. */
bool Q2PX_TextField_Key(q2px_textfield_t *f, int key,
                        char *(*get_clipboard)(void));

/* The same thing with the modifier state passed in rather than read from the
 * live keyboard.  Shift decides WHICH character a key produces and Ctrl turns
 * `v` into a paste, so a version that reads the keyboard directly cannot be
 * tested for either — and those are exactly the two behaviours that were
 * missing.  Q2PX_TextField_Key is the production wrapper over this. */
bool Q2PX_TextField_KeyEx(q2px_textfield_t *f, int key, bool ctrl, bool shift,
                          char *(*get_clipboard)(void));

/* A character delivered through the client's character path, for the states
 * where that path does run.  Same insertion rules. */
bool Q2PX_TextField_Char(q2px_textfield_t *f, int ch);

/* Put the caret at a column of the CURRENTLY VISIBLE window, as a click
 * inside the box does.  `column` is measured from the first visible glyph, so
 * a scrolled field lands where the user actually pointed. */
void Q2PX_TextField_CaretAtColumn(q2px_textfield_t *f, int column);

/* Which slice of the text to draw, and where the caret sits inside it.
 * Updates the stored scroll so the caret is always inside the box: a value
 * longer than the field must stay editable, not vanish past the right edge. */
void Q2PX_TextField_Window(q2px_textfield_t *f, int visible_chars,
                           int *out_first, int *out_caret_column);

#endif /* Q2PROX_TEXTFIELD_H */
