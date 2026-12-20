// Game window handling (from TWFC-VR):
// - keep the game believing its window is focused: in VR (and in off-screen test runs) the desktop focus is
//   elsewhere, and UE3 then ignores pad input and pauses;
// - deadlock fix: dgVoodoo resizes / shows the game window from the render thread while the game thread
//   busy-waits for that render thread without pumping messages; synchronous cross-thread window calls would block
//   forever, so they are made asynchronous when they come from a thread that does not own the window.
#include "common.h"
#include "serverbrowser.h"
#include "vrkeyboard.h"
#include "MinHook.h"
#include <algorithm>

static HWND g_gameWnd;
// Test runs (TFOCVR_OFFSCREEN=1): the window is kept off every screen, also when the game moves it itself.
static bool g_offscreen;
static const int kOffX = -6000, kOffY = 100;
static WNDPROC g_origWndProc;
typedef HWND(WINAPI* PFN_GetWnd)();
static PFN_GetWnd g_origGetForeground, g_origGetActive, g_origGetFocus;

// VR render size: the client area is forced to RenderWidth x RenderHeight (it may be larger than the monitor);
// dgVoodoo sizes its swapchain from the client area, so the headset gets the game's render size, not a copy
// stretched to the desktop window.
static bool ForceSize()
{
    VREnsureRuntimeRenderSize();
    return g_cfg.vrEnabled != 0 && g_cfg.renderWidth > 0 && g_cfg.renderHeight > 0;
}

static SIZE WindowSizeFor(HWND h)
{
    RECT r = { 0, 0, g_cfg.renderWidth, g_cfg.renderHeight };
    AdjustWindowRectEx(&r, (DWORD)GetWindowLongW(h, GWL_STYLE), FALSE, (DWORD)GetWindowLongW(h, GWL_EXSTYLE));
    return { r.right - r.left, r.bottom - r.top };
}

static bool IsGameClass(const wchar_t* cls)
{
    return cls && !IS_INTRESOURCE(cls) && !wcscmp(cls, L"LaunchUnrealUWindowsClient");
}

static bool OwnThreadOwnsGame()
{
    return g_gameWnd && GetWindowThreadProcessId(g_gameWnd, nullptr) == GetCurrentThreadId();
}

static HWND WINAPI HookGetForegroundWindow() { return (g_cfg.alwaysFocused && g_gameWnd) ? g_gameWnd : g_origGetForeground(); }
static HWND WINAPI HookGetActiveWindow() { return (g_cfg.alwaysFocused && OwnThreadOwnsGame()) ? g_gameWnd : g_origGetActive(); }
static HWND WINAPI HookGetFocus() { return (g_cfg.alwaysFocused && OwnThreadOwnsGame()) ? g_gameWnd : g_origGetFocus(); }

static bool ShouldMuteDesktopMouse() { return g_cfg.vrEnabled && (VRIsRunning() || g_offscreen); }
static bool OverlayMouseActive() { return !VRIsRunning() && (VRFlatSettingsOpen() || ServerBrowserIsOpen() || VrKeyboardIsOpen()); }

static LRESULT CALLBACK GameWndProc(HWND h, UINT msg, WPARAM w, LPARAM l)
{
    WNDPROC origProc = (WNDPROC)GetPropW(h, L"TFOCVR_OrigProc");
    if (!origProc) origProc = g_origWndProc;
    if (!origProc) return DefWindowProcW(h, msg, w, l);
    if (VrKeyboardIsOpen()) {
        if (msg == WM_SETCURSOR) { SetCursor(LoadCursorW(nullptr, IDC_ARROW)); return TRUE; }
        if (msg == WM_CHAR) { VrKeyboardHandleChar((wchar_t)w); return 0; }
        if (msg == WM_KEYDOWN) {
            bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            VrKeyboardHandleKeyDown((uint32_t)w, ctrl);
            return 0;
        }
        if (msg == WM_KEYUP || msg == WM_INPUT || (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST)) return 0;
    }
    if (!VRIsRunning() && VRFlatSettingsOpen()) {
        if (msg == WM_SETCURSOR) { SetCursor(nullptr); return TRUE; }
        if (msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) return CallWindowProcW(origProc, h, msg, w, l);
        if (msg == WM_MOUSEWHEEL || msg == WM_KEYDOWN || msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP) {
            VRFlatSettingsWndMsg(msg, w, l);
            return 0;
        }
        if (msg == WM_INPUT || (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) ||
            msg == WM_KEYUP || msg == WM_CHAR) {
            return 0;
        }
    } else if (ServerBrowserIsOpen() && ServerBrowserHandleWndMsg(h, msg, w, l)) {
        return 0;
    }
    switch (msg) {
    case WM_ACTIVATEAPP: if (g_cfg.alwaysFocused && !w) return 0; break;
    case WM_ACTIVATE: if (g_cfg.alwaysFocused && LOWORD(w) == WA_INACTIVE) return 0; break;
    case WM_KILLFOCUS: if (g_cfg.alwaysFocused) return 0; break;
    case WM_GETMINMAXINFO:
        if (ForceSize()) {
            LRESULT r = CallWindowProcW(origProc, h, msg, w, l);
            auto* mmi = (MINMAXINFO*)l;
            SIZE s = WindowSizeFor(h);
            mmi->ptMaxTrackSize = { std::max<LONG>(mmi->ptMaxTrackSize.x, s.cx), std::max<LONG>(mmi->ptMaxTrackSize.y, s.cy) };
            mmi->ptMaxSize = { std::max<LONG>(mmi->ptMaxSize.x, s.cx), std::max<LONG>(mmi->ptMaxSize.y, s.cy) };
            return r;
        }
        break;
    case WM_SIZE:
        if ((w == SIZE_MINIMIZED || LOWORD(l) == 0 || HIWORD(l) == 0) && (VRIsRunning() || ForceSize())) {
            Log("focus: swallowed WM_SIZE(w=%u, %ux%u) to prevent D3D9 viewport destroy",
                (unsigned)w, (unsigned)LOWORD(l), (unsigned)HIWORD(l));
            return 0;
        }
        break;
    case WM_WINDOWPOSCHANGING:
        if (ForceSize() && !IsIconic(h)) {
            WINDOWPOS* wp = (WINDOWPOS*)l;
            if (!(wp->flags & SWP_NOSIZE)) {
                SIZE s = WindowSizeFor(h);
                wp->cx = s.cx;
                wp->cy = s.cy;
            }
        }
        // every move, whichever API or thread causes it (dgVoodoo's mode switch, maximise, restore...)
        if (g_offscreen) {
            WINDOWPOS* wp = (WINDOWPOS*)l;
            wp->x = kOffX; wp->y = kOffY;
            wp->flags &= ~SWP_NOMOVE;
            wp->flags |= SWP_NOACTIVATE;
        }
        break;
    }
    // The desktop mouse is not the player's (the window only pretends to be focused): its movement would move the
    // menu cursor and steal the pad's menu selection. Allow it in flatscreen PC mode so the F9 overlay works.
    if (ShouldMuteDesktopMouse()) {
        if (msg == WM_MOUSEMOVE || msg == WM_NCMOUSEMOVE || msg == WM_MOUSEHOVER || msg == WM_MOUSELEAVE) return 0;
        if (msg == WM_INPUT) {
            RAWINPUTHEADER hdr;
            UINT sz = sizeof hdr;
            if (GetRawInputData((HRAWINPUT)l, RID_HEADER, &hdr, &sz, sizeof(RAWINPUTHEADER)) == sizeof hdr && hdr.dwType == RIM_TYPEMOUSE)
                return 0;
        }
    }
    if (g_cfg.vrEnabled && msg >= WM_LBUTTONDOWN && msg <= WM_MOUSELAST) Log("focus: mouse message %X at %d,%d", msg, (short)LOWORD(l), (short)HIWORD(l));
    return CallWindowProcW(origProc, h, msg, w, l);
}

void FocusEnsureSubclassHwnd(HWND h)
{
    if (!h || !IsWindow(h) || h == g_gameWnd) return;
    if (GetPropW(h, L"TFOCVR_OrigProc")) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId()) return;
    WNDPROC cur = (WNDPROC)GetWindowLongPtrW(h, GWLP_WNDPROC);
    if (!cur || cur == GameWndProc) return;
    SetPropW(h, L"TFOCVR_OrigProc", (HANDLE)cur);
    SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)GameWndProc);
    Log("focus: attached secondary WndProc to SwapChain window %p", (void*)h);
}

static void AttachToGameWindow(HWND h)
{
    if (g_gameWnd) return;
    g_gameWnd = h;
    if (g_offscreen) SetWindowPos(h, nullptr, kOffX, kOffY, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
    WNDPROC cur = (WNDPROC)GetWindowLongPtrW(h, GWLP_WNDPROC);
    if (cur && cur != GameWndProc) {
        SetPropW(h, L"TFOCVR_OrigProc", (HANDLE)cur);
        g_origWndProc = cur;
        SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)GameWndProc);
    }
    if (ForceSize()) {
        SIZE s = WindowSizeFor(h);
        SetWindowPos(h, nullptr, 0, 0, s.cx, s.cy, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE | SWP_ASYNCWINDOWPOS);
        Log("window: client forced to %dx%d", g_cfg.renderWidth, g_cfg.renderHeight);
    }
    // Tell the game it is active now, in case it was created without focus.
    PostMessageW(h, WM_ACTIVATEAPP, TRUE, 0);
    PostMessageW(h, WM_ACTIVATE, WA_ACTIVE, 0);
    PostMessageW(h, WM_SETFOCUS, 0, 0);
}

static BOOL CALLBACK FindGameWnd(HWND h, LPARAM)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    wchar_t cls[64];
    if (pid == GetCurrentProcessId() && GetClassNameW(h, cls, 64) && IsGameClass(cls)) {
        AttachToGameWindow(h);
        return FALSE;
    }
    return TRUE;
}

static DWORD WINAPI FocusThread(LPVOID)
{
    while (!g_gameWnd) {
        EnumWindows(FindGameWnd, 0);
        Sleep(250);
    }
    void* pFg = nullptr; void* pAct = nullptr; void* pFoc = nullptr;
    MH_CreateHookApiEx(L"user32", "GetForegroundWindow", (void*)HookGetForegroundWindow, (void**)&g_origGetForeground, &pFg);
    MH_CreateHookApiEx(L"user32", "GetActiveWindow", (void*)HookGetActiveWindow, (void**)&g_origGetActive, &pAct);
    MH_CreateHookApiEx(L"user32", "GetFocus", (void*)HookGetFocus, (void**)&g_origGetFocus, &pFoc);
    if (pFg) MH_EnableHook(pFg);
    if (pAct) MH_EnableHook(pAct);
    if (pFoc) MH_EnableHook(pFoc);
    Log("focus: game window %p kept focused", g_gameWnd);
    for (int tick = 0;; tick++) {
        if (g_offscreen) {
            RECT r;
            if (GetWindowRect(g_gameWnd, &r) && r.left > -3000)
                SetWindowPos(g_gameWnd, nullptr, kOffX, kOffY, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
        }
        // A window that never became the real foreground window (VR, test runs) got no WM_ACTIVATE from Windows, and the
        // one posted above can come before the engine's viewport listens; without it UE3 ignores the pad. Repeat it.
        // (only in the first 20 s: each WM_ACTIVATE makes UE3 reset its input and viewport - a hitch every 2 s)
        if (g_cfg.alwaysFocused && tick % 20 == 0 && tick <= 200 && g_origGetForeground && g_origGetForeground() != g_gameWnd) {
            PostMessageW(g_gameWnd, WM_ACTIVATEAPP, TRUE, 0);
            PostMessageW(g_gameWnd, WM_ACTIVATE, WA_ACTIVE, 0);
            PostMessageW(g_gameWnd, WM_SETFOCUS, 0, 0);
        }
        if (tick > 200 && !g_offscreen) break;
        Sleep(100);
    }
    return 0;
}

typedef BOOL(WINAPI* PFN_SetWindowPos)(HWND, HWND, int, int, int, int, UINT);
typedef BOOL(WINAPI* PFN_ShowWindow)(HWND, int);
typedef BOOL(WINAPI* PFN_MoveWindow)(HWND, int, int, int, int, BOOL);
static PFN_SetWindowPos g_origSetWindowPos;
static PFN_ShowWindow g_origShowWindow;
static PFN_MoveWindow g_origMoveWindow;

static bool ForeignThread(HWND h)
{
    return h && GetWindowThreadProcessId(h, nullptr) != GetCurrentThreadId();
}

typedef HWND(WINAPI* PFN_CreateWindowExW)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
static PFN_CreateWindowExW g_origCreateWindowExW;
static HWND WINAPI HookCreateWindowExW(DWORD ex, LPCWSTR cls, LPCWSTR name, DWORD style, int x, int y, int w, int h,
    HWND parent, HMENU menu, HINSTANCE inst, LPVOID param)
{
    if (!parent && IsGameClass(cls)) {
        if (g_offscreen) { x = kOffX; y = kOffY; }
        if (ForceSize()) {
            RECT r = { 0, 0, g_cfg.renderWidth, g_cfg.renderHeight };
            AdjustWindowRectEx(&r, style, FALSE, ex);
            w = r.right - r.left;
            h = r.bottom - r.top;
        }
    }
    return g_origCreateWindowExW(ex, cls, name, style, x, y, w, h, parent, menu, inst, param);
}

static bool KeepOff(HWND h)
{
    if (!g_offscreen || !h) return false;
    if (h == g_gameWnd) return true;
    wchar_t cls[64];
    return GetClassNameW(h, cls, 64) && IsGameClass(cls);
}

static BOOL WINAPI HookSetWindowPos(HWND h, HWND after, int x, int y, int cx, int cy, UINT flags)
{
    if (KeepOff(h)) { x = kOffX; y = kOffY; flags &= ~SWP_NOMOVE; flags |= SWP_NOACTIVATE; }
    if (ForeignThread(h)) flags |= SWP_ASYNCWINDOWPOS;
    return g_origSetWindowPos(h, after, x, y, cx, cy, flags);
}

static BOOL WINAPI HookShowWindow(HWND h, int cmd)
{
    if (ForeignThread(h)) return ShowWindowAsync(h, cmd);
    return g_origShowWindow(h, cmd);
}

static BOOL WINAPI HookMoveWindow(HWND h, int x, int y, int w, int hgt, BOOL repaint)
{
    if (KeepOff(h)) { x = kOffX; y = kOffY; }
    if (ForeignThread(h))
        return g_origSetWindowPos(h, nullptr, x, y, w, hgt, SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS | (repaint ? 0 : SWP_NOREDRAW));
    return g_origMoveWindow(h, x, y, w, hgt, repaint);
}

// ---- The desktop mouse cursor never interferes in VR / off-screen runs ----
// Raw DirectInput8 blocking lives in inputblock.cpp; here we gate Win32 cursor queries/grabs only while VR is active or off-screen.
typedef BOOL(WINAPI* PFN_GetCursorPos)(LPPOINT);
typedef BOOL(WINAPI* PFN_SetCursorPos)(int, int);
typedef BOOL(WINAPI* PFN_ClipCursor)(const RECT*);
static PFN_GetCursorPos g_origGetCursorPos;
static PFN_SetCursorPos g_origSetCursorPos;
static PFN_ClipCursor g_origClipCursor;

// The menu cursor stays parked in the window's top-left corner, away from every menu item.
static BOOL WINAPI HookGetCursorPos(LPPOINT p)
{
    if (!ShouldMuteDesktopMouse() || !g_gameWnd || !p) return g_origGetCursorPos(p);
    POINT c = { 1, 1 };
    ClientToScreen(g_gameWnd, &c);
    *p = c;
    return TRUE;
}
static BOOL WINAPI HookSetCursorPos(int x, int y)
{
    return (ShouldMuteDesktopMouse() || OverlayMouseActive()) ? TRUE : g_origSetCursorPos(x, y);
}
static BOOL WINAPI HookClipCursor(const RECT* r)
{
    if (ShouldMuteDesktopMouse() || (OverlayMouseActive() && r != nullptr)) return TRUE;
    return g_origClipCursor(r);
}

void FocusReleaseClipCursor()
{
    if (g_origClipCursor) g_origClipCursor(nullptr);
    else ClipCursor(nullptr);
}

static void MuteMouse()
{
    MH_CreateHookApi(L"user32", "GetCursorPos", (void*)HookGetCursorPos, (void**)&g_origGetCursorPos);
    MH_CreateHookApi(L"user32", "SetCursorPos", (void*)HookSetCursorPos, (void**)&g_origSetCursorPos);
    MH_CreateHookApi(L"user32", "ClipCursor", (void*)HookClipCursor, (void**)&g_origClipCursor);
}

// From DllMain, after MinHook is initialised.
void FocusStart()
{
    char env[8] = "";
    g_offscreen = GetEnvironmentVariableA("TFOCVR_OFFSCREEN", env, sizeof env) && env[0] == '1';
    if (g_offscreen) Log("focus: test run, the game window is kept off screen");
    MH_CreateHookApi(L"user32", "SetWindowPos", (void*)HookSetWindowPos, (void**)&g_origSetWindowPos);
    MH_CreateHookApi(L"user32", "ShowWindow", (void*)HookShowWindow, (void**)&g_origShowWindow);
    MH_CreateHookApi(L"user32", "MoveWindow", (void*)HookMoveWindow, (void**)&g_origMoveWindow);
    MuteMouse();
    if (g_offscreen || g_cfg.vrEnabled) MH_CreateHookApi(L"user32", "CreateWindowExW", (void*)HookCreateWindowExW, (void**)&g_origCreateWindowExW);
    MH_EnableHook(MH_ALL_HOOKS);
    CloseHandle(CreateThread(nullptr, 0, FocusThread, nullptr, 0, nullptr));
}
