// SourceListFastLE.cpp — O(1) hash index + fast-miss append for
// SourceList::InternAppend (RVA 0x00050280 in TESV.exe 1.9.32.0).
// Vanilla scans the global TESForm source-file table (VA 0x012E5798..0x012E57A0) linearly
// on every unique form-source combination. Syncs external appends automatically, self-verifies
// the first 64 hits against vanilla, and disables/frees automatically at kDataLoaded.
#include "Common.h"
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace ws {

bool g_sourceListFastOn = true;
bool g_sourceListFastInstalled = false;
volatile LONG64 g_slCalls = 0;
volatile LONG64 g_slAlready = 0;
volatile LONG64 g_slHits = 0;
volatile LONG64 g_slFastMiss = 0;
volatile LONG64 g_slChecks = 0;

namespace {

constexpr uintptr_t kRvaInternAppend = 0x00050280;  // SourceList* __thiscall (const void* additional)
constexpr uintptr_t kRvaSlCtor       = 0x00050220;  // SourceList* __thiscall (SourceList* existing, const void* add)
constexpr uintptr_t kRvaMmAlloc      = 0x00648D60;  // void* __thiscall (size_t size, uint32_t align, uint32_t)
constexpr uintptr_t kRvaAppendSlot   = 0x00649B80;  // int32_t __thiscall (AllocDesc*, uint32_t cap, uint32_t elemSize)
constexpr uintptr_t kRvaMmObj        = 0x017418B0;  // VA 0x01B418B0
constexpr uintptr_t kRvaAllocVtable  = 0x00C77640;  // VA 0x01077640
constexpr uintptr_t kRvaTableData    = 0x00EE5798;  // VA 0x012E5798 (SourceList**)
constexpr uintptr_t kRvaTableCap     = 0x00EE579C;  // VA 0x012E579C (uint32_t)
constexpr uintptr_t kRvaTableCount   = 0x00EE57A0;  // VA 0x012E57A0 (uint32_t)
constexpr LONG      kVerifyFirst     = 64;

constexpr uint8_t kExpectedPrologue[6] = {
    0x83, 0xEC, 0x08,  // sub esp, 8
    0x55,              // push ebp
    0x8B, 0xE9         // mov ebp, ecx
};

struct SourceList {
    const void** data;
    uint32_t count;
};
static_assert(sizeof(SourceList) == 8, "LE SourceList is 8 bytes");

struct AllocDesc {
    uintptr_t vtable;
    uintptr_t tableDataAddr;
};

using FnInternAppend = SourceList*(__fastcall*)(SourceList* existing, uintptr_t edx, const void* additional);
using FnSlCtor       = SourceList*(__fastcall*)(void* mem, uintptr_t edx, SourceList* existing, const void* additional);
using FnMmAlloc      = void*(__fastcall*)(void* mm, uintptr_t edx, size_t size, uint32_t align, uint32_t flag);
using FnAppendSlot   = int32_t(__fastcall*)(uint32_t* countPtr, uintptr_t edx, AllocDesc* desc, uint32_t cap, uint32_t elemSize);

FnInternAppend g_origIntern = nullptr;
FnSlCtor       g_slCtor = nullptr;
FnMmAlloc      g_mmAlloc = nullptr;
FnAppendSlot   g_appendSlot = nullptr;

volatile LONG g_active = 0;
volatile LONG g_verifyRemaining = kVerifyFirst;

struct BucketEntry {
    uint64_t hash;
    SourceList* list;
};

SRWLOCK g_lock = SRWLOCK_INIT;
uint32_t g_syncedCount = 0;
std::unordered_map<uint64_t, std::vector<SourceList*>> g_map;

inline uint64_t HashList(const void* const* p, uint32_t n, const void* last) {
    uint64_t h = 14695981039346656037ull ^ (static_cast<uint64_t>(n) + (last ? 1ull : 0ull));
    for (uint32_t i = 0; i < n; ++i) {
        h ^= static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p[i]));
        h *= 1099511628211ull;
    }
    if (last) {
        h ^= static_cast<uint64_t>(reinterpret_cast<uintptr_t>(last));
        h *= 1099511628211ull;
    }
    return h;
}

inline bool Matches(const SourceList* candidate, const void* const* prefix, uint32_t prefixCount, const void* last) {
    const uint32_t total = prefixCount + (last ? 1u : 0u);
    if (!candidate || candidate->count != total) return false;
    if (total == 0) return true;
    if (!candidate->data) return false;
    if (prefixCount > 0 && std::memcmp(candidate->data, prefix, prefixCount * sizeof(void*)) != 0) {
        return false;
    }
    if (last && candidate->data[prefixCount] != last) return false;
    return true;
}

void SyncExternalLocked() {
    auto** tbl = *reinterpret_cast<SourceList***>(g_exe + kRvaTableData);
    const uint32_t count = *reinterpret_cast<const uint32_t*>(g_exe + kRvaTableCount);
    if (count < g_syncedCount) {
        // Table was reset/shrunk externally.
        g_map.clear();
        g_syncedCount = 0;
    }
    if (!tbl) return;
    while (g_syncedCount < count) {
        SourceList* item = tbl[g_syncedCount++];
        if (!item) continue;
        const uint64_t h = HashList(item->data, item->count, nullptr);
        g_map[h].push_back(item);
    }
}

SourceList* EngineAppendNew(SourceList* existing, const void* additional) {
    void* mm = reinterpret_cast<void*>(g_exe + kRvaMmObj);
    void* mem = g_mmAlloc(mm, 0, sizeof(SourceList), 0, 0);
    SourceList* obj = mem ? g_slCtor(mem, 0, existing, additional) : nullptr;

    AllocDesc desc{ g_exe + kRvaAllocVtable, g_exe + kRvaTableData };
    const uint32_t cap = *reinterpret_cast<const uint32_t*>(g_exe + kRvaTableCap);
    auto* countPtr = reinterpret_cast<uint32_t*>(g_exe + kRvaTableCount);
    const int32_t idx = g_appendSlot(countPtr, 0, &desc, cap, 4);
    if (idx >= 0) {
        auto** tbl = *reinterpret_cast<SourceList***>(g_exe + kRvaTableData);
        if (tbl) tbl[static_cast<uint32_t>(idx)] = obj;
    }
    return obj;
}

SourceList* __fastcall HookInternAppend(SourceList* existing, uintptr_t /*edx*/, const void* additional) {
    if (!g_active) {
        return g_origIntern(existing, 0, additional);
    }

    InterlockedIncrement64(&g_slCalls);

    // Exact vanilla fast-path: if additional is already in existing, return existing without locking.
    const void* const* prefix = nullptr;
    uint32_t prefixCount = 0;
    if (existing) {
        prefix = existing->data;
        prefixCount = existing->count;
        for (uint32_t i = 0; i < prefixCount; ++i) {
            if (prefix[i] == additional) {
                InterlockedIncrement64(&g_slAlready);
                return existing;
            }
        }
    }

    const uint64_t h = HashList(prefix, prefixCount, additional);
    SourceList* found = nullptr;

    AcquireSRWLockExclusive(&g_lock);
    if (!g_active) {
        ReleaseSRWLockExclusive(&g_lock);
        return g_origIntern(existing, 0, additional);
    }

    SyncExternalLocked();

    auto it = g_map.find(h);
    if (it != g_map.end()) {
        for (SourceList* cand : it->second) {
            if (Matches(cand, prefix, prefixCount, additional)) {
                found = cand;
                break;
            }
        }
    }

    if (found) {
        ReleaseSRWLockExclusive(&g_lock);
        if (g_verifyRemaining > 0 && InterlockedDecrement(&g_verifyRemaining) >= 0) {
            InterlockedIncrement64(&g_slChecks);
            SourceList* ref = g_origIntern(existing, 0, additional);
            if (ref != found) {
                InterlockedExchange(&g_active, 0);
                Line("[SourceListFast] Self-verify MISMATCH (cached=%08X ref=%08X) -> auto-disabled!",
                     static_cast<uint32_t>(reinterpret_cast<uintptr_t>(found)),
                     static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ref)));
                return ref;
            }
        }
        InterlockedIncrement64(&g_slHits);
        return found;
    }

    // Fast-miss: append directly using engine allocator/slot-appender without O(N) linear scan.
    SourceList* created = EngineAppendNew(existing, additional);
    if (created) {
        const uint64_t ch = HashList(created->data, created->count, nullptr);
        g_map[ch].push_back(created);
        g_syncedCount = *reinterpret_cast<const uint32_t*>(g_exe + kRvaTableCount);
    }
    ReleaseSRWLockExclusive(&g_lock);
    InterlockedIncrement64(&g_slFastMiss);
    return created;
}

}  // namespace

void InstallSourceListFast() {
    g_sourceListFastOn = Ini("SourceListFast", 1) != 0;
    g_sourceListFastInstalled = false;
    if (!g_sourceListFastOn) {
        Line("[SourceListFast] Disabled via INI");
        return;
    }

    const uintptr_t target = g_exe + kRvaInternAppend;
    uint8_t cur[sizeof(kExpectedPrologue)] = {};
    __try {
        std::memcpy(cur, reinterpret_cast<const void*>(target), sizeof(cur));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Line("[SourceListFast] Refused: unreadable prologue at %08X", static_cast<uint32_t>(target));
        return;
    }
    if (std::memcmp(cur, kExpectedPrologue, sizeof(kExpectedPrologue)) != 0) {
        Line("[SourceListFast] Refused: prologue mismatch at %08X", static_cast<uint32_t>(target));
        return;
    }

    g_slCtor     = reinterpret_cast<FnSlCtor>(g_exe + kRvaSlCtor);
    g_mmAlloc    = reinterpret_cast<FnMmAlloc>(g_exe + kRvaMmAlloc);
    g_appendSlot = reinterpret_cast<FnAppendSlot>(g_exe + kRvaAppendSlot);

    auto* tramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 32, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!tramp) {
        Line("[SourceListFast] Refused: VirtualAlloc failed");
        return;
    }
    std::memcpy(tramp, kExpectedPrologue, sizeof(kExpectedPrologue));
    tramp[6] = 0xE9;
    const int32_t backRel = static_cast<int32_t>((target + 6) - (reinterpret_cast<uintptr_t>(tramp) + 11));
    std::memcpy(tramp + 7, &backRel, 4);
    FlushInstructionCache(GetCurrentProcess(), tramp, 11);
    g_origIntern = reinterpret_cast<FnInternAppend>(tramp);

    uint8_t patch[6] = { 0xE9, 0, 0, 0, 0, 0x90 };
    const int32_t fwdRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&HookInternAppend) - (target + 5));
    std::memcpy(patch + 1, &fwdRel, 4);
    if (!Write(target, patch, sizeof(patch))) {
        Line("[SourceListFast] Refused: Write failed at %08X", static_cast<uint32_t>(target));
        return;
    }

    InterlockedExchange(&g_active, 1);
    g_sourceListFastInstalled = true;
    Line("[SourceListFast] LIVE at RVA=0x%08X (table=0x%08X, self-verify=%ld)",
         static_cast<uint32_t>(kRvaInternAppend), static_cast<uint32_t>(kRvaTableData), kVerifyFirst);
}

void SourceListFastAtDataLoaded() {
    if (!g_sourceListFastInstalled) return;
    if (InterlockedExchange(&g_active, 0) == 0) return;

    uint32_t tblCount = 0;
    AcquireSRWLockExclusive(&g_lock);
    tblCount = g_syncedCount;
    g_map.clear();
    g_syncedCount = 0;
    ReleaseSRWLockExclusive(&g_lock);

    Line("[SourceListFast] Disabled at kDataLoaded (tbl=%u calls=%lld already=%lld hits=%lld fastMiss=%lld checks=%lld)",
         tblCount, g_slCalls, g_slAlready, g_slHits, g_slFastMiss, g_slChecks);
}

}  // namespace ws
