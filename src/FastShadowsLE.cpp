// FastShadowsLE.cpp — Adaptive shadow scaling & sun-shadow cadence for Skyrim LE (1.9.32.0, D3D9).
// Inspired by Faster Shadows (CascadeCadence hysteresis model): scales verified TESV.exe shadow
// settings dynamically with CrowdEngine tier + live FPS, restoring user defaults smoothly on recovery.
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

// Verified TESV.exe 1.9.32.0 .data Setting RVAs (all verified against exact :Display name pointers).
constexpr uintptr_t kRvaShadowDist       = 0x00ED06F8;  // fShadowDistance:Display
constexpr uintptr_t kRvaInteriorDist     = 0x00ED0704;  // fInteriorShadowDistance:Display
constexpr uintptr_t kRvaShadowBlur       = 0x00ED06E8;  // iBlurDeferredShadowMask:Display
constexpr uintptr_t kRvaShadowsOnGrass   = 0x00ECF90C;  // bShadowsOnGrass:Display
constexpr uintptr_t kRvaSunUpdateTime    = 0x00ED071C;  // fSunShadowUpdateTime:Display
// Verified directly in TESV.exe 1.9.32.0 (vtbl=0x0107AD08):
constexpr uintptr_t kRvaLodObjects       = 0x00E3E51C;  // fLODFadeOutMultObjects:LOD
constexpr uintptr_t kRvaLodItems         = 0x00E3E510;  // fLODFadeOutMultItems:LOD
constexpr uintptr_t kRvaLodActors        = 0x00E3E504;  // fLODFadeOutMultActors:LOD
constexpr uintptr_t kRvaGrassFade        = 0x00E403C4;  // fGrassStartFadeDistance:Grass

TesvSetting* g_sDist = nullptr;
TesvSetting* g_sIntDist = nullptr;
TesvSetting* g_sBlur = nullptr;
TesvSetting* g_sGrass = nullptr;
TesvSetting* g_sSunUpd = nullptr;
TesvSetting* g_sLodObj = nullptr;
TesvSetting* g_sLodItem = nullptr;
TesvSetting* g_sLodAct = nullptr;
TesvSetting* g_sGrassFade = nullptr;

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

bool g_ownDist = true;
bool g_ownIntDist = true;
bool g_ownBlur = true;
bool g_ownGrass = true;
bool g_ownSunUpd = true;
bool g_ownLodObj = true;
bool g_ownLodItem = true;
bool g_ownLodAct = true;
bool g_ownGrassFade = true;
float g_lastDist = 0.0f;
float g_lastIntDist = 0.0f;
int32_t g_lastBlur = 0;
uint8_t g_lastGrass = 1;
float g_lastSunUpd = 1.0f;
float g_lastLodObj = 5.0f;
float g_lastLodItem = 3.0f;
float g_lastLodAct = 6.0f;
float g_lastGrassFade = 0.0f;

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

void CaptureBaselineIfReady() {
    if (g_capturedBaseline) return;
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
        g_lastDist = g_baseDist;
        g_lastIntDist = g_baseIntDist;
        g_lastBlur = g_baseBlur;
        g_lastGrass = g_baseGrass;
        g_lastSunUpd = g_baseSunUpd;
        g_lastLodObj = g_baseLodObj;
        g_lastLodItem = g_baseLodItem;
        g_lastLodAct = g_baseLodAct;
        g_lastGrassFade = g_baseGrassFade;
        g_capturedBaseline = true;
        Line("[FastShadows] Baseline captured (dist=%.0f intDist=%.0f blur=%d grass=%d sunUpd=%.2f objLod=%.2f itemLod=%.2f actLod=%.2f grassFade=%.0f)",
             g_baseDist, g_baseIntDist, static_cast<int>(g_baseBlur), static_cast<int>(g_baseGrass),
             g_baseSunUpd, g_baseLodObj, g_baseLodItem, g_baseLodAct, g_baseGrassFade);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void ApplyTierValues(int tier) {
    float targetDist = g_baseDist;
    float targetIntDist = g_baseIntDist;
    int32_t targetBlur = g_baseBlur;
    uint8_t targetGrass = g_baseGrass;
    float targetSunUpd = g_baseSunUpd;
    float targetLodObj = g_baseLodObj;
    float targetLodItem = g_baseLodItem;
    float targetLodAct = g_baseLodAct;
    float targetGrassFade = g_baseGrassFade;

    if (tier == 1) {
        // MED: trim shadow distance, soften blur cost, calm sun shadow updates, APG mild LOD fade.
        const float scaled = g_baseDist * 0.72f;
        targetDist = (scaled < 1200.0f) ? ((g_baseDist < 1200.0f) ? g_baseDist : 1200.0f) : scaled;
        const float intScaled = g_baseIntDist * 0.75f;
        targetIntDist = (intScaled < 1200.0f) ? ((g_baseIntDist < 1200.0f) ? g_baseIntDist : 1200.0f) : intScaled;
        if (targetBlur > 2) targetBlur = 2;
        if (targetSunUpd < 1.50f) targetSunUpd = 1.50f;
        if (g_baseLodObj > 3.0f) {
            const float oScaled = g_baseLodObj * 0.90f;
            targetLodObj = (oScaled < 3.0f) ? 3.0f : oScaled;
        }
        if (g_baseLodAct > 3.0f) {
            const float aScaled = g_baseLodAct * 0.85f;
            targetLodAct = (aScaled < 3.0f) ? 3.0f : aScaled;
        }
        if (g_baseGrassFade > 1500.0f) {
            const float gScaled = g_baseGrassFade * 0.80f;
            targetGrassFade = (gScaled < 1500.0f) ? 1500.0f : gScaled;
        }
    } else if (tier >= 2) {
        // MASS / sprint / gallop: stronger trim while preserving nearby shadows and combat clarity.
        const float scaled = g_baseDist * 0.50f;
        targetDist = (scaled < 900.0f) ? ((g_baseDist < 900.0f) ? g_baseDist : 900.0f) : scaled;
        const float intScaled = g_baseIntDist * 0.55f;
        targetIntDist = (intScaled < 900.0f) ? ((g_baseIntDist < 900.0f) ? g_baseIntDist : 900.0f) : intScaled;
        if (targetBlur > 1) targetBlur = 1;
        targetGrass = 0;
        if (targetSunUpd < 2.50f) targetSunUpd = 2.50f;
        if (g_baseLodObj > 3.0f) {
            const float oScaled = g_baseLodObj * 0.78f;
            targetLodObj = (oScaled < 3.0f) ? 3.0f : oScaled;
        }
        if (g_baseLodItem > 2.0f) {
            const float iScaled = g_baseLodItem * 0.85f;
            targetLodItem = (iScaled < 2.0f) ? 2.0f : iScaled;
        }
        if (g_baseLodAct > 3.0f) {
            const float aScaled = g_baseLodAct * 0.70f;
            targetLodAct = (aScaled < 3.0f) ? 3.0f : aScaled;
        }
        if (g_baseGrassFade > 1500.0f) {
            const float gScaled = g_baseGrassFade * 0.55f;
            targetGrassFade = (gScaled < 1500.0f) ? 1500.0f : gScaled;
        }
    }

    // APG-style ownership check: if another mod changed a setting live, relinquish it for this session.
    __try {
        if (g_sDist && g_ownDist) {
            if (g_appliedTier >= 0 && std::fabs(g_sDist->data.f - g_lastDist) > 1.0f) {
                g_ownDist = false;
                Line("[FastShadows] fShadowDistance changed externally -> relinquishing");
            } else {
                g_sDist->data.f = targetDist;
                g_lastDist = targetDist;
            }
        }
        if (g_sIntDist && g_ownIntDist) {
            if (g_appliedTier >= 0 && std::fabs(g_sIntDist->data.f - g_lastIntDist) > 1.0f) {
                g_ownIntDist = false;
                Line("[FastShadows] fInteriorShadowDistance changed externally -> relinquishing");
            } else {
                g_sIntDist->data.f = targetIntDist;
                g_lastIntDist = targetIntDist;
            }
        }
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
        if (g_sSunUpd && g_ownSunUpd) {
            if (g_appliedTier >= 0 && std::fabs(g_sSunUpd->data.f - g_lastSunUpd) > 0.01f) {
                g_ownSunUpd = false;
                Line("[FastShadows] fSunShadowUpdateTime changed externally -> relinquishing");
            } else {
                g_sSunUpd->data.f = targetSunUpd;
                g_lastSunUpd = targetSunUpd;
            }
        }
        if (g_sLodObj && g_ownLodObj) {
            if (g_appliedTier >= 0 && std::fabs(g_sLodObj->data.f - g_lastLodObj) > 0.05f) {
                g_ownLodObj = false;
                Line("[FastShadows] fLODFadeOutMultObjects changed externally -> relinquishing");
            } else {
                g_sLodObj->data.f = targetLodObj;
                g_lastLodObj = targetLodObj;
            }
        }
        if (g_sLodItem && g_ownLodItem) {
            if (g_appliedTier >= 0 && std::fabs(g_sLodItem->data.f - g_lastLodItem) > 0.05f) {
                g_ownLodItem = false;
                Line("[FastShadows] fLODFadeOutMultItems changed externally -> relinquishing");
            } else {
                g_sLodItem->data.f = targetLodItem;
                g_lastLodItem = targetLodItem;
            }
        }
        if (g_sLodAct && g_ownLodAct) {
            if (g_appliedTier >= 0 && std::fabs(g_sLodAct->data.f - g_lastLodAct) > 0.05f) {
                g_ownLodAct = false;
                Line("[FastShadows] fLODFadeOutMultActors changed externally -> relinquishing");
            } else {
                g_sLodAct->data.f = targetLodAct;
                g_lastLodAct = targetLodAct;
            }
        }
        if (g_sGrassFade && g_ownGrassFade) {
            if (g_appliedTier >= 0 && std::fabs(g_sGrassFade->data.f - g_lastGrassFade) > 10.0f) {
                g_ownGrassFade = false;
                Line("[FastShadows] fGrassStartFadeDistance changed externally -> relinquishing");
            } else {
                g_sGrassFade->data.f = targetGrassFade;
                g_lastGrassFade = targetGrassFade;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }

    g_fsTier = tier;
    g_fsCurDist = targetDist;
    g_fsCurBlur = static_cast<int>(targetBlur);
    g_fsCurGrass = static_cast<int>(targetGrass);
    g_fsCurSunUpd = targetSunUpd;
    g_appliedTier = tier;

    const char* name = (tier >= 2) ? "MASS" : (tier == 1 ? "MED" : "NORMAL");
    Line("[FastShadows] Tier -> %s (dist=%.0f intDist=%.0f blur=%d grass=%d sunUpd=%.2f objLod=%.2f itemLod=%.2f actLod=%.2f grassFade=%.0f)",
         name, targetDist, targetIntDist, g_fsCurBlur, g_fsCurGrass, targetSunUpd, targetLodObj, targetLodItem, targetLodAct, targetGrassFade);
}

}  // namespace

void InstallFastShadows() {
    g_fastShadowsOn = Ini("FastShadows", 1) != 0;
    g_sDist    = VerifySetting(kRvaShadowDist, "fShadowDistance:Display");
    g_sIntDist = VerifySetting(kRvaInteriorDist, "fInteriorShadowDistance:Display");
    g_sBlur    = VerifySetting(kRvaShadowBlur, "iBlurDeferredShadowMask:Display");
    g_sGrass   = VerifySetting(kRvaShadowsOnGrass, "bShadowsOnGrass:Display");
    g_sSunUpd  = VerifySetting(kRvaSunUpdateTime, "fSunShadowUpdateTime:Display");
    g_sLodObj  = VerifySetting(kRvaLodObjects, "fLODFadeOutMultObjects:LOD");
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
    if (g_lastUpdateMs != 0 && (nowMs - g_lastUpdateMs) < 250u) return;
    g_lastUpdateMs = nowMs;

    if (!g_sDist && !g_sBlur && !g_sGrass && !g_sSunUpd) return;
    CaptureBaselineIfReady();

    // Poll physical RAM load at most every 2s (APG-inspired early memory pressure signal for LE D3D9).
    if (g_lastMemPollMs == 0 || (nowMs - g_lastMemPollMs) >= 2000u) {
        g_lastMemPollMs = nowMs;
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        if (GlobalMemoryStatusEx(&ms)) {
            g_lastMemLoadPct = ms.dwMemoryLoad;
        }
    }

    if (!g_fastShadowsOn) {
        if (g_appliedTier != 0) ApplyTierValues(0);
        return;
    }

    // Smooth live FPS with EMA (alpha=0.20) so single-frame spikes never thrash shadow tiers.
    if (fps > 1.0f && fps < 240.0f) {
        g_emaFps = (g_emaFps <= 0.1f) ? fps : (g_emaFps * 0.80f + fps * 0.20f);
    }
    const float sFps = (g_emaFps > 0.1f) ? g_emaFps : fps;

    // Decide desired tier from CrowdEngine tier + smoothed FPS with wide hysteresis deadband.
    int desired = crowdTier;
    if (g_appliedTier >= 2) {
        if (sFps > 1.0f && sFps < 25.0f && desired < 2) desired = 2;
        else if (sFps >= 25.0f && sFps < 32.0f && desired < 1) desired = 1;
    } else if (g_appliedTier == 1) {
        if (sFps > 1.0f && sFps < 20.0f && desired < 2) desired = 2;
        else if (sFps >= 20.0f && sFps < 32.0f && desired < 1) desired = 1;
    } else {
        if (sFps > 1.0f && sFps < 20.0f && desired < 2) desired = 2;
        else if (sFps >= 20.0f && sFps < 26.0f && desired < 1) desired = 1;
    }

    // Memory pressure floor (mirrors APG's VRAM pressure + slow frame rule using system RAM load on LE).
    if (g_lastMemLoadPct >= 90u && sFps > 1.0f && sFps < 30.0f && desired < 1) {
        desired = 1;
    }

    // Velocity-Aware Throttling: temporarily tighten shadow/LOD tier when sprinting or galloping to smooth cell borders.
    const float pSpeed = g_crowdPlayerSpeed;
    if (pSpeed >= 520.0f && desired < 2) {
        desired = 2;
    } else if (pSpeed >= 340.0f && desired < 1) {
        desired = 1;
    }

    const bool globalCooldownDone = (g_appliedTier < 0) || (g_lastAnySwitchMs == 0) || ((nowMs - g_lastAnySwitchMs) >= 12000u);
    if (desired > g_appliedTier) {
        // Escalate immediately from initial state or severe drop; otherwise honor global cooldown.
        if (globalCooldownDone || (g_appliedTier == 0 && desired >= 2)) {
            g_pendingTier = desired;
            g_lastTierChangeMs = nowMs;
            g_lastAnySwitchMs = nowMs;
            ApplyTierValues(desired);
        }
    } else if (desired < g_appliedTier) {
        // APG-style smooth recovery: step up only one tier at a time after sustained headroom.
        const int stepTarget = g_appliedTier - 1;
        if (g_pendingTier != stepTarget) {
            g_pendingTier = stepTarget;
            g_lastTierChangeMs = nowMs;
        } else if (globalCooldownDone && (nowMs - g_lastTierChangeMs) >= 10000u) {
            g_lastTierChangeMs = nowMs;
            g_lastAnySwitchMs = nowMs;
            ApplyTierValues(stepTarget);
        }
    } else {
        g_pendingTier = desired;
    }
}

}  // namespace ws
