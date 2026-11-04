// Game window handling (from TWFC-VR):
// - keep the game believing its window is focused: in VR (and in off-screen test runs) the desktop focus is
//   elsewhere, and UE3 then ignores pad input and pauses;
// - deadlock fix: dgVoodoo resizes / shows the game window from the render thread while the game thread
//   busy-waits for that render thread without pumping messages; synchronous cross-thread window calls would block
//   forever, so they are made asynchronous when they come from a thread that does not own the window.
#include "common.h"
#include "MinHook.h"
#include <algorithm>
#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>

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
static bool ForceSize() { return g_cfg.renderWidth > 0 && g_cfg.renderHeight > 0; }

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

static HWND WINAPI HookGetForegroundWindow() { return g_gameWnd ? g_gameWnd : g_origGetForeground(); }
static HWND WINAPI HookGetActiveWindow() { return OwnThreadOwnsGame() ? g_gameWnd : g_origGetActive(); }
static HWND WINAPI HookGetFocus() { return OwnThreadOwnsGame() ? g_gameWnd : g_origGetFocus(); }

static LRESULT CALLBACK GameWndProc(HWND h, UINT msg, WPARAM w, LPARAM l)
{
    switch (msg) {
    case WM_ACTIVATEAPP: if (g_cfg.alwaysFocused && !w) return 0; break;
    case WM_ACTIVATE: if (g_cfg.alwaysFocused && LOWORD(w) == WA_INACTIVE) return 0; break;
    case WM_KILLFOCUS: if (g_cfg.alwaysFocused) return 0; break;
    case WM_GETMINMAXINFO:
        if (ForceSize()) {
            LRESULT r = CallWindowProcW(g_origWndProc, h, msg, w, l);
            auto* mmi = (MINMAXINFO*)l;
            SIZE s = WindowSizeFor(h);
            mmi->ptMaxTrackSize = { std::max<LONG>(mmi->ptMaxTrackSize.x, s.cx), std::max<LONG>(mmi->ptMaxTrackSize.y, s.cy) };
            mmi->ptMaxSize = { std::max<LONG>(mmi->ptMaxSize.x, s.cx), std::max<LONG>(mmi->ptMaxSize.y, s.cy) };
            return r;
        }
        break;
    case WM_WINDOWPOSCHANGING:
        if (ForceSize()) {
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
    // menu cursor and steal the pad's menu selection.
    if (msg == WM_MOUSEMOVE || msg == WM_NCMOUSEMOVE || msg == WM_MOUSEHOVER || msg == WM_MOUSELEAVE) return 0;
    if (msg == WM_INPUT) {
        RAWINPUTHEADER hdr;
        UINT sz = sizeof hdr;
        if (GetRawInputData((HRAWINPUT)l, RID_HEADER, &hdr, &sz, sizeof(RAWINPUTHEADER)) == sizeof hdr && hdr.dwType == RIM_TYPEMOUSE)
            return 0;
    }
    if (msg >= WM_LBUTTONDOWN && msg <= WM_MOUSELAST) Log("focus: mouse message %X at %d,%d", msg, (short)LOWORD(l), (short)HIWORD(l));
    return CallWindowProcW(g_origWndProc, h, msg, w, l);
}

static void AttachToGameWindow(HWND h)
{
    if (g_gameWnd) return;
    g_gameWnd = h;
    if (g_offscreen) SetWindowPos(h, nullptr, kOffX, kOffY, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
    g_origWndProc = (WNDPROC)SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)GameWndProc);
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
    MH_CreateHookApi(L"user32", "GetForegroundWindow", (void*)HookGetForegroundWindow, (void**)&g_origGetForeground);
    MH_CreateHookApi(L"user32", "GetActiveWindow", (void*)HookGetActiveWindow, (void**)&g_origGetActive);
    MH_CreateHookApi(L"user32", "GetFocus", (void*)HookGetFocus, (void**)&g_origGetFocus);
    MH_EnableHook(MH_ALL_HOOKS);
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
        if (tick % 20 == 0 && tick <= 200 && g_origGetForeground() != g_gameWnd) {
            PostMessageW(g_gameWnd, WM_ACTIVATEAPP, TRUE, 0);
            PostMessageW(g_gameWnd, WM_ACTIVATE, WA_ACTIVE, 0);
            PostMessageW(g_gameWnd, WM_SETFOCUS, 0, 0);
        }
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

// ---- The desktop mouse never reaches the game ----
// UE3 reads the mouse with DirectInput8 (relative motion) and GetCursorPos (menu cursor). In VR the mouse is not the
// player's: it belongs to whoever uses the desktop, and moving it would steer the menu cursor. The game's own
// SetCursorPos / ClipCursor would also grab the real desktop cursor, so they are dropped.
typedef HRESULT(WINAPI* PFN_DI8Create)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateDevice)(IDirectInput8W*, REFGUID, LPDIRECTINPUTDEVICE8W*, LPUNKNOWN);
typedef HRESULT(STDMETHODCALLTYPE* PFN_GetState)(IDirectInputDevice8W*, DWORD, LPVOID);
typedef HRESULT(STDMETHODCALLTYPE* PFN_GetData)(IDirectInputDevice8W*, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);
typedef BOOL(WINAPI* PFN_GetCursorPos)(LPPOINT);
typedef BOOL(WINAPI* PFN_SetCursorPos)(int, int);
typedef BOOL(WINAPI* PFN_ClipCursor)(const RECT*);
static PFN_DI8Create g_origDI8Create;
static PFN_CreateDevice g_origCreateDevice;
static PFN_GetState g_origGetState;
static PFN_GetData g_origGetData;
static PFN_GetCursorPos g_origGetCursorPos;
static PFN_SetCursorPos g_origSetCursorPos;
static PFN_ClipCursor g_origClipCursor;
static void* g_mouseDevices[4];
static bool IsMouse(void* d)
{
    for (void* m : g_mouseDevices) if (m && m == d) return true;
    return false;
}

static HRESULT STDMETHODCALLTYPE HookGetState(IDirectInputDevice8W* d, DWORD size, LPVOID data)
{
    HRESULT r = g_origGetState(d, size, data);
    if (data && IsMouse(d)) memset(data, 0, size);
    return r;
}

static HRESULT STDMETHODCALLTYPE HookGetData(IDirectInputDevice8W* d, DWORD size, LPDIDEVICEOBJECTDATA data, LPDWORD n, DWORD flags)
{
    HRESULT r = g_origGetData(d, size, data, n, flags);
    if (n && IsMouse(d)) *n = 0;   // the events are consumed (unless peeked) and thrown away
    return r;
}

static HRESULT STDMETHODCALLTYPE HookCreateDevice(IDirectInput8W* di, REFGUID guid, LPDIRECTINPUTDEVICE8W* out, LPUNKNOWN u)
{
    HRESULT r = g_origCreateDevice(di, guid, out, u);
    if (SUCCEEDED(r) && out && *out && IsEqualGUID(guid, GUID_SysMouse)) {
        for (void*& m : g_mouseDevices) if (!m) { m = *out; break; }
        void** vt = *(void***)*out;
        if (!g_origGetState) {
            MH_CreateHook(vt[9], (void*)HookGetState, (void**)&g_origGetState);     // GetDeviceState
            MH_CreateHook(vt[10], (void*)HookGetData, (void**)&g_origGetData);      // GetDeviceData
            MH_EnableHook(vt[9]);
            MH_EnableHook(vt[10]);
        }
        Log("focus: DirectInput mouse %p muted", *out);
    }
    return r;
}

static HRESULT WINAPI HookDI8Create(HINSTANCE h, DWORD ver, REFIID iid, LPVOID* out, LPUNKNOWN u)
{
    HRESULT r = g_origDI8Create(h, ver, iid, out, u);
    if (SUCCEEDED(r) && out && *out && !g_origCreateDevice) {
        void** vt = *(void***)*out;
        MH_CreateHook(vt[3], (void*)HookCreateDevice, (void**)&g_origCreateDevice);   // IDirectInput8::CreateDevice
        MH_EnableHook(vt[3]);
    }
    return r;
}

// The menu cursor stays parked in the window's top-left corner, away from every menu item.
static BOOL WINAPI HookGetCursorPos(LPPOINT p)
{
    if (!g_gameWnd || !p) return g_origGetCursorPos(p);
    POINT c = { 1, 1 };
    ClientToScreen(g_gameWnd, &c);
    *p = c;
    return TRUE;
}
static BOOL WINAPI HookSetCursorPos(int, int) { return TRUE; }
static BOOL WINAPI HookClipCursor(const RECT*) { return TRUE; }

static void MuteMouse()
{
    MH_CreateHookApi(L"dinput8", "DirectInput8Create", (void*)HookDI8Create, (void**)&g_origDI8Create);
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
    if (g_offscreen || ForceSize()) MH_CreateHookApi(L"user32", "CreateWindowExW", (void*)HookCreateWindowExW, (void**)&g_origCreateWindowExW);
    MH_EnableHook(MH_ALL_HOOKS);
    CloseHandle(CreateThread(nullptr, 0, FocusThread, nullptr, 0, nullptr));
}
