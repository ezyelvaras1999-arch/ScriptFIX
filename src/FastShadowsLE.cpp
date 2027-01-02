// FastShadowsLE.cpp — Adaptive shadows, lights & view-distance scaling for Skyrim LE (1.9.32.0, D3D9).
// Dynamically adjusts verified TESV.exe runtime settings across 4 tiers (NORMAL/MED/HIGH/EXTREME)
// based on real character speed, active combat count, crowd density, live FPS, and RAM pressure.
// Restores user defaults smoothly once pressure clears.
#include "Common.h"
#include <cmath>
#include <cstring>

namespace ws {

bool g_fastShadowsOn = true;
volatile LONG g_fsTier = 0;
float g_fsCurDist = 0.0f;
int g_fsCurBlur = 0;
int g_fsCurGrass = 1;
float g_fsCurSunUpd = 1.0f;

namespace {

struct TesvSetting {
    void* vtbl;
    union {
        int32_t i;
        uint32_t u;
        float f;
        uint8_t b;
    } data;
    const char* name;
};

using SettingGetFn = bool(__thiscall*)(void* coll, const char* name, TesvSetting** out);

// Verified TESV.exe 1.9.32.0 runtime setting collections & lookup (same as StutterMitigationLE.cpp)
constexpr uintptr_t kRvaIniCollection = 0x01797F14;  // VA 0x01B97F14
constexpr uintptr_t kRvaIniPrefColl   = 0x0178FAF8;  // VA 0x01B8FAF8
constexpr uintptr_t kRvaSettingGetInt = 0x001263E0;  // VA 0x005263E0

// Verified TESV.exe 1.9.32.0 .data Setting RVAs (all verified against exact name pointers).
constexpr uintptr_t kRvaShadowDist       = 0x00ED06F8;  // fShadowDistance:Display
constexpr uintptr_t kRvaInteriorDist     = 0x00ED0704;  // fInteriorShadowDistance:Display
constexpr uintptr_t kRvaShadowBlur       = 0x00ED06E8;  // iBlurDeferredShadowMask:Display
constexpr uintptr_t kRvaShadowsOnGrass   = 0x00ECF90C;  // bShadowsOnGrass:Display
constexpr uintptr_t kRvaSunUpdateTime    = 0x00ED071C;  // fSunShadowUpdateTime:Display
constexpr uintptr_t kRvaLodObjects       = 0x00E3E51C;  // fLODFadeOutMultObjects:LOD
constexpr uintptr_t kRvaLodItems         = 0x00E3E510;  // fLODFadeOutMultItems:LOD
constexpr uintptr_t kRvaLodActors        = 0x00E3E504;  // fLODFadeOutMultActors:LOD
constexpr uintptr_t kRvaGrassFade        = 0x00E403C4;  // fGrassStartFadeDistance:Grass

// Core shadow/LOD pointers
TesvSetting* g_sDist = nullptr;
TesvSetting* g_sIntDist = nullptr;
TesvSetting* g_sBlur = nullptr;
TesvSetting* g_sGrass = nullptr;
TesvSetting* g_sSunUpd = nullptr;
TesvSetting* g_sLodObj = nullptr;
TesvSetting* g_sLodItem = nullptr;
TesvSetting* g_sLodAct = nullptr;
TesvSetting* g_sGrassFade = nullptr;

// Extended light & distance pointers (looked up dynamically via SettingCollectionList::Get_Internal)
TesvSetting* g_sLightFade = nullptr;   // fLightLODStartFade:Display
TesvSetting* g_sSpecFade = nullptr;    // fSpecularityLODStartFade:Display
TesvSetting* g_sShadowLod = nullptr;   // fShadowLODStartFade:Display
TesvSetting* g_sMeshLod1 = nullptr;    // fMeshLODLevel1FadeDist:Display
TesvSetting* g_sMeshLod2 = nullptr;    // fMeshLODLevel2FadeDist:Display

bool g_capturedBaseline = false;
float g_baseDist = 2500.0f;
float g_baseIntDist = 3000.0f;
int32_t g_baseBlur = 5;
uint8_t g_baseGrass = 1;
float g_baseSunUpd = 1.0f;
float g_baseLodObj = 5.0f;
float g_baseLodItem = 3.0f;
float g_baseLodAct = 6.0f;
float g_baseGrassFade = 0.0f;
float g_baseLightFade = 3500.0f;
float g_baseSpecFade = 1000.0f;
float g_baseShadowLod = 1000.0f;
float g_baseMeshLod1 = 4096.0f;
float g_baseMeshLod2 = 3072.0f;

bool g_ownDist = true;
bool g_ownIntDist = true;
bool g_ownBlur = true;
bool g_ownGrass = true;
bool g_ownSunUpd = true;
bool g_ownLodObj = true;
bool g_ownLodItem = true;
bool g_ownLodAct = true;
bool g_ownGrassFade = true;
bool g_ownLightFade = true;
bool g_ownSpecFade = true;
bool g_ownShadowLod = true;
bool g_ownMeshLod1 = true;
bool g_ownMeshLod2 = true;

float g_lastDist = 0.0f;
float g_lastIntDist = 0.0f;
int32_t g_lastBlur = 0;
uint8_t g_lastGrass = 1;
float g_lastSunUpd = 1.0f;
float g_lastLodObj = 5.0f;
float g_lastLodItem = 3.0f;
float g_lastLodAct = 6.0f;
float g_lastGrassFade = 0.0f;
float g_lastLightFade = 3500.0f;
float g_lastSpecFade = 1000.0f;
float g_lastShadowLod = 1000.0f;
float g_lastMeshLod1 = 4096.0f;
float g_lastMeshLod2 = 3072.0f;

int g_appliedTier = -1;
int g_pendingTier = 0;
DWORD g_lastTierChangeMs = 0;
DWORD g_lastAnySwitchMs = 0;
DWORD g_lastUpdateMs = 0;
DWORD g_lastMemPollMs = 0;
DWORD g_lastMemLoadPct = 0;
float g_emaFps = 0.0f;

TesvSetting* VerifySetting(uintptr_t rva, const char* expectedName) {
    __try {
        auto* s = reinterpret_cast<TesvSetting*>(g_exe + rva);
        if (!s || !s->name) return nullptr;
        if (std::strcmp(s->name, expectedName) != 0) return nullptr;
        return s;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

TesvSetting* LookupSettingByName(const char* key) {
    __try {
        auto* iniPtr = reinterpret_cast<void**>(g_exe + kRvaIniCollection);
        auto* prefPtr = reinterpret_cast<void**>(g_exe + kRvaIniPrefColl);
        auto getFn = reinterpret_cast<SettingGetFn>(g_exe + kRvaSettingGetInt);
        if (!getFn) return nullptr;
        TesvSetting* s = nullptr;
        if (iniPtr && *iniPtr) getFn(*iniPtr, key, &s);
        if (!s && prefPtr && *prefPtr) getFn(*prefPtr, key, &s);
        if (s && s->name && std::strcmp(s->name, key) == 0) return s;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return nullptr;
}

void ApplyFloatSetting(TesvSetting* s, bool& own, float& last, float target, float tol, const char* label) {
    if (!s || !own) return;
    if (g_appliedTier >= 0 && std::fabs(s->data.f - last) > tol) {
        own = false;
        Line("[FastShadows] %s changed externally -> relinquishing", label);
        return;
    }
    s->data.f = target;
    last = target;
}

float ScaleFloor(float base, float mult, float floorVal) {
    if (base <= floorVal) return base;
    const float scaled = base * mult;
    return (scaled < floorVal) ? floorVal : scaled;
}

void CaptureBaselineIfReady() {
    if (g_capturedBaseline) return;
    // Lazy-resolve runtime light/distance settings once collections are initialized
    if (!g_sLightFade) g_sLightFade = LookupSettingByName("fLightLODStartFade:Display");
    if (!g_sSpecFade)  g_sSpecFade  = LookupSettingByName("fSpecularityLODStartFade:Display");
    if (!g_sShadowLod) g_sShadowLod = LookupSettingByName("fShadowLODStartFade:Display");
    if (!g_sMeshLod1)  g_sMeshLod1  = LookupSettingByName("fMeshLODLevel1FadeDist:Display");
    if (!g_sMeshLod2)  g_sMeshLod2  = LookupSettingByName("fMeshLODLevel2FadeDist:Display");

    __try {
        if (g_sDist && std::isfinite(g_sDist->data.f) && g_sDist->data.f >= 256.0f && g_sDist->data.f <= 32768.0f)
            g_baseDist = g_sDist->data.f;
        if (g_sIntDist && std::isfinite(g_sIntDist->data.f) && g_sIntDist->data.f >= 256.0f && g_sIntDist->data.f <= 32768.0f)
            g_baseIntDist = g_sIntDist->data.f;
        if (g_sBlur && g_sBlur->data.i >= 0 && g_sBlur->data.i <= 16)
            g_baseBlur = g_sBlur->data.i;
        if (g_sGrass)
            g_baseGrass = g_sGrass->data.b ? 1 : 0;
        if (g_sSunUpd && std::isfinite(g_sSunUpd->data.f) && g_sSunUpd->data.f >= 0.0f && g_sSunUpd->data.f <= 10.0f)
            g_baseSunUpd = g_sSunUpd->data.f;
        if (g_sLodObj && std::isfinite(g_sLodObj->data.f) && g_sLodObj->data.f >= 1.0f && g_sLodObj->data.f <= 50.0f)
            g_baseLodObj = g_sLodObj->data.f;
        if (g_sLodItem && std::isfinite(g_sLodItem->data.f) && g_sLodItem->data.f >= 1.0f && g_sLodItem->data.f <= 50.0f)
            g_baseLodItem = g_sLodItem->data.f;
        if (g_sLodAct && std::isfinite(g_sLodAct->data.f) && g_sLodAct->data.f >= 1.0f && g_sLodAct->data.f <= 50.0f)
            g_baseLodAct = g_sLodAct->data.f;
        if (g_sGrassFade && std::isfinite(g_sGrassFade->data.f) && g_sGrassFade->data.f >= 0.0f && g_sGrassFade->data.f <= 32768.0f)
            g_baseGrassFade = g_sGrassFade->data.f;
        if (g_sLightFade && std::isfinite(g_sLightFade->data.f) && g_sLightFade->data.f >= 100.0f && g_sLightFade->data.f <= 32768.0f)
            g_baseLightFade = g_sLightFade->data.f;
        if (g_sSpecFade && std::isfinite(g_sSpecFade->data.f) && g_sSpecFade->data.f >= 100.0f && g_sSpecFade->data.f <= 32768.0f)
            g_baseSpecFade = g_sSpecFade->data.f;
        if (g_sShadowLod && std::isfinite(g_sShadowLod->data.f) && g_sShadowLod->data.f >= 100.0f && g_sShadowLod->data.f <= 32768.0f)
            g_baseShadowLod = g_sShadowLod->data.f;
        if (g_sMeshLod1 && std::isfinite(g_sMeshLod1->data.f) && g_sMeshLod1->data.f >= 100.0f && g_sMeshLod1->data.f <= 32768.0f)
            g_baseMeshLod1 = g_sMeshLod1->data.f;
        if (g_sMeshLod2 && std::isfinite(g_sMeshLod2->data.f) && g_sMeshLod2->data.f >= 100.0f && g_sMeshLod2->data.f <= 32768.0f)
            g_baseMeshLod2 = g_sMeshLod2->data.f;

        g_lastDist = g_baseDist;
        g_lastIntDist = g_baseIntDist;
        g_lastBlur = g_baseBlur;
        g_lastGrass = g_baseGrass;
        g_lastSunUpd = g_baseSunUpd;
        g_lastLodObj = g_baseLodObj;
        g_lastLodItem = g_baseLodItem;
        g_lastLodAct = g_baseLodAct;
        g_lastGrassFade = g_baseGrassFade;
        g_lastLightFade = g_baseLightFade;
        g_lastSpecFade = g_baseSpecFade;
        g_lastShadowLod = g_baseShadowLod;
        g_lastMeshLod1 = g_baseMeshLod1;
        g_lastMeshLod2 = g_baseMeshLod2;

        g_capturedBaseline = true;
        Line("[FastShadows] Baseline (dist=%.0f blur=%d grass=%d sun=%.2f obj=%.1f item=%.1f act=%.1f grassF=%.0f lightF=%.0f specF=%.0f shLod=%.0f mesh=%.0f/%.0f)",
             g_baseDist, static_cast<int>(g_baseBlur), static_cast<int>(g_baseGrass), g_baseSunUpd,
             g_baseLodObj, g_baseLodItem, g_baseLodAct, g_baseGrassFade,
             g_sLightFade ? g_baseLightFade : -1.0f,
             g_sSpecFade ? g_baseSpecFade : -1.0f,
             g_sShadowLod ? g_baseShadowLod : -1.0f,
             g_sMeshLod1 ? g_baseMeshLod1 : -1.0f,
             g_sMeshLod2 ? g_baseMeshLod2 : -1.0f);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void ApplyTierValues(int tier, const char* reason) {
    float targetDist = g_baseDist;
    float targetIntDist = g_baseIntDist;
    int32_t targetBlur = g_baseBlur;
    uint8_t targetGrass = g_baseGrass;
    float targetSunUpd = g_baseSunUpd;
    float targetLodObj = g_baseLodObj;
    float targetLodItem = g_baseLodItem;
    float targetLodAct = g_baseLodAct;
    float targetGrassFade = g_baseGrassFade;
    float targetLightFade = g_baseLightFade;
    float targetSpecFade = g_baseSpecFade;
    float targetShadowLod = g_baseShadowLod;
    float targetMeshLod1 = g_baseMeshLod1;
    float targetMeshLod2 = g_baseMeshLod2;

    if (tier == 1) {
        // MED: moderate sprint / light crowd / minor FPS dip
        targetDist      = ScaleFloor(g_baseDist, 0.70f, 1100.0f);
        targetIntDist   = ScaleFloor(g_baseIntDist, 0.72f, 1100.0f);
        if (targetBlur > 2) targetBlur = 2;
        if (targetSunUpd < 1.50f) targetSunUpd = 1.50f;
        targetLodObj    = ScaleFloor(g_baseLodObj, 0.85f, 3.0f);
        targetLodAct    = ScaleFloor(g_baseLodAct, 0.82f, 3.0f);
        targetGrassFade = ScaleFloor(g_baseGrassFade, 0.75f, 1200.0f);
        targetLightFade = ScaleFloor(g_baseLightFade, 0.75f, 800.0f);
        targetSpecFade  = ScaleFloor(g_baseSpecFade, 0.70f, 400.0f);
        targetShadowLod = ScaleFloor(g_baseShadowLod, 0.75f, 500.0f);
        targetMeshLod1  = ScaleFloor(g_baseMeshLod1, 0.80f, 1500.0f);
        targetMeshLod2  = ScaleFloor(g_baseMeshLod2, 0.80f, 1000.0f);
    } else if (tier == 2) {
        // HIGH: fast running / heavy combat
        targetDist      = ScaleFloor(g_baseDist, 0.45f, 700.0f);
        targetIntDist   = ScaleFloor(g_baseIntDist, 0.50f, 750.0f);
        if (targetBlur > 1) targetBlur = 1;
        targetGrass     = 0;
        if (targetSunUpd < 3.00f) targetSunUpd = 3.00f;
        targetLodObj    = ScaleFloor(g_baseLodObj, 0.65f, 2.5f);
        targetLodItem   = ScaleFloor(g_baseLodItem, 0.70f, 2.0f);
        targetLodAct    = ScaleFloor(g_baseLodAct, 0.60f, 2.5f);
        targetGrassFade = ScaleFloor(g_baseGrassFade, 0.45f, 800.0f);
        targetLightFade = ScaleFloor(g_baseLightFade, 0.45f, 500.0f);
        targetSpecFade  = ScaleFloor(g_baseSpecFade, 0.40f, 300.0f);
        targetShadowLod = ScaleFloor(g_baseShadowLod, 0.45f, 350.0f);
        targetMeshLod1  = ScaleFloor(g_baseMeshLod1, 0.55f, 1000.0f);
        targetMeshLod2  = ScaleFloor(g_baseMeshLod2, 0.55f, 700.0f);
    } else if (tier >= 3) {
        // EXTREME: very high speed burst / massive combat / severe FPS drop
        targetDist      = ScaleFloor(g_baseDist, 0.25f, 350.0f);
        targetIntDist   = ScaleFloor(g_baseIntDist, 0.30f, 400.0f);
        targetBlur      = 0;
        targetGrass     = 0;
        if (targetSunUpd < 5.00f) targetSunUpd = 5.00f;
        targetLodObj    = ScaleFloor(g_baseLodObj, 0.50f, 2.0f);
        targetLodItem   = ScaleFloor(g_baseLodItem, 0.50f, 1.5f);
        targetLodAct    = ScaleFloor(g_baseLodAct, 0.45f, 2.0f);
        targetGrassFade = 0.0f;  // cut grass completely during extreme speed/combat bursts
        targetLightFade = ScaleFloor(g_baseLightFade, 0.25f, 300.0f);
        targetSpecFade  = ScaleFloor(g_baseSpecFade, 0.20f, 250.0f);
        targetShadowLod = ScaleFloor(g_baseShadowLod, 0.25f, 300.0f);
        targetMeshLod1  = ScaleFloor(g_baseMeshLod1, 0.35f, 700.0f);
        targetMeshLod2  = ScaleFloor(g_baseMeshLod2, 0.35f, 500.0f);
    }

    __try {
        ApplyFloatSetting(g_sDist, g_ownDist, g_lastDist, targetDist, 1.0f, "fShadowDistance");
        ApplyFloatSetting(g_sIntDist, g_ownIntDist, g_lastIntDist, targetIntDist, 1.0f, "fInteriorShadowDistance");
        if (g_sBlur && g_ownBlur) {
            if (g_appliedTier >= 0 && g_sBlur->data.i != g_lastBlur) {
                g_ownBlur = false;
                Line("[FastShadows] iBlurDeferredShadowMask changed externally -> relinquishing");
            } else {
                g_sBlur->data.i = targetBlur;
                g_lastBlur = targetBlur;
            }
        }
        if (g_sGrass && g_ownGrass) {
            if (g_appliedTier >= 0 && (g_sGrass->data.b ? 1 : 0) != g_lastGrass) {
                g_ownGrass = false;
                Line("[FastShadows] bShadowsOnGrass changed externally -> relinquishing");
            } else {
                g_sGrass->data.b = targetGrass;
                g_lastGrass = targetGrass;
            }
        }
        ApplyFloatSetting(g_sSunUpd, g_ownSunUpd, g_lastSunUpd, targetSunUpd, 0.01f, "fSunShadowUpdateTime");
        ApplyFloatSetting(g_sLodObj, g_ownLodObj, g_lastLodObj, targetLodObj, 0.05f, "fLODFadeOutMultObjects");
        ApplyFloatSetting(g_sLodItem, g_ownLodItem, g_lastLodItem, targetLodItem, 0.05f, "fLODFadeOutMultItems");
        ApplyFloatSetting(g_sLodAct, g_ownLodAct, g_lastLodAct, targetLodAct, 0.05f, "fLODFadeOutMultActors");
        ApplyFloatSetting(g_sGrassFade, g_ownGrassFade, g_lastGrassFade, targetGrassFade, 10.0f, "fGrassStartFadeDistance");
        ApplyFloatSetting(g_sLightFade, g_ownLightFade, g_lastLightFade, targetLightFade, 10.0f, "fLightLODStartFade");
        ApplyFloatSetting(g_sSpecFade, g_ownSpecFade, g_lastSpecFade, targetSpecFade, 10.0f, "fSpecularityLODStartFade");
        ApplyFloatSetting(g_sShadowLod, g_ownShadowLod, g_lastShadowLod, targetShadowLod, 10.0f, "fShadowLODStartFade");
        ApplyFloatSetting(g_sMeshLod1, g_ownMeshLod1, g_lastMeshLod1, targetMeshLod1, 10.0f, "fMeshLODLevel1FadeDist");
        ApplyFloatSetting(g_sMeshLod2, g_ownMeshLod2, g_lastMeshLod2, targetMeshLod2, 10.0f, "fMeshLODLevel2FadeDist");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }

    g_fsTier = tier;
    g_fsCurDist = targetDist;
    g_fsCurBlur = static_cast<int>(targetBlur);
    g_fsCurGrass = static_cast<int>(targetGrass);
    g_fsCurSunUpd = targetSunUpd;
    g_appliedTier = tier;

    const char* name = (tier >= 3) ? "EXTREME" : (tier == 2 ? "HIGH" : (tier == 1 ? "MED" : "NORMAL"));
    Line("[FastShadows] Tier -> %s (%s | spd=%.0f combat=%ld fps=%.1f | dist=%.0f blur=%d grassF=%.0f lightF=%.0f obj=%.1f act=%.1f)",
         name, reason ? reason : "auto", g_crowdPlayerSpeed, g_crowdCombatActors, g_emaFps,
         targetDist, g_fsCurBlur, targetGrassFade, targetLightFade, targetLodObj, targetLodAct);
}

}  // namespace

void InstallFastShadows() {
    g_fastShadowsOn = Ini("FastShadows", 1) != 0;
    g_sDist      = VerifySetting(kRvaShadowDist, "fShadowDistance:Display");
    g_sIntDist   = VerifySetting(kRvaInteriorDist, "fInteriorShadowDistance:Display");
    g_sBlur      = VerifySetting(kRvaShadowBlur, "iBlurDeferredShadowMask:Display");
    g_sGrass     = VerifySetting(kRvaShadowsOnGrass, "bShadowsOnGrass:Display");
    g_sSunUpd    = VerifySetting(kRvaSunUpdateTime, "fSunShadowUpdateTime:Display");
    g_sLodObj    = VerifySetting(kRvaLodObjects, "fLODFadeOutMultObjects:LOD");
    g_sLodItem   = VerifySetting(kRvaLodItems, "fLODFadeOutMultItems:LOD");
    g_sLodAct    = VerifySetting(kRvaLodActors, "fLODFadeOutMultActors:LOD");
    g_sGrassFade = VerifySetting(kRvaGrassFade, "fGrassStartFadeDistance:Grass");

    Line("[FastShadows] Ready (on=%d dist=%d intDist=%d blur=%d grass=%d sunUpd=%d objLod=%d itemLod=%d actLod=%d grassFade=%d)",
         g_fastShadowsOn ? 1 : 0,
         g_sDist ? 1 : 0,
         g_sIntDist ? 1 : 0,
         g_sBlur ? 1 : 0,
         g_sGrass ? 1 : 0,
         g_sSunUpd ? 1 : 0,
         g_sLodObj ? 1 : 0,
         g_sLodItem ? 1 : 0,
         g_sLodAct ? 1 : 0,
         g_sGrassFade ? 1 : 0);
}

void UpdateFastShadows(int crowdTier, float fps) {
    const DWORD nowMs = GetTickCount();
    if (IsGameLikelyPaused(nowMs)) return;
    if (g_lastUpdateMs != 0 && (nowMs - g_lastUpdateMs) < 200u) return;
    g_lastUpdateMs = nowMs;

    if (!g_sDist && !g_sBlur && !g_sGrass && !g_sSunUpd) return;
    CaptureBaselineIfReady();

    // Poll physical RAM load at most every 2s.
    if (g_lastMemPollMs == 0 || (nowMs - g_lastMemPollMs) >= 2000u) {
        g_lastMemPollMs = nowMs;
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        if (GlobalMemoryStatusEx(&ms)) {
            g_lastMemLoadPct = ms.dwMemoryLoad;
        }
    }

    if (!g_fastShadowsOn) {
        if (g_appliedTier != 0) ApplyTierValues(0, "disabled");
        return;
    }

    // Smooth live FPS with EMA (alpha=0.25) so single-frame spikes never thrash tiers.
    if (fps > 1.0f && fps < 240.0f) {
        g_emaFps = (g_emaFps <= 0.1f) ? fps : (g_emaFps * 0.75f + fps * 0.25f);
    }
    const float sFps = (g_emaFps > 0.1f) ? g_emaFps : fps;
    const float pSpeed = g_crowdPlayerSpeed;
    const LONG combatA = g_crowdCombatActors;

    // 1. Decide desired tier from real speed, heavy combat, crowd density, FPS, and RAM pressure.
    int desired = crowdTier;
    const char* reason = "crowd";

    // FPS-based floor with hysteresis
    if (sFps > 1.0f && sFps < 16.0f && desired < 3) {
        desired = 3; reason = "fps-crit";
    } else if (sFps > 1.0f && sFps < 20.0f && desired < 2) {
        desired = 2; reason = "fps-low";
    } else if (g_appliedTier >= 2 && sFps < 28.0f && desired < 1) {
        desired = 1; reason = "fps-hold";
    } else if (sFps > 1.0f && sFps < 26.0f && desired < 1) {
        desired = 1; reason = "fps-dip";
    }

    // Heavy combat escalation
    if ((combatA >= 7 || (combatA >= 4 && sFps > 1.0f && sFps < 22.0f)) && desired < 3) {
        desired = 3; reason = "heavy-combat";
    } else if (combatA >= 4 && desired < 2) {
        desired = 2; reason = "combat";
    }

    // Real character speed escalation (units/sec: walk~110, run~370, sprint~500+, boosted>700)
    if (pSpeed >= 700.0f && desired < 3) {
        desired = 3; reason = "speed-extreme";
    } else if (pSpeed >= 480.0f && desired < 2) {
        desired = 2; reason = "speed-high";
    } else if (pSpeed >= 300.0f && desired < 1) {
        desired = 1; reason = "speed-med";
    }

    // Memory pressure floor
    if (g_lastMemLoadPct >= 90u && sFps > 1.0f && sFps < 30.0f && desired < 1) {
        desired = 1; reason = "ram-pressure";
    }

    // Fast escalation (1000ms cooldown) vs gentle recovery (6000ms cooldown per step).
    if (desired > g_appliedTier) {
        const bool escalateReady = (g_appliedTier < 0) || (g_lastAnySwitchMs == 0) ||
                                   ((nowMs - g_lastAnySwitchMs) >= 1000u) ||
                                   (desired >= 3 && g_appliedTier < 2);
        if (escalateReady) {
            g_pendingTier = desired;
            g_lastTierChangeMs = nowMs;
            g_lastAnySwitchMs = nowMs;
            ApplyTierValues(desired, reason);
        }
    } else if (desired < g_appliedTier) {
        const int stepTarget = g_appliedTier - 1;
        if (g_pendingTier != stepTarget) {
            g_pendingTier = stepTarget;
            g_lastTierChangeMs = nowMs;
        } else if ((nowMs - g_lastTierChangeMs) >= 6000u) {
            g_lastTierChangeMs = nowMs;
            g_lastAnySwitchMs = nowMs;
            ApplyTierValues(stepTarget, "recover");
        }
    } else {
        g_pendingTier = desired;
    }
}

}  // namespace ws
