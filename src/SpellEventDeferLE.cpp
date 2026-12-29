// SpellEventDeferLE.cpp — Non-blocking TESMagicEffectApplyEvent dispatch to prevent AB-BA
// deadlocks between BSTEventSource::lock and animation threads (e.g. Themis_DAC / hit reactions)
// when casting spells or shooting enchanted/ice arrows during combat.
// Adapted from SpellHitCrashFix (events.h, uniwars) for Skyrim LE (TESV.exe 1.9.32.0, x86).
//
// Disassembly-verified directly in TESV.exe 1.9.32.0:
//   SendMagicEffectApplyEvent   VA 0x006646E0 (RVA 0x002646E0)
//   call BSTEventSource::Send   VA 0x00664728 (RVA 0x00264728) -> 0x006EBC10
//   BSTEventSource::lock        +0x00 (BSSpinLock: owner=+0x00, count=+0x04)
//   TESObjectREFR refcount      +0x14 (+0x18 = InterlockedIncrement target, verified at 0x6646FB)
//   TESMagicEffectApplyEvent    { target (+0x00), caster (+0x04), effectFormID (+0x08) } (12 bytes)
#include "Common.h"
#include <cstdint>
#include <cstring>

namespace ws {

bool g_spellEventDeferOn = true;
bool g_spellEventDeferInstalled = false;
volatile LONG64 g_spellEventDeferred = 0;
volatile LONG64 g_spellEventDrained  = 0;

namespace {

constexpr uintptr_t kRvaSendEventCall   = 0x00264728;
constexpr uintptr_t kRvaSendEventTarget = 0x002EBC10;
constexpr uintptr_t kRvaReleaseEvent    = 0x0004BB80; // verified at 0x664731

struct BSSpinLockLE {
    volatile LONG owner;
    volatile LONG count;
};

struct MagicEffectApplyEventLE {
    uintptr_t target;
    uintptr_t caster;
    uint32_t  effect;
};

struct QueuedEvent {
    uintptr_t               source;
    MagicEffectApplyEventLE ev;
};

constexpr size_t kQueueCap = 256;
CRITICAL_SECTION g_qCs;
bool             g_qCsInit = false;
QueuedEvent      g_q[kQueueCap] = {};
size_t           g_qHead = 0;
size_t           g_qTail = 0;

using SendEventFn = void(__fastcall*)(uintptr_t source, uintptr_t edx, const MagicEffectApplyEventLE* ev);
using ReleaseEvFn = void(__fastcall*)(MagicEffectApplyEventLE* ev, uintptr_t edx);
SendEventFn g_origSendEvent = nullptr;
ReleaseEvFn g_releaseEvent  = nullptr;

inline void RetainRef(uintptr_t refr) {
    if (refr) InterlockedIncrement(reinterpret_cast<volatile LONG*>(refr + 0x18));
}

bool TrySendNonBlocking(uintptr_t source, const MagicEffectApplyEventLE* ev) {
    auto* lk = reinterpret_cast<BSSpinLockLE*>(source);
    const LONG tid = static_cast<LONG>(GetCurrentThreadId());

    if (lk->owner == tid) {
        g_origSendEvent(source, 0, ev);
        return true;
    }
    if (InterlockedCompareExchange(&lk->count, 1, 0) != 0) {
        return false; // Contended -> defer to avoid AB-BA deadlock!
    }
    // We acquired count 0->1; hand ownership right back before calling SendEvent (which re-enters lock safely)
    lk->owner = tid;
    g_origSendEvent(source, 0, ev);
    lk->owner = 0;
    MemoryBarrier();
    InterlockedDecrement(&lk->count);
    return true;
}

void EnqueueDeferred(uintptr_t source, const MagicEffectApplyEventLE* ev) {
    if (!g_qCsInit || !ev) return;
    EnterCriticalSection(&g_qCs);
    const size_t next = (g_qTail + 1) % kQueueCap;
    if (next != g_qHead) {
        RetainRef(ev->target);
        RetainRef(ev->caster);
        g_q[g_qTail].source = source;
        g_q[g_qTail].ev = *ev;
        g_qTail = next;
        InterlockedIncrement64(&g_spellEventDeferred);
    }
    LeaveCriticalSection(&g_qCs);
}

void __fastcall HookSendMagicEffectEvent(uintptr_t source, uintptr_t /*edx*/,
                                         const MagicEffectApplyEventLE* ev) {
    if (!g_spellEventDeferOn || !source || !ev) {
        g_origSendEvent(source, 0, ev);
        return;
    }
    if (!TrySendNonBlocking(source, ev)) {
        EnqueueDeferred(source, ev);
    }
}

}  // namespace

void DrainDeferredSpellEvents() {
    if (!g_spellEventDeferInstalled || !g_qCsInit) return;
    if (g_qHead == g_qTail) return;

    for (int i = 0; i < 16; ++i) {
        QueuedEvent item{};
        EnterCriticalSection(&g_qCs);
        if (g_qHead == g_qTail) {
            LeaveCriticalSection(&g_qCs);
            break;
        }
        item = g_q[g_qHead];
        LeaveCriticalSection(&g_qCs);

        if (!TrySendNonBlocking(item.source, &item.ev)) {
            break; // Still contended; try again next tick
        }

        EnterCriticalSection(&g_qCs);
        g_qHead = (g_qHead + 1) % kQueueCap;
        LeaveCriticalSection(&g_qCs);

        if (g_releaseEvent) g_releaseEvent(&item.ev, 0);
        InterlockedIncrement64(&g_spellEventDrained);
    }
}

void InstallSpellEventDefer() {
    g_spellEventDeferOn = Ini("SpellEventDefer", 1) != 0;
    g_spellEventDeferInstalled = false;
    if (!g_spellEventDeferOn) {
        Line("[SpellEventDefer] disabled in INI");
        return;
    }

    const uintptr_t siteVa = g_exe + kRvaSendEventCall;
    const uintptr_t targetVa = g_exe + kRvaSendEventTarget;
    if (siteVa < g_exe + 0x1000 || siteVa + 5 >= g_imageEnd) {
        Line("[SpellEventDefer] target out of range");
        return;
    }

    const uint8_t* p = reinterpret_cast<const uint8_t*>(siteVa);
    if (p[0] != 0xE8) {
        Line("[SpellEventDefer] expected E8 at RVA=0x%08X, left untouched",
             static_cast<uint32_t>(kRvaSendEventCall));
        return;
    }
    const int32_t oldRel = *reinterpret_cast<const int32_t*>(p + 1);
    const uintptr_t origTarget = siteVa + 5 + oldRel;
    if (origTarget != targetVa) {
        Line("[SpellEventDefer] chaining non-vanilla target=0x%08X at RVA=0x%08X",
             static_cast<uint32_t>(origTarget - g_exe), static_cast<uint32_t>(kRvaSendEventCall));
    }

    if (!g_qCsInit) {
        InitializeCriticalSection(&g_qCs);
        g_qCsInit = true;
    }
    g_origSendEvent = reinterpret_cast<SendEventFn>(origTarget);
    g_releaseEvent  = reinterpret_cast<ReleaseEvFn>(g_exe + kRvaReleaseEvent);

    uint8_t patch[5];
    patch[0] = 0xE8;
    const int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&HookSendMagicEffectEvent) - (siteVa + 5));
    std::memcpy(patch + 1, &newRel, 4);

    if (!Write(siteVa, patch, sizeof(patch))) {
        Line("[SpellEventDefer] write failed at RVA=0x%08X", static_cast<uint32_t>(kRvaSendEventCall));
        return;
    }
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(siteVa), 5);

    g_spellEventDeferInstalled = true;
    Line("[SpellEventDefer] LIVE at RVA=0x%08X (non-blocking TESMagicEffectApplyEvent, anti-deadlock)",
         static_cast<uint32_t>(kRvaSendEventCall));
}

}  // namespace ws
