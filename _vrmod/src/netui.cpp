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
#include "net.h"
#include "netui.h"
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
};
const char* const kBindingClasses[] = {
    "TnOnlineActionScriptBinding", "TnAccountActionScriptBinding", "HmDataStoreActionScriptBinding",
    "TnGameReplicationInfoLobby",   // (TransGame, as the bindings)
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

// ---- Russian texts (\u escapes: the sources aren't compiled as UTF-8) ----
const wchar_t* const kTxtRefresh = L"\u041E\u0431\u043D\u043E\u0432\u0438\u0442\u044C \u0441\u043F\u0438\u0441\u043E\u043A \u0441\u0435\u0440\u0432\u0435\u0440\u043E\u0432";
const wchar_t* const kTxtSearching = L"\u041F\u043E\u0438\u0441\u043A \u0441\u0435\u0440\u0432\u0435\u0440\u043E\u0432...";
const wchar_t* const kTxtDirect = L"\u041F\u043E\u0434\u043A\u043B\u044E\u0447\u0438\u0442\u044C\u0441\u044F \u043F\u043E IP: ";
const wchar_t* const kTxtFilter = L"\u0424\u0438\u043B\u044C\u0442\u0440 \u0441\u0435\u0440\u0432\u0435\u0440\u043E\u0432: ";
const wchar_t* const kTxtAll = L"\u0432\u0441\u0435";
const wchar_t* const kTxtSaved = L"\u0441\u043E\u0445\u0440\u0430\u043D\u0451\u043D\u043D\u044B\u0435";
const wchar_t* const kTxtDm = L"\u0411\u043E\u0439 \u043D\u0430\u0441\u043C\u0435\u0440\u0442\u044C";
const wchar_t* const kTxtBrut = L"\u0411\u0440\u0443\u0442\u0438\u043A\u0443\u0441 1 \u043F\u0440\u043E\u0442\u0438\u0432 4";
const wchar_t* const kTxtMap = L"\u041A\u0430\u0440\u0442\u0430";
const wchar_t* const kTxtDmRules = L"\u041A\u0430\u0436\u0434\u044B\u0439 \u0441\u0430\u043C \u0437\u0430 \u0441\u0435\u0431\u044F: \u043F\u043E\u0431\u0435\u0436\u0434\u0430\u0435\u0442 \u0438\u0433\u0440\u043E\u043A \u0441 \u043D\u0430\u0438\u0431\u043E\u043B\u044C\u0448\u0438\u043C \u0447\u0438\u0441\u043B\u043E\u043C \u0443\u0431\u0438\u0439\u0441\u0442\u0432.";
// Find Game's descriptions (under the selected row)
const wchar_t* const kTxtDescServer = L"\u041F\u043E\u0434\u043A\u043B\u044E\u0447\u0438\u0442\u044C\u0441\u044F \u043A \u0441\u0435\u0440\u0432\u0435\u0440\u0443 ";
const wchar_t* const kTxtDescSteam = L"\u0421\u0435\u0440\u0432\u0435\u0440 \u0432 Steam: \u043F\u043E\u0434\u043A\u043B\u044E\u0447\u0435\u043D\u0438\u0435 \u0447\u0435\u0440\u0435\u0437 Steam.";
const wchar_t* const kTxtDescRefresh = L"\u0418\u0441\u043A\u0430\u0442\u044C \u0441\u0435\u0440\u0432\u0435\u0440\u044B \u0432 Steam, \u0432 \u043B\u043E\u043A\u0430\u043B\u044C\u043D\u043E\u0439 \u0441\u0435\u0442\u0438 \u0438 \u0432 \u0441\u043E\u0445\u0440\u0430\u043D\u0451\u043D\u043D\u043E\u043C \u0441\u043F\u0438\u0441\u043A\u0435.";
const wchar_t* const kTxtDescDirect = L"\u041F\u043E\u0434\u043A\u043B\u044E\u0447\u0438\u0442\u044C\u0441\u044F \u043A \u0430\u0434\u0440\u0435\u0441\u0443 \u0438\u0437 tfocvr.ini ([Network] NetDirectAddr).";
const wchar_t* const kTxtDescFilter = L"\u041A\u0430\u043A\u0438\u0435 \u0441\u0435\u0440\u0432\u0435\u0440\u044B \u043F\u043E\u043A\u0430\u0437\u044B\u0432\u0430\u0442\u044C: \u0432\u0441\u0435, Steam, LAN \u0438\u043B\u0438 \u0441\u043E\u0445\u0440\u0430\u043D\u0451\u043D\u043D\u044B\u0435.";
const wchar_t* const kTxtBrutRules = L"\u041E\u0434\u0438\u043D \u0438\u0433\u0440\u043E\u043A - \u0411\u0440\u0443\u0442\u0438\u043A\u0443\u0441, \u0447\u0435\u0442\u0432\u0435\u0440\u043E \u043E\u0445\u043E\u0442\u043D\u0438\u043A\u043E\u0432 \u043F\u0440\u043E\u0442\u0438\u0432 \u043D\u0435\u0433\u043E.";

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
    if (found == kFnCount) g_resolved = true;
}

DWORD WINAPI ResolveThread(void*)
{
    for (int t = 0; t < 1200 && !g_resolved; t++) {   // up to 10 minutes
        Sleep(500);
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
    for (uint32_t i = 0, n = ObjCount(); i < n; i++) {
        const uintptr_t x = ObjAt(i);
        if (!x || ObjClass(x) != cls) continue;
        if (byId ? (int)ReadU32(x + offId) != id : _stricmp(ReadFStr((const uint8_t*)(x + offFile)).c_str(), pkg.c_str()))
            continue;
        if (byId) pkg = ReadFStr((const uint8_t*)(x + offFile));
        else id = (int)ReadU32(x + offId);
        return true;
    }
    return false;
}
int NativeMapId(const std::string& pkg)
{
    int id = -1;
    std::string p = pkg;
    return NativeMapFind(id, p, false) ? id : -1;
}
std::string NativeMapPkg(int id)
{
    std::string p;
    return NativeMapFind(id, p, true) ? p : std::string();
}

// <CurrentGame:MapCompatibilityTag> of the game view: the maps' CompatibleGameTypes hold SV, TDM, DOM, CTF, HH
// (BRUT: OnBossMapTypes adds it to the boss maps')
std::string MapCompatTag(int mode)
{
    const std::string t = NetModeTag(mode);
    return t == "DM" ? "TDM" : t;   // Deathmatch: played on the team modes' maps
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

void LobbyWatch()
{
    const DWORD now = GetTickCount();
    if ((int)(now - g_nextWatch) < 0) return;
    g_nextWatch = now + 250;
    if (g_lobbyGame && (!IsLiveObject(g_lobbyGame) || ObjClass(g_lobbyGame) != g_lobbyCls)) {
        Log("netui: lobby game gone");
        g_lobbyGame = 0;
        g_watchUntil = 0;   // left the lobby map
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
        RefreshServers();   // Find Game lists what this finds
    }
}

// ---- Find Game: our servers as the playlist rows ----
enum RowKind { kRowServer, kRowRefresh, kRowDirect, kRowFilter };
struct Row {
    RowKind kind; std::string id; std::wstring text; std::string modeTag; int players = 0; std::wstring desc;
    std::wstring who;   // a join's target, as its row says it waits / got no answer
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
const wchar_t* const kTxtJoining = L"\x041F\x043E\x0434\x043A\x043B\x044E\x0447\x0435\x043D\x0438\x0435: ";
const wchar_t* const kTxtNoAnswer = L"\x041D\x0435\x0442 \x043E\x0442\x0432\x0435\x0442\x0430: ";
const wchar_t* const kTxtDescNoAnswer = L"\x0421\x0435\x0440\x0432\x0435\x0440 \x043D\x0435 \x043E\x0442\x0432\x0435\x0442\x0438\x043B \x0437\x0430 25 \x0441: \x043F\x043E\x0434\x043A\x043B\x044E\x0447\x0435\x043D\x0438\x0435 \x043E\x0442\x043C\x0435\x043D\x0435\x043D\x043E.";

std::vector<Row> MakeRows()
{
    NetUiState st = NetGetUiState();
    if (!st.busy) g_searching = false;
    std::vector<Row> rows;
    for (const NetServerEntry& s : st.servers) {
        if (st.serverFilter == 1 && s.source != kSrvSteam) continue;
        if (st.serverFilter == 2 && s.source != kSrvLan) continue;
        if (st.serverFilter == 3 && s.source != kSrvSaved) continue;
        // as the game splits them: Escalation's lobby lists the Escalation servers, Multiplayer's the others
        // (a server that hasn't told its mode: both)
        if (!s.mode.empty() && !_stricmp(s.mode.c_str(), "SV") != (g_lobbyKind == 2)) continue;
        if ((int)rows.size() >= 40) break;
        Row r;
        r.kind = kRowServer;
        r.id = s.id;
        r.modeTag = s.mode;
        r.players = s.players;
        std::wstring t = W(s.name.empty() ? s.address : s.name);
        const std::wstring mm = NetFormatServerModeMap(s.mode, s.map, s.address, false);
        if (!mm.empty()) t += L"  -  " + mm;
        wchar_t tail[48] = L"";
        if (s.maxPlayers > 0) swprintf_s(tail, L"  %d/%d", s.players, s.maxPlayers);
        t += tail;
        if (s.pingMs >= 0) { swprintf_s(tail, L"  %d ms", s.pingMs); t += tail; }
        r.text = t;
        r.desc = s.address.empty() ? std::wstring(kTxtDescSteam) : kTxtDescServer + W(s.address);
        r.who = W(s.name.empty() ? s.address : s.name);
        rows.push_back(r);
    }
    rows.push_back({ kRowRefresh, "", g_searching ? kTxtSearching : kTxtRefresh, "", 0, kTxtDescRefresh });
    const std::wstring direct = W(g_cfg.netDirectAddr[0] ? g_cfg.netDirectAddr : "127.0.0.1:7777");
    rows.push_back({ kRowDirect, "", kTxtDirect + direct, "", 0, kTxtDescDirect, direct });
    const wchar_t* fl = st.serverFilter == 1 ? L"Steam" : st.serverFilter == 2 ? L"LAN" : st.serverFilter == 3 ? kTxtSaved : kTxtAll;
    rows.push_back({ kRowFilter, "", std::wstring(kTxtFilter) + fl, "", 0, kTxtDescFilter });
    const bool failed = g_joinFailUntil && (int)(GetTickCount() - g_joinFailUntil) < 0;
    for (Row& r : rows)
        if (g_joinRowSet && (g_pendSince || failed) && r.kind == g_joinKind && r.id == g_joinId) {
            r.text = (g_pendSince ? kTxtJoining : kTxtNoAnswer) + r.who + (g_pendSince ? L"..." : L"");
            if (!g_pendSince) r.desc = kTxtDescNoAnswer;
        }
    return rows;
}

void BuildRows() { g_rows = MakeRows(); }

bool SameRows(const std::vector<Row>& a, const std::vector<Row>& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (a[i].kind != b[i].kind || a[i].id != b[i].id || a[i].text != b[i].text || a[i].modeTag != b[i].modeTag) return false;
    return true;
}

void RefreshServers()
{
    g_searching = true;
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

void FindGameWatch()
{
    const DWORD now = GetTickCount();
    if (g_escFind) {
        g_escFind = false;
        void* view = LobbyView();
        Log("netui: Escalation Find Game -> our server list%s", view && OpenPlaylists(view) ? "" : " - failed");
    }
    if (g_fgFocus >= 0 && (g_fgCounted || (int)(now - g_fgFocusUntil) > 0)) {
        char path[160], item[32];
        sprintf_s(item, "listItem%d_mc", g_fgFocus);
        sprintf_s(path, "%s.currentFocus", kPlaylistsMenu);
        void* view = g_fgCounted ? LobbyView() : nullptr;
        Log("netui: Find Game focus back on row %d%s", g_fgFocus, view && GfxSetText(view, path, item) ? "" : " - failed");
        g_fgFocus = -1;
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
    if (r.kind == kRowServer || r.kind == kRowDirect) {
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
    }
}

// ---- joins: a connection the server doesn't answer is cancelled ----
// ClientTravel to an address leaves the engine's GameEngine.GPendingLevel (a NetPendingLevel) until the server
// answers; with nothing listening at the address it stays there ~60 s (the engine's own connect timeout) with no
// message, the menu just sits. After kJoinWaitMs it gets the "cancel" console command (GameEngine::Exec:
// CancelPending; through the Scaleform debug binding, engine.cpp EngineDebugConsoleCommand - this build has no
// Actor.ConsoleCommand), net.cpp's status says so and Find Game's row that started it reads "no answer".
// net.cpp's joins (Find Game, the VR menu, "mp join") start it.
constexpr DWORD kJoinWaitMs = 25000;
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
    if (!EngineDebugConsoleCommand("cancel")) Log("netui: the cancel didn't run: the engine gives up by itself in ~60 s");
    g_pendSince = 0;
    g_joinFailUntil = now + 20000;
    g_joinNext = now + 1000;
    NetJoinFailed();
}

// ---- Private Game: the game modes list + ours, the host settings' map row ----
int g_nativeModes = -1;      // the game's own GameModes rows (4: TDM DOM CTF HH)
struct ExtraMode { const char* tag; const wchar_t* const* name; const wchar_t* const* rules; };
const ExtraMode kExtraModes[] = { { "DM", &kTxtDm, &kTxtDmRules }, { "BRUT", &kTxtBrut, &kTxtBrutRules } };
constexpr int kExtraModeCount = sizeof kExtraModes / sizeof kExtraModes[0];

const ExtraMode* ExtraByTag(const std::string& tag)
{
    for (const ExtraMode& e : kExtraModes)
        if (!_stricmp(e.tag, tag.c_str())) return &e;
    return nullptr;
}

enum Coll { kCollNone, kCollPlaylists, kCollGameModes, kCollMapPick };
Coll CollOf(const std::string& m)
{
    if (ContainsCI(m, "<TnMenuItems:") && ContainsCI(m, "Playlists>")) return kCollPlaylists;
    if (!_stricmp(m.c_str(), "<TnMenuItems:GameModes>")) return g_lobbyKind == 2 ? kCollNone : kCollGameModes;
    if (g_editMode >= 0 && !_stricmp(m.c_str(), "<TnGameSettings:MapSelectionMethod>")) return kCollMapPick;
    return kCollNone;
}

std::wstring MapLabel(int mode, int i) { return NetMapLabel(mode, i, false); }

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
    const Coll c = CollOf(StrArg(kFnRowCount, parms));
    const Parm* ret = FnRet(kFnRowCount);
    if (c == kCollNone || !ret) return false;
    NetCallOrigProcessEvent(obj, func, parms, result);
    NoteLobbyBinding(obj);
    int* n = (int*)((uint8_t*)parms + ret->off);
    if (c == kCollPlaylists) { BuildRows(); *n = (int)g_rows.size(); g_fgCounted = true; }
    else if (c == kCollGameModes) { g_nativeModes = *n; *n += kExtraModeCount; }
    else if (c == kCollMapPick) *n = NetUiMapCount(g_editMode);
    return true;
}

bool OnRowEnabled(void* obj, void* func, void* parms, void* result)
{
    const Coll c = CollOf(StrArg(kFnRowEnabled, parms));
    const Parm* ret = FnRet(kFnRowEnabled);
    const Parm* rp = FnParm(kFnRowEnabled, nullptr, "IntProperty");
    if (c == kCollNone || !ret || !rp) return false;
    const int row = *(int*)((uint8_t*)parms + rp->off);
    const bool ours = c != kCollGameModes || row >= g_nativeModes;
    {
        RowSwap sw(parms, rp, ours);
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
    if (ret && tp && IsBossView() && !_stricmp(m.c_str(), "<TnMenuItems:Maps>")) {
        char t[64] = "";
        FNameStr(*(uint32_t*)((uint8_t*)parms + tp->off), t, sizeof t);
        return !_stricmp(t, "CompatibleGameTypes") && OnBossMapTypes(obj, func, parms, result, ret, tp);
    }
    if (c == kCollNone || !ret || !rp || !tp) return false;
    const int row = *(int*)((uint8_t*)parms + rp->off);
    char tag[64] = "";
    FNameStr(*(uint32_t*)((uint8_t*)parms + tp->off), tag, sizeof tag);
    const bool ours = c != kCollGameModes || row >= g_nativeModes;
    {
        RowSwap sw(parms, rp, ours);
        NetCallOrigProcessEvent(obj, func, parms, result);
    }
    if (!ours) return true;
    auto set = [&](const std::wstring& t) { SetRetStr(parms, ret, t); };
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
        if (e < 0 || e >= kExtraModeCount) return true;
        if (!_stricmp(tag, "FriendlyName") || !_stricmp(tag, "DisplayName")) set(*kExtraModes[e].name);
        else if (!_stricmp(tag, "SettingsConfigName") || !_stricmp(tag, "GameModeTag")) set(W(kExtraModes[e].tag));
        else if (!_stricmp(tag, "Description")) set(*kExtraModes[e].rules);
        else if (s_unknown.find(std::string("gm.") + tag + ";") == std::string::npos) {
            s_unknown += std::string("gm.") + tag + ";";
            Log("netui: game modes list reads column '%s' (left the game's row 0 value)", tag);
        }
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
        SetRetStr(parms, ret, modeName ? NetModeLabel(g_viewMode, false) : W(tag));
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
    const bool mapPick = !_stricmp(m.c_str(), "<TnGameSettings:MapSelectionMethod>");
    if (!mapPick && !rules) return false;
    NetCallOrigProcessEvent(obj, func, parms, result);
    auto set = [&](const std::wstring& t) { SetRetStr(parms, ret, t); };
    if (mapPick) set(MapLabel(g_editMode, CurrentMap(g_editMode)));
    else
        for (const ExtraMode& e : kExtraModes)
            if (NetUiModeByTag(e.tag) == g_editMode) set(*e.rules);
    return true;
}

bool OnWriteValue(void* obj, void* func, void* parms, void* result)
{
    const std::string m = StrArg(kFnWriteValue, parms);
    if (g_editMode < 0 || _stricmp(m.c_str(), "<TnGameSettings:MapSelectionMethod>")) return false;
    const Parm* ap = FnParm(kFnWriteValue, "Arg");
    if (!ap) return false;
    const std::wstring raw = ArgStrW(parms, ap), val = UnAnsi(raw);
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
    if (CollOf(StrArg(kFnColHeader, parms)) != kCollMapPick) return false;
    const Parm* ret = FnRet(kFnColHeader);
    if (!ret) return false;
    NetCallOrigProcessEvent(obj, func, parms, result);
    SetRetStr(parms, ret, kTxtMap);
    return true;
}

bool OnEditGameMode(void* obj, void* func, void* parms, void* result)
{
    const Parm* sp = FnParm(kFnEditGameMode, nullptr, "StrProperty");
    if (!sp) return false;
    const std::string tag = ReadFStr((const uint8_t*)parms + sp->off);
    g_editMode = NetUiModeByTag(tag.c_str());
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

}  // namespace

void NativeUiStart()
{
    g_gameTid = MainThreadId();
    Log("netui: game thread %lu", g_gameTid);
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
    if (g_inPump || (!g_pending && !g_watchUntil && !g_joinWatchUntil && !g_gameView) || GetCurrentThreadId() != g_gameTid)
        return;
    g_inPump = true;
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
    if (g_lobbyGame && IsTickFn(func)) FindGameWatch();   // (no ActionScript runs)
    g_inPump = false;
}

void NativeUiNoteJoin()
{
    const DWORD t = GetTickCount() + 60000;
    g_joinWatchUntil = t ? t : 1;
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
        std::wstring v = ArgStrW(parms, ret);
        if (v.find(L"MapSelectionMethod") == std::wstring::npos) {
            v += v.empty() ? L"MapSelectionMethod" : L",MapSelectionMethod";
            SetRetStr(parms, ret, v);
            Log("netui: host settings: map row added (mode %d)", g_editMode);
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
    case kFnReadValue: return lobbyUi && OnReadValue(obj, func, parms, result);
    case kFnWriteValue: return lobbyUi && OnWriteValue(obj, func, parms, result);
    case kFnColHeader: return lobbyUi && OnColHeader(obj, func, parms, result);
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
