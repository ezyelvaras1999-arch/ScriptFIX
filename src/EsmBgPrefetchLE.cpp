// EsmBgPrefetchLE.cpp — Conservative background ReadFile prefetcher for Skyrim LE (1.9.32.0).
// Warms .esm/.esp plugins (and optional core BSAs) into the Windows OS file cache using a
// single reusable 1 MB heap buffer on a low-priority thread — ZERO MapViewOfFile / ZERO 32-bit VA bloat.
// Stops immediately at kDataLoaded.
#include "Common.h"
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace ws {

bool g_esmPrefetchOn = true;
volatile LONG64 g_esmPrefetchBytes = 0;
volatile LONG g_esmPrefetchFiles = 0;

namespace {

volatile LONG g_stopRequested = 0;
HANDLE g_worker = nullptr;
uint64_t g_maxPrefetchBytes = 1024ULL * 1024ULL * 1024ULL;
bool g_includeCoreBsas = true;

std::wstring GetDataDir() {
    wchar_t exePath[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (!n) return {};
    std::wstring dir(exePath, n);
    const size_t slash = dir.rfind(L'\\');
    if (slash == std::wstring::npos) return {};
    return dir.substr(0, slash + 1) + L"Data\\";
}

bool EndsWithNoCase(const std::wstring& s, const wchar_t* suffix) {
    const size_t slen = std::wcslen(suffix);
    if (s.size() < slen) return false;
    return _wcsicmp(s.c_str() + (s.size() - slen), suffix) == 0;
}

DWORD WINAPI PrefetchWorker(void*) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    const std::wstring dataDir = GetDataDir();
    if (dataDir.empty()) return 0;

    std::vector<std::wstring> files;
    if (g_includeCoreBsas) {
        const wchar_t* coreBsas[] = {
            L"Skyrim - Interface.bsa",
            L"Skyrim - Misc.bsa",
            L"Skyrim - Animations.bsa"
        };
        for (const wchar_t* name : coreBsas) {
            files.push_back(dataDir + name);
        }
    }

    // Collect .esm then .esp plugins in Data\.
    std::vector<std::wstring> esps;
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((dataDir + L"*").c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (g_stopRequested) break;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            const std::wstring name(fd.cFileName);
            if (EndsWithNoCase(name, L".esm")) {
                files.push_back(dataDir + name);
            } else if (EndsWithNoCase(name, L".esp")) {
                esps.push_back(dataDir + name);
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
    files.insert(files.end(), esps.begin(), esps.end());

    // Single reusable 1 MB buffer: zero VA growth, zero mmap!
    constexpr DWORD kChunkSize = 1024u * 1024u;
    auto* buf = static_cast<uint8_t*>(HeapAlloc(GetProcessHeap(), 0, kChunkSize));
    if (!buf) return 0;

    uint64_t totalRead = 0;
    LONG fileCount = 0;
    for (const auto& path : files) {
        if (g_stopRequested || totalRead >= g_maxPrefetchBytes) break;
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;

        bool touched = false;
        while (!g_stopRequested && totalRead < g_maxPrefetchBytes) {
            const DWORD want = static_cast<DWORD>(std::min<uint64_t>(kChunkSize, g_maxPrefetchBytes - totalRead));
            DWORD got = 0;
            if (!ReadFile(h, buf, want, &got, nullptr) || got == 0) break;
            totalRead += got;
            touched = true;
        }
        CloseHandle(h);
        if (touched) ++fileCount;
    }

    HeapFree(GetProcessHeap(), 0, buf);
    InterlockedExchange64(&g_esmPrefetchBytes, static_cast<LONG64>(totalRead));
    InterlockedExchange(&g_esmPrefetchFiles, fileCount);
    return 0;
}

}  // namespace

void StartEsmBgPrefetch() {
    g_esmPrefetchOn = Ini("EsmBgPrefetch", 1) != 0;
    if (!g_esmPrefetchOn) {
        Line("[EsmPrefetch] Disabled via INI");
        return;
    }

    const uint32_t minFreeMb = Ini("EsmPrefetchMinFreeRamMB", 2048);
    const uint32_t maxMb = Ini("EsmPrefetchMaxMB", 1024);
    g_includeCoreBsas = Ini("EsmPrefetchCoreBsas", 1) != 0;
    g_maxPrefetchBytes = static_cast<uint64_t>(std::max<uint32_t>(64u, std::min<uint32_t>(maxMb, 4096u))) * 1024ULL * 1024ULL;

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        const uint64_t availMb = ms.ullAvailPhys / (1024ULL * 1024ULL);
        if (availMb < minFreeMb) {
            Line("[EsmPrefetch] Skipped (availRAM=%lluMB < min=%uMB)", availMb, minFreeMb);
            return;
        }
    }

    InterlockedExchange(&g_stopRequested, 0);
    g_worker = CreateThread(nullptr, 0, &PrefetchWorker, nullptr, 0, nullptr);
    if (g_worker) {
        Line("[EsmPrefetch] Started (max=%uMB, coreBsas=%d, ReadFile-only, zero mmap)",
             static_cast<uint32_t>(g_maxPrefetchBytes / (1024ULL * 1024ULL)),
             g_includeCoreBsas ? 1 : 0);
    }
}

void StopEsmBgPrefetch() {
    if (!g_worker) return;
    InterlockedExchange(&g_stopRequested, 1);
    WaitForSingleObject(g_worker, 500);
    CloseHandle(g_worker);
    g_worker = nullptr;
    Line("[EsmPrefetch] Stopped at kDataLoaded (files=%ld, warmed=%.1fMB)",
         g_esmPrefetchFiles,
         static_cast<double>(g_esmPrefetchBytes) / (1024.0 * 1024.0));
}

}  // namespace ws
