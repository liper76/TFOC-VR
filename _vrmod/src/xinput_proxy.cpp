// xinput1_3.dll proxy: forwards to the system XInput and merges the VR controllers (vr.cpp) and the debug script pad
// into user 0, which is reported connected from the very start: the game picks pad or keyboard prompts early and
// looks for a newly connected pad only now and then.
#include "common.h"
#include "bossmode.h"
#include "serverbrowser.h"
#include <mutex>
#include <math.h>

typedef DWORD(WINAPI* PFN_GetState)(DWORD, XINPUT_STATE*);
typedef DWORD(WINAPI* PFN_SetState)(DWORD, XINPUT_VIBRATION*);
typedef DWORD(WINAPI* PFN_GetCaps)(DWORD, DWORD, XINPUT_CAPABILITIES*);
typedef void(WINAPI* PFN_Enable)(BOOL);
typedef DWORD(WINAPI* PFN_GetGuids)(DWORD, GUID*, GUID*);
typedef DWORD(WINAPI* PFN_GetBattery)(DWORD, BYTE, XINPUT_BATTERY_INFORMATION*);
typedef DWORD(WINAPI* PFN_GetKeystroke)(DWORD, DWORD, PXINPUT_KEYSTROKE);

static struct {
    HMODULE dll;
    PFN_GetState getState, getStateEx;
    PFN_SetState setState;
    PFN_GetCaps getCaps;
    PFN_Enable enable;
    PFN_GetGuids getGuids;
    PFN_GetBattery getBattery;
    PFN_GetKeystroke getKeystroke;
} real;

static void LoadReal()
{
    static std::once_flag once;
    std::call_once(once, [] {
        wchar_t sys[MAX_PATH];
        GetSystemDirectoryW(sys, MAX_PATH);
        std::wstring base(sys);
        real.dll = LoadLibraryW((base + L"\\xinput1_3.dll").c_str());
        if (!real.dll) real.dll = LoadLibraryW((base + L"\\xinput1_4.dll").c_str());
        if (!real.dll) { Log("xinput: no system XInput found"); return; }
        real.getState = (PFN_GetState)GetProcAddress(real.dll, "XInputGetState");
        real.getStateEx = (PFN_GetState)GetProcAddress(real.dll, (LPCSTR)100);
        real.setState = (PFN_SetState)GetProcAddress(real.dll, "XInputSetState");
        real.getCaps = (PFN_GetCaps)GetProcAddress(real.dll, "XInputGetCapabilities");
        real.enable = (PFN_Enable)GetProcAddress(real.dll, "XInputEnable");
        real.getGuids = (PFN_GetGuids)GetProcAddress(real.dll, "XInputGetDSoundAudioDeviceGuids");
        real.getBattery = (PFN_GetBattery)GetProcAddress(real.dll, "XInputGetBatteryInformation");
        real.getKeystroke = (PFN_GetKeystroke)GetProcAddress(real.dll, "XInputGetKeystroke");
        Log("xinput: forwarding to system XInput");
    });
}

// Buttons are ORed, triggers and sticks take the larger deflection.
static void MergePad(XINPUT_GAMEPAD& g, const XINPUT_GAMEPAD& v)
{
    g.wButtons |= v.wButtons;
    if (v.bLeftTrigger > g.bLeftTrigger) g.bLeftTrigger = v.bLeftTrigger;
    if (v.bRightTrigger > g.bRightTrigger) g.bRightTrigger = v.bRightTrigger;
    auto ax = [](SHORT& a, SHORT b) { if (abs(b) > abs(a)) a = b; };
    ax(g.sThumbLX, v.sThumbLX); ax(g.sThumbLY, v.sThumbLY); ax(g.sThumbRX, v.sThumbRX); ax(g.sThumbRY, v.sThumbRY);
}

// First person: the right stick turns the VR body (camera.cpp), the game must not also turn or pitch with it; the
// left stick is turned by CameraMoveYawDelta (MoveByHead=0: "forward" is where the right controller aims; the game
// itself moves relative to the view).
static void RouteTurning(XINPUT_GAMEPAD& g)
{
    CameraSetTurnInput(g.sThumbRX / 32767.0f);
    if (CameraOwnsTurning()) {
        g.sThumbRX = g.sThumbRY = 0;
        // a mounted turret (camera.cpp): the game turns it with the look input, so the aim's error drives it
        if (g_turretStickX != 0.0f || g_turretStickY != 0.0f) {
            g.sThumbRX = (SHORT)(g_turretStickX * 32767.0f);
            g.sThumbRY = (SHORT)(g_turretStickY * 32767.0f);
        }
        // a boosting vehicle (left trigger, the nitro on) steers with the right stick only, not towards the aim:
        // steer towards it (and zero left-stick X so thumbstick movement never fights or reverses boost steering)
        if (g.bLeftTrigger > 30 && WeaponsVehicleForm() && WeaponsNitro()) {
            g.sThumbRX = (SHORT)(CameraVehicleSteer() * 32767.0f);
            g.sThumbLX = 0;
        }
        float sx, sy;
        if (CameraSceneStick(sx, sy)) { g.sThumbRX = (SHORT)(sx * 32767.0f); g.sThumbRY = (SHORT)(sy * 32767.0f); }
    }
    CameraNotifyDashButton((g.wButtons & XINPUT_GAMEPAD_LEFT_SHOULDER) != 0);
    float d = LeverInteractionActive() ? 0.0f : CameraMoveYawDelta();
    if (d != 0.0f && (g.sThumbLX || g.sThumbLY)) {
        float x = g.sThumbLX, y = g.sThumbLY, c = cosf(d), s = sinf(d);
        float rx = x * c + y * s;
        float ry = y * c - x * s;
        float mag = hypotf(rx, ry);
        if (mag > 32767.0f) {
            float sc = 32767.0f / mag;
            rx *= sc;
            ry *= sc;
        }
        g.sThumbLX = (SHORT)lroundf(rx);
        g.sThumbLY = (SHORT)lroundf(ry);
    }
}

static void ApplyGrabbedHunterPadBlock(XINPUT_GAMEPAD& g)
{
    if (!BossModeLocalIsGrabbedHunter(nullptr)) return;
    BossModeReportGrabPad(g.sThumbLX, g.sThumbLY, g.wButtons);
    g.sThumbLX = 0;
    g.sThumbLY = 0;
    g.bRightTrigger = 0;
    g.bLeftTrigger = 0;
    g.wButtons &= ~(XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_X | XINPUT_GAMEPAD_Y |
                    XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_RIGHT_THUMB);
}

static DWORD Merged(PFN_GetState fn, DWORD user, XINPUT_STATE* st)
{
    DWORD r = ERROR_DEVICE_NOT_CONNECTED;
    if (fn) {
        if (user == 0 && VRIsRunning() && g_cfg.vrControllers) {
            r = ERROR_DEVICE_NOT_CONNECTED;
        } else if (user == 0 && VRIsRunning()) {
            static bool s_realDisc = false;
            static DWORD s_nextProbeMs = 0;
            DWORD now = GetTickCount();
            if (!s_realDisc || (int)(now - s_nextProbeMs) >= 0) {
                r = fn(user, st);
                if (r == ERROR_SUCCESS) {
                    s_realDisc = false;
                } else {
                    s_realDisc = true;
                    s_nextProbeMs = now + 500u;
                }
            }
        } else {
            r = fn(user, st);
        }
    }
    if (user != 0 || !st) return r;
    static DWORD packet;
    const bool realOk = (r == ERROR_SUCCESS);
    XINPUT_GAMEPAD v;
    if (!g_cfg.vrEnabled) {
        const bool hasDbg = DebugGetPad(v);
        if (!realOk && !hasDbg) return r;
        if (!realOk) { ZeroMemory(st, sizeof *st); r = ERROR_SUCCESS; }
        if (hasDbg) { MergePad(st->Gamepad, v); st->dwPacketNumber += ++packet; }
        if (VRFlatSettingsOpen() && VRFlatSettingsHandleGamepad(st->Gamepad)) {
            st->Gamepad = {};
            return r;
        }
        if (ServerBrowserIsOpen() && ServerBrowserHandleGamepad(st->Gamepad)) {
            st->Gamepad = {};
            return r;
        }
        ApplyGrabbedHunterPadBlock(st->Gamepad);
        return r;
    }
    if (!realOk) { ZeroMemory(st, sizeof *st); r = ERROR_SUCCESS; }
    if (VRGetPad(v)) {
        if (realOk) {
            static bool loggedReal;
            if (!loggedReal) {
                loggedReal = true;
                Log("xinput: real or emulated gamepad 0 also connected - merging with VR controllers");
            }
            if (g_cfg.logFps && (abs(st->Gamepad.sThumbLX) > abs(v.sThumbLX) || abs(st->Gamepad.sThumbLY) > abs(v.sThumbLY))) {
                static DWORD lastWarn;
                DWORD now = GetTickCount();
                if (now - lastWarn >= 2000) {
                    lastWarn = now;
                    Log("xinput: gamepad 0 L-stick (%d,%d) overrides VR (%d,%d)",
                        st->Gamepad.sThumbLX, st->Gamepad.sThumbLY, v.sThumbLX, v.sThumbLY);
                }
            }
        }
        MergePad(st->Gamepad, v);
    }
    if (DebugGetPad(v)) MergePad(st->Gamepad, v);
    if (!VRIsRunning() && VRFlatSettingsOpen() && VRFlatSettingsHandleGamepad(st->Gamepad)) {
        st->Gamepad = {};
        return r;
    }
    if (ServerBrowserIsOpen() && ServerBrowserHandleGamepad(st->Gamepad)) {
        st->Gamepad = {};
        return r;
    }
    RouteTurning(st->Gamepad);
    ApplyGrabbedHunterPadBlock(st->Gamepad);
    // The store is a PC menu here (mouse-click hint buttons, mouse and keys blocked in VR; of the pad it takes only
    // the d-pad / stick and A = next page): the buttons press its own functions (gfx.cpp). The item list: A = buy /
    // equip the item, X = its upgrades, Y / the bumpers (the grips) = next page, B = close. The upgrades (the stick
    // picks a node): A = buy the node, B = back to the list.
    static WORD storeWas;
    static DWORD storeSince;
    static bool storeB;   // B closed the store: not the game's B (change handedness) until let go
    if (VRIsRunning() && StoreInUse()) {
        if (!storeSince) storeSince = GetTickCount() | 1;
        WORD now = st->Gamepad.wButtons, down = now & ~storeWas;
        storeWas = now;
        if (GetTickCount() - storeSince < 700) down = 0;   // (the grip that opened it is a bumper now: no page turn)
        const bool upgrades = down && GfxStoreUpgradeView();
        if (upgrades) {
            if (down & XINPUT_GAMEPAD_A) GfxStoreBuyNode();
            if (down & XINPUT_GAMEPAD_B) GfxStoreCall("_global.buttonBack");
        } else {
            if (down & XINPUT_GAMEPAD_A) GfxStoreCall("_global.buttonEquipSelectedItem");
            if (down & XINPUT_GAMEPAD_X) GfxStoreCall("_global.buttonUpgradeSelectedItem");
            if (down & (XINPUT_GAMEPAD_Y | XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER))
                GfxStoreCall("_global.cycleStoreItems");
            if (down & XINPUT_GAMEPAD_B) GfxCloseStore();
        }
        if (now & XINPUT_GAMEPAD_B) storeB = true;
        st->Gamepad.wButtons &= ~(XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_X | XINPUT_GAMEPAD_Y |
                                  XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER);
        GfxTick();   // (no camera update runs under the store: the gfx debug commands)
    } else {
        storeSince = 0;
        if (!(st->Gamepad.wButtons & XINPUT_GAMEPAD_B)) storeB = false;
        else if (storeB) st->Gamepad.wButtons &= ~XINPUT_GAMEPAD_B;
        storeWas = st->Gamepad.wButtons;   // (a button held as the store opens presses nothing in it)
    }
    st->dwPacketNumber += ++packet;   // the game may skip a state whose packet number did not change
    return r;
}

extern "C" DWORD WINAPI Proxy_XInputGetState(DWORD user, XINPUT_STATE* st)
{
    LoadReal();
    return Merged(real.getState, user, st);
}

extern "C" DWORD WINAPI Proxy_XInputGetStateEx(DWORD user, XINPUT_STATE* st)
{
    LoadReal();
    return Merged(real.getStateEx ? real.getStateEx : real.getState, user, st);
}

extern "C" DWORD WINAPI Proxy_XInputSetState(DWORD user, XINPUT_VIBRATION* v)
{
    LoadReal();
    DWORD r = real.setState ? real.setState(user, v) : ERROR_DEVICE_NOT_CONNECTED;
    if (user != 0 || !g_cfg.vrEnabled) return r;
    if (v) VRSetRumble(v->wLeftMotorSpeed / 65535.0f, v->wRightMotorSpeed / 65535.0f);
    return ERROR_SUCCESS;
}

extern "C" DWORD WINAPI Proxy_XInputGetCapabilities(DWORD user, DWORD flags, XINPUT_CAPABILITIES* caps)
{
    LoadReal();
    DWORD r = real.getCaps ? real.getCaps(user, flags, caps) : ERROR_DEVICE_NOT_CONNECTED;
    if (g_cfg.vrEnabled && r != ERROR_SUCCESS && user == 0 && caps) {
        *caps = {};
        caps->Type = XINPUT_DEVTYPE_GAMEPAD;
        caps->SubType = XINPUT_DEVSUBTYPE_GAMEPAD;
        caps->Gamepad.wButtons = 0xF3FF;
        caps->Gamepad.bLeftTrigger = caps->Gamepad.bRightTrigger = 0xFF;
        caps->Gamepad.sThumbLX = caps->Gamepad.sThumbLY = caps->Gamepad.sThumbRX = caps->Gamepad.sThumbRY = (SHORT)0xFFC0;
        return ERROR_SUCCESS;
    }
    return r;
}

extern "C" void WINAPI Proxy_XInputEnable(BOOL e) { LoadReal(); if (real.enable) real.enable(e); }

extern "C" DWORD WINAPI Proxy_XInputGetDSoundAudioDeviceGuids(DWORD user, GUID* a, GUID* b)
{
    LoadReal();
    return real.getGuids ? real.getGuids(user, a, b) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI Proxy_XInputGetBatteryInformation(DWORD user, BYTE type, XINPUT_BATTERY_INFORMATION* info)
{
    LoadReal();
    return real.getBattery ? real.getBattery(user, type, info) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI Proxy_XInputGetKeystroke(DWORD user, DWORD reserved, PXINPUT_KEYSTROKE ks)
{
    LoadReal();
    return real.getKeystroke ? real.getKeystroke(user, reserved, ks) : ERROR_EMPTY;
}
