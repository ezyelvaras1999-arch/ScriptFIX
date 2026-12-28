// ActiveEffectCompareFastLE.cpp — Fast-path for ActiveEffect::CompareForSort
// (RVA 0x002552F0 in TESV.exe 1.9.32.0).
// Vanilla calls snprintf("%c%.30s%.1f%.1f") twice on every comparison during
// MagicTarget::LoadGame save sorting. Both formatted strings begin with the same
// constant prefix byte (0x41 'A') followed by up to 30 chars of EffectSetting's
// full name (EffectItem at +0x34 -> EffectSetting at +0x0C -> TESFullName at +0x18).
// When the first differing ASCII byte is found within 30 chars, returns immediately
// without calling snprintf. Self-verifies the first 64 fast-path hits against vanilla.
#include "Common.h"
#include <cstdint>
#include <cstring>

namespace ws {

bool g_aeCompareFastOn = true;
bool g_aeCompareFastInstalled = false;
volatile LONG64 g_aecCalls = 0;
volatile LONG64 g_aecFast = 0;
volatile LONG64 g_aecFallback = 0;
volatile LONG64 g_aecChecks = 0;

namespace {

constexpr uintptr_t kRvaCompareForSort = 0x002552F0;  // int __thiscall (const ActiveEffect* other)
constexpr uintptr_t kRvaGetNameCStr    = 0x00065B70;  // const char* __thiscall (TESFullName*)
constexpr size_t    kAeEffectOffset    = 0x34;        // ActiveEffect::effect (EffectItem*)
constexpr size_t    kEffMgefOffset     = 0x0C;        // EffectItem::mgef (EffectSetting*)
constexpr size_t    kMgefFullNameOff   = 0x18;        // EffectSetting::TESFullName subobject
constexpr LONG      kVerifyFirst       = 64;

constexpr uint8_t kExpectedPrologue[6] = {
    0x81, 0xEC, 0x08, 0x02, 0x00, 0x00  // sub esp, 0x208
};

using FnCompare = int(__fastcall*)(uintptr_t self, uintptr_t edx, uintptr_t other);
using FnGetCStr = const char*(__fastcall*)(uintptr_t fullNameObj, uintptr_t edx);

FnCompare g_origCompare = nullptr;
FnGetCStr g_getCStr = nullptr;
volatile LONG g_active = 0;
volatile LONG g_verifyRemaining = kVerifyFirst;

inline bool FastCompareAsciiPrefix30(const char* sA, const char* sB, int& outSign) {
    if (!sA || !sB) return false;
    for (int i = 0; i < 30; ++i) {
        const unsigned char cA = static_cast<unsigned char>(sA[i]);
        const unsigned char cB = static_cast<unsigned char>(sB[i]);
        if (cA == 0 || cB == 0 || cA >= 0x80u || cB >= 0x80u) {
            return false;
        }
        const unsigned char lA = (cA >= 'A' && cA <= 'Z') ? static_cast<unsigned char>(cA + 32u) : cA;
        const unsigned char lB = (cB >= 'A' && cB <= 'Z') ? static_cast<unsigned char>(cB + 32u) : cB;
        if (lA != lB) {
            outSign = (lA < lB) ? -1 : 1;
            return true;
        }
    }
    return false;
}

inline const char* SafeEffectName(uintptr_t ae) {
    if (!ae) return nullptr;
    const uintptr_t eff = *reinterpret_cast<const uintptr_t*>(ae + kAeEffectOffset);
    if (!eff) return nullptr;
    const uintptr_t mgef = *reinterpret_cast<const uintptr_t*>(eff + kEffMgefOffset);
    if (!mgef) return nullptr;
    return g_getCStr(mgef + kMgefFullNameOff, 0);
}

int __fastcall HookCompareForSort(uintptr_t self, uintptr_t /*edx*/, uintptr_t other) {
    if (!g_active || !self || !other) {
        return g_origCompare(self, 0, other);
    }

    InterlockedIncrement64(&g_aecCalls);

    int sign = 0;
    bool decided = false;
    __try {
        const char* nameA = SafeEffectName(self);
        const char* nameB = SafeEffectName(other);
        decided = FastCompareAsciiPrefix30(nameA, nameB, sign);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        decided = false;
    }

    if (!decided) {
        InterlockedIncrement64(&g_aecFallback);
        return g_origCompare(self, 0, other);
    }

    if (g_verifyRemaining > 0 && InterlockedDecrement(&g_verifyRemaining) >= 0) {
        InterlockedIncrement64(&g_aecChecks);
        const int ref = g_origCompare(self, 0, other);
        const int refSign = (ref < 0) ? -1 : (ref > 0 ? 1 : 0);
        if (refSign != sign) {
            InterlockedExchange(&g_active, 0);
            Line("[AeCompareFast] Self-verify MISMATCH (fast=%d ref=%d) -> auto-disabled!", sign, ref);
            return ref;
        }
    }

    InterlockedIncrement64(&g_aecFast);
    return sign;
}

}  // namespace

void InstallActiveEffectCompareFast() {
    g_aeCompareFastOn = Ini("ActiveEffectCompareFast", 1) != 0;
    g_aeCompareFastInstalled = false;
    if (!g_aeCompareFastOn) {
        Line("[AeCompareFast] Disabled via INI");
        return;
    }

    const uintptr_t target = g_exe + kRvaCompareForSort;
    uint8_t cur[sizeof(kExpectedPrologue)] = {};
    __try {
        std::memcpy(cur, reinterpret_cast<const void*>(target), sizeof(cur));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Line("[AeCompareFast] Refused: unreadable prologue at %08X", static_cast<uint32_t>(target));
        return;
    }
    if (std::memcmp(cur, kExpectedPrologue, sizeof(kExpectedPrologue)) != 0) {
        Line("[AeCompareFast] Refused: prologue mismatch at %08X", static_cast<uint32_t>(target));
        return;
    }

    g_getCStr = reinterpret_cast<FnGetCStr>(g_exe + kRvaGetNameCStr);

    auto* tramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 32, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!tramp) {
        Line("[AeCompareFast] Refused: VirtualAlloc failed");
        return;
    }
    std::memcpy(tramp, kExpectedPrologue, sizeof(kExpectedPrologue));
    tramp[6] = 0xE9;
    const int32_t backRel = static_cast<int32_t>((target + 6) - (reinterpret_cast<uintptr_t>(tramp) + 11));
    std::memcpy(tramp + 7, &backRel, 4);
    FlushInstructionCache(GetCurrentProcess(), tramp, 11);
    g_origCompare = reinterpret_cast<FnCompare>(tramp);

    uint8_t patch[6] = { 0xE9, 0, 0, 0, 0, 0x90 };
    const int32_t fwdRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&HookCompareForSort) - (target + 5));
    std::memcpy(patch + 1, &fwdRel, 4);
    if (!Write(target, patch, sizeof(patch))) {
        Line("[AeCompareFast] Refused: Write failed at %08X", static_cast<uint32_t>(target));
        return;
    }

    InterlockedExchange(&g_active, 1);
    g_aeCompareFastInstalled = true;
    Line("[AeCompareFast] LIVE at RVA=0x%08X (no-snprintf fast path, self-verify=%ld)",
         static_cast<uint32_t>(kRvaCompareForSort), kVerifyFirst);
}

void LogActiveEffectCompareStats() {
    if (!g_aeCompareFastInstalled || g_aecCalls == 0) return;
    Line("[AeCompareFast] stats calls=%lld fast=%lld fallback=%lld checks=%lld",
         g_aecCalls, g_aecFast, g_aecFallback, g_aecChecks);
}

}  // namespace ws
