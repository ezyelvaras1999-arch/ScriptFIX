// Open Papyrus Profiler adaptation for Skyrim LE 1.9.32.0 (32-bit x86).
// Hooks CodeTasklet::Process (TESV.exe+0x00865280) to measure slice wall-time per Papyrus script
// (both session totals and 10-second rolling window), log spikes, and export full CSV reports.
#include "Common.h"
#include <shlobj.h>
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace ws {
namespace {
constexpr uint32_t kRvaTaskletProcess = 0x00865280;  // 55 8B EC 83 E4 F8 (6 bytes)
constexpr int kMaxScripts = kMaxAllScripts;
constexpr int kRollBuckets = 10;  // 10 x 1-second buckets

struct ScriptEntry {
    char name[64];
    uint32_t hash;
    volatile LONG64 slices;
    volatile LONG64 ticks;
    volatile LONG64 maxTicks;
    LONGLONG rollTicks[kRollBuckets];
    LONG64 rollSlices[kRollBuckets];
    DWORD rollSec[kRollBuckets];
    bool calm;
};

ScriptEntry g_entries[kMaxScripts] = {};
SRWLOCK g_profLock = SRWLOCK_INIT;
uintptr_t g_origProcess = 0;

LARGE_INTEGER g_profFreq = {};
double g_profStartSec = 0.0;
double g_lastSnapSec = 0.0;
double g_msPerTickProf = 0.0;
DWORD g_lastSpikeLogMs = 0;

uint32_t HashStr(const char* s) {
    uint32_t h = 2166136261u;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p; ++p) {
        h ^= static_cast<uint32_t>(*p >= 'A' && *p <= 'Z' ? *p + 32 : *p);
        h *= 16777619u;
    }
    return h ? h : 1u;
}

double NowSec() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return g_profFreq.QuadPart > 0 ? static_cast<double>(now.QuadPart) / static_cast<double>(g_profFreq.QuadPart) : 0.0;
}

// Safely extract the top StackFrame's owningObjectType name from CodeTasklet*
bool ReadScriptName(uintptr_t tasklet, char* out, size_t outCap) {
    __try {
        if (!tasklet) return false;
        const uintptr_t stack = Read<uintptr_t>(tasklet + 0x20);
        if (!stack) return false;
        const uintptr_t top = Read<uintptr_t>(stack + 0x30);
        if (!top) return false;
        const uintptr_t objType = Read<uintptr_t>(top + 0x0C);
        if (!objType) return false;
        const char* name = Read<const char*>(objType + 0x04);
        if (!name || name[0] < 32 || name[0] > 126) return false;
        size_t i = 0;
        for (; i + 1 < outCap; ++i) {
            const unsigned char c = static_cast<unsigned char>(name[i]);
            if (c == 0) break;
            if (c < 32 || c > 126) return false;
            out[i] = static_cast<char>(c);
        }
        out[i] = 0;
        return i > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool RecordSample(const char* name, LONGLONG deltaTicks) {
    const uint32_t h = HashStr(name);
    const uint32_t mask = kMaxScripts - 1;
    const DWORD curSec = GetTickCount() / 1000u;
    const int bIdx = static_cast<int>(curSec % kRollBuckets);

    AcquireSRWLockExclusive(&g_profLock);
    int slot = -1;
    for (uint32_t i = 0; i < kMaxScripts; ++i) {
        ScriptEntry& e = g_entries[(h + i) & mask];
        if (e.hash == 0) {
            slot = static_cast<int>((h + i) & mask);
            e.hash = h;
            strncpy_s(e.name, sizeof e.name, name, _TRUNCATE);
            e.slices = 0;
            e.ticks = 0;
            e.maxTicks = 0;
            memset(e.rollTicks, 0, sizeof e.rollTicks);
            memset(e.rollSlices, 0, sizeof e.rollSlices);
            memset(e.rollSec, 0, sizeof e.rollSec);
            e.calm = false;
            break;
        }
        if (e.hash == h && _stricmp(e.name, name) == 0) {
            slot = static_cast<int>((h + i) & mask);
            break;
        }
    }
    if (slot >= 0) {
        ScriptEntry& e = g_entries[slot];
        e.slices += 1;
        e.ticks += deltaTicks;
        if (deltaTicks > e.maxTicks) e.maxTicks = deltaTicks;
        if (e.rollSec[bIdx] != curSec) {
            e.rollSec[bIdx] = curSec;
            e.rollTicks[bIdx] = deltaTicks;
            e.rollSlices[bIdx] = 1;
        } else {
            e.rollTicks[bIdx] += deltaTicks;
            e.rollSlices[bIdx] += 1;
        }
    }
    ReleaseSRWLockExclusive(&g_profLock);

    const float ms = static_cast<float>(static_cast<double>(deltaTicks) * g_msPerTickProf);
    if (ms >= 12.0f) {
        const DWORD nowMs = GetTickCount();
        if (nowMs - g_lastSpikeLogMs >= 150u || ms >= 30.0f) {
            g_lastSpikeLogMs = nowMs;
            PushLogEvent(lkScript, ms, "%s (%.1f ms)", name, ms);
        }
    }
    return slot >= 0 && g_entries[slot].calm;
}

void __fastcall HookedTaskletProcess(uintptr_t tasklet, uintptr_t /*edx*/) {
    if (!g_profilerOn) {
        ThisCall<void>(g_origProcess, tasklet);
        return;
    }

    char name[64];
    const bool hasName = ReadScriptName(tasklet, name, sizeof name);
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    ThisCall<void>(g_origProcess, tasklet);
    QueryPerformanceCounter(&t1);

    if (hasName) {
        const LONGLONG dt = t1.QuadPart - t0.QuadPart;
        if (dt >= 0) {
            const bool isCalm = RecordSample(name, dt);
            if (isCalm && g_calmModeOn) {
                const double ms = static_cast<double>(dt) * g_msPerTickProf;
                if (ms >= 2.0) SwitchToThread();
            }
        }
    }
}

bool WriteRelJump(uintptr_t site, uintptr_t target, size_t n) {
    if (n < 5 || n > 16) return false;
    uint8_t patch[16];
    memset(patch, 0x90, n);
    patch[0] = 0xE9;
    const int32_t rel = static_cast<int32_t>(target - (site + 5));
    memcpy(patch + 1, &rel, 4);
    return Write(site, patch, n);
}

int GatherScripts(TopScriptInfo* out, int maxOut, bool rolling, int sortCol, bool ascending = false) {
    if (!out || maxOut <= 0) return 0;
    const double now = NowSec();
    double elapsed = now - g_profStartSec;
    if (elapsed < 0.25) elapsed = 0.25;
    const DWORD curSec = GetTickCount() / 1000u;

    struct Temp {
        char name[64];
        LONG64 slices;
        double ms;
        double maxUs;
        LONG64 rSlices;
        double rMs;
        bool calm;
    };
    Temp tmp[kMaxScripts];
    int count = 0;
    double totalMs = 0.0;
    double totalRollMs = 0.0;

    AcquireSRWLockShared(&g_profLock);
    for (int i = 0; i < kMaxScripts; ++i) {
        const ScriptEntry& e = g_entries[i];
        if (e.hash == 0 || e.slices <= 0) continue;
        LONG64 rSlices = 0;
        LONGLONG rTicks = 0;
        for (int b = 0; b < kRollBuckets; ++b) {
            if (e.rollSec[b] != 0 && (curSec - e.rollSec[b]) < kRollBuckets) {
                rSlices += e.rollSlices[b];
                rTicks += e.rollTicks[b];
            }
        }
        if (rolling && rSlices <= 0) continue;
        Temp& t = tmp[count++];
        strncpy_s(t.name, sizeof t.name, e.name, _TRUNCATE);
        t.slices = e.slices;
        t.ms = static_cast<double>(e.ticks) * g_msPerTickProf;
        t.maxUs = static_cast<double>(e.maxTicks) * g_msPerTickProf * 1000.0;
        t.rSlices = rSlices;
        t.rMs = static_cast<double>(rTicks) * g_msPerTickProf;
        t.calm = e.calm;
        totalMs += t.ms;
        totalRollMs += t.rMs;
    }
    ReleaseSRWLockShared(&g_profLock);

    std::sort(tmp, tmp + count, [rolling, sortCol, ascending](const Temp& a, const Temp& b) {
        if (sortCol == 6) {
            const int c = _stricmp(a.name, b.name);
            return ascending ? (c < 0) : (c > 0);
        }
        double va = 0.0, vb = 0.0;
        if (sortCol == 1) {
            va = rolling ? (a.rSlices > 0 ? a.rMs / a.rSlices : 0.0) : (a.slices > 0 ? a.ms / a.slices : 0.0);
            vb = rolling ? (b.rSlices > 0 ? b.rMs / b.rSlices : 0.0) : (b.slices > 0 ? b.ms / b.slices : 0.0);
        } else if (sortCol == 2) {
            va = a.maxUs;
            vb = b.maxUs;
        } else if (sortCol == 3 || sortCol == 4) {
            va = static_cast<double>(rolling ? a.rSlices : a.slices);
            vb = static_cast<double>(rolling ? b.rSlices : b.slices);
        } else {
            va = rolling ? a.rMs : a.ms;
            vb = rolling ? b.rMs : b.ms;
        }
        if (va == vb) return _stricmp(a.name, b.name) < 0;
        return ascending ? (va < vb) : (va > vb);
    });

    const int n = count > maxOut ? maxOut : count;
    for (int i = 0; i < n; ++i) {
        TopScriptInfo& dst = out[i];
        strncpy_s(dst.name, sizeof dst.name, tmp[i].name, _TRUNCATE);
        dst.slices = tmp[i].slices;
        dst.totalMs = static_cast<float>(tmp[i].ms);
        dst.sharePct = totalMs > 0.001 ? static_cast<float>((tmp[i].ms / totalMs) * 100.0) : 0.0f;
        dst.slicesPerSec = static_cast<float>(tmp[i].slices / elapsed);
        dst.maxUs = static_cast<float>(tmp[i].maxUs);
        dst.avgMs = tmp[i].slices > 0 ? static_cast<float>(tmp[i].ms / tmp[i].slices) : 0.0f;
        dst.rollSlices = tmp[i].rSlices;
        dst.rollMs = static_cast<float>(tmp[i].rMs);
        dst.rollPct = totalRollMs > 0.001 ? static_cast<float>((tmp[i].rMs / totalRollMs) * 100.0) : 0.0f;
        dst.calm = tmp[i].calm;
    }
    return n;
}
}  // namespace

void InstallProfiler() {
    QueryPerformanceFrequency(&g_profFreq);
    g_msPerTickProf = g_profFreq.QuadPart > 0 ? 1000.0 / static_cast<double>(g_profFreq.QuadPart) : 0.0;
    g_profStartSec = NowSec();
    g_lastSnapSec = 0.0;

    static const uint8_t expected[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8};
    const uintptr_t site = g_exe + kRvaTaskletProcess;
    if (memcmp(reinterpret_cast<const void*>(site), expected, 6) != 0) {
        Line("Profiler: CodeTasklet::Process bytes do not match TESV.exe 1.9.32.0: off");
        return;
    }

    uint8_t* stub = static_cast<uint8_t*>(VirtualAlloc(nullptr, 64, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!stub) {
        Line("Profiler: VirtualAlloc failed: off");
        return;
    }
    memcpy(stub, expected, 6);
    stub[6] = 0xE9;
    const int32_t backRel = static_cast<int32_t>((site + 6) - (reinterpret_cast<uintptr_t>(stub) + 6 + 5));
    memcpy(stub + 7, &backRel, 4);
    g_origProcess = reinterpret_cast<uintptr_t>(stub);

    const bool enable = Ini("Profiler", 1) != 0;
    g_hudShowTopScripts = Ini("HudShowTopScripts", 1) != 0;
    int sn = static_cast<int>(Ini("HudTopScriptsCount", 5));
    if (sn < 3) sn = 3;
    if (sn > kMaxTopScripts) sn = kMaxTopScripts;
    g_hudTopScriptsCount = sn;
    g_profilerSortByMax = Ini("ProfilerSortByMax", 0) != 0;
    g_profilerOn = enable;
    if (!WriteRelJump(site, reinterpret_cast<uintptr_t>(&HookedTaskletProcess), 6)) {
        g_profilerOn = false;
        Line("Profiler: VirtualProtect failed: off");
        return;
    }
    g_profilerInstalled = true;
    Line("Profiler: CodeTasklet::Process hooked (active=%d, hudTop=%d)",
         g_profilerOn ? 1 : 0, g_hudShowTopScripts ? 1 : 0);
}

void ResetProfiler() {
    AcquireSRWLockExclusive(&g_profLock);
    memset(g_entries, 0, sizeof g_entries);
    g_profStartSec = NowSec();
    g_lastSnapSec = 0.0;
    g_topScriptCount = 0;
    ReleaseSRWLockExclusive(&g_profLock);
}

void RefreshProfilerSnapshot() {
    const double now = NowSec();
    if (now - g_lastSnapSec < 0.50) return;
    g_lastSnapSec = now;
    g_topScriptCount = GatherScripts(g_topScripts, kMaxTopScripts, false, g_profilerSortByMax ? 2 : 0);
}

int CopyAllScripts(TopScriptInfo* out, int maxOut, bool rolling, int sortCol, bool ascending) {
    return GatherScripts(out, maxOut, rolling, sortCol, ascending);
}

bool ToggleCalmScript(const char* name) {
    if (!name || !name[0]) return false;
    bool newState = false;
    AcquireSRWLockExclusive(&g_profLock);
    for (int i = 0; i < kMaxScripts; ++i) {
        if (g_entries[i].hash != 0 && _stricmp(g_entries[i].name, name) == 0) {
            g_entries[i].calm = !g_entries[i].calm;
            newState = g_entries[i].calm;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_profLock);
    Line("CalmMode script '%s' -> %s", name, newState ? "CALM" : "NORMAL");
    return newState;
}

bool ExportProfilerCsv() {
    wchar_t path[MAX_PATH] = {};
    wchar_t* docs = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_DEFAULT, nullptr, &docs))) {
        _snwprintf_s(path, _TRUNCATE, L"%s\\My Games\\Skyrim\\SKSE\\ScriptLatencyFixLE_Profiler.csv", docs);
        CoTaskMemFree(docs);
    } else {
        return false;
    }

    FILE* fp = nullptr;
    if (_wfopen_s(&fp, path, L"w") != 0 || !fp) return false;

    TopScriptInfo scripts[kMaxScripts];
    const int sc = GatherScripts(scripts, kMaxScripts, false, 0);
    double totalMs = 0.0;
    for (int i = 0; i < sc; ++i) totalMs += scripts[i].totalMs;

    fprintf(fp, "Script,Slices,TotalMS,SharePct,AvgMS,SlicesPerSec,MaxSliceUs,Roll10sMS,Roll10sPct\n");
    for (int i = 0; i < sc; ++i) {
        const TopScriptInfo& s = scripts[i];
        fprintf(fp, "%s,%lld,%.3f,%.2f,%.3f,%.2f,%.1f,%.3f,%.2f\n",
                s.name, s.slices, s.totalMs, s.sharePct, s.avgMs, s.slicesPerSec, s.maxUs, s.rollMs, s.rollPct);
    }

    fprintf(fp, "\nModule,Bucket,Hits,SelfPct,BlameHits,BlamePct,HitchHits,HitchPct\n");
    TopDllInfo dlls[kMaxAllDlls];
    const int dc = CopyAllDlls(dlls, kMaxAllDlls, false, true);
    static const char* kBucketNames[kDllBuckets] = {"TESV", "SKSE/Mod", "Render/D3D9", "DriverGPU", "Wait/Kernel"};
    for (int i = 0; i < dc; ++i) {
        const TopDllInfo& d = dlls[i];
        const char* bname = d.bucket < kDllBuckets ? kBucketNames[d.bucket] : "Other";
        fprintf(fp, "%s,%s,%lld,%.2f,%lld,%.2f,%lld,%.2f\n",
                d.name, bname, d.hits, d.sharePct, d.blameHits, d.blamePct, d.hitchHits, d.hitchPct);
    }

    fprintf(fp, "\nEventTickMs,Kind,MS,Message\n");
    LogEvent evs[kMaxLogEvents];
    const int ec = CopyLogEvents(evs, kMaxLogEvents);
    static const char* kKinds[5] = {"HITCH", "SCRIPT", "QUEUE", "ERROR", "INFO"};
    for (int i = 0; i < ec; ++i) {
        const char* kn = evs[i].kind < 5 ? kKinds[evs[i].kind] : "INFO";
        fprintf(fp, "%lu,%s,%.2f,\"%s\"\n",
                static_cast<unsigned long>(evs[i].tickMs), kn, evs[i].ms, evs[i].msg);
    }

    fclose(fp);
    Line("Profiler CSV exported: %d scripts, %d dlls, %d events (%.2f ms total)", sc, dc, ec, totalMs);
    PushLogEvent(lkInfo, 0.0f, "CSV exportado (%d scripts, %d DLLs)", sc, dc);
    return true;
}

}  // namespace ws
