// Non-FastMode performance levers for SLE 1.9.32.0:
//   Rollover         gives the VM's message slice the frame time VM::Update's other shares left unused.
//   AdaptiveBudget   (SLE weak-PC optimization) grants a bounded extra slice when the message queue is still backed up.
//   NoStackDumps     clears the overload check that starts a Papyrus stack dump.
//   ErrorSkipFormat  skips building a script error's text when nothing reads it.
#include "Common.h"

namespace ws {
namespace {
bool g_adaptiveBudget = true;
float g_maxExtraBudgetMs = 1.5f;

// VM::Update (vtable slot 4, __thiscall)
uint32_t __fastcall RolloverUpdate(uintptr_t vm, uintptr_t /*edx*/, float ms) {
    LARGE_INTEGER t0, t1, t2;
    QueryPerformanceCounter(&t0);
    const uint32_t result = ThisCall<uint32_t>(Addr(aVmUpdate), vm, ms);
    QueryPerformanceCounter(&t1);

    const float elapsed = static_cast<float>((t1.QuadPart - t0.QuadPart) * g_msPerTick);
    const float left = ms - elapsed;
    const float floorMs = HasAddr(aRollFloor) ? Read<float>(Addr(aRollFloor)) : 0.1f;

    const int32_t msgWaiting = Read<int32_t>(vm + g_off.vmMsgCount);
    if (msgWaiting <= 0) return result;

    const bool doRollover = left >= floorMs;
    const bool doAdaptive = !doRollover && g_adaptiveBudget && g_maxExtraBudgetMs >= floorMs;
    if (!doRollover && !doAdaptive) return result;

    const float sliceMs = doRollover ? left : g_maxExtraBudgetMs;

    Lock(vm + g_off.vmFreezeLock);
    if (Read<int32_t>(vm + g_off.vmState) == 0) {
        uint32_t waiting = 0, queued = 0;
        ThisCall<void>(Addr(aMsgSlice), vm, sliceMs, &waiting, &queued);
        QueryPerformanceCounter(&t2);
        if (doRollover) {
            InterlockedIncrement64(&g_rollCalls);
            InterlockedAdd64(&g_rollTicks, t2.QuadPart - t1.QuadPart);
        } else {
            InterlockedIncrement64(&g_adaptiveCalls);
            InterlockedAdd64(&g_adaptiveTicks, t2.QuadPart - t1.QuadPart);
        }
    }
    Unlock(vm + g_off.vmFreezeLock);
    return result;
}

uintptr_t g_formatterTrampoline = 0;
uintptr_t __cdecl Format(uintptr_t stack, const char* msg, uint32_t sev, char* out, uint32_t size) {
    const uintptr_t logger = g_off.vmLogger ? Read<uintptr_t>(g_vm + g_off.vmLogger) : 0;
    if (!out || !size || !logger || (HasAddr(aLogEnabled) && Read<uint8_t>(Addr(aLogEnabled))) ||
        Read<uint32_t>(logger + 0x10) || Read<uint32_t>(logger + 0x1C)) {
        return Call<uintptr_t>(g_formatterTrampoline, stack, msg, sev, out, size);
    }
    out[0] = 0;
    InterlockedIncrement64(&g_unformatted);
    return 0;
}
}  // namespace

void InstallRollover() {
    g_adaptiveBudget = Ini("AdaptiveBudget", 1) != 0;
    g_maxExtraBudgetMs = IniFloat("MaxExtraBudgetMS", 1.5f);
    if (g_maxExtraBudgetMs < 0.0f) g_maxExtraBudgetMs = 0.0f;
    if (g_maxExtraBudgetMs > 5.0f) g_maxExtraBudgetMs = 5.0f;  // cap to protect FPS on weak CPUs

    if (!HasAddr(aVmVtable) || !HasAddr(aVmUpdate) || !HasAddr(aMsgSlice) || !HasAddr(aSpinLock) ||
        !g_off.vmMsgCount || !g_off.vmFreezeLock || !g_off.vmState) {
        Line("Rollover: missing TESV.exe 1.9.32.0 RVAs/offsets (see ScriptLatencyFixLE_Addresses.ini): Rollover off");
        return;
    }
    const bool on = Swap(Addr(aVmVtable) + 4 * kPtrSize, aVmUpdate, reinterpret_cast<void*>(&RolloverUpdate));
    if (on) {
        Line("Rollover: VM slot 4 swapped (AdaptiveBudget=%d, MaxExtraBudgetMS=%.2f)",
             g_adaptiveBudget ? 1 : 0, g_maxExtraBudgetMs);
    } else {
        Note("Rollover: VM::Update is already replaced by another mod: Rollover off");
    }
}

void NoStackDumps() {
    if (!HasAddr(aOverstress) || !g_ver->dumps || !g_ver->dumpsLen) {
        Line("NoStackDumps: missing TESV.exe 1.9.32.0 RVA/signature (see ScriptLatencyFixLE_Addresses.ini): NoStackDumps off");
        return;
    }
    const size_t len = g_ver->dumpsLen;
    uint8_t nops[64];
    if (len > sizeof nops) return;
    memset(nops, 0x90, len);
    const void* at = reinterpret_cast<const void*>(Addr(aOverstress));
    if (!memcmp(at, nops, len)) {
        Line("NoStackDumps: already off");
        return;
    }
    if (memcmp(at, g_ver->dumps, len)) {
        Note("NoStackDumps: overload check bytes do not match (another mod?): NoStackDumps off");
        return;
    }
    Line(Write(Addr(aOverstress), nops, len) ? "NoStackDumps: overload check NOPed"
                                             : "NoStackDumps: VirtualProtect failed, left");
}

void InstallErrorSkipFormat() {
    if (!HasAddr(aErrFormat) || !HasAddr(aLogEnabled) || !g_off.vmLogger) {
        Line("ErrorSkipFormat: missing TESV.exe 1.9.32.0 RVAs/offsets (see ScriptLatencyFixLE_Addresses.ini): ErrorSkipFormat off");
        return;
    }
    // Prologue bytes must be verified for TESV.exe 1.9.32.0 before detouring.
    const bool on = Detour(aErrFormat, "\x55\x8B\xEC\x83\xEC", 5, reinterpret_cast<void*>(&Format), &g_formatterTrampoline);
    if (on) Line("ErrorSkipFormat: formatter hooked");
    else Note("ErrorSkipFormat: formatter bytes did not match or already hooked: ErrorSkipFormat off");
}

}  // namespace ws
