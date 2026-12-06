#pragma once
// Native-integrated Cybertronian Server Browser for TFOC-VR Find Game UI.
// Renders a crisp 1120x620 premultiplied-BGRA multi-column server table styled
// to match Transformers: Fall of Cybertron's native Teletraan-1 menu, working
// seamlessly in both VR (menu screen + laser + controllers) and flatscreen PC.
#include <windows.h>
#include <xinput.h>
#include <stdint.h>
#include <string>
#include <vector>

// Normalized screen rectangle (in 16:9 viewport space) where the 1120x620 panel sits.
static constexpr int   kServerBrowserW = 1120;
static constexpr int   kServerBrowserH = 620;
static constexpr float kServerBrowserU0 = 80.0f / 1280.0f;
static constexpr float kServerBrowserV0 = 50.0f / 720.0f;
static constexpr float kServerBrowserU1 = 1200.0f / 1280.0f;
static constexpr float kServerBrowserV1 = 670.0f / 720.0f;

bool ServerBrowserIsOpen();
bool ServerBrowserIsDemoMode();
void ServerBrowserSetOpen(bool open);
void ServerBrowserSetDemoMode(bool on);
bool ServerBrowserConsumeCloseRequest();

// Game-thread tick: drains queued UI actions, runs quiet auto-refresh, tracks join status.
void ServerBrowserGameTick();

// Input hooks (thread-safe)
void ServerBrowserSetViewportNorm(float u0, float v0, float u1, float v1);
void ServerBrowserPointer(float u, float v, bool pressed, float wheelDelta, bool active, bool drawCursor);
void ServerBrowserPollCursor(float u, float v, bool active);
void ServerBrowserPollFlatInput(float u, float v, bool active, bool fgOk);
bool ServerBrowserPointerHover();
bool ServerBrowserHandleWndMsg(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
bool ServerBrowserHandleGamepad(XINPUT_GAMEPAD& pad);

// Render thread: fills outBgra (kServerBrowserW x kServerBrowserH premultiplied BGRA) only when dirty.
bool ServerBrowserRenderPixels(std::vector<uint32_t>& outBgra, int& outW, int& outH, bool& outChanged);

// Debug helpers ("mp sb ...")
void ServerBrowserSetTab(int tab);
void ServerBrowserToggleKeypad();
void ServerBrowserSetSort(int col);
bool ServerBrowserDumpBmp(const char* path);
