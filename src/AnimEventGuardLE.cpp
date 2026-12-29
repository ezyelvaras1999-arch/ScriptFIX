// AnimEventGuardLE.cpp — Scoped SEH guard around BShkbAnimationGraph::SendEvent
// called from BSAnimationGraphManager::SendEvent (TESV.exe 1.9.32.0, x86).
//
// Disassembly-verified directly in TESV.exe 1.9.32.0:
//   BSAnimationGraphManager::SendEvent  call site VA 0x00BA74C3 (RVA 0x007A74C3)
//   0x00BA74C0: 8B 0E             mov  ecx, [esi]          ; BShkbAnimationGraph*
//   0x00BA74C2: 53                push ebx                 ; eventArg*
//   0x00BA74C3: E8 48 6E 00 00    call 0x00BAE310          ; BShkbAnimationGraph::SendEvent (ret 4)
//   0x00BA74C8: 83 C6 04          add  esi, 4
//   0x00BA74CB: 3B F7             cmp  esi, edi
//   0x00BA74CD: 75 F1             jne  0x00BA74C0
//
// Catches any AV / invalid indirect control flow / stale hkBaseObject / hkbBehaviorGraph
// pointer inside SendEvent (including TESV.exe+0x007BF6B0 -> 0x011C020C) on worker or
// main threads using pure frame-scoped SEH (__try/__except). Does NOT touch global VEH,
// so Mnemosyne / crash loggers continue to work normally.
#include "Common.h"
#include <cstdint>
#include <cstring>

namespace ws {

bool g_animEventGuardOn = true;
bool g_animEventGuardInstalled = false;
volatile LONG g_animEventCaught = 0;

namespace {

constexpr uintptr_t kRvaGraphSendCall   = 0x007A74C3;
constexpr uintptr_t kRvaGraphSendTarget = 0x007AE310;

using GraphSendEventFn = void(__fastcall*)(uintptr_t graph, uintptr_t edx, uintptr_t arg1);
GraphSendEventFn g_origGraphSendEvent = nullptr;

int AnimEventSehFilter(DWORD code, EXCEPTION_POINTERS* ep, uintptr_t* outEip, uintptr_t* outAddr) {
    if (code != EXCEPTION_ACCESS_VIOLATION &&
        code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_PRIV_INSTRUCTION) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (ep && ep->ExceptionRecord) {
        *outEip = reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress);
        *outAddr = (ep->ExceptionRecord->NumberParameters >= 2)
                       ? static_cast<uintptr_t>(ep->ExceptionRecord->ExceptionInformation[1])
                       : 0;
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

void TryCallGraphSendEvent(uintptr_t graph, uintptr_t arg1) {
    uintptr_t faultEip = 0;
    uintptr_t faultAddr = 0;
    bool faulted = false;

    __try {
        g_origGraphSendEvent(graph, 0, arg1);
    } __except (AnimEventSehFilter(GetExceptionCode(), GetExceptionInformation(), &faultEip, &faultAddr)) {
        faulted = true;
    }

    if (faulted) {
        const LONG n = InterlockedIncrement(&g_animEventCaught);
        if (n <= 16) {
            Line("[AnimEventGuard] caught #%ld AV in BShkbAnimationGraph::SendEvent (graph=0x%08X eip=0x%08X addr=0x%08X)",
                 n,
                 static_cast<uint32_t>(graph),
                 static_cast<uint32_t>(faultEip),
                 static_cast<uint32_t>(faultAddr));
        }
    }
}

void __fastcall HookGraphSendEvent(uintptr_t graph, uintptr_t /*edx*/, uintptr_t arg1) {
    if (!g_animEventGuardOn || !graph) {
        if (g_origGraphSendEvent && graph) {
            g_origGraphSendEvent(graph, 0, arg1);
        }
        return;
    }
    TryCallGraphSendEvent(graph, arg1);
}

}  // namespace

void InstallAnimEventGuard() {
    g_animEventGuardOn = Ini("AnimEventGuard", 1) != 0;
    g_animEventGuardInstalled = false;
    if (!g_animEventGuardOn) {
        Line("[AnimEventGuard] disabled in INI");
        return;
    }

    const uintptr_t siteVa = g_exe + kRvaGraphSendCall;
    const uintptr_t targetVa = g_exe + kRvaGraphSendTarget;
    if (siteVa < g_exe + 0x1000 || siteVa + 10 >= g_imageEnd) {
        Line("[AnimEventGuard] target out of range");
        return;
    }

    const uint8_t* p = reinterpret_cast<const uint8_t*>(siteVa);
    // Verify surrounding loop bytes: add esi,4; cmp esi,edi; jne -0x0F
    const uint8_t expectedAfter[7] = { 0x83, 0xC6, 0x04, 0x3B, 0xF7, 0x75, 0xF1 };
    if (p[0] != 0xE8 || std::memcmp(p + 5, expectedAfter, sizeof(expectedAfter)) != 0) {
        Line("[AnimEventGuard] bytes mismatch at RVA=0x%08X, left untouched",
             static_cast<uint32_t>(kRvaGraphSendCall));
        return;
    }

    const int32_t oldRel = *reinterpret_cast<const int32_t*>(p + 1);
    const uintptr_t origTarget = siteVa + 5 + oldRel;
    if (origTarget != targetVa) {
        Line("[AnimEventGuard] chaining non-vanilla target=0x%08X at RVA=0x%08X",
             static_cast<uint32_t>(origTarget - g_exe), static_cast<uint32_t>(kRvaGraphSendCall));
    }
    g_origGraphSendEvent = reinterpret_cast<GraphSendEventFn>(origTarget);

    uint8_t patch[5];
    patch[0] = 0xE8;
    const int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&HookGraphSendEvent) - (siteVa + 5));
    std::memcpy(patch + 1, &newRel, 4);

    if (!Write(siteVa, patch, sizeof(patch))) {
        Line("[AnimEventGuard] write failed at RVA=0x%08X", static_cast<uint32_t>(kRvaGraphSendCall));
        return;
    }
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(siteVa), 5);

    g_animEventGuardInstalled = true;
    Line("[AnimEventGuard] LIVE at RVA=0x%08X (scoped SEH guard for BShkbAnimationGraph::SendEvent, target=0x%08X)",
         static_cast<uint32_t>(kRvaGraphSendCall),
         static_cast<uint32_t>(origTarget - g_exe));
}

}  // namespace ws
