// Open Papyrus Profiler adaptation for Skyrim LE 1.9.32.0 (32-bit x86).
// Hooks CodeTasklet::Process (TESV.exe+0x00865280) to measure slice wall-time per Papyrus script,
// expose live Top-N rankings to the persistent HUD / KHA-OS menu, and export CSV reports.
#include "Common.h"
#include <shlobj.h>
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace ws {
namespace {
constexpr uint32_t kRvaTaskletProcess = 0x00865280;  // 55 8B EC 83 E4 F8 (6 bytes)
constexpr int kMaxScripts = 256;

struct ScriptEntry {
    char name[64];
    uint32_t hash;
    volatile LONG64 slices;
    volatile LONG64 ticks;
    volatile LONG64 maxTicks;
};

ScriptEntry g_entries[kMaxScripts] = {};
SRWLOCK g_profLock = SRWLOCK_INIT;
uintptr_t g_origProcess = 0;

LARGE_INTEGER g_profFreq = {};
double g_profStartSec = 0.0;
double g_lastSnapSec = 0.0;
double g_msPerTickProf = 0.0;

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

void RecordSample(const char* name, LONGLONG deltaTicks) {
    const uint32_t h = HashStr(name);
    const uint32_t mask = kMaxScripts - 1;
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
    }
    ReleaseSRWLockExclusive(&g_profLock);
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
        if (dt >= 0) RecordSample(name, dt);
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

    double elapsed = now - g_profStartSec;
    if (elapsed < 0.25) elapsed = 0.25;

    struct Temp { char name[64]; LONG64 slices; double ms; double maxUs; };
    Temp tmp[kMaxScripts];
    int count = 0;
    double totalMs = 0.0;

    AcquireSRWLockShared(&g_profLock);
    for (int i = 0; i < kMaxScripts; ++i) {
        if (g_entries[i].hash == 0 || g_entries[i].slices <= 0) continue;
        Temp& t = tmp[count++];
        strncpy_s(t.name, sizeof t.name, g_entries[i].name, _TRUNCATE);
        t.slices = g_entries[i].slices;
        t.ms = static_cast<double>(g_entries[i].ticks) * g_msPerTickProf;
        t.maxUs = static_cast<double>(g_entries[i].maxTicks) * g_msPerTickProf * 1000.0;
        totalMs += t.ms;
    }
    ReleaseSRWLockShared(&g_profLock);

    if (g_profilerSortByMax)
        std::sort(tmp, tmp + count, [](const Temp& a, const Temp& b) { return a.maxUs > b.maxUs; });
    else
        std::sort(tmp, tmp + count, [](const Temp& a, const Temp& b) { return a.ms > b.ms; });
    const int n = count > kMaxTopScripts ? kMaxTopScripts : count;
    for (int i = 0; i < n; ++i) {
        TopScriptInfo& dst = g_topScripts[i];
        strncpy_s(dst.name, sizeof dst.name, tmp[i].name, _TRUNCATE);
        dst.slices = tmp[i].slices;
        dst.totalMs = static_cast<float>(tmp[i].ms);
        dst.sharePct = totalMs > 0.001 ? static_cast<float>((tmp[i].ms / totalMs) * 100.0) : 0.0f;
        dst.slicesPerSec = static_cast<float>(tmp[i].slices / elapsed);
        dst.maxUs = static_cast<float>(tmp[i].maxUs);
    }
    g_topScriptCount = n;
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

    double elapsed = NowSec() - g_profStartSec;
    if (elapsed < 0.25) elapsed = 0.25;

    fprintf(fp, "Script,Slices,TotalMS,SharePct,SlicesPerSec,MaxSliceUs\n");

    struct Temp { char name[64]; LONG64 slices; double ms; double maxUs; };
    Temp tmp[kMaxScripts];
    int count = 0;
    double totalMs = 0.0;

    AcquireSRWLockShared(&g_profLock);
    for (int i = 0; i < kMaxScripts; ++i) {
        if (g_entries[i].hash == 0 || g_entries[i].slices <= 0) continue;
        Temp& t = tmp[count++];
        strncpy_s(t.name, sizeof t.name, g_entries[i].name, _TRUNCATE);
        t.slices = g_entries[i].slices;
        t.ms = static_cast<double>(g_entries[i].ticks) * g_msPerTickProf;
        t.maxUs = static_cast<double>(g_entries[i].maxTicks) * g_msPerTickProf * 1000.0;
        totalMs += t.ms;
    }
    ReleaseSRWLockShared(&g_profLock);

    std::sort(tmp, tmp + count, [](const Temp& a, const Temp& b) { return a.ms > b.ms; });
    for (int i = 0; i < count; ++i) {
        const double share = totalMs > 0.001 ? (tmp[i].ms / totalMs) * 100.0 : 0.0;
        fprintf(fp, "%s,%lld,%.3f,%.2f,%.2f,%.1f\n",
                tmp[i].name, tmp[i].slices, tmp[i].ms, share, tmp[i].slices / elapsed, tmp[i].maxUs);
    }
    fclose(fp);
    Line("Profiler CSV exported: %d scripts (%.2f ms total)", count, totalMs);
    return true;
}

}  // namespace ws
