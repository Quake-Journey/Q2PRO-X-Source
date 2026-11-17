/*
===========================================================================
Q2PRO-X 1.5 Network God — first-use Automatic permission modal (TZ 20.2).

Full Automatic is the only Network God mode that may change a setting without
asking, so it is the only one that needs an explicit, informed consent step.
This modal is that step: it names every permission with its default, names the
controls that are NEVER automatic, and writes `cl_network_god_auto_confirmed`
only when the player confirms.

The modal is the sole owner of that confirmation.  `network_god.c` refuses to
enter Automatic without it and asks for this dialog instead of silently
rewriting the mode, so a config edit alone can never arm automation.

Cancelling returns to the mode that was active before, exactly as the contract
requires — not to a hardcoded fallback.
===========================================================================
*/

#include "ui.h"
#include "dialog_style.h"
#include "client/ru_input.h"

/* the Keep transaction seam (corrective C5) */
bool CL_NetworkGod_GetKeepPending(char *name, size_t name_size,
                                  int *requested, int *value);
void CL_NetworkGod_KeepConfirmed(void);
void CL_NetworkGod_KeepCancelled(void);

/* the Lab arm transaction seam (corrective C6, TZ 5.5) */
bool CL_NetworkGod_GetLabStartPending(bool *remote, int *delay_ms,
                                      int *loss_pct, int *reorder_pct);
void CL_NetworkGod_LabStartConfirmed(void);
void CL_NetworkGod_LabStartCancelled(void);

#define NGC_W             560
#define NGC_MARGIN         18
#define NGC_X_SIZE UI_DialogCloseSize()
#define NGC_BTN_W         128
#define NGC_BTN_H UI_DialogButtonHeight()
#define NGC_BTN_GAP        22
#define NGC_BODY_TOP UI_DialogBodyTop()
#define NGC_CONTENT_GAP    16
#define NGC_BOTTOM_PAD     14
#define NGC_MAX_LINES 64
#define NGC_LINE_BUF      320

typedef enum { NGC_FOCUS_OK, NGC_FOCUS_CANCEL } ngc_focus_t;

typedef struct {
    vrect_t panel, close, ok, cancel;
    int body_y, body_width, body_lines;
} ngc_layout_t;

static menuFrameWork_t s_menu;
static ngc_focus_t s_focus;
static bool s_active;
static bool s_registered;
static int  s_previous_mode;

static bool NGC_Ru(void)
{
    return CL_MenuRussianDisplayEnabled();
}

/* Every body paragraph, in display order.  Kept as separate entries so each one
 * wraps on its own and a long Russian sentence can never push a neighbour off
 * the panel. */
static int NGC_Body(const char **out, int max, bool ru)
{
    int n = 0;

#define NGC_PUSH(s) do { if (n < max) out[n++] = (s); } while (0)
    NGC_PUSH(ru
        ? "Автоматический режим может сам менять только перечисленные ниже настройки. Каждое изменение проверяется и откатывается, если стало хуже."
        : "Automatic mode may change only the settings listed below. Every change is verified and rolled back if it does not help.");
    NGC_PUSH("");
    NGC_PUSH(ru
        ? "Адаптивный Laghax — по умолчанию разрешён: включает принятый адаптивный режим на сессию, когда коррекции предсказания растут."
        : "Adaptive Laghax - allowed by default: turns on the accepted adaptive mode for the session while prediction corrections grow.");
    NGC_PUSH(ru
        ? "Дублирование команд — по умолчанию разрешено: поднимает packetdup Q2PRO в границах протокола только по точным данным о потерях."
        : "Command redundancy - allowed by default: raises Q2PRO packetdup inside protocol bounds, only on exact loss evidence.");
    NGC_PUSH(ru
        ? "Щит джиттера — по умолчанию запрещён: подбирает буфер показа только для чужих игроков и не выше твоего предела."
        : "Jitter Shield - denied by default: sizes the remote-only presentation buffer, never above your own cap.");
    NGC_PUSH(ru
        ? "Автопорт при следующем подключении — по умолчанию запрещён: планирует существующую быструю пробу RTT до входа на сервер, никогда во время матча."
        : "Next-connect AutoPort - denied by default: schedules the existing fast RTT probe before connecting, never during a match.");
    NGC_PUSH(ru
        ? "Страж соединения — по умолчанию запрещён: ограниченное восстановление только после точного и уверенного отказа связи."
        : "Connection Guardian - denied by default: bounded recovery only after an exact, confident link failure.");
    NGC_PUSH("");
    NGC_PUSH(ru
        ? "Никогда автоматически не меняются: ощущение движения, фиксированное движение, предсказание игрока и оружия, адаптация пинга."
        : "Never changed automatically: movement feel, fixed move, player and weapon prediction, ping adaptation.");
    NGC_PUSH(ru
        ? "Разрешения можно изменить в любой момент: Сеть и предикт -> Network God -> Разрешения."
        : "You can change the permissions at any time: Network & Predict -> Network God -> Permissions.");
#undef NGC_PUSH
    return n;
}

static int NGC_Utf8SeqLen(byte b)
{
    if (b < 0x80) return 1;
    if ((b & 0xE0) == 0xC0) return 2;
    if ((b & 0xF0) == 0xE0) return 3;
    if ((b & 0xF8) == 0xF0) return 4;
    return 1;
}

static const char *NGC_FillLine(const char *src, int max_width, char *out)
{
    int len = 0, last_space_len = -1;
    const char *last_space_src = NULL;

    while (*src == ' ') src++;
    while (*src) {
        int n = NGC_Utf8SeqLen((byte)*src);
        const char *seq = src;
        char first = *src;
        if (len + n >= NGC_LINE_BUF - 1) break;
        for (int i = 0; i < n && *src; i++) out[len++] = *src++;
        out[len] = '\0';
        if (UI_DialogTextWidth(out) > max_width && len > n) {
            len -= n;
            out[len] = '\0';
            src = seq;
            break;
        }
        if (first == ' ') {
            last_space_len = len;
            last_space_src = src;
        }
    }
    out[len] = '\0';
    if (*src && *src != ' ' && last_space_src) {
        out[last_space_len] = '\0';
        src = last_space_src;
    }
    while (len > 0 && out[len - 1] == ' ') out[--len] = '\0';
    return src;
}

/* Wrap every paragraph into the shared line array.  Returns the line count. */
typedef int (*ngc_body_fn)(const char **out, int max, bool ru);

static int NGC_WrapBody(ngc_body_fn body, int max_width,
                        char lines[][NGC_LINE_BUF])
{
    const char *para[16];
    int paras = body(para, q_countof(para), NGC_Ru());
    int count = 0;

    for (int i = 0; i < paras && count < NGC_MAX_LINES; i++) {
        const char *p = para[i];
        if (!*p) {                      /* deliberate blank separator */
            lines[count++][0] = '\0';
            continue;
        }
        while (*p && count < NGC_MAX_LINES) {
            while (*p == ' ') p++;
            if (!*p) break;
            p = NGC_FillLine(p, max_width, lines[count++]);
        }
    }
    return count;
}

static int NGC_Wrap(int max_width, char lines[][NGC_LINE_BUF])
{
    return NGC_WrapBody(NGC_Body, max_width, lines);
}

static void NGC_LayoutForRaw(ngc_layout_t *l, ngc_body_fn body)
{
    char lines[NGC_MAX_LINES][NGC_LINE_BUF];
    int w = min(NGC_W, uis.width - 24);
    const int body_width = max(96, w - 2 * NGC_MARGIN);
    const int body_lines = max(1, NGC_WrapBody(body, body_width, lines));
    const int button_y = NGC_BODY_TOP + body_lines * UI_DialogRowHeight()
                       + NGC_CONTENT_GAP;
    int h = button_y + NGC_BTN_H + NGC_BOTTOM_PAD;

    l->panel = (vrect_t){ (uis.width - w) / 2, (uis.height - h) / 2, w, h };
    l->close = (vrect_t){ l->panel.x + w - NGC_X_SIZE - 6,
                          l->panel.y + 6, NGC_X_SIZE, NGC_X_SIZE };
    l->body_y = l->panel.y + NGC_BODY_TOP;
    l->body_width = body_width;
    l->body_lines = body_lines;
    {
        int buttons = 2 * NGC_BTN_W + NGC_BTN_GAP;
        int bx = l->panel.x + (w - buttons) / 2;
        int by = l->panel.y + button_y;
        l->ok = (vrect_t){ bx, by, NGC_BTN_W, NGC_BTN_H };
        l->cancel = (vrect_t){ bx + NGC_BTN_W + NGC_BTN_GAP, by,
                               NGC_BTN_W, NGC_BTN_H };
    }
}

static void NGC_LayoutFor(ngc_layout_t *l, ngc_body_fn body)
{
    ui_dialog_fit=1;
    for(int attempt=0;attempt<24;attempt++) {
        NGC_LayoutForRaw(l, body);
        if(l->panel.height<=uis.height-20) break;
        ui_dialog_fit*=.9f;
    }
}

static void NGC_Layout(ngc_layout_t *l)
{
    NGC_LayoutFor(l, NGC_Body);
}

static void NGC_DrawRect(const vrect_t *r, uint32_t color)
{
    R_DrawFill32(r->x, r->y, r->width, 1, color);
    R_DrawFill32(r->x, r->y + r->height - 1, r->width, 1, color);
    R_DrawFill32(r->x, r->y, 1, r->height, color);
    R_DrawFill32(r->x + r->width - 1, r->y, 1, r->height, color);
}

static void NGC_DrawButton(const vrect_t *r, const char *label, bool selected)
{
    const bool hover = UI_CursorInRect(r);
    uint32_t fill = selected || hover ? MenuColors_Get(MENU_COLOR_DIALOG_SELECTED, MakeColor(42, 92, 118, 240))
                                      : MenuColors_Get(MENU_COLOR_DIALOG_BUTTON, MakeColor(30, 54, 70, 230));
    uint32_t rim = selected ? MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(205, 235, 255, 255))
                 : hover ? MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(145, 195, 225, 240))
                         : MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(85, 125, 150, 220));

    R_DrawFill32(r->x, r->y, r->width, r->height, fill);
    NGC_DrawRect(r, rim);
    R_SetColor(MenuColors_Get((selected || hover) ? MENU_COLOR_DIALOG_SELECTED_TEXT : MENU_COLOR_DIALOG_BUTTON_TEXT, MakeColor(238, 247, 255, 255)));
    UI_DialogButtonText(r, label);
    R_ClearColor();
}

static void NGC_DrawModal(ngc_body_fn body, const char *title,
                          const char *ok_label, ngc_focus_t focus)
{
    char lines[NGC_MAX_LINES][NGC_LINE_BUF];
    ngc_layout_t l;
    bool ru = NGC_Ru();
    int count, i;

    if (uis.menuDepth >= 2) {
        menuFrameWork_t *parent = uis.layers[uis.menuDepth - 2];
        if (parent->draw) parent->draw(parent); else Menu_Draw(parent);
    }
    R_ClearColor();
    R_DrawFill32(0, 0, uis.width, uis.height, MakeColor(0, 0, 0, 155));

    NGC_LayoutFor(&l, body);
    R_DrawFill32(l.panel.x, l.panel.y, l.panel.width, l.panel.height,
                 MenuColors_Get(MENU_COLOR_DIALOG_PANEL, MakeColor(17, 22, 29, 244)));
    R_DrawFill32(l.panel.x, l.panel.y, l.panel.width, 2,
                 MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(120, 205, 245, 255)));
    NGC_DrawRect(&l.panel, MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(70, 125, 165, 235)));

    R_SetColor(MenuColors_Get(MENU_COLOR_DIALOG_TITLE, MakeColor(238, 247, 255, 255)));
    UI_DialogTitle(l.panel.x + l.panel.width / 2, l.panel.y + 15, UI_CENTER, title, l.panel.width - 2 * (NGC_X_SIZE + 12));
    R_ClearColor();

    count = NGC_WrapBody(body, l.body_width, lines);
    R_SetColor(MenuColors_Get(MENU_COLOR_DIALOG_TEXT, MakeColor(200, 218, 232, 255)));
    for (i = 0; i < count; i++) {
        if (!lines[i][0])
            continue;
        UI_DialogText(l.panel.x + NGC_MARGIN,
                        l.body_y + i * UI_DialogRowHeight(),
                        UI_LEFT, lines[i]);
    }
    R_ClearColor();

    NGC_DrawButton(&l.ok, ok_label, focus == NGC_FOCUS_OK);
    NGC_DrawButton(&l.cancel, ru ? "Отмена" : "Cancel",
                   focus == NGC_FOCUS_CANCEL);

    {
        bool hx = UI_CursorInRect(&l.close);
        R_DrawFill32(l.close.x, l.close.y, l.close.width, l.close.height,
                     hx ? MenuColors_Get(MENU_COLOR_DIALOG_SELECTED, MakeColor(132, 55, 60, 240)) : MenuColors_Get(MENU_COLOR_DIALOG_BUTTON, MakeColor(58, 39, 44, 230)));
        NGC_DrawRect(&l.close, hx ? MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(240, 175, 175, 255))
                                  : MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(120, 95, 105, 220)));
        R_SetColor(MenuColors_Get(MENU_COLOR_DIALOG_BUTTON_TEXT, MakeColor(245, 225, 225, 255)));
        UI_DialogButtonText(&l.close, "X");
        R_ClearColor();
    }
}

static void NGC_Draw(menuFrameWork_t *self)
{
    bool ru = NGC_Ru();
    (void)self;
    NGC_DrawModal(NGC_Body,
                  ru ? "Разрешения автоматического режима"
                     : "Automatic mode permissions",
                  ru ? "Включить" : "Enable", s_focus);
}

/* Confirming is the ONE writer of the confirmation flag, and it is also what
 * finally selects Automatic.  Doing both here means an aborted or crashed
 * dialog leaves the player exactly where they were. */
static void NGC_Confirm(void)
{
    cvar_t *confirmed = Cvar_FindVar("cl_network_god_auto_confirmed");
    cvar_t *mode = Cvar_FindVar("cl_network_god_mode");

    if (confirmed)
        Cvar_SetInteger(confirmed, 1, FROM_MENU);
    if (mode)
        Cvar_SetInteger(mode, 3, FROM_MENU);
    UI_PopMenu();
}

static void NGC_Cancel(void)
{
    cvar_t *mode = Cvar_FindVar("cl_network_god_mode");

    /* Back to the mode that was active before the request, never a fallback. */
    if (mode)
        Cvar_SetInteger(mode, s_previous_mode, FROM_MENU);
    UI_PopMenu();
}

static menuSound_t NGC_Keydown(menuFrameWork_t *self, int key)
{
    (void)self;

    if (key == K_ESCAPE || key == K_MOUSE2) {
        NGC_Cancel();
        return QMS_OUT;
    }
    if (key == K_TAB || key == K_DOWNARROW || key == K_KP_DOWNARROW ||
        key == K_UPARROW || key == K_KP_UPARROW ||
        key == K_LEFTARROW || key == K_KP_LEFTARROW ||
        key == K_RIGHTARROW || key == K_KP_RIGHTARROW) {
        s_focus = (s_focus == NGC_FOCUS_OK) ? NGC_FOCUS_CANCEL : NGC_FOCUS_OK;
        return QMS_MOVE;
    }
    if (key == K_ENTER || key == K_KP_ENTER) {
        if (s_focus == NGC_FOCUS_OK)
            NGC_Confirm();
        else
            NGC_Cancel();
        return QMS_IN;
    }
    if (key == K_MOUSE1) {
        ngc_layout_t l;
        NGC_Layout(&l);
        if (UI_CursorInRect(&l.close) || UI_CursorInRect(&l.cancel)) {
            NGC_Cancel();
            return QMS_OUT;
        }
        if (UI_CursorInRect(&l.ok)) {
            s_focus = NGC_FOCUS_OK;
            NGC_Confirm();
            return QMS_IN;
        }
        return QMS_SILENT;
    }
    return QMS_NOTHANDLED;
}

static bool NGC_Push(menuFrameWork_t *self)
{
    (void)self;
    s_active = true;
    return true;
}

static void NGC_Pop(menuFrameWork_t *self)
{
    (void)self;
    s_active = false;
    s_menu.nitems = 0;
}

static void NGC_Size(menuFrameWork_t *self) { (void)self; }

static void NGC_Build(void)
{
    memset(&s_menu, 0, sizeof(s_menu));
    s_menu.name = "q2prox_network_god_auto_confirm";
    s_menu.transparent = true;
    s_menu.push = NGC_Push;
    s_menu.pop = NGC_Pop;
    s_menu.size = NGC_Size;
    s_menu.draw = NGC_Draw;
    s_menu.keydown = NGC_Keydown;
}

void UI_NetworkGod_RequestAutoConfirm(int previous_mode)
{
    if (!uis.initialized) {
        /* No UI to ask with: the mode stays where it was and says why. */
        Com_Printf("Network God: Automatic needs the permission confirmation "
                   "from its menu.\n");
        return;
    }
    if (s_active) {
        UI_StartSound(QMS_BEEP);
        return;
    }
    s_previous_mode = Q_clip(previous_mode, 0, 2);
    s_focus = NGC_FOCUS_CANCEL;     /* the safe choice is pre-selected */
    UI_PushMenu(&s_menu);
}

static void NGC_Command_f(void)
{
    cvar_t *mode = Cvar_FindVar("cl_network_god_mode");
    int current = mode ? mode->integer : 0;

    /* Opened from the menu: the mode the player returns to on Cancel is the
     * one they have right now, unless they are already in Automatic. */
    UI_NetworkGod_RequestAutoConfirm(current >= 3 ? 2 : current);
}

/* ======================================================================
 * Corrective C5 (TZ 4.5) — the Keep confirmation modal.
 *
 * `network_god_keep` freezes the exact transaction and opens this dialog;
 * ONLY its OK completes the write, through CL_NetworkGod_KeepConfirmed(),
 * which revalidates the frozen identity against the CURRENT lease.  Cancel
 * and Escape write nothing.  The dialog lists the exact setting name, the
 * current requested value, the proposed persistent value, the verified
 * benefit and the trade-off.
 * ====================================================================== */

static menuFrameWork_t s_keep_menu;
static ngc_focus_t s_keep_focus;
static bool s_keep_active;

static int NGK_Body(const char **out, int max, bool ru)
{
    static char l_name[96], l_vals[128];
    char name[64] = "";
    int req = 0, val = 0;
    int n = 0;

    CL_NetworkGod_GetKeepPending(name, sizeof(name), &req, &val);
    Q_snprintf(l_name, sizeof(l_name), ru
               ? "Настройка: %s" : "Setting: %s", name);
    Q_snprintf(l_vals, sizeof(l_vals), ru
               ? "Сейчас запрошено: %d.  Будет записано: %d."
               : "Currently requested: %d.  Will be written: %d.", req, val);

#define NGK_PUSH(s) do { if (n < max) out[n++] = (s); } while (0)
    NGK_PUSH(ru
        ? "Сохранить проверенное изменение в настройки насовсем?"
        : "Persist the verified change into your configuration?");
    NGK_PUSH("");
    NGK_PUSH(l_name);
    NGK_PUSH(l_vals);
    NGK_PUSH("");
    NGK_PUSH(ru
        ? "Польза: проверка подтвердила улучшение на этом соединении, и изменение держится."
        : "Benefit: verification confirmed an improvement on this connection and the change holds.");
    NGK_PUSH(ru
        ? "Цена: настройка станет постоянной и будет действовать на всех серверах, пока ты не изменишь её сам."
        : "Trade-off: the setting becomes permanent and applies on every server until you change it yourself.");
    NGK_PUSH("");
    NGK_PUSH(ru
        ? "Отмена не меняет ничего: замена остаётся только на эту сессию."
        : "Cancel changes nothing: the override stays session-only.");
#undef NGK_PUSH
    return n;
}

static void NGK_Draw_(menuFrameWork_t *self)
{
    bool ru = NGC_Ru();
    (void)self;
    NGC_DrawModal(NGK_Body,
                  ru ? "Сохранить проверенное изменение"
                     : "Keep the verified change",
                  ru ? "Сохранить" : "Keep", s_keep_focus);
}

static void NGK_Confirm(void)
{
    CL_NetworkGod_KeepConfirmed();
    UI_PopMenu();
}

static void NGK_Cancel(void)
{
    CL_NetworkGod_KeepCancelled();
    UI_PopMenu();
}

static menuSound_t NGK_Keydown(menuFrameWork_t *self, int key)
{
    (void)self;
    if (key == K_ESCAPE || key == K_MOUSE2) {
        NGK_Cancel();
        return QMS_OUT;
    }
    if (key == K_TAB || key == K_DOWNARROW || key == K_KP_DOWNARROW ||
        key == K_UPARROW || key == K_KP_UPARROW ||
        key == K_LEFTARROW || key == K_KP_LEFTARROW ||
        key == K_RIGHTARROW || key == K_KP_RIGHTARROW) {
        s_keep_focus = (s_keep_focus == NGC_FOCUS_OK) ? NGC_FOCUS_CANCEL
                                                      : NGC_FOCUS_OK;
        return QMS_MOVE;
    }
    if (key == K_ENTER || key == K_KP_ENTER) {
        if (s_keep_focus == NGC_FOCUS_OK)
            NGK_Confirm();
        else
            NGK_Cancel();
        return QMS_IN;
    }
    if (key == K_MOUSE1) {
        ngc_layout_t l;
        NGC_LayoutFor(&l, NGK_Body);
        if (UI_CursorInRect(&l.close) || UI_CursorInRect(&l.cancel)) {
            NGK_Cancel();
            return QMS_OUT;
        }
        if (UI_CursorInRect(&l.ok)) {
            s_keep_focus = NGC_FOCUS_OK;
            NGK_Confirm();
            return QMS_IN;
        }
        return QMS_SILENT;
    }
    return QMS_NOTHANDLED;
}

static bool NGK_Push(menuFrameWork_t *self)
{
    (void)self;
    if (!CL_NetworkGod_GetKeepPending(NULL, 0, NULL, NULL))
        return false;           /* nothing frozen: refuse to open */
    s_keep_active = true;
    return true;
}

static void NGK_Pop(menuFrameWork_t *self)
{
    (void)self;
    /* Closing by any path cancels an unconfirmed transaction. */
    CL_NetworkGod_KeepCancelled();
    s_keep_active = false;
    s_keep_menu.nitems = 0;
}

static void NGK_Size(menuFrameWork_t *self) { (void)self; }

static void NGK_Command_f(void)
{
    if (!uis.initialized || s_keep_active) {
        CL_NetworkGod_KeepCancelled();
        return;
    }
    s_keep_focus = NGC_FOCUS_CANCEL;    /* the safe choice is pre-selected */
    UI_PushMenu(&s_keep_menu);
}

/* ======================================================================
 * Corrective C6 (TZ 5.5) — the Lab arm confirmation modal.
 *
 * EVERY Lab start, local included, is confirmed here.  A remote start is
 * additionally permitted only by cl_network_lab_allow_remote, and gets the
 * intensified wording.  OK revalidates endpoint/generation/permission via
 * CL_NetworkGod_LabStartConfirmed(); every other exit arms nothing.
 * ====================================================================== */

static menuFrameWork_t s_lab_menu;
static ngc_focus_t s_lab_focus;
static bool s_lab_active;

static int NGL_Body(const char **out, int max, bool ru)
{
    static char l_cfg[128];
    bool remote = false;
    int delay = 0, loss = 0, reorder = 0;
    int n = 0;

    CL_NetworkGod_GetLabStartPending(&remote, &delay, &loss, &reorder);
    Q_snprintf(l_cfg, sizeof(l_cfg), ru
               ? "Настроено: задержка %d мс, потери %d %%, перестановка %d %%."
               : "Configured: delay %d ms, loss %d %%, reorder %d %%.",
               delay, loss, reorder);

#define NGL_PUSH(s) do { if (n < max) out[n++] = (s); } while (0)
    NGL_PUSH(ru
        ? "Лаборатория НАМЕРЕННО испортит твоё соединение синтетическими задержкой, потерями и перестановкой пакетов."
        : "The Lab will DELIBERATELY damage your connection with synthetic delay, loss and packet reordering.");
    NGL_PUSH("");
    NGL_PUSH(l_cfg);
    NGL_PUSH("");
    if (remote) {
        NGL_PUSH(ru
            ? "ЭТО НАСТОЯЩИЙ УДАЛЁННЫЙ СЕРВЕР. Помехи почувствуешь ты и увидят другие игроки. Запускай только на сервере, где это разрешено тебе."
            : "THIS IS A REAL REMOTE SERVER. You will feel the impairment and other players will see it. Arm it only where you are allowed to.");
        NGL_PUSH("");
    }
    NGL_PUSH(ru
        ? "Всё созданное Лабораторией помечается как синтетика; остановка — одним действием (network_lab_stop или кнопка на вкладке)."
        : "Everything the Lab creates is marked synthetic; one action stops it (network_lab_stop or the tab button).");
#undef NGL_PUSH
    return n;
}

static void NGL_Draw_(menuFrameWork_t *self)
{
    bool ru = NGC_Ru();
    (void)self;
    NGC_DrawModal(NGL_Body,
                  ru ? "Запуск Лаборатории сети" : "Arm the Network Lab",
                  ru ? "Запустить" : "Arm", s_lab_focus);
}

static void NGL_Confirm(void)
{
    CL_NetworkGod_LabStartConfirmed();
    UI_PopMenu();
}

static void NGL_Cancel(void)
{
    CL_NetworkGod_LabStartCancelled();
    UI_PopMenu();
}

static menuSound_t NGL_Keydown(menuFrameWork_t *self, int key)
{
    (void)self;
    if (key == K_ESCAPE || key == K_MOUSE2) {
        NGL_Cancel();
        return QMS_OUT;
    }
    if (key == K_TAB || key == K_DOWNARROW || key == K_KP_DOWNARROW ||
        key == K_UPARROW || key == K_KP_UPARROW ||
        key == K_LEFTARROW || key == K_KP_LEFTARROW ||
        key == K_RIGHTARROW || key == K_KP_RIGHTARROW) {
        s_lab_focus = (s_lab_focus == NGC_FOCUS_OK) ? NGC_FOCUS_CANCEL
                                                    : NGC_FOCUS_OK;
        return QMS_MOVE;
    }
    if (key == K_ENTER || key == K_KP_ENTER) {
        if (s_lab_focus == NGC_FOCUS_OK)
            NGL_Confirm();
        else
            NGL_Cancel();
        return QMS_IN;
    }
    if (key == K_MOUSE1) {
        ngc_layout_t l;
        NGC_LayoutFor(&l, NGL_Body);
        if (UI_CursorInRect(&l.close) || UI_CursorInRect(&l.cancel)) {
            NGL_Cancel();
            return QMS_OUT;
        }
        if (UI_CursorInRect(&l.ok)) {
            s_lab_focus = NGC_FOCUS_OK;
            NGL_Confirm();
            return QMS_IN;
        }
        return QMS_SILENT;
    }
    return QMS_NOTHANDLED;
}

static bool NGL_Push(menuFrameWork_t *self)
{
    (void)self;
    if (!CL_NetworkGod_GetLabStartPending(NULL, NULL, NULL, NULL))
        return false;
    s_lab_active = true;
    return true;
}

static void NGL_Pop(menuFrameWork_t *self)
{
    (void)self;
    CL_NetworkGod_LabStartCancelled();  /* closing without OK arms nothing */
    s_lab_active = false;
    s_lab_menu.nitems = 0;
}

static void NGL_Size(menuFrameWork_t *self) { (void)self; }

static void NGL_Command_f(void)
{
    if (!uis.initialized || s_lab_active) {
        CL_NetworkGod_LabStartCancelled();
        return;
    }
    s_lab_focus = NGC_FOCUS_CANCEL;     /* the safe choice is pre-selected */
    UI_PushMenu(&s_lab_menu);
}

void UI_NetworkGod_Confirm_Init(void)
{
    NGC_Build();
    memset(&s_keep_menu, 0, sizeof(s_keep_menu));
    s_keep_menu.name = "q2prox_network_god_keep_confirm";
    s_keep_menu.transparent = true;
    s_keep_menu.push = NGK_Push;
    s_keep_menu.pop = NGK_Pop;
    s_keep_menu.size = NGK_Size;
    s_keep_menu.draw = NGK_Draw_;
    s_keep_menu.keydown = NGK_Keydown;
    if (s_registered)
        return;
    memset(&s_lab_menu, 0, sizeof(s_lab_menu));
    s_lab_menu.name = "q2prox_network_god_lab_confirm";
    s_lab_menu.transparent = true;
    s_lab_menu.push = NGL_Push;
    s_lab_menu.pop = NGL_Pop;
    s_lab_menu.size = NGL_Size;
    s_lab_menu.draw = NGL_Draw_;
    s_lab_menu.keydown = NGL_Keydown;
    Cmd_AddCommand("ui_network_god_auto_confirm", NGC_Command_f);
    Cmd_AddCommand("ui_network_god_keep_confirm", NGK_Command_f);
    Cmd_AddCommand("ui_network_god_lab_confirm", NGL_Command_f);
    s_registered = true;
}
