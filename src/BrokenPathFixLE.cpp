// BrokenPathFixLE.cpp — Guards NULL BSPathingCell pointers returned by PathingPoint::GetPlace
// (TESV.exe 1.9.32.0, RVA 0x0072D4F0 / VA 0x00B2D4F0) at 4 verified path-comparison sites.
// Adapted from BrokenPathFix (uniwars).
//
// Disassembly-verified directly in TESV.exe 1.9.32.0:
//   PathingCell::IsSameLocation = vtable[10] (+0x28) of 0x010C5E9C (VA 0x0060A850)
//   PathingPoint::GetPlace      = VA 0x00B2D4F0 (RVA 0x0072D4F0)
//   Site 0 (kStart):   RVA 0x0074607E -> test al, al at RVA 0x00746099
//   Site 1 (kEnd):     RVA 0x0074610C -> test al, al at RVA 0x00746127
//   Site 2 (kBetween): RVA 0x00746532 -> test al, al at RVA 0x00746552
//   Site 3 (extra):    RVA 0x0073F209 -> pop edi; test al, al at RVA 0x0073F221
//
// When a path point has no cell/worldspace (NULL), returning al=0 ("not same place") causes
// the NPC to drop the broken path and request a new one instead of dereferencing NULL.
// Zero Crius dependency, zero runtime overhead on valid paths.
#include "Common.h"
#include <cstdint>
#include <cstring>

namespace ws {

bool g_brokenPathFixOn = true;
bool g_brokenPathFixInstalled = false;
volatile LONG g_brokenPathsAvoided = 0;

namespace {

constexpr uintptr_t kRvaGetPlace = 0x0072D4F0;

uintptr_t g_getPlaceVa = 0;
uintptr_t g_cont[4] = {};
uintptr_t g_bad[4]  = {};

__declspec(naked) void BrokenPathGuard0() {
    __asm {
        call dword ptr [g_getPlaceVa]
        test eax, eax
        jz   bad_path0
        cmp  dword ptr [eax], 0
        jz   bad_path0
        jmp  dword ptr [g_cont + 0]
    bad_path0:
        lock add dword ptr [g_brokenPathsAvoided], 1
        xor  al, al
        jmp  dword ptr [g_bad + 0]
    }
}

__declspec(naked) void BrokenPathGuard1() {
    __asm {
        call dword ptr [g_getPlaceVa]
        test eax, eax
        jz   bad_path1
        cmp  dword ptr [eax], 0
        jz   bad_path1
        jmp  dword ptr [g_cont + 4]
    bad_path1:
        lock add dword ptr [g_brokenPathsAvoided], 1
        xor  al, al
        jmp  dword ptr [g_bad + 4]
    }
}

__declspec(naked) void BrokenPathGuard2() {
    __asm {
        call dword ptr [g_getPlaceVa]
        test eax, eax
        jz   bad_path2
        cmp  dword ptr [eax], 0
        jz   bad_path2
        jmp  dword ptr [g_cont + 8]
    bad_path2:
        lock add dword ptr [g_brokenPathsAvoided], 1
        xor  al, al
        jmp  dword ptr [g_bad + 8]
    }
}

__declspec(naked) void BrokenPathGuard3() {
    __asm {
        call dword ptr [g_getPlaceVa]
        test eax, eax
        jz   bad_path3
        cmp  dword ptr [eax], 0
        jz   bad_path3
        jmp  dword ptr [g_cont + 12]
    bad_path3:
        lock add dword ptr [g_brokenPathsAvoided], 1
        xor  al, al
        jmp  dword ptr [g_bad + 12]
    }
}

struct SiteSpec {
    uintptr_t   callRva;
    uintptr_t   badRva;
    void*       guard;
    const char* name;
    uint8_t     postBytes[4];
};

const SiteSpec kSites[4] = {
    { 0x0074607E, 0x00746099, reinterpret_cast<void*>(&BrokenPathGuard0), "kStart",   { 0x8B, 0x18, 0x8B, 0x33 } },
    { 0x0074610C, 0x00746127, reinterpret_cast<void*>(&BrokenPathGuard1), "kEnd",     { 0x8B, 0x18, 0x8B, 0x33 } },
    { 0x00746532, 0x00746552, reinterpret_cast<void*>(&BrokenPathGuard2), "kBetween", { 0x8B, 0x00, 0x8B, 0x18 } },
    { 0x0073F209, 0x0073F221, reinterpret_cast<void*>(&BrokenPathGuard3), "kExtra",   { 0x8B, 0x38, 0x8B, 0x1F } },
};

}  // namespace

void InstallBrokenPathFix() {
    g_brokenPathFixOn = Ini("BrokenPathFix", 1) != 0;
    g_brokenPathFixInstalled = false;
    if (!g_brokenPathFixOn) {
        Line("[BrokenPathFix] disabled in INI");
        return;
    }

    g_getPlaceVa = g_exe + kRvaGetPlace;
    int patched = 0;

    for (int i = 0; i < 4; ++i) {
        const auto& s = kSites[i];
        const uintptr_t siteVa = g_exe + s.callRva;
        if (siteVa < g_exe + 0x1000 || siteVa + 9 >= g_imageEnd) continue;

        const uint8_t* p = reinterpret_cast<const uint8_t*>(siteVa);
        if (p[0] != 0xE8) {
            Line("[BrokenPathFix] %s expected E8 at RVA=0x%08X, skipped",
                 s.name, static_cast<uint32_t>(s.callRva));
            continue;
        }
        const int32_t oldRel = *reinterpret_cast<const int32_t*>(p + 1);
        if (siteVa + 5 + oldRel != g_getPlaceVa) {
            Line("[BrokenPathFix] %s target mismatch at RVA=0x%08X, skipped",
                 s.name, static_cast<uint32_t>(s.callRva));
            continue;
        }
        if (std::memcmp(p + 5, s.postBytes, 4) != 0) {
            Line("[BrokenPathFix] %s post-bytes mismatch at RVA=0x%08X, skipped",
                 s.name, static_cast<uint32_t>(s.callRva));
            continue;
        }

        g_cont[i] = siteVa + 5;
        g_bad[i]  = g_exe + s.badRva;

        uint8_t patch[5];
        patch[0] = 0xE9;
        const int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(s.guard) - (siteVa + 5));
        std::memcpy(patch + 1, &newRel, 4);

        if (Write(siteVa, patch, sizeof(patch))) {
            FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(siteVa), 5);
            ++patched;
        }
    }

    if (patched > 0) {
        g_brokenPathFixInstalled = true;
        Line("[BrokenPathFix] LIVE (sites=%d/4, NULL BSPathingCell guard, Crius-independent)", patched);
    } else {
        Line("[BrokenPathFix] Refused: no matching GetPlace call sites");
    }
}

}  // namespace ws
