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

static bool NameStr(uint32_t idx, char* out, int n)
{
    if (!g_names.data || idx >= g_names.num) return false;
    uintptr_t e = U32(g_names.data + idx * 4);
    return e && ReadNameAt(e + g_nameOff, g_nameWide, out, n);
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
// This build packs the UObject header: the low 18 bits of the dword at +0x18 hold the object's own index + 1
// (checked for all ~70k objects at the main menu). Name, Class and Outer are packed too and not decoded yet,
// so the dump lists objects by their C++ class (vtable RVA) for now.
static const int kOffIndex = 0x18;
static const uint32_t kIndexMask = 0x3FFFF;
static TArr g_objs;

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

static void Dump(const char* why)
{
    std::wstring dir = ModDir();
    TArr t;
    if (ReadArr(g_names.addr, t)) g_names = t;   // both tables are reallocated as they grow
    if (ReadArr(g_objs.addr, t)) g_objs = t;
    FILE* f = _wfopen((dir + L"tfocvr_names.txt").c_str(), L"w");
    if (f) {
        char s[256];
        for (uint32_t i = 0; i < g_names.num; i++)
            if (NameStr(i, s, sizeof s)) fprintf(f, "%u %s\n", i, s);
        fclose(f);
    }
    std::map<uint32_t, int> vts;
    uint32_t live = 0, badIndex = 0;
    f = _wfopen((dir + L"tfocvr_objects.txt").c_str(), L"w");
    if (f) {
        fprintf(f, "# index address vtableRVA +04 +08 +0C +10 +14 +18 +1C +20 +24\n");
        for (uint32_t i = 0; i < g_objs.num; i++) {
            uintptr_t o = U32(g_objs.data + i * 4);
            if (!o) continue;
            uint32_t w[10];
            if (!Rd(o, w, sizeof w)) continue;
            live++;
            vts[w[0] - (uint32_t)g_imgLo]++;
            if ((w[6] & kIndexMask) != ((i + 1) & kIndexMask)) badIndex++;
            fprintf(f, "%u %08X %06X", i, (unsigned)o, (unsigned)(w[0] - g_imgLo));
            for (int j = 1; j < 10; j++) fprintf(f, " %08X", w[j]);
            fputc('\n', f);
        }
        fclose(f);
    }
    std::vector<std::pair<int, uint32_t>> top;
    for (auto& v : vts) top.push_back({ v.second, v.first });
    std::sort(top.rbegin(), top.rend());
    std::string s;
    for (size_t i = 0; i < top.size() && i < 8; i++) {
        char b[48];
        sprintf_s(b, "%06X x%d, ", top[i].second, top[i].first);
        s += b;
    }
    Log("engine: dump (%s): %u names, %u live objects of %u (%u with a wrong index), %u vtables; most common: %s",
        why, g_names.num, live, g_objs.num, badIndex, (unsigned)vts.size(), s.c_str());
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
