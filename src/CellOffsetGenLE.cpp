// CellOffsetGenLE.cpp — Runtime OFST cell-offset table generator for non-master .esp plugins
// in Skyrim LE (TESV.exe 1.9.32.0, x86). Zero MapViewOfFile, zero external deps, CRT-safe
// (uses TESV.exe's own GameAlloc / GameFree / GetOffsetData / GetOrCreateOffsetData).
//
// Disassembly-verified directly in TESV.exe 1.9.32.0:
//   TESDataHandler singleton                g_exe + 0x00EE2CB8 (VA 0x012E2CB8)
//   TESDataHandler::files (BSSimpleList*)   +0x694 (node: item=+0x00, next=+0x04)
//   TESFile::name (char[260])               +0x20
//   TESFile::path (char[260])               +0x124
//   TESFile::flags (bit 0 = IsMaster)       +0x3E8
//   TESFile::masterCount (uint32_t)         +0x3FC
//   TESFile::masterPtrs (TESFile**)         +0x400
//   TESFile::compileIndex (uint8_t)         +0x40C
//   TESWorldSpace::GetOffsetData(TESFile*)          VA 0x004F2B50 (RVA 0x000F2B50)
//   TESWorldSpace::GetOrCreateOffsetData(TESFile*)  VA 0x004F47B0 (RVA 0x000F47B0)
//   GameAlloc(size_t)                               VA 0x00405950 (RVA 0x00005950)
//   GameFree(void*)                                 VA 0x00402250 (RVA 0x00002250)
//   OFFSET_DATA (0x18 bytes):
//     +0x00 pCellFileOffsets, +0x04 minX, +0x08 minY, +0x0C maxX, +0x10 maxY, +0x14 fileOffset
//
// Safety:
//   - Only parses uncompressed exterior CELL records (flags & 0x00040000 skipped safely).
//   - Caps per-(plugin, worldspace) grid at 256x256 (65536 slots = 256 KB max) for 32-bit VA safety.
//   - Any worldspace that already has pCellFileOffsets for a plugin is left untouched.
//   - All I/O uses FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE + SEQUENTIAL_SCAN
//     so it coexists cleanly with MO2/USVFS and Crius V2.
#include "Common.h"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace ws {

bool g_cellOffsetGenOn = true;
int  g_cogEsps = 0;
int  g_cogGenerated = 0;
int  g_cogCells = 0;

namespace {

constexpr uintptr_t kRvaDataHandler           = 0x00EE2CB8;
constexpr uintptr_t kRvaGetOffsetData         = 0x000F2B50;
constexpr uintptr_t kRvaGetOrCreateOffsetData = 0x000F47B0;
constexpr uintptr_t kRvaGameAlloc             = 0x00005950;
constexpr uintptr_t kRvaGameFree              = 0x00002250;

constexpr size_t kOffDhFiles       = 0x694;
constexpr size_t kOffFileName      = 0x20;
constexpr size_t kOffFilePath      = 0x124;
constexpr size_t kOffFileFlags     = 0x3E8;
constexpr size_t kOffFileMasterCnt = 0x3FC;
constexpr size_t kOffFileMasterPtr = 0x400;
constexpr size_t kOffFileCompileIx = 0x40C;

constexpr uint8_t  kFormTypeWorldSpace = 0x47;
constexpr uint32_t kFlagCompressed     = 0x00040000u;
constexpr uint32_t kMaxGridDim         = 256u;
constexpr uint32_t kMaxGridSlots       = kMaxGridDim * kMaxGridDim;

constexpr uint32_t FOURCC(char a, char b, char c, char d) {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

constexpr uint32_t kTagGRUP = FOURCC('G', 'R', 'U', 'P');
constexpr uint32_t kTagWRLD = FOURCC('W', 'R', 'L', 'D');
constexpr uint32_t kTagCELL = FOURCC('C', 'E', 'L', 'L');
constexpr uint32_t kTagXCLC = FOURCC('X', 'C', 'L', 'C');

#pragma pack(push, 1)
struct RecordHeader {
    uint32_t type;
    uint32_t dataSize;
    uint32_t flags;
    uint32_t formID;
    uint32_t timestamp;
    uint16_t version;
    uint16_t unknown;
};
struct GrupHeader {
    uint32_t type;      // 'GRUP'
    uint32_t groupSize; // includes 24-byte header
    uint32_t label;
    int32_t  groupType;
    uint32_t stamp;
    uint32_t unknown;
};
struct OffsetDataLE {
    uint32_t* pCellFileOffsets;
    float     minX;
    float     minY;
    float     maxX;
    float     maxY;
    uint32_t  fileOffset;
};
#pragma pack(pop)

static_assert(sizeof(RecordHeader) == 24, "RecordHeader must be 24 bytes");
static_assert(sizeof(GrupHeader) == 24, "GrupHeader must be 24 bytes");
static_assert(sizeof(OffsetDataLE) == 0x18, "OffsetDataLE must be 0x18 bytes");

using GetOffsetDataFn         = OffsetDataLE*(__fastcall*)(uintptr_t world, uintptr_t edx, uintptr_t file);
using GetOrCreateOffsetDataFn = OffsetDataLE*(__fastcall*)(uintptr_t world, uintptr_t edx, uintptr_t file);
using GameAllocFn             = void*(__cdecl*)(size_t bytes);
using GameFreeFn              = void(__cdecl*)(void* ptr);

bool ReadExact(HANDLE h, void* buf, DWORD len) {
    uint8_t* p = static_cast<uint8_t*>(buf);
    while (len > 0) {
        DWORD got = 0;
        if (!ReadFile(h, p, len, &got, nullptr) || got == 0) return false;
        p += got;
        len -= got;
    }
    return true;
}

bool SeekAbs(HANDLE h, int64_t pos) {
    LARGE_INTEGER li;
    li.QuadPart = pos;
    return SetFilePointerEx(h, li, nullptr, FILE_BEGIN) != 0;
}

int64_t TellPos(HANDLE h) {
    LARGE_INTEGER zero{}, out{};
    if (!SetFilePointerEx(h, zero, &out, FILE_CURRENT)) return -1;
    return out.QuadPart;
}

uint32_t ResolveFormID(uintptr_t file, uint32_t rawFormID) {
    const uint32_t masterIdx = (rawFormID >> 24) & 0xFFu;
    const uint32_t localID   = rawFormID & 0x00FFFFFFu;
    __try {
        const uint32_t masterCnt = *reinterpret_cast<const uint32_t*>(file + kOffFileMasterCnt);
        if (masterIdx < masterCnt) {
            const uintptr_t* masters = *reinterpret_cast<const uintptr_t* const*>(file + kOffFileMasterPtr);
            if (masters && masters[masterIdx]) {
                const uint8_t ci = *reinterpret_cast<const uint8_t*>(masters[masterIdx] + kOffFileCompileIx);
                if (ci == 0xFF) return 0;
                return (static_cast<uint32_t>(ci) << 24) | localID;
            }
            return 0;
        }
        const uint8_t selfCi = *reinterpret_cast<const uint8_t*>(file + kOffFileCompileIx);
        if (selfCi == 0xFF) return 0;
        return (static_cast<uint32_t>(selfCi) << 24) | localID;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

struct CellEntry {
    int32_t  gridX;
    int32_t  gridY;
    uint32_t relOffset;
};

bool ParseCellXCLC(HANDLE h, uint32_t dataSize, int32_t& outX, int32_t& outY) {
    const int64_t start = TellPos(h);
    const int64_t end   = start + static_cast<int64_t>(dataSize);
    if (start < 0 || dataSize > 1024u * 1024u) return false;

    int64_t cur = start;
    uint32_t xxxxSize = 0;
    while (cur + 6 <= end) {
        uint32_t subType = 0;
        uint16_t subSize16 = 0;
        if (!ReadExact(h, &subType, 4) || !ReadExact(h, &subSize16, 2)) return false;
        cur += 6;
        uint32_t subSize = xxxxSize ? xxxxSize : subSize16;
        xxxxSize = 0;

        if (subType == FOURCC('X', 'X', 'X', 'X') && subSize == 4) {
            if (!ReadExact(h, &xxxxSize, 4)) return false;
            cur += 4;
            continue;
        }
        if (subType == kTagXCLC && subSize >= 8 && cur + 8 <= end) {
            int32_t xy[2] = { 0, 0 };
            if (!ReadExact(h, xy, 8)) return false;
            outX = xy[0];
            outY = xy[1];
            SeekAbs(h, end);
            return true;
        }
        cur += static_cast<int64_t>(subSize);
        if (cur > end) return false;
        if (!SeekAbs(h, cur)) return false;
    }
    return SeekAbs(h, end);
}

void CollectWorldCells(HANDLE h, int64_t groupEnd, int64_t wrldGroupOffset,
                       std::vector<CellEntry>& outCells) {
    while (true) {
        const int64_t pos = TellPos(h);
        if (pos < 0 || pos + 24 > groupEnd) break;

        uint32_t tag = 0;
        if (!ReadExact(h, &tag, 4)) break;
        if (!SeekAbs(h, pos)) break;

        if (tag == kTagGRUP) {
            GrupHeader gh{};
            if (!ReadExact(h, &gh, sizeof(gh)) || gh.groupSize < 24) break;
            const int64_t nextEnd = pos + static_cast<int64_t>(gh.groupSize);
            if (nextEnd > groupEnd) break;
            // Recurse only into exterior block (4) / sub-block (5) groups
            if (gh.groupType == 4 || gh.groupType == 5) {
                CollectWorldCells(h, nextEnd, wrldGroupOffset, outCells);
            }
            if (!SeekAbs(h, nextEnd)) break;
        } else if (tag == kTagCELL) {
            RecordHeader rh{};
            if (!ReadExact(h, &rh, sizeof(rh))) break;
            const int64_t recEnd = pos + 24 + static_cast<int64_t>(rh.dataSize);
            if (recEnd > groupEnd) break;

            if ((rh.flags & kFlagCompressed) == 0 && pos >= wrldGroupOffset) {
                int32_t gx = 0, gy = 0;
                if (ParseCellXCLC(h, rh.dataSize, gx, gy)) {
                    const uint64_t rel = static_cast<uint64_t>(pos - wrldGroupOffset);
                    if (rel > 0 && rel <= 0xFFFFFFFFull) {
                        outCells.push_back(CellEntry{ gx, gy, static_cast<uint32_t>(rel) });
                    }
                }
            }
            if (!SeekAbs(h, recEnd)) break;
        } else {
            RecordHeader rh{};
            if (!ReadExact(h, &rh, sizeof(rh))) break;
            const int64_t nextPos = pos + 24 + static_cast<int64_t>(rh.dataSize);
            if (nextPos > groupEnd || !SeekAbs(h, nextPos)) break;
        }
    }
}

static bool TryReadFileStrings(uintptr_t file, char* nameOut, char* pathOut) {
    __try {
        std::memcpy(nameOut, reinterpret_cast<const char*>(file + kOffFileName), 260);
        std::memcpy(pathOut, reinterpret_cast<const char*>(file + kOffFilePath), 260);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool TryIsWorldSpaceForm(uintptr_t world) {
    __try {
        return world && (*reinterpret_cast<const uint8_t*>(world + 0x12) == kFormTypeWorldSpace);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void ProcessEspFile(uintptr_t file,
                    GetOffsetDataFn fnGet,
                    GetOrCreateOffsetDataFn fnGetOrCreate,
                    GameAllocFn fnAlloc,
                    GameFreeFn fnFree,
                    int& outGen,
                    int& outSkipped,
                    int& outCells,
                    uint64_t& outAllocBytes) {
    char pathBuf[520] = {};
    char nameBuf[264] = {};
    if (!TryReadFileStrings(file, nameBuf, pathBuf)) return;
    if (!nameBuf[0]) return;

    std::string fullPath;
    if (pathBuf[0]) {
        fullPath = std::string(pathBuf) + nameBuf;
        // Handle case where path already ends without backslash
        if (pathBuf[std::strlen(pathBuf) - 1] != '\\' && pathBuf[std::strlen(pathBuf) - 1] != '/') {
            fullPath = std::string(pathBuf) + "\\" + nameBuf;
        }
    } else {
        fullPath = std::string("Data\\") + nameBuf;
    }

    HANDLE h = CreateFileA(
        fullPath.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        // Fallback to Data\<name> for MO2/USVFS relative resolution
        const std::string fallback = std::string("Data\\") + nameBuf;
        h = CreateFileA(
            fallback.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
    }

    LARGE_INTEGER fileSz{};
    if (!GetFileSizeEx(h, &fileSz) || fileSz.QuadPart < 24) {
        CloseHandle(h);
        return;
    }
    const int64_t fEnd = fileSz.QuadPart;

    // Skip TES4 header record
    RecordHeader tes4{};
    if (!ReadExact(h, &tes4, sizeof(tes4)) || tes4.type != FOURCC('T', 'E', 'S', '4')) {
        CloseHandle(h);
        return;
    }
    if (!SeekAbs(h, 24 + static_cast<int64_t>(tes4.dataSize))) {
        CloseHandle(h);
        return;
    }

    std::vector<CellEntry> cells;
    cells.reserve(256);

    // Walk top-level GRUPs looking for WRLD
    while (true) {
        const int64_t gPos = TellPos(h);
        if (gPos < 0 || gPos + 24 > fEnd) break;
        GrupHeader top{};
        if (!ReadExact(h, &top, sizeof(top)) || top.type != kTagGRUP || top.groupSize < 24) break;
        const int64_t topEnd = gPos + static_cast<int64_t>(top.groupSize);
        if (topEnd > fEnd) break;

        if (top.groupType == 0 && top.label == kTagWRLD) {
            while (true) {
                const int64_t wPos = TellPos(h);
                if (wPos < 0 || wPos + 24 > topEnd) break;

                uint32_t tag = 0;
                if (!ReadExact(h, &tag, 4) || !SeekAbs(h, wPos)) break;
                if (tag != kTagWRLD) {
                    if (tag == kTagGRUP) {
                        GrupHeader gh{};
                        if (!ReadExact(h, &gh, sizeof(gh)) || gh.groupSize < 24) break;
                        if (!SeekAbs(h, wPos + static_cast<int64_t>(gh.groupSize))) break;
                    } else {
                        RecordHeader rh{};
                        if (!ReadExact(h, &rh, sizeof(rh))) break;
                        if (!SeekAbs(h, wPos + 24 + static_cast<int64_t>(rh.dataSize))) break;
                    }
                    continue;
                }

                RecordHeader wrld{};
                if (!ReadExact(h, &wrld, sizeof(wrld))) break;
                const int64_t afterWrld = wPos + 24 + static_cast<int64_t>(wrld.dataSize);
                if (afterWrld + 24 > topEnd || !SeekAbs(h, afterWrld)) break;

                GrupHeader wGrp{};
                if (!ReadExact(h, &wGrp, sizeof(wGrp)) || wGrp.type != kTagGRUP ||
                    wGrp.groupType != 1 || wGrp.label != wrld.formID || wGrp.groupSize < 24) {
                    SeekAbs(h, afterWrld);
                    continue;
                }
                const int64_t wGrpEnd = afterWrld + static_cast<int64_t>(wGrp.groupSize);
                if (wGrpEnd > topEnd || afterWrld > 0xFFFFFFFFll) break;

                const uint32_t worldFormID = ResolveFormID(file, wrld.formID);
                uintptr_t world = 0;
                if (worldFormID && HasAddr(aLookupForm)) {
                    world = Call<uintptr_t>(Addr(aLookupForm), worldFormID);
                }

                const bool validWorld = TryIsWorldSpaceForm(world);

                if (validWorld) {
                    OffsetDataLE* existing = fnGet(world, 0, file);
                    if (existing && existing->pCellFileOffsets != nullptr) {
                        ++outSkipped;
                    } else {
                        cells.clear();
                        CollectWorldCells(h, wGrpEnd, afterWrld, cells);
                        if (!cells.empty()) {
                            int32_t minX = cells[0].gridX, maxX = cells[0].gridX;
                            int32_t minY = cells[0].gridY, maxY = cells[0].gridY;
                            for (const auto& c : cells) {
                                if (c.gridX < minX) minX = c.gridX;
                                if (c.gridX > maxX) maxX = c.gridX;
                                if (c.gridY < minY) minY = c.gridY;
                                if (c.gridY > maxY) maxY = c.gridY;
                            }
                            const uint64_t w = static_cast<uint64_t>(maxX - minX) + 1;
                            const uint64_t hh = static_cast<uint64_t>(maxY - minY) + 1;
                            if (w > 0 && hh > 0 && w <= kMaxGridDim && hh <= kMaxGridDim &&
                                w * hh <= kMaxGridSlots) {
                                const size_t slots = static_cast<size_t>(w * hh);
                                const size_t bytes = slots * sizeof(uint32_t);
                                uint32_t* table = static_cast<uint32_t*>(fnAlloc(bytes));
                                if (table) {
                                    std::memset(table, 0, bytes);
                                    for (const auto& c : cells) {
                                        const size_t idx =
                                            static_cast<size_t>(c.gridY - minY) * static_cast<size_t>(w) +
                                            static_cast<size_t>(c.gridX - minX);
                                        if (idx < slots) table[idx] = c.relOffset;
                                    }
                                    OffsetDataLE* od = fnGetOrCreate(world, 0, file);
                                    if (od) {
                                        if (od->pCellFileOffsets) fnFree(od->pCellFileOffsets);
                                        od->pCellFileOffsets = table;
                                        od->minX = static_cast<float>(minX) * 4096.0f;
                                        od->minY = static_cast<float>(minY) * 4096.0f;
                                        od->maxX = static_cast<float>(maxX) * 4096.0f;
                                        od->maxY = static_cast<float>(maxY) * 4096.0f;
                                        od->fileOffset = static_cast<uint32_t>(afterWrld);
                                        ++outGen;
                                        outCells += static_cast<int>(cells.size());
                                        outAllocBytes += bytes;
                                    } else {
                                        fnFree(table);
                                    }
                                }
                            }
                        }
                    }
                }
                if (!SeekAbs(h, wGrpEnd)) break;
            }
        }
        if (!SeekAbs(h, topEnd)) break;
    }

    CloseHandle(h);
}

}  // namespace

void RunCellOffsetGenerator() {
    g_cellOffsetGenOn = Ini("CellOffsetGenerate", 1) != 0;
    if (!g_cellOffsetGenOn) {
        Line("[CellOffsetGen] disabled in INI");
        return;
    }
    if (!g_cellOffsetFastInstalled) {
        Line("[CellOffsetGen] skipped (CellOffsetFast gates not active)");
        return;
    }

    const DWORD t0 = GetTickCount();
    uintptr_t dh = 0;
    __try {
        dh = *reinterpret_cast<const uintptr_t*>(g_exe + kRvaDataHandler);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        dh = 0;
    }
    if (!dh) {
        Line("[CellOffsetGen] skipped (TESDataHandler null)");
        return;
    }

    auto fnGet         = reinterpret_cast<GetOffsetDataFn>(g_exe + kRvaGetOffsetData);
    auto fnGetOrCreate = reinterpret_cast<GetOrCreateOffsetDataFn>(g_exe + kRvaGetOrCreateOffsetData);
    auto fnAlloc       = reinterpret_cast<GameAllocFn>(g_exe + kRvaGameAlloc);
    auto fnFree        = reinterpret_cast<GameFreeFn>(g_exe + kRvaGameFree);

    int esps = 0, generated = 0, skippedExisting = 0, totalCells = 0;
    uint64_t allocBytes = 0;

    __try {
        uintptr_t node = dh + kOffDhFiles;
        for (int guard = 0; node && guard < 1024; ++guard) {
            const uintptr_t file = *reinterpret_cast<const uintptr_t*>(node);
            const uintptr_t next = *reinterpret_cast<const uintptr_t*>(node + 4);
            if (file) {
                const uint32_t flags = *reinterpret_cast<const uint32_t*>(file + kOffFileFlags);
                const uint8_t  ci    = *reinterpret_cast<const uint8_t*>(file + kOffFileCompileIx);
                // Non-master active plugin (.esp) only
                if ((flags & 1u) == 0 && ci != 0xFF) {
                    ++esps;
                    ProcessEspFile(file, fnGet, fnGetOrCreate, fnAlloc, fnFree,
                                   generated, skippedExisting, totalCells, allocBytes);
                }
            }
            node = next;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Line("[CellOffsetGen] exception while walking loaded plugins; stopped safely");
    }

    g_cogEsps = esps;
    g_cogGenerated = generated;
    g_cogCells = totalCells;
    const DWORD ms = GetTickCount() - t0;
    Line("[CellOffsetGen] esps=%d generated=%d skippedExisting=%d cells=%d allocKB=%llu ms=%u",
         esps, generated, skippedExisting, totalCells,
         static_cast<unsigned long long>(allocBytes / 1024), static_cast<unsigned>(ms));
}

}  // namespace ws
