// Shared declarations of the Fall of Cybertron VR mod (xinput1_3.dll proxy).
#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <xinput.h>
#include <stdint.h>
#include <string>

void Log(const char* fmt, ...);
std::wstring ModDir();            // folder of this DLL (BinariesVR\), with a trailing backslash

// engine.cpp: finds the engine's global tables (the exe is ASLR-relocated, so nothing is at a fixed address)
void EngineScanStart();

// vr.cpp: OpenXR output (theater screen) from a hook on the D3D11 Present that dgVoodoo calls
void VRStart();

// registry.cpp: the game reads Fullscreen:0 (windowed); its writes of ScreenResolution are dropped
void RegistryInstallHooks();
