// FastStartLE.cpp — Optional x86 startup directory cache for Skyrim LE (1.9.32.0).
// Inspired by SkyrimFastStart: caches loose-file directory enumerations under Data\ across
// launches in %LOCALAPPDATA%\Xarxes\FastStart_DirCache.bin so Skyrim and animation loaders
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

bool g_fastStartOn = false;
bool g_fastStartActive = false;
volatile LONG64 g_fsDirHits = 0;
volatile LONG64 g_fsDirMisses = 0;
volatile LONG64 g_fsAttrHits = 0;
volatile LONG64 g_fsAttrMisses = 0;

namespace {

// --- Configuration & Cache Format ------------------------------------------------------------------
constexpr uint32_t kCacheMagic   = 0x53465858u;  // "XXFS"
constexpr uint32_t kCacheVersion = 1u;
constexpr uintptr_t kVirtHandleBase = 0x7F100000u;
constexpr uintptr_t kVirtHandleMask = 0xFFFF0000u;

struct CacheHeader {
    uint32_t magic;
    uint32_t version;
    uint64_t dataPathHash;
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

std::wstring g_dataPrefix;  // e.g. L"c:\\...\\skyrim\\data\\" (lower-case, trailing backslash)
std::wstring g_cachePath;   // %LOCALAPPDATA%\Xarxes\FastStart_DirCache.bin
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
inline uint64_t Fnv1a64(const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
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

// --- Disk Persistence ------------------------------------------------------------------------------
bool LoadCacheFromDisk() {
    if (g_cachePath.empty() || g_forceRebuild) return false;
    HANDLE h = CreateFileW(g_cachePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    DWORD read = 0;
    CacheHeader hdr{};
    const uint64_t expectedHash = Fnv1a64(g_dataPrefix.data(), g_dataPrefix.size() * sizeof(wchar_t));
    bool ok = ReadFile(h, &hdr, sizeof(hdr), &read, nullptr) &&
              read == sizeof(hdr) &&
              hdr.magic == kCacheMagic &&
              hdr.version == kCacheVersion &&
              hdr.dataPathHash == expectedHash &&
              hdr.dirCount < 200000u;

    std::unordered_map<std::wstring, CachedDir> loaded;
    if (ok) {
        loaded.reserve(hdr.dirCount);
        for (uint32_t d = 0; d < hdr.dirCount && ok; ++d) {
            uint32_t keyLen = 0, entryCount = 0;
            if (!ReadFile(h, &keyLen, sizeof(keyLen), &read, nullptr) || read != sizeof(keyLen) || keyLen > 4096) {
                ok = false; break;
            }
            std::wstring key(keyLen, L'\0');
            if (keyLen > 0 && (!ReadFile(h, &key[0], keyLen * sizeof(wchar_t), &read, nullptr) ||
                               read != keyLen * sizeof(wchar_t))) {
                ok = false; break;
            }
            if (!ReadFile(h, &entryCount, sizeof(entryCount), &read, nullptr) || read != sizeof(entryCount) ||
                entryCount > 200000u) {
                ok = false; break;
            }
            CachedDir cd;
            cd.entries.reserve(entryCount);
            for (uint32_t e = 0; e < entryCount && ok; ++e) {
                uint16_t nameLen = 0;
                if (!ReadFile(h, &nameLen, sizeof(nameLen), &read, nullptr) || read != sizeof(nameLen) || nameLen > 1024) {
                    ok = false; break;
                }
                CachedEntry ce;
                ce.name.resize(nameLen);
                if (nameLen > 0 && (!ReadFile(h, &ce.name[0], nameLen * sizeof(wchar_t), &read, nullptr) ||
                                    read != nameLen * sizeof(wchar_t))) {
                    ok = false; break;
                }
                if (!ReadFile(h, &ce.attributes, sizeof(ce.attributes), &read, nullptr) || read != sizeof(ce.attributes) ||
                    !ReadFile(h, &ce.ftCreation, sizeof(ce.ftCreation), &read, nullptr) || read != sizeof(ce.ftCreation) ||
                    !ReadFile(h, &ce.ftLastAccess, sizeof(ce.ftLastAccess), &read, nullptr) || read != sizeof(ce.ftLastAccess) ||
                    !ReadFile(h, &ce.ftLastWrite, sizeof(ce.ftLastWrite), &read, nullptr) || read != sizeof(ce.ftLastWrite) ||
                    !ReadFile(h, &ce.nFileSizeHigh, sizeof(ce.nFileSizeHigh), &read, nullptr) || read != sizeof(ce.nFileSizeHigh) ||
                    !ReadFile(h, &ce.nFileSizeLow, sizeof(ce.nFileSizeLow), &read, nullptr) || read != sizeof(ce.nFileSizeLow)) {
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

    AcquireSRWLockShared(&g_cacheLock);
    CacheHeader hdr{};
    hdr.magic = kCacheMagic;
    hdr.version = kCacheVersion;
    hdr.dataPathHash = Fnv1a64(g_dataPrefix.data(), g_dataPrefix.size() * sizeof(wchar_t));
    hdr.dirCount = static_cast<uint32_t>(g_dirs.size());

    DWORD written = 0;
    bool ok = WriteFile(h, &hdr, sizeof(hdr), &written, nullptr) && written == sizeof(hdr);
    for (const auto& kv : g_dirs) {
        if (!ok) break;
        const uint32_t keyLen = static_cast<uint32_t>(kv.first.size());
        const uint32_t cnt = static_cast<uint32_t>(kv.second.entries.size());
        ok = WriteFile(h, &keyLen, sizeof(keyLen), &written, nullptr) &&
             (keyLen == 0 || WriteFile(h, kv.first.data(), keyLen * sizeof(wchar_t), &written, nullptr)) &&
             WriteFile(h, &cnt, sizeof(cnt), &written, nullptr);
        for (const auto& ce : kv.second.entries) {
            if (!ok) break;
            const uint16_t nameLen = static_cast<uint16_t>(std::min<size_t>(ce.name.size(), 1024));
            ok = WriteFile(h, &nameLen, sizeof(nameLen), &written, nullptr) &&
                 (nameLen == 0 || WriteFile(h, ce.name.data(), nameLen * sizeof(wchar_t), &written, nullptr)) &&
                 WriteFile(h, &ce.attributes, sizeof(ce.attributes), &written, nullptr) &&
                 WriteFile(h, &ce.ftCreation, sizeof(ce.ftCreation), &written, nullptr) &&
                 WriteFile(h, &ce.ftLastAccess, sizeof(ce.ftLastAccess), &written, nullptr) &&
                 WriteFile(h, &ce.ftLastWrite, sizeof(ce.ftLastWrite), &written, nullptr) &&
                 WriteFile(h, &ce.nFileSizeHigh, sizeof(ce.nFileSizeHigh), &written, nullptr) &&
                 WriteFile(h, &ce.nFileSizeLow, sizeof(ce.nFileSizeLow), &written, nullptr);
        }
    }
    ReleaseSRWLockShared(&g_cacheLock);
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
    if (!g_fastStartActive || !rawPath || !rawPath[0] || !outData) return 0;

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
            InterlockedIncrement64(&g_fsDirHits);
            return 1;
        }
        ReleaseSRWLockShared(&g_cacheLock);
        InterlockedIncrement64(&g_fsDirHits);
        SetLastError(ERROR_FILE_NOT_FOUND);
        return -1;
    }
    ReleaseSRWLockShared(&g_cacheLock);

    InterlockedIncrement64(&g_fsDirMisses);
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

bool LookupCachedAttr(const wchar_t* rawPath, CachedEntry& outEntry, bool& outFound) {
    outFound = false;
    if (!g_fastStartActive || !rawPath || !rawPath[0]) return false;
    const std::wstring norm = NormalizeLower(rawPath);
    std::wstring dirKey, name;
    if (!SplitDirAndPattern(norm, dirKey, name)) return false;
    if (!IsUnderDataDir(dirKey)) return false;

    AcquireSRWLockShared(&g_cacheLock);
    const auto dit = g_dirs.find(dirKey);
    if (dit == g_dirs.end()) {
        ReleaseSRWLockShared(&g_cacheLock);
        InterlockedIncrement64(&g_fsAttrMisses);
        return false;
    }
    const auto eit = dit->second.index.find(name);
    if (eit != dit->second.index.end()) {
        outEntry = dit->second.entries[eit->second];
        outFound = true;
    }
    ReleaseSRWLockShared(&g_cacheLock);
    InterlockedIncrement64(&g_fsAttrHits);
    return true;
}

// --- Detour Functions ------------------------------------------------------------------------------
HANDLE WINAPI hkFindFirstFileExW(LPCWSTR lpFileName, FINDEX_INFO_LEVELS infoLevel, LPVOID lpFindFileData,
                                 FINDEX_SEARCH_OPS searchOp, LPVOID lpSearchFilter, DWORD dwFlags) {
    if (!g_fastStartActive || infoLevel != FindExInfoStandard || !lpFindFileData)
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
    if (!g_fastStartActive || !lpFindFileData) return oFindFirstFileW(lpFileName, lpFindFileData);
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
    if (!g_fastStartActive || infoLevel != FindExInfoStandard || !lpFindFileData)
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
    if (!g_fastStartActive || !lpFindFileData) return oFindFirstFileA(lpFileName, lpFindFileData);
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
    if (!g_fastStartActive) return oFindNextFileW(h, lpFindFileData);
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
    if (!g_fastStartActive) return oFindNextFileA(h, lpFindFileData);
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
    CachedEntry e;
    bool found = false;
    if (LookupCachedAttr(lpFileName, e, found)) {
        if (!found) { SetLastError(ERROR_FILE_NOT_FOUND); return INVALID_FILE_ATTRIBUTES; }
        return e.attributes;
    }
    return oGetFileAttributesW(lpFileName);
}

DWORD WINAPI hkGetFileAttributesA(LPCSTR lpFileName) {
    if (!g_fastStartActive) return oGetFileAttributesA(lpFileName);
    const std::wstring wPath = ToWideAcp(lpFileName);
    CachedEntry e;
    bool found = false;
    if (LookupCachedAttr(wPath.c_str(), e, found)) {
        if (!found) { SetLastError(ERROR_FILE_NOT_FOUND); return INVALID_FILE_ATTRIBUTES; }
        return e.attributes;
    }
    return oGetFileAttributesA(lpFileName);
}

BOOL WINAPI hkGetFileAttributesExW(LPCWSTR lpFileName, GET_FILEEX_INFO_LEVELS infoLevel, LPVOID lpFileInfo) {
    if (infoLevel != GetFileExInfoStandard || !lpFileInfo)
        return oGetFileAttributesExW(lpFileName, infoLevel, lpFileInfo);
    CachedEntry e;
    bool found = false;
    if (LookupCachedAttr(lpFileName, e, found)) {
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
    return oGetFileAttributesExW(lpFileName, infoLevel, lpFileInfo);
}

BOOL WINAPI hkGetFileAttributesExA(LPCSTR lpFileName, GET_FILEEX_INFO_LEVELS infoLevel, LPVOID lpFileInfo) {
    if (!g_fastStartActive || infoLevel != GetFileExInfoStandard || !lpFileInfo)
        return oGetFileAttributesExA(lpFileName, infoLevel, lpFileInfo);
    const std::wstring wPath = ToWideAcp(lpFileName);
    CachedEntry e;
    bool found = false;
    if (LookupCachedAttr(wPath.c_str(), e, found)) {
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
    return oGetFileAttributesExA(lpFileName, infoLevel, lpFileInfo);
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

void InstallFastStart() {
    if (g_initialized) return;
    g_initialized = true;

    g_fastStartOn = Ini("FastStart", 0) != 0;
    g_forceRebuild = Ini("FastStartForceRebuild", 0) != 0;
    if (!g_fastStartOn) {
        Line("[FastStart] Disabled via INI (set FastStart=1 to enable startup DirCache)");
        return;
    }

    // Resolve original kernel32 addresses once.
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (!k32) return;
    for (const auto& hs : g_hooks) {
        *hs.orig = reinterpret_cast<void*>(GetProcAddress(k32, hs.name));
        if (!*hs.orig) {
            Line("[FastStart] Missing kernel32 export: %s", hs.name);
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

    // Resolve %LOCALAPPDATA%\Xarxes\FastStart_DirCache.bin.
    wchar_t* localAppData = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &localAppData))) {
        g_cachePath = std::wstring(localAppData) + L"\\Xarxes\\FastStart_DirCache.bin";
        CoTaskMemFree(localAppData);
    }

    g_replayMode = LoadCacheFromDisk();
    g_fastStartActive = true;
    const uint32_t patched = PatchAllLoadedModules();

    Line("[FastStart] LIVE (%s mode, dirs=%u, iatSlots=%u, cache=%ls)",
         g_replayMode ? "REPLAY" : "RECORD",
         static_cast<uint32_t>(g_dirs.size()),
         patched,
         g_cachePath.c_str());
}

void FastStartRefreshHooks() {
    if (!g_fastStartActive) return;
    const uint32_t extra = PatchAllLoadedModules();
    if (extra > 0) Line("[FastStart] Hooked %u additional IAT slots on newly loaded modules", extra);
}

void FastStartAtDataLoaded() {
    if (!g_fastStartActive) return;
    g_fastStartActive = false;

    const bool saved = SaveCacheToDisk();
    size_t dirCount = 0;
    AcquireSRWLockExclusive(&g_cacheLock);
    dirCount = g_dirs.size();
    g_dirs.clear();
    g_activeRecords.clear();
    g_virtSearches.clear();
    ReleaseSRWLockExclusive(&g_cacheLock);

    Line("[FastStart] Deactivated at kDataLoaded (mode=%s, dirs=%u, saved=%d, dirHits=%lld dirMiss=%lld attrHits=%lld attrMiss=%lld)",
         g_replayMode ? "REPLAY" : "RECORD",
         static_cast<uint32_t>(dirCount),
         saved ? 1 : 0,
         g_fsDirHits, g_fsDirMisses, g_fsAttrHits, g_fsAttrMisses);
}

}  // namespace ws
