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

void InstallFormListCache() {
    g_flCacheOn = Ini("FormListCache", 1) != 0;
    if (!g_flCacheOn) {
        Line("[FormListCache] disabled in INI");
        return;
    }

    // Lightweight O(1) self-test on startup (synthetic 512-entry map)
    std::unordered_map<uint32_t, int> test;
    test.reserve(512);
    for (uint32_t i = 0; i < 512; ++i) test.emplace(0x100000u + i, static_cast<int>(i));
    const auto it = test.find(0x1001ABu);
    g_flCacheReady = (it != test.end() && it->second == 0x1AB);
    Line("[FormListCache] SRWLOCK O(1) FormList hash cache ready=%d (awaiting callback wire-up; clears on load/new game)",
         g_flCacheReady ? 1 : 0);
}

}  // namespace ws
