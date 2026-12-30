// TorchLightNullFixLE.cpp — Guards vanilla NULL dereference at TESV.exe+0x0009D632
// (VA 0x0049D632, AILinearTaskThread, observed when equipping a torch).
//
// Disassembly verified directly in TESV.exe 1.9.32.0 (0x0049D620..0x0049D63D):
//   49D620: 8B F0                          mov    esi, eax
//   49D622: 85 F6                          test   esi, esi
//   49D624: 74 16                          je     0x49D63C
//   49D626: 8B 06                          mov    eax, [esi]
//   49D628: 50                             push   eax
//   49D629: 8B CE                          mov    ecx, esi
//   49D62B: E8 50 F6 FF FF                 call   0x49CC80     ; NiPointer::Set(this, newPtr)
//   49D630: 8B 0E                          mov    ecx, [esi]   ; NULL when [esi] was already NULL
//   49D632: C7 81 CC 00 00 00 00 00 80 3F  mov    dword ptr [ecx+0xCC], 0x3F800000 ; 1.0f -> CTD!
//   49D63C: 5E                             pop    esi
//   49D63D: C3                             ret
//
// We guard the 12-byte sequence at RVA 0x0009D630: when ecx == 0 we skip the
// write and continue cleanly at RVA 0x0009D63C (pop esi; ret).
#include "Common.h"

namespace ws {

bool g_torchLightNullFixOn = true;
bool g_torchLightNullFixInstalled = false;
volatile LONG g_torchLightNullPrevented = 0;

namespace {

constexpr uintptr_t kRvaTorchLightLoad = 0x0009D630;  // VA 0x0049D630
constexpr uintptr_t kRvaTorchLightRet  = 0x0009D63C;  // pop esi; ret

uintptr_t g_torchLightRet = 0;

__declspec(naked) void TorchLightNullGuard() {
    __asm {
        mov  ecx, [esi]
        test ecx, ecx
        jz   skip_write
        mov  dword ptr [ecx + 0xCC], 0x3F800000
        jmp  dword ptr [g_torchLightRet]
    skip_write:
        lock add dword ptr [g_torchLightNullPrevented], 1
        jmp  dword ptr [g_torchLightRet]
    }
}

}  // namespace

void InstallTorchLightNullFix() {
    g_torchLightNullFixOn = Ini("TorchLightNullFix", 1) != 0;
    if (!g_torchLightNullFixOn) {
        Line("[TorchLightNullFix] disabled in INI");
        return;
    }

    const uintptr_t target = g_exe + kRvaTorchLightLoad;
    if (target < g_exe + 0x1000 || target + 12 >= g_imageEnd) {
        Line("[TorchLightNullFix] target out of range");
        return;
    }

    const BYTE expected[12] = {
        0x8B, 0x0E,
        0xC7, 0x81, 0xCC, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x3F
    };
    if (memcmp(reinterpret_cast<const void*>(target), expected, sizeof(expected)) != 0) {
        Line("[TorchLightNullFix] bytes mismatch at RVA=0x%08X, left untouched",
             static_cast<uint32_t>(kRvaTorchLightLoad));
        return;
    }

    g_torchLightRet = g_exe + kRvaTorchLightRet;

    BYTE patch[12];
    patch[0] = 0xE9;
    *reinterpret_cast<int32_t*>(patch + 1) =
        static_cast<int32_t>(reinterpret_cast<uintptr_t>(&TorchLightNullGuard) - (target + 5));
    for (size_t i = 5; i < sizeof(patch); ++i) patch[i] = 0x90;

    DWORD oldProt = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(target), sizeof(patch), PAGE_EXECUTE_READWRITE, &oldProt)) {
        Line("[TorchLightNullFix] VirtualProtect failed");
        return;
    }
    memcpy(reinterpret_cast<void*>(target), patch, sizeof(patch));
    VirtualProtect(reinterpret_cast<void*>(target), sizeof(patch), oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(target), sizeof(patch));

    g_torchLightNullFixInstalled = true;
    Line("[TorchLightNullFix] LIVE at RVA=0x%08X (null guard -> ret at 0x%08X)",
         static_cast<uint32_t>(kRvaTorchLightLoad),
         static_cast<uint32_t>(kRvaTorchLightRet));
}

}  // namespace ws
