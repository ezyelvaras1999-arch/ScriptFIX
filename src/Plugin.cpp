// Script Latency Fix LE 1.1.0: SKSE 1.7.3 plugin for Skyrim Legendary Edition (1.9.32.0, 32-bit x86).
// Backport of Script Latency Fix NG with AdaptiveBudget optimization, OpenPapyrus Phase 1 fixes, and KHA-OS live HUD.
#include "Common.h"
#include <shlobj.h>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace ws {
// --- Sequential Gameplay Activation Pipeline globals ---
bool g_deferredGameplayActivation = true;
uint32_t g_deferredStableMs = 1500u;
uint32_t g_deferredStepMs = 1000u;
volatile LONG g_gameplayStage = kStageNone;
bool g_cellNullGuardInstalled = false;
volatile LONG g_cellNullGuardHits = 0;

namespace {
HANDLE g_log = INVALID_HANDLE_VALUE;
HINSTANCE g_self = nullptr;
bool g_dataLoaded = false, g_installed = false;

volatile LONG g_seqPostLoad = 0;
volatile DWORD g_seqPostLoadMs = 0;
volatile LONG g_seqMovingStarted = 0;
volatile DWORD g_seqLastStepMs = 0;
volatile LONG g_seqWaitLogged = 0;

constexpr const char* kStageNames[] = {
    "None",
    "FastShadows",
    "LightDetailDeadLights",
    "CrowdOptimizations",
    "OverlayFpsHelper",
    "FastTextures",
    "SGSR",
    "StutterMitigation",
};

// Defense-in-depth NULL guard for TESV.exe+0x000C99EB (TESObjectCELL+0x88 == NULL during PostLoadGame).
// Exact instruction bytes verified from Mnemosyne crash dumps:
//   0x004C99E4: 8B 83 88 00 00 00   mov eax, [ebx+0x88]
//   0x004C99EA: 55                  push ebp
//   0x004C99EB: 8B A8 A4 00 00 00   mov ebp, [eax+0xA4]   <-- NULL deref when eax == 0
//   0x004C99F1: 57                  push edi
//   0x004C99F2: 33 FF               xor edi, edi
//   0x004C99F4: 85 ED               test ebp, ebp
//   0x004C99F6: 76 64               jbe 0x004C9A5C
void* g_cellNullResume = nullptr;
void* g_cellNullSkip = nullptr;

__declspec(naked) void Detour_CellNullDataGuard() {
    __asm {
        mov eax, dword ptr [ebx + 0x88]
        test eax, eax
        jnz ok_path
        lock inc dword ptr [g_cellNullGuardHits]
        push ebp
        push edi
        xor edi, edi
        jmp dword ptr [g_cellNullSkip]
    ok_path:
        push ebp
        mov ebp, dword ptr [eax + 0xA4]
        jmp dword ptr [g_cellNullResume]
    }
}
}  // namespace

void ResetGameplayActivationSequence(const char* reason) {
    InterlockedExchange(&g_seqPostLoad, 0);
    InterlockedExchange(&g_seqMovingStarted, 0);
    InterlockedExchange(&g_seqWaitLogged, 0);
    g_seqPostLoadMs = 0;
    g_seqLastStepMs = 0;
    if (g_deferredGameplayActivation) {
        InterlockedExchange(&g_gameplayStage, kStageNone);
        Line("[BootSeq] Reset to Stage 0/%d (%s)", static_cast<int>(kStageAll), reason ? reason : "reset");
    } else {
        InterlockedExchange(&g_gameplayStage, kStageAll);
    }
}

void MarkPostLoadForGameplaySequence() {
    if (!g_deferredGameplayActivation) {
        InterlockedExchange(&g_gameplayStage, kStageAll);
        return;
    }
    const DWORD now = GetTickCount();
    g_seqPostLoadMs = now;
    g_seqLastStepMs = now;
    InterlockedExchange(&g_seqMovingStarted, 0);
    InterlockedExchange(&g_seqWaitLogged, 0);
    InterlockedExchange(&g_seqPostLoad, 1);
    Line("[BootSeq] Save loaded — waiting %ums stability + player movement",
         static_cast<unsigned>(g_deferredStableMs));
}

void TickGameplayActivationSequence() {
    if (!g_deferredGameplayActivation) {
        if (InterlockedCompareExchange(&g_gameplayStage, 0, 0) < kStageAll)
            InterlockedExchange(&g_gameplayStage, kStageAll);
        return;
    }
    const LONG curStage = InterlockedCompareExchange(&g_gameplayStage, 0, 0);
    if (curStage >= kStageAll) return;
    if (!InterlockedCompareExchange(&g_seqPostLoad, 0, 0)) return;

    const DWORD now = GetTickCount();
    if (IsGameLikelyPaused(now)) return;
    if (static_cast<DWORD>(now - g_seqPostLoadMs) < g_deferredStableMs) return;

    if (!InterlockedCompareExchange(&g_seqMovingStarted, 0, 0)) {
        const float spd = g_crowdPlayerSpeed;
        if (spd >= 20.0f) {
            InterlockedExchange(&g_seqMovingStarted, 1);
            g_seqLastStepMs = now;
            Line("[BootSeq] Player moving (speed=%.1f) — starting sequential activation (step=%ums)",
                 spd, static_cast<unsigned>(g_deferredStepMs));
        } else {
            if (InterlockedExchange(&g_seqWaitLogged, 1) == 0) {
                Line("[BootSeq] Save stable — waiting for player movement before enabling gameplay features");
            }
            return;
        }
    }

    if (static_cast<DWORD>(now - g_seqLastStepMs) < g_deferredStepMs) return;
    const LONG next = curStage + 1;
    if (InterlockedCompareExchange(&g_gameplayStage, next, curStage) == curStage) {
        g_seqLastStepMs = now;
        const char* name = (next >= 1 && next <= kStageAll) ? kStageNames[next] : "?";
        Line("[BootSeq] Stage %ld/%d: %s ENABLED", next, static_cast<int>(kStageAll), name);
        if (next == kStageAll) {
            Line("[BootSeq] ALL gameplay stages LIVE");
        }
    }
}

bool IsGameplayStageActive(GameplayStage stage) {
    if (!g_deferredGameplayActivation) return true;
    return InterlockedCompareExchange(&g_gameplayStage, 0, 0) >= static_cast<LONG>(stage);
}

void InstallCellNullDataGuard() {
    if (Ini("CellNullDataGuard", 1) == 0) {
        Line("[CellNullGuard] disabled in INI");
        return;
    }
    constexpr uintptr_t kRvaGuard = 0x000C99E4;
    constexpr uintptr_t kRvaResume = 0x000C99F1;
    constexpr uintptr_t kRvaSkip = 0x000C9A5C;
    static const uint8_t kExpected[] = {
        0x8B, 0x83, 0x88, 0x00, 0x00, 0x00,  // mov eax, [ebx+0x88]
        0x55,                                // push ebp
        0x8B, 0xA8, 0xA4, 0x00, 0x00, 0x00,  // mov ebp, [eax+0xA4]
        0x57,                                // push edi
        0x33, 0xFF,                          // xor edi, edi
        0x85, 0xED,                          // test ebp, ebp
        0x76, 0x64                           // jbe 0x004C9A5C
    };
    const uintptr_t site = g_exe + kRvaGuard;
    if (site < g_exe + 0x1000 || site + sizeof(kExpected) >= g_imageEnd) return;
    if (std::memcmp(reinterpret_cast<const void*>(site), kExpected, sizeof(kExpected)) != 0) {
        Line("[CellNullGuard] bytes mismatch at RVA=0x%08X, skipped", static_cast<uint32_t>(kRvaGuard));
        return;
    }
    g_cellNullResume = reinterpret_cast<void*>(g_exe + kRvaResume);
    g_cellNullSkip = reinterpret_cast<void*>(g_exe + kRvaSkip);

    uint8_t patch[13];
    std::memset(patch, 0x90, sizeof(patch));
    patch[0] = 0xE9;
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&Detour_CellNullDataGuard) - (site + 5));
    std::memcpy(patch + 1, &rel, 4);

    if (Write(site, patch, sizeof(patch))) {
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site), sizeof(patch));
        g_cellNullGuardInstalled = true;
        Line("[CellNullGuard] LIVE at RVA=0x%08X (guards TESObjectCELL+0x88 NULL deref)", static_cast<uint32_t>(kRvaGuard));
    }
}

void Line(const char* fmt, ...) {
    char buf[1024];
    int n = snprintf(buf, sizeof buf, "%llu ", GetTickCount64());
    va_list args;
    va_start(args, fmt);
    const int m = vsnprintf(buf + n, sizeof buf - n - 1, fmt, args);
    va_end(args);
    if (m < 0) return;
    n = n + m > static_cast<int>(sizeof buf) - 2 ? static_cast<int>(sizeof buf) - 2 : n + m;
    buf[n++] = '\n';
    DWORD written = 0;
    if (g_log != INVALID_HANDLE_VALUE) WriteFile(g_log, buf, static_cast<DWORD>(n), &written, nullptr);
}

void Note(const char* fmt, ...) {
    char buf[160];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof buf, fmt, args);
    va_end(args);
    Line("%s", buf);
    const LONG i = InterlockedIncrement(&g_noteCount) - 1;
    if (i < kNotes) memcpy(g_notes[i], buf, sizeof buf);
}

UINT Ini(const char* key, int def) {
    char ini[MAX_PATH];
    snprintf(ini, sizeof ini, "%sXarxes.ini", g_dir);
    return GetPrivateProfileIntA("Xarxes", key, def, ini);
}

float IniFloat(const char* key, float def) {
    char ini[MAX_PATH], buf[64] = {};
    snprintf(ini, sizeof ini, "%sXarxes.ini", g_dir);
    GetPrivateProfileStringA("Xarxes", key, "", buf, sizeof buf, ini);
    if (!buf[0]) return def;
    char* end = nullptr;
    const float val = strtof(buf, &end);
    return (end != buf) ? val : def;
}

void LoadHudIni() {
    g_hudEnabled = Ini("HudEnabled", 0) != 0;
    g_hudX = static_cast<int>(Ini("HudX", -1));
    g_hudY = static_cast<int>(Ini("HudY", 16));
    float s = IniFloat("HudScale", 1.0f);
    if (s < 0.70f) s = 0.70f;
    if (s > 1.80f) s = 1.80f;
    g_hudScale = s;
    g_hudTransparent = Ini("HudTransparent", 0) != 0;
    g_hudAlwaysVisible = Ini("HudAlwaysVisible", 1) != 0;
    g_hudCompact = Ini("HudCompact", 0) != 0;
    int lang = static_cast<int>(Ini("Language", 0));
    if (lang < 0 || lang > 2) lang = 0;
    g_language = lang;
    g_deferredGameplayActivation = Ini("DeferredGameplayActivation", 1) != 0;
    UINT stableMs = Ini("DeferredStableMs", 1500);
    if (stableMs > 15000u) stableMs = 15000u;
    g_deferredStableMs = stableMs;
    UINT stepMs = Ini("DeferredStepMs", 1000);
    if (stepMs < 100u) stepMs = 100u;
    if (stepMs > 10000u) stepMs = 10000u;
    g_deferredStepMs = stepMs;
    if (!g_deferredGameplayActivation) InterlockedExchange(&g_gameplayStage, kStageAll);
}

void SaveIniSettings() {
    char ini[MAX_PATH], buf[32];
    snprintf(ini, sizeof ini, "%sXarxes.ini", g_dir);
    if (g_noStackDumpsAvailable)
        WritePrivateProfileStringA("Xarxes", "NoStackDumps", g_noStackDumpsOn ? "1" : "0", ini);
    if (g_rolloverInstalled)
        WritePrivateProfileStringA("Xarxes", "Rollover", g_rolloverOn ? "1" : "0", ini);
    WritePrivateProfileStringA("Xarxes", "AdaptiveBudget", g_adaptiveBudget ? "1" : "0", ini);
    snprintf(buf, sizeof buf, "%.2f", static_cast<double>(g_maxExtraBudgetMs));
    WritePrivateProfileStringA("Xarxes", "MaxExtraBudgetMS", buf, ini);
    if (g_errSkipInstalled)
        WritePrivateProfileStringA("Xarxes", "ErrorSkipFormat", g_errSkipOn ? "1" : "0", ini);

    if (g_gcFixInstalled)
        WritePrivateProfileStringA("Xarxes", "GCBugFix", g_gcFixOn ? "1" : "0", ini);
    if (g_arrayCapAvailable)
        WritePrivateProfileStringA("Xarxes", "ArrayCreateCap", g_arrayCapOn ? "1" : "0", ini);
    if (g_safeIntDivInstalled)
        WritePrivateProfileStringA("Xarxes", "SafeIntDiv", g_safeIntDivOn ? "1" : "0", ini);
    if (g_hostileNullFixInstalled)
        WritePrivateProfileStringA("Xarxes", "HostileNullFix", g_hostileNullFixOn ? "1" : "0", ini);
    if (g_profilerInstalled)
        WritePrivateProfileStringA("Xarxes", "Profiler", g_profilerOn ? "1" : "0", ini);
    WritePrivateProfileStringA("Xarxes", "HudShowTopScripts", g_hudShowTopScripts ? "1" : "0", ini);
    WritePrivateProfileStringA("Xarxes", "DllProfiler", g_dllProfilerOn ? "1" : "0", ini);
    WritePrivateProfileStringA("Xarxes", "HudShowTopDlls", g_hudShowTopDlls ? "1" : "0", ini);
    snprintf(buf, sizeof buf, "%d", static_cast<int>(g_hudTopScriptsCount));
    WritePrivateProfileStringA("Xarxes", "HudTopScriptsCount", buf, ini);
    snprintf(buf, sizeof buf, "%d", static_cast<int>(g_hudTopDllsCount));
    WritePrivateProfileStringA("Xarxes", "HudTopDllsCount", buf, ini);
    WritePrivateProfileStringA("Xarxes", "ProfilerSortByMax", g_profilerSortByMax ? "1" : "0", ini);

    WritePrivateProfileStringA("Xarxes", "HudEnabled", g_hudEnabled ? "1" : "0", ini);
    snprintf(buf, sizeof buf, "%d", static_cast<int>(g_hudX));
    WritePrivateProfileStringA("Xarxes", "HudX", buf, ini);
    snprintf(buf, sizeof buf, "%d", static_cast<int>(g_hudY));
    WritePrivateProfileStringA("Xarxes", "HudY", buf, ini);
    snprintf(buf, sizeof buf, "%.2f", static_cast<double>(g_hudScale));
    WritePrivateProfileStringA("Xarxes", "HudScale", buf, ini);
    WritePrivateProfileStringA("Xarxes", "HudTransparent", g_hudTransparent ? "1" : "0", ini);
    WritePrivateProfileStringA("Xarxes", "HudAlwaysVisible", g_hudAlwaysVisible ? "1" : "0", ini);
    WritePrivateProfileStringA("Xarxes", "HudCompact", g_hudCompact ? "1" : "0", ini);
    WritePrivateProfileStringA("Xarxes", "AutoUnfreezeNPC", g_autoUnfreezeNpc ? "1" : "0", ini);
    if (g_lightDetailInstalled)
        WritePrivateProfileStringA("Xarxes", "LightDetailDeadLights", g_lightDetailOn ? "1" : "0", ini);
    if (g_animEventGuardInstalled)
        WritePrivateProfileStringA("Xarxes", "AnimEventGuard", g_animEventGuardOn ? "1" : "0", ini);
    if (g_torchLightNullFixInstalled)
        WritePrivateProfileStringA("Xarxes", "TorchLightNullFix", g_torchLightNullFixOn ? "1" : "0", ini);
    snprintf(buf, sizeof buf, "%d", static_cast<int>(g_language));
    WritePrivateProfileStringA("Xarxes", "Language", buf, ini);

    WritePrivateProfileStringA("Xarxes", "NoWaitPromotion", g_noWaitOn ? "1" : "0", ini);
    WritePrivateProfileStringA("Xarxes", "FastShadows", g_fastShadowsOn ? "1" : "0", ini);
    WritePrivateProfileStringA("Xarxes", "SGSR", g_sgsrOn ? "1" : "0", ini);
    WritePrivateProfileStringA("Xarxes", "FastLoad", g_fastLoadOn ? "1" : "0", ini);
    WritePrivateProfileStringA("Xarxes", "SpinLockFast", g_spinLockFastOn ? "1" : "0", ini);
    WritePrivateProfileStringA("Xarxes", "ShaderLookupCache", g_shaderCacheOn ? "1" : "0", ini);
    WritePrivateProfileStringA("Xarxes", "HangWatchdog", g_hangWatchdogOn ? "1" : "0", ini);
    WritePrivateProfileStringA("Xarxes", "CrowdEngine", g_crowdEngineOn ? "1" : "0", ini);
    Line("INI saved: NoStackDumps=%d Rollover=%d AdaptiveBudget=%d MaxExtraBudgetMS=%.2f ErrorSkipFormat=%d GCBugFix=%d ArrayCreateCap=%d SafeIntDiv=%d HudEnabled=%d HudX=%d HudY=%d HudScale=%.2f",
         g_noStackDumpsOn ? 1 : 0, g_rolloverOn ? 1 : 0, g_adaptiveBudget ? 1 : 0,
         static_cast<double>(g_maxExtraBudgetMs), g_errSkipOn ? 1 : 0,
         g_gcFixOn ? 1 : 0, g_arrayCapOn ? 1 : 0, g_safeIntDivOn ? 1 : 0,
         g_hudEnabled ? 1 : 0, static_cast<int>(g_hudX), static_cast<int>(g_hudY), static_cast<double>(g_hudScale));
}

namespace {
volatile LONG g_iniDirty = 0;
volatile DWORD g_iniDirtyTickMs = 0;
}  // namespace

void MarkIniDirty() {
    g_iniDirtyTickMs = GetTickCount();
    InterlockedExchange(&g_iniDirty, 1);
}

void FlushIniIfDirty(bool force) {
    if (!g_iniDirty) return;
    if (!force && (GetTickCount() - g_iniDirtyTickMs) < 1500u) return;
    if (InterlockedCompareExchange(&g_iniDirty, 0, 1) == 1) {
        SaveIniSettings();
    }
}

namespace {
DWORD WINAPI CountsLoop(void*) {
    for (;;) {
        Sleep(60000);
        char byTest[512] = "";
        LONG64 refused = 0;
        for (int test = 1, used = 0; test < kTests; ++test) {
            const LONG64 count = g_refused[test];
            if (!count) continue;
            refused += count;
            used += _snprintf_s(byTest + used, sizeof byTest - used, _TRUNCATE, " t%d=%lld", test, count);
        }
        Line("slices rollover=%lld (%.0f us) adaptive=%lld (%.0f us) msgWaiting=%ld; errors unformatted=%lld; "
             "overlap=%lld frozen=%lld ordered=%lld pended=%lld refused=%lld%s",
             g_rollCalls, g_rollTicks * g_msPerTick * 1000,
             g_adaptiveCalls, g_adaptiveTicks * g_msPerTick * 1000,
             g_lastMsgWaiting, g_unformatted, g_overlap, g_frozen, g_ordered, g_pended, refused, byTest);
        if (g_crowdEngineOn) {
            Line("crowd near=%ld combat=%ld total=%ld tier=%ld mass=%ld fps=%.1f ft=%.1fms faces=%ld farPhys=%ld paced=%lld scriptGuard=%lld longStr=%lld",
                 g_crowdActors, g_crowdCombatActors, g_crowdTotalLoaded, g_crowdTier, g_crowdMassMode, g_crowdFps, g_crowdFrameMs,
                 g_crowdFaceCurrent, g_crowdFarPhysActive,
                 g_crowdPacedFrames, g_crowdScriptGuardHits, g_longStringsFixed);
        }
        if (g_fastTexturesOn || g_fastDecompressOn || g_hiZOn) {
            Line("perf tex=%lld (1k=%lld 2k=%lld estVRAM=%.1fMB saved=%.1fMB skip=%lld) zlib=%lld (in=%.1fMB) hiz=%d(dry=%lld/%lld) fl=%d (hits=%lld miss=%lld reb=%lld inv=%lld) shd=%d (tier=%ld dist=%.0f blur=%d grass=%d) nw=%d(%u) ld=%d(%u) sl=%d sc=%d(vs=%lld/%lld ps=%lld/%lld) idleFix=%ld torchFix=%ld",
                 g_ftTexCreated, g_ftTexLarge1k, g_ftTexLarge2k,
                 static_cast<double>(g_ftEstVramBytes) / (1024.0 * 1024.0), static_cast<double>(g_ftSavedVramBytes) / (1024.0 * 1024.0), g_ftSkippedMips,
                 g_fdZlibCalls, static_cast<double>(g_fdZlibBytesOut) / (1024.0 * 1024.0),
                 g_hiZReady ? 1 : 0, g_hiZCulledCount, g_hiZTestedCount,
                 g_flCacheReady ? 1 : 0, g_flCacheHits, g_flCacheMisses, g_flCacheRebuilds, g_flCacheInvalidations, g_fastShadowsOn ? 1 : 0, static_cast<long>(g_fsTier), g_fsCurDist, g_fsCurBlur, g_fsCurGrass, g_noWaitOn ? 1 : 0, g_noWaitPromoted, g_fastLoadOn ? 1 : 0, g_fastLoadApplied, g_spinLockFastInstalled ? 1 : 0, g_shaderCacheOn ? 1 : 0, g_scVsHits, g_scVsMisses, g_scPsHits, g_scPsMisses, g_idleDtorNullPrevented, g_torchLightNullPrevented);
        }
        if (g_overlayHelperOn) {
            Line("overlay hidden=%ld actors=%ld shapes=%ld culledTotal=%lld shownTotal=%lld",
                 g_ovlHidden, g_ovlActors, g_ovlShapes, g_ovlCulledTotal, g_ovlShownTotal);
        }
        if (g_lightDetailOn && g_lightDetailInstalled) {
            Line("lights calls=%lld deadCulled=%lld transitions=%lld",
                 g_ldCalls, g_ldDeadCulled, g_ldTransitions);
        }
        if (g_spellEventDeferInstalled || g_spellHitFixInstalled) {
            Line("spells defer=%lld drained=%lld hitWait=%lld hitGaveUp=%ld",
                 g_spellEventDeferred, g_spellEventDrained, g_spellHitLockWaits, g_spellHitLockGaveUp);
        }
        if (g_animEventGuardInstalled) {
            Line("animGuard caught=%ld", g_animEventCaught);
        }
        if (g_smFastFabsPatched || g_smSkipInexactPatched || g_smPaceLodPatched || g_smPacedUnloadPatched) {
            Line("stutter inexactSkip=%ld lodDef=%ld lodReq=%ld unlQ=%ld unlD=%ld unlPeak=%ld",
                 g_smSkipInexactCount, g_smLodDeferred, g_smLodRequeues,
                 g_smUnloadQueued, g_smUnloadDrained, g_smUnloadPeak);
        }
        Line("bootSeq stage=%ld/%d cellGuard=%ld", g_gameplayStage, static_cast<int>(kStageAll), g_cellNullGuardHits);
    }
}

void Install() {
    if (!g_vm || !g_dataLoaded || g_installed) return;
    g_installed = true;

    InitAddresses();
    LoadHudIni();
    if (HasAddr(aVmVtable) && Read<uintptr_t>(g_vm) != Addr(aVmVtable)) {
        Note("the script VM vtable is not the game's (another mod?): nothing installed");
        return;
    }

    if (HasAddr(aLookupForm)) g_player = Call<uintptr_t>(Addr(aLookupForm), 0x14u);
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    g_msPerTick = 1000.0 / static_cast<double>(freq.QuadPart);

    // Install Rollover first so FastMode can rely on RolloverUpdate's EnterSection/LeaveSection hooks.
    InstallRollover();
    FastModeInstall();
    // Install all remaining levers unconditionally so they can be toggled live in KHA-OS;
    // each lever reads its initial INI state internally.
    NoStackDumps();
    InstallErrorSkipFormat();
    InstallPhase1Fixes();
    InstallProfiler();
    InstallDllProfiler();
    InstallCrowdEngine();
    InstallFastDecompress();
    InstallFastTextures();
    InstallHiZEngine();
    InstallFormListCache();
    InstallFastShadows();
    InitSgsr();
    InstallNoWait();
    InstallFastLoad();
    InstallBSSpinLockFast();
    InstallShaderLookupCache();
    InstallLightDetail();
    InstallStutterMitigation();

    if (Ini("LogStats", 1)) {
        if (const HANDLE thread = CreateThread(nullptr, 0, &CountsLoop, nullptr, 0, nullptr))
            CloseHandle(thread);
    }
}

bool __cdecl OnVm(uintptr_t vm) {
    g_vm = vm;
    Install();
    return true;
}

struct Message { const char* sender; uint32_t type, dataLen; void* data; };
void __cdecl OnMessage(Message* msg) {
    if (!msg) return;
    if (msg->type == 8) {  // kDataLoaded
        g_dataLoaded = true;
        Install();
        BootCacheAtDataLoaded();
        StopEsmBgPrefetch();
        DynamicCastCacheAtDataLoaded();
        RunCellOffsetGenerator();
        EnableParentIndexAtDataLoaded();
        IniSettingGetFastAtDataLoaded();
        RegionListFastAtDataLoaded();
        SourceListFastAtDataLoaded();
        LogHavokSigCacheStats();
        InitOverlayFpsHelper();
    }
    if (msg->type == 2 || msg->type == 7) { ClearLongStringPool(); ClearFormListCache(); ClearShaderLookupCache(); ResetOverlayFpsHelper(); FlushPacedCellUnload("load/new"); ResetGameplayActivationSequence(msg->type == 7 ? "new game" : "pre-load"); }  // kPreLoadGame, kNewGame
    if (msg->type == 3 || msg->type == 7) {                       // kPostLoadGame, kNewGame
        if (HasAddr(aLookupForm)) g_player = Call<uintptr_t>(Addr(aLookupForm), 0x14u);
        CheckWatchedSites();
        LogActiveEffectCompareStats();
        MarkPostLoadForGameplaySequence();
    }
    if (msg->type == 0) BootCacheRefreshHooks();                // kPostLoad
    if (msg->type == 1) { BootCacheRefreshHooks(); FastModeAtPostPostLoad(); }  // kPostPostLoad
}
}  // namespace
}  // namespace ws

// --- SKSE 1.7.3 Plugin ABI ----------------------------------------------------------------------------------------
using namespace ws;
extern "C" {
struct SKSEInterface {
    uint32_t skseVersion;
    uint32_t runtimeVersion;
    uint32_t editorVersion;
    uint32_t isEditor;
    void* (*QueryInterface)(uint32_t);
    uint32_t (*GetPluginHandle)();
};
struct PluginInfo {
    uint32_t infoVersion;
    const char* name;
    uint32_t version;
};
struct PapyrusInterface {
    uint32_t version;
    bool (*Register)(bool (*)(uintptr_t));
};
struct MessagingInterface {
    uint32_t version;
    bool (*RegisterListener)(uint32_t, const char*, void (*)(Message*));
};

__declspec(dllexport) bool SKSEPlugin_Query(const SKSEInterface* skse, PluginInfo* info) {
    if (!info) return false;
    info->infoVersion = 1;
    info->name = "Xarxes";
    info->version = 1;
    if (!skse || skse->isEditor) return false;
    return true;
}

__declspec(dllexport) bool SKSEPlugin_Load(const SKSEInterface* skse) {
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(skse->QueryInterface), &g_skseModule);

    char path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameA(g_self, path, MAX_PATH);
    if (n > 4 && n < MAX_PATH - 8) {
        memcpy(g_dir, path, n);
        char* slash = strrchr(g_dir, '\\');
        if (slash) *(slash + 1) = 0;
        strcpy_s(path + n - 4, MAX_PATH - n + 4, ".log");
    }

    wchar_t* docs = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_DEFAULT, nullptr, &docs))) {
        wchar_t log[MAX_PATH];
        if (_snwprintf_s(log, _TRUNCATE, L"%s\\My Games\\Skyrim\\SKSE\\Xarxes.log", docs) > 0)
            g_log = CreateFileW(log, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    CoTaskMemFree(docs);
    if (g_log == INVALID_HANDLE_VALUE && path[0])
        g_log = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

    g_exe = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_exe);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(g_exe + dos->e_lfanew);
    g_imageEnd = g_exe + nt->OptionalHeader.SizeOfImage;

    g_ver = FindVersion(skse->runtimeVersion);
    if (!g_ver) {
        Line("Xarxes - FrameSmith 1.6.0: runtime %08X is not 1.9.32.0, nothing installed", skse->runtimeVersion);
        return false;
    }
    Line("Xarxes - FrameSmith 1.6.0 for Skyrim %s (base=%08X size=%08X runtime=%08X)",
         g_ver->name, static_cast<uint32_t>(g_exe), static_cast<uint32_t>(g_imageEnd - g_exe), skse->runtimeVersion);

    InitAddresses();
    LoadHudIni();

    auto* papyrus = static_cast<PapyrusInterface*>(skse->QueryInterface(2));
    auto* messaging = static_cast<MessagingInterface*>(skse->QueryInterface(5));
    if (!papyrus || !messaging || !papyrus->Register(&OnVm) ||
        !messaging->RegisterListener(skse->GetPluginHandle(), "SKSE", &OnMessage)) {
        Line("SKSE Papyrus or Messaging interface missing: nothing installed");
        return false;
    }
    FastModeAtLoad();
    InstallLongStringFix();
    InstallBootCache();
    InstallDynamicCastCache();
    InstallEnableParentIndex();
    InstallIniSettingGetFast();
    InstallRegionListFast();
    InstallSourceListFast();
    InstallActiveEffectCompareFast();
    InstallHavokSigCache();
    InstallIdleDtorNullFix();
    InstallCellNullDataGuard();
    InstallTorchLightNullFix();
    InstallSlowMotionLoadFix();
    InstallCellOffsetFast();
    InstallSpellHitCrashFix();
    InstallSpellEventDefer();
    InstallAnimEventGuard();
    InstallBrokenPathFix();
    StartEsmBgPrefetch();
    return true;
}
}

BOOL WINAPI DllMain(HINSTANCE self, DWORD, LPVOID) {
    g_self = self;
    return TRUE;
}
