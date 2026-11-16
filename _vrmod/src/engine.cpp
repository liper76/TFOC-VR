// Finds the engine's global tables by their shape, since TFOC.exe is ASLR-relocated:
//   GNames   - TArray<FNameEntry*> whose entry 0 is "None";
//   GObjects - TArray<UObject*> whose objects start with a vtable inside the exe.
// Logs both and dumps them:
//   tfocvr_names.txt, tfocvr_objects.txt (next to the log). Creating BinariesVR\tfocvr_dump.txt asks for a new dump.
#include "common.h"
#include <stdio.h>
#include <vector>
#include <map>
#include <algorithm>
#include <string>
#include <unordered_map>
#include <mutex>

static uintptr_t g_imgLo, g_imgHi;          // the exe image
static uintptr_t g_dataLo, g_dataHi;        // its .data section (with the zero-filled part)

static bool Rd(uintptr_t a, void* out, size_t n)
{
    // ReadProcessMemory instead of __try: an access violation would first go to dgVoodoo's vectored
    // exception handler, which hung the render thread once the D3D device existed (scans probe bad pointers)
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), (LPCVOID)a, out, n, &got) && got == n;
}
static uint32_t U32(uintptr_t a, bool* ok = nullptr)
{
    uint32_t v = 0;
    bool r = a >= 0x10000 && Rd(a, &v, 4);
    if (ok) *ok = r;
    return r ? v : 0;
}

struct TArr { uintptr_t addr, data; uint32_t num, max; };
static bool ReadArr(uintptr_t a, TArr& t)
{
    uint32_t v[3];
    if (!Rd(a, v, 12)) return false;
    t = { a, v[0], v[1], v[2] };
    return t.data >= 0x10000 && t.num > 0 && t.max >= t.num && t.max <= t.num * 4u + 4096u;
}

// ---- GNames ----
static TArr g_names;
static uint32_t g_nameOff;   // offset of the string inside FNameEntry
static bool g_nameWide;

static bool ReadNameAt(uintptr_t s, bool wide, char* out, int n)
{
    if (!s) return false;
    if (!wide && n > 1) {   // one read up to the end of the page (or n), then character by character
        size_t room = 0x1000 - (s & 0xFFF);
        size_t take = room < (size_t)(n - 1) ? room : (size_t)(n - 1);
        char buf[512];
        if (take <= sizeof buf && Rd(s, buf, take)) {
            for (size_t i = 0; i < take; i++) {
                char c = buf[i];
                out[i] = c;
                if (!c) return i > 0;
                if (c < 0x20 || c > 0x7e) return false;
            }
        }
    }
    for (int i = 0; i < n - 1; i++) {
        uint16_t c = 0;
        if (!Rd(s + (wide ? i * 2 : i), &c, wide ? 2 : 1)) return false;
        out[i] = (char)c;
        if (!c) return i > 0;
        if (c < 0x20 || c > 0x7e) return false;
    }
    out[n - 1] = 0;
    return true;
}

// The names read so far, by index: a name never changes once made, and reading one is a ReadProcessMemory call per
// character - FindObject going through every object's path that way stalled the game for seconds per lookup.
static std::unordered_map<uint32_t, std::string> g_nameCache;
static SRWLOCK g_nameLock = SRWLOCK_INIT;

static bool NameStr(uint32_t idx, char* out, int n)
{
    if (n <= 0) return false;
    AcquireSRWLockShared(&g_nameLock);
    auto it = g_nameCache.find(idx);
    bool cached = it != g_nameCache.end();
    if (cached) strncpy_s(out, n, it->second.c_str(), _TRUNCATE);
    ReleaseSRWLockShared(&g_nameLock);
    if (cached) return true;
    if (g_names.addr) {   // the table moves to a new buffer as it grows; the old one is freed
        TArr t;
        if (ReadArr(g_names.addr, t)) g_names = t;
    }
    if (!g_names.data || idx >= g_names.num) return false;
    uintptr_t e = U32(g_names.data + idx * 4);
    char full[256];
    if (!e || !ReadNameAt(e + g_nameOff, g_nameWide, full, sizeof full)) return false;
    AcquireSRWLockExclusive(&g_nameLock);
    g_nameCache.emplace(idx, full);
    ReleaseSRWLockExclusive(&g_nameLock);
    strncpy_s(out, n, full, _TRUNCATE);
    return true;
}

static bool FindNames()
{
    for (uintptr_t a = g_dataLo; a + 12 <= g_dataHi; a += 4) {
        TArr t;
        if (!ReadArr(a, t) || t.num < 1000 || t.num > 4000000) continue;
        uintptr_t e0 = U32(t.data), e1 = U32(t.data + 4);
        if (!e0 || !e1) continue;
        for (uint32_t off = 0; off <= 0x20; off += 4)
            for (int w = 0; w < 2; w++) {
                char s0[16], s1[64];
                if (!ReadNameAt(e0 + off, w != 0, s0, sizeof s0) || strcmp(s0, "None")) continue;
                if (!ReadNameAt(e1 + off, w != 0, s1, sizeof s1)) continue;
                g_names = t; g_nameOff = off; g_nameWide = w != 0;
                Log("engine: GNames at exe+%X (data %08X, %u names), string at entry+%X, %s; name 1 = %s",
                    (unsigned)(a - g_imgLo), (unsigned)t.data, t.num, off, w ? "wide" : "ansi", s1);
                return true;
            }
    }
    return false;
}

// ---- GObjects ----
// High Moon packed the UObject header (0x30 bytes in all); decoded at the main menu for all ~70k objects:
//   +0x04 Name: FName = name index << 14 | number (number 0 = none, n = "_<n-1>")
//   +0x14 (archetype index + 1) << 13 | (class id + 2); class = g_classTab[+0x14 & 0x1FFF], a static array in .data
//   +0x18 own index + 1 in the low 18 bits
//   +0x24 (outer index + 1) << 4; the low 4 bits are something else
// A UClass keeps its own class id at +0x164.
static const int kOffName = 0x04, kOffClass = 0x14, kOffIndex = 0x18, kOffOuter = 0x24;
static const uint32_t kIndexMask = 0x3FFFF;
static const uint32_t kClassTabRva = 0x15465C4;   // checked at startup: entry 3 must be the class "Class"
static TArr g_objs;
static uintptr_t g_classTab;

static bool IsObj(uintptr_t o)
{
    bool ok;
    uint32_t vt = U32(o, &ok);
    return ok && vt >= g_imgLo && vt < g_imgHi;
}

static bool FindObjects()
{
    for (uintptr_t a = g_dataLo; a + 12 <= g_dataHi; a += 4) {
        TArr t;
        if (!ReadArr(a, t) || t.num < 5000 || t.num > 4000000 || a == g_names.addr) continue;
        int seen = 0;
        bool good = true;
        for (uint32_t i = 0; i < t.num && seen < 256 && good; i++) {
            uintptr_t o = U32(t.data + i * 4);
            if (!o) continue;
            seen++;
            good = IsObj(o) && (U32(o + kOffIndex) & kIndexMask) == ((i + 1) & kIndexMask);
        }
        if (!good || seen < 64) continue;
        g_objs = t;
        Log("engine: GObjects at exe+%X (data %08X, %u objects), index+1 in the low 18 bits of +%X",
            (unsigned)(a - g_imgLo), (unsigned)t.data, t.num, kOffIndex);
        return true;
    }
    return false;
}

static void RefreshObjs()
{
    TArr t;
    if (g_objs.addr && ReadArr(g_objs.addr, t)) g_objs = t;   // reallocated as it grows
}

uint32_t ObjCount() { RefreshObjs(); return g_objs.num; }

uintptr_t ObjAt(uint32_t i)
{
    // GObjects moves to a new buffer as it grows (level loads): re-read its header now and then
    static DWORD last;
    DWORD now = GetTickCount();
    if (now - last > 50) { last = now; RefreshObjs(); }
    TArr t = g_objs;
    return i < t.num ? U32(t.data + i * 4) : 0;
}

uintptr_t ObjClass(uintptr_t o)
{
    return o && g_classTab ? U32(g_classTab + (U32(o + kOffClass) & 0x1FFF) * 4) : 0;
}

// A run of GObjects at once (one read for the pointers): each object and its class id (0xFFFF for none). For scans
// that must stay cheap: a class id is one read per object, its class (ClassById) is cached by the caller.
uint32_t ObjRun(uint32_t first, uint32_t count, uintptr_t* objs, uint16_t* classIds)
{
    TArr t = g_objs;
    if (first >= t.num) return 0;
    count = std::min(count, t.num - first);
    if (!Rd(t.data + first * 4, objs, count * 4)) return 0;
    for (uint32_t i = 0; i < count; i++) {
        bool ok = false;
        uint32_t v = objs[i] ? U32(objs[i] + kOffClass, &ok) : 0;
        classIds[i] = ok && g_classTab ? (uint16_t)(v & 0x1FFF) : 0xFFFF;
    }
    return count;
}

uintptr_t ClassById(uint16_t id) { return id < 0x2000 && g_classTab ? U32(g_classTab + id * 4) : 0; }

uintptr_t ObjOuter(uintptr_t o)
{
    uint32_t v = o ? U32(o + kOffOuter) >> 4 : 0;
    return v ? ObjAt(v - 1) : 0;
}

uintptr_t ObjArchetype(uintptr_t o)
{
    uint32_t v = o ? U32(o + kOffClass) >> 13 : 0;
    return v ? ObjAt(v - 1) : 0;
}

bool ObjName(uintptr_t o, char* out, int n)
{
    uint32_t f = o ? U32(o + kOffName) : 0;
    if (!NameStr(f >> 14, out, n)) return false;
    if (f & 0x3FFF) {
        size_t l = strlen(out);
        _snprintf_s(out + l, n - l, _TRUNCATE, "_%u", (f & 0x3FFF) - 1);   // (truncated: sprintf_s would end the process)
    }
    return true;
}

bool ObjPath(uintptr_t o, char* out, int n)
{
    uintptr_t chain[16];
    int k = 0;
    for (uintptr_t x = o; x && k < 16; x = ObjOuter(x)) chain[k++] = x;
    out[0] = 0;
    for (int i = k - 1; i >= 0; i--) {
        size_t l = strlen(out);
        if (l + 2 >= (size_t)n) return false;   // (no room left: the path is cut off here)
        if (l) { out[l++] = '.'; out[l] = 0; }
        if (!ObjName(chain[i], out + l, n - (int)l)) return false;
    }
    return k > 0;
}

// Goes through all objects (~70000 at the menu, more in a level) comparing each one's own name (one read of its
// header, the name from the cache) with the path's last part first; only those go on to the whole path.
static uintptr_t FindObjectScan(const char* path, uintptr_t cls);
uintptr_t FindObject(const char* path, uintptr_t cls)
{
    DWORD t0 = GetTickCount();
    uintptr_t o = FindObjectScan(path, cls);
    DWORD ms = GetTickCount() - t0;
    if (ms > 100) Log("engine: looking up %s took %lu ms (%s)", path, ms, o ? "found" : "not found");
    return o;
}

static uintptr_t FindObjectScan(const char* path, uintptr_t cls)
{
    RefreshObjs();
    TArr t = g_objs;
    if (!t.data || !t.num) return 0;
    bool full = strchr(path, '.') != nullptr;
    const char* last = strrchr(path, '.');
    last = last ? last + 1 : path;
    std::vector<uint32_t> objs(t.num);
    if (!Rd(t.data, objs.data(), t.num * 4)) return 0;
    std::vector<uint32_t> classTab;
    if (cls && g_classTab) {
        classTab.resize(0x2000);
        if (!Rd(g_classTab, classTab.data(), classTab.size() * 4)) classTab.clear();
    }
    char s[512];
    for (uint32_t i = 0; i < t.num; i++) {
        uintptr_t o = objs[i];
        uint32_t h[6];   // the header up to the class: +0x04 name, +0x14 class
        if (!o || !Rd(o, h, sizeof h)) continue;
        if (cls) {
            uintptr_t c = classTab.empty() ? ObjClass(o) : classTab[h[kOffClass / 4] & 0x1FFF];
            if (c != cls) continue;
        }
        uint32_t f = h[kOffName / 4];
        if (!NameStr(f >> 14, s, sizeof s)) continue;
        if (f & 0x3FFF) {
            size_t l = strlen(s);
            sprintf_s(s + l, sizeof s - l, "_%u", (f & 0x3FFF) - 1);
        }
        if (strcmp(s, last)) continue;
        if (!full || (ObjPath(o, s, sizeof s) && !strcmp(s, path))) return o;
    }
    return 0;
}

// UStruct::SuperField is not decoded yet, so walk the archetypes of the class default objects instead:
// Default__X has Default__<parent of X> as its archetype.
// [VR] Each step's Default__ lookup goes through all objects (~100000 in a level, a few ms each): a class not the one
// asked for walked its whole parent chain that way at every call. weapons.cpp asks every frame whether the vehicle
// form is the car's (the nitro): the plane's and the helicopter's forms are not, and their chains took ~100 ms a frame
// (user, 2026-11-16: "very low fps in the jet form"; headset log: 8 game frames a second, "slow mod step weapons
// 104 ms" all the time in vehicle form). Now each class's parent is looked up once and kept (with the class's name,
// checked at each use: an address taken over by another object is looked up again).
static std::mutex g_parentMutex;
static std::unordered_map<uintptr_t, std::pair<uint32_t, uintptr_t>> g_parentOf;   // class -> (its FName, its parent)

static uintptr_t ClassParent(uintptr_t c)
{
    bool ok = false;
    uint32_t name = U32(c + kOffName, &ok);
    if (!ok) return 0;
    {
        std::lock_guard<std::mutex> lock(g_parentMutex);
        auto it = g_parentOf.find(c);
        if (it != g_parentOf.end() && it->second.first == name) return it->second.second;
    }
    char n[256], d[300];
    if (!ObjName(c, n, sizeof n)) return 0;
    sprintf_s(d, "Default__%s", n);
    uintptr_t def = FindObject(d, c);
    uintptr_t arch = def ? ObjArchetype(def) : 0;
    uintptr_t parent = arch ? ObjClass(arch) : 0;
    std::lock_guard<std::mutex> lock(g_parentMutex);
    if (g_parentOf.size() > 4096) g_parentOf.clear();
    g_parentOf[c] = { name, parent };
    return parent;
}

bool IsA(uintptr_t o, uintptr_t cls)
{
    uintptr_t c = ObjClass(o);
    for (int g = 0; c && g < 64; g++) {
        if (c == cls) return true;
        uintptr_t p = ClassParent(c);
        if (p == c) return false;
        c = p;
    }
    return false;
}

// UProperty in this build: +0x30 packs ArrayDim (bits 0-9), ElementSize (bits 10-19) and Offset (bits 20-31),
// e.g. TnPlayerInput: two bytes at 0x1C0/0x1C1, then the bools' dword at 0x1C4, an FString (size 12) at 0x1CC;
// a UBoolProperty's BitMask is at +0x40.
int PropOffset(const char* path, uint32_t* boolMask)
{
    uintptr_t p = FindObject(path);
    if (!p) return -1;
    if (boolMask) *boolMask = U32(p + 0x40);
    return (int)(U32(p + 0x30) >> 20);
}

uint32_t ReadU32(uintptr_t a, bool* ok) { return U32(a, ok); }

bool FNameStr(uint32_t f, char* out, int n)
{
    if (!NameStr(f >> 14, out, n)) return false;
    if (f & 0x3FFF) {
        size_t l = strlen(out);
        _snprintf_s(out + l, n - l, _TRUNCATE, "_%u", (f & 0x3FFF) - 1);
    }
    return true;
}

static bool FindClassTable()
{
    g_classTab = g_imgLo + kClassTabRva;
    uintptr_t c = U32(g_classTab + 3 * 4);
    char n[64] = "";
    uintptr_t cc = ObjClass(c);
    bool named = ObjName(c, n, sizeof n);
    if (!c || cc != c || !named || strcmp(n, "Class")) {
        static int said;
        if (said++ % 30 == 0)
            Log("engine: the class table at exe+%X does not hold the class Class yet (entry %08X, its class %08X, name %s)",
                kClassTabRva, (unsigned)c, (unsigned)cc, named ? n : "?");
        g_classTab = 0;
        return false;
    }
    Log("engine: class table at exe+%X", kClassTabRva);
    return true;
}

static void Dump(const char* why)
{
    std::wstring dir = ModDir();
    TArr t;
    if (ReadArr(g_names.addr, t)) g_names = t;   // both tables are reallocated as they grow
    RefreshObjs();
    // the files (9 MB) only when asked: [Debug] Dumps=1, a test run, or BinariesVR	focvr_dump.txt
    bool files = g_cfg.debugDumps || getenv("TFOCVR_OFFSCREEN") || !strcmp(why, "request");
    FILE* f = files ? _wfopen((dir + L"tfocvr_names.txt").c_str(), L"w") : nullptr;
    if (f) {
        char s[256];
        for (uint32_t i = 0; i < g_names.num; i++)
            if (NameStr(i, s, sizeof s)) fprintf(f, "%u %s\n", i, s);
        fclose(f);
    }
    std::map<uintptr_t, int> classes;
    uint32_t live = 0, badIndex = 0;
    f = files ? _wfopen((dir + L"tfocvr_objects.txt").c_str(), L"w") : nullptr;
    if (f) {
        fprintf(f, "# index address vtableRVA class path\n");
        for (uint32_t i = 0; i < g_objs.num; i++) {
            uintptr_t o = ObjAt(i);
            if (!o) continue;
            live++;
            if ((U32(o + kOffIndex) & kIndexMask) != ((i + 1) & kIndexMask)) badIndex++;
            uintptr_t c = ObjClass(o);
            classes[c]++;
            char cn[128] = "?", path[512] = "?";
            ObjName(c, cn, sizeof cn);
            ObjPath(o, path, sizeof path);
            fprintf(f, "%u %08X %06X %s %s\n", i, (unsigned)o, (unsigned)(U32(o) - g_imgLo), cn, path);
        }
        fclose(f);
    }
    std::vector<std::pair<int, uintptr_t>> top;
    for (auto& v : classes) top.push_back({ v.second, v.first });
    std::sort(top.rbegin(), top.rend());
    std::string s;
    for (size_t i = 0; i < top.size() && i < 6; i++) {
        char b[160], n[128] = "?";
        ObjName(top[i].second, n, sizeof n);
        sprintf_s(b, "%s x%d, ", n, top[i].first);
        s += b;
    }
    Log("engine: dump (%s): %u names, %u live objects of %u (%u with a wrong index), %u classes; most common: %s",
        why, g_names.num, live, g_objs.num, badIndex, (unsigned)classes.size(), s.c_str());
}

static DWORD WINAPI ScanThread(LPVOID)
{
    DWORD t0 = GetTickCount();
    while (!FindNames()) {
        if (GetTickCount() - t0 > 120000) { Log("engine: GNames not found in 120 s"); return 0; }
        Sleep(500);
    }
    while (!FindObjects()) {
        if (GetTickCount() - t0 > 180000) { Log("engine: GObjects not found in 180 s"); return 0; }
        Sleep(1000);
    }
    while (!FindClassTable() && GetTickCount() - t0 < 240000) Sleep(2000);
    Dump("startup");
    bool dumped60 = false;
    std::wstring req = ModDir() + L"tfocvr_dump.txt";
    for (;;) {
        Sleep(1000);
        if (!dumped60 && GetTickCount() - t0 > 60000) { dumped60 = true; Dump("60 s"); }
        if (GetFileAttributesW(req.c_str()) != INVALID_FILE_ATTRIBUTES) { DeleteFileW(req.c_str()); Dump("request"); }
    }
}

void EngineScanStart()
{
    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    g_imgLo = (uintptr_t)base;
    g_imgHi = g_imgLo + nt->OptionalHeader.SizeOfImage;
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++)
        if (!memcmp(sec[i].Name, ".data", 6)) {
            g_dataLo = g_imgLo + sec[i].VirtualAddress;
            g_dataHi = g_dataLo + sec[i].Misc.VirtualSize;
        }
    if (!g_dataLo) { Log("engine: no .data section"); return; }
    CloseHandle(CreateThread(nullptr, 0, ScanThread, nullptr, 0, nullptr));
}
