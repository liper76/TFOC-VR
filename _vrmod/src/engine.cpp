// Finds the engine's global tables by their shape, since TFOC.exe is ASLR-relocated:
//   GNames   - TArray<FNameEntry*> whose entry 0 is "None";
//   GObjects - TArray<UObject*> whose objects start with a vtable inside the exe.
// Logs both and dumps them:
//   tfocvr_names.txt, tfocvr_objects.txt (next to the log). Creating BinariesVR\tfocvr_dump.txt asks for a new dump.
#include "common.h"
#include "net.h"
#include "bossmode.h"
#include "customchar.h"
#include "MinHook.h"
#include <stdio.h>
#include <vector>
#include <map>
#include <algorithm>
#include <string>
#include <unordered_map>
#include <mutex>
#include <atomic>
#include <math.h>

static uintptr_t g_imgLo, g_imgHi;          // the exe image
static uintptr_t g_dataLo, g_dataHi;        // its .data section (with the zero-filled part)

static bool Rd(uintptr_t a, void* out, size_t n)
{
    // ReadProcessMemory instead of __try: an access violation would first go to dgVoodoo's vectored
    // exception handler, which hung the render thread once the D3D device existed (scans probe bad pointers)
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), (LPCVOID)a, out, n, &got) && got == n;
}
bool ReadMem(uintptr_t addr, void* dst, size_t n)
{
    return addr >= 0x10000 && dst && n && Rd(addr, dst, n);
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
static SRWLOCK g_nameLock = SRWLOCK_INIT;

static TArr NamesSnapshot()
{
    AcquireSRWLockShared(&g_nameLock);
    TArr t = g_names;
    ReleaseSRWLockShared(&g_nameLock);
    return t;
}

static TArr RefreshNamesSafe()
{
    TArr t = NamesSnapshot();
    if (t.addr) {
        TArr fresh;
        if (ReadArr(t.addr, fresh)) {
            AcquireSRWLockExclusive(&g_nameLock);
            g_names = fresh;
            t = fresh;
            ReleaseSRWLockExclusive(&g_nameLock);
        }
    }
    return t;
}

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
static std::mutex g_nameIdxMutex;
static std::unordered_map<std::string, uint32_t> g_nameToIdx;
static uint32_t g_nameIdxSynced = 0;

static void SyncNameIndex()
{
    TArr t = RefreshNamesSafe();
    if (!t.data || t.num == 0) return;
    std::lock_guard<std::mutex> lock(g_nameIdxMutex);
    if (g_nameIdxSynced >= t.num) return;
    uint32_t start = g_nameIdxSynced;
    uint32_t count = t.num - start;
    std::vector<uint32_t> ptrs(count);
    if (!Rd(t.data + start * 4, ptrs.data(), count * 4)) return;
    std::vector<std::pair<uint32_t, std::string>> newlyRead;
    newlyRead.reserve(count);
    char full[256];
    for (uint32_t k = 0; k < count; ++k) {
        uint32_t idx = start + k;
        uintptr_t e = ptrs[k];
        if (!e || !ReadNameAt(e + g_nameOff, g_nameWide, full, sizeof full)) continue;
        std::string s(full);
        g_nameToIdx.emplace(s, idx);
        newlyRead.emplace_back(idx, std::move(s));
    }
    g_nameIdxSynced = t.num;
    if (!newlyRead.empty()) {
        AcquireSRWLockExclusive(&g_nameLock);
        for (auto& kv : newlyRead) g_nameCache.emplace(kv.first, std::move(kv.second));
        ReleaseSRWLockExclusive(&g_nameLock);
    }
}

static bool LookupNameIndex(const char* name, uint32_t& outIdx)
{
    if (!name || !*name) return false;
    {
        std::lock_guard<std::mutex> lock(g_nameIdxMutex);
        auto it = g_nameToIdx.find(name);
        if (it != g_nameToIdx.end()) { outIdx = it->second; return true; }
    }
    SyncNameIndex();
    std::lock_guard<std::mutex> lock(g_nameIdxMutex);
    auto it = g_nameToIdx.find(name);
    if (it != g_nameToIdx.end()) { outIdx = it->second; return true; }
    return false;
}

static bool NameStr(uint32_t idx, char* out, int n)
{
    if (n <= 0) return false;
    AcquireSRWLockShared(&g_nameLock);
    auto it = g_nameCache.find(idx);
    bool cached = it != g_nameCache.end();
    if (cached) strncpy_s(out, n, it->second.c_str(), _TRUNCATE);
    ReleaseSRWLockShared(&g_nameLock);
    if (cached) return true;
    TArr t = RefreshNamesSafe();
    if (!t.data || idx >= t.num) return false;
    uintptr_t e = U32(t.data + idx * 4);
    char full[256];
    if (!e || !ReadNameAt(e + g_nameOff, g_nameWide, full, sizeof full)) return false;
    AcquireSRWLockExclusive(&g_nameLock);
    g_nameCache.emplace(idx, full);
    ReleaseSRWLockExclusive(&g_nameLock);
    strncpy_s(out, n, full, _TRUNCATE);
    return true;
}

static bool TryNamesAt(uintptr_t a)
{
    TArr t;
    if (!ReadArr(a, t) || t.num < 1000 || t.num > 4000000) return false;
    uintptr_t e0 = U32(t.data), e1 = U32(t.data + 4);
    if (!e0 || !e1) return false;
    for (uint32_t off = 0; off <= 0x20; off += 4)
        for (int w = 0; w < 2; w++) {
            char s0[16], s1[64];
            if (!ReadNameAt(e0 + off, w != 0, s0, sizeof s0) || strcmp(s0, "None")) continue;
            if (!ReadNameAt(e1 + off, w != 0, s1, sizeof s1)) continue;
            AcquireSRWLockExclusive(&g_nameLock);
            g_names = t; g_nameOff = off; g_nameWide = w != 0;
            ReleaseSRWLockExclusive(&g_nameLock);
            Log("engine: GNames at exe+%X (data %08X, %u names), string at entry+%X, %s; name 1 = %s",
                (unsigned)(a - g_imgLo), (unsigned)t.data, t.num, off, w ? "wide" : "ansi", s1);
            return true;
        }
    return false;
}

static bool FindNames()
{
    static const uintptr_t kKnownNamesRva = 0x15B1D20u;
    if (g_imgLo + kKnownNamesRva + 12 <= g_dataHi && TryNamesAt(g_imgLo + kKnownNamesRva)) return true;

    const size_t dataBytes = (g_dataHi > g_dataLo) ? (size_t)(g_dataHi - g_dataLo) : 0;
    const size_t dwords = dataBytes / 4;
    if (dwords < 3) return false;
    std::vector<uint32_t> buf(dwords);
    if (!Rd(g_dataLo, buf.data(), dwords * 4)) return false;
    for (size_t i = 0; i + 2 < dwords; i++) {
        uint32_t data = buf[i], num = buf[i + 1], max = buf[i + 2];
        if (data < 0x10000u || num < 1000u || num > 4000000u || max < num || max > num * 4u + 4096u) continue;
        if (TryNamesAt(g_dataLo + i * 4)) return true;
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
static SRWLOCK g_objsLock = SRWLOCK_INIT;
static uintptr_t g_classTab;

static TArr ObjArraySnapshot()
{
    AcquireSRWLockShared(&g_objsLock);
    TArr t = g_objs;
    ReleaseSRWLockShared(&g_objsLock);
    return t;
}

static bool IsObj(uintptr_t o)
{
    bool ok;
    uint32_t vt = U32(o, &ok);
    return ok && vt >= g_imgLo && vt < g_imgHi;
}

static bool TryObjectsAt(uintptr_t a, uintptr_t namesAddr)
{
    TArr t;
    if (a == namesAddr || !ReadArr(a, t) || t.num < 256 || t.num > 4000000) return false;
    const uint32_t probeCount = std::min<uint32_t>(t.num, 1024u);
    std::vector<uint32_t> ptrs(probeCount);
    if (!Rd(t.data, ptrs.data(), probeCount * 4)) return false;
    int seen = 0;
    bool good = true;
    for (uint32_t i = 0; i < probeCount && seen < 256 && good; i++) {
        uintptr_t o = ptrs[i];
        if (!o) continue;
        seen++;
        good = IsObj(o) && (U32(o + kOffIndex) & kIndexMask) == ((i + 1) & kIndexMask);
    }
    if (!good || seen < 64) return false;
    AcquireSRWLockExclusive(&g_objsLock);
    g_objs = t;
    ReleaseSRWLockExclusive(&g_objsLock);
    Log("engine: GObjects at exe+%X (data %08X, %u objects), index+1 in the low 18 bits of +%X",
        (unsigned)(a - g_imgLo), (unsigned)t.data, t.num, kOffIndex);
    return true;
}

static bool FindObjects()
{
    const uintptr_t namesAddr = NamesSnapshot().addr;
    static const uintptr_t kKnownObjectsRva = 0x15B1D5Cu;
    if (g_imgLo + kKnownObjectsRva + 12 <= g_dataHi && TryObjectsAt(g_imgLo + kKnownObjectsRva, namesAddr)) return true;
    if (namesAddr && namesAddr + 0x3Cu + 12 <= g_dataHi && TryObjectsAt(namesAddr + 0x3Cu, namesAddr)) return true;

    const size_t dataBytes = (g_dataHi > g_dataLo) ? (size_t)(g_dataHi - g_dataLo) : 0;
    const size_t dwords = dataBytes / 4;
    if (dwords < 3) return false;
    std::vector<uint32_t> buf(dwords);
    if (!Rd(g_dataLo, buf.data(), dwords * 4)) return false;
    for (size_t i = 0; i + 2 < dwords; i++) {
        uint32_t data = buf[i], num = buf[i + 1], max = buf[i + 2];
        if (data < 0x10000u || num < 256u || num > 4000000u || max < num || max > num * 4u + 4096u) continue;
        if (TryObjectsAt(g_dataLo + i * 4, namesAddr)) return true;
    }
    return false;
}

static void RefreshObjs()
{
    TArr cur = ObjArraySnapshot();
    TArr t;
    if (cur.addr && ReadArr(cur.addr, t)) {   // reallocated as it grows
        AcquireSRWLockExclusive(&g_objsLock);
        g_objs = t;
        ReleaseSRWLockExclusive(&g_objsLock);
    }
}

static void MaybeRefreshObjs()
{
    // GObjects moves to a new buffer as it grows (level loads): re-read its header at most every 50 ms
    static std::atomic<DWORD> last{ 0 };
    DWORD now = GetTickCount();
    DWORD prev = last.load(std::memory_order_relaxed);
    if (now - prev > 50u && last.compare_exchange_strong(prev, now, std::memory_order_acq_rel)) {
        RefreshObjs();
    }
}

uint32_t ObjCount() { MaybeRefreshObjs(); return ObjArraySnapshot().num; }

uintptr_t ObjAt(uint32_t i)
{
    MaybeRefreshObjs();
    TArr t = ObjArraySnapshot();
    return i < t.num ? U32(t.data + i * 4) : 0;
}

uintptr_t ClassByIdFast(uint16_t id)
{
    if (id >= 0x2000 || !g_classTab) return 0;
    if (g_classTab >= g_dataLo && g_classTab + (size_t)0x2000 * 4 <= g_dataHi)
        return *(const volatile uintptr_t*)(g_classTab + (size_t)id * 4);
    return U32(g_classTab + (size_t)id * 4);
}

uintptr_t ObjClass(uintptr_t o)
{
    return o && g_classTab ? ClassByIdFast((uint16_t)(U32(o + kOffClass) & 0x1FFF)) : 0;
}

static inline bool FastReadU32Live(uintptr_t addr, uint32_t& out)
{
    if (addr < 0x10000u || (addr & 3u)) return false;
    bool ok = false;
    out = U32(addr, &ok);
    return ok;
}

bool IsLiveObject(uintptr_t o)
{
    if (o < 0x10000 || (o & 3)) return false;
    uint32_t hdr[7];
    if (!Rd(o, hdr, sizeof hdr)) return false;
    uint32_t idx = hdr[kOffIndex / 4] & kIndexMask;
    if (!idx) return false;
    MaybeRefreshObjs();
    TArr t = ObjArraySnapshot();
    if (idx > t.num || t.data < 0x10000u) return false;
    uint32_t slot = 0;
    return FastReadU32Live(t.data + (idx - 1) * 4, slot) && slot == o;
}

bool SameLiveObject(uintptr_t o, uintptr_t cls, uint32_t name04, uint32_t idx18)
{
    if (o < 0x10000 || (o & 3) || !cls || !g_classTab) return false;
    uint32_t hdr[7];
    if (!Rd(o, hdr, sizeof hdr)) return false;
    if (hdr[0x04 / 4] != name04 || hdr[0x18 / 4] != idx18) return false;
    if (ClassByIdFast((uint16_t)(hdr[kOffClass / 4] & 0x1FFF)) != cls) return false;
    uint32_t idx = hdr[kOffIndex / 4] & kIndexMask;
    if (!idx) return false;
    MaybeRefreshObjs();
    TArr t = ObjArraySnapshot();
    if (idx > t.num || t.data < 0x10000u) return false;
    uint32_t slot = 0;
    return FastReadU32Live(t.data + (idx - 1) * 4, slot) && slot == o;
}

// A run of GObjects at once (one read for the pointers): each object and its class id (0xFFFF for none). For scans
// that must stay cheap: a class id is one read per object, its class (ClassById) is cached by the caller.
uint32_t ObjRun(uint32_t first, uint32_t count, uintptr_t* objs, uint16_t* classIds)
{
    TArr t = ObjArraySnapshot();
    if (first >= t.num) return 0;
    count = std::min(count, t.num - first);
    if (!Rd(t.data + first * 4, objs, count * 4)) return 0;
    const bool hasTab = (g_classTab != 0);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t v = 0;
        bool ok = hasTab && objs[i] && FastReadU32Live(objs[i] + kOffClass, v);
        classIds[i] = ok ? (uint16_t)(v & 0x1FFF) : 0xFFFF;
    }
    return count;
}

uintptr_t ClassById(uint16_t id) { return ClassByIdFast(id); }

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

// Incremental FName -> GObjects slot index: 1 bulk ReadProcessMemory (~0.15 ms) + pointer-delta check (~0.08 ms)
// eliminates 125-172 ms full-table ReadProcessMemory stalls on every FindObject() lookup while staying 100% Rd()-safe.
static std::mutex g_objIdxMutex;
static std::vector<uint32_t> g_snapObjs;
static std::vector<uint32_t> g_snapFName;
static std::unordered_map<uint32_t, std::vector<uint32_t>> g_byFName;

static void RemoveObjSlot(uint32_t fname, uint32_t slot)
{
    auto it = g_byFName.find(fname);
    if (it == g_byFName.end()) return;
    auto& v = it->second;
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i] == slot) {
            v[i] = v.back();
            v.pop_back();
            break;
        }
    }
    if (v.empty()) g_byFName.erase(it);
}

template <size_t N>
static bool FastReadObjHeader(uintptr_t o, uint32_t (&h)[N])
{
    if (o < 0x10000u || (o & 3u)) return false;
    return Rd(o, h, sizeof(h));
}

static bool SyncObjIndex(bool force = false)
{
    RefreshObjs();
    TArr t = ObjArraySnapshot();
    if (!t.data || !t.num) return false;
    std::lock_guard<std::mutex> lock(g_objIdxMutex);
    static uintptr_t s_lastSyncData = 0;
    static uint32_t s_lastSyncNum = 0;
    static DWORD s_lastSyncAt = 0;
    DWORD now = GetTickCount();
    if (!force && t.data == s_lastSyncData && t.num >= s_lastSyncNum &&
        (t.num - s_lastSyncNum) < 1024u && s_lastSyncAt != 0 && (now - s_lastSyncAt < 250u)) {
        return true;
    }
    static std::vector<uint32_t> curObjs;
    curObjs.resize(t.num);
    if (!Rd(t.data, curObjs.data(), t.num * 4)) return false;

    const uint32_t oldN = (uint32_t)g_snapObjs.size();
    if (t.num < oldN) {
        for (uint32_t i = t.num; i < oldN; ++i) {
            if (g_snapObjs[i]) RemoveObjSlot(g_snapFName[i], i);
        }
        g_snapObjs.resize(t.num);
        g_snapFName.resize(t.num);
    } else if (t.num > oldN) {
        g_snapObjs.resize(t.num, 0);
        g_snapFName.resize(t.num, 0);
    }

    uint32_t h[6];
    for (uint32_t i = 0; i < t.num; ++i) {
        uint32_t o = curObjs[i];
        uint32_t prev = g_snapObjs[i];
        if (o == prev) continue;
        if (prev) RemoveObjSlot(g_snapFName[i], i);
        if (o && FastReadObjHeader(o, h)) {
            uint32_t fn = h[kOffName / 4];
            g_snapObjs[i] = o;
            g_snapFName[i] = fn;
            g_byFName[fn].push_back(i);
        } else {
            g_snapObjs[i] = 0;
            g_snapFName[i] = 0;
        }
    }
    s_lastSyncData = t.data;
    s_lastSyncNum = t.num;
    s_lastSyncAt = GetTickCount();
    return true;
}

static uintptr_t FindObjectScan(const char* path, uintptr_t cls)
{
    if (!path || !*path) return 0;
    bool full = strchr(path, '.') != nullptr;
    const char* last = strrchr(path, '.');
    last = last ? last + 1 : path;

    // Build up to 2 candidate FNames: exact (num=0), plus base + instance suffix "_<N>" (num=N+1).
    uint32_t candFNames[2] = {};
    int nCand = 0;
    uint32_t idx0 = 0;
    if (LookupNameIndex(last, idx0)) candFNames[nCand++] = (idx0 << 14);
    const char* us = strrchr(last, '_');
    if (us && us > last && us[1] >= '0' && us[1] <= '9') {
        bool allDigits = true;
        uint32_t val = 0;
        for (const char* p = us + 1; *p; ++p) {
            if (*p < '0' || *p > '9') { allDigits = false; break; }
            val = val * 10u + (uint32_t)(*p - '0');
            if (val > 0x3FFEu) { allDigits = false; break; }
        }
        if (allDigits && (val == 0 || us[1] != '0')) {
            std::string base(last, (size_t)(us - last));
            uint32_t idx1 = 0;
            if (LookupNameIndex(base.c_str(), idx1)) {
                uint32_t fn = (idx1 << 14) | ((val + 1u) & 0x3FFFu);
                if (nCand == 0 || candFNames[0] != fn) candFNames[nCand++] = fn;
            }
        }
    }
    if (nCand == 0) return 0;
    if (!SyncObjIndex()) return 0;

    std::vector<uintptr_t> hits;
    {
        std::lock_guard<std::mutex> lock(g_objIdxMutex);
        for (int c = 0; c < nCand; ++c) {
            auto it = g_byFName.find(candFNames[c]);
            if (it == g_byFName.end()) continue;
            for (uint32_t slot : it->second) {
                if (slot < g_snapObjs.size() && g_snapObjs[slot]) hits.push_back(g_snapObjs[slot]);
            }
        }
    }
    if (hits.empty()) return 0;

    char s[512];
    for (uintptr_t o : hits) {
        if (!IsLiveObject(o)) continue;
        uint32_t h[6];
        if (!Rd(o, h, sizeof h)) continue;
        if (cls && ClassByIdFast((uint16_t)(h[kOffClass / 4] & 0x1FFF)) != cls) continue;
        uint32_t f = h[kOffName / 4];
        if (!NameStr(f >> 14, s, sizeof s)) continue;
        if (f & 0x3FFF) {
            size_t l = strlen(s);
            _snprintf_s(s + l, sizeof s - l, _TRUNCATE, "_%u", (f & 0x3FFF) - 1);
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
static SRWLOCK g_parentLock = SRWLOCK_INIT;
static std::unordered_map<uintptr_t, std::pair<uint32_t, uintptr_t>> g_parentOf;   // class -> (its FName, its parent)

static uintptr_t ClassParent(uintptr_t c)
{
    if (!c) return 0;
    bool ok = false;
    uint32_t name = U32(c + kOffName, &ok);
    if (!ok) return 0;
    {
        AcquireSRWLockShared(&g_parentLock);
        auto it = g_parentOf.find(c);
        if (it != g_parentOf.end() && it->second.first == name) {
            uintptr_t parent = it->second.second;
            ReleaseSRWLockShared(&g_parentLock);
            return parent;
        }
        ReleaseSRWLockShared(&g_parentLock);
    }
    char n[256], d[300];
    if (!ObjName(c, n, sizeof n)) return 0;
    _snprintf_s(d, sizeof d, _TRUNCATE, "Default__%s", n);
    uintptr_t def = FindObject(d, c);
    uintptr_t arch = def ? ObjArchetype(def) : 0;
    uintptr_t parent = arch ? ObjClass(arch) : 0;
    AcquireSRWLockExclusive(&g_parentLock);
    if (g_parentOf.size() > 32768) g_parentOf.clear();
    g_parentOf[c] = { name, parent };
    ReleaseSRWLockExclusive(&g_parentLock);
    return parent;
}

bool IsA(uintptr_t o, uintptr_t cls)
{
    if (!o || !cls) return false;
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
struct CachedProp { int off; uint32_t mask; uint32_t objCount; };
static std::mutex g_propMutex;
static std::unordered_map<std::string, CachedProp> g_propCache;

int PropOffset(const char* path, uint32_t* boolMask)
{
    if (!path || !*path) return -1;
    {
        std::lock_guard<std::mutex> lock(g_propMutex);
        auto it = g_propCache.find(path);
        if (it != g_propCache.end() && it->second.off >= 0) {
            if (boolMask) *boolMask = it->second.mask;
            return it->second.off;
        }
    }
    uint32_t curCount = ObjCount();
    {
        std::lock_guard<std::mutex> lock(g_propMutex);
        auto it = g_propCache.find(path);
        if (it != g_propCache.end() && (it->second.off >= 0 || it->second.objCount == curCount)) {
            if (boolMask) *boolMask = it->second.mask;
            return it->second.off;
        }
    }
    uintptr_t p = FindObject(path);
    if (!p) return -1;   // don't cache missing before TransGame / packages finish loading
    int off = (int)(U32(p + 0x30) >> 20);
    uint32_t mask = U32(p + 0x40);
    // Reject unlinked properties (BoolProperty with mask==0, or direct UClass property at offset 0): don't cache!
    if (boolMask && mask == 0) return -1;
    if (off == 0) {
        uintptr_t outer = ObjOuter(p);
        uintptr_t metaCls = FindObject("Class");
        if (outer && metaCls && ObjClass(outer) == metaCls) return -1;
    }
    {
        std::lock_guard<std::mutex> lock(g_propMutex);
        g_propCache[path] = { off, mask, curCount };
    }
    if (boolMask && off >= 0) *boolMask = mask;
    return off;
}

uint32_t ReadU32(uintptr_t a, bool* ok) { return U32(a, ok); }

// a name's FNames index (netui.cpp's "mp call" Name arguments; the FName value is index << 14)
bool EngineNameIndex(const char* name, uint32_t* idx) { return idx && LookupNameIndex(name, *idx); }

bool FNameStr(uint32_t f, char* out, int n)
{
    if (!NameStr(f >> 14, out, n)) return false;
    if (f & 0x3FFF) {
        size_t l = strlen(out);
        _snprintf_s(out + l, n - l, _TRUNCATE, "_%u", (f & 0x3FFF) - 1);
    }
    return true;
}

// Verified in TFOC.exe (called directly from UObject::ScriptConsoleExec):
//   UObject::ProcessEvent(UFunction* Func, void* Parms, void* Result) at exe+0x328C60.
// Must only be called on the game thread on live UObjects.
static const uintptr_t kRvaProcessEvent = 0x328C60;
typedef void(__thiscall* ProcessEventFn)(void* obj, void* func, void* parms, void* result);

bool EngineProcessEvent(uintptr_t obj, uintptr_t func, void* parms)
{
    if (!g_imgLo || !obj || !func || !IsObj(obj) || !IsObj(func)) return false;
    auto fn = (ProcessEventFn)(g_imgLo + kRvaProcessEvent);
    fn((void*)obj, (void*)func, parms, nullptr);
    return true;
}

bool EngineProcessEventResult(uintptr_t obj, uintptr_t func, void* parms, void* result)
{
    if (!g_imgLo || !obj || !func || !IsObj(obj) || !IsObj(func)) return false;
    auto fn = (ProcessEventFn)(g_imgLo + kRvaProcessEvent);
    fn((void*)obj, (void*)func, parms, result);
    return true;
}

uint16_t EngineFuncParmsSize(uintptr_t func)
{
    if (!func || !IsObj(func)) return 0;
    // Verified from UObject::ProcessEvent (exe+0x328C60): +0x34 is UStruct::PropertiesSize (parms + locals),
    // while +0x5E is UFunction::ParmsSize (copied from Parms into frame.Locals).
    uint16_t sz = 0;
    return Rd(func + 0x5E, &sz, 2) ? sz : 0;
}

int EngineFuncParamOffset(uintptr_t func, const char* paramName, uint32_t* boolMask)
{
    if (!func || !paramName || !IsObj(func)) return -1;
    char nm[128];
    auto checkField = [&](uintptr_t field) -> int {
        if (!field || !IsObj(field)) return -1;
        uint32_t propFlags = U32(field + 0x38);
        if ((propFlags & 0x80u) && ObjName(field, nm, sizeof nm) && !_stricmp(nm, paramName)) {
            if (boolMask) *boolMask = U32(field + 0x40);
            return (int)(U32(field + 0x30) >> 20);
        }
        return -1;
    };
    // 1) Walk UStruct::Children (+0x30 -> UField::Next +0x2C)
    uintptr_t field = U32(func + 0x30);
    for (int guard = 0; field && guard < 64 && IsObj(field); guard++) {
        int off = checkField(field);
        if (off >= 0) return off;
        field = U32(field + 0x2C);
    }
    // 2) Also check UFunction's TArray<UProperty*> at +0x40 (data) / +0x44 (num) seen in ProcessEvent
    uint32_t arrData = U32(func + 0x40), arrNum = U32(func + 0x44);
    if (arrData && arrNum > 0 && arrNum <= 64) {
        for (uint32_t i = 0; i < arrNum; i++) {
            int off = checkField(U32(arrData + i * 4));
            if (off >= 0) return off;
        }
    }
    return -1;
}

static bool SubCI(const char* h, const char* n)
{
    if (!n || !*n) return true;
    if (!h) return false;
    size_t nl = strlen(n);
    for (const char* p = h; *p; ++p) {
        size_t j = 0;
        while (j < nl && p[j] && tolower((unsigned char)p[j]) == tolower((unsigned char)n[j])) j++;
        if (j == nl) return true;
    }
    return false;
}

int EngineFindPropOnClass(uintptr_t cls, const char* nameSubstr, const char* typeSubstr, char* outName, int outCap)
{
    if (!cls || !IsObj(cls)) return -1;
    uintptr_t c = cls;
    for (int depth = 0; c && depth < 32 && IsObj(c); ++depth) {
        uintptr_t field = U32(c + 0x30);   // UStruct::Children
        for (int guard = 0; field && guard < 256 && IsObj(field); ++guard) {
            char fn[96] = "", tc[64] = "";
            uintptr_t fc = ObjClass(field);
            if (fc && ObjName(fc, tc, sizeof tc) && strstr(tc, "Property") &&
                ObjName(field, fn, sizeof fn) && StrContainsCI(fn, nameSubstr) && StrContainsCI(tc, typeSubstr)) {
                int off = (int)(U32(field + 0x30) >> 20);
                if (off > 0 && off < 0x4000) {
                    if (outName && outCap > 0) strncpy_s(outName, outCap, fn, _TRUNCATE);
                    return off;
                }
            }
            field = U32(field + 0x2C);   // UField::Next
        }
        uintptr_t p = ClassParent(c);
        if (p == c) break;
        c = p;
    }
    return -1;
}

void EngineDumpClassProps(uintptr_t cls, const char* filter)
{
    if (!cls || !IsObj(cls)) { Log("props: invalid class"); return; }
    char rootCn[96] = "?";
    ObjName(cls, rootCn, sizeof rootCn);
    int total = 0;
    uintptr_t c = cls;
    for (int depth = 0; c && depth < 16 && IsObj(c); ++depth) {
        char cn[96] = "?";
        ObjName(c, cn, sizeof cn);
        uintptr_t field = U32(c + 0x30);
        for (int guard = 0; field && guard < 256 && IsObj(field); ++guard) {
            char fn[96] = "", tc[64] = "";
            uintptr_t fc = ObjClass(field);
            if (fc && ObjName(fc, tc, sizeof tc) && strstr(tc, "Property") && ObjName(field, fn, sizeof fn)) {
                if (!filter || !*filter || SubCI(fn, filter) || SubCI(tc, filter)) {
                    int off = (int)(U32(field + 0x30) >> 20);
                    uint32_t mask = strstr(tc, "BoolProperty") ? U32(field + 0x40) : 0;
                    if (mask) Log("props: %s.%s (%s) +0x%X mask 0x%X", cn, fn, tc, off, mask);
                    else Log("props: %s.%s (%s) +0x%X", cn, fn, tc, off);
                    if (++total >= 80) return;
                }
            }
            field = U32(field + 0x2C);
        }
        uintptr_t p = ClassParent(c);
        if (p == c) break;
        c = p;
    }
    Log("props: %s total=%d (filter='%s')", rootCn, total, filter ? filter : "");
}

bool EngineHurtRadius(uintptr_t causer, uintptr_t controller, float baseDamage, float radius,
                      uintptr_t damageTypeClass, float momentum, const float origin[3],
                      uintptr_t ignoredActor, bool fullDamage)
{
    static bool init;
    static uintptr_t fnHurt;
    static uint16_t parmsSz, retOff, iNative, propsSz;
    static uint32_t funcFlags;
    static int oDmg = -1, oRad = -1, oType = -1, oMom = -1, oOrig = -1, oIgn = -1, oCtrl = -1, oFull = -1;
    static uint32_t mFull = 1;
    if (!ObjCount()) return false;
    if (!init) {
        init = true;
        fnHurt = FindObject("Engine.Actor.HurtRadius");
        if (fnHurt) {
            parmsSz = EngineFuncParmsSize(fnHurt);
            Rd(fnHurt + 0x34, &propsSz, 2);
            Rd(fnHurt + 0x54, &funcFlags, 4);
            Rd(fnHurt + 0x58, &iNative, 2);
            Rd(fnHurt + 0x60, &retOff, 2);
            oDmg = EngineFuncParamOffset(fnHurt, "BaseDamage");
            oRad = EngineFuncParamOffset(fnHurt, "DamageRadius");
            oType = EngineFuncParamOffset(fnHurt, "DamageType");
            oMom = EngineFuncParamOffset(fnHurt, "Momentum");
            oOrig = EngineFuncParamOffset(fnHurt, "HurtOrigin");
            oIgn = EngineFuncParamOffset(fnHurt, "IgnoredActor");
            oCtrl = EngineFuncParamOffset(fnHurt, "InstigatedByController");
            oFull = EngineFuncParamOffset(fnHurt, "bDoFullDamage", &mFull);
            if (!mFull) mFull = 1;
            // In cooked TFOC packages, non-exec UnrealScript functions strip parameter UProperty names while keeping
            // ParmsSize (+0x5E) and standard UE3 Actor.HurtRadius parameter layout (44..56 bytes):
            //   +0x00 BaseDamage, +0x04 DamageRadius, +0x08 DamageType, +0x0C Momentum,
            //   +0x10 HurtOrigin(12), +0x1C IgnoredActor, +0x20 InstigatedByController, +0x24 bDoFullDamage
            if (oDmg < 0 && parmsSz >= 0x28 && parmsSz <= 0x40) {
                oDmg = 0x00; oRad = 0x04; oType = 0x08; oMom = 0x0C;
                oOrig = 0x10; oIgn = 0x1C; oCtrl = 0x20; oFull = 0x24; mFull = 1;
            }
            Log("engine: HurtRadius %08X (flags %08X iNat %u parms %u ret %u props %u): dmg+%X rad+%X type+%X mom+%X orig+%X ign+%X ctrl+%X full+%X/%X",
                (unsigned)fnHurt, funcFlags, (unsigned)iNative, (unsigned)parmsSz, (unsigned)retOff, (unsigned)propsSz,
                oDmg, oRad, oType, oMom, oOrig, oIgn, oCtrl, oFull, mFull);
            uintptr_t fnApp = FindObject("Engine.Actor.ApplyRadiusDamage");
            if (fnApp) {
                uint16_t ap = EngineFuncParmsSize(fnApp), ar = 0, an = 0; uint32_t af = 0;
                Rd(fnApp + 0x54, &af, 4); Rd(fnApp + 0x58, &an, 2); Rd(fnApp + 0x60, &ar, 2);
                Log("engine: ApplyRadiusDamage %08X (flags %08X iNat %u parms %u ret %u)", (unsigned)fnApp, af, (unsigned)an, (unsigned)ap, (unsigned)ar);
            }
        } else {
            Log("engine: Engine.Actor.HurtRadius not found");
        }
    }
    if (!fnHurt || !causer || parmsSz == 0 || parmsSz > 256 || oDmg < 0 || oRad < 0 || oOrig < 0) return false;
    alignas(16) uint8_t buf[256] = {};
    auto putF = [&](int o, float v) { if (o >= 0 && o + 4 <= parmsSz) memcpy(buf + o, &v, 4); };
    auto putU = [&](int o, uint32_t v) { if (o >= 0 && o + 4 <= parmsSz) memcpy(buf + o, &v, 4); };
    putF(oDmg, baseDamage);
    putF(oRad, radius);
    putU(oType, (uint32_t)damageTypeClass);
    putF(oMom, momentum);
    if (oOrig >= 0 && oOrig + 12 <= parmsSz) memcpy(buf + oOrig, origin, 12);
    putU(oIgn, (uint32_t)ignoredActor);
    putU(oCtrl, (uint32_t)controller);
    if (oFull >= 0 && oFull + 4 <= parmsSz && fullDamage) {
        uint32_t cur = 0; memcpy(&cur, buf + oFull, 4); cur |= mFull; memcpy(buf + oFull, &cur, 4);
    }
    bool called = EngineProcessEvent(causer, fnHurt, buf);
    static int s_hurtLogs;
    if (s_hurtLogs < 6) {
        s_hurtLogs++;
        uint32_t retVal = (retOff < 252) ? *(uint32_t*)(buf + retOff) : 0xDEAD;
        Log("engine: HurtRadius call #%d -> called=%d retVal=%u (dmg=%.0f rad=%.0f orig=%.0f,%.0f,%.0f)",
            s_hurtLogs, called ? 1 : 0, retVal, baseDamage, radius, origin[0], origin[1], origin[2]);
    }
    return called;
}

// Direct native TnMeleeManager::PlayMeleeReaction (TFOC.exe VA 0x00CBD8E0 / RVA 0x8BD8E0),
// verified from TnMeleeManager::ServerProcessMeleeHit (0x4BF484) and ProcessMeleeHit (0x502924):
// looks up the exact matching TnMeleeSet.Reactions[] entry (directional angle, shield state, TnDamageTypeMelee),
// transitions the victim NPC's TnMeleeManager into State Reacting, interrupts its current action, and plays the
// game's OWN authentic full-body stagger / knockdown / stumble / get-up reaction animation!
typedef void(__thiscall* PlayMeleeReactionFn)(void* victimMmVfs, void* dtClsVfs, void* attackerPawnVfs, uint32_t bSimulated);

static bool SehCallPlayMeleeReaction(uintptr_t fnAddr, void* mmVfs, void* dtVfs, void* atkVfs, uint32_t bSim)
{
    __try {
        ((PlayMeleeReactionFn)fnAddr)(mmVfs, dtVfs, atkVfs, bSim);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool EngineTriggerMeleeReaction(uintptr_t victimPawn, uintptr_t attackerPawn, uintptr_t damageTypeClass)
{
    if (!ObjCount()) return false;
    static const uintptr_t kRvaPlayMeleeReaction = 0x8BD8E0;
    static int s_init = 0; // 0=uninit, 1=ok, -1=bad
    static int oCurForm = -1, oRobotForm = -1, oMeleeMgr = -1, oMeleeSet = -1;
    if (s_init == 0) {
        oCurForm = PropOffset("TransGame.TnPawn._CurrentForm");
        oRobotForm = PropOffset("TransGame.TnPawn._RobotForm");
        oMeleeMgr = PropOffset("TransGame.TnRobotForm._MeleeManager");
        oMeleeSet = PropOffset("TransGame.TnMeleeManager._MeleeSet");
        static const uint8_t kSig[8] = { 0x83, 0xEC, 0x24, 0x53, 0x8B, 0xD9, 0x8B, 0x43 };
        uint8_t got[8] = {};
        bool sigOk = g_imgLo && Rd(g_imgLo + kRvaPlayMeleeReaction, got, sizeof got) && !memcmp(got, kSig, sizeof kSig);
        s_init = (sigOk && oMeleeMgr >= 0 && (oCurForm >= 0 || oRobotForm >= 0)) ? 1 : -1;
        Log("engine: PlayMeleeReaction RVA +0x%X sigOk=%d curForm+%X robForm+%X mm+%X mset+%X",
            (unsigned)kRvaPlayMeleeReaction, sigOk ? 1 : 0, oCurForm, oRobotForm, oMeleeMgr, oMeleeSet);
    }
    if (s_init != 1 || !victimPawn || !attackerPawn || !damageTypeClass) return false;
    if (!IsLiveObject(victimPawn) || !IsLiveObject(attackerPawn) || !IsLiveObject(damageTypeClass)) return false;

    uintptr_t form = (oCurForm >= 0) ? U32(victimPawn + oCurForm) : 0;
    if (!form || !IsLiveObject(form)) form = (oRobotForm >= 0) ? U32(victimPawn + oRobotForm) : 0;
    if (!form || !IsLiveObject(form)) return false;

    uintptr_t mm = U32(form + oMeleeMgr);
    if (!mm || !IsLiveObject(mm)) return false;
    uintptr_t mset = (oMeleeSet >= 0) ? U32(mm + oMeleeSet) : 0;
    if (oMeleeSet >= 0 && (!mset || !IsLiveObject(mset))) return false;
    uintptr_t mmVfs = mm + 0x10;
    uintptr_t vtBefore = U32(mmVfs);
    if (vtBefore < g_imgLo || vtBefore >= g_imgHi) return false;

    // Temporarily clear stale attacker CurrentAttackType (+0x95) so TnMeleeSet::FindReaction never rejects VR punches
    uintptr_t atkForm = (oCurForm >= 0) ? U32(attackerPawn + oCurForm) : 0;
    if (!atkForm || !IsLiveObject(atkForm)) atkForm = (oRobotForm >= 0) ? U32(attackerPawn + oRobotForm) : 0;
    uintptr_t atkMm = (atkForm && IsLiveObject(atkForm)) ? U32(atkForm + oMeleeMgr) : 0;
    uint8_t savedAtkType = 0;
    bool clearedAtkType = false;
    if (atkMm && IsLiveObject(atkMm)) {
        savedAtkType = *(volatile uint8_t*)(atkMm + 0x95);
        if (savedAtkType != 0) {
            *(volatile uint8_t*)(atkMm + 0x95) = 0;
            clearedAtkType = true;
        }
    }

    bool ok = SehCallPlayMeleeReaction(
        g_imgLo + kRvaPlayMeleeReaction,
        (void*)mmVfs,
        (void*)(damageTypeClass + 0x10),
        (void*)(attackerPawn + 0x10),
        0u);

    if (clearedAtkType) *(volatile uint8_t*)(atkMm + 0x95) = savedAtkType;

    uintptr_t vtAfter = U32(mmVfs);
    const uintptr_t kReactingVt = g_imgLo + 0x11C7980u;   // VA 0x015C7980 (State Reacting)
    bool reacted = ok && (vtAfter == kReactingVt || vtAfter != vtBefore);

    static int s_reactLogs = 0;
    if (s_reactLogs < 12) {
        s_reactLogs++;
        char cn[64] = "?", dtn[64] = "?";
        ObjName(ObjClass(victimPawn), cn, sizeof cn);
        ObjName(damageTypeClass, dtn, sizeof dtn);
        uint32_t nReact = (mset && IsLiveObject(mset)) ? U32(mset + 0x68) : 0;
        Log("engine: PlayMeleeReaction #%d -> %s %08X (mm=%08X dt=%s nReact=%u atkType=%u vt=%08X->%08X reacted=%d)",
            s_reactLogs, cn, (unsigned)victimPawn, (unsigned)mm, dtn, nReact, (unsigned)savedAtkType,
            (unsigned)vtBefore, (unsigned)vtAfter, reacted ? 1 : 0);
    }
    return reacted;
}

// Direct native AActor::TakeDamage via VfTranslatedScriptObject (UObject+0x10) vtable slot +0x14C.
// Verified in TFOC.exe at 0x5299a9, 0x529a19, 0xb26769, and 0xb26853 (the game's own melee/leap-smash handlers
// for TnDestructibleActor, TnPawn, and TnHtnAiPawn): triggers real native destructible shattering, chunk spawning,
// sparks, audio, and NPC damage/kills without invoking any canned melee animation.
typedef void(__thiscall* ActorTakeDamageFn)(
    void* targetVfs,
    float damage,
    void* instigatorVfs,
    const float* hitLocation,
    const float* momentum,
    void* damageTypeClassVfs,
    const void* traceHitInfo,
    void* damageCauserVfs);

bool EngineTakeDamage(uintptr_t targetActor, uintptr_t instigatorCtrl, uintptr_t damageCauser,
                      uintptr_t hitComp, const float hitPos[3], const float momentum[3],
                      float damage, uintptr_t damageTypeClass)
{
    static bool init;
    static uintptr_t actorCls, destBaseCls, pawnCls;
    static int oHitComp = -1, oHitItem = -1, oPawnCtrl = -1, oDestComp = -1;
    if (!ObjCount()) return false;
    if (!init) {
        init = true;
        actorCls = FindObject("Engine.Actor");
        destBaseCls = FindObject("HM_Engine.HmDestructibleActorBase");
        pawnCls = FindObject("Engine.Pawn");
        oHitComp = PropOffset("Engine.Actor.TraceHitInfo.HitComponent");
        oHitItem = PropOffset("Engine.Actor.TraceHitInfo.Item");
        oPawnCtrl = PropOffset("Engine.Pawn.Controller");
        oDestComp = PropOffset("HM_Engine.HmDestructibleActorBase.DestructibleComponent");
        Log("engine: TakeDamage init: Actor=%08X DestBase=%08X HitComp+%X HitItem+%X PawnCtrl+%X DestComp+%X",
            (unsigned)actorCls, (unsigned)destBaseCls, oHitComp, oHitItem, oPawnCtrl, oDestComp);
    }
    if (!g_imgLo || !targetActor || !IsObj(targetActor) || (actorCls && !IsA(targetActor, actorCls)))
        return false;
    if (!instigatorCtrl && damageCauser && IsObj(damageCauser) && pawnCls && IsA(damageCauser, pawnCls) && oPawnCtrl > 0)
        instigatorCtrl = U32(damageCauser + oPawnCtrl);
    // Note: HmDestructibleComponent::ApplyDamage (0x752cd2 -> 0x7aace0) matches HitInfo.HitComponent against each
    // piece's own StaticMeshComponent/MeshComponent — NOT the parent HmDestructibleComponent. Leave hitComp as passed.

    uintptr_t vfs = targetActor + 0x10;
    uintptr_t vt = U32(vfs);
    if (vt < g_imgLo || vt >= g_imgHi) return false;
    uintptr_t fnAddr = U32(vt + 0x14C);
    if (fnAddr < g_imgLo || fnAddr >= g_imgHi) return false;

    // 28-byte FTraceHitInfo (matching TFOC constructor at exe+0x875790: Item = -1, rest 0, plus HitComponent if known)
    alignas(16) uint8_t hitInfo[32] = {};
    int32_t negOne = -1;
    int itemOff = (oHitItem >= 0 && oHitItem <= 24) ? oHitItem : 8;
    memcpy(hitInfo + itemOff, &negOne, 4);
    if (hitComp && oHitComp >= 0 && oHitComp <= 24) {
        uint32_t hc = (uint32_t)hitComp;
        memcpy(hitInfo + oHitComp, &hc, 4);
    }

    void* instVfs = (void*)((instigatorCtrl && IsObj(instigatorCtrl)) ? (instigatorCtrl + 0x10) : (uintptr_t)0x10);
    void* dtVfs = (void*)((damageTypeClass && IsObj(damageTypeClass)) ? (damageTypeClass + 0x10) : (uintptr_t)0x10);
    void* causerVfs = (void*)((damageCauser && IsObj(damageCauser)) ? (damageCauser + 0x10) : (uintptr_t)0x10);
    float zeroV[3] = { 0.0f, 0.0f, 0.0f };
    const float* pHit = hitPos ? hitPos : zeroV;
    const float* pMom = momentum ? momentum : zeroV;

    static int s_tdLogs;
    if (s_tdLogs < 12) {
        s_tdLogs++;
        char cn[64] = "?";
        ObjName(ObjClass(targetActor), cn, sizeof cn);
        Log("engine: TakeDamage #%d -> %s %08X (fn=+0x%X dmg=%.0f inst=%08X comp=%08X dt=%08X)",
            s_tdLogs, cn, (unsigned)targetActor, (unsigned)(fnAddr - g_imgLo),
            damage, (unsigned)instigatorCtrl, (unsigned)hitComp, (unsigned)damageTypeClass);
    }

    ((ActorTakeDamageFn)fnAddr)((void*)vfs, damage, instVfs, pHit, pMom, dtVfs, hitInfo, causerVfs);
    return true;
}

bool EngineSetCurrentWeapon(uintptr_t invManager, uintptr_t desiredWeapon)
{
    static bool init;
    static uintptr_t fnSet;
    static uint16_t parmsSz;
    static uint32_t funcFlags;
    static int oWep = -1;
    if (!ObjCount()) return false;
    if (!init) {
        init = true;
        fnSet = FindObject("Engine.InventoryManager.SetCurrentWeapon");
        if (fnSet) {
            parmsSz = EngineFuncParmsSize(fnSet);
            Rd(fnSet + 0x54, &funcFlags, 4);
            oWep = EngineFuncParamOffset(fnSet, "DesiredWeapon");
            if (oWep < 0) oWep = PropOffset("Engine.InventoryManager.SetCurrentWeapon.DesiredWeapon");
            if (oWep < 0 && parmsSz >= 4 && parmsSz <= 16) oWep = 0;
            Log("engine: InventoryManager.SetCurrentWeapon %08X (flags %08X parms %u): DesiredWeapon+%X",
                (unsigned)fnSet, funcFlags, (unsigned)parmsSz, oWep);
        }
    }
    if (!fnSet || !invManager || parmsSz == 0 || parmsSz > 64 || oWep < 0) return false;
    alignas(16) uint8_t buf[64] = {};
    uint32_t w = (uint32_t)desiredWeapon;
    memcpy(buf + oWep, &w, 4);
    return EngineProcessEvent(invManager, fnSet, buf);
}

static int Utf8ToWideBuf(const char* src, wchar_t* dst, int dstCap)
{
    if (!src || !*src || !dst || dstCap < 2) { if (dst && dstCap > 0) dst[0] = 0; return 0; }
    int n = MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, dstCap);
    if (n > 0) return n - 1;
    n = 0;
    for (; src[n] && n < dstCap - 1; ++n) dst[n] = (wchar_t)(unsigned char)src[n];
    dst[n] = 0;
    return n;
}

bool EngineSwitchLevel(uintptr_t pc, const char* url)
{
    if (!pc || !url || !*url || !IsObj(pc) || !ObjCount()) return false;
    static bool init;
    static uintptr_t fnSwitch;
    static uint16_t parmsSz;
    static int oUrl = -1;
    if (!init) {
        init = true;
        fnSwitch = FindObject("Engine.PlayerController.SwitchLevel");
        if (fnSwitch) {
            parmsSz = EngineFuncParmsSize(fnSwitch);
            oUrl = EngineFuncParamOffset(fnSwitch, "URL");
            if (oUrl < 0) oUrl = PropOffset("Engine.PlayerController.SwitchLevel.URL");
            if (oUrl < 0 && parmsSz >= 12) oUrl = 0;
            Log("engine: PlayerController.SwitchLevel %08X (parms %u): URL+%X",
                (unsigned)fnSwitch, (unsigned)parmsSz, oUrl);
        }
    }
    if (!fnSwitch || parmsSz < 12 || parmsSz > 64 || oUrl < 0) return false;
    wchar_t wbuf[1024] = {};
    int n = Utf8ToWideBuf(url, wbuf, 1023);
    struct FStr { wchar_t* data; int32_t num; int32_t max; };
    FStr fs = { wbuf, n + 1, n + 1 };
    alignas(16) uint8_t buf[64] = {};
    memcpy(buf + oUrl, &fs, sizeof fs);
    Log("engine: SwitchLevel(\"%s\") on PC %08X", url, (unsigned)pc);
    return EngineProcessEvent(pc, fnSwitch, buf);
}

bool EngineClientTravel(uintptr_t pc, const char* url)
{
    if (!pc || !url || !*url || !IsObj(pc) || !ObjCount()) return false;
    EngineDisableNetDownloads();
    static bool init = false;
    static uintptr_t fnTravel = 0;
    static uint16_t parmsSz = 0;
    static int oUrl = -1, oType = -1;
    if (!init) {
        init = true;
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        fnTravel = FindObject("Engine.PlayerController.ClientTravel", fnCls);
        if (!fnTravel) fnTravel = FindObject("Engine.PlayerController.ClientTravel");
        if (fnTravel) {
            parmsSz = EngineFuncParmsSize(fnTravel);
            oUrl = EngineFuncParamOffset(fnTravel, "URL");
            if (oUrl < 0) oUrl = PropOffset("Engine.PlayerController.ClientTravel.URL");
            if (oUrl < 0 && parmsSz >= 12) oUrl = 0;
            oType = EngineFuncParamOffset(fnTravel, "TravelType");
            if (oType < 0) oType = PropOffset("Engine.PlayerController.ClientTravel.TravelType");
            Log("engine: PlayerController.ClientTravel %08X (parms %u): URL+%X TravelType+%X",
                (unsigned)fnTravel, (unsigned)parmsSz, oUrl, oType);
        } else {
            Log("engine: PlayerController.ClientTravel UFunction NOT FOUND");
        }
    }
    if (!fnTravel || parmsSz < 12 || parmsSz > 256 || oUrl < 0) return false;
    wchar_t wbuf[1024] = {};
    int n = Utf8ToWideBuf(url, wbuf, 1023);
    struct FStr { wchar_t* data; int32_t num; int32_t max; };
    FStr fs = { wbuf, n + 1, n + 1 };
    alignas(16) uint8_t buf[256] = {};
    memcpy(buf + oUrl, &fs, sizeof fs);
    if (oType >= 0 && (uint16_t)oType < parmsSz) buf[oType] = 0;   // TRAVEL_Absolute
    Log("engine: ClientTravel(\"%s\") on PC %08X", url, (unsigned)pc);
    return EngineProcessEvent(pc, fnTravel, buf);
}

static std::atomic<bool> g_inServerTravel{ false };
bool EngineInServerTravel() { return g_inServerTravel.load(std::memory_order_relaxed); }

bool EngineServerTravel(uintptr_t pc, const char* url, bool bAbsolute, bool bSkipGameNotify)
{
    EngineInstallTravelGuards();
    if (!pc || !url || !*url || !IsObj(pc) || !ObjCount()) return false;
    EngineDisableNetDownloads();
    static bool initWi = false;
    static int oWi = -1;
    static uintptr_t fnTravel = 0;
    static uint16_t parmsSz = 0;
    static int oUrl = -1, oAbs = -1, oSkip = -1;
    static uint32_t mAbs = 0, mSkip = 0;
    if (!initWi) {
        initWi = true;
        oWi = PropOffset("Engine.Actor.WorldInfo");
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        fnTravel = FindObject("Engine.WorldInfo.ServerTravel", fnCls);
        if (!fnTravel) fnTravel = FindObject("Engine.WorldInfo.ServerTravel");
        if (fnTravel) {
            parmsSz = EngineFuncParmsSize(fnTravel);
            oUrl = EngineFuncParamOffset(fnTravel, "InURL");
            if (oUrl < 0) oUrl = EngineFuncParamOffset(fnTravel, "URL");
            if (oUrl < 0 && parmsSz >= 12) oUrl = 0;
            oAbs = EngineFuncParamOffset(fnTravel, "bAbsolute", &mAbs);
            oSkip = EngineFuncParamOffset(fnTravel, "bShouldSkipGameNotify", &mSkip);
            Log("engine: WorldInfo.ServerTravel %08X (parms %u): URL+%X Abs+%X/%X Skip+%X/%X",
                (unsigned)fnTravel, (unsigned)parmsSz, oUrl, oAbs, mAbs, oSkip, mSkip);
        }
    }
    uintptr_t wi = (oWi >= 0) ? U32(pc + oWi) : 0;
    if (!wi || !IsObj(wi)) {
        Log("engine: ServerTravel(\"%s\") failed (no WorldInfo on PC %08X)", url, (unsigned)pc);
        return false;
    }

    // AWorldInfo::ServerTravel returns at once when Game.bHasNetworkError is set (TFOC.exe+0x78436B tests
    // GameInfo+0x1D0 & 0x2000000). Offline, Demonware's disconnect sets it a few seconds into every listen
    // match, so a host's in-place map/mode switch (and boss mode's next-round travel) silently did nothing.
    // The host travelling on purpose is no network error: clear it first.
    // Also clear GameInfo.bUseSeamlessTravel so ProcessServerTravel uses the clean asynchronous non-seamless
    // UE3 path instead of calling SeamlessTravel synchronously and then writing NextURL through freed GameInfo (+69609F UAF).
    static int oSwitchCd = -2;
    {
        static int oGame = -2, oNetErr = -1, oSeamless = -1;
        static uint32_t mNetErr = 0, mSeamless = 0;
        if (oGame == -2) {
            oGame = PropOffset("Engine.WorldInfo.Game");
            oNetErr = PropOffset("Engine.GameInfo.bHasNetworkError", &mNetErr);
            oSeamless = PropOffset("Engine.GameInfo.bUseSeamlessTravel", &mSeamless);
            oSwitchCd = PropOffset("Engine.WorldInfo.NextSwitchCountdown");
        }
        uintptr_t game = (oGame >= 0) ? U32(wi + oGame) : 0;
        uint32_t v = 0;
        if (game && IsObj(game) && oNetErr >= 0 && mNetErr && Rd(game + oNetErr, &v, 4) && (v & mNetErr)) {
            *(volatile uint32_t*)(game + oNetErr) = v & ~mNetErr;
            Log("engine: ServerTravel: cleared GameInfo.bHasNetworkError on %08X (offline Demonware sets it; "
                "it makes ServerTravel do nothing)", (unsigned)game);
        }
        uint32_t sv = 0;
        if (game && IsObj(game) && oSeamless >= 0 && mSeamless && Rd(game + oSeamless, &sv, 4) && (sv & mSeamless)) {
            *(volatile uint32_t*)(game + oSeamless) = sv & ~mSeamless;
            Log("engine: ServerTravel: cleared GameInfo.bUseSeamlessTravel on %08X (prevents SeamlessTravel UAF at +69609F)",
                (unsigned)game);
        }
    }

    wchar_t wbuf[1024] = {};
    int n = Utf8ToWideBuf(url, wbuf, 1023);
    struct FStr { wchar_t* data; int32_t num; int32_t max; };
    FStr fs = { wbuf, n + 1, n + 1 };

    bool ok = false;
    g_inServerTravel.store(true, std::memory_order_relaxed);
    if (fnTravel && parmsSz >= 12 && parmsSz <= 256 && oUrl >= 0) {
        alignas(16) uint8_t buf[256] = {};
        memcpy(buf + oUrl, &fs, sizeof fs);
        if (oAbs >= 0 && bAbsolute && (uint16_t)oAbs + 4 <= parmsSz) {
            uint32_t v = 0; memcpy(&v, buf + oAbs, 4); v |= (mAbs ? mAbs : 1u); memcpy(buf + oAbs, &v, 4);
        }
        if (oSkip >= 0 && bSkipGameNotify && (uint16_t)oSkip + 4 <= parmsSz) {
            uint32_t v = 0; memcpy(&v, buf + oSkip, 4); v |= (mSkip ? mSkip : 1u); memcpy(buf + oSkip, &v, 4);
        }
        ok = EngineProcessEvent(wi, fnTravel, buf);
    } else if (g_imgLo) {
        // Verified TFOC.exe+0x80BD30: void (__thiscall*)(void* worldInfo, const FString* url, UBOOL bAbs, UBOOL bSkipNotify)
        static int s_natCheck = 0;
        static const uintptr_t kRvaServerTravel = 0x80BD30;
        uintptr_t fnAddr = g_imgLo + kRvaServerTravel;
        if (!s_natCheck) {
            static const uint8_t kSig[12] = { 0x56, 0x8B, 0xF1, 0x8B, 0x06, 0x8B, 0x50, 0x44, 0x6A, 0x00, 0xFF, 0xD2 };
            uint8_t got[12] = {};
            s_natCheck = (fnAddr + 12 < g_imgHi && Rd(fnAddr, got, sizeof got) && !memcmp(got, kSig, sizeof kSig)) ? 1 : -1;
            Log("engine: AWorldInfo::ServerTravel at exe+%X -> %s", (unsigned)kRvaServerTravel,
                s_natCheck > 0 ? "verified" : "MISMATCH");
        }
        if (s_natCheck > 0) {
            __try {
                typedef void(__thiscall* ServerTravelFn)(void* wiObj, const FStr* u, uint32_t bAbs, uint32_t bSkip);
                ((ServerTravelFn)fnAddr)((void*)wi, &fs, bAbsolute ? 1u : 0u, bSkipGameNotify ? 1u : 0u);
                ok = true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                ok = false;
            }
        }
    }
    g_inServerTravel.store(false, std::memory_order_relaxed);
    if (ok && oSwitchCd >= 0 && IsObj(wi)) {
        float cd = 0.0f;
        if (Rd(wi + oSwitchCd, &cd, 4) && cd > 3.0f && cd < 30.0f) {
            *(volatile float*)(wi + oSwitchCd) = 2.5f;
            Log("engine: ServerTravel: clamped NextSwitchCountdown %.2f -> 2.50", cd);
        }
    }
    Log("engine: ServerTravel(\"%s\") on WorldInfo %08X (ok=%d)", url, (unsigned)wi, ok ? 1 : 0);
    return ok;
}

// obj.fn(cmd): a function whose parameter at +oStr is one FString (the string lives on our stack for the call)
static bool CallWithCommand(uintptr_t obj, uintptr_t fn, int oStr, const char* cmd)
{
    wchar_t wbuf[1024] = {};
    int n = Utf8ToWideBuf(cmd, wbuf, 1023);
    struct FStr { wchar_t* data; int32_t num; int32_t max; };
    FStr fs = { wbuf, n + 1, n + 1 };
    alignas(16) uint8_t buf[96] = {};
    memcpy(buf + oStr, &fs, sizeof fs);
    return EngineProcessEvent(obj, fn, buf);
}

// TFOC's shipping build has no Actor.ConsoleCommand; the Scaleform debug binding's ConsoleCommand(Cmd) still runs
// one (GameEngine::Exec: "cancel" drops GPendingLevel). Any live binding does - a menu movie's or the HUD's, not one
// under a Default__ object. Game thread (or where gfx's queue runs).
bool EngineDebugConsoleCommand(const char* cmd)
{
    if (!cmd || !*cmd || !ObjCount()) return false;
    static uintptr_t cls, fn, inst;
    static int oCmd = -1;
    if (!fn) {
        cls = FindObject("TransGame.TnDebugActionScriptBinding", FindObject("Class"));
        fn = cls ? FindObject("TransGame.TnDebugActionScriptBinding.ConsoleCommand", FindObject("Function", FindObject("Class"))) : 0;
        if (!fn) return false;
        const uint16_t sz = EngineFuncParmsSize(fn);
        oCmd = EngineFuncParamOffset(fn, "Cmd");
        if (sz < 12 || sz > 96) oCmd = -1;
        Log("engine: debug binding ConsoleCommand %08X (parms %u): Cmd+%X", (unsigned)fn, (unsigned)sz, oCmd);
    }
    if (oCmd < 0) return false;
    if (!inst || !IsObj(inst) || ObjClass(inst) != cls) {
        inst = 0;
        char path[256];
        for (uint32_t i = 0, n = ObjCount(); i < n && !inst; i++) {
            const uintptr_t o = ObjAt(i);
            if (o && ObjClass(o) == cls && ObjPath(o, path, sizeof path) && !strstr(path, "Default__")) inst = o;
        }
    }
    if (!inst) { Log("engine: console \"%s\": no live TnDebugActionScriptBinding", cmd); return false; }
    Log("engine: console \"%s\" via TnDebugActionScriptBinding %08X", cmd, (unsigned)inst);
    return CallWithCommand(inst, fn, oCmd, cmd);
}

bool EngineConsoleCommand(uintptr_t pc, const char* cmd)
{
    if (!pc || !cmd || !*cmd || !IsObj(pc) || !ObjCount()) return false;
    static bool init;
    static uintptr_t fnCmd;
    static int oCmd = -1;
    if (!init) {
        init = true;
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        fnCmd = FindObject("Engine.Actor.ConsoleCommand", fnCls);
        if (!fnCmd) fnCmd = FindObject("Engine.PlayerController.ConsoleCommand", fnCls);
        if (fnCmd) {
            const uint16_t parmsSz = EngineFuncParmsSize(fnCmd);
            oCmd = EngineFuncParamOffset(fnCmd, "Command");
            if (oCmd < 0 && parmsSz >= 12) oCmd = 0;
            if (parmsSz < 12 || parmsSz > 96) oCmd = -1;
            char fp[160] = ""; ObjPath(fnCmd, fp, sizeof fp);
            Log("engine: ConsoleCommand %08X (%s, parms %u): Command+%X", (unsigned)fnCmd, fp, (unsigned)parmsSz, oCmd);
        } else {
            Log("engine: no Actor.ConsoleCommand in this build: the debug binding's is used");
        }
    }
    const uintptr_t ownerCls = fnCmd ? ObjOuter(fnCmd) : 0;
    if (!fnCmd || oCmd < 0 || !ownerCls || !IsA(pc, ownerCls)) return EngineDebugConsoleCommand(cmd);
    Log("engine: ConsoleCommand(\"%s\") on PC %08X", cmd, (unsigned)pc);
    return CallWithCommand(pc, fnCmd, oCmd, cmd);
}

bool EngineCauseEvent(uintptr_t pc, const char* evName)
{
    if (!pc || !evName || !*evName || !IsObj(pc) || !ObjCount()) return false;
    static bool init;
    static uintptr_t fnEv;
    static uint16_t parmsSz;
    static int oName = -1;
    if (!init) {
        init = true;
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        fnEv = FindObject("Engine.PlayerController.CauseEvent", fnCls);
        if (!fnEv) fnEv = FindObject("Engine.PlayerController.ServerCauseEvent", fnCls);
        if (!fnEv) fnEv = FindObject("CauseEvent", fnCls);
        if (fnEv) {
            parmsSz = EngineFuncParmsSize(fnEv);
            oName = EngineFuncParamOffset(fnEv, "EventName");
            if (oName < 0) oName = 0;
            char fp[160] = ""; ObjPath(fnEv, fp, sizeof fp);
            Log("engine: CauseEvent %08X (%s, parms %u): EventName+%X", (unsigned)fnEv, fp, (unsigned)parmsSz, oName);
        } else {
            Log("engine: CauseEvent UFunction not found");
        }
    }
    if (!fnEv || parmsSz > 64) return false;
    uint32_t nameIdx = 0;
    if (!LookupNameIndex(evName, nameIdx)) {
        Log("engine: CauseEvent \"%s\" — FName not in GNames", evName);
        return false;
    }
    alignas(16) uint8_t buf[64] = {};
    uint32_t packed = (nameIdx << 14);
    memcpy(buf + oName, &packed, 4);
    Log("engine: CauseEvent(\"%s\", fname=%08X) on PC %08X", evName, packed, (unsigned)pc);
    return EngineProcessEvent(pc, fnEv, buf);
}

static uintptr_t FindLiveInstance(const char* classPath)
{
    uintptr_t cls = FindObject(classPath);
    if (!cls) return 0;
    uint32_t total = ObjCount();
    static uintptr_t objs[2048];
    static uint16_t cids[2048];
    // Cache class-id -> IsA result so we scan 150k objects in < 5 ms!
    uint8_t cidMatch[0x2000] = {};
    for (uint32_t first = 0, n; first < total && (n = ObjRun(first, 2048, objs, cids)); first += n) {
        for (uint32_t i = 0; i < n; ++i) {
            uint16_t cid = cids[i];
            if (cid >= 0x2000) continue;
            if (!cidMatch[cid]) {
                uintptr_t c = ClassById(cid);
                cidMatch[cid] = (c && (c == cls || IsA(objs[i], cls))) ? 2 : 1;
            }
            if (cidMatch[cid] != 2) continue;
            uintptr_t o = objs[i];
            char nm[96] = "";
            if (o && ObjName(o, nm, sizeof nm) && strncmp(nm, "Default__", 9) != 0) return o;
        }
    }
    return 0;
}

static bool ReadFStringUtf8(uintptr_t addr, char* out, size_t n)
{
    out[0] = 0;
    uint32_t ptr = 0; int32_t num = 0;
    if (!Rd(addr, &ptr, 4) || !Rd(addr + 4, &num, 4)) return false;
    if (!ptr || num <= 1 || num > 512) return false;
    wchar_t w[256] = {};
    int take = num - 1;
    if (take > 255) take = 255;
    if (!Rd(ptr, w, (size_t)take * 2)) return false;
    w[take] = 0;
    int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)n, nullptr, nullptr);
    return len > 0;
}

static void CallSkipToCheckpoint(uintptr_t cheat, uintptr_t f, const char* str)
{
    uint16_t psz = EngineFuncParmsSize(f);
    if (psz < 12 || psz > 96) return;
    alignas(16) uint8_t buf[96] = {};
    wchar_t wbuf[256] = {};
    int n = Utf8ToWideBuf(str, wbuf, 255);
    struct FStr { wchar_t* data; int32_t num; int32_t max; };
    FStr fs = { wbuf, n + 1, n + 1 };
    int offStr = EngineFuncParamOffset(f, "CheckpointName");
    if (offStr < 0) offStr = 0;
    memcpy(buf + offStr, &fs, sizeof fs);
    Log("engine: TnCheatManager.SkipToCheckpoint(\"%s\") on %08X", str, (unsigned)cheat);
    EngineProcessEvent(cheat, f, buf);
}

bool EngineCheckpoint(const char* arg)
{
    if (!arg || !*arg) return false;
    uintptr_t fnCls = FindObject("Function", FindObject("Class"));
    uintptr_t cheat = FindLiveInstance("TransGame.TnCheatManager");
    if (!cheat) cheat = FindLiveInstance("Engine.CheatManager");
    uintptr_t mgr = FindLiveInstance("TransGame.TnCheckpointManager");
    uintptr_t cpCls = FindObject("HM_Engine.Checkpoint");
    if (!cpCls) cpCls = FindObject("Checkpoint");
    int tagOff = PropOffset("Engine.Actor.Tag");

    struct CpEntry { uintptr_t obj; char name[96]; char tag[128]; char uePath[256]; };
    std::vector<CpEntry> cps;
    if (cpCls) {
        uint32_t total = ObjCount();
        static uintptr_t objs[2048];
        static uint16_t cids[2048];
        uint8_t cidMatch[0x2000] = {};
        for (uint32_t first = 0, n; first < total && (n = ObjRun(first, 2048, objs, cids)); first += n) {
            for (uint32_t i = 0; i < n; ++i) {
                uint16_t cid = cids[i];
                if (cid >= 0x2000) continue;
                if (!cidMatch[cid]) {
                    uintptr_t c = ClassById(cid);
                    cidMatch[cid] = (c && (c == cpCls || IsA(objs[i], cpCls))) ? 2 : 1;
                }
                if (cidMatch[cid] != 2) continue;
                uintptr_t o = objs[i];
                CpEntry e = {};
                e.obj = o;
                ObjName(o, e.name, sizeof e.name);
                if (!strncmp(e.name, "Default__", 9)) continue;
                if (tagOff > 0) { uint32_t pk = 0; if (Rd(o + tagOff, &pk, 4)) FNameStr(pk, e.tag, sizeof e.tag); }
                char raw[256] = "";
                ObjPath(o, raw, sizeof raw);
                // Convert "Map.TheWorld.PersistentLevel.Checkpoint_X" -> "Map.TheWorld:PersistentLevel.Checkpoint_X"
                const char* tw = strstr(raw, ".TheWorld.");
                if (tw) {
                    size_t pref = (size_t)(tw - raw) + 9;
                    _snprintf_s(e.uePath, sizeof e.uePath, _TRUNCATE, "%.*s:%s", (int)pref, raw, tw + 10);
                } else {
                    strncpy_s(e.uePath, raw, _TRUNCATE);
                }
                cps.push_back(e);
            }
        }
    }

    if (!_stricmp(arg, "list")) {
        char curPath[256] = "";
        if (mgr) ReadFStringUtf8(mgr + 0x2C, curPath, sizeof curPath);
        Log("engine: checkpoint list (%zu found, active=\"%s\", cheat=%08X, mgr=%08X):",
            cps.size(), curPath, (unsigned)cheat, (unsigned)mgr);
        for (size_t i = 0; i < cps.size(); ++i)
            Log("engine:   CP #%zu %s | tag=\"%s\" | uePath=\"%s\"", i, cps[i].name, cps[i].tag, cps[i].uePath);
        return true;
    }

    uintptr_t fSkip = FindObject("TransGame.TnCheatManager.SkipToCheckpoint", fnCls);
    if (!fSkip || !cheat || !IsA(cheat, ObjOuter(fSkip))) {
        Log("engine: SkipToCheckpoint unavailable (cheat=%08X fSkip=%08X)", (unsigned)cheat, (unsigned)fSkip);
        return false;
    }

    bool byPath = false;
    bool byObjName = false;
    const char* query = arg;
    if (!_strnicmp(arg, "path:", 5)) { byPath = true; query = arg + 5; }
    else if (!_strnicmp(arg, "obj:", 4)) { byObjName = true; query = arg + 4; }
    else if (!_strnicmp(arg, "tag:", 4)) { query = arg + 4; }

    for (const auto& e : cps) {
        if (SubCI(e.tag, query) || SubCI(e.name, query)) {
            const char* target = byPath ? e.uePath : byObjName ? e.name : e.tag;
            Log("engine: checkpoint matched %s (tag=\"%s\") -> passing \"%s\"", e.name, e.tag, target);
            CallSkipToCheckpoint(cheat, fSkip, target);
            return true;
        }
    }
    CallSkipToCheckpoint(cheat, fSkip, query);
    return true;
}

bool EngineStartMeleeAttack(uintptr_t meleeMgr, uintptr_t target, uint8_t meleeType)
{
    if (!meleeMgr || !IsObj(meleeMgr) || !ObjCount()) return false;
    static bool init;
    static uintptr_t fnStart;
    static uint16_t parmsSz;
    static int oTarget = -1, oType = -1;
    if (!init) {
        init = true;
        fnStart = FindObject("TransGame.TnMeleeManager.ServerStartMeleeAttack");
        if (fnStart) {
            parmsSz = EngineFuncParmsSize(fnStart);
            oTarget = EngineFuncParamOffset(fnStart, "MeleeTarget");
            oType = EngineFuncParamOffset(fnStart, "MeleeType");
            if (oTarget < 0) oTarget = PropOffset("TransGame.TnMeleeManager.ServerStartMeleeAttack.MeleeTarget");
            if (oType < 0) oType = PropOffset("TransGame.TnMeleeManager.ServerStartMeleeAttack.MeleeType");
            Log("engine: TnMeleeManager.ServerStartMeleeAttack %08X (parms %u): target+%X type+%X",
                (unsigned)fnStart, (unsigned)parmsSz, oTarget, oType);
        }
    }
    if (!fnStart || parmsSz == 0 || parmsSz > 64 || oType < 0) return false;
    alignas(16) uint8_t buf[64] = {};
    if (oTarget >= 0) { uint32_t t = (uint32_t)target; memcpy(buf + oTarget, &t, 4); }
    buf[oType] = meleeType;
    return EngineProcessEvent(meleeMgr, fnStart, buf);
}

// Verified in TFOC.exe: UAnimNodeSlot::PlayCustomAnim at exe+0x96A500 (__thiscall, ret 0x1C):
//   float PlayCustomAnim(FName AnimName, float Rate, float BlendInTime, float BlendOutTime,
//                        UBOOL bLooping, UBOOL bOverride, UBOOL bIsInterruptible)
static const uintptr_t kRvaPlayCustomAnim = 0x96A500;
typedef float(__thiscall* PlayCustomAnimFn)(void* slot, uint32_t animFName, float rate, float blendIn,
                                            float blendOut, uint32_t bLooping, uint32_t bOverride, uint32_t bInterruptible);

static float SehPlayCustomAnim(uintptr_t fn, uintptr_t slot, uint32_t animFName, float rate, float blendIn,
                               float blendOut, uint32_t bLooping, uint32_t bOverride, uint32_t bInterruptible)
{
    __try {
        return ((PlayCustomAnimFn)fn)((void*)slot, animFName, rate, blendIn, blendOut, bLooping, bOverride, bInterruptible);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0.0f;
    }
}

float EnginePlaySlotAnim(uintptr_t animNodeSlot, uint32_t animFName, float rate, float blendIn, float blendOut,
                         bool looping, bool overrideAnim, bool interruptible)
{
    if (!g_imgLo || !animNodeSlot || !animFName || !IsObj(animNodeSlot)) return 0.0f;
    static int s_verified = 0;
    uintptr_t fn = g_imgLo + kRvaPlayCustomAnim;
    if (!s_verified) {
        static const uint8_t sig[7] = { 0x56, 0x8B, 0xF1, 0x8B, 0x4C, 0x24, 0x08 };
        uint8_t got[7] = {};
        s_verified = (Rd(fn, got, sizeof got) && !memcmp(got, sig, sizeof sig)) ? 1 : -1;
        Log("engine: UAnimNodeSlot::PlayCustomAnim at exe+%X -> %s", (unsigned)kRvaPlayCustomAnim,
            s_verified > 0 ? "verified" : "MISMATCH");
    }
    if (s_verified <= 0) return 0.0f;
    float dur = SehPlayCustomAnim(fn, animNodeSlot, animFName, rate, blendIn, blendOut,
                                  looping ? 1u : 0u, overrideAnim ? 1u : 0u, interruptible ? 1u : 0u);
    char nm[96] = "?";
    FNameStr(animFName, nm, sizeof nm);
    Log("engine: PlayCustomAnim(slot=%08X, anim=%s, rate=%.2f) -> dur=%.2f s",
        (unsigned)animNodeSlot, nm, rate, dur);
    return dur;
}

uint32_t EngineFindAnimFName(uintptr_t skelMeshComp, const char* animName)
{
    if (!skelMeshComp || !animName || !*animName || !IsObj(skelMeshComp) || !ObjCount()) return 0;
    static int oSets = -2, oSeqs = -2, oName = -2;
    if (oSets == -2) {
        oSets = PropOffset("Engine.SkeletalMeshComponent.animsets");
        oSeqs = PropOffset("Engine.AnimSet.Sequences");
        oName = PropOffset("Engine.AnimSequence.SequenceName");
    }
    if (oSets <= 0 || oSeqs <= 0 || oName <= 0) return 0;
    uintptr_t asData = U32(skelMeshComp + oSets);
    uint32_t asNum = U32(skelMeshComp + oSets + 4);
    if (asData < 0x10000 || asNum > 32) return 0;
    for (uint32_t si = 0; si < asNum; ++si) {
        uintptr_t aset = U32(asData + si * 4);
        if (!aset || !IsObj(aset)) continue;
        uintptr_t sqData = U32(aset + oSeqs);
        uint32_t sqNum = U32(aset + oSeqs + 4);
        if (sqData < 0x10000 || sqNum > 512) continue;
        for (uint32_t qi = 0; qi < sqNum; ++qi) {
            uintptr_t seq = U32(sqData + qi * 4);
            if (!seq || !IsObj(seq)) continue;
            uint32_t fn = U32(seq + oName);
            char nm[96] = "";
            if (fn && FNameStr(fn, nm, sizeof nm) && !_stricmp(nm, animName)) return fn;
        }
    }
    return 0;
}

bool EngineStopSlotAnim(uintptr_t animNodeSlot, float blendOut)
{
    if (!animNodeSlot || !IsObj(animNodeSlot) || !ObjCount()) return false;
    static bool init = false;
    static uintptr_t fnStop = 0;
    static uint16_t parmsSz = 0;
    static int oBlend = -1;
    if (!init) {
        init = true;
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        fnStop = FindObject("Engine.AnimNodeSlot.StopCustomAnim", fnCls);
        if (!fnStop) fnStop = FindObject("Engine.AnimNodeSlot.StopCustomAnim");
        if (fnStop) {
            parmsSz = EngineFuncParmsSize(fnStop);
            oBlend = EngineFuncParamOffset(fnStop, "BlendOutTime");
            if (oBlend < 0 && parmsSz >= 4) oBlend = 0;
        }
    }
    if (!fnStop || parmsSz > 32) return false;
    alignas(16) uint8_t buf[32] = {};
    if (oBlend >= 0 && (uint16_t)(oBlend + 4) <= parmsSz) memcpy(buf + oBlend, &blendOut, 4);
    return EngineProcessEvent(animNodeSlot, fnStop, buf);
}

bool EngineFindPawnAnimSlot(uintptr_t pawn, uintptr_t& outComp, uintptr_t& outSlot)
{
    outComp = 0;
    outSlot = 0;
    if (!pawn || !IsObj(pawn) || !ObjCount()) return false;
    static int oCurForm = -2, oRobForm = -2, oMeshComp = -2, oPawnMesh = -2;
    static int oAnimator = -2, oPlayers = -2, oNodeName = -2, oSlot = -2;
    static uintptr_t clsSmc = 0;
    if (oCurForm == -2) {
        oCurForm = PropOffset("TransGame.TnPawn._CurrentForm");
        oRobForm = PropOffset("TransGame.TnPawn._RobotForm");
        oMeshComp = PropOffset("TransGame.TnTransformerForm._MeshComponent");
        oPawnMesh = PropOffset("Engine.Pawn.Mesh");
        oAnimator = PropOffset("TransGame.TnRobotForm._Animator");
        oPlayers = PropOffset("TransGame.TnRobotAnimator.Players");
        oNodeName = PropOffset("TransGame.TnCustomAnimationPlayer.AnimNodeName");
        oSlot = PropOffset("TransGame.TnCustomAnimationPlayer.Slot");
        clsSmc = FindObject("Engine.SkeletalMeshComponent");
    }
    if (!clsSmc || !IsObj(clsSmc)) clsSmc = FindObject("Engine.SkeletalMeshComponent");
    uintptr_t form = (oCurForm >= 0) ? U32(pawn + oCurForm) : 0;
    if (!form || !IsObj(form)) form = (oRobForm >= 0) ? U32(pawn + oRobForm) : 0;
    if (form && IsObj(form)) {
        if (oMeshComp >= 0) {
            uintptr_t mc = U32(form + oMeshComp);
            if (mc && IsObj(mc) && (!clsSmc || IsA(mc, clsSmc))) outComp = mc;
        }
        if (oAnimator >= 0 && oPlayers >= 0 && oNodeName >= 0 && oSlot >= 0) {
            uintptr_t anim = U32(form + oAnimator);
            if (anim && IsObj(anim)) {
                uintptr_t pData = U32(anim + oPlayers);
                uint32_t pNum = U32(anim + oPlayers + 4);
                for (uint32_t pi = 0; pData >= 0x10000 && pi < pNum && pi < 16; ++pi) {
                    uintptr_t pl = U32(pData + pi * 4);
                    if (!pl || !IsObj(pl)) continue;
                    char nn[96] = "";
                    if (FNameStr(U32(pl + oNodeName), nn, sizeof nn) && !strcmp(nn, "FullBodyCustom")) {
                        uintptr_t sl = U32(pl + oSlot);
                        if (sl && IsObj(sl)) { outSlot = sl; break; }
                    }
                }
            }
        }
    }
    if (!outComp && oPawnMesh >= 0) {
        uintptr_t mc = U32(pawn + oPawnMesh);
        if (mc && IsObj(mc) && (!clsSmc || IsA(mc, clsSmc))) outComp = mc;
    }
    return outComp != 0 && outSlot != 0;
}

static bool SehCallCylinderSize(uintptr_t fn, uintptr_t cylComp, float newRadius, float newHeight)
{
    __try {
        ((void(__thiscall*)(uintptr_t, float, float))fn)(cylComp, newRadius, newHeight);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool SehCallVoid0(uintptr_t fn, uintptr_t obj)
{
    __try {
        ((void(__thiscall*)(uintptr_t))fn)(obj);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool EngineSetCylinderSize(uintptr_t cylComp, float newRadius, float newHeight)
{
    if (!g_imgLo || !cylComp || !IsObj(cylComp) || !ObjCount()) return false;
    static uintptr_t cylCls;
    static bool init;
    if (!init) { init = true; cylCls = FindObject("Engine.CylinderComponent"); }
    if (cylCls && !IsA(cylComp, cylCls)) return false;
    if (!isfinite(newRadius) || !isfinite(newHeight) || newRadius < 1.0f || newHeight < 1.0f) return false;
    uintptr_t vt = U32(cylComp);
    if (vt < g_imgLo || vt >= g_imgHi) return false;
    uintptr_t fn = U32(vt + 0x240);
    if (fn < g_imgLo || fn >= g_imgHi) return false;
    if (!SehCallCylinderSize(fn, cylComp, newRadius, newHeight)) {
        Log("engine: SetCylinderSize SEH exception on %08X (r=%.1f h=%.1f)", (unsigned)cylComp, newRadius, newHeight);
        return false;
    }
    return true;
}

// True UE3/TFOC pawn collider resize: calls APawn::SetCollisionSize (vtable +0x17C, verified RVA 0x7DF3F0),
// which updates BOTH the cached int32 radius/height fields read by UWorld::MoveActor (pawn+0x220 / +0x21C)
// AND the underlying CylinderComponent + octree/touching state!
bool EngineSetPawnCollisionSize(uintptr_t pawn, float newRadius, float newHeight)
{
    if (!g_imgLo || !pawn || !IsObj(pawn) || !ObjCount()) return false;
    static uintptr_t pawnCls;
    static bool init;
    if (!init) { init = true; pawnCls = FindObject("Engine.Pawn"); }
    if (pawnCls && !IsA(pawn, pawnCls)) return false;
    if (!isfinite(newRadius) || !isfinite(newHeight) || newRadius < 4.0f || newHeight < 12.0f) return false;
    uintptr_t vt = U32(pawn);
    if (vt < g_imgLo || vt >= g_imgHi) return false;
    uintptr_t fn = U32(vt + 0x17C);   // APawn::SetCollisionSize(float NewRadius, float NewHeight)
    if (fn < g_imgLo || fn >= g_imgHi) return false;
    if (!SehCallCylinderSize(fn, pawn, newRadius, newHeight)) {
        Log("engine: APawn::SetCollisionSize SEH exception on %08X (r=%.1f h=%.1f)", (unsigned)pawn, newRadius, newHeight);
        return false;
    }
    // Also verify cached GetCollisionRadius/Height ints at pawn+0x220 / +0x21C in case of subclass override
    int32_t ir = (int32_t)newRadius;
    int32_t ih = (int32_t)newHeight;
    *(volatile int32_t*)(pawn + 0x220) = ir;
    *(volatile int32_t*)(pawn + 0x21C) = ih;
    return true;
}

// NOTE: NEVER call UCylinderComponent::InitComponentRBPhys(1) on a TnPlayerPawn's UTnCylinderComponent!
// Disassembly of TFOC.exe confirmed:
//   1) UTnCylinderComponent::SetCylinderSize (RVA +0x5CBC60, called natively by APawn::SetCollisionSize +0x7DF3F0)
//      ALREADY updates the native Havok cylinder shape via RVA +0x5C18D0, UE3 bounds, octree, and Touching!
//   2) Calling UCylinderComponent::InitComponentRBPhys(1) (RVA +0x788730) destroyed the pawn's native dynamic
//      BodyInstance, called ConstructObject<URB_BodyInstance> with bFixed=1 mid-render (breaking checkpoint/trigger
//      overlaps & floor physics), and corrupted FArchiveRealtimeGC (C0000005 at TFOC.exe+375CF2 / 0xC0000409)!
void EngineFlushPendingCylinderRB()
{
    // Intentionally empty: APawn::SetCollisionSize -> UTnCylinderComponent::SetCylinderSize handles Havok natively.
}

static uintptr_t PrimCls()
{
    if (!ObjCount()) return 0;
    static uintptr_t cls;
    static bool init;
    if (!init) { init = true; cls = FindObject("Engine.PrimitiveComponent"); }
    return cls;
}

static uintptr_t SehGetHavokRB(uintptr_t fn, uintptr_t primComp, uint32_t boneName)
{
    __try {
        return ((uintptr_t(__thiscall*)(uintptr_t, uint32_t))fn)(primComp, boneName);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static bool SehPrimCall0(uintptr_t fn, uintptr_t primComp, uint32_t boneName)
{
    __try {
        ((void(__thiscall*)(uintptr_t, uint32_t))fn)(primComp, boneName);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool SehPrimCallPtr(uintptr_t fn, uintptr_t primComp, const float* data, uint32_t boneName)
{
    __try {
        ((void(__thiscall*)(uintptr_t, const float*, uint32_t))fn)(primComp, data, boneName);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool SehRbVec4(uintptr_t fn, uintptr_t rb, const float* vec4)
{
    __try {
        ((void(__thiscall*)(uintptr_t, const float*))fn)(rb, vec4);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static uintptr_t EngineRBGetBody(uintptr_t primComp, uint32_t boneName = 0)
{
    uintptr_t pCls = PrimCls();
    if (!g_imgLo || !primComp || !IsObj(primComp) || (pCls && !IsA(primComp, pCls))) return 0;
    uintptr_t vt = U32(primComp);
    if (vt < g_imgLo || vt >= g_imgHi) return 0;
    uintptr_t fn = U32(vt + 0x214);   // UPrimitiveComponent::GetHavokRB(boneName)
    if (fn < g_imgLo || fn >= g_imgHi) return 0;
    uintptr_t rb = SehGetHavokRB(fn, primComp, boneName);
    return rb >= 0x10000 ? rb : 0;
}

static bool WakeRbBoneRaw(uintptr_t primComp, uint32_t boneName)
{
    uintptr_t vt = U32(primComp);
    uintptr_t fn = (vt >= g_imgLo && vt < g_imgHi) ? U32(vt + 0x1A4) : 0;   // WakeRigidBody(boneName)
    return fn >= g_imgLo && fn < g_imgHi && SehPrimCall0(fn, primComp, boneName);
}

static uintptr_t HavokRbFnChecked(uint32_t rva, bool& okOut);

static bool SetHavokVelRb(uintptr_t rb, const float velUU[3], bool addToCurrent)
{
    if (!rb) return false;
    uint8_t mtype = 5;
    if (!Rd(rb + 0xE8, &mtype, 1) || mtype == 4 || mtype == 5) return false;
    float targetUU[3] = { velUU[0], velUU[1], velUU[2] };
    if (addToCurrent) {
        float curM[3] = {};
        if (!Rd(rb + 0x1B0, curM, sizeof curM) || !isfinite(curM[0]) || !isfinite(curM[1]) || !isfinite(curM[2]))
            return false;
        targetUU[0] = curM[0] * 100.0f + velUU[0];
        targetUU[1] = curM[1] * 100.0f + velUU[1];
        targetUU[2] = curM[2] * 100.0f + velUU[2];
    }
    static bool checked, valid;
    static uintptr_t fnAddr;
    if (!checked) {
        checked = true;
        fnAddr = HavokRbFnChecked(0xA7F080, valid);
        Log("engine: Havok setLinearVelocity at exe+A7F080 -> %s (%08X)", valid ? "verified" : "MISMATCH", (unsigned)fnAddr);
    }
    if (!valid || !fnAddr) return false;
    alignas(16) float v[4] = { targetUU[0] * 0.01f, targetUU[1] * 0.01f, targetUU[2] * 0.01f, 0.0f };
    float sp = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (sp > 120.0f) { float s = 120.0f / sp; v[0] *= s; v[1] *= s; v[2] *= s; }
    return SehRbVec4(fnAddr, rb, v);
}

static bool GetSkelMeshRefBones(uintptr_t skelComp, uintptr_t& outBones, uint32_t& outNum)
{
    outBones = 0;
    outNum = 0;
    if (!g_imgLo || !skelComp || !IsObj(skelComp) || !ObjCount()) return false;
    static bool init = false;
    static uintptr_t smcCls = 0;
    static int oSkelMesh = -1;
    if (!init) {
        init = true;
        smcCls = FindObject("Engine.SkeletalMeshComponent");
        oSkelMesh = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
    }
    if (!smcCls || !IsA(skelComp, smcCls) || oSkelMesh <= 0) return false;
    uintptr_t mesh = U32(skelComp + oSkelMesh);
    if (!mesh || !IsObj(mesh)) return false;
    uintptr_t bones = 0;
    uint32_t nRef = 0;
    if (!EngineRefSkeleton(mesh, bones, nRef) || !bones || nRef == 0) return false;
    outBones = bones;
    outNum = (nRef > 256u ? 256u : nRef);
    return true;
}

template <class F> static int ForEachUniqueBoneRB(uintptr_t primComp, F fn)
{
    uintptr_t bones = 0;
    uint32_t nRef = 0;
    if (!GetSkelMeshRefBones(primComp, bones, nRef)) return -1;
    uintptr_t vt = U32(primComp);
    if (vt < g_imgLo || vt >= g_imgHi) return 0;
    uintptr_t fnGetRB = U32(vt + 0x214);
    if (fnGetRB < g_imgLo || fnGetRB >= g_imgHi) return 0;
    uintptr_t seenRB[48] = {};
    int seenN = 0, applied = 0;
    for (uint32_t i = 0; i < nRef; ++i) {
        uint32_t boneFN = U32(bones + i * 0x30 + 0x20);
        if (!boneFN) continue;
        uintptr_t rb = SehGetHavokRB(fnGetRB, primComp, boneFN);
        if (rb < 0x10000) continue;
        bool dup = false;
        for (int k = 0; k < seenN; ++k) if (seenRB[k] == rb) { dup = true; break; }
        if (dup) continue;
        if (seenN < 48) seenRB[seenN++] = rb;
        if (fn(boneFN, rb)) ++applied;
    }
    return applied;
}

bool EngineRBIsDynamic(uintptr_t primComp, uint32_t boneName)
{
    uintptr_t rb = EngineRBGetBody(primComp, boneName);
    if (!rb) return false;
    uint8_t mtype = 5;
    if (!Rd(rb + 0xE8, &mtype, 1)) return false;
    return mtype != 4 && mtype != 5;   // not keyframed (4) or fixed (5)
}

bool EngineRBWake(uintptr_t primComp, uint32_t boneName)
{
    if (!EngineRBGetBody(primComp, boneName)) return false;
    uintptr_t vt = U32(primComp);
    uintptr_t fn = (vt >= g_imgLo && vt < g_imgHi) ? U32(vt + 0x1A4) : 0;   // WakeRigidBody(boneName)
    return fn >= g_imgLo && fn < g_imgHi && SehPrimCall0(fn, primComp, boneName);
}

bool EngineRBSetPosition(uintptr_t primComp, const float posUU[3], uint32_t boneName)
{
    if (!posUU || !isfinite(posUU[0]) || !isfinite(posUU[1]) || !isfinite(posUU[2])) return false;
    if (!EngineRBGetBody(primComp, boneName)) return false;
    uintptr_t vt = U32(primComp);
    uintptr_t fn = (vt >= g_imgLo && vt < g_imgHi) ? U32(vt + 0x198) : 0;   // SetRBPosition(posUU, boneName)
    if (fn < g_imgLo || fn >= g_imgHi) return false;
    alignas(16) float p[4] = { posUU[0], posUU[1], posUU[2], 0.0f };
    return SehPrimCallPtr(fn, primComp, p, boneName);
}

bool EngineRBSetRotation(uintptr_t primComp, const float quatXYZW[4], uint32_t boneName)
{
    if (!quatXYZW || !isfinite(quatXYZW[0]) || !isfinite(quatXYZW[1]) ||
        !isfinite(quatXYZW[2]) || !isfinite(quatXYZW[3])) return false;
    float l2 = quatXYZW[0] * quatXYZW[0] + quatXYZW[1] * quatXYZW[1] +
               quatXYZW[2] * quatXYZW[2] + quatXYZW[3] * quatXYZW[3];
    if (l2 < 1e-6f) return false;
    if (!EngineRBGetBody(primComp, boneName)) return false;
    uintptr_t vt = U32(primComp);
    uintptr_t fn = (vt >= g_imgLo && vt < g_imgHi) ? U32(vt + 0x1A0) : 0;   // SetRBRotation(quat, boneName)
    if (fn < g_imgLo || fn >= g_imgHi) return false;
    float inv = 1.0f / sqrtf(l2);
    alignas(16) float q[4] = { quatXYZW[0] * inv, quatXYZW[1] * inv, quatXYZW[2] * inv, quatXYZW[3] * inv };
    return SehPrimCallPtr(fn, primComp, q, boneName);
}

static uintptr_t HavokRbFnChecked(uint32_t rva, bool& okOut)
{
    static const uint8_t kExpected[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x14 };
    if (!g_imgLo || g_imgLo + rva + 6 >= g_imgHi) { okOut = false; return 0; }
    uintptr_t addr = g_imgLo + rva;
    uint8_t bytes[6] = {};
    if (!Rd(addr, bytes, sizeof bytes) || memcmp(bytes, kExpected, sizeof kExpected) != 0) {
        okOut = false;
        return 0;
    }
    okOut = true;
    return addr;
}

bool EngineRBSetLinearVelocity(uintptr_t primComp, const float velUU[3], uint32_t boneName)
{
    if (!velUU || !isfinite(velUU[0]) || !isfinite(velUU[1]) || !isfinite(velUU[2])) return false;
    uintptr_t rb = EngineRBGetBody(primComp, boneName);
    if (!rb) return false;
    uint8_t mtype = 5;
    if (!Rd(rb + 0xE8, &mtype, 1) || mtype == 4 || mtype == 5) return false;
    static bool checked, valid;
    static uintptr_t fnAddr;
    if (!checked) {
        checked = true;
        fnAddr = HavokRbFnChecked(0xA7F080, valid);
        Log("engine: Havok setLinearVelocity at exe+A7F080 -> %s (%08X)", valid ? "verified" : "MISMATCH", (unsigned)fnAddr);
    }
    if (!valid || !fnAddr) return false;
    alignas(16) float v[4] = { velUU[0] * 0.01f, velUU[1] * 0.01f, velUU[2] * 0.01f, 0.0f };
    float sp = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (sp > 120.0f) { float s = 120.0f / sp; v[0] *= s; v[1] *= s; v[2] *= s; }
    return SehRbVec4(fnAddr, rb, v);
}

bool EngineRBSetAngularVelocity(uintptr_t primComp, const float angVelRad[3], uint32_t boneName)
{
    if (!angVelRad || !isfinite(angVelRad[0]) || !isfinite(angVelRad[1]) || !isfinite(angVelRad[2])) return false;
    uintptr_t rb = EngineRBGetBody(primComp, boneName);
    if (!rb) return false;
    uint8_t mtype = 5;
    if (!Rd(rb + 0xE8, &mtype, 1) || mtype == 4 || mtype == 5) return false;
    static bool checked, valid;
    static uintptr_t fnAddr;
    if (!checked) {
        checked = true;
        fnAddr = HavokRbFnChecked(0xA7F0F0, valid);
        Log("engine: Havok setAngularVelocity at exe+A7F0F0 -> %s (%08X)", valid ? "verified" : "MISMATCH", (unsigned)fnAddr);
    }
    if (!valid || !fnAddr) return false;
    alignas(16) float w[4] = { angVelRad[0], angVelRad[1], angVelRad[2], 0.0f };
    float sp = sqrtf(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
    if (sp > 25.0f) { float s = 25.0f / sp; w[0] *= s; w[1] *= s; w[2] *= s; }
    return SehRbVec4(fnAddr, rb, w);
}

bool EngineRBGetVelocities(uintptr_t primComp, float linVelUU[3], float angVelRad[3], uint32_t boneName)
{
    if (!linVelUU && !angVelRad) return false;
    uintptr_t rb = EngineRBGetBody(primComp, boneName);
    if (!rb) return false;
    uint8_t mtype = 5;
    if (!Rd(rb + 0xE8, &mtype, 1) || mtype == 4 || mtype == 5) return false;
    if (linVelUU) {
        float v[3] = {};
        if (!Rd(rb + 0x1B0, v, sizeof v)) return false;
        if (!isfinite(v[0]) || !isfinite(v[1]) || !isfinite(v[2])) return false;
        linVelUU[0] = v[0] * 100.0f;
        linVelUU[1] = v[1] * 100.0f;
        linVelUU[2] = v[2] * 100.0f;
    }
    if (angVelRad) {
        float w[3] = {};
        if (!Rd(rb + 0x1C0, w, sizeof w)) return false;
        if (!isfinite(w[0]) || !isfinite(w[1]) || !isfinite(w[2])) return false;
        angVelRad[0] = w[0];
        angVelRad[1] = w[1];
        angVelRad[2] = w[2];
    }
    return true;
}

// Direct Havok hkpRigidBody::m_motion.m_linearVelocity helper:
// Verified by disassembly of TFOC.exe:
//   - exe+A7F080 (hkpRigidBody::setLinearVelocity) calls [rb+0xE0]->vtable[+0x40](&rb+0xE0, newVel)
//   - hkpBoxMotion::setLinearVelocity writes movaps [motion+0xD0], xmm0 -> m_linearVelocity is at rb + 0x1B0 (meters/s)!
// Supports BOTH single rigid bodies AND multi-body SkeletalMeshComponent ragdolls with ZERO UFunction dependency!
bool EngineRBSetAllBodiesVel(uintptr_t primComp, const float velUU[3], bool addToCurrent)
{
    uintptr_t pCls = PrimCls();
    if (!primComp || !velUU || !IsObj(primComp) || (pCls && !IsA(primComp, pCls))) return false;
    if (!isfinite(velUU[0]) || !isfinite(velUU[1]) || !isfinite(velUU[2])) return false;

    int updated = ForEachUniqueBoneRB(primComp, [&](uint32_t boneFN, uintptr_t rb) {
        WakeRbBoneRaw(primComp, boneFN);
        return SetHavokVelRb(rb, velUU, addToCurrent);
    });
    if (updated > 0) return true;
    // Single-body StaticMeshComponent / HmDestructibleComponent / root fallback
    return SetHavokVelRb(EngineRBGetBody(primComp, 0), velUU, addToCurrent);
}

// Native Havok hkpMotion::m_gravityFactor setter (verified by disassembly of TFOC.exe+0xA80F51..0xA80F9A):
//   hkpMotion::m_gravityFactor is a 16-bit hkHalf (top 16 bits of IEEE float32) at motion+0x11E == rb+0x1FE!
// Lets thrown Havok chunks & ragdolls follow the exact custom Cybertronian gravity WITHOUT any per-frame
// read-modify-write velocity race (eliminating the deferred-lock mid-air horizontal velocity wipe!).
static bool SetHavokGravFactorSingle(uintptr_t rb, uint16_t halfVal)
{
    if (!rb || rb < 0x10000) return false;
    uint8_t mtype = 5;
    if (!Rd(rb + 0xE8, &mtype, 1) || mtype == 4 || mtype == 5) return false;
    __try {
        *(volatile uint16_t*)(rb + 0x1FE) = halfVal;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool EngineRBSetGravityFactor(uintptr_t primComp, float factor, bool allBodies)
{
    uintptr_t pCls = PrimCls();
    if (!primComp || !IsObj(primComp) || (pCls && !IsA(primComp, pCls))) return false;
    if (!isfinite(factor)) return false;
    float clamped = factor < 0.15f ? 0.15f : (factor > 12.0f ? 12.0f : factor);
    uint32_t fu = 0;
    memcpy(&fu, &clamped, 4);
    uint16_t halfVal = (uint16_t)(fu >> 16);

    if (allBodies) {
        int updated = ForEachUniqueBoneRB(primComp, [&](uint32_t, uintptr_t rb) {
            return SetHavokGravFactorSingle(rb, halfVal);
        });
        if (updated > 0) return true;
    }
    return SetHavokGravFactorSingle(EngineRBGetBody(primComp, 0), halfVal);
}

bool EngineRBWakeAll(uintptr_t primComp)
{
    uintptr_t pCls = PrimCls();
    if (!primComp || !IsObj(primComp) || (pCls && !IsA(primComp, pCls))) return false;
    int woken = ForEachUniqueBoneRB(primComp, [&](uint32_t boneFN, uintptr_t) {
        return WakeRbBoneRaw(primComp, boneFN);
    });
    if (woken > 0) return true;
    return EngineRBWake(primComp, 0);
}

bool EngineRBGetBoneWorldPos(uintptr_t skelComp, uint32_t boneFName, float outPos[3])
{
    if (!boneFName || !outPos || !ObjCount()) return false;
    uintptr_t bones = 0;
    uint32_t nRef = 0;
    if (!GetSkelMeshRefBones(skelComp, bones, nRef)) return false;
    static int oL2W = -2;
    if (oL2W == -2) oL2W = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    if (oL2W <= 0) return false;
    uintptr_t sbData = U32(skelComp + 0x268);
    uint32_t sbNum = U32(skelComp + 0x268 + 4);
    if (sbData < 0x10000 || sbNum == 0) return false;
    uint32_t n = nRef < sbNum ? nRef : sbNum;
    float l2w[16] = {};
    if (!Rd(skelComp + oL2W, l2w, sizeof l2w)) return false;
    for (uint32_t i = 0; i < n; ++i) {
        if (U32(bones + i * 0x30 + 0x20) != boneFName) continue;
        float atom[8] = {};
        if (!Rd(sbData + i * 0x20, atom, sizeof atom)) return false;
        float px = atom[4], py = atom[5], pz = atom[6];
        if (!isfinite(px) || !isfinite(py) || !isfinite(pz)) return false;
        outPos[0] = l2w[12] + px * l2w[0] + py * l2w[4] + pz * l2w[8];
        outPos[1] = l2w[13] + px * l2w[1] + py * l2w[5] + pz * l2w[9];
        outPos[2] = l2w[14] + px * l2w[2] + py * l2w[6] + pz * l2w[10];
        return true;
    }
    return false;
}

// Scans a ragdoll SkeletalMeshComponent's SpaceBases + RefSkeleton and returns the dynamic Havok bone closest
// to `handWorld` (Boneworks-style exact limb/head/torso grab!).
bool EngineFindClosestRBBone(uintptr_t skelComp, const float handWorld[3], uint32_t& outBoneFName,
                             float outBoneWorld[3], float outBoneQuat[4], char* outName, int outNameCap)
{
    outBoneFName = 0;
    if (outName && outNameCap > 0) outName[0] = 0;
    if (!handWorld || !ObjCount()) return false;
    uintptr_t bones = 0;
    uint32_t nRef = 0;
    if (!GetSkelMeshRefBones(skelComp, bones, nRef)) return false;
    static int oL2W = -2;
    if (oL2W == -2) oL2W = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    if (oL2W <= 0) return false;
    uintptr_t sbData = U32(skelComp + 0x268);
    uint32_t sbNum = U32(skelComp + 0x268 + 4);
    if (sbData < 0x10000 || sbNum == 0) return false;
    uint32_t n = nRef < sbNum ? nRef : sbNum;
    float l2w[16] = {};
    if (!Rd(skelComp + oL2W, l2w, sizeof l2w)) return false;
    // Extract orthonormalized L2W rotation quaternion for bone world orientation
    float ax[3] = { l2w[0], l2w[1], l2w[2] };
    float ay[3] = { l2w[4], l2w[5], l2w[6] };
    float az[3] = { l2w[8], l2w[9], l2w[10] };
    auto norm3 = [](float v[3]) {
        float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (l > 1e-5f) { v[0] /= l; v[1] /= l; v[2] /= l; }
    };
    norm3(ax); norm3(ay); norm3(az);
    // UE3 FMatrix rows ax, ay, az -> column-vector rotation matrix M has columns ax, ay, az
    float m00 = ax[0], m01 = ay[0], m02 = az[0];
    float m10 = ax[1], m11 = ay[1], m12 = az[1];
    float m20 = ax[2], m21 = ay[2], m22 = az[2];
    float lq[4] = { 0, 0, 0, 1 };
    {
        float tr = m00 + m11 + m22;
        if (tr > 0.0f) {
            float s = sqrtf(tr + 1.0f) * 2.0f;
            lq[3] = 0.25f * s; lq[0] = (m21 - m12) / s; lq[1] = (m02 - m20) / s; lq[2] = (m10 - m01) / s;
        } else if (m00 > m11 && m00 > m22) {
            float s = sqrtf(1.0f + m00 - m11 - m22) * 2.0f;
            lq[3] = (m21 - m12) / s; lq[0] = 0.25f * s; lq[1] = (m01 + m10) / s; lq[2] = (m02 + m20) / s;
        } else if (m11 > m22) {
            float s = sqrtf(1.0f + m11 - m00 - m22) * 2.0f;
            lq[3] = (m02 - m20) / s; lq[0] = (m01 + m10) / s; lq[1] = 0.25f * s; lq[2] = (m12 + m21) / s;
        } else {
            float s = sqrtf(1.0f + m22 - m00 - m11) * 2.0f;
            lq[3] = (m10 - m01) / s; lq[0] = (m02 + m20) / s; lq[1] = (m12 + m21) / s; lq[2] = 0.25f * s;
        }
    }
    float bestScore = 1e30f;
    uint32_t bestFN = 0;
    float bestW[3] = {}, bestQ[4] = { 0, 0, 0, 1 };
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t fn = U32(bones + i * 0x30 + 0x20);
        if (!fn) continue;
        // Skip decorative Robo armor bones — PhysicsAsset bodies live on core skeleton bones (_XB / Head / Spine / Arm / Leg)
        char bn[64] = "";
        bool haveBn = FNameStr(fn, bn, sizeof bn);
        if (haveBn && (strstr(bn, "Robo") || strstr(bn, "Cloud"))) continue;
        if (!EngineRBIsDynamic(skelComp, fn)) continue;
        float atom[8] = {};   // FBoneAtom: quat[4], pos[3], scale
        if (!Rd(sbData + i * 0x20, atom, sizeof atom)) continue;
        float px = atom[4], py = atom[5], pz = atom[6];
        if (!isfinite(px) || !isfinite(py) || !isfinite(pz)) continue;
        float wx = l2w[12] + px * l2w[0] + py * l2w[4] + pz * l2w[8];
        float wy = l2w[13] + px * l2w[1] + py * l2w[5] + pz * l2w[9];
        float wz = l2w[14] + px * l2w[2] + py * l2w[6] + pz * l2w[10];
        float dx = wx - handWorld[0], dy = wy - handWorld[1], dz = wz - handWorld[2];
        float dist = sqrtf(dx * dx + dy * dy + dz * dz);
        // Prefer torso/hips/spine/head over outer knee/ankle tips when gripping near the middle of a corpse
        const bool isCore = haveBn && (strstr(bn, "Hips") || strstr(bn, "Spine") || strstr(bn, "Pelvis") ||
                                       strstr(bn, "Thoracic") || strstr(bn, "Lumbar") || strstr(bn, "Chest") ||
                                       strstr(bn, "Head"));
        float score = dist - (isCore ? 120.0f : 0.0f);
        if (score < bestScore) {
            bestScore = score;
            bestFN = fn;
            bestW[0] = wx; bestW[1] = wy; bestW[2] = wz;
            // World bone quat = lq * atom.quat
            float bx = atom[0], by = atom[1], bz = atom[2], bw = atom[3];
            bestQ[0] = lq[3] * bx + lq[0] * bw + lq[1] * bz - lq[2] * by;
            bestQ[1] = lq[3] * by - lq[0] * bz + lq[1] * bw + lq[2] * bx;
            bestQ[2] = lq[3] * bz + lq[0] * by - lq[1] * bx + lq[2] * bw;
            bestQ[3] = lq[3] * bw - lq[0] * bx - lq[1] * by - lq[2] * bz;
        }
    }
    if (!bestFN) return false;
    outBoneFName = bestFN;
    if (outBoneWorld) { outBoneWorld[0] = bestW[0]; outBoneWorld[1] = bestW[1]; outBoneWorld[2] = bestW[2]; }
    if (outBoneQuat) { outBoneQuat[0] = bestQ[0]; outBoneQuat[1] = bestQ[1]; outBoneQuat[2] = bestQ[2]; outBoneQuat[3] = bestQ[3]; }
    if (outName && outNameCap > 0) FNameStr(bestFN, outName, outNameCap);
    return true;
}

// Any-bone skeleton access (not only Havok bodies) for live animated pawns: the ref skeleton's bone FNames and the
// component-space SpaceBases pose. Used for the fist-contact grab test and the grip bone of a held enemy.
static bool SkelRefBones(uintptr_t skelComp, uintptr_t& bones, uint32_t& n)
{
    bones = 0;
    n = 0;
    uintptr_t b = 0;
    uint32_t nRef = 0;
    if (!GetSkelMeshRefBones(skelComp, b, nRef)) return false;
    uint32_t sbNum = U32(skelComp + 0x268 + 4);
    if (sbNum == 0) return false;
    bones = b;
    n = nRef < sbNum ? nRef : sbNum;
    return true;
}

int EngineSkelBoneCount(uintptr_t skelComp)
{
    uintptr_t bones = 0;
    uint32_t n = 0;
    return SkelRefBones(skelComp, bones, n) ? (int)n : 0;
}

uint32_t EngineSkelBoneFName(uintptr_t skelComp, int idx, char* outName, int outNameCap)
{
    if (outName && outNameCap > 0) outName[0] = 0;
    uintptr_t bones = 0;
    uint32_t n = 0;
    if (idx < 0 || !SkelRefBones(skelComp, bones, n) || (uint32_t)idx >= n) return 0;
    uint32_t fn = U32(bones + idx * 0x30 + 0x20);
    if (fn && outName && outNameCap > 0) FNameStr(fn, outName, outNameCap);
    return fn;
}

// Parent bone index of a reference-skeleton bone (FMeshBone.ParentIndex at +0x28, as body.cpp reads it); -1 for the
// root or an index that does not point at an earlier bone.
int EngineSkelBoneParent(uintptr_t skelComp, int idx)
{
    uintptr_t bones = 0;
    uint32_t n = 0;
    if (idx <= 0 || !SkelRefBones(skelComp, bones, n) || (uint32_t)idx >= n) return -1;
    int p = (int)U32(bones + idx * 0x30 + 0x28);
    return (p >= 0 && p < idx) ? p : -1;
}

bool EngineSkelBoneComp(uintptr_t skelComp, int idx, float outComp[3])
{
    uintptr_t bones = 0;
    uint32_t n = 0;
    if (!outComp || idx < 0 || !SkelRefBones(skelComp, bones, n) || (uint32_t)idx >= n) return false;
    uintptr_t sbData = U32(skelComp + 0x268);
    if (sbData < 0x10000) return false;
    float atom[8] = {};   // FBoneAtom: quat[4], pos[3], scale
    if (!Rd(sbData + idx * 0x20, atom, sizeof atom)) return false;
    if (!isfinite(atom[4]) || !isfinite(atom[5]) || !isfinite(atom[6])) return false;
    if (fabsf(atom[4]) > 1e5f || fabsf(atom[5]) > 1e5f || fabsf(atom[6]) > 1e5f) return false;
    outComp[0] = atom[4];
    outComp[1] = atom[5];
    outComp[2] = atom[6];
    return true;
}

bool EngineCompLocalToWorld(uintptr_t primComp, float outL2W[16])
{
    if (!primComp || !outL2W || !IsObj(primComp) || !ObjCount()) return false;
    static int oL2W = -2;
    if (oL2W == -2) oL2W = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    if (oL2W <= 0 || !Rd(primComp + oL2W, outL2W, 16 * sizeof(float))) return false;
    for (int i = 0; i < 16; ++i)
        if (!isfinite(outL2W[i])) return false;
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
    TArr names = RefreshNamesSafe();
    RefreshObjs();
    TArr objs = ObjArraySnapshot();
    // the files (9 MB) only when asked: [Debug] Dumps=1, a test run, or BinariesVR\tfocvr_dump.txt
    bool files = g_cfg.debugDumps || getenv("TFOCVR_OFFSCREEN") || !strcmp(why, "request");
    FILE* f = files ? _wfopen((dir + L"tfocvr_names.txt").c_str(), L"w") : nullptr;
    if (f) {
        char s[256];
        for (uint32_t i = 0; i < names.num; i++)
            if (NameStr(i, s, sizeof s)) fprintf(f, "%u %s\n", i, s);
        fclose(f);
    }
    std::map<uintptr_t, int> classes;
    uint32_t live = 0, badIndex = 0;
    f = files ? _wfopen((dir + L"tfocvr_objects.txt").c_str(), L"w") : nullptr;
    if (f) {
        fprintf(f, "# index address vtableRVA class path\n");
        for (uint32_t i = 0; i < objs.num; i++) {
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
        why, names.num, live, objs.num, badIndex, (unsigned)classes.size(), s.c_str());
}

static DWORD WINAPI ScanThread(LPVOID)
{
    DWORD t0 = GetTickCount();
    while (!FindNames()) {
        if (GetTickCount() - t0 > 120000) { Log("engine: GNames not found in 120 s"); return 0; }
        Sleep(50);
    }
    while (!FindObjects()) {
        if (GetTickCount() - t0 > 180000) { Log("engine: GObjects not found in 180 s"); return 0; }
        Sleep(100);
    }
    while (!FindClassTable() && GetTickCount() - t0 < 240000) Sleep(100);
    // Warm up the incremental FName & GObjects index on the background thread so game-thread FindObject() takes < 0.3 ms.
    SyncNameIndex();
    SyncObjIndex();
    Dump("startup");
    bool dumped60 = false;
    std::wstring req = ModDir() + L"tfocvr_dump.txt";
    uint32_t lastBgObjs = ObjCount();
    for (;;) {
        Sleep(1000);
        uint32_t curObjs = ObjCount();
        if (curObjs > lastBgObjs + 1000u || curObjs + 1000u < lastBgObjs) {
            SyncNameIndex();
            SyncObjIndex();
            lastBgObjs = curObjs;
        }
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

static void (__fastcall* g_origFn872AA0)(void* self, void*) = nullptr;
static uint32_t (__fastcall* g_origFn7560B0)(void* self, void*) = nullptr;
static void (__fastcall* g_origFn620930)(void* comp, void*, uint32_t bWillReattach) = nullptr;
static void (__fastcall* g_origFn851CF0)(void* self, void*, void* a1, void* a2) = nullptr;
static void (__fastcall* g_origFn4D1710)(void* self, void*, void* inScene, void* inOwner, void* l2w) = nullptr;

static bool InExeImg(uintptr_t p)
{
    uintptr_t lo = g_imgLo, hi = g_imgHi;
    if (!lo || hi <= lo) {
        uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
        if (!base) return false;
        auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
        lo = (uintptr_t)base;
        hi = lo + nt->OptionalHeader.SizeOfImage;
    }
    return p >= lo && p < hi;
}

bool EngineInExe(uintptr_t addr)
{
    return InExeImg(addr);
}

bool EngineIsKnownTfocExe(uintptr_t* outBase)
{
    static int s_known = -1;
    static uintptr_t s_base = 0;
    if (s_known < 0) {
        uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
        if (base) {
            auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
            s_base = (uintptr_t)base;
            s_known = (nt->FileHeader.TimeDateStamp == 1347326875u) ? 1 : 0;
        } else {
            s_known = 0;
        }
    }
    if (outBase) *outBase = s_base;
    return s_known == 1;
}

bool EngineRefSkeleton(uintptr_t skelMesh, uintptr_t& outRef, uint32_t& outCount)
{
    outRef = 0;
    outCount = 0;
    if (!skelMesh) return false;
    uintptr_t base = g_imgLo ? g_imgLo : (uintptr_t)GetModuleHandleW(nullptr);
    if (!base) return false;
    uint32_t hdr[2] = {};
    if (!Rd(base + 0x1601A60u, hdr, sizeof hdr) || !hdr[0] || !hdr[1]) return false;
    uint32_t slot = U32(skelMesh + 0x4Cu);
    if (slot >= hdr[1]) return false;
    uintptr_t ent = U32(hdr[0] + slot * 4u);
    if (!ent) return false;
    uint32_t arr[2] = {};
    if (!Rd(ent + 0x48u, arr, sizeof arr) || arr[0] < 0x10000u || !arr[1] || arr[1] > 1024u) return false;
    outRef = arr[0];
    outCount = arr[1];
    return true;
}

static void __fastcall HookFn620930(void* comp, void*, uint32_t bWillReattach)
{
    if (!comp || (uintptr_t)comp < 0x10000) return;
    uintptr_t c = (uintptr_t)comp;
    uintptr_t target = U32(c + 0x30);
    uintptr_t vt0 = target >= 0x10000 ? U32(target) : 0;
    uintptr_t vt10 = target >= 0x10000 ? U32(target + 0x10) : 0;
    if (!target || !InExeImg(vt0) || !InExeImg(vt10)) {
        static DWORD s_lastLog = 0;
        DWORD now = GetTickCount();
        if (now - s_lastLog > 500) {
            s_lastLog = now;
            Log("engine: guarded freed/stale detach target %08X (vt0=%08X vt10=%08X) at +0x620930",
                (unsigned)target, (unsigned)vt0, (unsigned)vt10);
        }
        *(volatile uint32_t*)(c + 0x30) = 0;
        *(volatile uint32_t*)(c + 0x3C) = 0;
        *(volatile uint32_t*)(c + 0x38) &= ~1u;
        return;
    }
    g_origFn620930(comp, nullptr, bWillReattach);
}

static void __fastcall HookFn851CF0(void* self, void*, void* a1, void* a2)
{
    if (!self || (uintptr_t)self < 0x10010) return;
    uintptr_t obj = (uintptr_t)self - 0x10u;
    uintptr_t vt = U32(obj);
    if (!InExeImg(vt)) {
        static DWORD s_lastLog = 0;
        DWORD now = GetTickCount();
        if (now - s_lastLog > 500) {
            s_lastLog = now;
            Log("engine: guarded freed object %08X (vt=%08X) at +0x851CF0", (unsigned)obj, (unsigned)vt);
        }
        return;
    }
    g_origFn851CF0(self, nullptr, a1, a2);
}
static void __fastcall HookFn4D1710(void* self, void*, void* inScene, void* inOwner, void* l2w)
{
    uintptr_t obj = (uintptr_t)self;
    uintptr_t vt = 0;
    if (!obj || obj < 0x10000u || (obj & 3u) != 0 || !Rd(obj, &vt, 4) || !InExeImg(vt)) {
        static DWORD s_lastLog = 0;
        DWORD now = GetTickCount();
        if (now - s_lastLog > 500) {
            s_lastLog = now;
            Log("engine: guarded invalid UActorComponent %08X (owner=%08X) at +0x4D1710",
                (unsigned)obj, (unsigned)(uintptr_t)inOwner);
        }
        return;
    }
    static std::atomic<uintptr_t> s_goodVt[64];
    const uint32_t vtIdx = (uint32_t)((vt >> 2) ^ (vt >> 11)) & 63u;
    bool vtGood = (s_goodVt[vtIdx].load(std::memory_order_relaxed) == vt);
    if (!vtGood) {
        uintptr_t slots[7] = {}; // +0x14C .. +0x164 inclusive (28 bytes)
        vtGood = Rd(vt + 0x14C, slots, sizeof slots) &&
                 InExeImg(slots[0]) && InExeImg(slots[1]) &&
                 InExeImg(slots[4]) && InExeImg(slots[6]);
        if (vtGood) s_goodVt[vtIdx].store(vt, std::memory_order_relaxed);
    }
    if (!vtGood) {
        static DWORD s_lastLog = 0;
        DWORD now = GetTickCount();
        if (now - s_lastLog > 500) {
            s_lastLog = now;
            Log("engine: guarded freed/corrupt UActorComponent %08X (vt=%08X, owner=%08X) at +0x4D1710",
                (unsigned)obj, (unsigned)vt, (unsigned)(uintptr_t)inOwner);
        }
        return;
    }
    uintptr_t sc = (uintptr_t)inScene;
    uintptr_t ow = (uintptr_t)inOwner;
    if ((sc && (sc < 0x10000u || !InExeImg(U32(sc)))) || (ow && !IsObj(ow))) {
        static DWORD s_lastLog = 0;
        DWORD now = GetTickCount();
        if (now - s_lastLog > 500) {
            s_lastLog = now;
            Log("engine: guarded invalid ConditionalAttach args (obj=%08X, scene=%08X, owner=%08X) at +0x4D1710",
                (unsigned)obj, (unsigned)sc, (unsigned)ow);
        }
        return;
    }
    uint32_t flags38 = U32(obj + 0x38);
    if (flags38 & 1u) {
        uintptr_t oldScene = U32(obj + 0x30);
        uintptr_t oldOwner = U32(obj + 0x3C);
        uintptr_t oldScVt = (oldScene >= 0x10000u) ? U32(oldScene) : 0;
        if (!oldScene || !InExeImg(oldScVt) || (oldOwner && !IsObj(oldOwner))) {
            *(volatile uint32_t*)(obj + 0x30) = 0;
            *(volatile uint32_t*)(obj + 0x3C) = 0;
            *(volatile uint32_t*)(obj + 0x38) = flags38 & ~1u;
            Log("engine: scrubbed stale attachment on %08X before +0x4D1710 (oldScene=%08X oldOwner=%08X)",
                (unsigned)obj, (unsigned)oldScene, (unsigned)oldOwner);
        }
    }
    g_origFn4D1710(self, nullptr, inScene, inOwner, l2w);
}
static void __fastcall HookFn872AA0(void* self, void*)
{
    if (!self || (uintptr_t)self < 0x10000) return;
    uintptr_t wi = U32((uintptr_t)self + 0x94);
    if (wi >= 0x10000) {
        uint8_t nm = 0;
        if (Rd(wi + 0x3E4, &nm, 1) && nm != 0 && nm != 3) {
            uintptr_t game = U32(wi + 0x40C);
            if (!game || game < 0x10000) {
                static DWORD s_lastLog = 0;
                DWORD now = GetTickCount();
                if (now - s_lastLog > 1000) {
                    s_lastLog = now;
                    Log("engine: guarded NULL WorldInfo->Game at +0x872AA0 during travel (actor=%08X wi=%08X nm=%u)",
                        (unsigned)(uintptr_t)self, (unsigned)wi, (unsigned)nm);
                }
                return;
            }
        }
    }
    g_origFn872AA0(self, nullptr);
}

static uint32_t __fastcall HookFn7560B0(void* self, void*)
{
    if ((uintptr_t)self < 0x10000) return 0;
    return g_origFn7560B0(self, nullptr);
}

static void PruneStaleWorldDelegates()
{
    uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
    if (!base) return;
    uintptr_t gworld = U32((uintptr_t)(base + 0x15FDBD0u));
    if (!gworld || !IsObj(gworld)) return;

    char wpath[256] = "";
    if (!ObjPath(gworld, wpath, sizeof wpath) || !wpath[0]) return;
    const char* dot = strchr(wpath, '.');
    std::string pkg = dot ? std::string(wpath, (size_t)(dot - wpath)) : std::string(wpath);
    if (pkg.empty() || !_stricmp(pkg.c_str(), "Transient")) return;
    const std::string pkgDot = pkg + ".";

    static uintptr_t advCls = 0;
    static int arrOffs[7] = { -2, -1, -1, -1, -1, -1, -1 };
    static int delOffs[7] = { -1, -1, -1, -1, -1, -1, -1 };
    if (arrOffs[0] == -2) {
        advCls = FindObject("Demonware.DemonwareSessionAdvertiser");
        if (!advCls) advCls = FindObject("TransGame.TransformersSessionAdvertiser");
        static const char* kArrProps[7] = {
            "CreateOnlineGameCompleteDelegates",
            "UpdateOnlineGameCompleteDelegates",
            "DestroyOnlineGameCompleteDelegates",
            "RegisterPlayerCompleteDelegates",
            "UnregisterPlayerCompleteDelegates",
            "StartOnlineGameCompleteDelegates",
            "EndOnlineGameCompleteDelegates",
        };
        static const char* kDelProps[7] = {
            "__OnCreateOnlineGameComplete__Delegate",
            "__OnDestroyOnlineGameComplete__Delegate",
            "__OnUpdateOnlineGameComplete__Delegate",
            "__OnRegisterPlayerComplete__Delegate",
            "__OnUnregisterPlayerComplete__Delegate",
            "__OnStartOnlineGameComplete__Delegate",
            "__OnEndOnlineGameComplete__Delegate",
        };
        auto resolveAdvProp = [](const char* prop) -> int {
            std::string p1 = std::string("Demonware.DemonwareSessionAdvertiser.") + prop;
            int off = PropOffset(p1.c_str());
            if (off < 0) {
                std::string p2 = std::string("TransGame.TransformersSessionAdvertiser.") + prop;
                off = PropOffset(p2.c_str());
            }
            return off;
        };
        for (int i = 0; i < 7; ++i) arrOffs[i] = resolveAdvProp(kArrProps[i]);
        for (int i = 0; i < 7; ++i) delOffs[i] = resolveAdvProp(kDelProps[i]);
        if (arrOffs[0] == -2) arrOffs[0] = -1;
    }
    if (!advCls) return;

    int pruned = 0;
    const uint32_t total = ObjCount();
    uintptr_t objs[256];
    uint16_t cids[256];
    for (uint32_t baseIdx = 0; baseIdx < total; ) {
        uint32_t got = ObjRun(baseIdx, 256, objs, cids);
        if (!got) { baseIdx += 256; continue; }
        for (uint32_t k = 0; k < got; ++k) {
            uintptr_t o = objs[k];
            if (!o || !IsObj(o) || !IsA(o, advCls)) continue;
            char nm[96] = "";
            if (!ObjName(o, nm, sizeof nm) || !strncmp(nm, "Default__", 9)) continue;

            for (int off : arrOffs) {
                if (off < 0) continue;
                struct { uintptr_t data; int32_t num; int32_t max; } a = {};
                if (!Rd(o + off, &a, sizeof a)) continue;
                if (a.data < 0x10000 || a.num <= 0 || a.num > 256 || a.max < a.num) continue;
                for (int32_t i = 0; i < a.num; ++i) {
                    uintptr_t target = U32(a.data + (uintptr_t)i * 16u);
                    if (!target || !IsObj(target)) continue;
                    char tpath[256] = "";
                    if (!ObjPath(target, tpath, sizeof tpath)) continue;
                    if (_strnicmp(tpath, pkgDot.c_str(), pkgDot.size()) != 0) continue;
                    if (i + 1 < a.num) {
                        memmove((void*)(a.data + (uintptr_t)i * 16u),
                                (void*)(a.data + (uintptr_t)(i + 1) * 16u),
                                (size_t)(a.num - 1 - i) * 16u);
                    }
                    memset((void*)(a.data + (uintptr_t)(a.num - 1) * 16u), 0, 16u);
                    --a.num;
                    *(volatile int32_t*)(o + off + 4) = a.num;
                    ++pruned;
                    --i;
                }
            }

            for (int off : delOffs) {
                if (off < 0) continue;
                uintptr_t target = U32(o + off);
                if (!target || !IsObj(target)) continue;
                char tpath[256] = "";
                if (!ObjPath(target, tpath, sizeof tpath)) continue;
                if (_strnicmp(tpath, pkgDot.c_str(), pkgDot.size()) != 0) continue;
                memset((void*)(o + off), 0, 16u);
                ++pruned;
            }
        }
        baseIdx += got;
    }
    if (pruned > 0) {
        Log("engine: pruned %d stale DemonwareSessionAdvertiser delegate(s) for outgoing \"%s\"", pruned, pkg.c_str());
    }
}

typedef void(__fastcall* UnloadOldWorldFn)(void* self, void* edx, void* a1, void* a2, void* a3);
static UnloadOldWorldFn g_origUnloadOldWorld = nullptr;
static void __fastcall HookUnloadOldWorld(void* self, void* edx, void* a1, void* a2, void* a3)
{
    CustomCharDeactivate("world unload");
    BossModeOnWorldUnload();
    BodyOnWorldUnload();
    PullOnWorldUnload();
    WeaponsOnWorldUnload();
    FuseOnWorldUnload();
    LeverOnWorldUnload();
    UIOnWorldUnload();
    PruneStaleWorldDelegates();
    {
        AcquireSRWLockExclusive(&g_parentLock);
        g_parentOf.clear();
        ReleaseSRWLockExclusive(&g_parentLock);
    }
    g_origUnloadOldWorld(self, edx, a1, a2, a3);
}

typedef void(__thiscall* ProcessServerTravelFn)(void* gameInfoVfs, void* urlFStr, uint32_t bAbsolute);
static ProcessServerTravelFn g_origProcessServerTravel = nullptr;
static void __fastcall HookProcessServerTravel(void* gameInfoVfs, void*, void* urlFStr, uint32_t bAbsolute)
{
    if (gameInfoVfs && (uintptr_t)gameInfoVfs >= 0x10000u) {
        uintptr_t game = (uintptr_t)gameInfoVfs - 0x10u;
        static int oSeamless = -2, oNetErr = -1;
        static uint32_t mSeamless = 0, mNetErr = 0;
        if (oSeamless == -2) {
            oSeamless = PropOffset("Engine.GameInfo.bUseSeamlessTravel", &mSeamless);
            oNetErr = PropOffset("Engine.GameInfo.bHasNetworkError", &mNetErr);
        }
        uint32_t sv = 0;
        if (IsObj(game) && oSeamless >= 0 && mSeamless && Rd(game + oSeamless, &sv, 4) && (sv & mSeamless)) {
            *(volatile uint32_t*)(game + oSeamless) = sv & ~mSeamless;
            Log("engine: ProcessServerTravel: cleared GameInfo.bUseSeamlessTravel on %08X (guards +69609F UAF)", (unsigned)game);
        }
        uint32_t nv = 0;
        if (IsObj(game) && oNetErr >= 0 && mNetErr && Rd(game + oNetErr, &nv, 4) && (nv & mNetErr)) {
            *(volatile uint32_t*)(game + oNetErr) = nv & ~mNetErr;
        }
    }
    if (g_origProcessServerTravel) g_origProcessServerTravel(gameInfoVfs, urlFStr, bAbsolute);
}

typedef void(__thiscall* ClientReturnToPartyFn)(void* pcVfs);
static ClientReturnToPartyFn g_origClientReturnToParty = nullptr;
static void __fastcall HookClientReturnToParty(void* pcVfs, void*)
{
    if (NetGetUiState().tcpDriver) {
        Log("engine: suppressed offline Demonware ClientReturnToParty (preventing disconnect kick)");
        return;
    }
    if (g_origClientReturnToParty) g_origClientReturnToParty(pcVfs);
}

typedef void(__thiscall* Fn593520)(void* self);
static Fn593520 g_origFn593520 = nullptr;

static bool SehCallNetConnTick(Fn593520 fn, void* self)
{
    __try {
        fn(self);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void __fastcall HookFn593520(void* self, void*)
{
    if (!self || (uintptr_t)self < 0x10000 || !g_origFn593520) return;
    uintptr_t driver = 0;
    if (!Rd((uintptr_t)self + 0x54u, &driver, 4) || driver < 0x10000) {
        static DWORD s_lastNullDrvLog = 0;
        DWORD now = GetTickCount();
        if (now - s_lastNullDrvLog > 3000) {
            s_lastNullDrvLog = now;
            Log("engine: guarded UNetConnection::Tick with null Driver (conn=%08X drv=%08X)",
                (unsigned)(uintptr_t)self, (unsigned)driver);
        }
        return;
    }
    if (!SehCallNetConnTick(g_origFn593520, self)) {
        static DWORD s_lastSehLog = 0;
        DWORD now = GetTickCount();
        if (now - s_lastSehLog > 3000) {
            s_lastSehLog = now;
            Log("engine: guarded SEH fault inside UNetConnection::Tick (conn=%08X drv=%08X)",
                (unsigned)(uintptr_t)self, (unsigned)driver);
        }
    }
}

void EngineInstallTravelGuards()
{
    static bool s_done = false;
    if (s_done) return;
    uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
    if (!base) return;
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != 1347326875u) return;
    s_done = true;

    constexpr uint32_t kRvaActorCheck872AA0 = 0x872AA0u;
    constexpr uint32_t kRvaRoleCheck7560B0 = 0x7560B0u;
    constexpr uint32_t kRvaUnloadOldWorld = 0x952920u;
    constexpr uint32_t kRvaCompDetach620930 = 0x620930u;
    constexpr uint32_t kRvaDetachNotify851CF0 = 0x851CF0u;
    constexpr uint32_t kRvaNetConnTick593520 = 0x593520u;
    static const uint8_t kSig1[9] = { 0x56, 0x8B, 0xF1, 0x8B, 0x86, 0x94, 0x00, 0x00, 0x00 };
    static const uint8_t kSig2[8] = { 0x8B, 0x81, 0x94, 0x00, 0x00, 0x00, 0x85, 0xC0 };
    static const uint8_t kSig4[12] = { 0x8B, 0x49, 0x30, 0x8B, 0x41, 0x10, 0x8B, 0x50, 0x60, 0x83, 0xC1, 0x10 };
    static const uint8_t kSig5[10] = { 0x56, 0x57, 0x8B, 0x7C, 0x24, 0x0C, 0x8B, 0xF1, 0x85, 0xFF };

    uint8_t got1[9] = {}, got2[8] = {}, got3[9] = {}, got4[12] = {}, got5[10] = {}, got6[9] = {};
    bool ok1 = false, ok2 = false, ok3 = false, ok4 = false, ok5 = false, ok6 = false;
    if (Rd((uintptr_t)(base + kRvaActorCheck872AA0), got1, sizeof got1) && !memcmp(got1, kSig1, sizeof kSig1)) {
        MH_STATUS s = MH_CreateHook(base + kRvaActorCheck872AA0, (void*)HookFn872AA0, (void**)&g_origFn872AA0);
        if (s == MH_OK) s = MH_EnableHook(base + kRvaActorCheck872AA0);
        ok1 = (s == MH_OK);
    }
    if (Rd((uintptr_t)(base + kRvaRoleCheck7560B0), got2, sizeof got2) && !memcmp(got2, kSig2, sizeof kSig2)) {
        MH_STATUS s = MH_CreateHook(base + kRvaRoleCheck7560B0, (void*)HookFn7560B0, (void**)&g_origFn7560B0);
        if (s == MH_OK) s = MH_EnableHook(base + kRvaRoleCheck7560B0);
        ok2 = (s == MH_OK);
    }
    uint32_t seh3 = 0;
    if (Rd((uintptr_t)(base + kRvaUnloadOldWorld), got3, sizeof got3) &&
        got3[0] == 0x6A && got3[1] == 0xFF && got3[2] == 0x68 && got3[7] == 0x64 && got3[8] == 0xA1) {
        memcpy(&seh3, got3 + 3, 4);
        if (seh3 == (uint32_t)(uintptr_t)(base + 0xD978E8u)) {
            MH_STATUS s = MH_CreateHook(base + kRvaUnloadOldWorld, (void*)HookUnloadOldWorld, (void**)&g_origUnloadOldWorld);
            if (s == MH_OK) s = MH_EnableHook(base + kRvaUnloadOldWorld);
            ok3 = (s == MH_OK);
        }
    }
    if (Rd((uintptr_t)(base + kRvaCompDetach620930), got4, sizeof got4) && !memcmp(got4, kSig4, sizeof kSig4)) {
        MH_STATUS s = MH_CreateHook(base + kRvaCompDetach620930, (void*)HookFn620930, (void**)&g_origFn620930);
        if (s == MH_OK) s = MH_EnableHook(base + kRvaCompDetach620930);
        ok4 = (s == MH_OK);
    }
    if (Rd((uintptr_t)(base + kRvaDetachNotify851CF0), got5, sizeof got5) && !memcmp(got5, kSig5, sizeof kSig5)) {
        MH_STATUS s = MH_CreateHook(base + kRvaDetachNotify851CF0, (void*)HookFn851CF0, (void**)&g_origFn851CF0);
        if (s == MH_OK) s = MH_EnableHook(base + kRvaDetachNotify851CF0);
        ok5 = (s == MH_OK);
    }
    uint32_t seh6 = 0;
    if (Rd((uintptr_t)(base + kRvaNetConnTick593520), got6, sizeof got6) &&
        got6[0] == 0x6A && got6[1] == 0xFF && got6[2] == 0x68 && got6[7] == 0x64 && got6[8] == 0xA1) {
        memcpy(&seh6, got6 + 3, 4);
        if (seh6 == (uint32_t)(uintptr_t)(base + 0xDA2210u)) {
            MH_STATUS s = MH_CreateHook(base + kRvaNetConnTick593520, (void*)HookFn593520, (void**)&g_origFn593520);
            if (s == MH_OK) s = MH_EnableHook(base + kRvaNetConnTick593520);
            ok6 = (s == MH_OK);
        }
    }
    // Guard missing NULL check in UTnWeapon::InstantFire client multi-pellet bone lookup (+0x4CECDF):
    // when Cast<USkeletalMeshComponent>(Impact.HitInfo.HitComponent) fails, vanilla code sets edi=0x10 and
    // immediately dereferences [edi+0x1F8] (0x208 -> C0000005). Jump cleanly to +0x4CEDE1 (mov eax,[esp+18h]).
    bool ok7 = false;
    {
        constexpr uint32_t kRvaInstantFireCastFail = 0x4CECDDu;
        constexpr uint32_t kRvaInstantFireSkipBone = 0x4CEDE1u;
        static const uint8_t kSig7[13] = {
            0x75, 0x05, 0xBF, 0x10, 0x00, 0x00, 0x00, 0x8B, 0x8F, 0xF8, 0x01, 0x00, 0x00
        };
        static const uint8_t kTgt7[4] = { 0x8B, 0x44, 0x24, 0x18 };
        uint8_t got7[13] = {}, gotTgt7[4] = {};
        if (Rd((uintptr_t)(base + kRvaInstantFireCastFail), got7, sizeof got7) &&
            !memcmp(got7, kSig7, sizeof kSig7) &&
            Rd((uintptr_t)(base + kRvaInstantFireSkipBone), gotTgt7, sizeof gotTgt7) &&
            !memcmp(gotTgt7, kTgt7, sizeof kTgt7)) {
            uint8_t* patchAt = base + kRvaInstantFireCastFail + 2; // +0x4CECDF
            DWORD oldProt = 0;
            if (VirtualProtect(patchAt, 5, PAGE_EXECUTE_READWRITE, &oldProt)) {
                static const uint8_t kJmpSkip[5] = { 0xE9, 0xFD, 0x00, 0x00, 0x00 };
                memcpy(patchAt, kJmpSkip, 5);
                VirtualProtect(patchAt, 5, oldProt, &oldProt);
                FlushInstructionCache(GetCurrentProcess(), patchAt, 5);
                ok7 = true;
            }
        }
    }
    bool ok8 = false, ok9 = false;
    {
        constexpr uint32_t kRvaProcessServerTravel = 0x15FEC0u;
        constexpr uint32_t kRvaClientReturnToParty = 0x8C30C0u;
        uint8_t got8[9] = {}, got9[9] = {};
        uint32_t seh8 = 0, seh9 = 0;
        if (Rd((uintptr_t)(base + kRvaProcessServerTravel), got8, sizeof got8) &&
            got8[0] == 0x6A && got8[1] == 0xFF && got8[2] == 0x68 && got8[7] == 0x64 && got8[8] == 0xA1) {
            memcpy(&seh8, got8 + 3, 4);
            if (seh8 == (uint32_t)(uintptr_t)(base + 0xD967C2u)) {
                MH_STATUS s = MH_CreateHook(base + kRvaProcessServerTravel, (void*)HookProcessServerTravel, (void**)&g_origProcessServerTravel);
                if (s == MH_OK) s = MH_EnableHook(base + kRvaProcessServerTravel);
                ok8 = (s == MH_OK);
            }
        }
        if (Rd((uintptr_t)(base + kRvaClientReturnToParty), got9, sizeof got9) &&
            got9[0] == 0x6A && got9[1] == 0xFF && got9[2] == 0x68 && got9[7] == 0x64 && got9[8] == 0xA1) {
            memcpy(&seh9, got9 + 3, 4);
            if (seh9 == (uint32_t)(uintptr_t)(base + 0xD97C70u)) {
                MH_STATUS s = MH_CreateHook(base + kRvaClientReturnToParty, (void*)HookClientReturnToParty, (void**)&g_origClientReturnToParty);
                if (s == MH_OK) s = MH_EnableHook(base + kRvaClientReturnToParty);
                ok9 = (s == MH_OK);
            }
        }
    }
    bool ok10 = false;
    {
        constexpr uint32_t kRvaCompCondAttach4D1710 = 0x4D1710u;
        static const uint8_t kSig10[14] = {
            0x56, 0x8B, 0xF1, 0xF6, 0x46, 0x38, 0x01, 0x74, 0x05, 0xE8, 0xE2, 0xD6, 0x1D, 0x00
        };
        uint8_t got10[14] = {};
        if (Rd((uintptr_t)(base + kRvaCompCondAttach4D1710), got10, sizeof got10) &&
            !memcmp(got10, kSig10, sizeof kSig10)) {
            MH_STATUS s = MH_CreateHook(base + kRvaCompCondAttach4D1710, (void*)HookFn4D1710, (void**)&g_origFn4D1710);
            if (s == MH_OK) s = MH_EnableHook(base + kRvaCompCondAttach4D1710);
            ok10 = (s == MH_OK);
        }
    }
    Log("engine: ServerTravel/Checkpoint crash guards (+0x872AA0=%s, +0x7560B0=%s, +0x952920=%s, +0x620930=%s, +0x851CF0=%s, +0x593520=%s, +0x4CECDF=%s, +0x15FEC0=%s, +0x8C30C0=%s, +0x4D1710=%s)",
        ok1 ? "ok" : "skip", ok2 ? "ok" : "skip", ok3 ? "ok" : "skip", ok4 ? "ok" : "skip", ok5 ? "ok" : "skip", ok6 ? "ok" : "skip", ok7 ? "ok" : "skip",
        ok8 ? "ok" : "skip", ok9 ? "ok" : "skip", ok10 ? "ok" : "skip");
}

int EngineWorldNetMode(uintptr_t actor)
{
    if (!actor || !IsObj(actor) || !ObjCount()) return 0;
    static int oWorldInfo = -2, oNetMode = -2;
    if (oWorldInfo == -2) oWorldInfo = PropOffset("Engine.Actor.WorldInfo");
    if (oNetMode == -2) oNetMode = PropOffset("Engine.WorldInfo.NetMode");
    if (oWorldInfo < 0 || oNetMode < 0) return 0;
    uintptr_t wi = U32(actor + oWorldInfo);
    if (!wi || !IsObj(wi)) return 0;
    uint8_t nm = 0;
    if (!Rd(wi + oNetMode, &nm, 1)) return 0;
    return nm <= 3 ? (int)nm : 0;
}

int EngineActorRole(uintptr_t actor)
{
    if (!actor || !IsObj(actor) || !ObjCount()) return 3;
    static int oRole = -2;
    if (oRole == -2) oRole = PropOffset("Engine.Actor.Role");
    if (oRole < 0) return 3;
    uint8_t role = 3;
    if (!Rd(actor + oRole, &role, 1)) return 3;
    return (int)role;
}

int EngineActorRemoteRole(uintptr_t actor)
{
    if (!actor || !IsObj(actor) || !ObjCount()) return 0;
    static int oRemRole = -2;
    if (oRemRole == -2) oRemRole = PropOffset("Engine.Actor.RemoteRole");
    if (oRemRole < 0) return 0;
    uint8_t role = 0;
    if (!Rd(actor + oRemRole, &role, 1)) return 0;
    return (int)role;
}

bool EngineIsMultiplayer(uintptr_t actor)
{
    return EngineWorldNetMode(actor) != 0;
}

bool EngineIsNetworkClient(uintptr_t actor)
{
    return EngineWorldNetMode(actor) == 3 || EngineActorRole(actor) < 3;
}

bool EngineIsPvpFreeForAll(uintptr_t actor)
{
    if (!actor || !IsObj(actor) || !ObjCount()) return false;
    static int oWi = -2, oGame = -2, oGri = -2, oGameCls = -2;
    if (oWi == -2) {
        oWi = PropOffset("Engine.Actor.WorldInfo");
        oGame = PropOffset("Engine.WorldInfo.Game");
        oGri = PropOffset("Engine.WorldInfo.GRI");
        oGameCls = PropOffset("Engine.GameReplicationInfo.GameClass");
    }
    uintptr_t wi = (oWi >= 0) ? U32(actor + oWi) : 0;
    if (!wi || !IsObj(wi)) return false;
    auto hasFfaName = [](uintptr_t cls) -> bool {
        char cn[128] = "";
        return cls && IsObj(cls) && ObjName(cls, cn, sizeof cn) && (SubCI(cn, "FreeForAll") || SubCI(cn, "DeathMatch"));
    };
    uintptr_t g = (oGame >= 0) ? U32(wi + oGame) : 0;
    if (g && IsObj(g) && hasFfaName(ObjClass(g))) return true;
    uintptr_t gri = (oGri >= 0) ? U32(wi + oGri) : 0;
    uintptr_t gc = (gri && IsObj(gri) && oGameCls >= 0) ? U32(gri + oGameCls) : 0;
    return hasFfaName(gc);
}

bool EngineReadPawnHealth(uintptr_t pawn, float& outHp, float* outShield)
{
    outHp = 0.0f;
    if (outShield) *outShield = -1.0f;
    if (!pawn || !IsObj(pawn) || !ObjCount()) return false;
    static int oHp = -2, oShComp = -2, oCurSh = -2;
    static bool hpIsFloat = false;
    if (oHp == -2) {
        uintptr_t p = FindObject("Engine.Pawn.health");
        if (!p) p = FindObject("Engine.Pawn.Health");
        oHp = p ? (int)(U32(p + 0x30) >> 20) : -1;
        if (p) {
            char tc[64] = "";
            ObjName(ObjClass(p), tc, sizeof tc);
            hpIsFloat = !strcmp(tc, "FloatProperty");
        }
        oShComp = PropOffset("TransGame.TnPlayerPawn._ShieldHealth");
        oCurSh = PropOffset("TransGame.TnShieldHealth.CurrentShieldHealth");
    }
    if (oHp < 0) return false;
    auto decodeVal = [](uint32_t raw, bool isFlt) -> float {
        if (isFlt) {
            float fv = 0.0f;
            memcpy(&fv, &raw, 4);
            if (isfinite(fv) && fabsf(fv) <= 100000.0f) return fv;
        }
        int32_t iv = 0;
        memcpy(&iv, &raw, 4);
        if (iv >= -10000 && iv <= 100000) return (float)iv;
        float fv = 0.0f;
        memcpy(&fv, &raw, 4);
        return isfinite(fv) ? fv : 0.0f;
    };
    uint32_t rawHp = 0;
    if (!Rd(pawn + oHp, &rawHp, 4)) return false;
    outHp = decodeVal(rawHp, hpIsFloat);

    if (outShield && oShComp >= 0 && oCurSh >= 0) {
        uintptr_t sc = U32(pawn + oShComp);
        if (sc && IsObj(sc)) {
            uint32_t rawSh = 0;
            if (Rd(sc + oCurSh, &rawSh, 4)) {
                float sv = 0.0f;
                memcpy(&sv, &rawSh, 4);
                if (isfinite(sv) && fabsf(sv) <= 100000.0f) *outShield = sv;
            }
        }
    }
    return true;
}

bool EnginePawnIsRemoteHuman(uintptr_t pawn, uintptr_t localPawn)
{
    if (!pawn || pawn == localPawn || !IsObj(pawn) || !ObjCount()) return false;
    static int oCtrl = -2, oPlayer = -2;
    static uintptr_t localPlCls = 0;
    if (oCtrl == -2) {
        oCtrl = PropOffset("Engine.Pawn.Controller");
        oPlayer = PropOffset("Engine.PlayerController.Player");
        localPlCls = FindObject("Engine.LocalPlayer");
    }
    if (oCtrl >= 0 && oPlayer >= 0 && localPlCls) {
        uintptr_t ctrl = U32(pawn + oCtrl);
        if (ctrl && IsObj(ctrl)) {
            uintptr_t pl = U32(ctrl + oPlayer);
            if (pl && IsObj(pl) && IsA(pl, localPlCls)) return false;
        }
    }
    static int oPri = -2, oBot = -2;
    static uint32_t mBot = 0;
    if (oPri == -2) {
        oPri = PropOffset("Engine.Pawn.PlayerReplicationInfo");
        oBot = PropOffset("Engine.PlayerReplicationInfo.bBot", &mBot);
    }
    if (oPri < 0) return false;
    uintptr_t pri = U32(pawn + oPri);
    if (!pri || !IsObj(pri)) return false;
    if (oBot >= 0 && mBot) {
        uint32_t bv = 0;
        if (Rd(pri + oBot, &bv, 4) && (bv & mBot)) return false;
    }
    return true;
}

uint32_t EnginePawnPlayerNameHash(uintptr_t pawn)
{
    if (!pawn || !IsObj(pawn) || !ObjCount()) return 0;
    static int oPri = -2, oName = -2;
    if (oPri == -2) {
        oPri = PropOffset("Engine.Pawn.PlayerReplicationInfo");
        oName = PropOffset("Engine.PlayerReplicationInfo.PlayerName");
    }
    if (oPri < 0 || oName < 0) return 0;
    uintptr_t pri = U32(pawn + oPri);
    if (!pri || !IsObj(pri)) return 0;
    struct { uint32_t ptr; int32_t num; int32_t max; } fs = {};
    if (!Rd(pri + oName, &fs, sizeof(fs)) || !fs.ptr || fs.num <= 1 || fs.num > 128) return 0;
    wchar_t wbuf[64] = {};
    int take = fs.num < 64 ? fs.num : 63;
    if (!Rd(fs.ptr, wbuf, (size_t)take * 2)) return 0;
    uint32_t h = 2166136261u;
    for (int i = 0; i < take && wbuf[i]; ++i) {
        uint32_t ch = (uint32_t)wbuf[i];
        if (ch >= 'A' && ch <= 'Z') ch += 32;
        h ^= (ch & 0xFFu); h *= 16777619u;
        if (ch >> 8) { h ^= ((ch >> 8) & 0xFFu); h *= 16777619u; }
    }
    return h ? h : 1u;
}

bool EngineDisableNetDownloads()
{
    uint32_t cnt = ObjCount();
    if (cnt == 0) return false;
    static int oDl = -1;
    static uint32_t mDl = 0;
    static uintptr_t netCls = 0;
    if (oDl < 0 || !mDl) oDl = PropOffset("Engine.NetDriver.AllowDownloads", &mDl);
    if (!netCls) {
        uintptr_t clsCls = FindObject("Class");
        netCls = clsCls ? FindObject("Engine.NetDriver", clsCls) : FindObject("Engine.NetDriver");
    }
    if (oDl < 0 || !mDl || !netCls) {
        static bool loggedFail = false;
        if (!loggedFail) {
            loggedFail = true;
            Log("engine: security: AllowDownloads lookup failed (oDl=%d mDl=0x%X netCls=%08X objs=%u)",
                oDl, mDl, (unsigned)netCls, cnt);
        }
        return false;
    }
    int cleared = 0;
    std::vector<int8_t> isNetCid(0x2000, -1);
    std::unordered_map<uintptr_t, bool> isNetExtra;
    for (uint32_t base = 0; base < cnt; ) {
        uintptr_t objs[256];
        uint16_t cids[256];
        uint32_t got = ObjRun(base, 256, objs, cids);
        if (!got) { base += 256; continue; }
        for (uint32_t k = 0; k < got; ++k) {
            uintptr_t o = objs[k];
            if (!o) continue;
            bool match = false;
            uint16_t cid = cids[k];
            if (cid < 0x2000) {
                int8_t m = isNetCid[cid];
                if (m < 0) {
                    m = IsA(o, netCls) ? 1 : 0;
                    isNetCid[cid] = m;
                }
                match = (m != 0);
            } else {
                uintptr_t cls = ObjClass(o);
                if (!cls) continue;
                auto it = isNetExtra.find(cls);
                if (it == isNetExtra.end()) {
                    bool b = IsA(o, netCls);
                    isNetExtra[cls] = b;
                    match = b;
                } else {
                    match = it->second;
                }
            }
            if (!match) continue;
            uint32_t v = 0;
            if (Rd(o + oDl, &v, 4) && (v & mDl)) {
                uint32_t nv = v & ~mDl;
                *(volatile uint32_t*)(o + oDl) = nv;
                ++cleared;
            }
        }
        base += got;
    }
    if (cleared > 0) Log("engine: security: disabled Engine.NetDriver.AllowDownloads on %d object(s)", cleared);
    return true;
}

static bool IsBruticusKeepPath(const char* path)
{
    if (!path || !*path) return false;
    static const char* kPrefixes[] = {
        "TR_Bruticus", "WEP_Bruticus", "FX_WPN_Bruticus", "FX_WPN_Flamethrower", "FX_Shield",
        "FX_Explosives", "BL_CHR_BRUTICUS",
        "WEP_Shield_p", "WEP_ExplosivePath_p", "CAM_Strategies_p", "TR_Health_p",
        "TR_Shared_ANIMTREE_p", "FX_OS_Misc_p", "TR_SPPlayerCharacterData_p"
    };
    for (const char* px : kPrefixes) {
        if (!_strnicmp(path, px, strlen(px))) return true;
    }
    return strstr(path, "Bruticus") && _strnicmp(path, "L09_FinalFight_Bruticus", 23) != 0 &&
           _strnicmp(path, "L04c_FlyingFortress", 19) != 0;
}

bool EngineBruticusLoaded()
{
    static uintptr_t s_def = 0, s_skel = 0;
    static uint32_t s_defFN = 0, s_skelFN = 0;
    if (s_def && s_skel && IsLiveObject(s_def) && U32(s_def + kOffName) == s_defFN &&
        IsLiveObject(s_skel) && U32(s_skel + kOffName) == s_skelFN)
        return true;
    s_def = FindObject("TR_Bruticus_ROBODEF_p.Bruticus_ROBODEF");
    s_skel = FindObject("TR_Bruticus_ROBO_p.SkelMesh.RB_Bruticus_SKEL");
    s_defFN = s_def ? U32(s_def + kOffName) : 0;
    s_skelFN = s_skel ? U32(s_skel + kOffName) : 0;
    return IsLiveObject(s_def) && IsLiveObject(s_skel);
}

bool EnginePreloadBruticus(bool applyBossBalance)
{
    uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    if (!base) return false;
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != 1347326875u) {
        Log("engine: Bruticus preload skipped (unknown TFOC.exe timestamp %u)", nt->FileHeader.TimeDateStamp);
        return false;
    }

    static int oMset = -2, oSkelRef = -2, oAtRef = -2;
    if (oMset == -2) {
        oMset = PropOffset("TransGame.TnTransformer.TransformerMeshSet");
        oSkelRef = PropOffset("TransGame.TnTransformer.SkelMesh");
        oAtRef = PropOffset("TransGame.TnTransformer.AnimTree");
    }
    uintptr_t robodef = FindObject("TR_Bruticus_ROBODEF_p.Bruticus_ROBODEF");
    uintptr_t skelCheck = FindObject("TR_Bruticus_ROBO_p.SkelMesh.RB_Bruticus_SKEL");
    bool needLoad = (!robodef || !IsObj(robodef) || !skelCheck || !IsObj(skelCheck));
    if (needLoad) {
        typedef uintptr_t(__cdecl* LoadPackageFn)(uintptr_t inOuter, const wchar_t* filename, uint32_t loadFlags);
        typedef void(__thiscall* AddToRootFn)(uintptr_t obj);
        LoadPackageFn loadPkg = (LoadPackageFn)(base + 0x702A50u);
        AddToRootFn addRoot = (AddToRootFn)(base + 0x74C660u);

        uint32_t beforeCnt = ObjCount();
        uintptr_t pDonor = loadPkg(0, L"L09_FinalFight_Bruticus_DSN_m", 0);
        uintptr_t pTex = loadPkg(0, L"TR_Bruticus_ROBO_p", 0);
        uint32_t afterCnt = ObjCount();
        int rooted = 0;
        static constexpr uint32_t kRun = 4096;
        std::vector<uintptr_t> objs(kRun);
        std::vector<uint16_t> cids(kRun);
        // Scan ENTIRE GUObjectArray (not just beforeCnt..afterCnt) so recycled object slots < beforeCnt are rooted!
        for (uint32_t first = 0, n = 0; first < afterCnt && (n = ObjRun(first, kRun, objs.data(), cids.data())) > 0; first += n) {
            for (uint32_t i = 0; i < n; ++i) {
                uintptr_t o = objs[i];
                if (!o || !IsObj(o)) continue;
                char path[256] = "";
                if (!ObjPath(o, path, sizeof path)) continue;
                if (IsBruticusKeepPath(path)) {
                    addRoot(o);
                    ++rooted;
                }
            }
        }
        robodef = FindObject("TR_Bruticus_ROBODEF_p.Bruticus_ROBODEF");
        // Explicitly root top-level Bruticus UPackage containers so travel GC never unloads them
        static const char* const kBrutPkgs[] = {
            "TR_Bruticus_ROBODEF_p", "TR_Bruticus_ROBO_p", "WEP_BruticusFlamethrower_p",
            "WEP_Shield_p", "FX_WPN_Bruticus_p", "FX_WPN_Flamethrower_p", "FX_Shield_p",
            "WEP_ExplosivePath_p", "TR_Bruticus_MS_p", "BL_CHR_BRUTICUS"
        };
        for (const char* pkgNm : kBrutPkgs) {
            uintptr_t po = FindObject(pkgNm);
            if (po && IsObj(po)) { addRoot(po); ++rooted; }
        }
        // Explicitly root core references on Bruticus_ROBODEF (MeshSet parts/materials/SkelMesh/AnimTree/AnimSets)
        if (robodef && IsObj(robodef)) {
            addRoot(robodef);
            if (oSkelRef >= 0) { uintptr_t s = U32(robodef + oSkelRef); if (IsObj(s)) { addRoot(s); ++rooted; } }
            if (oAtRef >= 0) { uintptr_t at = U32(robodef + oAtRef); if (IsObj(at)) { addRoot(at); ++rooted; } }
            if (oMset >= 0) {
                uintptr_t ms = U32(robodef + oMset);
                if (IsObj(ms)) {
                    addRoot(ms);
                    ++rooted;
                    static int oPartsArr = -2, oPartMesh = -2, oMats = -2;
                    if (oPartsArr == -2) {
                        oPartsArr = PropOffset("TransGame.TnTransformerMeshSet.MeshParts");
                        oPartMesh = PropOffset("TransGame.TnMeshPart.SkeletalMesh");
                        oMats = PropOffset("Engine.SkeletalMesh.Materials");
                    }
                    if (oPartsArr >= 0) {
                        uintptr_t pData = U32(ms + oPartsArr);
                        uint32_t pNum = U32(ms + oPartsArr + 4);
                        for (uint32_t pi = 0; pData >= 0x10000 && pi < pNum && pi < 64; ++pi) {
                            uintptr_t mp = U32(pData + pi * 4);
                            if (!IsObj(mp)) continue;
                            addRoot(mp);
                            ++rooted;
                            if (oPartMesh >= 0) {
                                uintptr_t sm = U32(mp + oPartMesh);
                                if (IsObj(sm)) {
                                    addRoot(sm);
                                    ++rooted;
                                    if (oMats >= 0) {
                                        uintptr_t mData = U32(sm + oMats);
                                        uint32_t mNum = U32(sm + oMats + 4);
                                        for (uint32_t mi = 0; mData >= 0x10000 && mi < mNum && mi < 32; ++mi) {
                                            uintptr_t mat = U32(mData + mi * 4);
                                            if (IsObj(mat)) { addRoot(mat); ++rooted; }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        Log("engine: LoadPackage(L09_FinalFight_Bruticus_DSN_m=%08X, TR_Bruticus_ROBO_p=%08X) objs %u->%u, rooted=%d",
            (unsigned)pDonor, (unsigned)pTex, beforeCnt, afterCnt, rooted);
    }

    uintptr_t skel = FindObject("TR_Bruticus_ROBO_p.SkelMesh.RB_Bruticus_SKEL");
    uintptr_t flameCls = FindObject("TransContent.TnWeaponBruticusFlameThrower");
    uintptr_t abilCls = FindObject("TransContent.TnAbilityExplosionPathBruticus");
    if (!robodef || !skel) {
        Log("engine: Bruticus preload incomplete (robodef=%08X skel=%08X flame=%08X abil=%08X)",
            (unsigned)robodef, (unsigned)skel, (unsigned)flameCls, (unsigned)abilCls);
        return false;
    }

    static uintptr_t s_balancedRobodef = 0;
    if (applyBossBalance && s_balancedRobodef != robodef) {
        s_balancedRobodef = robodef;
        auto wrF = [](uintptr_t addr, float v) {
            if (addr >= 0x10000) memcpy((void*)addr, &v, 4);
        };
        if (uintptr_t hb = FindObject("TR_Health_p.Bruticus_Health_ES")) {
            int oBase = PropOffset("TransGame.TnHealthBlueprint.BaseHealth");
            int oSh = PropOffset("TransGame.TnHealthBlueprint.ShieldHealth");
            int oOv = PropOffset("TransGame.TnHealthBlueprint.OvershieldHealth");
            if (oBase >= 0) wrF(hb + oBase, 5000.0f);
            if (oSh >= 0)   wrF(hb + oSh, 800.0f);
            if (oOv >= 0)   wrF(hb + oOv, 0.0f);
        }
        int oDmgMul = PropOffset("TransGame.TnTransformer.DamageMultiplier");
        int oScale = PropOffset("TransGame.TnTransformer.RobotMeshMergeScale");
        int oCol = PropOffset("TransGame.TnTransformer.collision");
        int oColR = PropOffset("TransGame.TnTransformer.CollisionParams.CollisionRadius");
        int oColH = PropOffset("TransGame.TnTransformer.CollisionParams.CollisionHeight");
        int oMTr = PropOffset("TransGame.TnTransformer.MeshTranslation");
        int oRegen = PropOffset("TransGame.TnTransformer.HealthRegenParameters");
        int oRegRate = PropOffset("TransGame.TnHealthRegener.TnHealthRegenParameters.RegenRate");
        uint32_t mDisTr = 0;
        int oDisTr = PropOffset("TransGame.TnTransformer.DisableTransformationControl", &mDisTr);
        if (oDmgMul >= 0) wrF(robodef + oDmgMul, 1.0f);
        if (oScale >= 0)  wrF(robodef + oScale, 2.05f);
        if (oCol >= 0 && oColR >= 0) wrF(robodef + oCol + oColR, 260.0f);
        if (oCol >= 0 && oColH >= 0) wrF(robodef + oCol + oColH, 620.0f);
        if (oMTr >= 0)    wrF(robodef + oMTr + 8, -620.0f);
        if (oRegen >= 0 && oRegRate >= 0) wrF(robodef + oRegen + oRegRate, 12.0f);
        if (oDisTr >= 0 && mDisTr) {
            uint32_t bv = U32(robodef + oDisTr) | mDisTr;
            *(volatile uint32_t*)(robodef + oDisTr) = bv;
        }
        if (uintptr_t mset = FindObject("TR_Bruticus_MS_p.BruticusMeleeSet")) {
            int oAtk = PropOffset("TransGame.TnMeleeSet.Attacks");
            int oCombos = PropOffset("TransGame.TnMeleeSet.Combos");
            int oComboAtks = PropOffset("TransGame.TnMeleeSet.TnMeleeCombo.Attacks");
            uintptr_t atkStruct = FindObject("TransGame.TnMeleeSet.TnMeleeAttack");
            uintptr_t comboStruct = FindObject("TransGame.TnMeleeSet.TnMeleeCombo");
            int oAtkDmg = PropOffset("TransGame.TnMeleeSet.TnMeleeAttack.Damage");
            if (atkStruct && oAtkDmg >= 0) {
                uint32_t stride = U32(atkStruct + 0x34) & 0xFFFFu;
                auto clampAtkArr = [&](uintptr_t arrAddr) {
                    TArr arr = {};
                    if (stride >= (uint32_t)(oAtkDmg + 4) && Rd(arrAddr, &arr.data, 12) && arr.data >= 0x10000 && arr.num <= 32) {
                        for (uint32_t k = 0; k < arr.num; ++k) {
                            float dv = 0.0f;
                            if (Rd(arr.data + k * stride + oAtkDmg, &dv, 4) && dv > 250.0f) {
                                wrF(arr.data + k * stride + oAtkDmg, 220.0f);
                            }
                        }
                    }
                };
                if (oAtk >= 0) clampAtkArr(mset + oAtk);
                if (oCombos >= 0 && comboStruct && oComboAtks >= 0) {
                    uint32_t cStride = U32(comboStruct + 0x34) & 0xFFFFu;
                    TArr cArr = {};
                    if (cStride >= (uint32_t)(oComboAtks + 12) && Rd(mset + oCombos, &cArr.data, 12) &&
                        cArr.data >= 0x10000 && cArr.num <= 16) {
                        for (uint32_t ci = 0; ci < cArr.num; ++ci) {
                            clampAtkArr(cArr.data + ci * cStride + oComboAtks);
                        }
                    }
                }
            }
        }
        uintptr_t blkCls = FindObject("TransGame.TnBlockControllerData");
        uintptr_t shMesh = FindObject("WEP_Shield_p.ShieldBruticus_WEPMESH");
        int oBMax = PropOffset("TransGame.TnBlockControllerData.ShieldHealthMax");
        int oBDel = PropOffset("TransGame.TnBlockControllerData.ShieldRegenDelay");
        int oBReg = PropOffset("TransGame.TnBlockControllerData.ShieldRegenRate");
        int oBPen = PropOffset("TransGame.TnBlockControllerData.KnockOutOfBlockPenaltyTime");
        int oBMsh = PropOffset("TransGame.TnBlockControllerData.ShieldMeshTemplate");
        if (blkCls && oBMax >= 0) {
            uint32_t cnt = ObjCount();
            std::vector<int8_t> isBlkCid(0x2000, -1);
            for (uint32_t base = 0; base < cnt; ) {
                uintptr_t objs[256];
                uint16_t cids[256];
                uint32_t got = ObjRun(base, 256, objs, cids);
                if (!got) { base += 256; continue; }
                for (uint32_t k = 0; k < got; ++k) {
                    uintptr_t o = objs[k];
                    if (!o) continue;
                    bool match = false;
                    uint16_t cid = cids[k];
                    if (cid < 0x2000) {
                        int8_t m = isBlkCid[cid];
                        if (m < 0) { m = IsA(o, blkCls) ? 1 : 0; isBlkCid[cid] = m; }
                        match = (m != 0);
                    } else {
                        match = IsA(o, blkCls);
                    }
                    if (!match) continue;
                    float hm = 0.0f;
                    Rd(o + oBMax, &hm, 4);
                    bool hit = (shMesh && oBMsh >= 0 && U32(o + oBMsh) == shMesh) || (hm >= 500000.0f);
                    if (!hit) continue;
                    wrF(o + oBMax, 1200.0f);
                    if (oBDel >= 0) wrF(o + oBDel, 5.0f);
                    if (oBReg >= 0) wrF(o + oBReg, 120.0f);
                    if (oBPen >= 0) wrF(o + oBPen, 2.0f);
                }
                base += got;
            }
        }
        int oProjDmg = PropOffset("Engine.Projectile.Damage");
        if (oProjDmg >= 0) {
            if (uintptr_t p1 = FindObject("TransContent.Default__TnProjectileExplosivePathBruticus")) wrF(p1 + oProjDmg, 160.0f);
            if (uintptr_t p2 = FindObject("TransContent.Default__TnProjectileExplosivePathSpecialBruticus")) wrF(p2 + oProjDmg, 280.0f);
        }
    }

    // In MP, TnProjectileExplosivePathBruticus uses MultiplayerData (WEP_ExplosivePath_p.ExplosivePath_PROJDATA),
    // which has GravityScale=0.6 & ExplodeWhenHittingPawn=1 (vs GravityScale=0 in SP ExplosivePath_Bruticus_PROJDATA).
    // That makes Explosion[0] drop into the floor/BlockingVolume 1 tick after spawn (t=+1 ms, BEFORE Melee_SPW
    // raises/slams!) and kill players in front immediately. Zero GravityScale + ExplodeWhenHittingPawn so every
    // ground-slam projectile waits its full FirstSpawnDelay (1.6 s) / SpawnDelay (0.15 s) LifeSpan!
    {
        int oData = PropOffset("Engine.Projectile.Data");
        int oMpData = PropOffset("TransGame.TnProjectile.MultiplayerData");
        int oGrav = PropOffset("HM_Engine.HmProjectileData.GravityScale");
        uint32_t mExplPawn = 0;
        int oExplPawn = PropOffset("TransGame.TnProjectileDataGrenadeLauncher.ExplodeWhenHittingPawn", &mExplPawn);
        uintptr_t datas[6] = {};
        int nd = 0;
        auto addData = [&](uintptr_t d) {
            if (!d || !IsObj(d)) return;
            for (int k = 0; k < nd; ++k) if (datas[k] == d) return;
            if (nd < 6) datas[nd++] = d;
        };
        const char* const kProjs[] = {
            "TransContent.Default__TnProjectileExplosivePathBruticus",
            "TransContent.Default__TnProjectileExplosivePathSpecialBruticus"
        };
        for (const char* pn : kProjs) {
            uintptr_t p = FindObject(pn);
            if (!p) continue;
            if (oData >= 0) addData(U32(p + oData));
            if (oMpData >= 0) addData(U32(p + oMpData));
        }
        addData(FindObject("WEP_ExplosivePath_p.ExplosivePath_PROJDATA"));
        addData(FindObject("WEP_ExplosivePath_p.ExplosivePathSpecial_PROJDATA"));
        int fixedN = 0;
        for (int k = 0; k < nd; ++k) {
            uintptr_t d = datas[k];
            bool chg = false;
            if (oGrav >= 0) {
                float g = 0.0f;
                if (Rd(d + oGrav, &g, 4) && g != 0.0f) {
                    float zero = 0.0f;
                    WriteProcessMemory(GetCurrentProcess(), (LPVOID)(d + oGrav), &zero, 4, nullptr);
                    chg = true;
                }
            }
            if (oExplPawn >= 0 && mExplPawn) {
                uint32_t fl = U32(d + oExplPawn);
                if (fl & mExplPawn) {
                    uint32_t nv = fl & ~mExplPawn;
                    WriteProcessMemory(GetCurrentProcess(), (LPVOID)(d + oExplPawn), &nv, 4, nullptr);
                    chg = true;
                }
            }
            if (chg) ++fixedN;
        }
        if (fixedN > 0) {
            Log("engine: Bruticus ExplosivePath timing fix applied to %d PROJDATA object(s) (GravityScale=0, ExplodeWhenHittingPawn=0)", fixedN);
        }
    }

    BossModeInstallClientHooks();
    Log("engine: preloaded Bruticus (robodef=%08X skel=%08X flame=%08X abil=%08X balanced=%d)",
        (unsigned)robodef, (unsigned)skel, (unsigned)flameCls, (unsigned)abilCls, applyBossBalance ? 1 : 0);
    return true;
}

// Suppress UE3 Actor/Component blocking collision AND Havok RB-vs-Pawn collision filter on a held/impaled actor
// so holding physics canisters, debris chunks, or enemies in VR never prop-surfs or launches the player capsule!
bool EngineSuppressActorPawnCollision(uintptr_t actor, uintptr_t pawn, SavedActorCollision& outSaved)
{
    outSaved = {};
    if (!g_imgLo || !actor || !IsObj(actor)) return false;

    if (!ObjCount()) return false;
    static bool init = false;
    static uintptr_t actorCls = 0, primCls = 0, smcCls = 0, skmcCls = 0;
    static int oActBlock = -1, oActBlockRB = -1, oComps = -1, oColComp = -1, oBase = -1, oPawnMesh = -1;
    static int oCompBlock = -1, oCompNonZero = -1, oRBChan = -1, oRBChans = -1;
    static uint32_t mActBlock = 0, mActBlockRB = 0, mCompBlock = 0, mCompNonZero = 0;
    static uint32_t mChPawn = 0, mChVeh = 0;
    if (!init) {
        init = true;
        actorCls = FindObject("Engine.Actor");
        primCls = PrimCls();
        smcCls = FindObject("Engine.StaticMeshComponent");
        skmcCls = FindObject("Engine.SkeletalMeshComponent");
        oActBlock = PropOffset("Engine.Actor.bBlockActors", &mActBlock);
        oActBlockRB = PropOffset("Engine.Actor.BlockRigidBody", &mActBlockRB);
        oComps = PropOffset("Engine.Actor.Components");
        oColComp = PropOffset("Engine.Actor.CollisionComponent");
        oBase = PropOffset("Engine.Actor.Base");
        oPawnMesh = PropOffset("Engine.Pawn.Mesh");
        oCompBlock = PropOffset("Engine.PrimitiveComponent.BlockActors", &mCompBlock);
        oCompNonZero = PropOffset("Engine.PrimitiveComponent.BlockNonZeroExtent", &mCompNonZero);
        oRBChan = PropOffset("Engine.PrimitiveComponent.RBChannel");
        oRBChans = PropOffset("Engine.PrimitiveComponent.RBCollideWithChannels");
        PropOffset("Engine.PrimitiveComponent.RBCollisionChannelContainer.Pawn", &mChPawn);
        PropOffset("Engine.PrimitiveComponent.RBCollisionChannelContainer.Vehicle", &mChVeh);
        if (!mChPawn) mChPawn = (1u << 2);
        Log("engine: SuppressPawnCol init actBlk+%X/%X actRB+%X/%X compBlk+%X/%X nz+%X/%X ch+%X chans+%X mPawn=0x%X",
            oActBlock, mActBlock, oActBlockRB, mActBlockRB, oCompBlock, mCompBlock,
            oCompNonZero, mCompNonZero, oRBChan, oRBChans, mChPawn);
    }
    if (actorCls && !IsA(actor, actorCls)) return false;

    uint32_t clearMask = mChPawn | mChVeh;
    if (pawn && IsObj(pawn) && oRBChan >= 0) {
        auto addPawnCh = [&](uintptr_t pc) {
            if (!pc || !IsObj(pc) || (primCls && !IsA(pc, primCls))) return;
            uint8_t ch = 0;
            if (Rd(pc + oRBChan, &ch, 1) && ch > 0 && ch < 32) clearMask |= (1u << ch);
        };
        if (oColComp >= 0) addPawnCh(U32(pawn + oColComp));
        if (oPawnMesh >= 0) addPawnCh(U32(pawn + oPawnMesh));
    }
    // Never clear bit 0 (RBCC_Default / world floor) so held RBs still collide with floors/walls when released!
    clearMask &= ~1u;

    outSaved.actor = actor;
    outSaved.saved = true;

    if (oActBlock >= 0 && mActBlock) {
        uint32_t v = 0;
        if (Rd(actor + oActBlock, &v, 4)) {
            outSaved.origActorBlock = v & mActBlock;
            *(volatile uint32_t*)(actor + oActBlock) = v & ~mActBlock;
        }
    }
    if (oActBlockRB >= 0 && mActBlockRB) {
        uint32_t v = 0;
        if (Rd(actor + oActBlockRB, &v, 4)) {
            outSaved.origActorBlockRB = v & mActBlockRB;
            *(volatile uint32_t*)(actor + oActBlockRB) = v & ~mActBlockRB;
        }
    }

    auto processComp = [&](uintptr_t c) {
        if (!c || !IsObj(c) || (primCls && !IsA(c, primCls))) return;
        for (int i = 0; i < outSaved.compCount; ++i)
            if (outSaved.comps[i].comp == c) return;
        if (outSaved.compCount >= 12) return;

        auto& cs = outSaved.comps[outSaved.compCount++];
        cs.comp = c;
        cs.origCompBlock = 0;
        cs.origCompNonZero = 0;
        if (oCompBlock >= 0 && mCompBlock) {
            uint32_t v = 0;
            if (Rd(c + oCompBlock, &v, 4)) {
                cs.origCompBlock = v & mCompBlock;
                *(volatile uint32_t*)(c + oCompBlock) = v & ~mCompBlock;
            }
        }
        if (oCompNonZero >= 0 && mCompNonZero) {
            uint32_t v = 0;
            if (Rd(c + oCompNonZero, &v, 4)) {
                cs.origCompNonZero = v & mCompNonZero;
                *(volatile uint32_t*)(c + oCompNonZero) = v & ~mCompNonZero;
            }
        }
        if (oRBChans >= 0) {
            uint32_t ch = 0;
            if (Rd(c + oRBChans, &ch, 4)) {
                cs.origRBChans = ch;
                *(volatile uint32_t*)(c + oRBChans) = ch & ~clearMask;
            }
        }
        // Only call vtable +0x23C (UPrimitiveComponent::UpdateRBCollisionChannels) on StaticMeshComponent / SkeletalMeshComponent!
        if ((smcCls && IsA(c, smcCls)) || (skmcCls && IsA(c, skmcCls))) {
            uintptr_t vt = U32(c);
            uintptr_t fn = (vt >= g_imgLo && vt < g_imgHi) ? U32(vt + 0x23C) : 0;
            if (fn >= g_imgLo && fn < g_imgHi) SehCallVoid0(fn, c);
        }
    };

    if (oColComp >= 0) processComp(U32(actor + oColComp));
    if (oComps >= 0) {
        TArr arr = {};
        if (Rd(actor + oComps, &arr.data, 12) && arr.data >= 0x10000 && arr.num > 0) {
            uint32_t take = arr.num < 64u ? arr.num : 64u;
            for (uint32_t i = 0; i < take; ++i) processComp(U32(arr.data + i * 4));
        }
    }
    if (pawn && IsObj(pawn) && oBase >= 0 && U32(pawn + oBase) == actor) {
        *(volatile uint32_t*)(pawn + oBase) = 0;
    }

    static int s_supLogs = 0;
    if (s_supLogs < 12) {
        s_supLogs++;
        char cn[64] = "?";
        ObjName(ObjClass(actor), cn, sizeof cn);
        Log("engine: suppressed pawn collision on %s %08X (comps=%d clearMask=0x%X)",
            cn, (unsigned)actor, outSaved.compCount, clearMask);
    }
    return true;
}

void EngineRestoreActorPawnCollision(SavedActorCollision& saved)
{
    if (!saved.saved) return;
    static bool init = false;
    static uintptr_t primCls = 0, smcCls = 0, skmcCls = 0;
    static int oActBlock = -1, oActBlockRB = -1;
    static int oCompBlock = -1, oCompNonZero = -1, oRBChans = -1;
    static uint32_t mActBlock = 0, mActBlockRB = 0, mCompBlock = 0, mCompNonZero = 0;
    if (!init) {
        init = true;
        primCls = PrimCls();
        smcCls = FindObject("Engine.StaticMeshComponent");
        skmcCls = FindObject("Engine.SkeletalMeshComponent");
        oActBlock = PropOffset("Engine.Actor.bBlockActors", &mActBlock);
        oActBlockRB = PropOffset("Engine.Actor.BlockRigidBody", &mActBlockRB);
        oCompBlock = PropOffset("Engine.PrimitiveComponent.BlockActors", &mCompBlock);
        oCompNonZero = PropOffset("Engine.PrimitiveComponent.BlockNonZeroExtent", &mCompNonZero);
        oRBChans = PropOffset("Engine.PrimitiveComponent.RBCollideWithChannels");
    }
    if (saved.actor && IsObj(saved.actor)) {
        if (oActBlock >= 0 && mActBlock) {
            uint32_t v = 0;
            if (Rd(saved.actor + oActBlock, &v, 4))
                *(volatile uint32_t*)(saved.actor + oActBlock) = (v & ~mActBlock) | (saved.origActorBlock & mActBlock);
        }
        if (oActBlockRB >= 0 && mActBlockRB) {
            uint32_t v = 0;
            if (Rd(saved.actor + oActBlockRB, &v, 4))
                *(volatile uint32_t*)(saved.actor + oActBlockRB) = (v & ~mActBlockRB) | (saved.origActorBlockRB & mActBlockRB);
        }
        for (int i = 0; i < saved.compCount; ++i) {
            const auto& cs = saved.comps[i];
            if (!cs.comp || !IsObj(cs.comp) || (primCls && !IsA(cs.comp, primCls))) continue;
            if (oCompBlock >= 0 && mCompBlock) {
                uint32_t v = 0;
                if (Rd(cs.comp + oCompBlock, &v, 4))
                    *(volatile uint32_t*)(cs.comp + oCompBlock) = (v & ~mCompBlock) | (cs.origCompBlock & mCompBlock);
            }
            if (oCompNonZero >= 0 && mCompNonZero) {
                uint32_t v = 0;
                if (Rd(cs.comp + oCompNonZero, &v, 4))
                    *(volatile uint32_t*)(cs.comp + oCompNonZero) = (v & ~mCompNonZero) | (cs.origCompNonZero & mCompNonZero);
            }
            if (oRBChans >= 0) {
                *(volatile uint32_t*)(cs.comp + oRBChans) = cs.origRBChans;
            }
            if ((smcCls && IsA(cs.comp, smcCls)) || (skmcCls && IsA(cs.comp, skmcCls))) {
                uintptr_t vt = U32(cs.comp);
                uintptr_t fn = (vt >= g_imgLo && vt < g_imgHi) ? U32(vt + 0x23C) : 0;
                if (fn >= g_imgLo && fn < g_imgHi) SehCallVoid0(fn, cs.comp);
            }
        }
    }
    saved = {};
}

bool EngineIsPawnInVehicleForm(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn) || !ObjCount()) return false;
    static int oCurForm = -2, oRobForm = -2;
    static uintptr_t clsVehForm = 0;
    static DWORD lastResolveMs = 0;
    if (oCurForm == -2) {
        oCurForm = PropOffset("TransGame.TnPawn._CurrentForm");
        oRobForm = PropOffset("TransGame.TnPawn._RobotForm");
    }
    if (!clsVehForm || !IsObj(clsVehForm)) {
        DWORD now = GetTickCount();
        if (lastResolveMs == 0 || now - lastResolveMs >= 2000u) {
            lastResolveMs = now;
            uintptr_t clsCls = FindObject("Class");
            clsVehForm = FindObject("TransGame.TnVehicleForm", clsCls);
        }
    }
    uintptr_t curForm = (oCurForm >= 0) ? U32(pawn + oCurForm) : 0;
    if (!curForm || !IsLiveObject(curForm)) return false;
    if (clsVehForm && IsObj(clsVehForm)) return IsA(curForm, clsVehForm);
    uintptr_t robForm = (oRobForm >= 0) ? U32(pawn + oRobForm) : 0;
    return (robForm != 0 && curForm != robForm);
}

bool EngineSetActorPhysics(uintptr_t actor, uint8_t newPhysics)
{
    if (!actor || !IsLiveObject(actor) || !ObjCount()) return false;
    static int oPhys = -2, oNewPhys = -1;
    static uint16_t szSetPhys = 0;
    static uintptr_t fnSetPhys = 0;
    static DWORD lastResolveMs = 0;
    if (oPhys == -2) oPhys = PropOffset("Engine.Actor.physics");
    if (!fnSetPhys || !IsObj(fnSetPhys)) {
        DWORD now = GetTickCount();
        if (lastResolveMs == 0 || now - lastResolveMs >= 2000u) {
            lastResolveMs = now;
            uintptr_t clsCls = FindObject("Class");
            uintptr_t fnCls = FindObject("Function", clsCls);
            fnSetPhys = FindObject("Engine.Actor.SetPhysics", fnCls);
            if (fnSetPhys && IsObj(fnSetPhys)) {
                szSetPhys = EngineFuncParmsSize(fnSetPhys);
                oNewPhys = EngineFuncParamOffset(fnSetPhys, "NewPhysics");
                if (oNewPhys < 0) oNewPhys = 0;
            }
        }
    }
    bool called = false;
    if (fnSetPhys && IsObj(fnSetPhys) && oNewPhys >= 0 && szSetPhys < 128 && (size_t)oNewPhys < 128) {
        uint8_t parms[128] = {};
        parms[oNewPhys] = newPhysics;
        called = EngineProcessEvent(actor, fnSetPhys, parms);
    }
    if (oPhys >= 0) {
        *(volatile uint8_t*)(actor + oPhys) = newPhysics;
    }
    return called || oPhys >= 0;
}

bool EngineWakePawnVehicle(uintptr_t pawn)
{
    if (!EngineIsPawnInVehicleForm(pawn)) return false;
    static int oCurForm = -2, oMeshComp = -2, oPawnMesh = -2;
    static int oLoc = -2, oRot = -2, oVel = -2;
    static uintptr_t clsVehForm = 0, clsSmc = 0;
    static uintptr_t fnUnpause = 0, fnSetRBPos = 0, fnSetRBRot = 0, fnSetLinVel = 0;
    static uint16_t szUnpause = 0, szRBPos = 0, szRBRot = 0, szLinVel = 0;
    static int oRBPos = -1, oRBRot = -1, oLinVel = -1;
    static DWORD lastResolveMs = 0;
    if (oCurForm == -2) {
        oCurForm  = PropOffset("TransGame.TnPawn._CurrentForm");
        oMeshComp = PropOffset("TransGame.TnTransformerForm._MeshComponent");
        oPawnMesh = PropOffset("Engine.Pawn.Mesh");
        oLoc      = PropOffset("Engine.Actor.Location");
        oRot      = PropOffset("Engine.Actor.Rotation");
        oVel      = PropOffset("Engine.Actor.Velocity");
    }
    if (!clsVehForm || !IsObj(clsVehForm) || !fnUnpause || !IsObj(fnUnpause)) {
        DWORD now = GetTickCount();
        if (lastResolveMs == 0 || now - lastResolveMs >= 2000u) {
            lastResolveMs = now;
            uintptr_t clsCls = FindObject("Class");
            uintptr_t fnCls = FindObject("Function", clsCls);
            clsVehForm = FindObject("TransGame.TnVehicleForm", clsCls);
            clsSmc     = FindObject("Engine.SkeletalMeshComponent", clsCls);
            fnUnpause  = FindObject("TransGame.TnVehicleForm.UnpausePhysics", fnCls);
            if (fnUnpause && IsObj(fnUnpause)) szUnpause = EngineFuncParmsSize(fnUnpause);

            fnSetRBPos = FindObject("Engine.SkeletalMeshComponent.SetRBPosition", fnCls);
            if (!fnSetRBPos) fnSetRBPos = FindObject("Engine.PrimitiveComponent.SetRBPosition", fnCls);
            if (fnSetRBPos && IsObj(fnSetRBPos)) {
                szRBPos = EngineFuncParmsSize(fnSetRBPos);
                oRBPos  = EngineFuncParamOffset(fnSetRBPos, "NewPos");
            }

            fnSetRBRot = FindObject("Engine.SkeletalMeshComponent.SetRBRotation", fnCls);
            if (!fnSetRBRot) fnSetRBRot = FindObject("Engine.PrimitiveComponent.SetRBRotation", fnCls);
            if (fnSetRBRot && IsObj(fnSetRBRot)) {
                szRBRot = EngineFuncParmsSize(fnSetRBRot);
                oRBRot  = EngineFuncParamOffset(fnSetRBRot, "NewRot");
            }

            fnSetLinVel = FindObject("Engine.SkeletalMeshComponent.SetLinearVelocity", fnCls);
            if (fnSetLinVel && IsObj(fnSetLinVel)) {
                szLinVel = EngineFuncParmsSize(fnSetLinVel);
                oLinVel  = EngineFuncParamOffset(fnSetLinVel, "NewVel");
            }
        }
    }

    uintptr_t curForm = (oCurForm >= 0) ? U32(pawn + oCurForm) : 0;
    if (!curForm || !IsLiveObject(curForm)) return false;

    // TFOC uses EPhysics index 10 = PHYS_RigidBody (TnVehicleForm.UnpausePhysics calls SetPhysics(10)).
    EngineSetActorPhysics(pawn, 10);
    if (fnUnpause && IsObj(fnUnpause) && szUnpause < 128 && (!clsVehForm || !IsObj(clsVehForm) || IsA(curForm, clsVehForm))) {
        uint8_t parms[128] = {};
        EngineProcessEvent(curForm, fnUnpause, parms);
    }

    uintptr_t skComp = (oMeshComp >= 0) ? U32(curForm + oMeshComp) : 0;
    if (!skComp || !IsLiveObject(skComp) || (clsSmc && IsObj(clsSmc) && !IsA(skComp, clsSmc))) {
        skComp = (oPawnMesh >= 0) ? U32(pawn + oPawnMesh) : 0;
        if (!skComp || !IsLiveObject(skComp) || (clsSmc && IsObj(clsSmc) && !IsA(skComp, clsSmc))) skComp = 0;
    }

    if (skComp) {
        float loc[3] = {};
        bool haveLoc = (oLoc >= 0) && Rd(pawn + oLoc, loc, sizeof(loc)) &&
                       isfinite(loc[0]) && isfinite(loc[1]) && isfinite(loc[2]);
        int32_t rot[3] = {};
        bool haveRot = (oRot >= 0) && Rd(pawn + oRot, rot, sizeof(rot));
        float vel[3] = {};
        bool haveVel = (oVel >= 0) && Rd(pawn + oVel, vel, sizeof(vel)) &&
                       isfinite(vel[0]) && isfinite(vel[1]) && isfinite(vel[2]);

        if (haveLoc) {
            if (fnSetRBPos && IsObj(fnSetRBPos) && oRBPos >= 0 && szRBPos < 128 && (size_t)oRBPos + 12 <= 128) {
                uint8_t parms[128] = {};
                memcpy(parms + oRBPos, loc, 12);
                EngineProcessEvent(skComp, fnSetRBPos, parms);
            }
            EngineRBSetPosition(skComp, loc);
        }
        if (haveRot) {
            if (fnSetRBRot && IsObj(fnSetRBRot) && oRBRot >= 0 && szRBRot < 128 && (size_t)oRBRot + 12 <= 128) {
                uint8_t parms[128] = {};
                memcpy(parms + oRBRot, rot, 12);
                EngineProcessEvent(skComp, fnSetRBRot, parms);
            }
        }
        if (haveVel) {
            if (fnSetLinVel && IsObj(fnSetLinVel) && oLinVel >= 0 && szLinVel < 128 && (size_t)oLinVel + 12 <= 128) {
                uint8_t parms[128] = {};
                memcpy(parms + oLinVel, vel, 12);
                EngineProcessEvent(skComp, fnSetLinVel, parms);
            }
            EngineRBSetLinearVelocity(skComp, vel);
        }
        EngineRBWakeAll(skComp);
        EngineRBWake(skComp, 0);
    }
    return true;
}

// 100% pure VR pedestal canister grab: transitions the LabCanister_Grab_DSYS piece directly via its
// HmGrabDestructionTrigger link (HmDestructiblePiece::ApplyDamageTrigger at TFOC.exe+0x8E5150 reads
// DamageTypeCDO->DestructionTrigger and matches HmGrabDestructionTrigger), spawning TnThrowableDestructibleActor
// and firing Kismet SeqEvent_HmDestructibleStateNotification ("Grabbed") with ZERO native TnGrabber animation!
bool EngineTriggerDestructibleGrab(uintptr_t pedestalActor, uintptr_t pawn, uintptr_t hitComp,
                                   const float pos[3], uintptr_t& outSpawned)
{
    outSpawned = 0;
    if (!g_imgLo || !pedestalActor || !IsObj(pedestalActor) || !ObjCount()) return false;

    static bool init = false;
    static uintptr_t dtCls = 0, dtCdo = 0, hmDtCls = 0, grabTrigCls = 0, actorCls = 0;
    static int oTrig = -1, oRecent = -1, oLastChunk = -1, oCtrl = -1;
    if (!init) {
        init = true;
        hmDtCls = FindObject("HM_Engine.HmDamageType");
        grabTrigCls = FindObject("HM_Engine.HmGrabDestructionTrigger");
        actorCls = FindObject("Engine.Actor");
        oTrig = PropOffset("HM_Engine.HmDamageType.DestructionTrigger");
        oRecent = PropOffset("HM_Engine.HmDestructibleActorBase._RecentlySpawnedActors");
        oLastChunk = PropOffset("TransGame.TnDestructibleActor._LastSpawnedChunk");
        oCtrl = PropOffset("Engine.Pawn.Controller");

        const char* clsNames[] = {
            "TransGame.TnDamageTypePoke",
            "TransGame.TnDamageTypeMelee",
            "HM_Engine.HmDamageType",
        };
        const char* cdoNames[] = {
            "TransGame.Default__TnDamageTypePoke",
            "TransGame.Default__TnDamageTypeMelee",
            "HM_Engine.Default__HmDamageType",
        };
        for (int i = 0; i < 3; i++) {
            uintptr_t c = FindObject(clsNames[i]);
            uintptr_t d = FindObject(cdoNames[i]);
            if (c && d && IsObj(d) && IsA(d, c)) {
                dtCls = c;
                dtCdo = d;
                break;
            }
            if (c && !dtCls) dtCls = c;
        }
        if (!dtCdo && dtCls) {
            for (int off = 0x50; off <= 0xE0; off += 4) {
                uintptr_t cand = U32(dtCls + off);
                if (cand && IsObj(cand) && IsA(cand, dtCls)) {
                    dtCdo = cand;
                    Log("engine: PureVRCanister resolved CDO via UClass+%X", off);
                    break;
                }
            }
        }
        Log("engine: PureVRCanister init dt=%08X cdo=%08X hmDt=%08X grabTrig=%08X trig+%X recent+%X last+%X",
            (unsigned)dtCls, (unsigned)dtCdo, (unsigned)hmDtCls, (unsigned)grabTrigCls, oTrig, oRecent, oLastChunk);
    }
    if (!dtCls || !dtCdo || !grabTrigCls || oTrig < 0) {
        Log("engine: PureVRCanister abort missing dt=%08X cdo=%08X trigCls=%08X oTrig=%d",
            (unsigned)dtCls, (unsigned)dtCdo, (unsigned)grabTrigCls, oTrig);
        return false;
    }
    uintptr_t cdo = dtCdo;
    if (!IsObj(cdo) || (hmDtCls && !IsA(cdo, hmDtCls))) {
        Log("engine: PureVRCanister bad CDO %08X (hmDt=%08X)", (unsigned)cdo, (unsigned)hmDtCls);
        return false;
    }

    uint32_t prevRecentN = 0;
    TArr rArr = {};
    if (oRecent >= 0 && Rd(pedestalActor + oRecent, &rArr.data, 12) && rArr.num <= 128) prevRecentN = rArr.num;
    uintptr_t prevLast = (oLastChunk >= 0) ? U32(pedestalActor + oLastChunk) : 0;
    uintptr_t ctrl = (pawn && IsObj(pawn) && oCtrl >= 0) ? U32(pawn + oCtrl) : 0;

    uint32_t origTrig = U32(cdo + oTrig);
    char origNm[96] = "0";
    if (origTrig && IsObj(origTrig)) ObjName(origTrig, origNm, sizeof origNm);
    *(volatile uint32_t*)(cdo + oTrig) = (uint32_t)grabTrigCls;
    float zeroMom[3] = { 0.0f, 0.0f, 0.0f };
    bool called = EngineTakeDamage(pedestalActor, ctrl, pawn, hitComp, pos, zeroMom, 500.0f, dtCls);
    *(volatile uint32_t*)(cdo + oTrig) = origTrig;

    uint32_t newRecentN = prevRecentN;
    if (oRecent >= 0 && Rd(pedestalActor + oRecent, &rArr.data, 12) && rArr.data >= 0x10000 && rArr.num <= 256) {
        newRecentN = rArr.num;
        for (int i = (int)newRecentN - 1; i >= (int)prevRecentN && i >= 0; --i) {
            uintptr_t a = U32(rArr.data + (size_t)i * 4);
            if (a && a != pedestalActor && IsObj(a) && (!actorCls || IsA(a, actorCls))) {
                outSpawned = a;
                break;
            }
        }
        if (!outSpawned && newRecentN > 0) {
            for (int i = (int)newRecentN - 1; i >= 0; --i) {
                uintptr_t a = U32(rArr.data + (size_t)i * 4);
                if (a && a != pedestalActor && IsObj(a) && (!actorCls || IsA(a, actorCls))) {
                    outSpawned = a;
                    break;
                }
            }
        }
    }
    if (!outSpawned && oLastChunk >= 0) {
        uintptr_t lc = U32(pedestalActor + oLastChunk);
        if (lc && lc != prevLast && lc != pedestalActor && IsObj(lc) && (!actorCls || IsA(lc, actorCls))) {
            outSpawned = lc;
        }
    }
    char cn[64] = "?";
    if (outSpawned) ObjName(ObjClass(outSpawned), cn, sizeof cn);
    Log("engine: pure VR canister grab trigger on %08X (called=%d origTrig=%08X '%s' recent %u->%u) -> spawned %s %08X",
        (unsigned)pedestalActor, called ? 1 : 0, origTrig, origNm, prevRecentN, newRecentN, cn, (unsigned)outSpawned);
    return called;
}

void EngineDestroyActor(uintptr_t actor)
{
    if (!actor || !IsObj(actor) || !ObjCount() || EngineInServerTravel()) return;
    static uintptr_t fnDestroy = 0;
    static uint16_t szDestroy = 0;
    if (!fnDestroy || !IsObj(fnDestroy)) {
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        fnDestroy = FindObject("Engine.Actor.DestroyActor", fnCls);
        if (!fnDestroy) fnDestroy = FindObject("Engine.Actor.DestroyActor");
        if (!fnDestroy) fnDestroy = FindObject("Engine.Actor.Destroy", fnCls);
        if (!fnDestroy) fnDestroy = FindObject("Engine.Actor.Destroy");
        szDestroy = fnDestroy ? EngineFuncParmsSize(fnDestroy) : 0;
    }
    if (!fnDestroy || szDestroy > 32) return;
    __try {
        alignas(16) uint8_t buf[32] = {};
        EngineProcessEvent(actor, fnDestroy, buf);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

uintptr_t EngineSpawnSkeletalMeshActor(uintptr_t contextActor, uintptr_t skelMesh, const float loc[3],
                                       const int rot[3], float drawScale, uintptr_t& outSkelComp,
                                       bool startHidden)
{
    outSkelComp = 0;
    if (!contextActor || !skelMesh || !loc || !IsObj(contextActor) || !IsObj(skelMesh) ||
        !ObjCount() || EngineInServerTravel() || !g_imgLo) {
        return 0;
    }

    static const uintptr_t kRvaActorSpawn = 0x14A8F0;
    typedef uintptr_t(__thiscall* ActorSpawnFn)(
        void* contextActor,
        uintptr_t spawnClass,
        uintptr_t spawnOwner,
        const uint32_t* spawnTag,
        const float* spawnLocation,
        const int* spawnRotation,
        uintptr_t actorTemplate,
        uint32_t bNoCollisionFail,
        const void* extraEmptyArr);

    static bool init = false, fnOk = false;
    static ActorSpawnFn fnSpawnNative = nullptr;
    static uintptr_t clsSmc = 0, spawnCls = 0, spawnCdo = 0, cdoSmc = 0;
    static char spawnClsNm[64] = "";
    static int oSmc = -2, oSkelMeshProp = -2, oComps = -2, oHidden = -2, oColAct = -2, oBlkAct = -2, oColWld = -2;
    static int oPhys = -2, oScale = -2, oCompHid = -2, oUpdNotRen = -2, oStatic = -2, oNoDel = -2;
    static uint32_t mHidden = 0, mColAct = 0, mBlkAct = 0, mColWld = 0, mCompHid = 0, mUpdNotRen = 0;
    static uint32_t mStatic = 0, mNoDel = 0;

    if (!init) {
        init = true;
        uintptr_t pAddr = g_imgLo + kRvaActorSpawn;
        uint8_t pb[8] = {};
        if (Rd(pAddr, pb, sizeof(pb)) &&
            pb[0] == 0x8B && pb[1] == 0x41 && pb[2] == 0x08 && pb[3] == 0x25 &&
            pb[4] == 0x00 && pb[5] == 0x02 && pb[6] == 0x00 && pb[7] == 0x00) {
            fnSpawnNative = (ActorSpawnFn)pAddr;
            fnOk = true;
        }
        uintptr_t clsCls = FindObject("Class");
        clsSmc = FindObject("Engine.SkeletalMeshComponent", clsCls);
        oSmc = PropOffset("Engine.SkeletalMeshActor.SkeletalMeshComponent");
        oSkelMeshProp = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
        oComps = PropOffset("Engine.Actor.Components");
        oHidden = PropOffset("Engine.Actor.bHidden", &mHidden);
        oColAct = PropOffset("Engine.Actor.bCollideActors", &mColAct);
        oBlkAct = PropOffset("Engine.Actor.bBlockActors", &mBlkAct);
        oColWld = PropOffset("Engine.Actor.bCollideWorld", &mColWld);
        oPhys = PropOffset("Engine.Actor.Physics");
        oScale = PropOffset("Engine.Actor.DrawScale");
        oStatic = PropOffset("Engine.Actor.bStatic", &mStatic);
        oNoDel = PropOffset("Engine.Actor.bNoDelete", &mNoDel);
        oCompHid = PropOffset("Engine.PrimitiveComponent.HiddenGame", &mCompHid);
        oUpdNotRen = PropOffset("Engine.SkeletalMeshComponent.bUpdateSkelWhenNotRendered", &mUpdNotRen);

        static const char* const kCandidates[3][3] = {
            { "Engine.SkeletalMeshActorSpawnable", "Engine.Default__SkeletalMeshActorSpawnable", "Engine.Default__SkeletalMeshActorSpawnable.SkeletalMeshComponent0" },
            { "Engine.SkeletalMeshActorMAT",       "Engine.Default__SkeletalMeshActorMAT",       "Engine.Default__SkeletalMeshActorMAT.SkeletalMeshComponent0" },
            { "Engine.SkeletalMeshActor",          "Engine.Default__SkeletalMeshActor",          "Engine.Default__SkeletalMeshActor.SkeletalMeshComponent0" },
        };
        for (int i = 0; i < 3; ++i) {
            uintptr_t c = clsCls ? FindObject(kCandidates[i][0], clsCls) : FindObject(kCandidates[i][0]);
            if (c && IsObj(c)) {
                spawnCls = c;
                spawnCdo = FindObject(kCandidates[i][1]);
                cdoSmc = (spawnCdo && oSmc >= 0) ? U32(spawnCdo + oSmc) : 0;
                if (!cdoSmc || !IsObj(cdoSmc)) cdoSmc = FindObject(kCandidates[i][2]);
                snprintf(spawnClsNm, sizeof(spawnClsNm), "%s", kCandidates[i][0]);
                break;
            }
        }
        Log("engine: spawn skel init native=+0x%X(%d) cls=%s(%08X cdo=%08X cdoSmc=%08X) oSmc=%d oMesh=%d",
            (unsigned)kRvaActorSpawn, fnOk ? 1 : 0, spawnClsNm,
            (unsigned)spawnCls, (unsigned)spawnCdo, (unsigned)cdoSmc, oSmc, oSkelMeshProp);
    }

    if (!fnOk || !fnSpawnNative || !spawnCls || !IsObj(spawnCls) || oSkelMeshProp < 0) return 0;

    bool restoredStatic = false, restoredNoDel = false;
    uint32_t origStaticWord = 0, origNoDelWord = 0;
    if (spawnCdo && IsObj(spawnCdo)) {
        if (oStatic >= 0 && mStatic && Rd(spawnCdo + oStatic, &origStaticWord, 4) && (origStaticWord & mStatic)) {
            *(volatile uint32_t*)(spawnCdo + oStatic) = origStaticWord & ~mStatic;
            restoredStatic = true;
        }
        if (oNoDel >= 0 && mNoDel && Rd(spawnCdo + oNoDel, &origNoDelWord, 4) && (origNoDelWord & mNoDel)) {
            *(volatile uint32_t*)(spawnCdo + oNoDel) = origNoDelWord & ~mNoDel;
            restoredNoDel = true;
        }
    }

    bool restoredCdoMesh = false, restoredCdoHid = false, restoredCdoUpd = false;
    uint32_t origCdoMesh = 0, origCdoHidWord = 0, origCdoUpdWord = 0;
    if (cdoSmc && IsObj(cdoSmc)) {
        if (Rd(cdoSmc + oSkelMeshProp, &origCdoMesh, 4)) {
            *(volatile uint32_t*)(cdoSmc + oSkelMeshProp) = (uint32_t)skelMesh;
            restoredCdoMesh = true;
        }
        if (!startHidden && oCompHid >= 0 && mCompHid && Rd(cdoSmc + oCompHid, &origCdoHidWord, 4) && (origCdoHidWord & mCompHid)) {
            *(volatile uint32_t*)(cdoSmc + oCompHid) = origCdoHidWord & ~mCompHid;
            restoredCdoHid = true;
        }
        if (oUpdNotRen >= 0 && mUpdNotRen && Rd(cdoSmc + oUpdNotRen, &origCdoUpdWord, 4) && !(origCdoUpdWord & mUpdNotRen)) {
            *(volatile uint32_t*)(cdoSmc + oUpdNotRen) = origCdoUpdWord | mUpdNotRen;
            restoredCdoUpd = true;
        }
    }

    uintptr_t spawned = 0;
    __try {
        uint32_t zeroTag = 0;
        uint32_t emptyArr[4] = {};
        int zeroRot[3] = {};
        spawned = fnSpawnNative((void*)contextActor, spawnCls, 0, &zeroTag, loc,
                                rot ? rot : zeroRot, 0, 1u, emptyArr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        spawned = 0;
    }

    if (restoredCdoUpd && cdoSmc && IsObj(cdoSmc)) {
        *(volatile uint32_t*)(cdoSmc + oUpdNotRen) = (*(volatile uint32_t*)(cdoSmc + oUpdNotRen) & ~mUpdNotRen) | (origCdoUpdWord & mUpdNotRen);
    }
    if (restoredCdoHid && cdoSmc && IsObj(cdoSmc)) {
        *(volatile uint32_t*)(cdoSmc + oCompHid) = (*(volatile uint32_t*)(cdoSmc + oCompHid) & ~mCompHid) | (origCdoHidWord & mCompHid);
    }
    if (restoredCdoMesh && cdoSmc && IsObj(cdoSmc)) {
        *(volatile uint32_t*)(cdoSmc + oSkelMeshProp) = origCdoMesh;
    }
    if (restoredNoDel && spawnCdo && IsObj(spawnCdo)) {
        *(volatile uint32_t*)(spawnCdo + oNoDel) = (*(volatile uint32_t*)(spawnCdo + oNoDel) & ~mNoDel) | (origNoDelWord & mNoDel);
    }
    if (restoredStatic && spawnCdo && IsObj(spawnCdo)) {
        *(volatile uint32_t*)(spawnCdo + oStatic) = (*(volatile uint32_t*)(spawnCdo + oStatic) & ~mStatic) | (origStaticWord & mStatic);
    }

    if (!spawned || !IsObj(spawned)) {
        Log("engine: spawn armor chunk failed (cls=%s ret=0)", spawnClsNm);
        return 0;
    }

    auto clearBit = [](uintptr_t obj, int off, uint32_t mask) {
        if (off >= 0 && mask) {
            uint32_t v = 0;
            if (Rd(obj + off, &v, 4) && (v & mask)) *(volatile uint32_t*)(obj + off) = v & ~mask;
        }
    };
    auto setBit = [](uintptr_t obj, int off, uint32_t mask) {
        if (off >= 0 && mask) {
            uint32_t v = 0;
            if (Rd(obj + off, &v, 4) && !(v & mask)) *(volatile uint32_t*)(obj + off) = v | mask;
        }
    };

    clearBit(spawned, oStatic, mStatic);
    clearBit(spawned, oNoDel, mNoDel);
    clearBit(spawned, oHidden, mHidden);
    clearBit(spawned, oColAct, mColAct);
    clearBit(spawned, oBlkAct, mBlkAct);
    clearBit(spawned, oColWld, mColWld);
    if (oPhys >= 0) *(volatile uint8_t*)(spawned + oPhys) = 0;   // PHYS_None (ballistic move handled in pull.cpp)
    if (oScale >= 0 && isfinite(drawScale) && drawScale > 0.05f) {
        *(volatile float*)(spawned + oScale) = drawScale;
    }

    uintptr_t smc = (oSmc >= 0) ? U32(spawned + oSmc) : 0;
    if ((!smc || !IsObj(smc)) && oComps >= 0) {
        uint32_t ar[2] = {};
        if (Rd(spawned + oComps, ar, 8) && ar[0] >= 0x10000 && ar[1] > 0 && ar[1] <= 32) {
            for (uint32_t i = 0; i < ar[1]; ++i) {
                uintptr_t c = U32(ar[0] + i * 4);
                if (c && IsObj(c) && (!clsSmc || IsA(c, clsSmc))) { smc = c; break; }
            }
        }
    }
    outSkelComp = smc;
    if (smc && IsObj(smc)) {
        if (startHidden) setBit(smc, oCompHid, mCompHid);
        else clearBit(smc, oCompHid, mCompHid);
        setBit(smc, oUpdNotRen, mUpdNotRen);
        if ((U32(smc + 0x38) & 1u) != 0 && U32(smc + 0x30) >= 0x10000u) {
            *(volatile uint32_t*)(smc + 0x38) |= 0x04u; // bNeedsUpdateTransform
            static int oNeedRe = -2; static uint32_t mNeedRe = 0;
            if (oNeedRe == -2) oNeedRe = PropOffset("Engine.ActorComponent.bNeedsReattach", &mNeedRe);
            if (oNeedRe >= 0 && mNeedRe) setBit(smc, oNeedRe, mNeedRe);
        }
    }
    Log("engine: spawned armor chunk %08X (cls=%s smc=%08X mesh=%08X scale=%.2f) at %.0f %.0f %.0f",
        (unsigned)spawned, spawnClsNm, (unsigned)smc, (unsigned)skelMesh, drawScale, loc[0], loc[1], loc[2]);
    return spawned;
}

typedef uintptr_t(__thiscall* NativeActorSpawnFn)(
    void* contextActor, uintptr_t spawnClass, uintptr_t spawnOwner, const uint32_t* spawnTag,
    const float* spawnLocation, const int* spawnRotation, uintptr_t actorTemplate,
    uint32_t bNoCollisionFail, const void* extraEmptyArr);

static uintptr_t SehCallNativeSpawn(NativeActorSpawnFn fn, uintptr_t contextActor, uintptr_t spawnCls,
                                    const float* loc, const int* rot)
{
    __try {
        uint32_t zeroTag = 0;
        uint32_t emptyArr[4] = {};
        int zeroRot[3] = {};
        return fn((void*)contextActor, spawnCls, 0, &zeroTag, loc, rot ? rot : zeroRot, 0, 1u, emptyArr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

struct DebrisMeshPickCtx {
    uintptr_t contextActor = 0;
    uintptr_t clsStaticMesh = 0;
    uintptr_t clsSmc = 0;
    int oSmc = -1, oComps = -1, oMeshProp = -1, oBounds = -1, oScale = -1, oScale3D = -1;
    int oHidden = -1, oCompHid = -1;
    uint32_t mHidden = 0, mCompHid = 0;
    uintptr_t bestTier1 = 0, bestTier2 = 0, bestTier3 = 0;
    float normScale1 = 1.0f, normScale2 = 1.0f, normScale3 = 1.0f;
    float score1 = 1e9f, score2 = 1e9f, score3 = 1e9f;
};

static bool DebrisPickActorMeshCb(uintptr_t a, void* ud)
{
    auto* ctx = (DebrisMeshPickCtx*)ud;
    if (!ctx || !a || a == ctx->contextActor || !IsLiveObject(a)) return true;
    if (ctx->oHidden >= 0 && ctx->mHidden) {
        uint32_t hv = 0;
        if (Rd(a + ctx->oHidden, &hv, 4) && (hv & ctx->mHidden)) return true;
    }

    float ds = 1.0f;
    if (ctx->oScale >= 0) {
        float v = 1.0f;
        if (Rd(a + ctx->oScale, &v, 4) && isfinite(v) && v > 0.02f && v < 100.0f) ds = v;
    }
    float s3[3] = { 1.0f, 1.0f, 1.0f };
    if (ctx->oScale3D >= 0) {
        float tv[3] = {};
        if (Rd(a + ctx->oScale3D, tv, sizeof(tv))) {
            for (int k = 0; k < 3; ++k) {
                if (isfinite(tv[k]) && tv[k] > 0.02f && tv[k] < 100.0f) s3[k] = tv[k];
            }
        }
    }
    const float effScale = fmaxf(0.05f, ds * fmaxf(s3[0], fmaxf(s3[1], s3[2])));

    auto tryComp = [&](uintptr_t c) {
        if (!c || !IsLiveObject(c)) return;
        if (ctx->clsSmc && !IsA(c, ctx->clsSmc)) return;
        if (ctx->oCompHid >= 0 && ctx->mCompHid) {
            uint32_t ch = 0;
            if (Rd(c + ctx->oCompHid, &ch, 4) && (ch & ctx->mCompHid)) return;
        }
        uintptr_t mesh = (ctx->oMeshProp >= 0) ? U32(c + ctx->oMeshProp) : 0;
        if (!mesh || !IsObj(mesh)) return;
        if (ctx->clsStaticMesh && ObjClass(mesh) != ctx->clsStaticMesh) return;
        if (ctx->oBounds < 0) return;
        float b[7] = {};
        if (!Rd(c + ctx->oBounds, b, sizeof(b)) || !isfinite(b[6]) || b[6] < 18.0f || b[6] > 350.0f) return;

        char path[192] = "";
        if (!ObjPath(mesh, path, sizeof(path)) || !path[0]) return;
        if (SubCI(path, "sky") || SubCI(path, "plane") || SubCI(path, "water") ||
            SubCI(path, "default") || SubCI(path, "backdrop") || SubCI(path, "vista") || SubCI(path, "shadow")) {
            return;
        }

        const float baseRad = fminf(fmaxf(b[6] / effScale, 12.0f), 350.0f);
        const float normScale = fminf(fmaxf(38.0f / baseRad, 0.12f), 2.5f);
        const float score = fabsf(baseRad - 48.0f);

        if (SubCI(path, "debris") || SubCI(path, "chunk") || SubCI(path, "rubble") ||
            SubCI(path, "rock") || SubCI(path, "crate") || SubCI(path, "barrel") || SubCI(path, "box")) {
            if (score < ctx->score1) { ctx->score1 = score; ctx->bestTier1 = mesh; ctx->normScale1 = normScale; }
        } else if (b[6] <= 180.0f || SubCI(path, "prop") || SubCI(path, "cover") ||
                   SubCI(path, "metal") || SubCI(path, "panel") || SubCI(path, "armor")) {
            if (score < ctx->score2) { ctx->score2 = score; ctx->bestTier2 = mesh; ctx->normScale2 = normScale; }
        } else if (score < ctx->score3) {
            ctx->score3 = score; ctx->bestTier3 = mesh; ctx->normScale3 = normScale;
        }
    };

    if (ctx->oComps >= 0) {
        uint32_t ar[2] = {};
        if (Rd(a + ctx->oComps, ar, sizeof(ar)) && ar[0] >= 0x10000 && ar[1] > 0 && ar[1] <= 32) {
            for (uint32_t i = 0; i < ar[1]; ++i) tryComp(U32(ar[0] + i * 4));
        }
    }
    if (!ctx->bestTier1 && ctx->oSmc >= 0) {
        tryComp(U32(a + ctx->oSmc));
    }
    return true;
}

uintptr_t EngineSpawnDebrisProxy(uintptr_t contextActor, const float loc[3], const int rot[3], float drawScale)
{
    if (!contextActor || !loc || !IsObj(contextActor) || !ObjCount() || EngineInServerTravel() || !g_imgLo) {
        return 0;
    }

    static const uintptr_t kRvaActorSpawn = 0x14A8F0;
    typedef uintptr_t(__thiscall* ActorSpawnFn)(
        void* contextActor, uintptr_t spawnClass, uintptr_t spawnOwner, const uint32_t* spawnTag,
        const float* spawnLocation, const int* spawnRotation, uintptr_t actorTemplate,
        uint32_t bNoCollisionFail, const void* extraEmptyArr);

    static bool init = false, fnOk = false;
    static ActorSpawnFn fnSpawnNative = nullptr;
    static uintptr_t clsStaticMesh = 0, clsSmc = 0, fnSetStaticMesh = 0, spawnCls = 0, spawnCdo = 0, cdoSmc = 0;
    static char spawnClsNm[64] = "";
    static int oSmc = -2, oComps = -2, oMeshProp = -2, oBounds = -2, oHidden = -2, oColAct = -2, oBlkAct = -2, oColWld = -2;
    static int oPhys = -2, oScale = -2, oScale3D = -2, oCompHid = -2, oStatic = -2, oNoDel = -2, oNeedRe = -2, oWi = -2;
    static int oSetMeshParam = 0;
    static uint16_t szSetMesh = 0;
    static uint32_t mHidden = 0, mColAct = 0, mBlkAct = 0, mColWld = 0, mCompHid = 0, mStatic = 0, mNoDel = 0, mNeedRe = 0;
    if (!init) {
        init = true;
        uintptr_t pAddr = g_imgLo + kRvaActorSpawn;
        uint8_t pb[8] = {};
        if (Rd(pAddr, pb, sizeof(pb)) &&
            pb[0] == 0x8B && pb[1] == 0x41 && pb[2] == 0x08 && pb[3] == 0x25 &&
            pb[4] == 0x00 && pb[5] == 0x02 && pb[6] == 0x00 && pb[7] == 0x00) {
            fnSpawnNative = (ActorSpawnFn)pAddr;
            fnOk = true;
        }
        uintptr_t clsCls = FindObject("Class");
        uintptr_t fnCls = FindObject("Function", clsCls);
        clsStaticMesh = FindObject("Engine.StaticMesh", clsCls);
        clsSmc = FindObject("Engine.StaticMeshComponent", clsCls);
        oSmc = PropOffset("Engine.StaticMeshActor.StaticMeshComponent");
        oComps = PropOffset("Engine.Actor.Components");
        oMeshProp = PropOffset("Engine.StaticMeshComponent.StaticMesh");
        oBounds = PropOffset("Engine.PrimitiveComponent.Bounds");
        oHidden = PropOffset("Engine.Actor.bHidden", &mHidden);
        oColAct = PropOffset("Engine.Actor.bCollideActors", &mColAct);
        oBlkAct = PropOffset("Engine.Actor.bBlockActors", &mBlkAct);
        oColWld = PropOffset("Engine.Actor.bCollideWorld", &mColWld);
        oPhys = PropOffset("Engine.Actor.physics");
        oScale = PropOffset("Engine.Actor.DrawScale");
        oScale3D = PropOffset("Engine.Actor.DrawScale3D");
        oStatic = PropOffset("Engine.Actor.bStatic", &mStatic);
        oNoDel = PropOffset("Engine.Actor.bNoDelete", &mNoDel);
        oCompHid = PropOffset("Engine.PrimitiveComponent.HiddenGame", &mCompHid);
        oNeedRe = PropOffset("Engine.ActorComponent.bNeedsReattach", &mNeedRe);
        oWi = PropOffset("Engine.Actor.WorldInfo");
        fnSetStaticMesh = FindObject("Engine.StaticMeshComponent.SetStaticMesh", fnCls);
        if (fnSetStaticMesh && IsObj(fnSetStaticMesh)) {
            szSetMesh = EngineFuncParmsSize(fnSetStaticMesh);
            oSetMeshParam = EngineFuncParamOffset(fnSetStaticMesh, "NewMesh");
            if (oSetMeshParam < 0) oSetMeshParam = 0;
        }
        static const char* const kCandidates[3][3] = {
            { "Engine.InterpActor",     "Engine.Default__InterpActor",     "Engine.Default__InterpActor.StaticMeshComponent0" },
            { "Engine.KActorSpawnable", "Engine.Default__KActorSpawnable", "Engine.Default__KActorSpawnable.StaticMeshComponent0" },
            { "Engine.StaticMeshActor", "Engine.Default__StaticMeshActor", "Engine.Default__StaticMeshActor.StaticMeshComponent0" },
        };
        for (int i = 0; i < 3; ++i) {
            uintptr_t c = clsCls ? FindObject(kCandidates[i][0], clsCls) : FindObject(kCandidates[i][0]);
            if (c && IsObj(c)) {
                spawnCls = c;
                spawnCdo = FindObject(kCandidates[i][1]);
                cdoSmc = (spawnCdo && oSmc >= 0) ? U32(spawnCdo + oSmc) : 0;
                if (!cdoSmc || !IsObj(cdoSmc)) cdoSmc = FindObject(kCandidates[i][2]);
                snprintf(spawnClsNm, sizeof(spawnClsNm), "%s", kCandidates[i][0]);
                break;
            }
        }
    }

    // Cache a verified visible StaticMesh from live world actors per level
    static uintptr_t s_cachedMesh = 0, s_cacheWi = 0;
    static float s_cachedNormScale = 1.0f;
    static DWORD s_lastScanAt = 0;
    const uintptr_t curWi = (oWi >= 0) ? U32(contextActor + oWi) : 0;
    if (curWi && curWi != s_cacheWi) {
        s_cachedMesh = 0;
        s_cacheWi = curWi;
        s_lastScanAt = 0;
    }
    if (!s_cachedMesh || !IsObj(s_cachedMesh) || (clsStaticMesh && !IsA(s_cachedMesh, clsStaticMesh))) {
        s_cachedMesh = 0;
        s_cachedNormScale = 1.0f;
        DWORD now = GetTickCount();
        if (clsStaticMesh && (!s_lastScanAt || now - s_lastScanAt > 1500u)) {
            s_lastScanAt = now;
            PullEnsureLevelArrays(contextActor);
            DebrisMeshPickCtx pctx = {};
            pctx.contextActor = contextActor;
            pctx.clsStaticMesh = clsStaticMesh;
            pctx.clsSmc = clsSmc;
            pctx.oSmc = oSmc;
            pctx.oComps = oComps;
            pctx.oMeshProp = oMeshProp;
            pctx.oBounds = oBounds;
            pctx.oScale = oScale;
            pctx.oScale3D = oScale3D;
            pctx.oHidden = oHidden;
            pctx.oCompHid = oCompHid;
            pctx.mHidden = mHidden;
            pctx.mCompHid = mCompHid;
            ForEachActor(DebrisPickActorMeshCb, &pctx);
            if (pctx.bestTier1) {
                s_cachedMesh = pctx.bestTier1; s_cachedNormScale = pctx.normScale1;
            } else if (pctx.bestTier2) {
                s_cachedMesh = pctx.bestTier2; s_cachedNormScale = pctx.normScale2;
            } else if (pctx.bestTier3) {
                s_cachedMesh = pctx.bestTier3; s_cachedNormScale = pctx.normScale3;
            } else {
                uintptr_t best = 0, fallback = 0;
                uint32_t cnt = ObjCount();
                for (uint32_t i = 0; i < cnt; ++i) {
                    uintptr_t o = ObjAt(i);
                    if (!o || !IsObj(o) || ObjClass(o) != clsStaticMesh) continue;
                    char nm[128] = "";
                    if (!ObjName(o, nm, sizeof(nm))) continue;
                    if (SubCI(nm, "sky") || SubCI(nm, "plane") || SubCI(nm, "water") || SubCI(nm, "default")) continue;
                    if (SubCI(nm, "debris") || SubCI(nm, "chunk") || SubCI(nm, "rubble") || SubCI(nm, "rock") ||
                        SubCI(nm, "crate") || SubCI(nm, "barrel") || SubCI(nm, "box")) {
                        best = o;
                        break;
                    }
                    if (!fallback && (SubCI(nm, "prop") || SubCI(nm, "cover") || SubCI(nm, "pillar") || SubCI(nm, "metal"))) {
                        fallback = o;
                    }
                }
                s_cachedMesh = best ? best : fallback;
                s_cachedNormScale = 0.65f;
            }
            if (s_cachedMesh) {
                char nm[128] = "";
                ObjName(s_cachedMesh, nm, sizeof(nm));
                Log("engine: cached debris proxy %s StaticMesh %08X (%s, normScale=%.2f)",
                    spawnClsNm[0] ? spawnClsNm : "?", (unsigned)s_cachedMesh, nm, s_cachedNormScale);
            }
        }
    }

    if (fnOk && fnSpawnNative && spawnCls && IsObj(spawnCls) && s_cachedMesh && IsObj(s_cachedMesh) && oMeshProp >= 0) {
        bool restoredStatic = false, restoredNoDel = false, restoredCdoMesh = false, restoredCdoHid = false;
        uint32_t origStaticWord = 0, origNoDelWord = 0, origCdoMesh = 0, origCdoHidWord = 0;
        if (spawnCdo && IsObj(spawnCdo)) {
            if (oStatic >= 0 && mStatic && Rd(spawnCdo + oStatic, &origStaticWord, 4) && (origStaticWord & mStatic)) {
                *(volatile uint32_t*)(spawnCdo + oStatic) = origStaticWord & ~mStatic;
                restoredStatic = true;
            }
            if (oNoDel >= 0 && mNoDel && Rd(spawnCdo + oNoDel, &origNoDelWord, 4) && (origNoDelWord & mNoDel)) {
                *(volatile uint32_t*)(spawnCdo + oNoDel) = origNoDelWord & ~mNoDel;
                restoredNoDel = true;
            }
        }
        if (cdoSmc && IsObj(cdoSmc)) {
            if (Rd(cdoSmc + oMeshProp, &origCdoMesh, 4)) {
                *(volatile uint32_t*)(cdoSmc + oMeshProp) = (uint32_t)s_cachedMesh;
                restoredCdoMesh = true;
            }
            if (oCompHid >= 0 && mCompHid && Rd(cdoSmc + oCompHid, &origCdoHidWord, 4) && (origCdoHidWord & mCompHid)) {
                *(volatile uint32_t*)(cdoSmc + oCompHid) = origCdoHidWord & ~mCompHid;
                restoredCdoHid = true;
            }
        }

        uintptr_t spawned = SehCallNativeSpawn((NativeActorSpawnFn)fnSpawnNative, contextActor, spawnCls, loc, rot);

        if (restoredCdoHid && cdoSmc && IsObj(cdoSmc)) {
            *(volatile uint32_t*)(cdoSmc + oCompHid) = (*(volatile uint32_t*)(cdoSmc + oCompHid) & ~mCompHid) | (origCdoHidWord & mCompHid);
        }
        if (restoredCdoMesh && cdoSmc && IsObj(cdoSmc)) {
            *(volatile uint32_t*)(cdoSmc + oMeshProp) = origCdoMesh;
        }
        if (restoredNoDel && spawnCdo && IsObj(spawnCdo)) {
            *(volatile uint32_t*)(spawnCdo + oNoDel) = (*(volatile uint32_t*)(spawnCdo + oNoDel) & ~mNoDel) | (origNoDelWord & mNoDel);
        }
        if (restoredStatic && spawnCdo && IsObj(spawnCdo)) {
            *(volatile uint32_t*)(spawnCdo + oStatic) = (*(volatile uint32_t*)(spawnCdo + oStatic) & ~mStatic) | (origStaticWord & mStatic);
        }

        if (spawned && IsObj(spawned)) {
            auto clearBit = [](uintptr_t obj, int off, uint32_t mask) {
                if (off >= 0 && mask) {
                    uint32_t v = 0;
                    if (Rd(obj + off, &v, 4) && (v & mask)) *(volatile uint32_t*)(obj + off) = v & ~mask;
                }
            };
            clearBit(spawned, oStatic, mStatic);
            clearBit(spawned, oNoDel, mNoDel);
            clearBit(spawned, oHidden, mHidden);
            clearBit(spawned, oColAct, mColAct);
            clearBit(spawned, oBlkAct, mBlkAct);
            clearBit(spawned, oColWld, mColWld);
            if (oPhys >= 0) *(volatile uint8_t*)(spawned + oPhys) = 0;
            const float reqScale = (isfinite(drawScale) && drawScale > 0.05f && drawScale < 10.0f) ? drawScale : 1.0f;
            if (oScale >= 0) {
                *(volatile float*)(spawned + oScale) = fminf(fmaxf(reqScale * s_cachedNormScale, 0.08f), 4.0f);
            }
            if (oScale3D >= 0) {
                const float one3[3] = { 1.0f, 1.0f, 1.0f };
                memcpy((void*)(spawned + oScale3D), one3, sizeof(one3));
            }
            uintptr_t smc = (oSmc >= 0) ? U32(spawned + oSmc) : 0;
            if ((!smc || !IsObj(smc)) && oComps >= 0) {
                uint32_t ar[2] = {};
                if (Rd(spawned + oComps, ar, sizeof(ar)) && ar[0] >= 0x10000 && ar[1] > 0 && ar[1] <= 32) {
                    for (uint32_t i = 0; i < ar[1]; ++i) {
                        uintptr_t c = U32(ar[0] + i * 4);
                        if (c && IsObj(c) && (!clsSmc || IsA(c, clsSmc))) { smc = c; break; }
                    }
                }
            }
            if (smc && IsObj(smc)) {
                if (fnSetStaticMesh && IsObj(fnSetStaticMesh) && szSetMesh <= 32) {
                    alignas(16) uint8_t pbuf[32] = {};
                    uint32_t m32 = (uint32_t)s_cachedMesh;
                    memcpy(pbuf + oSetMeshParam, &m32, 4);
                    EngineProcessEvent(smc, fnSetStaticMesh, pbuf);
                }
                *(volatile uint32_t*)(smc + oMeshProp) = (uint32_t)s_cachedMesh;
                clearBit(smc, oCompHid, mCompHid);
                if ((U32(smc + 0x38) & 1u) != 0 && U32(smc + 0x30) >= 0x10000u) {
                    *(volatile uint32_t*)(smc + 0x38) |= 0x04u;
                    if (oNeedRe >= 0 && mNeedRe) {
                        uint32_t v = 0;
                        if (Rd(smc + oNeedRe, &v, 4)) *(volatile uint32_t*)(smc + oNeedRe) = v | mNeedRe;
                    }
                }
            }
            return spawned;
        }
    }

    return 0;
}

static uint32_t EngineFnv1aLower(const char* s)
{
    uint32_t h = 2166136261u;
    if (!s) return h;
    for (const unsigned char* p = (const unsigned char*)s; *p; ++p) {
        unsigned char c = *p;
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + 32);
        h ^= (uint32_t)c;
        h *= 16777619u;
    }
    return h ? h : 1u;
}

bool EngineGetActorVisualMesh(uintptr_t actor, uint32_t& outMeshPathHash, uint8_t& outMeshKind, float outScale3D[3])
{
    outMeshPathHash = 0;
    outMeshKind = 0;
    if (outScale3D) { outScale3D[0] = outScale3D[1] = outScale3D[2] = 1.0f; }
    if (!actor || !IsObj(actor) || !ObjCount()) return false;

    static bool init = false;
    static uintptr_t clsSmc = 0, clsFsmc = 0, clsSkmc = 0;
    static int oComps = -1, oActorSmc = -1, oSmcMesh = -1, oSkmcMesh = -1;
    static int oDrawScale = -1, oDrawScale3D = -1, oCompScale = -1, oCompScale3D = -1, oCompHid = -1;
    static uint32_t mCompHid = 0;
    if (!init) {
        init = true;
        uintptr_t clsCls = FindObject("Class");
        clsSmc = FindObject("Engine.StaticMeshComponent", clsCls);
        clsFsmc = FindObject("Engine.FracturedStaticMeshComponent", clsCls);
        clsSkmc = FindObject("Engine.SkeletalMeshComponent", clsCls);
        oComps = PropOffset("Engine.Actor.Components");
        oActorSmc = PropOffset("Engine.StaticMeshActor.StaticMeshComponent");
        oSmcMesh = PropOffset("Engine.StaticMeshComponent.StaticMesh");
        oSkmcMesh = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
        oDrawScale = PropOffset("Engine.Actor.DrawScale");
        oDrawScale3D = PropOffset("Engine.Actor.DrawScale3D");
        oCompScale = PropOffset("Engine.PrimitiveComponent.Scale");
        oCompScale3D = PropOffset("Engine.PrimitiveComponent.Scale3D");
        oCompHid = PropOffset("Engine.PrimitiveComponent.HiddenGame", &mCompHid);
    }

    float aScale = 1.0f;
    float aScale3D[3] = { 1.0f, 1.0f, 1.0f };
    if (oDrawScale >= 0) {
        float ds = 1.0f;
        if (Rd(actor + oDrawScale, &ds, 4) && isfinite(ds) && ds > 0.01f && ds < 100.0f) aScale = ds;
    }
    if (oDrawScale3D >= 0) {
        float s3[3] = { 1.0f, 1.0f, 1.0f };
        if (Rd(actor + oDrawScale3D, s3, 12)) {
            for (int k = 0; k < 3; ++k) if (isfinite(s3[k]) && fabsf(s3[k]) > 0.01f && fabsf(s3[k]) < 100.0f) aScale3D[k] = fabsf(s3[k]);
        }
    }

    uintptr_t bestMesh = 0, bestComp = 0;
    uint8_t bestKind = 0;
    auto inspectComp = [&](uintptr_t c) {
        if (!c || !IsObj(c)) return;
        if (oCompHid >= 0 && mCompHid && (U32(c + oCompHid) & mCompHid)) return;
        if (clsSmc && IsA(c, clsSmc) && oSmcMesh >= 0) {
            uintptr_t m = U32(c + oSmcMesh);
            if (m && IsObj(m)) {
                uint8_t k = (clsFsmc && IsA(c, clsFsmc)) ? 3 : 1;
                if (!bestMesh || bestKind == 2) { bestMesh = m; bestComp = c; bestKind = k; }
            }
        } else if (clsSkmc && IsA(c, clsSkmc) && oSkmcMesh >= 0) {
            uintptr_t m = U32(c + oSkmcMesh);
            if (m && IsObj(m) && !bestMesh) { bestMesh = m; bestComp = c; bestKind = 2; }
        }
    };

    if (oActorSmc >= 0) inspectComp(U32(actor + oActorSmc));
    if (!bestMesh && oComps >= 0) {
        uint32_t ar[2] = {};
        if (Rd(actor + oComps, ar, 8) && ar[0] >= 0x10000 && ar[1] > 0 && ar[1] <= 32) {
            for (uint32_t i = 0; i < ar[1]; ++i) {
                inspectComp(U32(ar[0] + i * 4));
                if (bestMesh && bestKind != 2) break;
            }
        }
    }
    if (!bestMesh) return false;

    char path[256] = "";
    if (!ObjPath(bestMesh, path, sizeof path) || !path[0]) return false;
    outMeshPathHash = EngineFnv1aLower(path);
    outMeshKind = bestKind;

    float cScale = 1.0f;
    float cScale3D[3] = { 1.0f, 1.0f, 1.0f };
    if (bestComp) {
        if (oCompScale >= 0) {
            float cs = 1.0f;
            if (Rd(bestComp + oCompScale, &cs, 4) && isfinite(cs) && cs > 0.01f && cs < 100.0f) cScale = cs;
        }
        if (oCompScale3D >= 0) {
            float cs3[3] = { 1.0f, 1.0f, 1.0f };
            if (Rd(bestComp + oCompScale3D, cs3, 12)) {
                for (int k = 0; k < 3; ++k) if (isfinite(cs3[k]) && fabsf(cs3[k]) > 0.01f && fabsf(cs3[k]) < 100.0f) cScale3D[k] = fabsf(cs3[k]);
            }
        }
    }
    if (outScale3D) {
        for (int k = 0; k < 3; ++k) {
            float v = aScale * aScale3D[k] * cScale * cScale3D[k];
            outScale3D[k] = std::min(std::max(v, 0.05f), 50.0f);
        }
    }
    return true;
}

uintptr_t EngineSpawnPropProxyByMesh(uintptr_t contextActor, uint32_t meshPathHash, uint8_t meshKind,
                                     const float loc[3], const int rot[3], const float scale3D[3], float boundsRad,
                                     char* outMeshName, int outMeshCap)
{
    if (outMeshName && outMeshCap > 0) outMeshName[0] = 0;
    if (!contextActor || !loc || !IsObj(contextActor) || !ObjCount() || EngineInServerTravel() || !g_imgLo) {
        return 0;
    }

    static const uintptr_t kRvaActorSpawn = 0x14A8F0;
    typedef uintptr_t(__thiscall* ActorSpawnFn)(
        void* contextActor, uintptr_t spawnClass, uintptr_t spawnOwner, const uint32_t* spawnTag,
        const float* spawnLocation, const int* spawnRotation, uintptr_t actorTemplate,
        uint32_t bNoCollisionFail, const void* extraEmptyArr);

    static bool init = false, fnOk = false;
    static ActorSpawnFn fnSpawnNative = nullptr;
    static uintptr_t clsStaticMesh = 0, clsSkelMesh = 0, clsSmc = 0, fnSetStaticMesh = 0;
    static uintptr_t spawnCls = 0, spawnCdo = 0, cdoSmc = 0;
    static char spawnClsNm[64] = "";
    static int oSmc = -2, oComps = -2, oMeshProp = -2, oHidden = -2, oColAct = -2, oBlkAct = -2, oColWld = -2;
    static int oPhys = -2, oScale = -2, oScale3D = -2, oCompHid = -2, oStatic = -2, oNoDel = -2, oNeedRe = -2;
    static int oSetMeshParam = 0;
    static uint16_t szSetMesh = 0;
    static uint32_t mHidden = 0, mColAct = 0, mBlkAct = 0, mColWld = 0, mCompHid = 0, mStatic = 0, mNoDel = 0, mNeedRe = 0;
    if (!init) {
        init = true;
        uintptr_t pAddr = g_imgLo + kRvaActorSpawn;
        uint8_t pb[8] = {};
        if (Rd(pAddr, pb, sizeof(pb)) &&
            pb[0] == 0x8B && pb[1] == 0x41 && pb[2] == 0x08 && pb[3] == 0x25 &&
            pb[4] == 0x00 && pb[5] == 0x02 && pb[6] == 0x00 && pb[7] == 0x00) {
            fnSpawnNative = (ActorSpawnFn)pAddr;
            fnOk = true;
        }
        uintptr_t clsCls = FindObject("Class");
        uintptr_t fnCls = FindObject("Function", clsCls);
        clsStaticMesh = FindObject("Engine.StaticMesh", clsCls);
        clsSkelMesh = FindObject("Engine.SkeletalMesh", clsCls);
        clsSmc = FindObject("Engine.StaticMeshComponent", clsCls);
        oSmc = PropOffset("Engine.StaticMeshActor.StaticMeshComponent");
        oComps = PropOffset("Engine.Actor.Components");
        oMeshProp = PropOffset("Engine.StaticMeshComponent.StaticMesh");
        oHidden = PropOffset("Engine.Actor.bHidden", &mHidden);
        oColAct = PropOffset("Engine.Actor.bCollideActors", &mColAct);
        oBlkAct = PropOffset("Engine.Actor.bBlockActors", &mBlkAct);
        oColWld = PropOffset("Engine.Actor.bCollideWorld", &mColWld);
        oPhys = PropOffset("Engine.Actor.physics");
        oScale = PropOffset("Engine.Actor.DrawScale");
        oScale3D = PropOffset("Engine.Actor.DrawScale3D");
        oStatic = PropOffset("Engine.Actor.bStatic", &mStatic);
        oNoDel = PropOffset("Engine.Actor.bNoDelete", &mNoDel);
        oCompHid = PropOffset("Engine.PrimitiveComponent.HiddenGame", &mCompHid);
        oNeedRe = PropOffset("Engine.ActorComponent.bNeedsReattach", &mNeedRe);
        fnSetStaticMesh = FindObject("Engine.StaticMeshComponent.SetStaticMesh", fnCls);
        if (fnSetStaticMesh) {
            szSetMesh = EngineFuncParmsSize(fnSetStaticMesh);
            oSetMeshParam = EngineFuncParamOffset(fnSetStaticMesh, "NewMesh");
            if (oSetMeshParam < 0) oSetMeshParam = 0;
        }
        static const char* const kCandidates[3][3] = {
            { "Engine.InterpActor",     "Engine.Default__InterpActor",     "Engine.Default__InterpActor.StaticMeshComponent0" },
            { "Engine.KActorSpawnable", "Engine.Default__KActorSpawnable", "Engine.Default__KActorSpawnable.StaticMeshComponent0" },
            { "Engine.StaticMeshActor", "Engine.Default__StaticMeshActor", "Engine.Default__StaticMeshActor.StaticMeshComponent0" },
        };
        for (int i = 0; i < 3; ++i) {
            uintptr_t c = clsCls ? FindObject(kCandidates[i][0], clsCls) : FindObject(kCandidates[i][0]);
            if (c && IsObj(c)) {
                spawnCls = c;
                spawnCdo = FindObject(kCandidates[i][1]);
                cdoSmc = (spawnCdo && oSmc >= 0) ? U32(spawnCdo + oSmc) : 0;
                if (!cdoSmc || !IsObj(cdoSmc)) cdoSmc = FindObject(kCandidates[i][2]);
                snprintf(spawnClsNm, sizeof(spawnClsNm), "%s", kCandidates[i][0]);
                break;
            }
        }
        Log("engine: prop proxy init cls=%s(%08X cdo=%08X cdoSmc=%08X) oPhys=%d fnSetSM=%08X",
            spawnClsNm, (unsigned)spawnCls, (unsigned)spawnCdo, (unsigned)cdoSmc, oPhys, (unsigned)fnSetStaticMesh);
    }

    // Per-level O(1) hash lookup cache of all loaded UStaticMesh & USkeletalMesh assets
    static std::unordered_map<uint32_t, uintptr_t> s_staticMap;
    static std::unordered_map<uint32_t, uintptr_t> s_skelMap;
    static uintptr_t s_fallbackMesh = 0;
    static uint32_t s_cacheObjCnt = 0;
    static DWORD s_cacheTick = 0;
    const uint32_t curObjCnt = ObjCount();
    const uint32_t objDiff = (curObjCnt > s_cacheObjCnt) ? (curObjCnt - s_cacheObjCnt) : (s_cacheObjCnt - curObjCnt);
    const DWORD now = GetTickCount();
    const bool missHash = (meshPathHash != 0) &&
        (meshKind == 2 ? (s_skelMap.find(meshPathHash) == s_skelMap.end()) : (s_staticMap.find(meshPathHash) == s_staticMap.end()));
    if (s_staticMap.empty() || objDiff >= 8192u || (missHash && objDiff >= 256u && (!s_cacheTick || now - s_cacheTick > 5000u))) {
        s_cacheObjCnt = curObjCnt;
        s_cacheTick = now;
        s_staticMap.clear();
        s_skelMap.clear();
        s_fallbackMesh = 0;
        uintptr_t fbBest = 0, fbAny = 0;
        uintptr_t objs[256]; uint16_t cids[256];
        for (uint32_t base = 0; base < curObjCnt; base += 256) {
            uint32_t take = (curObjCnt - base < 256) ? (curObjCnt - base) : 256;
            ObjRun(base, take, objs, cids);
            for (uint32_t k = 0; k < take; ++k) {
                uintptr_t o = objs[k];
                if (!o || !IsObj(o)) continue;
                uintptr_t oc = ObjClass(o);
                if (clsStaticMesh && (oc == clsStaticMesh || IsA(o, clsStaticMesh))) {
                    char path[256] = "";
                    if (ObjPath(o, path, sizeof path) && path[0]) {
                        s_staticMap[EngineFnv1aLower(path)] = o;
                        if (!fbBest && !strstr(path, "Sky") && !strstr(path, "sky") && !strstr(path, "Plane") && !strstr(path, "Default")) {
                            if (strstr(path, "Debris") || strstr(path, "Chunk") || strstr(path, "Rubble") ||
                                strstr(path, "Crate") || strstr(path, "Barrel") || strstr(path, "Box")) fbBest = o;
                            else if (!fbAny && (strstr(path, "Prop") || strstr(path, "Cover") || strstr(path, "Metal"))) fbAny = o;
                        }
                    }
                } else if (clsSkelMesh && oc == clsSkelMesh) {
                    char path[256] = "";
                    if (ObjPath(o, path, sizeof path) && path[0]) s_skelMap[EngineFnv1aLower(path)] = o;
                }
            }
        }
        s_fallbackMesh = fbBest ? fbBest : fbAny;
    }

    float sc3[3] = { 1.0f, 1.0f, 1.0f };
    if (scale3D) {
        for (int k = 0; k < 3; ++k) sc3[k] = (isfinite(scale3D[k]) && scale3D[k] > 0.05f && scale3D[k] < 50.0f) ? scale3D[k] : 1.0f;
    }

    // Exact SkeletalMesh match (never spawn full character skeletons as static debris/prop proxies!)
    if (meshKind == 2 && meshPathHash != 0) {
        auto it = s_skelMap.find(meshPathHash);
        if (it != s_skelMap.end() && IsObj(it->second)) {
            char spath[256] = "";
            ObjPath(it->second, spath, sizeof spath);
            const bool isCharSkel = strstr(spath, "Bruticus") || strstr(spath, "_ROBO_") || strstr(spath, "_SKEL");
            if (!isCharSkel) {
                if (outMeshName && outMeshCap > 0) ObjName(it->second, outMeshName, outMeshCap);
                uintptr_t smcOut = 0;
                uintptr_t sp = EngineSpawnSkeletalMeshActor(contextActor, it->second, loc, rot, 1.0f, smcOut);
                if (sp && IsObj(sp) && oScale3D >= 0) memcpy((void*)(sp + oScale3D), sc3, 12);
                return sp;
            }
        }
    }

    // Exact StaticMesh / FracturedStaticMesh match, or sized debris fallback
    uintptr_t useMesh = 0;
    bool exactMatch = false;
    if (meshPathHash != 0) {
        auto it = s_staticMap.find(meshPathHash);
        if (it != s_staticMap.end() && IsObj(it->second)) {
            useMesh = it->second;
            exactMatch = true;
        }
    }
    if (!useMesh && s_fallbackMesh && IsObj(s_fallbackMesh)) useMesh = s_fallbackMesh;
    if (useMesh && outMeshName && outMeshCap > 0) ObjName(useMesh, outMeshName, outMeshCap);

    if (fnOk && fnSpawnNative && spawnCls && IsObj(spawnCls) && useMesh && IsObj(useMesh) && oMeshProp >= 0) {
        bool restoredStatic = false, restoredNoDel = false, restoredCdoMesh = false, restoredCdoHid = false;
        uint32_t origStaticWord = 0, origNoDelWord = 0, origCdoMesh = 0, origCdoHidWord = 0;
        if (spawnCdo && IsObj(spawnCdo)) {
            if (oStatic >= 0 && mStatic && Rd(spawnCdo + oStatic, &origStaticWord, 4) && (origStaticWord & mStatic)) {
                *(volatile uint32_t*)(spawnCdo + oStatic) = origStaticWord & ~mStatic;
                restoredStatic = true;
            }
            if (oNoDel >= 0 && mNoDel && Rd(spawnCdo + oNoDel, &origNoDelWord, 4) && (origNoDelWord & mNoDel)) {
                *(volatile uint32_t*)(spawnCdo + oNoDel) = origNoDelWord & ~mNoDel;
                restoredNoDel = true;
            }
        }
        if (cdoSmc && IsObj(cdoSmc)) {
            if (Rd(cdoSmc + oMeshProp, &origCdoMesh, 4)) {
                *(volatile uint32_t*)(cdoSmc + oMeshProp) = (uint32_t)useMesh;
                restoredCdoMesh = true;
            }
            if (oCompHid >= 0 && mCompHid && Rd(cdoSmc + oCompHid, &origCdoHidWord, 4) && (origCdoHidWord & mCompHid)) {
                *(volatile uint32_t*)(cdoSmc + oCompHid) = origCdoHidWord & ~mCompHid;
                restoredCdoHid = true;
            }
        }

        uintptr_t spawned = SehCallNativeSpawn((NativeActorSpawnFn)fnSpawnNative, contextActor, spawnCls, loc, rot);

        if (restoredCdoHid && cdoSmc && IsObj(cdoSmc))
            *(volatile uint32_t*)(cdoSmc + oCompHid) = (*(volatile uint32_t*)(cdoSmc + oCompHid) & ~mCompHid) | (origCdoHidWord & mCompHid);
        if (restoredCdoMesh && cdoSmc && IsObj(cdoSmc))
            *(volatile uint32_t*)(cdoSmc + oMeshProp) = origCdoMesh;
        if (restoredNoDel && spawnCdo && IsObj(spawnCdo))
            *(volatile uint32_t*)(spawnCdo + oNoDel) = (*(volatile uint32_t*)(spawnCdo + oNoDel) & ~mNoDel) | (origNoDelWord & mNoDel);
        if (restoredStatic && spawnCdo && IsObj(spawnCdo))
            *(volatile uint32_t*)(spawnCdo + oStatic) = (*(volatile uint32_t*)(spawnCdo + oStatic) & ~mStatic) | (origStaticWord & mStatic);

        if (spawned && IsObj(spawned)) {
            auto clearBit = [](uintptr_t obj, int off, uint32_t mask) {
                if (off >= 0 && mask) {
                    uint32_t v = 0;
                    if (Rd(obj + off, &v, 4) && (v & mask)) *(volatile uint32_t*)(obj + off) = v & ~mask;
                }
            };
            clearBit(spawned, oStatic, mStatic);
            clearBit(spawned, oNoDel, mNoDel);
            clearBit(spawned, oHidden, mHidden);
            clearBit(spawned, oColAct, mColAct);
            clearBit(spawned, oBlkAct, mBlkAct);
            clearBit(spawned, oColWld, mColWld);
            if (oPhys >= 0) *(volatile uint8_t*)(spawned + oPhys) = 0;
            if (oScale >= 0) *(volatile float*)(spawned + oScale) = 1.0f;
            if (oScale3D >= 0) memcpy((void*)(spawned + oScale3D), sc3, 12);

            uintptr_t smc = (oSmc >= 0) ? U32(spawned + oSmc) : 0;
            if ((!smc || !IsObj(smc)) && oComps >= 0) {
                uint32_t ar[2] = {};
                if (Rd(spawned + oComps, ar, 8) && ar[0] >= 0x10000 && ar[1] > 0 && ar[1] <= 32) {
                    for (uint32_t i = 0; i < ar[1]; ++i) {
                        uintptr_t c = U32(ar[0] + i * 4);
                        if (c && IsObj(c) && (!clsSmc || IsA(c, clsSmc))) { smc = c; break; }
                    }
                }
            }
            if (smc && IsObj(smc)) {
                if (fnSetStaticMesh && IsObj(fnSetStaticMesh) && szSetMesh <= 32) {
                    alignas(16) uint8_t pbuf[32] = {};
                    uint32_t m32 = (uint32_t)useMesh;
                    memcpy(pbuf + oSetMeshParam, &m32, 4);
                    EngineProcessEvent(smc, fnSetStaticMesh, pbuf);
                }
                *(volatile uint32_t*)(smc + oMeshProp) = (uint32_t)useMesh;
                clearBit(smc, oCompHid, mCompHid);
                if ((U32(smc + 0x38) & 1u) != 0 && U32(smc + 0x30) >= 0x10000u) {
                    *(volatile uint32_t*)(smc + 0x38) |= 0x04u;
                    if (oNeedRe >= 0 && mNeedRe) {
                        uint32_t v = 0;
                        if (Rd(smc + oNeedRe, &v, 4)) *(volatile uint32_t*)(smc + oNeedRe) = v | mNeedRe;
                    }
                }
            }
            (void)exactMatch; (void)boundsRad;
            return spawned;
        }
    }
    return 0;
}

typedef int(__thiscall* FindSpotFn)(void* world, const float extent[3], float inOutLoc[3],
                                     int bCheckComplex, int bAssumeFit, int bIgnoreActors);

static bool SehCallFindSpot(uintptr_t worldPtr, uintptr_t fnAddr, const float extent[3], float inOutLoc[3])
{
    __try {
        return ((FindSpotFn)fnAddr)((void*)worldPtr, extent, inOutLoc, 0, 0, 0) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool EngineFindOpenSpot(const float extent[3], float inOutLoc[3])
{
    if (!extent || !inOutLoc || !g_imgLo || g_imgHi <= g_imgLo) return false;
    uintptr_t worldPtr = 0;
    if (!Rd(g_imgLo + 0x15FDBD0u, &worldPtr, sizeof(worldPtr)) || worldPtr < 0x10000u) return false;
    uintptr_t fnAddr = g_imgLo + 0x1BCE10u;
    if (fnAddr < g_imgLo || fnAddr >= g_imgHi) return false;
    return SehCallFindSpot(worldPtr, fnAddr, extent, inOutLoc);
}

uintptr_t EngineFindParticleSystem(const char* nameSubstr)
{
    if (!nameSubstr || !*nameSubstr || !ObjCount()) return 0;
    static uintptr_t s_psCls = 0;
    if (!s_psCls || !IsObj(s_psCls)) s_psCls = FindObject("Engine.ParticleSystem");
    if (!s_psCls) return 0;

    auto containsCI = [](const char* h, const char* n) -> bool {
        size_t nl = strlen(n);
        if (!nl) return false;
        for (const char* p = h; *p; ++p) {
            size_t k = 0;
            while (k < nl && p[k] && tolower((unsigned char)p[k]) == tolower((unsigned char)n[k])) ++k;
            if (k == nl) return true;
        }
        return false;
    };

    uintptr_t partial = 0;
    const uint32_t total = ObjCount();
    static constexpr uint32_t kRun = 4096;
    std::vector<uintptr_t> objs(kRun);
    std::vector<uint16_t> cids(kRun);
    for (uint32_t first = 0, n = 0; first < total && (n = ObjRun(first, kRun, objs.data(), cids.data())) > 0; first += n) {
        for (uint32_t i = 0; i < n; ++i) {
            uintptr_t o = objs[i];
            if (!o || !IsObj(o) || ObjClass(o) != s_psCls) continue;
            char nm[128] = "";
            if (!ObjName(o, nm, sizeof nm)) continue;
            if (_stricmp(nm, nameSubstr) == 0) return o;
            if (!partial && containsCI(nm, nameSubstr)) partial = o;
        }
    }
    return partial;
}

uintptr_t EngineSpawnNativeEmitter(uintptr_t refActor, uintptr_t particleSystem, const float pos[3],
                                   const int rot[3], bool loopPersistent, uintptr_t& outPsc)
{
    outPsc = 0;
    if (!refActor || !IsObj(refActor) || !particleSystem || !IsObj(particleSystem) || !pos || !rot ||
        !ObjCount() || EngineInServerTravel() || !g_imgLo) return 0;

    static uintptr_t s_emCls = 0, s_fnSetTmpl = 0, s_fnAct = 0;
    static int oPsc = -2, oDestFin = -2, oTmpl = -2, oLoc = -2, oRot = -2;
    static uint32_t mDestFin = 0;
    if (!s_emCls || !IsObj(s_emCls)) {
        uintptr_t clsCls = FindObject("Class");
        s_emCls = FindObject("Engine.EmitterSpawnable", clsCls);
        if (!s_emCls) s_emCls = FindObject("Engine.EmitterSpawnable");
        if (!s_emCls) s_emCls = FindObject("Engine.Emitter", clsCls);
        if (!s_emCls) s_emCls = FindObject("Engine.Emitter");
    }
    if (!s_emCls) return 0;

    if (oPsc == -2) {
        oPsc = PropOffset("Engine.Emitter.ParticleSystemComponent");
        oDestFin = PropOffset("Engine.Emitter.bDestroyOnSystemFinish", &mDestFin);
        oTmpl = PropOffset("Engine.ParticleSystemComponent.Template");
        oLoc = PropOffset("Engine.Actor.Location");
        oRot = PropOffset("Engine.Actor.Rotation");
    }
    if (!s_fnSetTmpl || !IsObj(s_fnSetTmpl)) {
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        s_fnSetTmpl = FindObject("Engine.ParticleSystemComponent.SetTemplate", fnCls);
        if (!s_fnSetTmpl) s_fnSetTmpl = FindObject("Engine.ParticleSystemComponent.SetTemplate");
        s_fnAct = FindObject("Engine.ParticleSystemComponent.ActivateSystem", fnCls);
        if (!s_fnAct) s_fnAct = FindObject("Engine.ParticleSystemComponent.ActivateSystem");
    }

    uintptr_t fnSpawnAddr = g_imgLo + 0x14A8F0u; // AActor::Spawn
    if (fnSpawnAddr < g_imgLo || fnSpawnAddr >= g_imgHi) return 0;

    uintptr_t spawned = 0;
    uint32_t emptyTag[2] = { 0, 0 };
    uint32_t emptyArr[3] = { 0, 0, 0 };
    __try {
        typedef uintptr_t(__thiscall* ActorSpawnFn)(void* contextActor, uintptr_t spawnClass, uintptr_t spawnOwner,
                                                    const uint32_t* spawnTag, const float* spawnLoc, const int* spawnRot,
                                                    uintptr_t actorTemplate, uint32_t bNoCollisionFail, const void* extraEmptyArr);
        spawned = ((ActorSpawnFn)fnSpawnAddr)((void*)refActor, s_emCls, 0, emptyTag, pos, rot, 0, 1u, emptyArr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        spawned = 0;
    }
    if (!spawned || !IsObj(spawned)) return 0;

    if (oDestFin >= 0 && mDestFin) {
        uint32_t v = 0;
        if (Rd(spawned + oDestFin, &v, 4)) {
            *(volatile uint32_t*)(spawned + oDestFin) = loopPersistent ? (v & ~mDestFin) : (v | mDestFin);
        }
    }
    if (oLoc >= 0) memcpy((void*)(spawned + oLoc), pos, 12);
    if (oRot >= 0) memcpy((void*)(spawned + oRot), rot, 12);

    uintptr_t psc = (oPsc >= 0) ? U32(spawned + oPsc) : 0;
    if (psc && IsObj(psc)) {
        outPsc = psc;
        if (s_fnSetTmpl) {
            alignas(16) uint8_t buf[32] = {};
            memcpy(buf, &particleSystem, sizeof(uintptr_t));
            EngineProcessEvent(psc, s_fnSetTmpl, buf);
        } else if (oTmpl >= 0) {
            *(volatile uint32_t*)(psc + oTmpl) = (uint32_t)particleSystem;
        }
        if (s_fnAct) {
            alignas(16) uint8_t buf[16] = {};
            EngineProcessEvent(psc, s_fnAct, buf);
        }
    }
    char tnm[96] = "";
    ObjName(particleSystem, tnm, sizeof tnm);
    Log("engine: spawned native UE3 emitter %08X (psc=%08X tmpl=%s loop=%d) at %.0f %.0f %.0f",
        (unsigned)spawned, (unsigned)outPsc, tnm, loopPersistent ? 1 : 0, pos[0], pos[1], pos[2]);
    return spawned;
}

void EngineUpdateNativeEmitter(uintptr_t emitterAct, uintptr_t psc, const float pos[3], const int rot[3],
                               bool active, bool& wasActive, bool& reattached)
{
    if (!emitterAct || !IsObj(emitterAct) || !psc || !IsObj(psc) || !pos || !rot || EngineInServerTravel()) return;
    static int oLoc = -2, oRot = -2, oAbsT = -2, oAbsR = -2, oAbsS = -2, oTrans = -2, oPRot = -2, oSc = -2, oL2W = -2, oReatt = -2;
    static uint32_t mAbsT = 0, mAbsR = 0, mAbsS = 0, mReatt = 0;
    static uintptr_t s_fnAct = 0, s_fnDeact = 0;
    if (oLoc == -2) {
        oLoc = PropOffset("Engine.Actor.Location");
        oRot = PropOffset("Engine.Actor.Rotation");
        oAbsT = PropOffset("Engine.PrimitiveComponent.AbsoluteTranslation", &mAbsT);
        oAbsR = PropOffset("Engine.PrimitiveComponent.AbsoluteRotation", &mAbsR);
        oAbsS = PropOffset("Engine.PrimitiveComponent.AbsoluteScale", &mAbsS);
        oTrans = PropOffset("Engine.PrimitiveComponent.Translation");
        oPRot = PropOffset("Engine.PrimitiveComponent.Rotation");
        oSc = PropOffset("Engine.PrimitiveComponent.Scale");
        oL2W = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
        oReatt = PropOffset("Engine.ActorComponent.bNeedsReattach", &mReatt);
    }
    if (!s_fnAct || !IsObj(s_fnAct) || !s_fnDeact || !IsObj(s_fnDeact)) {
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        s_fnAct = FindObject("Engine.ParticleSystemComponent.ActivateSystem", fnCls);
        if (!s_fnAct) s_fnAct = FindObject("Engine.ParticleSystemComponent.ActivateSystem");
        s_fnDeact = FindObject("Engine.ParticleSystemComponent.DeactivateSystem", fnCls);
        if (!s_fnDeact) s_fnDeact = FindObject("Engine.ParticleSystemComponent.DeactivateSystem");
    }

    if (active) {
        if (oLoc >= 0) memcpy((void*)(emitterAct + oLoc), pos, 12);
        if (oRot >= 0) memcpy((void*)(emitterAct + oRot), rot, 12);
        if (oAbsT >= 0 && mAbsT) *(volatile uint32_t*)(psc + oAbsT) = U32(psc + oAbsT) | mAbsT;
        if (oAbsR >= 0 && mAbsR) *(volatile uint32_t*)(psc + oAbsR) = U32(psc + oAbsR) | mAbsR;
        if (oAbsS >= 0 && mAbsS) *(volatile uint32_t*)(psc + oAbsS) = U32(psc + oAbsS) | mAbsS;
        if (oTrans >= 0) memcpy((void*)(psc + oTrans), pos, 12);
        if (oPRot >= 0) memcpy((void*)(psc + oPRot), rot, 12);
        if (oSc >= 0) *(volatile float*)(psc + oSc) = 1.0f;
        if (oL2W >= 0) {
            const float kRad = 6.283185307f / 65536.0f;
            const float sp = sinf((float)rot[0] * kRad), cp = cosf((float)rot[0] * kRad);
            const float sy = sinf((float)rot[1] * kRad), cy = cosf((float)rot[1] * kRad);
            float l2w[16] = {
                cp * cy,  cp * sy,  sp,     0.0f,
                -sy,      cy,       0.0f,   0.0f,
                -sp * cy, -sp * sy, cp,     0.0f,
                pos[0],   pos[1],   pos[2], 1.0f
            };
            memcpy((void*)(psc + oL2W), l2w, sizeof l2w);
        }
        if (!reattached && oReatt >= 0 && mReatt && (U32(psc + 0x38) & 1u) != 0 && U32(psc + 0x30) >= 0x10000u) {
            *(volatile uint32_t*)(psc + oReatt) = U32(psc + oReatt) | mReatt;
            reattached = true;
        }
        if (!wasActive) {
            wasActive = true;
            if (s_fnAct) {
                alignas(16) uint8_t buf[16] = {};
                EngineProcessEvent(psc, s_fnAct, buf);
            }
        }
    } else if (wasActive) {
        wasActive = false;
        if (s_fnDeact) {
            alignas(16) uint8_t buf[16] = {};
            EngineProcessEvent(psc, s_fnDeact, buf);
        }
    }
}

void EngineDestroyNativeEmitter(uintptr_t& emitterAct, uintptr_t& psc)
{
    if (psc && IsObj(psc) && !EngineInServerTravel()) {
        static uintptr_t s_fnDeact = 0;
        if (!s_fnDeact || !IsObj(s_fnDeact)) {
            uintptr_t fnCls = FindObject("Function", FindObject("Class"));
            s_fnDeact = FindObject("Engine.ParticleSystemComponent.DeactivateSystem", fnCls);
            if (!s_fnDeact) s_fnDeact = FindObject("Engine.ParticleSystemComponent.DeactivateSystem");
        }
        if (s_fnDeact) {
            alignas(16) uint8_t buf[16] = {};
            EngineProcessEvent(psc, s_fnDeact, buf);
        }
    }
    if (emitterAct && IsObj(emitterAct) && !EngineInServerTravel()) {
        EngineDestroyActor(emitterAct);
    }
    emitterAct = 0;
    psc = 0;
}

bool EngineInjectStreamingLevel(uintptr_t worldInfo, const wchar_t* levelPkgName)
{
    if (!worldInfo || !IsObj(worldInfo) || !levelPkgName || !levelPkgName[0] || !g_imgLo) return false;
    static int oStreamLevels = -2, oPkgName = -1, oTargetState = -1, oShouldLoad = -1, oShouldVis = -1;
    static uint32_t mShouldLoad = 0, mShouldVis = 0;
    if (oStreamLevels == -2) {
        oStreamLevels = PropOffset("Engine.WorldInfo.StreamingLevels");
        oPkgName = PropOffset("Engine.LevelStreaming.PackageName");
        oTargetState = PropOffset("Engine.LevelStreaming.LevelTargetState");
        oShouldLoad = PropOffset("Engine.LevelStreaming.bShouldBeLoaded", &mShouldLoad);
        oShouldVis = PropOffset("Engine.LevelStreaming.bShouldBeVisible", &mShouldVis);
    }
    if (oStreamLevels <= 0 || oPkgName <= 0) return false;

    const uintptr_t base = g_imgLo;
    const uintptr_t fnConstructAddr = base + 0x359D80u;
    const uintptr_t fnFNameAddr = base + 0x8C13E0u;
    const uintptr_t fnLoadPkgAddr = base + 0x702A50u;
    const uintptr_t gErrorPtr = base + 0x15117A0u;
    const uintptr_t gMallocPtr = base + 0x15117B8u;

    // Preload the map package on cold boot so `streamlevel in <pkg>` binds immediately without timing out.
    if (!FindObject("UI_CustomCharacter_m.TheWorld.PersistentLevel")) {
        typedef uintptr_t(__cdecl* LoadPackageFn)(uintptr_t inOuter, const wchar_t* filename, uint32_t loadFlags);
        uintptr_t pkg = 0;
        __try {
            pkg = ((LoadPackageFn)fnLoadPkgAddr)(0, levelPkgName, 0);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            pkg = 0;
        }
        Log("engine: preloaded %ls package -> %08X", levelPkgName, (unsigned)pkg);
    }

    uintptr_t gError = U32(gErrorPtr);
    uintptr_t gMalloc = U32(gMallocPtr);
    if (!gError || !gMalloc) return false;

    uintptr_t lsCls = FindObject("Engine.LevelStreamingKismet");
    uintptr_t fnCtorAddr = base + 0x1DBC30u;
    if (!lsCls || !IsObj(lsCls)) {
        lsCls = FindObject("Engine.LevelStreamingAlwaysLoaded");
        fnCtorAddr = base + 0x189060u;
    }
    if (!lsCls || !IsObj(lsCls)) return false;

    const uint8_t kCtorSig[9] = { 0x56, 0x8B, 0x74, 0x24, 0x08, 0x85, 0xF6, 0x74, 0x0D };
    uint8_t ctorBytes[9] = {};
    if (!Rd(fnCtorAddr, ctorBytes, sizeof ctorBytes) || memcmp(ctorBytes, kCtorSig, sizeof kCtorSig) != 0) {
        Log("engine: EngineInjectStreamingLevel ctor sig mismatch at %08X", (unsigned)fnCtorAddr);
        return false;
    }

    typedef void(__thiscall* FNameCtorFn)(uint32_t* outFName, const wchar_t* name, int findType, int bSplit);
    typedef uintptr_t(__cdecl* StaticAllocateObjectFn)(
        uintptr_t inClass, uintptr_t inOuter, uint32_t inName,
        uint32_t flagsLo, uint32_t flagsHi, uintptr_t inTemplate,
        uintptr_t inError, uintptr_t subobjRoot, uintptr_t instGraph, int assumeArch);
    typedef void(__cdecl* InternalCtorFn)(void* obj);
    typedef void* (__thiscall* FMallocReallocFn)(void* thisPtr, void* orig, uint32_t bytes, uint32_t align);

    uint32_t pkgFName = 0;
    __try {
        ((FNameCtorFn)fnFNameAddr)(&pkgFName, levelPkgName, 1, 1);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (!pkgFName) return false;

    uintptr_t data = U32(worldInfo + oStreamLevels);
    uint32_t num = U32(worldInfo + oStreamLevels + 4);
    uint32_t max = U32(worldInfo + oStreamLevels + 8);
    if (num > max || max > 256) return false;

    for (uint32_t i = 0; data && i < num; ++i) {
        uintptr_t ex = U32(data + i * 4);
        if (ex && IsObj(ex) && U32(ex + oPkgName) == pkgFName) {
            __try {
                if (oTargetState > 0) *(uint8_t*)(ex + oTargetState) = 2;
                if (oShouldLoad > 0 && mShouldLoad) *(uint32_t*)(ex + oShouldLoad) |= mShouldLoad;
                if (oShouldVis > 0 && mShouldVis) *(uint32_t*)(ex + oShouldVis) |= mShouldVis;
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
            return true;
        }
    }

    uintptr_t ls = 0;
    __try {
        ls = ((StaticAllocateObjectFn)fnConstructAddr)(lsCls, worldInfo, 0, 0, 0, 0, gError, 0, 0, 0);
        if (ls) ((InternalCtorFn)fnCtorAddr)((void*)ls);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (!ls || !IsObj(ls)) return false;

    __try {
        *(uint32_t*)(ls + oPkgName) = pkgFName;
        if (oTargetState > 0) *(uint8_t*)(ls + oTargetState) = 2;
        if (oShouldLoad > 0 && mShouldLoad) *(uint32_t*)(ls + oShouldLoad) |= mShouldLoad;
        if (oShouldVis > 0 && mShouldVis) *(uint32_t*)(ls + oShouldVis) |= mShouldVis;
        if (num >= max) {
            uint32_t newMax = max ? (max * 2u) : 4u;
            uintptr_t vtbl = U32(gMalloc);
            if (!vtbl) return false;
            FMallocReallocFn fnRealloc = (FMallocReallocFn)U32(vtbl + 0x0Cu);
            if (!fnRealloc) return false;
            void* newData = fnRealloc((void*)gMalloc, (void*)data, newMax * 4u, 8u);
            if (!newData) return false;
            data = (uintptr_t)newData;
            max = newMax;
            *(uint32_t*)(worldInfo + oStreamLevels) = (uint32_t)data;
            *(uint32_t*)(worldInfo + oStreamLevels + 8) = max;
        }
        ((uint32_t*)data)[num] = (uint32_t)ls;
        *(uint32_t*)(worldInfo + oStreamLevels + 4) = num + 1u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

    Log("engine: injected LevelStreaming %08X for %ls into WorldInfo %08X (num=%u, fname=%08X)",
        (unsigned)ls, levelPkgName, (unsigned)worldInfo, num + 1u, pkgFName);
    return true;
}

// UE3 post-process hooks: strip Depth-of-Field (near & far blur) on FDOFAndBloomPostProcessSceneProxy (also base of all
// FUberPostProcessSceneProxy variants) while leaving Bloom, Color Grading and Tonemapping intact, and block
// UMotionBlurEffect across all PostProcessChains / volumes / cutscenes when disabled in VR.
typedef void* (__fastcall* DOFAndBloomProxyCtorFn)(void* self, void* edx, const void* inEffect, const void* worldSettings);
typedef int   (__fastcall* MotionBlurIsShownFn)(void* self, void* edx, const void* view);
typedef void* (__fastcall* MotionBlurCreateProxyFn)(void* self, void* edx, const void* worldSettings, const void* arg2);

static DOFAndBloomProxyCtorFn  g_origDOFAndBloomProxyCtor = nullptr;
static MotionBlurIsShownFn     g_origMotionBlurIsShown = nullptr;
static MotionBlurCreateProxyFn g_origMotionBlurCreateProxy = nullptr;

static volatile long g_ppDofProxyCalls = 0;
static volatile long g_ppDofZeroed = 0;
static volatile long g_ppMbBlocked = 0;
static volatile long g_ppMbProxyBlocked = 0;

static void* __fastcall HookDOFAndBloomProxyCtor(void* self, void* edx, const void* inEffect, const void* worldSettings)
{
    void* proxy = g_origDOFAndBloomProxyCtor(self, edx, inEffect, worldSettings);
    if (proxy) {
        InterlockedIncrement(&g_ppDofProxyCalls);
        if (g_cfg.vrEnabled && !g_cfg.depthOfField) {
            volatile float* pNear = (volatile float*)((uint8_t*)proxy + 0x14);
            volatile float* pFar  = (volatile float*)((uint8_t*)proxy + 0x18);
            const float nearVal = *pNear;
            const float farVal  = *pFar;
            if (!isfinite(nearVal) || !isfinite(farVal) || nearVal != 0.0f || farVal != 0.0f) {
                *pNear = 0.0f;
                *pFar  = 0.0f;
                long n = InterlockedIncrement(&g_ppDofZeroed);
                if (n <= 5) {
                    Log("engine: DOF blur stripped on proxy #%ld (near %.2f -> 0.00, far %.2f -> 0.00)",
                        n, isfinite(nearVal) ? nearVal : -1.0f, isfinite(farVal) ? farVal : -1.0f);
                }
            }
        }
    }
    return proxy;
}

static int __fastcall HookMotionBlurIsShown(void* self, void* edx, const void* view)
{
    if (g_cfg.vrEnabled && !g_cfg.motionBlur) {
        if (InterlockedIncrement(&g_ppMbBlocked) == 1)
            Log("engine: MotionBlurEffect::IsShown blocked (MotionBlur=0)");
        return 0;
    }
    return g_origMotionBlurIsShown(self, edx, view);
}

static void* __fastcall HookMotionBlurCreateProxy(void* self, void* edx, const void* worldSettings, const void* arg2)
{
    if (g_cfg.vrEnabled && !g_cfg.motionBlur) {
        if (InterlockedIncrement(&g_ppMbProxyBlocked) == 1)
            Log("engine: MotionBlurEffect::CreateSceneProxy blocked (MotionBlur=0)");
        return nullptr;
    }
    return g_origMotionBlurCreateProxy(self, edx, worldSettings, arg2);
}

void EnginePostProcessStats(long& dofProxyCalls, long& dofZeroed, long& mbBlocked, long& mbProxyBlocked)
{
    dofProxyCalls  = InterlockedCompareExchange(&g_ppDofProxyCalls, 0, 0);
    dofZeroed      = InterlockedCompareExchange(&g_ppDofZeroed, 0, 0);
    mbBlocked      = InterlockedCompareExchange(&g_ppMbBlocked, 0, 0);
    mbProxyBlocked = InterlockedCompareExchange(&g_ppMbProxyBlocked, 0, 0);
}

void EngineInstallPostProcessHooks()
{
    static bool s_done = false;
    if (s_done) return;
    uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
    if (!base) return;
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != 1347326875u) return;
    s_done = true;

    constexpr uint32_t kRvaDofAndBloomCtor   = 0x88B2C0u;
    constexpr uint32_t kRvaDofAndBloomSeh    = 0xD848E8u;
    constexpr uint32_t kRvaMbIsShown         = 0x75BDC0u;
    constexpr uint32_t kRvaMbCreateProxy     = 0x7FDB50u;
    constexpr uint32_t kRvaMbCreateProxySeh  = 0xD6746Bu;

    static const uint8_t kSigMbIsShown[14] = {
        0x56, 0x57, 0x8B, 0x7C, 0x24, 0x0C, 0x8B, 0x47, 0x10, 0x8B, 0x40, 0x14, 0x8B, 0xF1
    };

    bool okDof = false, okMbShown = false, okMbProxy = false;

    uint8_t gotDof[9] = {};
    if (Rd((uintptr_t)(base + kRvaDofAndBloomCtor), gotDof, sizeof gotDof) &&
        gotDof[0] == 0x6A && gotDof[1] == 0xFF && gotDof[2] == 0x68 && gotDof[7] == 0x64 && gotDof[8] == 0xA1) {
        uint32_t seh = 0;
        memcpy(&seh, gotDof + 3, 4);
        if (seh == (uint32_t)(uintptr_t)(base + kRvaDofAndBloomSeh)) {
            MH_STATUS s = MH_CreateHook(base + kRvaDofAndBloomCtor, (void*)HookDOFAndBloomProxyCtor, (void**)&g_origDOFAndBloomProxyCtor);
            if (s == MH_OK) s = MH_EnableHook(base + kRvaDofAndBloomCtor);
            okDof = (s == MH_OK);
        }
    }

    uint8_t gotMbShown[14] = {};
    if (Rd((uintptr_t)(base + kRvaMbIsShown), gotMbShown, sizeof gotMbShown) &&
        !memcmp(gotMbShown, kSigMbIsShown, sizeof kSigMbIsShown)) {
        MH_STATUS s = MH_CreateHook(base + kRvaMbIsShown, (void*)HookMotionBlurIsShown, (void**)&g_origMotionBlurIsShown);
        if (s == MH_OK) s = MH_EnableHook(base + kRvaMbIsShown);
        okMbShown = (s == MH_OK);
    }

    uint8_t gotMbProxy[9] = {};
    if (Rd((uintptr_t)(base + kRvaMbCreateProxy), gotMbProxy, sizeof gotMbProxy) &&
        gotMbProxy[0] == 0x6A && gotMbProxy[1] == 0xFF && gotMbProxy[2] == 0x68 && gotMbProxy[7] == 0x64 && gotMbProxy[8] == 0xA1) {
        uint32_t seh = 0;
        memcpy(&seh, gotMbProxy + 3, 4);
        if (seh == (uint32_t)(uintptr_t)(base + kRvaMbCreateProxySeh)) {
            MH_STATUS s = MH_CreateHook(base + kRvaMbCreateProxy, (void*)HookMotionBlurCreateProxy, (void**)&g_origMotionBlurCreateProxy);
            if (s == MH_OK) s = MH_EnableHook(base + kRvaMbCreateProxy);
            okMbProxy = (s == MH_OK);
        }
    }

    Log("engine: post-process hooks installed (dofProxy=%d mbShown=%d mbProxy=%d)",
        okDof ? 1 : 0, okMbShown ? 1 : 0, okMbProxy ? 1 : 0);
}
