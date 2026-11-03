// xinput1_3.dll proxy: forwards everything to the system XInput (VR input comes later).
#include "common.h"
#include <mutex>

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

extern "C" DWORD WINAPI Proxy_XInputGetState(DWORD user, XINPUT_STATE* st)
{
    LoadReal();
    return real.getState ? real.getState(user, st) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI Proxy_XInputGetStateEx(DWORD user, XINPUT_STATE* st)
{
    LoadReal();
    PFN_GetState fn = real.getStateEx ? real.getStateEx : real.getState;
    return fn ? fn(user, st) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI Proxy_XInputSetState(DWORD user, XINPUT_VIBRATION* v)
{
    LoadReal();
    return real.setState ? real.setState(user, v) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI Proxy_XInputGetCapabilities(DWORD user, DWORD flags, XINPUT_CAPABILITIES* caps)
{
    LoadReal();
    return real.getCaps ? real.getCaps(user, flags, caps) : ERROR_DEVICE_NOT_CONNECTED;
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
