#include "sdk_mods.h"
#include "common.h"
#include "net.h"
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <mutex>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <unordered_map>

namespace {

std::mutex g_sdkModMu;
std::vector<SdkModInfo> g_mods;
std::string g_activeMapId;
std::string g_activeModeId;
std::string g_activeCharId;
std::shared_ptr<SdkMeshData> g_activeMapMesh;
bool g_sdkInited = false;
DWORD g_lastJumpPadTick = 0;

std::string Trim(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

uint32_t Fnv1aFile(const std::string& path, uint32_t seed = 2166136261u)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) return seed;
    uint32_t h = seed;
    char buf[4096];
    while (f.read(buf, sizeof(buf)) || f.gcount() > 0) {
        std::streamsize n = f.gcount();
        for (std::streamsize i = 0; i < n; ++i) {
            h ^= (uint8_t)buf[i];
            h *= 16777619u;
        }
    }
    return h;
}

bool ParseVec3(const std::string& s, float out[3])
{
    float x = 0, y = 0, z = 0;
    if (sscanf_s(s.c_str(), "%f %f %f", &x, &y, &z) == 3 ||
        sscanf_s(s.c_str(), "%f,%f,%f", &x, &y, &z) == 3) {
        out[0] = x; out[1] = y; out[2] = z;
        return true;
    }
    return false;
}

bool LoadWavefrontObj(const std::string& path, float scale, SdkMeshData& out)
{
    out.verts.clear();
    out.loaded = false;
    std::ifstream f(path);
    if (!f) return false;

    std::vector<SdkVec3> pos;
    std::vector<SdkVec3> nrm;
    std::vector<std::pair<float, float>> uv;
    out.minB[0] = out.minB[1] = out.minB[2] =  1e9f;
    out.maxB[0] = out.maxB[1] = out.maxB[2] = -1e9f;

    std::string line;
    while (std::getline(f, line)) {
        if (line.size() < 2 || line[0] == '#') continue;
        if (line[0] == 'v' && line[1] == ' ') {
            SdkVec3 p = {};
            if (sscanf_s(line.c_str() + 2, "%f %f %f", &p.x, &p.y, &p.z) == 3) {
                p.x *= scale; p.y *= scale; p.z *= scale;
                pos.push_back(p);
                if (p.x < out.minB[0]) out.minB[0] = p.x;
                if (p.y < out.minB[1]) out.minB[1] = p.y;
                if (p.z < out.minB[2]) out.minB[2] = p.z;
                if (p.x > out.maxB[0]) out.maxB[0] = p.x;
                if (p.y > out.maxB[1]) out.maxB[1] = p.y;
                if (p.z > out.maxB[2]) out.maxB[2] = p.z;
            }
        } else if (line[0] == 'v' && line[1] == 'n' && line[2] == ' ') {
            SdkVec3 n = {};
            if (sscanf_s(line.c_str() + 3, "%f %f %f", &n.x, &n.y, &n.z) == 3) nrm.push_back(n);
        } else if (line[0] == 'v' && line[1] == 't' && line[2] == ' ') {
            float u = 0, v = 0;
            if (sscanf_s(line.c_str() + 3, "%f %f", &u, &v) == 2) uv.push_back({ u, 1.0f - v });
        } else if (line[0] == 'f' && line[1] == ' ') {
            std::istringstream iss(line.c_str() + 2);
            std::vector<SdkVertex> poly;
            std::string tok;
            while (iss >> tok) {
                int vi = 0, ti = 0, ni = 0;
                if (sscanf_s(tok.c_str(), "%d/%d/%d", &vi, &ti, &ni) == 3) {}
                else if (sscanf_s(tok.c_str(), "%d//%d", &vi, &ni) == 2) { ti = 0; }
                else if (sscanf_s(tok.c_str(), "%d/%d", &vi, &ti) == 2) { ni = 0; }
                else if (sscanf_s(tok.c_str(), "%d", &vi) == 1) { ti = 0; ni = 0; }
                else continue;
                if (vi < 0) vi = (int)pos.size() + 1 + vi;
                if (ti < 0) ti = (int)uv.size() + 1 + ti;
                if (ni < 0) ni = (int)nrm.size() + 1 + ni;
                if (vi < 1 || vi > (int)pos.size()) continue;
                SdkVertex vtx = {};
                vtx.px = pos[vi - 1].x; vtx.py = pos[vi - 1].y; vtx.pz = pos[vi - 1].z;
                if (ni >= 1 && ni <= (int)nrm.size()) {
                    vtx.nx = nrm[ni - 1].x; vtx.ny = nrm[ni - 1].y; vtx.nz = nrm[ni - 1].z;
                } else {
                    vtx.nx = 0; vtx.ny = 0; vtx.nz = 1;
                }
                if (ti >= 1 && ti <= (int)uv.size()) {
                    vtx.u = uv[ti - 1].first; vtx.v = uv[ti - 1].second;
                }
                poly.push_back(vtx);
            }
            for (size_t i = 1; i + 1 < poly.size(); ++i) {
                SdkVertex a = poly[0], b = poly[i], c = poly[i + 1];
                if (nrm.empty()) {
                    float ex1 = b.px - a.px, ey1 = b.py - a.py, ez1 = b.pz - a.pz;
                    float ex2 = c.px - a.px, ey2 = c.py - a.py, ez2 = c.pz - a.pz;
                    float nx = ey1 * ez2 - ez1 * ey2;
                    float ny = ez1 * ex2 - ex1 * ez2;
                    float nz = ex1 * ey2 - ey1 * ex2;
                    float len = sqrtf(nx * nx + ny * ny + nz * nz);
                    if (len > 1e-5f) { nx /= len; ny /= len; nz /= len; } else { nx = 0; ny = 0; nz = 1; }
                    a.nx = b.nx = c.nx = nx;
                    a.ny = b.ny = c.ny = ny;
                    a.nz = b.nz = c.nz = nz;
                }
                out.verts.push_back(a);
                out.verts.push_back(b);
                out.verts.push_back(c);
            }
        }
    }
    out.loaded = !out.verts.empty();
    return out.loaded;
}

bool ParseModIni(const std::string& dir, const std::string& iniPath, SdkModInfo& m)
{
    std::ifstream f(iniPath);
    if (!f) return false;
    m = {};
    m.dir = dir;
    std::string sec;
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>> kv;
    std::string line;
    while (std::getline(f, line)) {
        std::string t = Trim(line);
        if (t.empty() || t[0] == ';' || t[0] == '#') continue;
        if (t.front() == '[' && t.back() == ']') {
            sec = Trim(t.substr(1, t.size() - 2));
            continue;
        }
        size_t eq = t.find('=');
        if (eq == std::string::npos || sec.empty()) continue;
        kv[sec][Trim(t.substr(0, eq))] = Trim(t.substr(eq + 1));
    }
    auto get = [&](const std::string& s, const std::string& k, const std::string& def = "") -> std::string {
        auto it = kv.find(s);
        if (it == kv.end()) return def;
        auto it2 = it->second.find(k);
        return (it2 != it->second.end()) ? it2->second : def;
    };
    auto getF = [&](const std::string& s, const std::string& k, float def) -> float {
        std::string v = get(s, k);
        return v.empty() ? def : (float)atof(v.c_str());
    };

    m.id = get("Mod", "Id");
    if (m.id.empty()) return false;
    m.type = get("Mod", "Type", "mode");
    m.nameEn = get("Mod", "NameEn", m.id);
    m.nameRu = get("Mod", "NameRu", m.nameEn);
    m.author = get("Mod", "Author", "Community");
    m.version = get("Mod", "Version", "1.0");
    m.descEn = get("Mod", "DescriptionEn");
    m.descRu = get("Mod", "DescriptionRu", m.descEn);

    // [Map]
    m.basePkg = get("Map", "BasePkg", "MP_Tempest_BASE_m");
    m.mapMeshFile = get("Map", "Mesh");
    m.mapTexFile = get("Map", "Texture");
    ParseVec3(get("Map", "ArenaOffset", "0 0 0"), m.arenaOffset);
    m.scaleUU = getF("Map", "ScaleUU", 200.0f);
    m.gravityZ = getF("Map", "GravityZ", -2940.0f);
    m.killZ = getF("Map", "KillZ", -4000.0f);

    // [Mode] / [Rules]
    m.modeTag = get("Mode", "Tag");
    m.healthMul = getF("Rules", "HealthMul", 1.0f);
    m.shieldMul = getF("Rules", "ShieldMul", 1.0f);
    m.damageMul = getF("Rules", "DamageMul", 1.0f);
    m.speedMul = getF("Rules", "SpeedMul", 1.0f);
    m.gravityScale = getF("Rules", "GravityScale", 1.0f);
    m.jumpMul = getF("Rules", "JumpMul", 1.0f);
    m.pawnScale = getF("Rules", "PawnScale", 1.0f);
    m.instagib = (atoi(get("Rules", "Instagib", "0").c_str()) != 0);
    m.hudBannerEn = get("Rules", "HudBannerEn");
    m.hudBannerRu = get("Rules", "HudBannerRu", m.hudBannerEn);

    // [Character]
    m.chassis = get("Character", "Chassis");
    m.donorPkg = get("Character", "DonorPkg");
    m.charScale = getF("Character", "Scale", 1.0f);
    m.charHealth = getF("Character", "Health", 0.0f);
    m.charSpeed = getF("Character", "Speed", 0.0f);

    // Indexed sections
    for (int i = 0; i < 32; ++i) {
        char sn[32];
        _snprintf_s(sn, _TRUNCATE, "Spawn.%d", i);
        if (kv.count(sn)) {
            float p[3] = {};
            if (ParseVec3(get(sn, "Pos"), p)) m.spawns.push_back({ p[0], p[1], p[2] });
        }
        _snprintf_s(sn, _TRUNCATE, "BossSpawn.%d", i);
        if (kv.count(sn)) {
            float p[3] = {};
            if (ParseVec3(get(sn, "Pos"), p)) m.bossSpawns.push_back({ p[0], p[1], p[2] });
        }
        _snprintf_s(sn, _TRUNCATE, "Collider.%d", i);
        if (kv.count(sn)) {
            SdkColliderBox b = {};
            if (ParseVec3(get(sn, "Min"), b.minB) && ParseVec3(get(sn, "Max"), b.maxB))
                m.colliders.push_back(b);
        }
        _snprintf_s(sn, _TRUNCATE, "JumpPad.%d", i);
        if (kv.count(sn)) {
            SdkJumpPad jp = {};
            if (ParseVec3(get(sn, "Pos"), jp.pos) && ParseVec3(get(sn, "Vel"), jp.vel)) {
                jp.radius = getF(sn, "Radius", 150.0f);
                m.jumpPads.push_back(jp);
            }
        }
        _snprintf_s(sn, _TRUNCATE, "Pickup.%d", i);
        if (kv.count(sn)) {
            SdkPickup pk = {};
            if (ParseVec3(get(sn, "Pos"), pk.pos)) {
                pk.kind = get(sn, "Kind", "health");
                pk.respawnSec = getF(sn, "RespawnSec", 15.0f);
                m.pickups.push_back(pk);
            }
        }
        _snprintf_s(sn, _TRUNCATE, "Attach.%d", i);
        if (kv.count(sn)) {
            SdkAttachDef a = {};
            a.meshFile = get(sn, "Mesh");
            a.textureFile = get(sn, "Texture");
            a.boneName = get(sn, "Bone", "C_Head_XB");
            ParseVec3(get(sn, "Offset", "0 0 0"), a.offset);
            ParseVec3(get(sn, "Rot", "0 0 0"), a.rotDeg);
            a.scale = getF(sn, "Scale", 1.0f);
            if (!a.meshFile.empty()) m.attachments.push_back(std::move(a));
        }
    }

    uint32_t h = Fnv1aFile(iniPath);
    if (!m.mapMeshFile.empty()) h = Fnv1aFile(dir + "\\" + m.mapMeshFile, h);
    for (const auto& a : m.attachments) h = Fnv1aFile(dir + "\\" + a.meshFile, h);
    m.contentHash = h;
    return true;
}

std::string WideToUtf8(const std::wstring& w)
{
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

SdkModInfo* FindModMutLocked(const std::string& id)
{
    for (auto& m : g_mods) if (!_stricmp(m.id.c_str(), id.c_str())) return &m;
    return nullptr;
}

void PublishLocalSdkPktLocked()
{
    VrNetSdkPkt pkt = {};
    pkt.magic = kVrSdkMagic;
    pkt.version = 1;
    std::string primary = !g_activeMapId.empty() ? g_activeMapId : (!g_activeModeId.empty() ? g_activeModeId : g_activeCharId);
    strncpy_s(pkt.modId, primary.c_str(), _TRUNCATE);
    strncpy_s(pkt.mapMod, g_activeMapId.c_str(), _TRUNCATE);
    strncpy_s(pkt.modeMod, g_activeModeId.c_str(), _TRUNCATE);
    strncpy_s(pkt.charMod, g_activeCharId.c_str(), _TRUNCATE);
    if (SdkModInfo* pm = FindModMutLocked(primary)) pkt.modHash = pm->contentHash;
    if (!g_activeCharId.empty()) pkt.flags |= 2u;
    NetPublishSdkState(pkt);
}

} // namespace

void SdkRefreshMods()
{
    std::wstring modsRootW = ModDir() + L"Mods";
    WIN32_FIND_DATAW fd = {};
    HANDLE hFind = FindFirstFileW((modsRootW + L"\\*").c_str(), &fd);
    std::vector<SdkModInfo> found;
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (fd.cFileName[0] == L'.') continue;
            std::wstring subW = modsRootW + L"\\" + fd.cFileName;
            std::wstring iniW = subW + L"\\mod.ini";
            if (GetFileAttributesW(iniW.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
            SdkModInfo m;
            if (ParseModIni(WideToUtf8(subW), WideToUtf8(iniW), m)) {
                found.push_back(std::move(m));
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
    std::lock_guard<std::mutex> lk(g_sdkModMu);
    g_mods = std::move(found);
    g_sdkInited = true;
    Log("sdk: discovered %u mod(s) in BinariesVR\\Mods", (unsigned)g_mods.size());
    for (const auto& m : g_mods) {
        Log("sdk:   [%s] id=%s v%s hash=%08X (spawns=%u col=%u jp=%u att=%u)",
            m.type.c_str(), m.id.c_str(), m.version.c_str(), (unsigned)m.contentHash,
            (unsigned)m.spawns.size(), (unsigned)m.colliders.size(), (unsigned)m.jumpPads.size(), (unsigned)m.attachments.size());
    }
}

int SdkModCount()
{
    std::lock_guard<std::mutex> lk(g_sdkModMu);
    return (int)g_mods.size();
}

bool SdkModAt(int idx, SdkModInfo& out)
{
    std::lock_guard<std::mutex> lk(g_sdkModMu);
    if (idx < 0 || idx >= (int)g_mods.size()) return false;
    out = g_mods[idx];
    return true;
}

bool SdkFindMod(const std::string& id, SdkModInfo& out)
{
    std::lock_guard<std::mutex> lk(g_sdkModMu);
    const SdkModInfo* m = FindModMutLocked(id);
    if (!m) return false;
    out = *m;
    return true;
}

bool SdkHasMod(const std::string& id, uint32_t expectedHash)
{
    if (id.empty()) return true;
    std::lock_guard<std::mutex> lk(g_sdkModMu);
    SdkModInfo* m = FindModMutLocked(id);
    if (!m) return false;
    return expectedHash == 0 || m->contentHash == expectedHash;
}

static void UpdateSdkModFlagsLocked();

bool SdkActivateMod(const std::string& id)
{
    std::unique_lock<std::mutex> lk(g_sdkModMu);
    if (!g_sdkInited) { lk.unlock(); SdkRefreshMods(); lk.lock(); }
    SdkModInfo* m = FindModMutLocked(id);
    if (!m) {
        Log("sdk: activate failed - unknown mod '%s'", id.c_str());
        return false;
    }
    if (m->type == "map") {
        g_activeMapId = m->id;
        auto mapMesh = std::make_shared<SdkMeshData>();
        mapMesh->id = m->id;
        if (!m->mapMeshFile.empty()) {
            std::string objPath = m->dir + "\\" + m->mapMeshFile;
            if (LoadWavefrontObj(objPath, m->scaleUU, *mapMesh)) {
                if (!m->mapTexFile.empty()) mapMesh->texturePath = m->dir + "\\" + m->mapTexFile;
                Log("sdk: loaded map mesh '%s' (%u tris)", objPath.c_str(), (unsigned)(mapMesh->verts.size() / 3));
            } else {
                Log("sdk: WARNING failed to load map mesh '%s'", objPath.c_str());
            }
        }
        g_activeMapMesh = std::move(mapMesh);
    } else if (m->type == "mode") {
        g_activeModeId = m->id;
    } else if (m->type == "character") {
        g_activeCharId = m->id;
        for (auto& a : m->attachments) {
            std::string objPath = m->dir + "\\" + a.meshFile;
            auto attMesh = std::make_shared<SdkMeshData>();
            attMesh->id = m->id + ":" + a.meshFile;
            if (LoadWavefrontObj(objPath, 1.0f, *attMesh)) {
                if (!a.textureFile.empty()) attMesh->texturePath = m->dir + "\\" + a.textureFile;
                Log("sdk: loaded attach mesh '%s' (%u tris, bone=%s)",
                    objPath.c_str(), (unsigned)(attMesh->verts.size() / 3), a.boneName.c_str());
            }
            a.mesh = std::move(attMesh);
        }
    }
    UpdateSdkModFlagsLocked();
    Log("sdk: activated %s mod '%s' (hash=%08X)", m->type.c_str(), m->id.c_str(), (unsigned)m->contentHash);
    PublishLocalSdkPktLocked();
    if (NetIsHostingServer()) NetSetLobbySdkMod(m->id, m->contentHash);
    return true;
}

void SdkDeactivateMod(const std::string& type)
{
    std::lock_guard<std::mutex> lk(g_sdkModMu);
    if (type.empty() || type == "map") { g_activeMapId.clear(); g_activeMapMesh.reset(); }
    if (type.empty() || type == "mode") g_activeModeId.clear();
    if (type.empty() || type == "character") g_activeCharId.clear();
    UpdateSdkModFlagsLocked();
    PublishLocalSdkPktLocked();
    if (NetIsHostingServer()) NetSetLobbySdkMod("", 0);
    Log("sdk: deactivated mod(s) (filter='%s')", type.c_str());
}

std::string SdkActiveModId()
{
    std::lock_guard<std::mutex> lk(g_sdkModMu);
    if (!g_activeMapId.empty()) return g_activeMapId;
    if (!g_activeModeId.empty()) return g_activeModeId;
    return g_activeCharId;
}

std::atomic<bool> g_hasActiveRenderMod{ false };
std::atomic<bool> g_hasActiveRuntimeMod{ false };
static void UpdateSdkModFlagsLocked()
{
    g_hasActiveRenderMod.store(!g_activeCharId.empty() || (!g_activeMapId.empty() && g_activeMapMesh && g_activeMapMesh->loaded), std::memory_order_release);
    g_hasActiveRuntimeMod.store(!g_activeModeId.empty() || !g_activeMapId.empty() || !g_activeCharId.empty(), std::memory_order_release);
}

bool SdkHasActiveCharacterMod()
{
    return g_hasActiveRenderMod.load(std::memory_order_acquire);
}

uint32_t SdkActiveModHash()
{
    std::lock_guard<std::mutex> lk(g_sdkModMu);
    std::string id = !g_activeMapId.empty() ? g_activeMapId : (!g_activeModeId.empty() ? g_activeModeId : g_activeCharId);
    SdkModInfo* m = FindModMutLocked(id);
    return m ? m->contentHash : 0;
}

void SdkTick()
{
    if (!g_sdkInited) SdkRefreshMods();

    // Client auto-sync with Host's active SDK mod packet ('TVRS')
    VrNetSdkPkt hostPkt = {};
    if (!NetIsHostingServer() && NetGetLatestHostSdkPkt(hostPkt)) {
        std::string wantMap(hostPkt.mapMod), wantMode(hostPkt.modeMod);
        bool needMap = false, needMode = false;
        {
            std::lock_guard<std::mutex> lk(g_sdkModMu);
            needMap = !wantMap.empty() && wantMap != g_activeMapId;
            needMode = !wantMode.empty() && wantMode != g_activeModeId;
        }
        if (needMap) SdkActivateMod(wantMap);
        if (needMode) SdkActivateMod(wantMode);
    }

    if (!g_hasActiveRuntimeMod.load(std::memory_order_acquire)) return;

    uintptr_t pawn = CameraPlayerPawn();
    if (!pawn || !IsLiveObject(pawn)) return;

    static int oLoc = -2, oVel = -2, oPhys = -2, oGrav = -2, oSpeed = -2, oJump = -2, oScale = -2, oHealth = -2, oHealthMax = -2;
    if (oLoc == -2) {
        oLoc = PropOffset("Engine.Actor.Location");
        oVel = PropOffset("Engine.Actor.Velocity");
        oPhys = PropOffset("Engine.Actor.physics");
        oGrav = PropOffset("TransGame.TnPawnNative.GravityScale");
        oSpeed = PropOffset("Engine.Pawn.GroundSpeed");
        oJump = PropOffset("Engine.Pawn.JumpZ");
        oScale = PropOffset("Engine.Actor.DrawScale");
        oHealth = PropOffset("Engine.Pawn.Health");
        oHealthMax = PropOffset("Engine.Pawn.HealthMax");
    }

    std::lock_guard<std::mutex> lk(g_sdkModMu);

    bool modeOverridesGrav = false;
    bool modeOverridesScale = false;

    // 1. Apply active Mode rules
    if (!g_activeModeId.empty()) {
        if (SdkModInfo* mm = FindModMutLocked(g_activeModeId)) {
            if (oGrav >= 0 && fabsf(mm->gravityScale - 1.0f) > 0.01f) {
                modeOverridesGrav = true;
                float cur = 1.0f;
                if (ReadMem(pawn + oGrav, &cur, 4) && fabsf(cur - mm->gravityScale) > 0.02f) {
                    memcpy((void*)(pawn + oGrav), &mm->gravityScale, 4);
                }
            }
            if (oSpeed >= 0 && fabsf(mm->speedMul - 1.0f) > 0.01f) {
                float target = 550.0f * mm->speedMul;
                float cur = 550.0f;
                if (ReadMem(pawn + oSpeed, &cur, 4) && fabsf(cur - target) > 5.0f) {
                    memcpy((void*)(pawn + oSpeed), &target, 4);
                }
            }
            if (oJump >= 0 && fabsf(mm->jumpMul - 1.0f) > 0.01f) {
                float target = 620.0f * mm->jumpMul;
                float cur = 620.0f;
                if (ReadMem(pawn + oJump, &cur, 4) && fabsf(cur - target) > 5.0f) {
                    memcpy((void*)(pawn + oJump), &target, 4);
                }
            }
            if (oScale >= 0 && fabsf(mm->pawnScale - 1.0f) > 0.02f) {
                modeOverridesScale = true;
                float cur = 1.0f;
                if (ReadMem(pawn + oScale, &cur, 4) && fabsf(cur - mm->pawnScale) > 0.02f) {
                    memcpy((void*)(pawn + oScale), &mm->pawnScale, 4);
                }
            }
        }
    }

    // 1b. Apply active Character Scale if no mode override
    if (!modeOverridesScale && !g_activeCharId.empty() && oScale >= 0) {
        if (SdkModInfo* cm = FindModMutLocked(g_activeCharId)) {
            if (fabsf(cm->charScale - 1.0f) > 0.02f) {
                float cur = 1.0f;
                if (ReadMem(pawn + oScale, &cur, 4) && fabsf(cur - cm->charScale) > 0.02f) {
                    memcpy((void*)(pawn + oScale), &cm->charScale, 4);
                }
            }
        }
    }

    // 2. Active Map collision (walkable Blender platforms), GravityZ, JumpPads, Pickups, and KillZ
    if (!g_activeMapId.empty() && oLoc >= 0 && oVel >= 0) {
        if (SdkModInfo* mapMod = FindModMutLocked(g_activeMapId)) {
            if (!modeOverridesGrav && oGrav >= 0 && fabsf(mapMod->gravityZ - (-2940.0f)) > 10.0f) {
                float targetGrav = mapMod->gravityZ / -2940.0f;
                if (targetGrav > 0.05f && targetGrav < 5.0f) {
                    float cur = 1.0f;
                    if (ReadMem(pawn + oGrav, &cur, 4) && fabsf(cur - targetGrav) > 0.02f) {
                        memcpy((void*)(pawn + oGrav), &targetGrav, 4);
                    }
                }
            }
            float pos[3] = {}, vel[3] = {};
            if (ReadMem(pawn + oLoc, pos, 12) && ReadMem(pawn + oVel, vel, 12)) {
                const float ox = mapMod->arenaOffset[0], oy = mapMod->arenaOffset[1], oz = mapMod->arenaOffset[2];
                const float halfH = 120.0f, rad = 55.0f;

                // Floor/box support collision
                for (const auto& c : mapMod->colliders) {
                    float minX = ox + c.minB[0] - rad, maxX = ox + c.maxB[0] + rad;
                    float minY = oy + c.minB[1] - rad, maxY = oy + c.maxB[1] + rad;
                    float topZ = oz + c.maxB[2] + halfH;
                    float botZ = oz + c.minB[2] - halfH;
                    if (pos[0] >= minX && pos[0] <= maxX && pos[1] >= minY && pos[1] <= maxY) {
                        if (pos[2] <= topZ + 18.0f && pos[2] >= topZ - 90.0f && vel[2] <= 20.0f) {
                            pos[2] = topZ;
                            vel[2] = 0.0f;
                            memcpy((void*)(pawn + oLoc), pos, 12);
                            memcpy((void*)(pawn + oVel), vel, 12);
                            if (oPhys >= 0) { uint8_t ph = 1; memcpy((void*)(pawn + oPhys), &ph, 1); }
                        } else if (pos[2] < topZ - 90.0f && pos[2] > botZ) {
                            // Push horizontally out of solid pillar/wall
                            float dxL = fabsf(pos[0] - minX), dxR = fabsf(maxX - pos[0]);
                            float dyB = fabsf(pos[1] - minY), dyT = fabsf(maxY - pos[1]);
                            float mn = std::min(std::min(dxL, dxR), std::min(dyB, dyT));
                            if (mn == dxL) pos[0] = minX;
                            else if (mn == dxR) pos[0] = maxX;
                            else if (mn == dyB) pos[1] = minY;
                            else pos[1] = maxY;
                            memcpy((void*)(pawn + oLoc), pos, 12);
                        }
                    }
                }

                // JumpPads
                DWORD now = GetTickCount();
                if (now - g_lastJumpPadTick > 600u) {
                    for (const auto& jp : mapMod->jumpPads) {
                        float dx = pos[0] - (ox + jp.pos[0]);
                        float dy = pos[1] - (oy + jp.pos[1]);
                        float dz = pos[2] - (oz + jp.pos[2] + halfH);
                        if (dx * dx + dy * dy <= jp.radius * jp.radius && fabsf(dz) < 160.0f) {
                            memcpy((void*)(pawn + oVel), jp.vel, 12);
                            if (oPhys >= 0) { uint8_t ph = 2; memcpy((void*)(pawn + oPhys), &ph, 1); }
                            g_lastJumpPadTick = now;
                            Log("sdk: JumpPad launched pawn (vel=%.0f,%.0f,%.0f)", jp.vel[0], jp.vel[1], jp.vel[2]);
                            break;
                        }
                    }
                }

                // Pickups (health / overshield / ammo)
                for (auto& pk : mapMod->pickups) {
                    if (now < pk.nextAvailTick) continue;
                    float dx = pos[0] - (ox + pk.pos[0]);
                    float dy = pos[1] - (oy + pk.pos[1]);
                    float dz = pos[2] - (oz + pk.pos[2] + halfH * 0.5f);
                    if (dx * dx + dy * dy <= 110.0f * 110.0f && fabsf(dz) < 160.0f) {
                        pk.nextAvailTick = now + (DWORD)(pk.respawnSec > 1.0f ? pk.respawnSec * 1000.0f : 15000.0f);
                        if ((pk.kind == "health" || pk.kind == "overshield") && oHealth >= 0) {
                            int hp = 0, hpMax = 0;
                            if (ReadMem(pawn + oHealth, &hp, 4) && hp > 0) {
                                if (oHealthMax >= 0) ReadMem(pawn + oHealthMax, &hpMax, 4);
                                int target = (hpMax > hp) ? hpMax : (hp + 250);
                                memcpy((void*)(pawn + oHealth), &target, 4);
                            }
                        }
                        Log("sdk: collected %s pickup (respawn=%.0fs)", pk.kind.c_str(), pk.respawnSec);
                    }
                }

                // KillZ respawn back to Spawn.0
                if (pos[2] < oz + mapMod->killZ && !mapMod->spawns.empty()) {
                    float dst[3] = { ox + mapMod->spawns[0].x, oy + mapMod->spawns[0].y, oz + mapMod->spawns[0].z + halfH };
                    float zv[3] = { 0, 0, 0 };
                    memcpy((void*)(pawn + oLoc), dst, 12);
                    memcpy((void*)(pawn + oVel), zv, 12);
                }
            }
        }
    }
}

void SdkCollectRenderInstances(std::vector<SdkRenderInstance>& out)
{
    out.clear();
    std::lock_guard<std::mutex> lk(g_sdkModMu);

    // 1. Custom Map .obj geometry
    if (!g_activeMapId.empty() && g_activeMapMesh && g_activeMapMesh->loaded) {
        if (SdkModInfo* mapMod = FindModMutLocked(g_activeMapId)) {
            SdkRenderInstance inst = {};
            inst.mesh = g_activeMapMesh;
            inst.tint = g_activeMapMesh->rgbaColor;
            memset(inst.worldMat, 0, sizeof(inst.worldMat));
            inst.worldMat[0] = 1.0f; inst.worldMat[5] = 1.0f; inst.worldMat[10] = 1.0f; inst.worldMat[15] = 1.0f;
            inst.worldMat[12] = mapMod->arenaOffset[0];
            inst.worldMat[13] = mapMod->arenaOffset[1];
            inst.worldMat[14] = mapMod->arenaOffset[2];
            out.push_back(inst);
        }
    }

    // 2. Custom Character 3D bone attachments on local pawn
    if (!g_activeCharId.empty()) {
        if (SdkModInfo* cm = FindModMutLocked(g_activeCharId)) {
            uintptr_t pawn = CameraPlayerPawn();
            static int oRf = -2, oFm = -2, oMesh = -2;
            if (oRf == -2) {
                oRf = PropOffset("TransGame.TnPawn._RobotForm");
                oFm = PropOffset("TransGame.TnTransformerForm._MeshComponent");
                oMesh = PropOffset("Engine.Pawn.Mesh");
            }
            uintptr_t skelComp = 0;
            if (pawn && IsLiveObject(pawn)) {
                if (oRf >= 0 && oFm >= 0) {
                    uintptr_t rf = 0;
                    if (ReadMem(pawn + oRf, &rf, 4) && rf && IsLiveObject(rf)) ReadMem(rf + oFm, &skelComp, 4);
                }
                if ((!skelComp || !IsLiveObject(skelComp)) && oMesh >= 0) ReadMem(pawn + oMesh, &skelComp, 4);
            }
            if (skelComp && IsLiveObject(skelComp)) {
                float l2w[16] = {};
                if (EngineCompLocalToWorld(skelComp, l2w)) {
                    int bCount = EngineSkelBoneCount(skelComp);
                    for (const auto& a : cm->attachments) {
                        if (!a.mesh || !a.mesh->loaded) continue;
                        int bIdx = -1;
                        for (int bi = 0; bi < bCount; ++bi) {
                            char bn[64] = {};
                            if (EngineSkelBoneFName(skelComp, bi, bn, sizeof(bn)) && !_stricmp(bn, a.boneName.c_str())) {
                                bIdx = bi;
                                break;
                            }
                        }
                        if (bIdx < 0) continue;
                        float bc[3] = {};
                        if (!EngineSkelBoneComp(skelComp, bIdx, bc)) continue;
                        float wp[3] = {
                            bc[0] * l2w[0] + bc[1] * l2w[4] + bc[2] * l2w[8]  + l2w[12] + a.offset[0],
                            bc[0] * l2w[1] + bc[1] * l2w[5] + bc[2] * l2w[9]  + l2w[13] + a.offset[1],
                            bc[0] * l2w[2] + bc[1] * l2w[6] + bc[2] * l2w[10] + l2w[14] + a.offset[2]
                        };
                        SdkRenderInstance inst = {};
                        inst.mesh = a.mesh;
                        inst.tint = a.tint;
                        memset(inst.worldMat, 0, sizeof(inst.worldMat));
                        const float kDeg2Rad = 0.0174532925f;
                        const float rx = a.rotDeg[0] * kDeg2Rad;
                        const float ry = a.rotDeg[1] * kDeg2Rad;
                        const float rz = a.rotDeg[2] * kDeg2Rad;
                        const float cx = cosf(rx), sx = sinf(rx);
                        const float cy = cosf(ry), sy = sinf(ry);
                        const float cz = cosf(rz), sz = sinf(rz);
                        const float sc = a.scale;
                        inst.worldMat[0]  = sc * (cy * cz);
                        inst.worldMat[1]  = sc * (cy * sz);
                        inst.worldMat[2]  = sc * (-sy);
                        inst.worldMat[4]  = sc * (sx * sy * cz - cx * sz);
                        inst.worldMat[5]  = sc * (sx * sy * sz + cx * cz);
                        inst.worldMat[6]  = sc * (sx * cy);
                        inst.worldMat[8]  = sc * (cx * sy * cz + sx * sz);
                        inst.worldMat[9]  = sc * (cx * sy * sz - sx * cz);
                        inst.worldMat[10] = sc * (cx * cy);
                        inst.worldMat[12] = wp[0]; inst.worldMat[13] = wp[1]; inst.worldMat[14] = wp[2];
                        inst.worldMat[15] = 1.0f;
                        out.push_back(inst);
                    }
                }
            }
        }
    }
}

void SdkDebugCommand(const char* sub)
{
    if (!sub) sub = "status";
    while (*sub == ' ') ++sub;
    if (!_stricmp(sub, "refresh")) {
        SdkRefreshMods();
        return;
    }
    if (!_stricmp(sub, "list") || !_stricmp(sub, "status")) {
        std::lock_guard<std::mutex> lk(g_sdkModMu);
        Log("sdk: status mods=%u activeMap='%s' activeMode='%s' activeChar='%s'",
            (unsigned)g_mods.size(), g_activeMapId.c_str(), g_activeModeId.c_str(), g_activeCharId.c_str());
        for (const auto& m : g_mods) {
            Log("sdk:   [%s] %s (%s) v%s hash=%08X", m.type.c_str(), m.id.c_str(), m.nameEn.c_str(), m.version.c_str(), (unsigned)m.contentHash);
        }
        return;
    }
    if (!_strnicmp(sub, "load ", 5)) {
        SdkActivateMod(Trim(sub + 5));
        return;
    }
    if (!_stricmp(sub, "unload")) {
        SdkDeactivateMod("");
        return;
    }
    if (!_stricmp(sub, "tp")) {
        if (!g_hasActiveRuntimeMod.load(std::memory_order_acquire)) return;

    uintptr_t pawn = CameraPlayerPawn();
        int oLoc = PropOffset("Engine.Actor.Location");
        std::lock_guard<std::mutex> lk(g_sdkModMu);
        if (pawn && IsLiveObject(pawn) && oLoc >= 0 && !g_activeMapId.empty()) {
            if (SdkModInfo* mm = FindModMutLocked(g_activeMapId)) {
                float dst[3] = {
                    mm->arenaOffset[0] + (mm->spawns.empty() ? 0.0f : mm->spawns[0].x),
                    mm->arenaOffset[1] + (mm->spawns.empty() ? 0.0f : mm->spawns[0].y),
                    mm->arenaOffset[2] + (mm->spawns.empty() ? 200.0f : mm->spawns[0].z + 120.0f)
                };
                memcpy((void*)(pawn + oLoc), dst, 12);
                Log("sdk: teleported local pawn to map '%s' spawn (%.0f %.0f %.0f)", mm->id.c_str(), dst[0], dst[1], dst[2]);
            }
        }
        return;
    }
}
