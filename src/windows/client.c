/*
Copyright (C) 1997-2001 Id Software, Inc.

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

#include "client.h"
#include "common/cmd.h"
#include "system_keys.h"
#include "cursor_clip.h"
#include "hdr_codecs/encode.h"
/* mouse_input.h calls Windows through these; only mouse_lifecycle_fixture
 * swaps them, so its wiring checks never reach the user's real settings. */
static BOOL (WINAPI *win_mouse_os_SystemParametersInfo)(UINT, UINT, PVOID, UINT) = SystemParametersInfo;
static BOOL (WINAPI *win_mouse_os_SetCursorPos)(int, int) = SetCursorPos;
static BOOL (WINAPI *win_mouse_os_GetCursorPos)(LPPOINT) = GetCursorPos;
static BOOL (WINAPI *win_mouse_os_GetClipCursor)(LPRECT) = GetClipCursor;
static HMONITOR (WINAPI *win_mouse_os_MonitorFromPoint)(POINT, DWORD) = MonitorFromPoint;
#define WIN_MOUSE_OS(fn) win_mouse_os_##fn
#include "mouse_input.h"
#include "../client/network_god.h"
#include "../client/avfx_surface_drawing.h"
#include "../client/avfx_surface_volumes.h"
#include "../client/modhelp.h"
#include "../client/mod_ui.h"
#include "../client/serverbrowser.h"
#include "../client/cvar_browser.h"
#include "../client/demo_browser.h"
#include "../client/game_stats_overlay.h"
#include "../client/online_music.h"
#include "../client/demo_player_overlay.h"
#include "../client/scr_oled.h"
#include "../client/laghax.h"
#include "../client/opentdm_team_hud.h"
#include "../client/perf_budget_hud.h"
#include "../client/console_translate_overlay.h"
#include <hidusage.h>

win_state_t     win;

static cvar_t   *vid_flip_on_switch;
static cvar_t   *vid_hwgamma;
static cvar_t   *vid_desktop_fullscreen;
static cvar_t   *vid_desktop_fullscreen_margin;
static cvar_t   *vid_desktop_fullscreen_margin_debug;   /* session-only split */
static cvar_t   *vid_activation_debug;                  /* session-only */
cvar_t          *vid_desktop_fullscreen_fit;     // Q2PRO-X: 0 = fill, 1 = aspect (pillarbox)
// Q2PRO-X user-friendly mode pickers (drive vid_fullscreen index from cvars).
static cvar_t   *vid_resolution;       // string, e.g. "1024x768" or "desktop"
static cvar_t   *vid_refresh;          // string, e.g. "240" or "max"
static cvar_t   *vid_resolution_list;  // CVAR_ROM, populated from monitor modes
static cvar_t   *vid_refresh_list;     // CVAR_ROM, populated from monitor modes
// Part B: two user-facing display mode controls.
// vid_windowed (0/1): windowed mode on/off.
// vid_fullscreen_type ("desktop"/"exclusive"): which fullscreen mode to use.
// Alt+Enter toggles vid_windowed. Both drive legacy transport cvars.
static cvar_t   *vid_windowed;
static cvar_t   *vid_fullscreen_type;
static cvar_t   *win_noalttab;
static cvar_t   *win_disablewinkey;
static cvar_t *win_system_keys[9];
static unsigned win_system_key_mask;
static bool win_hook_install_failed;
static bool win_hook_down[256], win_hook_blocked[256];
static const char *const win_system_key_names[] = {
    "win_block_windows_key", "win_block_alt_tab", "win_block_alt_esc",
    "win_block_alt_f4", "win_block_alt_enter", "win_block_alt_space",
    "win_block_ctrl_esc", "win_block_ctrl_shift_esc", "win_block_printscreen"
};
static cvar_t   *win_noresize;
static cvar_t   *win_notitle;
static cvar_t   *win_alwaysontop;
static cvar_t   *win_noborder;

/* Monotonic lifetime counters. WglHdrTransition snapshots them at request and
 * completion; no per-event logging or allocation occurs on the hot path. */
static win_hdr_event_counts_t win_hdr_event_counts;

static void     Win_ClipCursor(void);
static win_cursor_clip_t win_cursor_clip;
/* Outside `win`: Win_Shutdown clears that, and an unpaid restoration of the
 * user's Windows acceleration must survive a video restart. */
static win_mouse_accel_t  win_mouse_accel;
static win_mouse_legacy_t win_mouse_legacy;
static void     Win_MouseAccelService(void);
static void     MouseInfo_f(void);
static void     MouseLifecycleFixture_f(void);
static void     Win_ApplyCursorVisibility(void);    // follow-up 1 forward decl
static void     Win_ApplyVidPicker(const char *modelist_str);    // forward decl, defined below

#define SHADER_HEARTBEAT_CLASS_W L"Q2PROXShaderCompileHeartbeat"

typedef struct {
    HANDLE thread;
    HANDLE stop_event;
    HANDLE ready_event;
    char   label[192];
    char   note[192];
    ULONGLONG start_tick;
    int    x, y;
    int    width, height;
} shader_heartbeat_t;

static shader_heartbeat_t shader_heartbeat;

static bool shader_heartbeat_prepare_layout_(void)
{
    RECT rc;
    POINT origin = { 0, 0 };

    if (!win.wnd || !GetClientRect(win.wnd, &rc)
     || !ClientToScreen(win.wnd, &origin))
        return false;
    UINT dpi = win.GetDpiForWindow
        ? win.GetDpiForWindow(win.wnd) : USER_DEFAULT_SCREEN_DPI;
    int client_w = rc.right - rc.left;
    int client_h = rc.bottom - rc.top;
    shader_heartbeat.width = MulDiv(600, (int)dpi, USER_DEFAULT_SCREEN_DPI);
    shader_heartbeat.height = MulDiv(80, (int)dpi, USER_DEFAULT_SCREEN_DPI);
    shader_heartbeat.x = origin.x + (client_w - shader_heartbeat.width) / 2;
    shader_heartbeat.y = origin.y + client_h - shader_heartbeat.height
                       - max(client_h / 18, 28);
    return true;
}

static void shader_heartbeat_draw_(HWND wnd, HFONT font,
                                   const wchar_t *label,
                                   int width, int height)
{
    HDC dc = GetDC(wnd);
    if (!dc)
        return;

    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bitmap = CreateCompatibleBitmap(dc, width, height);
    HGDIOBJ old_bitmap = mem && bitmap ? SelectObject(mem, bitmap) : NULL;
    if (mem && bitmap) {
        RECT full = { 0, 0, width, height };
        HBRUSH bg = CreateSolidBrush(RGB(8, 12, 16));
        FillRect(mem, &full, bg);
        DeleteObject(bg);

        SetBkMode(mem, TRANSPARENT);
        SetTextColor(mem, RGB(215, 230, 240));
        HGDIOBJ old_font = font ? SelectObject(mem, font) : NULL;

        /* The elapsed clock is drawn HERE, on the heartbeat's own thread: the
         * step that owns this window blocks inside the driver for minutes, so
         * a number stamped by the caller would freeze at the value it had when
         * the step started.  A moving clock is the difference between "this is
         * working" and "this is hung" (PO, 2026-08-04). */
        wchar_t line[256];
        ULONGLONG el = shader_heartbeat.start_tick
            ? (GetTickCount64() - shader_heartbeat.start_tick) / 1000 : 0;
        _snwprintf(line, q_countof(line), L"%ls  —  %llu:%02llu",
                   label, (unsigned long long)(el / 60),
                   (unsigned long long)(el % 60));
        line[q_countof(line) - 1] = 0;

        RECT text_rc = { 12, 4, width - 12, height - 30 };
        DrawTextW(mem, line, -1, &text_rc,
                  DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);

        if (shader_heartbeat.note[0]) {
            wchar_t note[192] = { 0 };
            MultiByteToWideChar(CP_UTF8, 0, shader_heartbeat.note, -1,
                                note, q_countof(note));
            note[q_countof(note) - 1] = 0;
            SetTextColor(mem, RGB(150, 168, 182));
            RECT note_rc = { 12, height - 32, width - 12, height - 14 };
            DrawTextW(mem, note, -1, &note_rc,
                      DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
            SetTextColor(mem, RGB(215, 230, 240));
        }
        if (old_font)
            SelectObject(mem, old_font);

        int track_x = 12;
        int track_y = height - 11;
        int track_w = width - 24;
        HBRUSH track = CreateSolidBrush(RGB(45, 55, 64));
        RECT track_rc = { track_x, track_y, track_x + track_w, track_y + 4 };
        FillRect(mem, &track_rc, track);
        DeleteObject(track);

        int segment_w = max(track_w / 7, 42);
        int travel = max(track_w - segment_w, 0);
        ULONGLONG phase = GetTickCount64() % 2400;
        ULONGLONG leg = phase <= 1200 ? phase : 2400 - phase;
        int offset = travel ? (int)((ULONGLONG)travel * leg / 1200) : 0;
        HBRUSH accent = CreateSolidBrush(RGB(90, 210, 125));
        RECT accent_rc = { track_x + offset, track_y,
                           track_x + offset + segment_w, track_y + 4 };
        FillRect(mem, &accent_rc, accent);
        DeleteObject(accent);

        BitBlt(dc, 0, 0, width, height, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old_bitmap);
    }
    if (bitmap)
        DeleteObject(bitmap);
    if (mem)
        DeleteDC(mem);
    ReleaseDC(wnd, dc);
}

static DWORD WINAPI shader_heartbeat_thread_(LPVOID unused)
{
    (void)unused;
    WNDCLASSW wc = { 0 };
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = hGlobalInstance;
    wc.hCursor = LoadCursor(NULL, IDC_APPSTARTING);
    wc.lpszClassName = SHADER_HEARTBEAT_CLASS_W;
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        SetEvent(shader_heartbeat.ready_event);
        return 0;
    }

    int width = shader_heartbeat.width;
    int height = shader_heartbeat.height;
    UINT dpi = width > 0 ? (UINT)MulDiv(width, USER_DEFAULT_SCREEN_DPI, 600)
                         : USER_DEFAULT_SCREEN_DPI;
    HWND wnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW
                               | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT
                               | WS_EX_LAYERED,
                               SHADER_HEARTBEAT_CLASS_W, L"Q2PRO-X shader heartbeat",
                               WS_POPUP, shader_heartbeat.x, shader_heartbeat.y,
                               width, height, NULL, NULL,
                               hGlobalInstance, NULL);
    if (!wnd) {
        SetEvent(shader_heartbeat.ready_event);
        UnregisterClassW(SHADER_HEARTBEAT_CLASS_W, hGlobalInstance);
        return 0;
    }

    SetLayeredWindowAttributes(wnd, 0, 235, LWA_ALPHA);
    ShowWindow(wnd, SW_SHOWNOACTIVATE);
    UpdateWindow(wnd);

    HFONT font = CreateFontW(MulDiv(17, (int)dpi, USER_DEFAULT_SCREEN_DPI),
                             0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                             CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                             DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    wchar_t label[128] = { 0 };
    MultiByteToWideChar(CP_UTF8, 0, shader_heartbeat.label, -1,
                        label, q_countof(label));
    label[q_countof(label) - 1] = 0;

    unsigned frame = 0;
    for (;;) {
        MSG msg;
        while (PeekMessageW(&msg, wnd, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        shader_heartbeat_draw_(wnd, font, label, width, height);
        frame++;
        if (frame == 1)
            SetEvent(shader_heartbeat.ready_event);
        if (WaitForSingleObject(shader_heartbeat.stop_event, 33) != WAIT_TIMEOUT)
            break;
    }

    if (font)
        DeleteObject(font);
    DestroyWindow(wnd);
    UnregisterClassW(SHADER_HEARTBEAT_CLASS_W, hGlobalInstance);
    return 0;
}

void Win_SetShaderCompileHeartbeat(bool active, const char *label)
{
    if (active) {
        if (shader_heartbeat.thread || !win.wnd)
            return;
        if (!shader_heartbeat_prepare_layout_())
            return;
        Q_strlcpy(shader_heartbeat.label,
                  (label && *label) ? label : "Compiling shaders...",
                  sizeof(shader_heartbeat.label));
        Q_strlcpy(shader_heartbeat.note,
                  CL_RussianDisplayEnabled()
                      ? "первый запуск после обновления компилирует шейдеры видеокарты"
                      : "the first run after an update compiles the GPU shaders",
                  sizeof(shader_heartbeat.note));
        shader_heartbeat.start_tick = GetTickCount64();
        shader_heartbeat.stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
        shader_heartbeat.ready_event = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (!shader_heartbeat.stop_event || !shader_heartbeat.ready_event)
            goto fail_start;
        shader_heartbeat.thread = CreateThread(NULL, 0, shader_heartbeat_thread_,
                                               NULL, 0, NULL);
        if (!shader_heartbeat.thread)
            goto fail_start;
        WaitForSingleObject(shader_heartbeat.ready_event, 1000);
        return;
    }

    if (shader_heartbeat.thread) {
        SetEvent(shader_heartbeat.stop_event);
        WaitForSingleObject(shader_heartbeat.thread, INFINITE);
        CloseHandle(shader_heartbeat.thread);
    }
    if (shader_heartbeat.stop_event)
        CloseHandle(shader_heartbeat.stop_event);
    if (shader_heartbeat.ready_event)
        CloseHandle(shader_heartbeat.ready_event);
    memset(&shader_heartbeat, 0, sizeof(shader_heartbeat));
    return;

fail_start:
    if (shader_heartbeat.stop_event)
        CloseHandle(shader_heartbeat.stop_event);
    if (shader_heartbeat.ready_event)
        CloseHandle(shader_heartbeat.ready_event);
    memset(&shader_heartbeat, 0, sizeof(shader_heartbeat));
}

/*
===============================================================================

COMMON WIN32 VIDEO RELATED ROUTINES

===============================================================================
*/

/* Agent test runs must never take the user's screen or his keyboard.
 *
 * Nothing a launcher can do from outside is enough: hiding a console window
 * does not touch this one, moving it off-screen leaves it holding the
 * foreground (so it still owns the keyboard), refusing activation from outside
 * loses to the client re-activating itself, and a separate Windows desktop
 * stops rendering entirely.  The client is the only place that can decline.
 *
 * Command line only (CVAR_NOSET), default off, and it changes nothing except
 * whether this window may take the foreground. */
static bool Win_TestNoActivate(void)
{
    static cvar_t *var;
    if (!var)
        /* No CVAR_NOSET: get_engine_cvar() resets a NOSET cvar to its
         * default when Cvar_Get runs after init, which is when video
         * starts - the command-line value would be thrown away. */
        var = Cvar_Get("vid_test_no_activate", "0", 0);
    return var->integer != 0;
}

static void Win_SetPosition(void)
{
    RECT            r;
    LONG            style;
    int             x, y, w, h;
    HWND            after;

    // get previous window style
    style = GetWindowLong(win.wnd, GWL_STYLE);
    style &= ~(WS_OVERLAPPEDWINDOW | WS_POPUP | WS_DLGFRAME);

    // set new style bits
    if (win.flags & QVF_FULLSCREEN) {
        // exclusive fullscreen: always on top
        after = HWND_TOPMOST;
        style |= WS_POPUP;
    } else if (win.flags & QVF_DESKTOPFS) {
        // desktop fullscreen: bring to front now, but NOT always-on-top
        // HWND_TOPMOST would keep the game rendered over the desktop on Alt-Tab
        after = HWND_TOP;
        style |= WS_POPUP;
    } else {
        if (win_alwaysontop->integer) {
            after = HWND_TOPMOST;
        } else {
            after = HWND_NOTOPMOST;
        }
        style |= WS_OVERLAPPED;
        if (win_noborder->integer) {
            style |= WS_POPUP | WS_MINIMIZEBOX | WS_MAXIMIZEBOX; // allow minimize and maximize hotkeys.
        } else if (win_notitle->integer) {
            if (win_noresize->integer) {
                style |= WS_DLGFRAME;
            } else {
                style |= WS_THICKFRAME;
            }
        } else {
            style |= WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
            if (!win_noresize->integer) {
                style |= WS_THICKFRAME;
            }
        }
    }

    // adjust for non-client area
    r.left = 0;
    r.top = 0;
    r.right = win.rc.width;
    r.bottom = win.rc.height;

    AdjustWindowRect(&r, style, FALSE);

    // figure out position
    x = win.rc.x;
    y = win.rc.y;
    w = r.right - r.left;
    h = r.bottom - r.top;

    // clip to monitor work area (skip for exclusive and desktop fullscreen)
    if (!(win.flags & (QVF_FULLSCREEN | QVF_DESKTOPFS))) {
        OffsetRect(&r, x, y);
        MONITORINFO mi = { .cbSize = sizeof(mi) };
        if (GetMonitorInfoA(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &mi)) {
            x = max(mi.rcWork.left, min(mi.rcWork.right  - w, x));
            y = max(mi.rcWork.top,  min(mi.rcWork.bottom - h, y));
        }
    }

    // set new window style and position
    SetWindowLong(win.wnd, GWL_STYLE, style);
    if (Win_TestNoActivate()) {
        /* Agent test run: the window exists and renders, but it never
         * takes the desktop or the keyboard away from the user. */
        SetWindowLong(win.wnd, GWL_EXSTYLE,
                      GetWindowLong(win.wnd, GWL_EXSTYLE)
                      | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW);
        SetWindowPos(win.wnd, HWND_BOTTOM, -32000, -32000, w, h,
                     SWP_FRAMECHANGED | SWP_NOACTIVATE);
        ShowWindow(win.wnd, SW_SHOWNOACTIVATE);
        UpdateWindow(win.wnd);
        /* Never activated is not the same as minimized, and the
         * difference decides whether this client renders at all:
         * ACT_MINIMIZED skips the refresh completely.  Say what is
         * true - inactive, on screen, drawing - by the ordinary
         * activation path, at pump time. */
        PostMessageW(win.wnd, WM_ACTIVATE, MAKEWPARAM(WA_INACTIVE, 0), 0);
        CL_Activate(ACT_RESTORED);
        Com_Printf("Q2PRO-X test window: parked off-screen, activation "
                   "refused, refresh paced as inactive (%dx%d).\n", w, h);
        return;
    }
    SetWindowPos(win.wnd, after, x, y, w, h, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    UpdateWindow(win.wnd);
    SetForegroundWindow(win.wnd);
    SetFocus(win.wnd);

    Win_ClipCursor();
}

/*
============
Win_ForceForeground

Opt-in startup-test helper. Readiness is deliberately owned by screen.c; this
native routine only restores and activates an already-created game window.
============
*/
bool Win_ForceForeground(void)
{
    HWND foreground;
    DWORD foreground_thread = 0;
    DWORD current_thread = GetCurrentThreadId();
    bool attached = false;

    if (!win.wnd)
        return false;

    foreground = GetForegroundWindow();
    /* During unattended startup Windows may transiently report no foreground
     * window at all.  Attach to the shell input queue in that case; otherwise
     * SetForegroundWindow has no eligible foreground thread to hand activation
     * across from and rejects every retry. */
    if (!foreground)
        foreground = GetShellWindow();
    if (foreground && foreground != win.wnd) {
        foreground_thread = GetWindowThreadProcessId(foreground, NULL);
        if (foreground_thread && foreground_thread != current_thread)
            attached = AttachThreadInput(current_thread, foreground_thread, TRUE) != FALSE;
    }

    ShowWindow(win.wnd, IsIconic(win.wnd) ? SW_RESTORE : SW_SHOW);
    LockSetForegroundWindow(LSFW_UNLOCK);
    SetWindowPos(win.wnd, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    BringWindowToTop(win.wnd);
    SetForegroundWindow(win.wnd);
    SetActiveWindow(win.wnd);
    SetFocus(win.wnd);

    if (attached)
        AttachThreadInput(current_thread, foreground_thread, FALSE);

    /* Foreground activation is deliberately advisory.  Windows is allowed to
     * reject this request; manufacturing an ALT press (or using the legacy
     * SwitchToThisWindow escape hatch) creates desktop-wide modifier debt if
     * its matching UP is rejected.  Report the observed result and let the
     * startup fixture distinguish an unavailable desktop capability from a
     * renderer failure. */
    if (GetForegroundWindow() != win.wnd)
        Com_DPrintf("vid_force_foreground_on_start: Windows denied foreground activation\n");

    return GetForegroundWindow() == win.wnd && !IsIconic(win.wnd);
}

/*
============
Win_ModeChanged
============
*/
static void Win_ModeChanged(void)
{
    R_ModeChanged(win.rc.width, win.rc.height, win.flags);
    SCR_ModeChanged();
}

static int modecmp(const void *p1, const void *p2)
{
    const DEVMODE *dm1 = (const DEVMODE *)p1;
    const DEVMODE *dm2 = (const DEVMODE *)p2;
    DWORD size1 = dm1->dmPelsWidth * dm1->dmPelsHeight;
    DWORD size2 = dm2->dmPelsWidth * dm2->dmPelsHeight;

    // sort from highest resolution to lowest
    if (size1 < size2)
        return 1;
    if (size1 > size2)
        return -1;

    // sort from highest frequency to lowest
    if (dm1->dmDisplayFrequency < dm2->dmDisplayFrequency)
        return 1;
    if (dm1->dmDisplayFrequency > dm2->dmDisplayFrequency)
        return -1;

    return 0;
}

static bool mode_is_sane(const DEVMODE *dm)
{
    // should have all these flags set
    if (~dm->dmFields & (DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFLAGS | DM_DISPLAYFREQUENCY))
        return false;

    // grayscale and interlaced modes are not supported
    if (dm->dmDisplayFlags & (DM_GRAYSCALE | DM_INTERLACED))
        return false;

    // according to MSDN, frequency can be 0 or 1 for some weird hardware
    if (dm->dmDisplayFrequency == 0 || dm->dmDisplayFrequency == 1)
        return false;

    return true;
}

static bool modes_are_equal(const DEVMODE *base, const DEVMODE *compare)
{
    if (!mode_is_sane(base))
        return false;

    if ((compare->dmFields & DM_PELSWIDTH) && base->dmPelsWidth != compare->dmPelsWidth)
        return false;

    if ((compare->dmFields & DM_PELSHEIGHT) && base->dmPelsHeight != compare->dmPelsHeight)
        return false;

    if ((compare->dmFields & DM_BITSPERPEL) && base->dmBitsPerPel != compare->dmBitsPerPel)
        return false;

    if ((compare->dmFields & DM_DISPLAYFREQUENCY) && base->dmDisplayFrequency != compare->dmDisplayFrequency)
        return false;

    return true;
}

/*
============
Win_GetModeList
============
*/
char *Win_GetModeList(void)
{
    DEVMODE desktop, dm, *modes;
    int i, j, num_modes, max_modes;
    size_t size, len;
    char *buf;

    memset(&desktop, 0, sizeof(desktop));
    desktop.dmSize = sizeof(desktop);

    if (!EnumDisplaySettings(NULL, ENUM_REGISTRY_SETTINGS, &desktop))
        return Z_CopyString(VID_MODELIST);

    modes = NULL;
    num_modes = 0;
    max_modes = 0;
    for (i = 0; i < 4096; i++) {
        memset(&dm, 0, sizeof(dm));
        dm.dmSize = sizeof(dm);
        if (!EnumDisplaySettings(NULL, i, &dm))
            break;

        // sanity check
        if (!mode_is_sane(&dm))
            continue;

        // completely ignore non-desktop bit depths for now
        if (dm.dmBitsPerPel != desktop.dmBitsPerPel)
            continue;

        // skip duplicate modes
        for (j = 0; j < num_modes; j++)
            if (modes_are_equal(&modes[j], &dm))
                break;
        if (j != num_modes)
            continue;

        if (num_modes == max_modes) {
            max_modes += 32;
            modes = Z_Realloc(modes, sizeof(modes[0]) * max_modes);
        }

        modes[num_modes++] = dm;
    }

    if (!num_modes)
        return Z_CopyString(VID_MODELIST);

    qsort(modes, num_modes, sizeof(modes[0]), modecmp);

    size = 8 + num_modes * 32 + 1;
    buf = Z_Malloc(size);

    len = Q_strlcpy(buf, "desktop ", size);
    for (i = 0; i < num_modes; i++) {
        len += Q_scnprintf(buf + len, size - len, "%lux%lu@%lu ",
                           modes[i].dmPelsWidth,
                           modes[i].dmPelsHeight,
                           modes[i].dmDisplayFrequency);
    }
    buf[len - 1] = 0;

    // Q2PRO-X: build user-friendly resolution + refresh-rate picker lists from
    // the same set of modes. Resolutions stay in the (area-desc, freq-desc)
    // order produced by modecmp; refresh rates are de-duplicated and sorted
    // descending. Both are stored in CVAR_ROM cvars consumed by the
    // Q2PRO-X / Display & Capture menu via $$expansion.
    {
        char res_list[2048];
        char freq_list[256];
        size_t rl, fl;

        rl = Q_strlcpy(res_list, "desktop", sizeof(res_list));

        // Unique WxH (preserves modecmp order: largest area first)
        for (i = 0; i < num_modes; i++) {
            char res[24];
            Q_snprintf(res, sizeof(res), "%lux%lu",
                       modes[i].dmPelsWidth, modes[i].dmPelsHeight);

            // skip if already added
            bool found = false;
            const char *scan = res_list;
            while (*scan) {
                while (Q_isspace(*scan)) scan++;
                if (!*scan) break;
                size_t toklen = 0;
                while (scan[toklen] && !Q_isspace(scan[toklen])) toklen++;
                if (toklen == strlen(res) && !memcmp(scan, res, toklen)) {
                    found = true;
                    break;
                }
                scan += toklen;
            }
            if (found) continue;

            rl += Q_scnprintf(res_list + rl, sizeof(res_list) - rl, " %s", res);
        }

        // Unique refresh rates, sorted descending
        int unique_freq[64];
        int num_freq = 0;
        for (i = 0; i < num_modes; i++) {
            int f = (int)modes[i].dmDisplayFrequency;
            bool found = false;
            for (int j = 0; j < num_freq; j++) {
                if (unique_freq[j] == f) { found = true; break; }
            }
            if (!found && num_freq < 64)
                unique_freq[num_freq++] = f;
        }
        // sort desc
        for (int a = 0; a < num_freq - 1; a++) {
            for (int b = a + 1; b < num_freq; b++) {
                if (unique_freq[b] > unique_freq[a]) {
                    int t = unique_freq[a];
                    unique_freq[a] = unique_freq[b];
                    unique_freq[b] = t;
                }
            }
        }

        fl = Q_strlcpy(freq_list, "max", sizeof(freq_list));
        for (int a = 0; a < num_freq; a++)
            fl += Q_scnprintf(freq_list + fl, sizeof(freq_list) - fl, " %d", unique_freq[a]);

        // Cvars are pre-registered in Win_Init; just push the populated lists.
        if (vid_resolution_list)
            Cvar_SetByVar(vid_resolution_list, res_list, FROM_CODE);
        if (vid_refresh_list)
            Cvar_SetByVar(vid_refresh_list, freq_list, FROM_CODE);
    }

    Z_Free(modes);

    // Initial startup-sync: vid_resolution / vid_refresh may have been loaded
    // from baseq2/q2pro-x/q2pro-x.cfg before Win_Init wired their changed
    // handlers (FS_AddConfigFiles runs in Qcommon_Init *before* CL_Init →
    // CL_InitRefresh → vid->init → Win_Init), so the handlers never fired for
    // the loaded values. Apply them now against the freshly built modelist
    // string so the next vid->set_mode() call (right after this function
    // returns, in CL_InitRefresh) sees the correct vid_fullscreen index.
    Win_ApplyVidPicker(buf);

    return buf;
}

// Guard flag to prevent infinite changed-handler loops between the
// two user-facing cvars and the legacy transport cvars they drive.
static bool vid_mode_syncing;

// Forward declaration — defined after vid_mode_reverse_sync.
static bool vid_import_exclusive_mode(int *out_w, int *out_h, int *out_hz);

// Forward sync: apply vid_windowed + vid_fullscreen_type to legacy cvars.
// Called from changed handlers on either cvar and from Alt+Enter.
static void vid_mode_apply(void)
{
    extern cvar_t *vid_fullscreen;

    if (vid_mode_syncing)
        return;
    vid_mode_syncing = true;

    if (vid_windowed && vid_windowed->integer) {
        /* Windowed mode. Use FROM_CODE to avoid triggering ->changed
         * callbacks on legacy cvars which would cause double restart. */
        Cvar_SetInteger(vid_desktop_fullscreen, 0, FROM_CODE);
        if (vid_fullscreen && vid_fullscreen->integer != 0)
            Cvar_SetInteger(vid_fullscreen, 0, FROM_CODE);

        /* Drive vid_geometry from vid_resolution (sign-safe). */
        if (vid_resolution && vid_resolution->string[0] &&
            Q_stricmp(vid_resolution->string, "desktop")) {
            int w = 0, h = 0;
            if (sscanf(vid_resolution->string, "%dx%d", &w, &h) == 2 && w > 0 && h > 0) {
                vrect_t rc;
                if (VID_GetGeometry(&rc)) {
                    rc.width  = w;
                    rc.height = h;
                } else {
                    rc.x = 0; rc.y = 0;
                    rc.width = w; rc.height = h;
                }
                VID_SetGeometry(&rc);
            }
        }
    } else if (vid_fullscreen_type &&
               !Q_stricmp(vid_fullscreen_type->string, "exclusive")) {
        /* Exclusive fullscreen. */
        Cvar_SetInteger(vid_desktop_fullscreen, 0, FROM_CODE);

        /* If vid_resolution is empty (legacy/upgrade config), synthesize
         * from current exclusive mode so the picker has something to work
         * with. Without this, Win_ApplyVidPicker early-returns on empty
         * vid_resolution and no valid vid_fullscreen index is produced. */
        if (vid_resolution && !vid_resolution->string[0]) {
            extern cvar_t *vid_fullscreen;
            int w, h, hz;
            if (vid_import_exclusive_mode(&w, &h, &hz)) {
                Cvar_Set(vid_resolution->name, va("%dx%d", w, h));
                if (vid_refresh && !vid_refresh->string[0])
                    Cvar_Set(vid_refresh->name, va("%d", hz));
            } else if (vid_fullscreen && vid_fullscreen->integer > 0) {
                /* Can't parse modelist but have a valid index — keep it.
                 * Set resolution to "desktop" as a safe fallback. */
                Cvar_Set(vid_resolution->name, "desktop");
            }
        }

        Win_ApplyVidPicker(NULL);
    } else {
        /* Desktop fullscreen (default). */
        Cvar_SetInteger(vid_desktop_fullscreen, 1, FROM_CODE);
    }

    vid_mode_syncing = false;
}

static void vid_windowed_changed(cvar_t *self)
{
    vid_mode_apply();
    /* Windowed/fullscreen transitions only need the established native
     * set_mode path.  A full vid_restart unnecessarily destroys renderer and
     * UI state, which is especially unsafe in the disconnected main menu. */
    if (!vid_mode_syncing)
        VID_RequestModeChange();
}

static void vid_fullscreen_type_changed(cvar_t *self)
{
    vid_mode_apply();
    /* Auto-restart when switching between desktop/exclusive fullscreen. */
    if (!vid_mode_syncing && !(vid_windowed && vid_windowed->integer))
        Cbuf_AddText(&cmd_buffer, "vid_restart\n");
}

// Reverse-sync: infer vid_windowed + vid_fullscreen_type from legacy state.
// Called per-frame from Win_PumpEvents to catch Alt+Enter, console, scripts.
static void vid_mode_reverse_sync(void)
{
    extern cvar_t *vid_fullscreen;

    if (vid_mode_syncing)
        return;

    /* Infer windowed state. */
    bool is_windowed = (!vid_fullscreen || vid_fullscreen->integer <= 0) &&
                       (!vid_desktop_fullscreen || !vid_desktop_fullscreen->integer);
    if (vid_windowed && vid_windowed->integer != (int)is_windowed) {
        vid_mode_syncing = true;
        Cvar_SetInteger(vid_windowed, is_windowed ? 1 : 0, FROM_CODE);
        vid_mode_syncing = false;
    }

    /* Infer fullscreen type. */
    bool is_desktop = (vid_desktop_fullscreen && vid_desktop_fullscreen->integer);
    if (!is_windowed && vid_fullscreen_type) {
        const char *type = is_desktop ? "desktop" : "exclusive";
        if (Q_stricmp(vid_fullscreen_type->string, type)) {
            vid_mode_syncing = true;
            Cvar_Set(vid_fullscreen_type->name, type);
            vid_mode_syncing = false;
        }
    }

    /* Keep vid_resolution + vid_refresh truthful after legacy changes. */
    vid_mode_syncing = true;
    if (is_windowed) {
        /* Import current window size. */
        vrect_t rc;
        if (VID_GetGeometry(&rc) && rc.width > 0 && rc.height > 0) {
            char res[24];
            Q_snprintf(res, sizeof(res), "%dx%d", rc.width, rc.height);
            if (vid_resolution && Q_stricmp(vid_resolution->string, res))
                Cvar_Set(vid_resolution->name, res);
        }
    } else if (is_desktop) {
        if (vid_resolution && Q_stricmp(vid_resolution->string, "desktop"))
            Cvar_Set(vid_resolution->name, "desktop");
        if (vid_refresh && Q_stricmp(vid_refresh->string, "max"))
            Cvar_Set(vid_refresh->name, "max");
    } else {
        /* Exclusive: import from current modelist entry. */
        int w, h, hz;
        if (vid_import_exclusive_mode(&w, &h, &hz)) {
            char res[24];
            Q_snprintf(res, sizeof(res), "%dx%d", w, h);
            if (vid_resolution && Q_stricmp(vid_resolution->string, res))
                Cvar_Set(vid_resolution->name, res);
            char ref[16];
            Q_snprintf(ref, sizeof(ref), "%d", hz);
            if (vid_refresh && Q_stricmp(vid_refresh->string, ref))
                Cvar_Set(vid_refresh->name, ref);
        }
    }
    vid_mode_syncing = false;
}

/* Import the current exclusive mode's WxH and Hz from vid_modelist by
 * walking to the Nth token (matching vid_fullscreen index). Returns
 * true and fills w/h/hz on success. */
static bool vid_import_exclusive_mode(int *out_w, int *out_h, int *out_hz)
{
    extern cvar_t *vid_modelist;
    extern cvar_t *vid_fullscreen;

    if (!vid_fullscreen || vid_fullscreen->integer <= 0)
        return false;
    if (!vid_modelist || !vid_modelist->string[0])
        return false;

    int target_idx = vid_fullscreen->integer;
    const char *s = vid_modelist->string;
    int idx = 0;

    while (*s) {
        while (Q_isspace(*s)) s++;
        if (!*s) break;
        idx++;

        int w = 0, h = 0, hz = 0;
        if (idx == target_idx) {
            if (!strncmp(s, "desktop", 7)) {
                /* "desktop" entry — no explicit WxH. */
                return false;
            }
            if (sscanf(s, "%dx%d@%d", &w, &h, &hz) == 3 && w > 0 && h > 0) {
                *out_w = w;
                *out_h = h;
                *out_hz = hz;
                return true;
            }
            return false;
        }
        while (*s && !Q_isspace(*s)) s++;
    }
    return false;
}

/* Startup bootstrap: import authoritative legacy state into the new
 * user-facing cvars. Runs once from Win_Init after cvar registration.
 *
 * Always infers vid_windowed and vid_fullscreen_type from legacy state
 * (not gated by modified — fresh cvars start modified=true from Cvar_Get).
 *
 * Imports vid_resolution and vid_refresh from the current mode when
 * they are still empty (legacy upgrade / fresh config). */
static void vid_mode_bootstrap_legacy(void)
{
    extern cvar_t *vid_fullscreen;

    vid_mode_syncing = true;

    /* 1. Infer vid_windowed + vid_fullscreen_type from legacy state. */
    bool is_desktop = (vid_desktop_fullscreen && vid_desktop_fullscreen->integer);
    bool is_exclusive = (!is_desktop && vid_fullscreen && vid_fullscreen->integer > 0);
    bool is_windowed = (!is_desktop && !is_exclusive);

    if (vid_windowed)
        Cvar_SetInteger(vid_windowed, is_windowed ? 1 : 0, FROM_CODE);
    if (vid_fullscreen_type) {
        if (is_desktop || is_exclusive) {
            /* Fullscreen active: set type to match the actual mode. */
            Cvar_Set(vid_fullscreen_type->name, is_desktop ? "desktop" : "exclusive");
        } else {
            /* Windowed: preserve a valid saved preference. Only set a
             * default if the cvar is empty or not one of the two valid
             * values — so "exclusive" survives a windowed restart. */
            const char *cur = vid_fullscreen_type->string;
            if (!cur[0] || (Q_stricmp(cur, "desktop") && Q_stricmp(cur, "exclusive")))
                Cvar_Set(vid_fullscreen_type->name, "desktop");
        }
    }

    /* 2. Import vid_resolution + vid_refresh if still empty. */
    bool res_empty = (!vid_resolution || !vid_resolution->string[0]);
    bool ref_empty = (!vid_refresh || !vid_refresh->string[0]);

    if (res_empty || ref_empty) {
        if (is_desktop) {
            /* Desktop FS: resolution = "desktop", refresh = "max". */
            if (res_empty && vid_resolution)
                Cvar_Set(vid_resolution->name, "desktop");
            if (ref_empty && vid_refresh)
                Cvar_Set(vid_refresh->name, "max");
        } else if (is_exclusive) {
            /* Exclusive FS: import WxH@Hz from current modelist entry. */
            int w, h, hz;
            if (vid_import_exclusive_mode(&w, &h, &hz)) {
                if (res_empty && vid_resolution)
                    Cvar_Set(vid_resolution->name, va("%dx%d", w, h));
                if (ref_empty && vid_refresh)
                    Cvar_Set(vid_refresh->name, va("%d", hz));
            }
        } else {
            /* Windowed: import from vid_geometry. */
            vrect_t rc;
            if (VID_GetGeometry(&rc) && rc.width > 0 && rc.height > 0) {
                if (res_empty && vid_resolution)
                    Cvar_Set(vid_resolution->name, va("%dx%d", rc.width, rc.height));
            }
            if (ref_empty && vid_refresh)
                Cvar_Set(vid_refresh->name, "max");
        }
    }

    vid_mode_syncing = false;
}

// Q2PRO-X: walk a vid_modelist string, find an entry matching (vid_resolution,
// vid_refresh), and update vid_fullscreen to its index. If the requested
// refresh rate is not available for the chosen resolution, snap to the
// closest available rate (and log it). Special-cased: vid_resolution=desktop
// → vid_fullscreen=1; vid_refresh=max → pick highest available rate for the
// chosen resolution.
//
// `modelist_str` is optional: if NULL, the function reads vid_modelist->string
// (used by the runtime changed handler). At startup-sync time the cvar is
// not yet registered, so Win_GetModeList passes its just-built buffer.
static void Win_ApplyVidPicker(const char *modelist_str)
{
    extern cvar_t *vid_modelist;
    extern cvar_t *vid_fullscreen;

    /* When windowed mode is active, the picker must NOT drive
     * vid_fullscreen to a non-zero mode index. Instead, drive
     * vid_geometry from vid_resolution so the window resizes. */
    if (vid_windowed && vid_windowed->integer) {
        if (vid_fullscreen && vid_fullscreen->integer != 0)
            Cvar_SetInteger(vid_fullscreen, 0, FROM_MENU);
        /* Drive vid_geometry from vid_resolution (sign-safe). */
        if (vid_resolution && vid_resolution->string[0] &&
            Q_stricmp(vid_resolution->string, "desktop")) {
            int w = 0, h = 0;
            if (sscanf(vid_resolution->string, "%dx%d", &w, &h) == 2 && w > 0 && h > 0) {
                vrect_t rc;
                if (VID_GetGeometry(&rc)) {
                    rc.width  = w;
                    rc.height = h;
                } else {
                    rc.x = 0; rc.y = 0;
                    rc.width = w; rc.height = h;
                }
                VID_SetGeometry(&rc);
            }
        }
        return;
    }

    if (!modelist_str) {
        if (!vid_modelist || !vid_modelist->string[0])
            return;     // refresh init not done yet
        modelist_str = vid_modelist->string;
    }
    if (!modelist_str || !modelist_str[0])
        return;
    if (!vid_resolution || !vid_resolution->string[0])
        return;
    if (!vid_fullscreen)
        return;

    const char *res_str = vid_resolution->string;
    const char *freq_str = vid_refresh ? vid_refresh->string : "max";

    // desktop → mode index 1 (the "desktop" entry in vid_modelist).
    // FROM_MENU so vid_fullscreen->changed runs (when wired) and sets
    // mode_changed | MODE_FULLSCREEN; at startup the callback is not yet
    // wired but the next vid->set_mode() reads vid_fullscreen anyway.
    if (!Q_stricmp(res_str, "desktop")) {
        if (vid_fullscreen->integer != 1)
            Cvar_SetInteger(vid_fullscreen, 1, FROM_MENU);
        return;
    }

    int target_w = 0, target_h = 0;
    if (sscanf(res_str, "%dx%d", &target_w, &target_h) != 2 || target_w <= 0 || target_h <= 0)
        return;

    int target_freq = 0;        // 0 = "max" → pick highest available
    if (freq_str[0] && Q_stricmp(freq_str, "max"))
        target_freq = atoi(freq_str);

    // Walk modelist matching W,H. Index 1 = first token = "desktop".
    const char *s = modelist_str;
    int idx = 0;
    int best_idx = -1;
    int best_freq = 0;
    int best_diff = INT_MAX;

    while (*s) {
        while (Q_isspace(*s)) s++;
        if (!*s) break;
        idx++;

        if (!strncmp(s, "desktop", 7) && (s[7] == 0 || Q_isspace(s[7]))) {
            s += 7;
            continue;
        }

        int w = 0, h = 0, f = 0;
        if (sscanf(s, "%dx%d@%d", &w, &h, &f) == 3 &&
            w == target_w && h == target_h) {
            int diff;
            if (target_freq == 0) {
                // "max": prefer highest frequency
                diff = -f;
            } else {
                diff = abs(f - target_freq);
            }
            if (diff < best_diff) {
                best_diff = diff;
                best_idx = idx;
                best_freq = f;
            }
        }
        while (*s && !Q_isspace(*s)) s++;
    }

    if (best_idx <= 0) {
        Com_Printf("vid_resolution: %s not in vid_modelist, ignored\n", res_str);
        return;
    }

    if (target_freq && best_freq != target_freq) {
        Com_Printf("vid_refresh: %d Hz not available for %s, snapped to %d Hz\n",
                   target_freq, res_str, best_freq);
    }

    // FROM_MENU so vid_fullscreen->changed triggers mode_changed | MODE_FULLSCREEN
    // (after the callback is wired in CL_InitRefresh). At initial startup-sync
    // (called from Win_GetModeList) the callback is not yet wired but
    // vid->set_mode() runs unconditionally right after Win_GetModeList returns
    // and reads the updated vid_fullscreen value.
    if (vid_fullscreen->integer != best_idx)
        Cvar_SetInteger(vid_fullscreen, best_idx, FROM_MENU);
}

static void vid_resolution_changed(cvar_t *self) { Win_ApplyVidPicker(NULL); }
static void vid_refresh_changed(cvar_t *self)    { Win_ApplyVidPicker(NULL); }

// avoid doing CDS to the same fullscreen mode to reduce flickering
static bool mode_is_current(const DEVMODE *dm)
{
    DEVMODE current;

    memset(&current, 0, sizeof(current));
    current.dmSize = sizeof(current);

    if (!EnumDisplaySettings(NULL, ENUM_CURRENT_SETTINGS, &current))
        return false;

    return modes_are_equal(&current, dm);
}

static LONG set_fullscreen_mode(void)
{
    DEVMODE desktop, dm;
    LONG ret;
    int freq, depth;

    memset(&desktop, 0, sizeof(desktop));
    desktop.dmSize = sizeof(desktop);

    EnumDisplaySettings(NULL, ENUM_REGISTRY_SETTINGS, &desktop);

    // parse vid_modelist specification
    if (VID_GetFullscreen(&win.rc, &freq, &depth)) {
        Com_DPrintf("...setting fullscreen mode: %dx%d\n",
                    win.rc.width, win.rc.height);
    } else if (mode_is_sane(&desktop)) {
        win.rc.width = desktop.dmPelsWidth;
        win.rc.height = desktop.dmPelsHeight;
        Com_DPrintf("...falling back to desktop mode: %dx%d\n",
                    win.rc.width, win.rc.height);
    } else {
        Com_DPrintf("...falling back to default mode: %dx%d\n",
                    win.rc.width, win.rc.height);
    }

    memset(&dm, 0, sizeof(dm));
    dm.dmSize       = sizeof(dm);
    dm.dmPelsWidth  = win.rc.width;
    dm.dmPelsHeight = win.rc.height;
    dm.dmFields     = DM_PELSWIDTH | DM_PELSHEIGHT;

    if (freq) {
        dm.dmDisplayFrequency = freq;
        dm.dmFields |= DM_DISPLAYFREQUENCY;
        Com_DPrintf("...using display frequency of %d\n", freq);
    } else if (modes_are_equal(&desktop, &dm)) {
        dm.dmDisplayFrequency = desktop.dmDisplayFrequency;
        dm.dmFields |= DM_DISPLAYFREQUENCY;
        Com_DPrintf("...using desktop display frequency of %lu\n", desktop.dmDisplayFrequency);
    }

    if (depth) {
        dm.dmBitsPerPel = depth;
        dm.dmFields |= DM_BITSPERPEL;
        Com_DPrintf("...using bitdepth of %d\n", depth);
    } else if (mode_is_sane(&desktop)) {
        dm.dmBitsPerPel = desktop.dmBitsPerPel;
        dm.dmFields |= DM_BITSPERPEL;
        Com_DPrintf("...using desktop bitdepth of %lu\n", desktop.dmBitsPerPel);
    }

    if (mode_is_current(&dm)) {
        Com_DPrintf("...skipping CDS\n");
        ret = DISP_CHANGE_SUCCESSFUL;
    } else {
        Com_DPrintf("...calling CDS: ");
        ret = ChangeDisplaySettings(&dm, CDS_FULLSCREEN);
        if (ret != DISP_CHANGE_SUCCESSFUL) {
            Com_DPrintf("failed with error %ld\n", ret);
            return ret;
        }
        Com_DPrintf("ok\n");
    }

    win.dm = dm;
    win.flags |=  QVF_FULLSCREEN;
    win.flags &= ~QVF_DESKTOPFS;
    Win_SetPosition();
    Win_ModeChanged();
    win.mode_changed = 0;

    return ret;
}

int Win_GetDpiScale(void)
{
    if (win.GetDpiForWindow) {
        int dpi = win.GetDpiForWindow(win.wnd);
        if (dpi) {
            int scale = (dpi + USER_DEFAULT_SCREEN_DPI / 2) / USER_DEFAULT_SCREEN_DPI;
            return Q_clip(scale, 1, 10);
        }
    }
    return 1;
}

static void set_desktop_fullscreen_mode(void)
{
    // parse requested geometry to determine which monitor the user intends
    VID_GetGeometry(&win.rc);

    RECT r = { win.rc.x, win.rc.y, win.rc.x + win.rc.width, win.rc.y + win.rc.height };
    MONITORINFO mi = { .cbSize = sizeof(mi) };
    if (!GetMonitorInfoA(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &mi)) {
        Com_EPrintf("...couldn't get monitor info for desktop fullscreen\n");
        return;
    }

    win.rc.x = mi.rcMonitor.left;
    win.rc.y = mi.rcMonitor.top;
    int monitor_w = mi.rcMonitor.right  - mi.rcMonitor.left;
    int monitor_h = mi.rcMonitor.bottom - mi.rcMonitor.top;

    /* A deep-color native-WGL surface that exactly covers the output can be
     * classified as Hardware: Legacy Flip by the Windows/NVIDIA presentation
     * stack. Alt-Tab then performs a visible transition even though desktop
     * fullscreen never calls ChangeDisplaySettings. Avoid that classification
     * on request for any output deeper than 8 bpc. Exact monitor coverage is
     * the default because the margin can materially reduce uncapped WGL FPS;
     * users who value faster Alt-Tab on a deep-color desktop can opt into the
     * automatic compatibility policy from the video menu.  The selected
     * policy is invariant across regular and FP16 surfaces: a live HDR
     * transition must never silently change 5156 to 5160 or vice versa.
     *
     * The archived cvar is user-facing for its two stable policies:
     *   -1 = exact size (default), 0 = automatic fast-Alt-Tab compatibility.
     * Positive values remain console-only manual diagnostic margins. */
    int configured_margin = vid_desktop_fullscreen_margin->integer;

    /* A session-only diagnostic margin wins for this process only. */
    if (vid_desktop_fullscreen_margin_debug &&
        vid_desktop_fullscreen_margin_debug->integer > 0)
        configured_margin = vid_desktop_fullscreen_margin_debug->integer;
    int req_margin = max(0, configured_margin);
    bool auto_margin = false;

    if (configured_margin == 0 && vid && vid->name
        && !Q_stricmp(vid->name, "win32wgl")) {
        win_pending_output_info_t pending;
        win_get_pending_output_info(&pending);
        if (pending.output.status == VID_HDR_PROBE_OK
            && pending.output.bits_per_color > 8) {
            req_margin = 1;
            auto_margin = true;
            Com_Printf("WGL deep-color desktop fullscreen: automatic Alt-Tab compatibility enabled (%u bpc).\n",
                       pending.output.bits_per_color);
        }
    }
    int width  = monitor_w - req_margin;
    int height = monitor_h;

    // align width to multiple of 4: capture stacks (NV12/P010 YUV 4:2:0) break on
    // poorly-aligned surface widths; even-only was not sufficient (3438, 5158 still corrupt)
    if (req_margin > 0)
        width &= ~3;
    if (height & 1)
        height--;

    win.rc.width  = width;
    win.rc.height = height;

    Com_Printf("WGL desktop fullscreen geometry: %dx%d%+d%+d "
               "configured_margin=%d requested_margin=%d "
               "effective_margin=%d automatic=%d\n",
               win.rc.width, win.rc.height, win.rc.x, win.rc.y,
               configured_margin, req_margin, monitor_w - width,
               auto_margin ? 1 : 0);

    memset(&win.dm, 0, sizeof(win.dm));
    win.flags |=  QVF_DESKTOPFS;
    win.flags &= ~QVF_FULLSCREEN;
    Win_SetPosition();
    Win_ModeChanged();
    win.mode_changed = 0;
}

/*
============
Win_SetMode
============
*/
void Win_SetMode(void)
{
    /* A test run must never take the screen: an archived
     * vid_desktop_fullscreen/vid_fullscreen outlives a command-line
     * `+set`, so the switch decides the mode here, not the config. */
    bool test_windowed = Win_TestNoActivate();

    // desktop fullscreen: borderless window sized to monitor, no ChangeDisplaySettings
    if (vid_desktop_fullscreen->integer && !test_windowed) {
        set_desktop_fullscreen_mode();
        return;
    }

    // set full screen mode if requested
    if (vid_fullscreen->integer > 0 && !test_windowed) {
        LONG ret;

        ret = set_fullscreen_mode();
        switch (ret) {
        case DISP_CHANGE_SUCCESSFUL:
            return;
        case DISP_CHANGE_FAILED:
            Com_EPrintf("Display driver failed the %dx%d video mode.\n", win.rc.width, win.rc.height);
            break;
        case DISP_CHANGE_BADMODE:
            Com_EPrintf("Video mode %dx%d is not supported.\n", win.rc.width, win.rc.height);
            break;
        default:
            Com_EPrintf("Video mode %dx%d failed with error %ld.\n",  win.rc.width, win.rc.height, ret);
            break;
        }

        // fall back to windowed mode
        Cvar_Reset(vid_fullscreen);
    }

    ChangeDisplaySettings(NULL, 0);

    // parse vid_geometry specification
    VID_GetGeometry(&win.rc);

    Com_DPrintf("...setting windowed mode: %dx%d%+d%+d\n",
                win.rc.width, win.rc.height, win.rc.x, win.rc.y);

    memset(&win.dm, 0, sizeof(win.dm));
    win.flags &= ~(QVF_FULLSCREEN | QVF_DESKTOPFS);
    Win_SetPosition();
    Win_ModeChanged();
    win.mode_changed = 0;
}

/*
============
Win_UpdateGamma
============
*/
void Win_UpdateGamma(const byte *table)
{
    WORD v;
    int i;

    if ((win.flags & QVF_GAMMARAMP) && !(win.flags & QVF_DESKTOPFS)) {
        for (i = 0; i < 256; i++) {
            v = table[i] << 8;
            win.gamma_cust[0][i] = v;
            win.gamma_cust[1][i] = v;
            win.gamma_cust[2][i] = v;
        }

        SetDeviceGammaRamp(win.dc, win.gamma_cust);
    }
}

static bool Win_OwnsAnyHotkey(void);
static void Win_InstallWinKeyHook(void);
static void Win_RemoveWinKeyHook(void);

/* Q2PRO-X 2026-08-09 — ownership follows the API RESULT, never the request.
 *
 * `RegisterHotKey`/`UnregisterHotKey` both report success or failure with an
 * error code.  The old code flipped a single mirror flag unconditionally, so
 * after a partial failure the program believed it owned desktop hotkeys it did
 * not have - or believed it had released ones it still held.  Each hotkey is
 * tracked individually from what the OS actually granted.
 *
 * `Win_DisableAltTab()` TAKES the reservation (that is how Alt+Tab is taken
 * away from the shell); `Win_EnableAltTab()` gives it back. */
static const struct {
    int     id;
    UINT    mods;
    UINT    vk;
    const char *label;
} win_hotkeys_[] = {
    { 0, MOD_ALT, VK_TAB,    "Alt+Tab" },
    { 1, MOD_ALT, VK_RETURN, "Alt+Enter" },
};
#define WIN_NUM_HOTKEYS ((int)(sizeof(win_hotkeys_) / sizeof(win_hotkeys_[0])))

/* The invariant this file must keep: inactive or shutting down implies no
 * game-owned desktop hotkeys and no injected modifier debt. */
static bool Win_OwnsAnyHotkey(void)
{
    for (int i = 0; i < WIN_NUM_HOTKEYS; i++)
        if (win.hotkey_owned[i])
            return true;
    return false;
}

static void Win_DisableAltTab(void)
{
    for (int i = 0; i < WIN_NUM_HOTKEYS; i++) {
        if (win.hotkey_owned[i])
            continue;                       /* idempotent */
        if (RegisterHotKey(NULL, win_hotkeys_[i].id,
                           win_hotkeys_[i].mods, win_hotkeys_[i].vk)) {
            win.hotkey_owned[i] = true;
        } else {
            /* Another process may legitimately hold it; say so once and leave
             * the flag false so we never try to release what we never got. */
            Com_DPrintf("Win_DisableAltTab: could not reserve %s (error %#lX)\n",
                        win_hotkeys_[i].label, GetLastError());
        }
    }
    win.alttab_disabled = Win_OwnsAnyHotkey();
}

static void Win_EnableAltTab(void)
{
    for (int i = 0; i < WIN_NUM_HOTKEYS; i++) {
        if (!win.hotkey_owned[i])
            continue;
        if (UnregisterHotKey(NULL, win_hotkeys_[i].id)) {
            win.hotkey_owned[i] = false;
        } else {
            /* Keep the flag SET on failure: we still own it, and a later
             * attempt (deactivation, shutdown) must try again. */
            Com_EPrintf("Win_EnableAltTab: could not release %s (error %#lX); "
                        "the reservation is still held\n",
                        win_hotkeys_[i].label, GetLastError());
        }
    }
    win.alttab_disabled = Win_OwnsAnyHotkey();
}

static void win_noalttab_changed(cvar_t *self)
{
    /* Focus-scoped and idempotent: the setting expresses a WISH, and the wish
     * is only acted on while we are the active window.  Toggling it while
     * alt-tabbed away used to re-take the system-wide hotkeys from whatever
     * application the user had switched to. */
    if (self->integer && win.is_active) {
        Win_DisableAltTab();
    } else if (!self->integer) {
        Win_EnableAltTab();
    }
}

/* PCE-1 R46 (2026-08-28): the PO's freeze is the client dropping to
 * SYNC_SLEEP_60 because this window was DEACTIVATED in the middle of play
 * (cl_sync_info: ACT_RESTORED at 16 s, 53 s, 156 s, 184 s, each for 1-17 s).
 * Name the window that took the foreground, so the next dump says who. */
static void win_log_activation_(active_t active)
{
    /* Q2PRO-X 1.6: off by default and then genuinely free - no foreground
     * query, no process open, no title read, no print.  The activation
     * handling itself is unchanged either way. */
    if (!vid_activation_debug || !vid_activation_debug->integer)
        return;

    HWND fg = GetForegroundWindow();
    wchar_t title_w[128] = { 0 };
    wchar_t exe_w[MAX_PATH] = { 0 };
    char title[256] = { 0 }, exe[MAX_PATH] = { 0 };
    DWORD pid = 0;

    if (fg) {
        GetWindowTextW(fg, title_w, q_countof(title_w));
        GetWindowThreadProcessId(fg, &pid);
        HANDLE h = pid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : NULL;
        if (h) {
            DWORD n = q_countof(exe_w);
            if (!QueryFullProcessImageNameW(h, 0, exe_w, &n))
                exe_w[0] = 0;
            CloseHandle(h);
        }
    }
    WideCharToMultiByte(CP_UTF8, 0, title_w, -1, title, sizeof(title), NULL, NULL);
    WideCharToMultiByte(CP_UTF8, 0, exe_w, -1, exe, sizeof(exe), NULL, NULL);
    Com_Printf("window activation: %s (foreground hwnd=%p pid=%lu exe=%s title=\"%s\")\n",
               active == ACT_ACTIVATED ? "ACTIVATED"
               : active == ACT_MINIMIZED ? "MINIMIZED" : "RESTORED (inactive)",
               (void *)fg, (unsigned long)pid, exe[0] ? exe : "?", title);
}

static void Win_Activate(WPARAM wParam)
{
    active_t active;

    if (HIWORD(wParam) && !Win_TestNoActivate()) {
        // we don't want to act like we're active if we're minimized
        active = ACT_MINIMIZED;
    } else if (LOWORD(wParam)) {
        active = ACT_ACTIVATED;
    } else {
        active = ACT_RESTORED;
    }

    if (cls.active != active)
        win_log_activation_(active);
    CL_Activate(active);

    win.is_active = (active == ACT_ACTIVATED);

    /* Q2PRO-X 2026-08-09 — hotkey ownership follows ACTIVATION, and the two
     * helpers are named for the user-visible effect: `Win_DisableAltTab()`
     * TAKES the system-wide Alt+Tab / Alt+Enter reservation, `Win_EnableAltTab()`
     * gives it back.  The old code had these swapped, so the reservation was
     * held precisely while the game was not active and survived into other
     * applications.  Suppression is now taken only while we are the active
     * window and released on EVERY non-active transition. */
    if (active == ACT_ACTIVATED && win_noalttab->integer) {
        Win_DisableAltTab();
    } else {
        Win_EnableAltTab();
    }

    /* Same ownership rule for the low-level Win-key hook: a desktop-wide hook
     * that swallows LWIN/RWIN while another application is in front is exactly
     * the "keyboard stops working outside the game" report. */
    if (active == ACT_ACTIVATED) {
        Win_InstallWinKeyHook();
    } else {
        Win_RemoveWinKeyHook();
    }

    if ((win.flags & QVF_GAMMARAMP) && !(win.flags & QVF_DESKTOPFS)) {
        if (active == ACT_ACTIVATED) {
            SetDeviceGammaRamp(win.dc, win.gamma_cust);
        } else {
            SetDeviceGammaRamp(win.dc, win.gamma_orig);
        }
    }

    if (win.flags & QVF_FULLSCREEN) {
        if (active == ACT_ACTIVATED) {
            ShowWindow(win.wnd, SW_RESTORE);
        } else {
            ShowWindow(win.wnd, SW_MINIMIZE);
        }

        if (vid_flip_on_switch->integer) {
            if (active == ACT_ACTIVATED) {
                if (!mode_is_current(&win.dm)) {
                    ChangeDisplaySettings(&win.dm, CDS_FULLSCREEN);
                }
            } else {
                ChangeDisplaySettings(NULL, 0);
            }
        }
    }

    if (active == ACT_ACTIVATED && !Win_TestNoActivate()) {
        SetForegroundWindow(win.wnd);
        // desktop FS: bring to front (not topmost, so needs explicit raise on focus)
        if (win.flags & QVF_DESKTOPFS) {
            SetWindowPos(win.wnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        }
    }
    Win_ClipCursor();
}

static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    PKBDLLHOOKSTRUCT kb = (PKBDLLHOOKSTRUCT)lParam;
    unsigned key;

    if (nCode != HC_ACTION) {
        goto ignore;
    }

    /* Never swallow desktop input, even between focus notification and hook
     * teardown. Track transitions: async state is one event behind in LL hooks. */
    if (!win.is_active || GetForegroundWindow() != win.wnd || kb->vkCode >= 256)
        goto ignore;
    bool down = wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN;
    bool up = wParam == WM_KEYUP || wParam == WM_SYSKEYUP;
    if (!down && !up) goto ignore;
    unsigned vk = kb->vkCode;
    win_hook_down[vk] = down;
    bool blocked = win_hook_blocked[vk];
    if (down && Win_SystemKeyBlocked(win_system_key_mask, vk,
            (kb->flags & LLKHF_ALTDOWN) || win_hook_down[VK_LMENU] || win_hook_down[VK_RMENU],
            win_hook_down[VK_LCONTROL] || win_hook_down[VK_RCONTROL],
            win_hook_down[VK_LSHIFT] || win_hook_down[VK_RSHIFT],
            win_hook_down[VK_LWIN] || win_hook_down[VK_RWIN]))
        blocked = true;
    win_hook_blocked[vk] = down && blocked;
    if (blocked) return TRUE;
    /* Legacy Win-key binding interception remains independently available. */
    if (!win_disablewinkey || !win_disablewinkey->integer) goto ignore;

    switch (kb->vkCode) {
    case VK_LWIN:
        key = K_LWINKEY;
        break;
    case VK_RWIN:
        key = K_RWINKEY;
        break;
    default:
        goto ignore;
    }

    /* Both the plain and the SYS variants are handled, and every swallowed
     * DOWN is remembered so ownership changes can release it. */
    switch (wParam) {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        win.winkey_down[kb->vkCode == VK_RWIN] = true;
        Key_Event(key, true, kb->time);
        return TRUE;
    case WM_KEYUP:
    case WM_SYSKEYUP:
        win.winkey_down[kb->vkCode == VK_RWIN] = false;
        Key_Event(key, false, kb->time);
        return TRUE;
    default:
        break;
    }

ignore:
    return CallNextHookEx(NULL, nCode, wParam, lParam);
}

/* Release any Win-key DOWN this hook swallowed but whose UP it will never see,
 * so ownership can change mid-press without leaving a stuck modifier. */
static void Win_ReleaseSwallowedWinKeys(void)
{
    static const unsigned keys[2] = { K_LWINKEY, K_RWINKEY };

    for (int i = 0; i < 2; i++) {
        if (win.winkey_down[i]) {
            win.winkey_down[i] = false;
            Key_Event(keys[i], false, win.lastMsgTime);
        }
    }
}

static void Win_InstallWinKeyHook(void)
{
    if (win.kbdHook || !win.winkey_hook_wanted || win_hook_install_failed) {
        return;
    }
    for (int i = 0; i < 256; i++) {
        win_hook_down[i] = (GetAsyncKeyState(i) & 0x8000) != 0;
        win_hook_blocked[i] = false;
    }
    win.kbdHook = SetWindowsHookEx(WH_KEYBOARD_LL, LowLevelKeyboardProc,
                                   hGlobalInstance, 0);
    if (!win.kbdHook) {
        Com_EPrintf("Couldn't set low-level keyboard hook, error %#lX\n",
                    GetLastError());
        win.winkey_hook_wanted = false;
        win_hook_install_failed = true;
        for (int i = 0; i < q_countof(win_system_keys); i++)
            if (win_system_keys[i] && win_system_keys[i]->integer)
                Cvar_Set(win_system_key_names[i], "0");
        Cvar_Set("win_disablewinkey", "0");
        win_hook_install_failed = false;
    }
}

static void Win_RemoveWinKeyHook(void)
{
    if (win.kbdHook) {
        UnhookWindowsHookEx(win.kbdHook);
        win.kbdHook = NULL;
    }
    Win_ReleaseSwallowedWinKeys();
    memset(win_hook_down, 0, sizeof(win_hook_down));
    memset(win_hook_blocked, 0, sizeof(win_hook_blocked));
}

static void win_disablewinkey_changed(cvar_t *self)
{
    (void)self;
    win_system_key_mask = 0;
    for (int i = 0; i < q_countof(win_system_keys); i++)
        if (win_system_keys[i] && win_system_keys[i]->integer) win_system_key_mask |= 1u << i;
    win.winkey_hook_wanted = (win_disablewinkey && win_disablewinkey->integer) || win_system_key_mask;

    /* Only install while we are actually the active window; otherwise just
     * record the wish and let the next activation act on it. */
    if (win.winkey_hook_wanted && win.is_active) {
        Win_InstallWinKeyHook();
    } else if (!win.winkey_hook_wanted) {
        Win_RemoveWinKeyHook();
    }
}

/* Q2PRO-X 2026-08-09 — compiled Win32 input-ownership lifecycle fixture
 * (Codex full-corrective-pass review §3).  The static text guard proves the
 * SHAPE of the ownership code; this fixture proves the RUNTIME contract on the
 * actual call path: synthetic WM_ACTIVATE messages delivered to the real
 * window run the real Win_MainWndProc -> Win_Activate chain, and every claim
 * about hotkey ownership is cross-checked against the OS itself by probing
 * RegisterHotKey on the same combination (the probe can succeed if and only
 * if the game does not hold the reservation).
 *
 * Modes:
 *   core         full windowed matrix: activate/deactivate, minimize,
 *                cvar toggle while inactive, LL-hook swallow/release,
 *                a second window receiving an unrelated key while the game
 *                is inactive, and 100 focus cycles.
 *   fs_check     read-only invariant check (safe in fullscreen transitions).
 *   hold_begin   take the reservation and keep it (external probe must FAIL).
 *   hold_end     release it (external probe must succeed again).
 *   red_selftest one deliberately failing check - proves the counter can fail.
 *
 * The fixture emits `W32FIX ok:`/`W32FIX FAIL:` per assert and a final
 * `W32FIX RESULT: N asserted, M failed`; the launcher parses that line. */

static int  w32fx_asserted_, w32fx_failed_;
static volatile bool w32fx_probe_got_key_;

static void w32fx_check_(bool ok, const char *name)
{
    w32fx_asserted_++;
    if (ok) {
        Com_Printf("W32FIX ok: %s\n", name);
    } else {
        w32fx_failed_++;
        Com_Printf("W32FIX FAIL: %s\n", name);
    }
}

/* OS truth for one table entry: the combination is free exactly when an
 * independent registration of it succeeds.  Probe ids live far away from the
 * game's own ids so a probe can never disturb the state under test. */
static bool w32fx_combo_free_(int i)
{
    if (RegisterHotKey(NULL, 100 + win_hotkeys_[i].id,
                       win_hotkeys_[i].mods, win_hotkeys_[i].vk)) {
        UnregisterHotKey(NULL, 100 + win_hotkeys_[i].id);
        return true;
    }
    return false;
}

/* Environment baseline: a combo a THIRD party holds (on Windows 11 the shell
 * keeps Alt+Tab itself, so RegisterHotKey(MOD_ALT, VK_TAB) fails for every
 * process) can never be acquired by the game, and "not free" proves nothing
 * about us.  Probe the desktop once, at a moment the game owns nothing, and
 * scope the strong two-way checks to the acquirable combos. */
static bool w32fx_env_probed_;
static bool w32fx_env_free_[WIN_NUM_HOTKEYS];

/* Probe once per process, at a moment we own nothing.  If the game currently
 * holds the reservation, give it back for the duration of the probe and take
 * it again afterwards, so the caller's state is unchanged. */
static void w32fx_ensure_env_(void)
{
    bool had;

    if (w32fx_env_probed_)
        return;

    had = Win_OwnsAnyHotkey();
    if (had)
        Win_EnableAltTab();

    for (int i = 0; i < WIN_NUM_HOTKEYS; i++) {
        w32fx_env_free_[i] = w32fx_combo_free_(i);
        if (!w32fx_env_free_[i])
            Com_Printf("W32FIX env: %s is held by another process or the OS on "
                       "this desktop, so no process can reserve it; two-way "
                       "checks skip it\n", win_hotkeys_[i].label);
    }
    w32fx_env_probed_ = true;

    if (had)
        Win_DisableAltTab();
}

/* Per-hotkey mirror vs OS.  Owned => the OS must agree it is taken.  Not
 * owned => the combo must be free, but only when the environment baseline
 * proved it acquirable at all. */
static bool w32fx_ownership_consistent_(void)
{
    for (int i = 0; i < WIN_NUM_HOTKEYS; i++) {
        if (win.hotkey_owned[i]) {
            if (w32fx_combo_free_(i))
                return false;
        } else if (w32fx_env_probed_ && w32fx_env_free_[i]) {
            if (!w32fx_combo_free_(i))
                return false;
        }
    }
    return win.alttab_disabled == Win_OwnsAnyHotkey();
}

/* Every combo the environment allows must actually be owned right now. */
static bool w32fx_acquirable_owned_(void)
{
    int acquirable = 0;

    for (int i = 0; i < WIN_NUM_HOTKEYS; i++) {
        if (!w32fx_env_probed_ || !w32fx_env_free_[i])
            continue;
        acquirable++;
        if (!win.hotkey_owned[i])
            return false;
    }
    return acquirable > 0 ? Win_OwnsAnyHotkey() : true;
}

static void w32fx_activate_(bool active, bool minimized)
{
    SendMessageW(win.wnd, WM_ACTIVATE,
                 MAKEWPARAM(active ? WA_ACTIVE : WA_INACTIVE, minimized ? 1 : 0), 0);
}

static void w32fx_pump_(unsigned ms)
{
    DWORD deadline = GetTickCount() + ms;
    MSG msg;

    do {
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(5);
    } while (GetTickCount() < deadline);
}

/* Hand foreground to `target` from this thread.  Windows only grants
 * foreground to the process that already owns it, so attach to the current
 * owner's input queue for the duration of the call.  Used to make the input
 * tests independent of HOW the harness was launched: without this the game
 * may never own foreground, `SendInput` is refused by UIPI, and the input
 * assertions become environment noise instead of evidence. */
static bool w32fx_take_foreground_(HWND target)
{
    for (int attempt = 0; attempt < 4; attempt++) {
        HWND fgw = GetForegroundWindow();
        if (!fgw)
            fgw = GetShellWindow();
        if (fgw == target)
            return true;
        DWORD fg_tid = fgw ? GetWindowThreadProcessId(fgw, NULL) : 0;
        DWORD me = GetCurrentThreadId();
        if (fg_tid && fg_tid != me)
            AttachThreadInput(me, fg_tid, TRUE);
        ShowWindow(target, IsIconic(target) ? SW_RESTORE : SW_SHOW);
        LockSetForegroundWindow(LSFW_UNLOCK);
        SetWindowPos(target, HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        BringWindowToTop(target);
        SetForegroundWindow(target);
        SetActiveWindow(target);
        SetFocus(target);
        if (fg_tid && fg_tid != me)
            AttachThreadInput(me, fg_tid, FALSE);
        w32fx_pump_(80);
    }
    return GetForegroundWindow() == target;
}

static bool w32fx_send_key_(WORD vk, bool down)
{
    INPUT in;

    memset(&in, 0, sizeof(in));
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
    return SendInput(1, &in, sizeof(in)) == 1;
}

static LRESULT CALLBACK w32fx_probe_wndproc_(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && wp == VK_F13)
        w32fx_probe_got_key_ = true;
    return DefWindowProcW(h, msg, wp, lp);
}

static void w32fx_core_(void)
{
    char saved_noalttab[8], saved_winkey[8];

    Q_strlcpy(saved_noalttab, win_noalttab->string, sizeof(saved_noalttab));
    Q_strlcpy(saved_winkey, win_disablewinkey->string, sizeof(saved_winkey));

    /* Known baseline: inactive, both wishes on.  Setting the wishes while
     * inactive must itself take nothing (that IS the focus-scope contract).
     * `Cvar_UserSet` is the console origin, so the real `changed` callback
     * runs - `Cvar_Set` is FROM_CODE and would silently skip it, testing
     * nothing. */
    w32fx_activate_(false, false);
    w32fx_ensure_env_();
    Cvar_UserSet("win_noalttab", "1");
    Cvar_UserSet("win_disablewinkey", "1");
    w32fx_check_(!Win_OwnsAnyHotkey() && !win.kbdHook && w32fx_ownership_consistent_(),
                 "baseline: wishes set while inactive take no OS resource");

    /* Activation takes; the mirror must match what the OS actually granted. */
    w32fx_activate_(true, false);
    w32fx_check_(win.is_active, "activate: win.is_active follows WM_ACTIVATE");
    w32fx_check_(w32fx_acquirable_owned_(),
                 "activate: every acquirable hotkey reservation taken");
    w32fx_check_(w32fx_ownership_consistent_(), "activate: per-hotkey mirror matches the OS");
    w32fx_check_(win.kbdHook != NULL, "activate: LL Win-key hook installed while wanted");

    /* Minimize counts as non-active: everything must be given back. */
    w32fx_activate_(true, true);
    w32fx_check_(!win.is_active && !Win_OwnsAnyHotkey() && !win.kbdHook
                 && w32fx_ownership_consistent_(),
                 "minimize: reservation and hook released");

    /* Restore -> take again -> plain deactivate -> release again. */
    w32fx_activate_(true, false);
    w32fx_check_(w32fx_acquirable_owned_() && win.kbdHook != NULL
                 && w32fx_ownership_consistent_(),
                 "restore: reservation and hook re-taken");
    w32fx_activate_(false, false);
    w32fx_check_(!Win_OwnsAnyHotkey() && !win.kbdHook
                 && w32fx_ownership_consistent_(),
                 "deactivate: reservation and hook released");

    /* Cvar toggled while inactive must stay a wish (the exact defect class:
     * re-taking the desktop hotkeys from the foreground app). */
    Cvar_UserSet("win_noalttab", "0");
    Cvar_UserSet("win_noalttab", "1");
    w32fx_check_(!Win_OwnsAnyHotkey() && w32fx_ownership_consistent_(),
                 "cvar toggle while inactive takes nothing (focus-scoped)");
    w32fx_activate_(true, false);
    w32fx_check_(w32fx_acquirable_owned_() && w32fx_ownership_consistent_(),
                 "next activation honours the toggled wish");

    /* Exercise the actual production hook callback without asking Windows to
     * steal foreground or synthesizing a desktop-wide Win press.  A physical
     * SendInput path is useful extra evidence when the desktop grants it, but
     * it is not a product invariant and must not make unattended runs lie. */
    w32fx_check_(win.kbdHook != NULL, "winkey: hook present before callback test");
    {
        KBDLLHOOKSTRUCT kb;
        LRESULT down_result, up_result;

        memset(&kb, 0, sizeof(kb));
        kb.vkCode = VK_LWIN;
        kb.time = GetTickCount();
        win.winkey_down[0] = false;
        down_result = LowLevelKeyboardProc(HC_ACTION, WM_KEYDOWN, (LPARAM)&kb);
        w32fx_check_(down_result == TRUE && win.winkey_down[0],
                     "winkey: real hook callback swallows DOWN and records debt");
        up_result = LowLevelKeyboardProc(HC_ACTION, WM_KEYUP, (LPARAM)&kb);
        w32fx_check_(up_result == TRUE && !win.winkey_down[0],
                     "winkey: real hook callback swallows matching UP and clears debt");
        LowLevelKeyboardProc(HC_ACTION, WM_KEYDOWN, (LPARAM)&kb);
        w32fx_check_(win.winkey_down[0],
                     "winkey: deactivation test begins with recorded DOWN debt");
    }
    w32fx_activate_(false, false);
    w32fx_check_(!win.winkey_down[0] && !win.winkey_down[1],
                 "winkey: swallowed DOWN released on deactivation (no stuck modifier)");

    /* A second window must receive unrelated keys while the game is inactive:
     * nothing game-owned may swallow the desktop's keyboard. */
    {
        WNDCLASSW wc;
        static const wchar_t cls_name[] = L"Q2PROX_W32FIX_PROBE";
        memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc = w32fx_probe_wndproc_;
        wc.hInstance = hGlobalInstance;
        wc.lpszClassName = cls_name;
        RegisterClassW(&wc);
        HWND probe = CreateWindowExW(0, cls_name, L"w32fix probe", WS_POPUP,
                                     0, 0, 1, 1, NULL, NULL, hGlobalInstance, NULL);
        w32fx_check_(probe != NULL, "second window created");
        if (probe) {
            ShowWindow(probe, SW_SHOW);
            bool fg = w32fx_take_foreground_(probe);
            w32fx_probe_got_key_ = false;
            bool physical = false;
            if (fg) {
                bool sent = w32fx_send_key_(VK_F13, true);
                w32fx_pump_(150);
                w32fx_send_key_(VK_F13, false);
                w32fx_pump_(100);
                physical = sent && w32fx_probe_got_key_;
            }
            if (physical) {
                Com_Printf("W32FIX capability: physical foreground input delivered\n");
            } else {
                Com_Printf("W32FIX capability: physical foreground input unavailable; "
                           "using deterministic window-message boundary\n");
                w32fx_probe_got_key_ = false;
                PostMessageW(probe, WM_KEYDOWN, VK_F13, 0);
                PostMessageW(probe, WM_KEYUP, VK_F13, 0);
                w32fx_pump_(100);
            }
            w32fx_check_(w32fx_probe_got_key_,
                          "inactive game leaves unrelated F13 deliverable to second window");
            DestroyWindow(probe);
        }
        UnregisterClassW(cls_name, hGlobalInstance);
    }

    /* 100 focus cycles: the mirror must stay OS-consistent on every single
     * transition, both directions, with no leak accumulating. */
    {
        int violations = 0;
        for (int c = 0; c < 100; c++) {
            w32fx_activate_(true, false);
            if (!win.is_active || !w32fx_acquirable_owned_() || !win.kbdHook)
                violations++;
            if (!w32fx_ownership_consistent_())
                violations++;
            w32fx_activate_(false, false);
            if (win.is_active || Win_OwnsAnyHotkey() || win.kbdHook)
                violations++;
            if (!w32fx_ownership_consistent_())
                violations++;
        }
        w32fx_check_(violations == 0,
                     "100 focus cycles: OS-consistent ownership on every transition");
    }

    /* Restore the owner's settings; ending inactive with wishes restored must
     * leave the desktop clean. */
    Cvar_UserSet("win_noalttab", saved_noalttab);
    Cvar_UserSet("win_disablewinkey", saved_winkey);
    w32fx_check_(!Win_OwnsAnyHotkey() && !win.kbdHook && w32fx_ownership_consistent_(),
                 "teardown: desktop clean after cvar restore");
}

static void w32fx_fs_check_(void)
{
    bool want_keys = win_noalttab->integer && win.is_active;
    bool want_hook = win.winkey_hook_wanted && win.is_active;

    w32fx_ensure_env_();
    w32fx_check_(w32fx_ownership_consistent_(), "fs: per-hotkey mirror matches the OS");
    w32fx_check_(want_keys ? w32fx_acquirable_owned_() : !Win_OwnsAnyHotkey(),
                 "fs: reservation matches activation and wish");
    w32fx_check_(want_hook == (win.kbdHook != NULL),
                 "fs: LL hook matches activation and wish");
}

static void W32FX_Fixture_f(void)
{
    const char *mode = Cmd_Argc() > 1 ? Cmd_Argv(1) : "core";

    w32fx_asserted_ = w32fx_failed_ = 0;
    if (!win.wnd) {
        Com_Printf("W32FIX RESULT: 0 asserted, 1 failed (no window)\n");
        return;
    }

    if (!strcmp(mode, "core")) {
        if (win.flags & QVF_FULLSCREEN) {
            Com_Printf("W32FIX RESULT: 0 asserted, 1 failed (core needs windowed mode)\n");
            return;
        }
        w32fx_core_();
    } else if (!strcmp(mode, "fs_check")) {
        w32fx_fs_check_();
    } else if (!strcmp(mode, "hold_begin")) {
        w32fx_activate_(false, false);
        w32fx_ensure_env_();
        Cvar_UserSet("win_noalttab", "1");
        w32fx_activate_(true, false);
        w32fx_check_(w32fx_acquirable_owned_() && w32fx_ownership_consistent_(),
                     "hold: reservation taken and OS-consistent");
        /* Name the combos an external probe can use to see the hold. */
        for (int i = 0; i < WIN_NUM_HOTKEYS; i++)
            Com_Printf("W32FIX HOLD OWNS %s=%d\n",
                       win_hotkeys_[i].label, win.hotkey_owned[i] ? 1 : 0);
        Com_Printf("W32FIX HOLD ACTIVE\n");
    } else if (!strcmp(mode, "hold_end")) {
        w32fx_activate_(false, false);
        Cvar_UserSet("win_noalttab", "0");
        w32fx_check_(!Win_OwnsAnyHotkey() && w32fx_ownership_consistent_(),
                     "hold: reservation released and OS-consistent");
        Com_Printf("W32FIX HOLD RELEASED\n");
    } else if (!strcmp(mode, "red_selftest")) {
        w32fx_check_(false, "instrument self-test: this check MUST fail");
    } else {
        Com_Printf("usage: win32_input_lifecycle_fixture "
                   "[core|fs_check|hold_begin|hold_end|red_selftest]\n");
        return;
    }

    Com_Printf("W32FIX RESULT: %d asserted, %d failed\n",
               w32fx_asserted_, w32fx_failed_);
}

static const byte scantokey[2][96] = {
    {
//      0               1           2           3               4           5               6           7
//      8               9           A           B               C           D               E           F
        0,              K_ESCAPE,   '1',        '2',            '3',        '4',            '5',        '6',
        '7',            '8',        '9',        '0',            '-',        '=',            K_BACKSPACE,K_TAB,      // 0
        'q',            'w',        'e',        'r',            't',        'y',            'u',        'i',
        'o',            'p',        '[',        ']',            K_ENTER,    K_LCTRL,        'a',        's',        // 1
        'd',            'f',        'g',        'h',            'j',        'k',            'l',        ';',
        '\'',           '`',        K_LSHIFT,   '\\',           'z',        'x',            'c',        'v',        // 2
        'b',            'n',        'm',        ',',            '.',        '/',            K_RSHIFT,   K_KP_MULTIPLY,
        K_LALT,         K_SPACE,    K_CAPSLOCK, K_F1,           K_F2,       K_F3,           K_F4,       K_F5,       // 3
        K_F6,           K_F7,       K_F8,       K_F9,           K_F10,      K_PAUSE,        K_SCROLLOCK,K_KP_HOME,
        K_KP_UPARROW,   K_KP_PGUP,  K_KP_MINUS, K_KP_LEFTARROW, K_KP_5,     K_KP_RIGHTARROW,K_KP_PLUS,  K_KP_END,   // 4
        K_KP_DOWNARROW, K_KP_PGDN,  K_KP_INS,   K_KP_DEL,       0,          0,              K_102ND,    K_F11,
        K_F12,          0,          0,          0,              0,          0,              0,          0,          // 5
    },
    {
        0,              0,          0,          0,              0,          0,              0,          0,
        0,              0,          0,          0,              0,          0,              0,          0,          // 0
        0,              0,          0,          0,              0,          0,              0,          0,
        0,              0,          0,          0,              K_KP_ENTER, K_RCTRL,        0,          0,          // 1
        0,              0,          0,          0,              0,          0,              0,          0,
        0,              0,          0,          0,              0,          0,              0,          0,          // 2
        0,              0,          0,          0,              0,          K_KP_SLASH,     0,          K_PRINTSCREEN,
        K_RALT,         0,          0,          0,              0,          0,              0,          0,          // 3
        0,              0,          0,          0,              0,          K_NUMLOCK,      0,          K_HOME,
        K_UPARROW,      K_PGUP,     0,          K_LEFTARROW,    0,          K_RIGHTARROW,   0,          K_END,      // 4
        K_DOWNARROW,    K_PGDN,     K_INS,      K_DEL,          0,          0,              0,          0,
        0,              0,          0,          K_LWINKEY,      K_RWINKEY,  K_MENU,         0,          0,          // 5
    }
};

/* Q2PRO-X 2026-04-27: Win32 WM_CHAR Unicode plumbing for Russian /
 * non-ASCII keyboard input.
 *
 * The main window is registered Unicode (RegisterClassExW +
 * CreateWindowExW + DefWindowProcW + DispatchMessageW), so WM_CHAR /
 * WM_SYSCHAR deliver one UTF-16 code unit per message. We assemble
 * surrogate pairs into a single 32-bit codepoint, encode it as UTF-8
 * locally and hand the chunk to Key_TextEvent(). ASCII codepoints
 * pass through too — once the Unicode text path is active, WM_CHAR
 * is the single source of truth for printable characters and the
 * legacy WM_KEYDOWN ASCII synth is gated off in Key_Event() for
 * KEY_CONSOLE / KEY_MESSAGE. Other key destinations still rely on
 * the legacy synth.
 *
 * This makes Russian keyboard layouts work correctly: the Win32
 * keyboard layout switch (Win+Space, Alt+Shift, language indicator)
 * controls which codepoints land in WM_CHAR, and the engine just
 * writes them down. We never re-derive printable bytes from the
 * physical scancode in console / chat mode. */
static bool text_events_active;     /* set true after Win_Init confirms Unicode window */
static uint16_t pending_high_surrogate;

static cvar_t *cl_input_debug;
static cvar_t *cl_mouse_debug;      /* session-only: mouse transitions/failures */

extern bool Q2PROX_Win32_TextEventsActive(void);
bool Q2PROX_Win32_TextEventsActive(void)
{
    return text_events_active;
}

static void encode_codepoint_utf8(uint32_t cp, char out[5])
{
    if (cp < 0x80) {
        out[0] = (char)cp;
        out[1] = 0;
    } else if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        out[2] = 0;
    } else if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        out[3] = 0;
    } else {
        out[0] = (char)(0xF0 | (cp >> 18));
        out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[3] = (char)(0x80 | (cp & 0x3F));
        out[4] = 0;
    }
}

static void wm_char_event(WPARAM wParam)
{
    if (!text_events_active)
        return;

    uint16_t code = (uint16_t)wParam;

    /* Surrogate handling. UTF-16 high surrogates land first. */
    if (code >= 0xD800 && code <= 0xDBFF) {
        pending_high_surrogate = code;
        return;
    }

    uint32_t cp;
    if (code >= 0xDC00 && code <= 0xDFFF) {
        if (pending_high_surrogate == 0)
            return;     /* stray low surrogate */
        cp = 0x10000u
           + ((uint32_t)(pending_high_surrogate - 0xD800) << 10)
           +  (uint32_t)(code - 0xDC00);
        pending_high_surrogate = 0;
    } else {
        cp = code;
        pending_high_surrogate = 0;
    }

    /* Backspace, Tab, Enter, Escape and other control characters come
     * via WM_KEYDOWN; do not also feed them as text. */
    if (cp < 0x20 || cp == 0x7F)
        return;

    char utf8[5];
    encode_codepoint_utf8(cp, utf8);
    Key_TextEvent(utf8);

    if (cp >= 0x80 && cl_input_debug && cl_input_debug->integer >= 2)
        Com_Printf("[input] WM_CHAR cp=U+%04X\n", cp);
}

// Map from windows to quake keynums
/* Windows posts only WM_KEYUP for the plain PrintScreen key - there is no
 * WM_KEYDOWN for it at all.  Without this a bind on PrintScreen fires on
 * RELEASE (so it appears to lag by however long the key was held) or, for a
 * +command bind, never fires at all.  Completing the pair here makes the key
 * behave like every other key for everything downstream. */
static bool win_printscreen_down;

static void win_printscreen_pair(int key, bool down, unsigned time)
{
    if (key != K_PRINTSCREEN) {
        Key_Event2(key, down, time);
        return;
    }
    if (down) {
        win_printscreen_down = true;
        Key_Event2(key, true, time);
        return;
    }
    if (!win_printscreen_down)
        Key_Event2(key, true, time);    /* the DOWN Windows never sent */
    win_printscreen_down = false;
    Key_Event2(key, false, time);
}

static void legacy_key_event(WPARAM wParam, LPARAM lParam, bool down)
{
    int scancode = (lParam >> 16) & 255;
    int extended = (lParam >> 24) & 1;
    int result = 0;

    if (scancode < 96)
        result = scantokey[extended][scancode];

    if (!result) {
        Com_DPrintf("%s: unknown %sscancode %d\n",
                    __func__, extended ? "extended " : "", scancode);
        return;
    }

    // The keypad shares scan codes with navigation. Windows has already
    // resolved Num Lock and Shift in wParam. WM_CHAR supplies the text.
    if (result >= K_KP_HOME && result <= K_KP_MULTIPLY && result != K_KP_ENTER) {
        unsigned ui_key;
        if (wParam >= VK_NUMPAD0 && wParam <= VK_DIVIDE) {
            // Legacy overlay editors read printable keys directly. In
            // particular the decimal key can be a comma in this layout.
            ui_key = MapVirtualKeyW((UINT)wParam, MAPVK_VK_TO_CHAR);
            if (ui_key < 32 || ui_key > 126)
                ui_key = wParam == VK_SEPARATOR ? ',' : 0;
        } else {
            // The navigation cluster has the same scans with E0 set.
            // Its vacant centre entry also handles VK_CLEAR (NumPad 5).
            ui_key = scantokey[1][scancode];
        }
        Key_EventWithUIKey(result, ui_key, down, win.lastMsgTime);
        return;
    }
    win_printscreen_pair(result, down, win.lastMsgTime);
}

static void mouse_wheel_event(int delta)
{
    UINT lines, key;

    // FIXME: handle WHEEL_DELTA and partial scrolls...
    if (delta > 0) {
        key = K_MWHEELUP;
    } else if (delta < 0) {
        key = K_MWHEELDOWN;
    } else {
        return;
    }

    if (Key_GetDest() & KEY_CONSOLE) {
        SystemParametersInfo(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
        lines = Q_clip(lines, 1, 9);
    } else {
        lines = 1;
    }

    do {
        Key_Event(key, true, win.lastMsgTime);
        Key_Event(key, false, win.lastMsgTime);
    } while (--lines);
}

static void mouse_hwheel_event(int delta)
{
    UINT key;

    // FIXME: handle WHEEL_DELTA and partial scrolls...
    if (delta > 0) {
        key = K_MWHEELRIGHT;
    } else if (delta < 0) {
        key = K_MWHEELLEFT;
    } else {
        return;
    }

    Key_Event(key, true, win.lastMsgTime);
    Key_Event(key, false, win.lastMsgTime);
}

// returns TRUE if mouse cursor inside client area
static BOOL check_cursor_pos(void)
{
    POINT pt;

    if (win.mouse.grabbed)
        return TRUE;

    if (!GetCursorPos(&pt))
        return FALSE;

    return PtInRect(&win.screen_rc, pt);
}

#define BTN_DN(i)   BIT((i) * 2 + 0)
#define BTN_UP(i)   BIT((i) * 2 + 1)

static void raw_mouse_event(const RAWMOUSE *rm)
{
    int i;

    if (!check_cursor_pos()) {
        // cursor is over non-client area
        // perform just button up actions
        for (i = 0; i < MOUSE_BUTTONS; i++) {
            if (rm->usButtonFlags & BTN_UP(i)) {
                Key_Event(K_MOUSE1 + i, false, win.lastMsgTime);
            }
        }
        return;
    }

    if (rm->usButtonFlags) {
        // perform button actions
        for (i = 0; i < MOUSE_BUTTONS; i++) {
            if (rm->usButtonFlags & BTN_DN(i)) {
                Key_Event(K_MOUSE1 + i, true, win.lastMsgTime);
            }
            if (rm->usButtonFlags & BTN_UP(i)) {
                Key_Event(K_MOUSE1 + i, false, win.lastMsgTime);
            }
        }

        if (rm->usButtonFlags & RI_MOUSE_WHEEL) {
            mouse_wheel_event((short)rm->usButtonData);
        }

        if (rm->usButtonFlags & RI_MOUSE_HWHEEL) {
            mouse_hwheel_event((short)rm->usButtonData);
        }
    }

    if ((rm->usFlags & (MOUSE_MOVE_RELATIVE | MOUSE_MOVE_ABSOLUTE)) == MOUSE_MOVE_RELATIVE) {
        // Q2PRO-X OLED: the previous version of this code assumed raw mouse
        // deltas only fire while the cursor is grabbed, but WM_INPUT is
        // registered on the window once at init and delivers on EVERY mouse
        // motion regardless of grab state (the legacy WM_MOUSEMOVE path
        // fires in parallel). When the server browser / menus are open the
        // cursor is ungrabbed but raw input still bubbles up, and without
        // a jitter filter here every sub-pixel sensor dance was counted as
        // user activity — which kept `last_user_activity` perpetually
        // refreshed and meant idle-screen protection never triggered.
        //
        // Fix: only count raw input as activity while the cursor is actually
        // grabbed (= user is in gameplay mode). When ungrabbed, WM_MOUSEMOVE
        // already handles activity reporting with its 3-pixel jitter filter.
        if (win.mouse.grabbed &&
            (rm->lLastX != 0 || rm->lLastY != 0)) {
            SCR_NotifyUserActivity();
            /* NOTE: intentionally NOT calling DP_NotifyActivity()
             * here. The demo-player autohide uses 5-second
             * thresholds — short enough that unfiltered raw-input
             * sensor noise (±1-pixel deltas the mouse delivers even
             * when the physical device is motionless) would reset
             * the idle timer every frame and the bar would never
             * hide. The WM_MOUSEMOVE path below (3-pixel jitter
             * filter + warp-echo filter) is authoritative for DP. */
        }
        win.mouse.mx += rm->lLastX;
        win.mouse.my += rm->lLastY;
    }
}

static void raw_input_event(HRAWINPUT handle)
{
    BYTE buffer[64];
    UINT len, ret;
    PRAWINPUT ri;

    len = sizeof(buffer);
    ret = GetRawInputData(handle, RID_INPUT, buffer, &len, sizeof(RAWINPUTHEADER));
    if (ret == (UINT)-1) {
        Com_EPrintf("GetRawInputData failed with error %#lx\n", GetLastError());
        return;
    }

    ri = (PRAWINPUT)buffer;
    if (ri->header.dwType == RIM_TYPEMOUSE) {
        raw_mouse_event(&ri->data.mouse);
    }
}

static int get_window_dpi(void)
{
    if (win.GetDpiForWindow) {
        int dpi = win.GetDpiForWindow(win.wnd);
        if (dpi)
            return dpi;
    }
    return USER_DEFAULT_SCREEN_DPI;
}

static void pos_changing_event(HWND wnd, WINDOWPOS *pos)
{
    LONG style;
    RECT rc;
    int dpi;

    if (win.flags & (QVF_FULLSCREEN | QVF_DESKTOPFS))
        return;

    if (pos->flags & SWP_NOSIZE)
        return;

    style = GetWindowLong(wnd, GWL_STYLE);
    dpi = get_window_dpi();

    // calculate size of non-client area
    rc.left = 0;
    rc.top = 0;
    rc.right = MulDiv(320, dpi, USER_DEFAULT_SCREEN_DPI);
    rc.bottom = MulDiv(240, dpi, USER_DEFAULT_SCREEN_DPI);

    AdjustWindowRect(&rc, style, FALSE);

    // don't allow too small size
    pos->cx = max(pos->cx, rc.right - rc.left);
    pos->cy = max(pos->cy, rc.bottom - rc.top);
}

static void pos_changed_event(HWND wnd, const WINDOWPOS *pos)
{
    RECT rc;

    // get window position
    GetWindowRect(wnd, &rc);
    win.rc.x = rc.left;
    win.rc.y = rc.top;

    // get size of client area
    GetClientRect(wnd, &rc);
    win.rc.width = rc.right - rc.left;
    win.rc.height = rc.bottom - rc.top;

    // get rectangle of client area in screen coordinates
    MapWindowPoints(wnd, NULL, (POINT *)&rc, 2);
    win.screen_rc = rc;
    win.center_x = (rc.right + rc.left) / 2;
    win.center_y = (rc.top + rc.bottom) / 2;

    // set mode_changed flags unless in full screen or desktop fullscreen
    if (win.flags & (QVF_FULLSCREEN | QVF_DESKTOPFS))
        return;

    if (!pos) {
        win.mode_changed |= MODE_STYLE;
        return;
    }

    if (!(pos->flags & SWP_NOSIZE))
        win.mode_changed |= MODE_SIZE;

    if (!(pos->flags & SWP_NOMOVE))
        win.mode_changed |= MODE_POS;
}

// main window procedure
static LRESULT WINAPI Win_MainWndProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    switch (uMsg) {
    case WM_DISPLAYCHANGE:
        win_hdr_event_counts.display_change++;
        break;
    case WM_DPICHANGED:
        win_hdr_event_counts.dpi_change++;
        break;
    case WM_SIZE:
        win_hdr_event_counts.size++;
        break;
    case WM_WINDOWPOSCHANGED:
        win_hdr_event_counts.window_pos_change++;
        break;
    default:
        break;
    }

    switch (uMsg) {
    case WM_MOUSEMOVE:
        if (win.mouse.initialized) {
            int mx = (short)LOWORD(lParam);
            int my = (short)HIWORD(lParam);
            UI_MouseEvent(mx, my);
            MH_MouseEvent(mx, my);
            ModUI_MouseEvent(mx, my);
            SB_MouseEvent(mx, my);
            CB_MouseEvent(mx, my);
            CTO_MouseEvent(mx, my);
            Con_MouseEvent(mx, my);
            DB_MouseEvent(mx, my);
            GS_MouseEvent(mx, my);
            DP_MouseEvent(mx, my);
            OnlineMusic_OverlayMouseEvent(mx, my);
            LH_HudMouseEvent(mx, my);
            OTH_HudMouseEvent(mx, my);
            DP_StripHudMouseEvent(mx, my);
            PBH_HudMouseEvent(mx, my);
            /* Q2PRO-X 1.5 Network God — the same manual broadcast: there is
             * no generic overlay registry, so every participant is routed
             * explicitly or its cursor silently stops tracking. */
            CL_NetworkGod_HudMouseEvent(mx, my);
            CL_NetworkGod_OverlayMouseEvent(mx, my);
            CL_AvfxSurfaceDrawing_MouseEvent(mx, my);
            CL_AvfxSurfaceVolumes_MouseEvent(mx, my);
            // Q2PRO-X OLED: treat mouse motion as user activity only when
            // (a) this event is NOT the echo of our own Win_WarpMouse
            //     SetCursorPos (menu open etc.), and
            // (b) the cursor has actually moved more than a few pixels from
            //     the last "counted" position — this filters out optical
            //     mouse / touchpad sensor jitter that would otherwise keep
            //     last_user_activity perpetually refreshed and prevent the
            //     idle dim from ever activating.
            #define OLED_ACTIVITY_MOTION_PX 3
            if (win.warp_ignore_pending &&
                mx == win.warp_ignore_x && my == win.warp_ignore_y) {
                win.warp_ignore_pending = false;
                // Warp echo is our reference reset — treat the warp target
                // as the new "counted" position so a one-pixel jitter after
                // the warp does not immediately count as activity.
                win.activity_ref_mx = mx;
                win.activity_ref_my = my;
                win.activity_ref_valid = true;
            } else if (!win.activity_ref_valid) {
                // First WM_MOUSEMOVE after startup / reset — record the
                // position without counting it as activity.
                win.activity_ref_mx = mx;
                win.activity_ref_my = my;
                win.activity_ref_valid = true;
            } else {
                int dx = mx - win.activity_ref_mx;
                int dy = my - win.activity_ref_my;
                if (dx < 0) dx = -dx;
                if (dy < 0) dy = -dy;
                if (dx >= OLED_ACTIVITY_MOTION_PX ||
                    dy >= OLED_ACTIVITY_MOTION_PX) {
                    SCR_NotifyUserActivity();
                    /* Intentionally NOT calling DP_NotifyActivity()
                     * from the mouse path. The demo-player autohide
                     * timer is keyboard-only; any real user keystroke
                     * wakes it. Letting mouse motion reset it made
                     * the timer impossible to expire in practice. */
                    win.activity_ref_mx = mx;
                    win.activity_ref_my = my;
                }
            }
            #undef OLED_ACTIVITY_MOTION_PX
        }
        break;

    case WM_HOTKEY:
        return FALSE;

    case WM_INPUT:
        if (wParam == RIM_INPUT && win.mouse.initialized)
            raw_input_event((HRAWINPUT)lParam);
        break;

    case WM_CLOSE:
        PostQuitMessage(0);
        return FALSE;

    case WM_ACTIVATE:
        Win_Activate(wParam);
        break;

    case WM_WINDOWPOSCHANGING:
        pos_changing_event(hWnd, (WINDOWPOS *)lParam);
        break;

    case WM_WINDOWPOSCHANGED:
        pos_changed_event(hWnd, (WINDOWPOS *)lParam);
        return FALSE;

    case WM_STYLECHANGED:
    case WM_THEMECHANGED:
        pos_changed_event(hWnd, NULL);
        break;

    case WM_SYSCOMMAND:
        switch (wParam & 0xFFF0) {
        case SC_SCREENSAVE:
            return FALSE;
        case SC_MAXIMIZE:
            if (win_noborder->integer)
                break; // default maximize
            if (!vid_fullscreen->integer)
                VID_ToggleFullscreen();
            return FALSE;
        }
        break;

    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        legacy_key_event(wParam, lParam, true);
        return FALSE;

    case WM_KEYUP:
    case WM_SYSKEYUP:
        legacy_key_event(wParam, lParam, false);
        return FALSE;

    case WM_SYSCHAR:
    case WM_CHAR:
        wm_char_event(wParam);
        return FALSE;

    case WM_INPUTLANGCHANGE:
        /* Q2PRO-X 2026-04-27: defer to DefWindowProcW so the per-thread
         * keyboard layout actually changes; only log the new HKL when
         * cl_input_debug is on. We reset any in-flight surrogate state
         * because a layout switch may interrupt mid-pair entry. */
        pending_high_surrogate = 0;
        if (cl_input_debug && cl_input_debug->integer >= 1) {
            HKL hkl = (HKL)lParam;
            char klid[KL_NAMELENGTH];
            klid[0] = 0;
            GetKeyboardLayoutNameA(klid);
            Com_Printf("[input] WM_INPUTLANGCHANGE hkl=%p klid=%s\n",
                       (void *)hkl, klid);
        }
        break;

    case WM_ERASEBKGND:
        if (win.flags & (QVF_FULLSCREEN | QVF_DESKTOPFS))
            return FALSE;
        break;

    case WM_DPICHANGED:
        win.mode_changed |= MODE_SIZE;
        break;

    default:
        break;
    }

    /* Q2PRO-X 2026-04-27: explicit Unicode default proc — the main
     * window class is now registered Unicode, and DefWindowProcA
     * would lossily round-trip WM_CHAR text through ACP. */
    return DefWindowProcW(hWnd, uMsg, wParam, lParam);
}

/*
============
Win_PumpEvents
============
*/
void Win_PumpEvents(void)
{
    MSG        msg;

    win.lastMsgTime = Sys_Milliseconds();
    /* Q2PRO-X 2026-04-27: PeekMessageW + DispatchMessageW so WM_CHAR
     * stays Unicode all the way to the window proc. PeekMessageA on a
     * Unicode window converts text messages through ACP and we lose
     * the per-thread keyboard-layout codepoint. */
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            Com_Quit(NULL, ERR_DISCONNECT);
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // Q2PRO-X OLED follow-up: poll OLED cursor suppression state and
    // reapply cursor visibility if it changed. This is the only place the
    // Win32 layer learns about OLED state, which keeps cross-platform
    // `screen.c` free of direct Win32 calls. Cheap: one branch when state
    // is unchanged, otherwise a single helper call.
    {
        bool want = SCR_OledCursorSuppressed();
        if (want != win.cursor_hidden_by_oled) {
            win.cursor_hidden_by_oled = want;
            Win_ApplyCursorVisibility();
        }
    }

    /* Keep vid_windowed / vid_fullscreen_type coherent with legacy state
     * after Alt+Enter, console changes, or script-driven mode switches.
     * Cheap per-frame check — no-op when already in sync. */
    vid_mode_reverse_sync();

    if (win.mode_changed) {
        if (win.mode_changed & MODE_REPOSITION) {
            Win_SetPosition();
        }
        if (win.mode_changed & (MODE_SIZE | MODE_POS | MODE_STYLE)) {
            VID_SetGeometry(&win.rc);
        }
        if (win.mode_changed & MODE_SIZE) {
            Win_ModeChanged();
        }
        win.mode_changed = 0;
    }
    Win_ClipCursor();
    Win_MouseAccelService();
}

void win_hdr_get_event_counts(win_hdr_event_counts_t *out)
{
    if (out)
        *out = win_hdr_event_counts;
}

void win_hdr_pump_transition_events(void)
{
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            /* Preserve quit for the ordinary outer pump.  A nested display
             * settle must never consume lifecycle authority. */
            PostQuitMessage((int)msg.wParam);
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

static void win_style_changed(cvar_t *self)
{
    if (win.wnd && !(win.flags & (QVF_FULLSCREEN | QVF_DESKTOPFS))) {
        win.mode_changed |= MODE_REPOSITION;
    }
}

/*
============
Win_Init
============
*/
void Win_Init(void)
{
    WNDCLASSEXW wc;

    /* Q2PRO-X 2026-04-27: register the diagnostic cvar early so the
     * Win_Init / WM_INPUTLANGCHANGE / WM_CHAR debug prints behave
     * predictably regardless of registration order. Not archived. */
    cl_input_debug = Cvar_Get("cl_input_debug", "0", 0);
    /* Q2PRO-X 1.6: the one control for the `window activation:` and
     * `sync mode:` console diagnostics.  Session-only: registered with no
     * flags and classified in the session-only registry, so it is never
     * archived and never enters a config or a preset. */
    vid_activation_debug = Cvar_Get("vid_activation_debug", "0", 0);
    /* Mouse backend/acceleration/recentre transitions and failures.  Never a
     * per-frame line; session-only through the registry like the above. */
    cl_mouse_debug = Cvar_Get("cl_mouse_debug", "0", 0);

    pending_high_surrogate = 0;

    // register variables
    vid_flip_on_switch = Cvar_Get("vid_flip_on_switch", "0", 0);
    vid_hwgamma = Cvar_Get("vid_hwgamma", "0", CVAR_REFRESH);
    vid_desktop_fullscreen = Cvar_Get("vid_desktop_fullscreen", "1", CVAR_ARCHIVE | CVAR_REFRESH | CVAR_Q2PROXCFG_GLOBAL);
    /* Desktop-fullscreen presentation policy: -1 exact (default), 0 automatic
     * fast-Alt-Tab compatibility on deep-color native WGL, >0 manual diagnostic
     * margin. The stable -1/0 choices are exposed in the guided video menus. */
    vid_desktop_fullscreen_margin = Cvar_Get("vid_desktop_fullscreen_margin", "-1", CVAR_ARCHIVE | CVAR_REFRESH | CVAR_Q2PROXCFG_GLOBAL);
    /* -1 and 0 are supported display modes and stay persistent.  A manual
     * POSITIVE margin is a diagnostic aid, so it lives for one session only
     * (Codex 2026-08-09, mixed-use split). */
    vid_desktop_fullscreen_margin_debug =
        Cvar_Get("vid_desktop_fullscreen_margin_debug", "0", 0);
    if (vid_desktop_fullscreen_margin->integer > 0) {
        if (!Cmd_FromConfig())
            Cvar_SetInteger(vid_desktop_fullscreen_margin_debug,
                            vid_desktop_fullscreen_margin->integer, FROM_CODE);
        Cvar_SetInteger(vid_desktop_fullscreen_margin, -1, FROM_CODE);
    }
    // Q2PRO-X: pillarbox/aspect-preserving desktop fullscreen.
    // 0 = fill (current borderless behavior), 1 = preserve selected mode aspect with black bars.
    // No CVAR_REFRESH: scr_present is recomputed every frame, no vid_restart needed.
    vid_desktop_fullscreen_fit = Cvar_Get("vid_desktop_fullscreen_fit", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    // Q2PRO-X: user-friendly mode pickers. Cvars are saved in baseq2/q2pro-x/q2pro-x.cfg
    // (autosaved when "autosave config" is on); changing them recomputes the matching
    // vid_fullscreen index against vid_modelist, so the menu stays in sync with the
    // monitor's actually-supported modes. The _list cvars are populated from
    // EnumDisplaySettings inside Win_GetModeList().
    //
    // Defaults are intentionally empty: on a fresh install (or for users upgrading
    // from a build before round 2), the legacy vid_fullscreen / vid_modelist mechanism
    // owns the mode and the picker stays inactive until the user explicitly chooses
    // a value from the menu. Win_ApplyVidPicker early-returns when vid_resolution is
    // empty, so no override happens.
    vid_resolution      = Cvar_Get("vid_resolution",      "", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    vid_refresh         = Cvar_Get("vid_refresh",         "", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    vid_resolution_list = Cvar_Get("vid_resolution_list", "desktop", CVAR_ROM);
    vid_refresh_list    = Cvar_Get("vid_refresh_list",    "max",     CVAR_ROM);
    vid_resolution->changed = vid_resolution_changed;
    vid_refresh->changed    = vid_refresh_changed;
    // Two user-facing display mode controls.
    vid_windowed = Cvar_Get("vid_windowed", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    vid_fullscreen_type = Cvar_Get("vid_fullscreen_type", "desktop", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    vid_windowed->changed = vid_windowed_changed;
    vid_fullscreen_type->changed = vid_fullscreen_type_changed;
    vid_mode_bootstrap_legacy();
    win_noalttab = Cvar_Get("win_noalttab", "0", CVAR_ARCHIVE);
    win_noalttab->changed = win_noalttab_changed;
    win_disablewinkey = Cvar_Get("win_disablewinkey", "0", 0);
    win_disablewinkey->changed = win_disablewinkey_changed;
    for (int i = 0; i < q_countof(win_system_keys); i++) {
        win_system_keys[i] = Cvar_Get(win_system_key_names[i], "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
        win_system_keys[i]->changed = win_disablewinkey_changed;
    }
    win_noresize = Cvar_Get("win_noresize", "0", 0);
    win_noresize->changed = win_style_changed;
    win_notitle = Cvar_Get("win_notitle", "0", 0);
    win_notitle->changed = win_style_changed;
    win_alwaysontop = Cvar_Get("win_alwaysontop", "0", 0);
    win_alwaysontop->changed = win_style_changed;
    win_noborder = Cvar_Get("win_noborder", "0", 0);
    win_noborder->changed = win_style_changed;

    win_disablewinkey_changed(win_disablewinkey);

    win.GetDpiForWindow = (PVOID)GetProcAddress(GetModuleHandle("user32"), "GetDpiForWindow");

    // register the frame class
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = Win_MainWndProc;
    wc.hInstance = hGlobalInstance;
    wc.hIcon = LoadImage(hGlobalInstance, MAKEINTRESOURCE(IDI_APP),
                         IMAGE_ICON, 32, 32, LR_CREATEDIBSECTION);
    wc.hIconSm = LoadImage(hGlobalInstance, MAKEINTRESOURCE(IDI_APP),
                           IMAGE_ICON, 16, 16, LR_CREATEDIBSECTION);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = GetStockObject(BLACK_BRUSH);
    /* Q2PRO-X 2026-04-27: Unicode class so WM_CHAR delivers UTF-16
     * code units. The pretty title is built as wide directly from the
     * PRODUCT macro. */
    wc.lpszClassName = WINDOW_CLASS_NAME_W;

    if (!RegisterClassExW(&wc)) {
        Com_Error(ERR_FATAL, "Couldn't register main window class");
    }

    // create the window
    {
        wchar_t title_w[64];
        const char *title = PRODUCT;
        int n = 0;
        for (; n < (int)q_countof(title_w) - 1 && title[n]; n++)
            title_w[n] = (unsigned char)title[n];
        title_w[n] = 0;
        win.wnd = CreateWindowExW(0, WINDOW_CLASS_NAME_W, title_w,
                                  0, 0, 0, 0, 0, NULL,
                                  NULL, hGlobalInstance, NULL);
    }
    if (!win.wnd) {
        Com_Error(ERR_FATAL, "Couldn't create main window");
    }
    text_events_active = IsWindowUnicode(win.wnd) ? true : false;

    if (cl_input_debug->integer >= 1) {
        char klid[KL_NAMELENGTH];
        klid[0] = 0;
        GetKeyboardLayoutNameA(klid);
        Com_Printf("[input] Win_Init: GetACP=%u IsWindowUnicode=%d "
                   "text_events_active=%d initial_klid=%s\n",
                   (unsigned)GetACP(),
                   IsWindowUnicode(win.wnd) ? 1 : 0,
                   text_events_active ? 1 : 0,
                   klid);
    }

    win.dc = GetDC(win.wnd);
    if (!win.dc) {
        Com_Error(ERR_FATAL, "Couldn't get DC of the main window");
    }

    // init gamma ramp
    if (vid_hwgamma->integer) {
        if (GetDeviceGammaRamp(win.dc, win.gamma_orig)) {
            Com_DPrintf("...enabling hardware gamma\n");
            win.flags |= QVF_GAMMARAMP;
            memcpy(win.gamma_cust, win.gamma_orig, sizeof(win.gamma_cust));
        } else {
            Com_DPrintf("...hardware gamma not supported\n");
            Cvar_Set("vid_hwgamma", "0");
        }
    }

    Cmd_AddCommand("win32_input_lifecycle_fixture", W32FX_Fixture_f);
    Cmd_AddCommand("mouse_info", MouseInfo_f);
    Cmd_AddCommand("mouse_lifecycle_fixture", MouseLifecycleFixture_f);
}

/*
============
Win_Shutdown
============
*/
void Win_Shutdown(void)
{
    Win_UpdateCursorClipState(&win_cursor_clip, win.wnd, false, false,
        false, true, &win.screen_rc);
    Cmd_RemoveCommand("win32_input_lifecycle_fixture");
    Cmd_RemoveCommand("mouse_info");
    Cmd_RemoveCommand("mouse_lifecycle_fixture");

    // Round 4d safety net: if the OLED idle state machine had the
    // monitor in DPMS standby at the moment we started tearing down
    // (crash, Alt-F4 mid-HOLD_DARK, explicit quit), make sure the
    // display is woken before we exit the process. Posting an
    // unconditional wake is cheap, idempotent, and guarantees the
    // user never ends up with a dark monitor and no running game.
    PostMessage(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER, (LPARAM)-1);

    if (win.flags & QVF_GAMMARAMP) {
        SetDeviceGammaRamp(win.dc, win.gamma_orig);
    }

    /* Q2PRO-X 2026-08-09 — give the OS back everything we took, BEFORE the
     * window and its owning thread go away.  Without this an Alt+Tab /
     * Alt+Enter reservation taken while inactive outlived the process and the
     * user's keyboard kept opening menus after the game closed. */
    Win_EnableAltTab();
    Win_RemoveWinKeyHook();

    if (win.dc) {
        ReleaseDC(win.wnd, win.dc);
    }

    if (win.wnd) {
        DestroyWindow(win.wnd);
    }

    UnregisterClassW(WINDOW_CLASS_NAME_W, hGlobalInstance);
    text_events_active = false;

    if (win.kbdHook) {
        /* Belt and braces: `Win_RemoveWinKeyHook()` above normally cleared it. */
        UnhookWindowsHookEx(win.kbdHook);
        win.kbdHook = NULL;
    }

    if (win.flags & QVF_FULLSCREEN) {
        ChangeDisplaySettings(NULL, 0);
    }

    memset(&win, 0, sizeof(win));
}

/*
===============================================================================

MOUSE

===============================================================================
*/

/* cl_mouse_debug: transitions and failures only.  At most one line per second
 * per kind, so a call that keeps failing under its own retry cannot flood. */
enum { WIN_MDBG_STATE, WIN_MDBG_ACCEL, WIN_MDBG_CURSOR, WIN_MDBG_KINDS };

static void win_mouse_debug(int kind, const char *fmt, ...) q_printf(2, 3);
static void win_mouse_debug(int kind, const char *fmt, ...)
{
    static unsigned last[WIN_MDBG_KINDS], dropped[WIN_MDBG_KINDS];
    static bool printed[WIN_MDBG_KINDS];
    char buf[MAXPRINTMSG];
    va_list argptr;
    unsigned now;

    if (!cl_mouse_debug || !cl_mouse_debug->integer)
        return;
    now = Sys_Milliseconds();
    if (printed[kind] && now - last[kind] < 1000) {
        dropped[kind]++;
        return;
    }
    va_start(argptr, fmt);
    Q_vsnprintf(buf, sizeof(buf), fmt, argptr);
    va_end(argptr);
    if (dropped[kind])
        Com_Printf("[mouse] %s (+%u similar lines suppressed)\n", buf, dropped[kind]);
    else
        Com_Printf("[mouse] %s\n", buf);
    printed[kind] = true;
    last[kind] = now;
    dropped[kind] = 0;
}

/* Arm the OLED warp-echo filter at the client point the placement itself put
 * the cursor (never a later user position), and only for an accepted
 * placement: a refused SetCursorPos produces no echo. */
static void win_mouse_placed(win_warp_result_t r, const char *why)
{
    const win_mouse_legacy_t *st = &win_mouse_legacy;
    POINT client = st->last_anchor;

    switch (r) {
    case WIN_WARP_NONE:
        return;
    case WIN_WARP_FAILED:
        win_mouse_debug(WIN_MDBG_CURSOR, "%s: SetCursorPos(%ld,%ld) failed (error %lu); "
                        "no movement assumed", why, st->last_target.x,
                        st->last_target.y, st->last_error);
        return;
    case WIN_WARP_CLIPPED:
        win_mouse_debug(WIN_MDBG_CURSOR, "%s: %ld,%ld is outside the cursor clip; placed "
                        "on its edge at %ld,%ld", why, st->last_target.x, st->last_target.y,
                        st->last_anchor.x, st->last_anchor.y);
        break;
    case WIN_WARP_MOVED:
        win_mouse_debug(WIN_MDBG_CURSOR, "%s: placed at %ld,%ld, read back at %ld,%ld; the "
                        "difference counts as movement", why, st->last_anchor.x,
                        st->last_anchor.y, st->last_actual.x, st->last_actual.y);
        break;
    case WIN_WARP_MISPLACED:
        client = st->last_actual;
        win_mouse_debug(WIN_MDBG_CURSOR, "%s: %ld,%ld is on no monitor; the cursor went to "
                        "%ld,%ld, measuring from there", why, st->last_anchor.x,
                        st->last_anchor.y, st->last_actual.x, st->last_actual.y);
        break;
    case WIN_WARP_UNVERIFIED:
        win_mouse_debug(WIN_MDBG_CURSOR, "%s: cursor position unreadable after the move "
                        "(error %lu); next frame starts from where it is", why,
                        st->last_error);
        break;
    case WIN_WARP_OK:
        break;
    }
    if (win.wnd && ScreenToClient(win.wnd, &client)) {
        win.warp_ignore_pending = true;
        win.warp_ignore_x = client.x;
        win.warp_ignore_y = client.y;
    }
}

static void win_mouse_place_cursor(int x, int y, const char *why)
{
    win_mouse_placed(Win_MouseSetCursor(&win_mouse_legacy, x, y), why);
}

// Called when the window gains focus or changes in some way
static void Win_ClipCursor(void)
{
    RECT previous = win_cursor_clip.rect;
    bool was_applied = win_cursor_clip.applied;
    Win_UpdateCursorClipState(&win_cursor_clip, win.wnd,
        cls.active == ACT_ACTIVATED, (win.flags & (QVF_FULLSCREEN | QVF_DESKTOPFS)) != 0,
        win.mouse.grabbed, !win.mouse.initialized || Win_TestNoActivate(), &win.screen_rc);
    /* Preserve the legacy mouse origin on a real geometry change, but never
     * recenter a menu cursor or a repair of an unchanged clipping rectangle. */
    if (was_applied && win_cursor_clip.applied && win.mouse.grabbed &&
        !EqualRect(&previous, &win_cursor_clip.rect))
        win_mouse_place_cursor(win.center_x, win.center_y, "geometry recentre");
}

// Q2PRO-X OLED follow-up: central cursor visibility helper. All cursor
// hide/show decisions go through this function so that the Windows
// ShowCursor reference counter stays balanced regardless of whether the
// hide is requested by the grab path, the OLED idle-dim path, or both.
//
// Desired visibility: visible iff the cursor is NOT grabbed AND OLED has
// NOT requested suppression. If grab and OLED both want it hidden, the
// helper still only drops the counter once; if one of them releases, the
// counter stays hidden until the other releases too.
static bool Win_CursorShouldBeHidden(void)
{
    if (win.mouse.grabbed)
        return true;
    if (win.cursor_hidden_by_oled)
        return true;
    return false;
}

static void Win_ApplyCursorVisibility(void)
{
    bool want_hidden = Win_CursorShouldBeHidden();

    if (want_hidden == win.cursor_currently_hidden)
        return;
    if (want_hidden) {
        while (ShowCursor(FALSE) >= 0) {
        }
    } else {
        while (ShowCursor(TRUE) < 0) {
        }
    }
    win.cursor_currently_hidden = want_hidden;
}

// Called when the window gains focus
static void Win_AcquireMouse(void)
{
    if (!Win_TestNoActivate() && GetForegroundWindow() == win.wnd)
        win_mouse_place_cursor(win.center_x, win.center_y, "grab recentre");
    Win_ClipCursor();
    if (!Win_TestNoActivate() && GetForegroundWindow() == win.wnd)
        SetCapture(win.wnd);
    // Grabbed flag must already be true before this call so the helper
    // reads the right desired-state. Win_GrabMouse guarantees that.
    Win_ApplyCursorVisibility();
}

// Called when the window loses focus
static void Win_DeAcquireMouse(void)
{
    if (GetCapture() == win.wnd)
        ReleaseCapture();
    Win_ClipCursor();

    // Same contract: grabbed flag must already be false here. If OLED is
    // still suppressing the cursor, Win_ApplyCursorVisibility keeps it
    // hidden; otherwise it reveals it.
    Win_ApplyCursorVisibility();
}

/* Q2PRO-X: cached pointer to cl_mouse_behavior_mode. Looked up lazily the
 * first time Win_GetMouseMotion is called so registration order between
 * windows/client.c and client/input.c doesn't matter. When the mode is
 * 1 (r1q2) and m_directinput is 0 the raw-input accumulator is ignored and
 * we poll the cursor position against the window centre the same way
 * R1Q2's non-DirectInput path did on Windows. */
static cvar_t *win_mouse_behavior_mode;
static cvar_t *win_m_directinput;
static cvar_t *win_m_fixaccel;
static int     win_last_mouse_mode = -1;  /* effective source, see win_mouse_source_names */

/* What each effective source really reads.  m_directinput 1 and 2 select the
 * SAME Raw Input source: there is no DirectInput implementation. */
static const char *const win_mouse_source_names[] = {
    "Q2PRO-X Raw Input",
    "R1Q2 legacy cursor (Windows pointer position, recentred)",
    "R1Q2 Raw Input (m_directinput 1 and 2 are the same source)"
};

/* Source the current cvars select: 0 = Q2PRO-X Raw Input, 1 = R1Q2 legacy
 * cursor, 2 = R1Q2 Raw Input. */
static int win_mouse_selected_source(void)
{
    if (!win_mouse_behavior_mode)
        win_mouse_behavior_mode = Cvar_FindVar("cl_mouse_behavior_mode");
    if (!win_m_directinput)
        win_m_directinput = Cvar_FindVar("m_directinput");
    if (!win_m_fixaccel)
        win_m_fixaccel = Cvar_FindVar("m_fixaccel");

    if (!win_mouse_behavior_mode || win_mouse_behavior_mode->integer != 1)
        return 0;
    return (win_m_directinput && win_m_directinput->integer) ? 2 : 1;
}

static bool win_mouse_fixaccel_wanted(void)
{
    return win.mouse.initialized && win.mouse.grabbed && win_last_mouse_mode == 1 &&
        win_mouse_selected_source() == 1 && win_m_fixaccel && win_m_fixaccel->integer;
}

/* m_fixaccel on the legacy cursor path: suppress Windows acceleration while
 * playing, give the user's setting back otherwise.  Bookkeeping follows the
 * real SystemParametersInfo result (mouse_input.h). */
static void win_mouse_accel_update(bool want, bool force)
{
    const win_mouse_accel_t *st = &win_mouse_accel;
    const int *s = st->saved;

    switch (Win_MouseAccel_Update(&win_mouse_accel, want, force, Sys_Milliseconds())) {
    case WIN_ACCEL_EV_NONE:
        break;
    case WIN_ACCEL_EV_APPLIED:
        win_mouse_debug(WIN_MDBG_ACCEL, "m_fixaccel: Windows acceleration turned off for "
                        "play (user setting %d,%d,%d saved)", s[0], s[1], s[2]);
        break;
    case WIN_ACCEL_EV_ALREADY_OFF:
        win_mouse_debug(WIN_MDBG_ACCEL, "m_fixaccel: Windows acceleration is already off; "
                        "nothing changed");
        break;
    case WIN_ACCEL_EV_REASSERTED:
        win_mouse_debug(WIN_MDBG_ACCEL, "m_fixaccel: another program set Windows "
                        "acceleration to %d,%d,%d during play; turned off again, that "
                        "value is restored later", s[0], s[1], s[2]);
        break;
    case WIN_ACCEL_EV_READ_FAILED:
        win_mouse_debug(WIN_MDBG_ACCEL, "m_fixaccel: reading Windows acceleration failed "
                        "(error %lu); state unknown, retry in 1 s", st->last_error);
        break;
    case WIN_ACCEL_EV_APPLY_FAILED:
        win_mouse_debug(WIN_MDBG_ACCEL, "m_fixaccel: turning Windows acceleration off "
                        "failed (error %lu); retry in 1 s", st->last_error);
        break;
    case WIN_ACCEL_EV_RESTORED:
        win_mouse_debug(WIN_MDBG_ACCEL, "m_fixaccel: Windows acceleration restored to "
                        "%d,%d,%d", s[0], s[1], s[2]);
        break;
    case WIN_ACCEL_EV_RESTORE_FAILED:
        win_mouse_debug(WIN_MDBG_ACCEL, "m_fixaccel: restoring Windows acceleration "
                        "%d,%d,%d failed (error %lu); kept, retry in 1 s",
                        s[0], s[1], s[2], st->last_error);
        break;
    case WIN_ACCEL_EV_EXTERNAL_KEPT:
        win_mouse_debug(WIN_MDBG_ACCEL, "m_fixaccel: another program set Windows "
                        "acceleration to %d,%d,%d; kept, the older value is not "
                        "written back", s[0], s[1], s[2]);
        break;
    }
}

/* Every pump: whenever the legacy reader is not holding the suppression
 * (menu, console, focus loss, source change), give the setting back, and
 * retry a restore that failed earlier.  Costs nothing unless something is owed. */
static void Win_MouseAccelService(void)
{
    if (!win_mouse_accel.saved_valid && !win_mouse_accel.already_off)
        return;
    if (!win_mouse_fixaccel_wanted())
        win_mouse_accel_update(false, false);
}

/* Entering the legacy source: start from a recentred cursor, measured and
 * placed through the same fresh client-to-screen conversion. */
static void win_recenter_cursor(void)
{
    POINT client, screen;

    win_mouse_legacy.ref_valid = false;
    if (!Win_MouseClientCentre(win.wnd, &client, &screen)) {
        win_mouse_debug(WIN_MDBG_CURSOR, "legacy entry: window centre unreadable");
        return;
    }
    win_mouse_place_cursor(screen.x, screen.y, "legacy entry recentre");
}

/* Legacy cursor delta from where the recentre put the cursor, then a recentre
 * only after non-zero movement (as R1Q2 did).  Movement during a recentre is
 * kept; a refused or clamped recentre never repeats as fabricated movement
 * (mouse_input.h).  Returns false (no motion) if unreadable. */
static bool win_get_legacy_delta(int *dx, int *dy)
{
    POINT client;
    win_warp_result_t placed;

    if (!Win_MouseLegacyDelta(&win_mouse_legacy, win.wnd, dx, dy, &client, &placed)) {
        win_mouse_debug(WIN_MDBG_CURSOR, "legacy cursor: position or window centre "
                        "unreadable (error %lu); no movement this frame",
                        win_mouse_legacy.last_error);
        return false;
    }
    win_mouse_placed(placed, "legacy recentre");
    return true;
}

bool Win_GetMouseMotion(int *dx, int *dy)
{
    if (!win.mouse.grabbed) {
        return false;
    }

    int eff = win_mouse_selected_source();

    /* Source transition housekeeping: the two delta sources must never
     * blend across a frame boundary.  Leaving legacy → restore any
     * Windows accel suppression we applied.  Entering legacy → recenter
     * the cursor so the first polled delta is zero. */
    if (eff != win_last_mouse_mode) {
        win.mouse.mx = 0;
        win.mouse.my = 0;

        if (win_last_mouse_mode == 1)
            win_mouse_accel_update(false, false);

        if (eff == 1)
            win_recenter_cursor();

        /* One line per real change (and the first one), never per frame:
         * the player can see which source is actually in use. */
        Com_Printf("Mouse input: %s\n", win_mouse_source_names[eff]);
        win_last_mouse_mode = eff;
    }

    if (eff == 1) {
        /* Legacy cursor source (m_directinput 0 in r1q2 mode).
         * Apply or maintain m_fixaccel suppression of Windows mouse accel. */
        win_mouse_accel_update(win_m_fixaccel && win_m_fixaccel->integer, false);

        int lx = 0, ly = 0;
        bool ok = win_get_legacy_delta(&lx, &ly);
        win.mouse.mx = 0;
        win.mouse.my = 0;
        if (!ok) return false;
        *dx = lx;
        *dy = ly;
        return true;
    }

    /* Q2PRO mode and R1Q2 Raw Input mode both use the raw-input
     * accumulator.  The transform layer (CL_MouseMove / CL_MouseMove_R1Q2)
     * applies mode-specific sensitivity semantics; here we just drain it. */
    *dx = win.mouse.mx;
    *dy = win.mouse.my;
    win.mouse.mx = 0;
    win.mouse.my = 0;
    return true;
}

static void mouse_info_rect(const char *label, const RECT *r)
{
    Com_Printf("  %s: %ld,%ld - %ld,%ld (%ldx%ld)\n", label, r->left, r->top,
               r->right, r->bottom, r->right - r->left, r->bottom - r->top);
}

/* Read-only snapshot of the real mouse state.  Changes nothing: queries only. */
static void MouseInfo_f(void)
{
    const win_mouse_accel_t *acc = &win_mouse_accel;
    const win_mouse_legacy_t *leg = &win_mouse_legacy;
    int selected = win_mouse_selected_source();
    int cur[3] = {0, 0, 0}, speed = 0;
    RECT clip, desktop;
    POINT cp, client, centre;
    bool fixaccel = win_m_fixaccel && win_m_fixaccel->integer;

    Com_Printf("Mouse input (read-only report)\n");
    Com_Printf("  settings: cl_mouse_behavior_mode %s, m_directinput %s, m_fixaccel %s\n",
               win_mouse_behavior_mode ? win_mouse_behavior_mode->string : "?",
               win_m_directinput ? win_m_directinput->string : "?",
               win_m_fixaccel ? win_m_fixaccel->string : "?");
    Com_Printf("  selected source: %s\n", win_mouse_source_names[selected]);
    if (win_last_mouse_mode < 0)
        Com_Printf("  source in use: none yet (chosen on the first frame of play)\n");
    else
        Com_Printf("  source in use: %s%s\n", win_mouse_source_names[win_last_mouse_mode],
                   win_last_mouse_mode != selected ? " (switches on the next frame of play)" : "");

    if (!win.wnd) {
        Com_Printf("  no game window\n");
        return;
    }
    Com_Printf("  raw input registered: %s; window: %s, %s%s; mouse grabbed for play: %s; capture: %s\n",
               win.mouse.initialized ? "yes" : "no",
               cls.active == ACT_ACTIVATED ? "active" : "inactive",
               GetForegroundWindow() == win.wnd ? "foreground" : "not foreground",
               IsIconic(win.wnd) ? ", minimized" : "",
               win.mouse.grabbed ? "yes" : "no",
               GetCapture() == win.wnd ? "yes" : "no");

    if (win_cursor_clip.applied)
        mouse_info_rect("cursor clip owned by Q2PRO-X", &win_cursor_clip.rect);
    else
        Com_Printf("  cursor clip owned by Q2PRO-X: none\n");
    if (GetClipCursor(&clip)) {
        desktop.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
        desktop.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
        desktop.right = desktop.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
        desktop.bottom = desktop.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (EqualRect(&clip, &desktop))
            Com_Printf("  cursor clip in Windows: whole desktop (not confined)\n");
        else
            mouse_info_rect("cursor clip in Windows", &clip);
    } else {
        Com_Printf("  cursor clip in Windows: unknown (error %lu)\n", GetLastError());
    }

    if (Win_MouseClientCentre(win.wnd, &client, &centre))
        Com_Printf("  window centre: measured %ld,%ld; cached %d,%d%s\n", centre.x, centre.y,
                   win.center_x, win.center_y,
                   centre.x == win.center_x && centre.y == win.center_y ? "" :
                   " (DIFFERENT: geometry changed since the last window event)");
    else
        Com_Printf("  window centre: unknown (error %lu); cached %d,%d\n", GetLastError(),
                   win.center_x, win.center_y);
    if (GetCursorPos(&cp))
        Com_Printf("  cursor: %ld,%ld\n", cp.x, cp.y);
    else
        Com_Printf("  cursor: unknown (error %lu)\n", GetLastError());

    if (SystemParametersInfo(SPI_GETMOUSE, 0, cur, 0))
        Com_Printf("  Windows acceleration (Enhance pointer precision): %s (%d,%d,%d)\n",
                   cur[2] ? "on" : "off", cur[0], cur[1], cur[2]);
    else
        Com_Printf("  Windows acceleration: unknown (error %lu)\n", GetLastError());
    if (SystemParametersInfo(SPI_GETMOUSESPEED, 0, &speed, 0))
        Com_Printf("  Windows pointer speed: %d of 20 (10 = one pixel per count); "
                   "affects only the legacy cursor source\n", speed);
    else
        Com_Printf("  Windows pointer speed: unknown (error %lu)\n", GetLastError());

    /* Whether the setting applies, and what is still owed, are separate: a
     * give-back can be pending after switching to a Raw Input source. */
    if (selected != 1)
        Com_Printf("  m_fixaccel: not used by this source (legacy cursor only); set to %s\n",
                   fixaccel ? "1" : "0");
    else if (fixaccel)
        Com_Printf("  m_fixaccel: on; acts while the mouse is grabbed for play\n");
    else
        Com_Printf("  m_fixaccel: off; Windows acceleration stays as the user set it\n");
    if (acc->suppressed)
        Com_Printf("  m_fixaccel restoration: acceleration turned off by Q2PRO-X for play; "
                   "%d,%d,%d is given back on menu, focus loss, source change or exit\n",
                   acc->saved[0], acc->saved[1], acc->saved[2]);
    else if (acc->saved_valid && acc->restore_wait)
        Com_Printf("  m_fixaccel restoration: giving back %d,%d,%d is pending (last error "
                   "%lu); retried every second, a newer value set by another program is "
                   "kept instead\n", acc->saved[0], acc->saved[1], acc->saved[2],
                   acc->last_error);
    else if (acc->saved_valid)
        Com_Printf("  m_fixaccel restoration: turning acceleration off was refused (last "
                   "error %lu); retried every second, %d,%d,%d is owed\n", acc->last_error,
                   acc->saved[0], acc->saved[1], acc->saved[2]);
    else if (acc->already_off)
        Com_Printf("  m_fixaccel restoration: acceleration was already off; nothing "
                   "written, nothing owed\n");
    else
        Com_Printf("  m_fixaccel restoration: nothing owed\n");

    Com_Printf("  acceleration calls failed: read %u, turn off %u, give back %u; "
               "re-applied after another program changed it: %u; newer value kept "
               "instead of a give-back: %u\n", acc->read_failures, acc->apply_failures,
               acc->restore_failures, acc->reasserts, acc->externals_kept);
    Com_Printf("  cursor placements: %u accepted (%u on the clip edge), %u refused, %u "
               "with movement during the placement, %u landed elsewhere (target on no "
               "monitor); unreadable positions: %u\n", leg->warps, leg->warp_clipped,
               leg->warp_failures, leg->warp_moved, leg->warp_mismatches, leg->read_failures);
}

/* Mouse lifecycle fixture: drives the REAL grab/release, focus-loss, source
 * switch, input-restart and pump paths of this file with the Windows mouse
 * calls behind the WIN_MOUSE_OS seam swapped for fakes, so the wiring is proven
 * without touching the user's acceleration setting or cursor.  Refuses unless
 * this is the idle never-activated test window.  Prints `MOUSEFX ok:`/`FAIL:`
 * per check and `MOUSEFX RESULT: N asserted, M failed`. */
static int   mfx_os[3], mfx_sets, mfx_asserted, mfx_failed;
static bool  mfx_fail_set, mfx_fail_place;
static POINT mfx_cursor;
static int   mfx_motion_after_set, mfx_motion_due;  /* user motion before the readback */
static char  mfx_info[8192];
static size_t mfx_info_len;

static BOOL WINAPI mfx_spi(UINT action, UINT ui, PVOID pv, UINT flags)
{
    int *t = pv;

    if (action == SPI_GETMOUSE) {
        memcpy(t, mfx_os, sizeof(mfx_os));
        return TRUE;
    }
    if (action != SPI_SETMOUSE) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    mfx_sets++;
    if (mfx_fail_set) {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    memcpy(mfx_os, t, sizeof(mfx_os));
    return TRUE;
}

static BOOL WINAPI mfx_set_cursor(int x, int y)
{
    if (mfx_fail_place) {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    mfx_cursor.x = x;
    mfx_cursor.y = y;
    mfx_motion_due = mfx_motion_after_set;
    mfx_motion_after_set = 0;
    return TRUE;
}

static BOOL WINAPI mfx_get_cursor(LPPOINT p)
{
    mfx_cursor.x += mfx_motion_due;
    mfx_motion_due = 0;
    *p = mfx_cursor;
    return TRUE;
}

static BOOL WINAPI mfx_get_clip(LPRECT r)
{
    SetRect(r, -100000, -100000, 100000, 100000);  /* not confined */
    return TRUE;
}

static HMONITOR WINAPI mfx_monitor(POINT pt, DWORD flags)
{
    (void)pt; (void)flags;
    return (HMONITOR)1;  /* every point is on a monitor */
}

static void mfx_info_flush(int target, const char *buffer, size_t len)
{
    (void)target;
    if (len > sizeof(mfx_info) - 1 - mfx_info_len)
        len = sizeof(mfx_info) - 1 - mfx_info_len;
    memcpy(mfx_info + mfx_info_len, buffer, len);
    mfx_info_len += len;
    mfx_info[mfx_info_len] = 0;
}

/* The real mouse_info report, captured instead of printed. */
static const char *mfx_mouse_info(void)
{
    static char buf[MAX_STRING_CHARS];

    mfx_info_len = 0;
    mfx_info[0] = 0;
    Com_BeginRedirect(1, buf, sizeof(buf) - 1, mfx_info_flush);
    MouseInfo_f();
    Com_EndRedirect();
    return mfx_info;
}

static void mfx_check(bool ok, const char *name)
{
    mfx_asserted++;
    if (!ok)
        mfx_failed++;
    Com_Printf("MOUSEFX %s: %s\n", ok ? "ok" : "FAIL", name);
}

static bool mfx_os_is(int a, int b, int c)
{
    return mfx_os[0] == a && mfx_os[1] == b && mfx_os[2] == c;
}

static void mfx_frame(int *dx, int *dy)
{
    *dx = *dy = 0;
    Win_GetMouseMotion(dx, dy);
}

static void MouseLifecycleFixture_f(void)
{
    char mode[MAX_QPATH], direct[MAX_QPATH], fixaccel[MAX_QPATH];
    int saved_source = win_last_mouse_mode, dx, dy, sets, i;
    POINT client, centre;
    const char *info;

    mfx_asserted = mfx_failed = 0;
    if (!win.wnd || !Win_TestNoActivate() || !win.mouse.initialized || win.mouse.grabbed ||
        win_mouse_accel.saved_valid || win_mouse_accel.already_off ||
        !Win_MouseClientCentre(win.wnd, &client, &centre)) {
        Com_Printf("MOUSEFX RESULT: 0 asserted, 1 failed "
                   "(needs the idle never-activated test window)\n");
        return;
    }
    win_mouse_selected_source();
    Q_strlcpy(mode, win_mouse_behavior_mode->string, sizeof(mode));
    Q_strlcpy(direct, win_m_directinput->string, sizeof(direct));
    Q_strlcpy(fixaccel, win_m_fixaccel->string, sizeof(fixaccel));

    win_mouse_os_SystemParametersInfo = mfx_spi;
    win_mouse_os_SetCursorPos = mfx_set_cursor;
    win_mouse_os_GetCursorPos = mfx_get_cursor;
    win_mouse_os_GetClipCursor = mfx_get_clip;
    win_mouse_os_MonitorFromPoint = mfx_monitor;
    memset(&win_mouse_legacy, 0, sizeof(win_mouse_legacy));
    mfx_os[0] = 6; mfx_os[1] = 10; mfx_os[2] = 1;
    mfx_fail_set = mfx_fail_place = false;
    mfx_motion_after_set = mfx_motion_due = 0;
    Cvar_Set("cl_mouse_behavior_mode", "1");
    Cvar_Set("m_directinput", "0");
    Cvar_Set("m_fixaccel", "1");
    win_last_mouse_mode = 0;

    /* Grab and the first legacy frame. */
    mfx_cursor.x = centre.x + 40;
    mfx_cursor.y = centre.y;
    Win_GrabMouse(true);
    win.warp_ignore_pending = false;
    mfx_frame(&dx, &dy);
    mfx_check(win.mouse.grabbed && win_last_mouse_mode == 1, "grab: legacy cursor source in use");
    mfx_check(mfx_cursor.x == centre.x && mfx_cursor.y == centre.y && !dx && !dy,
              "entry: cursor recentred, first delta zero");
    mfx_check(win.warp_ignore_pending && win.warp_ignore_x == client.x &&
              win.warp_ignore_y == client.y, "entry: accepted recentre arms the echo filter");
    mfx_check(mfx_os_is(0, 0, 0) && win_mouse_accel.suppressed && win_mouse_accel.saved[2] == 1,
              "grab: Windows acceleration off, user setting owed");

    /* Movement, a refused recentre, recovery. */
    mfx_cursor.x += 7; mfx_cursor.y -= 3;
    win.warp_ignore_pending = false;
    mfx_frame(&dx, &dy);
    mfx_check(dx == 7 && dy == -3 && mfx_cursor.x == centre.x && win.warp_ignore_pending,
              "movement: real delta, recentred, echo filter armed");
    /* The mouse moves between the recentre and its readback, twice in a row
     * by the same amount: each step arrives once, the filter stays put. */
    mfx_cursor.x += 6;
    mfx_motion_after_set = 4;
    win.warp_ignore_pending = false;
    mfx_frame(&dx, &dy);
    mfx_check(dx == 6 && win.warp_ignore_pending && win.warp_ignore_x == client.x &&
              win.warp_ignore_y == client.y,
              "movement during the recentre: echo filter at the centre, not the later position");
    mfx_motion_after_set = 4;
    win.warp_ignore_pending = false;
    mfx_frame(&dx, &dy);
    mfx_check(dx == 4 && win.warp_ignore_pending && win.warp_ignore_x == client.x &&
              win.warp_ignore_y == client.y && !win_mouse_legacy.warp_mismatches,
              "the same movement again during the recentre: delivered, filter still at the centre");
    mfx_frame(&dx, &dy);
    mfx_check(dx == 4 && mfx_cursor.x == centre.x && !win_mouse_legacy.warp_mismatches,
              "movement during the recentre: delivered on the next frame");
    mfx_fail_place = true;
    mfx_cursor.x += 5;
    win.warp_ignore_pending = false;
    mfx_frame(&dx, &dy);
    mfx_check(dx == 5 && !dy && !win.warp_ignore_pending,
              "refused recentre: delta once, no echo filter armed");
    mfx_frame(&dx, &dy);
    mfx_check(!dx && !dy, "refused recentre is not repeated as movement");
    mfx_fail_place = false;
    mfx_cursor.x -= 2;
    mfx_frame(&dx, &dy);
    mfx_check(dx == -2 && mfx_cursor.x == centre.x, "recentre works again after the refusal");

    /* Menu/console release, then focus loss through the real WM_ACTIVATE chain. */
    Win_GrabMouse(false);
    mfx_check(mfx_os_is(6, 10, 1) && !win_mouse_accel.saved_valid,
              "release (menu/console/overlay): setting given back");
    Win_GrabMouse(true);
    mfx_frame(&dx, &dy);
    /* Pretend the window had focus without activating it for real (that would
     * take desktop hotkeys/hooks), then deliver the real deactivation. */
    cls.active = ACT_ACTIVATED;
    w32fx_activate_(false, false);
    mfx_check(!win.mouse.grabbed && mfx_os_is(6, 10, 1) && !win_mouse_accel.saved_valid,
              "focus loss (WM_ACTIVATE inactive): grab released, setting given back");

    /* Refused give-back: kept, no per-frame retries, the pump retries later. */
    Win_GrabMouse(true);
    mfx_frame(&dx, &dy);
    mfx_fail_set = true;
    Win_GrabMouse(false);
    mfx_check(win_mouse_accel.saved_valid && win_mouse_accel.restore_wait && mfx_os_is(0, 0, 0),
              "refused give-back keeps the obligation");
    sets = mfx_sets;
    for (i = 0; i < 50; i++)
        Win_MouseAccelService();
    mfx_check(mfx_sets == sets, "no retry before the one-second wait");
    mfx_fail_set = false;
    win_mouse_accel.restore_retry_at = Sys_Milliseconds();
    Win_MouseAccelService();
    mfx_check(mfx_os_is(6, 10, 1) && !win_mouse_accel.saved_valid,
              "event pump gives it back after the wait");

    /* Refused give-back, then another program sets a newer value: kept. */
    Win_GrabMouse(true);
    mfx_frame(&dx, &dy);
    mfx_fail_set = true;
    Win_GrabMouse(false);
    mfx_fail_set = false;
    mfx_os[0] = 4; mfx_os[1] = 8; mfx_os[2] = 2;
    sets = mfx_sets;
    win_mouse_accel.restore_retry_at = Sys_Milliseconds();
    Win_MouseAccelService();
    mfx_check(mfx_os_is(4, 8, 2) && mfx_sets == sets && !win_mouse_accel.saved_valid,
              "pending give-back: a newer setting from another program is kept");
    mfx_os[0] = 6; mfx_os[1] = 10; mfx_os[2] = 1;

    /* Give-back refused on a switch to Raw Input: still owed, still shown. */
    Win_GrabMouse(true);
    mfx_frame(&dx, &dy);
    mfx_fail_set = true;
    Cvar_Set("m_directinput", "1");
    mfx_frame(&dx, &dy);
    info = mfx_mouse_info();
    Com_Printf("%s", info);
    mfx_check(win_last_mouse_mode == 2 && strstr(info, "m_fixaccel: not used by this source") &&
              strstr(info, "giving back 6,10,1 is pending"),
              "mouse_info on Raw Input: setting unused, pending give-back still shown");
    mfx_fail_set = false;
    win_mouse_accel.restore_retry_at = Sys_Milliseconds();
    Win_MouseAccelService();
    mfx_check(mfx_os_is(6, 10, 1) && !win_mouse_accel.saved_valid,
              "on Raw Input the pump gives it back after the wait");
    Cvar_Set("m_directinput", "0");
    Win_GrabMouse(false);

    /* Input restart while a give-back is refused. */
    Win_GrabMouse(true);
    mfx_frame(&dx, &dy);
    mfx_fail_set = true;
    Win_ShutdownMouse();
    mfx_check(!win.mouse.initialized && win_mouse_accel.saved_valid && mfx_os_is(0, 0, 0),
              "input shutdown: refused forced give-back stays owed");
    mfx_fail_set = false;
    mfx_check(Win_InitMouse(), "input restart: raw input registered again");
    win_mouse_accel.restore_retry_at = Sys_Milliseconds();
    Win_MouseAccelService();
    mfx_check(mfx_os_is(6, 10, 1) && !win_mouse_accel.saved_valid,
              "after the restart the pump gives it back");

    /* Source switch while grabbed. */
    Win_GrabMouse(true);
    mfx_frame(&dx, &dy);
    Cvar_Set("m_directinput", "1");
    mfx_frame(&dx, &dy);
    mfx_check(win_last_mouse_mode == 2 && mfx_os_is(6, 10, 1) && !win_mouse_accel.saved_valid,
              "switch to R1Q2 Raw Input: setting given back");
    Cvar_Set("m_directinput", "2");
    mfx_frame(&dx, &dy);
    mfx_check(win_last_mouse_mode == 2 && mfx_os_is(6, 10, 1),
              "m_directinput 2: the same Raw Input source, Windows untouched");
    Cvar_Set("m_directinput", "0");
    Win_GrabMouse(false);

    /* Already off: nothing written at all. */
    mfx_os[0] = mfx_os[1] = mfx_os[2] = 0;
    sets = mfx_sets;
    Win_GrabMouse(true);
    mfx_frame(&dx, &dy);
    mfx_check(win_mouse_accel.already_off && mfx_sets == sets, "already off: valid, nothing written");
    Win_GrabMouse(false);
    mfx_check(mfx_sets == sets && mfx_os_is(0, 0, 0), "already off: release writes nothing");

    /* Another program turns acceleration on during play. */
    mfx_os[0] = 6; mfx_os[1] = 10; mfx_os[2] = 1;
    Win_GrabMouse(true);
    mfx_frame(&dx, &dy);
    mfx_os[0] = 4; mfx_os[1] = 8; mfx_os[2] = 2;
    win_mouse_accel.verify_at = Sys_Milliseconds();
    mfx_frame(&dx, &dy);
    mfx_check(mfx_os_is(0, 0, 0) && win_mouse_accel.reasserts == 1 && win_mouse_accel.saved[2] == 2,
              "external change during play: turned off again");
    Win_GrabMouse(false);
    mfx_check(mfx_os_is(4, 8, 2), "the newer external setting is the one given back");

    /* m_fixaccel 0 never writes. */
    mfx_os[0] = 6; mfx_os[1] = 10; mfx_os[2] = 1;
    Cvar_Set("m_fixaccel", "0");
    sets = mfx_sets;
    Win_GrabMouse(true);
    mfx_frame(&dx, &dy);
    Win_GrabMouse(false);
    mfx_check(mfx_sets == sets && mfx_os_is(6, 10, 1), "m_fixaccel 0: Windows untouched");

    mfx_check(!win_mouse_accel.saved_valid && !win.mouse.grabbed, "teardown: nothing owed, released");
    /* Forget fake state BEFORE the real calls return: a fake triple must
     * never reach the real SystemParametersInfo. */
    memset(&win_mouse_accel, 0, sizeof(win_mouse_accel));
    memset(&win_mouse_legacy, 0, sizeof(win_mouse_legacy));
    win_mouse_os_SystemParametersInfo = SystemParametersInfo;
    win_mouse_os_SetCursorPos = SetCursorPos;
    win_mouse_os_GetCursorPos = GetCursorPos;
    win_mouse_os_GetClipCursor = GetClipCursor;
    win_mouse_os_MonitorFromPoint = MonitorFromPoint;
    win.warp_ignore_pending = false;
    Cvar_Set("cl_mouse_behavior_mode", mode);
    Cvar_Set("m_directinput", direct);
    Cvar_Set("m_fixaccel", fixaccel);
    win_last_mouse_mode = saved_source;
    Com_Printf("MOUSEFX RESULT: %d asserted, %d failed\n", mfx_asserted, mfx_failed);
}

// Q2PRO-X OLED Round 4d: DPMS hook. Requests the Windows power manager
// to put the attached monitor(s) into standby (on == false) or bring
// them back to normal operation (on == true). This physically stops the
// panel from emitting light — the only way to match zero-emission
// pillarbox off-pixels in exclusive fullscreen on OLED displays, since
// software-side clears go through the monitor's image-processing
// pipeline (black stabilizer / game mode / SDR gamma LUT) which can
// lift "zero" above actual pixel-off level.
//
// Implementation notes:
// - Uses SC_MONITORPOWER via WM_SYSCOMMAND. Microsoft marked the
//   shutdown (2) / on (-1) parameters as deprecated after Windows 10,
//   but they still work through Windows 11; we send 1 (low-power) for
//   off and -1 (on) for wake, which is the most broadly accepted pair.
// - PostMessage is used rather than SendMessage so the call is never
//   blocking: the message is queued, the system processes it on the
//   next message loop iteration, and the OLED state machine tick
//   continues unimpeded.
// - The target is HWND_BROADCAST because SC_MONITORPOWER is a
//   system-level command; routing it through our own HWND is also
//   permitted but the broadcast path is what Microsoft documents.
// - User input (mouse, keyboard) automatically wakes the monitor via
//   the standard Windows power-management path, which also reaches
//   this application through the normal input message queue — so the
//   idle state machine sees activity and transitions out of the
//   HOLD_DARK phase, which in turn re-queues an "on" message here.
// - Win_Shutdown posts an unconditional wake on process exit so the
//   monitor never stays off if the game crashes or the user Alt-F4's
//   during the HOLD_DARK phase.
void Win_SetMonitorPower(bool on)
{
    // -1 = on, 1 = low-power standby. Cast -1 to LPARAM so sign bit is
    // preserved across the Windows message boundary.
    LPARAM state = on ? (LPARAM)-1 : (LPARAM)1;
    PostMessage(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER, state);
}

static BOOL register_raw_mouse(bool enable)
{
    RAWINPUTDEVICE rid = {
        .usUsagePage = HID_USAGE_PAGE_GENERIC,
        .usUsage = HID_USAGE_GENERIC_MOUSE,
    };

    if (enable)
        rid.hwndTarget = win.wnd;
    else
        rid.dwFlags = RIDEV_REMOVE;

    return RegisterRawInputDevices(&rid, 1, sizeof(rid));
}

void Win_ShutdownMouse(void)
{
    if (!win.mouse.initialized) {
        return;
    }

    win.mouse.initialized = false;
    win.mouse.grabbed = false;
    /* The last chance inside this input lifetime: no retry wait.  A refusal
     * keeps the obligation for the pump of a later input restart. */
    win_mouse_accel_update(false, true);
    if (win_mouse_accel.saved_valid)
        Com_WPrintf("Could not give back Windows mouse acceleration %d,%d,%d "
                    "(error %lu)\n", win_mouse_accel.saved[0], win_mouse_accel.saved[1],
                    win_mouse_accel.saved[2], win_mouse_accel.last_error);
    win_mouse_legacy.ref_valid = false;
    Win_DeAcquireMouse();

    for (int i = 0; i < MOUSE_BUTTONS; i++) {
        if (Key_IsDown(K_MOUSE1 + i))
            Key_Event(K_MOUSE1 + i, false, win.lastMsgTime);
    }
    register_raw_mouse(false);

    memset(&win.mouse, 0, sizeof(win.mouse));
}

bool Win_InitMouse(void)
{
    if (!win.wnd) {
        return false;
    }

    if (!register_raw_mouse(true)) {
        Com_EPrintf("RegisterRawInputDevices failed with error %#lx\n", GetLastError());
        return false;
    }

    /* Name the movement source the settings select, not just the Raw Input
     * registration (buttons and wheel always come through it).  Configs have
     * run by now, at startup and on in_restart alike. */
    {
        int source = win_mouse_selected_source();
        Com_Printf("Mouse initialized: %s%s.\n", win_mouse_source_names[source],
                   source == 1 ? "; buttons and wheel via Raw Input" : "");
    }
    win.mouse.initialized = true;
    Win_ClipCursor();
    return true;
}

// Called when the main window gains or loses focus.
void Win_GrabMouse(bool grab)
{
    if (!win.mouse.initialized) {
        return;
    }

    if (win.mouse.grabbed == grab) {
        Win_ClipCursor();
        win.mouse.mx = 0;
        win.mouse.my = 0;
        return;
    }

    // Q2PRO-X OLED follow-up: set the flag first so Win_ApplyCursorVisibility
    // (called inside Win_AcquireMouse / Win_DeAcquireMouse) reads the new
    // desired state. Without this ordering the helper would see the old
    // grabbed value and make the wrong hide/show decision.
    win.mouse.grabbed = grab;

    win_mouse_debug(WIN_MDBG_STATE, "mouse %s", grab ? "grabbed for play" :
                    "released (menu, console, overlay or focus loss)");
    if (grab) {
        Win_AcquireMouse();
    } else {
        win_mouse_accel_update(false, false);
        win_mouse_legacy.ref_valid = false;
        Win_DeAcquireMouse();
    }

    win.mouse.mx = 0;
    win.mouse.my = 0;
}

void Win_WarpMouse(int x, int y)
{
    POINT pt = { x, y };

    // Fresh client-to-screen conversion: the cached rectangle can lag a
    // geometry/DPI transition.  Q2PRO-X OLED: the placement arms a one-shot
    // ignore so the WM_MOUSEMOVE this warp triggers does not count as real
    // user activity -- only when Windows accepted it.  Like the grab recentre,
    // never move the desktop pointer for a window that is not in front (an
    // agent test window or a menu opened while another program has focus).
    if (!win.wnd || Win_TestNoActivate() || GetForegroundWindow() != win.wnd ||
        !ClientToScreen(win.wnd, &pt))
        return;
    win_mouse_place_cursor(pt.x, pt.y, "warp");
}

/*
================
Win_GetClipboardData
================
*/
char *Win_GetClipboardData(void)
{
    HANDLE clipdata;
    WCHAR *cliptext;
    char *data;

    if (!OpenClipboard(NULL)) {
        Com_DPrintf("Couldn't open clipboard.\n");
        return NULL;
    }

    data = NULL;
    if (!(clipdata = GetClipboardData(CF_UNICODETEXT)))
        goto fail;
    if (!(cliptext = GlobalLock(clipdata)))
        goto fail;

    int len = WideCharToMultiByte(CP_UTF8, 0, cliptext, -1, NULL, 0, NULL, NULL);
    if (len > 0) {
        char *text = Z_Malloc(len);
        if (WideCharToMultiByte(CP_UTF8, 0, cliptext, -1, text, len, NULL, NULL) == len) {
            /* Q2PRO-X 2026-04-29: return raw UTF-8 instead of
             * UTF8_TranslitString().  Console paste needs the original
             * Cyrillic to reach `IF_TextEvent` which decodes UTF-8 to
             * CP1251 the same way direct `WM_CHAR` typing does — that's
             * what makes pasted `/конфиг` resolve through the Phase 4
             * quick-alias table just like typed `/конфиг`.  Browser
             * paste-search consumers already walk UTF-8 (see
             * `cb_paste_search` etc.), so this also makes their
             * Cyrillic search round-trip cleanly. */
            data = text;        /* hand off Z_Malloc'd buffer to caller */
        } else {
            Z_Free(text);
        }
    }
    GlobalUnlock(clipdata);

fail:
    CloseClipboard();
    return data;
}

/*
================
Win_SetClipboardData
================
*/
void Win_SetClipboardData(const char *data)
{
    if (!data || !*data) {
        return;
    }

    if (!OpenClipboard(NULL)) {
        Com_DPrintf("Couldn't open clipboard.\n");
        return;
    }

    EmptyClipboard();

    /* Q2PRO-X: publish the text as both CF_UNICODETEXT (authoritative,
     * supports full Cyrillic / any UTF-8 source) and CF_TEXT (ANSI
     * fallback for legacy consumers). Prior implementation shipped only
     * CF_TEXT, which mangled Cyrillic when a caller — e.g. the cvar
     * browser Copy button — passed UTF-8 bytes. */
    int wlen = MultiByteToWideChar(CP_UTF8, 0, data, -1, NULL, 0);
    if (wlen > 0) {
        HANDLE h = GlobalAlloc(GMEM_MOVEABLE | GMEM_DDESHARE,
                               wlen * sizeof(wchar_t));
        if (h) {
            wchar_t *dst = GlobalLock(h);
            if (dst) {
                MultiByteToWideChar(CP_UTF8, 0, data, -1, dst, wlen);
                GlobalUnlock(h);
                SetClipboardData(CF_UNICODETEXT, h);
            }
        }
    }

    /* ANSI fallback — best-effort round-trip via current code page so
     * legacy CF_TEXT consumers still get something readable. Characters
     * outside the active code page are replaced with '?'. */
    size_t alen = strlen(data) + 1;
    HANDLE clipdata = GlobalAlloc(GMEM_MOVEABLE | GMEM_DDESHARE, alen);
    if (clipdata) {
        char *cliptext = GlobalLock(clipdata);
        if (cliptext) {
            memcpy(cliptext, data, alen);
            GlobalUnlock(clipdata);
            SetClipboardData(CF_TEXT, clipdata);
        }
    }

    CloseClipboard();
}

/* HF37 (Codex round-10B): dynamic DwmFlush loader.  No static link
 * to dwmapi.lib; lazy-init on first call.  Used by R_EndFrame when
 * `cl_avfx_stars_sync_debug == 4` to diagnose DWM compositor
 * scheduling starvation under stars-submitted frames. */
typedef HRESULT (WINAPI *PFNDWMFLUSH)(void);

void win_dwm_flush(void)
{
    static PFNDWMFLUSH pDwmFlush;
    static HMODULE     hDwmApi;
    static bool        tried;
    if (!tried) {
        tried = true;
        hDwmApi = LoadLibraryW(L"dwmapi.dll");
        if (hDwmApi)
            pDwmFlush = (PFNDWMFLUSH)GetProcAddress(hDwmApi, "DwmFlush");
    }
    if (pDwmFlush)
        pDwmFlush();
}

/* Q2PRO-X 1.4 HDR-6A — Windows/DXGI display-HDR diagnostic probe.
 *
 * Read-only: enumerates DXGI outputs, picks the one with the largest
 * intersection with the Q2PRO-X window rect (fresh GetWindowRect each call —
 * never the cached win.rc/win.screen_rc, which only refresh inside
 * Win_AcquireWndInfo and can be stale by console time), and reads
 * DXGI_OUTPUT_DESC1 via IDXGIOutput6 to report whether Windows HDR /
 * Advanced Color is ACTIVE for that monitor (ColorSpace ==
 * DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) plus the panel luminance data.
 *
 * Safety/lifetime rules (mirrors the win_dwm_flush dynamic-load pattern):
 *  - dxgi.dll + CreateDXGIFactory1 are LoadLibraryW/GetProcAddress'd once
 *    (no -ldxgi link; Win7 degrades to VID_HDR_PROBE_NO_DXGI);
 *  - the factory is created fresh PER CALL and released before return, so
 *    display-topology changes can never serve stale data (factories go
 *    stale; per-call creation at console-command frequency is free);
 *  - IDXGIOutput6 QI failure (pre-Win10-1703) reports UNKNOWN, never "off";
 *  - local IID constants avoid -ldxguid;
 *  - sanctioned call sites, NEVER per-frame (Codex HDR-6C binding):
 *    gl_hdr_info, the egl.c HDR-6B gate at vid_restart, and
 *    screenshotjxr's presentation-match scale — zero per-frame cost. */
#if defined(__has_include)
#if __has_include(<dxgi1_6.h>)
#define Q2PROX_HAVE_DXGI16 1
#endif
#endif

#ifdef Q2PROX_HAVE_DXGI16
#define COBJMACROS
#include <dxgi1_6.h>

typedef HRESULT (WINAPI *PFNCREATEDXGIFACTORY1)(REFIID riid, void **ppFactory);

/* Q2PRO-X 1.4 HDR-6C(b) — Windows SDR-reference-white for the output the
 * window sits on (Codex binding: disclose the composition scale, match
 * screenshotjxr to the live presentation; do NOT touch live output).
 * Bridge: DXGI output DeviceName ("\\.\DISPLAYx") -> DisplayConfig active
 * path via GET_SOURCE_NAME.viewGdiDeviceName -> DisplayConfig target queries.
 * Per Microsoft, SDRWhiteLevel is a multiplier of 80 nits scaled by 1000
 * (1000 = 80 nits; slider 100% = 6000 = 480 nits).  Advanced Color is the
 * Windows HDR setting and can remain true even while a current SDR WGL surface
 * makes DXGI DESC1 report an SDR output color space.  Failure leaves the
 * corresponding *_valid bit false — callers fall back, never guess. */
static void win_query_displayconfig_(const WCHAR *gdi_name, vid_hdr_output_info_t *out)
{
    UINT32 npath = 0, nmode = 0;
    DISPLAYCONFIG_PATH_INFO *paths = NULL;
    DISPLAYCONFIG_MODE_INFO *modes = NULL;
    LONG qres = ERROR_INSUFFICIENT_BUFFER;

    /* counts can grow between sizing and query (hot-plug race) — the
     * canonical MS sample loops on ERROR_INSUFFICIENT_BUFFER; two passes
     * are plenty at console-command frequency */
    for (int attempt = 0; attempt < 2 && qres == ERROR_INSUFFICIENT_BUFFER; attempt++) {
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &npath, &nmode) != ERROR_SUCCESS || !npath)
            break;
        free(paths);
        free(modes);
        paths = malloc(sizeof(*paths) * npath);
        modes = malloc(sizeof(*modes) * nmode);
        if (!paths || !modes)
            break;
        qres = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &npath, paths, &nmode, modes, NULL);
    }

    if (paths && modes && qres == ERROR_SUCCESS) {
        for (UINT32 i = 0; i < npath; i++) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME sn = {
                .header = {
                    .type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME,
                    .size = sizeof(sn),
                    .adapterId = paths[i].sourceInfo.adapterId,
                    .id = paths[i].sourceInfo.id,
                },
            };
            if (DisplayConfigGetDeviceInfo(&sn.header) != ERROR_SUCCESS)
                continue;
            if (wcscmp(sn.viewGdiDeviceName, gdi_name))
                continue;

            out->displayconfig_identity_valid = true;
            out->displayconfig_adapter_high =
                paths[i].targetInfo.adapterId.HighPart;
            out->displayconfig_adapter_low =
                paths[i].targetInfo.adapterId.LowPart;
            out->displayconfig_source_id = paths[i].sourceInfo.id;
            out->displayconfig_target_id = paths[i].targetInfo.id;

            DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO ac = {
                .header = {
                    .type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO,
                    .size = sizeof(ac),
                    .adapterId = paths[i].targetInfo.adapterId,
                    .id = paths[i].targetInfo.id,
                },
            };
            if (DisplayConfigGetDeviceInfo(&ac.header) == ERROR_SUCCESS) {
                out->advanced_color_valid = true;
                out->advanced_color_supported = !!ac.advancedColorSupported;
                out->advanced_color_enabled = !!ac.advancedColorEnabled;
                out->advanced_color_force_disabled = !!ac.advancedColorForceDisabled;
            }

            DISPLAYCONFIG_SDR_WHITE_LEVEL wl = {
                .header = {
                    .type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL,
                    .size = sizeof(wl),
                    .adapterId = paths[i].targetInfo.adapterId,
                    .id = paths[i].targetInfo.id,
                },
            };
            if (DisplayConfigGetDeviceInfo(&wl.header) == ERROR_SUCCESS && wl.SDRWhiteLevel > 0) {
                out->sdr_white_raw   = wl.SDRWhiteLevel;
                out->sdr_white_scale = wl.SDRWhiteLevel / 1000.0f;
                out->sdr_white_nits  = out->sdr_white_scale * 80.0f;
                out->sdr_white_valid = true;
            }
            break;
        }
    }
    free(paths);
    free(modes);
}

static bool win_hdr_query_exact_(const vid_hdr_output_info_t *captured,
                                 DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO *out)
{
    if (!captured || !captured->displayconfig_identity_valid || !out)
        return false;
    memset(out, 0, sizeof(*out));
    out->header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
    out->header.size = sizeof(*out);
    out->header.adapterId.HighPart = captured->displayconfig_adapter_high;
    out->header.adapterId.LowPart = captured->displayconfig_adapter_low;
    out->header.id = captured->displayconfig_target_id;
    return DisplayConfigGetDeviceInfo(&out->header) == ERROR_SUCCESS;
}

bool win_hdr_query_captured_target(const vid_hdr_output_info_t *captured,
                                   bool *enabled)
{
    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO info;
    if (!win_hdr_query_exact_(captured, &info))
        return false;
    if (enabled)
        *enabled = !!info.advancedColorEnabled;
    return !!info.advancedColorSupported && !info.advancedColorForceDisabled;
}

bool win_hdr_request_captured_target(const vid_hdr_output_info_t *captured,
                                     bool enabled, unsigned long *native_error)
{
    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO before;
    if (native_error)
        *native_error = ERROR_INVALID_PARAMETER;
    if (!win_hdr_query_exact_(captured, &before)
        || !before.advancedColorSupported
        || before.advancedColorForceDisabled)
        return false;
    if (!!before.advancedColorEnabled == enabled) {
        if (native_error)
            *native_error = ERROR_SUCCESS;
        return true;
    }

    DISPLAYCONFIG_SET_ADVANCED_COLOR_STATE state = {
        .header = {
            .type = DISPLAYCONFIG_DEVICE_INFO_SET_ADVANCED_COLOR_STATE,
            .size = sizeof(state),
            .adapterId = before.header.adapterId,
            .id = before.header.id,
        },
        .enableAdvancedColor = enabled,
    };
    LONG result = DisplayConfigSetDeviceInfo(&state.header);
    if (native_error)
        *native_error = (unsigned long)result;
    return result == ERROR_SUCCESS;
}

static const GUID q2prox_IID_IDXGIFactory1 =
    { 0x770aae78, 0xf26f, 0x4dba, { 0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87 } };
static const GUID q2prox_IID_IDXGIOutput6 =
    { 0x068346e8, 0xaaec, 0x4b84, { 0xad, 0xd7, 0x13, 0x7f, 0x51, 0x3f, 0x77, 0xa1 } };

static PFNCREATEDXGIFACTORY1 q2prox_CreateDXGIFactory1_;
static HMODULE q2prox_dxgi_;
static bool q2prox_dxgi_tried_;

static void win_get_dxgi_hdr_info_for_monitor_(HMONITOR target,
                                                vid_hdr_output_info_t *out)
{
    memset(out, 0, sizeof(*out));

    if (!target) {
        out->status = VID_HDR_PROBE_NO_OUTPUT_MATCH;
        return;
    }

    if (!q2prox_dxgi_tried_) {
        q2prox_dxgi_tried_ = true;
        q2prox_dxgi_ = LoadLibraryW(L"dxgi.dll");
        if (q2prox_dxgi_)
            q2prox_CreateDXGIFactory1_ = (PFNCREATEDXGIFACTORY1)
                GetProcAddress(q2prox_dxgi_, "CreateDXGIFactory1");
    }
    if (!q2prox_CreateDXGIFactory1_) {
        out->status = VID_HDR_PROBE_NO_DXGI;
        return;
    }

    IDXGIFactory1 *factory = NULL;
    if (FAILED(q2prox_CreateDXGIFactory1_(&q2prox_IID_IDXGIFactory1,
                                         (void **)&factory)) || !factory) {
        out->status = VID_HDR_PROBE_NO_DXGI;
        return;
    }

    IDXGIOutput *best = NULL;

    IDXGIAdapter1 *adapter = NULL;
    for (UINT a = 0; IDXGIFactory1_EnumAdapters1(factory, a, &adapter) == S_OK; a++) {
        IDXGIOutput *output = NULL;
        for (UINT o = 0; IDXGIAdapter1_EnumOutputs(adapter, o, &output) == S_OK; o++) {
            DXGI_OUTPUT_DESC desc;
            if (SUCCEEDED(IDXGIOutput_GetDesc(output, &desc))
             && desc.Monitor == target) {
                IDXGIOutput_AddRef(output);
                best = output;
            }
            IDXGIOutput_Release(output);
            if (best)
                break;
        }
        IDXGIAdapter1_Release(adapter);
        if (best)
            break;
    }

    if (!best) {
        IDXGIFactory1_Release(factory);
        out->status = VID_HDR_PROBE_NO_OUTPUT_MATCH;
        return;
    }

    IDXGIOutput6 *out6 = NULL;
    if (FAILED(IDXGIOutput_QueryInterface(best, &q2prox_IID_IDXGIOutput6, (void **)&out6)) || !out6) {
        /* Pre-Win10-1703: no DESC1 / no color-space info.  HDR state is
         * UNKNOWN here — never report it as "off". */
        DXGI_OUTPUT_DESC desc;
        if (SUCCEEDED(IDXGIOutput_GetDesc(best, &desc))) {
            WideCharToMultiByte(CP_UTF8, 0, desc.DeviceName, -1,
                                out->device_name, sizeof(out->device_name), NULL, NULL);
            win_query_displayconfig_(desc.DeviceName, out);
        }
        out->status = VID_HDR_PROBE_NO_OUTPUT6;
        IDXGIOutput_Release(best);
        IDXGIFactory1_Release(factory);
        return;
    }

    DXGI_OUTPUT_DESC1 d1;
    if (SUCCEEDED(IDXGIOutput6_GetDesc1(out6, &d1))) {
        out->status = VID_HDR_PROBE_OK;
        out->color_space = (unsigned)d1.ColorSpace;
        out->bits_per_color = d1.BitsPerColor;
        out->min_luminance = d1.MinLuminance;
        out->max_luminance = d1.MaxLuminance;
        out->max_full_frame_luminance = d1.MaxFullFrameLuminance;
        out->windows_hdr_enabled =
            (d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
        if (d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
            Q_strlcpy(out->color_space_name, "RGB_FULL_G2084_NONE_P2020 (HDR10)",
                      sizeof(out->color_space_name));
        else if (d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709)
            Q_strlcpy(out->color_space_name, "RGB_FULL_G22_NONE_P709 (SDR)",
                      sizeof(out->color_space_name));
        else
            Q_snprintf(out->color_space_name, sizeof(out->color_space_name),
                       "0x%x", (unsigned)d1.ColorSpace);
        WideCharToMultiByte(CP_UTF8, 0, d1.DeviceName, -1,
                            out->device_name, sizeof(out->device_name), NULL, NULL);
        win_query_displayconfig_(d1.DeviceName, out);
    } else {
        out->status = VID_HDR_PROBE_NO_OUTPUT6;
    }

    IDXGIOutput6_Release(out6);
    IDXGIOutput_Release(best);
    IDXGIFactory1_Release(factory);
}

void win_get_dxgi_hdr_info(vid_hdr_output_info_t *out)
{
    if (!win.wnd) {
        memset(out, 0, sizeof(*out));
        out->status = VID_HDR_PROBE_NO_WINDOW;
        return;
    }

    HMONITOR target = NULL;
    RECT wr;
    if (!IsIconic(win.wnd) && GetWindowRect(win.wnd, &wr)
     && wr.right > wr.left && wr.bottom > wr.top)
        target = MonitorFromRect(&wr, MONITOR_DEFAULTTONEAREST);
    if (!target)
        target = MonitorFromWindow(win.wnd, MONITOR_DEFAULTTOPRIMARY);

    win_get_dxgi_hdr_info_for_monitor_(target, out);
}

void win_get_pending_output_info(win_pending_output_info_t *out)
{
    memset(out, 0, sizeof(*out));

    HMONITOR target = NULL;
    bool exclusive = vid_fullscreen && vid_fullscreen->integer > 0
        && (!vid_desktop_fullscreen || !vid_desktop_fullscreen->integer);

    if (exclusive) {
        POINT origin = { 0, 0 };
        target = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
        Q_strlcpy(out->selection, "exclusive-primary", sizeof(out->selection));
    } else {
        vrect_t rc;
        if (VID_GetGeometry(&rc) && rc.width > 0 && rc.height > 0) {
            RECT rect = { rc.x, rc.y, rc.x + rc.width, rc.y + rc.height };
            target = MonitorFromRect(&rect, MONITOR_DEFAULTTONEAREST);
            Q_strlcpy(out->selection,
                      vid_desktop_fullscreen && vid_desktop_fullscreen->integer
                          ? "desktop-geometry" : "windowed-geometry",
                      sizeof(out->selection));
        }
    }

    if (!target) {
        POINT origin = { 0, 0 };
        target = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
        out->used_primary_fallback = true;
        Q_strlcpy(out->selection, "primary-fallback", sizeof(out->selection));
    }

    win_get_dxgi_hdr_info_for_monitor_(target, &out->output);
}

#else /* !Q2PROX_HAVE_DXGI16 — ancient toolchain without dxgi1_6.h */

void win_get_dxgi_hdr_info(vid_hdr_output_info_t *out)
{
    memset(out, 0, sizeof(*out));
    out->status = VID_HDR_PROBE_NO_DXGI;
}

void win_get_pending_output_info(win_pending_output_info_t *out)
{
    memset(out, 0, sizeof(*out));
    out->output.status = VID_HDR_PROBE_NO_DXGI;
    Q_strlcpy(out->selection, "dxgi-unavailable", sizeof(out->selection));
}

bool win_hdr_query_captured_target(const vid_hdr_output_info_t *captured,
                                   bool *enabled)
{
    (void)captured;
    if (enabled)
        *enabled = false;
    return false;
}

bool win_hdr_request_captured_target(const vid_hdr_output_info_t *captured,
                                     bool enabled, unsigned long *native_error)
{
    (void)captured;
    (void)enabled;
    if (native_error)
        *native_error = ERROR_NOT_SUPPORTED;
    return false;
}

#endif /* Q2PROX_HAVE_DXGI16 */

q2px_hdr_encode_t win_hdr_screenshot_encoder(void)
{
    static q2px_hdr_encode_t encode;
    if (encode)
        return encode;

    WCHAR path[MAX_OSPATH];
    DWORD length = GetModuleFileNameW(NULL, path, q_countof(path));
    if (!length || length >= q_countof(path))
        return NULL;
    WCHAR *name = wcsrchr(path, L'\\');
    if (!name || (size_t)(name - path) + 1 + q_countof(Q2PX_HDR_ENCODER_DLL) > q_countof(path))
        return NULL;
    memcpy(name + 1, Q2PX_HDR_ENCODER_DLL, sizeof(Q2PX_HDR_ENCODER_DLL));
    HMODULE module = LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                                                LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module)
        return NULL;
    encode = (q2px_hdr_encode_t)(void *)GetProcAddress(module, Q2PX_HDR_ENCODER_SYMBOL);
    if (!encode)
        FreeLibrary(module);
    /* Keep the loaded module until process exit, including across vid_restart
     * while the common worker may still be encoding a frame. */
    return encode;
}

/* Q2PRO-X 1.4 HDR-6C — JPEG XR true-HDR screenshot writer (Codex binding,
 * MD/reports/2026-06/report_chatgpt_2026-06-10_hdr6b_landed_review_response.md):
 *  - WIC WMP encoder (GUID_ContainerFormatWmp), .jxr extension;
 *  - pixel format GUID_WICPixelFormat128bppRGBAFloat, and if WIC substitutes
 *    anything else we ABORT — never write an SDR/non-float file named .jxr;
 *  - input is the raw FP16-backbuffer readback: linear scRGB units, tight
 *    RGBA float rows, BOTTOM-UP GL order (flipped here at WritePixels time),
 *    alpha already forced to 1.0 by the reader;
 *  - writes through IWICStream::InitializeFromFilename (WIC's own buffered
 *    file IO).  History: v1 did the same and hit hr=0x80070005 — the
 *    reserved file was intermittently created READONLY by the (now fixed)
 *    Q_fopen "wx" varargs-pmode UB in common/files.c; v2 detoured through a
 *    CreateStreamOnHGlobal memory stream, which turned out QUADRATIC in
 *    output size (the HGLOBAL reallocates+copies per WIC chunk: 20 MB ≈ 8 s,
 *    33 MB ≈ 20 s).  With the root cause fixed the file path is safe again
 *    and fast; SetFileAttributesW(NORMAL) right before the open sheds any
 *    stray R attribute as belt-and-suspenders;
 *  - synchronous on the caller thread (no async worker until COM/WIC
 *    lifetime is audited — binding item 6); CoInitializeEx is balanced,
 *    RPC_E_CHANGED_MODE (thread already in MTA) is tolerated since WIC
 *    works in either apartment;
 *  - windowscodecs.dll arrives via CoCreateInstance (ole32 is already
 *    linked) — no new link dependency; local GUID constants, same pattern
 *    as the DXGI probe above;
 *  - ImageQuality 1.0 requests lossless JXR (capture fidelity); the
 *    property write is non-fatal if the encoder ignores it. */
#if defined(__has_include)
#if __has_include(<wincodec.h>)
#define Q2PROX_HAVE_WINCODEC 1
#endif
#endif

#ifdef Q2PROX_HAVE_WINCODEC

#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <wincodec.h>

static const GUID q2prox_CLSID_WICImagingFactory =
    { 0xcacaf262, 0x9370, 0x4615, { 0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a } };
static const GUID q2prox_IID_IWICImagingFactory =
    { 0xec5ec8a9, 0xc395, 0x4314, { 0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70 } };
static const GUID q2prox_GUID_ContainerFormatWmp =
    { 0x57a37caa, 0x367a, 0x4540, { 0x91, 0x6b, 0xf1, 0x83, 0xc5, 0x09, 0x3a, 0x4b } };
static const GUID q2prox_GUID_WICPixelFormat128bppRGBAFloat =
    { 0x6fddc324, 0x4e03, 0x4bfe, { 0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x19 } };

int win_write_jxr(const char *filename, float *rgba, int width, int height)
{
    IWICImagingFactory      *factory = NULL;
    IWICStream              *stream = NULL;
    IWICBitmapEncoder       *encoder = NULL;
    IWICBitmapFrameEncode   *frame = NULL;
    IPropertyBag2           *props = NULL;
    WICPixelFormatGUID      fmt;
    WCHAR                   wide[MAX_OSPATH];
    HRESULT                 hr = S_OK;
    bool                    com_inited = false;
    int                     ret = Q_ERR_FAILURE;
    const char              *stage;

    if (!filename || width < 1 || height < 1)
        return Q_ERR(EINVAL);

    /* own overflow bound (mirrors IMG_ReadPixelsHDR) — public symbol, do not
     * rely on the current sole caller for the 32-bit stride math below */
    if (width > INT_MAX / 16 / height)
        return Q_ERR(EOVERFLOW);

    if (!MultiByteToWideChar(CP_ACP, 0, filename, -1, wide, q_countof(wide)))
        return Q_ERR(ENAMETOOLONG);

    stage = "CoInitializeEx";
    hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(hr))
        com_inited = true;
    else if (hr != RPC_E_CHANGED_MODE)
        goto fail;

    stage = "CoCreateInstance(WICImagingFactory)";
    hr = CoCreateInstance(&q2prox_CLSID_WICImagingFactory, NULL,
                          CLSCTX_INPROC_SERVER,
                          &q2prox_IID_IWICImagingFactory, (void **)&factory);
    if (FAILED(hr) || !factory)
        goto fail;

    stage = "CreateStream";
    hr = IWICImagingFactory_CreateStream(factory, &stream);
    if (FAILED(hr) || !stream)
        goto fail;

    /* belt-and-suspenders vs the (root-fixed) readonly-at-creation bug */
    SetFileAttributesW(wide, FILE_ATTRIBUTE_NORMAL);

    stage = "InitializeFromFilename";
    hr = IWICStream_InitializeFromFilename(stream, wide, GENERIC_WRITE);
    if (FAILED(hr))
        goto fail;

    stage = "CreateEncoder(Wmp)";
    hr = IWICImagingFactory_CreateEncoder(factory, &q2prox_GUID_ContainerFormatWmp,
                                          NULL, &encoder);
    if (FAILED(hr) || !encoder)
        goto fail;

    stage = "Encoder Initialize";
    hr = IWICBitmapEncoder_Initialize(encoder, (IStream *)stream,
                                      WICBitmapEncoderNoCache);
    if (FAILED(hr))
        goto fail;

    stage = "CreateNewFrame";
    hr = IWICBitmapEncoder_CreateNewFrame(encoder, &frame, &props);
    if (FAILED(hr) || !frame)
        goto fail;

    if (props) {
        PROPBAG2 opt;
        VARIANT val;
        memset(&opt, 0, sizeof(opt));
        memset(&val, 0, sizeof(val));
        opt.pstrName = (LPOLESTR)L"ImageQuality";
        val.vt = VT_R4;
        val.fltVal = 1.0f;          /* 1.0 = lossless for the WMP encoder */
        hr = IPropertyBag2_Write(props, 1, &opt, &val);
        if (FAILED(hr))             /* non-fatal: encoder default (lossy 0.9) */
            Com_DPrintf("JXR: lossless ImageQuality not accepted (hr=0x%08lx), "
                        "encoder default applies.\n", (unsigned long)hr);
    }

    stage = "Frame Initialize";
    hr = IWICBitmapFrameEncode_Initialize(frame, props);
    if (FAILED(hr))
        goto fail;

    stage = "SetSize";
    hr = IWICBitmapFrameEncode_SetSize(frame, width, height);
    if (FAILED(hr))
        goto fail;

    stage = "SetPixelFormat";
    fmt = q2prox_GUID_WICPixelFormat128bppRGBAFloat;
    hr = IWICBitmapFrameEncode_SetPixelFormat(frame, &fmt);
    if (FAILED(hr))
        goto fail;
    if (!IsEqualGUID(&fmt, &q2prox_GUID_WICPixelFormat128bppRGBAFloat)) {
        Com_EPrintf("JXR: WIC substituted a non-scRGB-float pixel format; "
                    "refusing to write an SDR file named .jxr.\n");
        goto out;
    }

    stage = "WritePixels";
    {
        /* One bulk WritePixels call.  The per-scanline variant (2160 COM
         * calls at 4K) made a capture take many seconds — WIC encodes this
         * whole resolution in well under a second when fed in one piece.
         * GL rows are bottom-up, WIC wants top-down: flip in place (the
         * caller's buffer is consumed — documented in the prototype). */
        UINT   stride = (UINT)width * 4 * sizeof(float);
        size_t fpp    = (size_t)width * 4;
        float  *tmp   = malloc(stride);

        if (!tmp) {
            ret = Q_ERR(ENOMEM);
            goto out;
        }
        for (int y = 0; y < height / 2; y++) {
            float *a = rgba + (size_t)y * fpp;
            float *b = rgba + (size_t)(height - 1 - y) * fpp;
            memcpy(tmp, a, stride);
            memcpy(a, b, stride);
            memcpy(b, tmp, stride);
        }
        free(tmp);

        hr = IWICBitmapFrameEncode_WritePixels(frame, height, stride,
                (UINT)((size_t)stride * height), (BYTE *)rgba);
        if (FAILED(hr))
            goto fail;
    }

    stage = "Frame Commit";
    hr = IWICBitmapFrameEncode_Commit(frame);
    if (FAILED(hr))
        goto fail;

    stage = "Encoder Commit";
    hr = IWICBitmapEncoder_Commit(encoder);
    if (FAILED(hr))
        goto fail;

    ret = Q_ERR_SUCCESS;
    goto out;

fail:
    Com_EPrintf("JXR: %s failed (hr=0x%08lx).\n", stage, (unsigned long)hr);
out:
    if (props)
        IPropertyBag2_Release(props);
    if (frame)
        IWICBitmapFrameEncode_Release(frame);
    if (encoder)
        IWICBitmapEncoder_Release(encoder);
    if (stream)
        IWICStream_Release(stream);
    if (factory)
        IWICImagingFactory_Release(factory);
    if (com_inited)
        CoUninitialize();
    return ret;
}

#else /* !Q2PROX_HAVE_WINCODEC — toolchain without wincodec.h */

int win_write_jxr(const char *filename, float *rgba, int width, int height)
{
    Com_EPrintf("JXR support not compiled in (no wincodec.h in toolchain).\n");
    return Q_ERR(ENOSYS);
}

#endif /* Q2PROX_HAVE_WINCODEC */
