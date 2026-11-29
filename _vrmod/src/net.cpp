// Multiplayer & Escalation runtime networking:
// 1) Runtime toggleable switch of UE3 NetworkDevice -> IpDrv.TcpNetDriver (UDP 7777, zero Coalesced.ini edits,
//    preserving 100% Warehouse Demonware compatibility when NetUseTcpDriver=0).
// 2) Async UDP control client talking to BinariesVR\steam_bridge\tfocvr_steam_bridge.exe (Steam Spacewar 480
//    Lobby browser & P2P/Relay UDP tunnel).
#include "common.h"
#include "net.h"
#include "bossmode.h"
#include "netui.h"
#include "MinHook.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <intrin.h>
#include <mutex>
#include <queue>
#include <unordered_map>
#include <algorithm>

#pragma intrinsic(_ReturnAddress)
#pragma comment(lib, "ws2_32.lib")

namespace {

// Verified in TFOC.exe (PE TimeDateStamp 1347326875):
// - VA 0x016AE060 (RVA 0x12AE060): UTF-16LE L"engine-ini:Engine.Engine.NetworkDevice"
// - Push operand at RVA 0x3DC750 (UWorld::Listen, opcode 0x68 at 0x3DC74F)
// - Push operand at RVA 0x5CC4BD (UPendingNetGame::InitNetDriver, opcode 0x68 at 0x5CC4BC)
constexpr uint32_t kExpectedTimestamp = 1347326875u;
constexpr uint32_t kRvaOrigNetDevStr  = 0x12AE060u;
constexpr uint32_t kRvaPushListen            = 0x3DC750u;
constexpr uint32_t kRvaPushPending           = 0x5CC4BDu;
constexpr uint32_t kRvaCharLoadJne           = 0x255FC7u;   // UTnCharacterScriptBinding::execCheckCustomCharacterDataLoaded: 75 1D -> EB 1D skips offline TnLoadCustomCharactersStatusMessageBox
constexpr uint32_t kRvaHandleOnlineDisconnect = 0x93B2C0u;   // ATnPlayerControllerOnline::HandleOnlineDisconnect(uint8 reason), __thiscall, ret 4
constexpr uint32_t kRvaLobbyOnlineErr         = 0x2497C0u;   // ATnPlayerControllerLobby::vtable[+0x570] Demonware session error + ShowErrorDialog
constexpr uint32_t kRvaOnlineErr              = 0x1FC260u;   // ATnPlayerControllerOnline::vtable[+0x570] Demonware SetPendingError
// __thiscall(uint8), ret 4, a TnReservationBeacon's cleanup (called at +0x2E17A9, leaving a listen lobby): looks up
// its named session this+0x44 ("Party") in GEngine(+0x65C) sessions (+0xEC array of 0x24, +0xF0 count) and flags the
// registrants, with no check that it was found - offline there is none, it read [0+0x10] and the game crashed
constexpr uint32_t kRvaSessionRegistrantFlag  = 0x39A630u;
constexpr uint32_t kRvaGEngine                = 0x15D1FDCu;   // UEngine* GEngine
constexpr uint32_t kRvaProcessEvent          = 0x328C60u;
constexpr uint32_t kRvaFn4923B0       = 0x4923B0u;
constexpr uint32_t kRvaFn71C710       = 0x71C710u;

static const wchar_t kTcpNetDriverW[] = L"IpDrv.TcpNetDriver";

struct ModeDef {
    const char* shortKey;
    const char* tag;
    const char* gameClass;
    int teamStatus;
    int maxPlayers;
    bool isEsc;
    bool listen;
    const wchar_t* ru;
    const wchar_t* en;
};

static const ModeDef kModes[] = {
    { "esc",  "SV",  "TransContent.TnSurvivalGame",   2, 4,  true,  true,  L"\x042D\x0441\x043A\x0430\x043B\x0430\x0446\x0438\x044F (\x041A\x043E\x043E\x043F)", L"Escalation (Co-op)" },
    { "solo", "SV",  "TransContent.TnSurvivalGame",   2, 1,  true,  false, L"\x042D\x0441\x043A\x0430\x043B\x0430\x0446\x0438\x044F (\x0421\x043E\x043B\x043E)", L"Escalation (Solo)" },
    { "tdm",  "TDM", "TransContent.TnVersusGame",     3, 12, false, true,  L"\x041A\x043E\x043C\x0430\x043D\x0434\x043D\x044B\x0439 \x0431\x043E\x0439 (TDM)", L"Team Deathmatch" },
    { "dom",  "DOM", "TransContent.TnVersusGame",     3, 12, false, true,  L"\x0417\x0430\x0445\x0432\x0430\x0442 \x0442\x043E\x0447\x0435\x043A (DOM)", L"Conquest (DOM)" },
    { "ctf",  "CTF", "TransContent.TnVersusGame",     3, 12, false, true,  L"\x0417\x0430\x0445\x0432\x0430\x0442 \x0444\x043B\x0430\x0433\x0430 (CTF)", L"Capture the Flag" },
    { "hh",   "HH",   "TransContent.TnHeadHunterGame", 3, 12, false, true,  L"\x041E\x0445\x043E\x0442\x0430 \x0437\x0430 \x0433\x043E\x043B\x043E\x0432\x0430\x043C\x0438", L"Head Hunter" },
    { "dm",   "DM",   "TransContent.TnFreeForAllGame", 3, 12, false, true,  L"\x0411\x043E\x0439 \x043D\x0430\x0441\x043C\x0435\x0440\x0442\x044C (DM)", L"Deathmatch (FFA)" },
    { "brut", "BRUT", "TransContent.TnVersusGame",     3, 5,  false, true,  L"\x0411\x0440\x0443\x0442\x0438\x043A\x0443\x0441 \x0411\x043E\x0441\x0441 (1 vs 4)", L"Bruticus Boss (1 vs 4)" },
};
static const int kModeCount = sizeof(kModes) / sizeof(kModes[0]);

struct MapDef {
    const char* shortKey;
    const char* pkg;
    const wchar_t* ru;
    const wchar_t* en;
};

static const MapDef kEscMaps[] = {
    { "ark",       "ESC_Ark_BASE_m",       L"\x0417\x0430\x0431\x0432\x0435\x043D\x0438\x0435 (Ark)",        L"Oblivion (Ark)" },
    { "gladiator", "ESC_Gladiator_BASE_m", L"\x0417\x0430\x0436\x0438\x0433\x0430\x043D\x0438\x0435 (Gladiator)", L"Ignition (Gladiator)" },
    { "temple",    "ESC_Temple_BASE_m",    L"\x0414\x0440\x0435\x0432\x043D\x0438\x0435 (Temple)",       L"Ancients (Temple)" },
    { "iacon",     "ESC_Iacon_BASE_m",     L"\x041F\x0430\x0434\x0435\x043D\x0438\x0435 (Iacon)",        L"Downfall (Iacon)" },
};
static const int kEscMapCount = sizeof(kEscMaps) / sizeof(kEscMaps[0]);

static const MapDef kMpMaps[] = {
    { "array",      "MP_Array_BASE_m",      L"\x0420\x0430\x0434\x0430\x0440 (Array)",            L"Array" },
    { "convoy",     "MP_Convoy_BASE_m",     L"\x041A\x043E\x043D\x0432\x043E\x0439 (Convoy)",           L"Convoy" },
    { "tempest",    "MP_Tempest_BASE_m",    L"\x0411\x0443\x0440\x044F (Tempest)",            L"Tempest" },
    { "launch",     "MP_Launch_BASE_m",     L"\x0421\x0442\x0430\x0440\x0442 (Launch)",           L"Launch" },
    { "bowels",     "MP_Bowels_BASE_m",     L"\x041D\x0435\x0434\x0440\x0430 (Bowels)",           L"Bowels" },
    { "dissect",    "MP_Dissect_BASE_m",    L"\x0420\x0430\x0437\x043B\x043E\x043C (Dissect)",          L"Dissect" },
    { "forsaken",   "MP_Forsaken_BASE_m",   L"\x0417\x0430\x0431\x044B\x0442\x044B\x0439 (Forsaken)",        L"Forsaken" },
    { "desolation", "MP_Desolation_BASE_m", L"\x041F\x0443\x0441\x0442\x043E\x0448\x044C (Desolation)",      L"Desolation" },
    { "corrosion",  "MP_Corrosion_BASE_m",  L"\x041A\x043E\x0440\x0440\x043E\x0437\x0438\x044F (Corrosion)",   L"Corrosion" },
    { "sewers",     "MP_Sewers_BASE_m",     L"\x0422\x0443\x043D\x043D\x0435\x043B\x0438 (Sewers)",         L"Sewers" },
};
static const int kMpMapCount = sizeof(kMpMaps) / sizeof(kMpMaps[0]);

static const MapDef kBossMaps[] = {
    { "array",      "MP_Array_BASE_m",      L"\x0420\x0430\x0434\x0430\x0440 (Array)",            L"Array" },
    { "convoy",     "MP_Convoy_BASE_m",     L"\x041A\x043E\x043D\x0432\x043E\x0439 (Convoy)",           L"Convoy" },
    { "desolation", "MP_Desolation_BASE_m", L"\x041F\x0443\x0441\x0442\x043E\x0448\x044C (Desolation)",      L"Desolation" },
    { "tempest",    "MP_Tempest_BASE_m",    L"\x0411\x0443\x0440\x044F (Tempest)",            L"Tempest" },
    { "launch",     "MP_Launch_BASE_m",     L"\x0421\x0442\x0430\x0440\x0442 (Launch)",           L"Launch" },
    { "corrosion",  "MP_Corrosion_BASE_m",  L"\x041A\x043E\x0440\x0440\x043E\x0437\x0438\x044F (Corrosion)",   L"Corrosion" },
};
static const int kBossMapCount = sizeof(kBossMaps) / sizeof(kBossMaps[0]);

const MapDef* MapListForMode(int modeIdx, int& count)
{
    int m = std::max(0, std::min(modeIdx, kModeCount - 1));
    if (kModes[m].isEsc) { count = kEscMapCount; return kEscMaps; }
    if (!strcmp(kModes[m].tag, "BRUT")) { count = kBossMapCount; return kBossMaps; }
    count = kMpMapCount;
    return kMpMaps;
}

std::mutex g_mu;
NetUiState g_ui;
std::queue<std::string> g_reqQ;
HANDLE g_wakeEv = nullptr;
HANDLE g_thread = nullptr;
std::mutex g_bridgeMu;
HANDLE g_bridgeProc = nullptr;
DWORD g_bridgeStartTick = 0;      // when g_bridgeProc was started
int g_bridgeQuickExits = 0;       // bridges in a row that quit within seconds (e.g. another bridge holds the port)
DWORD g_bridgeGiveUpTick = 0;     // when the respawning stopped after those
volatile bool g_stop = false;
volatile bool g_tcpPatched = false;
std::string g_bridgeToken;

bool g_hostBeaconActive = false;
std::string g_hostModeTag = "SV";
std::string g_hostMapPkg = "ESC_Ark_BASE_m";
std::string g_hostTravelUrl;
int g_hostMaxPlayers = 4;

// The team the player picked in the game lobby ("Switch team", netui): a "?Team=N" URL option the game mode's Login
// reads (MockXR 2026-11-29: a TDM host with Team=1 spawned a Decepticon, with Team=0 an Autobot). -1: the game's pick.
volatile int g_teamPref = -1;
std::string g_joinModeTag;   // the Steam lobby being joined: its mode (the bridge's JOIN answer does the travel)

bool IsTeamModeTag(const std::string& tag)
{
    return !_stricmp(tag.c_str(), "TDM") || !_stricmp(tag.c_str(), "DOM") || !_stricmp(tag.c_str(), "CTF") ||
           !_stricmp(tag.c_str(), "HH");
}

std::string TeamUrlOption(const std::string& modeTag)
{
    const int t = g_teamPref;
    return (t == 0 || t == 1) && IsTeamModeTag(modeTag) ? "?Team=" + std::to_string(t) : std::string();
}

// The host's settings (netui's host settings rows / server control). Their own lock: BuildTravelUrl runs under g_mu
// (lock order g_mu -> g_optMu, never the other way).
std::mutex g_optMu;
NetHostOptions g_hostOpt;
int g_hostAccess = 0;            // the running server's (under g_mu)
volatile int g_hostPlayers = 0;  // the match's players as netui counted them (0: not known)

NetHostOptions HostOptions()
{
    std::lock_guard<std::mutex> lk(g_optMu);
    return g_hostOpt;
}

int EffectiveMaxPlayers(int m, const NetHostOptions& o)
{
    const int cap = kModes[m].maxPlayers;
    if (!strcmp(kModes[m].tag, "BRUT") || o.maxPlayers <= 0) return cap;
    return std::min(cap, std::max(2, o.maxPlayers));
}
uint32_t g_hostInstanceId = 0;
SOCKET g_beaconSock = INVALID_SOCKET;

std::mutex g_poseMu;

static bool IsBridgeRunning()
{
    std::lock_guard<std::mutex> lk(g_bridgeMu);
    return g_bridgeProc != nullptr;
}
std::string g_connectedServerIp;
uint64_t g_myPoseSenderId = 0;
VrNetPosePkt g_localPose = {};
DWORD g_localPoseTick = 0;
bool g_localPoseFresh = false;
std::unordered_map<uint64_t, NetRemotePose> g_remotePoses;
volatile long g_remotePoseCount = 0;
volatile long g_ikSimMode = 0;
volatile DWORD g_allowLoopbackUntil = 0;
uint64_t g_poseTxCount = 0, g_poseRxCount = 0;
HANDLE g_poseThread = nullptr;

VrNetBossPkt g_localBossPkt = {};
DWORD g_localBossTick = 0;
bool g_localBossValid = false;
VrNetBossPkt g_netBossPkt = {};
DWORD g_netBossTick = 0;
bool g_netBossValid = false;

bool g_netTraceHooksInstalled = false;
volatile bool g_netTraceActive = false;
volatile bool g_netTraceAuto = false;
volatile DWORD g_netTraceUntil = 0;
volatile int g_netTraceCount = 0;
std::mutex g_traceMu;
std::unordered_map<uintptr_t, uint8_t> g_traceFuncFilter;

void QueueBridgeReq(const std::string& req);
void SetConnectedServerAddr(const char* rawAddr);

typedef void(__thiscall* HandleOnlineDisconnectFn_t)(void* pcVfs, uint32_t reason);
typedef void(__thiscall* OnlineSessionErrFn_t)(void* pcVfs, uint32_t sessionName, uint8_t errType);
HandleOnlineDisconnectFn_t g_origHandleOnlineDisconnect = nullptr;
OnlineSessionErrFn_t g_origLobbyOnlineErr = nullptr;
OnlineSessionErrFn_t g_origOnlineErr = nullptr;
typedef void(__thiscall* SessionRegistrantFlagFn_t)(void* self, uint32_t flag);
SessionRegistrantFlagFn_t g_origSessionRegistrantFlag = nullptr;
bool g_disconnectHookInstalled = false;

static int LiveGameNetMode()
{
    uintptr_t netActor = CameraPlayerPawn();
    if (!netActor) netActor = CameraPlayerController();
    if (!netActor) netActor = CameraCurrentActor();
    return EngineWorldNetMode(netActor);
}

// The listen server of a live MP map. The post-match lobby (UI_Lobby_m) is a listen world too, but a ServerTravel
// from it tears the lobby down without loading the map (MockXR 2026-11-27): there "Host" restarts as before.
static bool InListenMpMap()
{
    if (LiveGameNetMode() != 2) return false;
    uintptr_t pc = CameraPlayerController();
    char path[256] = "";
    return pc && ObjPath(pc, path, sizeof path) && !_strnicmp(path, "MP_", 3);
}

void __fastcall HookHandleOnlineDisconnect(void* pcVfs, void*, uint32_t reason)
{
    const uint32_t r = reason & 0xFFu;
    // NEVER swallow reason == 0: that is the user's voluntary "Exit to Main Menu" from TnQuitMessageBox::Tick!
    if (g_tcpPatched && r != 0) {
        static DWORD lastLog = 0;
        DWORD now = GetTickCount();
        if (now - lastLog > 2000) {
            lastLog = now;
            uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
            uintptr_t ret = (uintptr_t)_ReturnAddress();
            uint32_t retOff = (ret >= base) ? (uint32_t)(ret - base) : (uint32_t)ret;
            Log("net: suppressed offline Demonware HandleOnlineDisconnect(reason=%u, ret=+0x%X)", r, retOff);
        }
        return;
    }
    if (r == 0) {
        int nm = LiveGameNetMode();
        bool hadBridgeSession = false;
        const bool bridgeRunning = IsBridgeRunning();
        {
            std::lock_guard<std::mutex> lk(g_mu);
            hadBridgeSession = (bridgeRunning || g_ui.role != "IDLE" || g_ui.lobbyId != 0 || g_hostBeaconActive);
            g_hostBeaconActive = false;
            g_hostTravelUrl.clear();
            g_ui.role = "IDLE";
            g_ui.lobbyId = 0;
            g_ui.version++;
        }
        BossModeSetHostActive(false, 0);
        NetClearBossState();
        SetConnectedServerAddr("");
        if (hadBridgeSession) QueueBridgeReq("LEAVE");
        Log("net: voluntary quit to main menu (reason=0, netMode=%d)", nm);
        NativeUiNoteQuit();   // (the game goes on to UI_Lobby_m, also from an Escalation map)
    }
    g_origHandleOnlineDisconnect(pcVfs, reason);
}

void __fastcall HookLobbyOnlineErr(void* pcVfs, void*, uint32_t sessionName, uint8_t errType)
{
    if (g_tcpPatched) {
        static DWORD lastLog = 0;
        DWORD now = GetTickCount();
        if (now - lastLog > 4000) {
            lastLog = now;
            Log("net: suppressed offline Teletran lobby error (err=%u)", (unsigned)errType);
        }
        return;
    }
    g_origLobbyOnlineErr(pcVfs, sessionName, errType);
}

void __fastcall HookOnlineErr(void* pcVfs, void*, uint32_t sessionName, uint8_t errType)
{
    if (g_tcpPatched) {
        static DWORD lastLog = 0;
        DWORD now = GetTickCount();
        if (now - lastLog > 4000) {
            lastLog = now;
            Log("net: suppressed offline Demonware online error (err=%u)", (unsigned)errType);
        }
        return;
    }
    g_origOnlineErr(pcVfs, sessionName, errType);
}

// 1: the session kRvaSessionRegistrantFlag looks up is there; 0: it isn't (the original would crash); -1: unreadable
int NamedSessionThere(const uint8_t* self, uint32_t* name)
{
    __try {
        const uintptr_t eng = *(const uintptr_t*)((const uint8_t*)GetModuleHandleW(nullptr) + kRvaGEngine);
        const uint8_t* const os = eng ? *(const uint8_t* const*)(eng + 0x65C) : nullptr;
        if (!os) return -1;
        *name = *(const uint32_t*)(self + 0x44);
        const int n = *(const int*)(os + 0xF0);
        const uint8_t* const arr = *(const uint8_t* const*)(os + 0xEC);
        for (int i = 0; i < n; i++)
            if (*(const uint32_t*)(arr + i * 0x24) == *name) return 1;
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

void __fastcall HookSessionRegistrantFlag(void* self, void*, uint32_t flag)
{
    uint32_t name = 0;
    const int there = self ? NamedSessionThere((const uint8_t*)self, &name) : -1;
    if (there != 1) {
        char t[64] = "?", path[160] = "?";
        FNameStr(name, t, sizeof t);
        if (IsLiveObject((uintptr_t)self)) ObjPath((uintptr_t)self, path, sizeof path);   // (it may be no UObject)
        Log("net: skipped the session registrant update of %08X (%.80s): session \"%s\" %s (the game's code would crash)",
            (unsigned)(uintptr_t)self, path, t, there ? "unreadable" : "not there offline");
        return;
    }
    g_origSessionRegistrantFlag(self, flag);
}

void InstallOnlineDisconnectHook()
{
    if (g_disconnectHookInstalled) return;
    uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
    if (!base) return;
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != kExpectedTimestamp) return;
    g_disconnectHookInstalled = true;
    MH_STATUS s = MH_CreateHook(base + kRvaHandleOnlineDisconnect, (void*)HookHandleOnlineDisconnect,
                                (void**)&g_origHandleOnlineDisconnect);
    if (s == MH_OK) s = MH_EnableHook(base + kRvaHandleOnlineDisconnect);
    MH_STATUS s2 = MH_CreateHook(base + kRvaLobbyOnlineErr, (void*)HookLobbyOnlineErr,
                                 (void**)&g_origLobbyOnlineErr);
    if (s2 == MH_OK) s2 = MH_EnableHook(base + kRvaLobbyOnlineErr);
    MH_STATUS s3 = MH_CreateHook(base + kRvaOnlineErr, (void*)HookOnlineErr,
                                 (void**)&g_origOnlineErr);
    if (s3 == MH_OK) s3 = MH_EnableHook(base + kRvaOnlineErr);
    MH_STATUS s4 = MH_CreateHook(base + kRvaSessionRegistrantFlag, (void*)HookSessionRegistrantFlag,
                                 (void**)&g_origSessionRegistrantFlag);
    if (s4 == MH_OK) s4 = MH_EnableHook(base + kRvaSessionRegistrantFlag);
    Log("net: HandleOnlineDisconnect=%s LobbyErr=%s OnlineErr=%s SessionRegistrantFlag=%s (RVAs +0x%X/+0x%X/+0x%X/+0x%X)",
        (s == MH_OK) ? "ok" : "fail", (s2 == MH_OK) ? "ok" : "fail", (s3 == MH_OK) ? "ok" : "fail",
        (s4 == MH_OK) ? "ok" : "fail", kRvaHandleOnlineDisconnect, kRvaLobbyOnlineErr, kRvaOnlineErr,
        kRvaSessionRegistrantFlag);
}

typedef void(__thiscall* ProcessEventFn_t)(void* obj, void* func, void* parms, void* result);
typedef void(__thiscall* Fn4923B0_t)(void* obj, const void* fstrUrl);
typedef void(__cdecl* Fn71C710_t)(void);
ProcessEventFn_t g_origProcessEvent = nullptr;
Fn4923B0_t g_origFn4923B0 = nullptr;
Fn71C710_t g_origFn71C710 = nullptr;

bool ContainsCI(const char* hay, const char* needle)
{
    if (!hay || !needle || !*needle) return false;
    size_t nl = strlen(needle);
    for (const char* p = hay; *p; ++p) {
        size_t i = 0;
        while (i < nl && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) ++i;
        if (i == nl) return true;
    }
    return false;
}

bool IsTraceInterestingFunc(const char* name)
{
    static const char* kKeys[] = {
        "FrontEnd", "Quit", "Travel", "Disconnect", "Online", "Demonware",
        "Login", "Logout", "Kick", "Create", "StartMatch", "EndGame",
        "Fail", "Warn", "Error", "Return", "Session", "Migrate",
        "Host", "Lobby", "Character", "Restart", "Switch", "Browse",
        "Open", "Leave", "Exit", "SignIn", "Account", "Verify",
        "Check", "Pending", "PreLogin", "PostLogin", "InitGame", "StartHumans",
        "Spectat", "Popup", "MessageBox", "Modal", "Cancel", "Abort"
    };
    for (const char* k : kKeys) {
        if (ContainsCI(name, k)) return true;
    }
    return false;
}

void ReadFStrAscii(uintptr_t addr, char* out, int cap)
{
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!addr) return;
    struct FStrRaw { uint32_t ptr; int32_t num; int32_t max; } fs = {};
    if (!ReadMem(addr, &fs, sizeof(fs)) || !fs.ptr || fs.num <= 0 || fs.num > 1024) return;
    int take = std::min((int)fs.num, cap - 1);
    wchar_t wbuf[128] = {};
    if (take > 127) take = 127;
    if (!ReadMem(fs.ptr, wbuf, (size_t)take * 2)) return;
    int o = 0;
    for (int i = 0; i < take && wbuf[i] && o < cap - 1; ++i) {
        wchar_t c = wbuf[i];
        if (c == '\r' || c == '\n') continue;
        out[o++] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
    }
    out[o] = 0;
}

// ---- the Scaleform UI's calls into the game ("net astrace [ms] [filter]") ----
// The menus' ActionScript reaches UnrealScript through the HM_Engine/TransGame *ActionScriptBinding objects
// (Online.OpenPartyLobby, DataStore.ReadValue("<CurrentGame:IsHost>"), ...), called through UObject::ProcessEvent.
// Each distinct call (function, arguments, result) is logged once, with its parameters decoded from the UFunction's
// UProperty chain (UStruct::Children +0x30, UField::Next +0x2C; UProperty +0x30 Offset<<20, +0x38 flags, +0x40 bool mask).
volatile bool g_asTraceActive = false;
volatile bool g_asTraceAll = false;   // log every call, not each distinct one once
volatile DWORD g_asTraceUntil = 0;
char g_asTraceFilter[64] = "ActionScriptBinding";
std::unordered_map<uintptr_t, uint8_t> g_asFuncFilter;   // g_traceMu
std::unordered_map<std::string, int> g_asSeen;           // g_traceMu
volatile long g_asLogged = 0;

constexpr uint32_t kCpfParm = 0x80u, kCpfOutParm = 0x100u, kCpfReturnParm = 0x400u;

void FStrUtf8(uintptr_t addr, char* out, int cap)
{
    out[0] = 0;
    struct FStrRaw { uint32_t ptr; int32_t num; int32_t max; } fs = {};
    if (!ReadMem(addr, &fs, sizeof(fs)) || !fs.ptr || fs.num <= 0 || fs.num > 4096) return;
    wchar_t wbuf[256] = {};
    int take = std::min((int)fs.num, 255);
    if (!ReadMem(fs.ptr, wbuf, (size_t)take * 2)) return;
    wbuf[take] = 0;
    for (int i = 0; i < take && wbuf[i]; i++) if (wbuf[i] == L'\r' || wbuf[i] == L'\n') wbuf[i] = L' ';
    WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, out, cap, nullptr, nullptr);
    out[cap - 1] = 0;
}

// UStructProperty's UScriptStruct*: the first pointer after the UProperty part that is a ScriptStruct (found once)
int g_structPropOff = 0;
uintptr_t StructOfProp(uintptr_t field)
{
    char cn[32];
    if (g_structPropOff > 0) {
        uintptr_t s = ReadU32(field + g_structPropOff);
        return (s && ObjName(ObjClass(s), cn, sizeof cn) && !_stricmp(cn, "ScriptStruct")) ? s : 0;
    }
    for (int off = 0x3C; off <= 0x50; off += 4) {
        uintptr_t s = ReadU32(field + off);
        if (s && ObjName(ObjClass(s), cn, sizeof cn) && !_stricmp(cn, "ScriptStruct")) {
            g_structPropOff = off;
            Log("astrace: StructProperty's struct at +0x%X", off);
            return s;
        }
    }
    return 0;
}

// "Name=value, ..." of a property chain at base: mode 0 in parameters, 1 out/return parameters, 2 every field (a
// struct's members; empty / zero ones left out)
void FormatFields(uintptr_t first, uintptr_t base, int mode, char* out, int cap, int depth)
{
    int o = 0;
    out[0] = 0;
    uintptr_t field = first;
    for (int guard = 0; field && guard < 48 && o < cap - 8; guard++, field = ReadU32(field + 0x2C)) {
        uint32_t flags = ReadU32(field + 0x38);
        if (mode != 2) {
            if (!(flags & kCpfParm)) continue;
            const bool isOut = (flags & (kCpfOutParm | kCpfReturnParm)) != 0;
            if ((mode == 1) != isOut) continue;
        }
        char nm[64] = "?", cls[48] = "?", val[300] = "";
        ObjName(field, nm, sizeof nm);
        ObjName(ObjClass(field), cls, sizeof cls);
        if (!strstr(cls, "Property")) continue;
        uintptr_t a = base + (ReadU32(field + 0x30) >> 20);
        if (mode == 2) {   // a struct member: leave out the empty ones
            uint32_t v0 = ReadU32(a), v1 = ReadU32(a + 4);
            if (!_stricmp(cls, "StrProperty") || !_stricmp(cls, "ArrayProperty")) { if (!v1) continue; }
            else if (!_stricmp(cls, "ByteProperty")) { if (!(v0 & 0xFF)) continue; }
            else if (!_stricmp(cls, "BoolProperty")) { uint32_t m = ReadU32(field + 0x40); if (!(v0 & (m ? m : 1))) continue; }
            else if (_stricmp(cls, "StructProperty") && !v0) continue;
        }
        if (!_stricmp(cls, "StrProperty")) {
            char s[280];
            FStrUtf8(a, s, sizeof s);
            _snprintf_s(val, _TRUNCATE, "\"%s\"", s);
        } else if (!_stricmp(cls, "IntProperty")) {
            _snprintf_s(val, _TRUNCATE, "%d", (int)ReadU32(a));
        } else if (!_stricmp(cls, "FloatProperty")) {
            float f = 0; ReadMem(a, &f, 4);
            _snprintf_s(val, _TRUNCATE, "%g", f);
        } else if (!_stricmp(cls, "BoolProperty")) {
            uint32_t m = ReadU32(field + 0x40);
            _snprintf_s(val, _TRUNCATE, "%s", (ReadU32(a) & (m ? m : 1)) ? "true" : "false");
        } else if (!_stricmp(cls, "ByteProperty")) {
            uint8_t b = 0; ReadMem(a, &b, 1);
            _snprintf_s(val, _TRUNCATE, "%u", b);
        } else if (!_stricmp(cls, "NameProperty")) {
            char s[96] = "?"; FNameStr(ReadU32(a), s, sizeof s);
            _snprintf_s(val, _TRUNCATE, "'%s'", s);
        } else if (!_stricmp(cls, "ObjectProperty") || !_stricmp(cls, "ClassProperty") || !_stricmp(cls, "ComponentProperty")) {
            uintptr_t p = ReadU32(a);
            char s[128] = "None";
            if (p && !ObjName(p, s, sizeof s)) _snprintf_s(s, _TRUNCATE, "%08X", (unsigned)p);
            _snprintf_s(val, _TRUNCATE, "%s", s);
        } else if (!_stricmp(cls, "ArrayProperty")) {
            _snprintf_s(val, _TRUNCATE, "[%d]", (int)ReadU32(a + 4));
        } else if (!_stricmp(cls, "StructProperty") && depth < 2) {
            uintptr_t st = StructOfProp(field);
            char sub[290] = "";
            if (st) FormatFields(ReadU32(st + 0x30), a, 2, sub, sizeof sub, depth + 1);
            if (st) _snprintf_s(val, _TRUNCATE, "{%s}", sub);
            else _snprintf_s(val, _TRUNCATE, "<%s>", cls);
        } else {
            _snprintf_s(val, _TRUNCATE, "<%s>", cls);
        }
        int w = _snprintf_s(out + o, cap - o, _TRUNCATE, "%s%s=%s", o ? ", " : "", nm, val);
        if (w < 0) break;
        o += w;
    }
}

void FormatFuncParms(uintptr_t func, uintptr_t parms, bool outs, char* out, int cap)
{
    FormatFields(ReadU32(func + 0x30), parms, outs ? 1 : 0, out, cap, 0);
}

// true: func is a traced UI binding call and has been run (logged around the call)
bool AsTraceCall(void* obj, void* func, void* parms, void* result)
{
    uint8_t match = 0;
    {
        std::lock_guard<std::mutex> lk(g_traceMu);
        auto it = g_asFuncFilter.find((uintptr_t)func);
        if (it != g_asFuncFilter.end()) {
            match = it->second;
        } else {
            char path[192] = "";
            if (ObjPath((uintptr_t)func, path, sizeof path) &&
                (!strcmp(g_asTraceFilter, "*") || ContainsCI(path, g_asTraceFilter)))
                match = 1;
            if (g_asFuncFilter.size() > 16384) g_asFuncFilter.clear();
            g_asFuncFilter[(uintptr_t)func] = match;
        }
    }
    if (!match || g_asLogged >= 1500) return false;
    char ins[700] = "";
    if (parms) FormatFuncParms((uintptr_t)func, (uintptr_t)parms, false, ins, sizeof ins);
    const bool replaced = NativeUiProcessEvent(obj, func, parms, result);
    if (!replaced) g_origProcessEvent(obj, func, parms, result);
    char outs[700] = "", path[192] = "?", objName[96] = "?";
    if (parms) FormatFuncParms((uintptr_t)func, (uintptr_t)parms, true, outs, sizeof outs);
    ObjPath((uintptr_t)func, path, sizeof path);
    ObjName((uintptr_t)obj, objName, sizeof objName);
    std::string key = std::string(path) + "(" + ins + ")" + outs;
    int n;
    {
        std::lock_guard<std::mutex> lk(g_traceMu);
        n = ++g_asSeen[key];
    }
    if ((n == 1 || g_asTraceAll) && InterlockedIncrement(&g_asLogged) <= 1500)
        Log("astrace: %s.%s(%s)%s%s%s", objName, strrchr(path, '.') ? strrchr(path, '.') + 1 : path, ins, *outs ? " -> " : "", outs,
            replaced ? " [netui]" : "");
    return true;
}

void __fastcall HookProcessEvent(void* obj, void*, void* func, void* parms, void* result)
{
    NativeUiPump(obj, func);
    if (g_asTraceActive) {
        if (GetTickCount() > g_asTraceUntil) g_asTraceActive = false;
        else if (AsTraceCall(obj, func, parms, result)) return;
    }
    if (NativeUiProcessEvent(obj, func, parms, result)) return;
    if (!g_netTraceActive || GetTickCount() > g_netTraceUntil) {
        g_origProcessEvent(obj, func, parms, result);
        return;
    }
    uint8_t match = 0;
    {
        std::lock_guard<std::mutex> lk(g_traceMu);
        auto it = g_traceFuncFilter.find((uintptr_t)func);
        if (it != g_traceFuncFilter.end()) {
            match = it->second;
        } else {
            char fnName[128] = "";
            if (ObjName((uintptr_t)func, fnName, sizeof(fnName)) && IsTraceInterestingFunc(fnName))
                match = 1;
            if (g_traceFuncFilter.size() > 8192) g_traceFuncFilter.clear();
            g_traceFuncFilter[(uintptr_t)func] = match;
        }
    }
    if (match && g_netTraceCount < 300) {
        int idx = ++g_netTraceCount;
        if (idx <= 300) {
            char objPath[160] = "?", fnPath[160] = "?", fnName[96] = "";
            ObjPath((uintptr_t)obj, objPath, sizeof(objPath));
            ObjPath((uintptr_t)func, fnPath, sizeof(fnPath));
            ObjName((uintptr_t)func, fnName, sizeof(fnName));
            uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
            uintptr_t ret = (uintptr_t)_ReturnAddress();
            uint32_t retOff = (ret >= base) ? (uint32_t)(ret - base) : (uint32_t)ret;

            char extra[220] = "";
            if (parms && (ContainsCI(fnName, "ClientTravel") || ContainsCI(fnName, "SwitchLevel") ||
                          ContainsCI(fnName, "ConsoleCommand") || ContainsCI(fnName, "OpenFrontEnd"))) {
                char arg[128] = "";
                ReadFStrAscii((uintptr_t)parms, arg, sizeof(arg));
                _snprintf_s(extra, _TRUNCATE, " arg=\"%s\"", arg);
            } else if (parms && (ContainsCI(fnName, "OnServerCreateComplete") || ContainsCI(fnName, "OnCreateOnlineGameComplete"))) {
                uint8_t b[16] = {};
                if (ReadMem((uintptr_t)parms, b, sizeof(b))) {
                    _snprintf_s(extra, _TRUNCATE, " parms=%02X%02X%02X%02X_%02X%02X%02X%02X_%02X%02X%02X%02X_%02X%02X%02X%02X",
                        b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
                }
            }
            Log("nettrace: PE obj=%s fn=%s ret=+0x%X%s", objPath, fnPath, retOff, extra);
        }
    }
    g_origProcessEvent(obj, func, parms, result);
}

void __fastcall HookFn4923B0(void* obj, void*, const void* fstrUrl)
{
    if (g_netTraceActive && GetTickCount() <= g_netTraceUntil && g_netTraceCount < 300) {
        ++g_netTraceCount;
        char url[128] = "";
        ReadFStrAscii((uintptr_t)fstrUrl, url, sizeof(url));
        uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
        uintptr_t ret = (uintptr_t)_ReturnAddress();
        uint32_t retOff = (ret >= base) ? (uint32_t)(ret - base) : (uint32_t)ret;
        Log("nettrace: fn_4923B0 obj=%08X url=\"%s\" ret=+0x%X", (unsigned)(uintptr_t)obj, url, retOff);
    }
    g_origFn4923B0(obj, fstrUrl);
}

void __cdecl HookFn71C710()
{
    if (g_netTraceActive && GetTickCount() <= g_netTraceUntil && g_netTraceCount < 300) {
        ++g_netTraceCount;
        uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
        uintptr_t ret = (uintptr_t)_ReturnAddress();
        uint32_t retOff = (ret >= base) ? (uint32_t)(ret - base) : (uint32_t)ret;
        Log("nettrace: fn_71C710 (disconnect local + UI_FrontEnd_m!) ret=+0x%X", retOff);
    }
    g_origFn71C710();
}

void InstallNetTraceHooks()
{
    if (g_netTraceHooksInstalled) return;
    uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
    if (!base) return;
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != kExpectedTimestamp) {
        Log("nettrace: timestamp mismatch %u", nt->FileHeader.TimeDateStamp);
        return;
    }
    g_netTraceHooksInstalled = true;
    MH_STATUS s1 = MH_CreateHook(base + kRvaProcessEvent, (void*)HookProcessEvent, (void**)&g_origProcessEvent);
    MH_STATUS s2 = MH_CreateHook(base + kRvaFn4923B0, (void*)HookFn4923B0, (void**)&g_origFn4923B0);
    MH_STATUS s3 = MH_CreateHook(base + kRvaFn71C710, (void*)HookFn71C710, (void**)&g_origFn71C710);
    if (s1 == MH_OK) s1 = MH_EnableHook(base + kRvaProcessEvent);
    if (s2 == MH_OK) s2 = MH_EnableHook(base + kRvaFn4923B0);
    if (s3 == MH_OK) s3 = MH_EnableHook(base + kRvaFn71C710);
    Log("nettrace: hooks installed (PE=%d, fn4923B0=%d, fn71C710=%d)", (int)s1, (int)s2, (int)s3);
}

std::wstring Utf8ToW(const char* s)
{
    if (!s || !*s) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 1) return L"";
    std::wstring w((size_t)(n - 1), 0);
    MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n);
    return w;
}

bool EnsureBridgeStarted()
{
    {
        std::lock_guard<std::mutex> lk(g_bridgeMu);
        if (g_bridgeProc) {
            DWORD code = 0;
            if (GetExitCodeProcess(g_bridgeProc, &code) && code == STILL_ACTIVE) return true;
            CloseHandle(g_bridgeProc);
            g_bridgeProc = nullptr;
            if (GetTickCount() - g_bridgeStartTick < 5000) {
                if (++g_bridgeQuickExits == 3) {
                    g_bridgeGiveUpTick = GetTickCount();
                    Log("net: steam bridge quit right after start 3 times (exit %lu; port %d held by another bridge?) - "
                        "not restarted for a minute", code, g_cfg.netControlPort);
                }
            } else g_bridgeQuickExits = 0;
        }
        if (g_bridgeQuickExits >= 3) {
            if (GetTickCount() - g_bridgeGiveUpTick < 60000) return false;
            g_bridgeQuickExits = 2;   // one more try: another quick exit stops the respawning again
        }
    }
    std::wstring dir = ModDir() + L"steam_bridge\\";
    std::wstring exe = dir + L"tfocvr_steam_bridge.exe";
    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        Log("net: steam bridge binary not found at %ls", exe.c_str());
        return false;
    }
    wchar_t cmd[512];
    swprintf_s(cmd, L"\"%ls\" --appid %d --ctrl-port %d --game-port %d --tunnel-port %d --pose-port %d --token %S",
               exe.c_str(), g_cfg.netSteamAppId, g_cfg.netControlPort, g_cfg.netGamePort, g_cfg.netTunnelPort, g_cfg.netBridgePosePort, g_bridgeToken.c_str());
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(exe.c_str(), cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, dir.c_str(), &si, &pi)) {
        Log("net: failed to start steam bridge (err %lu)", GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    {
        std::lock_guard<std::mutex> lk(g_bridgeMu);
        g_bridgeProc = pi.hProcess;
        g_bridgeStartTick = GetTickCount();
    }
    Log("net: started tfocvr_steam_bridge.exe (pid %lu, appId %d, ctrl %d, game %d, tunnel %d)",
        pi.dwProcessId, g_cfg.netSteamAppId, g_cfg.netControlPort, g_cfg.netGamePort, g_cfg.netTunnelPort);
    return true;
}

bool SendBridgeCmd(const std::string& cmd, std::string& outResp, int timeoutMs = 400, bool withAuth = true)
{
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return false;
    DWORD tv = (DWORD)timeoutMs;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
    sockaddr_in dst = {};
    dst.sin_family = AF_INET;
    dst.sin_port = htons((uint16_t)g_cfg.netControlPort);
    inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
    std::string payload = (withAuth && !g_bridgeToken.empty()) ? ("AUTH " + g_bridgeToken + " " + cmd) : cmd;
    sendto(s, payload.c_str(), (int)payload.size(), 0, (const sockaddr*)&dst, sizeof(dst));
    char buf[16384];
    int got = recvfrom(s, buf, sizeof(buf) - 1, 0, nullptr, nullptr);
    closesocket(s);
    if (got <= 0) return false;
    buf[got] = 0;
    outResp.assign(buf, got);
    return true;
}

std::string ExtractField(const std::string& line, const char* key)
{
    std::string pat = std::string(key) + "=";
    size_t pos = line.find(pat);
    while (pos != std::string::npos) {
        if (pos == 0 || line[pos - 1] == ' ' || line[pos - 1] == '\t' || line[pos - 1] == '|') break;
        pos = line.find(pat, pos + 1);
    }
    if (pos == std::string::npos) return "";
    size_t vs = pos + pat.size();
    if (vs < line.size() && line[vs] == '"') {
        size_t ve = line.find('"', vs + 1);
        return ve == std::string::npos ? line.substr(vs + 1) : line.substr(vs + 1, ve - vs - 1);
    }
    size_t ve = line.find_first_of(" \r\n\t|", vs);
    return ve == std::string::npos ? line.substr(vs) : line.substr(vs, ve - vs);
}

void ApplyStatusResponse(const std::string& resp)
{
    std::lock_guard<std::mutex> lk(g_mu);
    std::string firstLine = resp.substr(0, resp.find('\n'));
    std::string okv = ExtractField(firstLine, "online");
    g_ui.bridgeOnline = (okv == "1");
    std::string app = ExtractField(firstLine, "appid");
    if (!app.empty()) g_ui.appId = (uint32_t)atoi(app.c_str());
    std::string name = ExtractField(firstLine, "name");
    if (!name.empty()) g_ui.steamName = name;
    std::string sid = ExtractField(firstLine, "steamid");
    if (!sid.empty()) g_ui.steamId = _strtoui64(sid.c_str(), nullptr, 10);
    std::string role = ExtractField(firstLine, "role");
    if (!role.empty()) g_ui.role = role;
    std::string lid = ExtractField(firstLine, "lobby");
    if (!lid.empty()) g_ui.lobbyId = _strtoui64(lid.c_str(), nullptr, 10);
    std::string mem = ExtractField(firstLine, "members");
    if (!mem.empty()) sscanf_s(mem.c_str(), "%d/%d", &g_ui.members, &g_ui.maxMembers);
    std::string peers = ExtractField(firstLine, "peers");
    if (!peers.empty()) g_ui.peers = atoi(peers.c_str());
    std::string tx = ExtractField(firstLine, "tx");
    if (!tx.empty()) g_ui.txPkts = _strtoui64(tx.c_str(), nullptr, 10);
    std::string rx = ExtractField(firstLine, "rx");
    if (!rx.empty()) g_ui.rxPkts = _strtoui64(rx.c_str(), nullptr, 10);

    if (resp.find("\nLOBBIES ") != std::string::npos || resp.rfind("LOBBIES ", 0) == 0) {
        g_ui.lobbies.clear();
        size_t pos = 0;
        while (pos < resp.size()) {
            size_t eol = resp.find('\n', pos);
            std::string ln = resp.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
            pos = (eol == std::string::npos) ? resp.size() : eol + 1;
            if (ln.rfind("L ", 0) == 0) {
                NetLobbyInfo info;
                info.lobbyId = _strtoui64(ExtractField(ln, "id").c_str(), nullptr, 10);
                sscanf_s(ExtractField(ln, "members").c_str(), "%d/%d", &info.members, &info.maxMembers);
                info.mode = ExtractField(ln, "mode");
                info.map = ExtractField(ln, "map");
                info.host = ExtractField(ln, "host");
                if (info.lobbyId) g_ui.lobbies.push_back(info);
            }
        }
        if (g_ui.selLobby >= (int)g_ui.lobbies.size()) g_ui.selLobby = std::max(0, (int)g_ui.lobbies.size() - 1);
    }
    g_ui.version++;
}

void QueueBridgeReq(const std::string& req)
{
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_reqQ.push(req);
    }
    if (g_wakeEv) SetEvent(g_wakeEv);
}

std::string BuildTravelUrl(int modeIdx, int mapIdx)
{
    int m = std::max(0, std::min(modeIdx, kModeCount - 1));
    int cnt = 0;
    const MapDef* maps = MapListForMode(m, cnt);
    int mi = std::max(0, std::min(mapIdx, cnt - 1));
    const NetHostOptions o = HostOptions();
    char buf[400];
    if (!strcmp(kModes[m].tag, "BRUT")) {
        _snprintf_s(buf, _TRUNCATE, "%s?Game=TransContent.TnVersusGame?GameModeTag=TDM?GameTeamStatus=3?MaxPlayers=%d?TimeLimit=6?PointsToWin=999?listen",
                    maps[mi].pkg, kModes[m].maxPlayers);
    } else {
        // the host settings' time limit and score (the game's own rows; the versus modes read ?TimeLimit / ?PointsToWin)
        std::string rules;
        if (!kModes[m].isEsc) {
            if (o.timeLimit > 0) rules += "?TimeLimit=" + std::to_string(o.timeLimit);
            if (o.pointsToWin > 0) rules += "?PointsToWin=" + std::to_string(o.pointsToWin);
        }
        _snprintf_s(buf, _TRUNCATE, "%s?Game=%s?GameModeTag=%s?GameTeamStatus=%d?MaxPlayers=%d%s%s%s",
                    maps[mi].pkg, kModes[m].gameClass, kModes[m].tag, kModes[m].teamStatus,
                    EffectiveMaxPlayers(m, o), rules.c_str(), TeamUrlOption(kModes[m].tag).c_str(),
                    kModes[m].listen ? "?listen" : "");
    }
    return buf;
}

std::string TrimStr(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') ++a;
    while (b > a && (unsigned char)s[b - 1] <= ' ') --b;
    return s.substr(a, b - a);
}

std::string SanitizeQuotes(const std::string& s, size_t maxLen = 48)
{
    std::string out;
    out.reserve(std::min(s.size(), maxLen));
    for (unsigned char c : s) {
        if (out.size() >= maxLen) break;
        if (c < 0x20 || c == '"' || c == '|') out.push_back(' ');
        else out.push_back((char)c);
    }
    return TrimStr(out);
}

std::wstring SavedServersPath()
{
    return ModDir() + L"tfocvr_servers.txt";
}

struct SavedSrvDef {
    std::string name;
    std::string host;
    std::string addr;
    int port = 7777;
};

std::string SanitizeTokenField(const std::string& s, size_t maxLen, bool allowUnderscore = true)
{
    std::string out;
    out.reserve(std::min(s.size(), maxLen));
    for (unsigned char c : s) {
        if (out.size() >= maxLen) break;
        if (isalnum(c) || (allowUnderscore && c == '_')) out.push_back((char)c);
    }
    return out;
}

bool NormalizeServerAddr(const std::string& rawIn, int defaultPort, std::string& outHost, int& outPort, std::string& outAddr)
{
    std::string s = TrimStr(rawIn);
    if (s.empty() || s.size() > 80) return false;
    int port = (defaultPort >= 1024 && defaultPort <= 65535) ? defaultPort : 7777;
    std::string host = s;
    size_t colon = s.rfind(':');
    if (colon != std::string::npos) {
        if (s.find(':') != colon) return false;   // reject multiple colons
        std::string pStr = s.substr(colon + 1);
        if (pStr.empty() || pStr.size() > 5) return false;
        for (unsigned char c : pStr) if (!isdigit(c)) return false;
        int p = atoi(pStr.c_str());
        if (p < 1024 || p > 65535 || colon == 0) return false;
        host = s.substr(0, colon);
        port = p;
    }
    host = TrimStr(host);
    if (host.empty() || host.size() > 63) return false;
    if (host.front() == '.' || host.back() == '.' || host.front() == '-' || host.back() == '-') return false;
    if (host.find("..") != std::string::npos) return false;
    for (unsigned char c : host) {
        if (!isalnum(c) && c != '.' && c != '-') return false;
    }
    char abuf[160];
    _snprintf_s(abuf, _TRUNCATE, "%s:%d", host.c_str(), port);
    outHost = host;
    outPort = port;
    outAddr = abuf;
    return true;
}

void EnsureSavedServersFile()
{
    std::wstring p = SavedServersPath();
    if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    FILE* f = _wfopen(p.c_str(), L"wb");
    if (!f) return;
    static const char kTemplate[] =
        "# Transformers: Fall of Cybertron VR - Server List (Saved / Favorites)\r\n"
        "# Format: Server Name | IP:Port   (or just IP:Port; default UDP port is 7777)\r\n"
        "# Remove leading '#' to enable an entry:\r\n"
        "# Friend Radmin VPN | 26.123.45.67:7777\r\n"
        "# Local LAN Server | 192.168.1.10:7777\r\n";
    fwrite(kTemplate, 1, sizeof(kTemplate) - 1, f);
    fclose(f);
}

std::vector<SavedSrvDef> LoadSavedServers()
{
    std::vector<SavedSrvDef> out;
    FILE* f = _wfopen(SavedServersPath().c_str(), L"rb");
    if (!f) return out;
    char line[512];
    bool firstLine = true;
    while (fgets(line, sizeof(line), f)) {
        std::string s = line;
        if (firstLine) {
            firstLine = false;
            if (s.size() >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF)
                s.erase(0, 3);
        }
        s = TrimStr(s);
        if (s.empty() || s[0] == '#' || s[0] == ';') continue;
        std::string label, rawAddr;
        size_t sep = s.find('|');
        if (sep != std::string::npos) {
            label = TrimStr(s.substr(0, sep));
            rawAddr = TrimStr(s.substr(sep + 1));
        } else {
            rawAddr = s;
        }
        SavedSrvDef d;
        if (!NormalizeServerAddr(rawAddr, g_cfg.netGamePort, d.host, d.port, d.addr)) continue;
        d.name = label.empty() ? d.addr : label;
        out.push_back(d);
        if (out.size() >= 64) break;
    }
    fclose(f);
    return out;
}

void EnsureHostBeaconSocket(bool wantActive)
{
    if (!wantActive) {
        if (g_beaconSock != INVALID_SOCKET) {
            closesocket(g_beaconSock);
            g_beaconSock = INVALID_SOCKET;
            Log("net: host LAN query beacon stopped");
        }
        return;
    }
    if (g_beaconSock != INVALID_SOCKET) return;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return;
    BOOL reuse = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)g_cfg.netQueryPort);
    addr.sin_addr.s_addr = INADDR_ANY;
    if (bind(s, (const sockaddr*)&addr, sizeof(addr)) != 0) {
        Log("net: host LAN beacon bind UDP %d failed (err %d)", g_cfg.netQueryPort, WSAGetLastError());
        closesocket(s);
        return;
    }
    g_beaconSock = s;
    Log("net: host LAN query beacon listening on UDP 0.0.0.0:%d", g_cfg.netQueryPort);
}

void PumpHostBeacon()
{
    bool active = false;
    std::string modeTag, mapPkg, steamName;
    int maxPlayers = 4, members = 0, peers = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        active = g_hostBeaconActive && g_hostAccess < 2;   // "IP only": the LAN query gets no answer
        modeTag = g_hostModeTag;
        mapPkg = g_hostMapPkg;
        maxPlayers = g_hostMaxPlayers;
        steamName = g_ui.steamName;
        members = g_ui.members;
        peers = g_ui.peers;
    }
    EnsureHostBeaconSocket(active);
    if (!active || g_beaconSock == INVALID_SOCKET) return;

    std::string hostName = SanitizeQuotes(steamName, 40);
    if (hostName.empty()) {
        char comp[64] = {};
        DWORD clen = sizeof(comp);
        if (GetComputerNameA(comp, &clen) && comp[0]) hostName = SanitizeQuotes(comp, 40);
    }
    if (hostName.empty()) hostName = "CybertronHost";
    int players = g_hostPlayers > 0 ? (int)g_hostPlayers : std::max(1, std::max(members, 1 + peers));

    static DWORD s_rlSec = 0;
    static int s_rlCnt = 0;
    DWORD nowSec = GetTickCount() / 1000u;
    if (nowSec != s_rlSec) { s_rlSec = nowSec; s_rlCnt = 0; }

    for (int i = 0; i < 16; ++i) {
        char buf[512];
        sockaddr_in from = {};
        int flen = sizeof(from);
        int got = recvfrom(g_beaconSock, buf, sizeof(buf) - 1, 0, (sockaddr*)&from, &flen);
        if (got <= 0) break;
        if (ntohs(from.sin_port) < 1024 || from.sin_addr.s_addr == INADDR_BROADCAST) continue;
        if (++s_rlCnt > 10) continue;   // anti-amplification rate limit (max 10 replies/s)
        buf[got] = 0;
        if (strncmp(buf, "TFOCVR_Q", 8) != 0) continue;
        std::string tok;
        const char* p = buf + 8;
        while (*p == ' ' || *p == '\t') ++p;
        while (*p && tok.size() < 32 && (isalnum((unsigned char)*p) || *p == '_' || *p == '-')) tok.push_back(*p++);
        if (tok.empty()) tok = "0";
        char reply[512];
        int rlen = _snprintf_s(reply, _TRUNCATE,
            "TFOCVR_A tok=%s sid=%u name=\"%s\" mode=%s map=%s players=%d max=%d port=%d",
            tok.c_str(), g_hostInstanceId, hostName.c_str(),
            modeTag.empty() ? "SV" : modeTag.c_str(),
            mapPkg.empty() ? "ESC_Ark_BASE_m" : mapPkg.c_str(),
            players, std::max(1, maxPlayers), g_cfg.netGamePort);
        if (rlen > 0) sendto(g_beaconSock, reply, rlen, 0, (const sockaddr*)&from, flen);
    }
}

struct LanReply {
    std::string ip;
    int gamePort = 7777;
    std::string addr;
    uint32_t sid = 0;
    std::string name;
    std::string mode;
    std::string map;
    int players = 1;
    int maxPlayers = 4;
    int pingMs = 0;
};

void RunUnifiedRefresh()
{
    EnsureBridgeStarted();
    std::string bridgeResp;
    bool bridgeOk = SendBridgeCmd("LIST", bridgeResp, 3500);
    if (bridgeOk) {
        ApplyStatusResponse(bridgeResp);
    } else {
        std::lock_guard<std::mutex> lk(g_mu);
        g_ui.bridgeOnline = false;
        g_ui.lobbies.clear();
    }

    EnsureSavedServersFile();
    std::vector<SavedSrvDef> saved = LoadSavedServers();
    std::vector<std::string> savedResolvedIp(saved.size());

    SOCKET ps = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    std::vector<LanReply> lanDedup;
    std::unordered_map<std::string, LanReply> replyByIpPort;
    std::unordered_map<std::string, LanReply> replyByIp;

    if (ps != INVALID_SOCKET) {
        BOOL bcast = TRUE;
        setsockopt(ps, SOL_SOCKET, SO_BROADCAST, (const char*)&bcast, sizeof(bcast));
        u_long nb = 1;
        ioctlsocket(ps, FIONBIO, &nb);
        sockaddr_in bindAddr = {};
        bindAddr.sin_family = AF_INET;
        bindAddr.sin_addr.s_addr = INADDR_ANY;
        bindAddr.sin_port = 0;
        bind(ps, (const sockaddr*)&bindAddr, sizeof(bindAddr));

        uint32_t tokNum = GetTickCount() ^ 0x5A3C19u;
        char qbuf[64];
        int qlen = _snprintf_s(qbuf, _TRUNCATE, "TFOCVR_Q %u", tokNum);
        char tokStr[32];
        _snprintf_s(tokStr, _TRUNCATE, "%u", tokNum);

        auto sendProbe = [&](const in_addr& ipAddr) {
            sockaddr_in dst = {};
            dst.sin_family = AF_INET;
            dst.sin_port = htons((uint16_t)g_cfg.netQueryPort);
            dst.sin_addr = ipAddr;
            sendto(ps, qbuf, qlen, 0, (const sockaddr*)&dst, sizeof(dst));
        };

        DWORD tSent = GetTickCount();
        in_addr aBcast = {}, aLoop = {};
        inet_pton(AF_INET, "255.255.255.255", &aBcast);
        inet_pton(AF_INET, "127.0.0.1", &aLoop);
        sendProbe(aBcast);
        sendProbe(aLoop);

        for (size_t i = 0; i < saved.size(); ++i) {
            in_addr direct = {};
            if (inet_pton(AF_INET, saved[i].host.c_str(), &direct) == 1) {
                char ipStr[32] = "";
                inet_ntop(AF_INET, &direct, ipStr, sizeof(ipStr));
                savedResolvedIp[i] = ipStr;
                sendProbe(direct);
            } else {
                addrinfo hints = {}, *res = nullptr;
                hints.ai_family = AF_INET;
                hints.ai_socktype = SOCK_DGRAM;
                if (getaddrinfo(saved[i].host.c_str(), nullptr, &hints, &res) == 0 && res) {
                    const sockaddr_in* sin = (const sockaddr_in*)res->ai_addr;
                    char ipStr[32] = "";
                    inet_ntop(AF_INET, &sin->sin_addr, ipStr, sizeof(ipStr));
                    savedResolvedIp[i] = ipStr;
                    sendProbe(sin->sin_addr);
                    freeaddrinfo(res);
                }
            }
        }

        while (GetTickCount() - tSent < 350) {
            PumpHostBeacon();
            for (int k = 0; k < 32; ++k) {
                char rbuf[1024];
                sockaddr_in from = {};
                int flen = sizeof(from);
                int got = recvfrom(ps, rbuf, sizeof(rbuf) - 1, 0, (sockaddr*)&from, &flen);
                if (got <= 0) break;
                rbuf[got] = 0;
                if (strncmp(rbuf, "TFOCVR_A ", 9) != 0) continue;
                std::string ln(rbuf, got);
                if (ExtractField(ln, "tok") != tokStr) continue;

                LanReply rep;
                char ipStr[32] = "";
                inet_ntop(AF_INET, &from.sin_addr, ipStr, sizeof(ipStr));
                rep.ip = ipStr;
                rep.gamePort = atoi(ExtractField(ln, "port").c_str());
                if (rep.gamePort < 1024 || rep.gamePort > 65535) rep.gamePort = g_cfg.netGamePort;
                char abuf[64];
                _snprintf_s(abuf, _TRUNCATE, "%s:%d", rep.ip.c_str(), rep.gamePort);
                rep.addr = abuf;
                rep.sid = (uint32_t)strtoul(ExtractField(ln, "sid").c_str(), nullptr, 10);
                rep.name = SanitizeQuotes(ExtractField(ln, "name"), 48);
                if (rep.name.empty()) rep.name = rep.addr;
                rep.mode = SanitizeTokenField(ExtractField(ln, "mode"), 16, false);
                rep.map = SanitizeTokenField(ExtractField(ln, "map"), 48, true);
                rep.players = std::max(1, atoi(ExtractField(ln, "players").c_str()));
                rep.maxPlayers = std::max(rep.players, atoi(ExtractField(ln, "max").c_str()));
                rep.pingMs = std::max(0, (int)(GetTickCount() - tSent));

                replyByIpPort[rep.addr] = rep;
                replyByIp[rep.ip] = rep;

                bool replaced = false;
                for (auto& ex : lanDedup) {
                    if ((rep.sid != 0 && ex.sid == rep.sid) || ex.addr == rep.addr) {
                        if (ex.ip == "127.0.0.1" && rep.ip != "127.0.0.1") ex = rep;
                        replaced = true;
                        break;
                    }
                }
                if (!replaced && lanDedup.size() < 64) lanDedup.push_back(rep);
            }
            Sleep(10);
        }
        closesocket(ps);
    }

    std::vector<NetServerEntry> merged;
    int cSteam = 0, cLan = 0, cSaved = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (const auto& lb : g_ui.lobbies) {
            NetServerEntry e;
            e.source = kSrvSteam;
            e.id = "steam:" + std::to_string((unsigned long long)lb.lobbyId);
            e.name = lb.host.empty() ? "Steam Host" : lb.host;
            e.mode = lb.mode;
            e.map = lb.map;
            e.lobbyId = lb.lobbyId;
            e.players = lb.members;
            e.maxPlayers = lb.maxMembers;
            e.pingMs = -1;
            e.online = true;
            e.isLocalSelf = (g_ui.lobbyId != 0 && lb.lobbyId == g_ui.lobbyId);
            merged.push_back(std::move(e));
            ++cSteam;
        }
        for (const auto& r : lanDedup) {
            NetServerEntry e;
            e.source = kSrvLan;
            e.id = "lan:" + r.addr;
            e.name = r.name;
            e.mode = r.mode;
            e.map = r.map;
            e.address = r.addr;
            e.players = r.players;
            e.maxPlayers = r.maxPlayers;
            e.pingMs = r.pingMs;
            e.online = true;
            e.isLocalSelf = (r.sid != 0 && r.sid == g_hostInstanceId);
            merged.push_back(std::move(e));
            ++cLan;
        }
        for (size_t i = 0; i < saved.size(); ++i) {
            const auto& sv = saved[i];
            NetServerEntry e;
            e.source = kSrvSaved;
            e.id = "saved:" + sv.addr;
            e.address = sv.addr;
            e.name = sv.name;
            const LanReply* matched = nullptr;
            if (!savedResolvedIp[i].empty()) {
                char key[64];
                _snprintf_s(key, _TRUNCATE, "%s:%d", savedResolvedIp[i].c_str(), sv.port);
                auto it = replyByIpPort.find(key);
                if (it != replyByIpPort.end()) matched = &it->second;
                else {
                    auto it2 = replyByIp.find(savedResolvedIp[i]);
                    if (it2 != replyByIp.end() && it2->second.gamePort == sv.port) matched = &it2->second;
                }
            }
            if (matched) {
                if (sv.name == sv.addr && !matched->name.empty()) e.name = matched->name;
                e.mode = matched->mode;
                e.map = matched->map;
                e.players = matched->players;
                e.maxPlayers = matched->maxPlayers;
                e.pingMs = matched->pingMs;
                e.online = true;
                e.isLocalSelf = (matched->sid != 0 && matched->sid == g_hostInstanceId);
            } else {
                e.players = 0;
                e.maxPlayers = 0;
                e.pingMs = -1;
                e.online = false;
            }
            merged.push_back(std::move(e));
            ++cSaved;
        }

        g_ui.servers = std::move(merged);
        g_ui.countSteam = cSteam;
        g_ui.countLan = cLan;
        g_ui.countSaved = cSaved;
        g_ui.busy = false;
        wchar_t noteBuf[128];
        swprintf_s(noteBuf, L"\x041D\x0430\x0439\x0434\x0435\x043D\x043E \x0441\x0435\x0440\x0432\x0435\x0440\x043E\x0432: %d (Steam: %d \x00B7 LAN: %d \x00B7 IP: %d)",
                   (int)g_ui.servers.size(), cSteam, cLan, cSaved);
        g_ui.noteRu = noteBuf;
        swprintf_s(noteBuf, L"Found servers: %d (Steam: %d \x00B7 LAN: %d \x00B7 IP: %d)",
                   (int)g_ui.servers.size(), cSteam, cLan, cSaved);
        g_ui.noteEn = noteBuf;
        g_ui.version++;
        Log("net: refresh complete total=%d (steam=%d lan=%d saved=%d)",
            (int)g_ui.servers.size(), cSteam, cLan, cSaved);
        for (size_t idx = 0; idx < g_ui.servers.size(); ++idx) {
            const auto& s = g_ui.servers[idx];
            const char* sn = (s.source == kSrvSteam) ? "STEAM" : (s.source == kSrvLan) ? "LAN" : "IP";
            Log("net: server[%d] src=%s name=\"%s\" mode=%s map=%s addr=%s players=%d/%d ping=%d online=%d self=%d",
                (int)idx, sn, s.name.c_str(), s.mode.c_str(), s.map.c_str(), s.address.c_str(),
                s.players, s.maxPlayers, s.pingMs, s.online ? 1 : 0, s.isLocalSelf ? 1 : 0);
        }
    }
}

DWORD WINAPI NetThread(LPVOID)
{
    WSADATA wsa = {};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    DWORD lastPing = 0;
    bool ensureTried = false;
    bool bridgeBlocked = false;
    while (!g_stop) {
        PumpHostBeacon();
        std::string req;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (!g_reqQ.empty()) { req = g_reqQ.front(); g_reqQ.pop(); }
        }
        DWORD now = GetTickCount();
        if (req.empty() && now - lastPing < 1500) {
            bool activeHost = false;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                activeHost = g_hostBeaconActive;
            }
            WaitForSingleObject(g_wakeEv, activeHost ? 25 : 200);
            continue;
        }
        if (req == "REFRESH_ALL") {
            if (!bridgeBlocked) {
                if (!ensureTried) { ensureTried = true; EnsureBridgeStarted(); Sleep(250); }
                else EnsureBridgeStarted();
            }
            RunUnifiedRefresh();
            lastPing = GetTickCount();
            continue;
        }
        if (!req.empty() && !bridgeBlocked) {
            if (!ensureTried) { ensureTried = true; EnsureBridgeStarted(); Sleep(250); }
            else EnsureBridgeStarted();
        } else if (ensureTried && !bridgeBlocked && IsBridgeRunning()) {
            EnsureBridgeStarted();
        }
        const std::string sendStr = req.empty() ? "PING" : req;
        std::string resp;
        bool ok = SendBridgeCmd(sendStr, resp, req.empty() ? 200 : 3500);
        if (req.empty()) {
            lastPing = GetTickCount();
            if (ok) ApplyStatusResponse(resp);
            else {
                std::lock_guard<std::mutex> lk(g_mu);
                if (g_ui.bridgeOnline) { g_ui.bridgeOnline = false; g_ui.version++; }
            }
            continue;
        }
        if (resp.find("ERR reason=unauthorized") == 0) {
            // An older orphaned bridge process holds the UDP control port; stop respawning duplicates
            {
                std::lock_guard<std::mutex> lk(g_bridgeMu);
                if (g_bridgeProc) { CloseHandle(g_bridgeProc); g_bridgeProc = nullptr; }
            }
            ensureTried = true;
            bridgeBlocked = true;
        }
        if (!ok) {
            std::lock_guard<std::mutex> lk(g_mu);
            g_ui.busy = false;
            g_ui.bridgeOnline = false;
            g_ui.noteRu = L"Steam Bridge \x043D\x0435 \x043E\x0442\x0432\x0435\x0447\x0430\x0435\x0442 (LAN \x0432\x0441\x0451 \x0440\x0430\x0432\x043D\x043E \x0434\x043E\x0441\x0442\x0443\x043F\x0435\x043D)";
            g_ui.noteEn = L"Steam Bridge offline (Direct LAN still works)";
            g_ui.version++;
            Log("net: bridge cmd \"%s\" timed out", req.c_str());
            continue;
        }
        Log("net: bridge \"%s\" -> %.160s", req.c_str(), resp.c_str());
        ApplyStatusResponse(resp);
        if (req.rfind("JOIN ", 0) == 0) {
            std::string addr = ExtractField(resp, "addr");
            char expectedTunnel[64];
            _snprintf_s(expectedTunnel, _TRUNCATE, "127.0.0.1:%d", g_cfg.netTunnelPort);
            if (resp.rfind("OK ", 0) == 0 && addr == expectedTunnel) {
                NetSetTcpDriver(true);
                NativeUiNoteJoin();   // netui watches the connection: no answer -> cancelled
                std::string joinMode;
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    joinMode = g_joinModeTag;
                }
                GfxQueueClientTravel((addr + TeamUrlOption(joinMode)).c_str());
                std::lock_guard<std::mutex> lk(g_mu);
                g_ui.busy = false;
                g_ui.noteRu = L"\x041F\x043E\x0434\x043A\x043B\x044E\x0447\x0435\x043D\x0438\x0435 \x043A Steam-\x043B\x043E\x0431\x0431\x0438...";
                g_ui.noteEn = L"Connecting to Steam lobby...";
                g_ui.version++;
            } else {
                std::lock_guard<std::mutex> lk(g_mu);
                g_ui.busy = false;
                g_ui.noteRu = L"\x041D\x0435 \x0443\x0434\x0430\x043B\x043E\x0441\x044C \x0432\x043E\x0439\x0442\x0438 \x0432 \x043B\x043E\x0431\x0431\x0438";
                g_ui.noteEn = L"Failed to join Steam lobby";
                g_ui.version++;
            }
        } else if (req.rfind("HOST ", 0) == 0) {
            std::lock_guard<std::mutex> lk(g_mu);
            g_ui.busy = false;
            std::string lid = ExtractField(resp, "lobby");
            if (!lid.empty() && lid != "0") {
                g_ui.noteRu = L"Steam-\x043B\x043E\x0431\x0431\x0438 Spacewar \x0441\x043E\x0437\x0434\x0430\x043D\x043E: " + Utf8ToW(lid.c_str());
                g_ui.noteEn = L"Spacewar Steam lobby live: " + Utf8ToW(lid.c_str());
            } else {
                g_ui.noteRu = L"\x0421\x0435\x0440\x0432\x0435\x0440 \x0437\x0430\x043F\x0443\x0449\x0435\x043D (LAN UDP 7777)";
                g_ui.noteEn = L"Server started (LAN UDP 7777)";
            }
            g_ui.version++;
        } else if (req == "LIST") {
            std::lock_guard<std::mutex> lk(g_mu);
            g_ui.busy = false;
            wchar_t b[96];
            swprintf_s(b, L"\x041D\x0430\x0439\x0434\x0435\x043D\x043E \x043B\x043E\x0431\x0431\x0438: %d", (int)g_ui.lobbies.size());
            g_ui.noteRu = b;
            swprintf_s(b, L"Found lobbies: %d", (int)g_ui.lobbies.size());
            g_ui.noteEn = b;
            g_ui.version++;
        } else {
            std::lock_guard<std::mutex> lk(g_mu);
            g_ui.busy = false;
            g_ui.version++;
        }
    }
    if (g_beaconSock != INVALID_SOCKET) {
        closesocket(g_beaconSock);
        g_beaconSock = INVALID_SOCKET;
    }
    WSACleanup();
    return 0;
}

void SetConnectedServerAddr(const char* rawAddr)
{
    std::string resolved;
    if (rawAddr && *rawAddr) {
        std::string s = TrimStr(rawAddr);
        size_t colon = s.rfind(':');
        std::string host = (colon != std::string::npos) ? s.substr(0, colon) : s;
        in_addr direct = {};
        if (inet_pton(AF_INET, host.c_str(), &direct) == 1) {
            resolved = host;
        } else {
            addrinfo hints = {}, *res = nullptr;
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_DGRAM;
            if (getaddrinfo(host.c_str(), nullptr, &hints, &res) == 0 && res) {
                char ipStr[32] = "";
                inet_ntop(AF_INET, &((const sockaddr_in*)res->ai_addr)->sin_addr, ipStr, sizeof(ipStr));
                resolved = ipStr;
                freeaddrinfo(res);
            }
        }
    }
    std::lock_guard<std::mutex> lk(g_poseMu);
    g_connectedServerIp = resolved;
}

struct LanPosePeer {
    sockaddr_in addr = {};
    DWORD lastTick = 0;
    uint64_t boundSenderId = 0;
};

bool ValidateAndSanitizePosePkt(VrNetPosePkt& p)
{
    if (p.magic != kVrPoseMagic || p.version != 1) return false;
    for (int i = 0; i < 3; ++i) if (!isfinite(p.pawnLoc[i])) return false;
    if (!isfinite(p.bodyYawRad) || !isfinite(p.standEyeM) || !isfinite(p.crouchFrac)) return false;
    auto fixQuat = [](float q[4]) -> bool {
        for (int i = 0; i < 4; ++i) if (!isfinite(q[i])) return false;
        float n2 = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
        if (n2 < 0.01f || n2 > 4.0f) return false;
        float inv = 1.0f / sqrtf(n2);
        for (int i = 0; i < 4; ++i) q[i] *= inv;
        return true;
    };
    if (!fixQuat(p.headQ) || !fixQuat(p.handQ[0]) || !fixQuat(p.handQ[1])) return false;
    for (int s = 0; s < 2; ++s) {
        for (int i = 0; i < 3; ++i) {
            if (!isfinite(p.handFromHeadM[s][i])) return false;
            p.handFromHeadM[s][i] = std::min(std::max(p.handFromHeadM[s][i], -1.35f), 1.35f);
        }
    }
    p.standEyeM = std::min(std::max(p.standEyeM, 1.35f), 2.00f);
    p.crouchFrac = std::min(std::max(p.crouchFrac, 0.0f), 0.58f);
    p.bodyYawRad = remainderf(p.bodyYawRad, 6.2831853f);
    p.flags &= 0x7Fu;
    return true;
}

static bool ValidateAndSanitizeBossPkt(VrNetBossPkt& b)
{
    if (b.magic != kVrBossMagic || b.version != 1) return false;
    if (b.phase > kBossBruticusWin) return false;
    if (!isfinite(b.bossHp) || !isfinite(b.bossHpMax) || !isfinite(b.bossShield) || !isfinite(b.bossShieldMax)) return false;
    if (b.bossHp < 0.0f || b.bossHpMax < 0.0f || b.bossShield < 0.0f || b.bossShieldMax < 0.0f) return false;
    b.bossHpMax = std::min(std::max(b.bossHpMax, 1.0f), 100000.0f);
    b.bossHp = std::min(b.bossHp, b.bossHpMax * 2.0f);
    b.bossShieldMax = std::min(std::max(b.bossShieldMax, 0.0f), 50000.0f);
    b.bossShield = std::min(b.bossShield, std::max(b.bossShieldMax * 2.0f, 50000.0f));
    if (b.timeLeftSec > 3600) b.timeLeftSec = 3600;
    if (b.timeTotalSec > 3600) b.timeTotalSec = 3600;
    if (b.huntersAlive > 16) b.huntersAlive = 16;
    if (b.huntersTotal > 16) b.huntersTotal = 16;
    b.bossName[23] = 0;
    for (int i = 0; i < 23 && b.bossName[i]; ++i) {
        unsigned char c = (unsigned char)b.bossName[i];
        if (c < 0x20 || c >= 0x7F) b.bossName[i] = '?';
    }
    return true;
}

DWORD WINAPI NetPoseThread(LPVOID)
{
    WSADATA wsa = {};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET ps = INVALID_SOCKET;
    bool sockIsHost = false;
    std::unordered_map<uint64_t, LanPosePeer> lanPeers;
    DWORD lastSendTick = 0, lastPruneTick = 0;
    uint16_t txSeq = 0;

    auto reopenSocket = [&](bool asHost) {
        if (ps != INVALID_SOCKET) { closesocket(ps); ps = INVALID_SOCKET; }
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) return;
        BOOL reuse = TRUE;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
        u_long nb = 1;
        ioctlsocket(s, FIONBIO, &nb);
        sockaddr_in a = {};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = INADDR_ANY;
        a.sin_port = asHost ? htons((uint16_t)g_cfg.netPosePort) : 0;
        if (bind(s, (const sockaddr*)&a, sizeof(a)) != 0) {
            if (asHost) Log("net: pose UDP %d bind failed (err %d), using ephemeral", g_cfg.netPosePort, WSAGetLastError());
            a.sin_port = 0;
            bind(s, (const sockaddr*)&a, sizeof(a));
        } else if (asHost) {
            Log("net: host VR pose sync listening on UDP 0.0.0.0:%d", g_cfg.netPosePort);
        }
        ps = s;
        sockIsHost = asHost;
    };

    while (!g_stop) {
        bool hostActive = false, bridgeOnline = false;
        std::string role;
        uint64_t steamId = 0;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            hostActive = g_hostBeaconActive;
            bridgeOnline = g_ui.bridgeOnline;
            role = g_ui.role;
            steamId = g_ui.steamId;
        }
        if (ps == INVALID_SOCKET || sockIsHost != hostActive) reopenSocket(hostActive);

        uint64_t myId = steamId;
        std::string curSrvIp;
        {
            std::lock_guard<std::mutex> lk(g_poseMu);
            if (!myId) myId = g_myPoseSenderId;
            else g_myPoseSenderId = myId;
            curSrvIp = g_connectedServerIp;
        }
        DWORD now = GetTickCount();

        if (ps != INVALID_SOCKET) {
            for (int r = 0; r < 32; ++r) {
                char rbuf[512];
                sockaddr_in from = {}; int flen = sizeof(from);
                int got = recvfrom(ps, rbuf, sizeof(rbuf), 0, (sockaddr*)&from, &flen);
                if (got <= 0) break;

                const bool loopOk = (g_allowLoopbackUntil && (int)(g_allowLoopbackUntil - now) > 0);
                const bool fromBridge = (ntohl(from.sin_addr.s_addr) == INADDR_LOOPBACK &&
                                         ntohs(from.sin_port) == (uint16_t)g_cfg.netBridgePosePort);

                if (got == (int)sizeof(VrNetBossPkt) && *(const uint32_t*)rbuf == kVrBossMagic) {
                    if (hostActive && !loopOk) continue;   // Host never accepts boss state from clients
                    if (!hostActive && !fromBridge && !loopOk) {
                        in_addr srvIn = {};
                        if (curSrvIp.empty() || inet_pton(AF_INET, curSrvIp.c_str(), &srvIn) != 1 ||
                            from.sin_addr.s_addr != srvIn.s_addr || ntohs(from.sin_port) != (uint16_t)g_cfg.netPosePort) {
                            continue;
                        }
                    }
                    VrNetBossPkt bp = {};
                    memcpy(&bp, rbuf, sizeof(bp));
                    if (!ValidateAndSanitizeBossPkt(bp)) continue;
                    {
                        std::lock_guard<std::mutex> lk(g_poseMu);
                        g_netBossPkt = bp;
                        g_netBossTick = now;
                        g_netBossValid = (bp.phase != kBossOff);
                    }
                    if (bp.phase >= kBossWaiting && !EngineBruticusLoaded()) GfxQueueBruticusPreload(true);
                    continue;
                }

                if (got != (int)sizeof(VrNetPosePkt)) continue;
                VrNetPosePkt pkt;
                memcpy(&pkt, rbuf, sizeof(pkt));
                if (!ValidateAndSanitizePosePkt(pkt)) continue;

                if (pkt.senderId == myId && !loopOk) continue;
                if (!hostActive && !fromBridge && !loopOk) {
                    in_addr srvIn = {};
                    if (curSrvIp.empty() || inet_pton(AF_INET, curSrvIp.c_str(), &srvIn) != 1 ||
                        from.sin_addr.s_addr != srvIn.s_addr || ntohs(from.sin_port) != (uint16_t)g_cfg.netPosePort) {
                        continue;   // Client strictly rejects pose packets from non-server sources
                    }
                }
                const uint64_t pKey = ((uint64_t)from.sin_addr.s_addr << 16) | (uint64_t)from.sin_port;
                if (hostActive && !fromBridge && !(loopOk && pkt.senderId == myId)) {
                    auto pit = lanPeers.find(pKey);
                    if (pit == lanPeers.end()) {
                        if (lanPeers.size() >= 16) continue;
                        bool dupSender = false;
                        for (const auto& kv : lanPeers) if (kv.second.boundSenderId == pkt.senderId) { dupSender = true; break; }
                        if (dupSender) continue;
                        lanPeers.emplace(pKey, LanPosePeer{ from, now, pkt.senderId });
                    } else {
                        if (now - pit->second.lastTick < 15) continue;   // per-peer rate limit
                        if (pit->second.boundSenderId != pkt.senderId) continue;   // anti-spoof
                        pit->second.lastTick = now;
                    }
                }
                memcpy(rbuf, &pkt, sizeof(pkt));   // relay sanitized finite data only

                {
                    std::lock_guard<std::mutex> lk(g_poseMu);
                    auto it = g_remotePoses.find(pkt.senderId);
                    if (it == g_remotePoses.end() && g_remotePoses.size() >= 16) continue;
                    auto& ent = g_remotePoses[pkt.senderId];
                    if (ent.currTick == 0) {
                        ent.prev = pkt;
                        ent.prevTick = now;
                    } else {
                        ent.prev = ent.curr;
                        ent.prevTick = ent.currTick;
                    }
                    ent.curr = pkt;
                    ent.currTick = now;
                    ++g_poseRxCount;
                    InterlockedExchange(&g_remotePoseCount, (long)g_remotePoses.size());
                }

                if (loopOk) {
                    static DWORD lastLoopLog = 0;
                    if (now - lastLoopLog > 400) {
                        lastLoopLog = now;
                        Log("net: iktest loopback RX ok (seq=%u, standEyeM=%.2f, crouch=%.2f)",
                            pkt.seq, pkt.standEyeM, pkt.crouchFrac);
                    }
                }

                if (hostActive && !(loopOk && pkt.senderId == myId)) {
                    for (const auto& kv : lanPeers) {
                        if (!fromBridge && kv.first == pKey) continue;
                        sendto(ps, rbuf, got, 0, (const sockaddr*)&kv.second.addr, sizeof(kv.second.addr));
                    }
                    if (!fromBridge && bridgeOnline && role == "HOST") {
                        sockaddr_in bdst = {};
                        bdst.sin_family = AF_INET;
                        bdst.sin_port = htons((uint16_t)g_cfg.netBridgePosePort);
                        inet_pton(AF_INET, "127.0.0.1", &bdst.sin_addr);
                        sendto(ps, rbuf, got, 0, (const sockaddr*)&bdst, sizeof(bdst));
                    }
                }
            }

            if (now - lastSendTick >= 40) {
                static DWORD lastBossSendTick = 0;
                lastSendTick = now;
                VrNetPosePkt sendPkt;
                bool doSend = false;
                VrNetBossPkt sendBoss = {};
                bool doSendBoss = false;
                std::string srvIp;
                {
                    std::lock_guard<std::mutex> lk(g_poseMu);
                    if (g_localPoseFresh && (now - g_localPoseTick) < 250) {
                        sendPkt = g_localPose;
                        doSend = true;
                    }
                    if (hostActive && g_localBossValid && (now - g_localBossTick) < 1200 && (now - lastBossSendTick) >= 150) {
                        sendBoss = g_localBossPkt;
                        doSendBoss = true;
                    }
                    srvIp = g_connectedServerIp;
                }
                if (doSendBoss) {
                    lastBossSendTick = now;
                    if (bridgeOnline && role == "HOST") {
                        sockaddr_in bdst = {};
                        bdst.sin_family = AF_INET;
                        bdst.sin_port = htons((uint16_t)g_cfg.netBridgePosePort);
                        inet_pton(AF_INET, "127.0.0.1", &bdst.sin_addr);
                        sendto(ps, (const char*)&sendBoss, sizeof(sendBoss), 0, (const sockaddr*)&bdst, sizeof(bdst));
                    }
                    for (const auto& kv : lanPeers) {
                        sendto(ps, (const char*)&sendBoss, sizeof(sendBoss), 0, (const sockaddr*)&kv.second.addr, sizeof(kv.second.addr));
                    }
                }
                if (doSend) {
                    sendPkt.magic = kVrPoseMagic;
                    sendPkt.version = 1;
                    sendPkt.seq = ++txSeq;
                    sendPkt.senderId = myId;
                    bool sentAny = false;
                    if (bridgeOnline && !role.empty() && role != "IDLE") {
                        sockaddr_in bdst = {};
                        bdst.sin_family = AF_INET;
                        bdst.sin_port = htons((uint16_t)g_cfg.netBridgePosePort);
                        inet_pton(AF_INET, "127.0.0.1", &bdst.sin_addr);
                        sendto(ps, (const char*)&sendPkt, sizeof(sendPkt), 0, (const sockaddr*)&bdst, sizeof(bdst));
                        sentAny = true;
                    }
                    if (hostActive) {
                        for (const auto& kv : lanPeers) {
                            sendto(ps, (const char*)&sendPkt, sizeof(sendPkt), 0, (const sockaddr*)&kv.second.addr, sizeof(kv.second.addr));
                            sentAny = true;
                        }
                    } else if (!srvIp.empty()) {
                        in_addr ip = {};
                        if (inet_pton(AF_INET, srvIp.c_str(), &ip) == 1) {
                            sockaddr_in dst = {};
                            dst.sin_family = AF_INET;
                            dst.sin_port = htons((uint16_t)g_cfg.netPosePort);
                            dst.sin_addr = ip;
                            sendto(ps, (const char*)&sendPkt, sizeof(sendPkt), 0, (const sockaddr*)&dst, sizeof(dst));
                            sentAny = true;
                        }
                    }
                    if (sentAny) {
                        std::lock_guard<std::mutex> lk(g_poseMu);
                        ++g_poseTxCount;
                    }
                }
            }
        }

        if (now - lastPruneTick >= 500) {
            lastPruneTick = now;
            for (auto it = lanPeers.begin(); it != lanPeers.end();) {
                if (now - it->second.lastTick > 10000) it = lanPeers.erase(it);
                else ++it;
            }
            std::lock_guard<std::mutex> lk(g_poseMu);
            for (auto it = g_remotePoses.begin(); it != g_remotePoses.end();) {
                if (now - it->second.currTick > 2500) it = g_remotePoses.erase(it);
                else ++it;
            }
            InterlockedExchange(&g_remotePoseCount, (long)g_remotePoses.size());
        }
        Sleep(10);
    }

    if (ps != INVALID_SOCKET) closesocket(ps);
    WSACleanup();
    return 0;
}

}  // namespace

// netui: the pause menu's server info (a client): the server we joined, "" if not known (a Steam P2P join)
std::string NetConnectedServerIp()
{
    std::lock_guard<std::mutex> lk(g_poseMu);
    return g_connectedServerIp;
}

// netui.cpp: the original UObject::ProcessEvent (a handled binding call that still wants the game's own behaviour)
void NetCallOrigProcessEvent(void* obj, void* func, void* parms, void* result)
{
    if (g_origProcessEvent) g_origProcessEvent(obj, func, parms, result);
}

void NetFormatFuncParms(uintptr_t func, uintptr_t parms, bool outs, char* out, int cap)
{
    FormatFuncParms(func, parms, outs, out, cap);
}

bool NetSetTcpDriver(bool enable)
{
    uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
    if (!base) return false;
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != kExpectedTimestamp) {
        Log("net: unknown TFOC.exe timestamp %u - TcpNetDriver patch skipped", nt->FileHeader.TimeDateStamp);
        return false;
    }
    uint8_t* p1 = base + kRvaPushListen;
    uint8_t* p2 = base + kRvaPushPending;
    uint8_t* pCharLoad = base + kRvaCharLoadJne;
    uint32_t origVa = (uint32_t)(uintptr_t)(base + kRvaOrigNetDevStr);
    uint32_t tcpVa  = (uint32_t)(uintptr_t)kTcpNetDriverW;
    uint32_t wantVa = enable ? tcpVa : origVa;
    uint8_t  wantCharJmp = enable ? 0xEBu : 0x75u;

    if (p1[-1] != 0x68 || p2[-1] != 0x68) {
        Log("net: unexpected opcode before NetworkDevice push (%02X, %02X)", p1[-1], p2[-1]);
        return false;
    }
    uint32_t cur1 = *(uint32_t*)p1;
    uint32_t cur2 = *(uint32_t*)p2;
    if ((cur1 != origVa && cur1 != tcpVa) || (cur2 != origVa && cur2 != tcpVa)) {
        Log("net: unexpected NetworkDevice operands %08X / %08X (expected %08X)", cur1, cur2, origVa);
        return false;
    }
    if (pCharLoad[1] != 0x1D || (pCharLoad[0] != 0x75 && pCharLoad[0] != 0xEB)) {
        Log("net: unexpected CharLoad bytes %02X %02X at RVA 0x%X", pCharLoad[0], pCharLoad[1], kRvaCharLoadJne);
        return false;
    }
    if (cur1 == wantVa && cur2 == wantVa && pCharLoad[0] == wantCharJmp) {
        g_tcpPatched = enable;
        return true;
    }
    for (uint8_t* p : { p1, p2 }) {
        DWORD old = 0;
        if (!VirtualProtect(p, 4, PAGE_EXECUTE_READWRITE, &old)) return false;
        *(uint32_t*)p = wantVa;
        VirtualProtect(p, 4, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, 4);
    }
    {
        DWORD old = 0;
        if (!VirtualProtect(pCharLoad, 2, PAGE_EXECUTE_READWRITE, &old)) return false;
        pCharLoad[0] = wantCharJmp;
        VirtualProtect(pCharLoad, 2, old, &old);
        FlushInstructionCache(GetCurrentProcess(), pCharLoad, 2);
    }
    g_tcpPatched = enable;
    if (enable) EngineDisableNetDownloads();
    Log("net: NetworkDevice switched to %s (Listen+Pending+CharLoad patched)", enable ? "IpDrv.TcpNetDriver (UDP 7777)" : "engine-ini Demonware/Warehouse");
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_ui.tcpDriver = enable;
        g_ui.version++;
    }
    return true;
}

void NetStart()
{
    InstallOnlineDisconnectHook();
    // UObject::ProcessEvent stays hooked: the game's own menus call into UnrealScript through it, and netui.cpp
    // answers a few of those calls (Multiplayer / Escalation, the lobby) with our netplay
    InstallNetTraceHooks();
    NativeUiStart();
    if (g_cfg.netUseTcpDriver) NetSetTcpDriver(true);
    g_hostInstanceId = GetCurrentProcessId() ^ GetTickCount();
    if (!g_hostInstanceId) g_hostInstanceId = 1;
    {
        uint64_t rnd = ((uint64_t)GetCurrentProcessId() << 32) ^ (uint64_t)GetTickCount();
        LARGE_INTEGER qp = {};
        QueryPerformanceCounter(&qp);
        rnd ^= (uint64_t)qp.QuadPart;
        HMODULE adv = LoadLibraryW(L"advapi32.dll");
        if (adv) {
            typedef BOOLEAN(WINAPI* RtlGenRandFn)(PVOID, ULONG);
            auto gen = (RtlGenRandFn)GetProcAddress(adv, "SystemFunction036");
            if (gen) gen(&rnd, sizeof(rnd));
            FreeLibrary(adv);
        }
        char tbuf[32];
        _snprintf_s(tbuf, _TRUNCATE, "%016llx", (unsigned long long)rnd);
        g_bridgeToken = tbuf;
    }
    {
        std::lock_guard<std::mutex> lk(g_poseMu);
        g_myPoseSenderId = ((uint64_t)GetCurrentProcessId() << 32) | (uint64_t)(GetTickCount() ^ 0xA519B3C7u);
        if (!g_myPoseSenderId) g_myPoseSenderId = 1;
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_ui.appId = (uint32_t)g_cfg.netSteamAppId;
        g_ui.tcpDriver = g_tcpPatched;
        g_ui.role = "IDLE";
    }
    if (!g_wakeEv) g_wakeEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_thread) g_thread = CreateThread(nullptr, 0, NetThread, nullptr, 0, nullptr);
    if (!g_poseThread) g_poseThread = CreateThread(nullptr, 0, NetPoseThread, nullptr, 0, nullptr);
}

void NetShutdown()
{
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_hostBeaconActive = false;
    }
    SetConnectedServerAddr("");
    g_stop = true;
    if (g_wakeEv) SetEvent(g_wakeEv);
    bool threadStopped = true;
    if (g_thread) {
        threadStopped = (WaitForSingleObject(g_thread, 1500) == WAIT_OBJECT_0);
        if (threadStopped) CloseHandle(g_thread);
        g_thread = nullptr;
    }
    if (g_poseThread) {
        if (WaitForSingleObject(g_poseThread, 1500) == WAIT_OBJECT_0) CloseHandle(g_poseThread);
        g_poseThread = nullptr;
    }
    HANDLE bp = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_bridgeMu);
        bp = g_bridgeProc;
        g_bridgeProc = nullptr;
    }
    if (bp) {
        std::string resp;
        SendBridgeCmd("QUIT", resp, 150);
        if (WaitForSingleObject(bp, 600) == WAIT_TIMEOUT) TerminateProcess(bp, 0);
        CloseHandle(bp);
    }
    if (g_wakeEv && threadStopped) { CloseHandle(g_wakeEv); g_wakeEv = nullptr; }
}

NetUiState NetGetUiState()
{
    int gm = LiveGameNetMode();
    std::lock_guard<std::mutex> lk(g_mu);
    NetUiState st = g_ui;
    st.tcpDriver = g_tcpPatched;
    st.gameNetMode = gm;
    return st;
}

uint32_t NetUiVersion()
{
    std::lock_guard<std::mutex> lk(g_mu);
    return g_ui.version;
}

void NetUiStepMode(int dir)
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_ui.selMode = (g_ui.selMode + kModeCount + (dir >= 0 ? 1 : -1)) % kModeCount;
    g_ui.selMap = 0;
    g_ui.version++;
}

void NetUiStepMap(int dir)
{
    std::lock_guard<std::mutex> lk(g_mu);
    int cnt = 0;
    MapListForMode(g_ui.selMode, cnt);
    g_ui.selMap = (g_ui.selMap + cnt + (dir >= 0 ? 1 : -1)) % cnt;
    g_ui.version++;
}

// netui.cpp (the game's own lobby screens): pick a mode / map directly (map < 0: keep the current one if it fits)
void NetUiSelect(int mode, int map)
{
    std::lock_guard<std::mutex> lk(g_mu);
    const int m = std::max(0, std::min(mode, kModeCount - 1));
    int cnt = 0;
    MapListForMode(m, cnt);
    if (map < 0) map = (m == g_ui.selMode) ? g_ui.selMap : 0;
    g_ui.selMode = m;
    g_ui.selMap = std::max(0, std::min(map, cnt - 1));
    g_ui.version++;
}

int NetUiModeByTag(const char* tag)   // "TDM" -> 2 ... ("SV": the co-op Escalation), -1 unknown
{
    for (int i = 0; tag && i < kModeCount; i++)
        if (!_stricmp(kModes[i].tag, tag)) return i;
    return -1;
}

int NetUiMapCount(int mode)
{
    int cnt = 0;
    MapListForMode(mode, cnt);
    return cnt;
}

void NetUiHost()
{
    int mode = 0, map = 0;
    std::string url;
    {
        // Already the listen server of a live match: "Host" with a new map/mode switches in place (ServerTravel,
        // the clients follow) instead of a ClientTravel restart that drops everyone (headset 2026-11-27).
        int sm = 0;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            sm = std::max(0, std::min(g_ui.selMode, kModeCount - 1));
        }
        if (kModes[sm].listen && InListenMpMap()) {
            Log("net: Host while already hosting a listen match - applying the new mode/map in place");
            NetUiUpdateServer();
            return;
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        mode = std::max(0, std::min(g_ui.selMode, kModeCount - 1));
        map = g_ui.selMap;
        url = BuildTravelUrl(mode, map);
        g_ui.busy = true;
        g_ui.noteRu = L"\x0417\x0430\x043F\x0443\x0441\x043A \x043A\x0430\x0440\x0442\x044B...";
        g_ui.noteEn = L"Launching map...";
        g_ui.version++;
    }
    const ModeDef& md = kModes[mode];
    int cnt = 0;
    const MapDef* maps = MapListForMode(mode, cnt);
    int mi = std::max(0, std::min(map, cnt - 1));
    if (g_netTraceAuto) {
        g_netTraceCount = 0;
        g_netTraceUntil = GetTickCount() + 12000;
        g_netTraceActive = true;
    }
    if (md.listen) NetSetTcpDriver(true);
    if (md.listen) SetConnectedServerAddr("");
    if (!strcmp(md.tag, "BRUT")) {
        GfxQueueBruticusPreload(true);
        BossModeSetHostActive(true, 360);
    } else {
        BossModeSetHostActive(false, 0);
        NetClearBossState();
    }
    Log("net: hosting \"%s\"", url.c_str());
    GfxQueueClientTravel(url.c_str());
    if (md.listen) {
        const NetHostOptions o = HostOptions();
        const int maxP = EffectiveMaxPlayers(mode, o);
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_hostBeaconActive = true;
            g_hostModeTag = md.tag;
            g_hostMapPkg = maps[mi].pkg;
            g_hostMaxPlayers = maxP;
            g_hostAccess = o.access;
            g_hostTravelUrl = url;
            g_hostPlayers = 0;
            if (o.access >= 1) {   // no Steam lobby: the bridge gets no HOST (and its answer won't clear busy)
                g_ui.busy = false;
                g_ui.noteRu = o.access >= 2 ? L"\u0421\u0435\u0440\u0432\u0435\u0440 \u0437\u0430\u043F\u0443\u0449\u0435\u043D: \u0442\u043E\u043B\u044C\u043A\u043E \u043F\u043E IP"
                                            : L"\u0421\u0435\u0440\u0432\u0435\u0440 \u0437\u0430\u043F\u0443\u0449\u0435\u043D: LAN \u0438 IP, \u0431\u0435\u0437 Steam";
                g_ui.noteEn = o.access >= 2 ? L"Server started: IP only" : L"Server started: LAN and IP, no Steam";
                g_ui.version++;
            }
        }
        Log("net: host settings: max players %d, access %d, time limit %d, points %d", maxP, o.access, o.timeLimit,
            o.pointsToWin);
        if (o.access < 1) {
            char cmd[192];
            _snprintf_s(cmd, _TRUNCATE, "HOST %s %s %d", md.tag, maps[mi].pkg, maxP);
            QueueBridgeReq(cmd);
        }
    } else {
        std::lock_guard<std::mutex> lk(g_mu);
        g_hostBeaconActive = false;
        g_hostTravelUrl.clear();
        g_ui.busy = false;
        g_ui.noteRu = L"\x0417\x0430\x043F\x0443\x0449\x0435\x043D\x0430 \x0441\x043E\x043B\x043E-\x042D\x0441\x043A\x0430\x043B\x0430\x0446\x0438\x044F";
        g_ui.noteEn = L"Solo Escalation started";
        g_ui.version++;
    }
}

bool NetIsHostingServer()
{
    int gm = LiveGameNetMode();
    std::lock_guard<std::mutex> lk(g_mu);
    return g_hostBeaconActive || g_ui.role == "HOST" || gm == 2;
}

std::string NetGetCurrentHostUrl()
{
    std::lock_guard<std::mutex> lk(g_mu);
    return g_hostTravelUrl;
}

void NetUiUpdateServer()
{
    int mode = 0, map = 0;
    bool inListenWorld = InListenMpMap();
    bool hasLobby = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        mode = std::max(0, std::min(g_ui.selMode, kModeCount - 1));
        map = g_ui.selMap;
        hasLobby = (g_ui.role == "HOST" && g_ui.lobbyId != 0);
    }
    if (!kModes[mode].listen) {
        NetUiHost();
        return;
    }
    const ModeDef& md = kModes[mode];
    int cnt = 0;
    const MapDef* maps = MapListForMode(mode, cnt);
    int mi = std::max(0, std::min(map, cnt - 1));
    std::string url = BuildTravelUrl(mode, map);
    NetSetTcpDriver(true);
    SetConnectedServerAddr("");
    if (!strcmp(md.tag, "BRUT")) {
        GfxQueueBruticusPreload(true);
        BossModeSetHostActive(true, 360);
    } else {
        BossModeSetHostActive(false, 0);
        NetClearBossState();
    }
    const NetHostOptions o = HostOptions();
    const int maxP = EffectiveMaxPlayers(mode, o);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_hostBeaconActive = true;
        g_hostModeTag = md.tag;
        g_hostMapPkg = maps[mi].pkg;
        g_hostMaxPlayers = maxP;
        g_hostAccess = o.access;
        g_hostTravelUrl = url;
        g_ui.busy = o.access < 1;
        g_ui.noteRu = L"\x041E\x0431\x043D\x043E\x0432\x043B\x0435\x043D\x0438\x0435 \x0441\x0435\x0440\x0432\x0435\x0440\x0430: " +
                      std::wstring(md.ru) + L" \x00B7 " + maps[mi].ru;
        g_ui.noteEn = L"Updating server: " + std::wstring(md.en) + L" \x00B7 " + maps[mi].en;
        g_ui.version++;
    }
    Log("net: host settings: max players %d, access %d, time limit %d, points %d", maxP, o.access, o.timeLimit,
        o.pointsToWin);
    if (o.access < 1) {
        char cmd[192];
        _snprintf_s(cmd, _TRUNCATE, "%s %s %s %d", hasLobby ? "UPDATE" : "HOST", md.tag, maps[mi].pkg, maxP);
        QueueBridgeReq(cmd);
    } else if (hasLobby) {
        Log("net: access %d: the Steam lobby is left (LAN / IP only)", o.access);
        QueueBridgeReq("LEAVE");
    }
    if (inListenWorld) {
        Log("net: ServerTravel \"%s\" (in-place %s)", url.c_str(), hasLobby ? "UPDATE" : "HOST");
        GfxQueueServerTravel(url.c_str());
    } else {
        Log("net: hosting update ClientTravel \"%s\"", url.c_str());
        GfxQueueClientTravel(url.c_str());
    }
}

void NetUiRefreshServers()
{
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_ui.busy = true;
        g_ui.noteRu = L"\x041F\x043E\x0438\x0441\x043A \x0441\x0435\x0440\x0432\x0435\x0440\x043E\x0432 (Steam / LAN / IP)...";
        g_ui.noteEn = L"Scanning servers (Steam / LAN / IP)...";
        g_ui.version++;
    }
    QueueBridgeReq("REFRESH_ALL");
}

static void NetUiRefreshLobbies()
{
    NetUiRefreshServers();
}

void NetUiSetServerFilter(int filter)
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_ui.serverFilter = std::max(0, std::min(filter, 3));
    g_ui.version++;
}

static bool ConnectServerEntry(const NetServerEntry& srv)
{
    if (srv.source == kSrvSteam) {
        if (srv.isLocalSelf) {
            std::lock_guard<std::mutex> lk(g_mu);
            g_ui.noteRu = L"\x0412\x044B \x0443\x0436\x0435 \x0445\x043E\x0441\x0442 \x044D\x0442\x043E\x0433\x043E Steam-\x043B\x043E\x0431\x0431\x0438";
            g_ui.noteEn = L"You are already hosting this Steam lobby";
            g_ui.version++;
            return false;
        }
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_hostBeaconActive = false;
            g_hostTravelUrl.clear();
            g_joinModeTag = srv.mode;
            g_ui.busy = true;
            g_ui.noteRu = L"\x0412\x0445\x043E\x0434 \x0432 Steam-\x043B\x043E\x0431\x0431\x0438: " + Utf8ToW(srv.name.c_str());
            g_ui.noteEn = L"Joining Steam lobby: " + Utf8ToW(srv.name.c_str());
            g_ui.version++;
        }
        uint64_t lid = srv.lobbyId;
        BossModeSetHostActive(false, 0);
        NetClearBossState();
        NetSetTcpDriver(true);
        SetConnectedServerAddr("");
        if (!_stricmp(srv.mode.c_str(), "BRUT")) GfxQueueBruticusPreload(true);
        char cmd[64];
        _snprintf_s(cmd, _TRUNCATE, "JOIN %llu", (unsigned long long)lid);
        QueueBridgeReq(cmd);
        Log("net: connecting Steam server id=%s lobby=%llu name=\"%s\"", srv.id.c_str(), (unsigned long long)lid, srv.name.c_str());
        return true;
    }
    std::string host, addr;
    int port = 7777;
    if (!NormalizeServerAddr(srv.address, g_cfg.netGamePort, host, port, addr)) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_ui.noteRu = L"\x041D\x0435\x043A\x043E\x0440\x0440\x0435\x043A\x0442\x043D\x044B\x0439 \x0430\x0434\x0440\x0435\x0441 \x0441\x0435\x0440\x0432\x0435\x0440\x0430";
        g_ui.noteEn = L"Rejected unsafe or invalid server address";
        g_ui.version++;
        Log("net: security: blocked connect to invalid addr \"%s\"", srv.address.c_str());
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_hostBeaconActive = false;
        g_hostTravelUrl.clear();
        g_ui.noteRu = L"\x041F\x043E\x0434\x043A\x043B\x044E\x0447\x0435\x043D\x0438\x0435: " + Utf8ToW(srv.name.c_str()) + L" (" + Utf8ToW(addr.c_str()) + L")";
        g_ui.noteEn = L"Connecting: " + Utf8ToW(srv.name.c_str()) + L" (" + Utf8ToW(addr.c_str()) + L")";
        g_ui.version++;
    }
    BossModeSetHostActive(false, 0);
    NetClearBossState();
    NetSetTcpDriver(true);
    SetConnectedServerAddr(addr.c_str());
    if (!_stricmp(srv.mode.c_str(), "BRUT")) GfxQueueBruticusPreload(true);
    NativeUiNoteJoin();   // netui watches the connection: no answer -> cancelled
    const std::string url = addr + TeamUrlOption(srv.mode);
    GfxQueueClientTravel(url.c_str());
    Log("net: connecting server id=%s url=%s name=\"%s\"", srv.id.c_str(), url.c_str(), srv.name.c_str());
    return true;
}

bool NetUiConnectServer(const std::string& serverId)
{
    NetServerEntry match;
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (const auto& s : g_ui.servers) {
            if (s.id == serverId) { match = s; found = true; break; }
        }
    }
    return found && ConnectServerEntry(match);
}

static bool NetUiConnectServerFiltered(int filteredIdx)
{
    NetServerEntry match;
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        int k = 0;
        for (const auto& s : g_ui.servers) {
            if (g_ui.serverFilter == 1 && s.source != kSrvSteam) continue;
            if (g_ui.serverFilter == 2 && s.source != kSrvLan) continue;
            if (g_ui.serverFilter == 3 && s.source != kSrvSaved) continue;
            if (k == filteredIdx) { match = s; found = true; break; }
            ++k;
        }
    }
    return found && ConnectServerEntry(match);
}

static bool NetUiAddSavedServer(const std::string& rawAddr, const std::string& rawName)
{
    std::string host, addr;
    int port = 7777;
    if (!NormalizeServerAddr(rawAddr, g_cfg.netGamePort, host, port, addr)) return false;
    EnsureSavedServersFile();
    auto existing = LoadSavedServers();
    for (const auto& e : existing) {
        if (_stricmp(e.addr.c_str(), addr.c_str()) == 0) {
            Log("net: saved server %s already exists", addr.c_str());
            NetUiRefreshServers();
            return true;
        }
    }
    std::string nm = SanitizeQuotes(rawName, 48);
    if (nm.empty()) nm = addr;
    FILE* f = _wfopen(SavedServersPath().c_str(), L"ab");
    if (!f) return false;
    fprintf(f, "%s | %s\r\n", nm.c_str(), addr.c_str());
    fclose(f);
    Log("net: added saved server \"%s | %s\"", nm.c_str(), addr.c_str());
    NetUiRefreshServers();
    return true;
}

void NetUiInvite()
{
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_ui.lobbyId) {
            g_ui.noteRu = L"\x0421\x043D\x0430\x0447\x0430\x043B\x0430 \x0441\x043E\x0437\x0434\x0430\x0439\x0442\x0435 \x043B\x043E\x0431\x0431\x0438";
            g_ui.noteEn = L"Create a Steam lobby first";
            g_ui.version++;
            return;
        }
        g_ui.noteRu = L"\x041E\x0442\x043A\x0440\x044B\x0442\x0438\x0435 \x043E\x0432\x0435\x0440\x043B\x0435\x044F \x043F\x0440\x0438\x0433\x043B\x0430\x0448\x0435\x043D\x0438\x0439 Steam...";
        g_ui.noteEn = L"Opening Steam invite overlay...";
        g_ui.version++;
    }
    QueueBridgeReq("INVITE");
}

void NetUiDirectJoin()
{
    std::string host, addr;
    int port = 7777;
    const char* raw = g_cfg.netDirectAddr[0] ? g_cfg.netDirectAddr : "127.0.0.1:7777";
    if (!NormalizeServerAddr(raw, g_cfg.netGamePort, host, port, addr)) {
        Log("net: security: blocked invalid NetDirectAddr \"%s\"", raw);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_hostBeaconActive = false;
        g_hostTravelUrl.clear();
        g_ui.noteRu = L"\x041F\x0440\x044F\x043C\x043E\x0435 \x043F\x043E\x0434\x043A\x043B\x044E\x0447\x0435\x043D\x0438\x0435: " + Utf8ToW(addr.c_str());
        g_ui.noteEn = L"Direct connect: " + Utf8ToW(addr.c_str());
        g_ui.version++;
    }
    BossModeSetHostActive(false, 0);
    NetClearBossState();
    NetSetTcpDriver(true);
    SetConnectedServerAddr(addr.c_str());
    NativeUiNoteJoin();   // netui watches the connection: no answer -> cancelled
    GfxQueueClientTravel(addr.c_str());
}

// netui's join watch: the server didn't answer, the engine's pending connection was cancelled
void NetJoinFailed()
{
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_ui.busy = false;
        g_ui.noteRu = L"\x0421\x0435\x0440\x0432\x0435\x0440 \x043D\x0435 \x043E\x0442\x0432\x0435\x0447\x0430\x0435\x0442: \x043F\x043E\x0434\x043A\x043B\x044E\x0447\x0435\x043D\x0438\x0435 \x043E\x0442\x043C\x0435\x043D\x0435\x043D\x043E";
        g_ui.noteEn = L"No answer from the server: connection cancelled";
        g_ui.version++;
    }
    SetConnectedServerAddr("");
}

void NetUiLeave()
{
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_hostBeaconActive = false;
        g_hostTravelUrl.clear();
        g_ui.noteRu = L"\x0412\x044B\x0445\x043E\x0434 \x0432 \x0433\x043B\x0430\x0432\x043D\x043E\x0435 \x043C\x0435\x043D\x044E...";
        g_ui.noteEn = L"Returning to Main Menu...";
        g_ui.version++;
    }
    SetConnectedServerAddr("");
    BossModeSetHostActive(false, 0);
    NetClearBossState();
    QueueBridgeReq("LEAVE");
    GfxQueueClientTravel("UI_FrontEnd_m");
}

std::wstring NetModeLabel(int modeIdx, bool en)
{
    int m = std::max(0, std::min(modeIdx, kModeCount - 1));
    return en ? kModes[m].en : kModes[m].ru;
}

std::wstring NetMapLabel(int modeIdx, int mapIdx, bool en)
{
    int cnt = 0;
    const MapDef* maps = MapListForMode(modeIdx, cnt);
    int mi = std::max(0, std::min(mapIdx, cnt - 1));
    return en ? maps[mi].en : maps[mi].ru;
}

std::string NetMapPackage(int modeIdx, int mapIdx)
{
    int cnt = 0;
    const MapDef* maps = MapListForMode(modeIdx, cnt);
    return maps[std::max(0, std::min(mapIdx, cnt - 1))].pkg;
}

std::string NetModeTag(int modeIdx)
{
    return kModes[std::max(0, std::min(modeIdx, kModeCount - 1))].tag;
}

bool NetModeHasTeams(const std::string& modeTag) { return IsTeamModeTag(modeTag); }
void NetSetTeamPref(int team) { g_teamPref = team == 0 || team == 1 ? team : -1; }
int NetTeamPref() { return g_teamPref; }

void NetSetHostOptions(const NetHostOptions& o)
{
    {
        std::lock_guard<std::mutex> lk(g_optMu);
        g_hostOpt = o;
        g_hostOpt.access = std::max(0, std::min(o.access, 2));
    }
    std::lock_guard<std::mutex> lk(g_mu);
    g_ui.version++;
}

NetHostOptions NetGetHostOptions() { return HostOptions(); }
int NetModeMaxPlayers(int modeIdx) { return kModes[std::max(0, std::min(modeIdx, kModeCount - 1))].maxPlayers; }
bool NetModeIsEsc(int modeIdx) { return kModes[std::max(0, std::min(modeIdx, kModeCount - 1))].isEsc; }
bool NetModeIsListen(int modeIdx) { return kModes[std::max(0, std::min(modeIdx, kModeCount - 1))].listen; }

NetHostInfo NetGetHostInfo()
{
    NetHostInfo h;
    h.active = NetIsHostingServer();
    std::lock_guard<std::mutex> lk(g_mu);
    h.modeTag = g_hostModeTag;
    h.mapPkg = g_hostMapPkg;
    h.maxPlayers = g_hostMaxPlayers;
    h.access = g_hostAccess;
    h.gamePort = g_cfg.netGamePort;
    h.queryPort = g_cfg.netQueryPort;
    h.steamLobby = g_ui.role == "HOST" && g_ui.lobbyId != 0;
    h.lobbyId = g_ui.lobbyId;
    return h;
}

void NetSetHostPlayerCount(int n) { g_hostPlayers = std::max(0, n); }

// netui's server control (the pause menu): max players / access changed on the running listen server. The LAN beacon
// answers with them at once; the Steam lobby gets its new size (UPDATE), is made (HOST) or left (LEAVE). No travel.
void NetApplyLiveHostOptions()
{
    const NetHostOptions o = HostOptions();
    std::string tag, pkg;
    int maxP = 0;
    bool hasLobby = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_hostBeaconActive) return;
        int mode = -1;
        for (int i = 0; i < kModeCount && mode < 0; i++)
            if (!_stricmp(kModes[i].tag, g_hostModeTag.c_str())) mode = i;
        if (mode < 0) return;
        maxP = EffectiveMaxPlayers(mode, o);
        g_hostMaxPlayers = maxP;
        g_hostAccess = o.access;
        tag = g_hostModeTag;
        pkg = g_hostMapPkg;
        hasLobby = g_ui.role == "HOST" && g_ui.lobbyId != 0;
        g_ui.version++;
    }
    Log("net: live host settings: max players %d, access %d (%s)", maxP, o.access, hasLobby ? "Steam lobby" : "no Steam lobby");
    if (o.access < 1) {
        char cmd[192];
        _snprintf_s(cmd, _TRUNCATE, "%s %s %s %d", hasLobby ? "UPDATE" : "HOST", tag.c_str(), pkg.c_str(), maxP);
        QueueBridgeReq(cmd);
    } else if (hasLobby) {
        QueueBridgeReq("LEAVE");
    }
}

std::wstring NetFormatServerModeMap(const std::string& modeTag, const std::string& mapPkg, const std::string& fallbackAddr, bool en)
{
    std::wstring mLabel;
    if (!modeTag.empty()) {
        if (!_stricmp(modeTag.c_str(), "SV")) mLabel = en ? L"Escalation" : L"\x042D\x0441\x043A\x0430\x043B\x0430\x0446\x0438\x044F";
        else if (!_stricmp(modeTag.c_str(), "BRUT")) mLabel = en ? L"Bruticus 1v4" : L"\x0411\x0440\x0443\x0442\x0438\x043A\x0443\x0441 1v4";
        else mLabel = Utf8ToW(modeTag.c_str());
    }
    std::wstring mapLabel;
    if (!mapPkg.empty()) {
        for (int i = 0; i < kEscMapCount; ++i) {
            if (!_stricmp(mapPkg.c_str(), kEscMaps[i].pkg)) { mapLabel = en ? kEscMaps[i].en : kEscMaps[i].ru; break; }
        }
        if (mapLabel.empty()) {
            for (int i = 0; i < kMpMapCount; ++i) {
                if (!_stricmp(mapPkg.c_str(), kMpMaps[i].pkg)) { mapLabel = en ? kMpMaps[i].en : kMpMaps[i].ru; break; }
            }
        }
        if (mapLabel.empty()) mapLabel = Utf8ToW(mapPkg.c_str());
    }
    if (!mLabel.empty() && !mapLabel.empty()) return mLabel + L" \x00B7 " + mapLabel;
    if (!mapLabel.empty()) return mapLabel;
    if (!mLabel.empty()) return mLabel;
    if (!fallbackAddr.empty()) return Utf8ToW(fallbackAddr.c_str());
    return en ? L"Direct IP" : L"\x041F\x0440\x044F\x043C\x043E\x0439 IP";
}

void NetPublishLocalVRPose(const VrNetPosePkt& pkt)
{
    std::lock_guard<std::mutex> lk(g_poseMu);
    g_localPose = pkt;
    g_localPoseTick = GetTickCount();
    g_localPoseFresh = true;
}

bool NetHasRemotePoses()
{
    return InterlockedCompareExchange(&g_remotePoseCount, 0, 0) > 0;
}

int NetGetRemotePoses(NetRemotePose* out, int maxCount)
{
    if (!out || maxCount <= 0) return 0;
    DWORD now = GetTickCount();
    std::lock_guard<std::mutex> lk(g_poseMu);
    int n = 0;
    for (const auto& kv : g_remotePoses) {
        if (now - kv.second.currTick > 2500) continue;
        if (n >= maxCount) break;
        out[n++] = kv.second;
    }
    return n;
}

int NetRemoteIkSimMode()
{
    return (int)InterlockedCompareExchange(&g_ikSimMode, 0, 0);
}

void NetPublishBossState(const VrNetBossPkt& pkt)
{
    VrNetBossPkt cp = pkt;
    if (!ValidateAndSanitizeBossPkt(cp)) return;
    DWORD now = GetTickCount();
    std::lock_guard<std::mutex> lk(g_poseMu);
    g_localBossPkt = cp;
    g_localBossTick = now;
    g_localBossValid = (cp.phase != kBossOff);
    g_netBossPkt = cp;
    g_netBossTick = now;
    g_netBossValid = (cp.phase != kBossOff);
}

bool NetGetBossState(VrNetBossPkt& out)
{
    DWORD now = GetTickCount();
    std::lock_guard<std::mutex> lk(g_poseMu);
    if (!g_netBossValid || (now - g_netBossTick) > 5000 || g_netBossPkt.phase == kBossOff) return false;
    out = g_netBossPkt;
    return true;
}

bool NetIsBossModeHost()
{
    return BossModeIsActiveHost();
}

void NetClearBossState()
{
    std::lock_guard<std::mutex> lk(g_poseMu);
    g_localBossValid = false;
    g_localBossPkt = {};
    g_netBossValid = false;
    g_netBossPkt = {};
}

void NetHandleCommand(const char* args)
{
    while (args && (*args == ' ' || *args == '\t')) args++;
    if (!args || !*args || !_stricmp(args, "status")) {
        NetUiState st = NetGetUiState();
        Log("net: tcp=%d netMode=%d bridge=%d appId=%u user=\"%s\" (%llu) role=%s lobby=%llu mem=%d/%d peers=%d tx=%llu rx=%llu",
            st.tcpDriver ? 1 : 0, st.gameNetMode, st.bridgeOnline ? 1 : 0, st.appId,
            st.steamName.c_str(), (unsigned long long)st.steamId, st.role.c_str(),
            (unsigned long long)st.lobbyId, st.members, st.maxMembers, st.peers,
            (unsigned long long)st.txPkts, (unsigned long long)st.rxPkts);
        return;
    }
    if (!_strnicmp(args, "tcp ", 4)) {
        bool en = atoi(args + 4) != 0;
        NetSetTcpDriver(en);
        return;
    }
    if (!_stricmp(args, "tab")) {
        VRDebugSettingsTab(kVRMenuNetTab);
        return;
    }
    if (!_stricmp(args, "servers")) {
        VRDebugSettingsTabView(kVRMenuNetTab, 0);
        NetUiRefreshServers();
        return;
    }
    if (!_stricmp(args, "hostview")) {
        VRDebugSettingsTabView(kVRMenuNetTab, 1);
        return;
    }
    if (!_stricmp(args, "myserver")) {
        VRDebugSettingsTabView(kVRMenuNetTab, 2);
        return;
    }
    if (!_stricmp(args, "leave")) {
        NetUiLeave();
        return;
    }
    if (!_stricmp(args, "refresh")) {
        NetUiRefreshServers();
        return;
    }
    if (!_strnicmp(args, "filter ", 7)) {
        const char* f = args + 7;
        while (*f == ' ') ++f;
        int fi = 0;
        if (!_stricmp(f, "steam")) fi = 1;
        else if (!_stricmp(f, "lan")) fi = 2;
        else if (!_stricmp(f, "ip") || !_stricmp(f, "saved")) fi = 3;
        NetUiSetServerFilter(fi);
        Log("net: server filter -> %d (%s)", fi, f);
        return;
    }
    if (!_strnicmp(args, "connect ", 8)) {
        int idx = atoi(args + 8);
        bool ok = NetUiConnectServerFiltered(idx);
        Log("net: connect filtered[%d] -> %d", idx, ok ? 1 : 0);
        return;
    }
    if (!_strnicmp(args, "srv ", 4)) {
        const char* sub = args + 4;
        while (*sub == ' ') ++sub;
        if (!_stricmp(sub, "list")) {
            NetUiState st = NetGetUiState();
            Log("net: srv list count=%d (steam=%d lan=%d saved=%d)",
                (int)st.servers.size(), st.countSteam, st.countLan, st.countSaved);
            for (size_t i = 0; i < st.servers.size(); ++i) {
                const auto& s = st.servers[i];
                Log("net: server[%d] id=%s name=\"%s\" mode=%s map=%s addr=%s players=%d/%d ping=%d online=%d",
                    (int)i, s.id.c_str(), s.name.c_str(), s.mode.c_str(), s.map.c_str(),
                    s.address.c_str(), s.players, s.maxPlayers, s.pingMs, s.online ? 1 : 0);
            }
            return;
        }
        if (!_strnicmp(sub, "add ", 4)) {
            const char* rest = sub + 4;
            while (*rest == ' ') ++rest;
            std::string s = rest, addr, name;
            size_t sp = s.find_first_of(" \t");
            if (sp == std::string::npos) { addr = s; name = s; }
            else { addr = s.substr(0, sp); name = TrimStr(s.substr(sp + 1)); }
            NetUiAddSavedServer(addr, name);
            return;
        }
        return;
    }
    if (NativeUiCommand(args)) return;
    if (!_stricmp(args, "astrace 0")) {
        g_asTraceActive = false;
        Log("astrace: off (%ld logged)", g_asLogged);
        return;
    }
    if (!_stricmp(args, "astrace") || !_strnicmp(args, "astrace ", 8)) {
        // mp astrace [ms] [filter] [all]: each distinct UI binding call once (all: every call); filter matches the
        // function's path, "*" every function
        DWORD dur = 120000;
        char filt[64] = "", flag[16] = "";
        int ms = 0;
        if (!_strnicmp(args, "astrace ", 8))
            sscanf_s(args + 8, "%d %63s %15s", &ms, filt, (unsigned)sizeof filt, flag, (unsigned)sizeof flag);
        if (ms > 100) dur = (DWORD)ms;
        g_asTraceAll = !_stricmp(flag, "all");
        InstallNetTraceHooks();
        {
            std::lock_guard<std::mutex> lk(g_traceMu);
            strcpy_s(g_asTraceFilter, *filt ? filt : "ActionScriptBinding");
            g_asFuncFilter.clear();
            g_asSeen.clear();
        }
        g_asLogged = 0;
        g_asTraceUntil = GetTickCount() + dur;
        g_asTraceActive = true;
        Log("astrace: armed for %lu ms, filter \"%s\"%s", dur, g_asTraceFilter, g_asTraceAll ? ", every call" : "");
        return;
    }
    if (!_strnicmp(args, "asfuncs ", 8)) {
        // net asfuncs <path filter>: the UFunctions whose path has it, with their parameters and native entry
        const char* filt = args + 8;
        uintptr_t exe = (uintptr_t)GetModuleHandleW(nullptr);
        int shown = 0;
        for (uint32_t i = 0, n = ObjCount(); i < n && shown < 400; i++) {
            uintptr_t o = ObjAt(i);
            if (!o) continue;
            char cls[32] = "", path[192] = "";
            if (!ObjName(ObjClass(o), cls, sizeof cls) || _stricmp(cls, "Function")) continue;
            if (!ObjPath(o, path, sizeof path) || !ContainsCI(path, filt)) continue;
            char sig[600] = "", ret[200] = "";
            // a parms-less layout read: names and types only (offsets from address 0)
            uintptr_t field = ReadU32(o + 0x30);
            int w = 0;
            for (int g = 0; field && g < 32; g++, field = ReadU32(field + 0x2C)) {
                uint32_t fl = ReadU32(field + 0x38);
                if (!(fl & kCpfParm)) continue;
                char nm[64] = "?", pc[48] = "?";
                ObjName(field, nm, sizeof nm);
                ObjName(ObjClass(field), pc, sizeof pc);
                if (fl & kCpfReturnParm) { _snprintf_s(ret, _TRUNCATE, " : %s", pc); continue; }
                int k = _snprintf_s(sig + w, sizeof sig - w, _TRUNCATE, "%s%s%s %s@%u", w ? ", " : "",
                    (fl & kCpfOutParm) ? "out " : "", pc, nm, ReadU32(field + 0x30) >> 20);
                if (k < 0) break;
                w += k;
            }
            uintptr_t fn = ReadU32(o + 0x68);
            Log("asfuncs: %s(%s)%s flags=%08X func=%s+0x%X", path, sig, ret, ReadU32(o + 0x54),
                (fn >= exe && fn < exe + 0x2000000) ? "exe" : "?", (unsigned)(fn - exe));
            shown++;
        }
        Log("asfuncs: %d shown", shown);
        return;
    }
    if (!_stricmp(args, "trace 0")) {
        g_netTraceActive = false;
        g_netTraceAuto = false;
        Log("nettrace: disabled");
        return;
    }
    if (!_stricmp(args, "trace") || !_strnicmp(args, "trace ", 6)) {
        DWORD dur = 30000;
        if (!_strnicmp(args, "trace ", 6)) {
            int v = atoi(args + 6);
            if (v > 100) dur = (DWORD)v;
        }
        InstallNetTraceHooks();
        g_netTraceCount = 0;
        g_netTraceAuto = true;
        g_netTraceUntil = GetTickCount() + dur;
        g_netTraceActive = true;
        Log("nettrace: armed for %lu ms", dur);
        return;
    }
    if (!_strnicmp(args, "host ", 5) || !_strnicmp(args, "serverupdate ", 13)) {
        const bool isUpd = !_strnicmp(args, "serverupdate ", 13);
        const char* pArgs = args + (isUpd ? 13 : 5);
        char mTok[32] = "", mapTok[64] = "";
        sscanf_s(pArgs, "%31s %63s", mTok, (unsigned)sizeof(mTok), mapTok, (unsigned)sizeof(mapTok));
        int modeIdx = -1;
        for (int i = 0; i < kModeCount; i++) {
            if (!_stricmp(mTok, kModes[i].shortKey) || !_stricmp(mTok, kModes[i].tag)) { modeIdx = i; break; }
        }
        if (modeIdx < 0) { Log("net: unknown mode '%s'", mTok); return; }
        int cnt = 0, mapIdx = 0;
        const MapDef* maps = MapListForMode(modeIdx, cnt);
        if (mapTok[0]) {
            for (int i = 0; i < cnt; i++) {
                if (!_stricmp(mapTok, maps[i].shortKey) || !_stricmp(mapTok, maps[i].pkg)) { mapIdx = i; break; }
            }
        }
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_ui.selMode = modeIdx;
            g_ui.selMap = mapIdx;
        }
        if (isUpd) NetUiUpdateServer();
        else NetUiHost();
        return;
    }
    if (!_strnicmp(args, "boss ", 5) || !_stricmp(args, "boss")) {
        BossModeDebugCommand(!_stricmp(args, "boss") ? "status" : args + 5);
        return;
    }
    if (!_stricmp(args, "brutpreload")) {
        GfxQueueBruticusPreload(true);
        Log("net: queued Bruticus preload");
        return;
    }
    if (!_stricmp(args, "ikstatus")) {
        DWORD now = GetTickCount();
        std::lock_guard<std::mutex> lk(g_poseMu);
        Log("net: ikstatus senderId=%llu tx=%llu rx=%llu remotes=%d sim=%ld",
            (unsigned long long)g_myPoseSenderId, (unsigned long long)g_poseTxCount,
            (unsigned long long)g_poseRxCount, (int)g_remotePoses.size(), g_ikSimMode);
        for (const auto& kv : g_remotePoses) {
            const auto& p = kv.second.curr;
            Log("net:   remote %llu seq=%u age=%lums name=%08X eye=%.2f crouch=%.2f",
                (unsigned long long)p.senderId, p.seq, now - kv.second.currTick,
                p.nameHash, p.standEyeM, p.crouchFrac);
        }
        return;
    }
    if (!_stricmp(args, "iktest")) {
        VrNetPosePkt tp = {};
        tp.magic = kVrPoseMagic;
        tp.version = 1;
        tp.flags = kVrPoseHeadOk | kVrPoseLeftOk | kVrPoseRightOk;
        tp.seq = 777;
        {
            std::lock_guard<std::mutex> lk(g_poseMu);
            tp.senderId = g_myPoseSenderId ? g_myPoseSenderId : 1ULL;
        }
        tp.standEyeM = 1.72f;
        tp.crouchFrac = 0.25f;
        tp.headQ[3] = tp.handQ[0][3] = tp.handQ[1][3] = 1.0f;
        g_allowLoopbackUntil = GetTickCount() + 1500;
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s != INVALID_SOCKET) {
            sockaddr_in dst = {};
            dst.sin_family = AF_INET;
            dst.sin_port = htons((uint16_t)g_cfg.netPosePort);
            inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
            sendto(s, (const char*)&tp, sizeof(tp), 0, (const sockaddr*)&dst, sizeof(dst));
            closesocket(s);
        }
        Log("net: iktest sent VrNetPosePkt (%zu bytes) -> 127.0.0.1:%d", sizeof(tp), g_cfg.netPosePort);
        return;
    }
    if (!_strnicmp(args, "iksim ", 6)) {
        const char* sm = args + 6;
        while (*sm == ' ') ++sm;
        long m = 0;
        if (!_stricmp(sm, "wave")) m = 1;
        else if (!_stricmp(sm, "crouch")) m = 2;
        else if (!_stricmp(sm, "tall")) m = 3;
        InterlockedExchange(&g_ikSimMode, m);
        Log("net: iksim -> %ld (%s)", m, sm);
        return;
    }
    if (!_stricmp(args, "sectest")) {
        std::string h, a; int pt = 0;
        bool u1 = !NormalizeServerAddr("127.0.0.1?Game=Evil:7777", 7777, h, pt, a);
        bool u2 = !NormalizeServerAddr("evil.com/x:7777", 7777, h, pt, a);
        bool u3 = !NormalizeServerAddr("127.0.0.1:53", 7777, h, pt, a);
        bool u4 = !NormalizeServerAddr("../a:7777", 7777, h, pt, a);
        bool u5 = NormalizeServerAddr("127.0.0.1:7777", 7777, h, pt, a) && NormalizeServerAddr("26.123.45.67:7777", 7777, h, pt, a);
        bool urlOk = u1 && u2 && u3 && u4 && u5;

        VrNetPosePkt badNaN = {};
        badNaN.magic = kVrPoseMagic; badNaN.version = 1;
        badNaN.headQ[3] = badNaN.handQ[0][3] = badNaN.handQ[1][3] = 1.0f;
        badNaN.pawnLoc[0] = NAN;
        bool p1 = !ValidateAndSanitizePosePkt(badNaN);

        VrNetPosePkt badZeroQ = {};
        badZeroQ.magic = kVrPoseMagic; badZeroQ.version = 1;
        bool p2 = !ValidateAndSanitizePosePkt(badZeroQ);

        VrNetPosePkt bigP = {};
        bigP.magic = kVrPoseMagic; bigP.version = 1;
        bigP.headQ[3] = bigP.handQ[0][3] = bigP.handQ[1][3] = 1.0f;
        bigP.standEyeM = 99.0f;
        bigP.handFromHeadM[0][0] = 50.0f;
        bool p3 = ValidateAndSanitizePosePkt(bigP) && fabsf(bigP.standEyeM - 2.00f) < 1e-4f && fabsf(bigP.handFromHeadM[0][0] - 1.35f) < 1e-4f;
        bool poseOk = p1 && p2 && p3;

        VrNetBossPkt bNaN = {}; bNaN.magic = kVrBossMagic; bNaN.version = 1; bNaN.bossHp = NAN;
        VrNetBossPkt bBadPh = {}; bBadPh.magic = kVrBossMagic; bBadPh.version = 1; bBadPh.phase = 99;
        VrNetBossPkt bGood = {}; bGood.magic = kVrBossMagic; bGood.version = 1; bGood.phase = kBossActive; bGood.bossHp = 4500; bGood.bossHpMax = 5800;
        bool bossOk = !ValidateAndSanitizeBossPkt(bNaN) && !ValidateAndSanitizeBossPkt(bBadPh) && ValidateAndSanitizeBossPkt(bGood);

        bool dlOk = EngineDisableNetDownloads();

        std::string unauthResp;
        bool brStarted = EnsureBridgeStarted();
        bool unauthOk = false;
        if (brStarted) {
            SendBridgeCmd("PING", unauthResp, 600, false);
            unauthOk = (unauthResp.find("ERR reason=unauthorized") == 0);
        }
        Log("net: sectest url=%d pose=%d boss=%d netdl=%d bridgeAuth=%d (resp=\"%s\")",
            urlOk ? 1 : 0, poseOk ? 1 : 0, bossOk ? 1 : 0, dlOk ? 1 : 0, unauthOk ? 1 : 0, unauthResp.c_str());
        if (urlOk && poseOk && bossOk && dlOk && unauthOk) Log("net: sectest ALL PASS");
        return;
    }
    if (!_strnicmp(args, "join ", 5)) {
        const char* addrRaw = args + 5;
        while (*addrRaw == ' ') addrRaw++;
        std::string h, addr; int pt = 0;
        if (NormalizeServerAddr(addrRaw, g_cfg.netGamePort, h, pt, addr)) {
            {
                std::lock_guard<std::mutex> lk(g_mu);
                g_hostBeaconActive = false;
                g_hostTravelUrl.clear();
            }
            BossModeSetHostActive(false, 0);
            NetClearBossState();
            NetSetTcpDriver(true);
            SetConnectedServerAddr(addr.c_str());
            NativeUiNoteJoin();   // netui watches the connection: no answer -> cancelled
            GfxQueueClientTravel(addr.c_str());
        } else {
            Log("net: security: blocked invalid join addr \"%s\"", addrRaw);
        }
        return;
    }
    if (!_strnicmp(args, "steam ", 6)) {
        const char* sub = args + 6;
        while (*sub == ' ') sub++;
        if (!_stricmp(sub, "list")) NetUiRefreshLobbies();
        else if (!_stricmp(sub, "leave")) QueueBridgeReq("LEAVE");
        else if (!_stricmp(sub, "ping")) QueueBridgeReq("PING");
        else if (!_stricmp(sub, "selftest")) QueueBridgeReq("SELFTEST");
        return;
    }
    Log("net: unknown mp command '%s'", args);
}
