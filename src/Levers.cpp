// Non-FastMode performance levers for SLE 1.9.32.0:
//   Rollover         gives the VM's message slice the frame time VM::Update's other shares left unused.
//   AdaptiveBudget   (SLE weak-PC optimization) grants a bounded extra slice when the message queue is still backed up.
//   NoStackDumps     clears the overload check that starts a Papyrus stack dump.
//   ErrorSkipFormat  skips building a script error's text when nothing reads it.
#include "Common.h"

namespace ws {
namespace {
// VM::Update (vtable slot 4, __thiscall)
uint32_t __fastcall RolloverUpdate(uintptr_t vm, uintptr_t /*edx*/, float ms) {
    LARGE_INTEGER t0, t1, t2;
    QueryPerformanceCounter(&t0);
    FastModeEnterSection();
    const uint32_t result = ThisCall<uint32_t>(Addr(aVmUpdate), vm, ms);
    FastModeLeaveSection();
    QueryPerformanceCounter(&t1);

    NotifyMainThreadHeartbeat();
    g_lastVmUpdateMs = GetTickCount();
    const int32_t msgWaiting = Read<int32_t>(vm + g_off.vmMsgCount);
    InterlockedExchange(&g_lastMsgWaiting, msgWaiting);
    if (!g_rolloverOn || msgWaiting <= 0) return result;

    const float elapsed = static_cast<float>((t1.QuadPart - t0.QuadPart) * g_msPerTick);
    const float left = ms - elapsed;
    const float floorMs = HasAddr(aRollFloor) ? Read<float>(Addr(aRollFloor)) : 0.1f;

    const bool doRollover = left >= floorMs;
    const float maxExtra = g_maxExtraBudgetMs;
    const bool doAdaptive = !doRollover && g_adaptiveBudget && maxExtra >= floorMs;
    if (!doRollover && !doAdaptive) return result;

    // Cap single-frame combat bursts so heavy multi-NPC fights never stall the render thread.
    float sliceMs = doRollover ? left : maxExtra;
    if (msgWaiting >= 40 && sliceMs > 4.0f) sliceMs = 4.0f;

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
        InterlockedExchange(&g_lastMsgWaiting, Read<int32_t>(vm + g_off.vmMsgCount));
    }
    Unlock(vm + g_off.vmFreezeLock);
    return result;
}

uintptr_t g_formatterTrampoline = 0;
uintptr_t __cdecl Format(uintptr_t stack, const char* msg, uint32_t sev, char* out, uint32_t size) {
    const uintptr_t logger = g_off.vmLogger ? Read<uintptr_t>(g_vm + g_off.vmLogger) : 0;
    if (!g_errSkipOn || !out || !size || !logger || (HasAddr(aLogEnabled) && Read<uint8_t>(Addr(aLogEnabled))) ||
        Read<uint32_t>(logger + 0x0C) || Read<uint32_t>(logger + 0x18)) {
        return Call<uintptr_t>(g_formatterTrampoline, stack, msg, sev, out, size);
    }
    out[0] = 0;
    InterlockedIncrement64(&g_unformatted);
    return 0;
}
}  // namespace

void InstallRollover() {
    g_adaptiveBudget = Ini("AdaptiveBudget", 1) != 0;
    float maxExtra = IniFloat("MaxExtraBudgetMS", 1.5f);
    if (maxExtra < 0.0f) maxExtra = 0.0f;
    if (maxExtra > 5.0f) maxExtra = 5.0f;
    g_maxExtraBudgetMs = maxExtra;

    if (!HasAddr(aVmVtable) || !HasAddr(aVmUpdate) || !HasAddr(aMsgSlice) || !HasAddr(aSpinLock) ||
        !g_off.vmMsgCount || !g_off.vmFreezeLock || !g_off.vmState) {
        Line("Rollover: missing TESV.exe 1.9.32.0 RVAs/offsets: Rollover off");
        return;
    }
    const bool on = Swap(Addr(aVmVtable) + 4 * kPtrSize, aVmUpdate, reinterpret_cast<void*>(&RolloverUpdate));
    g_rolloverInstalled = on;
    g_rolloverOn = on && (Ini("Rollover", 1) != 0);
    if (on) {
        Line("Rollover: VM slot 4 swapped (Rollover=%d, AdaptiveBudget=%d, MaxExtraBudgetMS=%.2f)",
             g_rolloverOn ? 1 : 0, g_adaptiveBudget ? 1 : 0, g_maxExtraBudgetMs);
    } else {
        Note("Rollover: VM::Update is already replaced by another mod: Rollover off");
    }
}

void SetNoStackDumps(bool on) {
    if (!g_noStackDumpsAvailable || !HasAddr(aOverstress) || !g_ver->dumps || !g_ver->dumpsLen) return;
    const size_t len = g_ver->dumpsLen;
    if (on) {
        uint8_t nops[64];
        if (len > sizeof nops) return;
        memset(nops, 0x90, len);
        if (Write(Addr(aOverstress), nops, len)) g_noStackDumpsOn = true;
    } else {
        if (Write(Addr(aOverstress), g_ver->dumps, len)) g_noStackDumpsOn = false;
    }
}

void NoStackDumps() {
    if (!HasAddr(aOverstress) || !g_ver->dumps || !g_ver->dumpsLen) {
        Line("NoStackDumps: missing TESV.exe 1.9.32.0 RVA/signature: NoStackDumps off");
        return;
    }
    const size_t len = g_ver->dumpsLen;
    uint8_t nops[64];
    if (len > sizeof nops) return;
    memset(nops, 0x90, len);
    const void* at = reinterpret_cast<const void*>(Addr(aOverstress));
    if (!memcmp(at, nops, len)) {
        g_noStackDumpsAvailable = true;
        g_noStackDumpsOn = true;
        Line("NoStackDumps: already off");
        return;
    }
    if (memcmp(at, g_ver->dumps, len)) {
        Note("NoStackDumps: overload check bytes do not match (another mod?): NoStackDumps off");
        return;
    }
    g_noStackDumpsAvailable = true;
    if (Ini("NoStackDumps", 1)) {
        SetNoStackDumps(true);
        Line(g_noStackDumpsOn ? "NoStackDumps: overload check (36 bytes) NOPed"
                              : "NoStackDumps: VirtualProtect failed, left");
    } else {
        g_noStackDumpsOn = false;
        Line("NoStackDumps=0: left");
    }
}

void InstallErrorSkipFormat() {
    if (!HasAddr(aErrFormat) || !HasAddr(aLogEnabled) || !g_off.vmLogger) {
        Line("ErrorSkipFormat: missing TESV.exe 1.9.32.0 RVAs/offsets: ErrorSkipFormat off");
        return;
    }
    // TESV.exe+0x008395D0: 8B 15 84 70 BA 01 (mov edx, ds:0x1ba7084) - 6 bytes
    const bool on = Detour(aErrFormat, "\x8B\x15\x84\x70\xBA\x01", 6, reinterpret_cast<void*>(&Format), &g_formatterTrampoline);
    g_errSkipInstalled = on;
    g_errSkipOn = on && (Ini("ErrorSkipFormat", 1) != 0);
    if (on) Line("ErrorSkipFormat: formatter hooked (active=%d)", g_errSkipOn ? 1 : 0);
    else Note("ErrorSkipFormat: formatter bytes did not match or already hooked: ErrorSkipFormat off");
}

}  // namespace ws
