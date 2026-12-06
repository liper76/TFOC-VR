// The game's own Scaleform menus (main menu Multiplayer / Escalation, the Teletraan lobby) driving our netplay
#pragma once
#include <stdint.h>

void NativeUiStart();                                                      // netui.cpp, from NetStart
bool NativeUiProcessEvent(void* obj, void* func, void* parms, void* result);   // true: handled (no original call)
void NativeUiPump(void* obj, void* func);                                  // game thread: "mp call"s, the lobby watch
bool NativeUiCommand(const char* args);                                    // "mp nui ...", "mp call ...", "mp travel ..."
void NativeUiNoteJoin();                                                   // a join's ClientTravel queued: watch it
void NativeUiCancelStalePendingBeforeTravel();                             // drop any prior stuck GPendingLevel before switching servers
void NativeUiNoteQuit();                                                   // a match quit from its pause menu (game thread)

// net.cpp
void NetCallOrigProcessEvent(void* obj, void* func, void* parms, void* result);
void NetFormatFuncParms(uintptr_t func, uintptr_t parms, bool outs, char* out, int cap);

// engine.cpp
bool EngineDebugConsoleCommand(const char* cmd);   // a console command through the Scaleform debug binding
