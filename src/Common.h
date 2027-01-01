// Script Latency Fix LE: shared definitions for 32-bit Skyrim Legendary Edition (1.9.32.0, SKSE 1.7.3).
#pragma once
#define NOMINMAX
#include <windows.h>
#include <cstdint>
#include <cstring>

namespace ws {

constexpr uint32_t kPtrSize = sizeof(uintptr_t);  // 4 bytes on x86

void Line(const char* fmt, ...);
void Note(const char* fmt, ...);
constexpr int kNotes = 12;
inline char g_notes[kNotes][160];
inline volatile LONG g_noteCount = 0;

UINT Ini(const char* key, int def);
float IniFloat(const char* key, float def);
void SaveIniSettings();
void MarkIniDirty();
void FlushIniIfDirty(bool force = false);

// --- Game version & address table (Versions.cpp, SigScan.cpp) -----------------------------------------------------
enum At : uint8_t {
    aSpinLock, aRollFloor, aMsgSlice, aOverstress, aLogEnabled, aErrFormat, aReadLock, aReadUnlock, aScriptCallable,
    aAnimRegistry, aProcLists, aHighLock, aNativeCall, aLookupForm, aAvByName, aAvInfo, aAvIndexCur, aAvIndexMax,
    aUseTaskQueue, aEventHolder, aPerkEntry, aAvDerived, aRefraction, aSky, aSoulsTrapped, aInventoryEvents, aCamera,
    aDataHandler, aWordLearned, aShoutHasWord, aWordUnlockA, aWordUnlockB, aEmptyDoTrap, aObjectiveEvents,
    aQuestEvents, aTaskInline, aCheckCall, aMarkCall, aVmVtable, aJobSlot, aVmUpdate, aVmJob, aPush, aPushFn, kAts
};

struct Offsets {
    uint16_t teleport;
    uint16_t process;
    uint16_t lifeState;
    uint16_t combat;
    uint16_t weight;
    uint16_t extraLock;
    uint16_t cellLoaded;
    uint16_t vmMsgCount;
    uint16_t vmFreezeLock;
    uint16_t vmState;
    uint16_t vmFreezeObj;
    uint16_t vmLogger;
};

struct Version {
    uint32_t runtime;          // SKSE 1.7.3 runtimeVersion: 0x09200000 for 1.9.32.0
    const char* name;
    const uint32_t* at;        // RVAs in At order, relative to TESV.exe image base
    const uint8_t* dumps;      // overload check bytes at aOverstress
    size_t dumpsLen;
    Offsets off;
    const char* queued[8][2];  // natives that stay queued on this version (script, name)
};

constexpr uint32_t Runtime(uint32_t major, uint32_t minor, uint32_t build) {
    return (major << 24) | (minor << 16) | (build << 4);
}

const Version* FindVersion(uint32_t runtime);
void InitAddresses();

inline const Version* g_ver = nullptr;
inline uintptr_t g_exe = 0, g_imageEnd = 0;
inline uintptr_t g_vm = 0, g_player = 0;
inline HMODULE g_skseModule = nullptr;
inline uint32_t g_at[kAts] = {};
inline Offsets g_off = {};
inline char g_dir[MAX_PATH] = {};  // DLL folder with trailing backslash

inline bool HasAddr(At a) { return g_at[a] != 0; }
inline uintptr_t Addr(At a) { return g_at[a] ? g_exe + g_at[a] : 0; }
const char* AtName(At a);

// --- Memory access & x86 calling conventions ----------------------------------------------------------------------
template <class T> inline T Read(uintptr_t p) { return *reinterpret_cast<volatile T*>(p); }

template <class R, class... A> inline R Call(uintptr_t fn, A... a) {
    return reinterpret_cast<R(__cdecl*)(A...)>(fn)(a...);
}

template <class R, class... A> inline R ThisCall(uintptr_t fn, uintptr_t self, A... a) {
    return reinterpret_cast<R(__fastcall*)(uintptr_t, uintptr_t, A...)>(fn)(self, 0, a...);
}

inline uintptr_t Virtual(uintptr_t object, uint32_t byteOffset) {
    return Read<uintptr_t>(Read<uintptr_t>(object) + byteOffset);
}

inline void Lock(uintptr_t at) {
    if (HasAddr(aSpinLock)) ThisCall<void>(Addr(aSpinLock), at, static_cast<const char*>(nullptr));
}
inline void Unlock(uintptr_t at) {
    auto* lock = reinterpret_cast<volatile LONG*>(at);
    if (lock[0] != static_cast<LONG>(GetCurrentThreadId())) return;
    if (lock[1] != 1) return void(InterlockedDecrement(&lock[1]));
    lock[0] = 0;
    MemoryBarrier();
    InterlockedCompareExchange(&lock[1], 0, 1);
}

// --- SigScan (SigScan.cpp) ----------------------------------------------------------------------------------------
uint32_t FindPatternRVA(const char* pattern, const char* mask, int32_t offset = 0);
uint32_t FollowRel32(uint32_t callSiteRva, size_t instrLen = 5);
void RunSigScan();

// --- Patching (Patch.cpp) -----------------------------------------------------------------------------------------
bool Write(uintptr_t at, const void* bytes, size_t n);
bool Swap(uintptr_t slot, At game, void* fn);
bool CallSite(At site, const char* game, size_t n, const char* pre, size_t preN, void* fn, bool watch);
bool Detour(At entry, const char* game, size_t n, void* fn, uintptr_t* orig);
void CheckWatchedSites();

// --- Rollover, AdaptiveBudget, NoStackDumps, ErrorSkipFormat (Levers.cpp) -----------------------------------------
void InstallRollover();
void NoStackDumps();
void InstallErrorSkipFormat();
void SetNoStackDumps(bool on);

inline bool g_noStackDumpsAvailable = false;
inline volatile bool g_noStackDumpsOn = false;
inline bool g_rolloverInstalled = false;
inline volatile bool g_rolloverOn = false;
inline volatile bool g_adaptiveBudget = true;
inline volatile float g_maxExtraBudgetMs = 1.5f;
inline bool g_errSkipInstalled = false;
inline volatile bool g_errSkipOn = false;
inline volatile LONG g_lastMsgWaiting = 0;

// --- OpenPapyrus Phase 1 surgical fixes (Phase1.cpp) --------------------------------------------------------------
void InstallPhase1Fixes();
void SetGcBugFix(bool on);
void SetArrayCreateCap(bool on);
void SetSafeIntDiv(bool on);
void SetHostileNullFix(bool on);

inline bool g_gcFixInstalled = false;
inline volatile bool g_gcFixOn = false;
inline bool g_arrayCapAvailable = false;
inline volatile bool g_arrayCapOn = false;
inline bool g_safeIntDivInstalled = false;
inline volatile bool g_safeIntDivOn = false;
inline bool g_hostileNullFixInstalled = false;
inline volatile bool g_hostileNullFixOn = false;
inline volatile LONG g_hostileNullPrevented = 0;

// --- Real-Time Log Ring & Frame Stats (DllProfiler.cpp) -----------------------------------------------------------
constexpr int kFrameHistory = 240;
constexpr int kMaxLogEvents = 96;

enum LogKind : uint8_t { lkHitch = 0, lkScript = 1, lkQueue = 2, lkError = 3, lkInfo = 4 };

struct LogEvent {
    DWORD tickMs;
    uint8_t kind;
    float ms;
    char msg[112];
};

struct FrameStats {
    float curMs;
    float avgMs;
    float p95Ms;
    float p99Ms;
    float worstMs;
    float fps;
    uint32_t hitchCount;
};

void PushLogEvent(uint8_t kind, float ms, const char* fmt, ...);
int CopyLogEvents(LogEvent* out, int maxOut);  // newest first
void ClearLogEvents();
void RecordFrameTimeMs(float dtMs);
int CopyFrameHistory(float* out, int maxOut);   // oldest -> newest
FrameStats GetFrameStats();

// --- Open Papyrus Profiler adaptation (Profiler.cpp) --------------------------------------------------------------
constexpr int kMaxTopScripts = 15;
constexpr int kMaxAllScripts = 256;
struct TopScriptInfo {
    char name[64];
    LONG64 slices;
    float totalMs;
    float sharePct;
    float slicesPerSec;
    float maxUs;
    float avgMs;
    LONG64 rollSlices;
    float rollMs;
    float rollPct;
    bool calm;
};

void InstallProfiler();
void ResetProfiler();
void RefreshProfilerSnapshot();
int CopyAllScripts(TopScriptInfo* out, int maxOut, bool rolling, int sortCol, bool ascending = false);
bool ToggleCalmScript(const char* name);  // sortCol: 0=Total%, 1=Avg, 2=Max, 3=Calls/s, 4=Slices, 5=TotalMs, 6=Name
bool ExportProfilerCsv();

inline bool g_profilerInstalled = false;
inline volatile bool g_profilerOn = false;
inline volatile bool g_hudShowTopScripts = true;
inline volatile int g_hudTopScriptsCount = 5;
inline volatile bool g_profilerSortByMax = false;
inline TopScriptInfo g_topScripts[kMaxTopScripts] = {};
inline volatile int g_topScriptCount = 0;

// --- Main-thread DLL CPU & Hitch profiler (DllProfiler.cpp) -------------------------------------------------------
constexpr int kMaxTopDlls = 12;
constexpr int kMaxAllDlls = 128;
constexpr int kDllBuckets = 5;  // 0=TESV, 1=SKSE/Mod, 2=Render/D3D9, 3=DriverGPU, 4=Wait/Kernel

struct TopDllInfo {
    char name[48];
    uint8_t bucket;
    LONG64 hits;
    float sharePct;
    LONG64 blameHits;
    float blamePct;
    LONG64 hitchHits;
    float hitchPct;
    bool calm;
};

struct BucketStat {
    const char* name;
    LONG64 hits;
    float sharePct;
    LONG64 hitchHits;
    float hitchPct;
};

void InstallDllProfiler();
void NotifyDllProfilerMainThread();
void NotifyMainThreadHeartbeat();
void ResetDllProfiler();
void RefreshDllProfilerSnapshot();
int CopyAllDlls(TopDllInfo* out, int maxOut, bool hitchOnly, bool useBlame, bool modsOnly = false, int sortCol = -1, bool ascending = false);  // sortCol: 0=Name, 1=Bucket, 2=Self%, 3=Hitch%, 4=Blame%, 5=Hits
void GetDllBuckets(BucketStat out[kDllBuckets]);
bool ToggleCalmDll(const char* name);
inline volatile bool g_calmModeOn = true;
inline volatile LONG g_calmThreadsCount = 0;

inline bool g_dllProfilerInstalled = false;
inline volatile bool g_dllProfilerOn = true;
inline volatile bool g_hudShowTopDlls = true;
inline volatile int g_hudTopDllsCount = 4;
inline volatile float g_hitchThresholdMs = 25.0f;
inline volatile bool g_hangWatchdogOn = true;
inline volatile float g_hangTimeoutSec = 5.0f;
inline TopDllInfo g_topDlls[kMaxTopDlls] = {};
inline volatile int g_topDllCount = 0;

// --- Independent HUD Monitor & Full Profiler Settings -------------------------------------------------------------
inline volatile bool g_hudEnabled = false;
inline volatile int g_hudX = -1;
inline volatile int g_hudY = 16;
inline volatile float g_hudScale = 1.0f;
inline volatile bool g_hudTransparent = false;
inline volatile bool g_hudAlwaysVisible = true;
inline volatile bool g_hudCompact = false;
inline volatile int g_language = 0;  // 0=ENG (base), 1=PT-BR, 2=ES
inline volatile bool g_fullProfilerOpen = false;
inline volatile bool g_logPaused = false;

// --- FastMode (FastMode.cpp, Tests.cpp) ---------------------------------------------------------------------------
enum Kind : uint8_t { kOther, kRead, kNeutral, kWrite, kPureKind };
enum Guard : uint8_t { kPX = 1, kPS = 2, kHigh = 4, kReg = 8, kProc = 16, kExtra = 32 };
enum Test : uint8_t {
    tNone, tQueue, tQueueSelf, tSelf, tArg0, tArg0OrNone, tNotPlayer, tCombat, t3D, tTrue0, tNpc0,
    tFaction0, tAvSet, tAlpha, tOutfit, tShader, tSky, tCellOwner, tAvCur, tAvMax, tAvPct, tDistance,
    tFalse0, tAvBase, tAvHealth, tRefCell, tQuestClean, tHasSpell, tTrapSoul, tRemoveAll,
    tFactionSelf, tThird, tFavor, tBribe, tRunning, tLockBroken, tTeachWord, tUnlockWord, tMessage,
    tKill, tAshPile, tLock, tLockLevel, tTrapHit, tDependent, tSelf3D, tArg03D, tEditorLoc,
    tModReaction, tSetReaction, tKeywordData, tQuestSinks, tSoundCat, tNotProj0, tWaitPos, kTests
};
enum Pend : uint16_t {
    pSelf = 1, pArg0 = 2, pKill = 4, pSpell = 8, pPerk = 16, pCombat = 32, pKnock = 64,
    pWeather = 128, pModel = 256, pQuest = 512, pFunctor = 1024, pTeleport = 2048, pPlayer = 4096,
    pEffect = 8192
};
enum Post : uint8_t { oQuest = 1, oFunctor = 2, oVanilla = 128 };

void FastModeAtLoad();
void FastModeAtPostPostLoad();
void FastModeInstall();
void FastModeEnterSection();
void FastModeLeaveSection();
void Stop(const char* why);
bool TestOk(uint8_t test, uintptr_t ebp);
uintptr_t VarObject(uintptr_t var);
uintptr_t ObjectForm(uintptr_t object);
bool FastModeStopped();
inline bool g_fastOn = false;
inline volatile bool g_paused = false;
inline volatile DWORD g_lastVmUpdateMs = 0;

inline bool IsGameLikelyPaused(DWORD nowMs = 0) {
    if (g_paused) return true;
    const DWORD last = g_lastVmUpdateMs;
    if (last == 0) return false;
    const DWORD now = nowMs ? nowMs : GetTickCount();
    return (now - last) >= 350u;
}

// --- Stats (Plugin.cpp) -------------------------------------------------------------------------------------------
inline double g_msPerTick = 0;
inline volatile LONG64 g_rollCalls = 0, g_rollTicks = 0;
inline volatile LONG64 g_adaptiveCalls = 0, g_adaptiveTicks = 0;
inline volatile LONG64 g_unformatted = 0;
inline volatile LONG64 g_overlap = 0, g_frozen = 0;
inline volatile LONG64 g_ordered = 0, g_pended = 0;
inline volatile LONG64 g_refused[kTests] = {};


// --- Crowd Engine LE backport (CrowdEngineLE.cpp) -----------------------------------------------------------------
void InstallCrowdEngine();
extern bool g_crowdEngineOn;
extern int g_crowdMidThreshold;
extern int g_crowdMassThreshold;
extern volatile LONG g_crowdTier;
extern volatile float g_crowdFps;
extern volatile float g_crowdFrameMs;
extern bool g_crowdFaceLimitOn;
extern int g_crowdAnimatedFaces;
extern int g_crowdAnimatedFacesMass;
extern bool g_crowdFarPhysicsOn;
extern float g_crowdMassNavDist;
extern float g_crowdMassNavDistHidden;
extern bool g_crowdPhysicsPaceOn;
extern bool g_crowdScriptGuardOn;
extern bool g_crowdAIBudgetOn;
extern volatile LONG g_crowdActors;        // nearby actors within CrowdRadius
extern volatile LONG g_crowdCombatActors;  // nearby actors in combat within CrowdRadius
extern volatile LONG g_crowdTotalLoaded;   // raw loaded ProcessLists actor count
extern volatile LONG g_crowdMassMode;
extern volatile float g_crowdPlayerSpeed;    // smoothed player speed (units/sec)
extern volatile LONG g_crowdBehindActors;    // nearby actors behind player facing
extern volatile LONG g_crowdFaceCurrent;
extern volatile LONG g_crowdFarPhysActive;
extern volatile LONG64 g_crowdPacedFrames;
extern volatile LONG64 g_crowdScriptGuardHits;
extern bool g_autoUnfreezeNpc;
extern volatile LONG64 g_unfrozenNpcCount;


// --- Papyrus Long String Fix (LongStringFix.cpp) ------------------------------------------------------------------
void InstallLongStringFix();
void ClearLongStringPool();
extern bool g_longStringFixOn;
extern bool g_longStringFixInstalled;
extern volatile LONG64 g_longStringsFixed;


// --- FastDecompress LE (FastDecompressLE.cpp) ---------------------------------------------------------------------
void InstallFastDecompress();
extern bool g_fastDecompressOn;
extern bool g_fdHooksInstalled;
extern volatile LONG64 g_fdZlibCalls;
extern volatile LONG64 g_fdZlibBytesOut;
extern volatile LONG64 g_fdZlibTicks;

// --- FastTextures LE (FastTexturesLE.cpp) -------------------------------------------------------------------------
void InstallFastTextures();
void EnsureFastTexturesDeviceHook(void* d3d9Device);
void EnsureD3D9HooksFromRenderer();
extern bool g_fastTexturesOn;
extern int g_fastTexturesMipSkip;
extern int g_fastTexturesMinEdge;
extern volatile LONG64 g_ftTexCreated;
extern volatile LONG64 g_ftTexLarge1k;
extern volatile LONG64 g_ftTexLarge2k;
extern volatile LONG64 g_ftEstVramBytes;
extern volatile LONG64 g_ftSavedVramBytes;
extern volatile LONG64 g_ftSkippedMips;

// --- Hi-Z Engine LE (HiZEngineLE.cpp + HiZ.cpp) -------------------------------------------------------------------
void InstallHiZEngine();
void HiZTestSphereWorld(float px, float py, float pz, float ax, float ay, float az, float radius);
extern bool g_hiZOn;
extern bool g_hiZReady;
extern volatile LONG64 g_hiZTestedCount;
extern volatile LONG64 g_hiZCulledCount;

// --- FormList O(1) Cache (FormListCacheLE.cpp) --------------------------------------------------------------------
void InstallFormListCache();
void ClearFormListCache();
void FormListCacheInvalidate(uint32_t listFormId);
bool FormListCacheLookup(uintptr_t listForm, uint32_t targetFormId, int* outIdx);
extern bool g_flCacheOn;
extern bool g_flCacheReady;
extern volatile LONG64 g_flCacheHits;
extern volatile LONG64 g_flCacheMisses;
extern volatile LONG64 g_flCacheRebuilds;
extern volatile LONG64 g_flCacheInvalidations;


// --- FastShadows LE (FastShadowsLE.cpp) ---------------------------------------------------------------------------
void InstallFastShadows();
void UpdateFastShadows(int crowdTier, float fps);

// --- StutterMitigation LE (StutterMitigationLE.cpp) ---
void InstallStutterMitigation();
void OnStutterFrameTick();
void FlushPacedCellUnload(const char* why);
extern bool g_fastFabsOn;
extern bool g_skipInexactOn;
extern bool g_paceLodBuildOn;
extern bool g_pacedCellUnloadOn;
extern bool g_stutterEngineTweaksOn;
extern volatile LONG g_smFastFabsPatched;
extern volatile LONG g_smSkipInexactPatched;
extern volatile LONG g_smPaceLodPatched;
extern volatile LONG g_smPacedUnloadPatched;
extern volatile LONG g_smSkipInexactCount;
extern volatile LONG g_smLodDeferred;
extern volatile LONG g_smLodRequeues;
extern volatile LONG g_smUnloadQueued;
extern volatile LONG g_smUnloadDrained;
extern volatile LONG g_smUnloadPeak;

// --- SGSR single-pass D3D9 ps_3_0 (SgsrLE.cpp) ---
void InitSgsr();
void ResetSgsr();
void ApplySgsrPass(void* devicePtr);
extern bool g_sgsrOn;
extern bool g_fastShadowsOn;
extern volatile LONG g_fsTier;
extern float g_fsCurDist;
extern int g_fsCurBlur;
extern int g_fsCurGrass;
extern float g_fsCurSunUpd;

// --- NoWait Promotion LE (NoWaitLE.cpp) ---------------------------------------------------------------------------
void InstallNoWait();
extern bool g_noWaitOn;
extern uint32_t g_noWaitPromoted;
extern uint32_t g_noWaitSkipped;

// --- FastLoad LE (FastLoadLE.cpp) ---------------------------------------------------------------------------------
void InstallFastLoad();
void ApplyFastLoad(bool on);
extern bool g_fastLoadOn;
extern uint32_t g_fastLoadApplied;

// --- BSSpinLock Fast LE (BSSpinLockFastLE.cpp) --------------------------------------------------------------------
void InstallBSSpinLockFast();
extern bool g_spinLockFastOn;
extern bool g_spinLockFastInstalled;
extern volatile LONG64 g_spinFastCalls;

// --- ShaderLookupCache LE (ShaderLookupCacheLE.cpp) ---------------------------------------------------------------
void InstallShaderLookupCache();
void ClearShaderLookupCache();
extern bool g_shaderCacheOn;
extern bool g_shaderCacheInstalled;
extern volatile LONG64 g_scVsHits;
extern volatile LONG64 g_scVsMisses;
extern volatile LONG64 g_scPsHits;
extern volatile LONG64 g_scPsMisses;

// --- BootCache LE (BootCacheLE.cpp) ----------------------------------------------------------------------
void InstallBootCache();
void BootCacheRefreshHooks();
void BootCacheAtDataLoaded();
extern bool g_bootCacheOn;
extern bool g_bootCacheActive;
extern volatile LONG64 g_bcDirHits;
extern volatile LONG64 g_bcDirMisses;
extern volatile LONG64 g_bcAttrHits;
extern volatile LONG64 g_bcAttrMisses;

// --- DynamicCastCache LE (DynamicCastCacheLE.cpp) -----------------------------------------------------------------
void InstallDynamicCastCache();
void DynamicCastCacheAtDataLoaded();
extern bool g_dynCastCacheOn;
extern bool g_dynCastCacheInstalled;
extern volatile LONG64 g_dcHits;
extern volatile LONG64 g_dcMisses;

// --- EsmBgPrefetch LE (EsmBgPrefetchLE.cpp) -----------------------------------------------------------------------
void StartEsmBgPrefetch();
void StopEsmBgPrefetch();
extern bool g_esmPrefetchOn;
extern volatile LONG64 g_esmPrefetchBytes;
extern volatile LONG g_esmPrefetchFiles;

// --- EnableParentIndex LE (EnableParentIndexLE.cpp) ---------------------------------------------------------------
void InstallEnableParentIndex();
void EnableParentIndexAtDataLoaded();
extern bool g_enableParentIdxOn;
extern bool g_enableParentIdxInstalled;
extern volatile LONG64 g_epiHits;
extern volatile LONG64 g_epiFastIns;
extern volatile LONG64 g_epiRebuilds;

// --- IniSettingGetFast LE (IniSettingGetFastLE.cpp) ---------------------------------------------------------------
void InstallIniSettingGetFast();
void IniSettingGetFastAtDataLoaded();
extern bool g_iniGetFastOn;
extern bool g_iniGetFastInstalled;
extern volatile LONG64 g_igfCalls;
extern volatile LONG64 g_igfHits;
extern volatile LONG64 g_igfRebuilds;
extern volatile LONG64 g_igfChecks;
extern volatile LONG64 g_igfAddFast;
extern volatile LONG64 g_igfAddDups;

// --- RegionListFast LE (RegionListFastLE.cpp) ---------------------------------------------------------------------
void InstallRegionListFast();
void RegionListFastAtDataLoaded();
extern bool g_regionListFastOn;
extern bool g_regionListFastInstalled;
extern volatile LONG64 g_rlCalls;
extern volatile LONG64 g_rlHits;
extern volatile LONG64 g_rlMisses;
extern volatile LONG64 g_rlRebuilds;
extern volatile LONG64 g_rlChecks;

// --- SourceListFast LE (SourceListFastLE.cpp) ---------------------------------------------------------------------
void InstallSourceListFast();
void SourceListFastAtDataLoaded();
extern bool g_sourceListFastOn;
extern bool g_sourceListFastInstalled;
extern volatile LONG64 g_slCalls;
extern volatile LONG64 g_slAlready;
extern volatile LONG64 g_slHits;
extern volatile LONG64 g_slFastMiss;
extern volatile LONG64 g_slChecks;

// --- ActiveEffectCompareFast LE (ActiveEffectCompareFastLE.cpp) ---------------------------------------------------
void InstallActiveEffectCompareFast();
void LogActiveEffectCompareStats();
extern bool g_aeCompareFastOn;
extern bool g_aeCompareFastInstalled;
extern volatile LONG64 g_aecCalls;
extern volatile LONG64 g_aecFast;
extern volatile LONG64 g_aecFallback;
extern volatile LONG64 g_aecChecks;

// --- OverlayFpsHelper LE (OverlayFpsHelperLE.cpp) -----------------------------------------------------------------
void InitOverlayFpsHelper();
void ResetOverlayFpsHelper();
void OverlayFpsHelperTick(DWORD nowMs);
extern bool g_overlayHelperOn;
extern volatile LONG g_ovlHidden;
extern volatile LONG g_ovlActors;
extern volatile LONG g_ovlShapes;
extern volatile LONG64 g_ovlCulledTotal;
extern volatile LONG64 g_ovlShownTotal;

// --- HavokSigCache LE (HavokSigCacheLE.cpp) -----------------------------------------------------------------------
void InstallHavokSigCache();
void LogHavokSigCacheStats();
extern bool g_havokSigCacheOn;
extern bool g_havokSigCacheInstalled;
extern volatile LONG64 g_hscCalls;
extern volatile LONG64 g_hscHits;
extern volatile LONG64 g_hscMisses;
extern volatile LONG64 g_hscChecks;

// --- IdleDtorNullFix LE (IdleDtorNullFixLE.cpp) -------------------------------------------------------------------
void InstallIdleDtorNullFix();
extern bool g_idleDtorNullFixOn;
extern bool g_idleDtorNullFixInstalled;
extern volatile LONG g_idleDtorNullPrevented;

// --- TorchLightNullFix LE (TorchLightNullFixLE.cpp) ---------------------------------------------------------------
void InstallTorchLightNullFix();
extern bool g_torchLightNullFixOn;
extern bool g_torchLightNullFixInstalled;
extern volatile LONG g_torchLightNullPrevented;

// --- LightDetail LE (LightDetailLE.cpp) ---------------------------------------------------------------------------
void InstallLightDetail();
extern bool g_lightDetailOn;
extern bool g_lightDetailInstalled;
extern volatile LONG64 g_ldCalls;
extern volatile LONG64 g_ldDeadCulled;
extern volatile LONG64 g_ldTransitions;

// --- SlowMotionLoadFix LE (SlowMotionLoadFixLE.cpp) ---------------------------------------------------------------
void InstallSlowMotionLoadFix();
extern bool g_slowMoLoadFixOn;
extern bool g_slowMoLoadFixInstalled;

// --- CellOffsetFast LE (CellOffsetFastLE.cpp) ---------------------------------------------------------------------
void InstallCellOffsetFast();
extern bool g_cellOffsetFastOn;
extern bool g_cellOffsetFastInstalled;
extern int  g_cellOffsetFastSites;
void RunCellOffsetGenerator();
extern bool g_cellOffsetGenOn;
extern int  g_cogEsps;
extern int  g_cogGenerated;
extern int  g_cogCells;

// --- SpellHitCrashFix LE (SpellHitCrashFixLE.cpp) -----------------------------------------------------------------
void InstallSpellHitCrashFix();
extern bool g_spellHitFixOn;
extern bool g_spellHitFixInstalled;
extern volatile LONG64 g_spellHitLockWaits;
extern volatile LONG   g_spellHitLockGaveUp;

// --- SpellEventDefer LE (SpellEventDeferLE.cpp) -------------------------------------------------------------------
void InstallSpellEventDefer();
void DrainDeferredSpellEvents();
extern bool g_spellEventDeferOn;
extern bool g_spellEventDeferInstalled;
extern volatile LONG64 g_spellEventDeferred;
extern volatile LONG64 g_spellEventDrained;

// --- BrokenPathFix LE (BrokenPathFixLE.cpp) -----------------------------------------------------------------------
void InstallBrokenPathFix();
extern bool g_brokenPathFixOn;
extern bool g_brokenPathFixInstalled;
extern volatile LONG g_brokenPathsAvoided;

// --- AnimEventGuard LE (AnimEventGuardLE.cpp) ---------------------------------------------------------------------
void InstallAnimEventGuard();
extern bool g_animEventGuardOn;
extern bool g_animEventGuardInstalled;
extern volatile LONG g_animEventCaught;


// --- Sequential Gameplay Activation Pipeline (Plugin.cpp) -----------------------------------------------------------
// Separates startup/load-time optimizations from gameplay-time features so gameplay modules
// activate sequentially AFTER save load stabilizes and the player starts moving.
enum GameplayStage : int {
    kStageNone          = 0,
    kStageFastShadows   = 1,
    kStageLightDetail   = 2,
    kStageCrowdOpt      = 3,
    kStageOverlayHelper = 4,
    kStageFastTextures  = 5,
    kStageSgsr          = 6,
    kStageStutter       = 7,
    kStageAll           = 7
};

void ResetGameplayActivationSequence(const char* reason);
void MarkPostLoadForGameplaySequence();
void TickGameplayActivationSequence();
bool IsGameplayStageActive(GameplayStage stage);
void InstallCellNullDataGuard();

extern bool g_deferredGameplayActivation;
extern uint32_t g_deferredStableMs;
extern uint32_t g_deferredStepMs;
extern volatile LONG g_gameplayStage;
extern bool g_cellNullGuardInstalled;
extern volatile LONG g_cellNullGuardHits;

}  // namespace ws
