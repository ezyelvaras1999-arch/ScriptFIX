// SpellHitCrashFixLE.cpp — Per-target lock around MagicTarget::AddEffect inside
// MagicTarget::AddTarget (TESV.exe 1.9.32.0, RVA 0x002648AD -> 0x00264060).
// Adapted from SpellHitCrashFix (TwoHits, uniwars).
//
// Disassembly-verified directly in TESV.exe 1.9.32.0:
//   MagicTarget::AddTarget (vtable[1] of 0x01079074) = VA 0x00664740 (RVA 0x00264740)
//   6648AA: 56                   push   esi          ; AddTargetData*
//   6648AB: 8B CD                mov    ecx, ebp     ; MagicTarget*
//   6648AD: E8 AE F7 FF FF       call   0x00664060   ; AddEffect (chained if hooked!)
//   6648B2: 8A D8                mov    bl, al
//   6648B4: 84 DB                test   bl, bl
//   6648B6: 74 6F                je     0x00664927
//   6648B8: 83 3E 00             cmp    dword ptr [esi], 0
//
// When two projectiles/spells hit the same actor on parallel threads, both mutate the
// target's active-effect list simultaneously, causing lost effects or double-free CTDs.
// A 64-stripe cache-line-aligned reentrant spinlock with a 2 ms timeout (500 us nested)
// serializes hits on the same target without blocking different targets or risking deadlocks.
// Zero Crius dependency; chains cleanly if another plugin already hooked the call site.
#include "Common.h"
#include <cstdint>
#include <cstring>
#include <intrin.h>

namespace ws {

bool g_spellHitFixOn = true;
bool g_spellHitFixInstalled = false;
volatile LONG64 g_spellHitLockWaits = 0;
volatile LONG   g_spellHitLockGaveUp = 0;

namespace {

constexpr uintptr_t kRvaAddEffectCall = 0x002648AD;
constexpr LONGLONG  kWaitUs           = 2000;
constexpr LONGLONG  kNestedWaitUs     = 500;

using AddEffectFn = bool(__fastcall*)(uintptr_t target, uintptr_t edx, uintptr_t data);
AddEffectFn g_origAddEffect = nullptr;

struct alignas(64) TargetLock {
    volatile LONG owner;
    uint32_t      depth;
    uint8_t       pad[56];
};

TargetLock g_targetLocks[64] = {};
__declspec(thread) uint32_t t_heldTargets = 0;
LARGE_INTEGER g_qpcFreq = {};

inline TargetLock& LockFor(uintptr_t target) {
    // Knuth multiplicative hash on aligned pointer
    const uint32_t idx = (static_cast<uint32_t>(target >> 4) * 2654435761u) >> 26;
    return g_targetLocks[idx & 63u];
}

bool WaitForLock(TargetLock& lk, LONG tid) {
    InterlockedIncrement64(&g_spellHitLockWaits);
    if (g_qpcFreq.QuadPart == 0) QueryPerformanceFrequency(&g_qpcFreq);
    LARGE_INTEGER start{}, now{};
    QueryPerformanceCounter(&start);
    const LONGLONG limitUs = t_heldTargets ? kNestedWaitUs : kWaitUs;
    const LONGLONG limitTicks = (limitUs * g_qpcFreq.QuadPart) / 1000000ll;

    for (unsigned turn = 1; ; ++turn) {
        if (lk.owner == 0 && InterlockedCompareExchange(&lk.owner, tid, 0) == 0) {
            return true;
        }
        if (turn & 63u) {
            _mm_pause();
            continue;
        }
        QueryPerformanceCounter(&now);
        if (now.QuadPart - start.QuadPart > limitTicks) {
            return false;
        }
        SwitchToThread();
    }
}

bool __fastcall HookAddEffect(uintptr_t target, uintptr_t /*edx*/, uintptr_t data) {
    if (!g_spellHitFixOn || !target) {
        return g_origAddEffect(target, 0, data);
    }

    TargetLock& lk = LockFor(target);
    const LONG tid = static_cast<LONG>(GetCurrentThreadId());
    bool mine = false;
    if (lk.owner == tid || (lk.owner == 0 && InterlockedCompareExchange(&lk.owner, tid, 0) == 0)) {
        mine = true;
    } else {
        mine = WaitForLock(lk, tid);
    }

    if (mine) {
        ++lk.depth;
        ++t_heldTargets;
    } else {
        InterlockedIncrement(&g_spellHitLockGaveUp);
    }

    bool res = false;
    res = g_origAddEffect(target, 0, data);

    if (mine) {
        --t_heldTargets;
        if (--lk.depth == 0) {
            InterlockedExchange(&lk.owner, 0);
        }
    }
    return res;
}

}  // namespace

void InstallSpellHitCrashFix() {
    g_spellHitFixOn = Ini("SpellHitCrashFix", 1) != 0;
    g_spellHitFixInstalled = false;
    if (!g_spellHitFixOn) {
        Line("[SpellHitCrashFix] disabled in INI");
        return;
    }

    QueryPerformanceFrequency(&g_qpcFreq);
    const uintptr_t site = g_exe + kRvaAddEffectCall;
    if (site < g_exe + 0x1000 || site + 14 >= g_imageEnd) {
        Line("[SpellHitCrashFix] target out of range");
        return;
    }

    const uint8_t* p = reinterpret_cast<const uint8_t*>(site);
    // Verify call opcode + post-call bytes (mov bl,al; test bl,bl; je +0x6F; cmp [esi],0)
    const uint8_t expectedAfter[9] = { 0x8A, 0xD8, 0x84, 0xDB, 0x74, 0x6F, 0x83, 0x3E, 0x00 };
    if (p[0] != 0xE8 || std::memcmp(p + 5, expectedAfter, sizeof(expectedAfter)) != 0) {
        Line("[SpellHitCrashFix] bytes mismatch at RVA=0x%08X, left untouched",
             static_cast<uint32_t>(kRvaAddEffectCall));
        return;
    }

    // Chain cleanly to whatever target is currently there (vanilla 0x00664060 or another plugin)
    const int32_t oldRel = *reinterpret_cast<const int32_t*>(p + 1);
    const uintptr_t origTarget = site + 5 + oldRel;
    g_origAddEffect = reinterpret_cast<AddEffectFn>(origTarget);

    uint8_t patch[5];
    patch[0] = 0xE8;
    const int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&HookAddEffect) - (site + 5));
    std::memcpy(patch + 1, &newRel, 4);

    if (!Write(site, patch, sizeof(patch))) {
        Line("[SpellHitCrashFix] write failed at RVA=0x%08X", static_cast<uint32_t>(kRvaAddEffectCall));
        return;
    }
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site), 5);

    g_spellHitFixInstalled = true;
    Line("[SpellHitCrashFix] LIVE at RVA=0x%08X (chained target=0x%08X, 64-stripe per-target lock)",
         static_cast<uint32_t>(kRvaAddEffectCall),
         static_cast<uint32_t>(origTarget - g_exe));
}

}  // namespace ws
