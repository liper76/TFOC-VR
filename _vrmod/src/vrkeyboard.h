// VR Virtual Keyboard (EN QWERTY + RU YCUKEN) for Nickname entry & Text Chat.
// Renders to a 1024x460 BGRA buffer (D3D11 quad in VR + flatscreen blit) and accepts both
// VR laser pointer + trigger clicks AND flatscreen mouse/physical keyboard (WM_CHAR/WM_KEYDOWN).
#pragma once
#include <stdint.h>
#include <string>

enum VrKbMode {
    kKbNone = 0,
    kKbNickname = 1,
    kKbChat = 2,
};

void VrKeyboardOpenNickname(bool mandatory = false);
void VrKeyboardOpenChat(bool teamOnly = false);
void VrKeyboardClose();
bool VrKeyboardIsOpen();
VrKbMode VrKeyboardMode();
bool VrKeyboardChatTeamOnly();
void VrKeyboardSetChatTeamOnly(bool teamOnly);

// VR laser / flatscreen mouse pointer input: u,v in [0..1] on the 1024x460 keyboard quad.
// Returns true if pointer is over the keyboard.
bool VrKeyboardPointer(float u, float v, bool valid, bool pressed);

// Flatscreen physical keyboard input (called from focus.cpp GameWndProc when VrKeyboardIsOpen()).
// Returns true if consumed.
bool VrKeyboardHandleChar(wchar_t ch);
bool VrKeyboardHandleKeyDown(uint32_t vk, bool ctrlDown);

// Render keyboard to BGRA pixel buffer (1024x460). Returns pointer to pixels and sets outDirty=true if redrawn.
const uint32_t* VrKeyboardPixels(int& outW, int& outH, bool& outDirty);

// Debug / automation helper: "open nick" | "open chat" | "type <utf8>" | "submit" | "cancel" | "lang"
void VrKeyboardDebugCmd(const char* args);
