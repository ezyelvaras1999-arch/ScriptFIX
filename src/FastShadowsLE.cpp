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

TesvSetting* g_sDist = nullptr;
TesvSetting* g_sIntDist = nullptr;
TesvSetting* g_sBlur = nullptr;
TesvSetting* g_sGrass = nullptr;
TesvSetting* g_sSunUpd = nullptr;

bool g_capturedBaseline = false;
float g_baseDist = 2500.0f;
float g_baseIntDist = 3000.0f;
int32_t g_baseBlur = 5;
uint8_t g_baseGrass = 1;
float g_baseSunUpd = 1.0f;

int g_appliedTier = -1;
int g_pendingTier = 0;
DWORD g_lastTierChangeMs = 0;
DWORD g_lastAnySwitchMs = 0;
DWORD g_lastUpdateMs = 0;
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
        g_capturedBaseline = true;
        Line("[FastShadows] Baseline captured (dist=%.0f intDist=%.0f blur=%d grass=%d sunUpd=%.2f)",
             g_baseDist, g_baseIntDist, static_cast<int>(g_baseBlur), static_cast<int>(g_baseGrass), g_baseSunUpd);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void ApplyTierValues(int tier) {
    float targetDist = g_baseDist;
    float targetIntDist = g_baseIntDist;
    int32_t targetBlur = g_baseBlur;
    uint8_t targetGrass = g_baseGrass;
    float targetSunUpd = g_baseSunUpd;

    if (tier == 1) {
        // MED: trim shadow distance, soften blur cost, calm sun shadow updates.
        const float scaled = g_baseDist * 0.72f;
        targetDist = (scaled < 1200.0f) ? ((g_baseDist < 1200.0f) ? g_baseDist : 1200.0f) : scaled;
        const float intScaled = g_baseIntDist * 0.75f;
        targetIntDist = (intScaled < 1200.0f) ? ((g_baseIntDist < 1200.0f) ? g_baseIntDist : 1200.0f) : intScaled;
        if (targetBlur > 2) targetBlur = 2;
        if (targetSunUpd < 1.50f) targetSunUpd = 1.50f;
    } else if (tier >= 2) {
        // MASS / low FPS: stronger trim while preserving nearby shadows clearly.
        const float scaled = g_baseDist * 0.50f;
        targetDist = (scaled < 900.0f) ? ((g_baseDist < 900.0f) ? g_baseDist : 900.0f) : scaled;
        const float intScaled = g_baseIntDist * 0.55f;
        targetIntDist = (intScaled < 900.0f) ? ((g_baseIntDist < 900.0f) ? g_baseIntDist : 900.0f) : intScaled;
        if (targetBlur > 1) targetBlur = 1;
        targetGrass = 0;
        if (targetSunUpd < 2.50f) targetSunUpd = 2.50f;
    }

    __try {
        if (g_sDist)    g_sDist->data.f = targetDist;
        if (g_sIntDist) g_sIntDist->data.f = targetIntDist;
        if (g_sBlur)    g_sBlur->data.i = targetBlur;
        if (g_sGrass)   g_sGrass->data.b = targetGrass;
        if (g_sSunUpd)  g_sSunUpd->data.f = targetSunUpd;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }

    g_fsTier = tier;
    g_fsCurDist = targetDist;
    g_fsCurBlur = static_cast<int>(targetBlur);
    g_fsCurGrass = static_cast<int>(targetGrass);
    g_fsCurSunUpd = targetSunUpd;
    g_appliedTier = tier;

    const char* name = (tier >= 2) ? "MASS" : (tier == 1 ? "MED" : "NORMAL");
    Line("[FastShadows] Tier -> %s (dist=%.0f intDist=%.0f blur=%d grass=%d sunUpd=%.2f)",
         name, targetDist, targetIntDist, g_fsCurBlur, g_fsCurGrass, targetSunUpd);
}

}  // namespace

void InstallFastShadows() {
    g_fastShadowsOn = Ini("FastShadows", 1) != 0;
    g_sDist    = VerifySetting(kRvaShadowDist, "fShadowDistance:Display");
    g_sIntDist = VerifySetting(kRvaInteriorDist, "fInteriorShadowDistance:Display");
    g_sBlur    = VerifySetting(kRvaShadowBlur, "iBlurDeferredShadowMask:Display");
    g_sGrass   = VerifySetting(kRvaShadowsOnGrass, "bShadowsOnGrass:Display");
    g_sSunUpd  = VerifySetting(kRvaSunUpdateTime, "fSunShadowUpdateTime:Display");

    Line("[FastShadows] Ready (on=%d dist=%d intDist=%d blur=%d grass=%d sunUpd=%d)",
         g_fastShadowsOn ? 1 : 0,
         g_sDist ? 1 : 0,
         g_sIntDist ? 1 : 0,
         g_sBlur ? 1 : 0,
         g_sGrass ? 1 : 0,
         g_sSunUpd ? 1 : 0);
}

void UpdateFastShadows(int crowdTier, float fps) {
    const DWORD nowMs = GetTickCount();
    if (g_lastUpdateMs != 0 && (nowMs - g_lastUpdateMs) < 250u) return;
    g_lastUpdateMs = nowMs;

    if (!g_sDist && !g_sBlur && !g_sGrass && !g_sSunUpd) return;
    CaptureBaselineIfReady();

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
        // Hysteresis: wait 6.0s sustained headroom + 12.0s global cooldown before restoring upward.
        if (g_pendingTier != desired) {
            g_pendingTier = desired;
            g_lastTierChangeMs = nowMs;
        } else if (globalCooldownDone && (nowMs - g_lastTierChangeMs) >= 6000u) {
            g_lastTierChangeMs = nowMs;
            g_lastAnySwitchMs = nowMs;
            ApplyTierValues(desired);
        }
    } else {
        g_pendingTier = desired;
    }
}

}  // namespace ws
