// Multiplayer & Escalation session manager (IpDrv.TcpNetDriver + Steam Spacewar sidecar IPC)
#pragma once
#include <string>
#include <vector>
#include <stdint.h>

struct NetLobbyInfo {
    uint64_t lobbyId = 0;
    int members = 0;
    int maxMembers = 4;
    std::string mode;
    std::string map;
    std::string host;
    uint32_t migr = 0;      // the server's hand-over token (a successor's lobby), 0 none
    std::string modId;      // active SDK mod ID (empty = vanilla)
    uint32_t modHash = 0;   // active SDK mod content hash
};

enum NetServerSource { kSrvSteam = 0, kSrvLan = 1, kSrvSaved = 2 };

struct NetServerEntry {
    NetServerSource source = kSrvSteam;
    std::string id;         // "steam:<lobbyId>", "lan:<ip>:<port>", "saved:<ip>:<port>"
    std::string name;       // host persona or custom saved name
    std::string mode;       // "SV", "TDM", "DOM", "CTF", "HH", "DM", or ""
    std::string map;        // UE3 package name e.g. "ESC_Ark_BASE_m", or ""
    std::string address;    // "ip:port" for LAN/Saved, empty for Steam
    uint64_t lobbyId = 0;   // Steam Spacewar lobby ID
    int players = 0;
    int maxPlayers = 0;
    int pingMs = -1;        // >= 0 measured UDP RTT ms, -1 = P2P / unprobed
    bool online = true;     // false for unprobed saved IP (still 1-click joinable)
    bool isLocalSelf = false;
    uint32_t migr = 0;      // the server's hand-over token once a successor's map is up (host migration), 0 none
    std::string modId;      // active SDK mod ID (empty = vanilla)
    uint32_t modHash = 0;   // active SDK mod content hash
};

struct NetUiState {
    bool bridgeOnline = false;
    bool busy = false;
    uint32_t appId = 480;
    bool tcpDriver = false;
    int gameNetMode = 0;      // 0=Standalone, 1=DedicatedServer, 2=ListenServer, 3=Client
    std::string steamName;
    uint64_t steamId = 0;
    std::string role;         // "IDLE", "HOST", "CLIENT"
    uint64_t lobbyId = 0;
    int members = 0;
    int maxMembers = 4;
    int peers = 0;
    uint64_t txPkts = 0, rxPkts = 0;
    int selMode = 0;          // 0=SV Co-op, 1=SV Solo, 2=TDM, 3=DOM, 4=CTF, 5=HH, 6=DM
    int selMap = 0;           // index into Escalation (4) or MP (10) map table
    int selLobby = 0;
    std::vector<NetLobbyInfo> lobbies;
    int serverFilter = 0;     // 0=All, 1=Steam, 2=LAN, 3=Saved
    std::vector<NetServerEntry> servers;
    int countSteam = 0, countLan = 0, countSaved = 0;
    std::wstring noteRu;
    std::wstring noteEn;
    uint32_t version = 0;
};

NetUiState NetGetUiState();
uint32_t NetUiVersion();
void NetUiStepMode(int dir);
void NetUiStepMap(int dir);
void NetUiSelect(int mode, int map);         // map < 0: keep the current one if it fits
int NetUiModeByTag(const char* tag);         // "TDM" -> 2 ... (-1 unknown)
int NetUiModeCount();
int NetUiMapCount(int mode);
std::wstring NetModeRules(int modeIdx, bool en);
std::string NetModeMapSet(int modeIdx);
void NetRefreshCustomContent();
void NetUiHost();
void NetUiUpdateServer();
bool NetIsHostingServer();
bool NetIsMultiplayerSession();
std::string NetGetCurrentHostUrl();
void NetUiRefreshServers();
void NetUiSetServerFilter(int filter);
bool NetUiConnectServer(const std::string& serverId);
void NetUiInvite();
void NetUiDirectJoin();
bool NetSetTcpDriver(bool enable);
bool NetUiAddSavedServer(const std::string& rawAddr, const std::string& rawName);
void NetJoinFailed();                        // netui: the server didn't answer a join, the connection was cancelled
std::string NetConnectedServerIp();          // netui: the server we joined by address ("" none / Steam P2P)
std::string NetLastJoinTravelUrl();          // last queued join travel URL (for missed-ServerTravel client recovery)
void NetUiLeave();
std::wstring NetModeLabel(int modeIdx, bool en);
std::wstring NetMapLabel(int modeIdx, int mapIdx, bool en);
std::string NetMapPackage(int modeIdx, int mapIdx);   // "ESC_Ark_BASE_m"
bool NetHasMapPackage(const char* pkg);
std::string NetModeTag(int modeIdx);                  // "SV", "TDM", ... "BRUT"
bool NetModeHasTeams(const std::string& modeTag);     // TDM, DOM, CTF, HH: the team choice (?Team=N) counts there
void NetSetTeamPref(int team);                        // the lobby's "Switch team": 0 Autobots, 1 Decepticons, -1 the game's
int NetTeamPref();
std::wstring NetFormatServerModeMap(const std::string& modeTag, const std::string& mapPkg, const std::string& fallbackAddr, bool en);

// The host's own settings (netui: rows of the game's host settings screen, the pause menu's server control). The next
// NetUiHost / NetUiUpdateServer applies them; 0 = the mode's / the game's own.
struct NetHostOptions {
    int maxPlayers = 0;    // capped to the mode's own (kModes); not for Bruticus (1 + 4)
    int access = 0;        // 0 open: Steam lobby + LAN beacon + IP; 1 LAN + IP (no Steam lobby); 2 IP only (no beacon answer)
    int timeLimit = 0;     // minutes (?TimeLimit=), versus modes but Bruticus
    int pointsToWin = 0;   // ?PointsToWin=, versus modes but Bruticus
    int bossSelection = 0; // BRUT mode: 0 = Always Host, 1 = Boss Rotation
    std::string modId;     // active SDK mod ID (empty = vanilla)
};
void NetSetHostOptions(const NetHostOptions& o);
NetHostOptions NetGetHostOptions();
int NetModeMaxPlayers(int modeIdx);           // the mode's own limit
bool NetModeIsEsc(int modeIdx);
bool NetModeIsListen(int modeIdx);
struct NetHostInfo {                          // the server this game runs (NetIsHostingServer)
    bool active = false;
    std::string modeTag, mapPkg;
    int maxPlayers = 0, access = 0, gamePort = 0, queryPort = 0;
    bool steamLobby = false;                  // a Steam lobby of ours lists it
    uint64_t lobbyId = 0;
    std::string modId;
    uint32_t modHash = 0;
};
NetHostInfo NetGetHostInfo();
void NetSetHostPlayerCount(int n);            // netui: the match's players (the GRI's PRIArray), for the LAN beacon
void NetApplyLiveHostOptions();               // netui: max players / access applied to the running server at once

// Host migration: the host names a random player (one whose game sends the heartbeat below) as its successor and
// sends the plan (mode, map, options, the server's token) to its clients each second. When the host leaves (or goes
// silent 6 s) the successor hosts the same server with the same token and the others find it by that token (the LAN
// beacon's migr=, the Steam lobby's "migr" tag) and join it: the server and its admin rights go on with the new host.
void NetMigrTick();                           // netui (game thread), once a second
void NetUiStopServer();                       // the host ends the server for everyone (no hand-over)
bool NetHostReturnAllToLobby();               // the host returns everyone from an active match to the shared Game Lobby early
uint64_t NetMigrSuccessor();                  // the host's current successor (0 none: leaving ends the server)
std::wstring NetMigrNote(bool en = false);    // the migration's status line ("" none)

// Player nickname (Steam persona by default, optional custom override, mandatory prompt if offline & unset)
std::string NetGetPlayerName();
bool NetNeedsNicknamePrompt();
void NetSetPlayerName(const std::string& utf8Name, bool customOverride);
void NetOnChatSubmitted(const std::string& utf8Text, bool teamOnly);

constexpr uint32_t kVrPoseMagic = 0x50525654u; // 'TVRP'
enum VrPoseFlags : uint8_t {
    kVrPoseHeadOk     = 1 << 0,
    kVrPoseLeftOk     = 1 << 1,
    kVrPoseRightOk    = 1 << 2,
    kVrPoseInVehicle  = 1 << 3,
    kVrPoseHasWeapon  = 1 << 4,
    kVrPoseWeaponLeft = 1 << 5,
    kVrPoseBruticus   = 1 << 6,
    kVrPoseClimbing   = 1 << 7,
};

enum VrPoseExtFlags : uint32_t {
    kVrPoseTightCol   = 1u << 0,
};

constexpr size_t kVrPosePktV1Size = 124;

#pragma pack(push, 1)
struct VrNetPosePkt {
    uint32_t magic;
    uint8_t  version;
    uint8_t  flags;
    uint16_t seq;
    uint64_t senderId;
    uint32_t nameHash;
    float    pawnLoc[3];
    float    bodyYawRad;
    float    standEyeM;
    float    crouchFrac;
    float    headQ[4];
    float    handFromHeadM[2][3];
    float    handQ[2][4];
    uint8_t  fingerCurl[2][4];
    float    pelvisYawRad;
    float    chestYawRad;
    uint32_t extFlags;
};
#pragma pack(pop)
static_assert(sizeof(VrNetPosePkt) == 136, "VrNetPosePkt must be 136 bytes");

struct NetRemotePose {
    VrNetPosePkt prev;
    VrNetPosePkt curr;
    unsigned long prevTick = 0;
    unsigned long currTick = 0;
    double prevSec = 0.0;
    double currSec = 0.0;
};

void NetPublishLocalVRPose(const VrNetPosePkt& pkt);
bool NetHasRemotePoses();
int  NetGetRemotePoses(NetRemotePose* out, int maxCount);
int  NetRemoteIkSimMode();   // 0=off, 1=wave, 2=crouch, 3=tall

constexpr uint32_t kVrBossMagic = 0x42525654u; // 'TVRB'
constexpr size_t kVrBossPktV1Size = 64;
enum VrBossPhase : uint8_t {
    kBossOff         = 0,
    kBossWaiting     = 1,
    kBossActive      = 2,
    kBossHuntersWin  = 3,
    kBossBruticusWin = 4,
};
enum VrBossFlags : uint8_t {
    kVrBossRotation     = 1 << 0,
    kVrBossGrabbing     = 1 << 1,
    kVrBossClientGrab   = 1 << 2,
    kVrBossFiringFlame  = 1 << 3,
    kVrBossShieldActive = 1 << 4,
    kVrBossClientEscape = 1 << 5,
};

#pragma pack(push, 1)
struct VrNetBossPkt {
    uint32_t magic;
    uint32_t seq;
    uint32_t bossNameHash;
    uint8_t  version;         // 1 (64 B) or 2 (88 B)
    uint8_t  phase;
    uint8_t  flags;           // VrBossFlags (offset 14)
    uint8_t  bossKills;
    uint16_t timeLeftSec;
    uint16_t timeTotalSec;
    float    bossHp;
    float    bossHpMax;
    float    bossShield;
    float    bossShieldMax;
    uint8_t  huntersAlive;
    uint8_t  huntersTotal;
    uint8_t  armorIntactMask; // bits 0..6 = 7 armor zones (0=CenterChest, 1=LChest, 2=RChest, 3=RShld, 4=LShld, 5=LLeg, 6=RLeg; 0x7F = all intact)
    uint8_t  roundCount;      // 1-based round counter
    char     bossName[24];
    uint32_t grabVictimHash;  // FNV-1a lowercase PlayerName hash of grabbed Hunter (0 if none)
    float    grabPos[3];      // world pos of grabbed Hunter in Bruticus's hand
    uint8_t  armorPlateCount; // popcount(armorIntactMask & 0x7F)
    uint16_t armorStageMask;  // 2 bits per plate i=0..6: 0=intact(>66%), 1=cracked(<=66%), 2=heavy(<=33%), 3=broken(0%)
    uint8_t  kickSeq;         // increments on Bruticus stomp-kick for remote client visual sync
    uint8_t  reserved[4];
};
#pragma pack(pop)
static_assert(sizeof(VrNetBossPkt) == 88, "VrNetBossPkt must be 88 bytes");

constexpr uint32_t kVrMigrMagic = 0x4D525654u; // 'TVRM'
enum VrMigrKind : uint8_t { kMigrPlan = 1, kMigrBeat = 2 };
enum VrMigrFlags : uint8_t { kMigrNow = 1 << 0, kMigrClosed = 1 << 1, kMigrSteam = 1 << 2 };

#pragma pack(push, 1)
struct VrNetMigrPkt {          // on the pose channel (UDP netPosePort / the bridge's Steam P2P channel 2)
    uint32_t magic;
    uint8_t  version;
    uint8_t  kind;             // kMigrPlan host -> clients, kMigrBeat client -> host
    uint8_t  flags;            // kMigrNow the host leaves now, kMigrClosed it ends the server, kMigrSteam a Steam lobby
    uint8_t  access;
    uint64_t senderId;         // offset 8 as in the pose packet: the host's bridge stamps a member's Steam id there
    uint32_t token;            // the server's lineage, kept by each successor
    uint32_t succIp;           // the successor's IPv4 as the host sees it (network order), 0 a Steam peer / none
    uint64_t succId;           // the successor's sender id, 0 none
    int16_t  maxPlayers;
    int16_t  timeLimit;
    int16_t  pointsToWin;
    uint16_t seq;
    char     mode[8];
    char     map[48];
};
#pragma pack(pop)
static_assert(sizeof(VrNetMigrPkt) == 96, "VrNetMigrPkt must be 96 bytes");

void NetPublishBossState(const VrNetBossPkt& pkt);
bool NetGetBossState(VrNetBossPkt& out);
bool NetIsBossModeHost();
void NetClearBossState();
void NetPublishClientBossGrab(uint32_t bossNameHash, uint32_t victimHash, const float grabPos[3], bool active);
bool NetGetClientBossGrab(uint32_t& outBossHash, uint32_t& outVictimHash, float outPos[3], bool& outActive);
void NetPublishClientBossEscape(uint32_t victimHash);
bool NetConsumeClientBossEscape(uint32_t& outVictimHash);
void NetClearClientBossGrab();

// Networked VR prop physics sync (Channel 2 'TVRO', 88 bytes): matches remote actors by path/home or spawns exact 3D mesh proxy
constexpr uint32_t kVrPropMagic = 0x4F525654u; // 'TVRO'
enum VrPropState : uint8_t {
    kVrPropNone    = 0,
    kVrPropFly     = 1,
    kVrPropHeld    = 2,
    kVrPropThrown  = 3,
    kVrPropSettled = 4,
    kVrPropReset   = 5,
    kVrPropBreak   = 6,
};
enum VrPropFlags : uint8_t {
    kVrPropFactory     = 1 << 0,
    kVrPropPhysX       = 1 << 1,
    kVrPropZeroRotRate = 1 << 2,
};
enum VrPropMeshKind : uint8_t {
    kVrPropMeshNone      = 0,
    kVrPropMeshStatic    = 1,
    kVrPropMeshSkel      = 2,
    kVrPropMeshFractured = 3,
};

#pragma pack(push, 1)
struct VrNetPropPkt {
    uint32_t magic;        // 'TVRO'
    uint8_t  version;      // 2
    uint8_t  state;        // VrPropState
    uint16_t seq;
    uint64_t senderId;     // stamped by host bridge / game peer
    uint32_t propId;       // deterministic FNV-1a(ObjPath) or FNV-1a(classHash + quantized home)
    uint32_t classHash;    // fallback FNV-1a(ObjClass name)
    float    home[3];      // original spawn / home position (uu)
    float    pos[3];       // current world position (uu)
    float    vel[3];       // current velocity (uu/s)
    int16_t  rot[3];       // UE3 FRotator (pitch, yaw, roll) truncated to 16-bit
    uint8_t  flags;        // VrPropFlags
    uint8_t  meshKind;     // VrPropMeshKind
    uint32_t meshPathHash; // FNV-1a lowercase hash of exact UStaticMesh / USkeletalMesh ObjPath
    float    scale3D[3];   // effective world scale (DrawScale * DrawScale3D * Comp.Scale * Comp.Scale3D)
    float    boundsRad;    // real world bounds radius (uu)
};
#pragma pack(pop)
static_assert(sizeof(VrNetPropPkt) == 88, "VrNetPropPkt must be 88 bytes");

struct NetRemoteProp {
    VrNetPropPkt prev;
    VrNetPropPkt curr;
    unsigned long prevTick = 0;
    unsigned long currTick = 0;
};

void NetPublishLocalProp(const VrNetPropPkt& pkt, bool important = false);
bool NetHasRemoteProps();
int  NetGetRemoteProps(NetRemoteProp* out, int maxCount);

// Networked SDK Mod Sync (Channel 2 'TVRS', 96 bytes): active map/mode/character mod IDs & content hash
constexpr uint32_t kVrSdkMagic = 0x53525654u; // 'TVRS'
#pragma pack(push, 1)
struct VrNetSdkPkt {
    uint32_t magic;        // 'TVRS'
    uint8_t  version;      // 1
    uint8_t  flags;        // bit0 = fromHost, bit1 = hasCharMod
    uint16_t seq;
    uint64_t senderId;     // stamped by host bridge / game peer
    uint32_t modHash;      // FNV-1a content hash of host's active mod
    char     modId[20];    // primary active mod ID (null-terminated)
    char     mapMod[20];   // active custom map mod ID
    char     modeMod[18];  // active custom mode mod ID
    char     charMod[18];  // sender's active character/attachment mod ID
};
#pragma pack(pop)
static_assert(sizeof(VrNetSdkPkt) == 96, "VrNetSdkPkt must be 96 bytes");

// Proximity Voice & Chest Radio (Channel 2 'TVRV', 192 bytes fixed: 32B header + 160B IMA-ADPCM 16kHz 20ms mono)
constexpr uint32_t kVrVoiceMagic = 0x56525654u; // 'TVRV'
enum VrVoiceFlags : uint8_t {
    kVrVoiceRadio = 1 << 0,   // chest radio PTT -> teammates across entire map
    kVrVoiceLobby = 1 << 1,   // in lobby -> everyone hears everyone clearly
};
#pragma pack(push, 1)
struct VrNetVoicePkt {
    uint32_t magic;        // 'TVRV'
    uint8_t  flags;        // VrVoiceFlags
    uint8_t  teamId;       // 0=Autobot, 1=Decepticon, 255=none/FFA
    uint16_t seq;
    uint64_t senderId;     // offset +8 (stamped by steam_bridge host)
    float    pos[3];       // UE3 world coords of speaker head
    int16_t  adpcmPrev;    // IMA-ADPCM predictor state
    uint8_t  adpcmIdx;     // IMA-ADPCM step index
    uint8_t  payloadLen;   // <= 160 bytes (320 samples @ 16kHz = 20ms)
    uint8_t  payload[160];
};
#pragma pack(pop)
static_assert(sizeof(VrNetVoicePkt) == 192, "VrNetVoicePkt must be 192 bytes");

// Text Chat (Channel 2 'TVRT', 208 bytes fixed, reliable)
constexpr uint32_t kVrTextMagic = 0x54525654u; // 'TVRT'
#pragma pack(push, 1)
struct VrNetTextPkt {
    uint32_t magic;        // 'TVRT'
    uint8_t  flags;        // bit0 = teamOnly
    uint8_t  teamId;       // sender team
    uint16_t seq;
    uint64_t senderId;     // offset +8
    char     senderName[32];
    char     text[160];    // UTF-8 null-terminated
};
#pragma pack(pop)
static_assert(sizeof(VrNetTextPkt) == 208, "VrNetTextPkt must be 208 bytes");

// Player Nickname & Class Level Sync (Channel 2 'TVRN', 80 bytes fixed, reliable)
constexpr uint32_t kVrNameMagic = 0x4E525654u; // 'TVRN'
#pragma pack(push, 1)
struct VrNetNamePkt {
    uint32_t magic;        // 'TVRN'
    uint8_t  flags;
    uint8_t  teamId;
    uint16_t seq;
    uint64_t senderId;     // offset +8
    uint8_t  classLvl[4];  // Scout, Destroyer, Scientist, Titan levels (1..25)
    char     name[60];     // UTF-8 null-terminated
};
#pragma pack(pop)
static_assert(sizeof(VrNetNamePkt) == 80, "VrNetNamePkt must be 80 bytes");

// Post-Match Lobby State & Team Switch Sync (Channel 2 'TVRL', 96 bytes fixed, reliable)
constexpr uint32_t kVrLobbyMagic = 0x4C525654u; // 'TVRL'
enum VrLobbyFlags : uint8_t {
    kVrLobbyHostState     = 1 << 0, // host -> clients: mode/map/options
    kVrLobbyClientTeamReq = 1 << 1, // client -> host: request team switch
};
#pragma pack(push, 1)
struct VrNetLobbyPkt {
    uint32_t magic;        // 'TVRL'
    uint8_t  flags;        // VrLobbyFlags
    uint8_t  teamId;       // requested team (0/1) for ClientTeamReq
    uint16_t seq;
    uint64_t senderId;     // offset +8
    int32_t  mapId;
    uint8_t  maxPlayers;
    uint8_t  bossSel;
    uint8_t  access;
    uint8_t  reserved;
    char     modeTag[16];
    char     mapPkg[56];
};
#pragma pack(pop)
static_assert(sizeof(VrNetLobbyPkt) == 96, "VrNetLobbyPkt must be 96 bytes");

// Channel 2 queue helpers for Voice / Text / Name / Lobby
void NetQueueVoicePkt(const VrNetVoicePkt& pkt);
void NetQueueTextPkt(const VrNetTextPkt& pkt);
void NetQueueNamePkt(const VrNetNamePkt& pkt);
void NetQueueLobbyPkt(const VrNetLobbyPkt& pkt);
void NetUiOnLobbySync(const VrNetLobbyPkt& lp);
std::string NetLookupPeerName(uint64_t senderId);
void NetSetLocalVoiceContext(const float headPos[3], const float headRight[3], int teamId, bool inLobby);
void NetGetLocalVoiceContext(float headPos[3], float headRight[3], int& teamId, bool& inLobby);


void NetPublishSdkState(const VrNetSdkPkt& pkt);
bool NetGetLatestHostSdkPkt(VrNetSdkPkt& out);
int  NetGetRemoteSdkPkts(VrNetSdkPkt* out, int maxCount);
void NetSetLobbySdkMod(const std::string& modId, uint32_t modHash);
void NetClearRemoteProps();
void NetTuneEngineRates(bool includeCdos = false);
