// KhaosNordicPage.cpp — Native KHA-OS Nordic 6.1 settings page (KHAOS_QuerySettingsV1).
// Exposes all live Xarxes controls directly in KHA-OS 6.1's Nordic UI without ImGui/D3D9 deps.
#include "Common.h"
#include <cstdio>
#include "KhaosIntegrator.h"

using namespace KhaosUI;

namespace {

enum SettingId : unsigned {
    // Tab 0: General (Papyrus Core + Crowd Engine)
    IdNoStackDumps = 1,
    IdRollover,
    IdAdaptiveBudget,
    IdMaxExtraBudgetMs,
    IdErrorSkipFormat,
    IdGCBugFix,
    IdArrayCreateCap,
    IdSafeIntDiv,
    IdLongStringFix,
    IdNoWaitPromotion,

    IdCrowdEngine,
    IdCrowdFaceLimit,
    IdCrowdFarPhysics,
    IdCrowdPhysicsPace,
    IdCrowdScriptGuard,
    IdCrowdAIBudget,
    IdAutoUnfreezeNpc,

    // Tab 1: FAST (3xFAST + FormList Cache)
    IdFastDecompress,
    IdFastTextures,
    IdFastTexturesMipSkip,
    IdFastTexturesMinEdge,
    IdHiZCulling,
    IdFormListCache,
    IdFastShadows,
    IdFastLoad,
    IdShaderLookupCache,
    IdSgsr,

    // Tab 2: HUD & Monitor
    IdHudEnabled,
    IdHudAlwaysVisible,
    IdHudCompact,
    IdHudTransparent,
    IdHudShowTopScripts,
    IdHudShowTopDlls,
    IdProfilerSortByMax,
    IdHudScale,
    IdLanguage,
    IdProfilerOn,
    IdDllProfilerOn,
    IdHangWatchdogOn,
    IdOpenProfiler,
    IdExportCsv,

    // Tab 3: Advanced (Actions)
    IdSaveIni
};

constexpr const char* kMipSkipChoices[]  = {"0 (Off)", "1 (75% less VRAM)", "2 (94% less VRAM)"};
constexpr const char* kMinEdgeChoices[]  = {"1024 px", "2048 px", "4096 px"};
constexpr const char* kLanguageChoices[] = {"English", "Portugues (BR)", "Espanol"};

float __cdecl ReadSetting(unsigned id) {
    switch (id) {
        case IdNoStackDumps:       return ws::g_noStackDumpsOn ? 1.0f : 0.0f;
        case IdRollover:           return ws::g_rolloverOn ? 1.0f : 0.0f;
        case IdAdaptiveBudget:     return ws::g_adaptiveBudget ? 1.0f : 0.0f;
        case IdMaxExtraBudgetMs:   return static_cast<float>(ws::g_maxExtraBudgetMs);
        case IdErrorSkipFormat:    return ws::g_errSkipOn ? 1.0f : 0.0f;
        case IdGCBugFix:           return ws::g_gcFixOn ? 1.0f : 0.0f;
        case IdArrayCreateCap:     return ws::g_arrayCapOn ? 1.0f : 0.0f;
        case IdSafeIntDiv:         return ws::g_safeIntDivOn ? 1.0f : 0.0f;
        case IdLongStringFix:      return ws::g_longStringFixOn ? 1.0f : 0.0f;
        case IdNoWaitPromotion:    return ws::g_noWaitOn ? 1.0f : 0.0f;

        case IdCrowdEngine:        return ws::g_crowdEngineOn ? 1.0f : 0.0f;
        case IdCrowdFaceLimit:     return ws::g_crowdFaceLimitOn ? 1.0f : 0.0f;
        case IdCrowdFarPhysics:    return ws::g_crowdFarPhysicsOn ? 1.0f : 0.0f;
        case IdCrowdPhysicsPace:   return ws::g_crowdPhysicsPaceOn ? 1.0f : 0.0f;
        case IdCrowdScriptGuard:   return ws::g_crowdScriptGuardOn ? 1.0f : 0.0f;
        case IdCrowdAIBudget:      return ws::g_crowdAIBudgetOn ? 1.0f : 0.0f;
        case IdAutoUnfreezeNpc:    return ws::g_autoUnfreezeNpc ? 1.0f : 0.0f;

        case IdFastDecompress:     return ws::g_fastDecompressOn ? 1.0f : 0.0f;
        case IdFastTextures:       return ws::g_fastTexturesOn ? 1.0f : 0.0f;
        case IdFastTexturesMipSkip:
            return static_cast<float>(ws::g_fastTexturesMipSkip < 0 ? 0 : (ws::g_fastTexturesMipSkip > 2 ? 2 : ws::g_fastTexturesMipSkip));
        case IdFastTexturesMinEdge:
            if (ws::g_fastTexturesMinEdge >= 4096) return 2.0f;
            if (ws::g_fastTexturesMinEdge >= 2048) return 1.0f;
            return 0.0f;
        case IdHiZCulling:         return ws::g_hiZOn ? 1.0f : 0.0f;
        case IdFormListCache:      return ws::g_flCacheOn ? 1.0f : 0.0f;
        case IdFastShadows:        return ws::g_fastShadowsOn ? 1.0f : 0.0f;
        case IdFastLoad:           return ws::g_fastLoadOn ? 1.0f : 0.0f;
        case IdShaderLookupCache:  return ws::g_shaderCacheOn ? 1.0f : 0.0f;
        case IdSgsr:               return ws::g_sgsrOn ? 1.0f : 0.0f;

        case IdHudEnabled:         return ws::g_hudEnabled ? 1.0f : 0.0f;
        case IdHudAlwaysVisible:   return ws::g_hudAlwaysVisible ? 1.0f : 0.0f;
        case IdHudCompact:         return ws::g_hudCompact ? 1.0f : 0.0f;
        case IdHudTransparent:     return ws::g_hudTransparent ? 1.0f : 0.0f;
        case IdHudShowTopScripts:  return ws::g_hudShowTopScripts ? 1.0f : 0.0f;
        case IdHudShowTopDlls:     return ws::g_hudShowTopDlls ? 1.0f : 0.0f;
        case IdProfilerSortByMax:  return ws::g_profilerSortByMax ? 1.0f : 0.0f;
        case IdProfilerOn:         return ws::g_profilerOn ? 1.0f : 0.0f;
        case IdDllProfilerOn:      return ws::g_dllProfilerOn ? 1.0f : 0.0f;
        case IdHangWatchdogOn:     return ws::g_hangWatchdogOn ? 1.0f : 0.0f;
        case IdHudScale:           return static_cast<float>(ws::g_hudScale);
        case IdLanguage: {
            const int lang = static_cast<int>(ws::g_language);
            return static_cast<float>(lang < 0 ? 0 : (lang > 2 ? 2 : lang));
        }
        default:                   return 0.0f;
    }
}

void WriteIniInt(const char* key, int val) {
    char ini[MAX_PATH] = {}, buf[32] = {};
    snprintf(ini, sizeof ini, "%sXarxes.ini", ws::g_dir);
    snprintf(buf, sizeof buf, "%d", val);
    WritePrivateProfileStringA("Xarxes", key, buf, ini);
}

void __cdecl WriteSetting(unsigned id, float value) {
    const bool on = value >= 0.5f;
    switch (id) {
        case IdNoStackDumps:       ws::g_noStackDumpsOn = on; break;
        case IdRollover:           ws::g_rolloverOn = on; break;
        case IdAdaptiveBudget:     ws::g_adaptiveBudget = on; break;
        case IdMaxExtraBudgetMs: {
            float v = value;
            if (v < 0.0f) v = 0.0f;
            if (v > 5.0f) v = 5.0f;
            ws::g_maxExtraBudgetMs = v;
            ws::MarkIniDirty();
            return;
        }
        case IdErrorSkipFormat:    ws::g_errSkipOn = on; break;
        case IdGCBugFix:           ws::g_gcFixOn = on; break;
        case IdArrayCreateCap:     ws::g_arrayCapOn = on; break;
        case IdSafeIntDiv:         ws::g_safeIntDivOn = on; break;
        case IdLongStringFix:      ws::g_longStringFixOn = on; break;
        case IdNoWaitPromotion:    ws::g_noWaitOn = on; break;

        case IdCrowdEngine:        ws::g_crowdEngineOn = on; break;
        case IdCrowdFaceLimit:     ws::g_crowdFaceLimitOn = on; break;
        case IdCrowdFarPhysics:    ws::g_crowdFarPhysicsOn = on; break;
        case IdCrowdPhysicsPace:   ws::g_crowdPhysicsPaceOn = on; break;
        case IdCrowdScriptGuard:   ws::g_crowdScriptGuardOn = on; break;
        case IdCrowdAIBudget:      ws::g_crowdAIBudgetOn = on; break;
        case IdAutoUnfreezeNpc:    ws::g_autoUnfreezeNpc = on; break;

        case IdFastDecompress:
            ws::g_fastDecompressOn = on;
            WriteIniInt("FastDecompress", on ? 1 : 0);
            break;
        case IdFastTextures:
            ws::g_fastTexturesOn = on;
            WriteIniInt("FastTextures", on ? 1 : 0);
            break;
        case IdFastTexturesMipSkip: {
            int s = static_cast<int>(value + 0.5f);
            if (s < 0) s = 0;
            if (s > 2) s = 2;
            ws::g_fastTexturesMipSkip = s;
            WriteIniInt("FastTexturesMipSkip", s);
            break;
        }
        case IdFastTexturesMinEdge: {
            const int idx = static_cast<int>(value + 0.5f);
            ws::g_fastTexturesMinEdge = (idx >= 2) ? 4096 : (idx == 1 ? 2048 : 1024);
            WriteIniInt("FastTexturesMinEdge", ws::g_fastTexturesMinEdge);
            break;
        }
        case IdHiZCulling:
            ws::g_hiZOn = on;
            WriteIniInt("HiZCulling", on ? 1 : 0);
            break;
        case IdFormListCache:
            ws::g_flCacheOn = on;
            WriteIniInt("FormListCache", on ? 1 : 0);
            break;
        case IdFastShadows:
            ws::g_fastShadowsOn = on;
            WriteIniInt("FastShadows", on ? 1 : 0);
            break;
        case IdFastLoad:
            ws::ApplyFastLoad(on);
            WriteIniInt("FastLoad", on ? 1 : 0);
            break;
        case IdShaderLookupCache:
            ws::g_shaderCacheOn = on;
            WriteIniInt("ShaderLookupCache", on ? 1 : 0);
            break;
        case IdSgsr:
            ws::g_sgsrOn = on;
            WriteIniInt("SGSR", on ? 1 : 0);
            break;

        case IdHudEnabled:         ws::g_hudEnabled = on; break;
        case IdHudAlwaysVisible:   ws::g_hudAlwaysVisible = on; break;
        case IdHudCompact:         ws::g_hudCompact = on; break;
        case IdHudTransparent:     ws::g_hudTransparent = on; break;
        case IdHudShowTopScripts:  ws::g_hudShowTopScripts = on; break;
        case IdHudShowTopDlls:     ws::g_hudShowTopDlls = on; break;
        case IdProfilerSortByMax:  ws::g_profilerSortByMax = on; break;
        case IdProfilerOn:         ws::g_profilerOn = on; break;
        case IdDllProfilerOn:      ws::g_dllProfilerOn = on; break;
        case IdHangWatchdogOn:     ws::g_hangWatchdogOn = on; break;
        case IdHudScale: {
            float s = value;
            if (s < 0.70f) s = 0.70f;
            if (s > 1.80f) s = 1.80f;
            ws::g_hudScale = s;
            ws::MarkIniDirty();
            return;
        }
        case IdLanguage: {
            int l = static_cast<int>(value + 0.5f);
            if (l < 0) l = 0;
            if (l > 2) l = 2;
            ws::g_language = l;
            break;
        }
        case IdOpenProfiler:
            ws::g_fullProfilerOpen = !ws::g_fullProfilerOpen;
            ws::Line("Profiler window %s via Nordic menu", ws::g_fullProfilerOpen ? "opened" : "closed");
            return;
        case IdExportCsv:
            ws::ExportProfilerCsv();
            return;
        case IdSaveIni:
            ws::FlushIniIfDirty(true);
            ws::SaveIniSettings();
            return;
        default:
            return;
    }
    ws::SaveIniSettings();
}

// --- Settings arrays ---
constexpr Setting kPapyrusSettings[] = {
    {IdNoStackDumps,     "No Stack Dumps",       Check},
    {IdRollover,         "VM Rollover",          Check},
    {IdAdaptiveBudget,   "Adaptive Budget",      Check},
    {IdMaxExtraBudgetMs, "Max Extra Budget ms",  Slider, 0.0f, 5.0f},
    {IdErrorSkipFormat,  "Skip Error Format",    Check},
    {IdGCBugFix,         "GC Round-Robin Fix",   Check},
    {IdArrayCreateCap,   "Array Cap 65536",      Check},
    {IdSafeIntDiv,       "Safe Int Div/Mod",     Check},
    {IdLongStringFix,    "Long String Fix",      Check},
    {IdNoWaitPromotion,  "NoWait Promotion (80)",Check},
};

constexpr Setting kCrowdSettings[] = {
    {IdCrowdEngine,      "Crowd Engine LE",      Check},
    {IdCrowdFaceLimit,   "Dynamic Face Limit",   Check},
    {IdCrowdFarPhysics,  "Far Navmesh Scaling",  Check},
    {IdCrowdPhysicsPace, "Physics Step Pacer",   Check},
    {IdCrowdScriptGuard, "Dead Handle Guard",    Check},
    {IdCrowdAIBudget,    "AI Combat Budget",     Check},
    {IdAutoUnfreezeNpc,  "Auto Unfreeze NPC",    Check},
};

constexpr Setting kFastSettings[] = {
    {IdFastDecompress,      "FastDecompress (zlib)", Check},
    {IdFastTextures,        "FastTextures (DXT)",    Check},
    {IdFastTexturesMipSkip, "Texture Mip Skip",      Choice, 0, 0, kMipSkipChoices, Count(kMipSkipChoices)},
    {IdFastTexturesMinEdge, "Texture Min Edge",      Choice, 0, 0, kMinEdgeChoices, Count(kMinEdgeChoices)},
    {IdHiZCulling,          "Hi-Z Occlusion",        Check},
    {IdFormListCache,       "FormList O(1) Cache",   Check},
    {IdFastShadows,         "FastShadows (Adaptive)",Check},
    {IdFastLoad,            "FastLoad (Screens)",    Check},
    {IdShaderLookupCache,   "Shader Lookup Cache",   Check},
    {IdSgsr,                "SGSR (Sharpen + Blur)", Check},
};

constexpr Setting kHudSettings[] = {
    {IdHudEnabled,        "Monitor HUD",             Check},
    {IdHudAlwaysVisible,  "Always Visible (Menus)",  Check},
    {IdHudCompact,        "Compact Mode",            Check},
    {IdHudTransparent,    "Transparent Background",  Check},
    {IdHudShowTopScripts, "Show Top Scripts",        Check},
    {IdHudShowTopDlls,    "Show Top DLLs",           Check},
    {IdProfilerSortByMax, "Sort by Peak ms",         Check},
    {IdHudScale,          "HUD Scale",               Slider, 0.70f, 1.80f},
    {IdLanguage,          "Language",                Choice, 0, 0, kLanguageChoices, Count(kLanguageChoices)},
    {IdProfilerOn,        "Papyrus Profiler",        Check},
    {IdDllProfilerOn,     "DLL CPU Profiler",        Check},
    {IdHangWatchdogOn,    "Hang Watchdog",           Check},
    {IdOpenProfiler,      "Open/Close Full Profiler",Action},
    {IdExportCsv,         "Export Profiler CSV",     Action},
};

constexpr Setting kActionSettings[] = {
    {IdOpenProfiler, "Open/Close Full Profiler", Action},
    {IdExportCsv,    "Export Profiler CSV",      Action},
    {IdSaveIni,      "Save INI Settings",        Action},
};

constexpr Group kGeneralGroups[] = {
    {"PAPYRUS CORE", kPapyrusSettings, Count(kPapyrusSettings), 0},
    {"CROWD ENGINE", kCrowdSettings,   Count(kCrowdSettings),   1},
};

constexpr Group kFastGroups[] = {
    {"3xFAST & FORMLIST CACHE", kFastSettings, Count(kFastSettings), 0},
};

constexpr Group kHudGroups[] = {
    {"MONITOR & OVERLAY", kHudSettings, Count(kHudSettings), 0},
};

constexpr Group kAdvancedGroups[] = {
    {"ACTIONS", kActionSettings, Count(kActionSettings), 0},
};

constexpr Tab kTabs[] = {
    {"General",  kGeneralGroups,  Count(kGeneralGroups)},
    {"3xFAST",   kFastGroups,     Count(kFastGroups)},
    {"HUD & Profiler", kHudGroups, Count(kHudGroups)},
    {"Advanced", kAdvancedGroups, Count(kAdvancedGroups)},
};

constexpr Page kPage = {
    1, sizeof(Page),
    "XARXES - FRAMESMITH  |  PAPYRUS, CROWD, 3xFAST & SHADOWS",
    "VERSION 1.6.0",
    kTabs, Count(kTabs),
    ReadSetting, WriteSetting
};

}  // namespace

KHAOS_REGISTER_SETTINGS(kPage)
