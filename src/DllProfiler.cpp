// Low-overhead main-thread DLL CPU sampling profiler for Skyrim LE 1.9.32.0 (32-bit x86).
// Samples the game's main/render thread EIP periodically and attributes CPU time to loaded DLL modules.
#include "Common.h"
#include <tlhelp32.h>
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace ws {
namespace {
constexpr int kMaxModules = 192;
constexpr int kMaxDllEntries = 128;

struct ModRange {
    uintptr_t base;
    uintptr_t end;
    char name[48];
};

struct DllEntry {
    char name[48];
    volatile LONG64 hits;
};

ModRange g_mods[kMaxModules] = {};
int g_modCount = 0;
DWORD g_lastModRefresh = 0;

DllEntry g_dllEntries[kMaxDllEntries] = {};
SRWLOCK g_dllLock = SRWLOCK_INIT;
HANDLE g_mainThread = nullptr;
DWORD g_mainTid = 0;
HANDLE g_samplerThread = nullptr;
volatile LONG g_stopSampler = 0;
volatile LONG64 g_totalHits = 0;
DWORD g_lastSnapMs = 0;

void RefreshModuleMap() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return;

    ModRange tmp[kMaxModules];
    int count = 0;
    MODULEENTRY32 me = {};
    me.dwSize = sizeof(me);
    if (Module32First(snap, &me)) {
        do {
            if (count >= kMaxModules) break;
            tmp[count].base = reinterpret_cast<uintptr_t>(me.modBaseAddr);
            tmp[count].end = tmp[count].base + static_cast<uintptr_t>(me.modBaseSize);
            strncpy_s(tmp[count].name, sizeof tmp[count].name, me.szModule, _TRUNCATE);
            ++count;
        } while (Module32Next(snap, &me));
    }
    CloseHandle(snap);

    std::sort(tmp, tmp + count, [](const ModRange& a, const ModRange& b) { return a.base < b.base; });
    AcquireSRWLockExclusive(&g_dllLock);
    memcpy(g_mods, tmp, sizeof(ModRange) * count);
    g_modCount = count;
    ReleaseSRWLockExclusive(&g_dllLock);
    g_lastModRefresh = GetTickCount();
}

bool LookupModule(uintptr_t addr, char* out, size_t cap) {
    int lo = 0, hi = g_modCount - 1;
    while (lo <= hi) {
        const int mid = (lo + hi) >> 1;
        if (addr < g_mods[mid].base) hi = mid - 1;
        else if (addr >= g_mods[mid].end) lo = mid + 1;
        else {
            strncpy_s(out, cap, g_mods[mid].name, _TRUNCATE);
            return true;
        }
    }
    return false;
}

void RecordDllHit(const char* name) {
    AcquireSRWLockExclusive(&g_dllLock);
    int empty = -1;
    for (int i = 0; i < kMaxDllEntries; ++i) {
        if (g_dllEntries[i].name[0] == 0) {
            if (empty < 0) empty = i;
            continue;
        }
        if (_stricmp(g_dllEntries[i].name, name) == 0) {
            g_dllEntries[i].hits += 1;
            g_totalHits += 1;
            ReleaseSRWLockExclusive(&g_dllLock);
            return;
        }
    }
    if (empty >= 0) {
        strncpy_s(g_dllEntries[empty].name, sizeof g_dllEntries[empty].name, name, _TRUNCATE);
        g_dllEntries[empty].hits = 1;
        g_totalHits += 1;
    }
    ReleaseSRWLockExclusive(&g_dllLock);
}

DWORD WINAPI SamplerLoop(void*) {
    while (InterlockedCompareExchange(&g_stopSampler, 0, 0) == 0) {
        Sleep(4);  // ~250 Hz sampling when active
        if (!g_dllProfilerOn || !g_mainThread) continue;

        const DWORD now = GetTickCount();
        if (g_modCount == 0 || (now - g_lastModRefresh) > 5000) RefreshModuleMap();

        if (SuspendThread(g_mainThread) == static_cast<DWORD>(-1)) continue;
        CONTEXT ctx = {};
        ctx.ContextFlags = CONTEXT_CONTROL;
        const BOOL ok = GetThreadContext(g_mainThread, &ctx);
        ResumeThread(g_mainThread);
        if (!ok) continue;

        char modName[48];
        bool found = false;
        AcquireSRWLockShared(&g_dllLock);
        found = LookupModule(static_cast<uintptr_t>(ctx.Eip), modName, sizeof modName);
        ReleaseSRWLockShared(&g_dllLock);
        if (found) RecordDllHit(modName);
        else RecordDllHit("(other/kernel)");
    }
    return 0;
}
}  // namespace

void NotifyDllProfilerMainThread() {
    if (InterlockedCompareExchangePointer(reinterpret_cast<PVOID volatile*>(&g_mainThread), nullptr, nullptr) != nullptr)
        return;
    const DWORD tid = GetCurrentThreadId();
    if (tid == 0) return;
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!h) return;
    if (InterlockedCompareExchangePointer(reinterpret_cast<PVOID volatile*>(&g_mainThread), h, nullptr) != nullptr) {
        CloseHandle(h);
        return;
    }
    g_mainTid = tid;
    Line("DllProfiler: captured main/render thread (tid=%lu)", static_cast<unsigned long>(tid));
}

void InstallDllProfiler() {
    g_dllProfilerOn = Ini("DllProfiler", 1) != 0;
    g_hudShowTopDlls = Ini("HudShowTopDlls", 1) != 0;
    int dn = static_cast<int>(Ini("HudTopDllsCount", 4));
    if (dn < 2) dn = 2;
    if (dn > kMaxTopDlls) dn = kMaxTopDlls;
    g_hudTopDllsCount = dn;
    RefreshModuleMap();
    if (!g_samplerThread) {
        g_samplerThread = CreateThread(nullptr, 0, &SamplerLoop, nullptr, 0, nullptr);
        if (g_samplerThread) {
            SetThreadPriority(g_samplerThread, THREAD_PRIORITY_BELOW_NORMAL);
            g_dllProfilerInstalled = true;
            Line("DllProfiler: ready (active=%d, hudTopDlls=%d)", g_dllProfilerOn ? 1 : 0, g_hudShowTopDlls ? 1 : 0);
        } else {
            Line("DllProfiler: CreateThread failed: off");
        }
    }
}

void ResetDllProfiler() {
    AcquireSRWLockExclusive(&g_dllLock);
    memset(g_dllEntries, 0, sizeof g_dllEntries);
    g_totalHits = 0;
    g_topDllCount = 0;
    ReleaseSRWLockExclusive(&g_dllLock);
}

void RefreshDllProfilerSnapshot() {
    const DWORD now = GetTickCount();
    if ((now - g_lastSnapMs) < 500) return;
    g_lastSnapMs = now;

    struct Temp { char name[48]; LONG64 hits; };
    Temp tmp[kMaxDllEntries];
    int count = 0;
    LONG64 total = 0;

    AcquireSRWLockShared(&g_dllLock);
    total = g_totalHits;
    for (int i = 0; i < kMaxDllEntries; ++i) {
        if (g_dllEntries[i].name[0] == 0 || g_dllEntries[i].hits <= 0) continue;
        strncpy_s(tmp[count].name, sizeof tmp[count].name, g_dllEntries[i].name, _TRUNCATE);
        tmp[count].hits = g_dllEntries[i].hits;
        ++count;
    }
    ReleaseSRWLockShared(&g_dllLock);

    std::sort(tmp, tmp + count, [](const Temp& a, const Temp& b) { return a.hits > b.hits; });
    const int n = count > kMaxTopDlls ? kMaxTopDlls : count;
    for (int i = 0; i < n; ++i) {
        strncpy_s(g_topDlls[i].name, sizeof g_topDlls[i].name, tmp[i].name, _TRUNCATE);
        g_topDlls[i].hits = tmp[i].hits;
        g_topDlls[i].sharePct = total > 0 ? static_cast<float>((static_cast<double>(tmp[i].hits) / static_cast<double>(total)) * 100.0) : 0.0f;
    }
    g_topDllCount = n;
}

}  // namespace ws
