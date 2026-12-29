// BootCacheLE.cpp — Unified x86 startup directory & attribute cache for Skyrim LE (1.9.32.0).
// Combines 256 KB buffered bulk I/O with full Win32 IAT hooking: caches loose-file directory enumerations under Data\ across
// launches in %LOCALAPPDATA%\Xarxes\BootCache.bin so Skyrim and animation loaders
// (such as ThemisOAR) skip redundant filesystem scans on startup.
//
// Uses zero-dependency x86 IAT hooking across loaded modules (no MinHook x64 dependency).
// Automatically flushes and deactivates at kDataLoaded so runtime hot-reloads hit the OS directly.
#include "Common.h"
#include <shlobj.h>
#include <psapi.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <string>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "psapi.lib")

namespace ws {

bool g_bootCacheOn = true;
bool g_bootCacheActive = false;
volatile LONG64 g_bcDirHits = 0;
volatile LONG64 g_bcDirMisses = 0;
volatile LONG64 g_bcAttrHits = 0;
volatile LONG64 g_bcAttrMisses = 0;

namespace {

// --- Configuration & Cache Format ------------------------------------------------------------------
constexpr uint32_t kCacheMagic   = 0x43425858u;  // "XXBC"
constexpr uint32_t kCacheVersion = 2u;
constexpr uintptr_t kVirtHandleBase = 0x7F100000u;
constexpr uintptr_t kVirtHandleMask = 0xFFFF0000u;

struct CacheHeader {
    uint32_t magic;
    uint32_t version;
    uint64_t dataPathHash;
    uint64_t envFingerprint;
    uint32_t dirCount;
    uint32_t reserved;
};

struct CachedEntry {
    std::wstring name;
    DWORD attributes = 0;
    FILETIME ftCreation{};
    FILETIME ftLastAccess{};
    FILETIME ftLastWrite{};
    DWORD nFileSizeHigh = 0;
    DWORD nFileSizeLow = 0;
};

struct CachedDir {
    std::vector<CachedEntry> entries;
    std::unordered_map<std::wstring, size_t> index;  // lower-case name -> index in entries
};

struct VirtualSearch {
    const CachedDir* dir = nullptr;
    std::wstring pattern;
    bool dirsOnly = false;
    size_t cursor = 0;
};

struct ActiveRecord {
    std::wstring dirKey;
    std::vector<CachedEntry> entries;
};

// --- Globals ---------------------------------------------------------------------------------------
SRWLOCK g_cacheLock = SRWLOCK_INIT;
std::unordered_map<std::wstring, CachedDir> g_dirs;        // lower-case normalized dir path -> listing
std::unordered_map<HANDLE, ActiveRecord> g_activeRecords;  // real OS search handle -> in-progress record
std::unordered_map<uintptr_t, VirtualSearch> g_virtSearches;
uintptr_t g_nextVirtId = 1;

// Startup-only bounded memoization for repeated GetFileAttributes(Ex) misses under Data\
// (both positive and negative results). Freed completely at kDataLoaded so mod changes stay safe.
constexpr size_t kMaxExtraAttrs = 250000u;
struct ExtraAttrEntry {
    bool exists = false;
    bool hasFullData = false;
    DWORD attributes = INVALID_FILE_ATTRIBUTES;
    DWORD lastError = ERROR_FILE_NOT_FOUND;
    WIN32_FILE_ATTRIBUTE_DATA full{};
};
std::unordered_map<std::wstring, ExtraAttrEntry> g_extraAttrs;

std::wstring g_dataPrefix;    // e.g. L"c:\\...\\skyrim\\data\\" (lower-case, trailing backslash)
std::wstring g_cachePath;     // %LOCALAPPDATA%\Xarxes\BootCache.bin
uint64_t g_envFingerprint = 0;
bool g_mo2Detected = false;
bool g_replayMode = false;
bool g_dirty = false;
bool g_initialized = false;
bool g_forceRebuild = false;

// --- Original Win32 Function Pointers --------------------------------------------------------------
using FnFindFirstFileExW     = HANDLE(WINAPI*)(LPCWSTR, FINDEX_INFO_LEVELS, LPVOID, FINDEX_SEARCH_OPS, LPVOID, DWORD);
using FnFindFirstFileW       = HANDLE(WINAPI*)(LPCWSTR, LPWIN32_FIND_DATAW);
using FnFindNextFileW        = BOOL(WINAPI*)(HANDLE, LPWIN32_FIND_DATAW);
using FnFindFirstFileExA     = HANDLE(WINAPI*)(LPCSTR, FINDEX_INFO_LEVELS, LPVOID, FINDEX_SEARCH_OPS, LPVOID, DWORD);
using FnFindFirstFileA       = HANDLE(WINAPI*)(LPCSTR, LPWIN32_FIND_DATAA);
using FnFindNextFileA        = BOOL(WINAPI*)(HANDLE, LPWIN32_FIND_DATAA);
using FnFindClose            = BOOL(WINAPI*)(HANDLE);
using FnGetFileAttributesW   = DWORD(WINAPI*)(LPCWSTR);
using FnGetFileAttributesExW = BOOL(WINAPI*)(LPCWSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
using FnGetFileAttributesA   = DWORD(WINAPI*)(LPCSTR);
using FnGetFileAttributesExA = BOOL(WINAPI*)(LPCSTR, GET_FILEEX_INFO_LEVELS, LPVOID);

FnFindFirstFileExW     oFindFirstFileExW     = nullptr;
FnFindFirstFileW       oFindFirstFileW       = nullptr;
FnFindNextFileW        oFindNextFileW        = nullptr;
FnFindFirstFileExA     oFindFirstFileExA     = nullptr;
FnFindFirstFileA       oFindFirstFileA       = nullptr;
FnFindNextFileA        oFindNextFileA        = nullptr;
FnFindClose            oFindClose            = nullptr;
FnGetFileAttributesW   oGetFileAttributesW   = nullptr;
FnGetFileAttributesExW oGetFileAttributesExW = nullptr;
FnGetFileAttributesA   oGetFileAttributesA   = nullptr;
FnGetFileAttributesExA oGetFileAttributesExA = nullptr;

// --- Helpers ---------------------------------------------------------------------------------------
inline uint64_t Fnv1a64Update(uint64_t h, const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

inline uint64_t Fnv1a64(const void* data, size_t len) {
    return Fnv1a64Update(14695981039346656037ULL, data, len);
}

// Fast stack-based normalization (zero heap allocation on hot GetFileAttributes path).
bool NormalizePathToStack(const wchar_t* raw, wchar_t* buf, size_t cap, size_t& outLen) {
    outLen = 0;
    if (!raw || !raw[0] || !buf || cap < 2) return false;
    size_t len = 0;
    bool prevSlash = false;
    for (const wchar_t* p = raw; *p; ++p) {
        wchar_t ch = *p;
        if (ch == L'/') ch = L'\\';
        if (ch == L'\\') {
            if (prevSlash && len > 1) continue;
            prevSlash = true;
        } else {
            prevSlash = false;
            ch = static_cast<wchar_t>(towlower(ch));
        }
        if (len + 1 >= cap) return false;
        buf[len++] = ch;
    }
    while (len > 3 && buf[len - 1] == L'\\') --len;
    buf[len] = L'\0';
    outLen = len;
    return len > 0;
}

bool WideFromAcpStack(const char* s, wchar_t* buf, size_t cap, size_t& outLen) {
    outLen = 0;
    if (!s || !s[0] || !buf || cap < 2) return false;
    const int written = MultiByteToWideChar(CP_ACP, 0, s, -1, buf, static_cast<int>(cap));
    if (written <= 1) return false;
    outLen = static_cast<size_t>(written - 1);
    return true;
}

bool IsUnderDataDirSpan(const wchar_t* norm, size_t len) {
    if (g_dataPrefix.empty() || !norm) return false;
    const size_t pLen = g_dataPrefix.size();
    if (len + 1 == pLen) {
        return std::wcsncmp(norm, g_dataPrefix.c_str(), len) == 0;
    }
    return len >= pLen && std::wcsncmp(norm, g_dataPrefix.c_str(), pLen) == 0;
}

bool SplitDirAndNameSpan(const wchar_t* norm, size_t len, size_t& outDirLen,
                         const wchar_t*& outName, size_t& outNameLen) {
    if (!norm || len < 4) return false;
    size_t slash = len;
    while (slash > 0 && norm[slash - 1] != L'\\') --slash;
    if (slash <= 2 || slash >= len) return false;
    outDirLen = slash - 1;
    outName = norm + slash;
    outNameLen = len - slash;
    return outDirLen > 0 && outNameLen > 0;
}

void HashFileMeta(uint64_t& h, const wchar_t* path) {
    if (!oGetFileAttributesExW || !path || !path[0]) return;
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!oGetFileAttributesExW(path, GetFileExInfoStandard, &data)) {
        const uint8_t missing = 0;
        h = Fnv1a64Update(h, &missing, sizeof(missing));
        return;
    }
    const uint8_t present = 1;
    h = Fnv1a64Update(h, &present, sizeof(present));
    h = Fnv1a64Update(h, &data.dwFileAttributes, sizeof(data.dwFileAttributes));
    h = Fnv1a64Update(h, &data.ftLastWriteTime, sizeof(data.ftLastWriteTime));
    h = Fnv1a64Update(h, &data.nFileSizeHigh, sizeof(data.nFileSizeHigh));
    h = Fnv1a64Update(h, &data.nFileSizeLow, sizeof(data.nFileSizeLow));
}

// Lightweight SkyrimFastStart v1.0.2-style change detection:
// tracks plugins.txt, loadorder.txt, vortex.deployment.json, and Data\interface\.
uint64_t ComputeEnvFingerprint(const std::wstring& dataPrefix, const wchar_t* localAppData) {
    uint64_t h = 14695981039346656037ULL;
    if (localAppData && localAppData[0]) {
        const std::wstring skyrimLocal = std::wstring(localAppData) + L"\\Skyrim\\";
        HashFileMeta(h, (skyrimLocal + L"plugins.txt").c_str());
        HashFileMeta(h, (skyrimLocal + L"loadorder.txt").c_str());
    }
    // Check Vortex deployment manifest in Data\.
    HashFileMeta(h, (dataPrefix + L"vortex.deployment.json").c_str());
    if (dataPrefix.size() > 6 && oFindFirstFileW && oFindNextFileW && oFindClose) {
        const std::wstring ifacePattern = dataPrefix + L"interface\\*";
        WIN32_FIND_DATAW fd{};
        HANDLE fh = oFindFirstFileW(ifacePattern.c_str(), &fd);
        if (fh != INVALID_HANDLE_VALUE) {
            std::vector<std::wstring> names;
            do {
                if (fd.cFileName[0] == L'.' &&
                    (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
                    continue;
                }
                names.emplace_back(fd.cFileName);
                h = Fnv1a64Update(h, &fd.dwFileAttributes, sizeof(fd.dwFileAttributes));
                h = Fnv1a64Update(h, &fd.ftLastWriteTime, sizeof(fd.ftLastWriteTime));
                h = Fnv1a64Update(h, &fd.nFileSizeLow, sizeof(fd.nFileSizeLow));
            } while (oFindNextFileW(fh, &fd));
            oFindClose(fh);
            std::sort(names.begin(), names.end());
            for (const auto& n : names) {
                h = Fnv1a64Update(h, n.data(), n.size() * sizeof(wchar_t));
            }
        }
    }
    return h;
}

std::wstring ToWideAcp(const char* s) {
    if (!s || !s[0]) return {};
    const int need = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    if (need <= 1) return {};
    std::wstring out(static_cast<size_t>(need - 1), L'\0');
    MultiByteToWideChar(CP_ACP, 0, s, -1, &out[0], need);
    return out;
}

void WideToFindDataA(const WIN32_FIND_DATAW& w, WIN32_FIND_DATAA* a) {
    a->dwFileAttributes = w.dwFileAttributes;
    a->ftCreationTime = w.ftCreationTime;
    a->ftLastAccessTime = w.ftLastAccessTime;
    a->ftLastWriteTime = w.ftLastWriteTime;
    a->nFileSizeHigh = w.nFileSizeHigh;
    a->nFileSizeLow = w.nFileSizeLow;
    a->dwReserved0 = w.dwReserved0;
    a->dwReserved1 = w.dwReserved1;
    WideCharToMultiByte(CP_ACP, 0, w.cFileName, -1, a->cFileName, MAX_PATH, nullptr, nullptr);
    WideCharToMultiByte(CP_ACP, 0, w.cAlternateFileName, -1, a->cAlternateFileName, 14, nullptr, nullptr);
}

void EntryToFindDataW(const CachedEntry& e, WIN32_FIND_DATAW* w) {
    std::memset(w, 0, sizeof(*w));
    w->dwFileAttributes = e.attributes;
    w->ftCreationTime = e.ftCreation;
    w->ftLastAccessTime = e.ftLastAccess;
    w->ftLastWriteTime = e.ftLastWrite;
    w->nFileSizeHigh = e.nFileSizeHigh;
    w->nFileSizeLow = e.nFileSizeLow;
    wcsncpy_s(w->cFileName, e.name.c_str(), _TRUNCATE);
}

CachedEntry FindDataWToEntry(const WIN32_FIND_DATAW& w) {
    CachedEntry e;
    e.name = w.cFileName;
    e.attributes = w.dwFileAttributes;
    e.ftCreation = w.ftCreationTime;
    e.ftLastAccess = w.ftLastAccessTime;
    e.ftLastWrite = w.ftLastWriteTime;
    e.nFileSizeHigh = w.nFileSizeHigh;
    e.nFileSizeLow = w.nFileSizeLow;
    return e;
}

std::wstring NormalizeLower(const std::wstring& raw) {
    std::wstring s;
    s.reserve(raw.size());
    bool prevSlash = false;
    for (wchar_t ch : raw) {
        if (ch == L'/') ch = L'\\';
        if (ch == L'\\') {
            if (prevSlash && s.size() > 1) continue;
            prevSlash = true;
        } else {
            prevSlash = false;
            ch = static_cast<wchar_t>(towlower(ch));
        }
        s.push_back(ch);
    }
    while (s.size() > 3 && s.back() == L'\\') s.pop_back();
    return s;
}

bool IsUnderDataDir(const std::wstring& normPath) {
    if (g_dataPrefix.empty()) return false;
    if (normPath.size() + 1 == g_dataPrefix.size()) {
        return std::wcsncmp(normPath.c_str(), g_dataPrefix.c_str(), normPath.size()) == 0;
    }
    return normPath.size() >= g_dataPrefix.size() &&
           normPath.compare(0, g_dataPrefix.size(), g_dataPrefix) == 0;
}

// Case-insensitive Windows wildcard match supporting '*' and '?' (and '*.*' matching all names).
bool MatchWildcard(const wchar_t* pat, const wchar_t* str) {
    if (std::wcscmp(pat, L"*") == 0 || std::wcscmp(pat, L"*.*") == 0) return true;
    const wchar_t* p = pat;
    const wchar_t* s = str;
    const wchar_t* star = nullptr;
    const wchar_t* ss = nullptr;
    while (*s) {
        const wchar_t pc = static_cast<wchar_t>(towlower(*p));
        const wchar_t sc = static_cast<wchar_t>(towlower(*s));
        if (pc == L'?' || pc == sc) {
            ++p;
            ++s;
        } else if (pc == L'*') {
            star = p++;
            ss = s;
        } else if (star) {
            p = star + 1;
            s = ++ss;
        } else {
            return false;
        }
    }
    while (*p == L'*') ++p;
    return *p == L'\0';
}

bool SplitDirAndPattern(const std::wstring& normPath, std::wstring& outDir, std::wstring& outPat) {
    const size_t slash = normPath.rfind(L'\\');
    if (slash == std::wstring::npos || slash < 2) return false;
    outDir = normPath.substr(0, slash);
    outPat = normPath.substr(slash + 1);
    return !outDir.empty() && !outPat.empty();
}

void RebuildDirIndex(CachedDir& dir) {
    dir.index.clear();
    dir.index.reserve(dir.entries.size());
    for (size_t i = 0; i < dir.entries.size(); ++i) {
        dir.index[NormalizeLower(dir.entries[i].name)] = i;
    }
}

bool IsVirtHandle(HANDLE h) {
    const uintptr_t v = reinterpret_cast<uintptr_t>(h);
    return (v & kVirtHandleMask) == kVirtHandleBase;
}

// --- Disk Persistence (256 KB buffered bulk I/O, zero MapViewOfFile VA cost) -------------------------
constexpr DWORD kIoBufferBytes = 256u * 1024u;
ULONGLONG g_loadMs = 0;

struct BulkReader {
    HANDLE h = INVALID_HANDLE_VALUE;
    std::vector<uint8_t> buf;
    size_t pos = 0;
    size_t len = 0;

    explicit BulkReader(HANDLE handle) : h(handle), buf(kIoBufferBytes) {}

    bool Read(void* dst, size_t n) {
        auto* out = static_cast<uint8_t*>(dst);
        while (n > 0) {
            if (pos >= len) {
                DWORD got = 0;
                if (!ReadFile(h, buf.data(), kIoBufferBytes, &got, nullptr) || got == 0) return false;
                pos = 0;
                len = got;
            }
            const size_t avail = len - pos;
            const size_t take = std::min(avail, n);
            std::memcpy(out, buf.data() + pos, take);
            pos += take;
            out += take;
            n -= take;
        }
        return true;
    }
};

struct BulkWriter {
    HANDLE h = INVALID_HANDLE_VALUE;
    std::vector<uint8_t> buf;
    size_t pos = 0;

    explicit BulkWriter(HANDLE handle) : h(handle), buf(kIoBufferBytes) {}

    bool Flush() {
        if (pos == 0) return true;
        DWORD written = 0;
        const bool ok = WriteFile(h, buf.data(), static_cast<DWORD>(pos), &written, nullptr) && written == pos;
        pos = 0;
        return ok;
    }

    bool Write(const void* src, size_t n) {
        const auto* in = static_cast<const uint8_t*>(src);
        while (n > 0) {
            if (pos >= buf.size() && !Flush()) return false;
            const size_t space = buf.size() - pos;
            const size_t take = std::min(space, n);
            std::memcpy(buf.data() + pos, in, take);
            pos += take;
            in += take;
            n -= take;
        }
        return true;
    }
};

bool LoadCacheFromDisk() {
    if (g_cachePath.empty() || g_forceRebuild) return false;
    const ULONGLONG t0 = GetTickCount64();
    HANDLE h = CreateFileW(g_cachePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    BulkReader br(h);
    CacheHeader hdr{};
    const uint64_t expectedHash = Fnv1a64(g_dataPrefix.data(), g_dataPrefix.size() * sizeof(wchar_t));
    bool ok = br.Read(&hdr, sizeof(hdr)) &&
              hdr.magic == kCacheMagic &&
              hdr.version == kCacheVersion &&
              hdr.dataPathHash == expectedHash &&
              hdr.envFingerprint == g_envFingerprint &&
              hdr.dirCount < 200000u;

    std::unordered_map<std::wstring, CachedDir> loaded;
    if (ok) {
        loaded.reserve(hdr.dirCount);
        for (uint32_t d = 0; d < hdr.dirCount && ok; ++d) {
            uint32_t keyLen = 0, entryCount = 0;
            if (!br.Read(&keyLen, sizeof(keyLen)) || keyLen > 4096) { ok = false; break; }
            std::wstring key(keyLen, L'\0');
            if (keyLen > 0 && !br.Read(&key[0], keyLen * sizeof(wchar_t))) { ok = false; break; }
            if (!br.Read(&entryCount, sizeof(entryCount)) || entryCount > 200000u) { ok = false; break; }
            CachedDir cd;
            cd.entries.reserve(entryCount);
            for (uint32_t e = 0; e < entryCount && ok; ++e) {
                uint16_t nameLen = 0;
                if (!br.Read(&nameLen, sizeof(nameLen)) || nameLen > 1024) { ok = false; break; }
                CachedEntry ce;
                ce.name.resize(nameLen);
                if (nameLen > 0 && !br.Read(&ce.name[0], nameLen * sizeof(wchar_t))) { ok = false; break; }
                if (!br.Read(&ce.attributes, sizeof(ce.attributes)) ||
                    !br.Read(&ce.ftCreation, sizeof(ce.ftCreation)) ||
                    !br.Read(&ce.ftLastAccess, sizeof(ce.ftLastAccess)) ||
                    !br.Read(&ce.ftLastWrite, sizeof(ce.ftLastWrite)) ||
                    !br.Read(&ce.nFileSizeHigh, sizeof(ce.nFileSizeHigh)) ||
                    !br.Read(&ce.nFileSizeLow, sizeof(ce.nFileSizeLow))) {
                    ok = false; break;
                }
                cd.entries.push_back(std::move(ce));
            }
            if (ok) {
                RebuildDirIndex(cd);
                loaded[std::move(key)] = std::move(cd);
            }
        }
    }
    CloseHandle(h);
    if (!ok || loaded.empty()) return false;

    AcquireSRWLockExclusive(&g_cacheLock);
    g_dirs = std::move(loaded);
    ReleaseSRWLockExclusive(&g_cacheLock);
    g_loadMs = GetTickCount64() - t0;
    return true;
}

bool SaveCacheToDisk() {
    if (g_cachePath.empty() || !g_dirty) return false;

    const size_t sep = g_cachePath.rfind(L'\\');
    if (sep != std::wstring::npos) {
        CreateDirectoryW(g_cachePath.substr(0, sep).c_str(), nullptr);
    }

    const std::wstring tmpPath = g_cachePath + L".tmp";
    HANDLE h = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    BulkWriter bw(h);
    AcquireSRWLockShared(&g_cacheLock);
    CacheHeader hdr{};
    hdr.magic = kCacheMagic;
    hdr.version = kCacheVersion;
    hdr.dataPathHash = Fnv1a64(g_dataPrefix.data(), g_dataPrefix.size() * sizeof(wchar_t));
    hdr.envFingerprint = g_envFingerprint;
    hdr.dirCount = static_cast<uint32_t>(g_dirs.size());
    hdr.reserved = 0;

    bool ok = bw.Write(&hdr, sizeof(hdr));
    for (const auto& kv : g_dirs) {
        if (!ok) break;
        const uint32_t keyLen = static_cast<uint32_t>(kv.first.size());
        const uint32_t cnt = static_cast<uint32_t>(kv.second.entries.size());
        ok = bw.Write(&keyLen, sizeof(keyLen)) &&
             (keyLen == 0 || bw.Write(kv.first.data(), keyLen * sizeof(wchar_t))) &&
             bw.Write(&cnt, sizeof(cnt));
        for (const auto& ce : kv.second.entries) {
            if (!ok) break;
            const uint16_t nameLen = static_cast<uint16_t>(std::min<size_t>(ce.name.size(), 1024));
            ok = bw.Write(&nameLen, sizeof(nameLen)) &&
                 (nameLen == 0 || bw.Write(ce.name.data(), nameLen * sizeof(wchar_t))) &&
                 bw.Write(&ce.attributes, sizeof(ce.attributes)) &&
                 bw.Write(&ce.ftCreation, sizeof(ce.ftCreation)) &&
                 bw.Write(&ce.ftLastAccess, sizeof(ce.ftLastAccess)) &&
                 bw.Write(&ce.ftLastWrite, sizeof(ce.ftLastWrite)) &&
                 bw.Write(&ce.nFileSizeHigh, sizeof(ce.nFileSizeHigh)) &&
                 bw.Write(&ce.nFileSizeLow, sizeof(ce.nFileSizeLow));
        }
    }
    ReleaseSRWLockShared(&g_cacheLock);
    if (ok) ok = bw.Flush();
    CloseHandle(h);

    if (!ok) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return MoveFileExW(tmpPath.c_str(), g_cachePath.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
}

// --- Core Cache Lookup / Recording -----------------------------------------------------------------
// Returns: 1 = served virtual handle, 0 = pass through to OS (optionally record if outRecDir non-empty),
//         -1 = served ERROR_FILE_NOT_FOUND (directory known cached, pattern matched zero entries).
int CoreFindFirst(const wchar_t* rawPath, FINDEX_SEARCH_OPS searchOp, WIN32_FIND_DATAW* outData,
                  HANDLE& outVirtHandle, std::wstring& outRecDir) {
    outVirtHandle = INVALID_HANDLE_VALUE;
    outRecDir.clear();
    if (!g_bootCacheActive || !rawPath || !rawPath[0] || !outData) return 0;

    const std::wstring norm = NormalizeLower(rawPath);
    std::wstring dirKey, pattern;
    if (!SplitDirAndPattern(norm, dirKey, pattern)) return 0;
    if (!IsUnderDataDir(dirKey)) return 0;

    const bool dirsOnly = (searchOp == FindExSearchLimitToDirectories);
    const bool isFullScan = (pattern == L"*" || pattern == L"*.*");

    AcquireSRWLockShared(&g_cacheLock);
    const auto it = g_dirs.find(dirKey);
    if (it != g_dirs.end()) {
        const CachedDir& cd = it->second;
        for (size_t i = 0; i < cd.entries.size(); ++i) {
            const CachedEntry& e = cd.entries[i];
            if (dirsOnly && !(e.attributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (!MatchWildcard(pattern.c_str(), e.name.c_str())) continue;

            EntryToFindDataW(e, outData);
            ReleaseSRWLockShared(&g_cacheLock);

            AcquireSRWLockExclusive(&g_cacheLock);
            const uintptr_t vh = kVirtHandleBase | (g_nextVirtId++ & 0xFFFFu);
            VirtualSearch vs;
            vs.dir = &g_dirs[dirKey];
            vs.pattern = pattern;
            vs.dirsOnly = dirsOnly;
            vs.cursor = i + 1;
            g_virtSearches[vh] = std::move(vs);
            ReleaseSRWLockExclusive(&g_cacheLock);

            outVirtHandle = reinterpret_cast<HANDLE>(vh);
            InterlockedIncrement64(&g_bcDirHits);
            return 1;
        }
        ReleaseSRWLockShared(&g_cacheLock);
        InterlockedIncrement64(&g_bcDirHits);
        SetLastError(ERROR_FILE_NOT_FOUND);
        return -1;
    }
    ReleaseSRWLockShared(&g_cacheLock);

    InterlockedIncrement64(&g_bcDirMisses);
    if (!g_replayMode && isFullScan && !dirsOnly) {
        outRecDir = std::move(dirKey);
    }
    return 0;
}

bool ServeVirtualNext(HANDLE h, WIN32_FIND_DATAW* outData) {
    AcquireSRWLockExclusive(&g_cacheLock);
    const auto it = g_virtSearches.find(reinterpret_cast<uintptr_t>(h));
    if (it == g_virtSearches.end() || !it->second.dir) {
        ReleaseSRWLockExclusive(&g_cacheLock);
        SetLastError(ERROR_INVALID_HANDLE);
        return false;
    }
    VirtualSearch& vs = it->second;
    const auto& entries = vs.dir->entries;
    while (vs.cursor < entries.size()) {
        const CachedEntry& e = entries[vs.cursor++];
        if (vs.dirsOnly && !(e.attributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (!MatchWildcard(vs.pattern.c_str(), e.name.c_str())) continue;
        EntryToFindDataW(e, outData);
        ReleaseSRWLockExclusive(&g_cacheLock);
        return true;
    }
    ReleaseSRWLockExclusive(&g_cacheLock);
    SetLastError(ERROR_NO_MORE_FILES);
    return false;
}

void BeginRecord(HANDLE realH, const std::wstring& dirKey, const WIN32_FIND_DATAW& firstEntry) {
    if (realH == INVALID_HANDLE_VALUE || dirKey.empty()) return;
    AcquireSRWLockExclusive(&g_cacheLock);
    ActiveRecord rec;
    rec.dirKey = dirKey;
    rec.entries.push_back(FindDataWToEntry(firstEntry));
    g_activeRecords[realH] = std::move(rec);
    ReleaseSRWLockExclusive(&g_cacheLock);
}

void RecordNext(HANDLE realH, BOOL ok, DWORD lastErr, const WIN32_FIND_DATAW* entry) {
    AcquireSRWLockExclusive(&g_cacheLock);
    const auto it = g_activeRecords.find(realH);
    if (it != g_activeRecords.end()) {
        if (ok && entry) {
            it->second.entries.push_back(FindDataWToEntry(*entry));
        } else if (!ok && lastErr == ERROR_NO_MORE_FILES) {
            if (g_dirs.find(it->second.dirKey) == g_dirs.end()) {
                CachedDir cd;
                cd.entries = std::move(it->second.entries);
                RebuildDirIndex(cd);
                g_dirs[it->second.dirKey] = std::move(cd);
                g_dirty = true;
            }
            g_activeRecords.erase(it);
        }
    }
    ReleaseSRWLockExclusive(&g_cacheLock);
}

bool LookupCachedAttrFast(const wchar_t* norm, size_t normLen, CachedEntry& outEntry, bool& outFound) {
    outFound = false;
    if (!g_bootCacheActive || !norm || normLen == 0) return false;
    size_t dirLen = 0, nameLen = 0;
    const wchar_t* namePtr = nullptr;
    if (!SplitDirAndNameSpan(norm, normLen, dirLen, namePtr, nameLen)) return false;
    if (!IsUnderDataDirSpan(norm, dirLen)) return false;

    thread_local std::wstring tl_dirKey;
    thread_local std::wstring tl_name;
    tl_dirKey.assign(norm, dirLen);
    tl_name.assign(namePtr, nameLen);

    AcquireSRWLockShared(&g_cacheLock);
    const auto dit = g_dirs.find(tl_dirKey);
    if (dit == g_dirs.end()) {
        ReleaseSRWLockShared(&g_cacheLock);
        InterlockedIncrement64(&g_bcAttrMisses);
        return false;
    }
    const auto eit = dit->second.index.find(tl_name);
    if (eit != dit->second.index.end()) {
        outEntry = dit->second.entries[eit->second];
        outFound = true;
    }
    ReleaseSRWLockShared(&g_cacheLock);
    InterlockedIncrement64(&g_bcAttrHits);
    return true;
}

bool LookupExtraAttr(const std::wstring& normPath, bool needFullData, ExtraAttrEntry& outEntry) {
    if (!g_bootCacheActive || normPath.empty() || !IsUnderDataDir(normPath)) return false;
    AcquireSRWLockShared(&g_cacheLock);
    const auto it = g_extraAttrs.find(normPath);
    if (it != g_extraAttrs.end() && (!needFullData || !it->second.exists || it->second.hasFullData)) {
        outEntry = it->second;
        ReleaseSRWLockShared(&g_cacheLock);
        InterlockedIncrement64(&g_bcAttrHits);
        return true;
    }
    ReleaseSRWLockShared(&g_cacheLock);
    return false;
}

void StoreExtraAttrBasic(const std::wstring& normPath, DWORD attrs, DWORD lastErr) {
    if (!g_bootCacheActive || normPath.empty() || !IsUnderDataDir(normPath)) return;
    AcquireSRWLockExclusive(&g_cacheLock);
    if (g_extraAttrs.size() < kMaxExtraAttrs || g_extraAttrs.find(normPath) != g_extraAttrs.end()) {
        ExtraAttrEntry& e = g_extraAttrs[normPath];
        if (!e.hasFullData) {
            e.exists = (attrs != INVALID_FILE_ATTRIBUTES);
            e.attributes = attrs;
            e.lastError = lastErr;
        }
    }
    ReleaseSRWLockExclusive(&g_cacheLock);
}

void StoreExtraAttrFull(const std::wstring& normPath, BOOL ok, const WIN32_FILE_ATTRIBUTE_DATA* info, DWORD lastErr) {
    if (!g_bootCacheActive || normPath.empty() || !IsUnderDataDir(normPath)) return;
    AcquireSRWLockExclusive(&g_cacheLock);
    if (g_extraAttrs.size() < kMaxExtraAttrs || g_extraAttrs.find(normPath) != g_extraAttrs.end()) {
        ExtraAttrEntry& e = g_extraAttrs[normPath];
        e.exists = (ok != FALSE);
        e.lastError = lastErr;
        if (ok && info) {
            e.hasFullData = true;
            e.attributes = info->dwFileAttributes;
            e.full = *info;
        } else {
            e.hasFullData = false;
            e.attributes = INVALID_FILE_ATTRIBUTES;
        }
    }
    ReleaseSRWLockExclusive(&g_cacheLock);
}

// --- Detour Functions ------------------------------------------------------------------------------
HANDLE WINAPI hkFindFirstFileExW(LPCWSTR lpFileName, FINDEX_INFO_LEVELS infoLevel, LPVOID lpFindFileData,
                                 FINDEX_SEARCH_OPS searchOp, LPVOID lpSearchFilter, DWORD dwFlags) {
    if (!g_bootCacheActive || infoLevel != FindExInfoStandard || !lpFindFileData)
        return oFindFirstFileExW(lpFileName, infoLevel, lpFindFileData, searchOp, lpSearchFilter, dwFlags);
    HANDLE vh = INVALID_HANDLE_VALUE;
    std::wstring recDir;
    const int rc = CoreFindFirst(lpFileName, searchOp, static_cast<WIN32_FIND_DATAW*>(lpFindFileData), vh, recDir);
    if (rc == 1) return vh;
    if (rc == -1) return INVALID_HANDLE_VALUE;
    HANDLE realH = oFindFirstFileExW(lpFileName, infoLevel, lpFindFileData, searchOp, lpSearchFilter, dwFlags);
    if (!recDir.empty() && realH != INVALID_HANDLE_VALUE) {
        BeginRecord(realH, recDir, *static_cast<WIN32_FIND_DATAW*>(lpFindFileData));
    }
    return realH;
}

HANDLE WINAPI hkFindFirstFileW(LPCWSTR lpFileName, LPWIN32_FIND_DATAW lpFindFileData) {
    if (!g_bootCacheActive || !lpFindFileData) return oFindFirstFileW(lpFileName, lpFindFileData);
    HANDLE vh = INVALID_HANDLE_VALUE;
    std::wstring recDir;
    const int rc = CoreFindFirst(lpFileName, FindExSearchNameMatch, lpFindFileData, vh, recDir);
    if (rc == 1) return vh;
    if (rc == -1) return INVALID_HANDLE_VALUE;
    HANDLE realH = oFindFirstFileW(lpFileName, lpFindFileData);
    if (!recDir.empty() && realH != INVALID_HANDLE_VALUE) {
        BeginRecord(realH, recDir, *lpFindFileData);
    }
    return realH;
}

HANDLE WINAPI hkFindFirstFileExA(LPCSTR lpFileName, FINDEX_INFO_LEVELS infoLevel, LPVOID lpFindFileData,
                                 FINDEX_SEARCH_OPS searchOp, LPVOID lpSearchFilter, DWORD dwFlags) {
    if (!g_bootCacheActive || infoLevel != FindExInfoStandard || !lpFindFileData)
        return oFindFirstFileExA(lpFileName, infoLevel, lpFindFileData, searchOp, lpSearchFilter, dwFlags);
    const std::wstring wPath = ToWideAcp(lpFileName);
    WIN32_FIND_DATAW wData{};
    HANDLE vh = INVALID_HANDLE_VALUE;
    std::wstring recDir;
    const int rc = CoreFindFirst(wPath.c_str(), searchOp, &wData, vh, recDir);
    if (rc == 1) {
        WideToFindDataA(wData, static_cast<WIN32_FIND_DATAA*>(lpFindFileData));
        return vh;
    }
    if (rc == -1) return INVALID_HANDLE_VALUE;
    if (!recDir.empty() && oFindFirstFileExW) {
        HANDLE realH = oFindFirstFileExW(wPath.c_str(), infoLevel, &wData, searchOp, lpSearchFilter, dwFlags);
        if (realH != INVALID_HANDLE_VALUE) {
            WideToFindDataA(wData, static_cast<WIN32_FIND_DATAA*>(lpFindFileData));
            BeginRecord(realH, recDir, wData);
        }
        return realH;
    }
    return oFindFirstFileExA(lpFileName, infoLevel, lpFindFileData, searchOp, lpSearchFilter, dwFlags);
}

HANDLE WINAPI hkFindFirstFileA(LPCSTR lpFileName, LPWIN32_FIND_DATAA lpFindFileData) {
    if (!g_bootCacheActive || !lpFindFileData) return oFindFirstFileA(lpFileName, lpFindFileData);
    const std::wstring wPath = ToWideAcp(lpFileName);
    WIN32_FIND_DATAW wData{};
    HANDLE vh = INVALID_HANDLE_VALUE;
    std::wstring recDir;
    const int rc = CoreFindFirst(wPath.c_str(), FindExSearchNameMatch, &wData, vh, recDir);
    if (rc == 1) {
        WideToFindDataA(wData, lpFindFileData);
        return vh;
    }
    if (rc == -1) return INVALID_HANDLE_VALUE;
    if (!recDir.empty() && oFindFirstFileW) {
        HANDLE realH = oFindFirstFileW(wPath.c_str(), &wData);
        if (realH != INVALID_HANDLE_VALUE) {
            WideToFindDataA(wData, lpFindFileData);
            BeginRecord(realH, recDir, wData);
        }
        return realH;
    }
    return oFindFirstFileA(lpFileName, lpFindFileData);
}

BOOL WINAPI hkFindNextFileW(HANDLE h, LPWIN32_FIND_DATAW lpFindFileData) {
    if (IsVirtHandle(h)) return ServeVirtualNext(h, lpFindFileData);
    if (!g_bootCacheActive) return oFindNextFileW(h, lpFindFileData);
    const BOOL ok = oFindNextFileW(h, lpFindFileData);
    const DWORD err = ok ? 0 : GetLastError();
    RecordNext(h, ok, err, lpFindFileData);
    if (!ok) SetLastError(err);
    return ok;
}

BOOL WINAPI hkFindNextFileA(HANDLE h, LPWIN32_FIND_DATAA lpFindFileData) {
    if (IsVirtHandle(h)) {
        WIN32_FIND_DATAW wData{};
        if (!ServeVirtualNext(h, &wData)) return FALSE;
        WideToFindDataA(wData, lpFindFileData);
        return TRUE;
    }
    if (!g_bootCacheActive) return oFindNextFileA(h, lpFindFileData);
    bool recording = false;
    AcquireSRWLockShared(&g_cacheLock);
    recording = g_activeRecords.find(h) != g_activeRecords.end();
    ReleaseSRWLockShared(&g_cacheLock);
    if (recording && oFindNextFileW) {
        WIN32_FIND_DATAW wData{};
        const BOOL ok = oFindNextFileW(h, &wData);
        const DWORD err = ok ? 0 : GetLastError();
        RecordNext(h, ok, err, ok ? &wData : nullptr);
        if (ok) WideToFindDataA(wData, lpFindFileData);
        else SetLastError(err);
        return ok;
    }
    return oFindNextFileA(h, lpFindFileData);
}

BOOL WINAPI hkFindClose(HANDLE h) {
    if (IsVirtHandle(h)) {
        AcquireSRWLockExclusive(&g_cacheLock);
        g_virtSearches.erase(reinterpret_cast<uintptr_t>(h));
        ReleaseSRWLockExclusive(&g_cacheLock);
        return TRUE;
    }
    AcquireSRWLockExclusive(&g_cacheLock);
    g_activeRecords.erase(h);
    ReleaseSRWLockExclusive(&g_cacheLock);
    return oFindClose(h);
}

DWORD WINAPI hkGetFileAttributesW(LPCWSTR lpFileName) {
    if (!g_bootCacheActive || !lpFileName || !lpFileName[0]) return oGetFileAttributesW(lpFileName);
    wchar_t normBuf[520];
    size_t normLen = 0;
    const bool stacked = NormalizePathToStack(lpFileName, normBuf, 520, normLen);
    CachedEntry e;
    bool found = false;
    if (stacked && LookupCachedAttrFast(normBuf, normLen, e, found)) {
        if (!found) { SetLastError(ERROR_FILE_NOT_FOUND); return INVALID_FILE_ATTRIBUTES; }
        return e.attributes;
    }
    thread_local std::wstring tl_norm;
    if (stacked) tl_norm.assign(normBuf, normLen);
    else tl_norm = NormalizeLower(lpFileName);
    ExtraAttrEntry ex;
    if (LookupExtraAttr(tl_norm, false, ex)) {
        if (!ex.exists) SetLastError(ex.lastError);
        return ex.attributes;
    }
    const DWORD res = oGetFileAttributesW(lpFileName);
    const DWORD err = (res == INVALID_FILE_ATTRIBUTES) ? GetLastError() : 0;
    StoreExtraAttrBasic(tl_norm, res, err);
    if (res == INVALID_FILE_ATTRIBUTES) SetLastError(err);
    return res;
}

DWORD WINAPI hkGetFileAttributesA(LPCSTR lpFileName) {
    if (!g_bootCacheActive || !lpFileName || !lpFileName[0]) return oGetFileAttributesA(lpFileName);
    wchar_t wideBuf[520];
    wchar_t normBuf[520];
    size_t wideLen = 0, normLen = 0;
    const bool stacked = WideFromAcpStack(lpFileName, wideBuf, 520, wideLen) &&
                         NormalizePathToStack(wideBuf, normBuf, 520, normLen);
    CachedEntry e;
    bool found = false;
    if (stacked && LookupCachedAttrFast(normBuf, normLen, e, found)) {
        if (!found) { SetLastError(ERROR_FILE_NOT_FOUND); return INVALID_FILE_ATTRIBUTES; }
        return e.attributes;
    }
    thread_local std::wstring tl_norm;
    if (stacked) tl_norm.assign(normBuf, normLen);
    else tl_norm = NormalizeLower(ToWideAcp(lpFileName));
    ExtraAttrEntry ex;
    if (LookupExtraAttr(tl_norm, false, ex)) {
        if (!ex.exists) SetLastError(ex.lastError);
        return ex.attributes;
    }
    const DWORD res = oGetFileAttributesA(lpFileName);
    const DWORD err = (res == INVALID_FILE_ATTRIBUTES) ? GetLastError() : 0;
    StoreExtraAttrBasic(tl_norm, res, err);
    if (res == INVALID_FILE_ATTRIBUTES) SetLastError(err);
    return res;
}

BOOL WINAPI hkGetFileAttributesExW(LPCWSTR lpFileName, GET_FILEEX_INFO_LEVELS infoLevel, LPVOID lpFileInfo) {
    if (!g_bootCacheActive || infoLevel != GetFileExInfoStandard || !lpFileInfo || !lpFileName || !lpFileName[0])
        return oGetFileAttributesExW(lpFileName, infoLevel, lpFileInfo);
    wchar_t normBuf[520];
    size_t normLen = 0;
    const bool stacked = NormalizePathToStack(lpFileName, normBuf, 520, normLen);
    CachedEntry e;
    bool found = false;
    if (stacked && LookupCachedAttrFast(normBuf, normLen, e, found)) {
        if (!found) { SetLastError(ERROR_FILE_NOT_FOUND); return FALSE; }
        auto* out = static_cast<WIN32_FILE_ATTRIBUTE_DATA*>(lpFileInfo);
        out->dwFileAttributes = e.attributes;
        out->ftCreationTime = e.ftCreation;
        out->ftLastAccessTime = e.ftLastAccess;
        out->ftLastWriteTime = e.ftLastWrite;
        out->nFileSizeHigh = e.nFileSizeHigh;
        out->nFileSizeLow = e.nFileSizeLow;
        return TRUE;
    }
    thread_local std::wstring tl_norm;
    if (stacked) tl_norm.assign(normBuf, normLen);
    else tl_norm = NormalizeLower(lpFileName);
    ExtraAttrEntry ex;
    if (LookupExtraAttr(tl_norm, true, ex)) {
        if (!ex.exists) { SetLastError(ex.lastError); return FALSE; }
        *static_cast<WIN32_FILE_ATTRIBUTE_DATA*>(lpFileInfo) = ex.full;
        return TRUE;
    }
    const BOOL ok = oGetFileAttributesExW(lpFileName, infoLevel, lpFileInfo);
    const DWORD err = ok ? 0 : GetLastError();
    StoreExtraAttrFull(tl_norm, ok, static_cast<const WIN32_FILE_ATTRIBUTE_DATA*>(lpFileInfo), err);
    if (!ok) SetLastError(err);
    return ok;
}

BOOL WINAPI hkGetFileAttributesExA(LPCSTR lpFileName, GET_FILEEX_INFO_LEVELS infoLevel, LPVOID lpFileInfo) {
    if (!g_bootCacheActive || infoLevel != GetFileExInfoStandard || !lpFileInfo || !lpFileName || !lpFileName[0])
        return oGetFileAttributesExA(lpFileName, infoLevel, lpFileInfo);
    wchar_t wideBuf[520];
    wchar_t normBuf[520];
    size_t wideLen = 0, normLen = 0;
    const bool stacked = WideFromAcpStack(lpFileName, wideBuf, 520, wideLen) &&
                         NormalizePathToStack(wideBuf, normBuf, 520, normLen);
    CachedEntry e;
    bool found = false;
    if (stacked && LookupCachedAttrFast(normBuf, normLen, e, found)) {
        if (!found) { SetLastError(ERROR_FILE_NOT_FOUND); return FALSE; }
        auto* out = static_cast<WIN32_FILE_ATTRIBUTE_DATA*>(lpFileInfo);
        out->dwFileAttributes = e.attributes;
        out->ftCreationTime = e.ftCreation;
        out->ftLastAccessTime = e.ftLastAccess;
        out->ftLastWriteTime = e.ftLastWrite;
        out->nFileSizeHigh = e.nFileSizeHigh;
        out->nFileSizeLow = e.nFileSizeLow;
        return TRUE;
    }
    thread_local std::wstring tl_norm;
    if (stacked) tl_norm.assign(normBuf, normLen);
    else tl_norm = NormalizeLower(ToWideAcp(lpFileName));
    ExtraAttrEntry ex;
    if (LookupExtraAttr(tl_norm, true, ex)) {
        if (!ex.exists) { SetLastError(ex.lastError); return FALSE; }
        *static_cast<WIN32_FILE_ATTRIBUTE_DATA*>(lpFileInfo) = ex.full;
        return TRUE;
    }
    const BOOL ok = oGetFileAttributesExA(lpFileName, infoLevel, lpFileInfo);
    const DWORD err = ok ? 0 : GetLastError();
    StoreExtraAttrFull(tl_norm, ok, static_cast<const WIN32_FILE_ATTRIBUTE_DATA*>(lpFileInfo), err);
    if (!ok) SetLastError(err);
    return ok;
}

// --- Zero-Dependency x86 IAT Hooker ----------------------------------------------------------------
struct HookSpec {
    const char* name;
    void* detour;
    void** orig;
};

HookSpec g_hooks[] = {
    { "FindFirstFileExW",     reinterpret_cast<void*>(&hkFindFirstFileExW),     reinterpret_cast<void**>(&oFindFirstFileExW) },
    { "FindFirstFileW",       reinterpret_cast<void*>(&hkFindFirstFileW),       reinterpret_cast<void**>(&oFindFirstFileW) },
    { "FindNextFileW",        reinterpret_cast<void*>(&hkFindNextFileW),        reinterpret_cast<void**>(&oFindNextFileW) },
    { "FindFirstFileExA",     reinterpret_cast<void*>(&hkFindFirstFileExA),     reinterpret_cast<void**>(&oFindFirstFileExA) },
    { "FindFirstFileA",       reinterpret_cast<void*>(&hkFindFirstFileA),       reinterpret_cast<void**>(&oFindFirstFileA) },
    { "FindNextFileA",        reinterpret_cast<void*>(&hkFindNextFileA),        reinterpret_cast<void**>(&oFindNextFileA) },
    { "FindClose",            reinterpret_cast<void*>(&hkFindClose),            reinterpret_cast<void**>(&oFindClose) },
    { "GetFileAttributesW",   reinterpret_cast<void*>(&hkGetFileAttributesW),   reinterpret_cast<void**>(&oGetFileAttributesW) },
    { "GetFileAttributesExW", reinterpret_cast<void*>(&hkGetFileAttributesExW), reinterpret_cast<void**>(&oGetFileAttributesExW) },
    { "GetFileAttributesA",   reinterpret_cast<void*>(&hkGetFileAttributesA),   reinterpret_cast<void**>(&oGetFileAttributesA) },
    { "GetFileAttributesExA", reinterpret_cast<void*>(&hkGetFileAttributesExA), reinterpret_cast<void**>(&oGetFileAttributesExA) },
};

uint32_t PatchModuleIat(HMODULE mod) {
    if (!mod) return 0;
    uint32_t patched = 0;
    const auto base = reinterpret_cast<uintptr_t>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;

    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size) return 0;

    const auto* imp = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
    for (; imp->Name; ++imp) {
        const char* dll = reinterpret_cast<const char*>(base + imp->Name);
        if (_stricmp(dll, "kernel32.dll") != 0 && _stricmp(dll, "kernelbase.dll") != 0) continue;
        if (!imp->OriginalFirstThunk || !imp->FirstThunk) continue;

        auto* origThunk = reinterpret_cast<const IMAGE_THUNK_DATA32*>(base + imp->OriginalFirstThunk);
        auto* iatThunk  = reinterpret_cast<IMAGE_THUNK_DATA32*>(base + imp->FirstThunk);
        for (; origThunk->u1.AddressOfData; ++origThunk, ++iatThunk) {
            if (IMAGE_SNAP_BY_ORDINAL32(origThunk->u1.Ordinal)) continue;
            const auto* ibn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + origThunk->u1.AddressOfData);
            const char* fnName = reinterpret_cast<const char*>(ibn->Name);
            for (const auto& hs : g_hooks) {
                if (std::strcmp(fnName, hs.name) != 0) continue;
                void* curFn = reinterpret_cast<void*>(static_cast<uintptr_t>(iatThunk->u1.Function));
                if (curFn == hs.detour) break;
                DWORD oldProt = 0;
                if (VirtualProtect(&iatThunk->u1.Function, sizeof(DWORD), PAGE_READWRITE, &oldProt)) {
                    iatThunk->u1.Function = static_cast<DWORD>(reinterpret_cast<uintptr_t>(hs.detour));
                    VirtualProtect(&iatThunk->u1.Function, sizeof(DWORD), oldProt, &oldProt);
                    ++patched;
                }
                break;
            }
        }
    }
    return patched;
}

uint32_t PatchAllLoadedModules() {
    HMODULE mods[256] = {};
    DWORD needed = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &needed)) return 0;
    const DWORD count = std::min<DWORD>(needed / sizeof(HMODULE), 256);
    uint32_t total = 0;
    wchar_t sysDir[MAX_PATH] = {};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    const size_t sysLen = std::wcslen(sysDir);

    for (DWORD i = 0; i < count; ++i) {
        wchar_t path[MAX_PATH] = {};
        if (!GetModuleFileNameW(mods[i], path, MAX_PATH)) continue;
        // Skip Windows system DLLs (kernel32/ntdll/user32/etc.) to avoid self-recursion.
        if (sysLen > 0 && _wcsnicmp(path, sysDir, sysLen) == 0) continue;
        total += PatchModuleIat(mods[i]);
    }
    return total;
}

}  // namespace

void InstallBootCache() {
    if (g_initialized) return;
    g_initialized = true;

    g_bootCacheOn = Ini("BootCache", 1) != 0;
    g_forceRebuild = Ini("BootCacheForceRebuild", 0) != 0;
    if (!g_bootCacheOn) {
        Line("[BootCache] Disabled via INI (set BootCache=1 to enable startup DirCache)");
        return;
    }

    // Resolve original kernel32 addresses once.
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (!k32) return;
    for (const auto& hs : g_hooks) {
        *hs.orig = reinterpret_cast<void*>(GetProcAddress(k32, hs.name));
        if (!*hs.orig) {
            Line("[BootCache] Missing kernel32 export: %s", hs.name);
            return;
        }
    }

    // Resolve <GameDir>\Data\ prefix.
    wchar_t exePath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring dir(exePath);
    const size_t slash = dir.rfind(L'\\');
    if (slash == std::wstring::npos) return;
    g_dataPrefix = NormalizeLower(dir.substr(0, slash + 1) + L"Data\\");
    if (g_dataPrefix.empty() || g_dataPrefix.back() != L'\\') g_dataPrefix.push_back(L'\\');

    // Resolve %LOCALAPPDATA%\Xarxes\BootCache.bin and compute lightweight env fingerprint.
    wchar_t* localAppData = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &localAppData))) {
        g_cachePath = std::wstring(localAppData) + L"\\Xarxes\\BootCache.bin";
        g_envFingerprint = ComputeEnvFingerprint(g_dataPrefix, localAppData);
        CoTaskMemFree(localAppData);
    } else {
        g_envFingerprint = ComputeEnvFingerprint(g_dataPrefix, nullptr);
    }
    g_mo2Detected = (GetModuleHandleW(L"usvfs_x86.dll") != nullptr);

    g_replayMode = LoadCacheFromDisk();
    g_bootCacheActive = true;
    const uint32_t patched = PatchAllLoadedModules();

    Line("[BootCache] LIVE (%s mode, v%u, mo2=%d, dirs=%u, loadMs=%llu, iatSlots=%u, fp=%016llX, cache=%ls)",
         g_replayMode ? "REPLAY" : "RECORD",
         kCacheVersion,
         g_mo2Detected ? 1 : 0,
         static_cast<uint32_t>(g_dirs.size()),
         g_loadMs,
         patched,
         static_cast<unsigned long long>(g_envFingerprint),
         g_cachePath.c_str());
}

void BootCacheRefreshHooks() {
    if (!g_bootCacheActive) return;
    const uint32_t extra = PatchAllLoadedModules();
    if (extra > 0) Line("[BootCache] Hooked %u additional IAT slots on newly loaded modules", extra);
}

void BootCacheAtDataLoaded() {
    if (!g_bootCacheActive) return;
    g_bootCacheActive = false;

    const bool saved = SaveCacheToDisk();
    size_t dirCount = 0;
    size_t extraAttrCount = 0;
    AcquireSRWLockExclusive(&g_cacheLock);
    dirCount = g_dirs.size();
    extraAttrCount = g_extraAttrs.size();
    g_dirs.clear();
    g_extraAttrs.clear();
    g_activeRecords.clear();
    g_virtSearches.clear();
    ReleaseSRWLockExclusive(&g_cacheLock);

    Line("[BootCache] Deactivated at kDataLoaded (mode=%s, dirs=%u, extraAttrs=%u, saved=%d, dirHits=%lld dirMiss=%lld attrHits=%lld attrMiss=%lld)",
         g_replayMode ? "REPLAY" : "RECORD",
         static_cast<uint32_t>(dirCount),
         static_cast<uint32_t>(extraAttrCount),
         saved ? 1 : 0,
         g_bcDirHits, g_bcDirMisses, g_bcAttrHits, g_bcAttrMisses);
}

}  // namespace ws
