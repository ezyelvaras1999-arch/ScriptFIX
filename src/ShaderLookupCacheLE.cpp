// ShaderLookupCacheLE.cpp — Direct-mapped VS/PS BSTHashMap lookup cache for Skyrim LE (1.9.32.0).
// Hooks verified BSShader::SetShader (RVA 0x008C4E80) and skips repeated LookupVS/LookupPS hash walks.
// Preserves vanilla D3D9 SetVS/SetPS calls so GPU state stays 100% consistent with engine/ENB/reshade.
#include "Common.h"
#include <intrin.h>
#include <cstring>

namespace ws {

bool g_shaderCacheOn = true;
bool g_shaderCacheInstalled = false;
volatile LONG64 g_scVsHits = 0;
volatile LONG64 g_scVsMisses = 0;
volatile LONG64 g_scPsHits = 0;
volatile LONG64 g_scPsMisses = 0;

namespace {

// Verified TESV.exe 1.9.32.0 RVAs (disassembled directly from TESV.exe).
constexpr uintptr_t kRvaSetShader = 0x008C4E80;
constexpr uintptr_t kRvaLookupVS  = 0x008A3F70;
constexpr uintptr_t kRvaLookupPS  = 0x008A3FC0;
constexpr uintptr_t kRvaSetVS     = 0x008CB700;
constexpr uintptr_t kRvaSetPS     = 0x008CBF90;
constexpr uintptr_t kVaCurVS      = 0x01BABFB4;
constexpr uintptr_t kVaCurPS      = 0x01BABFB0;

constexpr uint8_t kExpectedSetShader[11] = {
    0x8B, 0x54, 0x24, 0x04, 0x53, 0x56, 0x68, 0xB4, 0xBF, 0xBA, 0x01
};

struct CacheSlot {
    uintptr_t self;
    uint32_t id;
    uintptr_t shader;
};

// 2048 sets x 2 ways = 4096 slots per stage (~96 KB total VS+PS), eliminating
// direct-mapped conflict thrashing on VS permutations with or without Crius.
constexpr size_t kCacheSets = 2048;
constexpr size_t kCacheMask = kCacheSets - 1;

struct CacheSet {
    CacheSlot ways[2];
};

CacheSet g_vsCache[kCacheSets] = {};
CacheSet g_psCache[kCacheSets] = {};
volatile DWORD g_renderTid = 0;
volatile LONG g_clearRequested = 0;

uintptr_t g_fnLookupVS = 0;
uintptr_t g_fnLookupPS = 0;
uintptr_t g_fnSetVS = 0;
uintptr_t g_fnSetPS = 0;

inline size_t HashKey(uintptr_t self, uint32_t id) {
    uint32_t h = static_cast<uint32_t>(self) ^ (id * 0x9E3779B1u);
    h ^= (h >> 16);
    h *= 0x85EBCA6Bu;
    h ^= (h >> 13);
    return static_cast<size_t>(h) & kCacheMask;
}

bool __fastcall HookSetShader(uintptr_t self, uintptr_t /*edx*/, uint32_t vsId, uint32_t psId) {
    auto* curVS = reinterpret_cast<uintptr_t*>(kVaCurVS);
    auto* curPS = reinterpret_cast<uintptr_t*>(kVaCurPS);

    if (InterlockedExchange(&g_clearRequested, 0) != 0) {
        std::memset(g_vsCache, 0, sizeof(g_vsCache));
        std::memset(g_psCache, 0, sizeof(g_psCache));
    }

    const DWORD tid = __readfsdword(0x24);
    const bool useCache = g_shaderCacheOn && (g_renderTid == 0 || g_renderTid == tid);
    if (g_renderTid == 0) g_renderTid = tid;

    bool foundVS = false;
    bool foundPS = false;

    if (useCache) {
        const size_t vsIdx = HashKey(self, vsId);
        CacheSet& vsSet = g_vsCache[vsIdx];
        if (vsSet.ways[0].self == self && vsSet.ways[0].id == vsId && vsSet.ways[0].shader != 0) {
            *curVS = vsSet.ways[0].shader;
            foundVS = true;
            ++g_scVsHits;
        } else if (vsSet.ways[1].self == self && vsSet.ways[1].id == vsId && vsSet.ways[1].shader != 0) {
            *curVS = vsSet.ways[1].shader;
            // Promote to MRU way[0]
            const CacheSlot hit = vsSet.ways[1];
            vsSet.ways[1] = vsSet.ways[0];
            vsSet.ways[0] = hit;
            foundVS = true;
            ++g_scVsHits;
        } else {
            uint32_t keyCopy = vsId;
            const uint32_t bucket = Read<uint32_t>(self + 0x30);
            foundVS = ThisCall<bool>(g_fnLookupVS, self + 0x18, bucket, vsId, &keyCopy, curVS);
            if (foundVS && *curVS) {
                vsSet.ways[1] = vsSet.ways[0];
                vsSet.ways[0] = { self, vsId, *curVS };
            }
            ++g_scVsMisses;
        }

        const size_t psIdx = HashKey(self, psId);
        CacheSet& psSet = g_psCache[psIdx];
        if (psSet.ways[0].self == self && psSet.ways[0].id == psId && psSet.ways[0].shader != 0) {
            *curPS = psSet.ways[0].shader;
            foundPS = true;
            ++g_scPsHits;
        } else if (psSet.ways[1].self == self && psSet.ways[1].id == psId && psSet.ways[1].shader != 0) {
            *curPS = psSet.ways[1].shader;
            const CacheSlot hit = psSet.ways[1];
            psSet.ways[1] = psSet.ways[0];
            psSet.ways[0] = hit;
            foundPS = true;
            ++g_scPsHits;
        } else {
            uint32_t keyCopy = psId;
            const uint32_t bucket = Read<uint32_t>(self + 0x50);
            foundPS = ThisCall<bool>(g_fnLookupPS, self + 0x38, bucket, psId, &keyCopy, curPS);
            if (foundPS && *curPS) {
                psSet.ways[1] = psSet.ways[0];
                psSet.ways[0] = { self, psId, *curPS };
            }
            ++g_scPsMisses;
        }
    } else {
        uint32_t vsKey = vsId;
        foundVS = ThisCall<bool>(g_fnLookupVS, self + 0x18, Read<uint32_t>(self + 0x30), vsId, &vsKey, curVS);
        uint32_t psKey = psId;
        foundPS = ThisCall<bool>(g_fnLookupPS, self + 0x38, Read<uint32_t>(self + 0x50), psId, &psKey, curPS);
    }

    if (!foundVS || !foundPS) return false;

    ThisCall<void>(g_fnSetVS, *curVS);
    ThisCall<void>(g_fnSetPS, *curPS);
    return true;
}

}  // namespace

void ClearShaderLookupCache() {
    InterlockedExchange(&g_clearRequested, 1);
}

void InstallShaderLookupCache() {
    g_shaderCacheOn = Ini("ShaderLookupCache", 1) != 0;
    g_shaderCacheInstalled = false;

    g_fnLookupVS = g_exe + kRvaLookupVS;
    g_fnLookupPS = g_exe + kRvaLookupPS;
    g_fnSetVS    = g_exe + kRvaSetVS;
    g_fnSetPS    = g_exe + kRvaSetPS;

    const uintptr_t target = g_exe + kRvaSetShader;
    uint8_t cur[sizeof(kExpectedSetShader)] = {};
    __try {
        std::memcpy(cur, reinterpret_cast<const void*>(target), sizeof(cur));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Line("[ShaderCache] Refused: could not read prologue at %08X", static_cast<uint32_t>(target));
        return;
    }
    if (std::memcmp(cur, kExpectedSetShader, sizeof(kExpectedSetShader)) != 0) {
        Line("[ShaderCache] Refused: prologue mismatch at %08X (another mod hooked it?)", static_cast<uint32_t>(target));
        return;
    }

    uint8_t patch[5];
    patch[0] = 0xE9;  // jmp rel32
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&HookSetShader) - (target + 5));
    std::memcpy(patch + 1, &rel, 4);
    if (!Write(target, patch, sizeof(patch))) {
        Line("[ShaderCache] Refused: Write failed at %08X", static_cast<uint32_t>(target));
        return;
    }

    g_shaderCacheInstalled = true;
    Line("[ShaderCache] LIVE at RVA=0x%08X (4096-slot 2-way VS/PS cache, on=%d)",
         static_cast<uint32_t>(kRvaSetShader), g_shaderCacheOn ? 1 : 0);
}

}  // namespace ws
