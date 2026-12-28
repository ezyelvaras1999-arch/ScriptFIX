// DynamicCastCacheLE.cpp — Lock-free per-thread offset cache for statically-linked __RTDynamicCast
// in TESV.exe 1.9.32.0 (RVA 0x00B51DAE, verified via "Bad dynamic_cast!" / "Access violation - no RTTI data!").
// Caches (vtable, srcType, targetType) -> ptrdiff_t adjustment (or null sentinel) for vfDelta==0, isReference==0.
// Self-verifies the first 64 hits against vanilla; auto-disables on any mismatch.
#include "Common.h"
#include <cstdint>
#include <cstring>

namespace ws {

bool g_dynCastCacheOn = true;
bool g_dynCastCacheInstalled = false;
volatile LONG64 g_dcHits = 0;
volatile LONG64 g_dcMisses = 0;

namespace {

constexpr uintptr_t kRvaRTDynamicCast = 0x00B51DAE;  // verified __RTDynamicCast in TESV.exe 1.9.32.0
constexpr uint8_t kExpectedPrologue[7] = {
    0x6A, 0x18, 0x68, 0x00, 0x83, 0x23, 0x01  // push 0x18; push 0x01238300
};

using FnRTDynamicCast = void* (__cdecl*)(void* inptr, LONG vfDelta, void* srcType, void* targetType, int isReference);
FnRTDynamicCast g_origDynCast = nullptr;
volatile LONG g_active = 0;
volatile LONG g_verifyRemaining = 64;

constexpr size_t kSlots = 1024;
constexpr size_t kMask = kSlots - 1;
constexpr intptr_t kNullDelta = static_cast<intptr_t>(0x80000000u);

struct Slot {
    uintptr_t vtable;
    uintptr_t srcType;
    uintptr_t targetType;
    intptr_t delta;  // kNullDelta => cast returned nullptr
};

thread_local Slot tl_cache[kSlots] = {};

inline size_t HashKey(uintptr_t vt, uintptr_t src, uintptr_t dst) {
    uint32_t h = static_cast<uint32_t>(vt) * 0x9E3779B1u;
    h ^= static_cast<uint32_t>(src) * 0x85EBCA6Bu;
    h ^= static_cast<uint32_t>(dst) * 0xC2B2AE35u;
    h ^= (h >> 16);
    return static_cast<size_t>(h) & kMask;
}

void* __cdecl HookRTDynamicCast(void* inptr, LONG vfDelta, void* srcType, void* targetType, int isReference) {
    if (!g_active || !inptr || vfDelta != 0 || isReference != 0) {
        return g_origDynCast(inptr, vfDelta, srcType, targetType, isReference);
    }

    // Read dynamic object's vtable safely (guard against corrupted pointers only? Keep hot-path fast: valid C++ polymorphic ptr).
    const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(inptr);
    const uintptr_t src = reinterpret_cast<uintptr_t>(srcType);
    const uintptr_t dst = reinterpret_cast<uintptr_t>(targetType);
    Slot& s = tl_cache[HashKey(vt, src, dst)];

    if (s.vtable == vt && s.srcType == src && s.targetType == dst) {
        void* cached = (s.delta == kNullDelta)
            ? nullptr
            : reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(inptr) + s.delta);

        // Self-verify the first 64 cache hits against vanilla __RTDynamicCast.
        if (g_verifyRemaining > 0 && InterlockedDecrement(&g_verifyRemaining) >= 0) {
            void* ref = g_origDynCast(inptr, vfDelta, srcType, targetType, isReference);
            if (ref != cached) {
                InterlockedExchange(&g_active, 0);
                Line("[DynCastCache] Self-verify MISMATCH (vt=%08X src=%08X dst=%08X cached=%08X ref=%08X) -> auto-disabled!",
                     static_cast<uint32_t>(vt), static_cast<uint32_t>(src), static_cast<uint32_t>(dst),
                     static_cast<uint32_t>(reinterpret_cast<uintptr_t>(cached)),
                     static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ref)));
                return ref;
            }
        }
        ++g_dcHits;
        return cached;
    }

    void* res = g_origDynCast(inptr, vfDelta, srcType, targetType, isReference);
    s.vtable = vt;
    s.srcType = src;
    s.targetType = dst;
    s.delta = res ? (reinterpret_cast<intptr_t>(res) - reinterpret_cast<intptr_t>(inptr)) : kNullDelta;
    ++g_dcMisses;
    return res;
}

}  // namespace

void InstallDynamicCastCache() {
    g_dynCastCacheOn = Ini("DynamicCastCache", 1) != 0;
    g_dynCastCacheInstalled = false;
    if (!g_dynCastCacheOn) {
        Line("[DynCastCache] Disabled via INI");
        return;
    }

    const uintptr_t target = g_exe + kRvaRTDynamicCast;
    uint8_t cur[sizeof(kExpectedPrologue)] = {};
    __try {
        std::memcpy(cur, reinterpret_cast<const void*>(target), sizeof(cur));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Line("[DynCastCache] Refused: unreadable prologue at %08X", static_cast<uint32_t>(target));
        return;
    }
    if (std::memcmp(cur, kExpectedPrologue, sizeof(kExpectedPrologue)) != 0) {
        Line("[DynCastCache] Refused: prologue mismatch at %08X", static_cast<uint32_t>(target));
        return;
    }

    // Build 12-byte trampoline: copy 7 exact prologue bytes (no rel32) + jmp target+7.
    auto* tramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 32, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!tramp) {
        Line("[DynCastCache] Refused: VirtualAlloc failed");
        return;
    }
    std::memcpy(tramp, kExpectedPrologue, sizeof(kExpectedPrologue));
    tramp[7] = 0xE9;
    const int32_t backRel = static_cast<int32_t>((target + 7) - (reinterpret_cast<uintptr_t>(tramp) + 12));
    std::memcpy(tramp + 8, &backRel, 4);
    FlushInstructionCache(GetCurrentProcess(), tramp, 12);
    g_origDynCast = reinterpret_cast<FnRTDynamicCast>(tramp);

    // Patch entry with 5-byte jmp + 2 NOPs.
    uint8_t patch[7] = { 0xE9, 0, 0, 0, 0, 0x90, 0x90 };
    const int32_t fwdRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&HookRTDynamicCast) - (target + 5));
    std::memcpy(patch + 1, &fwdRel, 4);
    if (!Write(target, patch, sizeof(patch))) {
        Line("[DynCastCache] Refused: Write failed at %08X", static_cast<uint32_t>(target));
        return;
    }

    InterlockedExchange(&g_active, 1);
    g_dynCastCacheInstalled = true;
    Line("[DynCastCache] LIVE at RVA=0x%08X (1024-slot TLS cache, self-verify=64)",
         static_cast<uint32_t>(kRvaRTDynamicCast));
}

void DynamicCastCacheAtDataLoaded() {
    if (!g_dynCastCacheInstalled) return;
    if (Ini("DynamicCastKeepInGame", 0) != 0) return;
    // Keep trampoline valid forever; just bypass cache cleanly in-game if requested.
    if (InterlockedExchange(&g_active, 0) != 0) {
        Line("[DynCastCache] Disabled at kDataLoaded (hits=%lld miss=%lld)", g_dcHits, g_dcMisses);
    }
}

}  // namespace ws
