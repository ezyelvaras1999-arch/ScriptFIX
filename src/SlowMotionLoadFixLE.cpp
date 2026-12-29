// SlowMotionLoadFixLE.cpp — Always reset global time multiplier when loading a save
// (TESV.exe 1.9.32.0, RVA 0x00281095 / VA 0x00681095).
//
// Adapted from SlowMotionLoadFix (uniwars).
// Disassembly at 0x0068108B..0x006810C1:
//   68108B: 8B 0D 60 75 2E 01       mov    ecx, ds:0x012E7560  ; VATS singleton
//   681091: 83 79 10 00             cmp    dword ptr [ecx+0x10], 0
//   681095: 74 2A                   je     0x006810C1          ; skips reset if no killcam!
//   681097: ...                     VATS::Leave(1, 0, 0)
//   6810A1: ...                     VATS::SetMagicTimeSlowdown(0.0f)
//   6810AE: 53                      push   ebx                 ; ebx = 1
//   6810AF: 51                      push   ecx
//   6810B0: B9 D0 AD B4 01          mov    ecx, 0x01B4ADD0     ; g_mainTime
//   6810B5: C7 04 24 00 00 80 3F    mov    dword ptr [esp], 1.0f
//   6810BC: E8 8F A0 3C 00          call   0x00A4B150          ; SetGlobalTimeMultiplier(1.0f, 1)
//   6810C1: ...
//
// Changing `74 2A` -> `74 17` makes non-VATS loads jump straight to 0x006810AE so bow zoom
// (Steady Hand) or leftover slow motion never persists across a save load.
#include "Common.h"
#include <cstring>

namespace ws {

bool g_slowMoLoadFixOn = true;
bool g_slowMoLoadFixInstalled = false;

namespace {

constexpr uintptr_t kRvaVatsCmp = 0x00281091;  // 83 79 10 00 74 2A
constexpr uintptr_t kRvaVatsJe  = 0x00281095;  // 74 2A -> 74 17

}  // namespace

void InstallSlowMotionLoadFix() {
    g_slowMoLoadFixOn = Ini("SlowMotionLoadFix", 1) != 0;
    g_slowMoLoadFixInstalled = false;
    if (!g_slowMoLoadFixOn) {
        Line("[SlowMotionLoadFix] disabled in INI");
        return;
    }

    const uintptr_t cmpVa = g_exe + kRvaVatsCmp;
    const uintptr_t jeVa  = g_exe + kRvaVatsJe;
    if (cmpVa < g_exe + 0x1000 || jeVa + 2 >= g_imageEnd) {
        Line("[SlowMotionLoadFix] target out of range");
        return;
    }

    // Verify full context bytes: cmp [ecx+0x10],0 / je +0x2A
    const uint8_t expectedCtx[6] = { 0x83, 0x79, 0x10, 0x00, 0x74, 0x2A };
    // Verify destination starts with `push ebx; push ecx; mov ecx, 0x01B4ADD0`
    const uint8_t expectedDst[7] = { 0x53, 0x51, 0xB9, 0xD0, 0xAD, 0xB4, 0x01 };
    if (std::memcmp(reinterpret_cast<const void*>(cmpVa), expectedCtx, sizeof(expectedCtx)) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(jeVa + 2 + 0x17), expectedDst, sizeof(expectedDst)) != 0) {
        Line("[SlowMotionLoadFix] bytes mismatch at RVA=0x%08X, left untouched",
             static_cast<uint32_t>(kRvaVatsJe));
        return;
    }

    const uint8_t patch[2] = { 0x74, 0x17 };
    if (!Write(jeVa, patch, sizeof(patch))) {
        Line("[SlowMotionLoadFix] write failed at RVA=0x%08X", static_cast<uint32_t>(kRvaVatsJe));
        return;
    }
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(jeVa), sizeof(patch));

    g_slowMoLoadFixInstalled = true;
    Line("[SlowMotionLoadFix] LIVE at RVA=0x%08X (74 2A -> 74 17, resets timeMult on every load)",
         static_cast<uint32_t>(kRvaVatsJe));
}

}  // namespace ws
