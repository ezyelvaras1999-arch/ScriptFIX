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

// --- Open Papyrus Profiler adaptation (Profiler.cpp) --------------------------------------------------------------
constexpr int kMaxTopScripts = 15;
struct TopScriptInfo {
    char name[64];
    LONG64 slices;
    float totalMs;
    float sharePct;
    float slicesPerSec;
    float maxUs;
};

void InstallProfiler();
void ResetProfiler();
void RefreshProfilerSnapshot();
bool ExportProfilerCsv();

inline bool g_profilerInstalled = false;
inline volatile bool g_profilerOn = false;
inline volatile bool g_hudShowTopScripts = true;
inline volatile int g_hudTopScriptsCount = 5;
inline volatile bool g_profilerSortByMax = false;
inline TopScriptInfo g_topScripts[kMaxTopScripts] = {};
inline volatile int g_topScriptCount = 0;

// --- Main-thread DLL CPU sampling profiler (DllProfiler.cpp) ------------------------------------------------------
constexpr int kMaxTopDlls = 12;
struct TopDllInfo {
    char name[48];
    LONG64 hits;
    float sharePct;
};

void InstallDllProfiler();
void NotifyDllProfilerMainThread();
void ResetDllProfiler();
void RefreshDllProfilerSnapshot();

inline bool g_dllProfilerInstalled = false;
inline volatile bool g_dllProfilerOn = true;
inline volatile bool g_hudShowTopDlls = true;
inline volatile int g_hudTopDllsCount = 4;
inline TopDllInfo g_topDlls[kMaxTopDlls] = {};
inline volatile int g_topDllCount = 0;

// --- Independent HUD Monitor Settings -----------------------------------------------------------------------------
inline volatile bool g_hudEnabled = false;
inline volatile int g_hudX = -1;
inline volatile int g_hudY = 16;
inline volatile float g_hudScale = 1.0f;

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

// --- Stats (Plugin.cpp) -------------------------------------------------------------------------------------------
inline double g_msPerTick = 0;
inline volatile LONG64 g_rollCalls = 0, g_rollTicks = 0;
inline volatile LONG64 g_adaptiveCalls = 0, g_adaptiveTicks = 0;
inline volatile LONG64 g_unformatted = 0;
inline volatile LONG64 g_overlap = 0, g_frozen = 0;
inline volatile LONG64 g_ordered = 0, g_pended = 0;
inline volatile LONG64 g_refused[kTests] = {};

}  // namespace ws
