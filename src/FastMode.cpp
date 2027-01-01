// FastMode for 32-bit SLE (1.9.32.0): marks audited natives callable from tasklets and enforces ordering/locks.
#include "Common.h"

namespace ws {
namespace {
volatile LONG g_epoch = 1;
volatile bool g_inSection = false;

void __cdecl VmUpdateJob(void* a, void* b, void* c, void* d) {
    InterlockedIncrement(&g_epoch);
    g_inSection = true;
    Call<void>(Addr(aVmJob), a, b, c, d);
    g_inSection = false;
}

LONG PostedUntil() {
    const bool inSection = g_inSection;
    return g_epoch + !inSection;
}

void RaiseTo(volatile LONG* at, LONG until) {
    for (LONG v = *at; v < until && InterlockedCompareExchange(at, until, v) != v; v = *at) {}
}

template <int Bits> struct EpochMarks {
    struct Mark { uintptr_t key; LONG until; } slots[1 << Bits];
    SRWLOCK lock = SRWLOCK_INIT;

    int Touch(uintptr_t key, LONG until) {
        const LONG epoch = g_epoch;
        const size_t hash = ((key >> 4) * 0x9E3779B1u) >> (32 - Bits);
        Mark *found = nullptr, *freeSlot = nullptr;
        until ? AcquireSRWLockExclusive(&lock) : AcquireSRWLockShared(&lock);
        for (size_t i = 0; i < 16 && !found; ++i) {
            Mark& m = slots[(hash + i) & ((1 << Bits) - 1)];
            if (m.key == key) found = &m;
            else if (!freeSlot && (!m.key || m.until < epoch)) freeSlot = &m;
        }
        const bool marked = found && found->until >= epoch;
        if (found && until > found->until) found->until = until;
        else if (!found && until && freeSlot) *freeSlot = {key, until};
        until ? ReleaseSRWLockExclusive(&lock) : ReleaseSRWLockShared(&lock);
        return until && !found && !freeSlot ? -1 : marked;
    }
};

EpochMarks<14> g_ledger;
bool Ledger(uintptr_t stack, LONG until) {
    const int marked = g_ledger.Touch(stack, until);
    if (marked < 0) Stop("order ledger full");
    return marked != 0;
}

volatile LONG g_taskTypeUntil[128] = {}, g_postUntil[2] = {}, g_pendingFullUntil = 0;
EpochMarks<12> g_pendingObjects;
bool Pending(uintptr_t object) {
    return object && (g_pendingFullUntil >= g_epoch || g_pendingObjects.Touch(object, 0) > 0);
}

struct Row { const char* script; const char* name; uint8_t kind, guard, test; uint16_t pend; uint8_t post; };
constexpr Row kRows[] = {
#include "Natives.inc"
};
constexpr Row kUnlisted = {"", "", kOther, 0, 0, 0, 0};

struct { uintptr_t fn; const Row* row; } g_rowByFn[2048];
volatile bool g_ready = false;
volatile LONG g_stopped = 0;

auto& RowSlot(uintptr_t fn) {
    size_t i = ((fn >> 4) * 0x9E3779B1u) >> 21;
    while (g_rowByFn[i].fn && g_rowByFn[i].fn != fn) i = (i + 1) & 2047;
    return g_rowByFn[i];
}
const Row& RowOf(uintptr_t fn) {
    const Row* row = RowSlot(fn).row;
    return row ? *row : kUnlisted;
}
}  // namespace

void Stop(const char* why) {
    if (InterlockedExchange(&g_stopped, 1)) return;
    for (const auto& entry : g_rowByFn) {
        if (entry.fn && entry.row->kind != kPureKind && entry.row->kind != kOther)
            ThisCall<void>(Virtual(entry.fn, 20 * kPtrSize), entry.fn, false);
    }
    Note("%s; FastMode off for the session", why);
}
bool FastModeStopped() { return g_stopped != 0; }

namespace {
// TaskQueue::Push (__thiscall)
char __fastcall Push(uintptr_t queue, uintptr_t /*edx*/, uintptr_t packet) {
    if (g_ready && packet) {
        const LONG until = PostedUntil();
        RaiseTo(&g_taskTypeUntil[Read<uint32_t>(packet) & 127], until);
        for (uintptr_t at = 4; at <= 8; at += 4) {
            const uintptr_t object = Read<uintptr_t>(packet + at);
            if (object > 0x10000u && !(object & 3) && g_pendingObjects.Touch(object, until) < 0)
                RaiseTo(&g_pendingFullUntil, until);
        }
    }
    return ThisCall<char>(Addr(aPushFn), queue, packet);
}

SRWLOCK g_ownLock = SRWLOCK_INIT;
uintptr_t g_nativeCallTrampoline = 0;
thread_local bool t_holdsOwnLock = false;
thread_local uintptr_t t_checkedFn = 0, t_checkedStack = 0, t_checkedSelf = 0;

// IFunction::Call (__thiscall, vtable slot 15 = +0x3C on x86)
int __fastcall NativeCall(uintptr_t fn, uintptr_t /*edx*/, uintptr_t* stack, void* logger, void* vm, uint8_t tasklet) {
    const uintptr_t gameCall = g_nativeCallTrampoline ? g_nativeCallTrampoline : Virtual(fn, 15 * kPtrSize);
    uint8_t guard = 0;
    uintptr_t self = 0;
    if (g_ready && Virtual(fn, 19 * kPtrSize) != Addr(aScriptCallable)) {
        const Row& row = RowOf(fn);
        if (row.kind == kOther || row.kind == kWrite) Ledger(*stack, PostedUntil());
        if (row.post & oQuest) RaiseTo(&g_postUntil[0], PostedUntil());
        if (row.post & oFunctor) RaiseTo(&g_postUntil[1], PostedUntil());
        guard = t_holdsOwnLock ? (row.guard & ~(kPX | kPS)) : row.guard;
        if (t_checkedFn == fn && t_checkedStack == *stack) self = t_checkedSelf;
        t_checkedFn = 0;
    }
    const bool ownLock = (guard & (kPX | kPS)) != 0;
    if (ownLock) {
        t_holdsOwnLock = true;
        if (guard & kPX) AcquireSRWLockExclusive(&g_ownLock);
        else AcquireSRWLockShared(&g_ownLock);
    }
    const uintptr_t registry = (guard & kReg) && HasAddr(aAnimRegistry) ? Read<uintptr_t>(Addr(aAnimRegistry)) : 0;
    const uintptr_t procLists = (guard & kProc) && HasAddr(aProcLists) ? Read<uintptr_t>(Addr(aProcLists)) : 0;
    const uintptr_t extraLock =
        (guard & kExtra) && self && g_off.extraLock
            ? self + (Read<uint8_t>(self + 0x12) == 0x3C ? 0x34 : 0x44) + g_off.extraLock
            : 0;

    if ((guard & kHigh) && HasAddr(aReadLock) && HasAddr(aHighLock)) ThisCall<void>(Addr(aReadLock), Addr(aHighLock));
    if (registry) Lock(registry + 0x08);
    if (procLists) { Lock(procLists + 0x90); Lock(procLists + 0xA4); }
    if (extraLock && HasAddr(aReadLock)) ThisCall<void>(Addr(aReadLock), extraLock);

    const int result = ThisCall<int>(gameCall, fn, stack, logger, vm, tasklet);

    if (extraLock && HasAddr(aReadUnlock)) ThisCall<void>(Addr(aReadUnlock), extraLock);
    if (procLists) { Unlock(procLists + 0xA4); Unlock(procLists + 0x90); }
    if (registry) Unlock(registry + 0x08);
    if ((guard & kHigh) && HasAddr(aReadUnlock) && HasAddr(aHighLock)) ThisCall<void>(Addr(aReadUnlock), Addr(aHighLock));
    if (ownLock) {
        if (guard & kPX) ReleaseSRWLockExclusive(&g_ownLock);
        else ReleaseSRWLockShared(&g_ownLock);
        t_holdsOwnLock = false;
    }
    return result;
}

bool PendOk(uint16_t pend, uintptr_t ebp) {
    static constexpr struct { uint16_t pend; uint8_t task; } kTasks[] = {
        {pKill, 10}, {pSpell, 0x5D}, {pSpell, 0x5E}, {pPerk, 0x58}, {pPerk, 0x5F}, {pCombat, 0x2A}, {pKnock, 0x0C},
        {pWeather, 0x40}, {pModel, 0x55}, {pEffect, 0x4E}
    };
    const LONG epoch = g_epoch;
    for (const auto& entry : kTasks)
        if ((pend & entry.pend) && g_taskTypeUntil[entry.task] >= epoch) return false;
    if (((pend & pQuest) && g_postUntil[0] >= epoch) || ((pend & pFunctor) && g_postUntil[1] >= epoch)) return false;
    if ((pend & pTeleport) && (!g_player || !g_off.teleport || Read<uint8_t>(g_player + g_off.teleport))) return false;
    if ((pend & pPlayer) && (!g_player || Pending(g_player))) return false;
    if ((pend & pSelf) && (!ebp || Pending(ObjectForm(Read<uintptr_t>(ebp - 0x60))))) return false;
    if (pend & pArg0) {
        if (!ebp) return false;
        const uintptr_t args = Read<uintptr_t>(ebp - 0x30);
        const uint32_t count = Read<uint32_t>(ebp - 0x28);
        if (args && count && Pending(ObjectForm(VarObject(args)))) return false;
    }
    return true;
}

int UpdateBeside() {
    if (!g_off.vmFreezeLock || !g_off.vmFreezeObj || !g_off.vmState) return 2;
    const LONG owner = Read<LONG>(g_vm + g_off.vmFreezeLock);
    if (!owner || owner == static_cast<LONG>(GetCurrentThreadId())) return 0;
    const uintptr_t freeze = Read<uintptr_t>(g_vm + g_off.vmFreezeObj);
    return Read<int32_t>(g_vm + g_off.vmState) != 0 || ThisCall<bool>(Virtual(freeze, kPtrSize), freeze) ? 1 : 2;
}

volatile DWORD g_overlapBackoffUntilMs = 0;

bool Decide(uintptr_t fn, uintptr_t stack, uintptr_t ebp) {
    const Row& row = RowOf(fn);
    if (row.kind == kPureKind || row.kind == kOther) return true;
    if (g_stopped || g_paused) return false;
    const DWORD nowMs = GetTickCount();
    if (IsGameLikelyPaused(nowMs)) return false;
    if (!g_inSection || (HasAddr(aTaskInline) && !Read<uint8_t>(Addr(aTaskInline)))) return false;
    const DWORD backoffUntil = g_overlapBackoffUntilMs;
    if (backoffUntil != 0 && static_cast<LONG>(backoffUntil - nowMs) > 0) {
        InterlockedIncrement64(&g_overlap);
        return false;
    }
    if (const int beside = UpdateBeside()) {
        if (beside == 1) {
            InterlockedIncrement64(&g_frozen);
        } else {
            // Queue safely on the VM thread and briefly back off (2ms) to avoid hammering VM freeze checks during bursts.
            g_overlapBackoffUntilMs = nowMs + 2u;
            const LONG64 n = InterlockedIncrement64(&g_overlap);
            if (n <= 3) Line("FastMode: transient VM overlap #%lld queued safely on VM thread", n);
        }
        return false;
    }
    const bool neutral = row.kind == kNeutral;
    if (!neutral && Ledger(stack, 0)) { InterlockedIncrement64(&g_ordered); return false; }
    if (row.test && !TestOk(row.test, ebp)) { InterlockedIncrement64(&g_refused[row.test]); return false; }
    if (row.pend && !PendOk(row.pend, ebp)) { InterlockedIncrement64(&g_pended); return false; }
    if (row.guard & kExtra) {
        t_checkedFn = fn;
        t_checkedStack = stack;
        t_checkedSelf = ebp ? ObjectForm(Read<uintptr_t>(ebp - 0x60)) : 0;
    }
    return true;
}

bool __fastcall Check(uintptr_t fn, uintptr_t /*edx*/, uintptr_t stack, uintptr_t ebp) {
    const bool callable = ThisCall<bool>(Virtual(fn, 19 * kPtrSize), fn);
    if (!g_ready || Virtual(fn, 19 * kPtrSize) == Addr(aScriptCallable)) return callable;
    return callable && Decide(fn, stack, ebp);
}

volatile uintptr_t g_lastMarked = 0;
// Verified bytes in TESV.exe 1.9.32.0:
//   aCheckCall (0x00850D13, 5B): 8B 42 4C FF D0     (mov eax, [edx+0x4C]; call eax)
//   aMarkCall  (0x0084A2C8, 6B): 8B 52 50 50 FF D2  (mov edx, [edx+0x50]; push eax; call edx)
//   aNativeCall(0x00846CB0, 6B): 81 EC 20 08 00 00  (sub esp, 0x820)
const char kCheckCall[] = "\x8B\x42\x4C\xFF\xD0";
const char kMarkCall[]  = "\x8B\x52\x50\x50\xFF\xD2";
const char kNativePrologue[] = "\x81\xEC\x20\x08\x00\x00";

void __fastcall RecordMark(uintptr_t fn, uintptr_t /*edx*/, bool callable) {
    g_lastMarked = fn;
    ThisCall<void>(Virtual(fn, 20 * kPtrSize), fn, callable);
}

// Called from aCheckCall (0x00C50D13): ecx = IFunction*, esi = BSScript::Stack*, edx = vtable
__declspec(naked) void CheckStub() {
    __asm {
        push 0      // ebp = 0 (LE uses FPO; TestOk safely queues guarded natives)
        push esi    // BSScript::Stack*
        call Check  // __fastcall(ecx=fn, edx=vtable, stack, ebp) -> ret 8
        ret
    }
}

// Called from aMarkCall (0x00C4A2C8): ecx = IFunction*, eax = bool callable
__declspec(naked) void MarkStub() {
    __asm {
        push eax
        call RecordMark  // __fastcall(ecx=fn, edx=ignored, callable) -> ret 4
        ret
    }
}

bool Audited(uintptr_t fn) {
    const auto ours = [](uintptr_t at) {
        HMODULE module = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(at), &module);
        return module && (reinterpret_cast<uintptr_t>(module) == g_exe || module == g_skseModule);
    };
    return ours(Read<uintptr_t>(fn));
}

bool g_loadHooks = false, g_checkHook = false;
}  // namespace

void FastModeEnterSection() {
    InterlockedIncrement(&g_epoch);
    g_inSection = true;
}

void FastModeLeaveSection() {
    g_inSection = false;
}

void FastModeAtLoad() {
    if (!Ini("FastMode", 1)) {
        Line("FastMode=0: leaving VM update job, native call, and push as vanilla");
        return;
    }
    if (!HasAddr(aNativeCall) || !HasAddr(aPush) || !HasAddr(aPushFn) || !HasAddr(aVmVtable) || !HasAddr(aVmUpdate)) {
        Line("FastMode: missing TESV.exe 1.9.32.0 RVAs (see Xarxes_Addresses.ini): FastMode off");
        return;
    }
    const bool pushOk = Swap(Addr(aPush), aPushFn, reinterpret_cast<void*>(&Push));
    if (!pushOk) Note("the task-queue push is not the game's: FastMode off");
    const bool nativeOk = pushOk && Detour(aNativeCall, kNativePrologue, 6,
                                           reinterpret_cast<void*>(&NativeCall), &g_nativeCallTrampoline);
    if (pushOk && !nativeOk) Note("the native call prologue did not match: FastMode off");
    g_loadHooks = pushOk && nativeOk;
}

void FastModeAtPostPostLoad() {
    if (!g_loadHooks || !HasAddr(aCheckCall)) return;
    g_checkHook = CallSite(aCheckCall, kCheckCall, 5, "", 0, reinterpret_cast<void*>(&CheckStub), true);
    if (!g_checkHook) Note("FastMode: aCheckCall bytes did not match: FastMode off");
}

void FastModeInstall() {
    const bool fast = g_loadHooks && g_checkHook && g_rolloverInstalled &&
                      HasAddr(aMarkCall) &&
                      CallSite(aMarkCall, kMarkCall, 6, "", 0, reinterpret_cast<void*>(&MarkStub), false);
    if (Ini("FastMode", 1) && !fast)
        Line("FastMode: off (load=%d check=%d rollover=%d mark=%d)",
             g_loadHooks ? 1 : 0, g_checkHook ? 1 : 0, g_rolloverInstalled ? 1 : 0, HasAddr(aMarkCall) ? 1 : 0);
    Line("FastMode=%d", fast ? 1 : 0);
    if (!fast) return;

    g_fastOn = true;
    if (GetModuleHandleA("PapyrusExtenderLE.dll") || GetModuleHandleA("po3_PapyrusExtender.dll") ||
        GetModuleHandleA("PapyrusExtender.dll")) {
        Line("FastMode: PapyrusExtenderLE detected; its natives stay foreign/ordered on the VM thread");
    }
    // Verified on Skyrim LE 1.9.32.0: SkyrimVM::SetCallableFromTasklets is vtable slot 24 (+0x60, 0x00C4A160).
    const auto setCallable = [](const Row& row, bool callable) {
        ThisCall<void>(Virtual(g_vm, 24 * kPtrSize), g_vm, row.script, "", row.name, callable);
    };
    int markedCount = 0, foreign = 0;
    const auto pass = [&](bool callable) {
        for (const Row& row : kRows) {
            bool keptQueued = false;
            for (const auto& q : g_ver->queued) keptQueued |= q[0] && !strcmp(q[0], row.script) && !strcmp(q[1], row.name);
            const bool on = !keptQueued && (row.kind == kPureKind || (callable && (row.kind != kOther || (row.post & oVanilla))));
            g_lastMarked = 0;
            setCallable(row, on);
            const uintptr_t fn = g_lastMarked;
            if (fn && !Audited(fn)) {
                if (on) {
                    setCallable(row, false);
                    ++foreign;
                }
            } else if (callable) {
                markedCount += on && row.kind != kPureKind;
            } else if (fn && !keptQueued && (row.kind != kOther || row.post)) {
                RowSlot(fn) = {fn, &row};
            }
        }
    };
    pass(false);
    g_ready = true;
    pass(true);
    Write(Addr(aMarkCall), kMarkCall, 6);
    Line("tasklet natives marked=%d, foreign=%d", markedCount, foreign);
}

}  // namespace ws
