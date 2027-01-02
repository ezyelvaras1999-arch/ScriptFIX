// StutterMitigationLE.cpp — Audited cell-transition & LOD stutter fixes for Skyrim LE 1.9.32.0.
// Ported from StutterFix v10 (pure MSVC x86, signature-verified before every write, zero CommonLib):
//   1. FastFabs      (0x00F531CC): finite double fld+fabs+ret, avoids FPU control-word churn.
//   2. SkipInexact   (0x00F601D9): bit-exact skip of CRT _INEXACT _matherr dispatch.
//   3. PaceLodBuild  (0x0062C079 / 0x0062A1FA / 0x0062A213): spreads dirty Terrain LOD build storms
//      across frames under LodBuildBudgetMs (zero visual/distance loss).
//   4. PacedCellUnload (0x0043E1C0, 13 verified call sites): queues exterior cell unloads and drains
//      under a per-frame time/count budget instead of purging up to 36 cells in one hitch.
//   5. EngineTweaks  (verified via SettingCollectionList::Get_Internal 0x005263E0 + exact name check).
#include "Common.h"
#include <cstdint>
#include <cstring>
#include <cstdlib>

namespace ws {

bool g_fastFabsOn = true;
bool g_skipInexactOn = true;
bool g_paceLodBuildOn = true;
bool g_pacedCellUnloadOn = false;
bool g_stutterEngineTweaksOn = true;

volatile LONG g_smFastFabsPatched = 0;
volatile LONG g_smSkipInexactPatched = 0;
volatile LONG g_smPaceLodPatched = 0;
volatile LONG g_smPacedUnloadPatched = 0;
volatile LONG g_smSkipInexactCount = 0;
volatile LONG g_smLodDeferred = 0;
volatile LONG g_smLodRequeues = 0;
volatile LONG g_smUnloadQueued = 0;
volatile LONG g_smUnloadDrained = 0;
volatile LONG g_smUnloadPeak = 0;

namespace {

constexpr uintptr_t kBase = 0x00400000;
inline uintptr_t Va(uintptr_t va) { return g_exe + (va - kBase); }

// Verified TESV.exe 1.9.32.0 addresses
constexpr uintptr_t kVaTextBegin        = 0x00401000;
constexpr uintptr_t kVaTextEnd          = 0x0106A31A;
constexpr uintptr_t kVaReleaseCell      = 0x0043E1C0;
constexpr uintptr_t kVaCellMgrRef       = 0x012E2CB8;
constexpr uintptr_t kVaIniCollection    = 0x01B97F14;
constexpr uintptr_t kVaIniPrefColl      = 0x01B8FAF8;
constexpr uintptr_t kVaSettingGetInt    = 0x005263E0;

constexpr uintptr_t kVaFastFabs         = 0x00F531CC;
constexpr uintptr_t kVaSkipInexact      = 0x00F601D9;
constexpr uintptr_t kVaF600C7           = 0x00F600C7;

constexpr uintptr_t kVaLodBuildTarget   = 0x00623F00;
constexpr uintptr_t kVaLodUpdateTarget  = 0x006295F0;
constexpr uintptr_t kVaDirtyTrimTarget  = 0x00629580;
constexpr uintptr_t kVaLodSkipTarget    = 0x0062C181;
constexpr uintptr_t kVaLodBuildSite     = 0x0062C079;
constexpr uintptr_t kVaLodDirtyUpdSite  = 0x0062A1FA;
constexpr uintptr_t kVaLodDirtyTrimSite = 0x0062A213;

constexpr int kExpectedUnloadSites = 13;

// Shared state accessed by naked ASM detours
volatile LONG g_asmFastFabsOn    = 0;
volatile LONG g_asmSkipInexactOn = 0;
void* g_fastFabsResume           = nullptr;
void* g_f600c7Addr               = nullptr;
void* g_inexactContAddr          = nullptr;
void* g_lodSkipTarget            = nullptr;

// QPC helpers
double g_smMsPerTick = 0.0;
volatile LONG g_presentFrameSeq = 0;

// LOD build pacing state
using LodObjFn    = void(__thiscall*)(void*);
using LodUpdateFn = void(__thiscall*)(void*, void*, void*, void*, int);
using DirtyTrimFn = void(__thiscall*)(void*, int);

LodObjFn    g_origLodBuild  = nullptr;
LodUpdateFn g_origLodUpdate = nullptr;
DirtyTrimFn g_origDirtyTrim = nullptr;

float g_lodBuildBudgetMs = 2.0f;
LONG  g_lodBudgetFrame = -1;
LONGLONG g_lodBudgetFallbackTick = 0;
float g_lodBudgetUsedMs = 0.0f;
volatile LONG g_inDirtyLodUpdate = 0;
volatile LONG g_anyDirtyDeferred = 0;
LONG g_dirtyCallDeferred = 0;

// Paced cell unload state
using ReleaseCellFn = void(__thiscall*)(void* mgr, void* cell);
ReleaseCellFn g_origReleaseCell = nullptr;

struct UnloadEntry {
    void* mgr;
    void* cell;
};

CRITICAL_SECTION g_qLock;
bool g_qLockInit = false;
UnloadEntry* g_queue = nullptr;
int g_qCap = 512;
int g_qHead = 0;
int g_qTail = 0;
int g_qCount = 0;
float g_unloadBudgetMs = 2.5f;
int g_maxUnloadsPerFrame = 3;
int g_burstQueueThreshold = 16;
float g_burstBudgetMs = 8.0f;
int g_burstMaxUnloads = 16;

// Runtime settings helper
struct TesvSetting {
    void* vtbl;
    union { int32_t s32; float f32; uint8_t u8; } data;
    char* name;
};
using SettingGetFn = bool(__thiscall*)(void* coll, const char* name, TesvSetting** out);

bool SafeReadable(const void* p, size_t len) {
    if (!p) return false;
    __try {
        volatile uint8_t b = 0;
        const auto* u = static_cast<const uint8_t*>(p);
        b = u[0];
        if (len > 1) b = u[len - 1];
        (void)b;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool VerifyBytes(uintptr_t addr, const uint8_t* sig, size_t len) {
    if (!SafeReadable(reinterpret_cast<const void*>(addr), len)) return false;
    return std::memcmp(reinterpret_cast<const void*>(addr), sig, len) == 0;
}

bool PatchBytesSafe(uintptr_t addr, const void* data, size_t len) {
    DWORD old = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(addr), len, PAGE_EXECUTE_READWRITE, &old))
        return false;
    std::memcpy(reinterpret_cast<void*>(addr), data, len);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(addr), len);
    VirtualProtect(reinterpret_cast<void*>(addr), len, old, &old);
    return true;
}

bool PatchCallRel32(uintptr_t site, uintptr_t expectedTargetVa, void* newFn, const char* name) {
    uint8_t hdr[5] = {};
    if (!SafeReadable(reinterpret_cast<const void*>(site), 5)) return false;
    std::memcpy(hdr, reinterpret_cast<const void*>(site), 5);
    if (hdr[0] != 0xE8) {
        Line("[StutterFix] %s not a CALL at RVA=0x%08X (op=%02X)", name, static_cast<unsigned>(site - g_exe), hdr[0]);
        return false;
    }
    int32_t rel = 0;
    std::memcpy(&rel, hdr + 1, 4);
    const uintptr_t target = static_cast<uintptr_t>(static_cast<intptr_t>(site + 5) + rel);
    if (target != Va(expectedTargetVa)) {
        Line("[StutterFix] %s target mismatch (got RVA=0x%08X, expected VA=0x%08X)",
             name, static_cast<unsigned>(target - g_exe), static_cast<unsigned>(expectedTargetVa));
        return false;
    }
    const int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(newFn) - (site + 5));
    uint8_t patch[5] = { 0xE8, 0, 0, 0, 0 };
    std::memcpy(patch + 1, &newRel, 4);
    return PatchBytesSafe(site, patch, 5);
}

bool PatchJmpRel32(uintptr_t target, const uint8_t* sig, size_t len, void* detour, const char* name) {
    if (!VerifyBytes(target, sig, len)) {
        Line("[StutterFix] signature mismatch at %s (RVA=0x%08X)", name, static_cast<unsigned>(target - g_exe));
        return false;
    }
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(detour) - (target + 5));
    uint8_t patch[8];
    std::memset(patch, 0x90, sizeof(patch));
    patch[0] = 0xE9;
    std::memcpy(patch + 1, &rel, 4);
    return PatchBytesSafe(target, patch, len);
}

// ---- 1. FastFabs (0x00F531CC) ---------------------------------------------
// Prologue (6 bytes): 8B FF 55 8B EC 51
__declspec(naked) void Detour_FastFabs() {
    __asm {
        mov ecx, g_asmFastFabsOn
        test ecx, ecx
        je fallback
        mov ecx, dword ptr [esp + 8]
        and ecx, 0x7FF00000
        cmp ecx, 0x7FF00000
        je fallback
        fld qword ptr [esp + 4]
        fabs
        ret
    fallback:
        mov edi, edi
        push ebp
        mov ebp, esp
        push ecx
        jmp dword ptr [g_fastFabsResume]
    }
}

// ---- 2. SkipInexact (0x00F601D9) ------------------------------------------
// Bytes (5 bytes): E8 E9 FE FF FF (call 0x00F600C7)
__declspec(naked) void Detour_SkipInexact() {
    __asm {
        cmp g_asmSkipInexactOn, 0
        jne fast_path
        push dword ptr [g_inexactContAddr]
        jmp dword ptr [g_f600c7Addr]
    fast_path:
        sub esp, 12
        fstp qword ptr [esp]
        fld qword ptr [esp]
        cmp word ptr [esp + 12], 0x27F
        je skip_cw
        fldcw word ptr [esp + 12]
    skip_cw:
        add esp, 12
        pop edx
        inc dword ptr [g_smSkipInexactCount]
        ret
    }
}

// ---- 3. PaceLodBuild (0x0062C079 / 0x0062A1FA / 0x0062A213) ---------------
int __cdecl LodBuildGate(void* self) {
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);

    const LONG frame = InterlockedCompareExchange(&g_presentFrameSeq, 0, 0);
    if (frame != g_lodBudgetFrame) {
        g_lodBudgetFrame = frame;
        g_lodBudgetUsedMs = 0.0f;
        g_lodBudgetFallbackTick = t0.QuadPart;
    } else if (frame == 0 && g_smMsPerTick > 0.0 &&
               (g_lodBudgetFallbackTick == 0 ||
                static_cast<double>(t0.QuadPart - g_lodBudgetFallbackTick) * g_smMsPerTick >= 4.0)) {
        g_lodBudgetUsedMs = 0.0f;
        g_lodBudgetFallbackTick = t0.QuadPart;
    }

    const bool inDirty = (InterlockedCompareExchange(&g_inDirtyLodUpdate, 0, 0) != 0);
    if (g_paceLodBuildOn && IsGameplayStageActive(kStageStutter) && inDirty && g_lodBudgetUsedMs >= g_lodBuildBudgetMs) {
        g_dirtyCallDeferred = 1;
        InterlockedIncrement(&g_smLodDeferred);
        return 0;
    }
    if (!g_origLodBuild) return 0;
    g_origLodBuild(self);
    if (g_paceLodBuildOn && g_smMsPerTick > 0.0) {
        LARGE_INTEGER t1;
        QueryPerformanceCounter(&t1);
        g_lodBudgetUsedMs += static_cast<float>(static_cast<double>(t1.QuadPart - t0.QuadPart) * g_smMsPerTick);
    }
    return 1;
}

__declspec(naked) void Detour_LodBuildCall() {
    __asm {
        push ecx
        call LodBuildGate
        add esp, 4
        test eax, eax
        jne cont
        add esp, 4
        jmp dword ptr [g_lodSkipTarget]
    cont:
        ret
    }
}

void __fastcall Hook_DirtyLodUpdate(void* self, void* /*edx*/, void* node, void* a1, void* a2, int flag) {
    if (!g_origLodUpdate) return;
    g_dirtyCallDeferred = 0;
    InterlockedExchange(&g_inDirtyLodUpdate, 1);
    g_origLodUpdate(self, node, a1, a2, flag);
    InterlockedExchange(&g_inDirtyLodUpdate, 0);
    if (g_dirtyCallDeferred) {
        if (node && SafeReadable(static_cast<const uint8_t*>(node) + 0x20, 4)) {
            __try {
                *reinterpret_cast<volatile uint32_t*>(static_cast<uint8_t*>(node) + 0x20) |= 0x1000u;
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        InterlockedIncrement(&g_smLodRequeues);
        InterlockedExchange(&g_anyDirtyDeferred, 1);
        g_dirtyCallDeferred = 0;
    }
}

void __fastcall Hook_DirtyLodTrim(void* vec, void* /*edx*/, int freeIfBig) {
    if (InterlockedCompareExchange(&g_anyDirtyDeferred, 0, 0) != 0)
        return;
    if (g_origDirtyTrim) g_origDirtyTrim(vec, freeIfBig);
}

// ---- 4. PacedCellUnload (0x0043E1C0, 13 call sites) -----------------------
int QueueDepth() {
    if (!g_qLockInit) return 0;
    EnterCriticalSection(&g_qLock);
    const int d = g_qCount;
    LeaveCriticalSection(&g_qLock);
    return d;
}

void QueueCellForUnload(void* mgr, void* cell) {
    if (!cell || !g_origReleaseCell) return;
    if (!g_pacedCellUnloadOn || !IsGameplayStageActive(kStageStutter) || !g_queue || !g_qLockInit) {
        g_origReleaseCell(mgr, cell);
        return;
    }
    EnterCriticalSection(&g_qLock);
    if (g_qCount >= g_qCap) {
        LeaveCriticalSection(&g_qLock);
        g_origReleaseCell(mgr, cell);
        return;
    }
    for (int i = 0; i < g_qCount; ++i) {
        const int idx = (g_qHead + i) % g_qCap;
        if (g_queue[idx].cell == cell) {
            LeaveCriticalSection(&g_qLock);
            return;
        }
    }
    g_queue[g_qTail].mgr = mgr;
    g_queue[g_qTail].cell = cell;
    g_qTail = (g_qTail + 1) % g_qCap;
    ++g_qCount;
    if (g_qCount > g_smUnloadPeak) g_smUnloadPeak = g_qCount;
    LeaveCriticalSection(&g_qLock);
    InterlockedIncrement(&g_smUnloadQueued);
}

void __fastcall Hook_ReleaseCell(void* mgr, void* /*edx*/, void* cell) {
    QueueCellForUnload(mgr, cell);
}

int DrainUnloadQueue(bool flush) {
    if (!g_origReleaseCell || !g_queue || !g_qLockInit) return 0;
    const int depth = QueueDepth();
    if (depth <= 0) return 0;

    // Adaptive cell-unload budget: drain faster when the player moves at high speed so queues never stall.
    const float spd = g_crowdPlayerSpeed;
    int dynThreshold = g_burstQueueThreshold;
    int dynMaxCount = g_maxUnloadsPerFrame;
    float dynBudgetMs = g_unloadBudgetMs;
    if (spd >= 700.0f) {
        dynThreshold = 4;
        dynMaxCount = 10;
        if (dynBudgetMs < 6.0f) dynBudgetMs = 6.0f;
    } else if (spd >= 480.0f) {
        dynThreshold = 8;
        dynMaxCount = 6;
        if (dynBudgetMs < 4.0f) dynBudgetMs = 4.0f;
    }
    const int budgetCount = flush ? depth
        : (depth >= dynThreshold ? g_burstMaxUnloads : dynMaxCount);
    const float budgetMs = flush ? 1e9f
        : (depth >= dynThreshold ? g_burstBudgetMs : dynBudgetMs);

    LARGE_INTEGER start;
    QueryPerformanceCounter(&start);
    int drained = 0;
    while (drained < budgetCount) {
        UnloadEntry e{};
        EnterCriticalSection(&g_qLock);
        if (g_qCount == 0) {
            LeaveCriticalSection(&g_qLock);
            break;
        }
        e = g_queue[g_qHead];
        g_qHead = (g_qHead + 1) % g_qCap;
        --g_qCount;
        LeaveCriticalSection(&g_qLock);

        __try {
            g_origReleaseCell(e.mgr, e.cell);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        ++drained;

        if (!flush && g_smMsPerTick > 0.0) {
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            const float elapsed = static_cast<float>(static_cast<double>(now.QuadPart - start.QuadPart) * g_smMsPerTick);
            if (elapsed >= budgetMs) break;
        }
    }
    if (drained > 0) InterlockedExchangeAdd(&g_smUnloadDrained, drained);
    return drained;
}

bool InstallPacedCellUnloadInternal() {
    static const uint8_t kPrologue[] = { 0x56, 0x8B, 0x74, 0x24, 0x08, 0x85, 0xF6, 0x0F, 0x84 };
    if (!VerifyBytes(Va(kVaReleaseCell), kPrologue, sizeof(kPrologue))) {
        Line("[StutterFix] PacedCellUnload: 0x0043E1C0 signature mismatch -> disabled");
        return false;
    }
    if (!SafeReadable(reinterpret_cast<const void*>(Va(kVaCellMgrRef)), 4)) {
        Line("[StutterFix] PacedCellUnload: cell manager pointer unreadable -> disabled");
        return false;
    }

    static const uint8_t kPrefix[] = { 0x8B, 0x0D, 0xB8, 0x2C, 0x2E, 0x01 };
    static const uint8_t kPushes[] = { 0x50, 0x52, 0x53, 0x55, 0x56, 0x57 };
    const uintptr_t target = Va(kVaReleaseCell);
    const uintptr_t begin = Va(kVaTextBegin);
    const uintptr_t end = Va(kVaTextEnd);
    if (!SafeReadable(reinterpret_cast<const void*>(begin), 16) ||
        !SafeReadable(reinterpret_cast<const void*>(end - 16), 16)) {
        Line("[StutterFix] PacedCellUnload: .text unreadable -> disabled");
        return false;
    }

    uintptr_t sites[32] = {};
    int found = 0;
    for (uintptr_t p = begin; p + 12 <= end; ++p) {
        if (*reinterpret_cast<const uint8_t*>(p) != kPrefix[0] ||
            std::memcmp(reinterpret_cast<const void*>(p), kPrefix, sizeof(kPrefix)) != 0)
            continue;
        const uint8_t pushOp = *reinterpret_cast<const uint8_t*>(p + 6);
        bool okPush = false;
        for (int k = 0; k < 6; ++k) {
            if (pushOp == kPushes[k]) { okPush = true; break; }
        }
        if (!okPush || *reinterpret_cast<const uint8_t*>(p + 7) != 0xE8) continue;
        int32_t rel = 0;
        std::memcpy(&rel, reinterpret_cast<const void*>(p + 8), 4);
        const uintptr_t callAddr = p + 7;
        const uintptr_t callTarget = static_cast<uintptr_t>(static_cast<intptr_t>(callAddr + 5) + rel);
        if (callTarget != target) continue;
        if (found < 32) sites[found++] = callAddr;
    }

    if (found != kExpectedUnloadSites) {
        Line("[StutterFix] PacedCellUnload: found %d/%d call sites -> disabled", found, kExpectedUnloadSites);
        return false;
    }

    g_queue = static_cast<UnloadEntry*>(std::calloc(g_qCap, sizeof(UnloadEntry)));
    if (!g_queue) return false;
    if (!g_qLockInit) {
        InitializeCriticalSection(&g_qLock);
        g_qLockInit = true;
    }
    g_origReleaseCell = reinterpret_cast<ReleaseCellFn>(target);

    int patched = 0;
    for (int i = 0; i < found; ++i) {
        const uintptr_t callAddr = sites[i];
        const int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&Hook_ReleaseCell) - (callAddr + 5));
        if (PatchBytesSafe(callAddr + 1, &newRel, 4)) ++patched;
    }
    Line("[StutterFix] PacedCellUnload LIVE (%d/%d sites, budget=%.1fms/%d per frame)",
         patched, kExpectedUnloadSites, g_unloadBudgetMs, g_maxUnloadsPerFrame);
    return patched == kExpectedUnloadSites;
}

// ---- 5. Verified EngineTweaks (runtime Setting objects) -------------------
void ApplyStutterEngineTweaks() {
    if (!g_stutterEngineTweaksOn) return;
    static const char* kKeys[] = {
        "bUseThreadedParticleSystem:General",
        "bUseThreadedMorpher:General",
        "bLoadBackgroundFaceGen:BackgroundLoad",
        "bBackgroundLoadLipFiles:BackgroundLoad",
        "bSelectivePurgeUnusedOnFastTravel:BackgroundLoad",
    };
    if (!SafeReadable(reinterpret_cast<const void*>(Va(kVaIniCollection)), 4)) return;
    auto* iniPtr = reinterpret_cast<void**>(Va(kVaIniCollection));
    auto* prefPtr = reinterpret_cast<void**>(Va(kVaIniPrefColl));
    auto getFn = reinterpret_cast<SettingGetFn>(Va(kVaSettingGetInt));
    if (!getFn) return;

    int applied = 0;
    for (const char* key : kKeys) {
        TesvSetting* s = nullptr;
        __try {
            if (iniPtr && *iniPtr) getFn(*iniPtr, key, &s);
            if (!s && prefPtr && *prefPtr) getFn(*prefPtr, key, &s);
            if (s && s->name && std::strcmp(s->name, key) == 0 && s->name[0] == 'b') {
                if (s->data.s32 != 1) {
                    InterlockedExchange(reinterpret_cast<volatile LONG*>(&s->data.s32), 1);
                }
                ++applied;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    Line("[StutterFix] EngineTweaks verified (%d/%d)", applied, static_cast<int>(sizeof(kKeys) / sizeof(kKeys[0])));
}

}  // namespace

void InstallStutterMitigation() {
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    g_smMsPerTick = (freq.QuadPart > 0) ? (1000.0 / static_cast<double>(freq.QuadPart)) : 0.0;

    g_fastFabsOn = Ini("FastFabs", 1) != 0;
    g_skipInexactOn = Ini("SkipInexact", 1) != 0;
    g_paceLodBuildOn = Ini("PaceLodBuild", 1) != 0;
    g_pacedCellUnloadOn = Ini("PacedCellUnload", 0) != 0;
    g_stutterEngineTweaksOn = Ini("StutterEngineTweaks", 1) != 0;
    g_lodBuildBudgetMs = IniFloat("LodBuildBudgetMs", 2.0f);
    if (g_lodBuildBudgetMs < 0.2f || g_lodBuildBudgetMs > 20.0f) g_lodBuildBudgetMs = 2.0f;
    g_unloadBudgetMs = IniFloat("CellUnloadBudgetMs", 2.5f);
    if (g_unloadBudgetMs < 0.2f || g_unloadBudgetMs > 20.0f) g_unloadBudgetMs = 2.5f;

    g_asmFastFabsOn = (g_fastFabsOn && IsGameplayStageActive(kStageStutter)) ? 1 : 0;
    g_asmSkipInexactOn = (g_skipInexactOn && IsGameplayStageActive(kStageStutter)) ? 1 : 0;

    // 1. FastFabs
    if (g_fastFabsOn) {
        static const uint8_t kSigFabs[6] = { 0x8B, 0xFF, 0x55, 0x8B, 0xEC, 0x51 };
        g_fastFabsResume = reinterpret_cast<void*>(Va(kVaFastFabs) + 6);
        if (PatchJmpRel32(Va(kVaFastFabs), kSigFabs, 6, reinterpret_cast<void*>(&Detour_FastFabs), "FastFabs"))
            InterlockedExchange(&g_smFastFabsPatched, 1);
    }

    // 2. SkipInexact
    if (g_skipInexactOn) {
        static const uint8_t kSigInexact[5] = { 0xE8, 0xE9, 0xFE, 0xFF, 0xFF };
        g_f600c7Addr = reinterpret_cast<void*>(Va(kVaF600C7));
        g_inexactContAddr = reinterpret_cast<void*>(Va(kVaSkipInexact) + 5);
        if (PatchJmpRel32(Va(kVaSkipInexact), kSigInexact, 5, reinterpret_cast<void*>(&Detour_SkipInexact), "SkipInexact"))
            InterlockedExchange(&g_smSkipInexactPatched, 1);
    }

    // 3. PaceLodBuild
    if (g_paceLodBuildOn) {
        g_origLodBuild  = reinterpret_cast<LodObjFn>(Va(kVaLodBuildTarget));
        g_origLodUpdate = reinterpret_cast<LodUpdateFn>(Va(kVaLodUpdateTarget));
        g_origDirtyTrim = reinterpret_cast<DirtyTrimFn>(Va(kVaDirtyTrimTarget));
        g_lodSkipTarget = reinterpret_cast<void*>(Va(kVaLodSkipTarget));
        const bool a = PatchCallRel32(Va(kVaLodBuildSite), kVaLodBuildTarget, reinterpret_cast<void*>(&Detour_LodBuildCall), "lodBuild@62C079");
        const bool b = PatchCallRel32(Va(kVaLodDirtyUpdSite), kVaLodUpdateTarget, reinterpret_cast<void*>(&Hook_DirtyLodUpdate), "lodDirtyUpd@62A1FA");
        const bool c = PatchCallRel32(Va(kVaLodDirtyTrimSite), kVaDirtyTrimTarget, reinterpret_cast<void*>(&Hook_DirtyLodTrim), "lodDirtyTrim@62A213");
        if (a && b && c) InterlockedExchange(&g_smPaceLodPatched, 1);
        Line("[StutterFix] PaceLodBuild (%d%d%d budget=%.1fms)", a ? 1 : 0, b ? 1 : 0, c ? 1 : 0, g_lodBuildBudgetMs);
    }

    // 4. PacedCellUnload
    if (g_pacedCellUnloadOn) {
        if (InstallPacedCellUnloadInternal()) InterlockedExchange(&g_smPacedUnloadPatched, 1);
    }

    // 5. Verified EngineTweaks
    ApplyStutterEngineTweaks();

    Line("[StutterFix] Summary fabs=%d inexact=%d paceLod=%d pacedUnload=%d",
         g_smFastFabsPatched, g_smSkipInexactPatched, g_smPaceLodPatched, g_smPacedUnloadPatched);
}

void OnStutterFrameTick() {
    InterlockedIncrement(&g_presentFrameSeq);
    const bool stageReady = IsGameplayStageActive(kStageStutter);
    g_asmFastFabsOn = (g_fastFabsOn && stageReady) ? 1 : 0;
    g_asmSkipInexactOn = (g_skipInexactOn && stageReady) ? 1 : 0;
    if (g_smPacedUnloadPatched && stageReady) {
        DrainUnloadQueue(false);
    }
}

void FlushPacedCellUnload(const char* why) {
    if (!g_smPacedUnloadPatched) return;
    const int n = QueueDepth();
    if (n <= 0) return;
    const int drained = DrainUnloadQueue(true);
    Line("[StutterFix] Flushed %d/%d queued cell unloads (%s)", drained, n, why ? why : "reset");
}

}  // namespace ws
