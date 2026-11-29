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
int NetUiMapCount(int mode);
void NetUiHost();
void NetUiUpdateServer();
bool NetIsHostingServer();
std::string NetGetCurrentHostUrl();
void NetUiRefreshServers();
void NetUiSetServerFilter(int filter);
bool NetUiConnectServer(const std::string& serverId);
void NetUiInvite();
void NetUiDirectJoin();
void NetJoinFailed();                        // netui: the server didn't answer a join, the connection was cancelled
std::string NetConnectedServerIp();          // netui: the server we joined by address ("" none / Steam P2P)
void NetUiLeave();
std::wstring NetModeLabel(int modeIdx, bool en);
std::wstring NetMapLabel(int modeIdx, int mapIdx, bool en);
std::string NetMapPackage(int modeIdx, int mapIdx);   // "ESC_Ark_BASE_m"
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
uint64_t NetMigrSuccessor();                  // the host's current successor (0 none: leaving ends the server)
std::wstring NetMigrNote();                   // the migration's status line ("" none)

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
};
#pragma pack(pop)

struct NetRemotePose {
    VrNetPosePkt prev;
    VrNetPosePkt curr;
    unsigned long prevTick = 0;
    unsigned long currTick = 0;
};

void NetPublishLocalVRPose(const VrNetPosePkt& pkt);
bool NetHasRemotePoses();
int  NetGetRemotePoses(NetRemotePose* out, int maxCount);
int  NetRemoteIkSimMode();   // 0=off, 1=wave, 2=crouch, 3=tall

constexpr uint32_t kVrBossMagic = 0x42525654u; // 'TVRB'
enum VrBossPhase : uint8_t {
    kBossOff        = 0,
    kBossWaiting    = 1,
    kBossActive     = 2,
    kBossHuntersWin = 3,
    kBossBruticusWin = 4,
};

#pragma pack(push, 1)
struct VrNetBossPkt {
    uint32_t magic;
    uint32_t seq;
    uint32_t bossNameHash;
    uint8_t  version;
    uint8_t  phase;
    uint8_t  flags;
    uint8_t  bossKills;
    uint16_t timeLeftSec;
    uint16_t timeTotalSec;
    float    bossHp;
    float    bossHpMax;
    float    bossShield;
    float    bossShieldMax;
    uint8_t  huntersAlive;
    uint8_t  huntersTotal;
    uint8_t  pad[2];
    char     bossName[24];
};
#pragma pack(pop)
static_assert(sizeof(VrNetBossPkt) == 64, "VrNetBossPkt must be 64 bytes");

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
