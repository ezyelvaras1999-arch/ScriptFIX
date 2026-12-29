// IdleDtorNullFixLE.cpp — Guards vanilla NULL dereference inside TESIdleForm::~TESIdleForm
// (TESV.exe 1.9.32.0, RVA 0x0015E05F / VA 0x0055E05F).
//
// Disassembly at 0x0055E050..0x0055E073:
//   55E050: 8B 4E 20                mov    ecx, [esi+0x20]
//   55E053: 33 C0                   xor    eax, eax
//   55E055: 85 C9                   test   ecx, ecx
//   55E057: 74 06                   je     0x55E05F
//   55E059: 57                      push   edi
//   55E05A: E8 81 A5 F2 FF          call   0x4885E0        ; NiFormArray::GetAt(i)
//   55E05F: C7 40 24 00 00 00 00    mov    [eax+0x24], 0   ; CTD if eax == NULL!
//   55E066: 8B 10                   mov    edx, [eax]
//   ...
//   55E070: 47                      inc    edi
//
// When GetAt(i) returns NULL (or ecx == 0), we skip clearing/deleting that entry
// and jump straight to 0x0055E070 (inc edi) to continue destroying the rest of the array.
#include "Common.h"

namespace ws {

bool g_idleDtorNullFixOn = true;
bool g_idleDtorNullFixInstalled = false;
volatile LONG g_idleDtorNullPrevented = 0;

namespace {

constexpr uintptr_t kRvaIdleDtorWrite = 0x0015E05F;  // VA 0x0055E05F
constexpr uintptr_t kRvaIdleDtorCont  = 0x0015E066;  // mov edx, [eax]
constexpr uintptr_t kRvaIdleDtorSkip  = 0x0015E070;  // inc edi

uintptr_t g_idleDtorContinue = 0;
uintptr_t g_idleDtorSkip = 0;

__declspec(naked) void IdleDtorNullGuard() {
    __asm {
        test eax, eax
        jz   skip_elem
        mov  dword ptr [eax + 0x24], 0
        jmp  dword ptr [g_idleDtorContinue]
    skip_elem:
        lock add dword ptr [g_idleDtorNullPrevented], 1
        jmp  dword ptr [g_idleDtorSkip]
    }
}

}  // namespace

void InstallIdleDtorNullFix() {
    g_idleDtorNullFixOn = Ini("IdleDtorNullFix", 1) != 0;
    if (!g_idleDtorNullFixOn) {
        Line("[IdleDtorNullFix] disabled in INI");
        return;
    }

    const uintptr_t target = g_exe + kRvaIdleDtorWrite;
    if (target < g_exe + 0x1000 || target + 7 >= g_imageEnd) {
        Line("[IdleDtorNullFix] target out of range");
        return;
    }

    const BYTE expected[7] = { 0xC7, 0x40, 0x24, 0x00, 0x00, 0x00, 0x00 };
    if (memcmp(reinterpret_cast<const void*>(target), expected, 7) != 0) {
        Line("[IdleDtorNullFix] bytes mismatch at RVA=0x%08X, left untouched",
             static_cast<uint32_t>(kRvaIdleDtorWrite));
        return;
    }

    g_idleDtorContinue = g_exe + kRvaIdleDtorCont;
    g_idleDtorSkip     = g_exe + kRvaIdleDtorSkip;

    BYTE patch[7];
    patch[0] = 0xE9;
    *reinterpret_cast<int32_t*>(patch + 1) =
        static_cast<int32_t>(reinterpret_cast<uintptr_t>(&IdleDtorNullGuard) - (target + 5));
    patch[5] = 0x90;
    patch[6] = 0x90;

    DWORD oldProt = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(target), 7, PAGE_EXECUTE_READWRITE, &oldProt)) {
        Line("[IdleDtorNullFix] VirtualProtect failed");
        return;
    }
    memcpy(reinterpret_cast<void*>(target), patch, 7);
    VirtualProtect(reinterpret_cast<void*>(target), 7, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(target), 7);

    g_idleDtorNullFixInstalled = true;
    Line("[IdleDtorNullFix] LIVE at RVA=0x%08X (null guard -> skip to 0x%08X)",
         static_cast<uint32_t>(kRvaIdleDtorWrite),
         static_cast<uint32_t>(kRvaIdleDtorSkip));
}

}  // namespace ws
