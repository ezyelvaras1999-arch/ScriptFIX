// Runtime PE section AOB pattern scanner for 32-bit TESV.exe (1.9.32.0).
#include "Common.h"

namespace ws {
namespace {
bool MatchPattern(const uint8_t* data, const uint8_t* pat, const char* mask, size_t len) {
    for (size_t i = 0; i < len; ++i)
        if (mask[i] == 'x' && data[i] != pat[i]) return false;
    return true;
}
}  // namespace

uint32_t FindPatternRVA(const char* pattern, const char* mask, int32_t offset) {
    if (!g_exe || !pattern || !mask) return 0;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_exe);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(g_exe + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;

    const size_t patLen = strlen(mask);
    if (!patLen) return 0;
    const auto* pat = reinterpret_cast<const uint8_t*>(pattern);

    const auto* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD s = 0; s < nt->FileHeader.NumberOfSections; ++s, ++sec) {
        if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        const uint32_t startRva = sec->VirtualAddress;
        const uint32_t size = sec->Misc.VirtualSize;
        if (size < patLen) continue;
        const uint8_t* base = reinterpret_cast<const uint8_t*>(g_exe + startRva);
        for (uint32_t i = 0; i <= size - patLen; ++i) {
            if (MatchPattern(base + i, pat, mask, patLen)) {
                const int64_t rva = static_cast<int64_t>(startRva + i) + offset;
                if (rva > 0 && rva < static_cast<int64_t>(nt->OptionalHeader.SizeOfImage))
                    return static_cast<uint32_t>(rva);
            }
        }
    }
    return 0;
}

uint32_t FollowRel32(uint32_t callSiteRva, size_t instrLen) {
    if (!callSiteRva || !g_exe) return 0;
    const int32_t rel = Read<int32_t>(g_exe + callSiteRva + (instrLen - 4));
    const int64_t target = static_cast<int64_t>(callSiteRva) + static_cast<int64_t>(instrLen) + rel;
    if (target <= 0 || target >= static_cast<int64_t>(g_imageEnd - g_exe)) return 0;
    return static_cast<uint32_t>(target);
}

void RunSigScan() {
    // 1. VM::Update(float) from g_vm's vtable slot 4 (4 * 4 = 0x10)
    if (g_vm && !g_at[aVmVtable]) {
        const uintptr_t vt = Read<uintptr_t>(g_vm);
        if (vt > g_exe && vt < g_imageEnd) g_at[aVmVtable] = static_cast<uint32_t>(vt - g_exe);
    }
    if (g_at[aVmVtable] && !g_at[aVmUpdate]) {
        const uintptr_t fn = Read<uintptr_t>(g_exe + g_at[aVmVtable] + 4 * kPtrSize);
        if (fn > g_exe && fn < g_imageEnd) g_at[aVmUpdate] = static_cast<uint32_t>(fn - g_exe);
    }
    // 2. TaskQueue::Push(void*) from aPush vtable slot 1 (1 * 4 = 0x04)
    if (g_at[aPush] && !g_at[aPushFn]) {
        const uintptr_t fn = Read<uintptr_t>(g_exe + g_at[aPush] + 1 * kPtrSize);
        if (fn > g_exe && fn < g_imageEnd) g_at[aPushFn] = static_cast<uint32_t>(fn - g_exe);
    }
    // 3. VmUpdateJob from aJobSlot
    if (g_at[aJobSlot] && !g_at[aVmJob]) {
        const uintptr_t fn = Read<uintptr_t>(g_exe + g_at[aJobSlot]);
        if (fn > g_exe && fn < g_imageEnd) g_at[aVmJob] = static_cast<uint32_t>(fn - g_exe);
    }
}

}  // namespace ws
