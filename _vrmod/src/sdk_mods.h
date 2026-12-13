#pragma once
#include <stdint.h>
#include <memory>
#include <string>
#include <vector>

struct SdkVec3 { float x, y, z; };

struct SdkVertex {
    float px, py, pz;
    float nx, ny, nz;
    float u, v;
};

struct SdkMeshData {
    std::string id;
    std::vector<SdkVertex> verts; // triangle list (verts.size() % 3 == 0)
    std::string texturePath;      // optional PNG/BMP diffuse texture
    uint32_t rgbaColor = 0xFF90F0ECu; // ARGB fallback tint
    float minB[3] = { 0, 0, 0 };
    float maxB[3] = { 0, 0, 0 };
    bool loaded = false;
};

struct SdkColliderBox {
    float minB[3];
    float maxB[3];
};

struct SdkJumpPad {
    float pos[3];
    float radius = 140.0f;
    float vel[3];
};

struct SdkPickup {
    float pos[3];
    std::string kind; // "health", "ammo", "overshield"
    float respawnSec = 15.0f;
    unsigned long nextAvailTick = 0;
};

struct SdkAttachDef {
    std::string meshFile;
    std::string textureFile;
    std::string boneName; // e.g. "C_Head_XB", "C_Spine02_XB", "R_Arm04_Hand_XB"
    float offset[3] = { 0, 0, 0 };
    float rotDeg[3] = { 0, 0, 0 };
    float scale = 1.0f;
    uint32_t tint = 0xFF88F6EEu;
    std::shared_ptr<SdkMeshData> mesh;
};

struct SdkModInfo {
    std::string id;
    std::string dir;
    std::string type; // "map", "mode", "character", "pack"
    std::string nameRu;
    std::string nameEn;
    std::string author;
    std::string version;
    std::string descRu;
    std::string descEn;
    uint32_t contentHash = 0;

    // [Map]
    std::string basePkg;
    std::string mapMeshFile;
    std::string mapTexFile;
    float arenaOffset[3] = { 0, 0, 0 };
    float scaleUU = 200.0f;
    float gravityZ = -2940.0f;
    float killZ = -4000.0f;
    std::vector<SdkVec3> spawns;
    std::vector<SdkVec3> bossSpawns;
    std::vector<SdkColliderBox> colliders;
    std::vector<SdkJumpPad> jumpPads;
    std::vector<SdkPickup> pickups;

    // [Mode] / [Rules]
    std::string modeTag;
    float healthMul = 1.0f;
    float shieldMul = 1.0f;
    float damageMul = 1.0f;
    float speedMul = 1.0f;
    float gravityScale = 1.0f;
    float jumpMul = 1.0f;
    float pawnScale = 1.0f;
    bool instagib = false;
    std::string hudBannerRu;
    std::string hudBannerEn;

    // [Character]
    std::string chassis;
    std::string donorPkg;
    float charScale = 1.0f;
    float charHealth = 0.0f;
    float charSpeed = 0.0f;
    std::vector<SdkAttachDef> attachments;
};

struct SdkRenderInstance {
    std::shared_ptr<const SdkMeshData> mesh;
    float worldMat[16]; // row-major 4x4 D3D9 world matrix
    uint32_t tint = 0xFFFFFFFFu;
};

void SdkRefreshMods();
int  SdkModCount();
bool SdkModAt(int idx, SdkModInfo& out);
bool SdkFindMod(const std::string& id, SdkModInfo& out);
bool SdkHasMod(const std::string& id, uint32_t expectedHash = 0);

bool SdkActivateMod(const std::string& id);
void SdkDeactivateMod(const std::string& type = ""); // "" = all
std::string SdkActiveModId();
uint32_t SdkActiveModHash();

bool SdkHasActiveCharacterMod();
void SdkTick();
void SdkCollectRenderInstances(std::vector<SdkRenderInstance>& out);
void SdkDebugCommand(const char* sub);
