// HavokSigCacheLE.cpp — Lock-free cache for hkClass::getSignature (RVA 0x0096ACB0)
// in TESV.exe 1.9.32.0 (32-bit x86). Port of HavokFixes::Signatures concept.
//
// Vanilla recalculates every Havok class signature bit-by-bit (walking parent chains
// and computing CRC32) for every .hkx animation/behavior file loaded. For static
// hkClass descriptors inside TESV.exe with flags == 0, the signature is a constant.
// Wraps all 4 call-sites directly (zero trampoline) with a 4096-slot lock-free table.
// Self-verifies the first 64 hits against vanilla.
#include "Common.h"
#include <cstdint>
#include <cstring>

namespace ws {

bool g_havokSigCacheOn = true;
bool g_havokSigCacheInstalled = false;
volatile LONG64 g_hscCalls = 0;
volatile LONG64 g_hscHits = 0;
volatile LONG64 g_hscMisses = 0;
volatile LONG64 g_hscChecks = 0;

namespace {

constexpr uintptr_t kRvaGetSignature = 0x0096ACB0;  // VA 0x00D6ACB0
constexpr uintptr_t kCallSites[4] = {
    0x009CA767,  // E8 44 05 FA FF (__classnames__ packfile loader)
    0x00A74A7E,  // E8 2D 62 EF FF
    0x00A77349,  // E8 62 39 EF FF
    0x00A77354,  // E8 57 39 EF FF
};
constexpr uint8_t kTargetPrologue[8] = { 0x83, 0xEC, 0x0C, 0x53, 0x8A, 0x5C, 0x24, 0x14 };
constexpr uint32_t kSlots = 4096;
constexpr uint32_t kMask = kSlots - 1;
constexpr uint32_t kMaxProbe = 8;
constexpr LONG kVerifyFirst = 64;

struct Slot {
    volatile LONG cls;     // uintptr_t of static hkClass (0 = empty)
    volatile LONG64 val;   // bit 32 = valid, low 32 bits = signature
};

using FnGetSignature = uint32_t(__fastcall*)(uintptr_t self, uintptr_t edx, uint32_t flags);

FnGetSignature g_origGetSig = nullptr;
volatile LONG g_active = 0;
volatile LONG g_verifyRemaining = kVerifyFirst;
Slot g_table[kSlots] = {};
uint32_t g_patchedSites = 0;

uint32_t __fastcall HookGetSignature(uintptr_t cls, uintptr_t /*edx*/, uint32_t flags) {
    if (!g_active || flags != 0 || cls < g_exe || cls >= g_imageEnd) {
        return g_origGetSig(cls, 0, flags);
    }

    InterlockedIncrement64(&g_hscCalls);

    Slot* storeSlot = nullptr;
    const uint32_t key = static_cast<uint32_t>(cls);
    const uint32_t h = ((key >> 4) * 0x9E3779B1u) >> 8;

    for (uint32_t i = 0; i < kMaxProbe; ++i) {
        Slot& s = g_table[(h + i) & kMask];
        LONG cur = InterlockedCompareExchange(&s.cls, 0, 0);
        if (cur == 0) {
            cur = InterlockedCompareExchange(&s.cls, static_cast<LONG>(key), 0);
            if (cur == 0) {
                storeSlot = &s;
                break;
            }
        }
        if (static_cast<uint32_t>(cur) != key) continue;

        const LONG64 v = InterlockedCompareExchange64(&s.val, 0, 0);
        if (v != 0) {
            const uint32_t cached = static_cast<uint32_t>(v & 0xFFFFFFFFull);
            if (g_verifyRemaining > 0 && InterlockedDecrement(&g_verifyRemaining) >= 0) {
                InterlockedIncrement64(&g_hscChecks);
                const uint32_t ref = g_origGetSig(cls, 0, 0);
                if (ref != cached) {
                    InterlockedExchange(&g_active, 0);
                    Line("[HavokSigCache] Self-verify MISMATCH (cls=%08X cached=%08X ref=%08X) -> auto-disabled!",
                         key, cached, ref);
                    return ref;
                }
            }
            InterlockedIncrement64(&g_hscHits);
            return cached;
        }
        storeSlot = &s;
        break;
    }

    InterlockedIncrement64(&g_hscMisses);
    const uint32_t sig = g_origGetSig(cls, 0, 0);
    if (storeSlot) {
        InterlockedExchange64(&storeSlot->val, static_cast<LONG64>(0x100000000ull | sig));
    }
    return sig;
}

bool PatchCallRel32(uintptr_t site, uintptr_t expectedTarget, void* hookFn) {
    auto* p = reinterpret_cast<uint8_t*>(site);
    if (p[0] != 0xE8) return false;
    int32_t rel = 0;
    std::memcpy(&rel, p + 1, sizeof(rel));
    const uintptr_t actual = site + 5 + static_cast<uintptr_t>(static_cast<intptr_t>(rel));
    if (actual != expectedTarget) return false;

    const int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(hookFn) - (site + 5));
    DWORD oldProt = 0;
    if (!VirtualProtect(p + 1, 4, PAGE_EXECUTE_READWRITE, &oldProt)) return false;
    std::memcpy(p + 1, &newRel, sizeof(newRel));
    VirtualProtect(p + 1, 4, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    return true;
}

}  // namespace

void InstallHavokSigCache() {
    g_havokSigCacheOn = Ini("HavokSigCache", 1) != 0;
    if (!g_havokSigCacheOn) {
        Line("[HavokSigCache] Disabled via INI");
        return;
    }

    const uintptr_t target = g_exe + kRvaGetSignature;
    if (std::memcmp(reinterpret_cast<const void*>(target), kTargetPrologue, sizeof(kTargetPrologue)) != 0) {
        Line("[HavokSigCache] Prologue mismatch at RVA 0x%08X: skipped", static_cast<uint32_t>(kRvaGetSignature));
        return;
    }

    g_origGetSig = reinterpret_cast<FnGetSignature>(target);
    std::memset(g_table, 0, sizeof(g_table));

    uint32_t ok = 0;
    for (uintptr_t rva : kCallSites) {
        if (PatchCallRel32(g_exe + rva, target, reinterpret_cast<void*>(&HookGetSignature))) {
            ++ok;
        }
    }
    g_patchedSites = ok;
    if (ok == 0) {
        Line("[HavokSigCache] No call-sites matched: skipped");
        return;
    }

    InterlockedExchange(&g_active, 1);
    g_havokSigCacheInstalled = true;
    Line("[HavokSigCache] LIVE (target=0x%08X sites=%u/4)", static_cast<uint32_t>(kRvaGetSignature), ok);
}

void LogHavokSigCacheStats() {
    if (!g_havokSigCacheInstalled) return;
    Line("[HavokSigCache] calls=%lld hits=%lld miss=%lld checks=%lld active=%ld",
         g_hscCalls, g_hscHits, g_hscMisses, g_hscChecks, g_active);
}

}  // namespace ws
