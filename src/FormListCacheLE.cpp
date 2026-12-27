// FormListCacheLE.cpp — Thread-safe (SRWLOCK) O(1) FormList hash-map cache for Skyrim LE (1.9.32.0, x86).
// Eliminates repeated O(n) scans of BGSListForm::forms (+0x14) and scriptAddedForms (+0x20).
// Automatically invalidates on mutation or layout fingerprint change, and clears on save load / new game.
#include "Common.h"
#include <unordered_map>

namespace ws {

bool g_flCacheOn = true;
bool g_flCacheReady = false;
volatile LONG64 g_flCacheHits = 0;
volatile LONG64 g_flCacheMisses = 0;
volatile LONG64 g_flCacheRebuilds = 0;
volatile LONG64 g_flCacheInvalidations = 0;

namespace {

// Verified Skyrim LE 1.9.32.0 BGSListForm layout (32-bit x86):
//   +0x0C: uint32_t formID (TESForm)
//   +0x14: tArray<TESForm*> forms          (data+0, cap+4, count+8)
//   +0x20: tArray<uint32_t>* scriptAddedForms (nullable pointer to tArray<uint32_t>)
struct RawTArray {
    uintptr_t data;
    uint32_t capacity;
    uint32_t count;
};

struct ListCacheEntry {
    uintptr_t formsData = 0;
    uint32_t formsCount = 0;
    uintptr_t addedData = 0;
    uint32_t addedCount = 0;
    std::unordered_map<uint32_t, int> indexByFormId;
};

SRWLOCK g_flLock = SRWLOCK_INIT;
std::unordered_map<uint32_t, ListCacheEntry> g_flCache;

bool ReadListFingerprint(uintptr_t listForm, uintptr_t& fData, uint32_t& fCount, uintptr_t& aData, uint32_t& aCount) {
    fData = 0;
    fCount = 0;
    aData = 0;
    aCount = 0;
    if (!listForm) return false;
    __try {
        const auto* forms = reinterpret_cast<const RawTArray*>(listForm + 0x14);
        if (forms->count > 0 && forms->data != 0 && forms->count <= 65536u) {
            fData = forms->data;
            fCount = forms->count;
        }
        const uintptr_t addedPtr = *reinterpret_cast<const uintptr_t*>(listForm + 0x20);
        if (addedPtr > 0x10000u) {
            const auto* added = reinterpret_cast<const RawTArray*>(addedPtr);
            if (added->count > 0 && added->data != 0 && added->count <= 65536u) {
                aData = added->data;
                aCount = added->count;
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void RebuildEntry(uintptr_t listForm, uintptr_t fData, uint32_t fCount, uintptr_t aData, uint32_t aCount, ListCacheEntry& entry) {
    entry.formsData = fData;
    entry.formsCount = fCount;
    entry.addedData = aData;
    entry.addedCount = aCount;
    entry.indexByFormId.clear();
    entry.indexByFormId.reserve(static_cast<size_t>(fCount) + static_cast<size_t>(aCount));

    __try {
        int idx = 0;
        if (fData && fCount > 0) {
            const auto* items = reinterpret_cast<const uintptr_t*>(fData);
            for (uint32_t i = 0; i < fCount; ++i, ++idx) {
                const uintptr_t form = items[i];
                if (!form) continue;
                const uint32_t fid = *reinterpret_cast<const uint32_t*>(form + 0x0C);
                if (fid != 0) entry.indexByFormId.emplace(fid, idx);
            }
        }
        if (aData && aCount > 0) {
            const auto* fids = reinterpret_cast<const uint32_t*>(aData);
            for (uint32_t i = 0; i < aCount; ++i, ++idx) {
                const uint32_t fid = fids[i];
                if (fid != 0) entry.indexByFormId.emplace(fid, idx);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        entry.indexByFormId.clear();
    }
    (void)listForm;
    InterlockedIncrement64(&g_flCacheRebuilds);
}

}  // namespace

void ClearFormListCache() {
    AcquireSRWLockExclusive(&g_flLock);
    g_flCache.clear();
    ReleaseSRWLockExclusive(&g_flLock);
    InterlockedIncrement64(&g_flCacheInvalidations);
}

void FormListCacheInvalidate(uint32_t listFormId) {
    if (listFormId == 0) return;
    AcquireSRWLockExclusive(&g_flLock);
    const size_t erased = g_flCache.erase(listFormId);
    ReleaseSRWLockExclusive(&g_flLock);
    if (erased > 0) InterlockedIncrement64(&g_flCacheInvalidations);
}

bool FormListCacheLookup(uintptr_t listForm, uint32_t targetFormId, int* outIdx) {
    if (outIdx) *outIdx = -1;
    if (!g_flCacheOn || !listForm || targetFormId == 0) return false;

    uint32_t listFormId = 0;
    __try {
        listFormId = *reinterpret_cast<const uint32_t*>(listForm + 0x0C);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (listFormId == 0) return false;

    uintptr_t fData = 0, aData = 0;
    uint32_t fCount = 0, aCount = 0;
    if (!ReadListFingerprint(listForm, fData, fCount, aData, aCount)) return false;

    // Fast path: shared lock lookup
    AcquireSRWLockShared(&g_flLock);
    auto it = g_flCache.find(listFormId);
    if (it != g_flCache.end() &&
        it->second.formsData == fData && it->second.formsCount == fCount &&
        it->second.addedData == aData && it->second.addedCount == aCount) {
        const auto hit = it->second.indexByFormId.find(targetFormId);
        const int idx = (hit != it->second.indexByFormId.end()) ? hit->second : -1;
        ReleaseSRWLockShared(&g_flLock);
        if (outIdx) *outIdx = idx;
        InterlockedIncrement64(&g_flCacheHits);
        return true;
    }
    ReleaseSRWLockShared(&g_flLock);

    // Slow path: exclusive rebuild on miss or mutation fingerprint change
    InterlockedIncrement64(&g_flCacheMisses);
    AcquireSRWLockExclusive(&g_flLock);
    ListCacheEntry& entry = g_flCache[listFormId];
    if (entry.formsData != fData || entry.formsCount != fCount ||
        entry.addedData != aData || entry.addedCount != aCount) {
        RebuildEntry(listForm, fData, fCount, aData, aCount, entry);
    }
    const auto hit = entry.indexByFormId.find(targetFormId);
    const int idx = (hit != entry.indexByFormId.end()) ? hit->second : -1;
    ReleaseSRWLockExclusive(&g_flLock);
    if (outIdx) *outIdx = idx;
    return true;
}

namespace {
// Verified TESV.exe 1.9.32.0 (ImageBase 0x00400000) FormList Papyrus call/jmp sites:
constexpr uintptr_t kRvaFindCallSite    = 0x004F7871;  // VA 0x008F7871: call 0x004FB250
constexpr uintptr_t kRvaHasFormCallSite = 0x004F78C9;  // VA 0x008F78C9: call 0x004FB250
constexpr uintptr_t kRvaBgsFind         = 0x000FB250;  // VA 0x004FB250: int __thiscall(list, form)

constexpr uintptr_t kRvaAddCallSite     = 0x004F78A9;  // VA 0x008F78A9: call 0x004FB380
constexpr uintptr_t kRvaBgsAdd          = 0x000FB380;  // VA 0x004FB380: void __thiscall(list, form)

constexpr uintptr_t kRvaRemCallSite     = 0x004F78E9;  // VA 0x008F78E9: call 0x004FB4A0
constexpr uintptr_t kRvaBgsRem          = 0x000FB4A0;  // VA 0x004FB4A0: void __thiscall(list, form)

constexpr uintptr_t kRvaRevertJmpSite   = 0x004F78F4;  // VA 0x008F78F4: jmp  0x004FB2F0
constexpr uintptr_t kRvaBgsRevert       = 0x000FB2F0;  // VA 0x004FB2F0: void __thiscall(list)

using BgsFindFn   = int(__thiscall*)(uintptr_t list, uintptr_t form);
using BgsMutFn    = void(__thiscall*)(uintptr_t list, uintptr_t form);
using BgsRevertFn = void(__thiscall*)(uintptr_t list);

BgsFindFn   g_origBgsFind   = nullptr;
BgsMutFn    g_origBgsAdd    = nullptr;
BgsMutFn    g_origBgsRem    = nullptr;
BgsRevertFn g_origBgsRevert = nullptr;

bool PatchRel32(uintptr_t site, uint8_t opcode, uintptr_t target, uintptr_t expectedTarget) {
    if (*reinterpret_cast<const uint8_t*>(site) != opcode) return false;
    const int32_t oldRel = *reinterpret_cast<const int32_t*>(site + 1);
    if ((site + 5 + oldRel) != expectedTarget) return false;
    const int32_t newRel = static_cast<int32_t>(target - (site + 5));
    DWORD oldProt = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(site), 5, PAGE_EXECUTE_READWRITE, &oldProt)) return false;
    *reinterpret_cast<int32_t*>(site + 1) = newRel;
    VirtualProtect(reinterpret_cast<void*>(site), 5, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site), 5);
    return true;
}

int __fastcall HookBgsListFind(uintptr_t list, void* /*edx*/, uintptr_t form) {
    if (g_flCacheOn && list && form) {
        uint32_t fid = 0;
        __try { fid = *reinterpret_cast<const uint32_t*>(form + 0x0C); } __except (EXCEPTION_EXECUTE_HANDLER) { fid = 0; }
        int idx = -1;
        if (fid != 0 && FormListCacheLookup(list, fid, &idx)) {
            return idx;
        }
    }
    return g_origBgsFind(list, form);
}

void __fastcall HookBgsListAdd(uintptr_t list, void* /*edx*/, uintptr_t form) {
    g_origBgsAdd(list, form);
    if (list) {
        __try { FormListCacheInvalidate(*reinterpret_cast<const uint32_t*>(list + 0x0C)); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
}

void __fastcall HookBgsListRem(uintptr_t list, void* /*edx*/, uintptr_t form) {
    g_origBgsRem(list, form);
    if (list) {
        __try { FormListCacheInvalidate(*reinterpret_cast<const uint32_t*>(list + 0x0C)); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
}

void __fastcall HookBgsListRevert(uintptr_t list, void* /*edx*/) {
    g_origBgsRevert(list);
    if (list) {
        __try { FormListCacheInvalidate(*reinterpret_cast<const uint32_t*>(list + 0x0C)); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
}
}  // namespace

void InstallFormListCache() {
    g_flCacheOn = Ini("FormListCache", 1) != 0;
    if (!g_flCacheOn) {
        Line("[FormListCache] disabled in INI");
        return;
    }

    g_origBgsFind   = reinterpret_cast<BgsFindFn>(g_exe + kRvaBgsFind);
    g_origBgsAdd    = reinterpret_cast<BgsMutFn>(g_exe + kRvaBgsAdd);
    g_origBgsRem    = reinterpret_cast<BgsMutFn>(g_exe + kRvaBgsRem);
    g_origBgsRevert = reinterpret_cast<BgsRevertFn>(g_exe + kRvaBgsRevert);

    const bool okFind = PatchRel32(g_exe + kRvaFindCallSite,    0xE8, reinterpret_cast<uintptr_t>(&HookBgsListFind),   g_exe + kRvaBgsFind);
    const bool okHas  = PatchRel32(g_exe + kRvaHasFormCallSite, 0xE8, reinterpret_cast<uintptr_t>(&HookBgsListFind),   g_exe + kRvaBgsFind);
    const bool okAdd  = PatchRel32(g_exe + kRvaAddCallSite,     0xE8, reinterpret_cast<uintptr_t>(&HookBgsListAdd),    g_exe + kRvaBgsAdd);
    const bool okRem  = PatchRel32(g_exe + kRvaRemCallSite,     0xE8, reinterpret_cast<uintptr_t>(&HookBgsListRem),    g_exe + kRvaBgsRem);
    const bool okRev  = PatchRel32(g_exe + kRvaRevertJmpSite,   0xE9, reinterpret_cast<uintptr_t>(&HookBgsListRevert), g_exe + kRvaBgsRevert);

    g_flCacheReady = okFind || okHas;
    Line("[FormListCache] LIVE O(1) hooks: Find=%d HasForm=%d Add=%d Rem=%d Revert=%d",
         okFind ? 1 : 0, okHas ? 1 : 0, okAdd ? 1 : 0, okRem ? 1 : 0, okRev ? 1 : 0);
}

}  // namespace ws
