// The game's own Scaleform front end (main menu Multiplayer / Escalation, the Teletraan lobby) driving our netplay.
// The menus' ActionScript reaches UnrealScript through TransGame/HM_Engine *ActionScriptBinding objects, each call a
// UObject::ProcessEvent on the game thread. net.cpp's permanent ProcessEvent hook asks NativeUiProcessEvent first:
// a handled call never reaches the original (the Demonware login / matchmaking behind it is skipped).
//
// What the native screens do with it (lobby on, the default):
//   main menu Multiplayer / Escalation  -> the lobby map UI_Lobby_m / UI_Lobby_ESC_m (TnLobbyGame), Demonware's party
//                                          session step answered as done (no "connecting to Teletraan 1" wait)
//   Find Game (<TnMenuItems:Playlists>) -> our server list (Steam lobbies, LAN, saved IPs) + refresh / direct IP /
//                                          source filter rows; picking one = NetUiConnectServer / NetUiRefreshServers ...
//   Private Game (<TnMenuItems:GameModes>) + Deathmatch and Bruticus 1v4; the host settings screen's map selection
//                                          row picks the map (<TnGameSettings:MapSelectionMethod>); Create = NetUiHost
//   Invite                              -> NetUiInvite (the Steam overlay)
//
// Debug commands (through "mp "):
//   nui                        status: switches, resolved binding functions, the lobby state
//   nui online 0|1             CheckCanPlayOnlineModes() answers true
//   nui login 0|1              OpenPartyLobbyBlockOnLogin: answer the login as done (OnLoginSequenceCompleteMultiplayer(true))
//   nui lobby 0|1|<map>        Multiplayer / Escalation: ClientTravel to the native lobby map (TCP driver on)
//   nui rows                   the Find Game rows as last built
//   nui swfdump <name|*> [dir] a loaded SwfMovie's bytes to <dir>\<name>.gfx (default C:\tmp_vr\swf)
//   nui petrace <ms>           every distinct UFunction ProcessEvent'd on the game thread for <ms>, counted
//   travel <url>               ClientTravel (a full travel: the lobby map gets its own TnPlayerControllerLobby)
//   call <obj> <func> [args]   a UFunction called on the game thread, outputs logged ("quoted strings" kept whole)
#include "common.h"
#include "vrkeyboard.h"
#include "voice.h"
#include "progression.h"
#include "net.h"
#include "netui.h"
#include "serverbrowser.h"
#include <windows.h>
#include <tlhelp32.h>
#include <mutex>
#include <string>
#include <vector>
#include <algorithm>

bool EngineNameIndex(const char* name, uint32_t* idx);   // engine.cpp

namespace {

constexpr uint32_t kCpfParm = 0x80u, kCpfOutParm = 0x100u, kCpfReturnParm = 0x400u;

enum NuFn {
    kFnCheckCanPlayOnline,
    kFnOpenPartyLobby,
    kFnOpenPartyLobbyBlock,
    kFnLoginDoneMp,
    kFnPlayPlaylist,
    kFnPlayPrivateGame,
    kFnBeginLobbyExit,
    kFnEditGameMode,
    kFnShowInviteUI,
    kFnRowCount,
    kFnRowEnabled,
    kFnReadColl,
    kFnReadValue,
    kFnWriteValue,
    kFnColHeader,
    kFnEditPlaylist,
    kFnStoreFields,
    kFnSetSelectedMap,
    kFnLobbyRefresh,
    kFnSwitchTeam,
    kFnColTag,
    kFnConsoleCommand,
    kFnCount
};
struct FnDef { const char* name; const char* cls; };   // cls "": the first binding class that has it
const FnDef kFns[kFnCount] = {
    { "CheckCanPlayOnlineModes", "" },
    { "OpenPartyLobby", "" },
    { "OpenPartyLobbyBlockOnLogin", "" },
    { "OnLoginSequenceCompleteMultiplayer", "" },
    { "PlayPlaylist", "TnOnlineActionScriptBinding" },
    { "PlayPrivateGame", "TnOnlineActionScriptBinding" },
    { "BeginLobbyExitCountdown", "TnOnlineActionScriptBinding" },
    { "EditGameMode", "TnOnlineActionScriptBinding" },
    { "ShowInviteUI", "TnOnlineActionScriptBinding" },
    { "GetCollectionRowCount", "HmDataStoreActionScriptBinding" },
    { "IsCollectionValueEnabled", "HmDataStoreActionScriptBinding" },
    { "ReadCollectionValue", "HmDataStoreActionScriptBinding" },
    { "ReadValue", "HmDataStoreActionScriptBinding" },
    { "WriteValue", "HmDataStoreActionScriptBinding" },
    { "GetCollectionColumnHeader", "HmDataStoreActionScriptBinding" },
    { "EditPlaylist", "TnOnlineActionScriptBinding" },
    { "GetDataStoreFields", "HmDataStoreActionScriptBinding" },
    { "SetSelectedMapID", "TnOnlineActionScriptBinding" },
    { "RefreshLobbyDataStores", "TnGameReplicationInfoLobby" },   // the lobby GRI's 1 s timer: we're on a lobby map
    { "SwitchTeam", "TnOnlineActionScriptBinding" },   // the game lobby's X (offline the game's does nothing)
    { "GetCollectionColumnTag", "HmDataStoreActionScriptBinding" },
    { "ConsoleCommand", "TnDebugActionScriptBinding" },   // the pause menu's debugConsoleCommand items (ours: "vrsrv ...")
};
const char* const kBindingClasses[] = {
    "TnOnlineActionScriptBinding", "TnAccountActionScriptBinding", "HmDataStoreActionScriptBinding",
    "TnGameReplicationInfoLobby",   // (TransGame, as the bindings)
    "TnDebugActionScriptBinding",
};

volatile uintptr_t g_fn[kFnCount] = {};
volatile bool g_resolved = false;
volatile DWORD g_gameTid = 0;

volatile bool g_online = true;
volatile bool g_login = false;
volatile bool g_lobby = true;
char g_lobbyMap[96] = "";        // "" = by the button (UI_Lobby_m / UI_Lobby_ESC_m)
volatile int g_lobbyKind = 0;    // the lobby we sent the player to: 1 Multiplayer, 2 Escalation
int g_editMode = -1;             // our mode index (net.cpp kModes) of the mode the host settings show
bool g_escFind = false;          // Escalation's Find Game was clicked: open our list on the next actor tick
std::wstring g_srvNote;          // Find Game's status row: "you were kicked" after a kick (until g_srvNoteUntil)
DWORD g_srvNoteUntil = 0;

constexpr uint32_t kExpectedTimestamp = 1347326875u;
constexpr uint32_t kRvaGLanguage = 0x14D0650u;

uint32_t ExeTimestamp(uintptr_t base)
{
    auto dos = (const IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    auto nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    return nt->Signature == IMAGE_NT_SIGNATURE ? nt->FileHeader.TimeDateStamp : 0;
}

// English (INT) Scaleform SWF fonts lack Cyrillic glyphs, so force English whenever g_cfg.english != 0 or the
// running game language (GLanguage @ exe+0x14D0650) is anything other than RUS.
bool NetUiUseEnglish()
{
    if (g_cfg.english != 0) return true;
    static bool s_logged = false;
    const uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    if (!base || ExeTimestamp(base) != kExpectedTimestamp) return true;
    wchar_t lang[12] = {};
    if (!ReadMem(base + kRvaGLanguage, lang, sizeof lang - sizeof(wchar_t))) return true;
    lang[11] = 0;
    if (!lang[0]) return false;
    const bool en = _wcsicmp(lang, L"RUS") != 0;
    if (!s_logged) {
        s_logged = true;
        Log("netui: game language \"%ls\" -> UI %s", lang, en ? "en" : "ru");
    }
    return en;
}

const wchar_t* NuTr(const wchar_t* ru, const wchar_t* en) { return NetUiUseEnglish() ? en : ru; }

// ---- RU/EN UI texts (\u escapes for Russian: the sources aren't compiled as UTF-8) ----
const wchar_t* const kTxtRefreshRu     = L"\u041E\u0431\u043D\u043E\u0432\u0438\u0442\u044C \u0441\u043F\u0438\u0441\u043E\u043A \u0441\u0435\u0440\u0432\u0435\u0440\u043E\u0432";
const wchar_t* const kTxtRefreshEn     = L"Refresh server list";
const wchar_t* const kTxtSearchingRu   = L"\u041F\u043E\u0438\u0441\u043A \u0441\u0435\u0440\u0432\u0435\u0440\u043E\u0432...";
const wchar_t* const kTxtSearchingEn   = L"Scanning servers...";
const wchar_t* const kTxtDirectRu      = L"\x0412\x0445\x043E\x0434 \x043F\x043E IP: ";
const wchar_t* const kTxtDirectEn      = L"Direct IP: ";
const wchar_t* const kTxtFilterRu      = L"\u0424\u0438\u043B\u044C\u0442\u0440 \u0441\u0435\u0440\u0432\u0435\u0440\u043E\u0432: ";
const wchar_t* const kTxtFilterEn      = L"Server filter: ";
const wchar_t* const kTxtAllRu         = L"\u0432\u0441\u0435";
const wchar_t* const kTxtAllEn         = L"all";
const wchar_t* const kTxtSavedRu       = L"\u0441\u043E\u0445\u0440\u0430\u043D\u0451\u043D\u043D\u044B\u0435";
const wchar_t* const kTxtSavedEn       = L"saved";
const wchar_t* const kTxtDmRu          = L"\u0411\u043E\u0439 \u043D\u0430\u0441\u043C\u0435\u0440\u0442\u044C";
const wchar_t* const kTxtDmEn          = L"Deathmatch (FFA)";
const wchar_t* const kTxtBrutRu        = L"\u0411\u0440\u0443\u0442\u0438\u043A\u0443\u0441 1 \u043F\u0440\u043E\u0442\u0438\u0432 4";
const wchar_t* const kTxtBrutEn        = L"Bruticus 1 vs 4";
const wchar_t* const kTxtMapRu         = L"\u041A\u0430\u0440\u0442\u0430";
const wchar_t* const kTxtMapEn         = L"Map";
const wchar_t* const kTxtDmRulesRu     = L"\u041A\u0430\u0436\u0434\u044B\u0439 \u0441\u0430\u043C \u0437\u0430 \u0441\u0435\u0431\u044F: \u043F\u043E\u0431\u0435\u0436\u0434\u0430\u0435\u0442 \u0438\u0433\u0440\u043E\u043A \u0441 \u043D\u0430\u0438\u0431\u043E\u043B\u044C\u0448\u0438\u043C \u0447\u0438\u0441\u043B\u043E\u043C \u0443\u0431\u0438\u0439\u0441\u0442\u0432.";
const wchar_t* const kTxtDmRulesEn     = L"Free-for-all: player with the most kills wins.";
// Find Game's descriptions (under the selected row)
const wchar_t* const kTxtDescRefreshRu = L"\u0418\u0441\u043A\u0430\u0442\u044C \u0441\u0435\u0440\u0432\u0435\u0440\u044B \u0432 Steam, \u0432 \u043B\u043E\u043A\u0430\u043B\u044C\u043D\u043E\u0439 \u0441\u0435\u0442\u0438 \u0438 \u0432 \u0441\u043E\u0445\u0440\u0430\u043D\u0451\u043D\u043D\u043E\u043C \u0441\u043F\u0438\u0441\u043A\u0435.";
const wchar_t* const kTxtDescRefreshEn = L"Scan for Steam, LAN, and saved IP servers.";
const wchar_t* const kTxtDescDirectRu  = L"\u041F\u043E\u0434\u043A\u043B\u044E\u0447\u0438\u0442\u044C\u0441\u044F \u043A \u0430\u0434\u0440\u0435\u0441\u0443 \u0438\u0437 tfocvr.ini ([Network] NetDirectAddr).";
const wchar_t* const kTxtDescDirectEn  = L"Connect to the address in tfocvr.ini ([Network] NetDirectAddr).";
const wchar_t* const kTxtDescFilterRu  = L"\u041A\u0430\u043A\u0438\u0435 \u0441\u0435\u0440\u0432\u0435\u0440\u044B \u043F\u043E\u043A\u0430\u0437\u044B\u0432\u0430\u0442\u044C: \u0432\u0441\u0435, Steam, LAN \u0438\u043B\u0438 \u0441\u043E\u0445\u0440\u0430\u043D\u0451\u043D\u043D\u044B\u0435.";
const wchar_t* const kTxtDescFilterEn  = L"Which servers to show: all, Steam, LAN, or saved.";
const wchar_t* const kTxtBrutRulesRu   = L"\u041E\u0434\u0438\u043D \u0438\u0433\u0440\u043E\u043A - \u0411\u0440\u0443\u0442\u0438\u043A\u0443\u0441, \u0447\u0435\u0442\u0432\u0435\u0440\u043E \u043E\u0445\u043E\u0442\u043D\u0438\u043A\u043E\u0432 \u043F\u0440\u043E\u0442\u0438\u0432 \u043D\u0435\u0433\u043E.";
const wchar_t* const kTxtBrutRulesEn   = L"One player is Bruticus, four hunters fight against him.";
// Find Game's status row, server rows, the empty list, the TCP driver row (the Network tab's rows).
// A row's text field shows ~38 characters (more is cut off at the panel's edge: kRowMax), the description under the
// selected row 3 lines of ~35 (a 4th runs over the next row): keep both short, details go to the description.
const wchar_t* const kTxtStSteam       = L"Steam: ";
const wchar_t* const kTxtStNoSteamRu   = L"\x0411\x0435\x0437 Steam (LAN \x0438 IP)";
const wchar_t* const kTxtStNoSteamEn   = L"No Steam (LAN & IP)";
const wchar_t* const kTxtStFoundRu     = L"  |  \x0441\x0435\x0440\x0432\x0435\x0440\x043E\x0432: %d";
const wchar_t* const kTxtStFoundEn     = L"  |  servers: %d";
const wchar_t* const kTxtStSearchRu    = L"  |  \x043F\x043E\x0438\x0441\x043A...";
const wchar_t* const kTxtStSearchEn    = L"  |  scanning...";
const wchar_t* const kTxtDescStatusRu  = L"Steam %d, LAN %d, IP %d. \x0418\x0433\x0440\x0430: UDP %d, LAN-\x043F\x043E\x0438\x0441\x043A: UDP %d, Steam AppID %u.";
const wchar_t* const kTxtDescStatusEn  = L"Steam %d, LAN %d, IP %d. Game: UDP %d, LAN query: UDP %d, Steam AppID %u.";
const wchar_t* const kTxtSelfRu        = L" (\x0432\x0430\x0448)";
const wchar_t* const kTxtSelfEn        = L" (you)";
const wchar_t* const kTxtUnchecked     = L" (?)";
const wchar_t* const kTxtNoMapRu       = L" [\x041D\x0435\x0442 \x043A\x0430\x0440\x0442\x044B]";
const wchar_t* const kTxtNoMapEn       = L" [No map]";
const wchar_t* const kTxtDescNoMapRu   = L"\x041D\x0435\x0442 \x0444\x0430\x0439\x043B\x0430 \x043A\x0430\x0440\x0442\x044B: %s.xxx \u0432 TransGame\\CookedPC. ";
const wchar_t* const kTxtDescNoMapEn   = L"Missing map file: %s.xxx in TransGame\\CookedPC. ";
const wchar_t* const kTxtDescUnchkRu   = L"\x041D\x0435 \x043F\x0440\x043E\x0432\x0435\x0440\x0435\x043D (\x043D\x0435 \x043E\x0442\x0432\x0435\x0442\x0438\x043B). ";
const wchar_t* const kTxtDescUnchkEn   = L"Unchecked (no reply). ";
const wchar_t* const kTxtDescHostRu    = L"\u0425\u043E\u0441\u0442: ";
const wchar_t* const kTxtDescHostEn    = L"Host: ";
const wchar_t* const kTxtDescAddrRu    = L"\x0410\x0434\x0440\x0435\x0441: ";
const wchar_t* const kTxtDescAddrEn    = L"Address: ";
const wchar_t* const kTxtViaSteamRu    = L"\x041F\x043E\x0434\x043A\x043B\x044E\x0447\x0435\x043D\x0438\x0435 \x0447\x0435\x0440\x0435\x0437 Steam.";
const wchar_t* const kTxtViaSteamEn    = L"Connects via Steam.";
const wchar_t* const kTxtMsRu          = L" \u043C\u0441";
const wchar_t* const kTxtMsEn          = L" ms";
const wchar_t* const kTxtEmptyRu       = L"\x0421\x0435\x0440\x0432\x0435\x0440\x043E\x0432 \x043D\x0435 \x043D\x0430\x0439\x0434\x0435\x043D\x043E";
const wchar_t* const kTxtEmptyEn       = L"No servers found";
const wchar_t* const kTxtDescEmptyRu   = L"\x041D\x0430\x0436\x043C\x0438\x0442\x0435, \x0447\x0442\x043E\x0431\x044B \x0438\x0441\x043A\x0430\x0442\x044C \x0441\x043D\x043E\x0432\x0430. \x0421\x0432\x043E\x0439 \x0441\x0435\x0440\x0432\x0435\x0440 - \x0432 \"\x0421\x043E\x0437\x0434\x0430\x0442\x044C \x0441\x0435\x0440\x0432\x0435\x0440\", \x0447\x0443\x0436\x043E\x0439 - \x043F\x043E IP \x043D\x0438\x0436\x0435.";
const wchar_t* const kTxtDescEmptyEn   = L"Click to scan again. Host in Create Server, or join by Direct IP below.";
const wchar_t* const kTxtTcpRu         = L"\u0421\u0435\u0442\u0435\u0432\u043E\u0439 \u0434\u0440\u0430\u0439\u0432\u0435\u0440 TCP: ";
const wchar_t* const kTxtTcpEn         = L"TCP NetDriver: ";
const wchar_t* const kTxtOnRu          = L"\u0432\u043A\u043B";
const wchar_t* const kTxtOnEn          = L"on";
const wchar_t* const kTxtOffRu         = L"\u0432\u044B\u043A\u043B";
const wchar_t* const kTxtOffEn         = L"off";
const wchar_t* const kTxtDescTcpRu     = L"\x0414\x0440\x0430\x0439\x0432\x0435\x0440 IpDrv.TcpNetDriver \x0434\x043B\x044F Steam \x0438 LAN. \x0414\x0435\x0439\x0441\x0442\x0432\x0443\x0435\x0442 \x0434\x043E \x0432\x044B\x0445\x043E\x0434\x0430 \x0438\x0437 \x0438\x0433\x0440\x044B.";
const wchar_t* const kTxtDescTcpEn     = L"IpDrv.TcpNetDriver for Steam & LAN. Active until game exit.";
constexpr size_t kRowMax = 36;

// s cut to n characters, "..." at its end when it was longer
std::wstring Clip(const std::wstring& s, size_t n)
{
    if (s.size() <= n) return s;
    return n <= 3 ? s.substr(0, n) : s.substr(0, n - 3) + L"...";
}

// s without a trailing " (...)" (a map's English name: "Radar (Array)" -> "Radar")
std::wstring NoParens(const std::wstring& s)
{
    if (s.empty() || s.back() != L')') return s;
    const size_t open = s.rfind(L" (");
    return open == std::wstring::npos || open == 0 ? s : s.substr(0, open);
}

// "mode \x00B7 map" with a "-": the menus' row font has no middle dot (it draws a gap)
std::wstring Dash(std::wstring s)
{
    for (wchar_t& c : s)
        if (c == L'\x00B7') c = L'-';
    return s;
}
// the host settings' own rows (Private Game, the listen modes): max players, access, the server itself
const wchar_t* const kTxtOptMaxRu = L"\u041C\u0430\u043A\u0441. \u0438\u0433\u0440\u043E\u043A\u043E\u0432";
const wchar_t* const kTxtOptMaxEn = L"Max players";
const wchar_t* const kTxtOptBossSelRu = L"\u0412\u044B\u0431\u043E\u0440 \u0431\u043E\u0441\u0441\u0430";
const wchar_t* const kTxtOptBossSelEn = L"Boss selection";
const wchar_t* const kTxtBossSel0Ru = L"\u0412\u0441\u0435\u0433\u0434\u0430 \u0445\u043E\u0441\u0442";
const wchar_t* const kTxtBossSel0En = L"Always Host";
const wchar_t* const kTxtBossSel1Ru = L"\u0420\u043E\u0442\u0430\u0446\u0438\u044F \u0431\u043E\u0441\u0441\u0430";
const wchar_t* const kTxtBossSel1En = L"Boss Rotation";
const wchar_t* const kTxtPmBossSelRu = L"\u0411\u043E\u0441\u0441: ";
const wchar_t* const kTxtPmBossSelEn = L"Boss: ";
const wchar_t* const kTxtOptAccessRu = L"\u0414\u043E\u0441\u0442\u0443\u043F";
const wchar_t* const kTxtOptAccessEn = L"Access";
// (the settings screen's value column shows ~19 characters)
const wchar_t* const kTxtOptServerRu = L"\x041F\x043E\x0440\x0442\x044B UDP";
const wchar_t* const kTxtOptServerEn = L"UDP ports";
const wchar_t* const kTxtAcc0Ru = L"Steam, LAN \x0438 IP";
const wchar_t* const kTxtAcc0En = L"Steam, LAN & IP";
const wchar_t* const kTxtAcc1Ru = L"\x0422\x043E\x043B\x044C\x043A\x043E LAN \x0438 IP";
const wchar_t* const kTxtAcc1En = L"LAN & IP only";
const wchar_t* const kTxtAcc2Ru = L"\x0422\x043E\x043B\x044C\x043A\x043E \x043F\x043E IP";
const wchar_t* const kTxtAcc2En = L"Direct IP only";
const wchar_t* const kTxtSrvPortsRu = L"%d \x0438 %d";
const wchar_t* const kTxtSrvPortsEn = L"%d and %d";
const wchar_t* const kTxtSrvHereRu = L"\u042D\u0442\u043E\u0442 \u041F\u041A: UDP %d, LAN-\u043F\u043E\u0438\u0441\u043A UDP %d";
const wchar_t* const kTxtSrvHereEn = L"This PC: UDP %d, LAN discovery UDP %d";
// the pause menu's server control (the host) / the server (a client)
const wchar_t* const kTxtPmServerRu = L"\u0423\u043F\u0440\u0430\u0432\u043B\u0435\u043D\u0438\u0435 \u0441\u0435\u0440\u0432\u0435\u0440\u043E\u043C";
const wchar_t* const kTxtPmServerEn = L"Server control";
const wchar_t* const kTxtPmServerClRu = L"\u0421\u0435\u0440\u0432\u0435\u0440";
const wchar_t* const kTxtPmServerClEn = L"Server";
const wchar_t* const kTxtPmPlayersRu = L"\u0418\u0433\u0440\u043E\u043A\u0438: %d \u0438\u0437 %d";
const wchar_t* const kTxtPmPlayersEn = L"Players: %d of %d";
const wchar_t* const kTxtPmAccessRu = L"\u0414\u043E\u0441\u0442\u0443\u043F: ";
const wchar_t* const kTxtPmAccessEn = L"Access: ";
const wchar_t* const kTxtPmSteamYesRu = L"\u041B\u043E\u0431\u0431\u0438 Steam: \u0435\u0441\u0442\u044C";
const wchar_t* const kTxtPmSteamYesEn = L"Steam lobby: yes";
const wchar_t* const kTxtPmSteamNoRu = L"\u041B\u043E\u0431\u0431\u0438 Steam: \u043D\u0435\u0442";
const wchar_t* const kTxtPmSteamNoEn = L"Steam lobby: no";
const wchar_t* const kTxtPmAdminRu = L"\u0410\u0434\u043C\u0438\u043D\u0438\u0441\u0442\u0440\u0430\u0442\u043E\u0440: \u0432\u044B (\u0445\u043E\u0441\u0442)";
const wchar_t* const kTxtPmAdminEn = L"Admin: you (host)";
const wchar_t* const kTxtPmKickRu = L"\u0412\u044B\u0433\u043D\u0430\u0442\u044C \u0438\u0433\u0440\u043E\u043A\u0430";
const wchar_t* const kTxtPmKickEn = L"Kick player";
const wchar_t* const kTxtPmBanRu = L"\u0417\u0430\u0431\u043B\u043E\u043A\u0438\u0440\u043E\u0432\u0430\u0442\u044C \u0438\u0433\u0440\u043E\u043A\u0430";
const wchar_t* const kTxtPmBanEn = L"Ban player";
const wchar_t* const kTxtPmNobodyRu = L"\u041D\u0435\u0442 \u0434\u0440\u0443\u0433\u0438\u0445 \u0438\u0433\u0440\u043E\u043A\u043E\u0432";
const wchar_t* const kTxtPmNobodyEn = L"No other players";
const wchar_t* const kTxtPmMaxRu = L"\u041C\u0430\u043A\u0441. \u0438\u0433\u0440\u043E\u043A\u043E\u0432: %d";
const wchar_t* const kTxtPmMaxEn = L"Max players: %d";
const wchar_t* const kTxtPmMapRu = L"\u041A\u0430\u0440\u0442\u0430: ";
const wchar_t* const kTxtPmMapEn = L"Map: ";
const wchar_t* const kTxtPmModeRu = L"\u0420\u0435\u0436\u0438\u043C: ";
const wchar_t* const kTxtPmModeEn = L"Mode: ";
const wchar_t* const kTxtPmUnbanRu = L"\u0421\u043D\u044F\u0442\u044C \u0431\u043B\u043E\u043A\u0438\u0440\u043E\u0432\u043A\u0438 (%d)";
const wchar_t* const kTxtPmUnbanEn = L"Unban players (%d)";
const wchar_t* const kTxtPmInviteRu = L"\u041F\u0440\u0438\u0433\u043B\u0430\u0441\u0438\u0442\u044C \u0434\u0440\u0443\u0433\u0430 Steam";
const wchar_t* const kTxtPmInviteEn = L"Invite Steam friend";
// the host with a successor (host migration): leaving hands the server over, "stop" ends it for everyone
const wchar_t* const kTxtPmHandRu = L"\x041F\x043E\x043A\x0438\x043D\x0443\x0442\x044C \x0441\x0435\x0440\x0432\x0435\x0440 (\x043E\x043D \x043F\x0435\x0440\x0435\x0439\x0434\x0451\x0442 \x0434\x0440\x0443\x0433\x043E\x043C\x0443 \x0438\x0433\x0440\x043E\x043A\x0443)";
const wchar_t* const kTxtPmHandEn = L"Leave server (migrates to another player)";
const wchar_t* const kTxtPmStopAllRu = L"\x041E\x0441\x0442\x0430\x043D\x043E\x0432\x0438\x0442\x044C \x0441\x0435\x0440\x0432\x0435\x0440 \x0434\x043B\x044F \x0432\x0441\x0435\x0445";
const wchar_t* const kTxtPmStopAllEn = L"Stop server for all";
const wchar_t* const kTxtPmStopRu = L"\u041E\u0441\u0442\u0430\u043D\u043E\u0432\u0438\u0442\u044C \u0441\u0435\u0440\u0432\u0435\u0440 (\u0432 \u0433\u043B\u0430\u0432\u043D\u043E\u0435 \u043C\u0435\u043D\u044E)";
const wchar_t* const kTxtPmStopEn = L"Stop server (to main menu)";
const wchar_t* const kTxtPmLeaveRu = L"\u041E\u0442\u043A\u043B\u044E\u0447\u0438\u0442\u044C\u0441\u044F \u043E\u0442 \u0441\u0435\u0440\u0432\u0435\u0440\u0430";
const wchar_t* const kTxtPmLeaveEn = L"Disconnect from server";
const wchar_t* const kTxtPmListRu = L"\u0418\u0433\u0440\u043E\u043A\u0438 \u043D\u0430 \u0441\u0435\u0440\u0432\u0435\u0440\u0435";
const wchar_t* const kTxtPmListEn = L"Players on server";
const wchar_t* const kTxtPmYouRu = L" (\u0432\u044B)";
const wchar_t* const kTxtPmYouEn = L" (you)";
const wchar_t* const kTxtPmHostTagRu = L" (\u0445\u043E\u0441\u0442)";
const wchar_t* const kTxtPmHostTagEn = L" (host)";
const wchar_t* const kTxtPmAddrRu = L"\u0410\u0434\u0440\u0435\u0441 \u0441\u0435\u0440\u0432\u0435\u0440\u0430: ";
const wchar_t* const kTxtPmAddrEn = L"Server address: ";
const wchar_t* const kTxtPmViaSteamRu = L"Steam P2P (\u043b\u043e\u043a\u0430\u043b\u044c\u043d\u044b\u0439 \u0442\u0443\u043d\u043d\u0435\u043b\u044c)";
const wchar_t* const kTxtPmViaSteamEn = L"Steam P2P (local tunnel)";
const wchar_t* const kTxtPmDriverRu = L"\u0421\u0435\u0442\u0435\u0432\u043e\u0439 \u0434\u0440\u0430\u0439\u0432\u0435\u0440: IpDrv.TcpNetDriver (listen-\u0441\u0435\u0440\u0432\u0435\u0440)";
const wchar_t* const kTxtPmDriverEn = L"Net driver: IpDrv.TcpNetDriver (listen server)";
const wchar_t* const kTxtPmRestartRu = L"\u041f\u0435\u0440\u0435\u0437\u0430\u043f\u0443\u0441\u0442\u0438\u0442\u044c \u043c\u0430\u0442\u0447";
const wchar_t* const kTxtPmRestartEn = L"Restart match";
const wchar_t* const kTxtKickedRu = L"\u0412\u0430\u0441 \u0432\u044b\u0433\u043d\u0430\u043b\u0438 \u0441 \u0441\u0435\u0440\u0432\u0435\u0440\u0430";
const wchar_t* const kTxtKickedEn = L"Kicked from server";
const wchar_t* const kTxtBannedRu = L"\u0412\u044b \u0437\u0430\u0431\u043b\u043e\u043a\u0438\u0440\u043e\u0432\u0430\u043d\u044b \u043d\u0430 \u044d\u0442\u043e\u043c \u0441\u0435\u0440\u0432\u0435\u0440\u0435";
const wchar_t* const kTxtBannedEn = L"Banned on this server";
const wchar_t* const kTxtPmSettingsRu = L"\u041d\u0430\u0441\u0442\u0440\u043e\u0439\u043a\u0438 \u0441\u0435\u0440\u0432\u0435\u0440\u0430";
const wchar_t* const kTxtPmSettingsEn = L"Server settings";
const wchar_t* const kTxtPmBotsRu = L" (\u0431\u043e\u0442)";
const wchar_t* const kTxtPmBotsEn = L" (bot)";

// ---- reflection helpers ----
bool ClassNameIs(uintptr_t o, const char* name)
{
    char cn[48];
    return o && ObjName(ObjClass(o), cn, sizeof cn) && !_stricmp(cn, name);
}

uintptr_t ClassNamed(const char* n) { return FindObject(n, FindObject("Class")); }

// a class's first live instance (not its Default__ object)
uintptr_t FirstInstance(uintptr_t cls)
{
    for (uint32_t i = 0, n = cls ? ObjCount() : 0; i < n; i++) {
        const uintptr_t x = ObjAt(i);
        if (!x || ObjClass(x) != cls) continue;
        char nm[96];
        if (ObjName(x, nm, sizeof nm) && strncmp(nm, "Default__", 9)) return x;
    }
    return 0;
}

// UStruct.SuperField's offset, from a known pair (the same probe as debug.cpp); Children right after it (+8)
int SuperOff()
{
    static int superOff = -2;
    if (superOff == -2) {
        int found = -1;
        uintptr_t child = ClassNamed("SeqVar_Player"), parent = ClassNamed("SeqVar_Object");
        for (int off = 0x20; child && parent && off <= 0x80; off += 4)
            if (ReadU32(child + off) == parent) { found = off; break; }
        if (found < 0) return -1;   // not loaded yet: try again later
        superOff = found;
    }
    return superOff;
}

// a UFunction by name on a class or its parents
uintptr_t FuncOnClass(uintptr_t cls, const char* name)
{
    int so = SuperOff();
    if (so < 0) return 0;
    char nm[96];
    for (int g = 0; cls && g < 32; g++, cls = ReadU32(cls + so)) {
        uintptr_t f = ReadU32(cls + so + 8);
        for (int k = 0; f && k < 4096; k++, f = ReadU32(f + 0x2C))
            if (ObjName(f, nm, sizeof nm) && !_stricmp(nm, name) && ClassNameIs(f, "Function")) return f;
    }
    return 0;
}

struct Parm {
    uintptr_t field = 0;
    int off = -1;
    uint32_t flags = 0, mask = 0;
    char cls[40] = "";
    char name[64] = "";
};

// a function's parameters in order (the CPF_Parm ones)
std::vector<Parm> Parms(uintptr_t func)
{
    std::vector<Parm> v;
    uintptr_t f = ReadU32(func + 0x30);
    for (int g = 0; f && g < 64; g++, f = ReadU32(f + 0x2C)) {
        uint32_t flags = ReadU32(f + 0x38);
        if (!(flags & kCpfParm)) continue;
        Parm p;
        p.field = f;
        p.flags = flags;
        p.off = (int)(ReadU32(f + 0x30) >> 20);
        p.mask = ReadU32(f + 0x40);
        ObjName(ObjClass(f), p.cls, sizeof p.cls);
        ObjName(f, p.name, sizeof p.name);
        v.push_back(p);
    }
    return v;
}

int ParmsSize(uintptr_t func)
{
    uint16_t s = 0;
    ReadMem(func + 0x5E, &s, 2);
    return s;
}

void SetBool(uint8_t* base, const Parm& p, bool v)
{
    uint32_t* w = (uint32_t*)(base + p.off);
    uint32_t m = p.mask ? p.mask : 1u;
    *w = v ? (*w | m) : (*w & ~m);
}

std::wstring ReadFStrW(const uint8_t* a)
{
    struct { const wchar_t* p; int32_t num, max; } fs;
    memcpy(&fs, a, sizeof fs);
    if (!fs.p || fs.num <= 0 || fs.num > 2048) return {};
    std::wstring w;
    w.resize((size_t)fs.num);
    if (!ReadMem((uintptr_t)fs.p, &w[0], (size_t)fs.num * 2)) return {};
    while (!w.empty() && !w.back()) w.pop_back();
    return w;
}

std::string ReadFStr(const uint8_t* a)
{
    const std::wstring w = ReadFStrW(a);
    char out[1024] = "";
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, out, sizeof out, nullptr, nullptr);
    return out;
}

// A string the menus' ActionScript hands back (WriteValue) arrives as our UTF-8 bytes read through the ANSI code
// page (one Cyrillic letter -> two cp1251 letters). Undone here: back to those bytes, then read them as UTF-8.
std::wstring UnAnsi(const std::wstring& w)
{
    char b[1024] = "";
    BOOL lossy = FALSE;
    if (!WideCharToMultiByte(CP_ACP, 0, w.c_str(), -1, b, sizeof b, nullptr, &lossy) || lossy) return w;
    wchar_t o[512] = L"";
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, b, -1, o, 511)) return w;
    return o;
}

std::wstring W(const std::string& s)
{
    wchar_t w[512] = L"";
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w, 511);
    return w;
}

std::string U8(const std::wstring& w)
{
    char out[1024] = "";
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, out, sizeof out, nullptr, nullptr);
    return out;
}

// the first input string parameter of a call ("" if none)
std::string FirstStrIn(uintptr_t func, void* parms)
{
    if (!parms) return {};
    for (const Parm& p : Parms(func))
        if (!(p.flags & (kCpfOutParm | kCpfReturnParm)) && !_stricmp(p.cls, "StrProperty"))
            return ReadFStr((const uint8_t*)parms + p.off);
    return {};
}

bool ContainsCI(const std::string& s, const char* what)
{
    std::string a = s, b = what;
    std::transform(a.begin(), a.end(), a.begin(), ::tolower);
    std::transform(b.begin(), b.end(), b.begin(), ::tolower);
    return a.find(b) != std::string::npos;
}

// ---- engine strings: an FString / ASValue return the caller frees with the engine's allocator ----
// appRealloc (TFOC.exe RVA 0x6F5FF0): mov edx,[esp+0C]; mov ecx,[GMalloc]; mov eax,[ecx]; mov eax,[eax+0C] (Realloc) ...
typedef void* (__cdecl* AppReallocFn)(void* orig, uint32_t bytes, uint32_t align);
AppReallocFn AppRealloc()
{
    static AppReallocFn fn = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        const uint8_t* p = (const uint8_t*)GetModuleHandleW(nullptr) + 0x6F5FF0;
        static const uint8_t head[] = { 0x8B, 0x54, 0x24, 0x0C, 0x8B, 0x0D }, tail[] = { 0x8B, 0x01, 0x8B, 0x40, 0x0C };
        uint8_t b[16] = {};
        if (ReadMem((uintptr_t)p, b, sizeof b) && !memcmp(b, head, 6) && !memcmp(b + 10, tail, 5)) fn = (AppReallocFn)p;
        else Log("netui: appRealloc not at +6F5FF0 - the native list texts stay the game's");
    }
    return fn;
}

bool WriteFStr(uint8_t* at, const std::wstring& s)
{
    AppReallocFn re = AppRealloc();
    if (!re) return false;
    struct { wchar_t* p; int32_t num, max; } fs;
    memcpy(&fs, at, sizeof fs);
    const int n = (int)s.size() + 1;
    wchar_t* p = (wchar_t*)re(fs.p, (uint32_t)n * 2, 0);
    if (!p) return false;
    memcpy(p, s.c_str(), (size_t)n * 2);
    fs.p = p;
    fs.num = fs.max = n;
    memcpy(at, &fs, sizeof fs);
    return true;
}

// GFxMoviePlayer.ASValue {byte Type @0; bool B @4; float N @8; string S @12} (AS_String = 3)
void SetAsString(uint8_t* asv, const std::wstring& s)
{
    if (WriteFStr(asv + 12, s)) asv[0] = 3;
}

// a return / out value: StrProperty = an FString, else an ASValue struct
void SetRetStr(void* parms, const Parm* p, const std::wstring& s)
{
    uint8_t* at = (uint8_t*)parms + p->off;
    if (!_stricmp(p->cls, "StrProperty")) WriteFStr(at, s);
    else SetAsString(at, s);
}

std::wstring ArgStrW(const void* parms, const Parm* p)
{
    const uint8_t* at = (const uint8_t*)parms + p->off;
    return ReadFStrW(_stricmp(p->cls, "StrProperty") ? at + 12 : at);
}

// ---- per-function parameter tables (game thread) ----
std::vector<Parm> g_parms[kFnCount];

const Parm* FnParm(int fn, const char* name, const char* cls = nullptr, uint32_t needFlag = 0)
{
    if (g_parms[fn].empty() && g_fn[fn]) g_parms[fn] = Parms(g_fn[fn]);
    for (const Parm& p : g_parms[fn]) {
        if (needFlag && !(p.flags & needFlag)) continue;
        if (name && _stricmp(p.name, name)) continue;
        if (cls && _stricmp(p.cls, cls)) continue;
        if (!needFlag && (p.flags & kCpfReturnParm)) continue;
        return &p;
    }
    return nullptr;
}
const Parm* FnRet(int fn) { return FnParm(fn, nullptr, nullptr, kCpfReturnParm); }
std::string StrArg(int fn, void* parms, const char* name = nullptr)
{
    const Parm* p = FnParm(fn, name, "StrProperty");
    return p ? ReadFStr((const uint8_t*)parms + p->off) : std::string();
}

// ---- resolving the binding functions (they exist once TransGame is loaded, at the title screen) ----
void ResolveFns()
{
    int found = 0;
    for (int i = 0; i < kFnCount; i++) {
        if (g_fn[i]) { found++; continue; }
        for (const char* cn : kBindingClasses) {
            if (*kFns[i].cls && _stricmp(cn, kFns[i].cls)) continue;
            uintptr_t cls = ClassNamed(cn);
            uintptr_t f = cls ? FuncOnClass(cls, kFns[i].name) : 0;
            if (f) {
                g_fn[i] = f;
                found++;
                Log("netui: %s.%s = %08X (native %08X)", cn, kFns[i].name, (unsigned)f, (unsigned)ReadU32(f + 0x68));
                break;
            }
        }
    }
    if (found == kFnCount) {
        if (!g_resolved) Log("netui: all %d binding functions resolved", kFnCount);
        g_resolved = true;
    }
}

DWORD WINAPI ResolveThread(void*)
{
    for (int t = 0; t < 12000 && !g_resolved; t++) {   // up to 10 minutes
        Sleep(50);
        ResolveFns();
    }
    if (!g_resolved) {
        for (int i = 0; i < kFnCount; i++)
            if (!g_fn[i]) Log("netui: binding function %s not found", kFns[i].name);
    }
    return 0;
}

DWORD MainThreadId()
{
    DWORD pid = GetCurrentProcessId(), best = 0;
    ULONGLONG bestTime = ~0ull;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    THREADENTRY32 te = { sizeof te };
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid) continue;
        HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
        if (!h) continue;
        FILETIME c, e, k, u;
        if (GetThreadTimes(h, &c, &e, &k, &u)) {
            ULONGLONG t = ((ULONGLONG)c.dwHighDateTime << 32) | c.dwLowDateTime;
            if (t < bestTime) { bestTime = t; best = te.th32ThreadID; }
        }
        CloseHandle(h);
    }
    CloseHandle(snap);
    return best;
}

// ---- queued calls ("mp call"), run on the game thread ----
struct StrArgQ { int off; std::wstring s; };
struct QueuedCall {
    uintptr_t obj = 0, func = 0;
    std::vector<uint8_t> parms;
    std::vector<StrArgQ> strs;
    std::string desc;
};
std::mutex g_qMu;
std::vector<QueuedCall> g_queue;
volatile bool g_pending = false;
volatile bool g_inPump = false;

void RunCall(QueuedCall& c)
{
    if (!IsLiveObject(c.obj)) { Log("netui: call %s: the object is gone", c.desc.c_str()); return; }
    for (StrArgQ& s : c.strs) {   // FString {data, num, max}: pointers set now (the strings don't move any more)
        uint32_t v[3] = { (uint32_t)(uintptr_t)s.s.c_str(), (uint32_t)s.s.size() + 1, (uint32_t)s.s.size() + 1 };
        memcpy(c.parms.data() + s.off, v, 12);
    }
    NetCallOrigProcessEvent((void*)c.obj, (void*)c.func, c.parms.data(), nullptr);
    char outs[900] = "";
    NetFormatFuncParms(c.func, (uintptr_t)c.parms.data(), true, outs, sizeof outs);
    Log("netui: call %s -> %s", c.desc.c_str(), *outs ? outs : "(no outputs)");
    for (StrArgQ& s : c.strs) memset(c.parms.data() + s.off, 0, 12);   // ours, not the engine's allocator
}

// "a b \"c d\"" -> a, b, c d
std::vector<std::string> Tokens(const char* s)
{
    std::vector<std::string> v;
    while (*s) {
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) break;
        std::string t;
        if (*s == '"') {
            s++;
            while (*s && *s != '"') t += *s++;
            if (*s == '"') s++;
        } else {
            while (*s && *s != ' ' && *s != '\t') t += *s++;
        }
        v.push_back(t);
    }
    return v;
}

uintptr_t ParseObj(const std::string& t)
{
    if (t.size() >= 3 && (t[0] == '0') && (t[1] == 'x' || t[1] == 'X')) return (uintptr_t)strtoul(t.c_str() + 2, nullptr, 16);
    uintptr_t o = FindObject(t.c_str());
    return o && ClassNameIs(o, "Class") ? FirstInstance(o) : o;   // a class name: its first live instance
}

void QueueCall(const std::vector<std::string>& tk)
{
    if (tk.size() < 3) { Log("netui: usage: call <object|class|0xADDR> <function> [args]"); return; }
    uintptr_t obj = ParseObj(tk[1]);
    if (!obj) { Log("netui: call: object %s not found", tk[1].c_str()); return; }
    uintptr_t func = 0;
    if (strchr(tk[2].c_str(), '.')) func = FindObject(tk[2].c_str(), ClassNamed("Function"));
    else func = FuncOnClass(ObjClass(obj), tk[2].c_str());
    if (!func) { Log("netui: call: function %s not found on %s", tk[2].c_str(), tk[1].c_str()); return; }

    QueuedCall c;
    c.obj = obj;
    c.func = func;
    c.parms.assign((size_t)std::max(ParmsSize(func), 4) + 16, 0);
    char on[96] = "?";
    ObjName(obj, on, sizeof on);
    c.desc = std::string(on) + "." + tk[2] + "(";
    size_t ai = 3;
    for (const Parm& p : Parms(func)) {
        if (p.flags & kCpfReturnParm) continue;
        if (ai >= tk.size()) break;
        const std::string& a = tk[ai++];
        if (p.off < 0 || p.off + 12 > (int)c.parms.size()) continue;
        uint8_t* d = c.parms.data() + p.off;
        if (!_stricmp(p.cls, "StrProperty")) {
            c.strs.push_back({ p.off, W(a) });
        } else if (!_stricmp(p.cls, "IntProperty")) {
            int v = (int)strtol(a.c_str(), nullptr, 0); memcpy(d, &v, 4);
        } else if (!_stricmp(p.cls, "FloatProperty")) {
            float v = (float)atof(a.c_str()); memcpy(d, &v, 4);
        } else if (!_stricmp(p.cls, "BoolProperty")) {
            SetBool(c.parms.data(), p, a == "1" || !_stricmp(a.c_str(), "true"));
        } else if (!_stricmp(p.cls, "ByteProperty")) {
            *d = (uint8_t)strtoul(a.c_str(), nullptr, 0);
        } else if (!_stricmp(p.cls, "NameProperty")) {
            uint32_t idx = 0;
            if (EngineNameIndex(a.c_str(), &idx)) { uint32_t f = idx << 14; memcpy(d, &f, 4); }
            else Log("netui: call: no FName \"%s\" (None passed)", a.c_str());
        } else if (!_stricmp(p.cls, "ObjectProperty") || !_stricmp(p.cls, "ClassProperty")) {
            uint32_t o = (a == "None" || a == "0") ? 0 : (uint32_t)ParseObj(a);
            memcpy(d, &o, 4);
        } else {
            Log("netui: call: parameter %s (%s) left empty", p.name, p.cls);
        }
        c.desc += (c.desc.back() == '(' ? "" : ", ") + std::string(p.name) + "=" + a;
    }
    c.desc += ")";
    {
        std::lock_guard<std::mutex> lk(g_qMu);
        g_queue.push_back(std::move(c));
        g_pending = true;
    }
    Log("netui: call queued for the game thread");
}

// ---- the lobby map: TnLobbyGame's state machine ----
// The lobby first creates Demonware party sessions (state CreatingPartySessions, the "connecting to Teletraan 1"
// box) and waits for OnCreatePartySessionsComplete, which never comes offline: we answer it (success), which takes
// the lobby to PartyHost (the lobby's own menu).
volatile DWORD g_watchUntil = 0;   // != 0: look for the lobby game until then (extended while it lives)
DWORD g_nextWatch = 0;
uintptr_t g_lobbyGame = 0;
uintptr_t g_lobbyCls = 0;
uintptr_t g_idleSkippedGame = 0;
char g_lobbyState[64] = "";
bool g_partyAnswered = false;
bool g_refreshedInLobby = false;
bool g_quitFromEsc = false;        // the last pause-menu quit left an Escalation map (the game still goes to UI_Lobby_m)

void GameViewReset();   // the game lobby's (below)

// watch the lobby map we're going to (or are on): kind 1 Multiplayer, 2 Escalation
void WatchLobby(int kind, DWORD forMs)
{
    GameViewReset();
    g_lobbyKind = kind;
    g_lobbyGame = 0;
    g_idleSkippedGame = 0;
    g_lobbyState[0] = 0;
    g_partyAnswered = false;
    g_refreshedInLobby = false;
    g_escFind = false;
    // Escalation's Host Game opens the co-op settings straight away (no EditGameMode): its map row is ours from the start
    g_editMode = kind == 2 ? NetUiModeByTag("SV") : -1;
    const DWORD t = GetTickCount() + forMs;
    g_watchUntil = t ? t : 1;
}

void Travel(const char* url, int kind)
{
    NetSetTcpDriver(true);
    WatchLobby(kind, 120000);
    GfxQueueClientTravel(url);
    Log("netui: -> native lobby %s (ClientTravel, TCP driver)", url);
}

// The party lobby type, <CurrentGame:GameTeamStatus>: the lobby menus branch on it (Escalation's Find Game and Host
// Game on GTS_SingleTeamGame). The native OpenPartyLobby sets it; we skip that one, so we set it as it would.
void SetLobbyType(void* binding, const std::string& gts)
{
    const uintptr_t fn = binding && !gts.empty() ? FuncOnClass(ObjClass((uintptr_t)binding), "SetPartyLobbyType") : 0;
    if (!fn) { Log("netui: SetPartyLobbyType not called (%s)", gts.empty() ? "no type" : "not found"); return; }
    std::vector<uint8_t> buf((size_t)std::max(ParmsSize(fn), 4) + 16, 0);
    const std::wstring ws = W(gts);
    std::vector<int> strs;
    for (const Parm& p : Parms(fn))
        if (!_stricmp(p.cls, "StrProperty") && p.off >= 0 && p.off + 12 <= (int)buf.size()) {
            const uint32_t v[3] = { (uint32_t)(uintptr_t)ws.c_str(), (uint32_t)ws.size() + 1, (uint32_t)ws.size() + 1 };
            memcpy(buf.data() + p.off, v, 12);
            strs.push_back(p.off);
        }   // IconicMode stays false
    NetCallOrigProcessEvent(binding, (void*)fn, buf.data(), nullptr);
    for (int off : strs) memset(buf.data() + off, 0, 12);   // ours, not the engine's allocator
    Log("netui: SetPartyLobbyType(\"%s\")", gts.c_str());
}

uintptr_t FindLobbyGame()
{
    // looked up each time: TransContent's class, a new one once a match's travel has unloaded the package
    g_lobbyCls = ClassNamed("TnLobbyGame");
    return FirstInstance(g_lobbyCls);
}

// ---- the game lobby: Private Game's Create Game shows the lobby movie's own game view (the lobby GRI's LobbyType 1:
// mode, map picture, Start Game). Start Game (BeginLobbyExitCountdown) counts down on the movie's own "starting in N"
// (the GRI's CurrentCountdown, DecrementCountdown with its tick sound), then NetUiHost. B is the game's own "leave the
// game?" box (QuitToMainMenu). ----
constexpr int kCountdownSecs = 5;
constexpr DWORD kHostWaitMs = 20000;   // NetUiHost's travel has left the lobby map by then
uintptr_t g_gri = 0;
bool g_gameView = false;
int g_viewMode = 0;            // our mode index (net.cpp kModes) the game view shows
int g_countLeft = -1;          // >= 0: counting down
DWORD g_countNext = 0;
DWORD g_hostWaitUntil = 0;     // != 0: NetUiHost called, its travel not seen yet
DWORD g_mapSyncUntil = 0;      // != 0: put the map row on our map (GameViewMapSync) until then
int g_viewMapId = -1;          // the game's id (TnDataProvider_MapInfo.mapid) of the map we'll host
bool g_mapRefresh = false;     // the GRI's SelectedMapID to set to it (the map picture), from a tick

uintptr_t LobbyGri()
{
    static uintptr_t cls = 0;
    if (!cls) cls = ClassNamed("TnGameReplicationInfoLobby");
    if (g_gri && IsLiveObject(g_gri) && ObjClass(g_gri) == cls) return g_gri;
    return g_gri = FirstInstance(cls);
}

// a GRI field ("TnGameReplicationInfo.CurrentCountdown"), null if it or the GRI isn't there
uint32_t* GriField(const char* field, uint32_t* mask = nullptr)
{
    const uintptr_t g = LobbyGri();
    char path[128];
    sprintf_s(path, "TransGame.%s", field);
    const int off = g ? PropOffset(path, mask) : -1;
    if (off < 0) { Log("netui: %s not set (%s)", path, g ? "no such field" : "no lobby GRI"); return nullptr; }
    return (uint32_t*)(g + off);
}
void GriInt(const char* field, int v) { if (uint32_t* p = GriField(field)) *p = (uint32_t)v; }
void GriBool(const char* field, bool v)
{
    uint32_t m = 0;
    if (uint32_t* p = GriField(field, &m)) *p = v ? (*p | (m ? m : 1u)) : (*p & ~(m ? m : 1u));
}
void GriCall(const char* fn)
{
    const uintptr_t g = LobbyGri();
    const uintptr_t f = g ? FuncOnClass(ObjClass(g), fn) : 0;
    if (!f) { Log("netui: %s not called (no lobby GRI or function)", fn); return; }
    std::vector<uint8_t> buf((size_t)std::max(ParmsSize(f), 4) + 16, 0);
    NetCallOrigProcessEvent((void*)g, (void*)f, buf.data(), nullptr);
}

// The game's own maps (TnDataProvider_MapInfo: <TnMenuItems:Maps>' rows): mapid is what <CurrentGame:SelectedMapID>
// holds (the movie shows that map's picture and name), MapFilename the package. A map package's id (-1 if none) or,
// byId, an id's package ("" if none).
bool NativeMapFind(int& id, std::string& pkg, bool byId)
{
    static uintptr_t cls = 0;
    if (!cls) cls = ClassNamed("TnDataProvider_MapInfo");
    const int offFile = PropOffset("TransGame.TnDataProvider_MapInfo.MapFilename");
    const int offId = PropOffset("TransGame.TnDataProvider_MapInfo.mapid");
    if (!cls || offFile < 0 || offId < 0) return false;
    static std::vector<std::pair<int, std::string>> s_cache;
    static uint32_t s_cacheObjs = 0;
    static DWORD s_cacheAt = 0;
    const uint32_t curObjs = ObjCount();
    const DWORD now = GetTickCount();
    if (s_cache.empty() || curObjs < s_cacheObjs || (now - s_cacheAt > 15000u && curObjs != s_cacheObjs)) {
        s_cache.clear();
        for (uint32_t i = 0; i < curObjs; i++) {
            const uintptr_t x = ObjAt(i);
            if (!x || ObjClass(x) != cls) continue;
            s_cache.emplace_back((int)ReadU32(x + offId), ReadFStr((const uint8_t*)(x + offFile)));
        }
        s_cacheObjs = curObjs;
        s_cacheAt = now;
    }
    for (const auto& e : s_cache) {
        if (byId ? e.first != id : _stricmp(e.second.c_str(), pkg.c_str())) continue;
        if (byId) pkg = e.second;
        else id = e.first;
        return true;
    }
    return false;
}
static const int kCustomMapIdBase = 9500;
struct CustomMapRow {
    int id = 0;
    std::string pkg;
    std::wstring label;
};
std::vector<CustomMapRow> g_customMapRows;
int g_nativeMaps = -1;

void RebuildCustomMapRows(int mode)
{
    g_customMapRows.clear();
    if (mode < 0) return;
    const bool en = NetUiUseEnglish();
    for (int i = 0, n = NetUiMapCount(mode); i < n; ++i) {
        std::string pkg = NetMapPackage(mode, i);
        int nativeId = -1;
        std::string tmp = pkg;
        if (!NativeMapFind(nativeId, tmp, false)) {
            CustomMapRow r;
            r.id = kCustomMapIdBase + (int)g_customMapRows.size();
            r.pkg = pkg;
            r.label = NetMapLabel(mode, i, en);
            g_customMapRows.push_back(std::move(r));
        }
    }
}

int NativeMapId(const std::string& pkg)
{
    int id = -1;
    std::string p = pkg;
    if (NativeMapFind(id, p, false)) return id;
    for (const auto& r : g_customMapRows)
        if (!_stricmp(r.pkg.c_str(), pkg.c_str())) return r.id;
    return -1;
}
std::string NativeMapPkg(int id)
{
    if (id >= kCustomMapIdBase) {
        for (const auto& r : g_customMapRows)
            if (r.id == id) return r.pkg;
    }
    std::string p;
    return NativeMapFind(id, p, true) ? p : std::string();
}

// <CurrentGame:MapCompatibilityTag> of the game view: the maps' CompatibleGameTypes hold SV, TDM, DOM, CTF, HH
// (BRUT: OnBossMapTypes adds it to the boss maps')
std::string MapCompatTag(int mode)
{
    const std::string t = NetModeTag(mode);
    if (t == "DM") return "TDM";   // Deathmatch: played on the team modes' maps
    if (t == "SV" || t == "TDM" || t == "DOM" || t == "CTF" || t == "HH" || t == "BRUT") return t;
    const std::string ms = NetModeMapSet(mode);
    if (!_stricmp(ms.c_str(), "esc")) return "SV";
    if (!_stricmp(ms.c_str(), "boss")) return "BRUT";
    return "TDM";
}

// the game view's map row picked a map (Online.SetSelectedMapID): the one we'll host, if it's in our mode's table
void GameViewPickMap(int id)
{
    if (id == g_viewMapId) return;
    const std::string pkg = id > 0 ? NativeMapPkg(id) : std::string();
    int idx = -1;
    for (int i = 0, n = pkg.empty() ? 0 : NetUiMapCount(g_viewMode); i < n && idx < 0; i++)
        if (!_stricmp(NetMapPackage(g_viewMode, i).c_str(), pkg.c_str())) idx = i;
    if (idx < 0) {
        Log("netui: game lobby map id %d (%s): not one we host in mode %d - the row goes back to id %d", id,
            pkg.empty() ? "?" : pkg.c_str(), g_viewMode, g_viewMapId);
        g_mapSyncUntil = GetTickCount() + 3000;
        g_mapRefresh = true;
        return;
    }
    NetUiSelect(g_viewMode, idx);
    g_viewMapId = id;
    g_mapRefresh = true;
    Log("netui: game lobby map -> %s (id %d, our map %d)", pkg.c_str(), id, idx);
}

void GameViewReset()
{
    g_gameView = false;
    g_countLeft = -1;
    g_hostWaitUntil = 0;
    g_mapSyncUntil = 0;
    g_mapRefresh = false;
    g_viewMapId = -1;
    g_gri = 0;
}

void ShowGameView()
{
    if (!LobbyGri()) { Log("netui: no lobby GRI: hosting straight away"); NetUiHost(); return; }
    const NetUiState st = NetGetUiState();
    const std::string pkg = NetMapPackage(st.selMode, st.selMap);
    const int mapId = NativeMapId(pkg);
    g_gameView = true;
    g_viewMode = st.selMode;
    g_viewMapId = mapId;
    g_mapRefresh = false;
    g_countLeft = -1;
    g_hostWaitUntil = 0;
    GriInt("TnGameReplicationInfoLobby.LobbyType", 1);
    GriBool("TnGameReplicationInfoLobby.IsHost", true);
    GriBool("TnGameReplicationInfoLobby.CanHostRequestGameStart", true);
    GriBool("TnGameReplicationInfo.IsCountingDown", false);
    GriInt("TnGameReplicationInfo.CurrentCountdown", 0);
    if (mapId >= 0) GriInt("TnGameReplicationInfo.SelectedMapID", mapId);
    GriCall("RefreshLobbyDataStores");
    g_mapSyncUntil = GetTickCount() + 8000;
    Log("netui: game lobby: mode %d, map %s (game's id %d)", st.selMode, pkg.c_str(), mapId);
}

void StartCountdown()
{
    if (g_countLeft >= 0 || g_hostWaitUntil) return;
    g_countLeft = kCountdownSecs;
    g_countNext = GetTickCount() + 1000;
    GriInt("TnGameReplicationInfo.CurrentCountdown", kCountdownSecs);
    GriBool("TnGameReplicationInfo.IsCountingDown", true);
    GriCall("RefreshLobbyDataStores");
    Log("netui: Start Game: %d s countdown", kCountdownSecs);
}

void StopCountdown()
{
    g_countLeft = -1;
    g_hostWaitUntil = 0;
    GriBool("TnGameReplicationInfo.IsCountingDown", false);
    GriInt("TnGameReplicationInfo.CurrentCountdown", 0);
    GriCall("RefreshLobbyDataStores");
}

// game thread (the pump): a countdown step a second, NetUiHost at 0
void GameViewTick()
{
    const DWORD now = GetTickCount();
    if (g_hostWaitUntil) {
        if ((int)(now - g_hostWaitUntil) < 0) return;
        Log("netui: still in the lobby %lu s after NetUiHost: Start Game is back", kHostWaitMs / 1000);
        StopCountdown();
        return;
    }
    if (g_countLeft < 0 || (int)(now - g_countNext) < 0) return;
    g_countNext = now + 1000;
    if (!LobbyGri()) { g_countLeft = -1; return; }
    if (--g_countLeft > 0) { GriCall("DecrementCountdown"); return; }
    // the last step by hand: the GRI's own countdown end may start the game's (Demonware) match
    GriInt("TnGameReplicationInfo.CurrentCountdown", 0);
    GriCall("RefreshLobbyDataStores");
    g_hostWaitUntil = (now + kHostWaitMs) | 1;
    Log("netui: countdown done -> NetUiHost");
    NetUiHost();
}

void RefreshServers();   // Find Game's

std::mutex g_lobbySyncMu;
std::vector<VrNetLobbyPkt> g_lobbySyncQ;
std::atomic<bool> g_lobbySyncPending{ false };

static void HandleLobbySync(const VrNetLobbyPkt& lp)
{
    if (lp.flags & kVrLobbyHostState) {
        int m = NetUiModeByTag(lp.modeTag);
        if (m >= 0 && (m != g_viewMode || (lp.mapId > 0 && lp.mapId != g_viewMapId))) {
            g_viewMode = m;
            if (lp.mapId > 0) g_viewMapId = lp.mapId;
            if (LobbyGri()) {
                if (lp.mapId > 0) GriInt("TnGameReplicationInfo.SelectedMapID", lp.mapId);
                GriCall("RefreshLobbyDataStores");
            }
            Log("netui: synced host lobby mode=%s mapId=%d", lp.modeTag, lp.mapId);
        }
    }
}

void LobbyWatch()
{
    const DWORD now = GetTickCount();
    if ((int)(now - g_nextWatch) < 0) return;
    g_nextWatch = now + 250;
    // Fix: on UE3 clients (netMode == 3), TnLobbyGame does NOT exist! Detect post-match Game Lobby via LobbyGri().
    {
        const uintptr_t pc = CameraPlayerController();
        if (pc && EngineWorldNetMode(pc) == 3 && LobbyGri()) {
            if (!g_gameView) {
                g_gameView = true;
                GriInt("TnGameReplicationInfoLobby.LobbyType", 1);
                GriBool("TnGameReplicationInfoLobby.IsHost", false);
                GriBool("TnGameReplicationInfoLobby.CanHostRequestGameStart", false);
                GriCall("RefreshLobbyDataStores");
                Log("netui: client entered host's post-match Game Lobby (netMode=3)");
            }
            return;
        }
        if (g_gameView && !g_lobbyGame) {
            Log("netui: client left host Game Lobby");
            GameViewReset();
        }
    }
    if (g_lobbyGame && (!IsLiveObject(g_lobbyGame) || ObjClass(g_lobbyGame) != g_lobbyCls)) {
        Log("netui: lobby game gone");
        g_lobbyGame = 0;
        g_idleSkippedGame = 0;
        g_watchUntil = 0;   // left the lobby map
        if (!ServerBrowserIsDemoMode()) ServerBrowserSetOpen(false);
        GameViewReset();
        return;
    }
    if (!g_lobbyGame) {
        if ((int)(now - g_watchUntil) > 0) { g_watchUntil = 0; return; }
        g_lobbyGame = FindLobbyGame();
        if (!g_lobbyGame) { g_nextWatch = now + 1000; return; }
        char nm[96] = "?";
        ObjName(g_lobbyGame, nm, sizeof nm);
        Log("netui: lobby game %s %08X", nm, (unsigned)g_lobbyGame);
    }
    g_watchUntil = now + 120000;
    const uintptr_t frame = ReadU32(g_lobbyGame + 0x28);
    const uintptr_t state = frame ? ReadU32(frame + 0x04) : 0;
    char sn[64] = "";
    if (state) ObjName(state, sn, sizeof sn);
    if (strcmp(sn, g_lobbyState)) {
        Log("netui: lobby state %s -> %s", *g_lobbyState ? g_lobbyState : "-", *sn ? sn : "-");
        strncpy_s(g_lobbyState, sn, _TRUNCATE);
        if (!_stricmp(sn, "CreatingPartySessions")) g_partyAnswered = false;
    }
    const int netMode = EngineWorldNetMode(g_lobbyGame);
    if (netMode == 3) {
        // Connected client in host's post-match listen Game Lobby: do NOT fake PartyHost!
        if (!g_gameView && LobbyGri()) {
            g_gameView = true;
            GriInt("TnGameReplicationInfoLobby.LobbyType", 1);
            GriBool("TnGameReplicationInfoLobby.IsHost", false);
            GriBool("TnGameReplicationInfoLobby.CanHostRequestGameStart", false);
            GriCall("RefreshLobbyDataStores");
            Log("netui: client entered host's post-match Game Lobby (netMode=3)");
        }
        return;
    }
    if (_stricmp(sn, "PartyHost") != 0) g_nextWatch = now + 50;
    if (!_stricmp(sn, "WaitingForTasksToIdle") && g_idleSkippedGame != g_lobbyGame &&
        !g_partyAnswered && !g_gameView && !g_hostWaitUntil && g_countLeft < 0) {
        g_idleSkippedGame = g_lobbyGame;
        uintptr_t fnGoto = FuncOnClass(ObjClass(g_lobbyGame), "GotoState");
        uintptr_t stObj = FindObject("TransContent.TnLobbyGame.CreatingPartySessions");
        if (!stObj) stObj = FindObject("CreatingPartySessions");
        if (fnGoto && stObj) {
            uint32_t fname = ReadU32(stObj + 0x04); // TFOC packed 4-byte FName (kOffName = 0x04)
            if (fname != 0) {
                std::vector<uint8_t> buf((size_t)std::max(ParmsSize(fnGoto), 16) + 16, 0);
                for (const Parm& p : Parms(fnGoto)) {
                    if (!_stricmp(p.cls, "NameProperty") && !_stricmp(p.name, "NewState")) {
                        memcpy(buf.data() + p.off, &fname, 4);
                    }
                }
                NetCallOrigProcessEvent((void*)g_lobbyGame, (void*)fnGoto, buf.data(), nullptr);
                Log("netui: skipped Demonware WaitingForTasksToIdle -> GotoState(CreatingPartySessions, fname=%08X)", fname);
                g_nextWatch = now + 20;
                return;
            }
        } else {
            Log("netui: skip WaitingForTasksToIdle unavailable (fnGoto=%08X stObj=%08X)", (unsigned)fnGoto, (unsigned)stObj);
        }
    }
    if (!_stricmp(sn, "CreatingPartySessions") && !g_partyAnswered) {
        g_partyAnswered = true;
        uintptr_t f = FuncOnClass(ObjClass(g_lobbyGame), "OnCreatePartySessionsComplete");
        if (!f) { Log("netui: TnLobbyGame.OnCreatePartySessionsComplete not found"); return; }
        std::vector<uint8_t> buf((size_t)std::max(ParmsSize(f), 4) + 16, 0);
        for (const Parm& p : Parms(f))
            if (!_stricmp(p.cls, "BoolProperty")) SetBool(buf.data(), p, true);
        NetCallOrigProcessEvent((void*)g_lobbyGame, (void*)f, buf.data(), nullptr);
        Log("netui: party sessions answered as created (offline lobby)");
    }
    if (!_stricmp(sn, "PartyHost") && !g_refreshedInLobby) {
        g_refreshedInLobby = true;
        ProgressionTick(true, false);
        static bool s_nickPrompted = false;
        if (NetNeedsNicknamePrompt() && !s_nickPrompted) {
            s_nickPrompted = true;
            VrKeyboardOpenNickname(true);
        } else {
            std::string curName = NetGetPlayerName();
            if (!curName.empty()) {
                std::string cmd = "SetName " + curName;
                GfxQueueConsoleCommand(cmd.c_str());
            }
        }
        if (NetIsHostingServer() && netMode == 2 && !g_gameView) {
            Log("netui: host returned to post-match Game Lobby -> opening GameView");
            ShowGameView();
        } else {
            RefreshServers();   // Find Game lists what this finds
        }
    }
    // Host in post-match Game Lobby: broadcast current mode/map/options to all connected clients every 1 s
    if (NetIsHostingServer() && netMode == 2 && g_gameView) {
        static DWORD s_lastLobbyBc = 0;
        if (now - s_lastLobbyBc >= 1000u) {
            s_lastLobbyBc = now;
            VrNetLobbyPkt lp = {};
            lp.magic = kVrLobbyMagic;
            lp.flags = kVrLobbyHostState;
            lp.mapId = g_viewMapId;
            const NetHostOptions ho = NetGetHostOptions();
            lp.maxPlayers = (uint8_t)std::max(0, std::min(255, ho.maxPlayers));
            lp.bossSel = (uint8_t)(ho.bossSelection ? 1 : 0);
            lp.access = (uint8_t)std::max(0, std::min(2, ho.access));
            if (g_viewMode >= 0 && g_viewMode < NetUiModeCount()) {
                strncpy_s(lp.modeTag, NetModeTag(g_viewMode).c_str(), _TRUNCATE);
            }
            NetQueueLobbyPkt(lp);
        }
    }
}

// ---- Find Game: our servers as the playlist rows ----
enum RowKind { kRowServer, kRowRefresh, kRowDirect, kRowFilter, kRowStatus, kRowEmpty, kRowTcp };
struct Row {
    RowKind kind; std::string id; std::wstring text; std::string modeTag; int players = 0; std::wstring desc;
    std::wstring who;   // a join's target, as its row says it waits / got no answer
    std::wstring same;  // SameRows compares this one when it's set (a server's row without its ping)
    bool missingMap = false;
};
std::vector<Row> g_rows;          // as last counted (GetCollectionRowCount): the reads and PlayPlaylist index it
constexpr int kRowIdBase = 9000;  // PlaylistId of row i
int g_descRow = -1;               // the row the menu selected (EditPlaylist): the description read next is its
bool g_searching = false;         // our refresh runs (net.cpp's busy is also set by hosting / joining)
// the join watch (JoinWatch): the row that started the last join says it waits / got no answer
bool g_joinRowSet = false;
RowKind g_joinKind = kRowDirect;
std::string g_joinId;
DWORD g_pendSince = 0;            // the engine's pending connection, first seen
DWORD g_joinFailUntil = 0;        // "no answer" shown until
const wchar_t* const kTxtJoiningRu   = L"\x041F\x043E\x0434\x043A\x043B\x044E\x0447\x0435\x043D\x0438\x0435: ";
const wchar_t* const kTxtJoiningEn   = L"Connecting: ";
const wchar_t* const kTxtNoAnswerRu  = L"\x041D\x0435\x0442 \x043E\x0442\x0432\x0435\x0442\x0430: ";
const wchar_t* const kTxtNoAnswerEn  = L"No answer: ";
const wchar_t* const kTxtDescNoAnsRu = L"\x0421\x0435\x0440\x0432\x0435\x0440 \x043D\x0435 \x043E\x0442\x0432\x0435\x0442\x0438\x043B \x0437\x0430 20 \x0441: \x043F\x043E\x0434\x043A\x043B\x044E\x0447\x0435\x043D\x0438\x0435 \x043E\x0442\x043C\x0435\x043D\x0435\x043D\x043E.";
const wchar_t* const kTxtDescNoAnsEn = L"Server did not reply in 20 s: connection cancelled.";

std::vector<Row> MakeRows()
{
    NetUiState st = NetGetUiState();
    if (!st.busy) g_searching = false;
    const bool en = NetUiUseEnglish();
    std::vector<Row> rows, found;
    int nSrc[3] = {};
    for (const NetServerEntry& s : st.servers) {
        if (st.serverFilter == 1 && s.source != kSrvSteam) continue;
        if (st.serverFilter == 2 && s.source != kSrvLan) continue;
        if (st.serverFilter == 3 && s.source != kSrvSaved) continue;
        // as the game splits them: Escalation's lobby lists the Escalation servers, Multiplayer's the others
        // (a server that hasn't told its mode: both)
        if (!s.mode.empty() && !_stricmp(s.mode.c_str(), "SV") != (g_lobbyKind == 2)) continue;
        if ((int)found.size() >= 40) break;
        if (s.source >= kSrvSteam && s.source <= kSrvSaved) nSrc[s.source]++;
        Row r;
        r.kind = kRowServer;
        r.id = s.id;
        r.modeTag = s.mode;
        r.players = s.players;
        const bool noMap = !s.map.empty() && s.map != "?" && !NetHasMapPackage(s.map.c_str());
        r.missingMap = noMap;
        const std::wstring who = W(s.name.empty() ? s.address : s.name);
        // the row: source, mode and map (the map without its "(Array)"), players, ping - cut to fit the row;
        // the host's name and address go to the description
        const std::wstring mm = NetFormatServerModeMap(s.mode, s.map, s.address, en);
        std::wstring core = s.source == kSrvSteam ? L"[Steam] " : s.source == kSrvLan ? L"[LAN] " : L"[IP] ";
        core += s.mode.empty() && s.map.empty() ? who : Dash(NoParens(mm));
        wchar_t num[48] = L"";
        std::wstring tail;
        if (s.maxPlayers > 0) { swprintf_s(num, L"  %d/%d", s.players, s.maxPlayers); tail = num; }
        const wchar_t* sfx = s.isLocalSelf ? NuTr(kTxtSelfRu, kTxtSelfEn)
                           : noMap ? NuTr(kTxtNoMapRu, kTxtNoMapEn)
                           : !s.online ? kTxtUnchecked : L"";
        std::wstring ping;
        if (s.pingMs >= 0) { swprintf_s(num, L"  %d", s.pingMs); ping = num; ping += NuTr(kTxtMsRu, kTxtMsEn); }
        const std::wstring full = tail + ping + sfx;
        const size_t room = kRowMax > full.size() + 8 ? kRowMax - full.size() : 8;
        r.text = Clip(core, room) + full;
        // (a new ping alone doesn't redraw the list: every refresh measures it anew)
        r.same = Clip(core, room) + tail + sfx;
        // the description under the selected row: who hosts it, mode and map in full, the address
        std::wstring d = NuTr(kTxtDescHostRu, kTxtDescHostEn) + Clip(who, 24) + L". ";
        if (noMap) {
            wchar_t mb[160];
            _snwprintf_s(mb, _TRUNCATE, NuTr(kTxtDescNoMapRu, kTxtDescNoMapEn), W(s.map).c_str());
            d += mb;
        } else if (!s.online && !s.isLocalSelf) {
            d += NuTr(kTxtDescUnchkRu, kTxtDescUnchkEn);
        }
        if (!s.mode.empty() || !s.map.empty()) d += mm + L". ";
        d += s.address.empty() ? std::wstring(NuTr(kTxtViaSteamRu, kTxtViaSteamEn))
                               : std::wstring(NuTr(kTxtDescAddrRu, kTxtDescAddrEn)) + W(s.address);
        r.desc = d;
        r.who = who;
        found.push_back(r);
    }
    // the status row first (the Network tab's "Steam / Network status"): who Steam knows us as, what was found
    {
        std::wstring t = st.bridgeOnline ? kTxtStSteam + Clip(W(st.steamName), 12) : std::wstring(NuTr(kTxtStNoSteamRu, kTxtStNoSteamEn));
        wchar_t b[192];
        if (g_searching) t += NuTr(kTxtStSearchRu, kTxtStSearchEn);
        else { swprintf_s(b, NuTr(kTxtStFoundRu, kTxtStFoundEn), (int)found.size()); t += b; }
        const NetHostInfo hi = NetGetHostInfo();
        swprintf_s(b, NuTr(kTxtDescStatusRu, kTxtDescStatusEn), nSrc[kSrvSteam], nSrc[kSrvLan], nSrc[kSrvSaved], hi.gamePort, hi.queryPort, st.appId);
        // a server note (kicked, banned...) or the host migration's state takes the row while it lasts
        const std::wstring migNote = NetMigrNote(en);   // the host left: seeking / joining its successor's server
        if (!migNote.empty()) t = Clip(migNote, kRowMax);
        else if (!g_srvNote.empty() && (int)(GetTickCount() - g_srvNoteUntil) < 0) t = Clip(g_srvNote, kRowMax);
        rows.push_back({ kRowStatus, "", t, "", 0, b });
    }
    rows.insert(rows.end(), found.begin(), found.end());
    if (found.empty()) rows.push_back({ kRowEmpty, "", NuTr(g_searching ? kTxtSearchingRu : kTxtEmptyRu, g_searching ? kTxtSearchingEn : kTxtEmptyEn), "", 0, NuTr(kTxtDescEmptyRu, kTxtDescEmptyEn) });
    rows.push_back({ kRowRefresh, "", NuTr(g_searching ? kTxtSearchingRu : kTxtRefreshRu, g_searching ? kTxtSearchingEn : kTxtRefreshEn), "", 0, NuTr(kTxtDescRefreshRu, kTxtDescRefreshEn) });
    const std::wstring direct = W(g_cfg.netDirectAddr[0] ? g_cfg.netDirectAddr : "127.0.0.1:7777");
    rows.push_back({ kRowDirect, "", NuTr(kTxtDirectRu, kTxtDirectEn) + direct, "", 0, NuTr(kTxtDescDirectRu, kTxtDescDirectEn), direct });
    const wchar_t* fl = st.serverFilter == 1 ? L"Steam" : st.serverFilter == 2 ? L"LAN" : st.serverFilter == 3 ? NuTr(kTxtSavedRu, kTxtSavedEn) : NuTr(kTxtAllRu, kTxtAllEn);
    rows.push_back({ kRowFilter, "", std::wstring(NuTr(kTxtFilterRu, kTxtFilterEn)) + fl, "", 0, NuTr(kTxtDescFilterRu, kTxtDescFilterEn) });
    rows.push_back({ kRowTcp, "", std::wstring(NuTr(kTxtTcpRu, kTxtTcpEn)) + (st.tcpDriver ? NuTr(kTxtOnRu, kTxtOnEn) : NuTr(kTxtOffRu, kTxtOffEn)), "", 0, NuTr(kTxtDescTcpRu, kTxtDescTcpEn) });
    const bool failed = g_joinFailUntil && (int)(GetTickCount() - g_joinFailUntil) < 0;
    for (Row& r : rows)
        if (g_joinRowSet && (g_pendSince || failed) && r.kind == g_joinKind && r.id == g_joinId) {
            r.text = Clip((g_pendSince ? NuTr(kTxtJoiningRu, kTxtJoiningEn) : NuTr(kTxtNoAnswerRu, kTxtNoAnswerEn)) + r.who + (g_pendSince ? L"..." : L""), kRowMax);
            r.same.clear();
            if (!g_pendSince) r.desc = NuTr(kTxtDescNoAnsRu, kTxtDescNoAnsEn);
        }
    return rows;
}

void BuildRows() { g_rows = MakeRows(); }

bool SameRows(const std::vector<Row>& a, const std::vector<Row>& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (a[i].kind != b[i].kind || a[i].id != b[i].id || a[i].modeTag != b[i].modeTag ||
            (a[i].same.empty() || b[i].same.empty() ? a[i].text != b[i].text : a[i].same != b[i].same)) return false;
    return true;
}

DWORD g_fgAutoNext = 0;   // FindGameWatch: the list searched again by itself while Find Game is open

void RefreshServers()
{
    g_searching = true;
    g_fgAutoNext = GetTickCount() + 15000;
    NetUiRefreshServers();
}

// ---- Find Game redrawn when its rows change (a refresh's results, the filter row) ----
// The playlists menu (MPLobby_GFX's mc_menuMultiplayerPlaylists, attached as menuAnchor_mc.menuMultiplayerPlaylists_mc)
// reads its rows once, when its frame script runs. Its closeMenu() and the party menu's findGame_mc.onClick() open it
// anew (it counts and reads the rows again), and its currentFocus setter (HmMenu: a child clip's name) puts the focus
// back on the row it was on. That is done outside the movie's own ActionScript - PlayPlaylist comes from the row's
// onClick, the menu can't be removed under it: only from an actor timer's ProcessEvent (actors tick apart from the
// movies' Advance; in the lobby: the player's TnPlayerReplicationInfo.UpdateHeadset 20 times a second, the lobby
// game's Timer twice - "mp nui petrace <ms>" lists them).
// The movie player: the outer of the data store binding the menu asks for its rows (OnRowCount) - ui.cpp's list of
// the movie players is filled by a slow scan (the lobby's shows up in it some 50 s after the lobby opens).
const char* const kPlaylistsMenu = "_root.lobby_mc.menuAnchor_mc.menuMultiplayerPlaylists_mc";
const char* const kPartyMenu = "_root.lobby_mc.menuAnchor_mc.partyMainMenu_mc";

// GFx 3.3's GFxValue and GFxMovieView's GetVariable (vtable +0x44), SetVariable (+0x40) and Invoke (+0x5C), as gfx.cpp
struct GfxVal { void* iface; unsigned type; union { double n; bool b; const char* s; void* p; }; };
typedef bool(__fastcall* GfxGetFn)(void* view, void* edx, GfxVal* out, const char* path);
typedef bool(__fastcall* GfxSetFn)(void* view, void* edx, const char* path, const GfxVal* v, int setType);
typedef bool(__fastcall* GfxInvokeFn)(void* view, void* edx, const char* method, GfxVal* result, const GfxVal* args, unsigned n);
typedef void(__fastcall* GfxReleaseFn)(void* iface, void* edx, GfxVal* v, void* data);
constexpr uintptr_t kRvaGfxRelease = 0xBD98F0;   // ObjectInterface::ObjectRelease, thiscall

uintptr_t g_lobbyPlayer = 0, g_lobbyPlayerCls = 0;   // MPLobby_GFX's GFxMoviePlayer
uintptr_t g_tickFns[2] = {};                         // actor timers' functions (no ActionScript under them)

bool IsTickFn(void* func)
{
    return func && ((uintptr_t)func == g_tickFns[0] || (uintptr_t)func == g_tickFns[1]);
}

bool IsLobbyPlayer(uintptr_t m)
{
    char n[64];
    if (!m || !IsLiveObject(m)) return false;
    const uintptr_t info = ReadU32(m + 0x90);   // GFxMoviePlayer.MovieInfo (the SwfMovie)
    return info && ObjName(info, n, sizeof n) && !_stricmp(n, "MPLobby_GFX");
}

bool LobbyPlayerLive()
{
    return g_lobbyPlayer && IsLiveObject(g_lobbyPlayer) && ObjClass(g_lobbyPlayer) == g_lobbyPlayerCls &&
           IsLobbyPlayer(g_lobbyPlayer);
}

// a data store binding of the lobby movie asked for something: note its movie player
void NoteLobbyBinding(void* binding)
{
    if (!binding || LobbyPlayerLive()) return;
    uintptr_t m = ObjOuter((uintptr_t)binding);
    for (int up = 0; m && up < 3 && !IsLobbyPlayer(m); up++) m = ObjOuter(m);
    if (!IsLobbyPlayer(m)) return;
    g_lobbyPlayer = m;
    g_lobbyPlayerCls = ObjClass(m);
    if (!g_tickFns[0]) {
        g_tickFns[0] = FindObject("TransGame.TnPlayerReplicationInfo.UpdateHeadset");
        g_tickFns[1] = FindObject("Engine.Actor.Timer");
    }
    char pn[96] = "";
    ObjName(m, pn, sizeof pn);
    Log("netui: lobby movie player %s %08X (timers %08X %08X)", pn, (unsigned)m, (unsigned)g_tickFns[0],
        (unsigned)g_tickFns[1]);
}

void* LobbyView()
{
    if (!LobbyPlayerLive()) return nullptr;
    const uintptr_t mv = ReadU32(g_lobbyPlayer + 0x30);   // pMovie (FGFxMovie) -> +0x34 the GFxMovieView
    return mv ? (void*)(uintptr_t)ReadU32(mv + 0x34) : nullptr;
}

bool GfxCall(void* view, const char* path)
{
    GfxVal r = {};
    bool ok = false;
    __try {
        ok = ((GfxInvokeFn)(*(uintptr_t**)view)[0x5C / 4])(view, nullptr, path, &r, nullptr, 0);
        if ((r.type & 0x40) && r.iface)
            ((GfxReleaseFn)((uintptr_t)GetModuleHandleW(nullptr) + kRvaGfxRelease))(r.iface, nullptr, &r, r.p);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return ok;
}

bool GfxSetText(void* view, const char* path, const char* text)
{
    GfxVal v = {};
    v.type = 4;   // a string (unmanaged: the movie copies it)
    v.s = text;
    __try {
        return ((GfxSetFn)(*(uintptr_t**)view)[0x40 / 4])(view, nullptr, path, &v, 1);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// a bool or a string variable of the movie (out: the string's text); false: none / another type
bool GfxReadVar(void* view, const char* path, bool* b, char* s, size_t cap)
{
    GfxVal v = {};
    bool got = false;
    __try {
        auto get = (GfxGetFn)(*(uintptr_t**)view)[0x44 / 4];
        if (get(view, nullptr, &v, path)) {
            if (b && (v.type & 0xF) == 2) { *b = v.b; got = true; }
            if (s && (v.type & 0xF) == 4 && v.p) {
                const char* t = (v.type & 0x40) ? *(const char**)v.p : v.s;
                strncpy_s(s, cap, t, _TRUNCATE);
                got = true;
            }
        }
        if ((v.type & 0x40) && v.iface)
            ((GfxReleaseFn)((uintptr_t)GetModuleHandleW(nullptr) + kRvaGfxRelease))(v.iface, nullptr, &v, v.p);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return got;
}

// a number variable of the movie; false: none / another type
bool GfxReadNum(void* view, const char* path, double* n)
{
    GfxVal v = {};
    bool got = false;
    __try {
        auto get = (GfxGetFn)(*(uintptr_t**)view)[0x44 / 4];
        if (get(view, nullptr, &v, path) && (v.type & 0xF) == 3) { *n = v.n; got = true; }
        if ((v.type & 0x40) && v.iface)
            ((GfxReleaseFn)((uintptr_t)GetModuleHandleW(nullptr) + kRvaGfxRelease))(v.iface, nullptr, &v, v.p);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return got;
}

bool GfxSetNum(void* view, const char* path, double n)
{
    GfxVal v = {};
    v.type = 3;
    v.n = n;
    __try {
        return ((GfxSetFn)(*(uintptr_t**)view)[0x40 / 4])(view, nullptr, path, &v, 1);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The pause menu's own objects: GetVariable / SetVariable / Invoke on managed values (arrays, objects, functions).
// Each value that comes back managed is released with GfxFree.
void GfxFree(GfxVal* v)
{
    __try {
        if ((v->type & 0x40) && v->iface)
            ((GfxReleaseFn)((uintptr_t)GetModuleHandleW(nullptr) + kRvaGfxRelease))(v->iface, nullptr, v, v->p);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    v->iface = nullptr;
    v->type = 0;
    v->p = nullptr;
}

bool GfxGet(void* view, const char* path, GfxVal* out)
{
    out->iface = nullptr;
    out->type = 0;
    out->p = nullptr;
    __try {
        return ((GfxGetFn)(*(uintptr_t**)view)[0x44 / 4])(view, nullptr, out, path);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool GfxSet(void* view, const char* path, const GfxVal* v)
{
    __try {
        return ((GfxSetFn)(*(uintptr_t**)view)[0x40 / 4])(view, nullptr, path, v, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool GfxInvoke(void* view, const char* method, GfxVal* res, const GfxVal* args, unsigned n)
{
    res->iface = nullptr;
    res->type = 0;
    res->p = nullptr;
    __try {
        return ((GfxInvokeFn)(*(uintptr_t**)view)[0x5C / 4])(view, nullptr, method, res, args, n);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool GfxSetStr(void* view, const char* path, const char* s)
{
    GfxVal v = {};
    v.type = 4;
    v.s = s;
    return GfxSet(view, path, &v);
}

bool GfxSetBool(void* view, const char* path, bool b)
{
    GfxVal v = {};
    v.type = 2;
    v.b = b;
    return GfxSet(view, path, &v);
}

// The game view's map row (selectMap_mc: updateMapArray's createSelectionData starts it on its first map) put on the
// map we'll host, as the movie's own menus set their default: currentSelectionIndex. Also the GRI's SelectedMapID
// (the map picture) after a pick. A tick's, no ActionScript running.
constexpr const char* kGameMapRow = "_root.lobby_mc.menuAnchor_mc.gameMainMenu_mc.selectMap_mc";

void GameViewMapSync()
{
    if (g_mapRefresh) {
        g_mapRefresh = false;
        uint32_t* sel = GriField("TnGameReplicationInfo.SelectedMapID");
        if (sel && g_viewMapId >= 0 && (int)*sel != g_viewMapId) {
            Log("netui: lobby GRI SelectedMapID %d -> %d", (int)*sel, g_viewMapId);
            *sel = (uint32_t)g_viewMapId;
            GriCall("RefreshLobbyDataStores");
        }
    }
    if (!g_mapSyncUntil) return;
    if ((int)(GetTickCount() - g_mapSyncUntil) > 0) {
        g_mapSyncUntil = 0;
        Log("netui: game lobby map row: no map list to put on id %d", g_viewMapId);
        return;
    }
    void* view = LobbyView();
    char path[200];
    double len = 0;
    sprintf_s(path, "%s.selectionData.length", kGameMapRow);
    if (!view || !GfxReadNum(view, path, &len) || len < 1) return;   // not built yet
    const int n = (int)len;
    for (int i = 0; i < n && i < 100; i++) {
        double id = -1;
        sprintf_s(path, "%s.selectionData.%d.MapId", kGameMapRow, i);
        if (!GfxReadNum(view, path, &id)) {
            Log("netui: game lobby map row: entry %d has no MapId", i);
            break;
        }
        if ((int)id != g_viewMapId) continue;
        g_mapSyncUntil = 0;
        double cur = -1;
        sprintf_s(path, "%s.currentSelectionIndex", kGameMapRow);
        GfxReadNum(view, path, &cur);
        const bool ok = (int)cur == i || GfxSetNum(view, path, i);
        Log("netui: game lobby map row: entry %d of %d (id %d, was %d)%s", i, n, g_viewMapId, (int)cur, ok ? "" : " - failed");
        return;
    }
    g_mapSyncUntil = 0;
    Log("netui: game lobby map row: id %d not among its %d maps", g_viewMapId, n);
}

// The party menu's Find Game button, as clicked: the playlists menu. In Escalation's lobby the button calls
// PlayPlaylist(7) (matchmaking) instead: the menu's GameTeamStatus (read once, when it opened) decides, so it is a
// team game's for the click and put back after.
bool OpenPlaylists(void* view)
{
    char path[160], gts[48] = "";
    sprintf_s(path, "%s.GameTeamStatus", kPartyMenu);
    const bool single = GfxReadVar(view, path, nullptr, gts, sizeof gts) && !_stricmp(gts, "GTS_SingleTeamGame");
    if (single) GfxSetText(view, path, "GTS_TeamGame");
    char click[160];
    sprintf_s(click, "%s.findGame_mc.onClick", kPartyMenu);
    const bool ok = GfxCall(view, click);
    if (single) GfxSetText(view, path, gts);
    return ok;
}

uint32_t g_fgVer = 0;
DWORD g_fgNext = 0;
int g_fgFocus = -1;          // the row to put the focus back on, once the menu opened anew has read its rows
bool g_fgCounted = false;    // (it has: OnRowCount; its frame script then focuses the first row)
DWORD g_fgFocusUntil = 0;
std::wstring g_sbJoinWho;

void SyncServerBrowserNative()
{
    static DWORD s_sbCloseLatchUntil = 0;
    static bool s_sbWaitNativeClose = false;
    const DWORD now = GetTickCount();

    void* view = LobbyView();
    bool open = false;
    if (view) {
        char path[160];
        sprintf_s(path, "%s._visible", kPlaylistsMenu);
        GfxReadVar(view, path, &open, nullptr, 0);
    }
    if (!open) {
        ServerBrowserConsumeCloseRequest(); // drop stale close request so next open doesn't close immediately
    }
    if (open && ServerBrowserConsumeCloseRequest()) {
        char path[160];
        sprintf_s(path, "%s._alpha", kPlaylistsMenu);
        GfxVal a = {}; a.type = 3; a.n = 100.0;
        ((GfxSetFn)(*(uintptr_t**)view)[0x40 / 4])(view, nullptr, path, &a, 0);
        sprintf_s(path, "%s.closeMenu", kPlaylistsMenu);
        GfxCall(view, path);
        ServerBrowserSetOpen(false);
        s_sbCloseLatchUntil = now + 1500u;
        s_sbWaitNativeClose = true;
        return;
    }
    if (s_sbWaitNativeClose) {
        if (!open || now >= s_sbCloseLatchUntil) {
            s_sbWaitNativeClose = false;
        } else {
            ServerBrowserSetOpen(false);
            ServerBrowserGameTick();
            return;
        }
    }
    if (!ServerBrowserIsDemoMode()) ServerBrowserSetOpen(open && !CameraInGameplay());
    if (open && view && !CameraInGameplay()) {
        char path[160];
        sprintf_s(path, "%s._alpha", kPlaylistsMenu);
        GfxVal a = {}; a.type = 3; a.n = 0.0;
        ((GfxSetFn)(*(uintptr_t**)view)[0x40 / 4])(view, nullptr, path, &a, 0);
    }
    ServerBrowserGameTick();
}

void FindGameWatch()
{
    const DWORD now = GetTickCount();
    if (g_escFind) {
        g_escFind = false;
        void* view = LobbyView();
        Log("netui: Escalation Find Game -> our server list%s", view && OpenPlaylists(view) ? "" : " - failed");
    }
    SyncServerBrowserNative();
    if (ServerBrowserIsOpen()) return;
    if (g_fgFocus >= 0 && (g_fgCounted || (int)(now - g_fgFocusUntil) > 0)) {
        char path[160], item[32];
        sprintf_s(item, "listItem%d_mc", g_fgFocus);
        sprintf_s(path, "%s.currentFocus", kPlaylistsMenu);
        void* view = g_fgCounted ? LobbyView() : nullptr;
        Log("netui: Find Game focus back on row %d%s", g_fgFocus, view && GfxSetText(view, path, item) ? "" : " - failed");
        g_fgFocus = -1;
    }
    // while Find Game is open the list searches again every 15 s, quietly (no "searching" rows: only new results
    // redraw it), as the game's own server browsers do
    if ((int)(now - g_fgAutoNext) >= 0 && !g_rows.empty()) {
        g_fgAutoNext = now + 1000;
        void* view = LobbyView();
        bool open = false;
        char path[160];
        sprintf_s(path, "%s._visible", kPlaylistsMenu);
        if (view && GfxReadVar(view, path, &open, nullptr, 0) && open && !NetGetUiState().busy) {
            g_fgAutoNext = now + 15000;
            Log("netui: Find Game open: servers searched again");
            NetUiRefreshServers();
        }
    }
    if ((int)(now - g_fgNext) < 0 || g_rows.empty()) return;
    g_fgNext = now + 200;
    const uint32_t ver = NetUiVersion();
    if (ver == g_fgVer) return;
    const std::vector<Row> rows = MakeRows();
    if (SameRows(rows, g_rows)) { g_fgVer = ver; return; }
    void* view = LobbyView();
    bool open = false;
    char path[160], focus[64] = "";
    sprintf_s(path, "%s._visible", kPlaylistsMenu);
    if (!view || !GfxReadVar(view, path, &open, nullptr, 0) || !open) { g_fgVer = ver; return; }   // read when it opens
    sprintf_s(path, "%s._currentFocus._name", kPlaylistsMenu);
    int cur = 0;
    if (GfxReadVar(view, path, nullptr, focus, sizeof focus)) sscanf_s(focus, "listItem%d_mc", &cur);
    int to = std::max(0, std::min(cur, (int)rows.size() - 1));
    if (cur >= 0 && cur < (int)g_rows.size())
        for (int i = 0; i < (int)rows.size(); i++)
            if (rows[i].kind == g_rows[cur].kind && rows[i].id == g_rows[cur].id) { to = i; break; }
    g_fgVer = ver;
    g_fgNext = now + 600;
    const int had = (int)g_rows.size();
    g_fgCounted = false;
    g_fgFocus = to > 0 ? to : -1;
    g_fgFocusUntil = now + 2000;
    sprintf_s(path, "%s.closeMenu", kPlaylistsMenu);
    const bool closed = GfxCall(view, path);
    const bool opened = OpenPlaylists(view);   // (its frame script reads the rows in the movie's next Advance)
    Log("netui: Find Game rows changed (%d -> %d rows): menu opened anew (%d%d), focus row %d", had, (int)rows.size(),
        closed, opened, to);
}

void RunRow(int i)
{
    if (i < 0 || i >= (int)g_rows.size()) { Log("netui: Find Game row %d out of range", i); return; }
    const Row r = g_rows[i];
    Log("netui: Find Game row %d: %s", i, U8(r.text).c_str());
    if ((r.kind == kRowServer && !r.missingMap) || r.kind == kRowDirect) {
        g_joinRowSet = true;
        g_joinKind = r.kind;
        g_joinId = r.id;
        g_joinFailUntil = 0;
    }
    switch (r.kind) {
    case kRowServer: NetUiConnectServer(r.id); break;
    case kRowRefresh: RefreshServers(); break;
    case kRowDirect: NetUiDirectJoin(); break;
    case kRowFilter: NetUiSetServerFilter((NetGetUiState().serverFilter + 1) % 4); break;
    case kRowStatus: case kRowEmpty: RefreshServers(); break;
    case kRowTcp: {   // the runtime switch (the VR menu's NetUseTcpDriver also writes tfocvr.ini; this doesn't)
        const bool on = !NetGetUiState().tcpDriver;
        Log("netui: TcpNetDriver %s%s", on ? "on" : "off", NetSetTcpDriver(on) ? "" : " - failed");
        break;
    }
    }
}

// ---- joins: a connection the server doesn't answer is cancelled ----
// ClientTravel to an address leaves the engine's GameEngine.GPendingLevel (a NetPendingLevel) until the server
// answers; with nothing listening at the address it stays there ~60 s (the engine's own connect timeout) with no
// message, the menu just sits. After kJoinWaitMs it gets the "cancel" console command (GameEngine::Exec:
// CancelPending; through the Scaleform debug binding, engine.cpp EngineDebugConsoleCommand - this build has no
// Actor.ConsoleCommand), net.cpp's status says so and Find Game's row that started it reads "no answer".
// net.cpp's joins (Find Game, the VR menu, "mp join") start it.
constexpr DWORD kJoinWaitMs = 20000;
volatile DWORD g_joinWatchUntil = 0;   // set from net.cpp's thread too
uintptr_t g_gameEngine = 0;
int g_offPendingLevel = -2;
DWORD g_joinNext = 0;

void ForceFindGameRedraw() { g_fgVer = NetUiVersion() - 1; }   // its rows compared anew

void JoinWatch()
{
    const DWORD now = GetTickCount();
    if ((int)(now - g_joinNext) < 0) return;
    g_joinNext = now + 500;
    if (g_offPendingLevel == -2) g_offPendingLevel = PropOffset("Engine.GameEngine.GPendingLevel");
    if (g_offPendingLevel < 0) { g_joinWatchUntil = 0; return; }
    if (!g_gameEngine) {
        const uintptr_t cls = ClassNamed("GameEngine");
        char nm[64];
        for (uint32_t i = 0, n = ObjCount(); cls && i < n && !g_gameEngine; i++) {
            const uintptr_t x = ObjAt(i);
            if (x && IsA(x, cls) && ObjName(x, nm, sizeof nm) && strncmp(nm, "Default__", 9)) g_gameEngine = x;
        }
        if (!g_gameEngine) { g_joinNext = now + 5000; return; }
    }
    const uintptr_t pending = ReadU32(g_gameEngine + g_offPendingLevel);
    if (!pending) {
        if (g_pendSince) {   // answered: the map loads
            g_pendSince = 0;
            g_joinRowSet = false;
            if (!ServerBrowserIsDemoMode()) ServerBrowserSetOpen(false);
            ForceFindGameRedraw();
        }
        if (g_joinFailUntil && (int)(now - g_joinFailUntil) > 0) {
            g_joinFailUntil = 0;
            g_joinRowSet = false;
            ForceFindGameRedraw();
        }
        if (!g_joinFailUntil && (int)(now - g_joinWatchUntil) > 0) g_joinWatchUntil = 0;
        return;
    }
    g_joinWatchUntil = now + 60000;
    if (!g_pendSince) {
        g_pendSince = now;
        Log("netui: connecting (pending level %08X)", (unsigned)pending);
        ForceFindGameRedraw();
        return;
    }
    if (now - g_pendSince < kJoinWaitMs) return;
    Log("netui: no answer from the server in %u s - connection cancelled", (unsigned)(kJoinWaitMs / 1000));
    if (!EngineDebugConsoleCommand("cancel")) {
        Log("netui: cancel binding unavailable on frozen travel - recovering via UI_FrontEnd_m");
        GfxQueueClientTravel("UI_FrontEnd_m");
    }
    g_pendSince = 0;
    g_joinFailUntil = now + 20000;
    g_joinNext = now + 1000;
    NetJoinFailed();
}

// ---- Private Game: the game modes list + ours, the host settings' map row ----
int g_nativeModes = -1;      // the game's own GameModes rows (4: TDM DOM CTF HH)
struct ExtraMode {
    int modeIdx = -1;
    std::string tag;
    std::wstring nameRu;
    std::wstring nameEn;
    std::wstring rulesRu;
    std::wstring rulesEn;
};
std::vector<ExtraMode> g_extraModes;

void RebuildExtraModes()
{
    g_extraModes.clear();
    // Mode indices 0..5 are SV(Co-op), SV(Solo), TDM, DOM, CTF, HH (TDM..HH are the 4 native GameModes rows).
    // Indices >= 6 are DM, BRUT, plus any custom modes from BinariesVR\custom_modes.ini.
    for (int i = 6, n = NetUiModeCount(); i < n; ++i) {
        ExtraMode e;
        e.modeIdx = i;
        e.tag = NetModeTag(i);
        if (!_stricmp(e.tag.c_str(), "DM")) {
            e.nameRu = kTxtDmRu; e.nameEn = kTxtDmEn;
            e.rulesRu = kTxtDmRulesRu; e.rulesEn = kTxtDmRulesEn;
        } else if (!_stricmp(e.tag.c_str(), "BRUT")) {
            e.nameRu = kTxtBrutRu; e.nameEn = kTxtBrutEn;
            e.rulesRu = kTxtBrutRulesRu; e.rulesEn = kTxtBrutRulesEn;
        } else {
            e.nameRu = NetModeLabel(i, false);
            e.nameEn = NetModeLabel(i, true);
            e.rulesRu = NetModeRules(i, false);
            e.rulesEn = NetModeRules(i, true);
        }
        g_extraModes.push_back(std::move(e));
    }
}

const ExtraMode* ExtraByTag(const std::string& tag)
{
    if (g_extraModes.empty()) RebuildExtraModes();
    for (const ExtraMode& e : g_extraModes)
        if (!_stricmp(e.tag.c_str(), tag.c_str())) return &e;
    return nullptr;
}

// The host settings' rows of ours (listen modes): fields the data store doesn't have. The game's calls for them run
// on the map row's field (StrSwap) and their answers are ours; WriteValue on Create sets NetHostOptions.
enum HostOpt { kOptNone = -1, kOptMaxPlayers, kOptBossSelection, kOptAccess, kOptServer, kOptCount };
const char* const kOptFields[kOptCount] = { "VrMaxPlayers", "VrBossSelection", "VrAccess", "VrServerInfo" };
const wchar_t* OptHeader(HostOpt o)
{
    switch (o) {
    case kOptMaxPlayers:    return NuTr(kTxtOptMaxRu, kTxtOptMaxEn);
    case kOptBossSelection: return NuTr(kTxtOptBossSelRu, kTxtOptBossSelEn);
    case kOptAccess:        return NuTr(kTxtOptAccessRu, kTxtOptAccessEn);
    case kOptServer:        return NuTr(kTxtOptServerRu, kTxtOptServerEn);
    default:                return L"";
    }
}
const wchar_t* AccLabel(int i, bool en)
{
    static const wchar_t* const ru[3] = { kTxtAcc0Ru, kTxtAcc1Ru, kTxtAcc2Ru };
    static const wchar_t* const enL[3] = { kTxtAcc0En, kTxtAcc1En, kTxtAcc2En };
    const int k = std::max(0, std::min(i, 2));
    return (en ? enL : ru)[k];
}
const wchar_t* BossSelLabel(int i, bool en)
{
    return i ? (en ? kTxtBossSel1En : kTxtBossSel1Ru) : (en ? kTxtBossSel0En : kTxtBossSel0Ru);
}

HostOpt OptOf(const std::string& m)
{
    if (g_editMode < 0 || m.size() < 18 || _strnicmp(m.c_str(), "<TnGameSettings:", 16) || m.back() != '>') return kOptNone;
    const std::string f = m.substr(16, m.size() - 17);
    for (int i = 0; i < kOptCount; i++)
        if (!_stricmp(f.c_str(), kOptFields[i])) return (HostOpt)i;
    return kOptNone;
}

int OptCap() { return NetModeMaxPlayers(g_editMode); }
int OptCount(HostOpt o)
{
    if (o == kOptMaxPlayers) return std::max(1, OptCap() - 1);
    if (o == kOptBossSelection) return 2;
    if (o == kOptAccess) return 3;
    return 1;
}

std::wstring OptLabel(HostOpt o, int row)
{
    if (o == kOptMaxPlayers) return std::to_wstring(std::max(0, row) + 2);
    if (o == kOptBossSelection) return BossSelLabel(row, NetUiUseEnglish());
    if (o == kOptAccess) return AccLabel(row, NetUiUseEnglish());
    const NetHostInfo hi = NetGetHostInfo();
    wchar_t b[96];
    swprintf_s(b, NuTr(kTxtSrvPortsRu, kTxtSrvPortsEn), hi.gamePort, hi.queryPort);
    return b;
}

int OptCurrent(HostOpt o)
{
    const NetHostOptions ho = NetGetHostOptions();
    if (o == kOptMaxPlayers) return std::max(0, (ho.maxPlayers > 0 ? std::min(ho.maxPlayers, OptCap()) : OptCap()) - 2);
    if (o == kOptBossSelection) return ho.bossSelection ? 1 : 0;
    if (o == kOptAccess) return std::max(0, std::min(ho.access, 2));
    return 0;
}

enum Coll { kCollNone, kCollPlaylists, kCollGameModes, kCollMapPick, kCollHostOpt, kCollMaps };
Coll CollOf(const std::string& m)
{
    if (ContainsCI(m, "<TnMenuItems:") && ContainsCI(m, "Playlists>")) return kCollPlaylists;
    if (!_stricmp(m.c_str(), "<TnMenuItems:GameModes>")) return g_lobbyKind == 2 ? kCollNone : kCollGameModes;
    if (!_stricmp(m.c_str(), "<TnMenuItems:Maps>")) return kCollMaps;
    if (g_editMode >= 0 && !_stricmp(m.c_str(), "<TnGameSettings:MapSelectionMethod>")) return kCollMapPick;
    if (OptOf(m) != kOptNone) return kCollHostOpt;
    return kCollNone;
}

// the field parameter of an original call put on a field the data store has (the map row's), put back after; the
// string is the engine's (a script may reassign it): whatever the call leaves there is freed
struct StrSwap {
    uint8_t* at = nullptr;
    uint8_t saved[12] = {};
    StrSwap(void* parms, const Parm* sp, bool doIt) {
        if (!doIt || !sp || !parms) return;
        at = (uint8_t*)parms + sp->off;
        memcpy(saved, at, 12);
        memset(at, 0, 12);
        if (!WriteFStr(at, L"<TnGameSettings:MapSelectionMethod>")) { memcpy(at, saved, 12); at = nullptr; }
    }
    ~StrSwap() {
        if (!at) return;
        wchar_t* const p = *(wchar_t**)at;
        if (p && AppRealloc()) AppRealloc()(p, 0, 0);
        memcpy(at, saved, 12);
    }
};
const Parm* FieldParm(int fn) { return FnParm(fn, nullptr, "StrProperty"); }

// the settings' map row: "Russian (English)", or only the English name when that is too long for the value column
// (~19 characters: "Zazhiganie (Gladiator)" -> "Gladiator"); ASCII, so the setter below still matches it
std::wstring MapLabel(int mode, int i)
{
    const std::wstring l = NetMapLabel(mode, i, NetUiUseEnglish());
    const size_t par = l.rfind(L" (");
    if (l.size() <= 19 || par == std::wstring::npos || l.back() != L')') return l;
    return l.substr(par + 2, l.size() - par - 3);
}

int CurrentMap(int mode)
{
    NetUiState st = NetGetUiState();
    return st.selMode == mode ? st.selMap : 0;
}

// a row index parameter moved to a row the game has (0) for the original call, put back after
struct RowSwap {
    int* p = nullptr;
    int saved = 0;
    RowSwap(void* parms, const Parm* rp, bool doIt) {
        if (doIt && rp) { p = (int*)((uint8_t*)parms + rp->off); saved = *p; *p = 0; }
    }
    ~RowSwap() { if (p) *p = saved; }
};

bool OnRowCount(void* obj, void* func, void* parms, void* result)
{
    const std::string m = StrArg(kFnRowCount, parms);
    const Coll c = CollOf(m);
    const Parm* ret = FnRet(kFnRowCount);
    if (c == kCollNone || !ret) return false;
    {
        StrSwap sw(parms, FieldParm(kFnRowCount), c == kCollHostOpt);
        NetCallOrigProcessEvent(obj, func, parms, result);
    }
    NoteLobbyBinding(obj);
    int* n = (int*)((uint8_t*)parms + ret->off);
    if (c == kCollPlaylists) { BuildRows(); *n = (int)g_rows.size(); g_fgCounted = true; }
    else if (c == kCollGameModes) { NetRefreshCustomContent(); RebuildExtraModes(); g_nativeModes = *n; *n += (int)g_extraModes.size(); }
    else if (c == kCollMaps) { RebuildCustomMapRows(g_viewMode >= 0 ? g_viewMode : g_editMode); g_nativeMaps = *n; *n += (int)g_customMapRows.size(); }
    else if (c == kCollMapPick) *n = NetUiMapCount(g_editMode);
    else if (c == kCollHostOpt) *n = OptCount(OptOf(m));
    return true;
}

bool OnRowEnabled(void* obj, void* func, void* parms, void* result)
{
    const Coll c = CollOf(StrArg(kFnRowEnabled, parms));
    const Parm* ret = FnRet(kFnRowEnabled);
    const Parm* rp = FnParm(kFnRowEnabled, nullptr, "IntProperty");
    if (c == kCollNone || !ret || !rp) return false;
    const int row = *(int*)((uint8_t*)parms + rp->off);
    const bool ours = (c == kCollGameModes) ? (row >= g_nativeModes)
                    : (c == kCollMaps)      ? (g_nativeMaps >= 0 && row >= g_nativeMaps)
                    : true;
    {
        RowSwap sw(parms, rp, ours);
        StrSwap ss(parms, FieldParm(kFnRowEnabled), c == kCollHostOpt);
        NetCallOrigProcessEvent(obj, func, parms, result);
    }
    if (ours) SetBool((uint8_t*)parms, *ret, true);
    return true;
}

bool IsBossView() { return g_gameView && NetModeTag(g_viewMode) == "BRUT"; }

// Bruticus' game view: its map row keeps the <TnMenuItems:Maps> rows whose CompatibleGameTypes hold
// <CurrentGame:MapCompatibilityTag> ("BRUT" there, MapCompatTag): BRUT is added to our boss maps' (net.cpp kBossMaps).
// The row's map comes from a second read of its mapid column on a copy of the parameters.
bool OnBossMapTypes(void* obj, void* func, void* parms, void* result, const Parm* ret, const Parm* tp)
{
    NetCallOrigProcessEvent(obj, func, parms, result);
    static uint32_t s_idName = 0;
    uint32_t idx = 0;
    for (const char* n : { "mapid", "MapId", "MapID" })
        if (!s_idName && EngineNameIndex(n, &idx)) s_idName = idx << 14;
    if (!s_idName) return true;
    const bool str = !_stricmp(ret->cls, "StrProperty");
    const int retSize = str ? 12 : 24;   // an FString, or a GFxMoviePlayer.ASValue (S at +12)
    std::vector<uint8_t> tmp((size_t)std::max(ParmsSize((uintptr_t)func), ret->off + retSize) + 16, 0);
    memcpy(tmp.data(), parms, (size_t)ParmsSize((uintptr_t)func));
    memset(tmp.data() + ret->off, 0, (size_t)retSize);   // its own return string (parms' stays as it is)
    memcpy(tmp.data() + tp->off, &s_idName, 4);
    NetCallOrigProcessEvent(obj, func, tmp.data(), nullptr);
    const int id = _wtoi(ArgStrW(tmp.data(), ret).c_str());
    wchar_t* const own = *(wchar_t**)(tmp.data() + ret->off + (str ? 0 : 12));
    if (own && AppRealloc()) AppRealloc()(own, 0, 0);
    const std::string pkg = id > 0 ? NativeMapPkg(id) : std::string();
    for (int i = 0, n = pkg.empty() ? 0 : NetUiMapCount(g_viewMode); i < n; i++)
        if (!_stricmp(NetMapPackage(g_viewMode, i).c_str(), pkg.c_str())) {
            SetRetStr(parms, ret, ArgStrW(parms, ret) + L",BRUT");
            break;
        }
    return true;
}

bool OnReadColl(void* obj, void* func, void* parms, void* result)
{
    const std::string m = StrArg(kFnReadColl, parms);
    const Coll c = CollOf(m);
    const Parm* ret = FnRet(kFnReadColl);
    const Parm* rp = FnParm(kFnReadColl, "RowIndex");
    const Parm* tp = FnParm(kFnReadColl, "columnTag");
    const int row = rp ? *(int*)((uint8_t*)parms + rp->off) : -1;
    const bool isCustomMapRow = (c == kCollMaps && g_nativeMaps >= 0 && row >= g_nativeMaps);
    if (ret && tp && IsBossView() && !isCustomMapRow && !_stricmp(m.c_str(), "<TnMenuItems:Maps>")) {
        char t[64] = "";
        FNameStr(*(uint32_t*)((uint8_t*)parms + tp->off), t, sizeof t);
        return !_stricmp(t, "CompatibleGameTypes") && OnBossMapTypes(obj, func, parms, result, ret, tp);
    }
    if (c == kCollNone || !ret || !rp || !tp) return false;
    char tag[64] = "";
    FNameStr(*(uint32_t*)((uint8_t*)parms + tp->off), tag, sizeof tag);
    const bool ours = (c == kCollGameModes) ? (row >= g_nativeModes)
                    : (c == kCollMaps)      ? isCustomMapRow
                    : true;
    {
        RowSwap sw(parms, rp, ours);
        StrSwap ss(parms, FieldParm(kFnReadColl), c == kCollHostOpt);
        NetCallOrigProcessEvent(obj, func, parms, result);
    }
    if (!ours) return true;
    auto set = [&](const std::wstring& t) { SetRetStr(parms, ret, t); };
    if (c == kCollHostOpt) {
        const HostOpt o = OptOf(m);
        if (row >= 0 && row < OptCount(o)) set(OptLabel(o, row));
        return true;
    }
    static std::string s_unknown;
    if (c == kCollPlaylists) {
        if (row < 0 || row >= (int)g_rows.size()) return true;
        const Row& r = g_rows[row];
        if (!_stricmp(tag, "DisplayName") || !_stricmp(tag, "FriendlyName")) set(r.text);
        else if (!_stricmp(tag, "PlaylistId")) set(std::to_wstring(kRowIdBase + row));
        else if (!_stricmp(tag, "OnlinePlayers")) set(r.kind == kRowServer ? std::to_wstring(r.players) : L"");
        else if (!_stricmp(tag, "GameModeTag")) set(W(r.modeTag));
        else if (!_stricmp(tag, "VisibleInMenu")) set(L"1");
        else if (s_unknown.find(std::string(tag) + ";") == std::string::npos) {
            s_unknown += std::string(tag) + ";";
            Log("netui: Find Game reads column '%s' (left the game's row 0 value)", tag);
        }
    } else if (c == kCollGameModes) {
        const int e = row - g_nativeModes;
        if (e < 0 || e >= (int)g_extraModes.size()) return true;
        const ExtraMode& em = g_extraModes[e];
        if (!_stricmp(tag, "FriendlyName") || !_stricmp(tag, "DisplayName")) set(NuTr(em.nameRu.c_str(), em.nameEn.c_str()));
        else if (!_stricmp(tag, "SettingsConfigName") || !_stricmp(tag, "GameModeTag")) set(W(em.tag));
        else if (!_stricmp(tag, "Description")) set(NuTr(em.rulesRu.c_str(), em.rulesEn.c_str()));
        else if (s_unknown.find(std::string("gm.") + tag + ";") == std::string::npos) {
            s_unknown += std::string("gm.") + tag + ";";
            Log("netui: game modes list reads column '%s' (left the game's row 0 value)", tag);
        }
    } else if (c == kCollMaps) {
        const int cm = row - g_nativeMaps;
        if (cm < 0 || cm >= (int)g_customMapRows.size()) return true;
        const CustomMapRow& r = g_customMapRows[cm];
        if (!_stricmp(tag, "mapid") || !_stricmp(tag, "MapId") || !_stricmp(tag, "MapID")) set(std::to_wstring(r.id));
        else if (!_stricmp(tag, "FriendlyName") || !_stricmp(tag, "DisplayName") || !_stricmp(tag, "MapName")) set(r.label);
        else if (!_stricmp(tag, "MapFilename")) set(W(r.pkg));
        else if (!_stricmp(tag, "CompatibleGameTypes")) set(W(MapCompatTag(g_viewMode >= 0 ? g_viewMode : g_editMode)));
    } else if (c == kCollMapPick) {
        if (row >= 0 && row < NetUiMapCount(g_editMode)) set(MapLabel(g_editMode, row));
    }
    return true;
}

bool OnReadValue(void* obj, void* func, void* parms, void* result)
{
    const std::string m = StrArg(kFnReadValue, parms);
    const Parm* ret = FnRet(kFnReadValue);
    if (ret && g_lobbyKind == 2 && g_watchUntil && !_stricmp(m.c_str(), "<CurrentGame:GameTeamStatus>")) {
        // our Escalation lobby (should SetPartyLobbyType's value not have lasted the travel)
        NetCallOrigProcessEvent(obj, func, parms, result);
        const std::wstring was = ArgStrW(parms, ret);
        if (was != L"GTS_SingleTeamGame") {
            Log("netui: GameTeamStatus \"%s\" -> GTS_SingleTeamGame (Escalation lobby)", U8(was).c_str());
            SetRetStr(parms, ret, L"GTS_SingleTeamGame");
        }
        return true;
    }
    if (ret && g_lobbyGame && g_lobbyKind == 1 && NetTeamPref() >= 0 && !_stricmp(m.c_str(), "<PlayerOwner:TeamID>")) {
        // the team picked with "Switch team" (the lobby PRI's own: 255, none)
        NetCallOrigProcessEvent(obj, func, parms, result);
        SetRetStr(parms, ret, std::to_wstring(NetTeamPref()));
        return true;
    }
    const bool modeName = !_stricmp(m.c_str(), "<CurrentGame:GameModeFriendlyName>");
    if (ret && g_gameView && (modeName || !_stricmp(m.c_str(), "<CurrentGame:GameModeTag>"))) {
        // the game view's title and mode icon: the mode we'll host (the lobby GRI's are the lobby map's own)
        NetCallOrigProcessEvent(obj, func, parms, result);
        std::string tag = NetModeTag(g_viewMode);
        if (tag == "BRUT") tag = "TDM";   // the movie has no icon of its own for Bruticus
        SetRetStr(parms, ret, modeName ? NetModeLabel(g_viewMode, NetUiUseEnglish()) : W(tag));
        return true;
    }
    const bool mapMethod = !_stricmp(m.c_str(), "<CurrentGame:MapSelectionMethod>");
    if (ret && g_gameView && (mapMethod || !_stricmp(m.c_str(), "<CurrentGame:MapCompatibilityTag>"))) {
        // the game view's map row: the host picks (method 1), from the maps of our mode (the lobby map's own: none)
        NetCallOrigProcessEvent(obj, func, parms, result);
        const std::wstring v = mapMethod ? L"1" : W(MapCompatTag(g_viewMode));
        const std::wstring was = ArgStrW(parms, ret);
        static int s_logged = 0;
        if (was != v && s_logged < 8) {
            s_logged++;
            Log("netui: %s \"%s\" -> \"%s\" (game lobby)", m.c_str(), U8(was).c_str(), U8(v).c_str());
        }
        SetRetStr(parms, ret, v);
        return true;
    }
    const bool rules = !_stricmp(m.c_str(), "<CurrentGame:GameModeFriendlyRules>");
    if (ret && rules && g_descRow >= 0) {
        // the playlists menu's selectionUpdated: EditPlaylist(the row's id), then this as the row's description
        const int row = g_descRow;
        g_descRow = -1;
        NetCallOrigProcessEvent(obj, func, parms, result);
        if (row < (int)g_rows.size()) SetRetStr(parms, ret, g_rows[row].desc);
        return true;
    }
    if (!ret || g_editMode < 0) return false;
    const HostOpt opt = OptOf(m);
    if (opt != kOptNone) {
        {
            StrSwap ss(parms, FieldParm(kFnReadValue), true);
            NetCallOrigProcessEvent(obj, func, parms, result);
        }
        SetRetStr(parms, ret, OptLabel(opt, OptCurrent(opt)));
        return true;
    }
    const bool mapPick = !_stricmp(m.c_str(), "<TnGameSettings:MapSelectionMethod>");
    if (!mapPick && !rules) return false;
    NetCallOrigProcessEvent(obj, func, parms, result);
    auto set = [&](const std::wstring& t) { SetRetStr(parms, ret, t); };
    if (mapPick) set(MapLabel(g_editMode, CurrentMap(g_editMode)));
    else {
        if (g_extraModes.empty()) RebuildExtraModes();
        for (const ExtraMode& e : g_extraModes)
            if (NetUiModeByTag(e.tag.c_str()) == g_editMode) set(NuTr(e.rulesRu.c_str(), e.rulesEn.c_str()));
    }
    return true;
}

bool OnWriteValue(void* obj, void* func, void* parms, void* result)
{
    const std::string m = StrArg(kFnWriteValue, parms);
    if (g_editMode < 0) return false;
    const Parm* ap = FnParm(kFnWriteValue, "Arg");
    if (!ap) return false;
    const std::wstring raw = ArgStrW(parms, ap), val = UnAnsi(raw);
    const HostOpt opt = OptOf(m);
    if (opt != kOptNone) {
        // ours (Create): the values the next NetUiHost uses; the data store never sees these fields
        NetHostOptions ho = NetGetHostOptions();
        if (opt == kOptMaxPlayers) {
            const int v = _wtoi(raw.c_str());   // "2".."12": ASCII
            if (v >= 2) ho.maxPlayers = std::min(v, OptCap());
        } else if (opt == kOptBossSelection) {
            int k = -1;
            for (int i = 0; i < 2 && k < 0; i++)
                for (int l = 0; l < 2 && k < 0; l++) {
                    const wchar_t* lbl = BossSelLabel(i, l != 0);
                    if (val == lbl || raw == lbl) k = i;
                }
            if (k < 0) {
                k = (raw.find(L"Rotation") != std::wstring::npos || raw.find(L"\u0420\u043E\u0442\u0430\u0446") != std::wstring::npos) ? 1 : 0;
            }
            ho.bossSelection = k;
        } else if (opt == kOptAccess) {
            int k = -1;
            for (int i = 0; i < 3 && k < 0; i++)
                for (int l = 0; l < 2 && k < 0; l++) {
                    const wchar_t* lbl = AccLabel(i, l != 0);
                    if (val == lbl || raw == lbl) k = i;
                }
            if (k < 0)   // garbled: by the ASCII part
                k = raw.find(L"Steam, LAN") != std::wstring::npos ? 0 : raw.find(L"LAN") != std::wstring::npos ? 1
                  : raw.find(L"IP") != std::wstring::npos ? 2 : -1;
            if (k >= 0) ho.access = k;
        } else {
            return true;   // the server row: nothing to set
        }
        NetSetHostOptions(ho);
        Log("netui: host settings: %s \"%s\" -> max players %d, access %d", kOptFields[opt], U8(val).c_str(), ho.maxPlayers, ho.access);
        return true;
    }
    const bool timeLimit = !_stricmp(m.c_str(), "<TnGameSettings:TimeLimit>");
    if (timeLimit || !_stricmp(m.c_str(), "<TnGameSettings:PointsToWin>")) {
        // the game's own rows: their number goes into our host URL too (?TimeLimit= / ?PointsToWin=); the game keeps it
        NetHostOptions ho = NetGetHostOptions();
        const wchar_t* wp = val.c_str();
        while (*wp && (*wp < L'0' || *wp > L'9')) ++wp;
        const int v = *wp ? std::max(0, _wtoi(wp)) : 0;
        (timeLimit ? ho.timeLimit : ho.pointsToWin) = v;
        NetSetHostOptions(ho);
        Log("netui: host settings: %s \"%s\" -> %d", timeLimit ? "TimeLimit" : "PointsToWin", U8(val).c_str(), v);
        return false;
    }
    if (_stricmp(m.c_str(), "<TnGameSettings:MapSelectionMethod>")) return false;
    for (int i = 0, n = NetUiMapCount(g_editMode); i < n; i++) {
        const std::wstring l = MapLabel(g_editMode, i);
        const size_t par = l.rfind(L'(');   // "... (Tempest)": the ASCII part survives any code page
        const bool tail = par != std::wstring::npos && raw.size() >= l.size() - par &&
                          !raw.compare(raw.size() - (l.size() - par), l.size() - par, l, par, std::wstring::npos);
        if (l == val || l == raw || tail) {
            NetUiSelect(g_editMode, i);
            Log("netui: host map %d %s", i, U8(l).c_str());
            return true;   // the game's own MapSelectionMethod stays as it was
        }
    }
    Log("netui: host map \"%s\" not one of ours", U8(val).c_str());
    return true;
}

bool OnColHeader(void* obj, void* func, void* parms, void* result)
{
    const std::string m = StrArg(kFnColHeader, parms);
    const Coll c = CollOf(m);
    if (c != kCollMapPick && c != kCollHostOpt) return false;
    const Parm* ret = FnRet(kFnColHeader);
    if (!ret) return false;
    {
        StrSwap ss(parms, FieldParm(kFnColHeader), c == kCollHostOpt);
        NetCallOrigProcessEvent(obj, func, parms, result);
    }
    SetRetStr(parms, ret, c == kCollHostOpt ? OptHeader(OptOf(m)) : NuTr(kTxtMapRu, kTxtMapEn));
    return true;
}

// a column tag of our host rows: the map row's (ReadCollectionValue gets it back, ours ignore it)
bool OnColTag(void* obj, void* func, void* parms, void* result)
{
    if (CollOf(StrArg(kFnColTag, parms)) != kCollHostOpt) return false;
    StrSwap ss(parms, FieldParm(kFnColTag), true);
    NetCallOrigProcessEvent(obj, func, parms, result);
    return true;
}

bool OnEditGameMode(void* obj, void* func, void* parms, void* result)
{
    const Parm* sp = FnParm(kFnEditGameMode, nullptr, "StrProperty");
    if (!sp) return false;
    const std::string tag = ReadFStr((const uint8_t*)parms + sp->off);
    g_editMode = NetUiModeByTag(tag.c_str());
    {
        // a new mode's settings: its own player limit, time and points (the access choice stays)
        NetHostOptions ho = NetGetHostOptions();
        ho.maxPlayers = ho.timeLimit = ho.pointsToWin = 0;
        NetSetHostOptions(ho);
    }
    if (!ExtraByTag(tag)) return false;   // the game's own modes: their own settings
    // ours: the game edits Team Deathmatch's settings (time limit, points) underneath
    static const wchar_t kTdm[] = L"TDM";
    uint32_t saved[3], tdm[3] = { (uint32_t)(uintptr_t)kTdm, 4, 4 };
    uint8_t* at = (uint8_t*)parms + sp->off;
    memcpy(saved, at, 12);
    memcpy(at, tdm, 12);
    NetCallOrigProcessEvent(obj, func, parms, result);
    memcpy(at, saved, 12);
    return true;
}

// "nui swfdump <name|*> [dir]": a loaded SwfMovie's bytes (GFxRawData.RawData TArray at +0x28) to <dir>\<name>.gfx
void SwfDump(const std::string& filter, const std::string& dir)
{
    const uintptr_t cls = ClassNamed("SwfMovie");
    if (!cls) { Log("netui: no SwfMovie class"); return; }
    CreateDirectoryA(dir.c_str(), nullptr);
    int n = 0;
    for (uint32_t i = 0, cnt = ObjCount(); i < cnt; i++) {
        const uintptr_t x = ObjAt(i);
        if (!x || ObjClass(x) != cls) continue;
        char nm[96] = "";
        if (!ObjName(x, nm, sizeof nm) || !strncmp(nm, "Default__", 9)) continue;
        if (filter != "*" && _stricmp(nm, filter.c_str())) continue;
        const uintptr_t data = ReadU32(x + 0x28);
        const uint32_t num = ReadU32(x + 0x2C);
        if (!data || !num || num > 64u * 1024 * 1024) { Log("netui: swf %s: no data", nm); continue; }
        std::vector<uint8_t> b(num);
        if (!ReadMem(data, b.data(), num)) { Log("netui: swf %s: unreadable", nm); continue; }
        const std::string path = dir + "\\" + nm + ".gfx";
        FILE* f = nullptr;
        if (fopen_s(&f, path.c_str(), "wb") || !f) { Log("netui: swf %s: can't write %s", nm, path.c_str()); continue; }
        fwrite(b.data(), 1, b.size(), f);
        fclose(f);
        Log("netui: swf %s %u bytes (%.3s) -> %s", nm, num, (const char*)b.data(), path.c_str());
        n++;
    }
    Log("netui: %d movies dumped", n);
}

// ---- the pause menu's server control (ESC in a match on a server) ----
// PauseMenu_GFX's openRootMenu reads its title (<Strings:UIText.Pause.Paused>), then attaches the root menu with the
// anchor's MultiplayerMenuProvider / CampaignMenuProvider (arrays its frame script built once). Inside that ReadValue
// one item more goes in before the last one (Quit): "Server control" (the host) / "Server" (a client), a submenu of the
// menu's own kind: an item with a subMenuProvider (initMenu wires its click to the anchor's openSubMenu, which opens it
// with openAsChild as the anchor's child; nested ones the same way). Action items are the menu's debugConsoleCommand
// items (callback + debugCommand "vrsrv ..." + closeMenu): HmExternalInterface.Debug.ConsoleCommand reaches
// TnDebugActionScriptBinding.ConsoleCommand, answered here and run by the pump. Items with neither are info rows.
// The items are Arrays (<provider>.slice(0, 0)) with named members: attachMovie copies them onto the buttons.
const char* const kPauseAnchors[2] = { "_root.shellAnchor_mc.shell_mc.menuAnchor_mc",
                                       "_level0.shellAnchor_mc.shell_mc.menuAnchor_mc" };
const char* const kPauseProviders[2] = { "MultiplayerMenuProvider", "CampaignMenuProvider" };
const char* const kPauseTitle = "<Strings:UIText.Pause.Paused>";

std::vector<std::string> g_srvQueue;              // "vrsrv" commands (under g_qMu), run by the pump
volatile bool g_srvPending = false;
// the host's bans (this game session) by player name: TFOC's script has no PreLogin and Steam joins all come from the
// bridge's 127.0.0.1, so a banned name is kicked again as soon as it's in (the server watch, once a second)
std::vector<std::wstring> g_bannedNames;
DWORD g_srvNext = 0;                              // the server watch's next run (once a second)
uintptr_t g_kickedFn = 0, g_kickedPc = 0;         // a client: its PlayerController's ClientWasKicked
std::vector<std::pair<uintptr_t, DWORD>> g_kickedCtrls;   // the host's kicked controllers {controller, when}
volatile DWORD g_leaveAt = 0;                     // kicked: back to the front end at this time
int g_pmSeq = 0;                                  // <anchor>.vrsrv_<n>: the items of one build
bool g_pmInserted = false;                        // an item of ours went into the providers once
uintptr_t g_pausePlayer = 0, g_pausePlayerCls = 0;

DWORD g_srvPendingAt = 0;

void SrvQueue(const std::string& cmd)
{
    {
        std::lock_guard<std::mutex> lk(g_qMu);
        g_srvQueue.push_back(cmd);
    }
    if (!g_srvPending) g_srvPendingAt = GetTickCount();
    g_srvPending = true;
}

struct SrvOffs {
    int wi = -1, game = -1, gri = -1, priArr = -1, name = -1, id = -1, bot = -1, ctrlList = -1, nextCtrl = -1, ctrlPri = -1, player = -1,
        pawn = -1, ac = -1, gameMax = -1, griMax = -1, gameClass = -1;
    uint32_t botMask = 0;
};
const SrvOffs& Offs()
{
    static SrvOffs o;
    static bool done = false;
    if (!done) {
        done = true;
        o.wi = PropOffset("Engine.Actor.WorldInfo");
        o.game = PropOffset("Engine.WorldInfo.Game");
        o.gri = PropOffset("Engine.WorldInfo.GRI");
        o.priArr = PropOffset("Engine.GameReplicationInfo.PRIArray");
        o.name = PropOffset("Engine.PlayerReplicationInfo.PlayerName");
        o.id = PropOffset("Engine.PlayerReplicationInfo.PlayerID");
        o.bot = PropOffset("Engine.PlayerReplicationInfo.bBot", &o.botMask);
        o.ctrlList = PropOffset("Engine.WorldInfo.ControllerList");   // (TFOC's Actor has no Owner property)
        o.nextCtrl = PropOffset("Engine.Controller.NextController");
        o.ctrlPri = PropOffset("Engine.Controller.PlayerReplicationInfo");
        o.player = PropOffset("Engine.PlayerController.Player");
        o.pawn = PropOffset("Engine.Controller.Pawn");
        o.ac = PropOffset("Engine.GameInfo.AccessControl");
        o.gameMax = PropOffset("Engine.GameInfo.MaxPlayers");
        o.griMax = PropOffset("Engine.GameReplicationInfo.MaxPlayers");
        o.gameClass = PropOffset("Engine.GameReplicationInfo.GameClass");
        Log("netui: srv offsets: wi %d game %d gri %d pri array %d name %d id %d bot %d controllers %d/%d ac %d max %d/%d "
            "class %d", o.wi, o.game, o.gri, o.priArr, o.name, o.id, o.bot, o.ctrlList, o.nextCtrl, o.ac, o.gameMax, o.griMax,
            o.gameClass);
    }
    return o;
}

uintptr_t Live(uintptr_t v) { return v && IsLiveObject(v) ? v : 0; }
uintptr_t At(uintptr_t o, int off) { return o && off >= 0 ? Live(ReadU32(o + off)) : 0; }

int NetModeOf(uintptr_t pc)
{
    const int mode = Live(pc) ? EngineWorldNetMode(pc) : 0;
    return mode == 2 && !NetIsHostingServer() ? 0 : mode;
}

struct SrvPlayer {
    int id = 0;
    std::wstring name;
    bool bot = false, self = false, remote = false, host = false;
    uintptr_t pri = 0, ctrl = 0;
};

// the match's players (the GRI's PRIArray); ctrl / remote only on the server
std::vector<SrvPlayer> SrvPlayers(uintptr_t pc, int nm)
{
    std::vector<SrvPlayer> v;
    const SrvOffs& o = Offs();
    const uintptr_t gri = At(At(pc, o.wi), o.gri);
    struct { uint32_t data, num, max; } a = {};
    if (!gri || o.priArr < 0 || !ReadMem(gri + o.priArr, &a, sizeof a) || a.data < 0x10000 || a.num > 32) return v;
    static uintptr_t pcCls = 0, ncCls = 0;
    if (!pcCls) pcCls = ClassNamed("Engine.PlayerController");
    if (!ncCls) ncCls = ClassNamed("Engine.NetConnection");
    const uintptr_t selfPri = At(pc, o.ctrlPri);
    // the controllers (the server's; a client has its own only): WorldInfo.ControllerList -> NextController
    std::vector<std::pair<uintptr_t, uintptr_t>> ctrls;   // {pri, controller}
    for (uintptr_t c = At(At(pc, o.wi), o.ctrlList); c && o.nextCtrl >= 0 && ctrls.size() < 64; c = At(c, o.nextCtrl))
        ctrls.push_back({ At(c, o.ctrlPri), c });
    for (uint32_t i = 0; i < a.num; i++) {
        const uintptr_t pri = Live(ReadU32(a.data + i * 4));
        if (!pri) continue;
        SrvPlayer p;
        p.pri = pri;
        if (o.name >= 0) p.name = ReadFStrW((const uint8_t*)(pri + o.name));
        if (o.id >= 0) p.id = (int)ReadU32(pri + o.id);
        p.bot = o.bot >= 0 && (ReadU32(pri + o.bot) & (o.botMask ? o.botMask : 1u));
        p.self = pri == selfPri;
        for (const auto& c : ctrls)
            if (c.first == pri) p.ctrl = c.second;
        const uintptr_t conn = p.ctrl && pcCls && IsA(p.ctrl, pcCls) ? At(p.ctrl, o.player) : 0;
        p.remote = conn && ncCls && IsA(conn, ncCls);
        v.push_back(p);
    }
    // the host: this game when it hosts, else the first human who joined (the lowest PlayerID)
    int best = -1;
    for (int i = 0; i < (int)v.size(); i++) {
        if (nm == 2) v[i].host = v[i].self;
        else if (!v[i].bot && (best < 0 || v[i].id < v[best].id)) best = i;
    }
    if (nm != 2 && best >= 0) v[best].host = true;
    return v;
}

int Humans(const std::vector<SrvPlayer>& pl)
{
    int n = 0;
    for (const SrvPlayer& p : pl) n += p.bot ? 0 : 1;
    return n;
}

std::wstring Fmt(const wchar_t* f, int a, int b = 0)
{
    wchar_t w[256] = L"";
    swprintf_s(w, f, a, b);
    return w;
}

// a script function without parameters called (zeroed parms); false: the object has none of that name
bool CallNoArgs(uintptr_t obj, const char* fn)
{
    const uintptr_t f = Live(obj) ? FuncOnClass(ObjClass(obj), fn) : 0;
    if (!f) return false;
    std::vector<uint8_t> buf((size_t)std::max(ParmsSize(f), 8) + 16, 0);
    NetCallOrigProcessEvent((void*)obj, (void*)f, buf.data(), nullptr);
    return true;
}

// a player off the server, as UE3's AccessControl.KickPlayer (TFOC's script has no KickPlayer / Destroy): its pawn's
// Suicide, ClientWasKicked (a client function: sent to it; our client leaves on it), then its controller destroyed
bool SrvKick(const SrvPlayer& p)
{
    const SrvOffs& o = Offs();
    const uintptr_t c = Live(p.ctrl);
    static const int lifeSpan = PropOffset("Engine.Actor.LifeSpan");
    if (!c || lifeSpan < 0) {
        Log("netui: srv: kick %s (id %d): no controller (%08X) / LifeSpan (%d)", U8(p.name).c_str(), p.id, (unsigned)p.ctrl,
            lifeSpan);
        return false;
    }
    const uintptr_t pawn = At(c, o.pawn);
    const bool suicide = pawn && CallNoArgs(pawn, "Suicide");
    const bool told = p.remote && CallNoArgs(c, "ClientWasKicked");
    // Actor.LifeSpanExpired is Destroy(): for a remote player the engine closes its connection's control channel;
    // the LifeSpan as well, should the controller outlive that call
    const bool expired = CallNoArgs(c, "LifeSpanExpired");
    if (Live(c)) *(float*)(c + lifeSpan) = 0.001f;
    g_kickedCtrls.push_back({ c, GetTickCount() });
    Log("netui: srv: kick %s (id %d): pawn %08X suicide %d, ClientWasKicked %d, controller %08X LifeSpanExpired %d (%s)",
        U8(p.name).c_str(), p.id, (unsigned)pawn, suicide, told, (unsigned)c, expired, Live(c) ? "object live" : "object gone");
    return true;
}

// the pause menu's movie player (PauseMenu_GFX) from its binding (up the outer chain), its GFxMovieView
bool IsMovieNamed(uintptr_t m, const char* movie)
{
    char n[64];
    if (!m || !IsLiveObject(m)) return false;
    const uintptr_t info = ReadU32(m + 0x90);   // GFxMoviePlayer.MovieInfo (the SwfMovie)
    return info && IsLiveObject(info) && ObjName(info, n, sizeof n) && !_stricmp(n, movie);
}

void* PauseMovieView(uintptr_t m)
{
    if (!IsMovieNamed(m, "PauseMenu_GFX")) return nullptr;
    const uintptr_t mv = ReadU32(m + 0x30);   // pMovie (FGFxMovie) -> +0x34 the GFxMovieView
    return mv ? (void*)(uintptr_t)ReadU32(mv + 0x34) : nullptr;
}

void* PauseView(void* binding)
{
    uintptr_t m = 0;
    void* view = nullptr;
    if (g_pausePlayer && IsLiveObject(g_pausePlayer) && ObjClass(g_pausePlayer) == g_pausePlayerCls) {
        view = PauseMovieView(g_pausePlayer);
        if (view) m = g_pausePlayer;
    }
    if (!view) {
        uintptr_t o = ObjOuter((uintptr_t)binding);
        for (int up = 0; o && up < 4; up++, o = ObjOuter(o)) {
            view = PauseMovieView(o);
            if (view) { m = o; break; }
        }
    }
    if (!view) {   // reverse scan prefers the newest open PauseMenu_GFX instance
        const uintptr_t mpCls = ClassNamed("GFxUI.GFxMoviePlayer");
        const uint32_t n = mpCls ? ObjCount() : 0;
        for (uint32_t i = n; i-- > 0 && !view; ) {
            const uintptr_t x = ObjAt(i);
            if (x && IsA(x, mpCls)) {
                view = PauseMovieView(x);
                if (view) m = x;
            }
        }
    }
    if (!m || !view) return nullptr;
    if (m != g_pausePlayer) {
        g_pausePlayer = m;
        g_pausePlayerCls = ObjClass(m);
        Log("netui: pause menu movie player %08X", (unsigned)m);
    }
    UINoteMoviePlayer(m);
    return view;
}

GfxVal GNum(double n)
{
    GfxVal v = {};
    v.type = 3;
    v.n = n;
    return v;
}

// a new empty Array (<proto>.slice(0, 0)) kept at <A>.vrsrv_<n>: its path ("" failed)
std::string PmNew(void* view, const std::string& A, const std::string& proto)
{
    const GfxVal args[2] = { GNum(0), GNum(0) };
    GfxVal r = {};
    std::string out;
    if (GfxInvoke(view, (proto + ".slice").c_str(), &r, args, 2) && (r.type & 0xF) == 7) {
        out = A + ".vrsrv_" + std::to_string(++g_pmSeq);
        if (!GfxSet(view, out.c_str(), &r)) out.clear();
    }
    GfxFree(&r);
    return out;
}

bool PmPush(void* view, const std::string& arr, const std::string& item)
{
    GfxVal it = {}, r = {};
    const bool ok = GfxGet(view, item.c_str(), &it) && (it.type & 0xF) == 7 && GfxInvoke(view, (arr + ".push").c_str(), &r, &it, 1);
    GfxFree(&r);
    GfxFree(&it);
    return ok;
}

// an info row (no cmd) or an action: "vrsrv <cmd>", the pause menu closed after it (the next ESC shows the new state)
void PmItem(void* view, const std::string& A, const std::string& arr, const std::wstring& label, const std::string& cmd = {})
{
    const std::string it = PmNew(view, A, arr);
    if (it.empty()) return;
    GfxSetStr(view, (it + ".label").c_str(), U8(label).c_str());
    if (!cmd.empty()) {
        GfxSetStr(view, (it + ".callback").c_str(), "debugConsoleCommand");
        GfxSetStr(view, (it + ".debugCommand").c_str(), ("vrsrv " + cmd).c_str());
        GfxSetBool(view, (it + ".closeMenu").c_str(), true);
    }
    PmPush(view, arr, it);
}

// an item opening a submenu, pushed into arr (or alone: arr ""): the submenu's array ("" failed)
std::string PmSub(void* view, const std::string& A, const std::string& arr, const std::wstring& label, std::string* itemOut = nullptr)
{
    const std::string proto = arr.empty() ? A + "." + kPauseProviders[0] : arr;
    const std::string it = PmNew(view, A, proto);
    const std::string sub = it.empty() ? std::string() : PmNew(view, A, proto);
    if (sub.empty()) return {};
    GfxSetStr(view, (it + ".label").c_str(), U8(label).c_str());
    GfxVal s = {};
    if (GfxGet(view, sub.c_str(), &s)) GfxSet(view, (it + ".subMenuProvider").c_str(), &s);
    GfxFree(&s);
    if (!arr.empty()) PmPush(view, arr, it);
    if (itemOut) *itemOut = it;
    return sub;
}

std::wstring Mark(bool cur, const std::wstring& s) { return (cur ? L"* " : L"") + s; }

void PmPlayerList(void* view, const std::string& A, const std::string& m, const std::vector<SrvPlayer>& pl)
{
    const std::string s = PmSub(view, A, m, NuTr(kTxtPmListRu, kTxtPmListEn));
    for (const SrvPlayer& p : pl)
        PmItem(view, A, s, (p.name.empty() ? std::wstring(L"?") : p.name) +
                               (p.self ? NuTr(kTxtPmYouRu, kTxtPmYouEn) : L"") +
                               (p.host ? NuTr(kTxtPmHostTagRu, kTxtPmHostTagEn) : L"") +
                               (p.bot ? NuTr(kTxtPmBotsRu, kTxtPmBotsEn) : L""));
    if (pl.empty()) PmItem(view, A, s, NuTr(kTxtPmNobodyRu, kTxtPmNobodyEn));
}

std::string PmVoiceMenu(void* view, const std::string& A, const std::string& parentArr);

// the host's "Server control": the server, its players (kick / ban), its settings, invite, stop
std::string PmHostMenu(void* view, const std::string& A, uintptr_t pc)
{
    const bool en = NetUiUseEnglish();
    const NetHostInfo hi = NetGetHostInfo();
    const int mode = NetUiModeByTag(hi.modeTag.c_str());
    int map = -1;
    for (int i = 0; mode >= 0 && i < NetUiMapCount(mode); i++)
        if (NetMapPackage(mode, i) == hi.mapPkg) map = i;
    const std::vector<SrvPlayer> pl = SrvPlayers(pc, 2);
    const int humans = Humans(pl);
    std::string root;
    const std::string m = PmSub(view, A, "", NuTr(kTxtPmServerRu, kTxtPmServerEn), &root);
    if (m.empty()) return {};
    const std::wstring migNote = NetMigrNote(en);   // "the host left: you host the server now"
    if (!migNote.empty()) PmItem(view, A, m, migNote);
    PmItem(view, A, m, Dash(NetFormatServerModeMap(hi.modeTag, hi.mapPkg, "", en)));
    PmItem(view, A, m, Fmt(NuTr(kTxtPmPlayersRu, kTxtPmPlayersEn), humans, std::max(hi.maxPlayers, humans)));
    PmItem(view, A, m, NuTr(kTxtPmAdminRu, kTxtPmAdminEn));
    PmPlayerList(view, A, m, pl);
    for (int ban = 0; ban < 2; ban++) {
        const std::string s = PmSub(view, A, m, ban ? NuTr(kTxtPmBanRu, kTxtPmBanEn) : NuTr(kTxtPmKickRu, kTxtPmKickEn));
        int n = 0;
        for (const SrvPlayer& p : pl) {
            if (!p.remote || p.bot) continue;
            PmItem(view, A, s, p.name.empty() ? std::wstring(L"?") : p.name, (ban ? "ban " : "kick ") + std::to_string(p.id));
            n++;
        }
        if (!n) PmItem(view, A, s, NuTr(kTxtPmNobodyRu, kTxtPmNobodyEn));
    }
    const int bans = (int)g_bannedNames.size();
    if (bans) PmItem(view, A, m, Fmt(NuTr(kTxtPmUnbanRu, kTxtPmUnbanEn), bans), "unban");

    const std::string st = PmSub(view, A, m, NuTr(kTxtPmSettingsRu, kTxtPmSettingsEn));
    if (mode >= 2 && mode < NetUiModeCount()) {   // versus modes + Bruticus 1v4 + custom modes
        const std::string s = PmSub(view, A, st, NuTr(kTxtPmModeRu, kTxtPmModeEn) + NetModeLabel(mode, en));
        for (int i = 2; i < NetUiModeCount(); i++) PmItem(view, A, s, Mark(i == mode, NetModeLabel(i, en)), "mode " + std::to_string(i));
    }
    if (mode >= 0 && NetUiMapCount(mode) > 1) {
        const std::string s = PmSub(view, A, st, NuTr(kTxtPmMapRu, kTxtPmMapEn) + (map >= 0 ? NetMapLabel(mode, map, en) : W(hi.mapPkg)));
        for (int i = 0; i < NetUiMapCount(mode); i++)
            PmItem(view, A, s, Mark(i == map, NetMapLabel(mode, i, en)), "map " + std::to_string(i));
    }
    const int cap = mode >= 0 ? NetModeMaxPlayers(mode) : 0;
    if (mode >= 0 && NetModeTag(mode) != "BRUT" && cap > 2) {
        const std::string s = PmSub(view, A, st, Fmt(NuTr(kTxtPmMaxRu, kTxtPmMaxEn), hi.maxPlayers));
        for (int i = 2; i <= cap; i++) PmItem(view, A, s, Mark(i == hi.maxPlayers, Fmt(L"%d", i)), "max " + std::to_string(i));
    }
    if (mode >= 0 && NetModeTag(mode) == "BRUT") {
        const int bs = NetGetHostOptions().bossSelection ? 1 : 0;
        const std::string s = PmSub(view, A, st, NuTr(kTxtPmBossSelRu, kTxtPmBossSelEn) + std::wstring(BossSelLabel(bs, en)));
        for (int i = 0; i < 2; i++) PmItem(view, A, s, Mark(i == bs, BossSelLabel(i, en)), "bossrot " + std::to_string(i));
    }
    {
        const int acc = std::max(0, std::min(hi.access, 2));
        const std::string s = PmSub(view, A, st, NuTr(kTxtPmAccessRu, kTxtPmAccessEn) + std::wstring(AccLabel(acc, en)));
        for (int i = 0; i < 3; i++) PmItem(view, A, s, Mark(i == acc, AccLabel(i, en)), "access " + std::to_string(i));
    }
    if (mode >= 0) PmItem(view, A, st, NuTr(kTxtPmRestartRu, kTxtPmRestartEn), "restart");
    PmItem(view, A, st, NuTr(kTxtPmDriverRu, kTxtPmDriverEn));
    PmItem(view, A, st, Fmt(NuTr(kTxtSrvHereRu, kTxtSrvHereEn), hi.gamePort, hi.queryPort));
    PmItem(view, A, st, hi.steamLobby ? NuTr(kTxtPmSteamYesRu, kTxtPmSteamYesEn) : NuTr(kTxtPmSteamNoRu, kTxtPmSteamNoEn));

    {
        char ppath[160] = "";
        if (pc && ObjPath(pc, ppath, sizeof ppath) && (!_strnicmp(ppath, "MP_", 3) || !_strnicmp(ppath, "ESC_", 4))) {
            PmItem(view, A, m, en ? L"Return All to Lobby" : L"\x0412 \x043B\x043E\x0431\x0431\x0438 \x0441\x043E \x0432\x0441\x0435\x043C\x0438", "tolobby");
        }
    }
    if (hi.steamLobby) PmItem(view, A, m, NuTr(kTxtPmInviteRu, kTxtPmInviteEn), "invite");
    PmItem(view, A, m, NetUiUseEnglish() ? L"Change Nickname" : L"\x0421\x043C\x0435\x043D\x0438\x0442\x044C \x043D\x0438\x043A", "nick");
    PmItem(view, A, m, NetUiUseEnglish() ? L"Text Chat" : L"\x0422\x0435\x043A\x0441\x0442\x043E\x0432\x044B\x0439 \x0447\x0430\x0442", "chat");
    PmVoiceMenu(view, A, m);
    // a successor named (a player whose game takes servers over): leaving hands the server to it, "stop" ends it
    if (NetMigrSuccessor()) {
        PmItem(view, A, m, NuTr(kTxtPmHandRu, kTxtPmHandEn), "leave");
        PmItem(view, A, m, NuTr(kTxtPmStopAllRu, kTxtPmStopAllEn), "stop");
    } else {
        PmItem(view, A, m, NuTr(kTxtPmStopRu, kTxtPmStopEn), "stop");
    }
    return root;
}

// a client's "Server": the server, its players, its address, leave
std::string PmClientMenu(void* view, const std::string& A, uintptr_t pc)
{
    const bool en = NetUiUseEnglish();
    const SrvOffs& o = Offs();
    const uintptr_t gri = At(At(pc, o.wi), o.gri);
    std::string tag, pkg;
    char cn[64] = "";
    const uintptr_t gc = At(gri, o.gameClass);
    if (gc && ObjName(gc, cn, sizeof cn)) {
        if (!_stricmp(cn, "TnSurvivalGame")) tag = "SV";
        else if (!_stricmp(cn, "TnHeadHunterGame")) tag = "HH";
        else if (!_stricmp(cn, "TnFreeForAllGame")) tag = "DM";
    }
    char path[160] = "";
    if (ObjPath(pc, path, sizeof path)) {
        pkg = path;
        pkg.resize(std::min(pkg.find('.'), pkg.size()));
    }
    const std::vector<SrvPlayer> pl = SrvPlayers(pc, 3);
    const int humans = Humans(pl);
    const int maxP = gri && o.griMax >= 0 ? (int)ReadU32(gri + o.griMax) : 0;
    std::string root;
    const std::string m = PmSub(view, A, "", NuTr(kTxtPmServerClRu, kTxtPmServerClEn), &root);
    if (m.empty()) return {};
    const std::wstring migNote = NetMigrNote(en);   // "the server went over to its new host"
    if (!migNote.empty()) PmItem(view, A, m, migNote);
    PmItem(view, A, m, Dash(NetFormatServerModeMap(tag, pkg, "", en)));
    PmItem(view, A, m, Fmt(NuTr(kTxtPmPlayersRu, kTxtPmPlayersEn), humans, std::max(maxP, humans)));
    PmPlayerList(view, A, m, pl);
    const std::string ip = NetConnectedServerIp();
    PmItem(view, A, m, NuTr(kTxtPmAddrRu, kTxtPmAddrEn) + (ip.empty() ? std::wstring(NuTr(kTxtPmViaSteamRu, kTxtPmViaSteamEn)) : W(ip)));
    PmItem(view, A, m, NetUiUseEnglish() ? L"Change Nickname" : L"\x0421\x043C\x0435\x043D\x0438\x0442\x044C \x043D\x0438\x043A", "nick");
    PmItem(view, A, m, NetUiUseEnglish() ? L"Text Chat" : L"\x0422\x0435\x043A\x0441\x0442\x043E\x0432\x044B\x0439 \x0447\x0430\x0442", "chat");
    PmVoiceMenu(view, A, m);
    PmItem(view, A, m, NuTr(kTxtPmLeaveRu, kTxtPmLeaveEn), "leave");
    return root;
}

// our item into a provider before its last item (Quit); the one from the last build out first ("" item: only that)
void PmInsert(void* view, const std::string& prov, const std::string& item)
{
    double len = 0, at = -1, was = -1;
    if (!GfxReadNum(view, (prov + ".length").c_str(), &len) || len < 1) return;
    if (GfxReadNum(view, (prov + ".vrsrvAt").c_str(), &at) && GfxReadNum(view, (prov + ".vrsrvLen").c_str(), &was) &&
        was == len && at >= 0 && at < len) {
        const GfxVal a[2] = { GNum(at), GNum(1) };
        GfxVal r = {};
        GfxInvoke(view, (prov + ".splice").c_str(), &r, a, 2);
        GfxFree(&r);
        len -= 1;
    }
    GfxSetNum(view, (prov + ".vrsrvAt").c_str(), -1);
    GfxVal it = {};
    if (item.empty() || len < 1 || !GfxGet(view, item.c_str(), &it) || (it.type & 0xF) != 7) { GfxFree(&it); return; }
    GfxVal a[3] = { GNum(len - 1), GNum(0), it };
    GfxVal r = {};
    const bool ok = GfxInvoke(view, (prov + ".splice").c_str(), &r, a, 3);
    GfxFree(&r);
    GfxFree(&it);
    if (!ok) return;
    GfxSetNum(view, (prov + ".vrsrvAt").c_str(), len - 1);
    GfxSetNum(view, (prov + ".vrsrvLen").c_str(), len + 1);
}

void PauseMenuBuild(void* binding, uintptr_t pc, int nm)
{
    void* view = PauseView(binding);
    if (!view) { Log("netui: pause menu: its movie player not found"); return; }
    const char* A = nullptr;
    double len = 0;
    for (const char* a : kPauseAnchors)
        if (GfxReadNum(view, (std::string(a) + "." + kPauseProviders[0] + ".length").c_str(), &len)) { A = a; break; }
    if (!A) { Log("netui: pause menu: no menu providers at %s", kPauseAnchors[0]); return; }
    g_pmSeq = 0;
    const std::string item = nm == 2 ? PmHostMenu(view, A, pc) : nm == 3 ? PmClientMenu(view, A, pc) : std::string();
    for (const char* p : kPauseProviders) PmInsert(view, std::string(A) + "." + p, item);
    if (!item.empty()) g_pmInserted = true;
    Log("netui: pause menu (net mode %d): %s (%d arrays)", nm, item.empty() ? "no server item" :
        nm == 2 ? "server control added" : "server info added", g_pmSeq);
}

// Native Voice Chat submenu builder (injected inside native SettingsMenu_GFX & PauseMenu_GFX — NOT overlaid!)
std::string PmVoiceMenu(void* view, const std::string& A, const std::string& parentArr)
{
    const bool en = NetUiUseEnglish();
    std::string root;
    const std::string sub = PmSub(view, A, parentArr, en ? L"Voice Chat" : L"\x0413\x043E\x043B\x043E\x0441\x043E\x0432\x043E\x0439 \x0447\x0430\x0442", &root);
    if (sub.empty()) return {};
    PmItem(view, A, sub, (en ? L"Voice Chat: " : L"\x0413\x043E\x043B\x043E\x0441\x043E\x0432\x043E\x0439 \x0447\x0430\x0442: ") + std::wstring(g_cfg.voiceEnabled ? (en ? L"ON" : L"\x0412\x041A\x041B") : (en ? L"OFF" : L"\x0412\x042B\x041A\x041B")), "voice toggle");
    std::wstring devW = g_cfg.voiceDevice[0] ? W(g_cfg.voiceDevice) : (en ? L"Default" : L"\x041F\x043E \x0443\x043C\x043E\x043B\x0447\x0430\x043D\x0438\x044E");
    if (devW.size() > 26) devW = devW.substr(0, 26) + L"...";
    PmItem(view, A, sub, (en ? L"Mic: " : L"\x041C\x0438\x043A\x0440\x043E\x0444\x043E\x043D: ") + devW, "voice mic");
    PmItem(view, A, sub, (en ? L"Proximity: " : L"\x041F\x0440\x043E\x043A\x0441\x0438\x043C\x0438\x0442\x0438: ") + std::wstring(g_cfg.voiceProxOpen ? (en ? L"Open Mic (25m)" : L"\x0412\x0441\x0435\x0433\x0434\x0430 \x0432\x043A\x043B (25\x043C)") : (en ? L"Radio Only" : L"\x0422\x043E\x043B\x044C\x043A\x043E \x0440\x0430\x0446\x0438\x044F")), "voice prox");
    PmItem(view, A, sub, Fmt(en ? L"Voice Volume: %d%%" : L"\x0413\x0440\x043E\x043C\x043A\x043E\x0441\x0442\x044C: %d%%", g_cfg.voiceVolume), "voice vol");
    PmItem(view, A, sub, Fmt(en ? L"Mic Gain: %d%%" : L"\x0423\x0441\x0438\x043B\x0435\x043D\x0438\x0435 \x043C\x0438\x043A: %d%%", g_cfg.voiceMicGain), "voice gain");
    const wchar_t* vadLbl = g_cfg.voiceVad == 0 ? (en ? L"Low" : L"\x041D\x0438\x0437\x043A\x0438\x0439") : (g_cfg.voiceVad == 2 ? (en ? L"High" : L"\x0412\x044B\x0441\x043E\x043A\x0438\x0439") : (en ? L"Medium" : L"\x0421\x0440\x0435\x0434\x043D\x0438\x0439"));
    PmItem(view, A, sub, (en ? L"Noise Gate: " : L"\x0428\x0443\x043C\x043E\x0434\x0430\x0432: ") + std::wstring(vadLbl), "voice vad");
    PmItem(view, A, sub, (en ? L"Radio FX: " : L"\x042D\x0444\x0444\x0435\x043A\x0442 \x0440\x0430\x0446\x0438\x0438: ") + std::wstring(g_cfg.voiceRadioFx ? (en ? L"ON" : L"\x0412\x041A\x041B") : (en ? L"OFF" : L"\x0412\x042B\x041A\x041B")), "voice fx");
    PmItem(view, A, sub, (en ? L"Mute Mic: " : L"\x041C\x0438\x043A\x0440\x043E\x0444\x043E\x043D: ") + std::wstring(g_cfg.voiceMuted ? (en ? L"MUTED" : L"\x041E\x0422\x041A\x041B") : (en ? L"ACTIVE" : L"\x0410\x041A\x0422\x0418\x0412\x0415\x041D")), "voice mute");
    PmItem(view, A, sub, (en ? L"Change Nickname: " : L"\x0421\x043C\x0435\x043D\x0438\x0442\x044C \x043D\x0438\x043A: ") + W(NetGetPlayerName()), "nick");
    return root;
}

// ReadValue(<Strings:UIText.Shared.Settings>): inject Voice Chat & Nickname natively into TFOC's SettingsMenu_GFX!
bool SettingsMenuHook(void* obj, void* func, void* parms, void* result)
{
    if (StrArg(kFnReadValue, parms) != "<Strings:UIText.Shared.Settings>") return false;
    NetCallOrigProcessEvent(obj, func, parms, result);
    void* view = nullptr;
    uintptr_t o = ObjOuter((uintptr_t)obj);
    for (int up = 0; o && up < 4 && !view; up++, o = ObjOuter(o)) view = PauseMovieView(o);
    if (!view) return true;
    static const char* const kSetAnchors[] = {
        "_root.shellAnchor_mc.shell_mc.menuAnchor_mc",
        "_root.menuAnchor_mc",
        "_root"
    };
    const char* A = nullptr;
    double len = 0;
    for (const char* a : kSetAnchors) {
        if (GfxReadNum(view, (std::string(a) + ".RootMenuProvider.length").c_str(), &len) && len >= 1) { A = a; break; }
    }
    if (!A) return true;
    if (g_pmSeq < 1000) g_pmSeq = 1000;
    const std::string item = PmVoiceMenu(view, A, "");
    if (!item.empty()) {
        PmInsert(view, std::string(A) + ".RootMenuProvider", item);
        Log("netui: SettingsMenu_GFX injected native Voice Chat + Nickname submenu");
    }
    return true;
}

// ReadValue(<Strings:UIText.Pause.Paused>): the pause menu opens - the title read, our item put in
bool PauseMenuHook(void* obj, void* func, void* parms, void* result)
{
    if (SettingsMenuHook(obj, func, parms, result)) return true;
    if (StrArg(kFnReadValue, parms) != kPauseTitle) return false;
    PauseView(obj);
    const uintptr_t pc = CameraPlayerController();
    const int nm = NetModeOf(pc);
    if (nm != 2 && nm != 3 && !g_pmInserted) return false;
    NetCallOrigProcessEvent(obj, func, parms, result);
    PauseMenuBuild(obj, pc, nm);
    return true;
}

// a "vrsrv" command, on the game thread; false: not now (it'd destroy the actor being processed)
bool SrvRun(const std::string& cmd, uintptr_t cur)
{
    const std::vector<std::string> tk = Tokens(cmd.c_str());
    if (tk.empty()) return true;
    const char* c = tk[0].c_str();
    const int arg = tk.size() >= 2 ? atoi(tk[1].c_str()) : -1;
    const uintptr_t pc = CameraPlayerController();
    const int nm = NetModeOf(pc);
    if (!_stricmp(c, "list")) {
        const std::vector<SrvPlayer> pl = SrvPlayers(pc, nm);
        for (const SrvPlayer& p : pl)
            Log("netui: srv:   id %d %s%s%s%s%s ctrl %08X", p.id, U8(p.name).c_str(), p.self ? " (self)" : "",
                p.host ? " (host)" : "", p.bot ? " (bot)" : "", p.remote ? " (remote)" : "", (unsigned)p.ctrl);
        const NetHostInfo hi = NetGetHostInfo();
        Log("netui: srv: net mode %d, %d players; hosting %d %s %s max %d access %d ports %d/%d Steam lobby %d; "
            "%d names banned; ClientWasKicked %08X", nm, (int)pl.size(), hi.active, hi.modeTag.c_str(), hi.mapPkg.c_str(),
            hi.maxPlayers, hi.access, hi.gamePort, hi.queryPort, hi.steamLobby, (int)g_bannedNames.size(),
            (unsigned)g_kickedFn);
        return true;
    }
    if (!_stricmp(c, "nick")) { VrKeyboardOpenNickname(false); return true; }
    if (!_stricmp(c, "chat")) { VrKeyboardOpenChat(false); return true; }
    if (!_stricmp(c, "voice") && tk.size() >= 2) {
        const char* sub = tk[1].c_str();
        if (!_stricmp(sub, "toggle")) { g_cfg.voiceEnabled = g_cfg.voiceEnabled ? 0 : 1; ConfigWriteKey(L"Voice", L"Enabled", g_cfg.voiceEnabled ? L"1" : L"0"); VoiceApplyConfig(); }
        else if (!_stricmp(sub, "mic")) { VoiceCycleCaptureDevice(); }
        else if (!_stricmp(sub, "prox")) { g_cfg.voiceProxOpen = g_cfg.voiceProxOpen ? 0 : 1; ConfigWriteKey(L"Voice", L"ProxOpen", g_cfg.voiceProxOpen ? L"1" : L"0"); }
        else if (!_stricmp(sub, "vol")) { g_cfg.voiceVolume = (g_cfg.voiceVolume + 25) % 175; ConfigWriteKey(L"Voice", L"Volume", std::to_wstring(g_cfg.voiceVolume).c_str()); }
        else if (!_stricmp(sub, "gain")) { g_cfg.voiceMicGain = (g_cfg.voiceMicGain >= 200) ? 50 : (g_cfg.voiceMicGain + 25); ConfigWriteKey(L"Voice", L"MicGain", std::to_wstring(g_cfg.voiceMicGain).c_str()); }
        else if (!_stricmp(sub, "vad")) { g_cfg.voiceVad = (g_cfg.voiceVad + 1) % 3; ConfigWriteKey(L"Voice", L"Vad", std::to_wstring(g_cfg.voiceVad).c_str()); }
        else if (!_stricmp(sub, "fx")) { g_cfg.voiceRadioFx = g_cfg.voiceRadioFx ? 0 : 1; ConfigWriteKey(L"Voice", L"RadioFx", g_cfg.voiceRadioFx ? L"1" : L"0"); }
        else if (!_stricmp(sub, "mute")) { g_cfg.voiceMuted = g_cfg.voiceMuted ? 0 : 1; ConfigWriteKey(L"Voice", L"Muted", g_cfg.voiceMuted ? L"1" : L"0"); }
        Log("netui: voice setting '%s' updated", sub);
        return true;
    }
    if (!_stricmp(c, "leave")) { Log("netui: srv: leaving the server"); NetUiLeave(); return true; }
    if (nm != 2) { Log("netui: srv %s: not the host (net mode %d)", cmd.c_str(), nm); return true; }
    if (!_stricmp(c, "tolobby")) {
        Log("netui: srv: host returning all players to lobby early");
        NetHostReturnAllToLobby();
        return true;
    }

    NetHostOptions o = NetGetHostOptions();
    const NetHostInfo hi = NetGetHostInfo();
    const int mode = NetUiModeByTag(hi.modeTag.c_str());
    int map = 0;
    for (int i = 0; mode >= 0 && i < NetUiMapCount(mode); i++)
        if (NetMapPackage(mode, i) == hi.mapPkg) map = i;
    if (!_stricmp(c, "kick") || !_stricmp(c, "ban")) {
        const bool ban = !_stricmp(c, "ban");
        for (const SrvPlayer& p : SrvPlayers(pc, nm)) {
            if (p.id != arg) continue;
            // a remote player (the menu's); a bot only kicked (the debug command's), never the host itself
            if (p.self || (!p.remote && !p.bot) || (ban && p.bot)) {
                Log("netui: srv: %s (id %d) can't be %s", U8(p.name).c_str(), p.id, ban ? "banned" : "kicked");
                return true;
            }
            if (cur && (cur == p.ctrl || cur == At(p.ctrl, Offs().pawn))) return false;
            if (ban && !p.name.empty()) {
                bool had = false;
                for (const std::wstring& b : g_bannedNames) had = had || !_wcsicmp(b.c_str(), p.name.c_str());
                if (!had) g_bannedNames.push_back(p.name);
                Log("netui: srv: banned %s (%d names banned)", U8(p.name).c_str(), (int)g_bannedNames.size());
            }
            SrvKick(p);
            return true;
        }
        Log("netui: srv: no player with id %d", arg);
    } else if (!_stricmp(c, "unban")) {
        Log("netui: srv: bans lifted (%d names)", (int)g_bannedNames.size());
        g_bannedNames.clear();
    } else if (!_stricmp(c, "access") && arg >= 0 && arg <= 2) {
        o.access = arg;
        NetSetHostOptions(o);
        NetApplyLiveHostOptions();
        Log("netui: srv: access %d", arg);
    } else if (!_stricmp(c, "bossrot") && (arg == 0 || arg == 1)) {
        o.bossSelection = arg;
        NetSetHostOptions(o);
        Log("netui: srv: boss selection -> %s (applies next round)", arg ? "Boss Rotation" : "Always Host");
        if (mode >= 0 && NetModeTag(mode) == "BRUT") NetUiUpdateServer();
    } else if (!_stricmp(c, "max") && mode >= 0 && arg >= 2 && arg <= NetModeMaxPlayers(mode)) {
        o.maxPlayers = arg;
        NetSetHostOptions(o);
        NetApplyLiveHostOptions();
        const int maxP = NetGetHostInfo().maxPlayers;
        const SrvOffs& so = Offs();
        const uintptr_t wi = At(pc, so.wi), game = At(wi, so.game), gri = At(wi, so.gri);
        if (game && so.gameMax >= 0) *(int*)(game + so.gameMax) = maxP;
        if (gri && so.griMax >= 0) *(int*)(gri + so.griMax) = maxP;
        Log("netui: srv: max players %d (the game's %s)", maxP, game && so.gameMax >= 0 ? "set" : "not found");
    } else if (!_stricmp(c, "map") && mode >= 0 && arg >= 0 && arg < NetUiMapCount(mode)) {
        Log("netui: srv: map %s", NetMapPackage(mode, arg).c_str());
        NetUiSelect(mode, arg);
        NetUiUpdateServer();
    } else if (!_stricmp(c, "mode") && arg >= 2 && arg < NetUiModeCount()) {
        o.maxPlayers = o.timeLimit = o.pointsToWin = 0;   // the new mode's own (as the host settings' mode row)
        NetSetHostOptions(o);
        int nmap = 0;
        for (int i = 0; i < NetUiMapCount(arg); i++)
            if (NetMapPackage(arg, i) == hi.mapPkg) nmap = i;
        Log("netui: srv: mode %s on %s", NetModeTag(arg).c_str(), NetMapPackage(arg, nmap).c_str());
        NetUiSelect(arg, nmap);
        NetUiUpdateServer();
    } else if (!_stricmp(c, "restart") && mode >= 0) {
        Log("netui: srv: restart %s %s", hi.modeTag.c_str(), hi.mapPkg.c_str());
        NetUiSelect(mode, map);
        NetUiUpdateServer();
    } else if (!_stricmp(c, "invite")) {
        NetUiInvite();
    } else if (!_stricmp(c, "stop")) {
        Log("netui: srv: server stopped by its host (for everyone, no hand-over)");
        NetUiStopServer();
    } else {
        Log("netui: srv %s: unknown / out of range (mode %d)", cmd.c_str(), mode);
    }
    return true;
}

void SrvDrain(uintptr_t cur)
{
    std::vector<std::string> q, later;
    {
        std::lock_guard<std::mutex> lk(g_qMu);
        q.swap(g_srvQueue);
        g_srvPending = false;
    }
    for (const std::string& c : q)
        if (!SrvRun(c, cur)) later.push_back(c);
    if (later.empty()) return;
    std::lock_guard<std::mutex> lk(g_qMu);
    g_srvQueue.insert(g_srvQueue.begin(), later.begin(), later.end());
    g_srvPending = true;
}

// once a second: the host's player count (the LAN beacon), banned names back in kicked again; a client's
// ClientWasKicked
void SrvWatch()
{
    NetMigrTick();   // host migration: the host's readiness, a client's hand-over when its host leaves (any net mode)
    const uintptr_t pc = CameraPlayerController();
    const int nm = NetModeOf(pc);
    if ((nm == 2 || nm == 3) && !g_tickFns[0]) {   // (a match hosted / joined without the lobby movie)
        g_tickFns[0] = FindObject("TransGame.TnPlayerReplicationInfo.UpdateHeadset");
        g_tickFns[1] = FindObject("Engine.Actor.Timer");
    }
    if (nm == 3) {
        if (pc != g_kickedPc) {
            g_kickedFn = FuncOnClass(ObjClass(pc), "ClientWasKicked");
            g_kickedPc = g_kickedFn ? pc : 0;
        }
        return;
    }
    g_kickedPc = 0;
    if (nm != 2) return;
    const std::vector<SrvPlayer> pl = SrvPlayers(pc, 2);
    // a kicked controller gone (destroyed) is forgotten; one still in 3 s later is reported (and may be kicked again)
    const DWORD now = GetTickCount();
    for (auto it = g_kickedCtrls.begin(); it != g_kickedCtrls.end();) {
        const SrvPlayer* in = nullptr;
        for (const SrvPlayer& p : pl)
            if (p.ctrl == it->first) in = &p;
        if (in && (int)(now - it->second) >= 3000)
            Log("netui: srv: kicked %s (controller %08X) still in the match after 3 s", U8(in->name).c_str(),
                (unsigned)it->first);
        if (!in || (int)(now - it->second) >= 3000) it = g_kickedCtrls.erase(it);
        else ++it;
    }
    for (const SrvPlayer& p : pl) {
        if (!p.remote || p.bot || p.name.empty()) continue;
        bool pending = false;
        for (const auto& k : g_kickedCtrls) pending = pending || k.first == p.ctrl;
        if (pending) continue;
        for (const std::wstring& b : g_bannedNames)
            if (!_wcsicmp(b.c_str(), p.name.c_str())) {
                Log("netui: srv: banned %s (id %d) is in: kicked", U8(p.name).c_str(), p.id);
                SrvQueue("kick " + std::to_string(p.id));
                break;
            }
    }
    NetSetHostPlayerCount(Humans(pl));
}

}  // namespace

void NativeUiStart()
{
    g_gameTid = MainThreadId();
    Log("netui: game thread %lu", g_gameTid);
    NetUiUseEnglish();
    if (HANDLE h = CreateThread(nullptr, 0, ResolveThread, nullptr, 0, nullptr)) CloseHandle(h);
}

// "mp nui petrace <ms>": the functions ProcessEvent runs (and how often) for a while
struct PeSeen { uintptr_t func, obj; int n; };
DWORD g_peTraceUntil = 0;
std::vector<PeSeen> g_peSeen;

void PeTrace(void* obj, void* func)
{
    if ((int)(GetTickCount() - g_peTraceUntil) > 0) {
        g_peTraceUntil = 0;
        for (const PeSeen& s : g_peSeen) {
            char on[96] = "", fp[160] = "";
            ObjName(s.obj, on, sizeof on);
            ObjPath(s.func, fp, sizeof fp);
            Log("netui: petrace %5d x %s on %s", s.n, fp, on);
        }
        Log("netui: petrace done, %d functions", (int)g_peSeen.size());
        g_peSeen.clear();
        return;
    }
    for (PeSeen& s : g_peSeen)
        if (s.func == (uintptr_t)func) { s.n++; return; }
    if (g_peSeen.size() < 400) g_peSeen.push_back({ (uintptr_t)func, (uintptr_t)obj, 1 });
}

void NativeUiPump(void* obj, void* func)
{
    if (g_peTraceUntil && GetCurrentThreadId() == g_gameTid) PeTrace(obj, func);
    const DWORD now = GetTickCount();
    const bool srvDue = (int)(now - g_srvNext) >= 0;
    const bool wantLobbyTick = g_lobbyGame && (IsTickFn(func) || g_escFind);
    const bool lobbySyncDue = g_lobbySyncPending.load(std::memory_order_acquire);
    static DWORD s_progNext = 0;
    const bool progDue = (int)(now - s_progNext) >= 0;
    if (g_inPump || (!g_pending && !g_watchUntil && !g_joinWatchUntil && !g_gameView && !g_srvPending && !g_leaveAt && !srvDue && !wantLobbyTick && !lobbySyncDue && !progDue && !ServerBrowserIsOpen()) ||
        GetCurrentThreadId() != g_gameTid)
        return;
    g_inPump = true;
    if (progDue) {
        s_progNext = now + 500;
        const bool inLobby = (g_lobbyGame != 0) || (g_gameView && LobbyGri() != 0);
        const bool inMpMatch = CameraInGameplay() && NetIsMultiplayerSession();
        ProgressionTick(inLobby, inMpMatch);
    }
    if (lobbySyncDue) {
        std::vector<VrNetLobbyPkt> lq;
        {
            std::lock_guard<std::mutex> lk(g_lobbySyncMu);
            lq.swap(g_lobbySyncQ);
            g_lobbySyncPending.store(false, std::memory_order_release);
        }
        for (const auto& lp : lq) HandleLobbySync(lp);
    }
    if (srvDue) {
        g_srvNext = now + 1000;
        SrvWatch();
    }
    // the server commands / the kicked client's leave under an actor timer (no ActionScript under it: the pause
    // menu's own ConsoleCommand call is over), else after 1.5 s anyway
    if (g_srvPending && (IsTickFn(func) || (int)(now - g_srvPendingAt) >= 1500)) SrvDrain((uintptr_t)obj);
    if (g_leaveAt && (int)(now - g_leaveAt) >= 0) {
        g_leaveAt = 0;
        Log("netui: srv: kicked - back to the front end");
        NetUiLeave();
    }
    if (g_pending) {
        std::vector<QueuedCall> q;
        {
            std::lock_guard<std::mutex> lk(g_qMu);
            q.swap(g_queue);
            g_pending = false;
        }
        for (QueuedCall& c : q) RunCall(c);
    }
    if (g_watchUntil) LobbyWatch();
    if (g_gameView) GameViewTick();
    if (g_gameView && IsTickFn(func)) GameViewMapSync();
    if (g_joinWatchUntil) JoinWatch();
    if (wantLobbyTick) FindGameWatch();   // (no ActionScript runs)
    else if (ServerBrowserIsOpen()) {
        if (!ServerBrowserIsDemoMode() && !g_lobbyGame) ServerBrowserSetOpen(false);
    }
    g_inPump = false;
}

static std::mutex g_joinUiMu;

bool NativeUiIsJoinPending(std::wstring& whoOut, bool& failedOut)
{
    std::lock_guard<std::mutex> lk(g_joinUiMu);
    const DWORD now = GetTickCount();
    const bool failed = g_joinFailUntil && (int)(now - g_joinFailUntil) < 0;
    if (!g_pendSince && !failed) return false;
    whoOut = g_sbJoinWho;
    failedOut = failed;
    return true;
}

void NativeUiBeginJoinWatch(const std::wstring& who)
{
    std::lock_guard<std::mutex> lk(g_joinUiMu);
    g_sbJoinWho = who;
    g_joinFailUntil = 0;
    const DWORD t = GetTickCount() + 60000;
    g_joinWatchUntil = t ? t : 1;
}

void NativeUiCancelJoin()
{
    EngineDebugConsoleCommand("cancel");
    NetJoinFailed();
    std::lock_guard<std::mutex> lk(g_joinUiMu);
    g_joinFailUntil = 0;
    g_pendSince = 0;
    g_joinWatchUntil = 0;
}

void NativeUiNoteJoin()
{
    std::lock_guard<std::mutex> lk(g_joinUiMu);
    g_pendSince = 0;
    g_joinFailUntil = 0;
    g_joinNext = 0;
    const DWORD t = GetTickCount() + 60000;
    g_joinWatchUntil = t ? t : 1;
}

void NativeUiCancelStalePendingBeforeTravel()
{
    if (g_offPendingLevel == -2) g_offPendingLevel = PropOffset("Engine.GameEngine.GPendingLevel");
    if (g_offPendingLevel < 0) return;
    if (!g_gameEngine) {
        const uintptr_t cls = ClassNamed("GameEngine");
        char nm[64];
        for (uint32_t i = 0, n = ObjCount(); cls && i < n && !g_gameEngine; i++) {
            const uintptr_t x = ObjAt(i);
            if (x && IsA(x, cls) && ObjName(x, nm, sizeof nm) && strncmp(nm, "Default__", 9)) g_gameEngine = x;
        }
    }
    if (!g_gameEngine) return;
    const uintptr_t pending = ReadU32(g_gameEngine + g_offPendingLevel);
    if (pending) {
        Log("netui: cancelling stale GPendingLevel %08X before switching servers", (unsigned)pending);
        EngineDebugConsoleCommand("cancel");
    }
    g_pendSince = 0;
    g_joinFailUntil = 0;
    g_joinNext = 0;
}

void NativeUiNoteQuit()
{
    char path[160] = "";
    const uintptr_t pc = CameraPlayerController();
    g_quitFromEsc = pc && ObjPath(pc, path, sizeof path) && !_strnicmp(path, "ESC_", 4);
    if (g_quitFromEsc) Log("netui: quit from Escalation map %.40s: to the Escalation lobby after the game's UI_Lobby_m", path);
}

bool NativeUiProcessEvent(void* obj, void* func, void* parms, void* result)
{
    const uintptr_t f = (uintptr_t)func;
    if (!f) return false;
    if (GetCurrentThreadId() == g_gameTid && obj) {
        static uintptr_t s_mpCls = 0;
        static uintptr_t s_gfxObjCls = 0;
        static DWORD s_mpTryAt = 0;
        static uintptr_t s_cidWorld = 0;
        static uint8_t s_cidKind[0x2000] = {}; // 0=unknown, 1=other, 2=GFxMoviePlayer, 3=GFxObject
        static uintptr_t s_notedObjs[16] = {};
        static uintptr_t s_notedCls[16] = {};
        static int s_notedIdx = 0;
        if (!s_mpCls) {
            DWORD nowM = GetTickCount();
            if (!s_mpTryAt || nowM - s_mpTryAt >= 2000u) {
                s_mpTryAt = nowM ? nowM : 1u;
                s_mpCls = ClassNamed("GFxUI.GFxMoviePlayer");
                s_gfxObjCls = ClassNamed("GFxUI.GFxObject");
            }
        }
        if (s_mpCls) {
            uintptr_t curWorld = PullWorld();
            if (curWorld != s_cidWorld) {
                s_cidWorld = curWorld;
                memset(s_cidKind, 0, sizeof s_cidKind);
                memset(s_notedObjs, 0, sizeof s_notedObjs);
                memset(s_notedCls, 0, sizeof s_notedCls);
                s_notedIdx = 0;
            }
            const uint16_t cid = (uint16_t)(*(const uint32_t*)((const uint8_t*)obj + 0x14) & 0x1FFFu);
            uint8_t kind = s_cidKind[cid];
            if (kind == 0) {
                uintptr_t cc = ClassByIdFast(cid);
                if (!cc) cc = ObjClass((uintptr_t)obj);
                if (!cc) kind = 1;
                else if (IsA((uintptr_t)obj, s_mpCls)) kind = 2;
                else if (s_gfxObjCls && IsA((uintptr_t)obj, s_gfxObjCls)) kind = 3;
                else kind = 1;
                s_cidKind[cid] = kind;
            }
            auto noteIfNew = [&](uintptr_t mpObj) {
                uintptr_t cc = ObjClass(mpObj);
                if (!cc) return;
                for (int k = 0; k < 16; ++k) if (s_notedObjs[k] == mpObj && s_notedCls[k] == cc) return;
                UINoteMoviePlayer(mpObj);
                s_notedObjs[s_notedIdx] = mpObj;
                s_notedCls[s_notedIdx] = cc;
                s_notedIdx = (s_notedIdx + 1) & 15;
            };
            if (kind == 2) {
                noteIfNew((uintptr_t)obj);
            } else if (kind == 3) {
                uintptr_t out = ObjOuter((uintptr_t)obj);
                if (out && out >= 0x10000u && IsA(out, s_mpCls)) noteIfNew(out);
            }
        }
    }
    if (f == g_kickedFn && (uintptr_t)obj == g_kickedPc && GetCurrentThreadId() == g_gameTid) {
        // this client kicked off its server (AccessControl.KickPlayer): the note for Find Game, the front end
        const DWORD now = GetTickCount();
        g_srvNote = NuTr(kTxtKickedRu, kTxtKickedEn);
        g_srvNoteUntil = now + 60000;
        g_leaveAt = now + 300;
        g_kickedPc = 0;
        Log("netui: srv: ClientWasKicked - kicked off the server");
        return false;
    }
    int which = -1;
    for (int i = 0; i < kFnCount; i++)
        if (g_fn[i] == f) { which = i; break; }
    if (which < 0) return false;
    const bool lobbyUi = g_lobby && parms && GetCurrentThreadId() == g_gameTid;

    switch (which) {
    case kFnCheckCanPlayOnline: {
        if (!g_online) return false;
        NetCallOrigProcessEvent(obj, func, parms, result);
        if (parms)
            for (const Parm& p : Parms(f))
                if ((p.flags & kCpfReturnParm) && !_stricmp(p.cls, "BoolProperty")) SetBool((uint8_t*)parms, p, true);
        return true;
    }
    case kFnOpenPartyLobbyBlock:
    case kFnOpenPartyLobby: {
        std::string gts = FirstStrIn(f, parms);
        Log("netui: %s(\"%s\")%s", kFns[which].name, gts.c_str(), g_lobby ? " -> native lobby" : g_login ? " -> login answered" : "");
        if (g_lobby) {
            const bool esc = ContainsCI(gts, "Single") || ContainsCI(gts, "Esc");   // GTS_SingleTeamGame = Escalation
            std::string url = *g_lobbyMap ? g_lobbyMap : (esc ? "UI_Lobby_ESC_m" : "UI_Lobby_m");
            if (!strchr(url.c_str(), '?')) url += "?game=TransContent.TnLobbyGame";
            // the lobby game's own GameTeamStatus (EGameTeamStatus, by number as net.cpp's host URLs: 2 single team, 3 teams)
            const int gtsNum = esc ? 2 : ContainsCI(gts, "Team") ? 3 : -1;
            if (gtsNum >= 0 && !ContainsCI(url, "GameTeamStatus=")) url += "?GameTeamStatus=" + std::to_string(gtsNum);
            SetLobbyType(obj, gts);
            Travel(url.c_str(), esc ? 2 : 1);
            return true;
        }
        if (g_login && which == kFnOpenPartyLobbyBlock && g_fn[kFnLoginDoneMp]) {
            uintptr_t done = g_fn[kFnLoginDoneMp];
            std::vector<uint8_t> buf((size_t)std::max(ParmsSize(done), 4) + 16, 0);
            for (const Parm& p : Parms(done))
                if (!_stricmp(p.cls, "BoolProperty")) SetBool(buf.data(), p, true);
            NetCallOrigProcessEvent(obj, (void*)done, buf.data(), nullptr);
            return true;
        }
        return false;
    }
    case kFnPlayPlaylist: {
        const Parm* ip = lobbyUi ? FnParm(kFnPlayPlaylist, nullptr, "IntProperty") : nullptr;
        const int id = ip ? *(int*)((uint8_t*)parms + ip->off) : -1;
        Log("netui: PlayPlaylist(%d)", id);
        if (id >= 0 && id < kRowIdBase && g_lobbyKind == 2 && g_lobbyGame) {
            NoteLobbyBinding(obj);
            g_escFind = true;   // Escalation's Find Game: our list (not under the button's own onClick)
            return true;
        }
        if (id < kRowIdBase) return false;
        RunRow(id - kRowIdBase);
        return true;
    }
    case kFnPlayPrivateGame: {
        const std::string name = parms ? FirstStrIn(f, parms) : std::string();
        int mode = NetUiModeByTag(name.c_str());
        if (mode < 0) mode = g_editMode;
        Log("netui: PlayPrivateGame(\"%s\") -> mode %d%s", name.c_str(), mode, lobbyUi && mode >= 0 ? ", game lobby" : "");
        if (!lobbyUi || mode < 0) return false;
        NetUiSelect(mode, -1);
        ShowGameView();   // Start Game there hosts
        return true;
    }
    case kFnEditPlaylist: {
        const Parm* ip = lobbyUi ? FnParm(kFnEditPlaylist, nullptr, "IntProperty") : nullptr;
        const int id = ip ? *(int*)((uint8_t*)parms + ip->off) : -1;
        g_descRow = id >= kRowIdBase ? id - kRowIdBase : -1;
        return g_descRow >= 0;   // one of ours: not a playlist the game knows
    }
    case kFnStoreFields: {
        // the host settings' fields: Escalation's (SV) has no map choice - ours is added (as the versus modes' own row)
        const Parm* ret = FnRet(kFnStoreFields);
        if (!lobbyUi || g_editMode < 0 || !ret || _stricmp(StrArg(kFnStoreFields, parms).c_str(), "TnGameSettings"))
            return false;
        NetCallOrigProcessEvent(obj, func, parms, result);
        const std::wstring was = ArgStrW(parms, ret);
        std::wstring v = was;
        auto add = [&](const wchar_t* f) {
            if (v.find(f) == std::wstring::npos) v += (v.empty() ? L"" : L",") + std::wstring(f);
        };
        add(L"MapSelectionMethod");
        if (NetModeIsListen(g_editMode)) {
            // the server's own rows (a listen server: Escalation co-op, the versus modes)
            if (NetModeTag(g_editMode) != "BRUT") add(L"VrMaxPlayers");   // Bruticus: always 1 + 4
            else add(L"VrBossSelection");
            add(L"VrAccess");
            add(L"VrServerInfo");
        }
        if (v != was) {
            SetRetStr(parms, ret, v);
            Log("netui: host settings fields (mode %d): %s", g_editMode, U8(v).c_str());
        }
        return true;
    }
    case kFnShowInviteUI:
        if (!lobbyUi) return false;
        Log("netui: ShowInviteUI -> Steam invite overlay");
        NetUiInvite();
        return true;
    case kFnEditGameMode: return lobbyUi && OnEditGameMode(obj, func, parms, result);
    case kFnRowCount: return lobbyUi && OnRowCount(obj, func, parms, result);
    case kFnRowEnabled: return lobbyUi && OnRowEnabled(obj, func, parms, result);
    case kFnReadColl: return lobbyUi && OnReadColl(obj, func, parms, result);
    case kFnReadValue:
        if (parms && GetCurrentThreadId() == g_gameTid && PauseMenuHook(obj, func, parms, result)) return true;
        return lobbyUi && OnReadValue(obj, func, parms, result);
    case kFnConsoleCommand: {
        // the pause menu's server items (debugConsoleCommand "vrsrv ..."): ours, not the console's
        const std::string cmd = parms ? StrArg(kFnConsoleCommand, parms) : std::string();
        if (_strnicmp(cmd.c_str(), "vrsrv", 5)) return false;
        Log("netui: pause menu: %s", cmd.c_str());
        SrvQueue(cmd.size() > 6 ? cmd.substr(6) : std::string("list"));
        return true;
    }
    case kFnWriteValue: return lobbyUi && OnWriteValue(obj, func, parms, result);
    case kFnColHeader: return lobbyUi && OnColHeader(obj, func, parms, result);
    case kFnColTag: return lobbyUi && OnColTag(obj, func, parms, result);
    case kFnBeginLobbyExit: {
        char ins[600] = "";
        if (parms) NetFormatFuncParms(f, (uintptr_t)parms, false, ins, sizeof ins);
        Log("netui: %s(%s)%s", kFns[which].name, ins, g_gameView ? " -> our countdown" : "");
        if (!g_gameView || GetCurrentThreadId() != g_gameTid) return false;
        StartCountdown();
        return true;
    }
    case kFnLobbyRefresh:
        // a lobby map we didn't travel to: the game's own (a match quit from its pause menu, the post-match lobby)
        if (!g_watchUntil && GetCurrentThreadId() == g_gameTid) {
            char path[160] = "?";
            ObjPath((uintptr_t)obj, path, sizeof path);
            const int kind = !_strnicmp(path, "UI_Lobby_ESC", 12) ? 2 : 1;
            if (kind == 1 && g_quitFromEsc) {
                g_quitFromEsc = false;
                Log("netui: on lobby map %.40s after an Escalation quit: -> the Escalation lobby", path);
                Travel("UI_Lobby_ESC_m?game=TransContent.TnLobbyGame?GameTeamStatus=2", 2);
                return false;
            }
            g_quitFromEsc = false;
            WatchLobby(kind, 15000);   // LobbyWatch keeps it going once it finds the lobby game
            Log("netui: on lobby map %s, not by our travel: watching it (%s)", path, kind == 2 ? "Escalation" : "Multiplayer");
        }
        return false;
    case kFnSwitchTeam: {
        // the game lobby's "Switch team" (X): the team we'll host / join with (net.cpp's ?Team=N URL option)
        // (no parameters: parms may be null, so not lobbyUi)
        if (!g_lobby || GetCurrentThreadId() != g_gameTid || !g_lobbyGame || g_lobbyKind != 1) return false;
        if (g_gameView && !NetModeHasTeams(NetModeTag(g_viewMode))) {
            Log("netui: Switch team: %s has no teams", NetModeTag(g_viewMode).c_str());
            return true;
        }
        const int t = NetTeamPref() == 1 ? 0 : 1;
        NetSetTeamPref(t);
        Log("netui: Switch team -> %s", t ? "Decepticons (Team=1)" : "Autobots (Team=0)");
        GriCall("RefreshLobbyDataStores");
        return true;
    }
    case kFnSetSelectedMap: {
        // the game view's map row (selectionUpdated)
        const Parm* ip = lobbyUi ? FnParm(kFnSetSelectedMap, nullptr, "IntProperty") : nullptr;
        const int id = ip ? *(int*)((uint8_t*)parms + ip->off) : -1;
        if (!g_gameView || !ip) {
            Log("netui: SetSelectedMapID(%d)", id);
            return false;
        }
        if (g_mapSyncUntil) {
            // the row's own start (its first map) before it's put on ours
            Log("netui: SetSelectedMapID(%d) before the map row's sync: kept id %d", id, g_viewMapId);
            return true;
        }
        if (id == g_viewMapId) return true;
        uint32_t* sel = GriField("TnGameReplicationInfo.SelectedMapID");
        const int before = sel ? (int)*sel : -1;
        NetCallOrigProcessEvent(obj, func, parms, result);
        Log("netui: SetSelectedMapID(%d): the GRI's SelectedMapID %d -> %d", id, before, sel ? (int)*sel : -1);
        GameViewPickMap(id);
        return true;
    }
    default:
        return false;
    }
}

bool NativeUiCommand(const char* args)
{
    if (!args) return false;
    std::vector<std::string> tk = Tokens(args);
    if (tk.empty()) return false;
    const std::string& c0 = tk[0];
    if (!_stricmp(c0.c_str(), "travel")) {
        if (tk.size() < 2) { Log("netui: usage: travel <url>"); return true; }
        GfxQueueClientTravel(tk[1].c_str());
        Log("netui: ClientTravel %s queued", tk[1].c_str());
        return true;
    }
    if (!_stricmp(c0.c_str(), "call")) {
        QueueCall(tk);
        return true;
    }
    if (!_stricmp(c0.c_str(), "sb")) {
        if (tk.size() >= 2 && (!_stricmp(tk[1].c_str(), "demo") || !_stricmp(tk[1].c_str(), "on"))) {
            ServerBrowserSetDemoMode(true);
            Log("netui: sb demo ON");
        } else if (tk.size() >= 2 && (!_stricmp(tk[1].c_str(), "off") || !_stricmp(tk[1].c_str(), "close"))) {
            ServerBrowserSetDemoMode(false);
            Log("netui: sb demo OFF");
        } else if (tk.size() >= 3 && !_stricmp(tk[1].c_str(), "tab")) {
            ServerBrowserSetTab(atoi(tk[2].c_str()));
            Log("netui: sb tab -> %d", atoi(tk[2].c_str()));
        } else if (tk.size() >= 3 && !_stricmp(tk[1].c_str(), "sort")) {
            ServerBrowserSetSort(atoi(tk[2].c_str()));
            Log("netui: sb sort -> %d", atoi(tk[2].c_str()));
        } else if (tk.size() >= 3 && !_stricmp(tk[1].c_str(), "lang")) {
            g_cfg.english = !_stricmp(tk[2].c_str(), "en") ? 1 : 0;
            Log("netui: sb lang -> %s", g_cfg.english ? "en" : "ru");
        } else if (tk.size() >= 3 && !_stricmp(tk[1].c_str(), "dump")) {
            bool ok = ServerBrowserDumpBmp(tk[2].c_str());
            Log("netui: sb dump %s -> %s", tk[2].c_str(), ok ? "ok" : "FAIL");
        } else {
            Log("netui: sb usage: mp sb demo|off|tab <0..3>|sort <0..5>|lang en|ru|dump <path.bmp>");
        }
        return true;
    }
    if (_stricmp(c0.c_str(), "nui")) return false;

    if (!g_resolved) ResolveFns();
    if (tk.size() >= 3 && !_stricmp(tk[1].c_str(), "swfdump")) {
        SwfDump(tk[2], tk.size() >= 4 ? tk[3] : std::string("C:\\tmp_vr\\swf"));
        return true;
    }
    if (tk.size() >= 3 && !_stricmp(tk[1].c_str(), "petrace")) {
        g_peSeen.clear();
        g_peTraceUntil = GetTickCount() + std::max(100, atoi(tk[2].c_str()));
        Log("netui: petrace for %s ms", tk[2].c_str());
        return true;
    }
    if (tk.size() >= 2 && !_stricmp(tk[1].c_str(), "rows")) {
        for (size_t i = 0; i < g_rows.size(); i++) Log("netui:   row %d: %s", (int)i, U8(g_rows[i].text).c_str());
        Log("netui: %d Find Game rows", (int)g_rows.size());
        return true;
    }
    if (tk.size() >= 2 && !_stricmp(tk[1].c_str(), "srv")) {   // nui srv [list|kick <id>|ban <id>|unban|max n|...]
        std::string c;
        for (size_t i = 2; i < tk.size(); i++) c += (c.empty() ? "" : " ") + tk[i];
        SrvQueue(c.empty() ? "list" : c);
        Log("netui: srv command queued: %s", c.empty() ? "list" : c.c_str());
        return true;
    }
    if (tk.size() >= 3) {
        const std::string& k = tk[1];
        const bool on = tk[2] != "0" && _stricmp(tk[2].c_str(), "off");
        if (!_stricmp(k.c_str(), "online")) g_online = on;
        else if (!_stricmp(k.c_str(), "login")) g_login = on;
        else if (!_stricmp(k.c_str(), "lobby")) {
            g_lobby = on;
            const bool isMap = on && tk[2] != "1" && _stricmp(tk[2].c_str(), "on");
            strncpy_s(g_lobbyMap, isMap ? tk[2].c_str() : "", _TRUNCATE);
        } else Log("netui: unknown switch %s", k.c_str());
    }
    Log("netui: online=%d login=%d lobby=%d%s%s, game thread %lu, lobby kind %d state %s, edit mode %d", g_online, g_login,
        g_lobby, *g_lobbyMap ? " map=" : "", g_lobbyMap, g_gameTid, g_lobbyKind, *g_lobbyState ? g_lobbyState : "-", g_editMode);
    for (int i = 0; i < kFnCount; i++) {
        std::string ps;
        if (g_fn[i])
            for (const Parm& p : Parms(g_fn[i])) {
                char b[160];
                sprintf_s(b, " %s:%s@%d%s", p.name, p.cls, p.off, (p.flags & kCpfReturnParm) ? "(ret)" : (p.flags & kCpfOutParm) ? "(out)" : "");
                ps += b;
            }
        Log("netui:   %s %08X%s", kFns[i].name, (unsigned)g_fn[i], ps.c_str());
    }
    return true;
}

void NetUiOnLobbySync(const VrNetLobbyPkt& lp)
{
    std::lock_guard<std::mutex> lk(g_lobbySyncMu);
    if (g_lobbySyncQ.size() < 16) g_lobbySyncQ.push_back(lp);
    g_lobbySyncPending.store(true, std::memory_order_release);
}
