// OverlayFpsHelperLE.cpp — Hides empty RaceMenu/NIOverride overlay shapes on Skyrim LE
// (TESV.exe 1.9.32.0, x86). Port of RaceMenu-Overlay-FPS-Helper (GPLv3 concept).
//
// RaceMenu (nioverride.dll) attaches one drawable shape per overlay slot
// ("Body [Ovl0..N]", "Hands", "Feet", "Face", "[SOvl#]") to every actor even when empty
// (holding "overlays\default.dds"). Each empty slot costs a full D3D9 draw call per pass.
// Setting NiAVObject::m_flags bit 0 (kAppCulled) stops the renderer (and Crius V2) from
// drawing empty slots, and clears kAppCulled the moment a real texture is assigned.
//
// Every struct offset below was verified directly in TESV.exe 1.9.32.0:
//   TESObjectREFR::loadedState      +0x44 -> LoadedState::node +0x20 (or vtable[0x70])
//   NiObjectNET::m_name             +0x08 (const char*, BSFixedString)
//   NiAVObject::m_flags             +0x98 (uint32_t, bit 0 = kAppCulled)
//   NiNode::GetAsNiNode             vtable[3] (+0x0C)
//   NiNode::m_children.data         +0xAC (NiAVObject**)
//   NiNode::m_children.capacity     +0xB2 (uint16_t firstFreeEntry)
//   NiGeometry::GetAsNiGeometry     vtable[7] (+0x1C)
//   NiGeometry::m_spEffectState     +0xA8 (BSShaderProperty*)
//   BSLightingShaderProperty::mat   +0x3C (BSLightingShaderMaterial*)
//   BSLightingShaderMaterial::txSet +0x50 (BSShaderTextureSet*)
//   BSShaderTextureSet::GetTexPath  vtable[33] (+0x84) (const char* __thiscall(uint32_t idx))
#include "Common.h"
#include <cctype>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace ws {

bool g_overlayHelperOn = true;
volatile LONG g_ovlHidden = 0;
volatile LONG g_ovlActors = 0;
volatile LONG g_ovlShapes = 0;
volatile LONG64 g_ovlCulledTotal = 0;
volatile LONG64 g_ovlShownTotal = 0;

namespace {

constexpr uintptr_t kRvaProcessListsPtr     = 0x00EE32E8;  // VA 0x012E32E8
constexpr uintptr_t kRvaLookupREFRByHandle  = 0x000A9180;  // VA 0x004A9180
constexpr uint32_t  kMaxActorsPerScan       = 256;
constexpr uint32_t  kMaxSceneDepth          = 24;
constexpr uint32_t  kMaxChildrenPerNode     = 512;
constexpr size_t    kMaxShapesPerActor      = 128;
constexpr DWORD     kDefaultIntervalMs      = 100;
constexpr DWORD     kDefaultRescanMs        = 1000;

constexpr size_t kOffRefrFormId      = 0x0C;
constexpr size_t kOffRefrLoadedState = 0x44;
constexpr size_t kOffLoadedNode      = 0x20;
constexpr size_t kOffNiName          = 0x08;
constexpr size_t kOffNiFlags         = 0x98;
constexpr size_t kOffNiNodeData      = 0xAC;
constexpr size_t kOffNiNodeCount     = 0xB2;
constexpr size_t kOffGeomEffect      = 0xA8;
constexpr size_t kOffLspMaterial     = 0x3C;
constexpr size_t kOffMatTexSet       = 0x50;
constexpr size_t kVtblAsNiNode       = 0x0C;  // vtable[3]
constexpr size_t kVtblAsNiGeom       = 0x1C;  // vtable[7]
constexpr size_t kVtblTexSetGetPath  = 0x84;  // vtable[33]
constexpr uint32_t kFlagAppCulled    = 0x01;

struct ActorCache {
    uintptr_t root = 0;  // identity only
    std::vector<uintptr_t> shapes;
    DWORD nextRescanMs = 0;
    uint64_t seenTick = 0;
};

using LookupREFRByHandleFn = bool(__cdecl*)(uint32_t* refHandle, uintptr_t* refrOut);
using AsCastFn = uintptr_t(__fastcall*)(uintptr_t obj, uintptr_t edx);
using GetTexPathFn = const char*(__fastcall*)(uintptr_t texSet, uintptr_t edx, uint32_t idx);

CRITICAL_SECTION g_cacheCs;
bool g_cacheCsInit = false;
volatile LONG g_tickBusy = 0;

std::unordered_map<uint32_t, ActorCache> g_cache;  // guarded by g_cacheCs
uint64_t g_tick = 0;
DWORD g_lastScanMs = 0;
bool g_initialized = false;
bool g_nioverridePresent = false;
DWORD g_intervalMs = kDefaultIntervalMs;
DWORD g_rescanMs = kDefaultRescanMs;
bool g_includePlayer = true;

inline bool EqI(char a, char b) {
    return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
}

inline bool EndsWithI(const char* s, size_t n, const char* suffix) {
    const size_t m = std::strlen(suffix);
    if (n < m) return false;
    for (size_t i = 0; i < m; ++i) {
        if (!EqI(s[n - m + i], suffix[i])) return false;
    }
    return true;
}

// Matches "Body [Ovl12]", "Hands [SOvl0]", "Face [Ovl0]", etc. (zero allocations).
bool IsOverlayName(const char* n) {
    if (!n) return false;
    const size_t len = std::strlen(n);
    if (len < 7 || n[len - 1] != ']') return false;
    const char* p = n + len - 1;
    while (p > n && *p != '[') --p;
    if (*p != '[' || p == n) return false;
    ++p;
    if (EqI(p[0], 's')) ++p;
    return EqI(p[0], 'o') && EqI(p[1], 'v') && EqI(p[2], 'l');
}

bool IsBlankTexture(const char* tex) {
    if (!tex || !*tex) return true;
    const size_t n = std::strlen(tex);
    return EndsWithI(tex, n, "overlays\\default.dds") || EndsWithI(tex, n, "overlays/default.dds");
}

inline bool IsValidPtr(uintptr_t p) {
    return p >= 0x00010000u && p < 0xFFFE0000u && (p & 3u) == 0;
}

inline void DecRefHandleSafe(uintptr_t refr) {
    if (!IsValidPtr(refr)) return;
    __try {
        volatile LONG* refCount = reinterpret_cast<volatile LONG*>(refr + 0x18);
        if ((*refCount & 0x3FF) > 0) {
            InterlockedDecrement(refCount);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

inline uintptr_t GetRefrNode(uintptr_t refr) {
    if (!IsValidPtr(refr)) return 0;
    __try {
        const uintptr_t ls = *reinterpret_cast<const uintptr_t*>(refr + kOffRefrLoadedState);
        if (!IsValidPtr(ls)) return 0;
        const uintptr_t node = *reinterpret_cast<const uintptr_t*>(ls + kOffLoadedNode);
        return IsValidPtr(node) ? node : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

void WalkSceneGraph(uintptr_t obj, uint32_t depth, std::vector<uintptr_t>& outShapes) {
    if (!IsValidPtr(obj) || depth > kMaxSceneDepth || outShapes.size() >= kMaxShapesPerActor) return;

    __try {
        const uintptr_t vtbl = *reinterpret_cast<const uintptr_t*>(obj);
        if (!IsValidPtr(vtbl)) return;

        // Check NiGeometry::GetAsNiGeometry (vtable[7])
        const uintptr_t asGeomFn = *reinterpret_cast<const uintptr_t*>(vtbl + kVtblAsNiGeom);
        if (asGeomFn && reinterpret_cast<AsCastFn>(asGeomFn)(obj, 0) != 0) {
            const char* name = *reinterpret_cast<const char* const*>(obj + kOffNiName);
            if (name && IsOverlayName(name) && outShapes.size() < kMaxShapesPerActor) {
                outShapes.push_back(obj);
            }
            return;
        }

        // Check NiNode::GetAsNiNode (vtable[3])
        const uintptr_t asNodeFn = *reinterpret_cast<const uintptr_t*>(vtbl + kVtblAsNiNode);
        if (!asNodeFn || reinterpret_cast<AsCastFn>(asNodeFn)(obj, 0) == 0) {
            return;
        }

        const uint16_t count = *reinterpret_cast<const uint16_t*>(obj + kOffNiNodeCount);
        const uintptr_t* data = *reinterpret_cast<const uintptr_t* const*>(obj + kOffNiNodeData);
        if (!data || !IsValidPtr(reinterpret_cast<uintptr_t>(data))) return;

        const uint32_t limit = (count < kMaxChildrenPerNode) ? count : kMaxChildrenPerNode;
        for (uint32_t i = 0; i < limit && outShapes.size() < kMaxShapesPerActor; ++i) {
            const uintptr_t child = data[i];
            if (IsValidPtr(child)) {
                WalkSceneGraph(child, depth + 1, outShapes);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void UpdateShape(uintptr_t geom, int& hidden, int& shapes) {
    if (!IsValidPtr(geom)) return;
    __try {
        const uintptr_t vtbl = *reinterpret_cast<const uintptr_t*>(geom);
        if (!IsValidPtr(vtbl)) return;
        const char* name = *reinterpret_cast<const char* const*>(geom + kOffNiName);
        if (!name || !IsOverlayName(name)) return;  // guard against recycled geometry pointer

        ++shapes;

        const uintptr_t effect = *reinterpret_cast<const uintptr_t*>(geom + kOffGeomEffect);
        if (!IsValidPtr(effect)) return;

        const uintptr_t mat = *reinterpret_cast<const uintptr_t*>(effect + kOffLspMaterial);
        if (!IsValidPtr(mat)) return;

        const uintptr_t texSet = *reinterpret_cast<const uintptr_t*>(mat + kOffMatTexSet);
        if (!IsValidPtr(texSet)) return;

        const uintptr_t tsVtbl = *reinterpret_cast<const uintptr_t*>(texSet);
        if (!IsValidPtr(tsVtbl)) return;
        const uintptr_t getPathFn = *reinterpret_cast<const uintptr_t*>(tsVtbl + kVtblTexSetGetPath);
        if (!getPathFn) return;

        const char* tex = reinterpret_cast<GetTexPathFn>(getPathFn)(texSet, 0, 0);
        const bool empty = IsBlankTexture(tex);

        uint32_t* flags = reinterpret_cast<uint32_t*>(geom + kOffNiFlags);
        const bool culled = (*flags & kFlagAppCulled) != 0;

        if (empty) {
            if (!culled) {
                *flags |= kFlagAppCulled;
                InterlockedIncrement64(&g_ovlCulledTotal);
            }
            ++hidden;
        } else if (culled) {
            *flags &= ~kFlagAppCulled;
            InterlockedIncrement64(&g_ovlShownTotal);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void UpdateShapesSafe(const uintptr_t* shapes, size_t count, int& hidden, int& shapesOut) {
    if (!shapes || count == 0 || count > kMaxShapesPerActor) return;
    __try {
        for (size_t i = 0; i < count; ++i) {
            const uintptr_t g = shapes[i];
            if (IsValidPtr(g)) {
                UpdateShape(g, hidden, shapesOut);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

bool ReadFormIdSafe(uintptr_t actor, uint32_t& outFormId) {
    if (!IsValidPtr(actor)) return false;
    __try {
        outFormId = *reinterpret_cast<const uint32_t*>(actor + kOffRefrFormId);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void ScanActor(uintptr_t actor, DWORD nowMs, int& hidden, int& shapes) {
    const uintptr_t root = GetRefrNode(actor);
    if (!root) return;

    uint32_t formId = 0;
    if (!ReadFormIdSafe(actor, formId)) return;

    uintptr_t localShapes[kMaxShapesPerActor];
    size_t localCount = 0;

    if (!g_cacheCsInit) return;
    EnterCriticalSection(&g_cacheCs);
    auto& c = g_cache[formId];
    if (c.root != root || static_cast<int32_t>(nowMs - c.nextRescanMs) >= 0) {
        c.shapes.clear();
        WalkSceneGraph(root, 0, c.shapes);
        c.root = root;
        const DWORD jitter = formId % (g_rescanMs / 2 + 1);
        c.nextRescanMs = nowMs + g_rescanMs + jitter;
    }
    c.seenTick = g_tick;

    const size_t n = c.shapes.size();
    const size_t copyCount = (n <= kMaxShapesPerActor) ? n : kMaxShapesPerActor;
    for (size_t i = 0; i < copyCount; ++i) {
        localShapes[i] = c.shapes[i];
    }
    localCount = copyCount;
    LeaveCriticalSection(&g_cacheCs);

    UpdateShapesSafe(localShapes, localCount, hidden, shapes);
}

bool ReadActorHandlesSafe(uintptr_t pl, uint32_t* outHandles, uint32_t& outCount) {
    outCount = 0;
    __try {
        // ProcessLists::highActorHandles at +0x28: { data+0, cap+4, count+8 }
        const uint32_t* handles = *reinterpret_cast<const uint32_t* const*>(pl + 0x28);
        const uint32_t count = *reinterpret_cast<const uint32_t*>(pl + 0x30);
        if (!handles || !IsValidPtr(reinterpret_cast<uintptr_t>(handles)) || count == 0) {
            return false;
        }
        const uint32_t limit = (count < kMaxActorsPerScan) ? count : kMaxActorsPerScan;
        for (uint32_t i = 0; i < limit; ++i) {
            outHandles[i] = handles[i];
        }
        outCount = limit;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outCount = 0;
        return false;
    }
}

bool LookupActorSafe(LookupREFRByHandleFn lookupFn, uint32_t h, uintptr_t& outRefr) {
    outRefr = 0;
    __try {
        return lookupFn(&h, &outRefr) && outRefr != 0 && IsValidPtr(outRefr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outRefr = 0;
        return false;
    }
}

}  // namespace

void InitOverlayFpsHelper() {
    if (!g_cacheCsInit) {
        InitializeCriticalSection(&g_cacheCs);
        g_cacheCsInit = true;
    }

    g_overlayHelperOn = Ini("OverlayFpsHelper", 1) != 0;
    const int interval = static_cast<int>(Ini("OverlayScanIntervalMs", static_cast<int>(kDefaultIntervalMs)));
    const int rescan   = static_cast<int>(Ini("OverlayRescanMs", static_cast<int>(kDefaultRescanMs)));
    g_intervalMs = (interval >= 50 && interval <= 5000) ? static_cast<DWORD>(interval) : kDefaultIntervalMs;
    g_rescanMs   = (rescan >= 250 && rescan <= 15000) ? static_cast<DWORD>(rescan) : kDefaultRescanMs;
    g_includePlayer = Ini("OverlayIncludePlayer", 1) != 0;

    // Only activate when RaceMenu / NiOverride is actually loaded in the process.
    g_nioverridePresent = (GetModuleHandleA("nioverride.dll") != nullptr) ||
                          (GetModuleHandleA("skee.dll") != nullptr);
    g_initialized = true;

    if (!g_overlayHelperOn) {
        Line("[OverlayHelper] Disabled via INI");
    } else if (!g_nioverridePresent) {
        Line("[OverlayHelper] Standby (nioverride.dll not detected)");
    } else {
        Line("[OverlayHelper] LIVE (interval=%ums rescan=%ums player=%d)",
             g_intervalMs, g_rescanMs, g_includePlayer ? 1 : 0);
    }
}

void ResetOverlayFpsHelper() {
    if (g_cacheCsInit) {
        EnterCriticalSection(&g_cacheCs);
        g_cache.clear();
        LeaveCriticalSection(&g_cacheCs);
    } else {
        g_cache.clear();
    }
    g_ovlHidden = 0;
    g_ovlActors = 0;
    g_ovlShapes = 0;
}

void OverlayFpsHelperTick(DWORD nowMs) {
    if (!g_initialized || !g_overlayHelperOn || !g_nioverridePresent || !g_cacheCsInit) return;
    if (IsGameLikelyPaused(nowMs)) return;
    const DWORD effInterval = (g_ovlHidden == 0 && g_intervalMs < 500u) ? 500u : g_intervalMs;
    if ((nowMs - g_lastScanMs) < effInterval) return;

    // Non-blocking re-entrancy guard: HookProcessListsUpdate can run on AILinearTaskThread.
    if (InterlockedCompareExchange(&g_tickBusy, 1, 0) != 0) return;
    g_lastScanMs = nowMs;

    const uintptr_t player = g_player;
    if (!IsValidPtr(player) || !GetRefrNode(player)) {
        InterlockedExchange(&g_tickBusy, 0);
        return;
    }

    uintptr_t pl = 0;
    const uintptr_t plPtrAddr = g_exe + kRvaProcessListsPtr;
    if (IsValidPtr(plPtrAddr)) {
        pl = *reinterpret_cast<const uintptr_t*>(plPtrAddr);
    }
    if (!IsValidPtr(pl)) {
        InterlockedExchange(&g_tickBusy, 0);
        return;
    }

    const auto lookupFn = reinterpret_cast<LookupREFRByHandleFn>(g_exe + kRvaLookupREFRByHandle);

    ++g_tick;
    int hidden = 0, actors = 0, shapes = 0;
    bool sawPlayer = false;

    uint32_t handlesBuf[kMaxActorsPerScan];
    uint32_t limit = 0;
    if (ReadActorHandlesSafe(pl, handlesBuf, limit)) {
        for (uint32_t i = 0; i < limit; ++i) {
            const uint32_t h = handlesBuf[i];
            if (!h) continue;
            uintptr_t refr = 0;
            if (LookupActorSafe(lookupFn, h, refr)) {
                if (refr == player) {
                    sawPlayer = true;
                    if (g_includePlayer) {
                        ScanActor(player, nowMs, hidden, shapes);
                        ++actors;
                    }
                } else {
                    ScanActor(refr, nowMs, hidden, shapes);
                    ++actors;
                }
                DecRefHandleSafe(refr);
            }
        }
    }

    if (!sawPlayer && g_includePlayer) {
        ScanActor(player, nowMs, hidden, shapes);
        ++actors;
    }

    EnterCriticalSection(&g_cacheCs);
    for (auto it = g_cache.begin(); it != g_cache.end(); ) {
        it = (it->second.seenTick != g_tick) ? g_cache.erase(it) : std::next(it);
    }
    LeaveCriticalSection(&g_cacheCs);

    g_ovlHidden = hidden;
    g_ovlActors = actors;
    g_ovlShapes = shapes;
    InterlockedExchange(&g_tickBusy, 0);
}

}  // namespace ws
