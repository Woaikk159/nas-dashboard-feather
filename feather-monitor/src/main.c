#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#define NTDDI_VERSION 0x0A000000
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include <math.h>

#include "monitor.h"
#include "telemetry.h"
#include "render.h"
#include "layout.h"
#include "resource.h"

#define APP_NAME L"Feather Monitor"
#define APP_CLASS L"FeatherMonitorWindow"
#define APP_MUTEX L"Local\\FeatherMonitor.SingleInstance"
#define APP_RUN_KEY L"FeatherMonitor"

#define WM_TRAY_CALLBACK (WM_APP + 1)
#define WM_SHOW_FROM_OTHER (WM_APP + 2)

#define TIMER_POLL 1
#define TIMER_WARM 2

#define IDM_TOGGLE_SHOW 40001
#define IDM_COMPACT 40002
#define IDM_TOPMOST 40003
#define IDM_AUTOSTART 40005
#define IDM_INTERVAL_BASE 40010
#define IDM_INTERVAL_LAST 40013
#define IDM_EXIT 40020

typedef struct {
    BOOL compact;
    BOOL topmost;
    int interval_ms;
    int x, y;
    BOOL pos_valid;
} FmConfig;

typedef struct {
    HINSTANCE inst;
    HWND hwnd;
    HICON icon_big, icon_small, icon_tray;
    UINT msg_taskbar_created;

    FmMonitor *mon;
    FmSnapshot snap;
    FmRenderer *ren;
    FmConfig cfg;

    int win_x, win_y;
    int px_w, px_h;
    UINT dpi;
    BOOL visible;
    BOOL tray_added;
    BOOL tray_hint_shown;
    BOOL mouse_tracking;
    int hover; /* 0 none, 1 mode button, 2 close button */

    BOOL dragging;
    POINT drag_cursor;
    POINT drag_origin;

    int tick_count;
} FmApp;

/* ------------------------------------------------------------------------- */
/* helpers                                                                    */
/* ------------------------------------------------------------------------- */
static void trim_working_set(void)
{
    /* The composited bitmap already lives in DWM; let Windows page our rarely
       touched pages out so the idle footprint stays tiny. */
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}

static const int kIntervals[] = {500, 1000, 2000, 5000};

static int interval_index(int ms)
{
    for (int i = 0; i < 4; i++) if (kIntervals[i] == ms) return i;
    return 1;
}

static void config_path(wchar_t *out, size_t n)
{
    out[0] = 0;
    wchar_t appdata[MAX_PATH];
    if (!GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH)) return;
    wchar_t dir[MAX_PATH + 32];
    swprintf(dir, MAX_PATH + 32, L"%ls\\FeatherMonitor", appdata);
    CreateDirectoryW(dir, NULL);
    swprintf(out, n, L"%ls\\settings.ini", dir);
}

static void config_load(FmConfig *c)
{
    ZeroMemory(c, sizeof(*c));
    c->topmost = TRUE;
    c->interval_ms = 1000;
    wchar_t path[MAX_PATH + 64];
    config_path(path, MAX_PATH + 64);
    if (!path[0]) return;

    c->compact = GetPrivateProfileIntW(L"feather", L"compact", 0, path) != 0;
    c->topmost = GetPrivateProfileIntW(L"feather", L"topmost", 1, path) != 0;
    int iv = GetPrivateProfileIntW(L"feather", L"interval_ms", 1000, path);
    if (interval_index(iv) == 1 && iv != 1000) iv = 1000;
    c->interval_ms = iv;

    wchar_t buf[64];
    GetPrivateProfileStringW(L"feather", L"x", L"", buf, 64, path);
    if (buf[0]) {
        c->x = _wtoi(buf);
        GetPrivateProfileStringW(L"feather", L"y", L"", buf, 64, path);
        if (buf[0]) {
            c->y = _wtoi(buf);
            c->pos_valid = TRUE;
        }
    }
}

static void config_save(FmApp *a)
{
    wchar_t path[MAX_PATH + 64];
    config_path(path, MAX_PATH + 64);
    if (!path[0]) return;
    wchar_t buf[64];
    WritePrivateProfileStringW(L"feather", L"compact", a->cfg.compact ? L"1" : L"0", path);
    WritePrivateProfileStringW(L"feather", L"topmost", a->cfg.topmost ? L"1" : L"0", path);
    swprintf(buf, 64, L"%d", a->cfg.interval_ms);
    WritePrivateProfileStringW(L"feather", L"interval_ms", buf, path);
    swprintf(buf, 64, L"%d", a->win_x);
    WritePrivateProfileStringW(L"feather", L"x", buf, path);
    swprintf(buf, 64, L"%d", a->win_y);
    WritePrivateProfileStringW(L"feather", L"y", buf, path);
}

static void clamp_window_pos(int *x, int *y, int w, int h)
{
    RECT rc = {*x, *y, *x + w, *y + h};
    HMONITOR mon = MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi;
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi)) {
        RECT wa = mi.rcWork;
        int max_x = wa.right - w;
        int max_y = wa.bottom - h;
        if (*x > max_x) *x = max_x;
        if (*x < wa.left) *x = wa.left;
        if (*y > max_y) *y = max_y;
        if (*y < wa.top) *y = wa.top;
    }
}

static UINT query_system_dpi(void)
{
    typedef UINT (WINAPI *GetDpiForSystemFn)(void);
    HMODULE u = GetModuleHandleW(L"user32.dll");
    if (u) {
        GetDpiForSystemFn fn = (GetDpiForSystemFn)(void *)GetProcAddress(u, "GetDpiForSystem");
        if (fn) {
            UINT d = fn();
            if (d >= 72) return d;
        }
    }
    HDC dc = GetDC(NULL);
    UINT d = (UINT)GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(NULL, dc);
    return d >= 72 ? d : 96;
}

static UINT query_window_dpi(HWND hwnd)
{
    typedef UINT (WINAPI *GetDpiForWindowFn)(HWND);
    HMODULE u = GetModuleHandleW(L"user32.dll");
    if (u) {
        GetDpiForWindowFn fn = (GetDpiForWindowFn)(void *)GetProcAddress(u, "GetDpiForWindow");
        if (fn) {
            UINT d = fn(hwnd);
            if (d >= 72) return d;
        }
    }
    return query_system_dpi();
}

static void enable_dpi_awareness(void)
{
    typedef BOOL (WINAPI *SetProcessDpiAwarenessContextFn)(HANDLE);
    HMODULE u = GetModuleHandleW(L"user32.dll");
    if (u) {
        SetProcessDpiAwarenessContextFn fn =
            (SetProcessDpiAwarenessContextFn)(void *)GetProcAddress(u, "SetProcessDpiAwarenessContext");
        if (fn && fn((HANDLE)(LONG_PTR)-4)) return; /* PER_MONITOR_AWARE_V2 */
    }
    SetProcessDPIAware();
}

/* ------------------------------------------------------------------------- */
/* autostart                                                                  */
/* ------------------------------------------------------------------------- */
static BOOL autostart_enabled(void)
{
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                      0, KEY_READ, &key) != ERROR_SUCCESS)
        return FALSE;
    wchar_t data[1024];
    DWORD type = 0, size = sizeof(data);
    BOOL ok = RegQueryValueExW(key, APP_RUN_KEY, NULL, &type, (BYTE *)data, &size) == ERROR_SUCCESS &&
              (type == REG_SZ || type == REG_EXPAND_SZ);
    RegCloseKey(key);
    return ok;
}

static void set_autostart(BOOL on)
{
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                      0, KEY_SET_VALUE, &key) != ERROR_SUCCESS)
        return;
    if (on) {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(NULL, exe, MAX_PATH);
        wchar_t cmd[MAX_PATH + 32];
        swprintf(cmd, MAX_PATH + 32, L"\"%ls\" --minimized", exe);
        RegSetValueExW(key, APP_RUN_KEY, 0, REG_SZ, (const BYTE *)cmd,
                       (DWORD)((wcslen(cmd) + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(key, APP_RUN_KEY);
    }
    RegCloseKey(key);
}

/* ------------------------------------------------------------------------- */
/* window / rendering plumbing                                                */
/* ------------------------------------------------------------------------- */
static void apply_layered(FmApp *a)
{
    if (!a->hwnd || !a->ren) return;
    HDC screen = GetDC(NULL);
    POINT dst = {a->win_x, a->win_y};
    SIZE sz = {a->px_w, a->px_h};
    POINT src = {0, 0};
    BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(a->hwnd, screen, &dst, &sz, fm_renderer_dc(a->ren), &src, 0, &bf, ULW_ALPHA);
    ReleaseDC(NULL, screen);
}

static void render_now(FmApp *a)
{
    if (!a->ren) return;
    fm_renderer_update(a->ren, &a->snap, a->hover);
    apply_layered(a);
}

static BOOL build_renderer(FmApp *a, BOOL compact, int rows, BOOL initial)
{
    FmLayout L;
    fm_layout_compute(&L, compact, rows);
    float scale = (float)a->dpi / 96.0f;
    int pxw = (int)lroundf((L.w + 2.0f * FM_MARGIN) * scale);
    int pxh = (int)lroundf((L.h + 2.0f * FM_MARGIN) * scale);
    FmRenderer *nr = fm_renderer_create(scale, compact, rows);
    if (!nr) return FALSE;

    int nx, ny;
    if (initial) {
        nx = a->cfg.x;
        ny = a->cfg.y;
        if (!a->cfg.pos_valid) {
            RECT wa;
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
            nx = wa.right - pxw - 18;
            ny = wa.top + 18;
        }
        clamp_window_pos(&nx, &ny, pxw, pxh);
    } else {
        int old_right = a->win_x + (a->ren ? fm_renderer_px_w(a->ren) : pxw);
        nx = old_right - pxw;
        ny = a->win_y;
        clamp_window_pos(&nx, &ny, pxw, pxh);
    }

    if (a->ren) fm_renderer_destroy(a->ren);
    a->ren = nr;
    a->px_w = pxw;
    a->px_h = pxh;
    a->win_x = nx;
    a->win_y = ny;
    if (a->hwnd)
        SetWindowPos(a->hwnd, NULL, nx, ny, pxw, pxh, SWP_NOZORDER | SWP_NOACTIVATE);
    return TRUE;
}

/* ------------------------------------------------------------------------- */
/* tray icon                                                                  */
/* ------------------------------------------------------------------------- */
static void tray_add(FmApp *a)
{
    NOTIFYICONDATAW nid;
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = a->hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_TRAY_CALLBACK;
    nid.hIcon = a->icon_tray ? a->icon_tray : a->icon_small;
    wcsncpy(nid.szTip, L"Feather · 极轻系统监控", 127);
    a->tray_added = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
}

static void tray_remove(FmApp *a)
{
    if (!a->tray_added) return;
    NOTIFYICONDATAW nid;
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = a->hwnd;
    nid.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    a->tray_added = FALSE;
}

static void tray_balloon(FmApp *a)
{
    NOTIFYICONDATAW nid;
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = a->hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_INFO | NIIF_NOSOUND;
    nid.uTimeout = 4000;
    wcsncpy(nid.szInfoTitle, L"Feather 仍在后台运行", 63);
    wcsncpy(nid.szInfo, L"点击托盘图标可以重新打开面板，右键可退出。", 255);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

/* ------------------------------------------------------------------------- */
/* polling                                                                    */
/* ------------------------------------------------------------------------- */
static void start_timers(FmApp *a)
{
    SetTimer(a->hwnd, TIMER_POLL, (UINT)a->cfg.interval_ms, NULL);
    SetTimer(a->hwnd, TIMER_WARM, 140, NULL);
}

static void stop_timers(FmApp *a)
{
    KillTimer(a->hwnd, TIMER_POLL);
    KillTimer(a->hwnd, TIMER_WARM);
}

static void hide_panel(FmApp *a, BOOL from_button)
{
    if (!a->visible) return;
    stop_timers(a);
    a->visible = FALSE;
    a->hover = 0;
    a->mouse_tracking = FALSE;
    a->dragging = FALSE;
    ShowWindow(a->hwnd, SW_HIDE);
    trim_working_set();
    config_save(a);
    if (from_button && !a->tray_hint_shown) {
        a->tray_hint_shown = TRUE;
        tray_balloon(a);
    }
}

static void show_panel(FmApp *a)
{
    if (a->visible || !a->ren) return;
    clamp_window_pos(&a->win_x, &a->win_y, a->px_w, a->px_h);
    SetWindowPos(a->hwnd, NULL, a->win_x, a->win_y, a->px_w, a->px_h, SWP_NOZORDER | SWP_NOACTIVATE);

    fm_monitor_reset_baseline(a->mon);
    fm_monitor_sample(a->mon, &a->snap);
    a->hover = 0;
    render_now(a);
    ShowWindow(a->hwnd, SW_SHOWNOACTIVATE);
    a->visible = TRUE;
    start_timers(a);
    trim_working_set();
}

static void toggle_visible(FmApp *a)
{
    if (a->visible) hide_panel(a, FALSE);
    else show_panel(a);
}

static void sample_and_render(FmApp *a)
{
    fm_monitor_sample(a->mon, &a->snap);
    int rows = fm_clamp_vol_rows(a->snap.volume_count);
    if (a->ren && rows != fm_renderer_layout(a->ren)->vol_rows) {
        build_renderer(a, a->cfg.compact, rows, FALSE);
    }
    render_now(a);
    if (++a->tick_count % 15 == 0) trim_working_set();
}

static void set_compact(FmApp *a, BOOL compact)
{
    a->cfg.compact = compact;
    int rows = fm_clamp_vol_rows(a->snap.volume_count);
    a->hover = 0;
    if (build_renderer(a, compact, rows, FALSE) && a->visible) render_now(a);
    config_save(a);
}

/* ------------------------------------------------------------------------- */
/* menu                                                                       */
/* ------------------------------------------------------------------------- */
static void handle_command(FmApp *a, int cmd)
{
    if (cmd == IDM_TOGGLE_SHOW) {
        toggle_visible(a);
    } else if (cmd == IDM_COMPACT) {
        set_compact(a, !a->cfg.compact);
    } else if (cmd == IDM_TOPMOST) {
        a->cfg.topmost = !a->cfg.topmost;
        config_save(a);
        SetWindowPos(a->hwnd, a->cfg.topmost ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    } else if (cmd == IDM_AUTOSTART) {
        set_autostart(!autostart_enabled());
    } else if (cmd >= IDM_INTERVAL_BASE && cmd <= IDM_INTERVAL_LAST) {
        a->cfg.interval_ms = kIntervals[cmd - IDM_INTERVAL_BASE];
        config_save(a);
        if (a->visible) {
            KillTimer(a->hwnd, TIMER_POLL);
            SetTimer(a->hwnd, TIMER_POLL, (UINT)a->cfg.interval_ms, NULL);
        }
    } else if (cmd == IDM_EXIT) {
        DestroyWindow(a->hwnd);
    }
}

static void show_menu(FmApp *a, POINT pt)
{
    HMENU m = CreatePopupMenu();
    if (!m) return;
    AppendMenuW(m, MF_STRING, IDM_TOGGLE_SHOW, a->visible ? L"隐藏到托盘" : L"显示面板");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING | (a->cfg.compact ? MF_CHECKED : 0), IDM_COMPACT, L"精简模式");
    AppendMenuW(m, MF_STRING | (a->cfg.topmost ? MF_CHECKED : 0), IDM_TOPMOST, L"始终置顶");
    AppendMenuW(m, MF_STRING | (autostart_enabled() ? MF_CHECKED : 0), IDM_AUTOSTART, L"开机自启");

    HMENU sub = CreatePopupMenu();
    static const wchar_t *labels[] = {L"0.5 秒", L"1 秒", L"2 秒", L"5 秒"};
    for (int i = 0; i < 4; i++)
        AppendMenuW(sub, MF_STRING, IDM_INTERVAL_BASE + i, labels[i]);
    CheckMenuRadioItem(sub, IDM_INTERVAL_BASE, IDM_INTERVAL_LAST,
                       IDM_INTERVAL_BASE + interval_index(a->cfg.interval_ms), MF_BYCOMMAND);
    AppendMenuW(m, MF_POPUP, (UINT_PTR)sub, L"刷新间隔");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, IDM_EXIT, L"退出 Feather");

    SetForegroundWindow(a->hwnd);
    int cmd = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                               pt.x, pt.y, a->hwnd, NULL);
    DestroyMenu(m);
    PostMessageW(a->hwnd, WM_NULL, 0, 0);
    if (cmd) handle_command(a, cmd);
}

/* ------------------------------------------------------------------------- */
/* mouse helpers                                                              */
/* ------------------------------------------------------------------------- */
static void client_to_logical(FmApp *a, POINT pt, float *lx, float *ly)
{
    float scale = (float)a->dpi / 96.0f;
    *lx = (float)pt.x / scale - FM_MARGIN;
    *ly = (float)pt.y / scale - FM_MARGIN;
}

static int hit_button(FmApp *a, float lx, float ly)
{
    if (!a->ren) return 0;
    const FmLayout *L = fm_renderer_layout(a->ren);
    if (fm_rect_contains(L->btn_mode, lx, ly)) return 1;
    if (fm_rect_contains(L->btn_close, lx, ly)) return 2;
    return 0;
}

static BOOL in_drag_area(FmApp *a, float lx, float ly)
{
    if (!a->ren) return FALSE;
    const FmLayout *L = fm_renderer_layout(a->ren);
    if (hit_button(a, lx, ly)) return FALSE;
    if (L->compact) {
        return lx >= 0.0f && lx < L->btn_close.x && ly >= 0.0f && ly < L->h;
    }
    return lx >= 0.0f && lx < L->btn_mode.x && ly >= 0.0f && ly < 64.0f;
}

/* ------------------------------------------------------------------------- */
/* window procedure                                                           */
/* ------------------------------------------------------------------------- */
static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    FmApp *a = (FmApp *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

    if (msg == WM_NCCREATE) {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lParam;
        a = (FmApp *)cs->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)a);
        if (a) a->hwnd = hwnd;
        return TRUE;
    }
    if (!a) return DefWindowProcW(hwnd, msg, wParam, lParam);

    if (a->msg_taskbar_created && msg == a->msg_taskbar_created) {
        a->tray_added = FALSE;
        tray_add(a);
        return 0;
    }

    switch (msg) {
    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_TIMER:
        if (wParam == TIMER_WARM) {
            KillTimer(hwnd, TIMER_WARM);
            sample_and_render(a);
        } else if (wParam == TIMER_POLL) {
            sample_and_render(a);
        }
        return 0;

    case WM_MOUSEMOVE: {
        if (a->dragging) {
            POINT cur;
            GetCursorPos(&cur);
            int nx = a->drag_origin.x + (cur.x - a->drag_cursor.x);
            int ny = a->drag_origin.y + (cur.y - a->drag_cursor.y);
            a->win_x = nx;
            a->win_y = ny;
            SetWindowPos(hwnd, NULL, nx, ny, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        if (!a->mouse_tracking) {
            TRACKMOUSEEVENT tme;
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            tme.dwHoverTime = 0;
            TrackMouseEvent(&tme);
            a->mouse_tracking = TRUE;
        }
        POINT pt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        float lx, ly;
        client_to_logical(a, pt, &lx, &ly);
        int hv = hit_button(a, lx, ly);
        if (hv != a->hover) {
            a->hover = hv;
            if (a->visible) render_now(a);
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        a->mouse_tracking = FALSE;
        if (!a->dragging && a->hover != 0) {
            a->hover = 0;
            if (a->visible) render_now(a);
        }
        return 0;

    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            POINT pt;
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            float lx, ly;
            client_to_logical(a, pt, &lx, &ly);
            if (a->dragging) {
                SetCursor(LoadCursorW(NULL, IDC_SIZEALL));
            } else if (hit_button(a, lx, ly)) {
                SetCursor(LoadCursorW(NULL, IDC_HAND));
            } else if (in_drag_area(a, lx, ly)) {
                SetCursor(LoadCursorW(NULL, IDC_SIZEALL));
            } else {
                SetCursor(LoadCursorW(NULL, IDC_ARROW));
            }
            return TRUE;
        }
        break;

    case WM_LBUTTONDOWN: {
        POINT pt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        float lx, ly;
        client_to_logical(a, pt, &lx, &ly);
        int btn = hit_button(a, lx, ly);
        if (btn == 1) {
            set_compact(a, !a->cfg.compact);
            return 0;
        }
        if (btn == 2) {
            hide_panel(a, TRUE);
            return 0;
        }
        if (in_drag_area(a, lx, ly)) {
            a->dragging = TRUE;
            GetCursorPos(&a->drag_cursor);
            a->drag_origin.x = a->win_x;
            a->drag_origin.y = a->win_y;
            SetCapture(hwnd);
            SetCursor(LoadCursorW(NULL, IDC_SIZEALL));
        }
        return 0;
    }

    case WM_LBUTTONUP:
        if (a->dragging) {
            a->dragging = FALSE;
            ReleaseCapture();
            clamp_window_pos(&a->win_x, &a->win_y, a->px_w, a->px_h);
            SetWindowPos(hwnd, NULL, a->win_x, a->win_y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            config_save(a);
        }
        return 0;

    case WM_CAPTURECHANGED:
        a->dragging = FALSE;
        return 0;

    case WM_LBUTTONDBLCLK: {
        POINT pt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        float lx, ly;
        client_to_logical(a, pt, &lx, &ly);
        if (in_drag_area(a, lx, ly)) {
            if (a->dragging) {
                a->dragging = FALSE;
                ReleaseCapture();
            }
            set_compact(a, !a->cfg.compact);
        }
        return 0;
    }

    case WM_RBUTTONUP:
    case WM_CONTEXTMENU: {
        POINT pt;
        GetCursorPos(&pt);
        show_menu(a, pt);
        return 0;
    }

    case WM_CLOSE:
        hide_panel(a, FALSE);
        return 0;

    case WM_TRAY_CALLBACK: {
        UINT ev = LOWORD(lParam);
        if (ev == WM_LBUTTONUP) {
            toggle_visible(a);
        } else if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
            POINT pt;
            GetCursorPos(&pt);
            show_menu(a, pt);
        }
        return 0;
    }

    case WM_SHOW_FROM_OTHER:
        if (!a->visible) {
            show_panel(a);
        } else {
            /* Surface without overriding the user's always-on-top preference. */
            SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        return 0;

    case WM_DPICHANGED: {
        UINT nd = HIWORD(wParam);
        if (nd >= 72 && nd != a->dpi) {
            a->dpi = nd;
            a->hover = 0;
            int rows = fm_clamp_vol_rows(a->snap.volume_count);
            if (build_renderer(a, a->cfg.compact, rows, FALSE) && a->visible) render_now(a);
        }
        return 0;
    }

    case WM_DISPLAYCHANGE:
        if (a->visible) {
            clamp_window_pos(&a->win_x, &a->win_y, a->px_w, a->px_h);
            SetWindowPos(hwnd, NULL, a->win_x, a->win_y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            config_save(a);
        }
        return 0;

    case WM_ENDSESSION:
        if (wParam) config_save(a);
        return 0;

    case WM_DESTROY:
        stop_timers(a);
        tray_remove(a);
        config_save(a);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* ------------------------------------------------------------------------- */
/* CLI modes: snapshot / dump                                                 */
/* ------------------------------------------------------------------------- */
static int run_snapshot(const wchar_t *out_path, float scale, BOOL compact, int samples, int interval_ms)
{
    FmMonitor *m = fm_monitor_create();
    if (!m) return 1;
    FmSnapshot s;
    ZeroMemory(&s, sizeof(s));
    if (samples < 2) samples = 2;
    if (samples > 200) samples = 200;
    if (interval_ms < 20) interval_ms = 20;
    for (int i = 0; i < samples; i++) {
        fm_monitor_sample(m, &s);
        if (i < samples - 1) Sleep((DWORD)interval_ms);
    }
    int rows = fm_clamp_vol_rows(s.volume_count);
    FmRenderer *r = fm_renderer_create(scale, compact, rows);
    if (!r) {
        fm_monitor_destroy(m);
        return 2;
    }
    fm_renderer_update(r, &s, 0);
    /* Mirror the live widget's steady state: warm renderer, trim cold pages,
       rebase the counters, then take one real 1-second reading before the
       final frame. */
    trim_working_set();
    fm_monitor_reset_baseline(m);
    FmSnapshot base;
    ZeroMemory(&base, sizeof(base));
    fm_monitor_sample(m, &base);
    Sleep(1000);
    fm_monitor_sample(m, &s);
    fm_renderer_update(r, &s, 0);
    wchar_t full[1024];
    DWORD n = GetFullPathNameW(out_path, 1024, full, NULL);
    const wchar_t *path = (n > 0 && n < 1024) ? full : out_path;
    BOOL ok = fm_renderer_save_png(r, path);
    fm_renderer_destroy(r);
    fm_monitor_destroy(m);
    return ok ? 0 : 3;
}

static void json_utf8(FILE *f, const wchar_t *s)
{
    char buf[512];
    int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, buf, sizeof(buf), NULL, NULL);
    if (n <= 1) {
        fputs("\"\"", f);
        return;
    }
    n--;
    fputc('"', f);
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)buf[i];
        if (c == '"' || c == '\\') {
            fputc('\\', f);
            fputc(c, f);
        } else if (c == '\n') {
            fputs("\\n", f);
        } else if (c < 0x20) {
            fprintf(f, "\\u%04x", c);
        } else {
            fputc(c, f);
        }
    }
    fputc('"', f);
}

static int run_dump(const wchar_t *out_path)
{
    FmMonitor *m = fm_monitor_create();
    if (!m) return 1;
    FmSnapshot s;
    ZeroMemory(&s, sizeof(s));
    for (int i = 0; i < 8; i++) {
        fm_monitor_sample(m, &s);
        Sleep(i == 0 ? 200 : 250);
    }
    wchar_t full[1024];
    DWORD n = GetFullPathNameW(out_path, 1024, full, NULL);
    const wchar_t *path = (n > 0 && n < 1024) ? full : out_path;
    FILE *f = _wfopen(path, L"wb");
    if (!f) {
        fm_monitor_destroy(m);
        return 2;
    }
    fputs("{\n", f);
    fprintf(f, "  \"cpu\": {\"percent\": %.2f, \"cores\": %d, \"threads\": %d, \"mhz\": %.0f, \"name\": ",
            s.cpu_total, s.cpu_core_count, s.cpu_thread_count, s.cpu_mhz);
    json_utf8(f, s.cpu_name);
    fputs("},\n", f);
    fprintf(f, "  \"gpu\": {\"present\": %s, \"percent\": %.2f, \"name\": ", s.gpu.present ? "true" : "false", s.gpu.util);
    json_utf8(f, s.gpu.name);
    fprintf(f, ", \"mem_used_gb\": %.3f, \"mem_total_gb\": %.3f, \"has_mem\": %s},\n",
            s.gpu.mem_used / 1073741824.0, s.gpu.mem_total / 1073741824.0, s.gpu.has_mem ? "true" : "false");
    fprintf(f, "  \"memory\": {\"percent\": %.2f, \"used_gb\": %.2f, \"total_gb\": %.2f, \"avail_gb\": %.2f},\n",
            s.mem_percent, s.mem_used / 1073741824.0, s.mem_total / 1073741824.0, s.mem_avail / 1073741824.0);
    fputs("  \"network\": {\"ok\": ", f);
    fputs(s.net_ok ? "true" : "false", f);
    fputs(", \"name\": ", f);
    json_utf8(f, s.net_name);
    fprintf(f, ", \"down_bps\": %.0f, \"up_bps\": %.0f},\n", s.net_down, s.net_up);
    fprintf(f, "  \"disk\": {\"ok\": %s, \"read_bps\": %.0f, \"write_bps\": %.0f, \"active_percent\": %.1f},\n",
            s.disk_ok ? "true" : "false", s.disk_read, s.disk_write, s.disk_active);
    fputs("  \"volumes\": [", f);
    for (int i = 0; i < s.volume_count; i++) {
        fprintf(f, "%s{\"letter\": \"%c\", \"label\": ", i ? ", " : "", s.volumes[i].letter);
        json_utf8(f, s.volumes[i].label);
        fprintf(f, ", \"used_gb\": %.2f, \"total_gb\": %.2f}", s.volumes[i].used / 1073741824.0,
                s.volumes[i].total / 1073741824.0);
    }
    fputs("],\n", f);
    fprintf(f, "  \"self\": {\"working_set_mb\": %.2f, \"private_mb\": %.2f, \"cpu_percent\": %.4f},\n",
            s.self_ws_mb, s.self_private_mb, s.self_cpu_pct);
    fprintf(f, "  \"uptime_ms\": %llu,\n  \"history_count\": %d\n}\n", s.uptime_ms, s.hist_count);
    fclose(f);
    fm_monitor_destroy(m);
    return 0;
}

/* Push mode: headless, sample once a second and UDP-push JSON telemetry to a
   NAS dashboard (e.g. --push 192.0.2.10:8091). */
static int run_push(const wchar_t *target)
{
    FmMonitor *m = fm_monitor_create();
    if (!m) return 1;
    FmTelemetry *tel = fm_telemetry_create(target);
    if (!tel) {
        fm_monitor_destroy(m);
        return 2;
    }
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    FmSnapshot s;
    ZeroMemory(&s, sizeof(s));
    fm_monitor_sample(m, &s); /* baseline for rate-based metrics */
    for (;;) {
        Sleep(1000);
        fm_monitor_sample(m, &s);
        fm_telemetry_send(tel, &s);
        trim_working_set();
    }
    fm_telemetry_destroy(tel);
    fm_monitor_destroy(m);
    return 0;
}

static void show_help(void)
{
    MessageBoxW(NULL,
        L"Feather Monitor — 极轻系统硬件状态监控\n\n"
        L"用法：FeatherMonitor.exe [选项]\n\n"
        L"  --minimized            启动时只驻留托盘\n"
        L"  --reset-position       忽略保存的位置，重新放到右上角\n"
        L"  --snapshot <文件.png>  导出一张面板快照（无需显示窗口）\n"
        L"  --scale <倍数>         快照缩放，默认 2\n"
        L"  --compact              快照使用精简模式\n"
        L"  --samples <次数>       快照采样次数，默认 18\n"
        L"  --interval <毫秒>      快照采样间隔，默认 150\n"
        L"  --dump <文件.json>     采样约 2 秒并写出 JSON 读数\n"
        L"  --push <主机:端口>     无窗口运行，每秒向 NAS 面板推送本机监控数据\n"
        L"  --help                 显示本帮助\n\n"
        L"面板操作：拖动顶部移动 · 双击顶部切换精简模式 · 右键打开菜单 · 托盘图标单击显示/隐藏",
        APP_NAME, MB_OK | MB_ICONINFORMATION);
}

/* ------------------------------------------------------------------------- */
/* entry point                                                                */
/* ------------------------------------------------------------------------- */
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmdline, int show)
{
    (void)prev;
    (void)cmdline;
    (void)show;

    enable_dpi_awareness();

    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 1;

    const wchar_t *snapshot_path = NULL;
    const wchar_t *dump_path = NULL;
    const wchar_t *push_target = NULL;
    BOOL compact_flag = FALSE;
    BOOL minimized = FALSE;
    BOOL reset_position = FALSE;
    BOOL help = FALSE;
    float scale = 2.0f;
    int samples = 18;
    int interval_ms = 150;

    for (int i = 1; i < argc; i++) {
        const wchar_t *arg = argv[i];
        if (!wcscmp(arg, L"--minimized")) minimized = TRUE;
        else if (!wcscmp(arg, L"--compact")) compact_flag = TRUE;
        else if (!wcscmp(arg, L"--reset-position")) reset_position = TRUE;
        else if (!wcscmp(arg, L"--help") || !wcscmp(arg, L"-h") || !wcscmp(arg, L"/?")) help = TRUE;
        else if (!wcscmp(arg, L"--snapshot") && i + 1 < argc) snapshot_path = argv[++i];
        else if (!wcscmp(arg, L"--dump") && i + 1 < argc) dump_path = argv[++i];
        else if (!wcscmp(arg, L"--push") && i + 1 < argc) push_target = argv[++i];
        else if (!wcscmp(arg, L"--scale") && i + 1 < argc) {
            scale = (float)_wtof(argv[++i]);
            if (scale < 1.0f) scale = 1.0f;
            if (scale > 4.0f) scale = 4.0f;
        } else if (!wcscmp(arg, L"--samples") && i + 1 < argc) {
            samples = _wtoi(argv[++i]);
        } else if (!wcscmp(arg, L"--interval") && i + 1 < argc) {
            interval_ms = _wtoi(argv[++i]);
        }
    }

    if (help) {
        show_help();
        LocalFree(argv);
        return 0;
    }
    if (push_target) {
        int rc = run_push(push_target);
        LocalFree(argv);
        return rc;
    }
    if (dump_path) {
        int rc = run_dump(dump_path);
        LocalFree(argv);
        return rc;
    }
    if (snapshot_path) {
        int rc = run_snapshot(snapshot_path, scale, compact_flag, samples, interval_ms);
        LocalFree(argv);
        return rc;
    }
    LocalFree(argv);

    /* single instance for the interactive widget */
    HANDLE mutex = CreateMutexW(NULL, TRUE, APP_MUTEX);
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(APP_CLASS, NULL);
        if (existing) PostMessageW(existing, WM_SHOW_FROM_OTHER, 0, 0);
        CloseHandle(mutex);
        return 0;
    }

    /* Keep the monitor well below foreground work in the scheduler. */
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);

    FmApp *a = (FmApp *)calloc(1, sizeof(FmApp));
    if (!a) return 1;
    a->inst = inst;
    a->dpi = query_system_dpi();
    config_load(&a->cfg);
    if (reset_position) a->cfg.pos_valid = FALSE;
    if (compact_flag) a->cfg.compact = TRUE;

    a->icon_big = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON,
                                    GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR);
    a->icon_small = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON,
                                      GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
    int tray_sz = GetSystemMetrics(SM_CXSMICON);
    if (tray_sz < 20) tray_sz = 24;
    a->icon_tray = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, tray_sz, tray_sz, LR_DEFAULTCOLOR);
    if (!a->icon_big) a->icon_big = LoadIconW(NULL, IDI_APPLICATION);
    if (!a->icon_small) a->icon_small = LoadIconW(NULL, IDI_APPLICATION);
    if (!a->icon_tray) a->icon_tray = a->icon_small;

    a->mon = fm_monitor_create();
    if (!a->mon) return 1;
    fm_monitor_sample(a->mon, &a->snap);

    int rows = fm_clamp_vol_rows(a->snap.volume_count);
    if (!build_renderer(a, a->cfg.compact, rows, TRUE)) return 1;

    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hIcon = a->icon_big;
    wc.hIconSm = a->icon_small;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = APP_CLASS;
    RegisterClassExW(&wc);

    a->msg_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    DWORD exstyle = WS_EX_LAYERED | WS_EX_TOOLWINDOW | (a->cfg.topmost ? WS_EX_TOPMOST : 0);
    HWND hwnd = CreateWindowExW(exstyle, APP_CLASS, APP_NAME, WS_POPUP,
                                a->win_x, a->win_y, a->px_w, a->px_h,
                                NULL, NULL, inst, a);
    if (!hwnd) return 1;
    a->hwnd = hwnd;

    UINT wdpi = query_window_dpi(hwnd);
    if (wdpi != a->dpi) {
        a->dpi = wdpi;
        build_renderer(a, a->cfg.compact, rows, TRUE);
        SetWindowPos(hwnd, NULL, a->win_x, a->win_y, a->px_w, a->px_h, SWP_NOZORDER | SWP_NOACTIVATE);
    }

    tray_add(a);
    render_now(a);
    trim_working_set();

    if (!minimized) {
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        a->visible = TRUE;
        start_timers(a);
    }

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (a->ren) fm_renderer_destroy(a->ren);
    if (a->mon) fm_monitor_destroy(a->mon);
    if (a->icon_big) DestroyIcon(a->icon_big);
    if (a->icon_small) DestroyIcon(a->icon_small);
    if (a->icon_tray && a->icon_tray != a->icon_small) DestroyIcon(a->icon_tray);
    if (mutex) CloseHandle(mutex);
    free(a);
    return 0;
}
