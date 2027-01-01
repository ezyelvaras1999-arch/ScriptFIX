// LightDetailLE.cpp — Pixel-exact dead-light culling for Skyrim LE (TESV.exe 1.9.32.0, x86).
// Adapted from Faster-Lighting [LightDetail] (DeadLights, MIT concept).
//
// Wraps the 2 direct `call rel32` sites to BSLight::UpdateLOD (VA 0x00CC6590 / RVA 0x008C6590)
// without a trampoline and without depending on Crius V2 (fully compatible with Crius V2).
//
// Every offset below was disassembly-verified directly in TESV.exe 1.9.32.0:
//   BSLight::UpdateLOD                   RVA 0x008C6590 (void __thiscall(BSCullingProcess*))
//     call site 1 (activeLights loop)    RVA 0x0087736E (E8 1D F2 04 00)
//     call site 2                        RVA 0x0087A132 (E8 59 C4 04 00)
//   BSLight::lodDimmer                   +0x0C (float)
//   BSLight::objects (linked list head)  +0x10 (node: next=+0x00, NiGeometry*=+0x08)
//   BSLight::light (NiLight*)            +0x24
//   BSLight::frustrumCull                +0x34 (uint32_t, 0xFF = culled)
//   BSLight::lodFade                     +0x3B (uint8_t)
//   NiGeometry::shaderProp               +0xAC
//   BSShaderProperty::lightData          +0x38
//   BSShaderPropertyLightData::dirty     +0x14 (uint8_t, set to 1)
//   NiLight::fade                        +0xCC (float, verified at 0x00CCCCE2; 0xA8 was on global edx=[0x01BA8280]!)
//   NiLight::diffuse (r,g,b)             +0xB4, +0xB8, +0xBC (verified at 0x00CCCD08..0x00CCCD2E)
//   NiLight::radius.x                    +0xC0 (float, verified at 0x00CC65B5 & 0x00CC68C6)
#include "Common.h"
#include <cstring>

namespace ws {

bool g_lightDetailOn = true;
bool g_lightDetailInstalled = false;
volatile LONG64 g_ldCalls = 0;
volatile LONG64 g_ldDeadCulled = 0;
volatile LONG64 g_ldTransitions = 0;

namespace {

constexpr uintptr_t kRvaLightUpdateLOD = 0x008C6590;
constexpr uintptr_t kCallSites[2] = {
    0x0087736E,
    0x0087A132,
};

constexpr size_t kOffBsLodDimmer    = 0x0C;
constexpr size_t kOffBsObjects      = 0x10;
constexpr size_t kOffBsLight        = 0x24;
constexpr size_t kOffBsCull         = 0x34;
constexpr size_t kOffGeomShaderProp = 0xAC;
constexpr size_t kOffPropLightData  = 0x38;
constexpr size_t kOffLdChanged      = 0x14;

constexpr size_t kOffNiFade         = 0xCC;
constexpr size_t kOffNiDiffuse      = 0xB4;  // r, g, b
constexpr size_t kOffNiRadius       = 0xC0;

constexpr uint32_t kMaxListNodes    = 16384;

using LightUpdateLodFn = void(__fastcall*)(uintptr_t bsLight, uintptr_t edx, uintptr_t culler);
LightUpdateLodFn g_origLightUpdateLOD = nullptr;

inline void MarkLightObjectsChanged(uintptr_t bsLight) {
    __try {
        uintptr_t item = *reinterpret_cast<const uintptr_t*>(bsLight + kOffBsObjects);
        for (uint32_t n = 0; item && n < kMaxListNodes; ++n) {
            const uintptr_t geom = *reinterpret_cast<const uintptr_t*>(item + 0x08);
            const uintptr_t next = *reinterpret_cast<const uintptr_t*>(item);
            if (geom) {
                const uintptr_t prop = *reinterpret_cast<const uintptr_t*>(geom + kOffGeomShaderProp);
                if (prop) {
                    const uintptr_t ld = *reinterpret_cast<const uintptr_t*>(prop + kOffPropLightData);
                    if (ld) {
                        *reinterpret_cast<uint8_t*>(ld + kOffLdChanged) = 1;
                    }
                }
            }
            item = next;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

inline bool IsDeadLight(uintptr_t niLight) {
    const float radius = *reinterpret_cast<const float*>(niLight + kOffNiRadius);
    if (!(radius > 0.0f)) return true;
    const float fade = *reinterpret_cast<const float*>(niLight + kOffNiFade);
    if (fade == 0.0f) return true;
    const float dr = *reinterpret_cast<const float*>(niLight + kOffNiDiffuse);
    const float dg = *reinterpret_cast<const float*>(niLight + kOffNiDiffuse + 4);
    const float db = *reinterpret_cast<const float*>(niLight + kOffNiDiffuse + 8);
    return (dr == 0.0f && dg == 0.0f && db == 0.0f);
}

void __fastcall HookLightUpdateLOD(uintptr_t bsLight, uintptr_t /*edx*/, uintptr_t culler) {
    if (!g_lightDetailOn || !IsGameplayStageActive(kStageLightDetail) || !bsLight) {
        g_origLightUpdateLOD(bsLight, 0, culler);
        return;
    }

    InterlockedIncrement64(&g_ldCalls);

    bool dead = false;
    __try {
        const uintptr_t niLight = *reinterpret_cast<const uintptr_t*>(bsLight + kOffBsLight);
        if (niLight) {
            dead = IsDeadLight(niLight);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        dead = false;
    }

    if (dead) {
        InterlockedIncrement64(&g_ldDeadCulled);
        __try {
            uint32_t* cull = reinterpret_cast<uint32_t*>(bsLight + kOffBsCull);
            if (*cull != 0xFFu) {
                *cull = 0xFFu;
                MarkLightObjectsChanged(bsLight);
                InterlockedIncrement64(&g_ldTransitions);
            }
            *reinterpret_cast<float*>(bsLight + kOffBsLodDimmer) = 0.0f;
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        return;
    }

    g_origLightUpdateLOD(bsLight, 0, culler);
}

bool PatchCallRel32(uintptr_t siteVa, uintptr_t expectedTargetVa, void* detour) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(siteVa);
    if (p[0] != 0xE8) return false;
    const int32_t oldRel = *reinterpret_cast<const int32_t*>(p + 1);
    if (siteVa + 5 + oldRel != expectedTargetVa) return false;

    uint8_t patch[5];
    patch[0] = 0xE8;
    const int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(detour) - (siteVa + 5));
    std::memcpy(patch + 1, &newRel, 4);

    if (!Write(siteVa, patch, sizeof(patch))) return false;
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(siteVa), 5);
    return true;
}

}  // namespace

void InstallLightDetail() {
    g_lightDetailOn = Ini("LightDetailDeadLights", 1) != 0;
    g_lightDetailInstalled = false;
    if (!g_lightDetailOn) {
        Line("[LightDetail] disabled in INI");
        return;
    }

    const uintptr_t targetVa = g_exe + kRvaLightUpdateLOD;
    g_origLightUpdateLOD = reinterpret_cast<LightUpdateLodFn>(targetVa);

    int patched = 0;
    for (uintptr_t rva : kCallSites) {
        if (PatchCallRel32(g_exe + rva, targetVa, reinterpret_cast<void*>(&HookLightUpdateLOD))) {
            ++patched;
        }
    }

    if (patched > 0) {
        g_lightDetailInstalled = true;
        Line("[LightDetail] LIVE (sites=%d/2, pixel-exact DeadLights cull, Crius-independent)", patched);
    } else {
        Line("[LightDetail] Refused: no matching BSLight::UpdateLOD call sites");
    }
}

}  // namespace ws
