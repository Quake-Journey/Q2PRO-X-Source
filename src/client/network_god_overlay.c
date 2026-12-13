/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * network_god_overlay.c — Q2PRO-X 1.5 Network God presentation.
 *
 * Three adapters over ONE immutable snapshot:
 *
 *   1. the interactive overlay — Summary / Timeline / Recommendations /
 *      Modules / Lab, scrollable, movable, resizable, selectable, copyable;
 *   2. the Status Strip — seven connected nodes visualising the continuous
 *      control cycle LINK -> OBSERVE -> DIAGNOSE -> PLAN -> APPLY -> VERIFY
 *      -> GUARD, plus one visually separate background-traffic gauge; every
 *      cell has a stable glyph so colour is never the only carrier of meaning;
 *   3. the text HUD — one compact localized line, or two detailed ones.
 *
 * None of them samples packets, recomputes health, infers a plan or looks up
 * a network cvar by string.  The line model is rebuilt only when the snapshot
 * publication serial, the tab or the window geometry changes, so scrolling
 * can never rebuild the network model. The small HUD visibility latch consumes
 * only completed/problem flags plus explicit reveal events from the same
 * subsystem; it never runs a second network check and routine background
 * collection never becomes a reveal event.
 *
 * `cl_network_god_hud 0` performs no layout and no draw.  Network God Off
 * with the HUD explicitly enabled draws only a static `OFF / ВЫКЛ` state and
 * activates nothing.
 */

#include "menu_colors.h"
#include "client.h"
#include "arena_hud.h"
#include "network_god_overlay.h"
#include "interface_font.h"

uint64_t ng_overlay_layout_builds;
uint64_t ng_overlay_draw_calls;

#define NG_OV_MAX_LINES     256
#define NG_OV_LINE_CHARS    118
/* Row text is UTF-8: a Russian paragraph is ~2 BYTES per visible char, so the
 * byte buffer must hold the full char budget or the copy clamps mid-sequence —
 * which rendered as "?" glyphs with the rest of the sentence silently gone
 * (PO, Bugs/1 12:59).  3x leaves headroom for 3-byte punctuation. */
#define NG_OV_LINE_BYTES    (NG_OV_LINE_CHARS * 3 + 4)
#define NG_OV_MIN_W         420
#define NG_OV_MIN_H         200
#define NG_OV_PAD           10
#define NG_OV_TAB_W         12      /* tab pitch in characters — six tabs     */

/* Window chrome metrics.  A real title bar, a tab strip, a footer with the
 * report buttons and a visible resize grip: the PO rejected the first version
 * as a screen-wide text dump ("аляповато", Bugs/1 2026-08-01), so the overlay
 * is now a WINDOW — bounded by default, opaque, with clickable chrome. */
#define NG_OV_TITLE_H       (CONCHAR_HEIGHT + 10)
#define NG_OV_TAB_H         (CONCHAR_HEIGHT + 8)
#define NG_OV_FOOT_H        (CONCHAR_HEIGHT + 8)
#define NG_OV_ROW_H         (CONCHAR_HEIGHT + 3)
#define NG_OV_DEF_W         720
#define NG_OV_DEF_H         440
#define NG_OV_GRIP          14

/* A row may carry ONE governor action.  The row does not perform it: it issues
 * the ordinary console command, so the overlay can never become a second
 * decision path beside the one the Governor and its commands already own. */
typedef enum {
    NG_ACT_NONE = 0,
    NG_ACT_APPLY,
    NG_ACT_UNDO,
    NG_ACT_KEEP,
    NG_ACT_GUIDANCE,            /* invoke a semantic item via the facade */
    NG_ACT_GOTO_ACTION          /* route to the Action Center card (6.7) */
} ng_row_act_t;

/* ── display-list content model ─────────────────────────────────────────
 *
 * The tabs are laid out as CARDS on a scrollable canvas — a dashboard, not a
 * text dump.  The builder emits primitive rectangles and strings with content-
 * space coordinates; the draw translates them by the pixel scroll, clips them
 * to the content area and paints the interactive buttons on top with live
 * hover states.  `%-28s` column padding is banned: printf pads by BYTES, so a
 * UTF-8 label destroyed every column (PO, Bugs/1 13:00) — alignment here is
 * pixel positions only. */

#define NG_DL_RECTS   512
#define NG_DL_TEXTS   512
#define NG_DL_ZONES   24
#define NG_DL_HINTS   112
#define NG_DL_TEXT_B  360

typedef struct { short x, y, w, h; uint32_t c; } ng_dlr_t;
typedef struct { short x, y; uint32_t c; bool bold; char t[NG_DL_TEXT_B]; } ng_dlt_t;
typedef struct {
    short x, y, w, h;               /* content space                        */
    ng_row_act_t act;
    uint32_t act_id;
    ng_guid_id_t guid_id;           /* NG_ACT_GUIDANCE: the semantic item    */
    uint32_t guid_token;
    char cmd[48];                   /* non-empty: a console command instead  */
    char caption[64];
} ng_zone_t;

/* Hover hint: a content-space rectangle plus a pointer to a STATIC localized
 * string.  Rows point at literals chosen at build time, so 100+ hints cost a
 * hundred pointers, not kilobytes of copies. */
typedef struct {
    short x, y, w, h;
    const char *text;
} ng_hint_t;

static struct {
    bool     open;
    ng_tab_t tab;
    int      scroll;                /* PIXELS of content scrolled off-top   */
    bool     dragging, resizing;
    int      drag_dx, drag_dy;
    /* RAW window pixels, exactly as the platform layer delivers them.  The
     * overlay and the HUD are drawn under two DIFFERENT `R_SetScale` values,
     * so a single cached "logical" position could only ever be correct for one
     * of them; each consumer converts with its own effective scale instead. */
    int      mouse_x, mouse_y;
    int      win_x, win_y, win_w, win_h;

    /* cached display list, rebuilt on publish serial / tab / width change */
    ng_dlr_t rect[NG_DL_RECTS];
    ng_dlt_t text[NG_DL_TEXTS];
    ng_zone_t zone[NG_DL_ZONES];
    ng_hint_t hint[NG_DL_HINTS];
    int      nrects, ntexts, nzones, nhints;
    int      lines;                 /* text items — the harness liveness metric */
    int      content_h;
    int      cur_y;                 /* builder cursor                        */
    uint32_t built_serial;
    unsigned built_palette;
    ng_tab_t built_tab;
    int      built_w;
    /* Events -> Action Center routing (TZ 6.7): the semantic id to focus
     * and one pending scroll-to-card request. */
    ng_guid_id_t focus_guid;
    int      focus_y;           /* card y recorded by the builder, -1 none  */
    bool     focus_scroll_pending;

    /* chrome hit rectangles, HUD-logical pixels, refreshed by every draw */
    struct { int x, y, w, h; } btn_settings, btn_close, btn_copy, btn_save,
                               btn_servers, grip;

    /* HUD */
    bool     hud_edit;
    bool     hud_dragging;
    int      hud_drag_mx, hud_drag_my;      /* window pixels at drag start     */
    int      hud_drag_ox, hud_drag_oy;      /* configured offset at drag start */
    int      hud_drawn_x, hud_drawn_y, hud_drawn_w, hud_drawn_h;
    /* The drawn rectangle in RAW WINDOW pixels, refreshed by every draw so a
     * frame that drew nothing cannot leave a clickable ghost behind. */
    int      hud_win_x, hud_win_y, hud_win_w, hud_win_h;
    bool     hud_rect_valid;
    ng_hud_visibility_t hud_visibility;
    uint32_t hud_reveal_serial;
} ov;

/* ======================================================================
 * shared helpers
 * ====================================================================== */

static bool ng_ru(void)
{
    return CL_RussianDisplayEnabled();
}

static int ng_cvar_int(const char *name, int def)
{
    cvar_t *c = NG_Cvar(name);
    return c ? c->integer : def;
}

static float ng_cvar_float(const char *name, float def)
{
    cvar_t *c = NG_Cvar(name);
    return c ? c->value : def;
}

/* ── window pixels <-> the 2D space a layer is actually drawn in ──────────
 *
 * `screen.c` draws the overlay under `CL_NetworkGod_OverlayScale() *
 * scr.hud_scale` and the HUD under `CL_NetworkGod_HudScale() *
 * scr.hud_scale`, both inside the presentation rect.  Input arrives in raw
 * window pixels, so every hit-test and every drag has to cross that boundary
 * explicitly.  Comparing the two spaces directly is only accidentally correct
 * at scale 1.0 and silently wrong at every other UI scale, resolution or
 * pillarboxed aspect. */

static float ng_overlay_eff_scale(void)
{
    float s = CL_NetworkGod_OverlayScale() * SCR_GetHudScale();
    return s > 0.0f ? s : 1.0f;
}

static float ng_hud_eff_scale(void)
{
    float s = CL_NetworkGod_HudScale() * SCR_GetHudScale();
    return s > 0.0f ? s : 1.0f;
}

static int ng_win_to_logical(int v, int origin, float eff)
{
    return (int)((v - origin) * eff + 0.5f);
}

static int ng_logical_to_win(int v, int origin, float eff)
{
    return (int)(v / eff + 0.5f) + origin;
}

static uint32_t ng_alpha(uint32_t color, float a)
{
    color_t c;
    c.u32 = color;
    c.u8[3] = (byte)ng_clamp_int((int)(c.u8[3] * a), 0, 255);
    return c.u32;
}

static int ng_utf8_chars(const char *s)
{
    int n = 0;

    for (; s && *s; s++)
        if (((unsigned char)*s & 0xC0) != 0x80)
            n++;
    return n;
}

static size_t ng_utf8_bytes_for_chars(const char *s, int max_chars)
{
    const char *p = s;
    int n = 0;

    if (!s)
        return 0;
    while (*p && n < max_chars) {
        p++;
        while (((unsigned char)*p & 0xC0) == 0x80)
            p++;
        n++;
    }
    return (size_t)(p - s);
}

static int ng_draw_text(int x, int y, int flags, int max_chars, const char *s,
                        qhandle_t font)
{
    if (!s || !*s || max_chars <= 0)
        return x;
    ng_overlay_draw_calls++;
    if (IFaceFont_HudEnabled())
        return IFaceFont_DrawHudString(x, y, flags,
                                    ng_utf8_bytes_for_chars(s, max_chars), s, font);
    return R_DrawString(x, y, flags, (size_t)max_chars, s, font);
}

static void ng_fill(int x, int y, int w, int h, uint32_t c)
{
    if (w <= 0 || h <= 0)
        return;
    ng_overlay_draw_calls++;
    R_DrawFill32(x, y, w, h, c);
}

/* Palette, TZ 20.4.  Default / High Contrast / colour-vision-safe.  Every
 * state also has a stable glyph, so meaning survives any palette. */
static uint32_t ng_state_color(ng_node_state_t s, int palette)
{
    switch (palette) {
    case 1:     /* high contrast */
        switch (s) {
        case NG_NODE_IDLE:     return MakeColor(120, 120, 120, 255);
        case NG_NODE_WORKING:  return MakeColor(120, 220, 255, 255);
        case NG_NODE_HEALTHY:  return MakeColor(255, 255, 255, 255);
        case NG_NODE_WARN:     return MakeColor(255, 220,  40, 255);
        case NG_NODE_CRITICAL: return MakeColor(255,  70,  70, 255);
        }
        break;
    case 2:     /* colour-vision-safe (blue / orange family) */
        switch (s) {
        case NG_NODE_IDLE:     return MakeColor(110, 110, 118, 255);
        case NG_NODE_WORKING:  return MakeColor( 90, 160, 235, 255);
        case NG_NODE_HEALTHY:  return MakeColor( 60, 120, 200, 255);
        case NG_NODE_WARN:     return MakeColor(230, 160,  40, 255);
        case NG_NODE_CRITICAL: return MakeColor(200,  90,   0, 255);
        }
        break;
    default:
        switch (s) {
        case NG_NODE_IDLE:     return MakeColor(105, 110, 120, 255);
        case NG_NODE_WORKING:  return MakeColor( 90, 200, 235, 255);
        case NG_NODE_HEALTHY:  return MakeColor( 90, 210, 130, 255);
        case NG_NODE_WARN:     return MakeColor(235, 180,  60, 255);
        case NG_NODE_CRITICAL: return MakeColor(230,  85,  85, 255);
        }
        break;
    }
    return MakeColor(200, 200, 200, 255);
}

static const char *ng_node_label(ng_node_t n)
{
    static const char *const en[NG_NODE_COUNT] = {
        "LINK", "OBSERVE", "DIAGNOSE", "PLAN", "APPLY", "VERIFY", "GUARD"
    };
    static const char *const ru[NG_NODE_COUNT] = {
        "СВЯЗЬ", "НАБЛЮДЕНИЕ", "ДИАГНОЗ", "РЕШЕНИЕ", "ПРИМЕНЕНИЕ",
        "ПРОВЕРКА", "ЗАЩИТА"
    };
    if ((unsigned)n >= NG_NODE_COUNT)
        return "?";
    return ng_ru() ? ru[n] : en[n];
}

static const char *ng_health_label(ng_health_t h)
{
    const bool ru = ng_ru();
    switch (h) {
    case NG_HEALTH_NO_DATA:   return ru ? "НЕТ ДАННЫХ" : "NO DATA";
    case NG_HEALTH_EXCELLENT: return ru ? "НОРМА"      : "HEALTHY";
    case NG_HEALTH_GOOD:      return ru ? "ХОРОШО"     : "GOOD";
    case NG_HEALTH_UNSTABLE:  return ru ? "НЕСТАБИЛЬНО": "UNSTABLE";
    case NG_HEALTH_POOR:      return ru ? "ПЛОХО"      : "POOR";
    }
    return "?";
}

static const char *ng_mode_label(int mode)
{
    const bool ru = ng_ru();
    switch (mode) {
    case NG_MODE_OFF:       return ru ? "ВЫКЛ"       : "OFF";
    case NG_MODE_DIAGNOSIS: return ru ? "ДИАГНОСТИКА": "DIAGNOSIS";
    case NG_MODE_GUIDED:    return ru ? "С ПОДТВ."   : "GUIDED";
    case NG_MODE_AUTOMATIC: return ru ? "АВТО"       : "AUTO";
    }
    return "?";
}

static const char *ng_conf_label(ng_confidence_t c)
{
    const bool ru = ng_ru();
    switch (c) {
    case NG_CONF_UNKNOWN:    return ru ? "неизвестно"  : "unknown";
    case NG_CONF_SUGGESTIVE: return ru ? "возможно"    : "suggestive";
    case NG_CONF_STRONG:     return ru ? "уверенно"    : "strong";
    case NG_CONF_EXACT:      return ru ? "точно"       : "exact";
    }
    return "?";
}

static const char *ng_diag_label(ng_diag_id_t id)
{
    const bool ru = ng_ru();
    switch (id) {
    case NG_DIAG_HEALTHY:            return ru ? "Соединение в норме" : "Connection healthy";
    case NG_DIAG_HIGH_RTT:           return ru ? "Стабильно высокий реальный пинг" : "Stable high real RTT";
    case NG_DIAG_RTT_VARIATION:      return ru ? "Разброс реального пинга" : "RTT variation";
    case NG_DIAG_CADENCE_VARIATION:  return ru ? "Неровный приход серверных кадров" : "Authoritative cadence variation";
    case NG_DIAG_RECEIVE_GAPS:       return ru ? "Пропуски входящих пакетов" : "Downstream receive gaps";
    case NG_DIAG_SERVER_CLIENT_GAPS: return ru ? "Сервер не получил часть команд" : "Server reported missing client commands";
    case NG_DIAG_REORDER:            return ru ? "Переупорядочивание пакетов" : "Packet reordering";
    case NG_DIAG_SUPPRESSION:        return ru ? "Сервер подавил кадр" : "Server frame suppressed";
    case NG_DIAG_RELIABLE_BACKLOG:   return ru ? "Очередь надёжных сообщений" : "Reliable / fragment backlog";
    case NG_DIAG_LOCAL_STALL:        return ru ? "Локальное подвисание клиента" : "Local client stall";
    case NG_DIAG_COMMAND_PACING:     return ru ? "Ритм отправки команд" : "Command pacing";
    case NG_DIAG_PING_ADAPT_ACTIVE:  return ru ? "Адаптация пинга активна" : "Ping Adaptation active";
    case NG_DIAG_AUTOPORT_SCAN:      return ru ? "Идёт скан UDP-порта" : "NetAutoPort scan";
    case NG_DIAG_JITTER_SHIELD:      return ru ? "Jitter Shield добавляет задержку показа" : "Jitter Shield presentation delay";
    case NG_DIAG_LAB_SYNTHETIC:      return ru ? "Network Lab: синтетика" : "Network Lab synthetic";
    case NG_DIAG_GUARDIAN_INCIDENT:  return ru ? "Инцидент Connection Guardian" : "Guardian incident";
    case NG_DIAG_INSUFFICIENT_EVIDENCE: return ru ? "Недостаточно данных" : "Insufficient evidence";
    }
    return ng_diag_name(id);
}

/* The player-language explanation of a diagnosis: what it FEELS like in the
 * game and what to do about it.  The label names the condition, the hover
 * explains it — an event card nobody can decode is not a diagnosis (PO,
 * Bugs/1 14:59). */
static const char *ng_diag_hint(ng_diag_id_t id)
{
    const bool ru = ng_ru();
    switch (id) {
    case NG_DIAG_HEALTHY: return ru
        ? "Всё измерено, и всё в порядке: играть можно спокойно, вмешиваться не во что."
        : "Everything is measured and fine: play on, there is nothing to fix.";
    case NG_DIAG_HIGH_RTT: return ru
        ? "Пакеты физически долго идут до сервера: он далеко или маршрут длинный. В игре это постоянная задержка между действием и ответом. Настройками клиента не лечится — поможет только более близкий сервер."
        : "Packets physically take long to reach the server: it is far away or the route is long. In game this is a constant delay between action and response. No client setting cures it - only a closer server does.";
    case NG_DIAG_RTT_VARIATION: return ru
        ? "Пинг скачет: путь до сервера то быстрый, то медленный. Ощущается как «резиновое» управление. Частые причины: Wi-Fi, загруженный канал (торренты, видео), перегруженный роутер."
        : "The ping bounces: the path is fast one moment and slow the next. It feels like rubbery controls. Usual causes: Wi-Fi, a busy line (torrents, video), an overloaded router.";
    case NG_DIAG_CADENCE_VARIATION: return ru
        ? "Сервер присылает кадры мира неровно: то пачкой, то с паузой. Другие игроки дёргаются, хотя пинг может быть в норме. Именно от этого защищает Щит джиттера."
        : "The server delivers world frames unevenly: a burst, then a pause. Other players stutter even though the ping may be fine. This is exactly what the Jitter Shield protects against.";
    case NG_DIAG_RECEIVE_GAPS: return ru
        ? "Часть пакетов от сервера до тебя не доходит: мир замирает и прыгает. Обычно виноват канал — Wi-Fi, помехи, перегрузка. Страховка: дублирование команд и Щит джиттера."
        : "Some packets from the server never reach you: the world freezes and jumps. Usually the link is to blame - Wi-Fi, interference, congestion. Insurance: command redundancy and the Jitter Shield.";
    case NG_DIAG_SERVER_CLIENT_GAPS: return ru
        ? "Сервер сообщил, что не получил часть ТВОИХ команд: теряются пакеты от тебя к серверу. Для других игроков ты дёргаешься. Помогает дублирование команд (cl_packetdup)."
        : "The server reported missing some of YOUR commands: packets from you to the server are being lost. To other players you warp. Command redundancy (cl_packetdup) helps.";
    case NG_DIAG_REORDER: return ru
        ? "Пакеты приходят не в том порядке, в котором отправлены — признак нестабильного маршрута. Изредка — безобидно; постоянно — с маршрутом до сервера что-то не так."
        : "Packets arrive in a different order than sent - a sign of an unstable route. Occasionally - harmless; constantly - something is wrong on the path to the server.";
    case NG_DIAG_SUPPRESSION: return ru
        ? "Сервер намеренно пропустил кадр для тебя — обычно потому, что твой потолок трафика (rate) слишком мал для происходящего на карте. Проверь rate в карточке приёма."
        : "The server deliberately skipped a frame for you - usually because your bandwidth ceiling (rate) is too small for what is happening. Check rate in the receive card.";
    case NG_DIAG_RELIABLE_BACKLOG: return ru
        ? "Накопилась очередь служебных сообщений, которые сервер обязан доставить надёжно. Обычно рассасывается сама; постоянный рост — признак серьёзных потерь."
        : "A backlog of service messages the server must deliver reliably has built up. It usually drains by itself; steady growth signals serious loss.";
    case NG_DIAG_LOCAL_STALL: return ru
        ? "Подвисал сам клиент (загрузка, рывок кадров) — сеть ни при чём: пауза родилась на твоём компьютере."
        : "The client itself stalled (loading, a frame hitch) - the network is innocent: the pause was born on your machine.";
    case NG_DIAG_COMMAND_PACING: return ru
        ? "Твои команды уходят неровным ритмом. Часто это просевший FPS или ограничение пакетов: сервер видит твоё движение рывками."
        : "Your commands leave at an uneven rhythm. Often a dropped FPS or a packet cap: the server sees your movement in jerks.";
    case NG_DIAG_PING_ADAPT_ACTIVE: return ru
        ? "Напоминание: адаптация пинга сейчас намеренно добавляет задержку, которую ты сам настроил. Это не проблема сети."
        : "A reminder: Ping Adaptation is deliberately adding the delay you configured yourself. This is not a network problem.";
    case NG_DIAG_AUTOPORT_SCAN: return ru
        ? "Идёт автоподбор UDP-порта: клиент пробует несколько портов и выбирает самый быстрый. Во время скана возможны короткие искажения картины сети."
        : "The UDP port auto-probe is running: the client tries several ports and keeps the fastest. Short distortions of the network picture are possible during the scan.";
    case NG_DIAG_JITTER_SHIELD: return ru
        ? "Напоминание: Щит джиттера сглаживает ДРУГИХ игроков, чуть задерживая их показ. Твой прицел, стрельба и попадания не затронуты."
        : "A reminder: the Jitter Shield smooths OTHER players by presenting them slightly later. Your aim, firing and hits are untouched.";
    case NG_DIAG_LAB_SYNTHETIC: return ru
        ? "Эти помехи создала Лаборатория — намеренно, для теста. Реальная сеть может быть полностью здорова. Выключается на странице Лаборатории."
        : "This impairment was created by the Lab - deliberately, for a test. The real network may be perfectly healthy. Stop it on the Lab page.";
    case NG_DIAG_GUARDIAN_INCIDENT: return ru
        ? "Соединение замолкало, и Страж занимался восстановлением. Подробности — в карточке Стража на вкладке «Модули»."
        : "The connection went silent and the Guardian handled recovery. Details are in the Guardian card on the Modules tab.";
    case NG_DIAG_INSUFFICIENT_EVIDENCE: return ru
        ? "Данных пока мало, чтобы уверенно судить о сети: наблюдение продолжается. Просто подожди — оценка появится сама."
        : "Not enough evidence yet to judge the connection: observation continues. Just wait - the verdict appears by itself.";
    }
    return ng_diag_label(id);
}

/* A value that is not published yet reads as `collecting`, never as 0. */
static const char *ng_val(int v, char *tmp, size_t size)
{
    if (v == NG_NO_VALUE) {
        Q_strlcpy(tmp, ng_ru() ? "сбор" : "collecting", size);
        return tmp;
    }
    Q_snprintf(tmp, size, "%d", v);
    return tmp;
}

/* ======================================================================
 * line model
 * ====================================================================== */

/* ── palette ──────────────────────────────────────────────────────────── */

#define NG_C_TEXT   MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(224, 230, 240, 255))
#define NG_C_DIM    MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(138, 148, 164, 255))
#define NG_C_HEAD   MenuColors_Get(MENU_COLOR_WINDOW_TITLE, MakeColor(120, 200, 240, 255))
#define NG_C_WARN   MenuColors_Get(MENU_COLOR_WINDOW_WARNING, MakeColor(235, 180,  60, 255))
#define NG_C_HIGH   MenuColors_Get(MENU_COLOR_WINDOW_WARNING, MakeColor(242, 137,  42, 255))
#define NG_C_BAD    MenuColors_Get(MENU_COLOR_WINDOW_ERROR, MakeColor(232,  92,  92, 255))
#define NG_C_GOOD   MenuColors_Get(MENU_COLOR_WINDOW_SUCCESS, MakeColor(104, 214, 144, 255))
#define NG_C_SYN    MakeColor(190, 130, 235, 255)
#define NG_C_ACCENT MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor( 96, 178, 224, 255))
#define NG_C_CARD   MenuColors_Get(MENU_COLOR_WINDOW_PANEL, MakeColor( 21,  26,  37, 252))
#define NG_C_CARD_EDGE MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(46, 58, 80, 255))
#define NG_C_RULE   MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor( 36,  44,  60, 255))

#define NG_ROW_H    14              /* KV row pitch inside a card            */
#define NG_CARD_PAD 10
#define NG_CARD_GAP 10

/* ── display-list emitters ────────────────────────────────────────────── */

static void dl_rect(int x, int y, int w, int h, uint32_t c)
{
    ng_dlr_t *r;

    if (ov.nrects >= NG_DL_RECTS || w <= 0 || h <= 0)
        return;
    r = &ov.rect[ov.nrects++];
    r->x = (short)x; r->y = (short)y; r->w = (short)w; r->h = (short)h;
    r->c = c;
}

static void dl_text(int x, int y, uint32_t c, bool bold,
                    const char *fmt, ...) q_printf(5, 6);
static void dl_text(int x, int y, uint32_t c, bool bold, const char *fmt, ...)
{
    va_list ap;
    ng_dlt_t *t;

    if (ov.ntexts >= NG_DL_TEXTS)
        return;
    t = &ov.text[ov.ntexts++];
    t->x = (short)x; t->y = (short)y; t->c = c; t->bold = bold;
    va_start(ap, fmt);
    Q_vsnprintf(t->t, sizeof(t->t), fmt, ap);
    va_end(ap);
    ov.lines = ov.ntexts;
}

/* The interface font is fixed-cell, so pixel width == UTF-8 chars x cell. */
static int dl_tw(const char *s_)
{
    return ng_utf8_chars(s_) * CONCHAR_WIDTH;
}

/* Word-wrapped paragraph, stepping WHOLE UTF-8 characters.  Torn multi-byte
 * tails rendered as "?" with the rest of the sentence gone — the wrap must
 * never split inside a sequence (PO, Bugs/1 12:59). */
static int dl_par(int x, int y, int w_px, uint32_t c, const char *txt)
{
    const char *src = txt;
    int budget = w_px / CONCHAR_WIDTH;

    if (budget < 8)
        budget = 8;
    /* Readable measure: on a stretched-wide window an uncapped budget both
     * produced 200-character lines nobody can scan AND overran the per-item
     * byte buffer, truncating Cyrillic paragraphs mid-word (PO, Bugs/1
     * 16:39 — «...что это значит и чт»).  110 chars fit the buffer in the
     * worst 3-byte case. */
    if (budget > 110)
        budget = 110;
    while (*src) {
        const char *pch = src;
        const char *last_space = NULL;
        int chars = 0;
        char row[NG_DL_TEXT_B];
        size_t n;

        while (*pch && chars < budget) {
            if (*pch == ' ')
                last_space = pch;
            pch++;
            while (((unsigned char)*pch & 0xC0) == 0x80)
                pch++;
            chars++;
        }
        if (*pch && last_space && last_space > src)
            pch = last_space;
        n = (size_t)(pch - src);
        if (n > sizeof(row) - 1) {
            n = sizeof(row) - 1;
            while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80)
                n--;
        }
        memcpy(row, src, n);
        row[n] = '\0';
        dl_text(x, y, c, false, "%s", row);
        y += NG_ROW_H - 2;
        src = pch;
        while (*src == ' ')
            src++;
    }
    return y;
}

/* Confidence / state chip: a small filled tag whose colour is the meaning. */
static void dl_chip(int x, int y, uint32_t c, const char *txt)
{
    int w = dl_tw(txt) + 10;
    color_t base; base.u32 = c;
    dl_rect(x, y - 2, w, CONCHAR_HEIGHT + 4,
            MakeColor(base.u8[0] / 3, base.u8[1] / 3, base.u8[2] / 3, 235));
    dl_rect(x, y - 2, w, 1, c);
    dl_rect(x, y + CONCHAR_HEIGHT + 1, w, 1, c);
    dl_text(x + 5, y, c, false, "%s", txt);
}

/* Attach a hover hint to a content-space rectangle. */
static void dl_hint(int x, int y, int w, int h, const char *text)
{
    ng_hint_t *hh;

    if (!text || ov.nhints >= NG_DL_HINTS)
        return;
    hh = &ov.hint[ov.nhints++];
    hh->x = (short)x; hh->y = (short)y; hh->w = (short)w; hh->h = (short)h;
    hh->text = text;
}

/* Horizontal measure bar with a colored fill fraction. */
static void dl_bar(int x, int y, int w, int h, float frac, uint32_t c)
{
    int fw;
    if (frac < 0.0f) frac = 0.0f;
    if (frac > 1.0f) frac = 1.0f;
    fw = (int)(w * frac + 0.5f);
    dl_rect(x, y, w, h, MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(30, 36, 50, 255)));
    if (fw > 0)
        dl_rect(x, y, fw, h, c);
}

/* ── cards ────────────────────────────────────────────────────────────── */

static struct { int bg, left, right, bottom; int x, y, w; } dlc;

static int ng_content_w(void)
{
    return ov.win_w - 2 * NG_OV_PAD;
}

static void card_begin(const char *caption, uint32_t accent)
{
    dlc.x = NG_OV_PAD;
    dlc.y = ov.cur_y;
    dlc.w = ng_content_w();

    dlc.bg = ov.nrects;     dl_rect(dlc.x, dlc.y, dlc.w, 1, NG_C_CARD);
    dl_rect(dlc.x, dlc.y, dlc.w, 1, NG_C_CARD_EDGE);
    dlc.left = ov.nrects;   dl_rect(dlc.x, dlc.y, 1, 1, NG_C_CARD_EDGE);
    dlc.right = ov.nrects;  dl_rect(dlc.x + dlc.w - 1, dlc.y, 1, 1, NG_C_CARD_EDGE);
    dlc.bottom = ov.nrects; dl_rect(dlc.x, dlc.y, dlc.w, 1, NG_C_CARD_EDGE);

    if (caption) {
        dl_rect(dlc.x, dlc.y, 3, NG_ROW_H + 6, accent);
        dl_text(dlc.x + NG_CARD_PAD, dlc.y + 5, accent, true, "%s", caption);
        ov.cur_y = dlc.y + NG_ROW_H + 10;
    } else {
        ov.cur_y = dlc.y + NG_CARD_PAD;
    }
}

static void card_end(void)
{
    int h = ov.cur_y - dlc.y + NG_CARD_PAD - 4;

    ov.rect[dlc.bg].h = (short)h;
    ov.rect[dlc.left].h = (short)h;
    ov.rect[dlc.right].h = (short)h;
    ov.rect[dlc.bottom].y = (short)(dlc.y + h - 1);
    ov.cur_y = dlc.y + h + NG_CARD_GAP;
}

/* Attach the hover hint to the caption row itself: a section header must
 * explain what the section is FOR (PO, Bugs/1 15:00 — the РЕКОМЕНДАЦИИ
 * block carried no explanation at all). */
static void card_caption_hint(const char *text)
{
    dl_hint(dlc.x + 2, dlc.y + 2, dlc.w - 4, NG_ROW_H + 6, text);
}

/* Label dim on the left, value in its state colour at a fixed pixel column —
 * alignment that survives any font metric.  printf %-28s padding is banned:
 * it pads by BYTES and destroyed every UTF-8 column (PO, Bugs/1 13:00).
 *
 * `hint` is MANDATORY in spirit: a number without an explanation is exactly
 * the "cl_packetdup 0 -> 0" the PO rejected.  Hovering the row pops the hint
 * (default on, cl_network_god_overlay_hints). */
static void card_kv(const char *label, const char *hint, uint32_t vc,
                    const char *fmt, ...) q_printf(4, 5);
static void card_kv(const char *label, const char *hint, uint32_t vc,
                    const char *fmt, ...)
{
    va_list ap;
    char val[NG_DL_TEXT_B];
    int vx = dlc.x + (dlc.w * 2) / 5;

    va_start(ap, fmt);
    Q_vsnprintf(val, sizeof(val), fmt, ap);
    va_end(ap);
    dl_text(dlc.x + NG_CARD_PAD, ov.cur_y, NG_C_DIM, false, "%s", label);
    dl_text(vx, ov.cur_y, vc, false, "%s", val);
    dl_hint(dlc.x + 2, ov.cur_y - 2, dlc.w - 4, NG_ROW_H, hint);
    ov.cur_y += NG_ROW_H;
}

static void card_rule(void)
{
    dl_rect(dlc.x + NG_CARD_PAD, ov.cur_y + 1,
            dlc.w - 2 * NG_CARD_PAD, 1, NG_C_RULE);
    ov.cur_y += 5;
}

static void card_par(uint32_t c, const char *txt)
{
    ov.cur_y = dl_par(dlc.x + NG_CARD_PAD, ov.cur_y,
                      dlc.w - 2 * NG_CARD_PAD, c, txt) + 2;
}

/* A hero stat: small dim caption above a pseudo-bold value. */
static void card_stat(int x, const char *caption, const char *hint,
                      uint32_t vc, const char *val)
{
    dl_text(x, ov.cur_y, NG_C_DIM, false, "%s", caption);
    dl_text(x, ov.cur_y + NG_ROW_H - 2, vc, true, "%s", val);
    dl_hint(x - 4, ov.cur_y - 2, dl_tw(caption) + 40, 2 * NG_ROW_H + 2, hint);
}

/* A real button: recorded as an interaction zone, painted at draw time so it
 * can hover.  Clicking it issues the ordinary console command — the overlay
 * still decides nothing. */
static void card_button(const char *caption, ng_row_act_t act, uint32_t id)
{
    ng_zone_t *z;

    if (ov.nzones >= NG_DL_ZONES)
        return;
    z = &ov.zone[ov.nzones++];
    z->x = (short)(dlc.x + NG_CARD_PAD);
    z->y = (short)(ov.cur_y + 2);
    z->w = (short)(dl_tw(caption) + 22);
    z->h = (short)(NG_ROW_H + 6);
    z->act = act;
    z->act_id = id;
    z->cmd[0] = 0;
    Q_strlcpy(z->caption, caption, sizeof(z->caption));
    ov.cur_y += NG_ROW_H + 14;
}

/* A navigation button: opens the ordinary settings page of the block it sits
 * in, so on/off is always one click away from the state that describes it
 * (PO, Bugs/1 15:01).  It carries a console command instead of a governor
 * act, so `run_first_action` and the A/U/K shortcuts can never reach it. */
static void card_link_button(const char *caption, const char *page)
{
    ng_zone_t *z;

    if (ov.nzones >= NG_DL_ZONES)
        return;
    z = &ov.zone[ov.nzones++];
    z->x = (short)(dlc.x + NG_CARD_PAD);
    z->y = (short)(ov.cur_y + 2);
    z->w = (short)(dl_tw(caption) + 22);
    z->h = (short)(NG_ROW_H + 6);
    z->act = NG_ACT_NONE;
    z->act_id = 0;
    Q_snprintf(z->cmd, sizeof(z->cmd), "pushmenu %s\n", page);
    Q_strlcpy(z->caption, caption, sizeof(z->caption));
    ov.cur_y += NG_ROW_H + 14;
}

static void card_command_button(const char *caption, const char *cmd)
{
    ng_zone_t *z;

    if (ov.nzones >= NG_DL_ZONES || !caption || !cmd)
        return;
    z = &ov.zone[ov.nzones++];
    z->x = (short)(dlc.x + NG_CARD_PAD);
    z->y = (short)(ov.cur_y + 2);
    z->w = (short)(dl_tw(caption) + 22);
    z->h = (short)(NG_ROW_H + 6);
    z->act = NG_ACT_NONE;
    z->act_id = 0;
    z->guid_id = 0;
    z->guid_token = 0;
    Q_strlcpy(z->cmd, cmd, sizeof(z->cmd));
    Q_strlcpy(z->caption, caption, sizeof(z->caption));
    ov.cur_y += NG_ROW_H + 14;
}

/* ── formatting helpers ───────────────────────────────────────────────── */

static const char *ng_ms(int v, char *tmp, size_t size)
{
    if (v == NG_NO_VALUE)
        Q_strlcpy(tmp, ng_ru() ? "сбор..." : "collecting...", size);
    else
        Q_snprintf(tmp, size, ng_ru() ? "%d мс" : "%d ms", v);
    return tmp;
}

/* requested -> effective, in words: the bare "0 -> 0" told the player
 * nothing (PO, Bugs/1 14:08).  When automation holds an override the value
 * SAYS so; otherwise it reads as a plain setting. */
static const char *ng_req_eff(int req, int eff, const char *unit_ru,
                              const char *unit_en, char *tmp, size_t size)
{
    const bool ru = ng_ru();
    const char *unit = ru ? unit_ru : unit_en;

    if (eff != req)
        Q_snprintf(tmp, size,
                   ru ? "%d %s -> %d (изменила автоматика)"
                      : "%d %s -> %d (automation override)", req, unit, eff);
    else
        Q_snprintf(tmp, size, "%d %s", req, unit);
    return tmp;
}

static const char *ng_laghax_name(int v)
{
    const bool ru = ng_ru();
    switch (v) {
    case 0:  return ru ? "выключено" : "off";
    case 1:  return ru ? "фиксированное окно" : "fixed window";
    default: return ru ? "адаптивное" : "adaptive";
    }
}

/* Machine state names (ng_gov_state_name, ng_guard_verdict_name) stay stable
 * for the JSON report, the console info dump and the harnesses; the overlay
 * and the TXT report speak to the PLAYER.  "упр. off" and "Вердикт:
 * transient" told him nothing (PO, Bugs/1 16:18-16:20). */
const char *NG_GovStateDisp(ng_gov_state_t st, bool ru)
{
    switch (st) {
    case NG_GOV_OFF:                  return ru ? "выключено" : "off";
    case NG_GOV_BASELINING:           return ru ? "замер базовой линии" : "measuring the baseline";
    case NG_GOV_OBSERVING:            return ru ? "наблюдение" : "observing";
    case NG_GOV_PLAN_READY:           return ru ? "предложение готово" : "proposal ready";
    case NG_GOV_WAITING_CONFIRMATION: return ru ? "ждёт твоего подтверждения" : "waiting for your confirmation";
    case NG_GOV_APPLYING:             return ru ? "применяет изменение" : "applying a change";
    case NG_GOV_SETTLING:             return ru ? "даёт изменению устояться" : "letting the change settle";
    case NG_GOV_VERIFYING:            return ru ? "проверяет результат" : "verifying the result";
    case NG_GOV_STABLE:               return ru ? "изменение помогло и держится" : "the change helped and holds";
    case NG_GOV_ROLLING_BACK:         return ru ? "откатывает изменение" : "rolling the change back";
    case NG_GOV_COOLDOWN:             return ru ? "пауза между действиями" : "cooldown between actions";
    case NG_GOV_SUSPENDED:            return ru ? "приостановлено" : "suspended";
    }
    return ng_gov_state_name(st);
}

/* The pure core and the modules publish MACHINE strings (evidence, refusal
 * and governor reasons) — stable for the JSON report, `network_god_info` and
 * the harnesses.  The overlay and the TXT report translate them AT DISPLAY
 * TIME through this exact-match dictionary; an unknown string passes through
 * in English rather than hiding (PO, Bugs/1 16:39: «Почему тут английские
 * описания???»). */
static const struct { const char *en, *ru; } ng_reason_dict[] = {
    /* diagnosis evidence */
    { "Network Lab is armed: impairment below is synthetic",
      "Лаборатория включена: помехи ниже созданы намеренно" },
    { "Ping adaptation is injecting delay",
      "Адаптация пинга добавляет задержку" },
    { "NetAutoPort owns the connection for its scan",
      "Идёт скан NetAutoPort — соединение занято подбором порта" },
    { "Jitter Shield adds remote presentation delay",
      "Щит джиттера задерживает показ других игроков" },
    { "Connection Guardian incident is open",
      "Открыт инцидент Стража соединения" },
    { "Local client frame stall overlaps network timing",
      "Подвисание клиента наложилось на сетевые замеры" },
    { "Q2PRO server reported missing client command packets",
      "Сервер сообщил о недошедших пакетах твоих команд" },
    { "Reliable message or fragment backlog is pending",
      "Накопилась очередь надёжных сообщений или фрагментов" },
    { "cl_maxpackets is bypassed for fresh commands on this path",
      "На этом пути свежие команды обходят cl_maxpackets" },
    { "Collecting: minimum sample count not met",
      "Идёт сбор: замеров пока меньше минимума" },
    { "p95 minus median real RTT exceeds the policy spread",
      "Пинг непостоянный: худшие замеры заметно хуже обычных — игра дёргается сильнее, чем обещает средний пинг" },
    { "Local frame stall overlaps this cadence variation",
      "Эта неровность совпала с подвисанием самого клиента" },
    { "Authoritative arrivals deviate from the server cadence",
      "Кадры сервера приходят неровно относительно его ритма" },
    { "Consecutive receive-sequence gaps: burst loss",
      "Пропуски входящих подряд: потери сериями" },
    { "Downstream receive-sequence gap ratio above policy",
      "Доля пропусков входящих пакетов выше порога политики" },
    { "Late packets arrive out of order; this is not loss",
      "Пакеты приходят с опозданием и не по порядку; это не потери" },
    { "The netchan refused datagrams: duplicate or reorder, not distinguishable",
      "Канал отверг датаграммы: дубль или перестановка — не различить" },
    { "Server frame was suppressed; rate versus fragment is not proven",
      "Сервер пропустил кадр; причина (rate или фрагмент) не доказана" },
    { "No active problem in the current evidence window",
      "В текущем окне наблюдения активных проблем нет" },
    /* recommendation refusals */
    { "control is not on the automatic allowlist",
      "эта настройка не входит в список разрешённых автоматике" },
    { "demo or loading", "идёт демо или загрузка" },
    { "Network Lab is armed: dry run only",
      "включена Лаборатория: только холостой прогон" },
    { "NetAutoPort scan owns the connection",
      "соединение занято сканом NetAutoPort" },
    { "local client stall", "подвисание самого клиента" },
    { "permission disabled", "выключено соответствующее разрешение — включается в меню «Разрешения»" },
    { "already Adaptive", "уже в адаптивном режиме" },
    { "working-window baseline missing",
      "нет базовых замеров рабочего окна" },
    { "no persistent Strong non-synthetic diagnosis",
      "нет устойчивого уверенного диагноза (без синтетики)" },
    { "fewer than three corrections in 10 s",
      "меньше трёх коррекций за 10 секунд" },
    { "teleport or respawn", "телепорт или возрождение" },
    { "batched packetdup path is not proven active",
      "пакетный путь дублирования не подтверждён активным" },
    { "already at the protocol maximum", "уже на максимуме протокола" },
    { "insufficient FF_CLIENTPRED/FF_CLIENTDROP evidence",
      "недостаточно подтверждений потерь от сервера" },
    { "suppression or reliable backlog is present",
      "есть подавление кадров или очередь надёжных сообщений" },
    { "unknown packetdup", "значение дублирования неизвестно" },
    { "outgoing command payload is not measured yet",
      "ещё замеряю, сколько весят твои команды — без этого нельзя посчитать цену дублирования" },
    { "one more copy exceeds the 35 % overhead guard",
      "страховочная копия команд сейчас слишком дорога — она съела бы больше трети исходящего канала" },
    { "outgoing traffic would exceed 32 KiB/s",
      "дублирование подняло бы исходящий трафик выше безопасного предела 32 КБ/с — удержано" },
    { "no Strong receive-variation diagnosis",
      "нет уверенного диагноза неровного приёма" },
    { "fewer than 32 valid authoritative intervals",
      "меньше 32 годных интервалов серверных кадров" },
    { "candidate buffer below 5 ms", "расчётный буфер меньше 5 мс" },
    { "less than 60 s of Strong path instability",
      "нестабильность пути держится меньше 60 секунд" },
    { "a local or suppression explanation exists",
      "есть локальное объяснение или подавление кадров" },
    { "this endpoint was already scanned this session",
      "этот сервер уже сканировался в этой сессии" },
    { "control is not automatic", "настройка не автоматическая" },
    /* governor reasons */
    { "mode off or diagnosis only", "режим выключен или только диагностика" },
    { "identity changed", "сменилось соединение" },
    { "connection identity unknown", "соединение ещё не опознано" },
    { "context forbids actions",
      "контекст запрещает действия (демо/загрузка/скан)" },
    { "collecting baseline", "собирает базовые замеры" },
    { "baseline ready", "база готова" },
    { "cooldown", "пауза между действиями" },
    { "automatic plan ready", "готово автоматическое предложение" },
    { "guided plan ready", "готово предложение на подтверждение" },
    { "waiting for the player to confirm", "ждёт твоего подтверждения" },
    { "applying automatic action", "применяет автоматическое действие" },
    { "player confirmed", "игрок подтвердил" },
    { "settling after apply", "изменение устаканивается" },
    { "fault during settle", "сбой во время стабилизации" },
    { "verifying", "проверяет результат" },
    { "fault during verify", "сбой во время проверки" },
    { "hard guard regressed", "сработал жёсткий предохранитель" },
    { "verified improvement", "улучшение подтверждено" },
    { "metric worsened", "метрика ухудшилась" },
    { "improvement did not exceed measurement noise",
      "улучшение не превысило шум измерений" },
    { "cooldown elapsed", "пауза закончилась" },
    /* NetAutoPort results */
    { "single candidate applied", "кандидат был один — применён" },
    { "pre-connect RTT winner applied", "применён победитель RTT-пробы" },
    { "no challenge reply within the budget",
      "ни один порт не ответил за отведённое время" },
    { "no stable ping samples on any slot",
      "ни на одном слоте нет устойчивых замеров" },
    { "live scan winner applied", "применён победитель скана сессии" },
};

const char *NG_ReasonDisp(const char *machine, bool ru,
                          char *buf, size_t size)
{
    const char *tail;
    size_t i;

    if (!machine || !machine[0] || !ru)
        return machine ? machine : "";
    for (i = 0; i < q_countof(ng_reason_dict); i++)
        if (!strcmp(machine, ng_reason_dict[i].en))
            return ng_reason_dict[i].ru;
    /* The one formatted evidence: "<N> ms stable median real RTT". */
    tail = strstr(machine, " ms stable median real RTT");
    if (tail && buf && size) {
        Q_snprintf(buf, size,
                   "устойчиво высокая медиана реального пинга: %.*s мс",
                   (int)(tail - machine), machine);
        return buf;
    }
    return machine;    /* unknown: honest English beats hiding */
}

/* The same, compressed for the one-line HUD strip. */
static const char *ng_gov_state_strip(ng_gov_state_t st)
{
    const bool ru = ng_ru();
    switch (st) {
    case NG_GOV_OFF:                  return ru ? "выкл" : "off";
    case NG_GOV_BASELINING:           return ru ? "база" : "base";
    case NG_GOV_OBSERVING:            return ru ? "наблюдение" : "observe";
    case NG_GOV_PLAN_READY:           return ru ? "план готов" : "plan ready";
    case NG_GOV_WAITING_CONFIRMATION: return ru ? "ждёт OK" : "needs OK";
    case NG_GOV_APPLYING:             return ru ? "применение" : "apply";
    case NG_GOV_SETTLING:             return ru ? "стабилизация" : "settle";
    case NG_GOV_VERIFYING:            return ru ? "проверка" : "verify";
    case NG_GOV_STABLE:               return ru ? "держится" : "holding";
    case NG_GOV_ROLLING_BACK:         return ru ? "откат" : "rollback";
    case NG_GOV_COOLDOWN:             return ru ? "пауза" : "cooldown";
    case NG_GOV_SUSPENDED:            return ru ? "стоп" : "suspended";
    }
    return ng_gov_state_name(st);
}

const char *NG_GuardVerdictDisp(ng_guard_verdict_t v, bool ru)
{
    switch (v) {
    case NG_GUARD_OK:
        return ru ? "восстанавливает соединение" : "recovering the connection";
    case NG_GUARD_REFUSE_DISABLED:
        return ru ? "функция отключена" : "the feature is off";
    case NG_GUARD_REFUSE_NOT_CONNECTED:
        return ru ? "нет подключения — следить не за чем" : "not connected - nothing to watch";
    case NG_GUARD_REFUSE_USER_ACTION:
        return ru ? "ты вышел сам — не вмешивается" : "you left yourself - hands off";
    case NG_GUARD_REFUSE_SERVER_REJECT:
        return ru ? "сервер отказал (кик/бан/пароль) — не вмешивается" : "the server refused (kick/ban/password) - hands off";
    case NG_GUARD_REFUSE_LOADING:
        return ru ? "идёт загрузка — это не обрыв" : "loading - not an outage";
    case NG_GUARD_REFUSE_DEMO:
        return ru ? "просмотр демо — живой сети нет" : "demo playback - no live link";
    case NG_GUARD_REFUSE_LOCAL_STALL:
        return ru ? "подвисал сам клиент, сеть ни при чём" : "the client itself stalled, not the network";
    case NG_GUARD_REFUSE_TRANSIENT:
        return ru ? "сбой был кратковременным — вмешательство не понадобилось" : "the glitch was transient - no intervention needed";
    case NG_GUARD_REFUSE_LAB:
        return ru ? "работает Лаборатория — помехи намеренные" : "the Lab is running - impairment is deliberate";
    case NG_GUARD_REFUSE_SCAN:
        return ru ? "идёт скан порта" : "a port scan is running";
    case NG_GUARD_REFUSE_ATTEMPTS:
        return ru ? "лимит попыток исчерпан" : "out of attempts";
    case NG_GUARD_REFUSE_STOPPED:
        return ru ? "остановлен до конца сессии" : "stopped for the session";
    }
    return ng_guard_verdict_name(v);
}

/* ── hint texts ───────────────────────────────────────────────────────────
 *
 * Static and localized at build time; rows keep pointers.  Every visible
 * metric explains itself on hover — a dashboard the player cannot decode is
 * worth nothing (PO, 2026-08-01). */

#define NG_HINT(name, ru_s, en_s) \
    static const char *name(void) { return ng_ru() ? ru_s : en_s; }

NG_HINT(h_health,
    "Общая оценка соединения по всем измерениям сразу: НОРМА — играть комфортно; НЕСТАБИЛЬНО — есть заметные проблемы; ПЛОХО — играть тяжело. Рядом указана уверенность оценки.",
    "The overall connection verdict across every measurement: HEALTHY - comfortable; UNSTABLE - noticeable trouble; POOR - hard to play. Confidence is shown next to it.")
NG_HINT(h_real_ping,
    "Реальный пинг: сколько миллисекунд пакет физически идёт до сервера и обратно, измерено по проводу на каждом подтверждении. Это честная скорость твоего канала — её нельзя уменьшить настройками.",
    "Real ping: how many milliseconds a packet physically takes to the server and back, measured on the wire at every acknowledgement. This is the honest speed of your link - no setting can reduce it.")
NG_HINT(h_eff_ping,
    "Итоговый игровой пинг: то, что ощущается в игре. Это реальный пинг плюс задержки, добавленные намеренно (адаптация пинга, Лаборатория). Если он больше реального — разница добавлена и её видно в карточке «Из чего состоит задержка».",
    "Effective gameplay ping: what the game feels. Real ping plus deliberately added delay (ping adaptation, the Lab). When it exceeds the real one, the difference was added on purpose - see the latency breakdown card.")
NG_HINT(h_server,
    "Имя сервера (как он себя объявляет) и его адрес вида IP:порт — то, по чему игроки его и узнают. В СОХРАНЁННЫХ и скопированных отчётах адрес по умолчанию заменяется устойчивым псевдонимом, чтобы не публиковать чужой сервер; включить настоящий адрес в отчётах можно отдельной настройкой.",
    "The server name as it announces itself and its IP:port - what players actually recognise. In SAVED and copied reports the address is replaced by a stable pseudonym so a server is never published by accident; a separate setting puts the literal address back into reports.")
NG_HINT(h_protocol,
    "Сетевой протокол Quake 2 (34 — классический, 35 — R1Q2, 36 — Q2PRO с дополнительными возможностями) и мод, запущенный на сервере.",
    "The Quake 2 network protocol (34 classic, 35 R1Q2, 36 Q2PRO with extra features) and the mod the server runs.")
NG_HINT(h_generation,
    "Номер поколения соединения. Растёт при каждом новом подключении или смене карты; вся статистика собирается заново, чтобы старые данные не смешивались с новыми.",
    "The connection generation number. It grows on every new connection or map change; all statistics restart so old evidence never mixes with new.")
NG_HINT(h_observe,
    "Прогресс наблюдения: сколько данных уже собрано до минимума, после которого можно доверять цифрам и предлагать изменения.",
    "Observation progress: how much evidence is collected toward the minimum after which the numbers are trustworthy and proposals are allowed.")
NG_HINT(h_lat_real,
    "Физическое время до сервера и обратно (медиана и минимум). Основание всей остальной картины.",
    "The physical round trip to the server (median and minimum). The foundation of everything else here.")
NG_HINT(h_lat_pa,
    "Сколько миллисекунд добавляет адаптация пинга — твой собственный инструмент, который держит заданный целевой пинг. 0 — адаптация ничего не добавляет.",
    "How many milliseconds Ping Adaptation adds - your own tool that holds a chosen target ping. 0 means it adds nothing.")
NG_HINT(h_lat_lab,
    "Сколько добавляет Лаборатория (искусственные помехи для тестов) в исходящем и входящем направлении. В обычной игре тут всегда 0.",
    "What the Lab (synthetic impairment for tests) adds on the outgoing and incoming side. In normal play this is always 0.")
NG_HINT(h_lat_jitter,
    "Задержка показа ДРУГИХ игроков от Щита джиттера. Влияет только на картинку: твой прицел, стрельба и попадания не задерживаются.",
    "The remote-player presentation delay from the Jitter Shield. Picture only: your aim, firing and hits are never delayed.")
NG_HINT(h_lat_eff,
    "Сумма строк выше: реальный пинг плюс все намеренные добавки. Именно это число ощущается в игре.",
    "The rows above added up: the real ping plus every deliberate addition. This is the number the game feels.")
NG_HINT(h_rate,
    "rate — потолок входящего трафика в байтах в секунду, который клиент запрашивает у сервера. Сервер может урезать его сильнее. Слишком маленькое значение душит обновления мира; для современного канала типично 25000-100000.",
    "rate - the inbound bandwidth ceiling in bytes per second the client requests from the server. The server may cap it further. Too small strangles world updates; 25000-100000 is typical for modern links.")
NG_HINT(h_updaterate,
    "cl_updaterate — сколько обновлений мира в секунду ты просишь у сервера. Больше — свежее картина боя, но выше трафик; сервер может ограничить сверху.",
    "cl_updaterate - how many world updates per second you request from the server. More means a fresher view of the fight at more traffic; the server may cap it.")
NG_HINT(h_loss,
    "Доля входящих пакетов, которые не дошли, и длина самой длинной серии потерь подряд. Даже 1-2% заметно портят игру: мир начинает дёргаться.",
    "The share of inbound packets that never arrived and the longest run of consecutive losses. Even 1-2% visibly hurts: the world starts to stutter.")
NG_HINT(h_frame_unit,
    "Реальный интервал между кадрами мира, которые присылает сервер. У классических серверов это 100 мс (10 кадров/с).",
    "The measured interval between the world frames the server sends. Classic servers use 100 ms (10 fps).")
NG_HINT(h_variation,
    "Насколько неровно приходят кадры сервера. Большой разброс — это и есть джиттер: мир то замирает, то прыгает. Именно от него защищает Щит джиттера.",
    "How unevenly the server frames arrive. A large spread IS jitter: the world freezes and leaps. This is what the Jitter Shield protects against.")
NG_HINT(h_reorder,
    "Счётчики необычных пакетов: пришедшие не по порядку / отвергнутые каналом / пропавшие. Постоянный рост любой из цифр — признак проблем на пути к серверу.",
    "Counters of unusual packets: arrived out of order / rejected by the channel / missing. Any of them growing steadily signals trouble on the path.")
NG_HINT(h_outgoing,
    "Сколько ты отправляешь серверу: байт в секунду и пакетов в секунду. Обычный клиент шлёт немного — команды движения лёгкие.",
    "What you send to the server: bytes and packets per second. A normal client sends little - movement commands are light.")
NG_HINT(h_maxpackets,
    "cl_maxpackets — максимум пакетов с командами движения, отправляемых серверу в секунду. Больше — отзывчивее управление, но выше исходящий трафик.",
    "cl_maxpackets - the maximum command packets sent to the server per second. More is a more responsive feel at more upload.")
NG_HINT(h_packetdup,
    "Дублирование команд (cl_packetdup): сколько КОПИЙ прошлых команд вкладывается в каждый новый пакет. Страховка от потерь на плохом канале: потерянный пакет восстанавливается из копии в следующем. На чистом канале не нужно. Это одна из двух настроек, которые автоматика может менять - с проверкой и откатом.",
    "Command redundancy (cl_packetdup): how many COPIES of past commands ride in every new packet. Insurance against loss - a dropped packet is recovered from the copy in the next one. Unnecessary on a clean link. One of the two settings automation may change - verified and reverted.")
NG_HINT(h_instantpacket,
    "cl_instantpacket — отправлять пакет сразу при нажатии кнопки, не дожидаясь следующего тика. Уменьшает задержку ввода на величину до одного интервала пакета.",
    "cl_instantpacket - send a packet immediately on a button press instead of waiting for the next tick. Cuts input delay by up to one packet interval.")
NG_HINT(h_batchcmds,
    "cl_batchcmds — упаковывать несколько команд движения в один пакет. Экономит трафик; выключение шлёт каждую команду отдельно.",
    "cl_batchcmds - pack several movement commands into one packet. Saves traffic; off sends each command separately.")
NG_HINT(h_laghax_mode,
    "Сглаживание Laghax (cl_laghax): как показывать коррекции, когда сервер поправляет предсказанную позицию. Выключено — мгновенный снап; фиксированное — растянуть на постоянное окно; адаптивное — окно само растёт при сетевом стрессе. Это вторая настройка, доступная автоматике.",
    "Laghax smoothing (cl_laghax): how corrections are shown when the server adjusts the predicted position. Off - instant snap; fixed - spread over a constant window; adaptive - the window grows with network stress. The second setting automation may use.")
NG_HINT(h_laghax_corr,
    "Сколько коррекций предсказания случилось за последние секунды и накопленный «долг» нескорректированной ошибки. Много коррекций — сервер часто не согласен с предсказанием, обычно из-за потерь или джиттера.",
    "How many prediction corrections happened recently and the accumulated debt of uncorrected error. Many corrections mean the server often disagrees with the prediction - usually loss or jitter.")
NG_HINT(h_gov_state,
    "Состояние управляющего цикла: наблюдение, готовое предложение, применение, проверка, откат или пауза. Полный цикл виден на полосе состояния.",
    "The governor cycle state: observing, a ready proposal, applying, verifying, rolling back or cooling down. The full cycle is the status strip.")
NG_HINT(h_gov_override,
    "Изменение, которое автоматика держит прямо сейчас. Действует только до конца сессии: твои настройки в конфиге не тронуты, вернуть можно в один клик.",
    "The change automation holds right now. Session-only: your config values are untouched and one click returns them.")
NG_HINT(h_gov_counts,
    "Сколько изменений автоматика применила за сессию и сколько откатила, потому что лучше не стало. Откат — это нормальная работа проверки, а не сбой.",
    "How many changes automation applied this session and how many it rolled back because they did not help. A rollback is verification working, not a failure.")
NG_HINT(h_pa_state,
    "Адаптация пинга — твой инструмент, который ДОБАВЛЯЕТ задержку до выбранной цели (например, чтобы пинг был стабильным или равным сопернику). Бог сети её видит и учитывает, но никогда не меняет.",
    "Ping Adaptation - your tool that ADDS delay up to a chosen target (for a stable ping or to match an opponent). Network God sees and accounts for it but never changes it.")
NG_HINT(h_autoport,
    "Автоподбор UDP-порта клиента: быстрая проба перед подключением ищет порт с наименьшим откликом. Автоматика может лишь запланировать пробу на следующее подключение — посреди игры скан не запускается.",
    "The client UDP port auto-probe: a fast pre-connect probe picks the port with the best response. Automation may only schedule it for the next connection - never mid-game.")
NG_HINT(h_jitter_mod,
    "Щит джиттера сглаживает показ ДРУГИХ игроков, задерживая их картинку на несколько миллисекунд, чтобы неровная доставка не рвала движение. Дорожки — сколько игроков сейчас сглаживается.",
    "The Jitter Shield smooths OTHER players by presenting them a few milliseconds later so uneven delivery cannot tear their movement. Lanes - how many players are smoothed right now.")
NG_HINT(h_guardian_mod,
    "Страж соединения: ограниченное автопереподключение, когда сервер замолчал, а игра работает нормально. Кик, бан, пароль и твой собственный выход не восстанавливаются никогда.",
    "The Connection Guardian: bounded auto-reconnect when the server went silent while the game runs fine. A kick, ban, password refusal or your own exit is never recovered.")
NG_HINT(h_hostnet,
    "Факты о ТВОЕЙ стороне: реальный сетевой интерфейс игры, отклик роутера и опциональный постоянный контроль фоновой загрузки и отдачи. Предупреждение появляется только после устойчивой нагрузки. Название программы — возможный источник, а не недоказанное обвинение.",
    "Facts about YOUR side: the game's actual network interface, router response, and optional continuous background receive/transmit monitoring. A warning appears only after sustained load. An application name is a possible source, never an unproven accusation.")
NG_HINT(h_movement_ro,
    "Ощущение движения, fixedmove и предикты. Показаны только для полноты картины: автоматика НИКОГДА их не меняет — это твои личные настройки управления.",
    "Movement feel, fixedmove and predictions. Shown for completeness only: automation NEVER touches them - they are your personal control settings.")
NG_HINT(h_lab_seed,
    "Число-код, из которого генератор помех разворачивает свою «случайность». Запусти два теста с одинаковым кодом — помехи будут в точности одинаковыми, и результаты можно честно сравнить между собой. 0 — каждый запуск берёт новый случайный код; здесь показан тот, что реально использован.",
    "The number-code the impairment generator unrolls its randomness from. Run two tests with the same code and the impairment is exactly identical, so the results compare fairly. 0 draws a fresh random code each run; the one actually used is shown here.")
NG_HINT(h_lab_cfg,
    "Настройки синтетических помех: что и в каком направлении портить. Меняются на странице настроек; применяются при следующем запуске лаборатории.",
    "The synthetic impairment settings: what to degrade and in which direction. Edited on the settings page; applied on the next Lab start.")
NG_HINT(h_lab_counters,
    "Сколько пакетов лаборатория рассмотрела и что с ними сделала. Очередь показывает, сколько пакетов прямо сейчас удерживается ради искусственной задержки; переполнение безопасно останавливает лабораторию.",
    "How many packets the Lab considered and what it did to them. The queue shows packets currently held for artificial delay; overflow safely stops the Lab.")
NG_HINT(h_card_conn,
    "Паспорт соединения: адрес сервера, версия сетевого протокола и номер подключения за сессию.",
    "The connection's passport: the server address, the network protocol version and the connection number this session.")
NG_HINT(h_card_latency,
    "Итоговый пинг, разобранный на слагаемые: что из этого — физика канала (изменить нельзя), а что добавлено намеренно твоими же инструментами (изменить можно). Сумма внизу — то, что ощущается в игре.",
    "The final ping broken into parts: which of it is physics of the link (cannot be changed) and which was added on purpose by your own tools (can be). The sum at the bottom is what the game feels.")
NG_HINT(h_card_recv,
    "Всё про поток данных ОТ сервера К тебе: мир, другие игроки, их выстрелы. Проблемы в этом направлении выглядят как дёргающийся или замирающий мир.",
    "Everything about the data flowing FROM the server TO you: the world, other players, their shots. Trouble in this direction looks like a stuttering or freezing world.")
NG_HINT(h_card_send,
    "Всё про то, что ТЫ отправляешь серверу: команды движения и стрельбы. Проблемы в этом направлении другие игроки видят как твои рывки и телепорты.",
    "Everything about what YOU send to the server: movement and firing commands. Trouble in this direction is what other players see as you warping around.")
NG_HINT(h_card_incidents,
    "Лента событий: каждая карточка — обнаруженная проблема или заметное состояние сети, объяснённое словами. Цветная полоса слева — важность; справа — насколько система уверена. Когда проблема уходит, карточка помечается «затухает» и исчезает.",
    "The event feed: every card is a detected problem or a notable network condition, explained in words. The stripe on the left is severity; on the right - how certain the system is. When the problem passes, the card reads decaying and disappears.")
NG_HINT(h_card_recs,
    "Предложения что-то изменить появляются здесь, только когда наблюдение нашло проблему, которую реально исправить настройкой. У проверенного предложения есть кнопка «Применить»; применённое проверяется и откатывается, если лучше не стало. Пусто — значит менять нечего.",
    "Proposals to change something appear here only when observation found a problem a setting can actually fix. The vetted proposal carries an Apply button; an applied change is verified and reverted if it did not help. Empty means nothing needs changing.")
NG_HINT(h_card_lab,
    "Лаборатория НАМЕРЕННО портит твою сеть — добавляет задержку, потери, перестановку пакетов — чтобы проверить, как поведут себя игра и Бог сети. Инструмент для тестов, не для игры; всё созданное ею помечается как синтетика и выключается одним действием.",
    "The Lab DELIBERATELY damages your own connection - adds delay, loss, packet reordering - to see how the game and Network God behave. A test tool, not for play; everything it creates is marked synthetic and stops with one action.")

/* ── Guidance presentation (corrective TZ 6.7) ────────────────────────────
 *
 * Text lives HERE, keyed by semantic message id; the module publishes ids
 * and numbers only.  One primary answer, always visible, never hover-only. */

const char *NG_GuidMsgText(ng_guid_msg_t m, bool ru)
{
    switch (m) {
    case NG_MSG_HEALTHY: return ru
        ? "Сеть в порядке: замеры полные, вмешиваться не во что."
        : "The connection is healthy: measurements are complete, nothing to do.";
    case NG_MSG_HEALTHY_PARTIAL: return ru
        ? "Пока всё в порядке — но наблюдение ещё идёт, выводы предварительные."
        : "Fine so far - observation is still running, the verdict is preliminary.";
    case NG_MSG_HIGH_RTT: return ru
        ? "Сервер физически очень далеко — пинг стабильно высокий, и никакая настройка клиента его не уменьшит. Единственное реальное решение — более близкий сервер; VPN/маршрут стоит проверить лишь как сравнение."
        : "The server is physically far away - the ping is stably high and no client setting will reduce it. The only real fix is a nearer server; check VPN/route as a comparison only.";
    case NG_MSG_RTT_VAR: return ru
        ? "Пинг скачет. Сначала проверь своё: загрузки, Wi-Fi, VPN."
        : "The ping bounces. Check your side first: downloads, Wi-Fi, VPN.";
    case NG_MSG_CADENCE: return ru
        ? "Кадры сервера приходят неровно — другие игроки дёргаются."
        : "Server frames arrive unevenly - other players stutter.";
    case NG_MSG_DOWN_GAPS_FAR: return ru
        ? "Теряются пакеты ОТ сервера К тебе, и путь до сервера очень длинный. На таком маршруте потери почти наверняка рождаются в самом маршруте, а не у тебя дома — Wi-Fi и роутер тут, скорее всего, ни при чём. Локальная проверка нужна только чтобы исключить свою сторону; главное решение — более близкий сервер."
        : "Packets FROM the server are being lost, and the route is very long. On such a route the loss almost certainly lives in the route itself, not in your home - Wi-Fi and the router are most likely innocent. A local check only excludes your side; the real fix is a nearer server.";
    case NG_MSG_RTT_VAR_FAR: return ru
        ? "Пинг скачет на очень длинном маршруте — это почти всегда сам маршрут, а не твоя сеть. Быстро исключи своё (загрузки) и рассматривай более близкий сервер."
        : "The ping bounces on a very long route - that is almost always the route itself, not your network. Quickly exclude your side (downloads) and consider a nearer server.";
    case NG_MSG_DOWN_GAPS: return ru
        ? "Теряются пакеты ОТ сервера К тебе. Дублирование команд тут не поможет — оно защищает обратное направление."
        : "Packets FROM the server are being lost. Command redundancy will not help - it protects the opposite direction.";
    case NG_MSG_UP_GAPS_DECAY: return ru
        ? "Недавно часть твоих команд терялась по пути к серверу, но сейчас потери НЕ повторяются — слежу дальше. Делать ничего не нужно; если потери вернутся, здесь появится счёт доказательств и предложение."
        : "Some of your commands were being lost recently, but the loss is NOT recurring right now - still watching. Nothing to do; if it returns, the evidence count and a proposal appear here.";
    case NG_MSG_UP_GAPS_MAXED: return ru
        ? "Часть твоих команд не доходит до сервера, а дублирование уже стоит на максимуме протокола — с клиента добавить больше нечего. Потери рождаются на маршруте: реальные решения — сервер поближе или маршрут через игровой VPN/прокси."
        : "Some of your commands never reach the server, and redundancy already sits at the protocol maximum - the client has nothing more to add. The loss is born on the route: the real fixes are a nearer server or a route via a gaming VPN/proxy.";
    case NG_MSG_UP_GAPS: return ru
        ? "Часть твоих команд движения и стрельбы не доходит до сервера. Ты видишь свою игру нормально, а для остальных ты телепортируешься, и твои выстрелы засчитываются хуже, чем должны."
        : "Some of your movement and firing commands never reach the server. Your own view looks fine, but to everyone else you teleport, and your shots register worse than they should.";
    case NG_MSG_REORDER_STRONG: return ru
        ? "Часть пакетов приходит с опозданием и не в том порядке, в каком сервер их отправил — это свойство маршрута; в игре выглядит как редкие рывки чужого движения."
        : "Some packets arrive late and out of the order the server sent them - a property of the route; in game it looks like occasional hitches in other players' movement.";
    case NG_MSG_REORDER_AMBIG: return ru
        ? "Мелкое наблюдение, не проблема: несколько пакетов пришли повторно или с опозданием, и различить одно от другого по ним нельзя. Потерь нет, делать ничего не нужно — это просто отмечено в истории."
        : "A minor observation, not a problem: a few packets arrived twice or late, and the two cannot be told apart from this evidence. Nothing was lost and nothing needs doing - it is simply recorded in the history.";
    case NG_MSG_SUPPRESSION: return ru
        ? "Сервер пропустил кадр. Причина (rate или фрагменты) НЕ доказана — менять rate по этому признаку нельзя, ждём данных."
        : "The server suppressed a frame. Rate versus fragments is NOT proven - do not change rate on this alone; wait for evidence.";
    case NG_MSG_BACKLOG: return ru
        ? "Копится очередь надёжных сообщений. Обычно рассасывается сама."
        : "A reliable-message backlog is pending. It usually drains by itself.";
    case NG_MSG_LOCAL_STALL: return ru
        ? "Подвисает сам клиент — этот интервал нельзя ставить сети в вину, и действия по нему заморожены."
        : "The client itself stalls - this interval cannot blame the network, and actions on it are frozen.";
    case NG_MSG_PACING: return ru
        ? "На этом пути свежие команды обходят cl_maxpackets — менять его сейчас бессмысленно."
        : "Fresh commands bypass cl_maxpackets on this path - changing it now does nothing.";
    case NG_MSG_PING_ADAPT_ON: return ru
        ? "Адаптация пинга намеренно добавляет задержку — это твоя настройка, не проблема сети."
        : "Ping Adaptation deliberately adds delay - your setting, not a network problem.";
    case NG_MSG_PING_ADAPT_IDLE: return ru
        ? "Адаптация пинга включена, но сейчас ничего не добавляет."
        : "Ping Adaptation is on but currently adds nothing.";
    case NG_MSG_AUTOPORT_SCAN: return ru
        ? "Идёт скан UDP-порта — диагнозы и действия ждут его конца."
        : "The UDP port scan is running - diagnosis and actions wait for it.";
    case NG_MSG_JITTER_ON: return ru
        ? "Щит джиттера работает: чужие игроки показываются на пару миллисекунд позже, зато без рывков. Делать ничего не нужно."
        : "The Jitter Shield is working: other players are drawn a couple of milliseconds later, but without hitches. Nothing needs doing.";
    case NG_MSG_JITTER_WAITING: return ru
        ? "Щит джиттера включён и наготове: канал сейчас ровный, сглаживать нечего. Делать ничего не нужно."
        : "The Jitter Shield is on and standing by: the link is steady, nothing to smooth. Nothing needs doing.";
    case NG_MSG_LAB_ON: return ru
        ? "РАБОТАЕТ ЛАБОРАТОРИЯ: все помехи ниже синтетические. Советы по реальной сети выключены."
        : "THE LAB IS RUNNING: all impairment below is synthetic. Real-path advice is off.";
    case NG_MSG_GUARDIAN: return ru
        ? "Страж восстанавливает соединение."
        : "The Guardian is recovering the connection.";
    case NG_MSG_COLLECTING: return ru
        ? "Идёт сбор данных — дождись конца наблюдения."
        : "Collecting evidence - let observation finish.";
    case NG_MSG_NOT_CONNECTED: return ru
        ? "Нет подключения. Зайди на сервер — наблюдение начнётся само."
        : "Not connected. Join a server and observation starts by itself.";
    case NG_MSG_DEMO: return ru
        ? "Просмотр демо: живой сети нет, действия недоступны."
        : "Demo playback: no live link, actions are unavailable.";
    case NG_MSG_LOADING: return ru
        ? "Идёт загрузка — ждём готовности соединения."
        : "Loading - waiting for the connection to be ready.";
    case NG_MSG_ACTION_WAITCONF: return ru
        ? "Готово предложение — ждёт твоего подтверждения."
        : "A proposal is ready - waiting for your confirmation.";
    case NG_MSG_ACTION_APPLYING: return ru ? "Применяю изменение..." : "Applying the change...";
    case NG_MSG_ACTION_SETTLING: return ru
        ? "Изменение применено, даю ему устояться."
        : "Applied; letting the change settle.";
    case NG_MSG_ACTION_VERIFYING: return ru
        ? "Проверяю результат изменения."
        : "Verifying the result of the change.";
    case NG_MSG_ACTION_STABLE: return ru
        ? "Проверка подтвердила улучшение — изменение держится. Можно вернуть или сохранить."
        : "Verification confirmed the improvement - the change holds. Undo or Keep are yours.";
    case NG_MSG_ACTION_ROLLBACK: return ru
        ? "Изменение не помогло и откатано — твои настройки возвращены."
        : "The change did not help and was rolled back - your settings are restored.";
    case NG_MSG_COOLDOWN: return ru
        ? "Пауза между действиями."
        : "Cooldown between actions.";
    case NG_MSG_STEP_STOP_DOWNLOADS: return ru
        ? "если фоном качается торрент/облако/стрим — это самая частая реальная причина потерь и скачков на твоей стороне; останови и посмотри на график"
        : "if a torrent/cloud sync/stream is running in the background - the most common real local cause of loss and spikes; stop it and watch the graph";
    case NG_MSG_STEP_TRY_CABLE: return ru
        ? "играешь по Wi-Fi? загруженный эфир теряет пакеты волнами — кабель убирает весь этот класс проблем разом"
        : "playing over Wi-Fi? a busy air link loses packets in waves - a cable removes that entire class of problems at once";
    case NG_MSG_STEP_CHECK_VPN: return ru
        ? "если сейчас включён обычный VPN — он удлиняет маршрут; для игры его стоит выключить или сменить на игровой с выходом ближе к серверу"
        : "if an ordinary VPN is on right now - it lengthens the route; turn it off for play or switch to a gaming one exiting near the server";
    case NG_MSG_STEP_OBSERVE_60S: return ru ? "наблюдаю ещё 60 секунд" : "observing for 60 more seconds";
    case NG_MSG_STEP_COPY_REPORT: return ru ? "если не пройдёт — скопируй отчёт" : "if it persists, copy the report";
    case NG_MSG_STEP_NEARER_SERVER: return ru ? "сравни более близкий сервер" : "compare a nearer server";
    case NG_MSG_STEP_CHECK_ROUTER: return ru
        ? "если потери волнами и не по Wi-Fi — обычно виноват перегруженный домашний роутер (NAT-таблицы, QoS); перезапуск помогает лишь на время, лечит настройка QoS или роутер получше"
        : "if the loss comes in waves and not over Wi-Fi - an overloaded home router (NAT tables, QoS) is the usual owner; a restart only helps briefly, QoS tuning or a better router fixes it";
    case NG_MSG_STEP_WAIT_DRAIN: return ru ? "жду, пока очередь рассосётся" : "waiting for the queue to drain";
    case NG_MSG_STEP_PERF_HUD: return ru ? "открой Performance HUD" : "open the Performance HUD";
    case NG_MSG_STEP_OTHER_TRAFFIC: return ru
        ? "ИЗМЕРЕНО: одновременно с сетевой проблемой идёт заметный посторонний трафик; это вероятный местный фактор — приостанови загрузку и сравни результат"
        : "MEASURED: significant non-game traffic coincides with the network problem; it is a likely local factor - pause the transfer and compare the result";
    case NG_MSG_STEP_NIC_IDLE: return ru
        ? "ИЗМЕРЕНО: посторонний трафик на карте практически нулевой — загрузки тут ни при чём, ищем причину дальше"
        : "MEASURED: non-game traffic on the adapter is near zero - downloads are not the cause here, look further";
    case NG_MSG_STEP_TRAFFIC_NO_IMPACT: return ru
        ? "ИЗМЕРЕНО: посторонний трафик повышен, но ухудшение игры с ним не совпало — сейчас загрузка не подтверждена как причина"
        : "MEASURED: non-game traffic is elevated, but game quality did not degrade with it - the transfer is not confirmed as the cause";
    case NG_MSG_STEP_PAUSE_STEAM: return ru
        ? "ИЗМЕРЕНО: есть устойчивая фоновая нагрузка, а у Steam открыт сетевой канал; это возможный источник — проверь «Загрузки» Steam и сравни результат после паузы"
        : "MEASURED: background load is sustained and Steam has an open network endpoint; it is a possible source - pause Steam Downloads and compare the result";
    case NG_MSG_STEP_PAUSE_TORRENT: return ru
        ? "ИЗМЕРЕНО: есть устойчивая фоновая нагрузка, а у торрент-клиента открыт сетевой канал; это возможный источник — приостанови загрузку и отдачу и сравни результат"
        : "MEASURED: background load is sustained and a torrent client has an open network endpoint; it is a possible source - pause transfers and compare the result";
    case NG_MSG_STEP_CHECK_WINDOWS_UPDATE: return ru
        ? "ИЗМЕРЕНО: есть устойчивая фоновая нагрузка, а служба обновлений Windows запущена с сетевым каналом; это возможный источник — проверь Центр обновления и оптимизацию доставки"
        : "MEASURED: background load is sustained and a Windows update service is running with a network endpoint; it is a possible source - check Windows Update and Delivery Optimization";
    case NG_MSG_STEP_WIFI_MEASURED: return ru
        ? "ИЗМЕРЕНО: игра идёт через Wi-Fi — именно он даёт волнообразные потери; кабель убирает весь этот класс проблем"
        : "MEASURED: the game runs over Wi-Fi - that is what produces wave-like loss; a cable removes the whole class";
    case NG_MSG_STEP_WIRED_OK: return ru
        ? "ИЗМЕРЕНО: подключение проводное — «попробуй кабель» тут неуместно, причина не в Wi-Fi"
        : "MEASURED: the link is wired - the cable advice does not apply, Wi-Fi is not the cause";
    case NG_MSG_STEP_GATEWAY_BAD: return ru
        ? "ИЗМЕРЕНО: до твоего роутера уже заметная задержка — проблема начинается в домашней сети, а не в интернете"
        : "MEASURED: the hop to your own router is already slow - the problem starts inside your home network, not on the internet";
    case NG_MSG_STEP_GATEWAY_OK: return ru
        ? "ИЗМЕРЕНО: до роутера отклик мгновенный — домашняя сеть здорова, причина дальше по маршруту"
        : "MEASURED: the hop to the router is instant - the home network is healthy, the cause is further along the route";
    case NG_MSG_STEP_VPN_ROUTE: return ru
        ? "маршрут можно попробовать улучшить игровым VPN/прокси с точкой выхода ближе к серверу — на межконтинентальных путях это иногда снимает десятки миллисекунд"
        : "the route can sometimes be improved with a gaming VPN/proxy exiting near the server - on intercontinental paths this can shave tens of milliseconds";
    case NG_MSG_STEP_ENABLE_PREDICTS: return ru
        ? "включи предикты оружия и игрока — на высоком пинге это главное клиентское облегчение (маскирует задержку, не уменьшает её)"
        : "enable weapon and player predicts - the main client-side relief at high ping (masks latency, does not reduce it)";
    case NG_MSG_STEP_LAGHAX_ADAPTIVE: return ru
        ? "включи адаптивный Laghax — мягче переносит коррекции на высоком пинге; веса можно подстроить под этот сервер"
        : "enable adaptive Laghax - softens corrections at high ping; its weights can be tuned for this server";
    case NG_MSG_STEP_TOOLS_ALREADY_ON: return ru
        ? "предикты и адаптивный Laghax уже включены — клиентское смягчение уже работает; при желании подстрой веса Laghax под этот сервер"
        : "predicts and adaptive Laghax are already on - the client-side softening is already working; tune the Laghax weights for this server if you wish";
    case NG_MSG_STEP_TUNE_CHANNEL: return ru
        ? "канальные переменные (rate/updaterate) можно подстроить под дальний сервер в «Сеть: расширенно»"
        : "channel variables (rate/updaterate) can be tuned for a far server in Advanced Network";
    case NG_MSG_BEN_SMOOTHER_REMOTE: return ru
        ? "чужие игроки перестанут дёргаться: их движение будет показываться на несколько миллисекунд позже, зато ровно"
        : "other players stop stuttering: they are shown a few milliseconds later, but smoothly";
    case NG_MSG_BEN_FEWER_UPSTREAM_GAPS: return ru
        ? "каждая команда поедет к серверу с запасной копией, поэтому потерянный пакет восстановится из следующего — для других игроков ты перестанешь телепортироваться, а попадания станут засчитываться честнее"
        : "each command travels with a spare copy, so a lost packet is recovered from the next one - you stop teleporting for other players and your hits register more fairly";
    case NG_MSG_BEN_SMOOTHER_CORRECTIONS: return ru
        ? "когда сервер поправляет твою предсказанную позицию, рывок будет размазан по короткому окну вместо мгновенного скачка"
        : "when the server corrects your predicted position the jolt is spread over a short window instead of snapping";
    case NG_MSG_BEN_BETTER_PORT: return ru
        ? "при следующем заходе на сервер клиент выберет исходящий порт с лучшим откликом — иногда это снимает пару миллисекунд и часть потерь"
        : "on the next connect the client picks the outgoing port with the best response - sometimes worth a couple of milliseconds and some loss";
    case NG_MSG_TRD_PRESENTATION_DELAY: return ru
        ? "Чем платишь: чужие игроки показываются на несколько миллисекунд позже. Твой прицел, стрельба и попадания не задерживаются."
        : "What it costs: other players are drawn a few milliseconds later. Your aim, firing and hit registration are not delayed.";
    case NG_MSG_TRD_UPLOAD_BYTES: return ru
        ? "Чем платишь: исходящий трафик вырастет примерно на треть (это единицы килобайт в секунду) — на любом современном канале незаметно."
        : "What it costs: your upload grows by roughly a third (a few kilobytes per second) - unnoticeable on any modern link.";
    case NG_MSG_TRD_SMOOTH_WINDOW: return ru
        ? "Чем платишь: несколько десятков миллисекунд твоя позиция может слегка расходиться с серверной, пока рывок сглаживается."
        : "What it costs: for a few tens of milliseconds your position may differ slightly from the server's while the jolt is smoothed out.";
    case NG_MSG_TRD_NEXT_CONNECT_ONLY: return ru
        ? "Чем платишь: ничем прямо сейчас — проба выполнится при следующем заходе на сервер, посреди матча ничего не меняется."
        : "What it costs: nothing right now - the probe runs on your next connect, nothing changes mid-match.";
    case NG_MSG_VER_DISCONTINUITY: return ru
        ? "посчитаю рывки в движении чужих игроков до и после включения — если ровнее не стало, верну как было"
        : "I count the hitches in other players' movement before and after - if it did not get smoother I put it back";
    case NG_MSG_VER_GAP_CONSEQUENCES: return ru
        ? "сравню, сколько твоих команд сервер терял до включения и сколько теряет после, минимум за 20 секунд и 100 отправленных пакетов"
        : "I compare how many of your commands the server lost before and after, over at least 20 seconds and 100 sent packets";
    case NG_MSG_VER_CORR_P95: return ru
        ? "измерю силу самых заметных поправок позиции за 10 секунд до и после — они должны стать слабее"
        : "I measure the strongest position corrections over 10 seconds before and after - they must get weaker";
    case NG_MSG_VER_RTT_BEFORE_AFTER: return ru
        ? "запомню реальный пинг сейчас и сравню с пингом после следующего подключения"
        : "I record the real ping now and compare it after the next connect";
    case NG_MSG_ROLL_WORSE_OR_GUARD: return ru
        ? "если станет хуже или сработает предохранитель — верну твои настройки сам, ничего делать не нужно"
        : "if it gets worse or a guard trips, I restore your settings myself - nothing for you to do";
    case NG_MSG_ROLL_DEBT: return ru
        ? "если накопится расхождение между твоей позицией и серверной — верну как было"
        : "if the gap between your position and the server's grows, I put it back";
    case NG_MSG_ROLL_BACKLOG: return ru
        ? "если после включения сервер начнёт пропускать кадры или копить очередь — сразу верну как было"
        : "if the server starts skipping frames or queueing up afterwards, I put it back immediately";
    case NG_MSG_BLK_MODE: return ru
        ? "доступно в режиме «С подтверждением» — открой настройки режима"
        : "available in Guided mode - open the mode settings";
    case NG_MSG_BLK_PERMISSION: return ru
        ? "нужное разрешение выключено — открой меню «Разрешения» и включи его, если доверяешь Богу сети пробовать это самому"
        : "the required permission is off - open the Permissions menu and enable it if you trust Network God to try this itself";
    case NG_MSG_WAITEV_COSTLY: return ru
        ? "дублирование помогло бы, но страховочная копия съела бы треть исходящего канала — защита её не пускает; лечение маршрутное, шаги выше"
        : "redundancy would help, but the spare copy would eat a third of your upload - the guard holds it; the cure is the route, steps above";
    case NG_MSG_WAITEV_BUDGET: return ru
        ? "дублирование удержано: исходящий трафик превысил бы безопасный предел 32 КБ/с"
        : "redundancy is held back: the outgoing traffic would exceed the 32 KB/s safety cap";
    case NG_MSG_WAITEV_GOV_BASELINE: return ru
        ? "предложение готово, но сначала достраиваю базовую картину канала — без неё нельзя будет честно проверить эффект"
        : "the proposal is ready, but the channel baseline is still being built - without it the effect cannot be verified honestly";
    case NG_MSG_WAITEV_GOV_WINDOW: return ru
        ? "условия выполнены — жду устойчивое окно без помех, чтобы применение и проверка не смешались с случайным всплеском"
        : "conditions are met - waiting for a steady window so the change and its verification do not blend into a random spike";
    case NG_MSG_WAITEV_GOV_COOLDOWN: return ru
        ? "условия выполнены — выдерживаю паузу после предыдущего действия"
        : "conditions are met - honouring the cooldown after the previous action";
    case NG_MSG_WAITEV_PATH: return ru
        ? "на этом сервере не подтверждён путь пакетирования команд — дублирование тут не сработает"
        : "the command-batching path is not proven on this server - redundancy would not work here";
    case NG_MSG_WAITEV_CALM: return ru
        ? "сервер сейчас придерживает трафик (подавление/очередь) — сначала жду, пока канал успокоится"
        : "the server is currently throttling (suppression/backlog) - waiting for the channel to calm first";
    case NG_MSG_WAITEV_PRED: return ru
        ? "считаю подтверждённые потери команд"
        : "counting confirmed command losses";
    case NG_MSG_WAITEV_SECOND_STEP: return ru
        ? "жду 60 секунд стабильной игры перед вторым шагом"
        : "waiting for 60 healthy seconds before the second step";
    case NG_MSG_BLK_EVIDENCE: return ru ? "ждёт достаточных доказательств" : "waiting for sufficient evidence";
    case NG_MSG_BLK_CONTEXT: return ru ? "контекст запрещает действия" : "the context forbids actions";
    default: return "";
    }
}

static const char *ng_guid_action_caption(const ng_guid_item_t *g, bool ru)
{
    switch (g->action) {
    case NG_GACT_APPLY_FROZEN_ACTION: return ru ? "ПРИМЕНИТЬ" : "APPLY";
    case NG_GACT_UNDO:            return ru ? "ВЕРНУТЬ" : "UNDO";
    case NG_GACT_KEEP:            return ru ? "СОХРАНИТЬ..." : "KEEP...";
    case NG_GACT_STOP_LAB:        return ru ? "ОСТАНОВИТЬ ЛАБОРАТОРИЮ" : "STOP THE LAB";
    case NG_GACT_CANCEL_GUARDIAN: return ru ? "ОТМЕНИТЬ ВОССТАНОВЛЕНИЕ" : "CANCEL RECOVERY";
    case NG_GACT_COPY_STEPS:
    case NG_GACT_COPY_REPORT:     return ru ? "КОПИРОВАТЬ ОТЧЁТ" : "COPY REPORT";
    case NG_GACT_OPEN_PAGE:       return ru ? "ОТКРЫТЬ НАСТРОЙКИ..." : "OPEN SETTINGS...";
    default:                      return NULL;
    }
}

/* Every control renders a HUMAN name: the AutoPort intent has no cvar and
 * printed «: 0 -> 1» (PO 2026-08-02). */
static const char *ng_control_display(ng_control_t c, bool ru)
{
    const char *cv = ng_control_cvar(c);
    if (cv && *cv)
        return cv;
    if (c == NG_CTRL_AUTOPORT_NEXT_CONNECT)
        return ru ? "Подбор UDP-порта (при следующем подключении)"
                  : "UDP port pick (on the next connect)";
    return ru ? "(внутренний контроль)" : "(internal control)";
}

/* Which permission row governs a control - for honest blocked wording. */
static const char *ng_control_perm_label(ng_control_t c, bool ru)
{
    switch (c) {
    case NG_CTRL_PACKETDUP:
        return ru ? "Дублирование команд" : "Command redundancy";
    case NG_CTRL_LAGHAX_ADAPTIVE:
        return ru ? "Адаптивный LagHax" : "Adaptive LagHax";
    case NG_CTRL_JITTER_SHIELD:
        return ru ? "Щит джиттера" : "Jitter Shield";
    case NG_CTRL_AUTOPORT_NEXT_CONNECT:
        return ru ? "Автоподбор порта" : "AutoPort";
    default:
        return "?";
    }
}

static void card_guidance_button(const ng_guid_item_t *g, bool ru)
{
    const char *cap = ng_guid_action_caption(g, ru);
    ng_zone_t *z;

    if (!cap || g->action == NG_GACT_NONE || !g->token)
        return;
    if (ov.nzones >= NG_DL_ZONES)
        return;
    z = &ov.zone[ov.nzones++];
    z->x = (short)(dlc.x + NG_CARD_PAD);
    z->y = (short)(ov.cur_y + 2);
    z->w = (short)(dl_tw(cap) + 22);
    z->h = (short)(NG_ROW_H + 6);
    z->act = NG_ACT_GUIDANCE;
    z->act_id = 0;
    z->guid_id = g->id;
    z->guid_token = g->token;
    z->cmd[0] = 0;
    Q_strlcpy(z->caption, cap, sizeof(z->caption));
    ov.cur_y += NG_ROW_H + 14;
}

/* The proposal and its four qualifiers, rendered as SENTENCES (PO,
 * 2026-08-02: bare fragments under a headline told the player nothing).
 * The block is skipped entirely when no action exists, because a benefit
 * without a proposal is noise. */
static bool ng_guid_has_action(const ng_guid_item_t *g)
{
    return g->state == NG_GS_CAN_APPLY ||
           g->state == NG_GS_WAITING_CONFIRMATION ||
           g->state == NG_GS_BLOCKED ||
           g->state == NG_GS_APPLYING || g->state == NG_GS_SETTLING ||
           g->state == NG_GS_VERIFYING || g->state == NG_GS_STABLE;
}

/* Wait reasons carry progress numbers (PO 2026-08-02: «если что-то
 * собирается — что именно и сколько ждать»).  Formats args[0]/args[1] into
 * the message; plain messages pass through. */
static const char *ng_wait_text(const network_god_snapshot_t *s,
                                const ng_guid_item_t *g, bool ru,
                                char *buf, size_t size)
{
    switch (g->blocked_reason) {
    case NG_MSG_WAITEV_PRED:
        Q_snprintf(buf, size, ru
            ? "считаю подтверждённые потери твоих команд — %d из %d нужных. Каждое событие приходит с кадром сервера, поэтому срок зависит от частоты потерь: при редких потерях счёт может идти минуты. Как только наберётся — предложу дублирование команд"
            : "counting confirmed losses of your commands - %d of %d needed. Each event arrives with a server frame, so the wait depends on how often loss happens. Once enough are counted I propose command redundancy",
            g->args[0], g->args[1]);
        return buf;
    case NG_MSG_WAITEV_SECOND_STEP:
        Q_snprintf(buf, size, ru
            ? "первый шаг дублирования уже сделан; второй разрешу после 60 секунд стабильной игры подряд — прошло %d из %d"
            : "the first redundancy step is in; the second unlocks after 60 continuous healthy seconds - %d of %d elapsed",
            g->args[0], g->args[1]);
        return buf;
    case NG_MSG_WAITEV_GOV_COOLDOWN:
        if (g->args[0] > 0) {
            Q_snprintf(buf, size, ru
                ? "условия выполнены — выдерживаю паузу после предыдущего действия, осталось %d с"
                : "conditions are met - honouring the post-action cooldown, %d s remaining",
                g->args[0]);
            return buf;
        }
        return NG_GuidMsgText(g->blocked_reason, ru);
    case NG_MSG_BLK_EVIDENCE:
        /* CLASS fix (PO 2026-08-02, third repeat): an admit reason that has
         * no typed mapping still shows the VERDICT itself, translated.  A
         * subject-less waiting line is unreachable from here on. */
        if (s && g->control < NG_CTRL_COUNT) {
            unsigned pi;
            for (pi = 0; pi < (unsigned)s->plan_count; pi++) {
                const ng_recommendation_t *r2 = &s->plan[pi];
                if (r2->control != g->control || r2->eligible)
                    continue;
                if (r2->why_ineligible[0]) {
                    char rb[160];
                    Q_snprintf(buf, size, "%s",
                               NG_ReasonDisp(r2->why_ineligible, ru,
                                             rb, sizeof(rb)));
                    return buf;
                }
            }
        }
        return NG_GuidMsgText(g->blocked_reason, ru);
    default:
        return NG_GuidMsgText(g->blocked_reason, ru);
    }
}

static void card_guid_details(const ng_guid_item_t *g, bool ru)
{
    char ln[NG_DL_TEXT_B];

    if (!ng_guid_has_action(g))
        return;                     /* nothing proposed: nothing to qualify */

    if (g->control < NG_CTRL_COUNT && (g->args[2] || g->args[3])) {
        Q_snprintf(ln, sizeof(ln), ru ? "Предлагаю: %s  %d -> %d"
                                      : "Proposal: %s  %d -> %d",
                   ng_control_cvar(g->control), g->args[2], g->args[3]);
        card_par(NG_C_TEXT, ln);
    } else if (g->control < NG_CTRL_COUNT) {
        Q_snprintf(ln, sizeof(ln), ru ? "Предлагаю изменить: %s"
                                      : "Proposal: change %s",
                   ng_control_cvar(g->control));
        card_par(NG_C_TEXT, ln);
    }
    if (g->benefit) {
        Q_snprintf(ln, sizeof(ln), ru ? "Что это даст: %s" : "What it gives: %s",
                   NG_GuidMsgText(g->benefit, ru));
        card_par(NG_C_GOOD, ln);
    }
    if (g->tradeoff) {
        Q_snprintf(ln, sizeof(ln), "%s", NG_GuidMsgText(g->tradeoff, ru));
        card_par(NG_C_DIM, ln);     /* the text already starts with «цена:» */
    }
    if (g->verify) {
        Q_snprintf(ln, sizeof(ln), ru ? "Как проверю: %s" : "How it is verified: %s",
                   NG_GuidMsgText(g->verify, ru));
        card_par(NG_C_DIM, ln);
    }
    if (g->rollback) {
        Q_snprintf(ln, sizeof(ln), ru ? "Когда откачу: %s" : "Rollback when: %s",
                   NG_GuidMsgText(g->rollback, ru));
        card_par(NG_C_DIM, ln);
    }
}

/* The always-visible primary answer (TZ 6.7): one card, no hover needed. */
static void ng_build_wtdn(const network_god_snapshot_t *s)
{
    const bool ru = ng_ru();
    const ng_guid_item_t *g;
    int k;

    if (s->guidance.primary < 0 || s->guidance.primary >= s->guidance.count)
        return;
    g = &s->guidance.item[s->guidance.primary];

    card_begin(ru ? "ЧТО ДЕЛАТЬ СЕЙЧАС" : "WHAT TO DO NOW",
               g->synthetic ? NG_C_SYN
             : g->role == NG_ROLE_SAFETY ? NG_C_BAD : NG_C_GOOD);
    card_caption_hint(h_card_recs());
    card_par(NG_C_TEXT, NG_GuidMsgText(g->msg, ru));
    for (k = 0; k < g->step_count; k++) {
        char ln[NG_DL_TEXT_B];
        Q_snprintf(ln, sizeof(ln), "%d. %s: %s", k + 1,
                   g->steps[k].actor == NG_ACTOR_PLAYER
                       ? (ru ? "ТЫ" : "YOU")
                       : (ru ? "БОГ СЕТИ" : "NETWORK GOD"),
                   NG_GuidMsgText(g->steps[k].msg, ru));
        card_par(NG_C_DIM, ln);
    }
    card_guid_details(g, ru);
    if (g->state == NG_GS_BLOCKED && g->blocked_reason) {
        char bl[NG_DL_TEXT_B];
        Q_snprintf(bl, sizeof(bl), ru ? "Сейчас применить нельзя: %s"
                                      : "Cannot apply now: %s",
                   NG_GuidMsgText(g->blocked_reason, ru));
        card_par(NG_C_WARN, bl);
    } else if (g->state == NG_GS_WAIT && g->blocked_reason) {
        /* «Ждём» must say what it waits FOR, or it reads as silence. */
        char wb[NG_DL_TEXT_B], wl[NG_DL_TEXT_B];
        Q_snprintf(wl, sizeof(wl), ru ? "Пока ничего не предлагаю: %s"
                                      : "Nothing proposed yet: %s",
                   ng_wait_text(s, g, ru, wb, sizeof(wb)));
        card_par(NG_C_DIM, wl);
    }
    card_guidance_button(g, ru);
    card_end();
}

/* ── tab builders ─────────────────────────────────────────────────────── */

static void ng_build_summary(const network_god_snapshot_t *s)
{
    const bool ru = ng_ru();
    char a[64], b[64];
    uint32_t hc = (s->health == NG_HEALTH_EXCELLENT || s->health == NG_HEALTH_GOOD)
                ? NG_C_GOOD
                : (s->health == NG_HEALTH_NO_DATA ? NG_C_DIM
                   : (s->health == NG_HEALTH_POOR ? NG_C_BAD : NG_C_WARN));

    /* hero: the verdict in one sentence + the numbers that matter most */
    card_begin(NULL, NG_C_ACCENT);
    {
        int col2 = dlc.x + (dlc.w * 56) / 100;
        int col3 = dlc.x + (dlc.w * 79) / 100;
        const char *verdict;

        if (!s->connected)
            verdict = ru ? "Нет подключения — зайди на сервер, наблюдение начнётся само."
                         : "Not connected - join a server and observation starts by itself.";
        else if (s->synthetic)
            verdict = ru ? "Работает Лаборатория: проблемы ниже созданы искусственно."
                         : "The Lab is running: the impairment below is generated on purpose.";
        else if (s->local_rebaseline_active)
            verdict = ru ? "Локальные сетевые настройки изменились — старые замеры забыты, идёт новый чистый анализ."
                         : "Local network settings changed - old measurements were discarded and a clean analysis is running.";
        else if (!s->real.have_median)
            verdict = ru ? "Идёт наблюдение, данных пока мало — подожди немного."
                         : "Observing - not enough data yet, give it a moment.";
        else if (hc == NG_C_GOOD)
            verdict = ru ? "Сеть в порядке, поводов вмешиваться нет."
                         : "The network is fine, nothing needs changing.";
        else
            verdict = ru ? "С соединением не всё гладко — подробности ниже и во вкладке «Что делать»."
                         : "The connection has trouble - details below and on the What to do tab.";

        dl_chip(dlc.x + NG_CARD_PAD, ov.cur_y + 2,
                s->synthetic ? NG_C_SYN : hc, ng_health_label(s->health));
        dl_hint(dlc.x + 2, ov.cur_y - 2, (dlc.w * 52) / 100, NG_ROW_H + 4, h_health());
        dl_text(dlc.x + NG_CARD_PAD + 118, ov.cur_y + 2, NG_C_DIM, false,
                "%s: %s", ru ? "режим" : "mode", ng_mode_label(s->present.mode));
        card_stat(col2, ru ? "РЕАЛЬНЫЙ ПИНГ" : "REAL PING", h_real_ping(), NG_C_TEXT,
                  ng_ms(s->real.have_median ? s->real.median_ms : NG_NO_VALUE,
                        a, sizeof(a)));
        card_stat(col3, ru ? "ИТОГОВЫЙ" : "EFFECTIVE", h_eff_ping(),
                  s->real.have_median && s->effective.have_median
                  && s->effective.median_ms > s->real.median_ms + 4
                      ? NG_C_WARN : NG_C_TEXT,
                  ng_ms(s->effective.have_median ? s->effective.median_ms
                                                 : NG_NO_VALUE, b, sizeof(b)));
        ov.cur_y += NG_ROW_H + 10;
        ov.cur_y = dl_par(dlc.x + NG_CARD_PAD, ov.cur_y,
                          (dlc.w * 52) / 100 - NG_CARD_PAD, NG_C_TEXT, verdict);
        if (ov.cur_y < dlc.y + 2 * NG_ROW_H + 14)
            ov.cur_y = dlc.y + 2 * NG_ROW_H + 14;
    }
    card_end();

    ng_build_wtdn(s);

    card_begin(ru ? "СОЕДИНЕНИЕ" : "CONNECTION", NG_C_ACCENT);
    card_caption_hint(h_card_conn());
    card_kv(ru ? "Сервер (адрес)" : "Server (address)", h_server(),
            NG_C_TEXT, "%s",
            s->server_address[0] ? s->server_address
                                 : (ru ? "нет подключения" : "not connected"));
    if (s->server_name[0])
        card_kv(ru ? "Название" : "Name", h_server(), NG_C_TEXT, "%s",
                s->server_name);
    card_kv(ru ? "Карта" : "Map", h_server(), NG_C_TEXT, "%s",
            s->map_title[0] ? s->map_title : "-");
    card_kv(ru ? "Протокол / мод" : "Protocol / mod", h_protocol(), NG_C_TEXT,
            "%d / %s", s->protocol, s->mod);
    card_kv(ru ? "Поколение соединения" : "Connection generation",
            h_generation(), NG_C_TEXT, "%u", s->generation);
    if (!s->real.have_median && s->connected) {
        card_rule();
        dl_text(dlc.x + NG_CARD_PAD, ov.cur_y, NG_C_DIM, false, "%s",
                ru ? "наблюдение" : "observing");
        dl_bar(dlc.x + (dlc.w * 2) / 5, ov.cur_y + 2, (dlc.w * 2) / 5, 5,
               (float)s->baseline_progress_permille / 1000.0f, NG_C_ACCENT);
        dl_hint(dlc.x + 2, ov.cur_y - 2, dlc.w - 4, NG_ROW_H, h_observe());
        ov.cur_y += NG_ROW_H;
    }
    if (s->local_rebaseline_active) {
        card_rule();
        card_kv(ru ? "Причина нового замера" : "Why measurement restarted",
                h_observe(), NG_C_WARN, "%s",
                s->local_rebaseline_causes[0]
                    ? s->local_rebaseline_causes : "net_restart");
        card_par(NG_C_DIM, ru
            ? "Все данные до локального изменения отброшены. Они не участвуют в новых диагнозах."
            : "All data from before the local change was discarded and cannot affect new diagnoses.");
    }
    card_end();

    card_begin(ru ? "ИЗ ЧЕГО СОСТОИТ ЗАДЕРЖКА" : "WHAT THE LATENCY IS MADE OF",
               NG_C_ACCENT);
    card_caption_hint(h_card_latency());
    card_kv(ru ? "Реальный путь до сервера" : "Real wire round trip",
            h_lat_real(), NG_C_TEXT, "%s   (min %s)",
            ng_ms(s->real.have_median ? s->real.median_ms : NG_NO_VALUE, a, sizeof(a)),
            ng_ms(s->real.have_min ? s->real.min_ms : NG_NO_VALUE, b, sizeof(b)));
    card_kv(ru ? "+ Адаптация пинга" : "+ Ping Adaptation", h_lat_pa(),
            s->ping_adapt_effective_ms ? NG_C_WARN : NG_C_DIM,
            "%d %s", s->ping_adapt_effective_ms, ru ? "мс" : "ms");
    card_kv(ru ? "+ Лаборатория (исх/вх)" : "+ Lab (out/in)", h_lat_lab(),
            s->lab_armed ? NG_C_SYN : NG_C_DIM,
            "%d / %d %s", s->lab_out_delay_ms, s->lab_in_delay_ms,
            ru ? "мс" : "ms");
    card_kv(ru ? "Показ других игроков" : "Remote presentation", h_lat_jitter(),
            s->jitter_presentation_ms ? NG_C_WARN : NG_C_DIM,
            ru ? "%d мс (только картинка)" : "%d ms (visual only)",
            s->jitter_presentation_ms);
    card_rule();
    card_kv(ru ? "= Итоговый игровой пинг" : "= Effective gameplay ping",
            h_lat_eff(), NG_C_TEXT, "%s",
            ng_ms(s->effective.have_median ? s->effective.median_ms : NG_NO_VALUE,
                  a, sizeof(a)));
    card_end();

    card_begin(ru ? "ПРИЁМ — ОТ СЕРВЕРА КО МНЕ" : "RECEIVE - SERVER TO ME",
               NG_C_ACCENT);
    card_caption_hint(h_card_recv());
    card_kv(ru ? "Потолок трафика (rate)" : "Bandwidth ceiling (rate)",
            h_rate(), NG_C_TEXT, ru ? "%d Б/с" : "%d B/s", s->requested_rate);
    if (s->requested_updaterate <= 0)
        card_kv(ru ? "Обновлений мира (cl_updaterate)" : "World updates (cl_updaterate)",
                h_updaterate(), NG_C_TEXT, "%s",
                ru ? "автоматически (максимум сервера)" : "automatic (server maximum)");
    else
        card_kv(ru ? "Обновлений мира (cl_updaterate)" : "World updates (cl_updaterate)",
                h_updaterate(), NG_C_TEXT, ru ? "%d в секунду" : "%d per second",
                s->requested_updaterate);
    card_rule();
    if (s->loss_permille == NG_NO_VALUE) {
        card_kv(ru ? "Потери" : "Loss", h_loss(), NG_C_DIM, "%s (%llu/%u)",
                ru ? "сбор данных" : "collecting",
                (unsigned long long)s->recv_opportunities,
                (unsigned)NG_MIN_LOSS_OPPORTUNITY);
    } else {
        dl_text(dlc.x + NG_CARD_PAD, ov.cur_y, NG_C_DIM, false, "%s",
                ru ? "Потери" : "Loss");
        dl_text(dlc.x + (dlc.w * 2) / 5, ov.cur_y,
                s->loss_permille > 10 ? NG_C_BAD : NG_C_GOOD, false,
                ru ? "%d.%d %% (серия %u)" : "%d.%d %% (burst %u)",
                s->loss_permille / 10, s->loss_permille % 10, s->longest_burst);
        dl_bar(dlc.x + (dlc.w * 2) / 5 + 130, ov.cur_y + 2,
               dlc.w / 4, 5, (float)s->loss_permille / 200.0f,
               s->loss_permille > 10 ? NG_C_BAD : NG_C_GOOD);
        dl_hint(dlc.x + 2, ov.cur_y - 2, dlc.w - 4, NG_ROW_H, h_loss());
        ov.cur_y += NG_ROW_H;
    }
    if (s->frame_unit_ms == NG_NO_VALUE && s->connected)
        /* Collection explains itself: N of 32 clean frame intervals in the
         * window — a starving cadence is visible, not a mute «сбор...»
         * (PO, Bugs/1 22:54: five silent minutes of it). */
        card_kv(ru ? "Шаг серверного кадра" : "Server frame unit",
                h_frame_unit(), NG_C_DIM,
                ru ? "сбор... (%d из 32 чистых замеров)"
                   : "collecting... (%d of 32 clean samples)",
                s->cadence_window_n);
    else
        card_kv(ru ? "Шаг серверного кадра" : "Server frame unit",
                h_frame_unit(), NG_C_TEXT, "%s",
                ng_ms(s->frame_unit_ms, a, sizeof(a)));
    card_kv(ru ? "Разброс прихода (джиттер)" : "Receive variation (jitter)",
            h_variation(), NG_C_TEXT, "%s",
            ng_ms(s->receive_variation_ms, a, sizeof(a)));
    card_kv(ru ? "Переупор. / отказы / пропуски" : "Reorder / rejected / missing",
            h_reorder(), NG_C_TEXT, "%llu / %llu / %llu",
            (unsigned long long)s->recv_reordered,
            (unsigned long long)s->recv_rejected,
            (unsigned long long)s->recv_missing);
    card_link_button(ru ? "НАСТРОЙКИ КАНАЛА..." : "CHANNEL SETTINGS...",
                     "q2prox_advanced_network");
    card_end();

    card_begin(ru ? "ПЕРЕДАЧА — ОТ МЕНЯ К СЕРВЕРУ" : "SEND - ME TO THE SERVER",
               NG_C_ACCENT);
    card_caption_hint(h_card_send());
    card_kv(ru ? "Исходящий трафик" : "Outgoing", h_outgoing(), NG_C_TEXT,
            ru ? "%u Б/с, %u пак/с" : "%u B/s, %u pps",
            s->out_bytes_per_sec, s->out_packets_per_sec);
    if (s->maxpackets_bypassed)
        card_kv(ru ? "Пакетов/с (cl_maxpackets)" : "Packets/s (cl_maxpackets)",
                h_maxpackets(), NG_C_WARN, "%d  (%s)", s->requested_maxpackets,
                ru ? "не ограничивает на этом пути" : "not the limiter here");
    else
        card_kv(ru ? "Пакетов/с (cl_maxpackets)" : "Packets/s (cl_maxpackets)",
                h_maxpackets(), NG_C_TEXT, "%d", s->requested_maxpackets);
    if (s->effective_packetdup != s->requested_packetdup)
        card_kv(ru ? "Дублирование (cl_packetdup)" : "Redundancy (cl_packetdup)",
                h_packetdup(), NG_C_WARN,
                ru ? "%d -> %d копий (включила автоматика)"
                   : "%d -> %d copies (automation override)",
                s->requested_packetdup, s->effective_packetdup);
    else if (s->requested_packetdup == 0)
        card_kv(ru ? "Дублирование (cl_packetdup)" : "Redundancy (cl_packetdup)",
                h_packetdup(), NG_C_TEXT, "%s",
                ru ? "выключено" : "off");
    else
        card_kv(ru ? "Дублирование (cl_packetdup)" : "Redundancy (cl_packetdup)",
                h_packetdup(), NG_C_TEXT,
                ru ? "+%d копий к каждому пакету" : "+%d copies per packet",
                s->requested_packetdup);
    card_kv(ru ? "Мгновенный пакет" : "Instant packet", h_instantpacket(),
            s->instantpacket ? NG_C_TEXT : NG_C_DIM, "%s",
            s->instantpacket ? (ru ? "да" : "yes") : (ru ? "нет" : "no"));
    card_kv(ru ? "Пакетирование команд" : "Command batching", h_batchcmds(),
            s->batchcmds ? NG_C_TEXT : NG_C_DIM, "%s",
            s->batchcmds ? (ru ? "да" : "yes") : (ru ? "нет" : "no"));
    card_link_button(ru ? "НАСТРОЙКИ КАНАЛА..." : "CHANNEL SETTINGS...",
                     "q2prox_advanced_network");
    card_end();

    card_begin(ru ? "СГЛАЖИВАНИЕ КОРРЕКЦИЙ (LAGHAX)"
                  : "CORRECTION SMOOTHING (LAGHAX)", NG_C_ACCENT);
    card_caption_hint(h_laghax_mode());
    if (s->effective_laghax != s->requested_laghax)
        card_kv(ru ? "Режим (cl_laghax)" : "Mode (cl_laghax)", h_laghax_mode(),
                NG_C_WARN, ru ? "%s -> %s (включила автоматика)"
                              : "%s -> %s (automation override)",
                ng_laghax_name(s->requested_laghax),
                ng_laghax_name(s->effective_laghax));
    else
        card_kv(ru ? "Режим (cl_laghax)" : "Mode (cl_laghax)", h_laghax_mode(),
                NG_C_TEXT, "%s", ng_laghax_name(s->requested_laghax));
    card_kv(ru ? "Коррекций / долг" : "Corrections / debt", h_laghax_corr(),
            s->laghax_corrections > 8 ? NG_C_WARN : NG_C_TEXT,
            "%d / %d", s->laghax_corrections, s->laghax_debt);
    card_link_button(ru ? "НАСТРОЙКИ LAGHAX..." : "LAGHAX SETTINGS...",
                     "q2prox_laghax");
    card_end();
}

static void ng_build_timeline(const network_god_snapshot_t *s)
{
    const bool ru = ng_ru();
    unsigned i;

    /* The header card explains the tab itself — the PO could not tell what
     * the event feed even was (Bugs/1 14:59). */
    card_begin(ru ? "СОБЫТИЯ И ДИАГНОЗЫ" : "INCIDENTS AND DIAGNOSES", NG_C_ACCENT);
    card_caption_hint(h_card_incidents());
    if (!s->diag_count)
        card_par(NG_C_DIM, ru
                 ? "Активных проблем нет — это хороший знак. Когда с сетью что-то случится, здесь появится карточка с объяснением словами: что произошло, насколько уверенно и что с этим делать."
                 : "No active problem - a good sign. When something happens to the connection, a card appears here explaining in words what happened, how certain it is and what to do about it.");
    else
        card_par(NG_C_DIM, ru
                 ? "Каждая карточка — обнаруженное состояние сети. Наведи мышь на её заголовок, чтобы понять, что это значит и что делать."
                 : "Every card is a detected network condition. Hover its title to see what it means and what to do.");
    card_end();

    if (s->local_rebaseline_active) {
        card_begin(ru ? "НАЧАТ НОВЫЙ ЗАМЕР" : "MEASUREMENT RESTARTED", NG_C_WARN);
        card_par(NG_C_TEXT, ru
            ? "Локально изменились критичные сетевые параметры. Network God полностью забыл прежние измерения и заново изучает соединение. Это служебное состояние, а не обнаруженная проблема сети."
            : "Critical network settings changed locally. Network God completely forgot the previous measurements and is learning the connection again. This is a service state, not a detected network problem.");
        card_kv(ru ? "Изменено" : "Changed", h_observe(), NG_C_WARN, "%s",
                s->local_rebaseline_causes[0]
                    ? s->local_rebaseline_causes : "net_restart");
        card_end();
    }
    if (!s->diag_count)
        return;
    for (i = 0; i < s->diag_count; i++) {
        const ng_diagnosis_t *d = &s->diag[i];
        uint32_t col = d->synthetic ? NG_C_SYN
                     : d->id == NG_DIAG_HEALTHY ? NG_C_GOOD
                     : d->confidence >= NG_CONF_STRONG ? NG_C_WARN : NG_C_TEXT;

        card_begin(NULL, col);
        dl_rect(dlc.x, dlc.y, 3, 2 * NG_ROW_H + 4, col);   /* state stripe */
        dl_text(dlc.x + NG_CARD_PAD, ov.cur_y, col, true, "%s",
                ng_diag_label(d->id));
        dl_hint(dlc.x + 2, ov.cur_y - 2, (dlc.w * 3) / 5, NG_ROW_H + 2,
                ng_diag_hint(d->id));
        int route_gi = -1;
        if (d->active) {
            /* Route to the exact Action Center card by SEMANTIC id — the
             * event feed never re-diagnoses (TZ 6.7).  The button gets its
             * OWN row below the title: the title line already carries the
             * confidence chip on the right (PO, Bugs/1 23:40). */
            int gi;
            for (gi = 0; gi < s->guidance.count; gi++)
                if (s->guidance.item[gi].diag == d->id) {
                    route_gi = gi;
                    break;
                }
        }
        {
            const char *conf = ng_conf_label(d->confidence);
            dl_chip(dlc.x + dlc.w - NG_CARD_PAD - dl_tw(conf) - 10, ov.cur_y,
                    col, conf);
            dl_hint(dlc.x + dlc.w - NG_CARD_PAD - dl_tw(conf) - 12, ov.cur_y - 4,
                    dl_tw(conf) + 14, NG_ROW_H + 4,
                    ru ? "Уверенность диагноза: «точно» — доказано измерением; «уверенно» — сильные признаки; «возможно» — данных мало."
                       : "Diagnosis confidence: exact - proven by measurement; strong - solid signs; suggestive - thin evidence.");
        }
        ov.cur_y += NG_ROW_H + 4;
        if (d->synthetic) {
            dl_text(dlc.x + NG_CARD_PAD, ov.cur_y, NG_C_SYN, false, "%s",
                    ru ? "синтетика Лаборатории" : "Lab synthetic");
            ov.cur_y += NG_ROW_H - 2;
        }
        if (!d->active) {
            dl_text(dlc.x + NG_CARD_PAD, ov.cur_y, NG_C_DIM, false, "%s",
                    ru ? "затухает" : "decaying");
            ov.cur_y += NG_ROW_H - 2;
        }
        if (d->evidence[0]) {
            char rb[160];
            card_par(NG_C_DIM, NG_ReasonDisp(d->evidence, ru, rb, sizeof(rb)));
        }
        if (route_gi >= 0 && ov.nzones < NG_DL_ZONES) {
            const char *cap = ru ? "К РЕШЕНИЮ" : "TO ACTION";
            ng_zone_t *z = &ov.zone[ov.nzones++];
            z->x = (short)(dlc.x + NG_CARD_PAD);
            z->y = (short)(ov.cur_y + 2);
            z->w = (short)(dl_tw(cap) + 22);
            z->h = (short)(NG_ROW_H + 6);
            z->act = NG_ACT_GOTO_ACTION;
            z->act_id = 0;
            z->guid_id = s->guidance.item[route_gi].id;
            z->guid_token = 0;
            z->cmd[0] = 0;
            Q_strlcpy(z->caption, cap, sizeof(z->caption));
            ov.cur_y += NG_ROW_H + 14;
        }
        card_end();
    }
}

static void ng_build_recommendations(const network_god_snapshot_t *s)
{
    const bool ru = ng_ru();
    unsigned i;

    card_begin(ru ? "ЧТО ДЕЛАТЬ" : "WHAT TO DO", NG_C_ACCENT);
    card_caption_hint(h_card_recs());
    {
        /* The complete Action Center (TZ 6.7): every semantic result as an
         * expanded card — detected, meaning, steps, benefit, trade-off,
         * verification, rollback and the one legal action.  Presenters do
         * not diagnose: everything comes from the published guidance set. */
        int gi;
        for (gi = 0; gi < s->guidance.count; gi++) {
            const ng_guid_item_t *g = &s->guidance.item[gi];
            bool focused = ov.focus_guid && g->id == ov.focus_guid;
            uint32_t col = focused ? NG_C_ACCENT
                         : g->synthetic ? NG_C_SYN
                         : g->role == NG_ROLE_SAFETY ? NG_C_BAD
                         : g->state == NG_GS_CAN_APPLY ? NG_C_GOOD
                         : NG_C_DIM;
            int k;

            card_end();
            card_begin(NULL, col);
            if (focused)
                ov.focus_y = dlc.y;
            dl_rect(dlc.x, dlc.y, 3, 2 * NG_ROW_H + 4, col);
            card_par(NG_C_TEXT, NG_GuidMsgText(g->msg, ru));
            for (k = 0; k < g->step_count; k++) {
                char ln[NG_DL_TEXT_B];
                Q_snprintf(ln, sizeof(ln), "%d. %s: %s", k + 1,
                           g->steps[k].actor == NG_ACTOR_PLAYER
                               ? (ru ? "ТЫ" : "YOU")
                               : (ru ? "БОГ СЕТИ" : "NETWORK GOD"),
                           NG_GuidMsgText(g->steps[k].msg, ru));
                card_par(NG_C_DIM, ln);
            }
            card_guid_details(g, ru);
            if (g->state == NG_GS_BLOCKED && g->blocked_reason) {
                char bl[NG_DL_TEXT_B];
                Q_snprintf(bl, sizeof(bl), ru ? "Сейчас применить нельзя: %s"
                                              : "Cannot apply now: %s",
                           NG_GuidMsgText(g->blocked_reason, ru));
                card_par(NG_C_WARN, bl);
            }
            card_guidance_button(g, ru);
        }
        card_end();
        card_begin(NULL, NG_C_ACCENT);
    }
    if (!s->plan_count)
        card_par(NG_C_DIM, ru
                 ? "Сейчас менять нечего: наблюдение не нашло проблемы, которую исправила бы настройка. Когда найдёт — здесь появится карточка с объяснением и кнопкой «Применить». Пустой список — хороший знак."
                 : "Nothing to change right now: observation found no problem a setting would fix. When it does, a card with an explanation and an Apply button appears here. An empty list is a good sign.");
    else
        card_par(NG_C_DIM, ru
                 ? "Предложения ниже нашло наблюдение. Ничего не применяется без твоего решения — кнопка «Применить» есть только у проверенного предложения."
                 : "The proposals below come from observation. Nothing is applied without your decision - only the vetted proposal carries the Apply button.");
    card_end();
    for (i = 0; i < s->plan_count; i++) {
        const ng_recommendation_t *r = &s->plan[i];
        bool perm_blocked = !r->eligible &&
            !strcmp(r->why_ineligible, "permission disabled");
        uint32_t col;
        char why[NG_DL_TEXT_B];

        /* A structurally impossible change (already at the maximum, no
         * evidence, path not proven) is NOT a proposal and is not shown:
         * offering what cannot be done is noise (PO 2026-08-02).  The one
         * exception is a PERMISSION block - that the player can lift. */
        if (!r->eligible && !perm_blocked)
            continue;

        if (perm_blocked)
            col = NG_C_WARN;
        else if (r->id == s->gov_plan_id)
            col = NG_C_GOOD;
        else
            col = NG_C_DIM;

        card_begin(NULL, col);
        dl_rect(dlc.x, dlc.y, 3, 2 * NG_ROW_H + 4, col);
        dl_text(dlc.x + NG_CARD_PAD, ov.cur_y, NG_C_TEXT, true, "%s:  %d -> %d",
                ng_control_display(r->control, ru),
                r->requested_value, r->proposed_value);
        dl_hint(dlc.x + 2, ov.cur_y - 2, dlc.w - 4, NG_ROW_H + 2,
                r->control == NG_CTRL_PACKETDUP ? h_packetdup()
              : r->control == NG_CTRL_LAGHAX_ADAPTIVE ? h_laghax_mode()
              : r->control == NG_CTRL_JITTER_SHIELD ? h_jitter_mod()
              : r->control == NG_CTRL_GUARDIAN ? h_guardian_mod()
              : h_autoport());
        ov.cur_y += NG_ROW_H + 4;
        Q_snprintf(why, sizeof(why), "%s: %s.  %s: %s.",
                   ru ? "Проблема" : "Problem", ng_diag_label(r->problem),
                   ru ? "Уверенность" : "Confidence", ng_conf_label(r->confidence));
        card_par(NG_C_DIM, why);
        if (perm_blocked) {
            Q_snprintf(why, sizeof(why), ru
                       ? "Хочу попробовать это сам, но разрешение «%s» выключено. Включи его в меню «Разрешения», если доверяешь."
                       : "I want to try this myself, but the '%s' permission is off. Enable it in the Permissions menu if you trust it.",
                       ng_control_perm_label(r->control, ru));
            card_par(NG_C_WARN, why);
            if (ov.nzones < NG_DL_ZONES) {
                const char *cap = ru ? "ОТКРЫТЬ РАЗРЕШЕНИЯ..." : "OPEN PERMISSIONS...";
                ng_zone_t *z = &ov.zone[ov.nzones++];
                z->x = (short)(dlc.x + NG_CARD_PAD);
                z->y = (short)(ov.cur_y + 2);
                z->w = (short)(dl_tw(cap) + 22);
                z->h = (short)(NG_ROW_H + 6);
                z->act = NG_ACT_NONE;   /* dispatch runs z->cmd */
                z->act_id = 0;
                z->guid_id = 0;
                z->guid_token = 0;
                Q_strlcpy(z->cmd, "pushmenu q2prox_network_god_permissions\n",
                          sizeof(z->cmd));
                Q_strlcpy(z->caption, cap, sizeof(z->caption));
                ov.cur_y += NG_ROW_H + 14;
            }
        } else {
            card_par(NG_C_DIM, ru
                     ? "Наблюдение: применяется только замороженное «Выбранное действие» ниже."
                     : "Observed: only the frozen Selected action below can be applied.");
        }
        card_end();
    }

    if (s->gov_pending_valid) {
        /* THE frozen action card (corrective C1): rendered from the frozen
         * copy, so a plan rebuild can neither change what the button applies
         * nor unmount it mid-click. */
        char pv[NG_DL_TEXT_B];

        card_begin(ru ? "ВЫБРАННОЕ ДЕЙСТВИЕ" : "SELECTED ACTION", NG_C_GOOD);
        card_caption_hint(h_card_recs());
        dl_rect(dlc.x, dlc.y, 3, 2 * NG_ROW_H + 4, NG_C_GOOD);
        dl_text(dlc.x + NG_CARD_PAD, ov.cur_y, NG_C_TEXT, true, "%s:  %d -> %d",
                ng_control_display(s->gov_pending_control, ru),
                s->gov_pending_requested, s->gov_pending_proposed);
        dl_hint(dlc.x + 2, ov.cur_y - 2, dlc.w - 4, NG_ROW_H + 2,
                s->gov_pending_control == NG_CTRL_PACKETDUP ? h_packetdup()
              : s->gov_pending_control == NG_CTRL_LAGHAX_ADAPTIVE ? h_laghax_mode()
              : s->gov_pending_control == NG_CTRL_JITTER_SHIELD ? h_jitter_mod()
              : s->gov_pending_control == NG_CTRL_GUARDIAN ? h_guardian_mod()
              : h_autoport());
        ov.cur_y += NG_ROW_H + 4;
        Q_snprintf(pv, sizeof(pv), "%s: %s.  %s: %s.",
                   ru ? "Проблема" : "Problem",
                   ng_diag_label(s->gov_pending_problem),
                   ru ? "Уверенность" : "Confidence",
                   ng_conf_label(s->gov_pending_confidence));
        card_par(NG_C_DIM, pv);
        if (s->gov_state == NG_GOV_WAITING_CONFIRMATION ||
            s->gov_state == NG_GOV_PLAN_READY) {
            card_button(ru ? "ПРИМЕНИТЬ  (A)" : "APPLY  (A)",
                        NG_ACT_APPLY, s->gov_plan_id);
        } else {
            card_par(NG_C_DIM, ru
                     ? "Действие в работе — ход виден в карточке УПРАВЛЕНИЕ ниже."
                     : "The action is in flight - progress shows in the GOVERNOR card below.");
        }
        card_end();
    }

    card_begin(ru ? "УПРАВЛЕНИЕ" : "GOVERNOR", NG_C_ACCENT);
    card_caption_hint(h_gov_state());
    card_kv(ru ? "Состояние" : "State", h_gov_state(), NG_C_TEXT, "%s",
            NG_GovStateDisp(s->gov_state, ru));
    if (s->lease_held)
        card_kv(ru ? "Активная замена" : "Active override", h_gov_override(),
                NG_C_WARN, "%s  %d -> %d", ng_control_cvar(s->lease_control),
                s->lease_baseline, s->lease_effective);
    else
        card_kv(ru ? "Активная замена" : "Active override", h_gov_override(),
                NG_C_DIM, "%s", ru ? "нет" : "none");
    card_kv(ru ? "Применено / откачено" : "Applied / rolled back",
            h_gov_counts(), NG_C_TEXT,
            "%u / %u", s->actions_applied, s->actions_rolled_back);
    if (s->gov_reason[0]) {
        char rb[160];
        card_kv(ru ? "Причина" : "Reason", h_gov_state(), NG_C_DIM, "%s",
                NG_ReasonDisp(s->gov_reason, ru, rb, sizeof(rb)));
    }
    if (s->lease_held) {
        card_rule();
        card_button(ru ? "ВЕРНУТЬ КАК БЫЛО  (U)" : "UNDO  (U)", NG_ACT_UNDO, 0);
        if (ng_control_persistable(s->lease_control))
            card_button(ru ? "СОХРАНИТЬ В НАСТРОЙКИ  (K)" : "KEEP  (K)",
                        NG_ACT_KEEP, 0);
        else
            card_par(NG_C_DIM, ru
                     ? "Это изменение действует только до конца сессии."
                     : "This change lasts only for the session.");
    }
    card_end();
}

static void ng_host_source_text(uint32_t mask, bool ru, char *out, size_t size)
{
    bool any = false;

    if (!out || !size)
        return;
    out[0] = 0;
#define NG_SOURCE_ADD(bit, ru_name, en_name) do { \
    if (mask & (bit)) { \
        if (any) Q_strlcat(out, ", ", size); \
        Q_strlcat(out, ru ? (ru_name) : (en_name), size); \
        any = true; \
    } \
} while (0)
    NG_SOURCE_ADD(NG_HOST_SOURCE_STEAM, "Steam", "Steam");
    NG_SOURCE_ADD(NG_HOST_SOURCE_TORRENT, "торрент-клиент", "torrent client");
    NG_SOURCE_ADD(NG_HOST_SOURCE_WINDOWS_UPDATE,
                  "обновления Windows", "Windows updates");
#undef NG_SOURCE_ADD
    if (!any)
        Q_strlcpy(out, ru ? "не определён безопасно" : "not safely identified",
                  size);
}

static const char *ng_host_traffic_state_text(ng_traffic_state_t state, bool ru)
{
    switch (state) {
    case NG_TRAFFIC_OFF:      return ru ? "выключен" : "off";
    case NG_TRAFFIC_LEARNING: return ru ? "собирает базу" : "building baseline";
    case NG_TRAFFIC_QUIET:    return ru ? "фоновая нагрузка спокойная" : "background load is quiet";
    case NG_TRAFFIC_RX:       return ru ? "устойчивая фоновая загрузка" : "sustained background download";
    case NG_TRAFFIC_TX:       return ru ? "устойчивая фоновая отдача" : "sustained background upload";
    case NG_TRAFFIC_BOTH:     return ru ? "устойчивая загрузка и отдача" : "sustained download and upload";
    }
    return ru ? "нет данных" : "no data";
}

static const char *ng_host_traffic_load_text(ng_traffic_load_t load, bool ru)
{
    switch (load) {
    case NG_TRAFFIC_LOAD_UNKNOWN: return ru ? "нет данных" : "no data";
    case NG_TRAFFIC_LOAD_GREEN:   return ru ? "низкая" : "low";
    case NG_TRAFFIC_LOAD_YELLOW:  return ru ? "повышенная" : "elevated";
    case NG_TRAFFIC_LOAD_ORANGE:  return ru ? "высокая" : "high";
    case NG_TRAFFIC_LOAD_RED:     return ru ? "критическая" : "critical";
    }
    return ru ? "нет данных" : "no data";
}

static const char *ng_host_scan_status_text(ng_host_scan_status_t status,
                                            bool ru)
{
    switch (status) {
    case NG_HOST_SCAN_DISABLED: return ru ? "выключен" : "off";
    case NG_HOST_SCAN_IDLE: return ru ? "ожидает устойчивую нагрузку" : "waiting for sustained load";
    case NG_HOST_SCAN_PENDING: return ru ? "ищет возможные источники" : "looking for possible sources";
    case NG_HOST_SCAN_MATCH: return ru ? "найдены возможные источники" : "possible sources found";
    case NG_HOST_SCAN_NO_MATCH: return ru ? "совпадений не найдено" : "no matches found";
    case NG_HOST_SCAN_UNAVAILABLE: return ru ? "недоступен в этой системе" : "unavailable on this system";
    case NG_HOST_SCAN_ACCESS_DENIED: return ru ? "Windows отказала в доступе" : "access denied by Windows";
    case NG_HOST_SCAN_ERROR: return ru ? "ошибка чтения данных Windows" : "Windows data read failed";
    }
    return ru ? "неизвестно" : "unknown";
}

static const char *ng_host_impact_text(ng_traffic_impact_t impact, bool ru)
{
    switch (impact) {
    case NG_TRAFFIC_IMPACT_UNKNOWN: return ru ? "ещё нет достаточных данных" : "not enough evidence yet";
    case NG_TRAFFIC_IMPACT_NONE: return ru ? "ухудшение игры не измерено" : "no measured game degradation";
    case NG_TRAFFIC_IMPACT_POSSIBLE: return ru ? "влияние возможно — продолжаю сравнение" : "possible impact - still comparing";
    case NG_TRAFFIC_IMPACT_CORRELATED: return ru ? "совпадает с ухудшением связи" : "correlates with game-network degradation";
    }
    return ru ? "нет данных" : "no data";
}

static const char *ng_host_check_text(ng_traffic_check_state_t state, bool ru)
{
    switch (state) {
    case NG_TRAFFIC_CHECK_IDLE: return ru ? "не запускалась" : "not started";
    case NG_TRAFFIC_CHECK_RUNNING: return ru ? "идёт сравнение" : "comparison is running";
    case NG_TRAFFIC_CHECK_IMPROVED: return ru ? "после паузы стало измеримо лучше" : "measurably improved after the pause";
    case NG_TRAFFIC_CHECK_NO_CHANGE: return ru ? "после снижения трафика улучшения не измерены" : "no measured improvement after traffic fell";
    case NG_TRAFFIC_CHECK_INSUFFICIENT: return ru ? "не удалось подтвердить снижение трафика" : "traffic reduction was not confirmed";
    }
    return ru ? "нет данных" : "no data";
}

static uint32_t ng_traffic_load_color(ng_traffic_load_t load)
{
    switch (load) {
    case NG_TRAFFIC_LOAD_GREEN:  return NG_C_GOOD;
    case NG_TRAFFIC_LOAD_YELLOW: return NG_C_WARN;
    case NG_TRAFFIC_LOAD_ORANGE: return NG_C_HIGH;
    case NG_TRAFFIC_LOAD_RED:    return NG_C_BAD;
    default:                     return NG_C_DIM;
    }
}

/* A warning belongs to the overlay, not to one particular tab.  It therefore
 * consumes only the immutable snapshot and is prepended to every tab's line
 * model.  Quiet/unknown states add no card and preserve the accepted layout. */
static void ng_build_traffic_alert(const network_god_snapshot_t *s)
{
    const bool ru = ng_ru();
    const ng_traffic_load_t load = s->host_traffic_load;
    uint32_t color;

    if (load < NG_TRAFFIC_LOAD_YELLOW)
        return;
    color = ng_traffic_load_color(load);
    card_begin(ru ? "ФОНОВАЯ НАГРУЗКА СЕТИ" : "BACKGROUND NETWORK LOAD", color);
    card_kv(ru ? "Уровень" : "Level", h_hostnet(), color, "%s",
            ng_host_traffic_load_text(load, ru));
    card_kv(ru ? "Загрузка / отдача" : "Receive / transmit", h_hostnet(),
            color, ru ? "%u / %u КиБ/с" : "%u / %u KiB/s",
            s->host_other_rx_bytes_per_sec / 1024u,
            s->host_other_tx_bytes_per_sec / 1024u);

    if (load == NG_TRAFFIC_LOAD_YELLOW) {
        card_par(color, ru
            ? "Фоновый трафик заметно вырос и приближается к заданному порогу. Network God продолжает наблюдение."
            : "Background traffic has risen toward the configured threshold. Network God is still observing it.");
    } else if (load == NG_TRAFFIC_LOAD_ORANGE) {
        card_par(color, ru
            ? "Порог уже превышен. Network God проверяет, является ли нагрузка устойчивой, чтобы не тревожить из-за короткого всплеска."
            : "The threshold is exceeded. Network God is checking persistence so a short burst does not trigger a false alarm.");
    } else {
        char source[128];

        card_par(color, ru
            ? "Подтверждена устойчивая высокая фоновая нагрузка. Она может повышать пинг, джиттер и потери пакетов."
            : "Sustained high background load is confirmed. It can increase ping, jitter and packet loss.");
        if (!s->host_source_scan_enabled) {
            card_par(NG_C_WARN, ru
                ? "Анализ приложений выключен. Включи его в меню «Фоновый трафик и приложения», чтобы искать возможный источник."
                : "Application analysis is off. Enable it under Background traffic and applications to look for a possible source.");
        } else if (s->host_source_status == NG_HOST_SCAN_PENDING ||
                   s->host_source_status == NG_HOST_SCAN_IDLE) {
            card_par(NG_C_DIM, ru
                ? "Ищу возможное приложение-источник. Клиент ничего не закрывает сам."
                : "Looking for a possible source application. The client never closes anything itself.");
        } else if (s->host_source_status == NG_HOST_SCAN_MATCH ||
                   s->host_source_status == NG_HOST_SCAN_NO_MATCH) {
            ng_host_source_text(s->host_source_mask, ru, source, sizeof(source));
            card_kv(ru ? "Возможный источник" : "Possible source", h_hostnet(),
                    s->host_source_mask ? color : NG_C_DIM, "%s", source);
            if (s->host_source_mask == NG_HOST_SOURCE_STEAM) {
                card_par(NG_C_TEXT, ru
                    ? "Открой «Загрузки» Steam, поставь загрузку на паузу и сравни состояние через 20–30 секунд."
                    : "Open Steam Downloads, pause the transfer, and compare the next 20-30 seconds.");
            } else if (s->host_source_mask == NG_HOST_SOURCE_TORRENT) {
                card_par(NG_C_TEXT, ru
                    ? "Поставь торрент на паузу, включая отдачу, и сравни состояние через 20–30 секунд."
                    : "Pause the torrent, including upload, and compare the next 20-30 seconds.");
            } else if (s->host_source_mask == NG_HOST_SOURCE_WINDOWS_UPDATE) {
                card_par(NG_C_TEXT, ru
                    ? "Проверь Центр обновления Windows и оптимизацию доставки, затем сравни состояние после их остановки."
                    : "Check Windows Update and Delivery Optimization, then compare after they stop.");
            } else if (s->host_source_mask) {
                card_par(NG_C_TEXT, ru
                    ? "Приостанови перечисленные источники по одному и после каждого сравни следующие 20–30 секунд."
                    : "Pause the listed sources one at a time and compare the next 20-30 seconds after each one.");
            } else {
                card_par(NG_C_TEXT, ru
                    ? "Источник безопасно не определён. Проверь сетевую активность процессов в Диспетчере задач."
                    : "The source was not safely identified. Check process network activity in Task Manager.");
            }
        } else
            card_par(NG_C_WARN, ng_host_scan_status_text(s->host_source_status, ru));

        card_kv(ru ? "Влияние на игру" : "Measured game impact", h_hostnet(),
                s->host_traffic_impact == NG_TRAFFIC_IMPACT_CORRELATED ? NG_C_BAD
              : s->host_traffic_impact == NG_TRAFFIC_IMPACT_NONE ? NG_C_GOOD
              : NG_C_WARN,
                "%s", ng_host_impact_text(s->host_traffic_impact, ru));
        if (s->host_traffic_check_state == NG_TRAFFIC_CHECK_RUNNING) {
            card_kv(ru ? "Проверка после паузы" : "Pause verification",
                    h_hostnet(), NG_C_ACCENT,
                    ru ? "%u секунд осталось" : "%u seconds remaining",
                    (s->host_traffic_check_remaining_ms + 999u) / 1000u);
        } else if (s->host_traffic_check_state != NG_TRAFFIC_CHECK_IDLE) {
            card_kv(ru ? "Проверка после паузы" : "Pause verification",
                    h_hostnet(),
                    s->host_traffic_check_state == NG_TRAFFIC_CHECK_IMPROVED
                        ? NG_C_GOOD : NG_C_WARN,
                    "%s", ng_host_check_text(s->host_traffic_check_state, ru));
        }
        if (s->host_traffic_check_state != NG_TRAFFIC_CHECK_RUNNING)
            card_command_button(ru ? "ПРОВЕРИТЬ ВЛИЯНИЕ — 30 С"
                                   : "VERIFY IMPACT - 30 S",
                                "network_god_traffic_check\n");
    }
    card_link_button(ru ? "НАСТРОЙКИ КОНТРОЛЯ..." : "MONITOR SETTINGS...",
                     "q2prox_network_god_traffic");
    card_end();
}

static void ng_build_modules(const network_god_snapshot_t *s)
{
    const bool ru = ng_ru();

    card_begin("Ping Adaptation", NG_C_ACCENT);
    card_caption_hint(h_pa_state());
    /* Every module answers "Состояние" the same way: off is always the same
     * words, on says what the feature is doing (PO, Bugs/1 16:20 — "off"
     * here and "функция отключена" there is nonsense). */
    if (!s->ping_adapt_present)
        card_kv(ru ? "Состояние" : "State", h_pa_state(), NG_C_DIM, "%s",
                ru ? "модуль недоступен" : "module unavailable");
    else if (s->ping_adapt.requested_mode == PA_MODE_OFF)
        card_kv(ru ? "Состояние" : "State", h_pa_state(), NG_C_DIM, "%s",
                ru ? "функция отключена" : "the feature is off");
    else if (s->ping_adapt.requested_mode == PA_MODE_MANUAL)
        card_kv(ru ? "Состояние" : "State", h_pa_state(), NG_C_GOOD, "%s",
                ru ? "включена: держит заданную цель" : "on: holding a manual target");
    else
        card_kv(ru ? "Состояние" : "State", h_pa_state(), NG_C_GOOD, "%s",
                s->ping_adapt.source == PA_SRC_PLAYERS
                  ? (ru ? "включена: подстройка под соперников" : "on: following the opponents")
                  : (ru ? "включена: держит диапазон" : "on: holding a range"));
    if (s->ping_adapt_present && s->ping_adapt.requested_mode != PA_MODE_OFF) {
        card_kv(ru ? "Цель / задержка" : "Target / delay", h_pa_state(),
                NG_C_TEXT, ru ? "%d мс / %d мс" : "%d ms / %d ms",
                s->ping_adapt.target_ms, s->ping_adapt.delay_ms);
        card_kv(ru ? "Очередь" : "Queue", h_pa_state(), NG_C_TEXT, "%u",
                s->ping_adapt.queue_count);
    }
    card_link_button(ru ? "НАСТРОЙКИ..." : "SETTINGS...",
                     "q2prox_ping_adaptation");
    card_end();

    card_begin("NetAutoPort", NG_C_ACCENT);
    card_caption_hint(h_autoport());
    {
        /* "покой" told the player nothing (PO, Bugs/1 15:01): the state now
         * reads as the FEATURE state — off, armed, or scanning. */
        int ap_on = ng_cvar_int("cl_net_clientport_autoprobe", 0);

        card_kv(ru ? "Состояние" : "State", h_autoport(),
                s->autoport_scanning ? NG_C_WARN : ap_on ? NG_C_GOOD : NG_C_DIM,
                "%s",
                s->autoport_scanning
                    ? (ru ? "идёт скан сессии" : "session scan running")
                : ap_on == 0
                    ? (ru ? "функция отключена" : "the feature is off")
                : ap_on == 1
                    ? (ru ? "включена: быстрая проба перед подключением"
                          : "on: fast pre-connect probe")
                    : (ru ? "включена: скан во время игры" : "on: in-session scan"));
    }
    if (s->autoport_scanning)
        card_kv(ru ? "Прогресс" : "Progress", h_autoport(), NG_C_TEXT, "%d%%",
                s->autoport_percent < 0 ? 0 : s->autoport_percent);
    if (s->autoport_mode && s->autoport_winner_port > 0)
        card_kv(ru ? "Выбранный порт" : "Chosen port", h_autoport(), NG_C_TEXT,
                ru ? "%d (отклик %d мс)" : "%d (%d ms response)",
                s->autoport_winner_port, s->autoport_winner_rtt_ms);
    if (s->autoport_reason[0]) {
        char rb[160];
        card_par(NG_C_DIM,
                 NG_ReasonDisp(s->autoport_reason, ru, rb, sizeof(rb)));
    }
    card_link_button(ru ? "НАСТРОЙКИ..." : "SETTINGS...",
                     "q2prox_advanced_network");
    card_end();

    {
        /* FEATURE state, not runtime state: the settings page toggles the
         * feature, while smoothing engages only when there is something to
         * smooth.  Reading engaged-now as "выключен" while the page says on
         * is the exact contradiction the PO caught (Bugs/1 16:18 vs 16:19). */
        bool js_feature = ng_cvar_int("cl_network_god_jitter_shield", 0) != 0 ||
                          (s->lease_held &&
                           s->lease_control == NG_CTRL_JITTER_SHIELD &&
                           s->lease_effective > 0);

        card_begin("Jitter Shield", js_feature ? NG_C_ACCENT : NG_C_RULE);
        card_caption_hint(h_jitter_mod());
        card_kv(ru ? "Состояние" : "State", h_jitter_mod(),
                s->jitter_enabled ? NG_C_GOOD : js_feature ? NG_C_TEXT : NG_C_DIM,
                "%s",
                s->jitter_enabled
                    ? (ru ? "включён: сглаживает прямо сейчас" : "on: smoothing right now")
                : js_feature
                    ? (ru ? "включён: ждёт (сглаживать пока нечего)" : "on: waiting (nothing to smooth yet)")
                    : (ru ? "функция отключена" : "the feature is off"));
    }
    card_kv(ru ? "Буфер / дорожек" : "Buffer / lanes", h_jitter_mod(),
            NG_C_TEXT, ru ? "%d мс / %u" : "%d ms / %u",
            s->jitter_buffer_ms, s->jitter_lanes_active);
    card_par(NG_C_DIM, ru ? "Влияет только на показ удалённых игроков."
                          : "Affects remote player presentation only.");
    card_link_button(ru ? "НАСТРОЙКИ..." : "SETTINGS...",
                     "q2prox_network_god_jitter");
    card_end();

    {
        /* The Guardian is enabled by its master cvar or by Automatic mode
         * with its own permission — never by a governor lease (TZ 4.3). */
        bool guard_on = ng_cvar_int("cl_network_god_guardian", 0) != 0 ||
                        (ng_cvar_int("cl_network_god_mode", 0) == 3 &&
                         ng_cvar_int("cl_network_god_auto_guardian", 0) != 0);

        card_begin("Connection Guardian", guard_on ? NG_C_ACCENT : NG_C_RULE);
        card_caption_hint(h_guardian_mod());
        card_kv(ru ? "Состояние" : "State", h_guardian_mod(),
                guard_on ? NG_C_GOOD : NG_C_DIM, "%s",
                guard_on ? (ru ? "включён: следит за соединением"
                               : "on: watching the connection")
                         : (ru ? "функция отключена" : "the feature is off"));
        if (guard_on)
            card_kv(ru ? "Последняя оценка" : "Last assessment",
                    h_guardian_mod(), NG_C_TEXT, "%s",
                    NG_GuardVerdictDisp(s->guardian_verdict, ru));
    }
    card_kv(ru ? "Попыток восстановления" : "Recovery attempts",
            h_guardian_mod(), NG_C_TEXT, "%u",
            s->guardian_attempts);
    card_link_button(ru ? "НАСТРОЙКИ..." : "SETTINGS...",
                     "q2prox_network_god_guardian");
    card_end();

    /* MEASURED host facts (PO 2026-08-02): the local side stops being a
     * guess — link type and speed, the first hop, and how much OTHER
     * traffic this machine moves right now. */
    card_begin(ru ? "ТВОЙ КОМПЬЮТЕР И ДОМАШНЯЯ СЕТЬ" : "YOUR PC AND HOME NETWORK",
               NG_C_ACCENT);
    card_caption_hint(h_hostnet());
    if (!s->host_have_link) {
        card_par(NG_C_DIM, ru
                 ? "Данные о твоём подключении пока не получены (или ОС их не даёт) — советы будут без предположений о твоей стороне."
                 : "No data about your own link yet (or the OS does not expose it) - advice will avoid assumptions about your side.");
    } else {
        const bool physical = s->host_traffic_monitor &&
                              s->host_traffic_physical_carriers;
        card_kv(physical ? (ru ? "Физический носитель" : "Physical carrier")
                         : (ru ? "Тип подключения" : "Link type"),
                h_hostnet(),
                s->host_game_route_virtual && !physical ? NG_C_WARN
                    : s->host_wireless ? NG_C_WARN : NG_C_GOOD,
                "%s",
                s->host_game_route_local && !physical
                    ? (ru ? "локальный сервер" : "local server")
                    : s->host_game_route_virtual && !physical
                    ? (ru ? "виртуальный / VPN" : "virtual / VPN")
                    : s->host_wireless
                        ? (ru ? "Wi-Fi (беспроводное)" : "Wi-Fi (wireless)")
                        : (ru ? "кабель (Ethernet)" : "cable (Ethernet)"));
        if (s->host_link_mbps > 0)
            card_kv(physical ? (ru ? "Скорость носителя" : "Carrier speed")
                             : (ru ? "Скорость линка" : "Link speed"), h_hostnet(),
                    NG_C_TEXT, ru ? "%d Мбит/с" : "%d Mbit/s", s->host_link_mbps);
        if (physical && s->host_traffic_carrier_count > 1)
            card_kv(ru ? "Физических интерфейсов" : "Physical interfaces",
                    h_hostnet(), NG_C_DIM, "%u", s->host_traffic_carrier_count);
        if (s->host_game_route_local && physical)
            card_kv(ru ? "Игровой маршрут" : "Game route", h_hostnet(),
                    NG_C_TEXT, "%s", ru ? "локальный сервер" : "local server");
        else if (s->host_game_route_virtual && physical)
            card_kv(ru ? "Игровой маршрут" : "Game route", h_hostnet(),
                    NG_C_TEXT, "%s", ru ? "виртуальный / VPN" : "virtual / VPN");
    }
    if (s->host_have_gateway)
        card_kv(ru ? "До роутера (первый хоп)" : "To the router (first hop)",
                h_hostnet(),
                s->host_gateway_rtt_ms > 5 ? NG_C_WARN : NG_C_GOOD,
                s->host_gateway_rtt_ms == NG_NO_VALUE
                    ? (ru ? "нет ответа" : "no answer")
                    : (ru ? "%d мс" : "%d ms"),
                s->host_gateway_rtt_ms);
    card_kv(ru ? "Постоянный контроль" : "Continuous monitor", h_hostnet(),
            s->host_traffic_monitor ? NG_C_GOOD : NG_C_DIM, "%s",
            s->host_traffic_monitor ? (ru ? "включён" : "on")
                                    : (ru ? "выключен" : "off"));
    if (s->host_traffic_monitor) {
        bool high = s->host_traffic_state == NG_TRAFFIC_RX ||
                    s->host_traffic_state == NG_TRAFFIC_TX ||
                    s->host_traffic_state == NG_TRAFFIC_BOTH;
        card_kv(ru ? "Уровень нагрузки" : "Traffic load level", h_hostnet(),
                ng_traffic_load_color(s->host_traffic_load), "%s",
                ng_host_traffic_load_text(s->host_traffic_load, ru));
        card_kv(ru ? "Оценка" : "Assessment", h_hostnet(),
                high ? NG_C_BAD : s->host_traffic_state == NG_TRAFFIC_QUIET
                                  ? NG_C_GOOD : NG_C_DIM,
                "%s", ng_host_traffic_state_text(s->host_traffic_state, ru));
        card_kv(ru ? "Пороги: загрузка / отдача" : "Thresholds: receive / transmit",
                h_hostnet(), NG_C_DIM, ru ? "%u / %u КиБ/с" : "%u / %u KiB/s",
                s->host_traffic_rx_threshold / 1024u,
                s->host_traffic_tx_threshold / 1024u);
        if (s->host_have_bytes) {
            card_kv(ru ? "Фоном: загрузка" : "Background receive", h_hostnet(),
                    (s->host_traffic_state == NG_TRAFFIC_RX ||
                     s->host_traffic_state == NG_TRAFFIC_BOTH) ? NG_C_WARN : NG_C_TEXT,
                    ru ? "%u КиБ/с" : "%u KiB/s",
                    s->host_other_rx_bytes_per_sec / 1024u);
            card_kv(ru ? "Фоном: отдача" : "Background transmit", h_hostnet(),
                    (s->host_traffic_state == NG_TRAFFIC_TX ||
                     s->host_traffic_state == NG_TRAFFIC_BOTH) ? NG_C_WARN : NG_C_TEXT,
                    ru ? "%u КиБ/с" : "%u KiB/s",
                    s->host_other_tx_bytes_per_sec / 1024u);
        }
        card_kv(ru ? "Анализ приложений" : "Application analysis", h_hostnet(),
                s->host_source_scan_enabled ? NG_C_GOOD : NG_C_DIM, "%s",
                s->host_source_scan_enabled ? (ru ? "включён" : "on")
                                            : (ru ? "выключен" : "off"));
        if (s->host_source_scan_enabled)
            card_kv(ru ? "Состояние анализа" : "Analysis state", h_hostnet(),
                    s->host_source_status == NG_HOST_SCAN_MATCH ? NG_C_GOOD
                  : s->host_source_status >= NG_HOST_SCAN_UNAVAILABLE ? NG_C_WARN
                  : NG_C_DIM,
                    "%s", ng_host_scan_status_text(s->host_source_status, ru));
        if (high && s->host_source_scanned) {
            char source[128];
            ng_host_source_text(s->host_source_mask, ru, source, sizeof(source));
            card_kv(ru ? "Возможный источник" : "Possible source", h_hostnet(),
                    s->host_source_mask ? NG_C_WARN : NG_C_DIM, "%s", source);
        }
        if (high)
            card_par(NG_C_WARN, ru
                ? "Это устойчивый фон, а не короткий всплеск. Если одновременно выросли пинг, джиттер или потери — поставь найденную загрузку/отдачу на паузу и сравни следующие 20–30 секунд. Клиент ничего не закрывает сам."
                : "This is sustained load, not a short burst. If ping, jitter or loss rose at the same time, pause the identified transfer and compare the next 20-30 seconds. The client never closes anything itself.");
    }
    card_link_button(ru ? "НАСТРОЙКИ КОНТРОЛЯ..." : "MONITOR SETTINGS...",
                     "q2prox_network_god_traffic");
    card_end();

    card_begin(ru ? "ДВИЖЕНИЕ И ПРЕДИКТ — ТОЛЬКО ЧТЕНИЕ"
                  : "MOVEMENT AND PREDICTION - READ-ONLY", NG_C_RULE);
    card_caption_hint(h_movement_ro());
    /* Words, not raw cvar integers: "predict: 0" read as "predicts are off"
     * while the menu showed the weapon-predict master ON — it was actually
     * the ENGINE mode (modern/legacy) of a different cvar (PO, Bugs/1
     * 16:36-16:37). */
    card_kv(ru ? "Ощущение движения" : "Movement feel", h_movement_ro(),
            NG_C_TEXT, "%s",
            s->movement_feel_mode == 1 ? "r1q2-like" : "q2pro");
    card_kv(ru ? "Фиксированный шаг (10 мс)" : "Fixed 10 ms step",
            h_movement_ro(), NG_C_TEXT, "%s",
            s->fixedmove ? (ru ? "включён" : "on") : (ru ? "выключен" : "off"));
    card_kv(ru ? "Движок предикта движения" : "Prediction engine",
            h_movement_ro(), NG_C_TEXT, "%s",
            s->predict_move_mode == 1 ? (ru ? "классический (legacy)" : "legacy")
                                      : (ru ? "современный (modern)" : "modern"));
    card_kv(ru ? "Предикт движения (cl_predict)"
               : "Movement prediction (cl_predict)",
            h_movement_ro(), NG_C_TEXT, "%s",
            s->predict_enabled ? (ru ? "включён" : "on")
                               : (ru ? "выключен" : "off"));
    {
        int wp = ng_cvar_int("cl_predict_weapons_enable", 0);
        int pp = ng_cvar_int("cl_predict_player", 0);

        card_kv(ru ? "Предикт оружия (мастер)" : "Weapon predict (master)",
                h_movement_ro(), NG_C_TEXT, "%s",
                wp ? (ru ? "включён" : "on") : (ru ? "выключен" : "off"));
        card_kv(ru ? "Предикт игрока" : "Player predict",
                h_movement_ro(), NG_C_TEXT, "%s",
                pp == 2 ? (ru ? "включён (отладка)" : "on (debug)")
              : pp     ? (ru ? "включён" : "on")
                       : (ru ? "выключен" : "off"));
    }
    card_par(NG_C_DIM, ru ? "Автоматика никогда их не меняет."
                          : "Automation never changes these.");
    card_link_button(ru ? "НАСТРОЙКИ ПРЕДИКТОВ..." : "PREDICT SETTINGS...",
                     "q2prox_predict");
    card_end();
}

static void ng_build_lab(const network_god_snapshot_t *s)
{
    const bool ru = ng_ru();

    card_begin(ru ? "NETWORK LAB — СИНТЕТИЧЕСКИЕ ПОМЕХИ"
                  : "NETWORK LAB - SYNTHETIC IMPAIRMENT",
               s->lab_armed ? NG_C_SYN : NG_C_ACCENT);
    card_caption_hint(h_card_lab());
    if (s->lab_armed)
        card_par(NG_C_SYN, ru
                 ? "ЛАБОРАТОРИЯ ВКЛЮЧЕНА: все помехи ниже созданы намеренно и помечены как синтетика."
                 : "THE LAB IS ARMED: every impairment below is generated on purpose and marked synthetic.");
    else
        card_par(NG_C_DIM, ru
                 ? "Функция отключена. Запуск — кнопкой «НАСТРОЙКИ ЛАБОРАТОРИИ...» ниже."
                 : "The feature is off. Arm it from the LAB SETTINGS... button below.");
    card_kv(ru ? "Код повторяемости (зерно)" : "Repeat code (seed)",
            h_lab_seed(), NG_C_TEXT, "%u", s->lab_seed_used);
    card_kv(ru ? "Направление" : "Direction", h_lab_cfg(), NG_C_TEXT, "%s",
            s->lab_config.direction == 0 ? (ru ? "исходящие" : "outgoing")
          : s->lab_config.direction == 1 ? (ru ? "входящие" : "incoming")
                                         : (ru ? "оба" : "both"));
    card_kv(ru ? "Задержка" : "Delay", h_lab_cfg(), NG_C_TEXT,
            ru ? "%d мс (+%d мс разброса)" : "%d ms (+%d ms spread)",
            s->lab_config.delay_ms, s->lab_config.jitter_ms);
    if (s->lab_config.loss_model == 0)
        card_kv(ru ? "Потери" : "Loss", h_lab_cfg(), NG_C_TEXT,
                ru ? "%d %% (случайные одиночные)" : "%d %% (independent random)",
                s->lab_config.loss_pct);
    else
        card_kv(ru ? "Потери" : "Loss", h_lab_cfg(), NG_C_TEXT,
                ru ? "%d %% (сериями, в среднем по %d подряд)"
                   : "%d %% (in bursts of ~%d)",
                s->lab_config.loss_pct, s->lab_config.burst_mean);
    card_kv(ru ? "Перестановка" : "Reorder", h_lab_cfg(), NG_C_TEXT,
            ru ? "%d %% (окно %d)" : "%d %% (window %d)",
            s->lab_config.reorder_pct, s->lab_config.reorder_window);
    card_kv(ru ? "Полоса" : "Bandwidth", h_lab_cfg(), NG_C_TEXT, "%d kbps",
            s->lab_config.bandwidth_kbps);
    card_link_button(ru ? "НАСТРОЙКИ ЛАБОРАТОРИИ..." : "LAB SETTINGS...",
                     "q2prox_network_god_lab");
    card_end();

    card_begin(ru ? "СЧЁТЧИКИ" : "COUNTERS", s->lab_armed ? NG_C_SYN : NG_C_ACCENT);
    card_caption_hint(h_lab_counters());
    card_kv(ru ? "Решений / потерь / задержек" : "Decided / dropped / delayed",
            h_lab_counters(), NG_C_TEXT, "%llu / %llu / %llu",
            (unsigned long long)s->lab_decided,
            (unsigned long long)s->lab_dropped,
            (unsigned long long)s->lab_delayed);
    {
        float qf = s->lab_queue_count / 1024.0f;
        dl_text(dlc.x + NG_CARD_PAD, ov.cur_y, NG_C_DIM, false, "%s",
                ru ? "Очередь" : "Queue");
        dl_text(dlc.x + (dlc.w * 2) / 5, ov.cur_y, NG_C_TEXT, false,
                ru ? "%u пакетов / %u байт" : "%u packets / %u bytes",
                s->lab_queue_count, s->lab_queue_bytes);
        dl_bar(dlc.x + NG_CARD_PAD, ov.cur_y + NG_ROW_H, dlc.w - 2 * NG_CARD_PAD,
               4, qf, qf > 0.75f ? NG_C_BAD : NG_C_SYN);
        dl_hint(dlc.x + 2, ov.cur_y - 2, dlc.w - 4, NG_ROW_H + 8, h_lab_counters());
        ov.cur_y += NG_ROW_H + 8;
    }
    if (s->lab_failed_open)
        card_par(NG_C_BAD, ru
                 ? "Переполнение: лаборатория остановлена, трафик идёт напрямую."
                 : "Overflow: the Lab stopped and traffic goes direct.");
    card_end();
}

/* The Help tab is deliberately static prose: no snapshot value may appear in
 * it, so it can never contradict the live tabs it explains. */
static void ng_build_help(void)
{
    const bool ru = ng_ru();
    static const struct { int st; const char *ru_s; const char *en_s; } legend[] = {
        { NG_NODE_IDLE,     "этап сейчас не нужен и ждёт",          "the stage is not needed right now" },
        { NG_NODE_WORKING,  "этап работает прямо сейчас",           "the stage is working right now" },
        { NG_NODE_HEALTHY,  "всё в порядке или проверено",          "fine or verified" },
        { NG_NODE_WARN,     "внимание: деградация или ожидание",    "attention: degradation or waiting" },
        { NG_NODE_CRITICAL, "проблема, провал проверки или откат",  "a problem, failed verification or rollback" },
    };
    int i;

    card_begin(ru ? "ЧТО ЭТО ТАКОЕ" : "WHAT THIS IS", NG_C_ACCENT);
    card_par(NG_C_TEXT, ru
             ? "Бог сети наблюдает за соединением, объясняет проблемы словами и — только с твоего разрешения — чинит их."
             : "Network God watches the connection, explains problems in words and - only with your permission - fixes them.");
    card_par(NG_C_TEXT, ru
             ? "Он никогда не трогает прицел, стрельбу и попадания. Выключен — значит не делает вообще ничего."
             : "It never touches aiming, firing or hit registration. Off means it does nothing at all.");
    card_par(NG_C_DIM, ru
             ? "Подсказка: наведи мышь на любой показатель в любой вкладке — всплывёт подробное объяснение."
             : "Tip: hover any metric on any tab - a detailed explanation pops up.");
    card_end();

    card_begin(ru ? "РЕЖИМЫ" : "MODES", NG_C_ACCENT);
    card_kv(ru ? "Диагностика" : "Diagnosis", NULL, NG_C_TEXT, "%s",
            ru ? "только измеряет и объясняет" : "measures and explains only");
    card_kv(ru ? "С подтверждением" : "Guided", NULL, NG_C_TEXT, "%s",
            ru ? "предлагает и ждёт кнопку «Применить»" : "proposes and waits for Apply");
    card_kv(ru ? "Автоматический" : "Automatic", NULL, NG_C_TEXT, "%s",
            ru ? "меняет только разрешённое, проверяет, откатывает"
               : "changes only what you permitted, verifies, reverts");
    card_end();

    card_begin(ru ? "ЭТАПЫ НА ПОЛОСЕ СОСТОЯНИЯ" : "THE STAGES ON THE STRIP",
               NG_C_ACCENT);
    card_kv(ru ? "СВЯЗЬ" : "LINK", NULL, NG_C_TEXT, "%s",
            ru ? "есть ли соединение и какое оно" : "is there a connection and what is it");
    card_kv(ru ? "НАБЛЮДЕНИЕ" : "OBSERVE", NULL, NG_C_TEXT, "%s",
            ru ? "набор данных перед любым решением" : "gathering data before any decision");
    card_kv(ru ? "ДИАГНОЗ" : "DIAGNOSE", NULL, NG_C_TEXT, "%s",
            ru ? "что именно не так" : "what exactly is wrong");
    card_kv(ru ? "РЕШЕНИЕ" : "PLAN", NULL, NG_C_TEXT, "%s",
            ru ? "есть ли что предложить" : "is there something to propose");
    card_kv(ru ? "ПРИМЕНЕНИЕ" : "APPLY", NULL, NG_C_TEXT, "%s",
            ru ? "изменение вносится" : "a change is being made");
    card_kv(ru ? "ПРОВЕРКА" : "VERIFY", NULL, NG_C_TEXT, "%s",
            ru ? "стало ли лучше" : "did it help");
    card_kv(ru ? "ЗАЩИТА" : "GUARD", NULL, NG_C_TEXT, "%s",
            ru ? "страж соединения" : "the connection guardian");
    card_par(NG_C_DIM, ru
             ? "У здоровой сети активны только СВЯЗЬ, НАБЛЮДЕНИЕ, ДИАГНОЗ и ЗАЩИТА — остальные честно отдыхают."
             : "On a healthy network only LINK, OBSERVE, DIAGNOSE and GUARD are active - the rest honestly rest.");
    card_end();

    card_begin(ru ? "ЦВЕТА И ЗНАЧКИ" : "COLOURS AND GLYPHS", NG_C_ACCENT);
    for (i = 0; i < (int)q_countof(legend); i++) {
        uint32_t c = ng_state_color((ng_node_state_t)legend[i].st, 0);
        /* a real mini-node, not a described one */
        dl_rect(dlc.x + NG_CARD_PAD, ov.cur_y - 1, 12, 12, MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(20, 24, 34, 255)));
        dl_rect(dlc.x + NG_CARD_PAD, ov.cur_y - 1, 12, 1, c);
        dl_rect(dlc.x + NG_CARD_PAD, ov.cur_y + 10, 12, 1, c);
        dl_rect(dlc.x + NG_CARD_PAD, ov.cur_y - 1, 1, 12, c);
        dl_rect(dlc.x + NG_CARD_PAD + 11, ov.cur_y - 1, 1, 12, c);
        dl_text(dlc.x + NG_CARD_PAD + 3, ov.cur_y, c, false, "%s",
                ng_node_glyph((ng_node_state_t)legend[i].st));
        dl_text(dlc.x + NG_CARD_PAD + 22, ov.cur_y, c, false, "%s",
                ru ? legend[i].ru_s : legend[i].en_s);
        ov.cur_y += NG_ROW_H + 2;
    }
    dl_text(dlc.x + NG_CARD_PAD + 3, ov.cur_y, NG_C_SYN, false, "S");
    dl_text(dlc.x + NG_CARD_PAD + 22, ov.cur_y, NG_C_SYN, false, "%s",
            ru ? "фиолетовый — данные созданы Лабораторией, это не настоящая сеть"
               : "purple - the evidence is generated by the Lab, not the real network");
    ov.cur_y += NG_ROW_H;
    card_end();

    card_begin(ru ? "ДВА ПИНГА" : "THE TWO PINGS", NG_C_ACCENT);
    card_kv(ru ? "Реальный" : "Real", h_real_ping(), NG_C_TEXT, "%s",
            ru ? "сколько пакет физически идёт туда и обратно"
               : "how long a packet physically takes there and back");
    card_kv(ru ? "Итоговый" : "Effective", h_eff_ping(), NG_C_TEXT, "%s",
            ru ? "реальный плюс намеренно добавленные задержки"
               : "real plus deliberately added delay");
    card_end();

    card_begin(ru ? "КНОПКИ" : "CONTROLS", NG_C_ACCENT);
    card_par(NG_C_TEXT, ru
             ? "Главное: наведи мышь на любой показатель в любой вкладке — всплывёт подробное объяснение. Отключается в настройках («Подсказки в обзоре»)."
             : "Above all: hover any metric on any tab and a detailed explanation pops up. Toggle it in settings (Overlay hints).");
    card_kv("Tab", NULL, NG_C_TEXT, "%s", ru ? "следующая вкладка" : "next tab");
    card_kv(ru ? "Колесо, PgUp/PgDn" : "Wheel, PgUp/PgDn", NULL, NG_C_TEXT, "%s",
            ru ? "прокрутка" : "scroll");
    card_kv("Ctrl+C", NULL, NG_C_TEXT, "%s",
            ru ? "скопировать полный отчёт" : "copy the full report");
    card_kv("Escape", NULL, NG_C_TEXT, "%s", ru ? "закрыть окно" : "close the window");
    card_par(NG_C_DIM, ru
             ? "Окно можно таскать за заголовок и растягивать за правый нижний угол."
             : "Drag the window by its title, resize by the bottom-right corner.");
    card_end();
}

static void ng_build_lines(const network_god_snapshot_t *s)
{
    ov.nrects = ov.ntexts = ov.nzones = ov.nhints = 0;
    ov.lines = 0;
    ov.cur_y = 4;
    ng_overlay_layout_builds++;

    ng_build_traffic_alert(s);

    if (!s->connected && s->present.mode == NG_MODE_OFF && ov.tab != NG_TAB_HELP) {
        card_begin(NULL, NG_C_ACCENT);
        card_par(NG_C_DIM, ng_ru()
                 ? "Network God выключен. Ручные модули сохраняют свои настройки."
                 : "Network God is off. Manual modules keep their settings.");
        card_end();
        ov.content_h = ov.cur_y;
        return;
    }

    switch (ov.tab) {
    case NG_TAB_SUMMARY:         ng_build_summary(s); break;
    case NG_TAB_TIMELINE:        ng_build_timeline(s); break;
    case NG_TAB_RECOMMENDATIONS: ng_build_recommendations(s); break;
    case NG_TAB_MODULES:         ng_build_modules(s); break;
    case NG_TAB_LAB:             ng_build_lab(s); break;
    case NG_TAB_HELP:            ng_build_help(); break;
    default:                     ng_build_summary(s); break;
    }
    ov.content_h = ov.cur_y;
}

/* ======================================================================
 * overlay lifecycle, input and draw
 * ====================================================================== */

bool CL_NetworkGod_OverlayActive(void)
{
    /* Local-server/single-player silence hides the surface without touching
     * the player's own toggles (PO 2026-08-02). */
    if (CL_NetworkGod_LocalPresentationSilenced())
        return false;
    /* An open MENU takes the screen and the input: the overlay hides under it
     * and returns the moment the menu closes — the cvar-browser convention
     * (PO, Bugs/1 15:xx).  `ov.open` survives underneath, so НАСТРОЙКИ -> Esc
     * lands back in the overlay instead of in a re-grabbed game. */
    if (cls.key_dest & KEY_MENU)
        return false;
    return ov.open;
}

float CL_NetworkGod_OverlayScale(void)
{
    float sc = ng_cvar_float("cl_network_god_overlay_scale", 1.0f);
    sc = Q_clipf(sc, 0.5f, 2.0f);
    return 1.0f / sc;
}

void NG_Overlay_OpenTab(ng_tab_t tab)
{
    if ((unsigned)tab < NG_TAB_COUNT)
        ov.tab = tab;
    ov.open = true;
    ov.built_serial = 0;
    Cvar_SetInteger(NG_Cvar("cl_network_god_overlay"), 1, FROM_CODE);
    /* Re-evaluate the mouse grab NOW.  The grab chain in input.c already
     * yields to an open overlay, but nothing re-runs it by itself: without
     * this call the game keeps the captured cursor until something else (the
     * menu) happens to re-evaluate — which is exactly the "only controllable
     * after opening the menu" defect the PO reported. */
    IN_Activate();
}

void CL_NetworkGod_OverlayToggle(void)
{
    ov.open = !ov.open;
    ov.built_serial = 0;
    Cvar_SetInteger(NG_Cvar("cl_network_god_overlay"), ov.open ? 1 : 0, FROM_CODE);
    /* Opening releases the grab so the cursor appears over the overlay;
     * closing re-grabs immediately if gameplay wants the mouse back. */
    IN_Activate();
}

/* Close the overlay WINDOW outright (cvar follows).  HUD edit mode uses this:
 * its target is the strip on the game screen, and the strip stays hidden for
 * as long as the overlay would become visible again. */
void NG_Overlay_CloseWindow(void)
{
    if (!ov.open)
        return;
    ov.open = false;
    Cvar_SetInteger(NG_Cvar("cl_network_god_overlay"), 0, FROM_CODE);
    IN_Activate();
}

static void ng_overlay_geometry(int hud_w, int hud_h)
{
    int w = ng_cvar_int("cl_network_god_overlay_w", 0);
    int h = ng_cvar_int("cl_network_god_overlay_h", 0);
    int x = ng_cvar_int("cl_network_god_overlay_x", -1);
    int y = ng_cvar_int("cl_network_god_overlay_y", -1);

    /* One-time repair: the first shipped build defaulted to a screen-filling
     * window and SAVED that size, so the bounded default never applied on the
     * PO's machine.  A remembered size within 100px of full screen is that
     * stale takeover, not a size anyone chose with the resize grip. */
    if (w >= hud_w - 100 && h >= hud_h - 100) {
        w = h = 0;
        x = y = -1;
    }

    /* A WINDOW, not a screen takeover. */
    if (w <= 0) w = min(NG_OV_DEF_W, hud_w - 40);
    if (h <= 0) h = min(NG_OV_DEF_H, hud_h - 60);
    w = ng_clamp_int(w, NG_OV_MIN_W, hud_w);
    h = ng_clamp_int(h, NG_OV_MIN_H, hud_h);
    if (x < 0) x = (hud_w - w) / 2;
    if (y < 0) y = (hud_h - h) / 2;
    /* Never off-screen: safe area, pillarbox and a changed resolution all end
     * up here rather than in a separate rule. */
    x = ng_clamp_int(x, 0, hud_w - w);
    y = ng_clamp_int(y, 0, hud_h - h);
    ov.win_x = x; ov.win_y = y; ov.win_w = w; ov.win_h = h;
}

static void ng_overlay_save_geometry(void)
{
    Cvar_SetInteger(NG_Cvar("cl_network_god_overlay_x"), ov.win_x, FROM_CODE);
    Cvar_SetInteger(NG_Cvar("cl_network_god_overlay_y"), ov.win_y, FROM_CODE);
    Cvar_SetInteger(NG_Cvar("cl_network_god_overlay_w"), ov.win_w, FROM_CODE);
    Cvar_SetInteger(NG_Cvar("cl_network_god_overlay_h"), ov.win_h, FROM_CODE);
}

/* Content-area top edge relative to the window, shared by draw and hit-test. */
static int ng_overlay_content_top(void)
{
    return NG_OV_TITLE_H + NG_OV_TAB_H + 2;
}

static int ng_overlay_view_h(void)
{
    int h = ov.win_h - ng_overlay_content_top() - NG_OV_FOOT_H - 2;
    return h > 24 ? h : 24;
}

static int ng_overlay_max_scroll(void)
{
    int m = ov.content_h - ng_overlay_view_h();
    return m > 0 ? m : 0;
}

/* Run one governor action through the ordinary command path.  The overlay
 * decides nothing: `network_god_apply` still validates that the id is the
 * current recommendation, and Undo/Keep still refuse when there is no lease. */
static void ng_overlay_run_action(ng_row_act_t act, uint32_t id)
{
    switch (act) {
    case NG_ACT_APPLY:
        Cbuf_AddText(&cmd_buffer, va("network_god_apply %u\n", id));
        break;
    case NG_ACT_UNDO:
        Cbuf_AddText(&cmd_buffer, "network_god_undo\n");
        break;
    case NG_ACT_KEEP:
        Cbuf_AddText(&cmd_buffer, "network_god_keep\n");
        break;
    default:
        break;
    }
}

/* The keyboard shortcut acts on the button the tab is currently offering, so
 * it cannot address a recommendation that is not on screen. */
static bool ng_overlay_run_first_action(ng_row_act_t act)
{
    int i;

    for (i = 0; i < ov.nzones; i++) {
        if (ov.zone[i].act == act) {
            ng_overlay_run_action(act, ov.zone[i].act_id);
            return true;
        }
    }
    return false;
}

static void ng_overlay_copy_report(void)
{
    extern const vid_driver_t *vid;
    network_god_snapshot_t s;
    char *buf;

    if (!vid || !vid->set_clipboard_data)
        return;
    if (!CL_NetworkGod_GetSnapshot(&s))
        return;
    buf = Z_TagMalloc(NG_REPORT_MAX, TAG_GENERAL);
    ng.c_allocations++;
    NG_Report_BuildText(buf, NG_REPORT_MAX, &s);
    vid->set_clipboard_data(buf);
    Z_Free(buf);
}

void CL_NetworkGod_OverlayMouseEvent(int mx, int my)
{
    ov.mouse_x = mx;
    ov.mouse_y = my;
}

bool CL_NetworkGod_OverlayKeyEvent(int key, bool down)
{
    const float eff = ng_overlay_eff_scale();
    const int mx = ng_win_to_logical(ov.mouse_x, scr_present.x, eff);
    const int my = ng_win_to_logical(ov.mouse_y, scr_present.y, eff);

    if (!ov.open)
        return false;
    if (!down) {
        if (key == K_MOUSE1) {
            if (ov.dragging || ov.resizing)
                ng_overlay_save_geometry();
            ov.dragging = ov.resizing = false;
        }
        return true;
    }

    switch (key) {
    case K_ESCAPE:
        CL_NetworkGod_OverlayToggle();
        return true;
    case K_TAB:
        ov.tab = (ng_tab_t)((ov.tab + 1) % NG_TAB_COUNT);
        ov.scroll = 0;
        ov.built_serial = 0;
        return true;
    case K_MWHEELUP:
    case K_UPARROW:
        ov.scroll -= (key == K_MWHEELUP) ? 3 * NG_ROW_H : NG_ROW_H;
        break;
    case K_MWHEELDOWN:
    case K_DOWNARROW:
        ov.scroll += (key == K_MWHEELDOWN) ? 3 * NG_ROW_H : NG_ROW_H;
        break;
    case K_PGUP:   ov.scroll -= ng_overlay_view_h() - NG_ROW_H; break;
    case K_PGDN:   ov.scroll += ng_overlay_view_h() - NG_ROW_H; break;
    case K_HOME:   ov.scroll = 0; break;
    case K_END:    ov.scroll = ng_overlay_max_scroll(); break;
    case K_MOUSE1: {
#define NG_HIT(r) (mx >= (r).x && mx < (r).x + (r).w && \
                   my >= (r).y && my < (r).y + (r).h)
        /* chrome buttons first — they sit inside the drag/resize zones */
        if (NG_HIT(ov.btn_close)) {
            CL_NetworkGod_OverlayToggle();
            return true;
        }
        if (NG_HIT(ov.btn_settings)) {
            /* The gear opens the ordinary settings page, exactly like the
             * cvar-browser gear: the overlay owns no second settings UI. */
            Cbuf_AddText(&cmd_buffer, "pushmenu q2prox_network_god\n");
            return true;
        }
        if (NG_HIT(ov.btn_servers)) {
            /* Hand the screen and the input focus over: the overlay closes
             * FIRST so the browser's key handler owns the input
             * (PO 2026-08-02). */
            NG_Overlay_CloseWindow();
            Cbuf_AddText(&cmd_buffer, "serverbrowser_open_modern\n");
            return true;
        }
        if (NG_HIT(ov.btn_copy)) {
            Cbuf_AddText(&cmd_buffer, "network_god_report_copy\n");
            return true;
        }
        if (NG_HIT(ov.btn_save)) {
            Cbuf_AddText(&cmd_buffer, "network_god_report_save\n");
            return true;
        }
        if (NG_HIT(ov.grip)) {
            ov.resizing = true;
            return true;
        }
#undef NG_HIT
        /* title-bar drag, tab bar, content buttons */
        if (my >= ov.win_y && my < ov.win_y + NG_OV_TITLE_H) {
            ov.dragging = true;
            ov.drag_dx = mx - ov.win_x;
            ov.drag_dy = my - ov.win_y;
        } else if (my >= ov.win_y + NG_OV_TITLE_H &&
                   my < ov.win_y + NG_OV_TITLE_H + NG_OV_TAB_H) {
            int col = (mx - ov.win_x - NG_OV_PAD) / (NG_OV_TAB_W * CONCHAR_WIDTH);
            if (col >= 0 && col < NG_TAB_COUNT) {
                ov.tab = (ng_tab_t)col;
                ov.scroll = 0;
                ov.built_serial = 0;
            }
        } else if (my >= ov.win_y + ng_overlay_content_top() &&
                   my < ov.win_y + ov.win_h - NG_OV_FOOT_H) {
            int cx = mx - ov.win_x;
            int cy = my - ov.win_y - ng_overlay_content_top() + ov.scroll;
            int i;
            for (i = 0; i < ov.nzones; i++) {
                const ng_zone_t *z = &ov.zone[i];
                if (cx >= z->x && cx < z->x + z->w &&
                    cy >= z->y && cy < z->y + z->h) {
                    if (z->act == NG_ACT_GOTO_ACTION) {
                        ov.focus_guid = z->guid_id;
                        ov.focus_scroll_pending = true;
                        NG_Overlay_OpenTab(NG_TAB_RECOMMENDATIONS);
                    } else if (z->act == NG_ACT_GUIDANCE)
                        CL_NetworkGod_InvokeGuidance(z->guid_id, z->guid_token);
                    else if (z->cmd[0])
                        Cbuf_AddText(&cmd_buffer, z->cmd);
                    else
                        ng_overlay_run_action(z->act, z->act_id);
                    break;
                }
            }
        }
        return true;
    }
    default:
        if (key == 'c' && Key_IsDown(K_CTRL)) {
            ng_overlay_copy_report();
            return true;
        }
        /* Governor shortcuts, only where the buttons themselves are. */
        if (ov.tab == NG_TAB_RECOMMENDATIONS && !Key_IsDown(K_CTRL)) {
            if (key == 'a' || key == 'A') {
                ng_overlay_run_first_action(NG_ACT_APPLY);
                return true;
            }
            if (key == 'u' || key == 'U') {
                ng_overlay_run_first_action(NG_ACT_UNDO);
                return true;
            }
            if (key == 'k' || key == 'K') {
                ng_overlay_run_first_action(NG_ACT_KEEP);
                return true;
            }
        }
        return true;    /* the overlay owns the keyboard while it is open */
    }

    if (ov.scroll > ng_overlay_max_scroll())
        ov.scroll = ng_overlay_max_scroll();
    if (ov.scroll < 0)
        ov.scroll = 0;
    return true;
}

void CL_NetworkGod_OverlayDraw(int hud_w, int hud_h, qhandle_t font)
{
    network_god_snapshot_t s;
    const bool ru = ng_ru();
    const float eff = ng_overlay_eff_scale();
    const int lmx = ng_win_to_logical(ov.mouse_x, scr_present.x, eff);
    const int lmy = ng_win_to_logical(ov.mouse_y, scr_present.y, eff);
    float alpha;
    uint32_t accent, bar_c, line_c;
    int x, i;

    /* Not merely `ov.open`: under an open menu OverlayActive is false, the
     * draw skips, and the menu is the only thing on screen. */
    if (!CL_NetworkGod_OverlayActive())
        return;

    CL_NetworkGod_GetSnapshot(&s);
    ng_overlay_geometry(hud_w, hud_h);

    if (ov.dragging || ov.resizing) {
        if (ov.dragging) {
            ov.win_x = ng_clamp_int(lmx - ov.drag_dx, 0, hud_w - ov.win_w);
            ov.win_y = ng_clamp_int(lmy - ov.drag_dy, 0, hud_h - ov.win_h);
        } else {
            ov.win_w = ng_clamp_int(lmx - ov.win_x, NG_OV_MIN_W, hud_w - ov.win_x);
            ov.win_h = ng_clamp_int(lmy - ov.win_y, NG_OV_MIN_H, hud_h - ov.win_y);
        }
    }

    /* Rebuild only when the model, the tab or the width actually changed:
     * scrolling and dragging must never rebuild the network model. */
    if (ov.built_serial != s.publish_serial || ov.built_tab != ov.tab ||
        ov.built_w != ov.win_w || ov.built_palette != MenuColors_ColorRevision()) {
        ov.focus_y = -1;
        ng_build_lines(&s);
        ov.built_serial = s.publish_serial;
        ov.built_tab = ov.tab;
        ov.built_w = ov.win_w;
        ov.built_palette = MenuColors_ColorRevision();
        /* One-shot scroll to the routed card; the highlight survives a list
         * rebuild because it keys on the SEMANTIC id, not on a row index. */
        if (ov.focus_scroll_pending && ov.focus_y >= 0) {
            ov.scroll = ov.focus_y > 40 ? ov.focus_y - 40 : 0;
            ov.focus_scroll_pending = false;
        }
    }
    if (ov.scroll > ng_overlay_max_scroll())
        ov.scroll = ng_overlay_max_scroll();
    if (ov.scroll < 0)
        ov.scroll = 0;

    alpha = Q_clipf(ng_cvar_float("cl_network_god_overlay_alpha", 0.92f), 0.2f, 1.0f);
    accent = ng_alpha(s.synthetic ? NG_C_SYN : NG_C_ACCENT, alpha);
    bar_c = ng_alpha(MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(26, 32, 45, 253)), alpha);
    line_c = ng_alpha(MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(52, 66, 90, 255)), alpha);

    /* window body + chrome bars */
    ng_fill(ov.win_x, ov.win_y, ov.win_w, ov.win_h,
            ng_alpha(MenuColors_Get(MENU_COLOR_WINDOW_PANEL, MakeColor(13, 16, 24, 250)), alpha));
    ng_fill(ov.win_x, ov.win_y, ov.win_w, NG_OV_TITLE_H, bar_c);
    ng_fill(ov.win_x, ov.win_y + ov.win_h - NG_OV_FOOT_H, ov.win_w,
            NG_OV_FOOT_H, bar_c);
    ng_fill(ov.win_x, ov.win_y, ov.win_w, 2, accent);
    ng_fill(ov.win_x, ov.win_y + NG_OV_TITLE_H + NG_OV_TAB_H, ov.win_w, 1, line_c);
    ng_fill(ov.win_x, ov.win_y + ov.win_h - NG_OV_FOOT_H, ov.win_w, 1, line_c);
    ng_fill(ov.win_x, ov.win_y + ov.win_h - 1, ov.win_w, 1, line_c);
    ng_fill(ov.win_x, ov.win_y, 1, ov.win_h, line_c);
    ng_fill(ov.win_x + ov.win_w - 1, ov.win_y, 1, ov.win_h, line_c);

    x = ov.win_x + NG_OV_PAD;

    /* ── content: the cached display list, clipped and scrolled ────────── */
    {
        clipRect_t clip = {
            .left   = ov.win_x + 1,
            .right  = ov.win_x + ov.win_w - 1,
            .top    = ov.win_y + ng_overlay_content_top(),
            .bottom = ov.win_y + ov.win_h - NG_OV_FOOT_H,
        };
        int ox = ov.win_x;
        int oy = ov.win_y + ng_overlay_content_top() - ov.scroll;
        int view_top = ov.scroll - 24;
        int view_bot = ov.scroll + ng_overlay_view_h() + 24;

        R_SetClipRect(&clip);
        for (i = 0; i < ov.nrects; i++) {
            const ng_dlr_t *r = &ov.rect[i];
            if (r->y + r->h < view_top || r->y > view_bot)
                continue;
            ng_fill(ox + r->x, oy + r->y, r->w, r->h, ng_alpha(r->c, alpha));
        }
        for (i = 0; i < ov.ntexts; i++) {
            const ng_dlt_t *t = &ov.text[i];
            if (t->y + NG_ROW_H < view_top || t->y > view_bot)
                continue;
            R_SetColor(ng_alpha(t->c, alpha));
            ng_draw_text(ox + t->x, oy + t->y, 0, NG_OV_LINE_CHARS, t->t, font);
            if (t->bold)    /* pseudo-bold: one-pixel double strike */
                ng_draw_text(ox + t->x + 1, oy + t->y, 0, NG_OV_LINE_CHARS,
                             t->t, font);
        }
        /* interactive buttons on top, with a live hover state */
        for (i = 0; i < ov.nzones; i++) {
            const ng_zone_t *z = &ov.zone[i];
            int zx = ox + z->x, zy = oy + z->y;
            bool hover;
            uint32_t bfill, bedge;

            if (z->y + z->h < view_top || z->y > view_bot)
                continue;
            hover = lmx >= zx && lmx < zx + z->w &&
                    lmy >= zy && lmy < zy + z->h &&
                    lmy >= clip.top && lmy < clip.bottom;
            bfill = ng_alpha(hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(36, 92, 66, 255))
                                   : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(28, 62, 48, 255)), alpha);
            bedge = ng_alpha(hover ? MenuColors_Get(MENU_COLOR_WINDOW_SUCCESS, MakeColor(150, 240, 185, 255))
                                   : MenuColors_Get(MENU_COLOR_WINDOW_SUCCESS, MakeColor(84, 168, 122, 255)), alpha);
            ng_fill(zx, zy, z->w, z->h, bfill);
            ng_fill(zx, zy, z->w, 1, bedge);
            ng_fill(zx, zy + z->h - 1, z->w, 1, bedge);
            ng_fill(zx, zy, 1, z->h, bedge);
            ng_fill(zx + z->w - 1, zy, 1, z->h, bedge);
            R_SetColor(ng_alpha(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(214, 248, 226, 255)), alpha));
            ng_draw_text(zx + 11, zy + (z->h - CONCHAR_HEIGHT) / 2, 0,
                         NG_OV_LINE_CHARS, z->caption, font);
        }
        R_SetClipRect(NULL);
    }

    /* ── hover tooltip: the explanation UNDER the cursor ───────────────
     *
     * Default on (cl_network_god_overlay_hints): a metric the player cannot
     * decode is worth nothing, so every row carries a detailed localized hint
     * (the menu-hint convention, floated at the pointer). */
    if (ng_cvar_int("cl_network_god_overlay_hints", 1) &&
        lmy >= ov.win_y + ng_overlay_content_top() &&
        lmy < ov.win_y + ov.win_h - NG_OV_FOOT_H &&
        lmx >= ov.win_x && lmx < ov.win_x + ov.win_w &&
        !ov.dragging && !ov.resizing) {
        const int cx = lmx - ov.win_x;
        const int cy = lmy - ov.win_y - ng_overlay_content_top() + ov.scroll;
        const char *hint = NULL;

        for (i = 0; i < ov.nhints; i++) {
            const ng_hint_t *hh = &ov.hint[i];
            if (cx >= hh->x && cx < hh->x + hh->w &&
                cy >= hh->y && cy < hh->y + hh->h) {
                hint = hh->text;
                break;
            }
        }
        if (hint) {
            /* measure: wrap to ~44 chars, count rows */
            const int wrap_px = 44 * CONCHAR_WIDTH;
            int tw = dl_tw(hint), th;
            int bw, bh, bx, by;
            if (tw > wrap_px)
                tw = wrap_px;
            {
                /* rows = ceil(chars / 44) is close enough for the box; the
                 * paragraph renderer below wraps at word boundaries. */
                int chars = ng_utf8_chars(hint);
                int rows_n = (chars + 43) / 44;
                th = rows_n * (NG_ROW_H - 2);
            }
            bw = tw + 16;
            bh = th + 12;
            bx = lmx + 14;
            by = lmy + 16;
            if (bx + bw > hud_w - 4) bx = hud_w - 4 - bw;
            if (by + bh > hud_h - 4) by = lmy - bh - 6;
            if (bx < 2) bx = 2;
            if (by < 2) by = 2;

            ng_fill(bx, by, bw, bh, ng_alpha(MenuColors_Get(MENU_COLOR_WINDOW_PANEL, MakeColor(10, 13, 20, 252)), 1.0f));
            ng_fill(bx, by, bw, 1, accent);
            ng_fill(bx, by + bh - 1, bw, 1, line_c);
            ng_fill(bx, by, 1, bh, line_c);
            ng_fill(bx + bw - 1, by, 1, bh, line_c);
            {
                /* draw the wrapped hint immediately (not via the display
                 * list — the tooltip follows the cursor every frame) */
                const char *src = hint;
                int ty2 = by + 6;
                while (*src) {
                    const char *pch = src;
                    const char *last_space = NULL;
                    int chars = 0;
                    char row[NG_DL_TEXT_B];
                    size_t n;
                    while (*pch && chars < 44) {
                        if (*pch == ' ')
                            last_space = pch;
                        pch++;
                        while (((unsigned char)*pch & 0xC0) == 0x80)
                            pch++;
                        chars++;
                    }
                    if (*pch && last_space && last_space > src)
                        pch = last_space;
                    n = (size_t)(pch - src);
                    if (n > sizeof(row) - 1) {
                        n = sizeof(row) - 1;
                        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80)
                            n--;
                    }
                    memcpy(row, src, n);
                    row[n] = '\0';
                    R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(226, 232, 242, 255)));
                    ng_draw_text(bx + 8, ty2, 0, 44, row, font);
                    ty2 += NG_ROW_H - 2;
                    src = pch;
                    while (*src == ' ')
                        src++;
                }
            }
        }
    }

    /* ── scrollbar ────────────────────────────────────────────────────── */
    if (ov.content_h > ng_overlay_view_h()) {
        int track_y = ov.win_y + ng_overlay_content_top() + 2;
        int track_h = ng_overlay_view_h() - 4;
        int knob_h = track_h * ng_overlay_view_h() / ov.content_h;
        int denom = ng_overlay_max_scroll();
        int knob_y;
        if (knob_h < 12) knob_h = 12;
        knob_y = track_y + (denom ? (track_h - knob_h) * ov.scroll / denom : 0);
        ng_fill(ov.win_x + ov.win_w - 6, track_y, 3, track_h,
                ng_alpha(MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(30, 36, 50, 255)), alpha));
        ng_fill(ov.win_x + ov.win_w - 6, knob_y, 3, knob_h, accent);
    }

    /* ── title bar: name + status left, [settings] [X] right ──────────── */
    {
        const char *set_cap = ru ? "НАСТРОЙКИ" : "SETTINGS";
        const char *title = ru ? "Q2PRO-X Бог сети" : "Q2PRO-X NETWORK GOD";
        int set_w = dl_tw(set_cap) + 14;
        int btn_h = NG_OV_TITLE_H - 6;
        int ty = ov.win_y + (NG_OV_TITLE_H - CONCHAR_HEIGHT) / 2;
        bool hov_set, hov_close;

        ov.btn_close.w = btn_h + 8;
        ov.btn_close.h = btn_h;
        ov.btn_close.x = ov.win_x + ov.win_w - NG_OV_PAD - ov.btn_close.w;
        ov.btn_close.y = ov.win_y + 3;
        ov.btn_settings.w = set_w;
        ov.btn_settings.h = btn_h;
        ov.btn_settings.x = ov.btn_close.x - 6 - set_w;
        ov.btn_settings.y = ov.win_y + 3;
        hov_set = lmx >= ov.btn_settings.x && lmx < ov.btn_settings.x + set_w &&
                  lmy >= ov.btn_settings.y && lmy < ov.btn_settings.y + btn_h;
        hov_close = lmx >= ov.btn_close.x && lmx < ov.btn_close.x + ov.btn_close.w &&
                    lmy >= ov.btn_close.y && lmy < ov.btn_close.y + btn_h;

        R_SetColor(ng_alpha(NG_C_TEXT, alpha));
        ng_draw_text(x, ty, 0, 40, title, font);
        ng_draw_text(x + 1, ty, 0, 40, title, font);
        {
            int sx = x + dl_tw(title) + 16;
            uint32_t hc = (s.health == NG_HEALTH_EXCELLENT || s.health == NG_HEALTH_GOOD)
                        ? NG_C_GOOD : (s.health == NG_HEALTH_NO_DATA ? NG_C_DIM
                        : (s.health == NG_HEALTH_POOR ? NG_C_BAD : NG_C_WARN));
            R_SetColor(ng_alpha(s.synthetic ? NG_C_SYN : hc, alpha));
            ng_draw_text(sx, ty, 0, 30, ng_health_label(s.health), font);
            R_SetColor(ng_alpha(NG_C_DIM, alpha));
            ng_draw_text(sx + dl_tw(ng_health_label(s.health)) + 14, ty, 0, 30,
                         ng_mode_label(s.present.mode), font);
        }

        ng_fill(ov.btn_settings.x, ov.btn_settings.y, set_w, btn_h,
                ng_alpha(hov_set ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(48, 66, 92, 255))
                                 : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(36, 50, 70, 255)), alpha));
        ng_fill(ov.btn_settings.x, ov.btn_settings.y, set_w, 1,
                ng_alpha(MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(90, 130, 170, 255)), alpha));
        R_SetColor(ng_alpha(hov_set ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(235, 244, 255, 255)) : NG_C_TEXT, alpha));
        ng_draw_text(ov.btn_settings.x + 7, ty, 0, 12, set_cap, font);

        ng_fill(ov.btn_close.x, ov.btn_close.y, ov.btn_close.w, btn_h,
                ng_alpha(hov_close ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(150, 58, 64, 255))
                                   : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(84, 44, 50, 255)), alpha));
        R_SetColor(ng_alpha(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(248, 214, 214, 255)), alpha));
        ng_draw_text(ov.btn_close.x + (ov.btn_close.w - CONCHAR_WIDTH) / 2, ty,
                     0, 1, "X", font);
    }

    /* ── tab bar ──────────────────────────────────────────────────────── */
    {
        static const char *const en[NG_TAB_COUNT] = {
            "Summary", "Timeline", "Advice", "Modules", "Lab", "Help"
        };
        static const char *const rus[NG_TAB_COUNT] = {
            "Сводка", "События", "Что делать", "Модули", "Лаб.", "Справка"
        };
        int tab_y = ov.win_y + NG_OV_TITLE_H;
        int ty = tab_y + (NG_OV_TAB_H - CONCHAR_HEIGHT) / 2;

        for (i = 0; i < NG_TAB_COUNT; i++) {
            int tx = x + i * NG_OV_TAB_W * CONCHAR_WIDTH;
            int tw = (NG_OV_TAB_W - 1) * CONCHAR_WIDTH;
            bool cur = (i == (int)ov.tab);
            bool hov = lmy >= tab_y && lmy < tab_y + NG_OV_TAB_H &&
                       lmx >= tx - 3 && lmx < tx + tw + 1;
            if (cur || hov)
                ng_fill(tx - 3, tab_y + 1, tw + 4, NG_OV_TAB_H - 1,
                        ng_alpha(cur ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(34, 46, 66, 255))
                                     : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(24, 32, 46, 255)), alpha));
            if (cur)
                ng_fill(tx - 3, tab_y + NG_OV_TAB_H - 2, tw + 4, 2, accent);
            R_SetColor(ng_alpha(cur ? NG_C_TEXT : NG_C_DIM, alpha));
            ng_draw_text(tx, ty, 0, NG_OV_TAB_W - 1, ru ? rus[i] : en[i], font);
            if (cur)
                ng_draw_text(tx + 1, ty, 0, NG_OV_TAB_W - 1, ru ? rus[i] : en[i], font);
        }
    }

    /* ── footer: hint left, [copy] [save] buttons + resize grip right ─── */
    {
        int fy = ov.win_y + ov.win_h - NG_OV_FOOT_H;
        int ty = fy + (NG_OV_FOOT_H - CONCHAR_HEIGHT) / 2;
        const char *cap_copy = ru ? "КОПИРОВАТЬ" : "COPY";
        const char *cap_save = ru ? "СОХРАНИТЬ" : "SAVE";
        const char *cap_srv  = ru ? "СЕРВЕРЫ" : "SERVERS";
        int copy_w = dl_tw(cap_copy) + 14;
        int save_w = dl_tw(cap_save) + 14;
        int srv_w  = dl_tw(cap_srv) + 14;
        int btn_h = NG_OV_FOOT_H - 6;
        bool hov_c, hov_s, hov_v;

        ov.grip.w = ov.grip.h = NG_OV_GRIP;
        ov.grip.x = ov.win_x + ov.win_w - NG_OV_GRIP;
        ov.grip.y = ov.win_y + ov.win_h - NG_OV_GRIP;
        ov.btn_save.w = save_w;    ov.btn_save.h = btn_h;
        ov.btn_save.x = ov.grip.x - 8 - save_w;
        ov.btn_save.y = fy + 3;
        ov.btn_copy.w = copy_w;    ov.btn_copy.h = btn_h;
        ov.btn_copy.x = ov.btn_save.x - 6 - copy_w;
        ov.btn_copy.y = fy + 3;
        ov.btn_servers.w = srv_w;  ov.btn_servers.h = btn_h;
        ov.btn_servers.x = ov.btn_copy.x - 6 - srv_w;
        ov.btn_servers.y = fy + 3;
        hov_c = lmx >= ov.btn_copy.x && lmx < ov.btn_copy.x + copy_w &&
                lmy >= ov.btn_copy.y && lmy < ov.btn_copy.y + btn_h;
        hov_s = lmx >= ov.btn_save.x && lmx < ov.btn_save.x + save_w &&
                lmy >= ov.btn_save.y && lmy < ov.btn_save.y + btn_h;
        hov_v = lmx >= ov.btn_servers.x && lmx < ov.btn_servers.x + srv_w &&
                lmy >= ov.btn_servers.y && lmy < ov.btn_servers.y + btn_h;

        R_SetColor(ng_alpha(NG_C_DIM, alpha));
        ng_draw_text(x, ty, 0, (ov.btn_servers.x - x - 8) / CONCHAR_WIDTH,
                     ov.tab == NG_TAB_RECOMMENDATIONS
                     ? (ru ? "A применить | U вернуть | K сохранить | Esc закрыть"
                           : "A apply | U undo | K keep | Esc close")
                     : (ru ? "Tab вкладки | колесо прокрутка | Ctrl+C копировать | Esc закрыть"
                           : "Tab switch | wheel scroll | Ctrl+C copy | Esc close"),
                     font);

        ng_fill(ov.btn_servers.x, ov.btn_servers.y, srv_w, btn_h,
                ng_alpha(hov_v ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(48, 66, 92, 255))
                               : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(36, 50, 70, 255)), alpha));
        R_SetColor(ng_alpha(hov_v ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(235, 244, 255, 255)) : NG_C_TEXT, alpha));
        ng_draw_text(ov.btn_servers.x + 7, ty, 0, 12, cap_srv, font);

        ng_fill(ov.btn_copy.x, ov.btn_copy.y, copy_w, btn_h,
                ng_alpha(hov_c ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(48, 66, 92, 255))
                               : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(36, 50, 70, 255)), alpha));
        R_SetColor(ng_alpha(hov_c ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(235, 244, 255, 255)) : NG_C_TEXT, alpha));
        ng_draw_text(ov.btn_copy.x + 7, ty, 0, 12, cap_copy, font);

        ng_fill(ov.btn_save.x, ov.btn_save.y, save_w, btn_h,
                ng_alpha(hov_s ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(48, 66, 92, 255))
                               : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(36, 50, 70, 255)), alpha));
        R_SetColor(ng_alpha(hov_s ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(235, 244, 255, 255)) : NG_C_TEXT, alpha));
        ng_draw_text(ov.btn_save.x + 7, ty, 0, 12, cap_save, font);

        /* the grip is three diagonal steps — a visible, discoverable handle */
        for (i = 0; i < 3; i++)
            ng_fill(ov.grip.x + 3 + i * 3, ov.grip.y + NG_OV_GRIP - 3 - i * 3,
                    NG_OV_GRIP - 5 - i * 3, 2,
                    ng_alpha(NG_C_ACCENT, alpha * 0.8f));
    }

    R_SetColor(U32_WHITE);
}

/* ======================================================================
 * Status Strip and text HUD
 * ====================================================================== */

bool CL_NetworkGod_HudActive(void)
{
    int mode = ng_cvar_int("cl_network_god_hud", 0);
    network_god_snapshot_t s;
    ng_hud_visibility_input_t in;
    bool have;
    bool visible;
    unsigned i;

    /* The compact indication and the detailed overlay are complementary.
     * Keep both visible so the player can compare the live seven-node state
     * with the explanation and measurements in the overlay.  Ordinary menus
     * follow the same rule: they never change the strip's active state. */
    if (CL_NetworkGod_LocalPresentationSilenced()) {
        ov.hud_rect_valid = false;
        return false;
    }
    if (mode <= 0) {
        ov.hud_rect_valid = false;
        return false;                   /* no layout, no draw, one branch */
    }
    if (cls.state < ca_active && !CL_NetworkGod_DemoPlaybackNow()) {
        ov.hud_rect_valid = false;
        return false;
    }

    /* Off has no completed checks to hide. Keep the explicit static OFF
     * state visible exactly as before. */
    if (CL_NetworkGod_Mode() == NG_MODE_OFF)
        return true;

    memset(&in, 0, sizeof(in));
    have = CL_NetworkGod_GetSnapshot(&s);
    in.now = (uint32_t)cls.realtime;
    in.timeout_ms = (uint32_t)ng_clamp_int(
        ng_cvar_int("cl_network_god_hud_auto_hide_sec", 5), 1, 60) * 1000u;
    in.reveal_serial = ov.hud_reveal_serial;
    in.auto_hide = ng_cvar_int("cl_network_god_hud_auto_hide", 1) != 0;
    in.force_visible = ov.open || ov.hud_edit;
    in.checks_complete = have && s.connected &&
        s.baseline_progress_permille >= 1000u && !s.local_rebaseline_active;
    /* NO_DATA/temporary snapshot absence is collection state, not a network
     * fault.  Treating it as a problem made every periodic rescan reopen a
     * healthy auto-hidden strip for one or more frames. */
    in.problem = have &&
        (s.health == NG_HEALTH_UNSTABLE || s.health == NG_HEALTH_POOR);

    if (have) {
        for (i = 0; i < NG_NODE_COUNT; i++) {
            ng_node_state_t state = s.present.node[i].state;
            if (state == NG_NODE_WORKING)
                in.checks_complete = false;
            else if (state == NG_NODE_WARN || state == NG_NODE_CRITICAL)
                in.problem = true;
        }
        if (s.host_traffic_monitor &&
            s.host_traffic_load == NG_TRAFFIC_LOAD_UNKNOWN)
            in.checks_complete = false;
        if (s.host_traffic_load == NG_TRAFFIC_LOAD_YELLOW ||
            s.host_traffic_load == NG_TRAFFIC_LOAD_ORANGE ||
            s.host_traffic_load == NG_TRAFFIC_LOAD_RED)
            in.problem = true;
    }

    visible = ng_hud_visibility_tick(&ov.hud_visibility, &in);
    if (!visible)
        ov.hud_rect_valid = false;
    return visible;
}

void NG_Overlay_HudReveal(void)
{
    ov.hud_reveal_serial++;
    if (!ov.hud_reveal_serial)
        ov.hud_reveal_serial = 1;
    ov.hud_rect_valid = false;
}

float CL_NetworkGod_HudScale(void)
{
    float s = Q_clipf(ng_cvar_float("cl_network_god_hud_scale", 1.0f), 0.5f, 2.0f);
    return 1.0f / s;
}

bool CL_NetworkGod_HudEditActive(void)
{
    return ov.hud_edit;
}

void CL_NetworkGod_HudEditToggle(void)
{
    ov.hud_edit = !ov.hud_edit;
    ov.hud_dragging = false;    /* leaving edit mode can never leave a drag on */
    IN_Activate();              /* same rule as the other HUD edit modes:
                                 * entering releases the grab, leaving re-grabs */
}

bool CL_NetworkGod_HudKeyEvent(int key, bool down)
{
    if (!ov.hud_edit)
        return false;
    if (!down) {
        if (key == K_MOUSE1)
            ov.hud_dragging = false;
        return true;
    }
    switch (key) {
    case K_ESCAPE:
    case K_ENTER:
    case K_KP_ENTER:
        ov.hud_edit = false;
        ov.hud_dragging = false;
        IN_Activate();          /* leaving edit mode re-grabs for gameplay */
        return true;
    case K_MOUSE1:
        /* A drag moves the widget BY the cursor delta from where it started,
         * so the widget does not jump to the cursor and the offset stays
         * relative to the configured anchor. */
        ov.hud_dragging = true;
        ov.hud_drag_mx = ov.mouse_x;
        ov.hud_drag_my = ov.mouse_y;
        ov.hud_drag_ox = ng_cvar_int("cl_network_god_hud_x", 0);
        ov.hud_drag_oy = ng_cvar_int("cl_network_god_hud_y", 0);
        return true;
    default:
        return true;                    /* edit mode owns the keyboard */
    }
}

void CL_NetworkGod_HudMouseEvent(int mx, int my)
{
    ov.mouse_x = mx;
    ov.mouse_y = my;
    if (ov.hud_edit && ov.hud_dragging) {
        /* Window pixels -> HUD pixels for the delta only: the offset is stored
         * in the same space the anchor origin is computed in. */
        const float eff = ng_hud_eff_scale();
        const int dx = (int)((mx - ov.hud_drag_mx) * eff + (mx >= ov.hud_drag_mx ? 0.5f : -0.5f));
        const int dy = (int)((my - ov.hud_drag_my) * eff + (my >= ov.hud_drag_my ? 0.5f : -0.5f));
        Cvar_SetInteger(NG_Cvar("cl_network_god_hud_x"), ov.hud_drag_ox + dx, FROM_CODE);
        Cvar_SetInteger(NG_Cvar("cl_network_god_hud_y"), ov.hud_drag_oy + dy, FROM_CODE);
    }
}

bool CL_NetworkGod_HudContainsWindowPoint(int mx, int my)
{
    /* Both sides in RAW WINDOW pixels: the rectangle was converted once, by
     * the draw that produced it. */
    if (!ov.hud_rect_valid || ov.hud_win_w <= 0 || ov.hud_win_h <= 0)
        return false;
    return mx >= ov.hud_win_x && mx < ov.hud_win_x + ov.hud_win_w &&
           my >= ov.hud_win_y && my < ov.hud_win_y + ov.hud_win_h;
}

bool CL_NetworkGod_HudHandleClick(void)
{
    /* KEY_GAME has no free UI cursor.  ov.mouse_x/y are merely the last raw
     * coordinates the platform reported before it grabbed the mouse, so using
     * them for a HUD hit-test turns an ordinary attack click into an
     * intermittent full-screen overlay open.  Only an explicit UI cursor
     * context may activate the strip; menu/chat keep their own input. */
    if (cls.key_dest == KEY_GAME)
        return false;
    if (cls.key_dest & (KEY_MENU | KEY_MESSAGE))
        return false;
    if (!CL_NetworkGod_HudActive())
        return false;
    if (!CL_NetworkGod_HudContainsWindowPoint(ov.mouse_x, ov.mouse_y))
        return false;
    /* Activating the HUD routes by the PRIMARY semantic result (TZ 6.7):
     * synthetic -> Lab, recovery -> Modules, an actionable/blocked/in-flight
     * result -> the Action Center card, anything else -> Summary. */
    {
        network_god_snapshot_t s;
        ng_tab_t tab = NG_TAB_SUMMARY;

        if (CL_NetworkGod_GetSnapshot(&s) && s.guidance.primary >= 0 &&
            s.guidance.primary < s.guidance.count) {
            const ng_guid_item_t *g = &s.guidance.item[s.guidance.primary];
            switch (g->id) {
            case NG_GUID_LAB_ACTIVE:
                tab = NG_TAB_LAB;
                break;
            case NG_GUID_GUARDIAN:
                tab = NG_TAB_MODULES;
                break;
            default:
                if (g->state == NG_GS_CAN_APPLY ||
                    g->state == NG_GS_BLOCKED ||
                    g->state == NG_GS_MANUAL_CHECK ||
                    g->state == NG_GS_WAITING_CONFIRMATION ||
                    g->state == NG_GS_SETTLING ||
                    g->state == NG_GS_VERIFYING ||
                    g->state == NG_GS_STABLE) {
                    ov.focus_guid = g->id;
                    ov.focus_scroll_pending = true;
                    tab = NG_TAB_RECOMMENDATIONS;
                }
                break;
            }
        }
        NG_Overlay_OpenTab(tab);
    }
    return true;
}

void NG_Overlay_PrintState(void)
{
    network_god_snapshot_t s;
    bool have = CL_NetworkGod_GetSnapshot(&s);
    unsigned i;

    Com_Printf("  hud: view=%d active=%d anchor=%d orient=%d text=%d palette=%d "
               "motion=%d scale=%.2f alpha=%.2f edit=%d drag=%d labels=%d "
               "auto_hide=%d timeout=%ds hidden=%d\n",
               ng_cvar_int("cl_network_god_hud", 0),
               CL_NetworkGod_HudActive() ? 1 : 0,
               ng_cvar_int("cl_network_god_hud_anchor", 8),
               ng_cvar_int("cl_network_god_hud_orientation", 0),
               ng_cvar_int("cl_network_god_hud_text_detail", 0),
               ng_cvar_int("cl_network_god_hud_palette", 0),
               ng_cvar_int("cl_network_god_hud_motion", 2),
               ng_cvar_float("cl_network_god_hud_scale", 1.0f),
               ng_cvar_float("cl_network_god_hud_alpha", 0.90f),
               ov.hud_edit ? 1 : 0, ov.hud_dragging ? 1 : 0,
               ng_cvar_int("cl_network_god_hud_labels", 1),
               ng_cvar_int("cl_network_god_hud_auto_hide", 1),
               ng_clamp_int(ng_cvar_int("cl_network_god_hud_auto_hide_sec", 5),
                            1, 60),
               ov.hud_visibility.hidden ? 1 : 0);
    /* Both spaces, because a layout defect in this widget has always been a
     * space mismatch rather than a wrong number in one of them. */
    Com_Printf("  hud rect: hud=%d,%d %dx%d win=%d,%d %dx%d valid=%d "
               "offset=%d,%d\n",
               ov.hud_drawn_x, ov.hud_drawn_y, ov.hud_drawn_w, ov.hud_drawn_h,
               ov.hud_win_x, ov.hud_win_y, ov.hud_win_w, ov.hud_win_h,
               ov.hud_rect_valid ? 1 : 0,
               ng_cvar_int("cl_network_god_hud_x", 0),
               ng_cvar_int("cl_network_god_hud_y", 0));
    Com_Printf("  overlay: open=%d tab=%d lines=%d scroll=%d rect=%d,%d %dx%d "
               "alpha=%.2f scale=%.2f\n",
               ov.open ? 1 : 0, (int)ov.tab, ov.lines, ov.scroll,
               ov.win_x, ov.win_y, ov.win_w, ov.win_h,
               ng_cvar_float("cl_network_god_overlay_alpha", 0.92f),
               ng_cvar_float("cl_network_god_overlay_scale", 1.0f));
    if (!have) {
        Com_Printf("  nodes: no published snapshot\n");
        return;
    }
    Com_Printf("  traffic gauge: load=%s monitor=%d rx=%u/%u tx=%u/%u B/s\n",
               ng_traffic_load_name(s.host_traffic_load),
               s.host_traffic_monitor ? 1 : 0,
               s.host_other_rx_bytes_per_sec, s.host_traffic_rx_threshold,
               s.host_other_tx_bytes_per_sec, s.host_traffic_tx_threshold);
    for (i = 0; i < NG_NODE_COUNT; i++) {
        const ng_node_view_t *v = &s.present.node[i];
        Com_Printf("  node %u %-11s state=%d glyph=%s progress=%s%d "
                   "synthetic=%d\n",
                   i, ng_node_label((ng_node_t)i), (int)v->state,
                   ng_node_glyph(v->state),
                   v->has_progress ? "" : "none:", v->progress_permille,
                   v->synthetic ? 1 : 0);
    }
}

/* Nine anchors, 0..8: top-left .. bottom-right. */
static void ng_hud_anchor_origin(int hud_w, int hud_h, int w, int h,
                                 int *out_x, int *out_y)
{
    int anchor = ng_clamp_int(ng_cvar_int("cl_network_god_hud_anchor", 8), 0, 8);
    int ox = ng_cvar_int("cl_network_god_hud_x", 0);
    int oy = ng_cvar_int("cl_network_god_hud_y", 0);
    int col = anchor % 3, row = anchor / 3;
    int x, y;

    x = (col == 0) ? 4 : (col == 1) ? (hud_w - w) / 2 : hud_w - w - 4;
    y = (row == 0) ? 4 : (row == 1) ? (hud_h - h) / 2 : hud_h - h - 4;
    /* The offset is a delta FROM the anchor, which is why a drag stores the
     * cursor delta rather than an absolute position: an absolute position
     * would fight the anchor it belongs to and stick to one screen edge. */
    x += ox;
    y += oy;
    /* Safe area: the widget never leaves the viewport, whatever the aspect
     * ratio, resolution or UI scale is. */
    *out_x = ng_clamp_int(x, 0, hud_w - w > 0 ? hud_w - w : 0);
    *out_y = ng_clamp_int(y, 0, hud_h - h > 0 ? hud_h - h : 0);
}

static void ng_draw_node(int x, int y, int size, ng_node_state_t st,
                         const ng_node_view_t *v, int palette, float alpha,
                         int motion, qhandle_t font)
{
    uint32_t col = ng_alpha(ng_state_color(st, palette), alpha);
    const char *glyph = ng_node_glyph(st);
    int inner = size - 4;

    if (motion > 0 && st == NG_NODE_WORKING) {
        /* Presentation-only pulse: a slow breathe on WALL TIME, never a
         * per-frame increment.  The old `pulse += 0.12 per draw` strobed at
         * the frame rate — at 300+ fps the OBSERVE node flickered like a
         * defect during map start (PO report, 2026-08-01).  Integer modulo of
         * the same clock every consumer uses keeps the phase continuous, the
         * amplitude is shallow so even the dim phase stays clearly visible,
         * and Reduced motion breathes slower still. */
        const unsigned period = (motion == 2) ? 2400u : 3600u;
        float ph = (float)(cls.realtime % period) / (float)period;
        float pulse = 0.86f + 0.14f * sinf(ph * 2.0f * (float)M_PI);
        col = ng_alpha(ng_state_color(st, palette), alpha * pulse);
    }

    /* ring */
    ng_fill(x, y, size, 1, col);
    ng_fill(x, y + size - 1, size, 1, col);
    ng_fill(x, y, 1, size, col);
    ng_fill(x + size - 1, y, 1, size, col);

    /* bounded progress only when the denominator is real */
    if (v->has_progress && inner > 2) {
        int filled = inner * ng_clamp_int(v->progress_permille, 0, 1000) / 1000;
        ng_fill(x + 2, y + size - 3, filled, 2, col);
    }

    /* the glyph is what carries the meaning when colour cannot */
    R_SetColor(col);
    ng_draw_text(x + size / 2 - CONCHAR_WIDTH / 2, y + size / 2 - CONCHAR_HEIGHT / 2,
                 0, 1, glyph, font);
    if (v->synthetic) {
        R_SetColor(ng_alpha(NG_C_SYN, alpha));
        ng_draw_text(x + size - 3, y - 2, 0, 1, "S", font);
    }
}

static void ng_draw_traffic_node(int x, int y, int size,
                                 ng_traffic_load_t load, float alpha,
                                 qhandle_t font)
{
    uint32_t col = ng_alpha(ng_traffic_load_color(load), alpha);
    const char *glyph;

    switch (load) {
    case NG_TRAFFIC_LOAD_GREEN:  glyph = "+"; break;
    case NG_TRAFFIC_LOAD_YELLOW: glyph = "!"; break;
    case NG_TRAFFIC_LOAD_ORANGE: glyph = "^"; break;
    case NG_TRAFFIC_LOAD_RED:    glyph = "x"; break;
    default:                     glyph = "-"; break;
    }
    ng_fill(x, y, size, 1, col);
    ng_fill(x, y + size - 1, size, 1, col);
    ng_fill(x, y, 1, size, col);
    ng_fill(x + size - 1, y, 1, size, col);
    R_SetColor(col);
    ng_draw_text(x + size / 2 - CONCHAR_WIDTH / 2,
                 y + size / 2 - CONCHAR_HEIGHT / 2,
                 0, 1, glyph, font);
}

#define NG_HUD_TEXT_COLS          5
#define NG_HUD_TEXT_ROWS          2
#define NG_HUD_CELL_BYTES        64
#define NG_HUD_TEXT_ROW_GAP       2
#define NG_HUD_TEXT_CELL_GAP      2
#define NG_HUD_TEXT_PAD           4
#define NG_HUD_TEXT_ROW_HEIGHT   (CONCHAR_HEIGHT + 6)

typedef struct {
    char cell[NG_HUD_TEXT_ROWS][NG_HUD_TEXT_COLS][NG_HUD_CELL_BYTES];
    int rows;
} ng_hud_text_grid_t;

/* Compact HUMAN names only.  Raw cvar names are useful in the diagnostic
 * overlay, but they make the small HUD column jump by dozens of pixels. */
static const char *ng_hud_control_label(ng_control_t c, bool ru)
{
    switch (c) {
    case NG_CTRL_LAGHAX_ADAPTIVE:       return "LagHax";
    case NG_CTRL_PACKETDUP:             return ru ? "дубли" : "dups";
    case NG_CTRL_JITTER_SHIELD:         return ru ? "джиттер" : "jitter";
    case NG_CTRL_AUTOPORT_NEXT_CONNECT: return ru ? "порт" : "port";
    case NG_CTRL_GUARDIAN:              return ru ? "защита" : "guard";
    case NG_CTRL_RATE:                  return "rate";
    case NG_CTRL_UPDATERATE:            return "updaterate";
    case NG_CTRL_MAXPACKETS:            return "maxpackets";
    case NG_CTRL_BATCHCMDS:             return "batchcmds";
    case NG_CTRL_INSTANTPACKET:         return "instant";
    case NG_CTRL_FIXEDMOVE:             return "fixedmove";
    case NG_CTRL_MOVEMENT_FEEL:         return ru ? "движение" : "movement";
    case NG_CTRL_PREDICT_MODE:          return ru ? "предикт" : "predict";
    case NG_CTRL_PING_ADAPT:            return ru ? "пинг" : "ping";
    case NG_CTRL_AUTOPORT_FULL_SCAN:    return ru ? "скан портов" : "port scan";
    case NG_CTRL_NONE:
    case NG_CTRL_COUNT:                 return ru ? "нет" : "none";
    }
    return ru ? "нет" : "none";
}

static void ng_hud_text_cells(const network_god_snapshot_t *s, bool detailed,
                              ng_hud_text_grid_t *grid)
{
    const bool ru = ng_ru();
    char a[32], b[32];

    memset(grid, 0, sizeof(*grid));
    grid->rows = detailed ? 2 : 1;

    if (s->present.mode == NG_MODE_OFF) {
        Q_strlcpy(grid->cell[0][0], ru ? "БОГ СЕТИ" : "NET GOD", NG_HUD_CELL_BYTES);
        Q_strlcpy(grid->cell[0][1], ru ? "РЕЖИМ: ВЫКЛ" : "MODE: OFF", NG_HUD_CELL_BYTES);
        Q_strlcpy(grid->cell[0][2], ru ? "ПИНГ: нет" : "PING: none", NG_HUD_CELL_BYTES);
        Q_strlcpy(grid->cell[0][3], ru ? "ЗАМЕР: нет" : "SAMPLE: none", NG_HUD_CELL_BYTES);
        Q_strlcpy(grid->cell[0][4], ru ? "ДАННЫЕ: нет" : "DATA: none", NG_HUD_CELL_BYTES);
        if (detailed) {
            Q_strlcpy(grid->cell[1][0], ru ? "УВЕР.: нет" : "CONF.: none", NG_HUD_CELL_BYTES);
            Q_strlcpy(grid->cell[1][1], ru ? "УПР.: выкл" : "GOV.: off", NG_HUD_CELL_BYTES);
            Q_strlcpy(grid->cell[1][2], ru ? "ЗАМЕНА: нет" : "OVERRIDE: none", NG_HUD_CELL_BYTES);
            Q_strlcpy(grid->cell[1][3], ru ? "БУФЕР: нет" : "BUFFER: none", NG_HUD_CELL_BYTES);
            Q_strlcpy(grid->cell[1][4], ru ? "СТАТУС: выкл" : "STATUS: off", NG_HUD_CELL_BYTES);
        }
        return;
    }

    if (s->local_rebaseline_active) {
        Q_strlcpy(grid->cell[0][0], ru ? "БОГ СЕТИ" : "NET GOD", NG_HUD_CELL_BYTES);
        Q_strlcpy(grid->cell[0][1], ru ? "НОВЫЙ ЗАМЕР" : "RE-MEASURING", NG_HUD_CELL_BYTES);
        Q_snprintf(grid->cell[0][2], NG_HUD_CELL_BYTES, ru ? "ГОТОВО: %u%%" : "READY: %u%%",
                   s->baseline_progress_permille / 10u);
        Q_strlcpy(grid->cell[0][3], ru ? "СТАРЫЕ ДАННЫЕ" : "OLD DATA", NG_HUD_CELL_BYTES);
        Q_strlcpy(grid->cell[0][4], ru ? "СБРОШЕНЫ" : "DISCARDED", NG_HUD_CELL_BYTES);
        if (detailed) {
            Q_strlcpy(grid->cell[1][0], ru ? "ПРИЧИНА" : "REASON", NG_HUD_CELL_BYTES);
            Q_strlcpy(grid->cell[1][1], s->local_rebaseline_causes[0]
                       ? s->local_rebaseline_causes : "net_restart",
                       NG_HUD_CELL_BYTES);
            Q_strlcpy(grid->cell[1][2], ru ? "ЗАМЕР: заново" : "SAMPLE: reset",
                       NG_HUD_CELL_BYTES);
            Q_strlcpy(grid->cell[1][3], ru ? "СЕТЬ: наблюдение" : "NET: observing",
                       NG_HUD_CELL_BYTES);
            Q_strlcpy(grid->cell[1][4], ru ? "СТАТУС: ждём" : "STATUS: wait",
                       NG_HUD_CELL_BYTES);
        }
        return;
    }

    Q_snprintf(grid->cell[0][0], NG_HUD_CELL_BYTES, "%s: %s",
               ru ? "БОГ" : "GOD", ng_mode_label(s->present.mode));
    Q_snprintf(grid->cell[0][1], NG_HUD_CELL_BYTES, "%s: %s",
               ru ? "СЕТЬ" : "NET", ng_health_label(s->health));
    Q_snprintf(grid->cell[0][2], NG_HUD_CELL_BYTES, "%s: %s > %s %s",
               ru ? "ПИНГ" : "PING",
               ng_val(s->real.have_median ? s->real.median_ms : NG_NO_VALUE,
                      a, sizeof(a)),
               ng_val(s->effective.have_median ? s->effective.median_ms : NG_NO_VALUE,
                      b, sizeof(b)),
               ru ? "мс" : "ms");
    Q_snprintf(grid->cell[0][3], NG_HUD_CELL_BYTES, ru ? "ЗАМЕР: %u%%" : "SAMPLE: %u%%",
               s->baseline_progress_permille / 10u);
    Q_snprintf(grid->cell[0][4], NG_HUD_CELL_BYTES, "%s: %s",
               ru ? "ДАННЫЕ" : "DATA",
               s->synthetic ? (ru ? "СИНТЕТИКА" : "SYNTHETIC")
                            : (ru ? "РЕАЛЬНЫЕ" : "REAL"));

    if (detailed) {
        const char *status = ru ? "СТАТУС: спокойно" : "STATUS: quiet";
        char status_buf[NG_HUD_CELL_BYTES];

        if (s->guidance.primary >= 0 && s->guidance.primary < s->guidance.count) {
            const ng_guid_item_t *g = &s->guidance.item[s->guidance.primary];
            switch (g->state) {
            case NG_GS_CAN_APPLY:
            case NG_GS_WAITING_CONFIRMATION:
                status = ru ? "ДЕЙСТВИЕ: готово" : "ACTION: ready";
                break;
            case NG_GS_SETTLING:
            case NG_GS_VERIFYING:
                Q_snprintf(status_buf, sizeof(status_buf),
                           ru ? "ПРОВЕРКА: %d с" : "VERIFY: %d s",
                           g->args[0] > 0 ? g->args[0] / 1000 : 0);
                status = status_buf;
                break;
            case NG_GS_WAIT:
                status = ru ? "СТАТУС: ждём" : "STATUS: wait";
                break;
            case NG_GS_ROLLED_BACK:
            case NG_GS_ROLLING_BACK:
                status = ru ? "СТАТУС: откат" : "STATUS: rollback";
                break;
            default:
                break;
            }
        }

        Q_snprintf(grid->cell[1][0], NG_HUD_CELL_BYTES, "%s: %s",
                   ru ? "УВЕР." : "CONF.", ng_conf_label(s->health_confidence));
        Q_snprintf(grid->cell[1][1], NG_HUD_CELL_BYTES, "%s: %s",
                   ru ? "УПР." : "GOV.", ng_gov_state_strip(s->gov_state));
        Q_snprintf(grid->cell[1][2], NG_HUD_CELL_BYTES, "%s: %s",
                   ru ? "ЗАМЕНА" : "OVERRIDE",
                   s->lease_held ? ng_hud_control_label(s->lease_control, ru)
                                 : (ru ? "нет" : "none"));
        Q_snprintf(grid->cell[1][3], NG_HUD_CELL_BYTES,
                   ru ? "БУФЕР: %d мс" : "BUFFER: %d ms",
                   s->jitter_presentation_ms);
        Q_strlcpy(grid->cell[1][4], status, NG_HUD_CELL_BYTES);
    }
}

static int ng_hud_status_grid_width(int hud_w)
{
    static const int chars[NG_HUD_TEXT_COLS] = { 18, 18, 24, 16, 18 };
    int w = (NG_HUD_TEXT_COLS - 1) * NG_HUD_TEXT_CELL_GAP;
    int col;

    for (col = 0; col < NG_HUD_TEXT_COLS; col++)
        w += chars[col] * CONCHAR_WIDTH + 2 * NG_HUD_TEXT_PAD;
    return min(w, max(0, hud_w - 8));
}

static void ng_hud_draw_status_grid(int x, int y, int w,
                                    const ng_hud_text_grid_t *grid,
                                    float alpha, bool synthetic,
                                    qhandle_t font)
{
    static const int weight[NG_HUD_TEXT_COLS] = { 18, 18, 24, 16, 18 };
    int col_x[NG_HUD_TEXT_COLS];
    int col_w[NG_HUD_TEXT_COLS];
    int usable = max(0, w - (NG_HUD_TEXT_COLS - 1) * NG_HUD_TEXT_CELL_GAP);
    int weight_total = 0;
    int cursor = x;
    int assigned = 0;
    int row, col;

    for (col = 0; col < NG_HUD_TEXT_COLS; col++)
        weight_total += weight[col];
    for (col = 0; col < NG_HUD_TEXT_COLS; col++) {
        int cw = (col == NG_HUD_TEXT_COLS - 1)
               ? usable - assigned : usable * weight[col] / weight_total;
        col_x[col] = cursor;
        col_w[col] = max(0, cw);
        assigned += cw;
        cursor += cw + NG_HUD_TEXT_CELL_GAP;
    }

    for (row = 0; row < grid->rows; row++) {
        int cy = y + row * (NG_HUD_TEXT_ROW_HEIGHT + NG_HUD_TEXT_ROW_GAP);
        uint32_t bg = row == 0 ? MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(24, 32, 46, 215))
                               : MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(17, 22, 32, 205));
        uint32_t fg = row == 0 ? (synthetic ? NG_C_SYN : NG_C_TEXT) : NG_C_DIM;

        for (col = 0; col < NG_HUD_TEXT_COLS; col++) {
            int max_chars = (col_w[col] - 2 * NG_HUD_TEXT_PAD) / CONCHAR_WIDTH;
            ng_fill(col_x[col], cy, col_w[col], NG_HUD_TEXT_ROW_HEIGHT,
                    ng_alpha(bg, alpha));
            ng_fill(col_x[col], cy, col_w[col], 1,
                    ng_alpha(col == 0 ? NG_C_ACCENT : NG_C_RULE, alpha));
            R_SetColor(ng_alpha(col == 0 ? NG_C_ACCENT : fg, alpha));
            ng_draw_text(col_x[col] + NG_HUD_TEXT_PAD,
                         cy + (NG_HUD_TEXT_ROW_HEIGHT - CONCHAR_HEIGHT) / 2,
                         0, max_chars, grid->cell[row][col], font);
        }
    }
}

/* Short per-stage captions for the strip.  The full names are too wide to sit
 * under a node; these stay recognisable at six characters. */
static const char *ng_node_short_label(ng_node_t n)
{
    static const char *const en[NG_NODE_COUNT] = {
        "LINK", "OBSRV", "DIAG", "PLAN", "APPLY", "VERIFY", "GUARD"
    };
    static const char *const ru[NG_NODE_COUNT] = {
        "СВЯЗЬ", "НАБЛ", "ДИАГ", "ПЛАН", "ПРИМ", "ПРОВ", "ЗАЩИТА"
    };
    if ((unsigned)n >= NG_NODE_COUNT)
        return "?";
    return ng_ru() ? ru[n] : en[n];
}

#define NG_HUD_LABEL_CHARS  6
#define NG_HUD_TRAFFIC_LABEL_CHARS  7

void CL_NetworkGod_HudDraw(int hud_w, int hud_h, qhandle_t font)
{
    network_god_snapshot_t s;
    int view = ng_cvar_int("cl_network_god_hud", 0);
    int palette = ng_clamp_int(ng_cvar_int("cl_network_god_hud_palette", 0), 0, 2);
    int motion = ng_clamp_int(ng_cvar_int("cl_network_god_hud_motion", 2), 0, 2);
    bool vertical = ng_cvar_int("cl_network_god_hud_orientation", 0) != 0;
    bool detailed = ng_cvar_int("cl_network_god_hud_text_detail", 0) != 0;
    bool labels = ng_cvar_int("cl_network_god_hud_labels", 1) != 0;
    float alpha = Q_clipf(ng_cvar_float("cl_network_god_hud_alpha", 0.90f), 0.2f, 1.0f);
    ng_hud_text_grid_t text_grid;
    int node = CONCHAR_HEIGHT + 6;
    int gap = 6;
    int traffic_gap = 14;
    int label_w = NG_HUD_LABEL_CHARS * CONCHAR_WIDTH;
    int traffic_label_w = NG_HUD_TRAFFIC_LABEL_CHARS * CONCHAR_WIDTH;
    /* With captions on, a horizontal cell must be wide enough for its caption
     * and a vertical strip gains a caption column to the right of the nodes. */
    int cell = (labels && !vertical) ? max(node, label_w) : node;
    int traffic_cell = (labels && !vertical) ? max(node, traffic_label_w) : node;
    int stage_w, stage_h;
    int strip_w, strip_h, text_w, text_h, w, h, x, y, strip_x;
    int i;

    if (view <= 0) {
        ov.hud_rect_valid = false;      /* no draw, no clickable ghost */
        return;                         /* zero layout, zero draw */
    }

    CL_NetworkGod_GetSnapshot(&s);

    ng_hud_text_cells(&s, detailed, &text_grid);

    if (vertical) {
        stage_w = node + (labels ? 4 + label_w : 0);
        stage_h = NG_NODE_COUNT * node + (NG_NODE_COUNT - 1) * gap;
        strip_w = max(stage_w, node + (labels ? 4 + traffic_label_w : 0));
        strip_h = stage_h + traffic_gap + node;
    } else {
        stage_w = NG_NODE_COUNT * cell + (NG_NODE_COUNT - 1) * gap;
        stage_h = node + (labels ? 2 + CONCHAR_HEIGHT : 0);
        strip_w = stage_w + traffic_gap + traffic_cell;
        strip_h = node + (labels ? 2 + CONCHAR_HEIGHT : 0);
    }
    text_w = ng_hud_status_grid_width(hud_w);
    text_h = text_grid.rows * NG_HUD_TEXT_ROW_HEIGHT
           + (text_grid.rows - 1) * NG_HUD_TEXT_ROW_GAP;

    w = 0; h = 0;
    if (view == 1 || view == 3) { w = max(w, strip_w); h += strip_h; }
    if (view == 2 || view == 3) { w = max(w, text_w);  h += text_h + ((view == 3) ? 2 : 0); }
    if (w <= 0 || h <= 0) {
        ov.hud_rect_valid = false;
        return;
    }

    ng_hud_anchor_origin(hud_w, hud_h, w, h, &x, &y);
    strip_x = x + (w - strip_w) / 2;
    ov.hud_drawn_x = x; ov.hud_drawn_y = y;
    ov.hud_drawn_w = w; ov.hud_drawn_h = h;
    {
        const float eff = ng_hud_eff_scale();
        ov.hud_win_x = ng_logical_to_win(x, scr_present.x, eff);
        ov.hud_win_y = ng_logical_to_win(y, scr_present.y, eff);
        ov.hud_win_w = (int)(w / eff + 0.5f);
        ov.hud_win_h = (int)(h / eff + 0.5f);
        ov.hud_rect_valid = true;
        AH_PickWindow(AH_NETWORK,(vrect_t){ov.hud_win_x,ov.hud_win_y,ov.hud_win_w,ov.hud_win_h});
    }

    if (ov.hud_edit)
        ng_fill(x - 2, y - 2, w + 4, h + 4,
                ng_alpha(MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(60, 90, 140, 200)), alpha));

    if (view == 1 || view == 3) {
        for (i = 0; i < NG_NODE_COUNT; i++) {
            const ng_node_view_t *v = &s.present.node[i];
            /* the node square sits centred inside its (possibly wider) cell */
            int cx = vertical ? strip_x : strip_x + i * (cell + gap);
            int nx = vertical ? strip_x : cx + (cell - node) / 2;
            int ny = vertical ? y + i * (node + gap) : y;
            /* connector — from the previous node square to this one, so the
             * chain reads as one cycle whatever the cell width is */
            if (i) {
                uint32_t link = ng_alpha(ng_state_color(NG_NODE_IDLE, palette), alpha);
                if (vertical) {
                    ng_fill(nx + node / 2, ny - gap, 1, gap, link);
                } else {
                    int prev_end = strip_x + (i - 1) * (cell + gap)
                                 + (cell - node) / 2 + node;
                    ng_fill(prev_end, ny + node / 2, nx - prev_end, 1, link);
                }
            }
            ng_draw_node(nx, ny, node, v->state, v, palette, alpha, motion, font);
            /* the caption carries the stage NAME in the stage's state colour,
             * so the glyph is no longer the only thing to decode */
            if (labels) {
                const char *cap = ng_node_short_label((ng_node_t)i);
                R_SetColor(ng_alpha(ng_state_color(v->state, palette), alpha));
                if (vertical) {
                    ng_draw_text(strip_x + node + 4,
                                 ny + (node - CONCHAR_HEIGHT) / 2,
                                 0, NG_HUD_LABEL_CHARS, cap, font);
                } else {
                    int cw = ng_utf8_chars(cap) * CONCHAR_WIDTH;
                    ng_draw_text(cx + (cell - cw) / 2, ny + node + 2,
                                 0, NG_HUD_LABEL_CHARS, cap, font);
                }
            }
        }
        {
            const char *cap = ng_ru() ? "ТРАФ" : "TRAFFIC";
            int cx = vertical ? strip_x : strip_x + stage_w + traffic_gap;
            int nx = vertical ? strip_x : cx + (traffic_cell - node) / 2;
            int ny = vertical ? y + stage_h + traffic_gap : y;
            uint32_t col = ng_alpha(ng_traffic_load_color(s.host_traffic_load),
                                    alpha);

            ng_draw_traffic_node(nx, ny, node, s.host_traffic_load, alpha, font);
            if (labels) {
                R_SetColor(col);
                if (vertical) {
                    ng_draw_text(strip_x + node + 4,
                                 ny + (node - CONCHAR_HEIGHT) / 2,
                                 0, NG_HUD_TRAFFIC_LABEL_CHARS, cap, font);
                } else {
                    int cw = ng_utf8_chars(cap) * CONCHAR_WIDTH;
                    ng_draw_text(cx + (traffic_cell - cw) / 2, ny + node + 2,
                                 0, NG_HUD_TRAFFIC_LABEL_CHARS, cap, font);
                }
            }
        }
        y += strip_h + ((view == 3) ? 2 : 0);
    }

    if (view == 2 || view == 3) {
        int text_x = x + (w - text_w) / 2;
        ng_hud_draw_status_grid(text_x, y, text_w, &text_grid,
                                alpha, s.synthetic, font);
    }

    R_SetColor(U32_WHITE);
}
