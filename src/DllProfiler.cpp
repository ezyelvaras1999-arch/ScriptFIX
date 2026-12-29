// Low-overhead main-thread DLL CPU, Blame (stack walk), Hitch-only & Frame Timeline profiler for Skyrim LE (32-bit x86).
#include "Common.h"
#include <tlhelp32.h>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace ws {
namespace {
constexpr int kMaxModules = 192;
constexpr int kMaxDllEntries = kMaxAllDlls;
constexpr const char* kBucketNames[kDllBuckets] = {"TESV Engine", "SKSE / Mods", "Render / D3D9", "Driver GPU", "Wait / Kernel"};

struct ModRange {
    uintptr_t base;
    uintptr_t end;
    uint8_t bucket;
    char name[48];
};

struct DllEntry {
    char name[48];
    uint8_t bucket;
    LONG64 hits;
    LONG64 blameHits;
    LONG64 hitchHits;
    LONG64 blameHitchHits;
    bool calm;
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

LONG64 g_totalHits = 0;
LONG64 g_totalBlameHits = 0;
LONG64 g_totalHitchHits = 0;
LONG64 g_totalBlameHitchHits = 0;
DWORD g_lastSnapMs = 0;
DWORD g_lastCalmCheckMs = 0;

using NtQueryInformationThreadFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
NtQueryInformationThreadFn g_ntQueryThread = nullptr;

int LookupModuleIdxLocked(uintptr_t addr);

void UpdateCalmWorkerThreads() {
    if (!g_ntQueryThread) {
        if (HMODULE ntdll = GetModuleHandleA("ntdll.dll")) {
            g_ntQueryThread = reinterpret_cast<NtQueryInformationThreadFn>(
                GetProcAddress(ntdll, "NtQueryInformationThread"));
        }
        if (!g_ntQueryThread) return;
    }

    const DWORD pid = GetCurrentProcessId();
    const DWORD selfTid = GetCurrentThreadId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;

    LONG calmed = 0;
    THREADENTRY32 te = {};
    te.dwSize = sizeof(te);
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid) continue;
            if (te.th32ThreadID == g_mainTid || te.th32ThreadID == selfTid) continue;

            HANDLE th = OpenThread(THREAD_QUERY_INFORMATION | THREAD_SET_INFORMATION, FALSE, te.th32ThreadID);
            if (!th) continue;

            uintptr_t startAddr = 0;
            LONG status = g_ntQueryThread(th, 9 /*ThreadQuerySetWin32StartAddress*/, &startAddr, sizeof(startAddr), nullptr);
            if (status == 0 && startAddr != 0) {
                char modName[48] = "";
                bool isCalmMod = false;
                AcquireSRWLockShared(&g_dllLock);
                const int mi = LookupModuleIdxLocked(startAddr);
                if (mi >= 0 && g_mods[mi].bucket == 1) {
                    strncpy_s(modName, sizeof modName, g_mods[mi].name, _TRUNCATE);
                    for (int i = 0; i < kMaxDllEntries; ++i) {
                        if (g_dllEntries[i].name[0] && _stricmp(g_dllEntries[i].name, modName) == 0) {
                            isCalmMod = g_dllEntries[i].calm;
                            break;
                        }
                    }
                }
                ReleaseSRWLockShared(&g_dllLock);

                if (modName[0] != 0) {
                    const int curPrio = GetThreadPriority(th);
                    if (g_calmModeOn && isCalmMod) {
                        if (curPrio > THREAD_PRIORITY_BELOW_NORMAL)
                            SetThreadPriority(th, THREAD_PRIORITY_BELOW_NORMAL);
                        ++calmed;
                    } else if (!isCalmMod && curPrio == THREAD_PRIORITY_BELOW_NORMAL) {
                        SetThreadPriority(th, THREAD_PRIORITY_NORMAL);
                    }
                }
            }
            CloseHandle(th);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    g_calmThreadsCount = calmed;
}

// Frame timeline ring
SRWLOCK g_frameLock = SRWLOCK_INIT;
float g_frameRing[kFrameHistory] = {};
int g_frameHead = 0;
int g_frameCount = 0;
volatile float g_lastFrameMs = 16.67f;
volatile LONG g_hitchCount = 0;
DWORD g_lastHitchLogMs = 0;
DWORD g_lastQueueLogMs = 0;
volatile DWORD g_lastHeartbeatTick = 0;
volatile LONG g_hangDumped = 0;

// Real-Time Log ring
SRWLOCK g_logLock = SRWLOCK_INIT;
LogEvent g_logRing[kMaxLogEvents] = {};
int g_logHead = 0;
int g_logCount = 0;

bool StartsWithI(const char* s, const char* prefix) {
    while (*prefix) {
        char a = *s++, b = *prefix++;
        if (a >= 'A' && a <= 'Z') a += 32;
        if (b >= 'A' && b <= 'Z') b += 32;
        if (a != b) return false;
    }
    return true;
}

bool ContainsI(const char* s, const char* sub) {
    if (!s || !sub || !*sub) return false;
    for (const char* p = s; *p; ++p) {
        const char* a = p;
        const char* b = sub;
        while (*a && *b) {
            char ca = *a, cb = *b;
            if (ca >= 'A' && ca <= 'Z') ca += 32;
            if (cb >= 'A' && cb <= 'Z') cb += 32;
            if (ca != cb) break;
            ++a;
            ++b;
        }
        if (!*b) return true;
    }
    return false;
}

uint8_t ClassifyModule(const char* name, const char* fullPath) {
    if (StartsWithI(name, "tesv.exe") || StartsWithI(name, "skyrim")) return 0;  // TESV Engine
    if (StartsWithI(name, "d3d9") || StartsWithI(name, "d3dx9") || StartsWithI(name, "d3dcompiler") ||
        StartsWithI(name, "dxgi") || StartsWithI(name, "dxcore") ||
        StartsWithI(name, "enb") || StartsWithI(name, "reshade") || StartsWithI(name, "sweetfx"))
        return 2;  // Render / D3D9 / ENB
    if (StartsWithI(name, "nvd3dum") || StartsWithI(name, "nvapi") || StartsWithI(name, "nvwgf2um") ||
        StartsWithI(name, "atidxx") || StartsWithI(name, "aticfx") || StartsWithI(name, "atiumd") ||
        StartsWithI(name, "igdum") || StartsWithI(name, "igd10") || StartsWithI(name, "opengl32"))
        return 3;  // Driver GPU
    if (fullPath && (ContainsI(fullPath, "\\skse\\plugins\\") || ContainsI(fullPath, "/skse/plugins/")))
        return 1;  // SKSE / Mods (guaranteed plugin path)
    if (StartsWithI(name, "ntdll") || StartsWithI(name, "kernel32") || StartsWithI(name, "kernelbase") ||
        StartsWithI(name, "win32u") || StartsWithI(name, "user32") || StartsWithI(name, "gdi32") ||
        StartsWithI(name, "ucrtbase") || StartsWithI(name, "msvcrt") || StartsWithI(name, "msvcp") ||
        StartsWithI(name, "msvcr") || StartsWithI(name, "vcruntime") || StartsWithI(name, "combase") ||
        StartsWithI(name, "ole32") || StartsWithI(name, "oleaut32") || StartsWithI(name, "advapi32") ||
        StartsWithI(name, "shell32") || StartsWithI(name, "shlwapi") || StartsWithI(name, "rpcrt4") ||
        StartsWithI(name, "sechost") || StartsWithI(name, "bcrypt") || StartsWithI(name, "crypt32") ||
        StartsWithI(name, "ws2_32") || StartsWithI(name, "winmm") || StartsWithI(name, "dsound") ||
        StartsWithI(name, "xaudio") || StartsWithI(name, "x3daudio") || StartsWithI(name, "dinput") ||
        StartsWithI(name, "xinput") || StartsWithI(name, "imm32") || StartsWithI(name, "msctf") ||
        StartsWithI(name, "dbghelp") || StartsWithI(name, "version") || StartsWithI(name, "setupapi") ||
        StartsWithI(name, "cfgmgr32") || StartsWithI(name, "psapi") || StartsWithI(name, "powrprof") ||
        StartsWithI(name, "steam_api") || StartsWithI(name, "binkw32") || StartsWithI(name, "api-ms-") ||
        StartsWithI(name, "ext-ms-") || StartsWithI(name, "wow64") || StartsWithI(name, "mmdevapi") ||
        StartsWithI(name, "audioses") || StartsWithI(name, "avrt") || StartsWithI(name, "hid"))
        return 4;  // Wait / Kernel / System
    return 1;      // SKSE / Mods
}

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
            tmp[count].bucket = ClassifyModule(tmp[count].name, me.szExePath);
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

int LookupModuleIdxLocked(uintptr_t addr) {
    int lo = 0, hi = g_modCount - 1;
    while (lo <= hi) {
        const int mid = (lo + hi) >> 1;
        if (addr < g_mods[mid].base) hi = mid - 1;
        else if (addr >= g_mods[mid].end) lo = mid + 1;
        else return mid;
    }
    return -1;
}

DllEntry* FindOrAddDllLocked(const char* name, uint8_t bucket) {
    int empty = -1;
    for (int i = 0; i < kMaxDllEntries; ++i) {
        if (g_dllEntries[i].name[0] == 0) {
            if (empty < 0) empty = i;
            continue;
        }
        if (_stricmp(g_dllEntries[i].name, name) == 0) return &g_dllEntries[i];
    }
    if (empty >= 0) {
        DllEntry& e = g_dllEntries[empty];
        memset(&e, 0, sizeof e);
        strncpy_s(e.name, sizeof e.name, name, _TRUNCATE);
        e.bucket = bucket;
        return &e;
    }
    return nullptr;
}

void SafeSampleStack(const CONTEXT& ctx, uintptr_t* addrs, int& outCount) {
    outCount = 0;
    addrs[outCount++] = static_cast<uintptr_t>(ctx.Eip);
    const uintptr_t sp = static_cast<uintptr_t>(ctx.Esp);
    uintptr_t bp = static_cast<uintptr_t>(ctx.Ebp);
    __try {
        // Walk EBP frame chain first (cleanest blame attribution)
        for (int i = 0; i < 14 && outCount < 16; ++i) {
            if (bp < sp || bp > sp + 0x20000 || (bp & 3) != 0) break;
            const uintptr_t nextBp = *reinterpret_cast<const uintptr_t*>(bp);
            const uintptr_t retAddr = *reinterpret_cast<const uintptr_t*>(bp + 4);
            if (retAddr < 0x10000) break;
            addrs[outCount++] = retAddr;
            if (nextBp <= bp) break;
            bp = nextBp;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void DumpHangStack(DWORD idleMs) {
    RefreshModuleMap();
    if (SuspendThread(g_mainThread) == static_cast<DWORD>(-1)) return;
    CONTEXT ctx = {};
    ctx.ContextFlags = CONTEXT_CONTROL;
    const BOOL ok = GetThreadContext(g_mainThread, &ctx);
    uintptr_t stackAddrs[16];
    int stackCount = 0;
    if (ok) SafeSampleStack(ctx, stackAddrs, stackCount);
    ResumeThread(g_mainThread);
    if (!ok || stackCount <= 0) return;

    // Ignore the engine's normal loading-screen wait loop (TESV.exe+0x6F71DB: KERNEL32!Sleep inside loader).
    for (int i = 0; i < stackCount && i < 6; ++i) {
        if (stackAddrs[i] == g_exe + 0x6F71DB) return;
    }

    char firstSym[80] = "unknown";
    AcquireSRWLockShared(&g_dllLock);
    Line("[HANG DETECTED] main thread tid=%lu sem heartbeat ha %.1fs (msgWaiting=%ld, rollover=%lld, adaptive=%lld)",
         static_cast<unsigned long>(g_mainTid), idleMs / 1000.0f, g_lastMsgWaiting, g_rollCalls, g_adaptiveCalls);
    for (int i = 0; i < stackCount; ++i) {
        const uintptr_t addr = stackAddrs[i];
        const int mi = LookupModuleIdxLocked(addr);
        if (mi >= 0) {
            const uintptr_t off = addr - g_mods[mi].base;
            if (i == 0) _snprintf_s(firstSym, sizeof firstSym, _TRUNCATE, "%s+0x%X", g_mods[mi].name, static_cast<unsigned>(off));
            Line("  #%02d %s+0x%X (0x%08X)", i, g_mods[mi].name, static_cast<unsigned>(off), static_cast<unsigned>(addr));
        } else {
            if (i == 0) _snprintf_s(firstSym, sizeof firstSym, _TRUNCATE, "0x%08X", static_cast<unsigned>(addr));
            Line("  #%02d 0x%08X", i, static_cast<unsigned>(addr));
        }
    }
    ReleaseSRWLockShared(&g_dllLock);

    // Dump worker-thread stacks to pinpoint deadlocked JobListManager / mod threads.
    const DWORD pid = GetCurrentProcessId();
    const DWORD selfTid = GetCurrentThreadId();
    struct WorkerDump {
        DWORD tid;
        int count;
        uintptr_t addrs[16];
    };
    static WorkerDump dumps[128];
    int dumpCount = 0;
    int seenWorkers = 0;

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te = {};
        te.dwSize = sizeof(te);
        if (Thread32First(snap, &te)) {
            do {
                if (te.th32OwnerProcessID != pid) continue;
                if (te.th32ThreadID == g_mainTid || te.th32ThreadID == selfTid) continue;
                ++seenWorkers;
                if (dumpCount >= 128) continue;

                HANDLE ht = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION,
                                       FALSE, te.th32ThreadID);
                if (!ht) continue;
                if (SuspendThread(ht) != static_cast<DWORD>(-1)) {
                    CONTEXT wctx = {};
                    wctx.ContextFlags = CONTEXT_CONTROL;
                    if (GetThreadContext(ht, &wctx)) {
                        WorkerDump& d = dumps[dumpCount];
                        d.tid = te.th32ThreadID;
                        d.count = 0;
                        SafeSampleStack(wctx, d.addrs, d.count);
                        if (d.count > 0) ++dumpCount;
                    }
                    ResumeThread(ht);
                }
                CloseHandle(ht);
            } while (Thread32Next(snap, &te));
        }
        CloseHandle(snap);
    }

    AcquireSRWLockShared(&g_dllLock);
    int interesting = 0;
    int idleBsJobs = 0;
    for (int t = 0; t < dumpCount; ++t) {
        const WorkerDump& d = dumps[t];
        bool hasGameOrMod = false;
        for (int i = 0; i < d.count; ++i) {
            const int mi = LookupModuleIdxLocked(d.addrs[i]);
            if (mi >= 0 && (g_mods[mi].bucket == 0 || g_mods[mi].bucket == 1)) {
                hasGameOrMod = true;
                break;
            }
        }
        if (!hasGameOrMod) continue;
        // Collapse identical idle BSJobs waits (TESV.exe+0x65AEAC) so active/deadlocked threads stand out
        if (d.count == 3 && d.addrs[2] == g_exe + 0x65AEAC) {
            ++idleBsJobs;
            continue;
        }
        ++interesting;
        const int mi0 = LookupModuleIdxLocked(d.addrs[0]);
        const bool isSpin = (mi0 >= 0 && _stricmp(g_mods[mi0].name, "ntdll.dll") != 0 &&
                             _stricmp(g_mods[mi0].name, "win32u.dll") != 0);
        Line("[HANG WORKER]%s tid=%lu (%d frames)", isSpin ? " [ACTIVE/SPIN]" : "",
             static_cast<unsigned long>(d.tid), d.count);
        const int maxF = (d.count < 12) ? d.count : 12;
        for (int i = 0; i < maxF; ++i) {
            const uintptr_t addr = d.addrs[i];
            const int mi = LookupModuleIdxLocked(addr);
            if (mi >= 0) {
                Line("  #%02d %s+0x%X (0x%08X)", i, g_mods[mi].name,
                     static_cast<unsigned>(addr - g_mods[mi].base), static_cast<unsigned>(addr));
            } else {
                Line("  #%02d 0x%08X", i, static_cast<unsigned>(addr));
            }
        }
    }
    Line("[HANG WORKERS] dumped=%d/%d interesting=%d idleBsJobs=%d", dumpCount, seenWorkers, interesting, idleBsJobs);
    ReleaseSRWLockShared(&g_dllLock);

    PushLogEvent(lkError, static_cast<float>(idleMs), "HANG %.1fs em %s", idleMs / 1000.0f, firstSym);
}

DWORD WINAPI SamplerLoop(void*) {
    while (InterlockedCompareExchange(&g_stopSampler, 0, 0) == 0) {
        Sleep(g_dllProfilerOn ? 4 : 200);
        if (!g_mainThread) continue;

        const DWORD now = GetTickCount();
        // Hang Watchdog: independent of DllProfiler sampling; dumps stack once per stall > HangWatchdogSec
        if (g_hangWatchdogOn && !g_hangDumped) {
            const DWORD hb = g_lastHeartbeatTick;
            if (hb != 0) {
                const LONG deltaMs = static_cast<LONG>(now - hb);
                const DWORD limitMs = static_cast<DWORD>(g_hangTimeoutSec * 1000.0f);
                // Ignore negative/wrapped deltas when heartbeat updates concurrently with GetTickCount().
                if (deltaMs > 0 && static_cast<DWORD>(deltaMs) >= limitMs && static_cast<DWORD>(deltaMs) < 3600000u &&
                    InterlockedExchange(&g_hangDumped, 1) == 0) {
                    DumpHangStack(static_cast<DWORD>(deltaMs));
                    continue;
                }
            }
        }
        if (!g_dllProfilerOn) continue;

        if (g_modCount == 0 || (now - g_lastModRefresh) > 5000) RefreshModuleMap();
        if ((now - g_lastCalmCheckMs) > 2500) {
            g_lastCalmCheckMs = now;
            UpdateCalmWorkerThreads();
        }

        const bool isHitch = g_lastFrameMs >= g_hitchThresholdMs;

        if (SuspendThread(g_mainThread) == static_cast<DWORD>(-1)) continue;
        CONTEXT ctx = {};
        ctx.ContextFlags = CONTEXT_CONTROL;
        const BOOL ok = GetThreadContext(g_mainThread, &ctx);
        uintptr_t stackAddrs[16];
        int stackCount = 0;
        if (ok) SafeSampleStack(ctx, stackAddrs, stackCount);
        ResumeThread(g_mainThread);
        if (!ok || stackCount <= 0) continue;

        char selfName[48] = "(other/kernel)";
        uint8_t selfBucket = 4;
        char blameName[48] = "";
        uint8_t blameBucket = 0;
        bool hasBlame = false;

        AcquireSRWLockShared(&g_dllLock);
        const int selfIdx = LookupModuleIdxLocked(stackAddrs[0]);
        if (selfIdx >= 0) {
            strncpy_s(selfName, sizeof selfName, g_mods[selfIdx].name, _TRUNCATE);
            selfBucket = g_mods[selfIdx].bucket;
            if (selfBucket == 1 || selfBucket == 2 || selfBucket == 3) {
                strncpy_s(blameName, sizeof blameName, selfName, _TRUNCATE);
                blameBucket = selfBucket;
                hasBlame = true;
            }
        }
        if (!hasBlame) {
            // Walk up the stack to attribute the first non-TESV / non-system module (SKSE plugin, ENB, GPU driver)
            for (int i = 1; i < stackCount; ++i) {
                const int mi = LookupModuleIdxLocked(stackAddrs[i]);
                if (mi >= 0 && (g_mods[mi].bucket == 1 || g_mods[mi].bucket == 2 || g_mods[mi].bucket == 3)) {
                    strncpy_s(blameName, sizeof blameName, g_mods[mi].name, _TRUNCATE);
                    blameBucket = g_mods[mi].bucket;
                    hasBlame = true;
                    break;
                }
            }
        }
        ReleaseSRWLockShared(&g_dllLock);

        if (!hasBlame) {
            strncpy_s(blameName, sizeof blameName, selfName, _TRUNCATE);
            blameBucket = selfBucket;
        }

        AcquireSRWLockExclusive(&g_dllLock);
        if (DllEntry* e = FindOrAddDllLocked(selfName, selfBucket)) {
            e->hits += 1;
            g_totalHits += 1;
            if (isHitch) {
                e->hitchHits += 1;
                g_totalHitchHits += 1;
            }
        }
        if (DllEntry* b = FindOrAddDllLocked(blameName, blameBucket)) {
            b->blameHits += 1;
            g_totalBlameHits += 1;
            if (isHitch) {
                b->blameHitchHits += 1;
                g_totalBlameHitchHits += 1;
            }
        }
        ReleaseSRWLockExclusive(&g_dllLock);
    }
    return 0;
}
}  // namespace

// --- Real-Time Log & Frame Timeline ---------------------------------------------------------------------------------
void PushLogEvent(uint8_t kind, float ms, const char* fmt, ...) {
    if (g_logPaused) return;
    char msg[112];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(msg, sizeof msg, _TRUNCATE, fmt, ap);
    va_end(ap);

    AcquireSRWLockExclusive(&g_logLock);
    LogEvent& ev = g_logRing[g_logHead];
    ev.tickMs = GetTickCount();
    ev.kind = kind;
    ev.ms = ms;
    strncpy_s(ev.msg, sizeof ev.msg, msg, _TRUNCATE);
    g_logHead = (g_logHead + 1) % kMaxLogEvents;
    if (g_logCount < kMaxLogEvents) ++g_logCount;
    ReleaseSRWLockExclusive(&g_logLock);
}

int CopyLogEvents(LogEvent* out, int maxOut) {
    if (!out || maxOut <= 0) return 0;
    AcquireSRWLockShared(&g_logLock);
    const int n = g_logCount < maxOut ? g_logCount : maxOut;
    for (int i = 0; i < n; ++i) {
        int idx = g_logHead - 1 - i;
        if (idx < 0) idx += kMaxLogEvents;
        out[i] = g_logRing[idx];
    }
    ReleaseSRWLockShared(&g_logLock);
    return n;
}

void ClearLogEvents() {
    AcquireSRWLockExclusive(&g_logLock);
    g_logHead = 0;
    g_logCount = 0;
    ReleaseSRWLockExclusive(&g_logLock);
}

void NotifyMainThreadHeartbeat() {
    g_lastHeartbeatTick = GetTickCount();
    if (g_hangDumped) InterlockedExchange(&g_hangDumped, 0);
}

void RecordFrameTimeMs(float dtMs) {
    NotifyMainThreadHeartbeat();
    if (dtMs <= 0.0f || dtMs > 5000.0f) return;
    g_lastFrameMs = dtMs;

    AcquireSRWLockExclusive(&g_frameLock);
    g_frameRing[g_frameHead] = dtMs;
    g_frameHead = (g_frameHead + 1) % kFrameHistory;
    if (g_frameCount < kFrameHistory) ++g_frameCount;
    ReleaseSRWLockExclusive(&g_frameLock);

    if (dtMs >= g_hitchThresholdMs) {
        InterlockedIncrement(&g_hitchCount);
        const DWORD now = GetTickCount();
        if (now - g_lastHitchLogMs >= 250u || dtMs >= 60.0f) {
            g_lastHitchLogMs = now;
            const LONG wait = g_lastMsgWaiting;
            PushLogEvent(lkHitch, dtMs, "Frame %.1f ms (%.0f FPS) msgWait=%ld", dtMs, 1000.0f / dtMs, wait);
        }
    }
    const LONG wait = g_lastMsgWaiting;
    if (wait >= 200) {
        const DWORD now = GetTickCount();
        if (now - g_lastQueueLogMs >= 2000u) {
            g_lastQueueLogMs = now;
            PushLogEvent(lkQueue, static_cast<float>(wait), "Fila Papyrus alta: msgWaiting=%ld", wait);
        }
    }
}

int CopyFrameHistory(float* out, int maxOut) {
    if (!out || maxOut <= 0) return 0;
    AcquireSRWLockShared(&g_frameLock);
    const int n = g_frameCount < maxOut ? g_frameCount : maxOut;
    const int start = (g_frameHead - n + kFrameHistory) % kFrameHistory;
    for (int i = 0; i < n; ++i) out[i] = g_frameRing[(start + i) % kFrameHistory];
    ReleaseSRWLockShared(&g_frameLock);
    return n;
}

FrameStats GetFrameStats() {
    float buf[kFrameHistory];
    const int n = CopyFrameHistory(buf, kFrameHistory);
    FrameStats s = {};
    s.hitchCount = static_cast<uint32_t>(g_hitchCount);
    if (n <= 0) return s;

    s.curMs = buf[n - 1];
    double sum = 0.0;
    float worst = 0.0f;
    for (int i = 0; i < n; ++i) {
        sum += buf[i];
        if (buf[i] > worst) worst = buf[i];
    }
    s.avgMs = static_cast<float>(sum / n);
    s.worstMs = worst;
    s.fps = s.avgMs > 0.01f ? 1000.0f / s.avgMs : 0.0f;

    std::sort(buf, buf + n);
    const int i95 = static_cast<int>(n * 0.95f);
    const int i99 = static_cast<int>(n * 0.99f);
    s.p95Ms = buf[i95 >= n ? n - 1 : i95];
    s.p99Ms = buf[i99 >= n ? n - 1 : i99];
    return s;
}

// --- DLL Profiler API -----------------------------------------------------------------------------------------------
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
    g_hitchThresholdMs = IniFloat("HitchThresholdMs", 25.0f);
    if (g_hitchThresholdMs < 10.0f) g_hitchThresholdMs = 10.0f;
    g_hangWatchdogOn = Ini("HangWatchdog", 1) != 0;
    float wt = IniFloat("HangWatchdogSec", 5.0f);
    if (wt < 2.0f) wt = 2.0f;
    if (wt > 30.0f) wt = 30.0f;
    g_hangTimeoutSec = wt;
    RefreshModuleMap();
    if (!g_samplerThread) {
        g_samplerThread = CreateThread(nullptr, 0, &SamplerLoop, nullptr, 0, nullptr);
        if (g_samplerThread) {
            SetThreadPriority(g_samplerThread, THREAD_PRIORITY_BELOW_NORMAL);
            g_dllProfilerInstalled = true;
            Line("DllProfiler: ready (active=%d, hudTopDlls=%d, hitchMs=%.0f, watchdog=%d/%.0fs)",
                 g_dllProfilerOn ? 1 : 0, g_hudShowTopDlls ? 1 : 0, g_hitchThresholdMs,
                 g_hangWatchdogOn ? 1 : 0, g_hangTimeoutSec);
        } else {
            Line("DllProfiler: CreateThread failed: off");
        }
    }
}

void ResetDllProfiler() {
    AcquireSRWLockExclusive(&g_dllLock);
    memset(g_dllEntries, 0, sizeof g_dllEntries);
    g_totalHits = 0;
    g_totalBlameHits = 0;
    g_totalHitchHits = 0;
    g_totalBlameHitchHits = 0;
    g_topDllCount = 0;
    ReleaseSRWLockExclusive(&g_dllLock);

    AcquireSRWLockExclusive(&g_frameLock);
    g_frameHead = 0;
    g_frameCount = 0;
    g_hitchCount = 0;
    ReleaseSRWLockExclusive(&g_frameLock);
}

int CopyAllDlls(TopDllInfo* out, int maxOut, bool hitchOnly, bool useBlame, bool modsOnly, int sortCol, bool ascending) {
    if (!out || maxOut <= 0) return 0;
    struct Temp {
        char name[48];
        uint8_t bucket;
        LONG64 hits, blameHits, hitchHits, blameHitchHits;
        bool calm;
    };
    Temp tmp[kMaxDllEntries];
    int count = 0;
    LONG64 tot = 0, totB = 0, totH = 0, totBH = 0;

    AcquireSRWLockShared(&g_dllLock);
    tot = g_totalHits;
    totB = g_totalBlameHits;
    totH = g_totalHitchHits;
    totBH = g_totalBlameHitchHits;
    for (int i = 0; i < kMaxDllEntries; ++i) {
        const DllEntry& e = g_dllEntries[i];
        if (e.name[0] == 0) continue;
        if (modsOnly && e.bucket != 1) continue;
        const LONG64 h = hitchOnly ? (useBlame ? e.blameHitchHits : e.hitchHits) : (useBlame ? e.blameHits : e.hits);
        if (h <= 0 && !modsOnly) continue;
        if (modsOnly && (e.hits + e.blameHits + e.hitchHits + e.blameHitchHits) <= 0) continue;
        Temp& t = tmp[count++];
        strncpy_s(t.name, sizeof t.name, e.name, _TRUNCATE);
        t.bucket = e.bucket;
        t.hits = e.hits;
        t.blameHits = e.blameHits;
        t.hitchHits = e.hitchHits;
        t.blameHitchHits = e.blameHitchHits;
        t.calm = e.calm;
    }
    ReleaseSRWLockShared(&g_dllLock);

    std::sort(tmp, tmp + count, [hitchOnly, useBlame, sortCol, ascending](const Temp& a, const Temp& b) {
        if (sortCol == 0) {
            const int c = _stricmp(a.name, b.name);
            return ascending ? (c < 0) : (c > 0);
        }
        if (sortCol == 1) {
            if (a.bucket != b.bucket) return ascending ? (a.bucket < b.bucket) : (a.bucket > b.bucket);
            return _stricmp(a.name, b.name) < 0;
        }
        LONG64 va = 0, vb = 0;
        if (sortCol == 2) {
            va = a.hits; vb = b.hits;
        } else if (sortCol == 3) {
            va = (hitchOnly && useBlame) ? a.blameHitchHits : a.hitchHits;
            vb = (hitchOnly && useBlame) ? b.blameHitchHits : b.hitchHits;
        } else if (sortCol == 4) {
            va = a.blameHits; vb = b.blameHits;
        } else {
            va = hitchOnly ? (useBlame ? a.blameHitchHits : a.hitchHits) : (useBlame ? a.blameHits : a.hits);
            vb = hitchOnly ? (useBlame ? b.blameHitchHits : b.hitchHits) : (useBlame ? b.blameHits : b.hits);
        }
        if (va == vb) return _stricmp(a.name, b.name) < 0;
        return ascending ? (va < vb) : (va > vb);
    });

    const int n = count > maxOut ? maxOut : count;
    for (int i = 0; i < n; ++i) {
        TopDllInfo& d = out[i];
        strncpy_s(d.name, sizeof d.name, tmp[i].name, _TRUNCATE);
        d.bucket = tmp[i].bucket;
        d.hits = tmp[i].hits;
        d.sharePct = tot > 0 ? static_cast<float>(100.0 * tmp[i].hits / tot) : 0.0f;
        d.blameHits = tmp[i].blameHits;
        d.blamePct = totB > 0 ? static_cast<float>(100.0 * tmp[i].blameHits / totB) : 0.0f;
        d.hitchHits = hitchOnly && useBlame ? tmp[i].blameHitchHits : tmp[i].hitchHits;
        const LONG64 hDen = hitchOnly && useBlame ? totBH : totH;
        d.hitchPct = hDen > 0 ? static_cast<float>(100.0 * d.hitchHits / hDen) : 0.0f;
        d.calm = tmp[i].calm;
    }
    return n;
}

void GetDllBuckets(BucketStat out[kDllBuckets]) {
    for (int i = 0; i < kDllBuckets; ++i) {
        out[i].name = kBucketNames[i];
        out[i].hits = 0;
        out[i].sharePct = 0.0f;
        out[i].hitchHits = 0;
        out[i].hitchPct = 0.0f;
    }
    LONG64 tot = 0, totH = 0;
    AcquireSRWLockShared(&g_dllLock);
    for (int i = 0; i < kMaxDllEntries; ++i) {
        const DllEntry& e = g_dllEntries[i];
        if (e.name[0] == 0) continue;
        const uint8_t b = e.bucket < kDllBuckets ? e.bucket : 4;
        out[b].hits += e.blameHits;
        tot += e.blameHits;
        out[b].hitchHits += e.blameHitchHits;
        totH += e.blameHitchHits;
    }
    ReleaseSRWLockShared(&g_dllLock);
    for (int i = 0; i < kDllBuckets; ++i) {
        out[i].sharePct = tot > 0 ? static_cast<float>(100.0 * out[i].hits / tot) : 0.0f;
        out[i].hitchPct = totH > 0 ? static_cast<float>(100.0 * out[i].hitchHits / totH) : 0.0f;
    }
}

void RefreshDllProfilerSnapshot() {
    const DWORD now = GetTickCount();
    if ((now - g_lastSnapMs) < 500) return;
    g_lastSnapMs = now;
    g_topDllCount = CopyAllDlls(g_topDlls, kMaxTopDlls, false, true, true);
}

bool ToggleCalmDll(const char* name) {
    if (!name || !name[0]) return false;
    bool newState = false;
    AcquireSRWLockExclusive(&g_dllLock);
    for (int i = 0; i < kMaxDllEntries; ++i) {
        if (g_dllEntries[i].name[0] && _stricmp(g_dllEntries[i].name, name) == 0) {
            g_dllEntries[i].calm = !g_dllEntries[i].calm;
            newState = g_dllEntries[i].calm;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_dllLock);
    UpdateCalmWorkerThreads();
    Line("CalmMode DLL '%s' -> %s (workerThreadsCalmed=%ld)", name, newState ? "CALM" : "NORMAL", g_calmThreadsCount);
    return newState;
}

}  // namespace ws
