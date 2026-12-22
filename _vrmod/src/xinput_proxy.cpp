// xinput1_3.dll proxy: forwards to the system XInput and merges the VR controllers (vr.cpp) and the debug script pad
// into user 0, which is reported connected from the very start: the game picks pad or keyboard prompts early and
// looks for a newly connected pad only now and then.
#include "common.h"
#include "bossmode.h"
#include "serverbrowser.h"
#include "MinHook.h"
#include <atomic>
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

static thread_local bool g_inUpdateInput = false;
static std::atomic<uint32_t> g_updateInputPolls{0};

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
    if (g_inUpdateInput) {
        if (g_updateInputPolls.fetch_add(1, std::memory_order_relaxed) == 0)
            Log("xinput: FWindowsViewport::UpdateInput polled XInput user 0 OK");
    }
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

// ---- UE3 engine guards (TFOC.exe PE timestamp 1347326875) ----
// Keep UWindowsClient::Joysticks[0] bound to XInput user 0 so DirectInput controllers (or Xbox pads misclassified
// by WMI IsXInputDevice) cannot hijack slot 0 and starve the game of all VR XInput input.
// Also redirect TFOC.exe's XInputGetState / XInputSetState IAT slots directly to private non-exported handlers so
// external hooks (e.g. Steam Input / overlay detours on the exported XInputGetState) cannot intercept VR input.
static const uint32_t kEnumJoysticksRva      = 0x12F7C0;
static const uint32_t kUpdateInputRva        = 0x3723D0;
static const uint32_t kJoysticksDataRva      = 0x1634BF4;
static const uint32_t kJoysticksNumRva       = 0x1634BF8;
static const uint32_t kXInputGetStateThunkRva = 0x99B8A4;
static const uint32_t kXInputSetStateThunkRva = 0x99B8AA;
static const uint32_t kXInputGetStateIatRva   = 0xF617B4;
static const uint32_t kXInputSetStateIatRva   = 0xF617B8;

static volatile uint32_t g_directGetHits = 0;
static volatile uint32_t g_directSetHits = 0;

static __declspec(noinline) DWORD WINAPI Direct_XInputGetState(DWORD user, XINPUT_STATE* st)
{
    g_directGetHits++;
    LoadReal();
    return Merged(real.getState, user, st);
}

static __declspec(noinline) DWORD WINAPI Direct_XInputSetState(DWORD user, XINPUT_VIBRATION* v)
{
    g_directSetHits++;
    LoadReal();
    DWORD r = real.setState ? real.setState(user, v) : ERROR_DEVICE_NOT_CONNECTED;
    if (user != 0 || !g_cfg.vrEnabled) return r;
    if (v) VRSetRumble(v->wLeftMotorSpeed / 65535.0f, v->wRightMotorSpeed / 65535.0f);
    return ERROR_SUCCESS;
}

static void EnsureDirectXInputIat(uintptr_t exe)
{
    if (!exe) return;
    // 1. Ensure the 6-byte FF 25 JMP thunks still jump through the IAT slots.
    const struct { uint32_t thunkRva; uint32_t iatRva; } kThunks[2] = {
        { kXInputGetStateThunkRva, kXInputGetStateIatRva },
        { kXInputSetStateThunkRva, kXInputSetStateIatRva },
    };
    for (int i = 0; i < 2; i++) {
        uint8_t* pThunk = (uint8_t*)(exe + kThunks[i].thunkRva);
        uint32_t iatAddr = (uint32_t)(exe + kThunks[i].iatRva);
        uint8_t expect[6] = { 0xFF, 0x25, 0, 0, 0, 0 };
        memcpy(expect + 2, &iatAddr, 4);
        if (memcmp(pThunk, expect, 6) != 0) {
            static uint32_t s_thunkFixes = 0;
            if (++s_thunkFixes <= 5) {
                Log("xinput: restored modified XInput thunk +%X (was %02X %02X %02X %02X %02X)",
                    kThunks[i].thunkRva, pThunk[0], pThunk[1], pThunk[2], pThunk[3], pThunk[4]);
            }
            DWORD old = 0;
            if (VirtualProtect(pThunk, 6, PAGE_EXECUTE_READWRITE, &old)) {
                memcpy(pThunk, expect, 6);
                VirtualProtect(pThunk, 6, old, &old);
                FlushInstructionCache(GetCurrentProcess(), pThunk, 6);
            }
        }
    }

    // 2. Ensure the IAT slots point straight to our private non-exported handlers.
    uintptr_t* pGet = (uintptr_t*)(exe + kXInputGetStateIatRva);
    uintptr_t* pSet = (uintptr_t*)(exe + kXInputSetStateIatRva);
    const uintptr_t wantGet = (uintptr_t)&Direct_XInputGetState;
    const uintptr_t wantSet = (uintptr_t)&Direct_XInputSetState;
    if (*pGet == wantGet && *pSet == wantSet) return;

    const uintptr_t curGet = *pGet;
    static uint32_t s_iatFixes = 0;
    if (++s_iatFixes <= 5) {
        char modName[64] = "?";
        HMODULE hm = nullptr;
        if (curGet && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                         (LPCSTR)curGet, &hm) && hm) {
            char full[MAX_PATH] = "";
            if (GetModuleFileNameA(hm, full, MAX_PATH)) {
                const char* slash = strrchr(full, '\\');
                strncpy_s(modName, sizeof(modName), slash ? slash + 1 : full, _TRUNCATE);
            }
        }
        const uint8_t* pb = (const uint8_t*)&Proxy_XInputGetState;
        const int distinct = ((uintptr_t)&Direct_XInputGetState != (uintptr_t)&Proxy_XInputGetState) ? 1 : 0;
        Log("xinput: redirected IAT -> Direct_XInputGetState %p (was %p in %s; export Proxy=%p bytes=%02X %02X %02X %02X %02X, distinct=%d)",
            (void*)wantGet, (void*)curGet, modName, (void*)pb, pb[0], pb[1], pb[2], pb[3], pb[4], distinct);
    }

    DWORD old = 0;
    if (VirtualProtect(pGet, sizeof(uintptr_t) * 2, PAGE_READWRITE, &old)) {
        *pGet = wantGet;
        *pSet = wantSet;
        VirtualProtect(pGet, sizeof(uintptr_t) * 2, old, &old);
    }
}

typedef BOOL(WINAPI* PFN_EnumJoysticks)(const void* ddi, void* ctx);
typedef void(__fastcall* PFN_UpdateInput)(void* vp, void* edx, float dt);
static PFN_EnumJoysticks g_origEnumJoysticks;
static PFN_UpdateInput   g_origUpdateInput;

static BOOL WINAPI HookEnumJoysticks(const void* ddi, void* ctx)
{
    if (g_cfg.vrEnabled) {
        static std::atomic<bool> s_logged{false};
        if (!s_logged.exchange(true, std::memory_order_relaxed))
            Log("xinput: blocked DirectInput joystick enumeration in VR (keeping XInput slot 0 clean)");
        return 0;   // DIENUM_STOP
    }
    return g_origEnumJoysticks ? g_origEnumJoysticks(ddi, ctx) : 0;
}

static void __fastcall HookUpdateInput(void* vp, void* edx, float dt)
{
    if (g_cfg.vrEnabled && vp) {
        const uintptr_t exe = (uintptr_t)GetModuleHandleW(nullptr);
        const uintptr_t vpAddr = (uintptr_t)vp;
        const uintptr_t vc = ReadU32(vpAddr + 0x1C);
        const uintptr_t client = ReadU32(vpAddr + 0x60);
        const uintptr_t vpWnd = ReadU32(vpAddr + 0x64);
        const uint32_t flag4B0 = ReadU32(vpAddr + 0x4B0);
        const uint32_t allowJoy = client ? ReadU32(client + 0x14C) : 0;
        const uint32_t reqFocus = client ? ReadU32(client + 0x150) : 0;
        const uintptr_t joyData = ReadU32(exe + kJoysticksDataRva);
        const int32_t joyNum = (int32_t)ReadU32(exe + kJoysticksNumRva);
        uintptr_t diDev = 0;
        uint32_t jType = 0, ctrlId = 0, isConn = 0;
        if (joyData && joyNum > 0) {
            diDev = ReadU32(joyData + 0x00);
            jType = ReadU32(joyData + 0x04);
            ctrlId = ReadU32(joyData + 0x08);
            isConn = ReadU32(joyData + 0x1EC);
        }

        static bool s_loggedInit = false;
        if (!s_loggedInit && client) {
            s_loggedInit = true;
            Log("xinput: UpdateInput init vp=%p vc=%p client=%p hwnd=%p flag4B0=%u allowJoy=%u reqFocus=%u joys=%d slot0(di=%p type=%u ctrl=%u conn=%u)",
                vp, (void*)vc, (void*)client, (void*)vpWnd, flag4B0, allowJoy, reqFocus, joyNum,
                (void*)diDev, jType, ctrlId, isConn);
        }

        if (client && allowJoy == 0) {
            *(uint32_t*)(client + 0x14C) = 1;
            static bool s_logged = false;
            if (!s_logged) { s_logged = true; Log("xinput: forced UWindowsClient.AllowJoystickInput 0 -> 1"); }
        }
        if (client && reqFocus != 0 && g_cfg.alwaysFocused) {
            *(uint32_t*)(client + 0x150) = 0;
            static bool s_logged = false;
            if (!s_logged) { s_logged = true; Log("xinput: forced UWindowsClient.RequireFocusForJoystickInput %u -> 0", reqFocus); }
        }
        if (flag4B0 == 0 && VRIsRunning()) {
            *(uint32_t*)(vpAddr + 0x4B0) = 1;
            static bool s_logged = false;
            if (!s_logged) { s_logged = true; Log("xinput: forced FWindowsViewport+0x4B0 0 -> 1"); }
        }
        if (joyData && joyNum > 0 && (diDev != 0 || jType != 3 || ctrlId != 0 || isConn == 0)) {
            static uint32_t s_repairs = 0;
            if (++s_repairs <= 5) {
                Log("xinput: repairing Joysticks[0] (was di=%p type=%u ctrl=%u conn=%u -> XInput slot 0)",
                    (void*)diDev, jType, ctrlId, isConn);
            }
            *(uintptr_t*)(joyData + 0x00) = 0;
            *(uint32_t*)(joyData + 0x04) = 3;
            *(uint32_t*)(joyData + 0x08) = 0;
            if (diDev != 0 || jType != 3) memset((void*)(joyData + 0x0C), 0, 0x40);
            *(uint32_t*)(joyData + 0x1EC) = 1;
        }
    }

    if (g_cfg.vrEnabled) EnsureDirectXInputIat((uintptr_t)GetModuleHandleW(nullptr));
    g_inUpdateInput = true;
    g_origUpdateInput(vp, edx, dt);
    g_inUpdateInput = false;

    if (g_cfg.vrEnabled && VRIsRunning() && g_updateInputPolls.load(std::memory_order_relaxed) == 0) {
        static uint32_t s_missCalls = 0;
        if (++s_missCalls == 120) {
            const uintptr_t exe = (uintptr_t)GetModuleHandleW(nullptr);
            const uintptr_t vpAddr = (uintptr_t)vp;
            const uintptr_t client = vp ? ReadU32(vpAddr + 0x60) : 0;
            const uintptr_t joyData = ReadU32(exe + kJoysticksDataRva);
            const int32_t joyNum = (int32_t)ReadU32(exe + kJoysticksNumRva);
            Log("xinput: WARNING UpdateInput called 120x with 0 XInput(0) polls (vp=%p focus=%p hwnd=%p flag4B0=%u allowJoy=%u reqFocus=%u joys=%d slot0=%p/%u/%u/%u)",
                vp, (void*)GetFocus(), vp ? (void*)ReadU32(vpAddr + 0x64) : nullptr,
                vp ? ReadU32(vpAddr + 0x4B0) : 0,
                client ? ReadU32(client + 0x14C) : 0,
                client ? ReadU32(client + 0x150) : 0,
                joyNum,
                (joyData && joyNum > 0) ? (void*)ReadU32(joyData + 0x00) : nullptr,
                (joyData && joyNum > 0) ? ReadU32(joyData + 0x04) : 0,
                (joyData && joyNum > 0) ? ReadU32(joyData + 0x08) : 0,
                (joyData && joyNum > 0) ? ReadU32(joyData + 0x1EC) : 0);
        }
    }
}

void XInputInstallEngineGuards()
{
    if (!g_cfg.vrEnabled) return;
    uint8_t* exe = (uint8_t*)GetModuleHandleW(nullptr);
    if (!exe) return;
    auto nt = (IMAGE_NT_HEADERS*)(exe + ((IMAGE_DOS_HEADER*)exe)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != 1347326875u) {
        Log("xinput: engine guards skipped (unknown PE timestamp %u)", nt->FileHeader.TimeDateStamp);
        return;
    }

    EnsureDirectXInputIat((uintptr_t)exe);

    int updOk = 0, enumOk = 0;
    uint8_t* pUpd = exe + kUpdateInputRva;
    static const uint8_t kUpdPrologue[12] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8, 0x81, 0xEC, 0x8C, 0x01, 0x00, 0x00 };
    if (memcmp(pUpd, kUpdPrologue, sizeof(kUpdPrologue)) == 0) {
        if (MH_CreateHook(pUpd, (void*)HookUpdateInput, (void**)&g_origUpdateInput) == MH_OK &&
            MH_EnableHook(pUpd) == MH_OK) {
            updOk = 1;
        }
    } else {
        Log("xinput: UpdateInput prologue mismatch at +%X", kUpdateInputRva);
    }

    uint8_t* pEnum = exe + kEnumJoysticksRva;
    static const uint8_t kEnumPrologue[4] = { 0x83, 0xEC, 0x38, 0xA1 };
    if (memcmp(pEnum, kEnumPrologue, sizeof(kEnumPrologue)) == 0) {
        if (MH_CreateHook(pEnum, (void*)HookEnumJoysticks, (void**)&g_origEnumJoysticks) == MH_OK &&
            MH_EnableHook(pEnum) == MH_OK) {
            enumOk = 1;
        }
    } else {
        Log("xinput: EnumJoysticks prologue mismatch at +%X", kEnumJoysticksRva);
    }

    Log("xinput: engine guards installed (UpdateInput=%d, EnumJoysticks=%d)", updOk, enumOk);
}
