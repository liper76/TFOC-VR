// Native, hardware-free regression coverage of the actual game-thread update.
#include "../src/grenades.cpp"
#include <cassert>
#include <cstdio>
#include <limits>

Config g_cfg;
alignas(4) static unsigned char actor[128];
static float location[3], pose[3];
static bool tracked, present, alive, positionValid;
static int moveCount;
static uintptr_t Actor() { return (uintptr_t)actor; }

void Log(const char*, ...) {}
void VRBuzz(int, float, float) {}
bool WeaponsRobotForm() { return true; }
bool ActorsReady(uintptr_t) { return true; }
bool ActorAlive(uintptr_t a) { return a == Actor() && alive; }
bool ActorPos(uintptr_t a, float out[3]) {
    if (!ActorAlive(a) || !positionValid) return false;
    memcpy(out, location, sizeof location);
    return true;
}
bool ActorMoveTo(uintptr_t a, const float p[3]) {
    assert(a == Actor());
    for (int i = 0; i < 3; ++i) assert(std::isfinite(p[i]));
    memcpy(location, p, sizeof location);
    ++moveCount;
    return true;
}
bool WorldLineClear(uintptr_t, const float*, const float*, bool) { return true; }
bool HandWorldPose(uintptr_t, int, float p[3], float f[3]) {
    if (!tracked) return false; // Deliberately leave outputs unwritten.
    memcpy(p, pose, sizeof pose);
    f[0] = 1; f[1] = f[2] = 0;
    return true;
}
void ForEachActor(bool (*fn)(uintptr_t, void*), void* context) {
    if (present) fn(Actor(), context);
}
uintptr_t ObjClass(uintptr_t a) { return a == Actor() ? 123 : 0; }
bool ObjName(uintptr_t, char* out, int size) {
    strcpy_s(out, size, "GrenadeProjectile");
    return true;
}
int PropOffset(const char* path, uint32_t*) {
    if (strstr(path, "RotationRate")) return 48;
    if (strstr(path, "Rotation")) return 32;
    if (strstr(path, "Velocity")) return 0;
    if (strstr(path, "Instigator")) return 16;
    return -1;
}
uint32_t ReadU32(uintptr_t address, bool* ok) {
    if (ok) *ok = true;
    return *(uint32_t*)address;
}

static void Reset() {
    g_cfg = Config();
    g_off = {};
    g_kind.clear();
    g_before.clear();
    g_state = Idle;
    g_stateAt = 0;
    g_grenade = g_spare = 0;
    g_fly = {};
    g_armed = false;
    g_reqGrab = g_reqArm = g_reqRelease = g_wantPress = 0;
    g_prevValid = false;
    g_prevT.QuadPart = 0;
    memset(g_vel, 0, sizeof g_vel);
    memset(g_prevPos, 0, sizeof g_prevPos);
    memset(g_sparePos, 0, sizeof g_sparePos);
    memset(g_savedRate, 0, sizeof g_savedRate);
    memset(actor, 0, sizeof actor);
    *(uint32_t*)(actor + 16) = 1;
    location[0] = 100; location[1] = 200; location[2] = 300;
    pose[0] = 10; pose[1] = 20; pose[2] = 30;
    tracked = present = false;
    alive = positionValid = true;
    moveCount = 0;
}
static void Hold(bool armed) {
    g_state = Holding;
    g_grenade = Actor();
    g_armed = armed;
    g_vel[0] = 999; g_vel[1] = 888; g_vel[2] = 777;
}
static void AssertZero(const float* values) {
    for (int i = 0; i < 3; ++i) assert(values[i] == 0);
}
static void TestUntrackedGrab() {
    Reset();
    GrenadeGrab();
    GrenadesUpdate(1);
    assert(g_state == Idle && !GrenadeWantPress() && moveCount == 0);
}
static void TestNonfinitePose() {
    Reset();
    tracked = true;
    pose[0] = std::numeric_limits<float>::quiet_NaN();
    GrenadeGrab();
    GrenadesUpdate(1);
    assert(g_state == Idle && !GrenadeWantPress() && moveCount == 0);
}
static void TestArmedTrackingLoss() {
    Reset(); // Keep default positive gravity to exercise the mod's flight state.
    Hold(true);
    GrenadesUpdate(1);
    assert(g_state == Idle);
    assert(location[0] == 100 && location[1] == 200 && location[2] == 300);
    AssertZero((float*)actor);
    assert(g_fly.actor == Actor());
    assert(g_fly.pos[0] == 100 && g_fly.pos[1] == 200 && g_fly.pos[2] == 300);
    AssertZero(g_fly.vel);
}
static void TestUnarmedTrackingLoss() {
    Reset();
    Hold(false);
    GrenadesUpdate(1);
    assert(g_spare == Actor());
    assert(g_sparePos[0] == 100 && g_sparePos[1] == 200 && g_sparePos[2] == -59700);
}
static void TestInvalidActorPosition() {
    Reset();
    Hold(true);
    positionValid = false;
    GrenadesUpdate(1);
    assert(g_state == Idle && !g_grenade && !g_fly.actor && moveCount == 0);
}
static void TestReacquisitionClearsVelocity() {
    Reset();
    g_vel[0] = 999;
    tracked = true;
    GrenadesUpdate(1);
    AssertZero(g_vel);
    tracked = false;
    GrenadesUpdate(1);
    tracked = true;
    GrenadesUpdate(1);
    AssertZero(g_vel);
}
static void TestResetClearsVelocity() {
    Reset();
    g_vel[0] = 999;
    GrenadesUpdate(0);
    tracked = true;
    GrenadesUpdate(1);
    AssertZero(g_vel);
}
static void TestWaitingTrackingLossCancelsRequest() {
    Reset();
    tracked = true;
    GrenadeGrab();
    GrenadesUpdate(1);
    assert(g_state == Waiting);
    tracked = false;
    GrenadesUpdate(1);
    assert(g_state == Idle && !GrenadeWantPress());
}
static void TestReleaseBeforeProjectileArrival() {
    Reset();
    tracked = true;
    GrenadeGrab();
    GrenadesUpdate(1);
    assert(GrenadeWantPress() && g_state == Waiting);
    GrenadeArm();
    GrenadeRelease();
    GrenadesUpdate(1);
    assert(g_state == Waiting);
    present = true;
    GrenadesUpdate(1);
    assert(g_state == Idle && !g_grenade && !GrenadeWantPress());
    assert(g_fly.actor == Actor());
}
static void TestDeadHoldingActor(bool release) {
    Reset();
    tracked = true;
    Hold(release);
    // Nonzero sentinels detect direct rotation and spin writes to a dead actor.
    memset(actor + 32, 0x5a, 12);
    memset(actor + 48, 0x6b, 12);
    unsigned char before[sizeof actor];
    memcpy(before, actor, sizeof actor);
    alive = false;
    if (release) GrenadeRelease();
    GrenadesUpdate(1);
    assert(g_state == Idle && !g_grenade);
    assert(moveCount == 0 && !g_fly.actor);
    assert(memcmp(before, actor, sizeof actor) == 0);
}
int main() {
    TestDeadHoldingActor(false);
    TestDeadHoldingActor(true);
    TestUntrackedGrab();
    TestNonfinitePose();
    TestArmedTrackingLoss();
    TestUnarmedTrackingLoss();
    TestInvalidActorPosition();
    TestReacquisitionClearsVelocity();
    TestResetClearsVelocity();
    TestWaitingTrackingLossCancelsRequest();
    TestReleaseBeforeProjectileArrival();
    puts("grenades regression tests passed");
}
