// CrowdEngineLE.cpp — Essential Crowd Engine 2.3.6 backport for Skyrim LE (TESV.exe 1.9.32.0, x86).
// Every address and expected byte sequence in this file was verified directly on TESV.exe 1.9.32.0.
// Backports: ProcessLists MassMode heartbeat, FaceLimit, FarPhysics, PhysicsPace, ScriptGuard, AIBudget tuning.
// Pure policy helpers live in CrowdCore.h (no CommonLib dependency).
#include "Common.h"
#include "CrowdCore.h"
#include <cmath>
#include <cstdio>

namespace ws {

// --- Configuration globals (loaded from [Xarxes] in INI) ---
bool g_crowdEngineOn = true;
int g_crowdMidThreshold = 35;
int g_crowdMassThreshold = 60;
bool g_crowdFaceLimitOn = true;
int g_crowdAnimatedFaces = 50;
int g_crowdAnimatedFacesMass = 10;
bool g_crowdFarPhysicsOn = true;
float g_crowdMassNavDist = 2048.0f;
float g_crowdMassNavDistHidden = 1024.0f;
bool g_crowdPhysicsPaceOn = true;
bool g_crowdScriptGuardOn = true;
bool g_crowdAIBudgetOn = true;

// --- Live telemetry ---
bool g_crowdAlwaysOptimize = true;
float g_crowdRadius = 5000.0f;

volatile LONG g_crowdActors = 0;
volatile LONG g_crowdCombatActors = 0;
volatile LONG g_crowdTotalLoaded = 0;
volatile LONG g_crowdMassMode = 0;
volatile float g_crowdPlayerSpeed = 0.0f;
volatile LONG g_crowdBehindActors = 0;
static DWORD g_lastActorScanMs = 0;
volatile LONG g_crowdTier = 0;        // 0=Normal, 1=Medium, 2=Mass
volatile float g_crowdFps = 0.0f;
volatile float g_crowdFrameMs = 0.0f;
static LARGE_INTEGER g_lastFrameQpc = {};
volatile LONG g_crowdFaceCurrent = 0;
volatile LONG g_crowdFarPhysActive = 0;
volatile LONG64 g_crowdPacedFrames = 0;
volatile LONG64 g_crowdScriptGuardHits = 0;
bool g_autoUnfreezeNpc = true;
volatile LONG64 g_unfrozenNpcCount = 0;

namespace {

// Verified TESV.exe 1.9.32.0 RVAs (ImageBase = 0x00400000)
constexpr uintptr_t kRvaProcessListsPtr = 0x00EE32E8;       // VA 0x012E32E8
constexpr uintptr_t kRvaProcessListsCallSite = 0x00294895;  // VA 0x00694895 (call 0x0075D2A0)
constexpr uintptr_t kRvaProcessListsUpdate = 0x0035D2A0;    // VA 0x0075D2A0
constexpr uintptr_t kRvaLookupREFRByHandle = 0x000A9180;    // VA 0x004A9180 (SKSE 1.7.3)

constexpr uintptr_t kRvaFaceGenMgrPtr = 0x00EE3538;         // VA 0x012E3538
constexpr uintptr_t kRvaIniFacesToMorph = 0x00E5D2D4;       // VA 0x0125D2D4 (default 10)

constexpr uintptr_t kRvaUseNavMeshMove = 0x00E75BA8;        // VA 0x01275BA8 (byte, default 1)
constexpr uintptr_t kRvaVisNavDistIni = 0x00E75BC0;         // VA 0x01275BC0 (float, default 4096)
constexpr uintptr_t kRvaHidNavDistIni = 0x00E75BB4;         // VA 0x01275BB4 (float, default 2048)
constexpr uintptr_t kRvaVisNavDist2Cache = 0x01738C8C;      // VA 0x01B38C8C (float cache)
constexpr uintptr_t kRvaHidNavDist2Cache = 0x01738C88;      // VA 0x01B38C88 (float cache)

constexpr uintptr_t kRvaSetStepTimeCallSite = 0x00294747;   // VA 0x00694747 (call 0x00D0DB50)
constexpr uintptr_t kRvaSetStepTime = 0x0090DB50;           // VA 0x00D0DB50
constexpr uintptr_t kRvaFrameDelta = 0x00ED18E4;            // VA 0x012D18E4
constexpr uintptr_t kRvaStepLen = 0x00ED18E0;               // VA 0x012D18E0
constexpr uintptr_t kRvaFrameTime = 0x00ED18DC;             // VA 0x012D18DC
constexpr uintptr_t kRvaCarry = 0x017B5E20;                 // VA 0x01BB5E20
constexpr uintptr_t kRvaTimeScale = 0x00EC2410;             // VA 0x012C2410
constexpr uintptr_t kRvaMaxTime = 0x00ED19E8;               // VA 0x012D19E8

constexpr uintptr_t kRvaHandlePolicyVtbl = 0x00CEBA1C;      // VA 0x010EBA1C
constexpr uintptr_t kRvaHandlePolicySlot4 = 0x004B4310;     // VA 0x008B4310

constexpr uintptr_t kRvaHeadTrackPerFrame = 0x00E75AB4;     // VA 0x01275AB4 (default 10)
constexpr uintptr_t kRvaMaxActorsToAvoid = 0x00EC98C0;      // VA 0x012C98C0 (default 10)
constexpr uintptr_t kRvaMaxNumActorHit = 0x00E89F20;        // VA 0x01289F20 (default 5)

inline uintptr_t Exe(uintptr_t rva) { return g_exe + rva; }

// --- Safe relative call patching ---
bool WriteRelCall(uintptr_t site, uintptr_t target, uintptr_t expectedTarget) {
    if (*reinterpret_cast<const uint8_t*>(site) != 0xE8) return false;
    const int32_t oldRel = *reinterpret_cast<const int32_t*>(site + 1);
    const uintptr_t oldTarget = site + 5 + oldRel;
    if (expectedTarget && oldTarget != expectedTarget) return false;

    const int32_t newRel = static_cast<int32_t>(target - (site + 5));
    DWORD oldProt = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(site), 5, PAGE_EXECUTE_READWRITE, &oldProt)) return false;
    *reinterpret_cast<int32_t*>(site + 1) = newRel;
    VirtualProtect(reinterpret_cast<void*>(site), 5, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site), 5);
    return true;
}

// --- 1. FaceLimit ---
bool g_faceRead = false;
bool g_faceDisabled = false;
uint32_t g_faceFound = 10;

void UpdateFaceLimit(int tier) {
    if (!g_crowdFaceLimitOn || g_faceDisabled) return;
    uintptr_t mgr = *reinterpret_cast<const uintptr_t*>(Exe(kRvaFaceGenMgrPtr));
    if (!mgr) return;

    auto* pMorph = reinterpret_cast<uint32_t*>(mgr + 0x04);
    if (!g_faceRead) {
        g_faceRead = true;
        g_faceFound = *pMorph;
        if (!ce::core::PlausibleFaceLimit(g_faceFound)) {
            g_faceDisabled = true;
            Line("[CrowdEngine] FaceLimit: unexpected numActorsToMorph=%u, left untouched", g_faceFound);
            return;
        }
        Line("[CrowdEngine] FaceLimit ready (found=%u, normal=%d, mass=%d)",
             g_faceFound, g_crowdAnimatedFaces, g_crowdAnimatedFacesMass);
    }

    const uint32_t want = (tier == 1)
        ? ((g_crowdAnimatedFaces > 16) ? 16u : static_cast<uint32_t>(g_crowdAnimatedFaces > 0 ? g_crowdAnimatedFaces : 10))
        : ce::core::AnimatedFaces(
            tier >= 2,
            static_cast<uint32_t>(g_crowdAnimatedFaces > 0 ? g_crowdAnimatedFaces : 0),
            static_cast<uint32_t>(g_crowdAnimatedFacesMass > 0 ? g_crowdAnimatedFacesMass : 1),
            g_faceFound);
    if (want == 0) return;

    if (*pMorph != want) {
        *pMorph = want;
        *reinterpret_cast<uint32_t*>(Exe(kRvaIniFacesToMorph)) = want;
    }
    g_crowdFaceCurrent = static_cast<LONG>(want);
}

// --- 2. FarPhysics (navmesh far mode cache scaling) ---
float g_visEngine2 = 0.0f;
float g_hidEngine2 = 0.0f;
uint8_t g_navFound = 1;
bool g_farSaved = false;

bool PlausibleDist2(float d2) {
    return std::isfinite(d2) && d2 >= 64.0f * 64.0f && d2 <= 1.0e10f;
}

void UpdateFarPhysics(bool mass) {
    if (!g_crowdFarPhysicsOn) return;
    auto* pVis2 = reinterpret_cast<float*>(Exe(kRvaVisNavDist2Cache));
    auto* pHid2 = reinterpret_cast<float*>(Exe(kRvaHidNavDist2Cache));
    auto* pUseNav = reinterpret_cast<uint8_t*>(Exe(kRvaUseNavMeshMove));

    if (!g_farSaved) {
        if (!PlausibleDist2(*pVis2) || !PlausibleDist2(*pHid2)) return;
        g_visEngine2 = *pVis2;
        g_hidEngine2 = *pHid2;
        g_navFound = *pUseNav;
        g_farSaved = true;
        Line("[CrowdEngine] FarPhysics ready (vis=%.0f, hid=%.0f, useNav=%u)",
             std::sqrt(g_visEngine2), std::sqrt(g_hidEngine2), g_navFound);
    }

    const float visEngine = std::sqrt(g_visEngine2);
    const float hidEngine = std::sqrt(g_hidEngine2);
    const float visWant = mass ? ce::core::MassFarDist(visEngine, g_crowdMassNavDist) : visEngine;
    const float hidWant = mass ? ce::core::MassFarDist(hidEngine, g_crowdMassNavDistHidden) : hidEngine;
    const float visWant2 = (visWant != visEngine) ? (visWant * visWant) : g_visEngine2;
    const float hidWant2 = (hidWant != hidEngine) ? (hidWant * hidWant) : g_hidEngine2;

    if (*pVis2 != visWant2) *pVis2 = visWant2;
    if (*pHid2 != hidWant2) *pHid2 = hidWant2;
    const uint8_t wantNav = mass ? uint8_t{1} : g_navFound;
    if (*pUseNav != wantNav) *pUseNav = wantNav;
    g_crowdFarPhysActive = mass ? 1 : 0;
}

// --- 3. AIBudget (dynamic combat/crowd setting scaling) ---
bool g_aiSaved = false;
int g_htFound = 10;
int g_avoidFound = 10;
uint32_t g_hitFound = 5;

void UpdateAIBudget(int tier) {
    if (!g_crowdAIBudgetOn) return;
    auto* pHT = reinterpret_cast<int*>(Exe(kRvaHeadTrackPerFrame));
    auto* pAvoid = reinterpret_cast<int*>(Exe(kRvaMaxActorsToAvoid));
    auto* pHit = reinterpret_cast<uint32_t*>(Exe(kRvaMaxNumActorHit));

    if (!g_aiSaved) {
        g_htFound = *pHT;
        g_avoidFound = *pAvoid;
        g_hitFound = *pHit;
        g_aiSaved = true;
        Line("[CrowdEngine] AIBudget ready (headTrack=%d, maxAvoid=%d, maxHit=%u)",
             g_htFound, g_avoidFound, g_hitFound);
    }

    const int wantHT = (tier >= 2) ? (g_htFound > 4 ? 4 : g_htFound)
                     : (tier == 1) ? (g_htFound > 6 ? 6 : g_htFound) : g_htFound;
    const int wantAvoid = (tier >= 2) ? (g_avoidFound > 4 ? 4 : g_avoidFound)
                        : (tier == 1) ? (g_avoidFound > 6 ? 6 : g_avoidFound) : g_avoidFound;
    const uint32_t wantHit = (tier >= 2) ? (g_hitFound > 4 ? 4u : g_hitFound) : g_hitFound;

    if (*pHT != wantHT) *pHT = wantHT;
    if (*pAvoid != wantAvoid) *pAvoid = wantAvoid;
    if (*pHit != wantHit) *pHit = wantHit;
}

// --- 4. ProcessLists heartbeat & MassMode ---
using ProcessListsUpdateFn = void(__thiscall*)(void*);
ProcessListsUpdateFn g_origProcessListsUpdate = nullptr;

using LookupREFRByHandleFn = bool(__cdecl*)(uint32_t* refHandle, uintptr_t* refrOut);

// Release BSHandleRefObject refcount incremented by LookupREFRByHandle (0x004A9180).
// Verified in SKSE 1.7.3 GameReferences.h: handleRefObject is at TESObjectREFR+0x14,
// m_uiRefCount is at +0x18, bits 0..9 (0x3FF) hold the 10-bit refcount.
// Failing to decrement overflows into bit 10 (isHandleSet) in ~4 min and corrupts actor handles!
inline void DecRefHandleSafe(uintptr_t refr) {
    if (!refr) return;
    auto* pRefCount = reinterpret_cast<volatile LONG*>(refr + 0x18);
    const LONG oldRc = *pRefCount;
    if ((oldRc & 0x3FF) > 0) {
        const LONG newRc = InterlockedDecrement(pRefCount);
        if ((newRc & 0x3FF) == 0) {
            void** hvtbl = *reinterpret_cast<void***>(refr + 0x14);
            if (hvtbl && hvtbl[1]) {
                using DeleteThisFn = void(__thiscall*)(void*);
                reinterpret_cast<DeleteThisFn>(hvtbl[1])(reinterpret_cast<void*>(refr + 0x14));
            }
        }
    }
}


// --- 4b. Post-combat frozen NPC detector & safe recovery (handle-only across frames) ---
constexpr int kMaxTrackedPostCombat = 64;
struct PostCombatTrack {
    uint32_t handle;
    bool wasInCombat;
    bool flagged;
    DWORD exitCombatMs;
    DWORD lastSeenMs;
    DWORD lastMoveMs;
    DWORD lastResetMs;
    float x, y, z;
};
static PostCombatTrack g_pcTrack[kMaxTrackedPostCombat] = {};
// Verified directly in TESV.exe 1.9.32.0 via Papyrus native Actor::EvaluatePackage (0x004DA690 -> call 0x002BE790)
static constexpr uintptr_t kDefaultEvalPkgRva = 0x002BE790;
static uintptr_t g_evalPkgRva = kDefaultEvalPkgRva;

static constexpr float kAutoUnfreezeMaxDist2 = 1200.0f * 1200.0f;
// Verified directly in TESV.exe 1.9.32.0:
//   Actor::GetEquippedWeapon(bool abLeftHand): RVA 0x002E0D20 (__thiscall, returns TESForm*)
//   GetItemType(TESForm* item):                RVA 0x0004AB30 (__cdecl, returns 1..6 for melee weapons)
static constexpr uintptr_t kRvaGetEquippedWeapon = 0x002E0D20;
static constexpr uintptr_t kRvaGetItemType       = 0x0004AB30;

static bool IsMeleeWeaponEquippedSafe(uintptr_t refr) {
    __try {
        using GetEquippedWeaponFn = const void*(__thiscall*)(void*, bool);
        using GetItemTypeFn = int32_t(__cdecl*)(const void*);
        auto getWeap = reinterpret_cast<GetEquippedWeaponFn>(g_exe + kRvaGetEquippedWeapon);
        auto getType = reinterpret_cast<GetItemTypeFn>(g_exe + kRvaGetItemType);
        const void* rightWeap = getWeap(reinterpret_cast<void*>(refr), false);
        if (rightWeap) {
            const int32_t t = getType(rightWeap);
            if (t >= 1 && t <= 6) return true;
        }
        const void* leftWeap = getWeap(reinterpret_cast<void*>(refr), true);
        if (leftWeap) {
            const int32_t t = getType(leftWeap);
            if (t >= 1 && t <= 6) return true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

static void TrackActorPostCombat(uint32_t handle, uintptr_t refr, bool inCombat, float dist2, float ax, float ay, float az, DWORD nowMs) {
    if (!g_autoUnfreezeNpc || handle == 0 || !refr) return;
    int slot = -1;
    int oldest = 0;
    DWORD oldestMs = 0xFFFFFFFFu;
    for (int i = 0; i < kMaxTrackedPostCombat; ++i) {
        if (g_pcTrack[i].handle == handle) {
            slot = i;
            break;
        }
        if (g_pcTrack[i].handle == 0) {
            slot = i;
        } else if (g_pcTrack[i].lastSeenMs < oldestMs) {
            oldestMs = g_pcTrack[i].lastSeenMs;
            oldest = i;
        }
    }
    if (slot < 0) slot = oldest;
    PostCombatTrack& t = g_pcTrack[slot];

    // Only track and unfreeze actors currently in combat and near the player (close-quarters range).
    // Never dispatch EvaluatePackage post-combat or to distant actors.
    if (!inCombat || dist2 > kAutoUnfreezeMaxDist2) {
        if (t.handle == handle) {
            t.handle = 0;
            t.wasInCombat = false;
            t.flagged = false;
            t.exitCombatMs = 0;
        }
        return;
    }

    if (t.handle != handle) {
        t.handle = handle;
        t.wasInCombat = true;
        t.flagged = false;
        t.exitCombatMs = 0;
        t.lastSeenMs = nowMs;
        t.lastMoveMs = nowMs;
        t.lastResetMs = 0;
        t.x = ax; t.y = ay; t.z = az;
        return;
    }

    t.lastSeenMs = nowMs;
    const float dx = ax - t.x, dy = ay - t.y, dz = az - t.z;
    const float move2 = dx * dx + dy * dy + dz * dz;
    if (move2 > 36.0f) {  // moved > 6 units
        t.x = ax; t.y = ay; t.z = az;
        t.lastMoveMs = nowMs;
    }

    t.wasInCombat = true;
    t.exitCombatMs = 0;
    // Detect nearby NPCs frozen mid-combat (stationary > 4.5s, 12s per-actor cooldown)
    const DWORD stuckMs = nowMs - t.lastMoveMs;
    if (stuckMs >= 4500u && (t.lastResetMs == 0 || (nowMs - t.lastResetMs) >= 12000u)) {
        const uint16_t combatOff = g_off.combat ? g_off.combat : 0xD8;
        const uint16_t procOff = g_off.process ? g_off.process : 0x88;
        const uintptr_t cc = *reinterpret_cast<const uintptr_t*>(refr + combatOff);
        const uintptr_t proc = *reinterpret_cast<const uintptr_t*>(refr + procOff);
        const uint32_t formId = *reinterpret_cast<const uint32_t*>(refr + 0x0C);
        const uint32_t actorState = *reinterpret_cast<const uint32_t*>(refr + 0x68);
        if (proc != 0 && cc != 0 && g_evalPkgRva != 0 && IsMeleeWeaponEquippedSafe(refr)) {
            t.lastResetMs = nowMs;
            const LONG64 cnt = InterlockedIncrement64(&g_unfrozenNpcCount);
            __try {
                using EvalPkgFn = void(__thiscall*)(void*, bool, bool);
                auto evalFn = reinterpret_cast<EvalPkgFn>(g_exe + g_evalPkgRva);
                evalFn(reinterpret_cast<void*>(refr), false, false);
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
            Line("[AutoUnfreeze] Dispatched EvaluatePackage to NEAR IN-COMBAT stuck NPC form=%08X h=%08X cc=%08X state=%08X dist=%.0f stuckMs=%lu (total=%lld)",
                 formId, handle, static_cast<uint32_t>(cc), actorState,
                 std::sqrt(dist2), static_cast<unsigned long>(stuckMs), cnt);
        }
    }
}

void ScanNearbyActorsSafe(uintptr_t pl, uint32_t& outNear, uint32_t& outCombat, uint32_t& outTotal) {
    outNear = 0;
    outCombat = 0;
    outTotal = 0;
    if (!pl) return;

    const float radius = (g_crowdRadius > 256.0f && g_crowdRadius < 25000.0f) ? g_crowdRadius : 5000.0f;
    const float radius2 = radius * radius;
    const auto lookupFn = reinterpret_cast<LookupREFRByHandleFn>(Exe(kRvaLookupREFRByHandle));
    const uintptr_t player = g_player;
    const uint16_t combatOff = g_off.combat ? g_off.combat : 0xD8;

    static DWORD g_lastScanDiagMs = 0;
    static int g_scanDiagCount = 0;
    uint32_t lookupOk = 0;
    uint32_t near10k = 0;
    uint32_t near20k = 0;
    uint32_t behindCount = 0;
    float minDist2 = 1.0e30f;
    float closestX = 0.0f, closestY = 0.0f, closestZ = 0.0f;
    uint32_t closestForm = 0;
    float px = 0.0f, py = 0.0f, pz = 0.0f;
    float fwdX = 0.0f, fwdY = 1.0f;
    bool hitExcept = false;
    static float s_prevPx = 0.0f, s_prevPy = 0.0f, s_prevPz = 0.0f;
    static uintptr_t s_prevCell = 0;
    static bool s_prevInterior = false;
    static DWORD s_prevPosMs = 0;

    __try {
        // Read player world position (+0x34 verified in SKSE 1.7.3 GameReferences.h)
        if (!player) {
            if (HasAddr(aLookupForm)) g_player = Call<uintptr_t>(Addr(aLookupForm), 0x14u);
            return;
        }
        px = *reinterpret_cast<const float*>(player + 0x34);
        py = *reinterpret_cast<const float*>(player + 0x38);
        pz = *reinterpret_cast<const float*>(player + 0x3C);
        // TESObjectREFR::rot.z (yaw in radians) sits at +0x30 right before pos (+0x34).
        const float rotZ = *reinterpret_cast<const float*>(player + 0x30);
        if (std::isfinite(rotZ)) {
            fwdX = std::sin(rotZ);
            fwdY = std::cos(rotZ);
        }

        // Verified TESV.exe 1.9.32.0 ProcessLists tArray<ActorHandle> layout (12 bytes each: data+0, cap+4, count+8):
        //   +0x28 = highActorHandles        (active/rendered/combat actors right next to the player)
        //   +0x34 = lowActorHandles         (all distant/unloaded actors in Skyrim — NOT iterated, count only!)
        //   +0x40 = middleHighActorHandles  (nearby cell/transition actors)
        //   +0x4C = middleLowActorHandles   (outer actors)
        const uintptr_t lists[2] = {pl + 0x28, pl + 0x40};
        const uint32_t hiCnt = *reinterpret_cast<const uint32_t*>(pl + 0x28 + 8);
        const uint32_t hiCap = *reinterpret_cast<const uint32_t*>(pl + 0x28 + 4);
        const uint32_t loCnt = *reinterpret_cast<const uint32_t*>(pl + 0x34 + 8);
        const uint32_t loCap = *reinterpret_cast<const uint32_t*>(pl + 0x34 + 4);
        const uint32_t mhCnt = *reinterpret_cast<const uint32_t*>(pl + 0x40 + 8);
        const uint32_t mhCap = *reinterpret_cast<const uint32_t*>(pl + 0x40 + 4);
        const uint32_t mlCnt = *reinterpret_cast<const uint32_t*>(pl + 0x4C + 8);
        const uint32_t mlCap = *reinterpret_cast<const uint32_t*>(pl + 0x4C + 4);
        const uint32_t listSizes[4] = {hiCnt, mhCnt, mlCnt, loCnt};
        const uint32_t listCaps[4] = {hiCap, mhCap, mlCap, loCap};
        uint32_t sameCellNear = 0;

        // Verified directly in TESV.exe 1.9.32.0:
        //   TESObjectREFR::parentCell = +0x40 (VA 0x00903A50: mov eax, [eax+0x40])
        //   TESObjectCELL::IsInterior = +0x2C & 1 (VA 0x00900F90: mov al, [eax+0x2C]; and al, 1)
        const uintptr_t playerCell = *reinterpret_cast<const uintptr_t*>(player + 0x40);
        const bool playerInterior = playerCell && ((*reinterpret_cast<const uint8_t*>(playerCell + 0x2C)) & 0x01u) != 0;

        // Real character speed (units/sec): exterior-to-exterior cell borders are continuous world coords!
        // Only reset on interior<->exterior transitions or genuine teleports/fast travel.
        const DWORD velNowMs = GetTickCount();
        const bool sameSpace = (s_prevPosMs != 0) &&
                               (s_prevCell == playerCell || (!playerInterior && !s_prevInterior));
        if (sameSpace) {
            const DWORD dtMs = velNowMs - s_prevPosMs;
            if (dtMs >= 100u && dtMs <= 2500u) {
                const float vdx = px - s_prevPx, vdy = py - s_prevPy, vdz = pz - s_prevPz;
                const float dist = std::sqrt(vdx * vdx + vdy * vdy + vdz * vdz);
                // Ignore genuine fast-travel/teleport jumps (> 8000 units per tick)
                if (dist < 8000.0f) {
                    const float instSpeed = dist * (1000.0f / static_cast<float>(dtMs));
                    const float prevSpd = g_crowdPlayerSpeed;
                    const float alpha = (instSpeed > prevSpd) ? 0.50f : 0.25f;  // fast attack, smooth decay
                    g_crowdPlayerSpeed = (prevSpd > 1.0f) ? (prevSpd + alpha * (instSpeed - prevSpd)) : instSpeed;
                }
            }
        } else {
            g_crowdPlayerSpeed = 0.0f;
        }
        s_prevPx = px; s_prevPy = py; s_prevPz = pz;
        s_prevCell = playerCell;
        s_prevInterior = playerInterior;
        s_prevPosMs = velNowMs;

        // Track already-seen actors across lists so nobody is double-counted
        uintptr_t seen[512];
        int seenCount = 0;

        for (int l = 0; l < 2; ++l) {
            const uintptr_t arrData = *reinterpret_cast<const uintptr_t*>(lists[l]);
            const uint32_t arrCap = *reinterpret_cast<const uint32_t*>(lists[l] + 4);
            const uint32_t arrSize = *reinterpret_cast<const uint32_t*>(lists[l] + 8);
            // Strict tArray validation so we never walk garbage memory
            if (!arrData || arrSize == 0 || arrSize > 2048 || arrCap < arrSize || arrCap > 4096) continue;
            outTotal += arrSize;

            const uint32_t* handles = reinterpret_cast<const uint32_t*>(arrData);
            for (uint32_t i = 0; i < arrSize; ++i) {
                uint32_t h = handles[i];
                if (h == 0 || h == 0x00100000u) continue;
                uintptr_t refr = 0;
                if (!lookupFn(&h, &refr) || !refr) continue;
                ++lookupOk;

                bool dup = false;
                if (refr == player) {
                    dup = true;
                } else {
                    for (int k = 0; k < seenCount; ++k) {
                        if (seen[k] == refr) { dup = true; break; }
                    }
                    if (!dup && seenCount < 512) seen[seenCount++] = refr;
                }

                if (!dup) {
                    const uintptr_t actorCell = *reinterpret_cast<const uintptr_t*>(refr + 0x40);
                    const bool sameCell = (playerCell != 0 && actorCell == playerCell);
                    // In interiors, ignore actors from OTHER cells that happen to share coordinates near (0,0,0)!
                    const bool cellOk = !playerInterior || sameCell;

                    const float ax = *reinterpret_cast<const float*>(refr + 0x34);
                    const float ay = *reinterpret_cast<const float*>(refr + 0x38);
                    const float az = *reinterpret_cast<const float*>(refr + 0x3C);
                    const float dx = ax - px;
                    const float dy = ay - py;
                    const float dz = az - pz;
                    const float d2 = dx * dx + dy * dy + dz * dz;
                    if (cellOk) {
                        if (d2 < minDist2) {
                            minDist2 = d2;
                            closestX = ax; closestY = ay; closestZ = az;
                            closestForm = *reinterpret_cast<const uint32_t*>(refr + 0x0C);
                        }
                        if (d2 <= 10000.0f * 10000.0f) ++near10k;
                        if (d2 <= 20000.0f * 20000.0f) ++near20k;

                        if (d2 <= radius2) {
                            ++outNear;
                            if (sameCell) ++sameCellNear;
                            // Directional prioritization: skip expensive combat/HiZ checks for distant actors behind the camera.
                            const float dot = dx * fwdX + dy * fwdY;
                            const bool behindFar = (dot < 0.0f) && (d2 > 600.0f * 600.0f);
                            if (dot < 0.0f) ++behindCount;
                            if (!behindFar) {
                                // Verified in SKSE 1.7.3 GameReferences.h: Actor::IsInCombat(void) is vtable slot 0xE2 (byte offset 0x388)
                                bool inCombat = false;
                                void** vtbl = *reinterpret_cast<void***>(refr);
                                if (vtbl) {
                                    using IsInCombatFn = bool(__thiscall*)(void*);
                                    auto fn = reinterpret_cast<IsInCombatFn>(vtbl[0xE2]);
                                    if (fn) {
                                        inCombat = fn(reinterpret_cast<void*>(refr));
                                    }
                                }
                                if (!inCombat && combatOff) {
                                    const uintptr_t cc = *reinterpret_cast<const uintptr_t*>(refr + combatOff);
                                    if (cc != 0) inCombat = true;
                                }
                                if (inCombat) ++outCombat;
                                TrackActorPostCombat(h, refr, inCombat, d2, ax, ay, az, GetTickCount());
                                HiZTestSphereWorld(px, py, pz, ax, ay, az, 90.0f);
                            }
                        }
                    }
                }

                // Always release the refcount acquired by LookupREFRByHandle!
                DecRefHandleSafe(refr);
            }
        }

        g_crowdBehindActors = static_cast<LONG>(behindCount);
        const DWORD diagNow = GetTickCount();
        const bool suspiciousEmpty = (outTotal > 0 && outNear == 0);
        const bool suspiciousCrowd = (outNear >= 50);
        if ((suspiciousEmpty || suspiciousCrowd) && g_scanDiagCount < 16 &&
            (g_lastScanDiagMs == 0 || (diagNow - g_lastScanDiagMs) >= 15000u)) {
            g_lastScanDiagMs = diagNow;
            ++g_scanDiagCount;
            Line("[CrowdEngine] ScanDiag #%d: total=%u lookupOk=%u near=%u sameCell=%u (10k=%u 20k=%u) lists=[hi=%u/%u mh=%u/%u ml=%u/%u low=%u/%u] pCell=%08X(int=%d) pos=(%.1f,%.1f,%.1f) minDist=%.1f closest=%08X except=%d",
                 g_scanDiagCount, outTotal, lookupOk, outNear, sameCellNear, near10k, near20k,
                 listSizes[0], listCaps[0], listSizes[1], listCaps[1],
                 listSizes[2], listCaps[2], listSizes[3], listCaps[3],
                 static_cast<uint32_t>(playerCell), playerInterior ? 1 : 0,
                 px, py, pz,
                 (minDist2 < 1.0e29f) ? std::sqrt(minDist2) : -1.0f,
                 closestForm, hitExcept ? 1 : 0);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        hitExcept = true;
    }
}

void __fastcall HookProcessListsUpdate(void* self, void* /*edx*/) {
    // Live frame-time & FPS tracking
    LARGE_INTEGER nowQpc;
    QueryPerformanceCounter(&nowQpc);
    if (g_lastFrameQpc.QuadPart != 0 && g_msPerTick > 0.0) {
        const float dtMs = static_cast<float>((nowQpc.QuadPart - g_lastFrameQpc.QuadPart) * g_msPerTick);
        if (dtMs > 0.5f && dtMs < 2000.0f) {
            const float prev = g_crowdFrameMs;
            const float smooth = (prev > 0.1f) ? (prev + 0.12f * (dtMs - prev)) : dtMs;
            g_crowdFrameMs = smooth;
            g_crowdFps = 1000.0f / smooth;
        }
    }
    g_lastFrameQpc = nowQpc;
    EnsureD3D9HooksFromRenderer();

    if (g_crowdEngineOn) {
        const DWORD nowMs = GetTickCount();
        const bool paused = IsGameLikelyPaused(nowMs);
        if (!paused && (g_lastActorScanMs == 0 || (nowMs - g_lastActorScanMs) >= 250u)) {
            g_lastActorScanMs = nowMs;
            uint32_t nearA = 0, combatA = 0, totalA = 0;
            ScanNearbyActorsSafe(reinterpret_cast<uintptr_t>(self), nearA, combatA, totalA);
            g_crowdActors = static_cast<LONG>(nearA);
            g_crowdCombatActors = static_cast<LONG>(combatA);
            g_crowdTotalLoaded = static_cast<LONG>(totalA);

            const int prevTier = static_cast<int>(g_crowdTier);
            int rawTier = prevTier;
            // Real proximity + combat tiers (ignores distant animals/guards outside CrowdRadius)
            if (combatA >= 4 || nearA >= 15) {
                rawTier = 2;  // MASS battle / dense crowd
            } else if (prevTier == 2 && (combatA >= 3 || nearA >= 12)) {
                rawTier = 2;
            } else if (combatA >= 2 || nearA >= 6) {
                rawTier = 1;  // Busy city / light skirmish
            } else if (prevTier >= 1 && (combatA >= 1 || nearA >= 4)) {
                rawTier = 1;
            } else {
                rawTier = 0;
            }

            // Smooth tier hysteresis: climb immediately on combat/crowd spikes,
            // hold current tier for 2500ms before stepping down to prevent ping-pong.
            static DWORD g_tierDownSinceMs = 0;
            int tier = prevTier;
            if (rawTier > prevTier) {
                tier = rawTier;
                g_tierDownSinceMs = 0;
            } else if (rawTier < prevTier) {
                if (g_tierDownSinceMs == 0) {
                    g_tierDownSinceMs = nowMs;
                } else if ((nowMs - g_tierDownSinceMs) >= 2500u) {
                    tier = rawTier;
                    g_tierDownSinceMs = 0;
                }
            } else {
                g_tierDownSinceMs = 0;
            }

            if (tier != prevTier) {
                g_crowdTier = tier;
                g_crowdMassMode = (tier >= 2) ? 1 : 0;
                const char* name = (tier == 2) ? "MASS" : (tier == 1 ? "MED" : "NORMAL");
                Line("[CrowdEngine] Tier -> %s (near=%u, combat=%u, total=%u, radius=%.0f)",
                     name, nearA, combatA, totalA, g_crowdRadius);
            }
        }

        // FPS-first decoupling: keep MED baseline optimizations always active when CrowdAlwaysOptimize=1
        // (even in cities with no combat or low nearby count), escalating to MASS in heavy fights.
        if (IsGameplayStageActive(kStageCrowdOpt)) {
            const int optTier = g_crowdAlwaysOptimize ? 2 : static_cast<int>(g_crowdTier);
            UpdateFaceLimit(optTier);
            UpdateFarPhysics(optTier >= 1);
            UpdateAIBudget(optTier);
        }
        if (!paused && IsGameplayStageActive(kStageFastShadows)) {
            UpdateFastShadows(static_cast<int>(g_crowdTier), g_crowdFps);
        }
        FlushIniIfDirty(false);
    }

    TickGameplayActivationSequence();
    if (IsGameplayStageActive(kStageOverlayHelper)) {
        OverlayFpsHelperTick(GetTickCount());
    }
    DrainDeferredSpellEvents();

    if (g_origProcessListsUpdate) {
        g_origProcessListsUpdate(self);
    }
}

// --- 5. PhysicsPace (SetStepTime hook at 0x00694747 -> 0x00D0DB50) ---
using SetStepTimeFn = void(__cdecl*)(float delta, int complex, int arg3);
SetStepTimeFn g_origSetStepTime = nullptr;
float g_avgDelta = 0.0f;
bool g_twoSteps = false;

void __cdecl HookSetStepTime(float delta, int complex, int arg3) {
    if (!g_crowdEngineOn || !g_crowdPhysicsPaceOn || !IsGameplayStageActive(kStageCrowdOpt) || complex != 0 || IsGameLikelyPaused() ||
        (!g_crowdAlwaysOptimize && g_crowdTier == 0) || !(delta > 0.0f) || !std::isfinite(delta)) {
        g_avgDelta = 0.0f;
        g_twoSteps = false;
        g_origSetStepTime(delta, complex, arg3);
        return;
    }

    const float scale = *reinterpret_cast<const float*>(Exe(kRvaTimeScale));
    const float maxTime = *reinterpret_cast<const float*>(Exe(kRvaMaxTime));
    const float shortStep = maxTime * scale;
    const float longStep = (shortStep > (1.0f / 30.0f) * scale) ? shortStep : (1.0f / 30.0f) * scale;
    if (!(shortStep > 0.0f) || !std::isfinite(shortStep) || !(longStep > 0.0f)) {
        g_origSetStepTime(delta, complex, arg3);
        return;
    }

    g_avgDelta = (g_avgDelta > 0.0f) ? (g_avgDelta + 0.25f * (delta - g_avgDelta)) : delta;
    if (g_twoSteps) {
        if (g_avgDelta < 1.15f * longStep) g_twoSteps = false;
    } else {
        if (g_avgDelta > 1.25f * longStep) g_twoSteps = true;
    }

    const float stepLen = g_twoSteps
        ? std::clamp(g_avgDelta * 0.5f, shortStep, longStep)
        : std::clamp(g_avgDelta, shortStep, longStep);
    const float maxFrame = g_twoSteps ? (2.0f * stepLen) : stepLen;

    auto* pFrameDelta = reinterpret_cast<float*>(Exe(kRvaFrameDelta));
    auto* pStep = reinterpret_cast<float*>(Exe(kRvaStepLen));
    auto* pFrameTime = reinterpret_cast<float*>(Exe(kRvaFrameTime));
    auto* pCarry = reinterpret_cast<float*>(Exe(kRvaCarry));

    *pFrameDelta = delta;
    *pStep = stepLen;

    float sim = *pCarry + delta;
    if (sim > maxFrame) sim = maxFrame;
    float carry = (*pCarry + delta) - sim;
    // Cap carry-over to at most 1 step so slow frames never snowball after a combat spike.
    if (carry > stepLen) carry = stepLen;
    if (carry < 0.0f) carry = 0.0f;

    *pFrameTime = sim;
    *pCarry = carry;
    InterlockedIncrement64(&g_crowdPacedFrames);
}

// --- 6. ScriptGuard (HandlePolicy vtable slot 4: GetHandleForObject) ---
using GetHandleFn = uint64_t(__thiscall*)(const void*, uint32_t, const void*);
GetHandleFn g_origGetHandle = nullptr;

bool IsDeadObject(const void* obj) {
    if (!obj) return false;
    uintptr_t vtbl = 0;
    __try {
        vtbl = *reinterpret_cast<const uintptr_t*>(obj);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
    if (vtbl >= g_exe && vtbl < g_imageEnd) return false;
    if (vtbl < 0x10000) return true;

    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<const void*>(vtbl), &mbi, sizeof(mbi))) return true;
    constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                                PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return mbi.State != MEM_COMMIT || (mbi.Protect & kReadable) == 0 ||
           (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0;
}

uint64_t __fastcall HookGetHandleForObject(const void* self, void* /*edx*/, uint32_t type, const void* src) {
    if (g_crowdEngineOn && g_crowdScriptGuardOn && src && IsDeadObject(src)) {
        const LONG64 hits = InterlockedIncrement64(&g_crowdScriptGuardHits);
        if (hits <= 20) {
            Line("[CrowdEngine] SCRIPTGUARD: dead object (type=0x%X, ptr=%p) -> returning None%s",
                 type, src, hits == 20 ? " (further logs suppressed)" : "");
        }
        src = nullptr;
    }
    return g_origGetHandle(self, type, src);
}

}  // namespace

void InstallCrowdEngine() {
    g_crowdEngineOn = Ini("CrowdEngine", 1) != 0;
    g_crowdMidThreshold = static_cast<int>(Ini("CrowdMidThreshold", 35));
    if (g_crowdMidThreshold < 10) g_crowdMidThreshold = 10;
    g_crowdMassThreshold = static_cast<int>(Ini("CrowdMassThreshold", 60));
    if (g_crowdMassThreshold < 15) g_crowdMassThreshold = 15;

    g_crowdFaceLimitOn = Ini("FaceLimit", 1) != 0;
    g_crowdAnimatedFaces = static_cast<int>(Ini("AnimatedFaces", 50));
    g_crowdAnimatedFacesMass = static_cast<int>(Ini("AnimatedFacesMass", 10));

    g_crowdFarPhysicsOn = Ini("FarPhysics", 1) != 0;
    g_crowdMassNavDist = IniFloat("MassNavMoveDist", 2048.0f);
    g_crowdMassNavDistHidden = IniFloat("MassNavMoveDistHidden", 1024.0f);

    g_crowdPhysicsPaceOn = Ini("PhysicsPace", 1) != 0;
    g_crowdScriptGuardOn = Ini("ScriptGuard", 1) != 0;
    g_crowdAIBudgetOn = Ini("AIBudget", 1) != 0;
    g_crowdAlwaysOptimize = Ini("CrowdAlwaysOptimize", 1) != 0;
    g_crowdRadius = IniFloat("CrowdRadius", 5000.0f);
    g_autoUnfreezeNpc = Ini("AutoUnfreezeNPC", 1) != 0;
    {
        char iniPath[MAX_PATH] = {}, rvaBuf[64] = {};
        snprintf(iniPath, sizeof iniPath, "%sXarxes.ini", g_dir);
        GetPrivateProfileStringA("Xarxes", "EvaluatePackageRVA", "", rvaBuf, sizeof rvaBuf, iniPath);
        if (rvaBuf[0]) {
            char* end = nullptr;
            const unsigned long rva = strtoul(rvaBuf, &end, 16);
            if (end != rvaBuf && rva > 0x1000 && rva < (g_imageEnd - g_exe)) {
                g_evalPkgRva = static_cast<uintptr_t>(rva);
                Line("[AutoUnfreeze] INI override EvaluatePackageRVA=0x%08lX loaded", rva);
            }
        }
    }

    if (!g_crowdEngineOn) {
        Line("[CrowdEngine] disabled in INI");
        return;
    }

    // 1. Hook ProcessLists::Update call site (0x00694895 -> 0x0075D2A0)
    g_origProcessListsUpdate = reinterpret_cast<ProcessListsUpdateFn>(Exe(kRvaProcessListsUpdate));
    if (WriteRelCall(Exe(kRvaProcessListsCallSite),
                     reinterpret_cast<uintptr_t>(&HookProcessListsUpdate),
                     Exe(kRvaProcessListsUpdate))) {
        Line("[CrowdEngine] ProcessLists heartbeat hooked at %08X (MassThreshold=%d)",
             static_cast<uint32_t>(Exe(kRvaProcessListsCallSite)), g_crowdMassThreshold);
    } else {
        Line("[CrowdEngine] ProcessLists heartbeat skipped (unexpected bytes at %08X)",
             static_cast<uint32_t>(Exe(kRvaProcessListsCallSite)));
    }

    // 2. Hook SetStepTime call site (0x00694747 -> 0x00D0DB50) for PhysicsPace
    if (g_crowdPhysicsPaceOn) {
        g_origSetStepTime = reinterpret_cast<SetStepTimeFn>(Exe(kRvaSetStepTime));
        if (WriteRelCall(Exe(kRvaSetStepTimeCallSite),
                         reinterpret_cast<uintptr_t>(&HookSetStepTime),
                         Exe(kRvaSetStepTime))) {
            Line("[CrowdEngine] PhysicsPace hooked at %08X",
                 static_cast<uint32_t>(Exe(kRvaSetStepTimeCallSite)));
        } else {
            Line("[CrowdEngine] PhysicsPace skipped (unexpected bytes at %08X)",
                 static_cast<uint32_t>(Exe(kRvaSetStepTimeCallSite)));
        }
    }

    // 3. Hook SkyrimScript::HandlePolicy vtable slot 4 for ScriptGuard
    if (g_crowdScriptGuardOn) {
        auto* slot = reinterpret_cast<uintptr_t*>(Exe(kRvaHandlePolicyVtbl) + 4 * sizeof(uintptr_t));
        const uintptr_t expected = Exe(kRvaHandlePolicySlot4);
        if (*slot == expected) {
            g_origGetHandle = reinterpret_cast<GetHandleFn>(*slot);
            DWORD oldProt = 0;
            if (VirtualProtect(slot, sizeof(uintptr_t), PAGE_READWRITE, &oldProt)) {
                *slot = reinterpret_cast<uintptr_t>(&HookGetHandleForObject);
                VirtualProtect(slot, sizeof(uintptr_t), oldProt, &oldProt);
                Line("[CrowdEngine] ScriptGuard installed (HandlePolicy slot 4 = %08X)",
                     static_cast<uint32_t>(expected));
            }
        } else {
            Line("[CrowdEngine] ScriptGuard skipped (HandlePolicy slot 4=%08X, expected %08X)",
                 static_cast<uint32_t>(*slot), static_cast<uint32_t>(expected));
        }
    }

    Note("CrowdEngine LE active (FaceLimit=%d FarPhysics=%d PhysicsPace=%d ScriptGuard=%d AIBudget=%d)",
         g_crowdFaceLimitOn ? 1 : 0, g_crowdFarPhysicsOn ? 1 : 0, g_crowdPhysicsPaceOn ? 1 : 0,
         g_crowdScriptGuardOn ? 1 : 0, g_crowdAIBudgetOn ? 1 : 0);
}

}  // namespace ws
