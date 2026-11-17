/*
 * Q2PRO-X 1.5 — single-line text editor shared by overlay fields.
 *
 * See inc/client/q2prox_textfield.h for why this exists.  The behaviour is
 * the Demo Browser search box's, which is the accepted one.
 */

#include "shared/shared.h"
#include "client/q2prox_textfield.h"
#include "client/keys.h"
#include "common/common.h"

#include <string.h>

/* The client delivers the unshifted key, so a field that wants `[Q2PRO-X]`
 * has to apply Shift itself.  US layout, same table the browser uses. */
static int tf_shift(int ch)
{
    if (ch >= 'a' && ch <= 'z')
        return ch - 'a' + 'A';
    switch (ch) {
    case '1':  return '!';
    case '2':  return '@';
    case '3':  return '#';
    case '4':  return '$';
    case '5':  return '%';
    case '6':  return '^';
    case '7':  return '&';
    case '8':  return '*';
    case '9':  return '(';
    case '0':  return ')';
    case '-':  return '_';
    case '=':  return '+';
    case '[':  return '{';
    case ']':  return '}';
    case '\\': return '|';
    case ';':  return ':';
    case '\'': return '"';
    case ',':  return '<';
    case '.':  return '>';
    case '/':  return '?';
    case '`':  return '~';
    default:   return ch;
    }
}

static void tf_clamp(q2px_textfield_t *f)
{
    if (f->len < 0)
        f->len = 0;
    if (f->len > f->size - 1)
        f->len = f->size - 1;
    if (f->cursor < 0)
        f->cursor = 0;
    if (f->cursor > f->len)
        f->cursor = f->len;
}

void Q2PX_TextField_Init(q2px_textfield_t *f, char *storage, int size,
                         const char *initial, bool digits_only)
{
    if (!f)
        return;
    memset(f, 0, sizeof(*f));
    f->buf         = storage;
    f->size        = size;
    f->digits_only = digits_only;
    if (!storage || size < 1)
        return;
    Q_strlcpy(storage, initial ? initial : "", (size_t)size);
    f->len    = (int)strlen(storage);
    f->cursor = f->len;
    f->scroll = 0;
}

/* Insert one already-resolved character AT the caret.  Appending instead of
 * inserting is what makes a caret decorative. */
static bool tf_insert(q2px_textfield_t *f, int ch)
{
    if (!f->buf || ch < 32 || ch > 126)
        return false;
    if (f->digits_only && (ch < '0' || ch > '9'))
        return true;                    /* consumed, deliberately ignored */
    if (f->len + 1 >= f->size)
        return true;                    /* full: consumed, nothing added */

    tf_clamp(f);
    memmove(&f->buf[f->cursor + 1], &f->buf[f->cursor],
            (size_t)(f->len - f->cursor + 1));
    f->buf[f->cursor] = (char)ch;
    f->len++;
    f->cursor++;
    return true;
}

static void tf_paste(q2px_textfield_t *f, char *(*get_clipboard)(void))
{
    if (!f->buf || !get_clipboard)
        return;
    char *cbd = get_clipboard();
    if (!cbd)
        return;

    tf_clamp(f);
    for (const char *p = cbd; *p && f->len + 1 < f->size; p++) {
        int c = (unsigned char)*p;
        /* A single-line field cannot hold a newline or a tab, and dropping
         * the rest of the paste silently would lose text the user can see on
         * their clipboard.  Fold them to a space instead. */
        if (c == '\n' || c == '\r' || c == '\t')
            c = ' ';
        else if (c < 32 || c > 126)
            c = '?';
        if (f->digits_only && (c < '0' || c > '9'))
            continue;
        memmove(&f->buf[f->cursor + 1], &f->buf[f->cursor],
                (size_t)(f->len - f->cursor + 1));
        f->buf[f->cursor] = (char)c;
        f->len++;
        f->cursor++;
    }
}

bool Q2PX_TextField_Key(q2px_textfield_t *f, int key,
                        char *(*get_clipboard)(void))
{
    /* The one place the live keyboard is consulted. */
    return Q2PX_TextField_KeyEx(f, key, Key_IsDown(K_CTRL) != 0,
                                Key_IsDown(K_SHIFT) != 0, get_clipboard);
}

bool Q2PX_TextField_KeyEx(q2px_textfield_t *f, int key, bool ctrl, bool shift,
                          char *(*get_clipboard)(void))
{
    if (!f || !f->buf)
        return false;
    tf_clamp(f);

    switch (key) {
    case K_BACKSPACE:
        if (f->cursor > 0) {
            memmove(&f->buf[f->cursor - 1], &f->buf[f->cursor],
                    (size_t)(f->len - f->cursor + 1));
            f->cursor--;
            f->len--;
        }
        return true;
    case K_DEL:
        if (f->cursor < f->len) {
            memmove(&f->buf[f->cursor], &f->buf[f->cursor + 1],
                    (size_t)(f->len - f->cursor));
            f->len--;
        }
        return true;
    case K_LEFTARROW:
        if (f->cursor > 0)
            f->cursor--;
        return true;
    case K_RIGHTARROW:
        if (f->cursor < f->len)
            f->cursor++;
        return true;
    case K_HOME:
        f->cursor = 0;
        return true;
    case K_END:
        f->cursor = f->len;
        return true;
    default:
        break;
    }

    if (ctrl) {
        if (key == 'v' || key == 'V') {
            tf_paste(f, get_clipboard);
            return true;
        }
        /* Every other Ctrl chord belongs to the surrounding control; letting
         * it fall through to tf_insert would type the bare letter. */
        return false;
    }

    if (key >= 32 && key < 127)
        return tf_insert(f, shift ? tf_shift(key) : key);

    return false;
}

bool Q2PX_TextField_Char(q2px_textfield_t *f, int ch)
{
    if (!f || !f->buf)
        return false;
    if (ch < 32 || ch > 126)
        return true;
    return tf_insert(f, ch);
}

void Q2PX_TextField_CaretAtColumn(q2px_textfield_t *f, int column)
{
    if (!f || !f->buf)
        return;
    if (column < 0)
        column = 0;
    f->cursor = f->scroll + column;
    tf_clamp(f);
}

void Q2PX_TextField_Window(q2px_textfield_t *f, int visible_chars,
                           int *out_first, int *out_caret_column)
{
    int first = 0, caret = 0;

    if (f && f->buf && visible_chars > 0) {
        tf_clamp(f);
        /* Keep the caret inside the box.  Without this a value longer than
         * the field simply disappears past the right edge and the caret with
         * it, which looks exactly like the field refusing to accept input. */
        if (f->scroll > f->cursor)
            f->scroll = f->cursor;
        if (f->cursor - f->scroll >= visible_chars)
            f->scroll = f->cursor - visible_chars + 1;
        if (f->scroll > f->len)
            f->scroll = f->len;
        if (f->scroll < 0)
            f->scroll = 0;
        first = f->scroll;
        caret = f->cursor - f->scroll;
    }

    if (out_first)
        *out_first = first;
    if (out_caret_column)
        *out_caret_column = caret;
}
