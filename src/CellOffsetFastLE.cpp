// CellOffsetFastLE.cpp — Unlocks exterior worldspace OFST O(1) cell offset loading & lookup
// for non-master .esp plugins in Skyrim LE (TESV.exe 1.9.32.0, x86).
// Adapted from Cell-Offset-Generator (Patches.cpp — exterior gates only; interior cells stay
// strictly on the vanilla path to avoid interior->exterior CTDs).
//
// Disassembly-verified directly in TESV.exe 1.9.32.0:
//   TESFile::IsMaster()                     VA 0x004446D0 (RVA 0x000446D0)
//   TESWorldSpace::GetOffsetData(TESFile*)  VA 0x004F2B50 (RVA 0x000F2B50)
//   TESWorldSpace::GetOrCreateOffsetData()  VA 0x004F47B0 (RVA 0x000F47B0)
//   TESWorldSpace::offsetDataMap            +0x128
//   OFFSET_DATA (0x18 bytes):
//     +0x00 pCellFileOffsets (uint32_t*)
//     +0x04 offsetMinCoords.x (float)
//     +0x08 offsetMinCoords.y (float)
//     +0x0C offsetMaxCoords.x (float)
//     +0x10 offsetMaxCoords.y (float)
//     +0x14 fileOffset (uint32_t)
//
// All 7 NOP sites are byte-verified before patching. When an .esp has no OFST/fileOffset,
// FindCellInFile falls through cleanly to the vanilla linear scan (0x004F2E31), and
// FindInFileFast returns false cleanly (0x004F310C).
#include "Common.h"
#include <cstring>

namespace ws {

bool g_cellOffsetFastOn = true;
bool g_cellOffsetFastInstalled = false;
int  g_cellOffsetFastSites = 0;

namespace {

struct Site {
    uintptr_t   rva;
    size_t      len;
    const char* name;
    bool        isLookup;
    uint8_t     expected[6];
};

constexpr Site kSites[] = {
    // Load gates: allow non-master .esp files with OFST / NAM0 / NAM9 / fileOffset to populate OFFSET_DATA
    { 0x000F4A44, 6, "LoadPartial.gate1",    false, { 0x0F, 0x84, 0xBF, 0x00, 0x00, 0x00 } },
    { 0x000F4AF1, 2, "LoadPartial.gate2",    false, { 0x74, 0x16 } },
    { 0x000F4B9A, 2, "Load.fileOffset",      false, { 0x74, 0x11 } },
    { 0x000F4CDE, 6, "Load.offsetMinCoords", false, { 0x0F, 0x84, 0xE2, 0x05, 0x00, 0x00 } },
    { 0x000F4E1F, 6, "Load.offsetMaxCoords", false, { 0x0F, 0x84, 0xA1, 0x04, 0x00, 0x00 } },
    // Lookup gates: allow exterior FindCellInFile / FindInFileFast to use populated OFFSET_DATA on .esp files
    { 0x000F2DD9, 2, "FindCellInFile",       true,  { 0x74, 0x56 } },
    { 0x000F30CE, 2, "FindInFileFast",       true,  { 0x74, 0x3C } },
};

bool VerifyAndNop(const Site& s) {
    const uintptr_t va = g_exe + s.rva;
    if (va < g_exe + 0x1000 || va + s.len >= g_imageEnd) return false;
    if (std::memcmp(reinterpret_cast<const void*>(va), s.expected, s.len) != 0) {
        Line("[CellOffsetFast] bytes mismatch at %s (RVA=0x%08X), skipped",
             s.name, static_cast<uint32_t>(s.rva));
        return false;
    }
    uint8_t nops[6] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
    if (!Write(va, nops, s.len)) {
        Line("[CellOffsetFast] write failed at %s (RVA=0x%08X)",
             s.name, static_cast<uint32_t>(s.rva));
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(va), s.len);
    return true;
}

}  // namespace

void InstallCellOffsetFast() {
    g_cellOffsetFastOn = Ini("CellOffsetFast", 1) != 0;
    g_cellOffsetFastInstalled = false;
    g_cellOffsetFastSites = 0;
    if (!g_cellOffsetFastOn) {
        Line("[CellOffsetFast] disabled in INI");
        return;
    }

    int applied = 0;
    const int total = static_cast<int>(sizeof(kSites) / sizeof(kSites[0]));
    for (const auto& s : kSites) {
        if (VerifyAndNop(s)) ++applied;
    }

    g_cellOffsetFastSites = applied;
    g_cellOffsetFastInstalled = (applied > 0);
    Line("[CellOffsetFast] LIVE (sites=%d/%d, exterior OFST load+lookup enabled for ESPs, Crius-independent)",
         applied, total);
}

}  // namespace ws
