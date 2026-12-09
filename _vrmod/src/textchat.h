// Multiplayer Text Chat (All & Team channels, Lobby + In-Match) + Voice Speaker HUD badge.
// Renders a compact 640x240 BGRA Teletraan feed (auto-fades after 8 s when idle) for VR Quad & Flatscreen.
#pragma once
#include <stdint.h>
#include <string>

struct VrNetTextPkt;

void TextChatInit();
void TextChatSendLocal(const std::string& utf8Text, bool teamOnly);
void TextChatPushSystem(const std::string& utf8Text);
void TextChatOnRemotePacket(const VrNetTextPkt& pkt);

// Renders chat feed + active voice speakers to 640x240 BGRA. Returns nullptr if nothing visible.
const uint32_t* TextChatPixels(int& outW, int& outH, bool& outDirty, bool forceVisible);

// Debug command: "chat <utf8>" or "chat team <utf8>"
void TextChatDebugCmd(const char* args);
