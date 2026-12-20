// Multiplayer & Escalation runtime networking:
// 1) Runtime toggleable switch of UE3 NetworkDevice -> IpDrv.TcpNetDriver (UDP 7777, zero Coalesced.ini edits,
//    preserving 100% Warehouse Demonware compatibility when NetUseTcpDriver=0).
// 2) Async UDP control client talking to BinariesVR\steam_bridge\tfocvr_steam_bridge.exe (Steam Spacewar 480
//    Lobby browser & P2P/Relay UDP tunnel).
#include "common.h"
#include "net.h"
#include "voice.h"
#include "textchat.h"
#include "progression.h"
#include "bossmode.h"
#include "netui.h"
#include "MinHook.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <intrin.h>
#include <mutex>
#include <queue>
#include <deque>
#include <map>
#include <unordered_map>
#include <algorithm>

#pragma intrinsic(_ReturnAddress)
#pragma comment(lib, "ws2_32.lib")

bool BodyIsBruticus();
float VRKickPhase();
std::atomic<bool> g_mpSessionActive{ false };
std::atomic<bool> g_hasNetSessionAtomic{ false };

namespace {

// Verified in TFOC.exe (PE TimeDateStamp 1347326875):
// - VA 0x016AE060 (RVA 0x12AE060): UTF-16LE L"engine-ini:Engine.Engine.NetworkDevice"
// - Push operand at RVA 0x3DC750 (UWorld::Listen, opcode 0x68 at 0x3DC74F)
// - Push operand at RVA 0x5CC4BD (UPendingNetGame::InitNetDriver, opcode 0x68 at 0x5CC4BC)
constexpr uint32_t kExpectedTimestamp = 1347326875u;
constexpr uint32_t kRvaGWorld                 = 0x15FDBD0u;
constexpr uint32_t kRvaOrigNetDevStr          = 0x12AE060u;
constexpr uint32_t kRvaPushListen             = 0x03DC750u;
constexpr uint32_t kRvaPushPending            = 0x05CC4BDu;
constexpr uint32_t kRvaCharLoadJne            = 0x0255FC7u;   // UTnCharacterScriptBinding::execCheckCustomCharacterDataLoaded: 75 1D -> EB 1D skips offline TnLoadCustomCharactersStatusMessageBox
constexpr uint32_t kRvaDwPortLoad             = 0x0180450u;   // InitBdNet: mov ax, [esp+2Ch] reads URL.Port=7777 before TcpNetDriver listens
constexpr uint32_t kRvaOfflineLoginKick       = 0x057BC70u;   // __thiscall(self+0x10, arg) ret 4: offline disconnect local + popup
constexpr uint32_t kRvaOfflineClientKick      = 0x05D7480u;   // __thiscall(self+0x10, arg) ret 4: offline disconnect local + travel
constexpr uint32_t kRvaOfflineErrKick         = 0x0675300u;   // __thiscall(self+0x10): offline disconnect local + error dialog
constexpr uint32_t kRvaOfflineSessionKick     = 0x07674D0u;   // __thiscall(self+0x10): ATnPlayerController offline session disconnect local
constexpr uint32_t kRvaHandleOnlineDisconnect = 0x093B2C0u;   // ATnPlayerControllerOnline::HandleOnlineDisconnect(uint8 reason), __thiscall, ret 4
constexpr uint32_t kRvaLobbyOnlineErr         = 0x02497C0u;   // ATnPlayerControllerLobby::vtable[+0x570] Demonware session error + ShowErrorDialog
constexpr uint32_t kRvaOnlineErr              = 0x01FC260u;   // ATnPlayerControllerOnline::vtable[+0x570] Demonware SetPendingError
// __thiscall(uint8), ret 4, a TnReservationBeacon's cleanup (called at +0x2E17A9, leaving a listen lobby): looks up
// its named session this+0x44 ("Party") in GEngine(+0x65C) sessions (+0xEC array of 0x24, +0xF0 count) and flags the
// registrants, with no check that it was found - offline there is none, it read [0+0x10] and the game crashed
constexpr uint32_t kRvaSessionRegistrantFlag  = 0x039A630u;
constexpr uint32_t kRvaGEngine                = 0x15D1FDCu;   // UEngine* GEngine
// UWorld::Tick (VA 0x0079BD84..0x0079BDA7): High Moon hardcoded 30 Hz network tick gate
//   comiss xmm0, dword ptr ds:[01639774h]  (0F 2F 05 74 97 63 01, float 0.03333334f = 1/30 s)
// Skips TickDispatch + ServerReplicateActors + TickFlush and zeroes the accumulator, locking
// host & client networking to 20-24 Hz at 60-90 fps. Patch only the 4-byte ptr operand at +3
// (0x01639774 in .rdata is shared by 3 other unrelated callers).
constexpr uint32_t kRvaNetTickGateComiss      = 0x039BD92u;
constexpr uint32_t kRvaNetTickOrigConst       = 0x1239774u;
constexpr uint32_t kRvaProcessEvent           = 0x0328C60u;
constexpr uint32_t kRvaFn4923B0               = 0x04923B0u;
constexpr uint32_t kRvaFn71C710               = 0x071C710u;

static float g_netTickMinInterval = 0.0065f;  // ~154 Hz ceiling (60/72/90/120/144 fps tick net every frame)
static bool  g_netTickGatePatched = false;

static double NetNowSec()
{
    static LARGE_INTEGER s_freq = {};
    if (!s_freq.QuadPart) QueryPerformanceFrequency(&s_freq);
    LARGE_INTEGER now = {};
    QueryPerformanceCounter(&now);
    return (s_freq.QuadPart > 0) ? ((double)now.QuadPart / (double)s_freq.QuadPart) : 0.0;
}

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
    const wchar_t* rulesRu = L"";
    const wchar_t* rulesEn = L"";
    const char* mapSet = "mp";
};

static const ModeDef kBuiltinModes[] = {
    { "esc",  "SV",  "TransContent.TnSurvivalGame",   2, 4,  true,  true,  L"\x042D\x0441\x043A\x0430\x043B\x0430\x0446\x0438\x044F (\x041A\x043E\x043E\x043F)", L"Escalation (Co-op)", L"", L"", "esc" },
    { "solo", "SV",  "TransContent.TnSurvivalGame",   2, 1,  true,  false, L"\x042D\x0441\x043A\x0430\x043B\x0430\x0446\x0438\x044F (\x0421\x043E\x043B\x043E)", L"Escalation (Solo)", L"", L"", "esc" },
    { "tdm",  "TDM", "TransContent.TnVersusGame",     3, 12, false, true,  L"\x041A\x043E\x043C\x0430\x043D\x0434\x043D\x044B\x0439 \x0431\x043E\x0439 (TDM)", L"Team Deathmatch", L"", L"", "mp" },
    { "dom",  "DOM", "TransContent.TnVersusGame",     3, 12, false, true,  L"\x0417\x0430\x0445\x0432\x0430\x0442 \x0442\x043E\x0447\x0435\x043A (DOM)", L"Conquest (DOM)", L"", L"", "mp" },
    { "ctf",  "CTF", "TransContent.TnVersusGame",     3, 12, false, true,  L"\x0417\x0430\x0445\x0432\x0430\x0442 \x0444\x043B\x0430\x0433\x0430 (CTF)", L"Capture the Flag", L"", L"", "mp" },
    { "hh",   "HH",   "TransContent.TnHeadHunterGame", 3, 12, false, true,  L"\x041E\x0445\x043E\x0442\x0430 \x0437\x0430 \x0433\x043E\x043B\x043E\x0432\x0430\x043C\x0438", L"Head Hunter", L"", L"", "mp" },
    { "dm",   "DM",   "TransContent.TnFreeForAllGame", 1, 12, false, true,  L"\x0411\x043E\x0439 \x043D\x0430\x0441\x043C\x0435\x0440\x0442\x044C (DM)", L"Deathmatch (FFA)", L"", L"", "mp" },
    { "brut", "BRUT", "TransContent.TnVersusGame",     3, 5,  false, true,  L"\x0411\x0440\x0443\x0442\x0438\x043A\x0443\x0441 \x0411\x043E\x0441\x0441 (1 vs 4)", L"Bruticus Boss (1 vs 4)", L"", L"", "boss" },
};

struct MapDef {
    const char* shortKey;
    const char* pkg;
    const wchar_t* ru;
    const wchar_t* en;
};

static const MapDef kBuiltinEscMaps[] = {
    { "ark",       "ESC_Ark_BASE_m",       L"\x0417\x0430\x0431\x0432\x0435\x043D\x0438\x0435 (Ark)",        L"Oblivion (Ark)" },
    { "gladiator", "ESC_Gladiator_BASE_m", L"\x0417\x0430\x0436\x0438\x0433\x0430\x043D\x0438\x0435 (Gladiator)", L"Ignition (Gladiator)" },
    { "temple",    "ESC_Temple_BASE_m",    L"\x0414\x0440\x0435\x0432\x043D\x0438\x0435 (Temple)",       L"Ancients (Temple)" },
    { "iacon",     "ESC_Iacon_BASE_m",     L"\x041F\x0430\x0434\x0435\x043D\x0438\x0435 (Iacon)",        L"Downfall (Iacon)" },
    // TWFC Escalation Ports (Base + DLC1 + DLC2)
    { "twfc_brokenhope",   "ESC_TWFC_BrokenHope_BASE_m",   L"[TWFC] \x0421\x043B\x043E\x043C\x0430\x043D\x043D\x0430\x044F \x043D\x0430\x0434\x0435\x0436\x0434\x0430 (Broken Hope)", L"[TWFC] Broken Hope" },
    { "twfc_remnant",      "ESC_TWFC_Remnant_BASE_m",      L"[TWFC] \x041E\x0441\x0442\x0430\x0442\x043E\x043A (Remnant)",       L"[TWFC] Remnant" },
    { "twfc_district",     "ESC_TWFC_District_BASE_m",     L"[TWFC] \x0420\x0430\x0439\x043E\x043D (District)",                  L"[TWFC] District" },
    { "twfc_tranquillity", "ESC_TWFC_Tranquillity_BASE_m", L"[TWFC] \x041F\x043E\x043A\x043E\x0439 (Tranquillity)",              L"[TWFC] Tranquillity" },
    { "twfc_pulse",        "ESC_TWFC_Pulse_BASE_m",        L"[TWFC] \x041F\x0443\x043B\x044C\x0441 (Pulse)",                     L"[TWFC] Pulse" },
    { "twfc_static",       "ESC_TWFC_Static_BASE_m",       L"[TWFC] \x0421\x0442\x0430\x0442\x0438\x043A\x0430 (Static)",        L"[TWFC] Static" },
};

static const MapDef kBuiltinMpMaps[] = {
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
    // TWFC Multiplayer Ports (Base + DLC1 + DLC2)
    { "twfc_berth",      "MP_TWFC_Berth_BASE_m",      L"[TWFC] \x041F\x0440\x0438\x0447\x0430\x043B (Berth)",             L"[TWFC] Berth" },
    { "twfc_rust",       "MP_TWFC_Rust_BASE_m",       L"[TWFC] \x0420\x0436\x0430\x0432\x0447\x0438\x043D\x0430 (Rust)",  L"[TWFC] Rust" },
    { "twfc_seed",       "MP_TWFC_Seed_BASE_m",       L"[TWFC] \x0421\x0435\x043C\x044F (Seed)",                          L"[TWFC] Seed" },
    { "twfc_streets",    "MP_TWFC_Streets_BASE_m",    L"[TWFC] \x0423\x043B\x0438\x0446\x044B (Streets)",                 L"[TWFC] Streets" },
    { "twfc_molten",     "MP_TWFC_Molten_BASE_m",     L"[TWFC] \x0420\x0430\x0441\x043F\x043B\x0430\x0432 (Molten)",      L"[TWFC] Molten" },
    { "twfc_debris",     "MP_TWFC_Debris_BASE_m",     L"[TWFC] \x041E\x0431\x043B\x043E\x043C\x043A\x0438 (Debris)",      L"[TWFC] Debris" },
    { "twfc_complex",    "MP_TWFC_Complex_BASE_m",    L"[TWFC] \x041A\x043E\x043C\x043F\x043B\x0435\x043A\x0441 (Complex)", L"[TWFC] Complex" },
    { "twfc_gorge",      "MP_TWFC_Gorge_BASE_m",      L"[TWFC] \x0423\x0449\x0435\x043B\x044C\x0435 (Gorge)",             L"[TWFC] Gorge" },
    { "twfc_fortress",   "MP_TWFC_Fortress_BASE_m",   L"[TWFC] \x041A\x0440\x0435\x043F\x043E\x0441\x0442\x044C (Fortress)", L"[TWFC] Fortress" },
    { "twfc_havoc",      "MP_TWFC_Havoc_BASE_m",      L"[TWFC] \x0425\x0430\x043E\x0441 (Havoc)",                         L"[TWFC] Havoc" },
    { "twfc_horizon",    "MP_TWFC_Horizon_BASE_m",    L"[TWFC] \x0413\x043E\x0440\x0438\x0437\x043E\x043D\x0442 (Horizon)", L"[TWFC] Horizon" },
    { "twfc_metropolis", "MP_TWFC_Metropolis_BASE_m", L"[TWFC] \x041C\x0435\x0433\x0430\x043F\x043E\x043B\x0438\x0441 (Metropolis)", L"[TWFC] Metropolis" },
    { "twfc_sector",     "MP_TWFC_Sector_BASE_m",     L"[TWFC] \x0421\x0435\x043A\x0442\x043E\x0440 (Sector)",            L"[TWFC] Sector" },
};

static const MapDef kBuiltinBossMaps[] = {
    { "array",      "MP_Array_BASE_m",      L"\x0420\x0430\x0434\x0430\x0440 (Array)",            L"Array" },
    { "convoy",     "MP_Convoy_BASE_m",     L"\x041A\x043E\x043D\x0432\x043E\x0439 (Convoy)",           L"Convoy" },
    { "desolation", "MP_Desolation_BASE_m", L"\x041F\x0443\x0441\x0442\x043E\x0448\x044C (Desolation)",      L"Desolation" },
    { "tempest",    "MP_Tempest_BASE_m",    L"\x0411\x0443\x0440\x044F (Tempest)",            L"Tempest" },
    { "launch",     "MP_Launch_BASE_m",     L"\x0421\x0442\x0430\x0440\x0442 (Launch)",           L"Launch" },
    { "corrosion",  "MP_Corrosion_BASE_m",  L"\x041A\x043E\x0440\x0440\x043E\x0437\x0438\x044F (Corrosion)",   L"Corrosion" },
    // TWFC Multiplayer Ports (Bruticus Boss Mode)
    { "twfc_berth",      "MP_TWFC_Berth_BASE_m",      L"[TWFC] \x041F\x0440\x0438\x0447\x0430\x043B (Berth)",             L"[TWFC] Berth" },
    { "twfc_rust",       "MP_TWFC_Rust_BASE_m",       L"[TWFC] \x0420\x0436\x0430\x0432\x0447\x0438\x043D\x0430 (Rust)",  L"[TWFC] Rust" },
    { "twfc_seed",       "MP_TWFC_Seed_BASE_m",       L"[TWFC] \x0421\x0435\x043C\x044F (Seed)",                          L"[TWFC] Seed" },
    { "twfc_streets",    "MP_TWFC_Streets_BASE_m",    L"[TWFC] \x0423\x043B\x0438\x0446\x044B (Streets)",                 L"[TWFC] Streets" },
    { "twfc_molten",     "MP_TWFC_Molten_BASE_m",     L"[TWFC] \x0420\x0430\x0441\x043F\x043B\x0430\x0432 (Molten)",      L"[TWFC] Molten" },
    { "twfc_debris",     "MP_TWFC_Debris_BASE_m",     L"[TWFC] \x041E\x0431\x043B\x043E\x043C\x043A\x0438 (Debris)",      L"[TWFC] Debris" },
    { "twfc_complex",    "MP_TWFC_Complex_BASE_m",    L"[TWFC] \x041A\x043E\x043C\x043F\x043B\x0435\x043A\x0441 (Complex)", L"[TWFC] Complex" },
    { "twfc_gorge",      "MP_TWFC_Gorge_BASE_m",      L"[TWFC] \x0423\x0449\x0435\x043B\x044C\x0435 (Gorge)",             L"[TWFC] Gorge" },
    { "twfc_fortress",   "MP_TWFC_Fortress_BASE_m",   L"[TWFC] \x041A\x0440\x0435\x043F\x043E\x0441\x0442\x044C (Fortress)", L"[TWFC] Fortress" },
    { "twfc_havoc",      "MP_TWFC_Havoc_BASE_m",      L"[TWFC] \x0425\x0430\x043E\x0441 (Havoc)",                         L"[TWFC] Havoc" },
    { "twfc_horizon",    "MP_TWFC_Horizon_BASE_m",    L"[TWFC] \x0413\x043E\x0440\x0438\x0437\x043E\x043D\x0442 (Horizon)", L"[TWFC] Horizon" },
    { "twfc_metropolis", "MP_TWFC_Metropolis_BASE_m", L"[TWFC] \x041C\x0435\x0433\x0430\x043F\x043E\x043B\x0438\x0441 (Metropolis)", L"[TWFC] Metropolis" },
    { "twfc_sector",     "MP_TWFC_Sector_BASE_m",     L"[TWFC] \x0421\x0435\x043A\x0442\x043E\x0440 (Sector)",            L"[TWFC] Sector" },
};

static std::deque<std::string> g_customStrPool;
static std::deque<std::wstring> g_customWStrPool;
static const char* InternStr(const std::string& s) { g_customStrPool.push_back(s); return g_customStrPool.back().c_str(); }
static const wchar_t* InternWStr(const std::wstring& s) { g_customWStrPool.push_back(s); return g_customWStrPool.back().c_str(); }

static std::vector<ModeDef> kModes(std::begin(kBuiltinModes), std::end(kBuiltinModes));
static std::vector<MapDef> kEscMaps(std::begin(kBuiltinEscMaps), std::end(kBuiltinEscMaps));
static std::vector<MapDef> kMpMaps(std::begin(kBuiltinMpMaps), std::end(kBuiltinMpMaps));
static std::vector<MapDef> kBossMaps(std::begin(kBuiltinBossMaps), std::end(kBuiltinBossMaps));
static std::vector<MapDef> kAllMaps;
#define kModeCount    ((int)kModes.size())
#define kEscMapCount  ((int)kEscMaps.size())
#define kMpMapCount   ((int)kMpMaps.size())
#define kBossMapCount ((int)kBossMaps.size())

static std::wstring PrettyMapName(const std::string& pkg)
{
    std::string s = pkg;
    if (!_strnicmp(s.c_str(), "MP_", 3)) s = s.substr(3);
    else if (!_strnicmp(s.c_str(), "ESC_", 4)) s = s.substr(4);
    auto stripSuffix = [&](const char* suf) {
        size_t sl = strlen(suf);
        if (s.size() > sl && !_stricmp(s.c_str() + s.size() - sl, suf)) s.resize(s.size() - sl);
    };
    stripSuffix("_BASE_m");
    stripSuffix("_m");
    for (char& c : s) if (c == '_') c = ' ';
    if (s.empty()) s = pkg;
    return std::wstring(s.begin(), s.end());
}

static bool HasMapIn(const std::vector<MapDef>& list, const char* pkg)
{
    for (const auto& m : list) if (!_stricmp(m.pkg, pkg)) return true;
    return false;
}

static std::wstring Utf8ToW(const std::string& s)
{
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) return std::wstring(s.begin(), s.end());
    std::wstring out((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], n);
    return out;
}

static void RefreshCustomContentImpl()
{
    kModes.assign(std::begin(kBuiltinModes), std::end(kBuiltinModes));
    kEscMaps.assign(std::begin(kBuiltinEscMaps), std::end(kBuiltinEscMaps));
    kMpMaps.assign(std::begin(kBuiltinMpMaps), std::end(kBuiltinMpMaps));
    kBossMaps.assign(std::begin(kBuiltinBossMaps), std::end(kBuiltinBossMaps));

    int customMaps = 0, customModes = 0;

    // 1) Auto-discover any extra MP_*.xxx / ESC_*.xxx packages in TransGame\CookedPC
    std::wstring cookedDir = ModDir() + L"..\\TransGame\\CookedPC\\";
    WIN32_FIND_DATAW fd = {};
    HANDLE hf = FindFirstFileW((cookedDir + L"*.xxx").c_str(), &fd);
    if (hf != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::wstring fn = fd.cFileName;
            if (fn.size() <= 4) continue;
            fn.resize(fn.size() - 4); // strip .xxx
            std::string pkg(fn.begin(), fn.end());
            bool isMp = !_strnicmp(pkg.c_str(), "MP_", 3);
            bool isEsc = !_strnicmp(pkg.c_str(), "ESC_", 4);
            if (!isMp && !isEsc) continue;
            // Only playable master map packages (*_BASE_m.xxx), skipping streaming sublevels (_Design_m/_Sound_m/_ART/_GEO/_LD/_FX/etc.)
            if (pkg.size() <= 7 || _stricmp(pkg.c_str() + pkg.size() - 7, "_BASE_m") != 0) continue;
            if (strstr(pkg.c_str(), "_LOC_") || strstr(pkg.c_str(), "_TEX") || strstr(pkg.c_str(), "_SND") ||
                strstr(pkg.c_str(), "_SFX") || strstr(pkg.c_str(), "_ANI") || strstr(pkg.c_str(), "Lobby")) continue;
            std::wstring pretty = PrettyMapName(pkg);
            std::string sk = pkg;
            for (char& c : sk) c = (char)tolower((unsigned char)c);
            MapDef md = { InternStr(sk), InternStr(pkg), InternWStr(pretty), InternWStr(pretty) };
            if (isEsc && !HasMapIn(kEscMaps, md.pkg)) {
                kEscMaps.push_back(md);
                customMaps++;
            } else if (isMp && !HasMapIn(kMpMaps, md.pkg)) {
                kMpMaps.push_back(md);
                if (!HasMapIn(kBossMaps, md.pkg)) kBossMaps.push_back(md);
                customMaps++;
            }
        } while (FindNextFileW(hf, &fd));
        FindClose(hf);
    }

    // 2) Optional BinariesVR\custom_maps.ini ([MapPackage] NameRu=, NameEn=, Type=mp|esc|boss|all, ShortKey=)
    std::wstring mapsIni = ModDir() + L"custom_maps.ini";
    if (GetFileAttributesW(mapsIni.c_str()) != INVALID_FILE_ATTRIBUTES) {
        std::vector<wchar_t> secs(16384, L'\0');
        DWORD n = GetPrivateProfileSectionNamesW(secs.data(), (DWORD)secs.size(), mapsIni.c_str());
        for (const wchar_t* p = secs.data(); p < secs.data() + n && *p; p += wcslen(p) + 1) {
            std::wstring wsec = p;
            std::string pkg(wsec.begin(), wsec.end());
            wchar_t nameRu[256] = {}, nameEn[256] = {}, typeBuf[64] = {}, skBuf[64] = {};
            GetPrivateProfileStringW(p, L"NameRu", L"", nameRu, 256, mapsIni.c_str());
            GetPrivateProfileStringW(p, L"NameEn", L"", nameEn, 256, mapsIni.c_str());
            GetPrivateProfileStringW(p, L"Type", L"mp", typeBuf, 64, mapsIni.c_str());
            GetPrivateProfileStringW(p, L"ShortKey", L"", skBuf, 64, mapsIni.c_str());
            std::wstring pretty = PrettyMapName(pkg);
            std::wstring ru = nameRu[0] ? nameRu : (nameEn[0] ? nameEn : pretty);
            std::wstring en = nameEn[0] ? nameEn : (nameRu[0] ? nameRu : pretty);
            std::string sk = skBuf[0] ? std::string(skBuf, skBuf + wcslen(skBuf)) : pkg;
            for (char& c : sk) c = (char)tolower((unsigned char)c);
            MapDef md = { InternStr(sk), InternStr(pkg), InternWStr(ru), InternWStr(en) };
            std::string ty(typeBuf, typeBuf + wcslen(typeBuf));
            auto addOrUpdate = [&](std::vector<MapDef>& list) {
                for (auto& e : list) {
                    if (!_stricmp(e.pkg, md.pkg)) { e.ru = md.ru; e.en = md.en; return; }
                }
                list.push_back(md);
                customMaps++;
            };
            if (!_stricmp(ty.c_str(), "esc")) addOrUpdate(kEscMaps);
            else if (!_stricmp(ty.c_str(), "boss")) addOrUpdate(kBossMaps);
            else if (!_stricmp(ty.c_str(), "all")) { addOrUpdate(kMpMaps); addOrUpdate(kEscMaps); addOrUpdate(kBossMaps); }
            else { addOrUpdate(kMpMaps); addOrUpdate(kBossMaps); }
        }
    }

    // 3) Optional BinariesVR\custom_modes.ini ([TAG] NameRu=, NameEn=, RulesRu=, RulesEn=, GameClass=, TeamStatus=, MaxPlayers=, MapSet=mp|esc|boss|all, Listen=1)
    std::wstring modesIni = ModDir() + L"custom_modes.ini";
    if (GetFileAttributesW(modesIni.c_str()) != INVALID_FILE_ATTRIBUTES) {
        std::vector<wchar_t> secs(16384, L'\0');
        DWORD n = GetPrivateProfileSectionNamesW(secs.data(), (DWORD)secs.size(), modesIni.c_str());
        for (const wchar_t* p = secs.data(); p < secs.data() + n && *p; p += wcslen(p) + 1) {
            std::wstring wsec = p;
            std::string tag(wsec.begin(), wsec.end());
            bool exists = false;
            for (const auto& m : kModes) if (!_stricmp(m.tag, tag.c_str())) { exists = true; break; }
            if (exists) continue;
            wchar_t nameRu[256] = {}, nameEn[256] = {}, rulesRu[512] = {}, rulesEn[512] = {}, clsBuf[256] = {}, msBuf[32] = {};
            GetPrivateProfileStringW(p, L"NameRu", p, nameRu, 256, modesIni.c_str());
            GetPrivateProfileStringW(p, L"NameEn", p, nameEn, 256, modesIni.c_str());
            GetPrivateProfileStringW(p, L"RulesRu", L"", rulesRu, 512, modesIni.c_str());
            GetPrivateProfileStringW(p, L"RulesEn", L"", rulesEn, 512, modesIni.c_str());
            GetPrivateProfileStringW(p, L"GameClass", L"TransContent.TnVersusGame", clsBuf, 256, modesIni.c_str());
            GetPrivateProfileStringW(p, L"MapSet", L"mp", msBuf, 32, modesIni.c_str());
            int teamStatus = (int)GetPrivateProfileIntW(p, L"TeamStatus", 3, modesIni.c_str());
            int maxPlayers = (int)GetPrivateProfileIntW(p, L"MaxPlayers", 12, modesIni.c_str());
            bool listen = GetPrivateProfileIntW(p, L"Listen", 1, modesIni.c_str()) != 0;
            std::string sk = tag;
            for (char& c : sk) c = (char)tolower((unsigned char)c);
            std::string cls(clsBuf, clsBuf + wcslen(clsBuf));
            std::string ms(msBuf, msBuf + wcslen(msBuf));
            bool isEsc = !_stricmp(ms.c_str(), "esc");
            ModeDef md = {};
            md.shortKey = InternStr(sk);
            md.tag = InternStr(tag);
            md.gameClass = InternStr(cls);
            md.teamStatus = teamStatus;
            md.maxPlayers = std::max(1, std::min(maxPlayers, 16));
            md.isEsc = isEsc;
            md.listen = listen;
            md.ru = InternWStr(nameRu);
            md.en = InternWStr(nameEn);
            md.rulesRu = InternWStr(rulesRu);
            md.rulesEn = InternWStr(rulesEn);
            md.mapSet = InternStr(ms);
            kModes.push_back(md);
            customModes++;
        }
    }

    kAllMaps.clear();
    for (const auto& m : kMpMaps) if (!HasMapIn(kAllMaps, m.pkg)) kAllMaps.push_back(m);
    for (const auto& m : kEscMaps) if (!HasMapIn(kAllMaps, m.pkg)) kAllMaps.push_back(m);

    if (customMaps > 0 || customModes > 0)
        Log("net: custom content refreshed (+%d maps, +%d modes; total modes=%d mp=%d esc=%d)",
            customMaps, customModes, kModeCount, kMpMapCount, kEscMapCount);
}

static bool g_customContentLoaded = false;
static void EnsureCustomContentLoaded()
{
    if (!g_customContentLoaded) {
        g_customContentLoaded = true;
        RefreshCustomContentImpl();
    }
}

static std::mutex g_mapPkgCacheMu;
static std::unordered_map<std::string, bool> g_mapPkgCache;

bool MapPackageExists(const char* pkg)
{
    if (!pkg || !*pkg) return false;
    {
        std::lock_guard<std::mutex> lk(g_mapPkgCacheMu);
        auto it = g_mapPkgCache.find(pkg);
        if (it != g_mapPkgCache.end()) return it->second;
    }
    std::wstring wpkg(pkg, pkg + strlen(pkg));
    std::wstring p = ModDir() + L"..\\TransGame\\CookedPC\\" + wpkg + L".xxx";
    const bool exists = GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
    {
        std::lock_guard<std::mutex> lk(g_mapPkgCacheMu);
        if (g_mapPkgCache.size() > 512) g_mapPkgCache.clear();
        g_mapPkgCache[pkg] = exists;
    }
    return exists;
}

void EnsureMapDiscoveryLog()
{
    static bool s_checked = false;
    if (s_checked) return;
    s_checked = true;
    EnsureCustomContentLoaded();
    auto countSet = [](const MapDef* arr, int n) -> unsigned {
        unsigned c = 0;
        for (int i = 0; i < n; ++i)
            if (MapPackageExists(arr[i].pkg)) ++c;
        return c;
    };
    const unsigned foundEsc = countSet(kEscMaps.data(), kEscMapCount);
    const unsigned foundMp = countSet(kMpMaps.data(), kMpMapCount);
    const unsigned foundBoss = countSet(kBossMaps.data(), kBossMapCount);
    Log("net: maps discovered on disk: esc=%u/%d mp=%u/%d boss=%u/%d",
        foundEsc, kEscMapCount, foundMp, kMpMapCount, foundBoss, kBossMapCount);
    if (foundEsc == 0 || foundMp == 0) {
        Log("net: WARNING - missing *.xxx map files in TransGame\\CookedPC (esc=%u, mp=%u); Versus/Escalation servers cannot be joined until maps are installed",
            foundEsc, foundMp);
    }
}

const MapDef* MapListForMode(int modeIdx, int& count)
{
    EnsureCustomContentLoaded();
    int m = std::max(0, std::min(modeIdx, kModeCount - 1));
    if (kModes[m].mapSet && !_stricmp(kModes[m].mapSet, "all")) { count = (int)kAllMaps.size(); return kAllMaps.data(); }
    if (kModes[m].isEsc) { count = kEscMapCount; return kEscMaps.data(); }
    if (!strcmp(kModes[m].tag, "BRUT") || (kModes[m].mapSet && !_stricmp(kModes[m].mapSet, "boss"))) { count = kBossMapCount; return kBossMaps.data(); }
    count = kMpMapCount;
    return kMpMaps.data();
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
std::mutex g_nameMu;
std::string g_cachedSteamName;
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
std::string g_lastJoinTravelUrl;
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

std::mutex g_propMu;
std::mutex g_sdkMu;
VrNetSdkPkt g_localSdkPkt = {};
bool g_hasLocalSdkPkt = false;
bool g_localSdkDirty = false;
VrNetSdkPkt g_hostSdkPkt = {};
bool g_hasHostSdkPkt = false;
static std::atomic<bool> g_hasHostSdkPktAtomic{ false };
std::unordered_map<uint64_t, VrNetSdkPkt> g_remoteSdkPkts;
uint32_t g_hostModHash = 0;
std::string g_hostModId;
struct LocalPropOut {
    VrNetPropPkt pkt = {};
    DWORD lastSendTick = 0;
    int urgentRepeats = 0;
    bool dirty = false;
};
std::unordered_map<uint32_t, LocalPropOut> g_localProps;
std::vector<NetRemoteProp> g_remoteProps;
volatile long g_remotePropCount = 0;
uint64_t g_propTxCount = 0, g_propRxCount = 0;

VrNetBossPkt g_localBossPkt = {};
DWORD g_localBossTick = 0;
bool g_localBossValid = false;
int g_localBossUrgent = 0;
VrNetBossPkt g_netBossPkt = {};
DWORD g_netBossTick = 0;
bool g_netBossValid = false;
static std::atomic<bool> g_netBossValidAtomic{ false };
VrNetBossPkt g_localClientGrabPkt = {};
DWORD g_localClientGrabTick = 0;
bool g_localClientGrabValid = false;
int g_localClientGrabUrgent = 0;
VrNetBossPkt g_rxClientGrabPkt = {};
DWORD g_rxClientGrabTick = 0;
bool g_rxClientGrabValid = false;
VrNetBossPkt g_localClientEscapePkt = {};
int g_localClientEscapeUrgent = 0;
uint32_t g_rxClientEscapeHash = 0;
DWORD g_rxClientEscapeTick = 0;
bool g_rxClientEscapePending = false;

// Host migration (net.h): the host's plan to its clients each second (the successor it picked at random among the
// players whose game sends heartbeats, mode, map, options, the server's token); a client keeps the last plan and acts
// on it when the host leaves (the plan's kMigrNow) or goes silent: the successor hosts the server, the others seek it.
enum MigrPhase { kMigrIdle = 0, kMigrSeek = 1, kMigrJoining = 2 };
enum MigrNoteKind { kMnNone = 0, kMnSucc, kMnSeek, kMnJoin, kMnFail, kMnDone, kMnClosed, kMnBad };
struct MigrState {
    bool planValid = false;      // a client's: the host's last plan
    VrNetMigrPkt plan = {};
    DWORD planTick = 0;
    std::string planSrvIp;       // the server it came from ("" a Steam P2P join)
    int phase = kMigrIdle;       // seeking / joining the successor's server
    uint32_t token = 0;
    DWORD deadline = 0, joinAt = 0, nextSeek = 0;
    bool seekQueued = false;
    std::vector<std::string> probeIps;
    int note = kMnNone;
    DWORD noteUntil = 0;
    uint64_t succId = 0;         // the host's current pick
    DWORD ignoreUntil = 0;       // a client that left its server itself ignores that server's plans till then
};
std::mutex g_migMu;              // after g_mu / g_poseMu, never the other way
MigrState g_mig;
volatile DWORD g_migInMatchTick = 0;   // a client's last tick in a match (game thread)
// the host's (under g_mu): the server's token, kept by a successor (NetUiHost adopts it)
uint32_t g_migToken = 0, g_migAdoptToken = 0;
bool g_migReady = false;               // its map is up: the beacon and the Steam lobby show the token
uint64_t g_migTaggedLobby = 0;
volatile long g_migLeaveFlag = 0;      // kMigrNow / kMigrClosed: the host leaves, the pose thread sends the plan 3 times
volatile long g_migLeaveSent = 0;

void QueueBridgeReq(const std::string& req);

uint32_t MigrRandom()
{
    LARGE_INTEGER qp = {};
    QueryPerformanceCounter(&qp);
    uint64_t x = (uint64_t)qp.QuadPart ^ ((uint64_t)GetCurrentThreadId() << 32) ^ ((uint64_t)GetTickCount() << 13);
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return (uint32_t)(x ^ (x >> 31));
}

uint32_t MigrNewToken()
{
    uint32_t t = 0;
    while (!t) t = MigrRandom() ^ (g_hostInstanceId * 2654435761u);
    return t;
}

void MigrSetNote(int kind, DWORD ms)   // under g_migMu
{
    g_mig.note = kind;
    g_mig.noteUntil = GetTickCount() + ms;
}

// A client forgets the host's plan (it joins or hosts something else, it left the match itself)
void MigrForget(bool keepNote = true)
{
    std::lock_guard<std::mutex> lk(g_migMu);
    g_mig.planValid = false;
    g_mig.phase = kMigrIdle;
    g_mig.seekQueued = false;
    g_mig.ignoreUntil = GetTickCount() + 15000;   // the old server's plans still on the way
    if (!keepNote) g_mig.note = kMnNone;
}

// The host leaves: its clients get the plan with kMigrNow (the successor takes over) or kMigrClosed (the server ends)
// at once, before the pose socket closes. Game thread; waits for the pose thread's 3 sends (~100 ms).
void MigrHostLeaving(uint8_t flag)
{
    bool hosting = false;
    uint32_t tok = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        hosting = g_hostBeaconActive;
        tok = g_migToken;
    }
    if (!hosting || !tok) return;
    uint64_t succ = 0;
    {
        std::lock_guard<std::mutex> lk(g_migMu);
        succ = g_mig.succId;
    }
    bool steamLobby = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        steamLobby = (g_ui.role == "HOST" && g_ui.lobbyId != 0 && g_migTaggedLobby == g_ui.lobbyId);
    }
    // the old lobby (Steam hands it to a member) must not look like the successor's to the seeking clients
    if (steamLobby) QueueBridgeReq("MIGR 0");
    InterlockedExchange(&g_migLeaveSent, 0);
    InterlockedExchange(&g_migLeaveFlag, (long)flag);
    const DWORD t0 = GetTickCount();
    while (g_migLeaveSent < 3 && GetTickCount() - t0 < 400) Sleep(10);
    const long sent = g_migLeaveSent;
    InterlockedExchange(&g_migLeaveFlag, 0);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_migToken = 0;
        g_migReady = false;
        g_migTaggedLobby = 0;
    }
    {
        std::lock_guard<std::mutex> lk(g_migMu);
        g_mig.succId = 0;
    }
    Log("net: migration: the host leaves (%s, successor %016llx, %ld sends)",
        flag == kMigrClosed ? "server stopped for all" : "hand-over", (unsigned long long)succ, sent);
}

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
typedef void(__thiscall* OfflineKickArgFn_t)(void* selfPlus10, uint32_t arg);
typedef void(__thiscall* OfflineKickVoidFn_t)(void* selfPlus10);
HandleOnlineDisconnectFn_t g_origHandleOnlineDisconnect = nullptr;
OnlineSessionErrFn_t g_origLobbyOnlineErr = nullptr;
OnlineSessionErrFn_t g_origOnlineErr = nullptr;
OfflineKickArgFn_t g_origOfflineLoginKick = nullptr;
OfflineKickArgFn_t g_origOfflineClientKick = nullptr;
OfflineKickVoidFn_t g_origOfflineErrKick = nullptr;
OfflineKickVoidFn_t g_origOfflineSessionKick = nullptr;
typedef void(__thiscall* SessionRegistrantFlagFn_t)(void* self, uint32_t flag);
SessionRegistrantFlagFn_t g_origSessionRegistrantFlag = nullptr;
bool g_disconnectHookInstalled = false;
volatile DWORD g_voluntaryLeaveUntil = 0;   // user clicked "Exit to Main Menu": pass disconnect hooks through
volatile DWORD g_lobbyEntryUntil = 0;       // joining/hosting TcpNetDriver match: guard during early travel

template <typename T>
static bool NetRdVal(uintptr_t addr, T& out)
{
    if (addr < 0x10000u) return false;
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), (LPCVOID)addr, &out, sizeof(T), &got) && got == sizeof(T);
}

// `selfPlus10` in TFOC's Demonware helpers (+0x57BC70 / +0x5D7480 / +0x675300 / +0x7674D0) is Actor+0x10,
// so WorldInfo is at +0x94 (Actor+0xA4) and WorldInfo->NetMode is at +0x3E4.
static int ReadNetModeFromSelfPlus10(const void* selfPlus10)
{
    if ((uintptr_t)selfPlus10 < 0x10000u) return -1;
    uintptr_t wi = 0;
    if (!NetRdVal((uintptr_t)selfPlus10 + 0x94u, wi) || wi < 0x10000u) return -1;
    uint8_t nm = 0xFFu;
    if (!NetRdVal(wi + 0x3E4u, nm)) return -1;
    return (nm <= 3u) ? (int)nm : -1;
}

static bool ReadGWorldNetState(int* outNetMode, bool* outHasNetDriver)
{
    if (outNetMode) *outNetMode = -1;
    if (outHasNetDriver) *outHasNetDriver = false;
    const uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    if (!base) return false;
    uintptr_t gw = 0;
    if (!NetRdVal(base + kRvaGWorld, gw) || gw < 0x10000u) return false;
    uintptr_t netDrv = 0;
    if (outHasNetDriver && NetRdVal(gw + 0x158u, netDrv)) *outHasNetDriver = (netDrv >= 0x10000u);
    uintptr_t level = 0;
    if (NetRdVal(gw + 0x40u, level) && level >= 0x10000u) {
        uintptr_t actorsData = 0;
        int actorsNum = 0;
        if (NetRdVal(level + 0x28u, actorsData) && NetRdVal(level + 0x2Cu, actorsNum) &&
            actorsData >= 0x10000u && actorsNum > 0) {
            uintptr_t wi = 0;
            uint8_t nm = 0xFFu;
            if (NetRdVal(actorsData, wi) && wi >= 0x10000u && NetRdVal(wi + 0x3E4u, nm) && outNetMode && nm <= 3u)
                *outNetMode = (int)nm;
        }
    }
    return true;
}

static int LiveGameNetMode()
{
    int gwNm = -1;
    if (ReadGWorldNetState(&gwNm, nullptr) && gwNm >= 0) return gwNm;
    uintptr_t netActor = CameraPlayerPawn();
    if (!netActor) netActor = CameraPlayerController();
    if (!netActor) netActor = CameraCurrentActor();
    return EngineWorldNetMode(netActor);
}

static bool LiveGWorldHasNetDriver()
{
    bool hasDrv = false;
    ReadGWorldNetState(nullptr, &hasDrv);
    return hasDrv;
}

static bool ShouldSuppressOfflineKick(const char* kind, uint32_t rva, const void* selfPlus10)
{
    const DWORD now = GetTickCount();
    const bool entering = (g_lobbyEntryUntil != 0 && (int)(g_lobbyEntryUntil - now) > 0);
    const bool voluntary = !entering && (g_voluntaryLeaveUntil != 0 && (int)(g_voluntaryLeaveUntil - now) > 0);
    const int nmSelf = ReadNetModeFromSelfPlus10(selfPlus10);
    int nmWorld = -1;
    bool hasNetDriver = false;
    ReadGWorldNetState(&nmWorld, &hasNetDriver);
    const int nm = (nmSelf >= 0) ? nmSelf : (nmWorld >= 0 ? nmWorld : LiveGameNetMode());
    if (g_tcpPatched && !voluntary && (nm >= 2 || hasNetDriver || entering)) {
        static DWORD lastLog = 0;
        static uint32_t lastRva = 0;
        if (now - lastLog > 1500 || lastRva != rva) {
            lastLog = now;
            lastRva = rva;
            Log("net: suppressed offline Demonware %s (RVA +0x%X, netMode=%d, netDrv=%d, entering=%d)",
                kind, rva, nm, hasNetDriver ? 1 : 0, entering ? 1 : 0);
        }
        return true;
    }
    Log("net: offline Demonware %s pass-through (RVA +0x%X, voluntary=%d, netMode=%d, netDrv=%d)",
        kind, rva, voluntary ? 1 : 0, nm, hasNetDriver ? 1 : 0);
    return false;
}

void __fastcall HookOfflineLoginKick(void* selfPlus10, void*, uint32_t arg)
{
    if (ShouldSuppressOfflineKick("login-kick", kRvaOfflineLoginKick, selfPlus10)) return;
    g_origOfflineLoginKick(selfPlus10, arg);
}

void __fastcall HookOfflineClientKick(void* selfPlus10, void*, uint32_t arg)
{
    if (ShouldSuppressOfflineKick("client-kick", kRvaOfflineClientKick, selfPlus10)) return;
    g_origOfflineClientKick(selfPlus10, arg);
}

void __fastcall HookOfflineErrKick(void* selfPlus10, void*)
{
    if (ShouldSuppressOfflineKick("err-kick", kRvaOfflineErrKick, selfPlus10)) return;
    g_origOfflineErrKick(selfPlus10);
}

void __fastcall HookOfflineSessionKick(void* selfPlus10, void*)
{
    if (ShouldSuppressOfflineKick("session-kick", kRvaOfflineSessionKick, selfPlus10)) return;
    g_origOfflineSessionKick(selfPlus10);
}

static bool MatchSehPrologue(const uint8_t* p, const uint8_t* base, uint32_t sehRva)
{
    static const uint8_t kTail[9] = { 0x64, 0xA1, 0x00, 0x00, 0x00, 0x00, 0x50, 0x83, 0xEC };
    return p[0] == 0x6A && p[1] == 0xFF && p[2] == 0x68 &&
           *(const uint32_t*)(p + 3) == (uint32_t)(uintptr_t)(base + sehRva) &&
           !memcmp(p + 7, kTail, sizeof kTail);
}

// The listen server of a live MP map or post-match listen Game Lobby (UI_Lobby_m / UI_Lobby_ESC_m):
// ServerTravel switches maps in place so connected clients follow cleanly.
static bool InListenMpMap()
{
    if (LiveGameNetMode() != 2) return false;
    uintptr_t pc = CameraPlayerController();
    char path[256] = "";
    if (!pc || !ObjPath(pc, path, sizeof path)) return false;
    if (!_strnicmp(path, "MP_", 3) || !_strnicmp(path, "ESC_", 4)) return true;
    return NetIsHostingServer() && !_strnicmp(path, "UI_Lobby", 8);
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
        NetNoteVoluntaryLeave();
        int nm = LiveGameNetMode();
        bool hadBridgeSession = false;
        const bool bridgeRunning = IsBridgeRunning();
        MigrHostLeaving(kMigrNow);   // the host quits: its successor takes the server over
        {
            // A client quitting while its host still sends plans forgets them; a held kMigrNow / kMigrClosed plan or a
            // silent host (the server is gone, the engine drops to the menu) is kept for NetMigrTick.
            std::lock_guard<std::mutex> lk(g_migMu);
            if (g_mig.phase == kMigrIdle && g_mig.planValid && !(g_mig.plan.flags & (kMigrNow | kMigrClosed)) &&
                GetTickCount() - g_mig.planTick < 2500) {
                g_mig.planValid = false;
                g_mig.ignoreUntil = GetTickCount() + 15000;
                Log("net: migration: quit while the host is up, its plan dropped");
            }
        }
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

static const uint32_t kRvaOfflineNotifPopup = 0x475520u;
static const uint32_t kRvaShowNotification  = 0x97D350u;
typedef void(__thiscall* OfflineNotifPopupFn_t)(void* selfPlus10);
typedef void(__thiscall* ShowNotificationFn_t)(void* pcPlus10, uint32_t kind, const void* msgFStr, const void* titleFStr, uint32_t bFlag);
static OfflineNotifPopupFn_t g_origOfflineNotifPopup = nullptr;
static ShowNotificationFn_t  g_origShowNotification  = nullptr;

static void __fastcall HookOfflineNotifPopup(void* selfPlus10, void*)
{
    static int s_logged = 0;
    if (++s_logged <= 5) Log("net: suppressed offline login notification popup (#%d)", s_logged);
}

static bool IsSuppressedOfflineAlert(const void* msgFStr)
{
    if (!msgFStr) return false;
    struct FStrView { const wchar_t* data; int32_t num; int32_t max; };
    FStrView fs = {};
    if (!ReadMem((uintptr_t)msgFStr, &fs, sizeof(fs)) || !fs.data || fs.num <= 1 || fs.num > 1024) return false;
    std::wstring s;
    s.resize((size_t)(fs.num - 1));
    if (!ReadMem((uintptr_t)fs.data, &s[0], s.size() * sizeof(wchar_t))) return false;
    // RU: "для участия в сетевых играх необходимо войти под своим именем" / "войти под своим именем" / "недоступн"
    // EN: "must be signed in" / "online games" / "service is not available" / "not signed in"
    return s.find(L"\x0432\x043E\x0439\x0442\x0438 \x043F\x043E\x0434 \x0441\x0432\x043E\x0438\x043C \x0438\x043C\x0435\x043D\x0435\x043C") != std::wstring::npos ||
           s.find(L"\x0434\x043B\x044F \x0443\x0447\x0430\x0441\x0442\x0438\x044F \x0432 \x0441\x0435\x0442\x0435\x0432\x044B\x0445 \x0438\x0433\x0440\x0430\x0445") != std::wstring::npos ||
           s.find(L"signed in") != std::wstring::npos ||
           s.find(L"Signed in") != std::wstring::npos ||
           s.find(L"not available") != std::wstring::npos;
}

static void __fastcall HookShowNotification(void* pcPlus10, void*, uint32_t kind, const void* msgFStr, const void* titleFStr, uint32_t bFlag)
{
    if (kind == 4u && IsSuppressedOfflineAlert(msgFStr)) {
        static int s_logged = 0;
        if (++s_logged <= 5) Log("net: suppressed ShowNotification(kind=4) offline login alert (#%d)", s_logged);
        return;
    }
    if (g_origShowNotification) g_origShowNotification(pcPlus10, kind, msgFStr, titleFStr, bFlag);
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

    auto installKickHook = [&](const char* label, uint32_t rva, uint32_t sehRva, void* hook, void** orig) -> const char* {
        uint8_t* p = base + rva;
        if (!MatchSehPrologue(p, base, sehRva)) {
            Log("net: %s skipped (unexpected bytes %02X %02X %02X %02X %02X %02X at RVA +0x%X)",
                label, p[0], p[1], p[2], p[3], p[4], p[5], rva);
            return "skip";
        }
        MH_STATUS st = MH_CreateHook(p, hook, orig);
        if (st == MH_OK) st = MH_EnableHook(p);
        return (st == MH_OK) ? "ok" : "fail";
    };
    const char* sLogin = installKickHook("OfflineLoginKick", kRvaOfflineLoginKick, 0x0DB4898u,
        (void*)HookOfflineLoginKick, (void**)&g_origOfflineLoginKick);
    const char* sClient = installKickHook("OfflineClientKick", kRvaOfflineClientKick, 0x0DB4830u,
        (void*)HookOfflineClientKick, (void**)&g_origOfflineClientKick);
    const char* sErr = installKickHook("OfflineErrKick", kRvaOfflineErrKick, 0x0DB4860u,
        (void*)HookOfflineErrKick, (void**)&g_origOfflineErrKick);
    const char* sSess = installKickHook("OfflineSessionKick", kRvaOfflineSessionKick, 0x0DB48E0u,
        (void*)HookOfflineSessionKick, (void**)&g_origOfflineSessionKick);
    const char* sNotif = installKickHook("NotifPopup", kRvaOfflineNotifPopup, 0x0DB24F8u,
        (void*)HookOfflineNotifPopup, (void**)&g_origOfflineNotifPopup);
    const char* sShow = installKickHook("ShowNotif", kRvaShowNotification, 0x0D97A10u,
        (void*)HookShowNotification, (void**)&g_origShowNotification);
    Log("net: OfflineLoginKick=%s OfflineClientKick=%s OfflineErrKick=%s OfflineSessionKick=%s NotifPopup=%s ShowNotif=%s",
        sLogin, sClient, sErr, sSess, sNotif, sShow);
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

static void WriteMuzzleRetSafe(void* parms, int retOff, const float muzW[3], int& logged)
{
    __try {
        float* retV = (float*)((uint8_t*)parms + (retOff >= 0 ? retOff : 0));
        if (logged < 5) {
            logged++;
            Log("net: GetMuzzleLocation override (ret+%d): orig=(%.1f %.1f %.1f) -> muz=(%.1f %.1f %.1f)",
                retOff, retV[0], retV[1], retV[2], muzW[0], muzW[1], muzW[2]);
        }
        retV[0] = muzW[0]; retV[1] = muzW[1]; retV[2] = muzW[2];
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void __fastcall HookProcessEvent(void* obj, void*, void* func, void* parms, void* result)
{
    NativeUiPump(obj, func);
    if (BossModeShouldSuppressServerMove((uintptr_t)obj, (uintptr_t)func)) return;
    if (BodyIsBruticus() && VRKickPhase() <= 0.001f && obj && func && parms) {
        static uintptr_t s_fnDestOnCol = 0, s_fnActorBump = 0, s_fnActorTouch = 0, s_clsDestBase = 0, s_clsDestWorld = 0;
        static int s_oColOther = 0;
        static DWORD s_colAt = 0;
        uintptr_t curColWorld = PullWorld();
        if (!s_clsDestBase || curColWorld != s_clsDestWorld) {
            DWORD nowC = GetTickCount();
            if (!s_colAt || nowC - s_colAt > 3000u) {
                s_colAt = nowC;
                s_clsDestWorld = curColWorld;
                s_clsDestBase = FindObject("HM_Engine.HmDestructibleActorBase");
                s_fnDestOnCol = FindObject("HM_Engine.HmDestructibleActorBase.OnCollision");
                s_fnActorBump = FindObject("Engine.Actor.Bump");
                s_fnActorTouch = FindObject("Engine.Actor.Touch");
                if (s_fnDestOnCol) {
                    int off = EngineFuncParamOffset(s_fnDestOnCol, "Other");
                    if (off < 0) off = EngineFuncParamOffset(s_fnDestOnCol, "HitActor");
                    s_oColOther = (off >= 0) ? off : 0;
                }
            }
        }
        uintptr_t f = (uintptr_t)func, o = (uintptr_t)obj;
        if (s_clsDestBase &&
            (f == s_fnDestOnCol || f == s_fnActorBump || f == s_fnActorTouch) &&
            (f == s_fnDestOnCol || IsA(o, s_clsDestBase))) {
            uintptr_t other = *(uintptr_t*)((uint8_t*)parms + (f == s_fnDestOnCol ? s_oColOther : 0));
            uintptr_t fp = CameraPlayerPawn();
            if (fp && other == fp) return;
        }
    }
    if (g_asTraceActive) {
        if (GetTickCount() > g_asTraceUntil) g_asTraceActive = false;
        else if (AsTraceCall(obj, func, parms, result)) return;
    }
    if (NativeUiProcessEvent(obj, func, parms, result)) return;
    // Fast-path intercept for TnWeapon::GetMuzzleLocation so projectiles/tracers spawn at the exact live 3D VR barrel tip!
    {
        static uint32_t s_getMuzFnName = 0;
        static int s_getMuzRetOff = -2;
        static int s_getMuzLogged = 0;
        static DWORD s_getMuzTryAt = 0;
        if (func && parms) {
            if (s_getMuzFnName == 0) {
                DWORD nowM = GetTickCount();
                if (!s_getMuzTryAt || nowM - s_getMuzTryAt >= 2000u) {
                    s_getMuzTryAt = nowM ? nowM : 1u;
                    uintptr_t fnObj = FindObject("TransGame.TnWeapon.GetMuzzleLocation");
                    if (fnObj) {
                        s_getMuzFnName = ReadU32(fnObj + 0x04);
                        s_getMuzRetOff = PropOffset("TransGame.TnWeapon.GetMuzzleLocation.ReturnValue");
                        if (s_getMuzRetOff < 0) s_getMuzRetOff = 0;
                    }
                }
            }
            if (s_getMuzFnName != 0 && *(const uint32_t*)((const uint8_t*)func + 0x04) == s_getMuzFnName) {
                g_origProcessEvent(obj, func, parms, result);
                float muzW[3] = {};
                if (BodyWeaponMuzzleWorld(muzW)) {
                    uintptr_t pawn = CameraFirstPersonPawn();
                    static int oPawnWep = -2;
                    if (oPawnWep == -2) oPawnWep = PropOffset("Engine.Pawn.weapon");
                    uintptr_t curWep = (pawn && oPawnWep > 0) ? ReadU32(pawn + oPawnWep) : 0;
                    if (curWep && ((uintptr_t)obj == curWep || ObjOuter((uintptr_t)obj) == curWep)) {
                        WriteMuzzleRetSafe(parms, s_getMuzRetOff, muzW, s_getMuzLogged);
                    }
                }
                return;
            }
        }
    }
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
    if (ShouldSuppressOfflineKick("DisconnectFront", kRvaFn71C710, nullptr)) return;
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

uint64_t ProcCreateTime(HANDLE h)
{
    FILETIME c = {}, e = {}, k = {}, u = {};
    if (!h || !GetProcessTimes(h, &c, &e, &k, &u)) return 0;
    return ((uint64_t)c.dwHighDateTime << 32) | c.dwLowDateTime;
}

// Bridges left over by a game that is gone (killed / crashed before NetShutdown sent QUIT; old bridges don't watch
// their game): such a bridge holds the control port, so ours quits at start ("Ctrl: failed to bind") and Steam shows
// Spacewar only for a moment. A bridge is an orphan when its parent process is gone, isn't TFOC.exe, or is a newer
// process with a reused id; a live TFOC.exe's bridge (another game on this PC) is left alone.
int KillOrphanBridges(DWORD keepPid)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    std::vector<PROCESSENTRY32W> all;
    PROCESSENTRY32W pe = { sizeof(pe) };
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) all.push_back(pe);
    CloseHandle(snap);
    int killed = 0;
    for (const PROCESSENTRY32W& b : all) {
        if (_wcsicmp(b.szExeFile, L"tfocvr_steam_bridge.exe") || b.th32ProcessID == keepPid) continue;
        HANDLE hb = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE, FALSE, b.th32ProcessID);
        if (!hb) continue;
        const uint64_t bornB = ProcCreateTime(hb);
        bool parentOk = false;
        for (const PROCESSENTRY32W& p : all) {
            if (p.th32ProcessID != b.th32ParentProcessID || _wcsicmp(p.szExeFile, L"TFOC.exe")) continue;
            HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p.th32ProcessID);
            DWORD code = 0;
            parentOk = hp && GetExitCodeProcess(hp, &code) && code == STILL_ACTIVE && ProcCreateTime(hp) <= bornB;
            if (hp) CloseHandle(hp);
        }
        if (!parentOk) {
            const BOOL t = TerminateProcess(hb, 0);
            if (t) WaitForSingleObject(hb, 1000);
            Log("net: steam bridge pid %lu has no game (parent pid %lu gone): %s", b.th32ProcessID,
                b.th32ParentProcessID, t ? "ended" : "could not end it");
            killed += t ? 1 : 0;
        }
        CloseHandle(hb);
    }
    return killed;
}

// The bridge dies with this game even when the game is killed or crashes: a kill-on-close job holds it (its handle
// closes with the game), and the bridge watches its --parent too
HANDLE BridgeJob()
{
    static HANDLE job = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        job = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (job && !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li))) {
            CloseHandle(job);
            job = nullptr;
        }
        if (!job) Log("net: no job object for the steam bridge (err %lu)", GetLastError());
    }
    return job;
}

bool EnsureBridgeStarted()
{
    static int s_noBridge = -1;
    if (s_noBridge < 0) {
        char env[8] = {};
        s_noBridge = (GetEnvironmentVariableA("TFOCVR_NO_BRIDGE", env, sizeof env) > 0 && env[0] == '1') ? 1 : 0;
        if (s_noBridge) Log("net: steam bridge disabled by TFOCVR_NO_BRIDGE=1 (LAN/Direct-IP mode)");
    }
    if (s_noBridge) return false;
    {
        std::lock_guard<std::mutex> lk(g_bridgeMu);
        if (g_bridgeProc) {
            DWORD code = 0;
            if (GetExitCodeProcess(g_bridgeProc, &code) && code == STILL_ACTIVE) return true;
            CloseHandle(g_bridgeProc);
            g_bridgeProc = nullptr;
            if (GetTickCount() - g_bridgeStartTick < 5000) {
                // exit 1: the control port is held - by an orphaned bridge most likely, ended here
                if (code == 1 && KillOrphanBridges(0)) Log("net: steam bridge: an orphaned bridge held port %d",
                                                           g_cfg.netControlPort);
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
    swprintf_s(cmd, L"\"%ls\" --appid %d --ctrl-port %d --game-port %d --tunnel-port %d --pose-port %d --parent %lu --token %S",
               exe.c_str(), g_cfg.netSteamAppId, g_cfg.netControlPort, g_cfg.netGamePort, g_cfg.netTunnelPort,
               g_cfg.netBridgePosePort, GetCurrentProcessId(), g_bridgeToken.c_str());
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(exe.c_str(), cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                        dir.c_str(), &si, &pi)) {
        Log("net: failed to start steam bridge (err %lu)", GetLastError());
        return false;
    }
    HANDLE job = BridgeJob();
    if (job && !AssignProcessToJobObject(job, pi.hProcess))
        Log("net: steam bridge not put in the job (err %lu): its --parent watch ends it with the game", GetLastError());
    ResumeThread(pi.hThread);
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
    if (!name.empty()) {
        g_ui.steamName = name;
        std::lock_guard<std::mutex> nlk(g_nameMu);
        g_cachedSteamName = name;
    }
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
                info.migr = (uint32_t)strtoul(ExtractField(ln, "migr").c_str(), nullptr, 10);
                {
                    std::string m = ExtractField(ln, "mod");
                    if (!m.empty() && m != "-" && m != "?") info.modId = m;
                    info.modHash = (uint32_t)strtoul(ExtractField(ln, "mhash").c_str(), nullptr, 16);
                }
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

static std::string GameRulesForModeTag(const char* tag)
{
    if (!tag || !*tag) return "";
    const char* lookupTag = !_stricmp(tag, "BRUT") ? "TDM" : tag;
    if (ObjCount() > 0) {
        char cdoPath[96];
        _snprintf_s(cdoPath, _TRUNCATE, "TransGame.Default__TnOnlineGameSettings%s", lookupTag);
        uintptr_t cdo = FindObject(cdoPath);
        if (cdo && IsLiveObject(cdo)) {
            static int oRules = -2;
            if (oRules == -2) {
                oRules = EngineFindPropOnClass(ObjClass(cdo), "GameRules", "ArrayProperty");
                if (oRules < 0) oRules = 0xBC;   // verified in TnOnlineGameSettingsBase::GetMapURL (0x713edf)
            }
            if (oRules >= 0) {
                struct { uint32_t data; int32_t num; int32_t max; } arr = {};
                if (ReadMem(cdo + oRules, &arr, sizeof(arr)) && arr.data >= 0x10000u && arr.num > 0 && arr.num <= 32) {
                    std::string out;
                    for (int32_t i = 0; i < arr.num; ++i) {
                        uint32_t clsPtr = ReadU32(arr.data + (uintptr_t)i * 4u);
                        if (!clsPtr || !IsLiveObject(clsPtr)) continue;
                        char pbuf[160] = "";
                        if (!ObjPath(clsPtr, pbuf, sizeof(pbuf)) || !strstr(pbuf, "TnGameRules")) continue;
                        if (!out.empty()) out.push_back(',');
                        out += pbuf;
                    }
                    if (!out.empty()) return out;
                }
            }
        }
    }
    if (!_stricmp(tag, "TDM") || !_stricmp(tag, "BRUT"))
        return "TransGame.TnGameRules_ScoreKillsTDM,TransGame.TnGameRules_TrackKillsMP,TransGame.TnGameRules_ReportGameProgressTime,TransGame.TnGameRules_ReportGameProgressKills";
    if (!_stricmp(tag, "DM"))
        return "TransGame.TnGameRules_ScoreKillsDM,TransGame.TnGameRules_TrackKillsMP,TransGame.TnGameRules_ReportGameProgressTime,TransGame.TnGameRules_ReportGameProgressKills";
    if (!_stricmp(tag, "DOM"))
        return "TransGame.TnGameRules_ScoreDomination,TransGame.TnGameRules_ScoreKillsDOM,TransGame.TnGameRules_TrackKillsMP,TransGame.TnGameRules_ReportGameProgressTime,TransGame.TnGameRules_ReportGameProgressPoints";
    if (!_stricmp(tag, "CTF"))
        return "TransGame.TnGameRules_ScoreCTF,TransGame.TnGameRules_ScoreKillsMP,TransGame.TnGameRules_TrackKillsMP,TransGame.TnGameRules_ReportGameProgressTime,TransGame.TnGameRules_ReportGameProgressPointsLow";
    if (!_stricmp(tag, "HH"))
        return "TransGame.TnGameRules_ScoreHH,TransGame.TnGameRules_TrackKillsMP,TransGame.TnGameRules_ReportGameProgressTime,TransGame.TnGameRules_ReportGameProgressPointsHigh";
    if (!_stricmp(tag, "SV"))
        return "TransGame.TnGameRules_CompetitiveScoring,TransGame.TnGameRules_TrackKills";
    return "";
}

std::string UrlEncodeName(const std::string& s)
{
    std::string out;
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
            out.push_back((char)c);
        } else if (c == ' ') {
            out += "%20";
        } else if (c >= 0x80) {
            out.push_back((char)c); // pass UTF-8 bytes directly (UE3 FURL accepts non-delimiter bytes)
        }
    }
    return out;
}

std::string NameUrlOption()
{
    std::string n = NetGetPlayerName();
    if (n.empty()) return {};
    std::string enc = UrlEncodeName(n);
    return enc.empty() ? std::string() : ("?Name=" + enc);
}

std::string BuildTravelUrl(int modeIdx, int mapIdx)
{
    int m = std::max(0, std::min(modeIdx, kModeCount - 1));
    int cnt = 0;
    const MapDef* maps = MapListForMode(m, cnt);
    int mi = std::max(0, std::min(mapIdx, cnt - 1));
    const NetHostOptions o = HostOptions();
    const std::string gameRules = GameRulesForModeTag(kModes[m].tag);
    const std::string nameOpt = NameUrlOption();
    char buf[1024];
    if (!strcmp(kModes[m].tag, "BRUT")) {
        std::string grOpt = gameRules.empty() ? std::string() : ("?GameRules=" + gameRules);
        const int limitSec = o.timeLimit > 0 ? std::max(60, std::min(14400, o.timeLimit * 60)) : 360;
        const int pts = o.pointsToWin > 0 ? o.pointsToWin : 999;
        _snprintf_s(buf, _TRUNCATE, "%s?Game=TransContent.TnVersusGame?GameModeTag=TDM?GameTeamStatus=3?MaxPlayers=%d%s?TimeLimit=%d?PointsToWin=%d%s%s?listen",
                    maps[mi].pkg, kModes[m].maxPlayers, grOpt.c_str(), limitSec, pts, o.bossSelection ? "?BossRot=1" : "", nameOpt.c_str());
    } else {
        // TFOC InitGame/GetMapURL passes GameRules + TimeLimit in seconds (PC-TransGame.ini TimeLimits=600,900,1200)
        std::string rules;
        if (!gameRules.empty()) rules += "?GameRules=" + gameRules;
        if (!kModes[m].isEsc) {
            if (o.timeLimit > 0) rules += "?TimeLimit=" + std::to_string(o.timeLimit * 60);
            if (o.pointsToWin > 0) rules += "?PointsToWin=" + std::to_string(o.pointsToWin);
        }
        _snprintf_s(buf, _TRUNCATE, "%s?Game=%s?GameModeTag=%s?GameTeamStatus=%d?MaxPlayers=%d%s%s%s%s",
                    maps[mi].pkg, kModes[m].gameClass, kModes[m].tag, kModes[m].teamStatus,
                    EffectiveMaxPlayers(m, o), rules.c_str(), TeamUrlOption(kModes[m].tag).c_str(),
                    nameOpt.c_str(), kModes[m].listen ? "?listen" : "");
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
    int maxPlayers = 4, members = 0, peers = 0, access = 0;
    uint32_t migTok = 0;
    bool migReady = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        // "IP only": the LAN query gets no answer, but a migrating client's query with the server's token does
        access = g_hostAccess;
        migTok = g_migToken;
        migReady = g_migReady;
        active = g_hostBeaconActive && (access < 2 || (migTok && migReady));
        modeTag = g_hostModeTag;
        mapPkg = g_hostMapPkg;
        maxPlayers = g_hostMaxPlayers;
        steamName = g_ui.steamName;
        members = g_ui.members;
        peers = g_ui.peers;
    }
    EnsureHostBeaconSocket(active);
    if (!active || g_beaconSock == INVALID_SOCKET) return;

    std::string hostName = SanitizeQuotes(NetGetPlayerName(), 40);
    if (hostName.empty()) hostName = SanitizeQuotes(steamName, 40);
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
        while (*p == ' ' || *p == '\t') ++p;
        const uint32_t askTok = (uint32_t)strtoul(p, nullptr, 10);   // a migrating client's: the server's token
        if (access >= 2 && !(migTok && migReady && askTok == migTok)) continue;
        char migField[24] = "";
        if (migTok && migReady) _snprintf_s(migField, _TRUNCATE, " migr=%u", migTok);
        char modField[64] = "";
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (!g_hostModId.empty()) {
                _snprintf_s(modField, _TRUNCATE, " mod=%s mhash=%08X", g_hostModId.c_str(), (unsigned)g_hostModHash);
            }
        }
        char reply[512];
        int rlen = _snprintf_s(reply, _TRUNCATE,
            "TFOCVR_A tok=%s sid=%u%s%s name=\"%s\" mode=%s map=%s players=%d max=%d port=%d",
            tok.c_str(), g_hostInstanceId, migField, modField, hostName.c_str(),
            modeTag.empty() ? "SV" : modeTag.c_str(),
            mapPkg.empty() ? "ESC_Ark_BASE_m" : mapPkg.c_str(),
            players, std::max(1, maxPlayers), g_cfg.netGamePort);
        if (rlen > 0) sendto(g_beaconSock, reply, rlen, 0, (const sockaddr*)&from, flen);
    }
}

// the subnet broadcast address of each IPv4 adapter that is up (loopback and point-to-point /32 left out)
std::vector<in_addr> SubnetBroadcasts(SOCKET s)
{
    std::vector<in_addr> v;
    INTERFACE_INFO ii[32] = {};
    DWORD got = 0;
    if (WSAIoctl(s, SIO_GET_INTERFACE_LIST, nullptr, 0, ii, sizeof(ii), &got, nullptr, nullptr) != 0) return v;
    for (DWORD i = 0; i < got / sizeof(INTERFACE_INFO) && i < 32; i++) {
        const u_long f = ii[i].iiFlags;
        if (!(f & IFF_UP) || (f & IFF_LOOPBACK)) continue;
        const uint32_t a = ii[i].iiAddress.AddressIn.sin_addr.s_addr, m = ii[i].iiNetmask.AddressIn.sin_addr.s_addr;
        if (!a || !m || m == 0xFFFFFFFFu) continue;
        in_addr b = {};
        b.s_addr = a | ~m;
        bool dup = false;
        for (const in_addr& x : v) dup = dup || x.s_addr == b.s_addr;
        if (!dup) v.push_back(b);
    }
    return v;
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
    uint32_t migr = 0;
    std::string modId;
    uint32_t modHash = 0;
};

// extraIps: a migrating client's probes (the successor's address); migrTok: the server's token in the query, so a
// successor serving "IP only" answers it too
void RunUnifiedRefresh(const std::vector<std::string>* extraIps = nullptr, uint32_t migrTok = 0)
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
        int qlen = migrTok ? _snprintf_s(qbuf, _TRUNCATE, "TFOCVR_Q %u %u", tokNum, migrTok)
                           : _snprintf_s(qbuf, _TRUNCATE, "TFOCVR_Q %u", tokNum);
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
        // 255.255.255.255 leaves by one network adapter only: each adapter's own subnet broadcast as well (a VPN LAN
        // such as Radmin / Hamachi / ZeroTier, a second network card)
        {
            static std::string s_lastNets;
            std::string nets;
            for (const in_addr& b : SubnetBroadcasts(ps)) {
                sendProbe(b);
                char ipStr[32] = "";
                inet_ntop(AF_INET, &b, ipStr, sizeof(ipStr));
                nets += nets.empty() ? ipStr : std::string(", ") + ipStr;
            }
            if (nets != s_lastNets) {
                s_lastNets = nets;
                Log("net: LAN query to 255.255.255.255 and the adapters' broadcasts: %s",
                    nets.empty() ? "(none found)" : nets.c_str());
            }
        }
        if (extraIps) {
            for (const auto& ip : *extraIps) {
                in_addr a = {};
                if (inet_pton(AF_INET, ip.c_str(), &a) == 1 && a.s_addr != aLoop.s_addr) sendProbe(a);
            }
        }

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

        while (GetTickCount() - tSent < 600) {   // (a VPN LAN or Wi-Fi answers in 100-300 ms)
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
                rep.migr = (uint32_t)strtoul(ExtractField(ln, "migr").c_str(), nullptr, 10);
                {
                    std::string m = SanitizeTokenField(ExtractField(ln, "mod"), 24, true);
                    if (m != "-" && m != "?") rep.modId = m;
                    rep.modHash = (uint32_t)strtoul(ExtractField(ln, "mhash").c_str(), nullptr, 16);
                }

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
            e.isLocalSelf = (g_ui.role == "HOST" && g_ui.lobbyId != 0 && lb.lobbyId == g_ui.lobbyId);
            e.migr = lb.migr;
            e.modId = lb.modId;
            e.modHash = lb.modHash;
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
            e.migr = r.migr;
            e.modId = r.modId;
            e.modHash = r.modHash;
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
                e.migr = matched->migr;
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
            Log("net: server[%d] src=%s name=\"%s\" mode=%s map=%s addr=%s players=%d/%d ping=%d online=%d self=%d migr=%u",
                (int)idx, sn, s.name.c_str(), s.mode.c_str(), s.map.c_str(), s.address.c_str(),
                s.players, s.maxPlayers, s.pingMs, s.online ? 1 : 0, s.isLocalSelf ? 1 : 0, s.migr);
        }
    }
}

void RunMigrSeek();   // below: a migrating client looks for its successor's server (NetThread)

DWORD WINAPI NetThread(LPVOID)
{
    WSADATA wsa = {};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    DWORD lastPing = 0;
    bool bridgeBlocked = false;
    // Steam (Spacewar) from the game's start, not from the first multiplayer menu: an orphaned bridge ended first
    KillOrphanBridges(0);
    bool ensureTried = g_cfg.netSteamAppId > 0 && EnsureBridgeStarted();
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
        if (req == "MIGR_SEEK") {
            if (!bridgeBlocked) EnsureBridgeStarted();
            RunMigrSeek();
            lastPing = GetTickCount();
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
        // JoinLobby waits up to 7 s inside the bridge.
        bool ok = SendBridgeCmd(sendStr, resp, req.empty() ? 200 : req == "SELFTEST" ? 15000 :
                                req.rfind("JOIN ", 0) == 0 ? 8500 : 3500);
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
            // Another bridge (not ours: another token) holds the UDP control port. An orphan is ended and ours
            // started again; a live game's bridge (another TFOC on this PC) blocks ours: stop respawning duplicates
            const int ended = KillOrphanBridges(0);
            {
                std::lock_guard<std::mutex> lk(g_bridgeMu);
                if (g_bridgeProc) { CloseHandle(g_bridgeProc); g_bridgeProc = nullptr; }
                if (ended) g_bridgeQuickExits = 0;
            }
            ensureTried = true;
            bridgeBlocked = !ended;
            if (ended) EnsureBridgeStarted();
            Log("net: the control port %d answers with another token: %s", g_cfg.netControlPort,
                ended ? "an orphaned bridge ended, ours started" : "another game's bridge, Steam off here");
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
        Log("net: bridge \"%s\" -> %.256s", req.c_str(), resp.c_str());
        ApplyStatusResponse(resp);
        if (req.rfind("JOIN ", 0) == 0) {
            std::string addr = ExtractField(resp, "addr");
            auto parseLoopbackTunnel = [](const std::string& s) -> bool {
                if (s.rfind("127.0.0.1:", 0) != 0) return false;
                const char* pstr = s.c_str() + 10;
                if (!*pstr) return false;
                char* end = nullptr;
                unsigned long pt = strtoul(pstr, &end, 10);
                return end != pstr && *end == '\0' && pt >= 1024 && pt <= 65535;
            };
            if (resp.rfind("OK ", 0) == 0 && parseLoopbackTunnel(addr)) {
                NetSetTcpDriver(true);
                NetProtectLobbyEntry(25000);
                NativeUiNoteJoin();   // netui watches the connection: no answer -> cancelled
                std::string joinMode;
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    joinMode = g_joinModeTag;
                }
                const std::string travelUrl = addr + TeamUrlOption(joinMode) + NameUrlOption();
                {
                    std::lock_guard<std::mutex> lk(g_poseMu);
                    g_lastJoinTravelUrl = travelUrl;
                }
                GfxQueueClientTravel(travelUrl.c_str());
                Log("net: Steam tunnel ready, queued client travel to %s", addr.c_str());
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
    if (p.magic != kVrPoseMagic || (p.version != 1 && p.version != 2)) return false;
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
    if (p.version == 1) {
        p.pelvisYawRad = p.bodyYawRad;
        p.chestYawRad = p.bodyYawRad;
        p.extFlags = 0;
        p.version = 2;
    } else {
        if (!isfinite(p.pelvisYawRad) || !isfinite(p.chestYawRad)) return false;
        p.pelvisYawRad = remainderf(p.pelvisYawRad, 6.2831853f);
        p.chestYawRad = remainderf(p.chestYawRad, 6.2831853f);
        p.extFlags &= 0xFFu;
    }
    p.flags &= 0xFFu;
    return true;
}

bool ValidateAndSanitizePropPkt(VrNetPropPkt& p)
{
    if (p.magic != kVrPropMagic || p.version != 2) return false;
    if (p.state < kVrPropFly || p.state > kVrPropBreak || !p.propId) return false;
    for (int i = 0; i < 3; ++i) {
        if (!isfinite(p.home[i]) || !isfinite(p.pos[i]) || !isfinite(p.vel[i])) return false;
        if (fabsf(p.home[i]) > 500000.0f || fabsf(p.pos[i]) > 500000.0f) return false;
        p.vel[i] = std::min(std::max(p.vel[i], -5000.0f), 5000.0f);
        if (!isfinite(p.scale3D[i]) || p.scale3D[i] <= 0.01f) p.scale3D[i] = 1.0f;
        p.scale3D[i] = std::min(std::max(p.scale3D[i], 0.05f), 50.0f);
    }
    if (!isfinite(p.boundsRad) || p.boundsRad <= 0.5f) p.boundsRad = 32.0f;
    p.boundsRad = std::min(std::max(p.boundsRad, 4.0f), 2000.0f);
    if (p.meshKind > kVrPropMeshFractured) p.meshKind = kVrPropMeshNone;
    p.flags &= 0x07u;
    return true;
}

static bool ValidateAndSanitizeBossPkt(VrNetBossPkt& b)
{
    if (b.magic != kVrBossMagic || (b.version != 1 && b.version != 2)) return false;
    if (b.phase > kBossBruticusWin) return false;
    if (!isfinite(b.bossHp) || !isfinite(b.bossHpMax) || !isfinite(b.bossShield) || !isfinite(b.bossShieldMax)) return false;
    if (b.bossHp < 0.0f || b.bossHpMax < 0.0f || b.bossShield < 0.0f || b.bossShieldMax < 0.0f) return false;
    b.bossHpMax = std::min(std::max(b.bossHpMax, 1.0f), 100000.0f);
    b.bossHp = std::min(b.bossHp, b.bossHpMax * 2.0f);
    b.bossShieldMax = std::min(std::max(b.bossShieldMax, 0.0f), 50000.0f);
    b.bossShield = std::min(b.bossShield, std::max(b.bossShieldMax * 2.0f, 50000.0f));
    if (b.timeLeftSec > 14400) b.timeLeftSec = 14400;
    if (b.timeTotalSec > 14400) b.timeTotalSec = 14400;
    if (b.huntersAlive > 16) b.huntersAlive = 16;
    if (b.huntersTotal > 16) b.huntersTotal = 16;
    if (b.version == 1) {
        b.version = 2;
        b.flags &= (kVrBossRotation | kVrBossGrabbing);
        b.armorIntactMask = 0x7Fu;
        b.armorPlateCount = 7;
        b.armorStageMask = 0;
        b.roundCount = 1;
        b.grabVictimHash = 0;
        b.grabPos[0] = b.grabPos[1] = b.grabPos[2] = 0.0f;
        memset(b.reserved, 0, sizeof(b.reserved));
    } else {
        b.flags &= (kVrBossRotation | kVrBossGrabbing | kVrBossClientGrab | kVrBossFiringFlame | kVrBossShieldActive | kVrBossClientEscape);
        b.armorIntactMask &= 0x7Fu;
        b.armorStageMask &= 0x3FFFu;
        uint8_t cnt = 0;
        uint16_t sanitizedStages = 0;
        for (int i = 0; i < 7; ++i) {
            const bool intact = (b.armorIntactMask & (1u << i)) != 0;
            if (intact) ++cnt;
            uint16_t st = (uint16_t)((b.armorStageMask >> (2 * i)) & 3u);
            if (!intact) st = 3u;
            else if (st == 3u) st = 2u;
            sanitizedStages |= (uint16_t)(st << (2 * i));
        }
        b.armorPlateCount = cnt;
        b.armorStageMask = sanitizedStages;
        for (int i = 0; i < 3; ++i) {
            if (!isfinite(b.grabPos[i])) return false;
            b.grabPos[i] = std::min(std::max(b.grabPos[i], -200000.0f), 200000.0f);
        }
    }
    b.bossName[23] = 0;
    for (int i = 0; i < 23 && b.bossName[i]; ++i) {
        unsigned char c = (unsigned char)b.bossName[i];
        if (c < 0x20 || c >= 0x7F) b.bossName[i] = '?';
    }
    return true;
}

// Channel 2 queues & peer name table for Voice ('TVRV'), Text Chat ('TVRT'), Nickname ('TVRN'), Lobby ('TVRL')
static std::mutex g_ch2ExtraMu;
static std::deque<VrNetVoicePkt> g_voiceTxQ;
static std::deque<VrNetTextPkt>  g_textTxQ;
static std::deque<VrNetNamePkt>  g_nameTxQ;
static std::deque<VrNetLobbyPkt> g_lobbyTxQ;
static std::map<uint64_t, std::string> g_peerNames;
static std::mutex g_voiceCtxMu;
static float g_vcHeadPos[3] = {};
static float g_vcHeadRight[3] = { 0.0f, 1.0f, 0.0f };
static int   g_vcTeamId = 255;
static bool  g_vcInLobby = false;

void (*g_onTextChatRx)(const VrNetTextPkt&) = nullptr;
void (*g_onLobbySyncRx)(const VrNetLobbyPkt&) = nullptr;

DWORD WINAPI NetPoseThread(LPVOID)
{
    VoiceStart();
    TextChatInit();
    ProgressionInit();
    WSADATA wsa = {};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET ps = INVALID_SOCKET;
    bool sockIsHost = false;
    std::unordered_map<uint64_t, LanPosePeer> lanPeers;
    DWORD lastSendTick = 0, lastPruneTick = 0;
    uint16_t txSeq = 0, propTxSeq = 0;
    // host migration: the host's candidates (the players whose game sends the heartbeat), by sender id
    struct MigrPeer { sockaddr_in addr; DWORD lastTick; bool steam; };
    std::unordered_map<uint64_t, MigrPeer> migPeers;
    DWORD lastPlanTick = 0, lastBeatTick = 0;
    uint16_t migSeq = 0;
    bool loggedPoseTx = false, loggedPoseRx = false, loggedPropTx = false, loggedPropRx = false;
    bool loggedBeatTx = false, loggedBeatRx = false;

    auto reopenSocket = [&](bool asHost) {
        if (ps != INVALID_SOCKET) { closesocket(ps); ps = INVALID_SOCKET; }
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) return;
        BOOL reuse = TRUE;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
        int bufSz = 256 * 1024;
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char*)&bufSz, sizeof(bufSz));
        setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char*)&bufSz, sizeof(bufSz));
        BOOL connReset = FALSE;
        DWORD bytesRet = 0;
        WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12), &connReset, sizeof(connReset), nullptr, 0, &bytesRet, nullptr, nullptr);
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
        migPeers.clear();
        lanPeers.clear();
        lastBeatTick = 0;
    };

    double lastSendSec = 0.0;
    while (!g_stop) {
        const double nowSec = NetNowSec();
        bool hostActive = false, bridgeOnline = false;
        std::string role;
        uint64_t steamId = 0;
        uint32_t migToken = 0;
        int migAccess = 0;
        std::string migMode, migMap;
        bool migSteamLobby = false;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            hostActive = g_hostBeaconActive;
            bridgeOnline = g_ui.bridgeOnline;
            role = g_ui.role;
            steamId = g_ui.steamId;
            migToken = g_migToken;
            migAccess = g_hostAccess;
            migMode = g_hostModeTag;
            migMap = g_hostMapPkg;
            migSteamLobby = (role == "HOST" && g_ui.lobbyId != 0);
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

        // Send a channel-2 packet to all known LAN/Direct-IP peers (both pose-sending VR clients and beat-only -flat clients).
        auto sendToLanPeers = [&](const void* data, int len, bool hasSkip, uint64_t skipKey) -> bool {
            bool any = false;
            for (const auto& kv : lanPeers) {
                if (hasSkip && kv.first == skipKey) continue;
                sendto(ps, (const char*)data, len, 0, (const sockaddr*)&kv.second.addr, sizeof(kv.second.addr));
                any = true;
            }
            for (const auto& kv : migPeers) {
                if (kv.second.steam || now - kv.second.lastTick > 10000) continue;
                const uint64_t mk = ((uint64_t)kv.second.addr.sin_addr.s_addr << 16) | (uint64_t)kv.second.addr.sin_port;
                if ((hasSkip && mk == skipKey) || lanPeers.find(mk) != lanPeers.end()) continue;
                sendto(ps, (const char*)data, len, 0, (const sockaddr*)&kv.second.addr, sizeof(kv.second.addr));
                any = true;
            }
            return any;
        };

        auto sendToBridgePose = [&](const void* data, int len) -> bool {
            if (!bridgeOnline || role.empty() || role == "IDLE") return false;
            sockaddr_in bdst = {};
            bdst.sin_family = AF_INET;
            bdst.sin_port = htons((uint16_t)g_cfg.netBridgePosePort);
            inet_pton(AF_INET, "127.0.0.1", &bdst.sin_addr);
            sendto(ps, (const char*)data, len, 0, (const sockaddr*)&bdst, sizeof(bdst));
            return true;
        };

        auto dispatchLocalCh2 = [&](const void* data, int len) -> bool {
            bool any = sendToBridgePose(data, len);
            if (hostActive) {
                if (sendToLanPeers(data, len, false, 0)) any = true;
            } else if (!curSrvIp.empty()) {
                in_addr ip = {};
                if (inet_pton(AF_INET, curSrvIp.c_str(), &ip) == 1) {
                    sockaddr_in dst = {};
                    dst.sin_family = AF_INET;
                    dst.sin_port = htons((uint16_t)g_cfg.netPosePort);
                    dst.sin_addr = ip;
                    sendto(ps, (const char*)data, len, 0, (const sockaddr*)&dst, sizeof(dst));
                    any = true;
                }
            }
            return any;
        };

        auto acceptClientSrc = [&](const sockaddr_in& from, bool fromBridge) -> bool {
            if (hostActive || fromBridge) return true;
            in_addr srvIn = {};
            return !curSrvIp.empty() && inet_pton(AF_INET, curSrvIp.c_str(), &srvIn) == 1 &&
                   from.sin_addr.s_addr == srvIn.s_addr && ntohs(from.sin_port) == (uint16_t)g_cfg.netPosePort;
        };

        auto registerLanPeer = [&](uint64_t pKey, const sockaddr_in& from, uint64_t senderId, bool checkRate) -> bool {
            auto pit = lanPeers.find(pKey);
            if (pit == lanPeers.end()) {
                if (lanPeers.size() >= 16) return false;
                for (const auto& kv : lanPeers) if (kv.second.boundSenderId == senderId) return false;
                lanPeers.emplace(pKey, LanPosePeer{ from, now, senderId });
                return true;
            }
            if (checkRate && now - pit->second.lastTick < 3) return false;
            if (pit->second.boundSenderId != senderId) return false;
            pit->second.lastTick = now;
            return true;
        };

        if (ps != INVALID_SOCKET) {
            for (int r = 0; r < 48; ++r) {
                char rbuf[2048];
                sockaddr_in from = {}; int flen = sizeof(from);
                int got = recvfrom(ps, rbuf, sizeof(rbuf), 0, (sockaddr*)&from, &flen);
                if (got <= 0) break;

                const bool loopOk = (g_allowLoopbackUntil && (int)(g_allowLoopbackUntil - now) > 0);
                const bool fromBridge = (ntohl(from.sin_addr.s_addr) == INADDR_LOOPBACK &&
                                         ntohs(from.sin_port) == (uint16_t)g_cfg.netBridgePosePort);

                if (got == (int)sizeof(VrNetMigrPkt) && *(const uint32_t*)rbuf == kVrMigrMagic) {
                    VrNetMigrPkt mp = {};
                    memcpy(&mp, rbuf, sizeof(mp));
                    if (mp.version != 1) continue;
                    mp.mode[sizeof(mp.mode) - 1] = 0;
                    mp.map[sizeof(mp.map) - 1] = 0;
                    if (mp.kind == kMigrBeat && hostActive) {
                        // a client's heartbeat: it can take the server over (its game has the hand-over code)
                        if (!mp.senderId || mp.senderId == myId) continue;
                        if (fromBridge && role != "HOST") continue;
                        auto mit = migPeers.find(mp.senderId);
                        if (mit != migPeers.end()) {
                            MigrPeer& pr = mit->second;
                            const bool fresh = now - pr.lastTick < 4000;
                            if (fresh && pr.steam != fromBridge) continue;   // the same id on the other path
                            if (fresh && !fromBridge && (pr.addr.sin_addr.s_addr != from.sin_addr.s_addr ||
                                                         pr.addr.sin_port != from.sin_port)) continue;   // anti-spoof
                            if (now - pr.lastTick < 300) continue;   // rate limit
                            pr.addr = fromBridge ? sockaddr_in{} : from;
                            pr.steam = fromBridge;
                            pr.lastTick = now;
                        } else {
                            if (migPeers.size() >= 32) continue;
                            if (!fromBridge) {
                                bool dupAddr = false;
                                for (const auto& kv : migPeers) {
                                    if (!kv.second.steam && now - kv.second.lastTick < 4000 &&
                                        kv.second.addr.sin_addr.s_addr == from.sin_addr.s_addr &&
                                        kv.second.addr.sin_port == from.sin_port) { dupAddr = true; break; }
                                }
                                if (dupAddr) continue;   // one address, one player
                            }
                            migPeers.emplace(mp.senderId, MigrPeer{ fromBridge ? sockaddr_in{} : from, now, fromBridge });
                            if (!loggedBeatRx) {
                                loggedBeatRx = true;
                                Log("net: migr beat RX (id=%llu, steam=%d, port=%u)",
                                    (unsigned long long)mp.senderId, fromBridge ? 1 : 0, (unsigned)ntohs(from.sin_port));
                            }
                        }
                    } else if (mp.kind == kMigrPlan && !hostActive) {
                        // the host's plan: only from our server (its pose port) or our Steam host via the bridge
                        bool okSrc = false;
                        if (fromBridge) okSrc = (role == "CLIENT");
                        else {
                            in_addr srvIn = {};
                            okSrc = !curSrvIp.empty() && inet_pton(AF_INET, curSrvIp.c_str(), &srvIn) == 1 &&
                                    from.sin_addr.s_addr == srvIn.s_addr && ntohs(from.sin_port) == (uint16_t)g_cfg.netPosePort;
                        }
                        if (!okSrc || !mp.token) continue;
                        std::lock_guard<std::mutex> lk(g_migMu);
                        if (g_mig.phase == kMigrJoining && mp.token == g_mig.token) {
                            g_mig.phase = kMigrIdle;   // the successor's server sends its plan: we are in
                            MigrSetNote(kMnDone, 8000);
                            Log("net: migration: joined the successor's server (token %u)", mp.token);
                        }
                        // kept only in a match (a client gone to the menu / kicked gets the old host's plans a while)
                        const DWORD inMatch = g_migInMatchTick;
                        if (g_mig.phase == kMigrIdle && (int)(g_mig.ignoreUntil - now) <= 0 && inMatch &&
                            now - inMatch <= 3000) {
                            if (!g_mig.planValid || g_mig.plan.succId != mp.succId || g_mig.plan.flags != mp.flags)
                                Log("net: migration: plan token %u successor %016llx flags %u (%s)", mp.token,
                                    (unsigned long long)mp.succId, mp.flags, fromBridge ? "Steam" : curSrvIp.c_str());
                            g_mig.plan = mp;
                            g_mig.planValid = true;
                            g_mig.planTick = now;
                            g_mig.planSrvIp = fromBridge ? std::string() : curSrvIp;
                        }
                    }
                    continue;
                }

                if ((got == (int)kVrBossPktV1Size || got == (int)sizeof(VrNetBossPkt)) && *(const uint32_t*)rbuf == kVrBossMagic) {
                    VrNetBossPkt bp = {};
                    memcpy(&bp, rbuf, (size_t)got);
                    if (!ValidateAndSanitizeBossPkt(bp)) continue;
                    const bool isClientGrab = (got == (int)sizeof(VrNetBossPkt) && (bp.flags & kVrBossClientGrab) != 0);
                    const bool isClientEscape = (got == (int)sizeof(VrNetBossPkt) && (bp.flags & kVrBossClientEscape) != 0);
                    if (hostActive && !loopOk) {
                        if (isClientGrab) {
                            std::lock_guard<std::mutex> lk(g_poseMu);
                            g_rxClientGrabPkt = bp;
                            g_rxClientGrabTick = now;
                            g_rxClientGrabValid = true;
                        }
                        if (isClientEscape && bp.grabVictimHash != 0) {
                            std::lock_guard<std::mutex> lk(g_poseMu);
                            g_rxClientEscapeHash = bp.grabVictimHash;
                            g_rxClientEscapeTick = now;
                            g_rxClientEscapePending = true;
                        }
                        continue;   // Host only accepts client-grab / escape updates
                    }
                    if (!hostActive && !fromBridge && !loopOk) {
                        in_addr srvIn = {};
                        if (curSrvIp.empty() || inet_pton(AF_INET, curSrvIp.c_str(), &srvIn) != 1 ||
                            from.sin_addr.s_addr != srvIn.s_addr || ntohs(from.sin_port) != (uint16_t)g_cfg.netPosePort) {
                            continue;
                        }
                    }
                    if (isClientGrab || isClientEscape) continue;   // Ignore unauthenticated client-grab / escape on non-host
                    {
                        std::lock_guard<std::mutex> lk(g_poseMu);
                        g_netBossPkt = bp;
                        g_netBossTick = now;
                        g_netBossValid = (bp.phase != kBossOff);
                        g_netBossValidAtomic.store(g_netBossValid, std::memory_order_release);
                    }
                    if (bp.phase >= kBossWaiting && !EngineBruticusLoaded()) GfxQueueBruticusPreload(true);
                    continue;
                }

                if (got == (int)sizeof(VrNetSdkPkt) && *(const uint32_t*)rbuf == kVrSdkMagic) {
                    VrNetSdkPkt pkt = {};
                    memcpy(&pkt, rbuf, sizeof(pkt));
                    pkt.modId[19] = 0; pkt.mapMod[19] = 0; pkt.modeMod[17] = 0; pkt.charMod[17] = 0;
                    if (pkt.senderId == myId) continue;
                    if (!acceptClientSrc(from, fromBridge)) continue;
                    const uint64_t pKey = ((uint64_t)from.sin_addr.s_addr << 16) | (uint64_t)from.sin_port;
                    if (hostActive && !fromBridge && !registerLanPeer(pKey, from, pkt.senderId, false)) continue;
                    {
                        std::lock_guard<std::mutex> lk(g_sdkMu);
                        if ((pkt.flags & 1u) != 0 && !hostActive) {
                            g_hostSdkPkt = pkt;
                            g_hasHostSdkPkt = true;
                            g_hasHostSdkPktAtomic.store(true, std::memory_order_release);
                        }
                        g_remoteSdkPkts[pkt.senderId] = pkt;
                    }
                    if (hostActive) {
                        sendToLanPeers(rbuf, got, !fromBridge, pKey);
                        if (!fromBridge && role == "HOST") sendToBridgePose(rbuf, got);
                    }
                    continue;
                }

                if (got == (int)sizeof(VrNetPropPkt) && *(const uint32_t*)rbuf == kVrPropMagic) {
                    VrNetPropPkt pkt;
                    memcpy(&pkt, rbuf, sizeof(pkt));
                    if (!ValidateAndSanitizePropPkt(pkt) || pkt.senderId == myId) continue;
                    if (!acceptClientSrc(from, fromBridge)) continue;
                    const uint64_t pKey = ((uint64_t)from.sin_addr.s_addr << 16) | (uint64_t)from.sin_port;
                    if (hostActive && !fromBridge && !registerLanPeer(pKey, from, pkt.senderId, false)) continue;
                    memcpy(rbuf, &pkt, sizeof(pkt));

                    {
                        std::lock_guard<std::mutex> lk(g_propMu);
                        bool updated = false;
                        for (auto& ent : g_remoteProps) {
                            if (ent.curr.senderId == pkt.senderId && ent.curr.propId == pkt.propId) {
                                ent.prev = ent.curr;
                                ent.prevTick = ent.currTick;
                                ent.curr = pkt;
                                ent.currTick = now;
                                updated = true;
                                break;
                            }
                        }
                        if (!updated && g_remoteProps.size() < 64) {
                            NetRemoteProp ent;
                            ent.prev = pkt; ent.curr = pkt;
                            ent.prevTick = now; ent.currTick = now;
                            g_remoteProps.push_back(ent);
                        }
                        ++g_propRxCount;
                        InterlockedExchange(&g_remotePropCount, (long)g_remoteProps.size());
                    }
                    if (!loggedPropRx) {
                        loggedPropRx = true;
                        Log("net: prop RX active (%s, sender=%llu id=%08X state=%u)",
                            fromBridge ? "Steam" : "LAN", (unsigned long long)pkt.senderId, pkt.propId, pkt.state);
                    }
                    if (hostActive) {
                        sendToLanPeers(rbuf, got, !fromBridge, pKey);
                        if (!fromBridge && role == "HOST") sendToBridgePose(rbuf, got);
                    }
                    continue;
                }

                // Voice ('TVRV', 192 B), Text ('TVRT', 208 B), Nickname ('TVRN', 80 B), Lobby ('TVRL', 96 B)
                if (got == (int)sizeof(VrNetVoicePkt) && *(uint32_t*)rbuf == kVrVoiceMagic) {
                    VrNetVoicePkt vp = {};
                    memcpy(&vp, rbuf, sizeof(vp));
                    if (vp.senderId == myId && !loopOk) continue;
                    if (!loopOk && !acceptClientSrc(from, fromBridge)) continue;
                    const uint64_t pKey = ((uint64_t)from.sin_addr.s_addr << 16) | (uint64_t)from.sin_port;
                    if (hostActive && !fromBridge && !registerLanPeer(pKey, from, vp.senderId, false)) continue;
                    VoiceOnRemotePacket(vp);
                    if (hostActive) {
                        sendToLanPeers(rbuf, got, !fromBridge, pKey);
                        if (!fromBridge && role == "HOST") sendToBridgePose(rbuf, got);
                    }
                    continue;
                }
                if (got == (int)sizeof(VrNetTextPkt) && *(uint32_t*)rbuf == kVrTextMagic) {
                    VrNetTextPkt tp = {};
                    memcpy(&tp, rbuf, sizeof(tp));
                    tp.senderName[sizeof(tp.senderName) - 1] = '\0';
                    tp.text[sizeof(tp.text) - 1] = '\0';
                    if (tp.senderId == myId && !loopOk) continue;
                    if (!loopOk && !acceptClientSrc(from, fromBridge)) continue;
                    const uint64_t pKey = ((uint64_t)from.sin_addr.s_addr << 16) | (uint64_t)from.sin_port;
                    if (hostActive && !fromBridge && !registerLanPeer(pKey, from, tp.senderId, false)) continue;
                    TextChatOnRemotePacket(tp);
                    if (hostActive) {
                        sendToLanPeers(rbuf, got, !fromBridge, pKey);
                        if (!fromBridge && role == "HOST") sendToBridgePose(rbuf, got);
                    }
                    continue;
                }
                if (got == (int)sizeof(VrNetNamePkt) && *(uint32_t*)rbuf == kVrNameMagic) {
                    VrNetNamePkt np = {};
                    memcpy(&np, rbuf, sizeof(np));
                    np.name[sizeof(np.name) - 1] = '\0';
                    if (np.senderId == myId && !loopOk) continue;
                    if (!loopOk && !acceptClientSrc(from, fromBridge)) continue;
                    const uint64_t pKey = ((uint64_t)from.sin_addr.s_addr << 16) | (uint64_t)from.sin_port;
                    if (hostActive && !fromBridge && !registerLanPeer(pKey, from, np.senderId, false)) continue;
                    if (np.name[0]) {
                        std::lock_guard<std::mutex> lk(g_ch2ExtraMu);
                        g_peerNames[np.senderId] = np.name;
                    }
                    if (hostActive) {
                        sendToLanPeers(rbuf, got, !fromBridge, pKey);
                        if (!fromBridge && role == "HOST") sendToBridgePose(rbuf, got);
                    }
                    continue;
                }
                if (got == (int)sizeof(VrNetLobbyPkt) && *(uint32_t*)rbuf == kVrLobbyMagic) {
                    VrNetLobbyPkt lp = {};
                    memcpy(&lp, rbuf, sizeof(lp));
                    lp.modeTag[sizeof(lp.modeTag) - 1] = '\0';
                    lp.mapPkg[sizeof(lp.mapPkg) - 1] = '\0';
                    if (lp.senderId == myId && !loopOk) continue;
                    if (!loopOk && !acceptClientSrc(from, fromBridge)) continue;
                    const uint64_t pKey = ((uint64_t)from.sin_addr.s_addr << 16) | (uint64_t)from.sin_port;
                    if (hostActive && !fromBridge && !registerLanPeer(pKey, from, lp.senderId, false)) continue;
                    NetUiOnLobbySync(lp);
                    if (hostActive && (lp.flags & kVrLobbyHostState)) {
                        sendToLanPeers(rbuf, got, !fromBridge, pKey);
                        if (!fromBridge && role == "HOST") sendToBridgePose(rbuf, got);
                    }
                    continue;
                }

                if (got != (int)sizeof(VrNetPosePkt) && got != (int)kVrPosePktV1Size) continue;
                VrNetPosePkt pkt = {};
                memcpy(&pkt, rbuf, got);
                if (!ValidateAndSanitizePosePkt(pkt)) continue;

                if (pkt.senderId == myId && !loopOk) continue;
                if (!loopOk && !acceptClientSrc(from, fromBridge)) continue;
                const uint64_t pKey = ((uint64_t)from.sin_addr.s_addr << 16) | (uint64_t)from.sin_port;
                if (hostActive && !fromBridge && !(loopOk && pkt.senderId == myId)) {
                    if (!registerLanPeer(pKey, from, pkt.senderId, true)) continue;
                }
                if (got == (int)sizeof(VrNetPosePkt)) memcpy(rbuf, &pkt, sizeof(pkt));   // relay sanitized finite data only

                {
                    std::lock_guard<std::mutex> lk(g_poseMu);
                    auto it = g_remotePoses.find(pkt.senderId);
                    if (it == g_remotePoses.end() && g_remotePoses.size() >= 16) continue;
                    auto& ent = g_remotePoses[pkt.senderId];
                    if (ent.currTick == 0) {
                        ent.prev = pkt;
                        ent.prevTick = now;
                        ent.prevSec = nowSec;
                    } else {
                        ent.prev = ent.curr;
                        ent.prevTick = ent.currTick;
                        ent.prevSec = (ent.currSec > 0.0) ? ent.currSec : nowSec;
                    }
                    ent.curr = pkt;
                    ent.currTick = now;
                    ent.currSec = nowSec;
                    ++g_poseRxCount;
                    InterlockedExchange(&g_remotePoseCount, (long)g_remotePoses.size());
                }
                if (!loggedPoseRx && !loopOk) {
                    loggedPoseRx = true;
                    Log("net: pose RX active (%s, sender=%llu flags=0x%02X crouch=%.2f)",
                        fromBridge ? "Steam" : "LAN", (unsigned long long)pkt.senderId, pkt.flags, pkt.crouchFrac);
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
                    sendToLanPeers(rbuf, got, !fromBridge, pKey);
                    if (!fromBridge && role == "HOST") sendToBridgePose(rbuf, got);
                }
            }

            if (lastSendSec <= 0.0 || (nowSec - lastSendSec) >= 0.011) {
                static DWORD lastBossSendTick = 0;
                static DWORD lastClientGrabSendTick = 0;
                static DWORD lastClientEscapeSendTick = 0;
                lastSendSec = nowSec;
                lastSendTick = now;
                VrNetPosePkt sendPkt;
                bool doSend = false;
                VrNetBossPkt sendBoss = {};
                bool doSendBoss = false;
                VrNetBossPkt sendClientGrab = {};
                bool doSendClientGrab = false;
                VrNetBossPkt sendClientEscape = {};
                bool doSendClientEscape = false;
                {
                    std::lock_guard<std::mutex> lk(g_poseMu);
                    if (g_localPoseFresh && (now - g_localPoseTick) < 250) {
                        sendPkt = g_localPose;
                        doSend = true;
                    }
                    const DWORD bossInterval = (g_localBossUrgent > 0) ? 24u :
                                             ((g_localBossPkt.flags & kVrBossGrabbing) ? 24u :
                                              ((g_localBossPkt.flags & kVrBossFiringFlame) ? 32u : 150u));
                    if (hostActive && g_localBossValid && (now - g_localBossTick) < 1200 &&
                        (now - lastBossSendTick) >= bossInterval) {
                        sendBoss = g_localBossPkt;
                        doSendBoss = true;
                        if (g_localBossUrgent > 0) --g_localBossUrgent;
                    }
                    if (!hostActive && (g_localClientGrabUrgent > 0 || (g_localClientGrabValid && (now - g_localClientGrabTick) < 1200)) &&
                        (now - lastClientGrabSendTick) >= 24u) {
                        sendClientGrab = g_localClientGrabPkt;
                        doSendClientGrab = true;
                        if (g_localClientGrabUrgent > 0) --g_localClientGrabUrgent;
                    }
                    if (!hostActive && g_localClientEscapeUrgent > 0 && (now - lastClientEscapeSendTick) >= 24u) {
                        sendClientEscape = g_localClientEscapePkt;
                        doSendClientEscape = true;
                        --g_localClientEscapeUrgent;
                    }
                }
                if (doSendBoss) {
                    lastBossSendTick = now;
                    if (role == "HOST") sendToBridgePose(&sendBoss, sizeof(sendBoss));
                    sendToLanPeers(&sendBoss, sizeof(sendBoss), false, 0);
                }
                if (doSendClientGrab) {
                    lastClientGrabSendTick = now;
                    dispatchLocalCh2(&sendClientGrab, sizeof(sendClientGrab));
                }
                if (doSendClientEscape) {
                    lastClientEscapeSendTick = now;
                    dispatchLocalCh2(&sendClientEscape, sizeof(sendClientEscape));
                }
                if (doSend) {
                    sendPkt.magic = kVrPoseMagic;
                    sendPkt.version = 2;
                    sendPkt.seq = ++txSeq;
                    sendPkt.senderId = myId;
                    if (dispatchLocalCh2(&sendPkt, sizeof(sendPkt))) {
                        {
                            std::lock_guard<std::mutex> lk(g_poseMu);
                            ++g_poseTxCount;
                        }
                        if (!loggedPoseTx) {
                            loggedPoseTx = true;
                            Log("net: pose TX active (sender=%llu flags=0x%02X)", (unsigned long long)myId, sendPkt.flags);
                        }
                    }
                }
            }

            // Outbound pulled/thrown prop state packets (urgent immediate/repeat for throw/settle/reset, 16 ms throttle for motion)
            {
                std::vector<VrNetPropPkt> toSend;
                {
                    std::lock_guard<std::mutex> lk(g_propMu);
                    for (auto it = g_localProps.begin(); it != g_localProps.end(); ) {
                        LocalPropOut& o = it->second;
                        bool want = (o.urgentRepeats > 0 && (o.lastSendTick == 0 || now - o.lastSendTick >= 40)) ||
                                    (o.dirty && (o.lastSendTick == 0 || now - o.lastSendTick >= 16));
                        if (want) {
                            o.pkt.magic = kVrPropMagic;
                            o.pkt.version = 2;
                            o.pkt.seq = ++propTxSeq;
                            o.pkt.senderId = myId;
                            toSend.push_back(o.pkt);
                            o.lastSendTick = now;
                            o.dirty = false;
                            if (o.urgentRepeats > 0) --o.urgentRepeats;
                        }
                        const DWORD age = now - o.lastSendTick;
                        const bool pruneProp = (o.urgentRepeats == 0 && !o.dirty && o.lastSendTick != 0) &&
                            (((o.pkt.state == kVrPropReset || o.pkt.state == kVrPropBreak) && age > 1000u) ||
                             (o.pkt.state == kVrPropSettled && age > 2000u) ||
                             (age > 10000u));
                        if (pruneProp) {
                            it = g_localProps.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
                for (const VrNetPropPkt& pkt : toSend) {
                    if (dispatchLocalCh2(&pkt, sizeof(pkt))) {
                        {
                            std::lock_guard<std::mutex> lk(g_propMu);
                            ++g_propTxCount;
                        }
                        if (!loggedPropTx) {
                            loggedPropTx = true;
                            Log("net: prop TX active (sender=%llu id=%08X state=%u)",
                                (unsigned long long)myId, pkt.propId, pkt.state);
                        }
                    }
                }
            }

            // Outbound SDK mod state packet ('TVRS', 96 B, 200 ms throttle)
            {
                static DWORD lastSdkSend = 0;
                static uint16_t sdkTxSeq = 0;
                VrNetSdkPkt sp = {};
                bool sendSdk = false;
                {
                    std::lock_guard<std::mutex> lk(g_sdkMu);
                    if (g_hasLocalSdkPkt && (g_localSdkDirty || (now - lastSdkSend >= 5000u))) {
                        sp = g_localSdkPkt;
                        sp.magic = kVrSdkMagic;
                        sp.version = 1;
                        sp.seq = ++sdkTxSeq;
                        sp.senderId = myId;
                        if (hostActive) sp.flags |= 1u;
                        g_localSdkDirty = false;
                        lastSdkSend = now;
                        sendSdk = true;
                    }
                }
                if (sendSdk) dispatchLocalCh2(&sp, sizeof(sp));
            }

            // Outbound Voice ('TVRV'), Text ('TVRT'), Nickname ('TVRN'), Lobby ('TVRL') queues
            {
                std::deque<VrNetVoicePkt> vq;
                std::deque<VrNetTextPkt>  tq;
                std::deque<VrNetNamePkt>  nq;
                std::deque<VrNetLobbyPkt> lq;
                {
                    std::lock_guard<std::mutex> lk(g_ch2ExtraMu);
                    vq.swap(g_voiceTxQ);
                    tq.swap(g_textTxQ);
                    nq.swap(g_nameTxQ);
                    lq.swap(g_lobbyTxQ);
                }
                for (auto& p : vq) { p.magic = kVrVoiceMagic; p.senderId = myId; dispatchLocalCh2(&p, sizeof(p)); }
                for (auto& p : tq) { p.magic = kVrTextMagic;  p.senderId = myId; dispatchLocalCh2(&p, sizeof(p)); }
                for (auto& p : nq) { p.magic = kVrNameMagic;  p.senderId = myId; dispatchLocalCh2(&p, sizeof(p)); }
                for (auto& p : lq) { p.magic = kVrLobbyMagic; p.senderId = myId; dispatchLocalCh2(&p, sizeof(p)); }

                static DWORD s_lastNameBc = 0;
                if (now - s_lastNameBc >= 2000u) {
                    s_lastNameBc = now;
                    std::string nm = NetGetPlayerName();
                    if (!nm.empty()) {
                        VrNetNamePkt np = {};
                        np.magic = kVrNameMagic;
                        np.senderId = myId;
                        strncpy_s(np.name, nm.c_str(), _TRUNCATE);
                        dispatchLocalCh2(&np, sizeof(np));
                    }
                }
            }

            // Refresh multiplayer session state for thread-safe voice/radio/chat gating (throttled 500 ms)
            static DWORD s_lastMpProbeAt = 0;
            if (!s_lastMpProbeAt || (now - s_lastMpProbeAt) >= 500u) {
                s_lastMpProbeAt = now ? now : 1u;
                int gwNm = -1;
                bool gwDrv = false;
                const bool haveGw = ReadGWorldNetState(&gwNm, &gwDrv);
                bool hasNetSess = false;
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    hasNetSess = g_hostBeaconActive || (g_ui.role != "IDLE") || (g_ui.lobbyId != 0) || (g_ui.peers > 0);
                }
                g_hasNetSessionAtomic.store(hasNetSess, std::memory_order_relaxed);
                bool mpMap = false;
                if (hasNetSess || (haveGw && (gwNm >= 1 || gwDrv))) {
                    if (uintptr_t pc = CameraPlayerController()) {
                        char ppath[160] = "";
                        if (ObjPath(pc, ppath, sizeof ppath)) {
                            mpMap = !_strnicmp(ppath, "MP_", 3) || !_strnicmp(ppath, "ESC_", 4) || !_strnicmp(ppath, "UI_Lobby", 8);
                        }
                    }
                }
                bool mp = false;
                if (CameraInGameplay()) {
                    mp = mpMap && ((haveGw && gwNm >= 1) || (haveGw && gwDrv) || hasNetSess);
                } else if (CameraIsLobbyOrCustomMap()) {
                    mp = hasNetSess;
                }
                g_mpSessionActive.store(mp, std::memory_order_release);
            }
        }

        // Host migration: the host's plan to its clients, a client's heartbeat to its host
        if (ps != INVALID_SOCKET) {
            const long leaveFlag = g_migLeaveFlag;
            const bool leaving = leaveFlag && g_migLeaveSent < 3;
            sockaddr_in bdst = {};
            bdst.sin_family = AF_INET;
            bdst.sin_port = htons((uint16_t)g_cfg.netBridgePosePort);
            inet_pton(AF_INET, "127.0.0.1", &bdst.sin_addr);
            if (hostActive && migToken && now - lastPlanTick >= (leaving ? 40u : 1000u)) {
                lastPlanTick = now;
                // the successor: kept while its heartbeat goes on, else a random one of the live candidates
                uint64_t succ = 0;
                {
                    std::lock_guard<std::mutex> lk(g_migMu);
                    succ = g_mig.succId;
                }
                auto sit = migPeers.find(succ);
                if (succ && (sit == migPeers.end() || now - sit->second.lastTick > 4000)) succ = 0;
                if (!succ) {
                    std::vector<uint64_t> cands;
                    for (const auto& kv : migPeers) if (now - kv.second.lastTick <= 4000) cands.push_back(kv.first);
                    if (!cands.empty()) {
                        succ = cands[MigrRandom() % cands.size()];
                        Log("net: migration: successor %016llx (%s, of %d)", (unsigned long long)succ,
                            migPeers[succ].steam ? "Steam" : "LAN", (int)cands.size());
                    }
                    std::lock_guard<std::mutex> lk(g_migMu);
                    g_mig.succId = succ;
                }
                const NetHostOptions o = HostOptions();
                VrNetMigrPkt mp = {};
                mp.magic = kVrMigrMagic;
                mp.version = 1;
                mp.kind = kMigrPlan;
                mp.flags = (uint8_t)((leaving ? leaveFlag : 0) | (migSteamLobby ? kMigrSteam : 0));
                mp.access = (uint8_t)std::min(std::max(migAccess, 0), 2);
                mp.senderId = myId;
                mp.token = migToken;
                mp.succId = succ;
                auto sp = migPeers.find(succ);
                mp.succIp = (succ && sp != migPeers.end() && !sp->second.steam) ? sp->second.addr.sin_addr.s_addr : 0;
                mp.maxPlayers = (int16_t)o.maxPlayers;
                mp.timeLimit = (int16_t)o.timeLimit;
                mp.pointsToWin = (int16_t)std::min(o.pointsToWin, 32000);
                mp.seq = ++migSeq;
                strncpy_s(mp.mode, migMode.c_str(), _TRUNCATE);
                strncpy_s(mp.map, migMap.c_str(), _TRUNCATE);
                for (const auto& kv : migPeers) {
                    if (kv.second.steam || now - kv.second.lastTick > 10000) continue;
                    sendto(ps, (const char*)&mp, sizeof(mp), 0, (const sockaddr*)&kv.second.addr, sizeof(kv.second.addr));
                }
                if (bridgeOnline && role == "HOST")
                    sendto(ps, (const char*)&mp, sizeof(mp), 0, (const sockaddr*)&bdst, sizeof(bdst));
                if (leaving) InterlockedIncrement(&g_migLeaveSent);
            }
            const DWORD beatPeriod = (!loggedBeatTx || (!g_poseRxCount && !g_netBossValidAtomic.load(std::memory_order_acquire))) ? 250u : 1000u;
            if (!hostActive && (lastBeatTick == 0 || now - lastBeatTick >= beatPeriod) && g_migInMatchTick && now - g_migInMatchTick < 3000) {
                lastBeatTick = now;
                VrNetMigrPkt mp = {};
                mp.magic = kVrMigrMagic;
                mp.version = 1;
                mp.kind = kMigrBeat;
                mp.senderId = myId;
                mp.seq = ++migSeq;
                in_addr ip = {};
                if (!curSrvIp.empty() && inet_pton(AF_INET, curSrvIp.c_str(), &ip) == 1) {
                    sockaddr_in dst = {};
                    dst.sin_family = AF_INET;
                    dst.sin_port = htons((uint16_t)g_cfg.netPosePort);
                    dst.sin_addr = ip;
                    sendto(ps, (const char*)&mp, sizeof(mp), 0, (const sockaddr*)&dst, sizeof(dst));
                    if (!loggedBeatTx) {
                        loggedBeatTx = true;
                        Log("net: migr beat TX -> %s:%d (id=%llu)", curSrvIp.c_str(), g_cfg.netPosePort, (unsigned long long)myId);
                    }
                }
                if (bridgeOnline && role == "CLIENT") {
                    sendto(ps, (const char*)&mp, sizeof(mp), 0, (const sockaddr*)&bdst, sizeof(bdst));
                    if (!loggedBeatTx) {
                        loggedBeatTx = true;
                        Log("net: migr beat TX -> SteamBridge (id=%llu)", (unsigned long long)myId);
                    }
                }
            }
        }

        if (now - lastPruneTick >= 500) {
            lastPruneTick = now;
            for (auto it = migPeers.begin(); it != migPeers.end();) {
                if (now - it->second.lastTick > 10000) it = migPeers.erase(it);
                else ++it;
            }
            for (auto it = lanPeers.begin(); it != lanPeers.end();) {
                if (now - it->second.lastTick > 10000) it = lanPeers.erase(it);
                else ++it;
            }
            {
                std::lock_guard<std::mutex> lk(g_poseMu);
                for (auto it = g_remotePoses.begin(); it != g_remotePoses.end();) {
                    if (now - it->second.currTick > 2500) it = g_remotePoses.erase(it);
                    else ++it;
                }
                InterlockedExchange(&g_remotePoseCount, (long)g_remotePoses.size());
            }
            {
                std::lock_guard<std::mutex> lk(g_propMu);
                for (auto it = g_remoteProps.begin(); it != g_remoteProps.end();) {
                    const uint32_t age = now - it->currTick;
                    const bool drop = ((it->curr.state == kVrPropReset || it->curr.state == kVrPropBreak) && age > 4000) ||
                                      (it->curr.state != kVrPropSettled && it->curr.state != kVrPropReset && it->curr.state != kVrPropBreak && age > 5000) ||
                                      (age > 120000);
                    if (drop) it = g_remoteProps.erase(it);
                    else ++it;
                }
                InterlockedExchange(&g_remotePropCount, (long)g_remoteProps.size());
            }
        }
        const bool netActive = (hostActive || !curSrvIp.empty() || (bridgeOnline && role != "IDLE"));
        Sleep(netActive ? 2 : 50);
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

std::string NetLastJoinTravelUrl()
{
    std::lock_guard<std::mutex> lk(g_poseMu);
    return g_lastJoinTravelUrl;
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

// Redirects Demonware's startup bdNet UDP socket from URL.Port (7777) to Demonware's default 3074 so UDP 7777
// stays free for IpDrv.TcpNetDriver when hosting (must run before OnlineSubsystemDemonware initializes at boot).
static void PatchDemonwarePort(bool useAltPort)
{
    uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
    if (!base) return;
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != kExpectedTimestamp) return;
    uint8_t* p = base + kRvaDwPortLoad;
    static const uint8_t kOrig[5] = { 0x66, 0x8B, 0x44, 0x24, 0x2C }; // mov ax, word ptr [esp+2Ch]
    static const uint8_t kAlt[5]  = { 0x66, 0xB8, 0x02, 0x0C, 0x90 }; // mov ax, 3074; nop
    const uint8_t* want = useAltPort ? kAlt : kOrig;
    const uint8_t* other = useAltPort ? kOrig : kAlt;
    if (!memcmp(p, want, 5)) return;
    if (memcmp(p, other, 5)) {
        Log("net: Demonware port patch skipped (unexpected bytes %02X %02X %02X %02X %02X at RVA +0x%X)",
            p[0], p[1], p[2], p[3], p[4], kRvaDwPortLoad);
        return;
    }
    DWORD old = 0;
    if (!VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old)) return;
    memcpy(p, want, 5);
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    Log("net: Demonware bdNet port %s",
        useAltPort ? "redirected 7777 -> 3074 (frees UDP 7777 for TcpNetDriver)" : "restored to URL.Port");
}

static bool PatchWorldNetTickGate(bool enable)
{
    uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
    if (!base) return false;
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != kExpectedTimestamp) return false;

    uint8_t* insn = base + kRvaNetTickGateComiss;
    if (insn[0] != 0x0F || insn[1] != 0x2F || insn[2] != 0x05) {
        Log("net: UWorld::Tick net-tick gate skipped (unexpected opcode %02X %02X %02X at RVA +0x%X)",
            insn[0], insn[1], insn[2], kRvaNetTickGateComiss);
        return false;
    }
    const uint32_t origPtr = (uint32_t)(uintptr_t)(base + kRvaNetTickOrigConst);
    const uint32_t newPtr  = (uint32_t)(uintptr_t)&g_netTickMinInterval;
    const uint32_t wantPtr = enable ? newPtr : origPtr;
    const uint32_t curPtr  = *(uint32_t*)(insn + 3);
    if (curPtr != origPtr && curPtr != newPtr) {
        Log("net: UWorld::Tick net-tick gate skipped (unexpected operand %08X, expected %08X)", curPtr, origPtr);
        return false;
    }
    if (curPtr != wantPtr) {
        DWORD old = 0;
        if (!VirtualProtect(insn + 3, 4, PAGE_EXECUTE_READWRITE, &old)) return false;
        *(uint32_t*)(insn + 3) = wantPtr;
        VirtualProtect(insn + 3, 4, old, &old);
        FlushInstructionCache(GetCurrentProcess(), insn + 3, 4);
    }
    const bool wasPatched = g_netTickGatePatched;
    g_netTickGatePatched = enable;
    if (wasPatched != enable) {
        if (enable) {
            Log("net: UWorld::Tick net-tick gate patched (30 Hz -> %.0f Hz ceiling, min=%.4fs)",
                1.0f / g_netTickMinInterval, g_netTickMinInterval);
        } else {
            Log("net: UWorld::Tick net-tick gate restored to 30 Hz");
        }
    }
    return true;
}

void NetEarlyPatches()
{
    if (g_cfg.netUseTcpDriver) PatchDemonwarePort(true);
}

typedef int(WSAAPI* WSAStartupFn_t)(WORD wVersionRequested, LPWSADATA lpWSAData);
static WSAStartupFn_t g_origWSAStartup = nullptr;

static int WSAAPI HookWSAStartup(WORD wVersionRequested, LPWSADATA lpWSAData)
{
    static volatile long s_ran = 0;
    if (!s_ran) {
        uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
        if (base) {
            auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
            const uintptr_t ret = (uintptr_t)_ReturnAddress();
            const uintptr_t b = (uintptr_t)base;
            if (ret >= b && ret < b + nt->OptionalHeader.SizeOfImage) {
                if (InterlockedCompareExchange(&s_ran, 1, 0) == 0) {
                    Log("net: WSAStartup from TFOC.exe+0x%X -> applying NetEarlyPatches", (unsigned)(ret - b));
                    NetEarlyPatches();
                }
            }
        }
    }
    return g_origWSAStartup(wVersionRequested, lpWSAData);
}

void NetInstallEarlyHooks()
{
    HMODULE ws2 = GetModuleHandleW(L"ws2_32.dll");
    if (!ws2) ws2 = LoadLibraryW(L"ws2_32.dll");
    if (!ws2) return;
    void* fn = (void*)GetProcAddress(ws2, "WSAStartup");
    if (!fn) return;
    MH_STATUS st = MH_CreateHook(fn, (void*)HookWSAStartup, (void**)&g_origWSAStartup);
    if (st == MH_OK) st = MH_EnableHook(fn);
    Log("net: ws2_32!WSAStartup early hook=%s", st == MH_OK ? "ok" : "fail");
}

void NetNoteVoluntaryLeave()
{
    g_lobbyEntryUntil = 0;
    const DWORD t = GetTickCount() + 6000;
    g_voluntaryLeaveUntil = t ? t : 1;
}

void NetProtectLobbyEntry(uint32_t durationMs)
{
    g_voluntaryLeaveUntil = 0;
    const DWORD t = GetTickCount() + durationMs;
    g_lobbyEntryUntil = t ? t : 1;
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
    PatchDemonwarePort(enable);
    PatchWorldNetTickGate(enable);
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
    EnsureMapDiscoveryLog();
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
    VoiceStop();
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
    NetClearRemoteProps();
    MigrForget();   // a client's old plan is void once it hosts
    {
        std::lock_guard<std::mutex> lk(g_mu);
        mode = std::max(0, std::min(g_ui.selMode, kModeCount - 1));
        map = g_ui.selMap;
        g_ui.busy = true;
        g_ui.noteRu = L"\x0417\x0430\x043F\x0443\x0441\x043A \x043A\x0430\x0440\x0442\x044B...";
        g_ui.noteEn = L"Launching map...";
        g_ui.version++;
    }
    url = BuildTravelUrl(mode, map);
    const ModeDef& md = kModes[mode];
    int cnt = 0;
    const MapDef* maps = MapListForMode(mode, cnt);
    int mi = std::max(0, std::min(map, cnt - 1));
    if (g_netTraceAuto) {
        g_netTraceCount = 0;
        g_netTraceUntil = GetTickCount() + 12000;
        g_netTraceActive = true;
    }
    if (md.listen) {
        NetSetTcpDriver(true);
        NetProtectLobbyEntry(25000);
        SetConnectedServerAddr("");
    }
    const NetHostOptions o = HostOptions();
    if (!strcmp(md.tag, "BRUT")) {
        const int limitSec = o.timeLimit > 0 ? std::max(60, std::min(14400, o.timeLimit * 60)) : 360;
        GfxQueueBruticusPreload(true);
        BossModeSetHostActive(true, limitSec);
    } else {
        BossModeSetHostActive(false, 0);
        NetClearBossState();
    }
    const bool useServerTravel = md.listen && (InListenMpMap() || (LiveGameNetMode() == 2 && !CameraIsMenuMap()));
    Log("net: hosting \"%s\" (%s)", url.c_str(), useServerTravel ? "ServerTravel" : "ClientTravel");
    if (useServerTravel) GfxQueueServerTravel(url.c_str());
    else GfxQueueClientTravel(url.c_str());
    if (md.listen) {
        const int maxP = EffectiveMaxPlayers(mode, o);
        {
            std::lock_guard<std::mutex> lk(g_mu);
            // the server's hand-over token: a successor keeps the old server's, a running server keeps its own
            if (g_migAdoptToken) g_migToken = g_migAdoptToken;
            else if (!g_hostBeaconActive || !g_migToken) g_migToken = MigrNewToken();
            g_migAdoptToken = 0;
            g_migReady = false;
            g_migTaggedLobby = 0;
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
        g_migToken = 0;
        g_migAdoptToken = 0;
        g_migReady = false;
        g_ui.busy = false;
        g_ui.noteRu = L"\x0417\x0430\x043F\x0443\x0449\x0435\x043D\x0430 \x0441\x043E\x043B\x043E-\x042D\x0441\x043A\x0430\x043B\x0430\x0446\x0438\x044F";
        g_ui.noteEn = L"Solo Escalation started";
        g_ui.version++;
    }
}

bool NetIsHostingServer()
{
    std::lock_guard<std::mutex> lk(g_mu);
    // The local party menu also runs a listen world, even for a player browsing other servers.
    return g_hostBeaconActive || g_ui.role == "HOST";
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
    NetProtectLobbyEntry(25000);
    SetConnectedServerAddr("");
    const NetHostOptions o = HostOptions();
    if (!strcmp(md.tag, "BRUT")) {
        const int limitSec = o.timeLimit > 0 ? std::max(60, std::min(14400, o.timeLimit * 60)) : 360;
        GfxQueueBruticusPreload(true);
        BossModeSetHostActive(true, limitSec);
    } else {
        BossModeSetHostActive(false, 0);
        NetClearBossState();
    }
    const int maxP = EffectiveMaxPlayers(mode, o);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_migToken) { g_migToken = MigrNewToken(); g_migReady = false; g_migTaggedLobby = 0; }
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

static bool ConnectServerEntry(const NetServerEntry& srv, bool migrating = false)
{
    if (!srv.map.empty() && srv.map != "?" && !MapPackageExists(srv.map.c_str())) {
        std::wstring wPkg = Utf8ToW(srv.map.c_str());
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_ui.busy = false;
            g_ui.noteRu = L"\x041D\x0435\x0442 \x043A\x0430\x0440\x0442\x044B: " + wPkg + L".xxx (\x043D\x0435\x0442 \x0432 TransGame\\CookedPC)";
            g_ui.noteEn = L"Missing map: " + wPkg + L".xxx (not in TransGame\\CookedPC)";
            g_ui.version++;
        }
        Log("net: blocked join to %s - missing map file %s.xxx", srv.id.c_str(), srv.map.c_str());
        return false;
    }
    if (!migrating) {
        MigrHostLeaving(kMigrNow);
        MigrForget();
    }
    NetClearRemoteProps();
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
        NetProtectLobbyEntry(25000);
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
    bool needLeaveBridge = IsBridgeRunning();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_ui.lobbyId != 0 || g_ui.role != "IDLE") needLeaveBridge = true;
        g_ui.lobbyId = 0;
        g_ui.role = "IDLE";
        g_hostBeaconActive = false;
        g_hostTravelUrl.clear();
        g_ui.noteRu = L"\x041F\x043E\x0434\x043A\x043B\x044E\x0447\x0435\x043D\x0438\x0435: " + Utf8ToW(srv.name.c_str()) + L" (" + Utf8ToW(addr.c_str()) + L")";
        g_ui.noteEn = L"Connecting: " + Utf8ToW(srv.name.c_str()) + L" (" + Utf8ToW(addr.c_str()) + L")";
        g_ui.version++;
    }
    if (needLeaveBridge) QueueBridgeReq("LEAVE");
    BossModeSetHostActive(false, 0);
    NetClearBossState();
    NetSetTcpDriver(true);
    NetProtectLobbyEntry(25000);
    SetConnectedServerAddr(addr.c_str());
    if (!_stricmp(srv.mode.c_str(), "BRUT")) GfxQueueBruticusPreload(true);
    NativeUiNoteJoin();   // netui watches the connection: no answer -> cancelled
    const std::string url = addr + TeamUrlOption(srv.mode) + NameUrlOption();
    {
        std::lock_guard<std::mutex> lk(g_poseMu);
        g_lastJoinTravelUrl = url;
    }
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

bool NetUiAddSavedServer(const std::string& rawAddr, const std::string& rawName)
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
    MigrHostLeaving(kMigrNow);
    MigrForget();
    NetClearRemoteProps();
    bool needLeaveBridge = IsBridgeRunning();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_ui.lobbyId != 0 || g_ui.role != "IDLE") needLeaveBridge = true;
        g_ui.lobbyId = 0;
        g_ui.role = "IDLE";
        g_hostBeaconActive = false;
        g_hostTravelUrl.clear();
        g_ui.noteRu = L"\x041F\x0440\x044F\x043C\x043E\x0435 \x043F\x043E\x0434\x043A\x043B\x044E\x0447\x0435\x043D\x0438\x0435: " + Utf8ToW(addr.c_str());
        g_ui.noteEn = L"Direct connect: " + Utf8ToW(addr.c_str());
        g_ui.version++;
    }
    if (needLeaveBridge) QueueBridgeReq("LEAVE");
    BossModeSetHostActive(false, 0);
    NetClearBossState();
    NetSetTcpDriver(true);
    NetProtectLobbyEntry(25000);
    SetConnectedServerAddr(addr.c_str());
    if (!EngineBruticusLoaded()) GfxQueueBruticusPreload(true);
    NativeUiNoteJoin();   // netui watches the connection: no answer -> cancelled
    {
        std::lock_guard<std::mutex> lk(g_poseMu);
        g_lastJoinTravelUrl = addr;
    }
    GfxQueueClientTravel((addr + NameUrlOption()).c_str());
}

// netui's join watch: the server didn't answer, the engine's pending connection was cancelled
void NetJoinFailed()
{
    {
        std::lock_guard<std::mutex> lk(g_migMu);
        if (g_mig.phase == kMigrJoining) {
            const DWORD now = GetTickCount();
            if ((int)(g_mig.deadline - now) > 0) {
                g_mig.phase = kMigrSeek;
                g_mig.nextSeek = now;
                Log("net: migration: the successor's server didn't answer, seeking again");
            } else {
                g_mig.phase = kMigrIdle;
                MigrSetNote(kMnFail, 15000);
                Log("net: migration: the successor's server didn't answer, giving up");
            }
        }
    }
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
    NetNoteVoluntaryLeave();
    NetClearRemoteProps();
    MigrHostLeaving(kMigrNow);   // the host leaves: a random player takes the server over (NetUiStopServer: no)
    MigrForget();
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
    {
        std::lock_guard<std::mutex> lk(g_poseMu);
        g_lastJoinTravelUrl.clear();
    }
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

bool NetHasMapPackage(const char* pkg)
{
    return MapPackageExists(pkg);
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
        g_hostOpt.bossSelection = (o.bossSelection != 0) ? 1 : 0;
    }
    std::lock_guard<std::mutex> lk(g_mu);
    g_ui.version++;
}

NetHostOptions NetGetHostOptions() { return HostOptions(); }
int NetModeMaxPlayers(int modeIdx) { EnsureCustomContentLoaded(); return kModes[std::max(0, std::min(modeIdx, kModeCount - 1))].maxPlayers; }
bool NetModeIsEsc(int modeIdx) { EnsureCustomContentLoaded(); return kModes[std::max(0, std::min(modeIdx, kModeCount - 1))].isEsc; }
bool NetModeIsListen(int modeIdx) { EnsureCustomContentLoaded(); return kModes[std::max(0, std::min(modeIdx, kModeCount - 1))].listen; }
int NetUiModeCount() { EnsureCustomContentLoaded(); return kModeCount; }
std::wstring NetModeRules(int modeIdx, bool en)
{
    EnsureCustomContentLoaded();
    int m = std::max(0, std::min(modeIdx, kModeCount - 1));
    return en ? (kModes[m].rulesEn ? kModes[m].rulesEn : L"") : (kModes[m].rulesRu ? kModes[m].rulesRu : L"");
}
std::string NetModeMapSet(int modeIdx)
{
    EnsureCustomContentLoaded();
    int m = std::max(0, std::min(modeIdx, kModeCount - 1));
    return kModes[m].mapSet ? kModes[m].mapSet : "mp";
}
void NetRefreshCustomContent()
{
    g_customContentLoaded = true;
    RefreshCustomContentImpl();
}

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

// ---- Host migration (net.h): the game thread's part ----

namespace {

// NetThread (MIGR_SEEK): a migrating client lists the servers (its probes carry the server's token, so a successor
// serving "IP only" answers too) and joins the one with the server's token: LAN / saved before Steam
void RunMigrSeek()
{
    uint32_t tok = 0;
    std::vector<std::string> ips;
    {
        std::lock_guard<std::mutex> lk(g_migMu);
        g_mig.seekQueued = false;
        if (g_mig.phase != kMigrSeek) return;
        tok = g_mig.token;
        ips = g_mig.probeIps;
    }
    RunUnifiedRefresh(&ips, tok);
    NetServerEntry pick;
    bool found = false, inSteamLobby = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (const auto& e : g_ui.servers) {
            if (e.migr != tok || e.isLocalSelf || !e.online) continue;
            if (!found || (pick.source == kSrvSteam && e.source != kSrvSteam)) { pick = e; found = true; }
        }
        inSteamLobby = g_ui.role == "CLIENT" && g_ui.lobbyId != 0;
    }
    if (!found) {
        Log("net: migration: the successor's server isn't up yet (token %u)", tok);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_migMu);
        if (g_mig.phase != kMigrSeek || g_mig.token != tok) return;
        g_mig.phase = kMigrJoining;
        g_mig.joinAt = GetTickCount();
    }
    Log("net: migration: the successor's server: %s \"%s\" %s %s", pick.id.c_str(), pick.name.c_str(),
        pick.mode.c_str(), pick.map.c_str());
    // a LAN / IP join: the old Steam lobby (Steam handed it to a member) is left
    if (pick.source != kSrvSteam && inSteamLobby) QueueBridgeReq("LEAVE");
    if (!ConnectServerEntry(pick, true)) {
        std::lock_guard<std::mutex> lk(g_migMu);
        if (g_mig.phase == kMigrJoining) g_mig.phase = kMigrSeek;
    }
}

uint64_t MigrMyIds(uint64_t& steamId)
{
    {
        std::lock_guard<std::mutex> lk(g_mu);
        steamId = g_ui.steamId;
    }
    std::lock_guard<std::mutex> lk(g_poseMu);
    return g_myPoseSenderId;
}

// The successor: it hosts the plan's mode, map and options with the server's token
void MigrBecomeHost(const VrNetMigrPkt& plan)
{
    const int m = NetUiModeByTag(plan.mode);
    int mapIdx = -1;
    if (m >= 0 && kModes[m].listen) {
        int cnt = 0;
        const MapDef* maps = MapListForMode(m, cnt);
        for (int i = 0; i < cnt; ++i)
            if (!_stricmp(maps[i].pkg, plan.map)) { mapIdx = i; break; }
    }
    if (m < 0 || mapIdx < 0) {
        std::lock_guard<std::mutex> lk(g_migMu);
        MigrSetNote(kMnBad, 15000);
        Log("net: migration: the plan's mode/map \"%s\" \"%s\" can't be hosted", plan.mode, plan.map);
        return;
    }
    NetHostOptions o;
    o.maxPlayers = std::max(0, std::min((int)plan.maxPlayers, 16));
    o.access = std::max(0, std::min((int)plan.access, 2));
    o.timeLimit = std::max(0, std::min((int)plan.timeLimit, 240));
    o.pointsToWin = std::max(0, std::min((int)plan.pointsToWin, 9999));
    NetUiSelect(m, mapIdx);
    NetSetHostOptions(o);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_migAdoptToken = plan.token;
    }
    {
        std::lock_guard<std::mutex> lk(g_migMu);
        MigrSetNote(kMnSucc, 15000);
    }
    Log("net: migration: the host left, we host the server now (%s %s, token %u, max %d, access %d)", plan.mode,
        plan.map, plan.token, o.maxPlayers, o.access);
    NetUiHost();
}

// The others: they look for the successor's server (its address as the old host saw it, the old server's, the LAN,
// the Steam lobbies), 90 s
void MigrStartSeek(const VrNetMigrPkt& plan, const std::string& oldSrvIp)
{
    std::vector<std::string> ips;
    if (plan.succIp) {
        in_addr a = {};
        a.s_addr = plan.succIp;
        char b[32] = "";
        inet_ntop(AF_INET, &a, b, sizeof b);
        if ((ntohl(plan.succIp) >> 24) != 127 && b[0]) ips.push_back(b);   // loopback: the old host's machine
    }
    if (!oldSrvIp.empty() && std::find(ips.begin(), ips.end(), oldSrvIp) == ips.end()) ips.push_back(oldSrvIp);
    const DWORD now = GetTickCount();
    std::string ipList;
    for (const auto& ip : ips) ipList += (ipList.empty() ? "" : ",") + ip;
    {
        std::lock_guard<std::mutex> lk(g_migMu);
        g_mig.phase = kMigrSeek;
        g_mig.token = plan.token;
        g_mig.deadline = now + 90000;
        g_mig.nextSeek = now;
        g_mig.joinAt = 0;
        g_mig.seekQueued = false;
        g_mig.probeIps = ips;
        MigrSetNote(kMnSeek, 0);
    }
    Log("net: migration: the host left, seeking successor %016llx's server (token %u, probes %s)",
        (unsigned long long)plan.succId, plan.token, ipList.empty() ? "LAN/Steam" : ipList.c_str());
}

static void NetTickHostMatchEnd(DWORD now)
{
    static uintptr_t s_matchOverGame = 0;
    static DWORD s_matchOverAt = 0;
    static bool s_travelSent = false;
    if (!NetIsHostingServer() || BossModeIsActiveHost() || LiveGameNetMode() != 2 || EngineInServerTravel()) {
        s_matchOverGame = 0;
        s_matchOverAt = 0;
        s_travelSent = false;
        return;
    }
    uintptr_t pc = CameraPlayerController();
    char ppath[160] = "";
    if (!pc || !ObjPath(pc, ppath, sizeof ppath)) return;
    const bool isMp = !_strnicmp(ppath, "MP_", 3);
    const bool isEsc = !_strnicmp(ppath, "ESC_", 4);
    if (!isMp && !isEsc) {
        s_matchOverGame = 0;
        s_matchOverAt = 0;
        s_travelSent = false;
        return;
    }
    static int oWi = -2, oGame = -2;
    if (oWi == -2) {
        oWi = PropOffset("Engine.Actor.WorldInfo");
        oGame = PropOffset("Engine.WorldInfo.Game");
    }
    uintptr_t wi = (oWi >= 0) ? ReadU32(pc + oWi) : 0;
    uintptr_t game = (wi && IsLiveObject(wi) && oGame >= 0) ? ReadU32(wi + oGame) : 0;
    if (!game || !IsLiveObject(game)) return;
    uintptr_t frame = ReadU32(game + 0x28);
    uintptr_t state = frame ? ReadU32(frame + 0x04) : 0;
    char sn[64] = "";
    if (state) ObjName(state, sn, sizeof sn);
    if (_stricmp(sn, "MatchOver") == 0) {
        if (s_matchOverGame != game) {
            s_matchOverGame = game;
            s_matchOverAt = now;
            s_travelSent = false;
            Log("net: host MatchOver detected on %s (returning everyone to lobby in 12s)", ppath);
        } else if (!s_travelSent && (now - s_matchOverAt) >= 12000u) {
            s_travelSent = true;
            const char* lobbyUrl = isEsc
                ? "UI_Lobby_ESC_m?game=TransContent.TnLobbyGame?GameTeamStatus=2?listen"
                : "UI_Lobby_m?game=TransContent.TnLobbyGame?GameTeamStatus=3?listen";
            Log("net: MatchOver -> returning all players to Game Lobby (%s)", lobbyUrl);
            GfxQueueServerTravel(lobbyUrl);
        }
    } else if (s_matchOverGame == game) {
        s_matchOverGame = 0;
        s_matchOverAt = 0;
        s_travelSent = false;
    }
}

}  // namespace

void NetMigrTick()
{
    const DWORD now = GetTickCount();
    NetTickHostMatchEnd(now);
    const int nm = LiveGameNetMode();
    if (nm == 3) g_migInMatchTick = now;

    // the host: its server is "up" for seeking clients once its map is loaded (the beacon's migr=, the lobby's tag)
    bool hosting = false, ready = false, roleHost = false;
    uint32_t tok = 0;
    int access = 0;
    uint64_t lobby = 0, tagged = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        hosting = g_hostBeaconActive;
        tok = g_migToken;
        ready = g_migReady;
        access = g_hostAccess;
        roleHost = g_ui.role == "HOST";
        lobby = g_ui.lobbyId;
        tagged = g_migTaggedLobby;
    }
    if (hosting && tok && !ready && nm == 2) {
        uintptr_t pc = CameraPlayerController();
        char path[256] = "";
        if (pc && ObjPath(pc, path, sizeof path) && (!_strnicmp(path, "MP_", 3) || !_strnicmp(path, "ESC_", 4))) {
            {
                std::lock_guard<std::mutex> lk(g_mu);
                if (g_migToken == tok) g_migReady = true;
            }
            ready = true;
            Log("net: migration: the server is up (token %u)", tok);
        }
    }
    if (hosting && tok && ready && access < 1 && roleHost && lobby && lobby != tagged) {
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_migTaggedLobby = lobby;
        }
        char cmd[32];
        _snprintf_s(cmd, _TRUNCATE, "MIGR %u", tok);
        QueueBridgeReq(cmd);
    }

    // a client: the host's plan when the host leaves (kMigrNow) or goes silent
    bool act = false, queueSeek = false;
    VrNetMigrPkt plan = {};
    std::string planSrv;
    {
        std::lock_guard<std::mutex> lk(g_migMu);
        if (g_mig.phase == kMigrIdle && g_mig.planValid) {
            if (hosting || !g_migInMatchTick || now - g_migInMatchTick > 30000) {
                g_mig.planValid = false;   // not ours any more (it hosts, or it left the match long ago)
            } else if (g_mig.plan.flags & kMigrClosed) {
                g_mig.planValid = false;
                MigrSetNote(kMnClosed, 12000);
                Log("net: migration: the host stopped the server");
            } else if ((g_mig.plan.flags & kMigrNow) || now - g_mig.planTick > 6000) {
                act = true;
                plan = g_mig.plan;
                planSrv = g_mig.planSrvIp;
                g_mig.planValid = false;
                Log("net: migration: the host %s", (plan.flags & kMigrNow) ? "left" : "went silent 6 s");
            }
        }
        if (g_mig.phase == kMigrSeek) {
            if ((int)(now - g_mig.deadline) >= 0) {
                g_mig.phase = kMigrIdle;
                MigrSetNote(kMnFail, 15000);
                Log("net: migration: the successor's server wasn't found in 90 s");
            } else if ((int)(now - g_mig.nextSeek) >= 0 && !g_mig.seekQueued) {
                g_mig.nextSeek = now + 3000;
                g_mig.seekQueued = true;
                queueSeek = true;
            }
        } else if (g_mig.phase == kMigrJoining) {
            if (nm == 3 && now - g_mig.joinAt > 20000) {
                g_mig.phase = kMigrIdle;
                MigrSetNote(kMnDone, 8000);
                Log("net: migration: in the successor's match");
            } else if (now - g_mig.joinAt > 45000) {
                if ((int)(g_mig.deadline - now) > 0) {
                    g_mig.phase = kMigrSeek;
                    g_mig.nextSeek = now;
                } else {
                    g_mig.phase = kMigrIdle;
                    MigrSetNote(kMnFail, 15000);
                }
                Log("net: migration: no match 45 s after the join, %s", g_mig.phase == kMigrSeek ? "seeking again" : "giving up");
            }
        }
    }
    if (queueSeek) QueueBridgeReq("MIGR_SEEK");
    if (act) {
        uint64_t steamId = 0;
        const uint64_t myId = MigrMyIds(steamId);
        if (!plan.succId) {
            std::lock_guard<std::mutex> lk(g_migMu);
            MigrSetNote(kMnClosed, 12000);
            Log("net: migration: no successor (no other player's game sent the heartbeat), the server is over");
        } else if (plan.succId == myId || (steamId && plan.succId == steamId)) {
            MigrBecomeHost(plan);
        } else {
            MigrStartSeek(plan, planSrv);
        }
    }
}

// The host ends the server for everyone: its clients get kMigrClosed (no hand-over), then it leaves
void NetUiStopServer()
{
    MigrHostLeaving(kMigrClosed);
    NetUiLeave();
}

uint64_t NetMigrSuccessor()
{
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_hostBeaconActive || !g_migToken) return 0;
    }
    std::lock_guard<std::mutex> lk(g_migMu);
    return g_mig.succId;
}

std::wstring NetMigrNote(bool en)
{
    std::lock_guard<std::mutex> lk(g_migMu);
    int k = kMnNone;
    if (g_mig.phase == kMigrSeek) k = kMnSeek;
    else if (g_mig.phase == kMigrJoining) k = kMnJoin;
    else if (g_mig.note != kMnSeek && g_mig.note != kMnJoin && (int)(g_mig.noteUntil - GetTickCount()) > 0) k = g_mig.note;
    if (en) {
        switch (k) {
        case kMnSucc:   return L"Host left: you are now the host and admin";
        case kMnSeek:   return L"Host left: searching for new host's server...";
        case kMnJoin:   return L"Connecting to the new host's server...";
        case kMnFail:   return L"New host's server not found";
        case kMnDone:   return L"Server migrated to a new host";
        case kMnClosed: return L"Host stopped the server";
        case kMnBad:    return L"Server migration plan invalid";
        default:        return std::wstring();
        }
    }
    switch (k) {
    case kMnSucc:   return L"\x0422\x0435\x043F\x0435\x0440\x044C \x0432\x044B \x0445\x043E\x0441\x0442 \x0438 \x0430\x0434\x043C\x0438\x043D \x0441\x0435\x0440\x0432\x0435\x0440\x0430";
    case kMnSeek:   return L"\x0425\x043E\x0441\x0442 \x0432\x044B\x0448\x0435\x043B: \x0438\x0449\x0435\x043C \x043D\x043E\x0432\x044B\x0439 \x0441\x0435\x0440\x0432\x0435\x0440...";
    case kMnJoin:   return L"\x0412\x0445\x043E\x0434 \x043D\x0430 \x0441\x0435\x0440\x0432\x0435\x0440 \x043D\x043E\x0432\x043E\x0433\x043E \x0445\x043E\x0441\x0442\x0430...";
    case kMnFail:   return L"\u0421\u0435\u0440\u0432\u0435\u0440 \u043D\u043E\u0432\u043E\u0433\u043E \u0445\u043E\u0441\u0442\u0430 \u043D\u0435 \u043D\u0430\u0439\u0434\u0435\u043D";
    case kMnDone:   return L"\u0421\u0435\u0440\u0432\u0435\u0440 \u043F\u0435\u0440\u0435\u0448\u0451\u043B \u043A \u043D\u043E\u0432\u043E\u043C\u0443 \u0445\u043E\u0441\u0442\u0443";
    case kMnClosed: return L"\u0425\u043E\u0441\u0442 \u043E\u0441\u0442\u0430\u043D\u043E\u0432\u0438\u043B \u0441\u0435\u0440\u0432\u0435\u0440";
    case kMnBad:    return L"\u041F\u043B\u0430\u043D \u043F\u0435\u0440\u0435\u0434\u0430\u0447\u0438 \u0441\u0435\u0440\u0432\u0435\u0440\u0430 \u043D\u0435\u0433\u043E\u0434\u0435\u043D";
    default:        return std::wstring();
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

void NetPublishSdkState(const VrNetSdkPkt& pkt)
{
    std::lock_guard<std::mutex> lk(g_sdkMu);
    g_localSdkPkt = pkt;
    g_hasLocalSdkPkt = true;
    g_localSdkDirty = true;
}

bool NetGetLatestHostSdkPkt(VrNetSdkPkt& out)
{
    if (!g_hasHostSdkPktAtomic.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lk(g_sdkMu);
    if (!g_hasHostSdkPkt) return false;
    out = g_hostSdkPkt;
    return true;
}

int NetGetRemoteSdkPkts(VrNetSdkPkt* out, int maxCount)
{
    if (!out || maxCount <= 0) return 0;
    std::lock_guard<std::mutex> lk(g_sdkMu);
    int n = 0;
    for (const auto& kv : g_remoteSdkPkts) {
        if (n >= maxCount) break;
        out[n++] = kv.second;
    }
    return n;
}

void NetSetLobbySdkMod(const std::string& modId, uint32_t modHash)
{
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_hostModId = modId;
        g_hostModHash = modHash;
    }
    char cmd[96];
    _snprintf_s(cmd, _TRUNCATE, "MOD %s %08X", modId.empty() ? "-" : modId.c_str(), (unsigned)modHash);
    QueueBridgeReq(cmd);
}

void NetPublishLocalProp(const VrNetPropPkt& pkt, bool important)
{
    if (!pkt.propId) return;
    std::lock_guard<std::mutex> lk(g_propMu);
    auto& o = g_localProps[pkt.propId];
    const uint8_t prevState = o.pkt.state;
    const DWORD lastTick = o.lastSendTick;
    o.pkt = pkt;
    o.lastSendTick = lastTick;
    if (important || prevState != pkt.state) {
        o.urgentRepeats = important ? 2 : 1;
        o.dirty = true;
    } else {
        o.dirty = true;
    }
}

bool NetHasRemoteProps() { return InterlockedCompareExchange(&g_remotePropCount, 0, 0) > 0; }

int NetGetRemoteProps(NetRemoteProp* out, int maxCount)
{
    if (!out || maxCount <= 0) return 0;
    DWORD now = GetTickCount();
    std::lock_guard<std::mutex> lk(g_propMu);
    int n = 0;
    for (const auto& ent : g_remoteProps) {
        if (now - ent.currTick > 120000) continue;
        if (n >= maxCount) break;
        out[n++] = ent;
    }
    return n;
}

void NetClearRemoteProps()
{
    {
        std::lock_guard<std::mutex> lk(g_propMu);
        g_localProps.clear();
        g_remoteProps.clear();
        InterlockedExchange(&g_remotePropCount, 0);
    }
    {
        std::lock_guard<std::mutex> lk(g_sdkMu);
        g_hasHostSdkPkt = false;
        g_hasHostSdkPktAtomic.store(false, std::memory_order_release);
        g_remoteSdkPkts.clear();
    }
    {
        std::lock_guard<std::mutex> lk(g_poseMu);
        g_remotePoses.clear();
        InterlockedExchange(&g_remotePoseCount, 0);
    }
}

void NetPublishBossState(const VrNetBossPkt& pkt)
{
    VrNetBossPkt cp = pkt;
    if (!ValidateAndSanitizeBossPkt(cp)) return;
    DWORD now = GetTickCount();
    std::lock_guard<std::mutex> lk(g_poseMu);
    const bool hadGrab = g_localBossValid && ((g_localBossPkt.flags & kVrBossGrabbing) != 0);
    const bool hasGrab = ((cp.flags & kVrBossGrabbing) != 0);
    const bool hadFlame = g_localBossValid && ((g_localBossPkt.flags & kVrBossFiringFlame) != 0);
    const bool hasFlame = ((cp.flags & kVrBossFiringFlame) != 0);
    if (hadGrab != hasGrab || cp.phase != g_localBossPkt.phase || cp.roundCount != g_localBossPkt.roundCount)
        g_localBossUrgent = 5;
    else if (hadFlame != hasFlame && g_localBossUrgent < 3)
        g_localBossUrgent = 3;
    g_localBossPkt = cp;
    g_localBossTick = now;
    g_localBossValid = (cp.phase != kBossOff);
    g_netBossPkt = cp;
    g_netBossTick = now;
    g_netBossValid = (cp.phase != kBossOff);
    g_netBossValidAtomic.store(g_netBossValid, std::memory_order_release);
}

bool NetGetBossState(VrNetBossPkt& out)
{
    DWORD now = GetTickCount();
    if (!g_netBossValidAtomic.load(std::memory_order_acquire)) return false;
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
    g_localBossUrgent = 0;
    g_localBossPkt = {};
    g_netBossValid = false;
    g_netBossValidAtomic.store(false, std::memory_order_release);
    g_netBossPkt = {};
    g_localClientGrabValid = false;
    g_localClientGrabPkt = {};
    g_localClientGrabUrgent = 0;
    g_rxClientGrabValid = false;
    g_rxClientGrabPkt = {};
    g_localClientEscapePkt = {};
    g_localClientEscapeUrgent = 0;
    g_rxClientEscapeHash = 0;
    g_rxClientEscapeTick = 0;
    g_rxClientEscapePending = false;
}

void NetPublishClientBossGrab(uint32_t bossNameHash, uint32_t victimHash, const float grabPos[3], bool active)
{
    VrNetBossPkt cp = {};
    cp.magic = kVrBossMagic;
    cp.version = 2;
    cp.phase = kBossActive;
    cp.flags = (uint8_t)(kVrBossClientGrab | (active ? kVrBossGrabbing : 0));
    cp.bossNameHash = bossNameHash;
    cp.bossHpMax = 5800.0f;
    cp.grabVictimHash = active ? victimHash : 0;
    if (active && grabPos) memcpy(cp.grabPos, grabPos, 12);
    if (!ValidateAndSanitizeBossPkt(cp)) return;
    DWORD now = GetTickCount();
    std::lock_guard<std::mutex> lk(g_poseMu);
    g_localClientGrabPkt = cp;
    g_localClientGrabTick = now;
    if (!active && g_localClientGrabValid) g_localClientGrabUrgent = 3;
    g_localClientGrabValid = active;
}

bool NetGetClientBossGrab(uint32_t& outBossHash, uint32_t& outVictimHash, float outPos[3], bool& outActive)
{
    DWORD now = GetTickCount();
    std::lock_guard<std::mutex> lk(g_poseMu);
    if (!g_rxClientGrabValid || (now - g_rxClientGrabTick) > 800) {
        outBossHash = 0;
        outVictimHash = 0;
        outActive = false;
        return false;
    }
    outBossHash = g_rxClientGrabPkt.bossNameHash;
    outVictimHash = g_rxClientGrabPkt.grabVictimHash;
    if (outPos) memcpy(outPos, g_rxClientGrabPkt.grabPos, 12);
    outActive = (g_rxClientGrabPkt.flags & kVrBossGrabbing) != 0 && outVictimHash != 0;
    return true;
}

void NetPublishClientBossEscape(uint32_t victimHash)
{
    if (!victimHash) return;
    VrNetBossPkt cp = {};
    cp.magic = kVrBossMagic;
    cp.version = 2;
    cp.phase = kBossActive;
    cp.flags = kVrBossClientEscape;
    cp.bossHpMax = 5800.0f;
    cp.grabVictimHash = victimHash;
    if (!ValidateAndSanitizeBossPkt(cp)) return;
    std::lock_guard<std::mutex> lk(g_poseMu);
    g_localClientEscapePkt = cp;
    g_localClientEscapeUrgent = 5;
}

bool NetConsumeClientBossEscape(uint32_t& outVictimHash)
{
    DWORD now = GetTickCount();
    std::lock_guard<std::mutex> lk(g_poseMu);
    if (!g_rxClientEscapePending || (now - g_rxClientEscapeTick) > 1500) {
        g_rxClientEscapePending = false;
        outVictimHash = 0;
        return false;
    }
    outVictimHash = g_rxClientEscapeHash;
    g_rxClientEscapePending = false;
    g_rxClientEscapeHash = 0;
    return outVictimHash != 0;
}

void NetClearClientBossGrab()
{
    std::lock_guard<std::mutex> lk(g_poseMu);
    g_localClientGrabValid = false;
    g_localClientGrabPkt = {};
    g_localClientGrabUrgent = 0;
    g_rxClientGrabValid = false;
    g_rxClientGrabPkt = {};
    g_localClientEscapePkt = {};
    g_localClientEscapeUrgent = 0;
    g_rxClientEscapeHash = 0;
    g_rxClientEscapeTick = 0;
    g_rxClientEscapePending = false;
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
            strncpy_s(g_asTraceFilter, *filt ? filt : "ActionScriptBinding", _TRUNCATE);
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
    if (!_strnicmp(args, "hostopt ", 8)) {
        int acc = -1, tl = -1, br = -1;
        sscanf_s(args + 8, "%d %d %d", &acc, &tl, &br);
        NetHostOptions ho = HostOptions();
        if (acc >= 0 && acc <= 2) ho.access = acc;
        if (tl >= 0 && tl <= 240) ho.timeLimit = tl;
        if (br == 0 || br == 1) ho.bossSelection = br;
        NetSetHostOptions(ho);
        Log("net: hostopt set access=%d timeLimit=%d bossRot=%d", ho.access, ho.timeLimit, ho.bossSelection);
        return;
    }
    if (!_strnicmp(args, "host ", 5) || !_strnicmp(args, "serverupdate ", 13)) {
        const bool isUpd = !_strnicmp(args, "serverupdate ", 13);
        const char* pArgs = args + (isUpd ? 13 : 5);
        char mTok[32] = "", mapTok[64] = "", opt3[32] = "";
        sscanf_s(pArgs, "%31s %63s %31s", mTok, (unsigned)sizeof(mTok), mapTok, (unsigned)sizeof(mapTok),
                 opt3, (unsigned)sizeof(opt3));
        int modeIdx = -1;
        for (int i = 0; i < kModeCount; i++) {
            if (!_stricmp(mTok, kModes[i].shortKey) || !_stricmp(mTok, kModes[i].tag)) { modeIdx = i; break; }
        }
        if (modeIdx < 0) { Log("net: unknown mode '%s'", mTok); return; }
        if (opt3[0]) {
            NetHostOptions ho = HostOptions();
            if (!_stricmp(opt3, "rot") || !_stricmp(opt3, "rotation")) ho.bossSelection = 1;
            else if (!_stricmp(opt3, "host") || !_stricmp(opt3, "alwayshost")) ho.bossSelection = 0;
            NetSetHostOptions(ho);
        }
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
        {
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
        }
        {
            std::lock_guard<std::mutex> lk(g_propMu);
            Log("net: propstatus propTx=%llu propRx=%llu localProps=%d remoteProps=%d",
                (unsigned long long)g_propTxCount, (unsigned long long)g_propRxCount,
                (int)g_localProps.size(), (int)g_remoteProps.size());
            for (const auto& rp : g_remoteProps) {
                const auto& c = rp.curr;
                Log("net:   prop id=%08X cls=%08X state=%u age=%lums pos=(%.0f %.0f %.0f)",
                    c.propId, c.classHash, c.state, now - rp.currTick, c.pos[0], c.pos[1], c.pos[2]);
            }
        }
        return;
    }
    if (!_stricmp(args, "iktest")) {
        VrNetPosePkt tp = {};
        tp.magic = kVrPoseMagic;
        tp.version = 2;
        tp.flags = kVrPoseHeadOk | kVrPoseLeftOk | kVrPoseRightOk;
        tp.extFlags = kVrPoseTightCol;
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
        badNaN.magic = kVrPoseMagic; badNaN.version = 2;
        badNaN.headQ[3] = badNaN.handQ[0][3] = badNaN.handQ[1][3] = 1.0f;
        badNaN.pawnLoc[0] = NAN;
        bool p1 = !ValidateAndSanitizePosePkt(badNaN);

        VrNetPosePkt badZeroQ = {};
        badZeroQ.magic = kVrPoseMagic; badZeroQ.version = 2;
        bool p2 = !ValidateAndSanitizePosePkt(badZeroQ);

        VrNetPosePkt bigP = {};
        bigP.magic = kVrPoseMagic; bigP.version = 2;
        bigP.flags = kVrPoseHeadOk | kVrPoseClimbing;
        bigP.extFlags = kVrPoseTightCol;
        bigP.headQ[3] = bigP.handQ[0][3] = bigP.handQ[1][3] = 1.0f;
        bigP.standEyeM = 99.0f;
        bigP.handFromHeadM[0][0] = 50.0f;
        bool p3 = ValidateAndSanitizePosePkt(bigP) && fabsf(bigP.standEyeM - 2.00f) < 1e-4f &&
                  fabsf(bigP.handFromHeadM[0][0] - 1.35f) < 1e-4f &&
                  (bigP.flags & kVrPoseClimbing) && (bigP.extFlags & kVrPoseTightCol);

        VrNetPosePkt v1P = {};
        v1P.magic = kVrPoseMagic; v1P.version = 1; v1P.bodyYawRad = 1.25f;
        v1P.headQ[3] = v1P.handQ[0][3] = v1P.handQ[1][3] = 1.0f;
        bool p4 = ValidateAndSanitizePosePkt(v1P) && v1P.version == 2 && fabsf(v1P.pelvisYawRad - 1.25f) < 1e-4f;
        bool poseOk = p1 && p2 && p3 && p4;

        VrNetBossPkt bNaN = {}; bNaN.magic = kVrBossMagic; bNaN.version = 1; bNaN.bossHp = NAN;
        VrNetBossPkt bBadPh = {}; bBadPh.magic = kVrBossMagic; bBadPh.version = 1; bBadPh.phase = 99;
        VrNetBossPkt bGood = {}; bGood.magic = kVrBossMagic; bGood.version = 1; bGood.phase = kBossActive; bGood.bossHp = 4500; bGood.bossHpMax = 5800;
        VrNetBossPkt bV2 = {}; bV2.magic = kVrBossMagic; bV2.version = 2; bV2.phase = kBossActive; bV2.bossHp = 4500; bV2.bossHpMax = 5800;
        bV2.armorIntactMask = 0x55u; bV2.armorStageMask = 0x0012u;
        bV2.roundCount = 2; bV2.grabVictimHash = 0x12345678u; bV2.grabPos[0] = 100.0f;
        VrNetBossPkt bV2BadPos = bV2; bV2BadPos.grabPos[1] = NAN;
        bool bossOk = !ValidateAndSanitizeBossPkt(bNaN) && !ValidateAndSanitizeBossPkt(bBadPh) &&
                      ValidateAndSanitizeBossPkt(bGood) && bGood.version == 2 &&
                      bGood.armorIntactMask == 0x7Fu && bGood.armorPlateCount == 7 && bGood.armorStageMask == 0 &&
                      ValidateAndSanitizeBossPkt(bV2) && bV2.armorPlateCount == 4 &&
                      ((bV2.armorStageMask >> 2) & 3u) == 3u && (bV2.armorStageMask & 3u) == 2u &&
                      !ValidateAndSanitizeBossPkt(bV2BadPos);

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
            NetClearRemoteProps();
            MigrHostLeaving(kMigrNow);
            MigrForget();
            {
                std::lock_guard<std::mutex> lk(g_mu);
                g_hostBeaconActive = false;
                g_hostTravelUrl.clear();
            }
            BossModeSetHostActive(false, 0);
            NetClearBossState();
            NetSetTcpDriver(true);
            NetProtectLobbyEntry(25000);
            SetConnectedServerAddr(addr.c_str());
            if (!EngineBruticusLoaded()) GfxQueueBruticusPreload(true);
            NativeUiNoteJoin();   // netui watches the connection: no answer -> cancelled
            GfxQueueClientTravel((addr + NameUrlOption()).c_str());
        } else {
            Log("net: security: blocked invalid join addr \"%s\"", addrRaw);
        }
        return;
    }
    if (!_stricmp(args, "migr") || !_strnicmp(args, "migr ", 5)) {
        const char* sub = args + 4;
        while (*sub == ' ') sub++;
        if (!_strnicmp(sub, "fakeplan", 8)) {
            // "migr fakeplan self|other [now]": a plan as if from our server's host, the successor us or another
            const bool self = strstr(sub, "self") != nullptr;
            const bool nowFlag = strstr(sub, " now") != nullptr;
            uint64_t steamId = 0;
            const uint64_t myId = MigrMyIds(steamId);
            const NetHostOptions o = HostOptions();
            int m = 0, mi = 0;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                m = std::max(0, std::min(g_ui.selMode, kModeCount - 1));
                mi = g_ui.selMap;
            }
            VrNetMigrPkt mp = {};
            mp.magic = kVrMigrMagic;
            mp.version = 1;
            mp.kind = kMigrPlan;
            mp.flags = nowFlag ? kMigrNow : 0;
            mp.access = (uint8_t)std::max(0, std::min(o.access, 2));
            mp.senderId = 0x7E57u;
            mp.token = MigrNewToken();
            mp.succId = self ? (steamId ? steamId : myId) : 0x1234u;
            in_addr lo = {};
            inet_pton(AF_INET, "127.0.0.1", &lo);
            mp.succIp = lo.s_addr;
            mp.maxPlayers = (int16_t)o.maxPlayers;
            mp.timeLimit = (int16_t)o.timeLimit;
            mp.pointsToWin = (int16_t)std::min(o.pointsToWin, 32000);
            strncpy_s(mp.mode, NetModeTag(m).c_str(), _TRUNCATE);
            strncpy_s(mp.map, NetMapPackage(m, mi).c_str(), _TRUNCATE);
            const DWORD now = GetTickCount();
            g_migInMatchTick = now;
            {
                std::lock_guard<std::mutex> lk(g_migMu);
                g_mig.phase = kMigrIdle;
                g_mig.plan = mp;
                g_mig.planValid = true;
                g_mig.planTick = now;
                g_mig.planSrvIp = "127.0.0.1";
                g_mig.ignoreUntil = 0;
            }
            Log("net: migr fakeplan: token %u successor %016llx (%s) %s %s flags %u", mp.token,
                (unsigned long long)mp.succId, self ? "us" : "another", mp.mode, mp.map, mp.flags);
            return;
        }
        uint64_t succ = NetMigrSuccessor();
        uint32_t tok = 0;
        bool ready = false;
        uint64_t tagged = 0;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            tok = g_migToken;
            ready = g_migReady;
            tagged = g_migTaggedLobby;
        }
        std::lock_guard<std::mutex> lk(g_migMu);
        Log("net: migr host token=%u ready=%d tagged=%llu successor=%016llx | client plan=%d (token %u succ %016llx "
            "flags %u age %lu ms) phase=%d seekToken=%u note=%d inMatchAge=%lu ms",
            tok, ready ? 1 : 0, (unsigned long long)tagged, (unsigned long long)succ, g_mig.planValid ? 1 : 0,
            g_mig.plan.token, (unsigned long long)g_mig.plan.succId, g_mig.plan.flags,
            g_mig.planValid ? (unsigned long)(GetTickCount() - g_mig.planTick) : 0ul, g_mig.phase, g_mig.token,
            g_mig.note, g_migInMatchTick ? (unsigned long)(GetTickCount() - g_migInMatchTick) : 0ul);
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

namespace {

bool TuneReadU32(uintptr_t addr, uint32_t& out)
{
    __try {
        out = *(const uint32_t*)addr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TuneWriteU32(uintptr_t addr, uint32_t val)
{
    __try {
        *(uint32_t*)addr = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TuneReadI32(uintptr_t addr, int& out)
{
    __try {
        out = *(const int*)addr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TuneWriteI32(uintptr_t addr, int val)
{
    __try {
        *(int*)addr = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TuneReadF32(uintptr_t addr, float& out)
{
    __try {
        out = *(const float*)addr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TuneWriteF32(uintptr_t addr, float val)
{
    __try {
        *(float*)addr = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ReadGWorldTuneState(uintptr_t& outNetDrv,
                         uintptr_t& outActorsData, int& outActorsNum,
                         uintptr_t& outWorldInfo, int& outNetMode)
{
    outNetDrv = outActorsData = outWorldInfo = 0;
    outActorsNum = 0;
    outNetMode = -1;
    const uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    if (!base) return false;
    auto nt = (const IMAGE_NT_HEADERS*)(base + ((const IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != kExpectedTimestamp) return false;
    uintptr_t gw = 0;
    if (!NetRdVal(base + kRvaGWorld, gw) || gw < 0x10000u) return false;
    uintptr_t netDrv = 0;
    if (NetRdVal(gw + 0x158u, netDrv) && netDrv >= 0x10000u) outNetDrv = netDrv;
    uintptr_t level = 0;
    if (NetRdVal(gw + 0x40u, level) && level >= 0x10000u) {
        uintptr_t actorsData = 0;
        int actorsNum = 0;
        if (NetRdVal(level + 0x28u, actorsData) && NetRdVal(level + 0x2Cu, actorsNum)) {
            outActorsData = actorsData;
            outActorsNum = actorsNum;
            if (outActorsData >= 0x10000u && outActorsNum > 0) {
                uintptr_t wi = 0;
                uint8_t nm = 0xFFu;
                if (NetRdVal(outActorsData, wi) && wi >= 0x10000u) {
                    outWorldInfo = wi;
                    if (NetRdVal(wi + 0x3E4u, nm) && nm <= 3u) outNetMode = (int)nm;
                }
            }
        }
    }
    return true;
}

}  // namespace

void NetTuneEngineRates(bool includeCdos)
{
    static uintptr_t s_lastNetDrv = 0;
    static DWORD s_lastCheck = 0;
    static bool s_cdoDone = false;

    const DWORD now = GetTickCount();
    const bool wantCdo = includeCdos || !s_cdoDone;
    if (!wantCdo && now - s_lastCheck < 1000u) return;
    if (ObjCount() == 0) return;

    uintptr_t netDrv = 0, actorsData = 0, worldInfo = 0;
    int actorsNum = 0, nm = -1;
    ReadGWorldTuneState(netDrv, actorsData, actorsNum, worldInfo, nm);
    s_lastCheck = now;
    const bool newDrv = (netDrv && netDrv != s_lastNetDrv);
    s_lastNetDrv = netDrv;

    if (g_tcpPatched && !g_netTickGatePatched) PatchWorldNetTickGate(true);

    constexpr int   kWantNetSpeed          = 100000;
    constexpr int   kWantServerTick        = 144;
    constexpr float kWantClientTicksPerSec = 2000.0f;
    constexpr int   kWantTotalBw           = 1200000;
    constexpr int   kWantMinDynBw          = 50000;
    constexpr float kWantPlayerNetFreq     = 500.0f;
    constexpr float kWantPlayerMinNetFreq  = 60.0f;
    constexpr float kWantAiNetFreq         = 120.0f;
    constexpr float kWantAiMinNetFreq      = 30.0f;

    static bool s_offInit = false;
    static int oCurNetSpeed = -1, oCfgInetSpeed = -1, oCfgLanSpeed = -1;
    static int oPcPlayer = -1, oWiGame = -1, oWiPawnList = -1, oPawnNext = -1;
    static int oTotalBw = -1, oMaxDynBw = -1, oMinDynBw = -1;
    static int oNetFreq = -1, oMinNetFreq = -1, oPawnPri = -1;
    static int oLanTick = -1, oNetClientTicks = 0x510;
    // Verified via live UE3 reflection on IpDrv.Default__TcpNetDriver:
    static int oNetMaxClient = 0x68, oNetMaxInet = 0x6C, oNetSrvTick = 0x70, oClampTick = 0x74;
    static uint32_t mClampTick = 1u;
    static uintptr_t clsNetDrv = 0, clsPlayer = 0, clsNetConn = 0, clsPawn = 0, clsEngine = 0, clsGameInfo = 0;
    if (!s_offInit) {
        s_offInit = true;
        int o = -1;
        if ((o = PropOffset("Engine.Player.CurrentNetSpeed")) >= 0) oCurNetSpeed = o;
        if ((o = PropOffset("Engine.Player.ConfiguredInternetSpeed")) >= 0) oCfgInetSpeed = o;
        if ((o = PropOffset("Engine.Player.ConfiguredLanSpeed")) >= 0) oCfgLanSpeed = o;
        oPcPlayer = PropOffset("Engine.PlayerController.Player");
        oWiGame = PropOffset("Engine.WorldInfo.Game");
        oWiPawnList = PropOffset("Engine.WorldInfo.PawnList");
        oPawnNext = PropOffset("Engine.Pawn.NextPawn");
        oTotalBw = PropOffset("Engine.GameInfo.TotalNetBandwidth");
        oMaxDynBw = PropOffset("Engine.GameInfo.MaxDynamicBandwidth");
        oMinDynBw = PropOffset("Engine.GameInfo.MinDynamicBandwidth");
        oNetFreq = PropOffset("Engine.Actor.NetUpdateFrequency");
        oMinNetFreq = PropOffset("Engine.Actor.MinNetUpdateFrequency");
        oPawnPri = PropOffset("Engine.Pawn.PlayerReplicationInfo");
        oLanTick = PropOffset("IpDrv.TcpNetDriver.LanServerMaxTickRate");
        if ((o = PropOffset("Engine.Engine.NetClientTicksPerSecond")) >= 0) oNetClientTicks = o;
        if ((o = PropOffset("Engine.NetDriver.MaxClientRate")) >= 0) oNetMaxClient = o;
        if ((o = PropOffset("Engine.NetDriver.MaxInternetClientRate")) >= 0) oNetMaxInet = o;
        if ((o = PropOffset("Engine.NetDriver.NetServerMaxTickRate")) >= 0) oNetSrvTick = o;
        uint32_t m = 0;
        if ((o = PropOffset("Engine.NetDriver.bClampListenServerTickRate", &m)) >= 0 && m) {
            oClampTick = o;
            mClampTick = m;
        }
        uintptr_t cc = FindObject("Class");
        clsNetDrv   = cc ? FindObject("Engine.NetDriver", cc) : FindObject("Engine.NetDriver");
        clsPlayer   = cc ? FindObject("Engine.Player", cc) : FindObject("Engine.Player");
        clsNetConn  = cc ? FindObject("Engine.NetConnection", cc) : FindObject("Engine.NetConnection");
        clsPawn     = cc ? FindObject("Engine.Pawn", cc) : FindObject("Engine.Pawn");
        clsEngine   = cc ? FindObject("Engine.Engine", cc) : FindObject("Engine.Engine");
        clsGameInfo = cc ? FindObject("Engine.GameInfo", cc) : FindObject("Engine.GameInfo");
    }

    int oldDrvTick = 0, newDrvTick = 0;
    int oldMaxRate = 0, newMaxRate = 0;
    int oldInetRate = 0, newInetRate = 0;
    int clampVal = -1, dynBwVal = 0;
    float cliTicksVal = 0.0f;
    int connsTuned = 0, pawnsTuned = 0;
    bool anyChanged = false;

    auto tuneNetDriver = [&](uintptr_t drv) {
        if (!drv || !IsLiveObject(drv)) return;
        int cur = 0;
        if (TuneReadI32(drv + oNetMaxClient, cur)) {
            if (!oldMaxRate) oldMaxRate = cur;
            if (cur < kWantNetSpeed && TuneWriteI32(drv + oNetMaxClient, kWantNetSpeed)) {
                cur = kWantNetSpeed;
                anyChanged = true;
            }
            newMaxRate = cur;
        }
        if (TuneReadI32(drv + oNetMaxInet, cur)) {
            if (!oldInetRate) oldInetRate = cur;
            if (cur < kWantNetSpeed && TuneWriteI32(drv + oNetMaxInet, kWantNetSpeed)) {
                cur = kWantNetSpeed;
                anyChanged = true;
            }
            newInetRate = cur;
        }
        if (TuneReadI32(drv + oNetSrvTick, cur)) {
            if (!oldDrvTick) oldDrvTick = cur;
            if (cur < kWantServerTick && TuneWriteI32(drv + oNetSrvTick, kWantServerTick)) {
                cur = kWantServerTick;
                anyChanged = true;
            }
            newDrvTick = cur;
        }
        if (oLanTick >= 0 && TuneReadI32(drv + oLanTick, cur) && cur < kWantServerTick) {
            if (TuneWriteI32(drv + oLanTick, kWantServerTick)) anyChanged = true;
        }
        uint32_t bits = 0;
        if (mClampTick && TuneReadU32(drv + oClampTick, bits)) {
            if ((bits & mClampTick) != 0 && TuneWriteU32(drv + oClampTick, bits & ~mClampTick)) {
                bits &= ~mClampTick;
                anyChanged = true;
            }
            clampVal = (bits & mClampTick) ? 1 : 0;
        }
    };

    auto tunePlayerObj = [&](uintptr_t pl) {
        if (!pl || !IsLiveObject(pl)) return;
        bool changed = false;
        int cur = 0;
        if (oCfgInetSpeed >= 0 && TuneReadI32(pl + oCfgInetSpeed, cur) && cur < kWantNetSpeed) {
            if (TuneWriteI32(pl + oCfgInetSpeed, kWantNetSpeed)) changed = true;
        }
        if (oCfgLanSpeed >= 0 && TuneReadI32(pl + oCfgLanSpeed, cur) && cur < kWantNetSpeed) {
            if (TuneWriteI32(pl + oCfgLanSpeed, kWantNetSpeed)) changed = true;
        }
        if (oCurNetSpeed >= 0 && TuneReadI32(pl + oCurNetSpeed, cur) && cur > 0 && cur < kWantNetSpeed) {
            if (TuneWriteI32(pl + oCurNetSpeed, kWantNetSpeed)) changed = true;
        }
        if (changed) {
            ++connsTuned;
            anyChanged = true;
        }
    };

    auto tuneEngineObj = [&](uintptr_t eng) {
        if (!eng || oNetClientTicks < 0 || !IsLiveObject(eng)) return;
        float fv = 0.0f;
        if (TuneReadF32(eng + oNetClientTicks, fv)) {
            if (fv < kWantClientTicksPerSec && TuneWriteF32(eng + oNetClientTicks, kWantClientTicksPerSec)) {
                fv = kWantClientTicksPerSec;
                anyChanged = true;
            }
            cliTicksVal = fv;
        }
    };

    auto tuneGameInfoObj = [&](uintptr_t game) {
        if (!game || !IsLiveObject(game)) return;
        int bw = 0;
        if (oTotalBw >= 0 && TuneReadI32(game + oTotalBw, bw) && bw < kWantTotalBw) {
            if (TuneWriteI32(game + oTotalBw, kWantTotalBw)) anyChanged = true;
        }
        if (oMaxDynBw >= 0 && TuneReadI32(game + oMaxDynBw, bw)) {
            if (bw < kWantNetSpeed && TuneWriteI32(game + oMaxDynBw, kWantNetSpeed)) {
                bw = kWantNetSpeed;
                anyChanged = true;
            }
            dynBwVal = bw;
        }
        if (oMinDynBw >= 0 && TuneReadI32(game + oMinDynBw, bw) && bw < kWantMinDynBw) {
            if (TuneWriteI32(game + oMinDynBw, kWantMinDynBw)) anyChanged = true;
        }
    };

    auto readLiveGEngine = [&]() -> uintptr_t {
        const uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
        if (!base) return 0;
        uint32_t ge = 0;
        if (!TuneReadU32(base + kRvaGEngine, ge) || ge < 0x10000u) return 0;
        return (uintptr_t)ge;
    };

    if (wantCdo) {
        s_cdoDone = true;
        int cdoDrv = 0, cdoPl = 0, cdoEng = 0, cdoGm = 0;
        const uint32_t cnt = ObjCount();
        std::vector<int8_t> cidKind(0x2000, -1);
        for (uint32_t base = 0; base < cnt; base += 256) {
            uintptr_t objs[256];
            uint16_t cids[256];
            const uint32_t got = ObjRun(base, 256, objs, cids);
            for (uint32_t k = 0; k < got; ++k) {
                const uintptr_t o = objs[k];
                if (!o || !IsLiveObject(o)) continue;
                int kind = 0;
                const uint16_t cid = cids[k];
                if (cid < 0x2000) {
                    if (cidKind[cid] < 0) {
                        if (clsNetDrv && IsA(o, clsNetDrv)) cidKind[cid] = 1;
                        else if (clsPlayer && IsA(o, clsPlayer)) cidKind[cid] = 2;
                        else if (clsEngine && IsA(o, clsEngine)) cidKind[cid] = 3;
                        else if (clsGameInfo && IsA(o, clsGameInfo)) cidKind[cid] = 4;
                        else cidKind[cid] = 0;
                    }
                    kind = cidKind[cid];
                } else {
                    if (clsNetDrv && IsA(o, clsNetDrv)) kind = 1;
                    else if (clsPlayer && IsA(o, clsPlayer)) kind = 2;
                    else if (clsEngine && IsA(o, clsEngine)) kind = 3;
                    else if (clsGameInfo && IsA(o, clsGameInfo)) kind = 4;
                }
                if (kind == 1) { tuneNetDriver(o); ++cdoDrv; }
                else if (kind == 2) { tunePlayerObj(o); ++cdoPl; }
                else if (kind == 3) { tuneEngineObj(o); ++cdoEng; }
                else if (kind == 4) { tuneGameInfoObj(o); ++cdoGm; }
            }
        }
        if (uintptr_t ge = readLiveGEngine()) tuneEngineObj(ge);
        Log("net: CDO high-rate init (drivers=%d players=%d eng=%d games=%d cur=%d inet=%d lan=%d tick=%d rate=%d cliTicks=%.0f)",
            cdoDrv, cdoPl, cdoEng, cdoGm, oCurNetSpeed, oCfgInetSpeed, oCfgLanSpeed,
            kWantServerTick, kWantNetSpeed, cliTicksVal);
    }

    if (nm < 2 && !netDrv) return;

    if (uintptr_t ge = readLiveGEngine()) {
        tuneEngineObj(ge);
    }
    if (netDrv && IsLiveObject(netDrv)) {
        tuneNetDriver(netDrv);
        // Direct O(N_clients) connection tuning via UNetDriver::ServerConnection (+0x3C)
        // and ClientConnections TArray (+0x30 data, +0x34 num) - avoids 140 ms GObjects scans.
        if (oCurNetSpeed >= 0 || oCfgInetSpeed >= 0 || oCfgLanSpeed >= 0) {
            uint32_t srvConn = 0;
            if (TuneReadU32(netDrv + 0x3Cu, srvConn) && srvConn >= 0x10000u) {
                tunePlayerObj((uintptr_t)srvConn);
            }
            uint32_t ccData = 0;
            int ccNum = 0;
            if (TuneReadU32(netDrv + 0x30u, ccData) && TuneReadI32(netDrv + 0x34u, ccNum) &&
                ccData >= 0x10000u && ccNum > 0) {
                const int lim = std::min(ccNum, 64);
                for (int i = 0; i < lim; ++i) {
                    uint32_t conn = 0;
                    if (TuneReadU32((uintptr_t)ccData + (uintptr_t)i * 4u, conn) && conn >= 0x10000u) {
                        tunePlayerObj((uintptr_t)conn);
                    }
                }
            }
        }
    }
    if (oCurNetSpeed >= 0 || oCfgInetSpeed >= 0 || oCfgLanSpeed >= 0) {
        const uintptr_t pc = CameraPlayerController();
        if (pc && oPcPlayer >= 0 && IsLiveObject(pc)) {
            const uintptr_t lp = ReadU32(pc + oPcPlayer);
            if (lp) tunePlayerObj(lp);
        }
    }

    if (nm == 2 && worldInfo && IsLiveObject(worldInfo)) {
        const uintptr_t game = (oWiGame >= 0) ? ReadU32(worldInfo + oWiGame) : 0;
        if (game) tuneGameInfoObj(game);

        auto tunePawnObj = [&](uintptr_t a) {
            if (!a || !IsLiveObject(a)) return;
            if (clsPawn && !IsA(a, clsPawn)) return;
            bool isPlayer = (oPawnPri >= 0 && ReadU32(a + oPawnPri) != 0);
            if (!isPlayer) {
                char nmBuf[96] = "";
                if (ObjName(a, nmBuf, sizeof nmBuf) && strstr(nmBuf, "Player")) isPlayer = true;
            }
            const float wantFreq = isPlayer ? kWantPlayerNetFreq : kWantAiNetFreq;
            const float wantMin  = isPlayer ? kWantPlayerMinNetFreq : kWantAiMinNetFreq;
            bool pChanged = false;
            float fv = 0.0f;
            if (TuneReadF32(a + oNetFreq, fv) && fv < wantFreq) {
                if (TuneWriteF32(a + oNetFreq, wantFreq)) pChanged = true;
            }
            if (oMinNetFreq >= 0 && TuneReadF32(a + oMinNetFreq, fv) && fv < wantMin) {
                if (TuneWriteF32(a + oMinNetFreq, wantMin)) pChanged = true;
            }
            if (pChanged) {
                ++pawnsTuned;
                anyChanged = true;
            }
        };

        if (oNetFreq >= 0) {
            if (oWiPawnList >= 0 && oPawnNext >= 0) {
                uint32_t pv = 0;
                if (TuneReadU32(worldInfo + oWiPawnList, pv)) {
                    for (int guard = 0; pv >= 0x10000u && guard < 256; ++guard) {
                        const uintptr_t p = (uintptr_t)pv;
                        if (!IsLiveObject(p)) break;
                        tunePawnObj(p);
                        uint32_t nxt = 0;
                        if (!TuneReadU32(p + oPawnNext, nxt) || nxt == pv) break;
                        pv = nxt;
                    }
                }
            } else if (clsPawn && actorsData >= 0x10000u && actorsNum > 0) {
                const int lim = std::min(actorsNum, 16384);
                for (int i = 0; i < lim; ++i) {
                    uint32_t av = 0;
                    if (!TuneReadU32(actorsData + (uintptr_t)i * 4u, av) || av < 0x10000u) continue;
                    tunePawnObj((uintptr_t)av);
                }
            }
        }
    }

    if (anyChanged || newDrv) {
        Log("net: high-rate tuning (drvTick %d->%d maxRate %d->%d inet %d->%d clamp=%d dynBW=%d cliTicks=%.0f netGate=%d conns=%d pawns=%d)",
            oldDrvTick, newDrvTick, oldMaxRate, newMaxRate, oldInetRate, newInetRate,
            clampVal, dynBwVal, cliTicksVal, g_netTickGatePatched ? 1 : 0, connsTuned, pawnsTuned);
    }
}

std::string NetGetPlayerName()
{
    if (g_cfg.playerNameCustom && g_cfg.playerName[0]) return g_cfg.playerName;
    std::string sn;
    {
        std::lock_guard<std::mutex> lk(g_nameMu);
        sn = g_cachedSteamName;
    }
    if (!sn.empty()) return sn;
    if (g_cfg.playerName[0]) return g_cfg.playerName;
    return {};
}

bool NetNeedsNicknamePrompt()
{
    std::string sn;
    {
        std::lock_guard<std::mutex> lk(g_nameMu);
        sn = g_cachedSteamName;
    }
    if (!sn.empty()) return false;
    return g_cfg.playerName[0] == '\0';
}

void NetSetPlayerName(const std::string& utf8Name, bool customOverride)
{
    std::string clean;
    for (unsigned char c : utf8Name) {
        if (c < 32 || c == '?' || c == '#' || c == '"' || c == '\r' || c == '\n') continue;
        clean.push_back((char)c);
        if (clean.size() >= 48) break;
    }
    // Truncate at a valid UTF-8 codepoint boundary so multi-byte characters are never split
    while (!clean.empty()) {
        unsigned char last = (unsigned char)clean.back();
        if ((last & 0x80u) == 0) break; // ASCII
        // Find the start of the trailing UTF-8 sequence
        size_t i = clean.size() - 1;
        while (i > 0 && (((unsigned char)clean[i] & 0xC0u) == 0x80u)) --i;
        unsigned char lead = (unsigned char)clean[i];
        size_t need = (lead >= 0xF0u) ? 4u : (lead >= 0xE0u) ? 3u : (lead >= 0xC0u) ? 2u : 1u;
        if (clean.size() - i == need && (lead & 0xC0u) == 0xC0u) break; // complete sequence
        clean.resize(i);
    }
    while (!clean.empty() && clean.front() == ' ') clean.erase(clean.begin());
    while (!clean.empty() && clean.back() == ' ') clean.pop_back();
    if (clean.empty()) return;

    strncpy_s(g_cfg.playerName, clean.c_str(), _TRUNCATE);
    g_cfg.playerNameCustom = customOverride ? 1 : 0;

    int wn = MultiByteToWideChar(CP_UTF8, 0, clean.c_str(), -1, nullptr, 0);
    if (wn > 0) {
        std::wstring w((size_t)wn, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, clean.c_str(), -1, &w[0], wn);
        ConfigWriteKey(L"Network", L"PlayerName", w.c_str());
    }
    ConfigWriteKey(L"Network", L"PlayerNameCustom", customOverride ? L"1" : L"0");

    // Apply immediately to live UE3 PlayerReplicationInfo via SetName console command
    std::string cmd = "SetName " + clean;
    GfxQueueConsoleCommand(cmd.c_str());
    Log("net: player nickname set to '%s' (custom=%d)", clean.c_str(), (int)customOverride);
}

void NetOnChatSubmitted(const std::string& utf8Text, bool teamOnly)
{
    TextChatSendLocal(utf8Text, teamOnly);
}

bool NetIsMultiplayerSession()
{
    return g_mpSessionActive.load(std::memory_order_acquire);
}

void NetQueueVoicePkt(const VrNetVoicePkt& pkt)
{
    if (!NetIsMultiplayerSession()) return;
    std::lock_guard<std::mutex> lk(g_ch2ExtraMu);
    if (g_voiceTxQ.size() < 24) g_voiceTxQ.push_back(pkt);
}

void NetQueueTextPkt(const VrNetTextPkt& pkt)
{
    std::lock_guard<std::mutex> lk(g_ch2ExtraMu);
    if (g_textTxQ.size() < 32) g_textTxQ.push_back(pkt);
}

void NetQueueNamePkt(const VrNetNamePkt& pkt)
{
    std::lock_guard<std::mutex> lk(g_ch2ExtraMu);
    if (g_nameTxQ.size() < 16) g_nameTxQ.push_back(pkt);
}

void NetQueueLobbyPkt(const VrNetLobbyPkt& pkt)
{
    std::lock_guard<std::mutex> lk(g_ch2ExtraMu);
    if (g_lobbyTxQ.size() < 16) g_lobbyTxQ.push_back(pkt);
}

std::string NetLookupPeerName(uint64_t senderId)
{
    std::lock_guard<std::mutex> lk(g_ch2ExtraMu);
    auto it = g_peerNames.find(senderId);
    if (it != g_peerNames.end() && !it->second.empty()) return it->second;
    char buf[32];
    _snprintf_s(buf, _TRUNCATE, "Player_%04X", (unsigned)(senderId & 0xFFFFu));
    return buf;
}

void NetSetLocalVoiceContext(const float headPos[3], const float headRight[3], int teamId, bool inLobby)
{
    const bool netMaybe = g_mpSessionActive.load(std::memory_order_relaxed) || g_hasNetSessionAtomic.load(std::memory_order_relaxed);
    if (netMaybe) {
        std::lock_guard<std::mutex> lk(g_voiceCtxMu);
        if (headPos) memcpy(g_vcHeadPos, headPos, 12);
        if (headRight) memcpy(g_vcHeadRight, headRight, 12);
        g_vcTeamId = teamId;
        g_vcInLobby = inLobby;
    }
    static DWORD s_lastVcProbeAt = 0;
    static uintptr_t s_lastVcPc = 0;
    uintptr_t pc = CameraPlayerController();
    DWORD now = GetTickCount();
    if (pc == s_lastVcPc && s_lastVcProbeAt && (now - s_lastVcProbeAt) < 500u) return;
    s_lastVcPc = pc;
    s_lastVcProbeAt = now ? now : 1u;
    int gwNm = -1;
    bool gwDrv = false;
    const bool haveGw = ReadGWorldNetState(&gwNm, &gwDrv);
    const bool hasNetSess = g_hasNetSessionAtomic.load(std::memory_order_relaxed);
    bool mpMap = false;
    if (pc && (hasNetSess || (haveGw && (gwNm >= 1 || gwDrv)))) {
        char ppath[160] = "";
        if (ObjPath(pc, ppath, sizeof ppath)) {
            mpMap = !_strnicmp(ppath, "MP_", 3) || !_strnicmp(ppath, "ESC_", 4) || !_strnicmp(ppath, "UI_Lobby", 8);
        }
    }
    bool mp = false;
    if (CameraInGameplay()) {
        mp = mpMap && ((haveGw ? (gwNm >= 1 || gwDrv) : (LiveGameNetMode() >= 1)) || hasNetSess);
    } else if (CameraIsLobbyOrCustomMap()) {
        mp = hasNetSess;
    }
    g_mpSessionActive.store(mp, std::memory_order_release);
}

void NetGetLocalVoiceContext(float headPos[3], float headRight[3], int& teamId, bool& inLobby)
{
    std::lock_guard<std::mutex> lk(g_voiceCtxMu);
    if (headPos) memcpy(headPos, g_vcHeadPos, 12);
    if (headRight) memcpy(headRight, g_vcHeadRight, 12);
    teamId = g_vcTeamId;
    inLobby = g_vcInLobby;
}

bool NetHostReturnAllToLobby()
{
    if (!NetIsHostingServer() || LiveGameNetMode() != 2 || EngineInServerTravel()) return false;
    uintptr_t pc = CameraPlayerController();
    char ppath[160] = "";
    if (!pc || !ObjPath(pc, ppath, sizeof ppath)) return false;
    const bool isMp  = !_strnicmp(ppath, "MP_", 3);
    const bool isEsc = !_strnicmp(ppath, "ESC_", 4);
    if (!isMp && !isEsc) return false;
    const char* lobbyUrl = isEsc
        ? "UI_Lobby_ESC_m?game=TransContent.TnLobbyGame?GameTeamStatus=2?listen"
        : "UI_Lobby_m?game=TransContent.TnLobbyGame?GameTeamStatus=3?listen";
    BossModeSetHostActive(false, 0);
    NetClearBossState();
    TextChatPushSystem("Host is returning all players to lobby...");
    Log("net: host requested early return to lobby (%s)", lobbyUrl);
    GfxQueueServerTravel(lobbyUrl);
    return true;
}
