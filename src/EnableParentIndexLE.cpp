// EnableParentIndexLE.cpp — O(1) duplicate check & head-insert fast path for
// ExtraDataList::AddEnableStateChild (RVA 0x000172D0 in TESV.exe 1.9.32.0).
// Vanilla walks the entire singly-linked ExtraEnableStateChildren list on every insert (O(N^2)).
// For lists with >= 2 nodes, maintains a bounded per-list hash set during startup loading
// and temporarily hides head->next across the original call so vanilla inserts in O(1) using
// its own allocator. Disabled and freed automatically at kDataLoaded.
#include "Common.h"
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace ws {

bool g_enableParentIdxOn = true;
bool g_enableParentIdxInstalled = false;
volatile LONG64 g_epiHits = 0;       // O(1) duplicate skips
volatile LONG64 g_epiFastIns = 0;    // O(1) tail-hidden inserts
volatile LONG64 g_epiRebuilds = 0;   // initial index builds

namespace {

constexpr uintptr_t kRvaAddEnableStateChild = 0x000172D0;  // __thiscall (ExtraDataList*, uint32_t handle)
constexpr uintptr_t kRvaExtraDataGetByType  = 0x0000A8A0;  // __thiscall (ExtraDataList*, uint32_t type)
constexpr uint32_t  kExtraEnableStateChildren = 0x37;
constexpr uint32_t  kIndexMinWalk = 4;                     // build hash set once list has >= 4 nodes
constexpr size_t    kMaxIndexedLists = 65536;

constexpr uint8_t kExpectedPrologue[6] = {
    0x51,                         // push ecx
    0xA1, 0x54, 0xEB, 0xBB, 0x01  // mov eax, ds:[0x01BBEB54] (TLS index)
};

struct ChildNode {
    uint32_t handle;
    ChildNode* next;
};

struct IndexEntry {
    uint32_t headHandle;
    std::unordered_set<uint32_t> handles;
};

using FnAddEnableStateChild = void(__fastcall*)(uintptr_t self, uintptr_t edx, uint32_t handle);
using FnGetByType = uintptr_t(__fastcall*)(uintptr_t self, uintptr_t edx, uint32_t type);

FnAddEnableStateChild g_origAdd = nullptr;
FnGetByType g_getByType = nullptr;
volatile LONG g_active = 0;

SRWLOCK g_lock = SRWLOCK_INIT;
std::unordered_map<uintptr_t, IndexEntry> g_index;

void __fastcall HookAddEnableStateChild(uintptr_t self, uintptr_t /*edx*/, uint32_t childHandle) {
    if (!g_active || !childHandle || !self) {
        g_origAdd(self, 0, childHandle);
        return;
    }

    const uintptr_t extra = g_getByType(self, 0, kExtraEnableStateChildren);
    if (!extra) {
        g_origAdd(self, 0, childHandle);
        return;
    }

    auto* head = reinterpret_cast<ChildNode*>(extra + 0x08);
    if (head->handle == 0 && head->next == nullptr) {
        g_origAdd(self, 0, childHandle);
        return;
    }
    if (head->handle == childHandle) {
        InterlockedIncrement64(&g_epiHits);
        return;
    }
    if (head->next == nullptr) {
        // Only 1 existing node and it differs from childHandle: vanilla is already O(1).
        g_origAdd(self, 0, childHandle);
        return;
    }

    AcquireSRWLockExclusive(&g_lock);
    if (!g_active) {
        ReleaseSRWLockExclusive(&g_lock);
        g_origAdd(self, 0, childHandle);
        return;
    }

    auto it = g_index.find(extra);
    if (it == g_index.end() || it->second.headHandle != head->handle) {
        // Walk list once; only allocate a set once it reaches kIndexMinWalk nodes.
        uint32_t count = 0;
        bool found = false;
        for (ChildNode* n = head; n != nullptr; n = n->next) {
            if (n->handle == childHandle) { found = true; break; }
            ++count;
        }
        if (found) {
            InterlockedIncrement64(&g_epiHits);
            ReleaseSRWLockExclusive(&g_lock);
            return;
        }
        if (count < kIndexMinWalk || g_index.size() >= kMaxIndexedLists) {
            ReleaseSRWLockExclusive(&g_lock);
            g_origAdd(self, 0, childHandle);
            return;
        }

        IndexEntry entry;
        entry.headHandle = head->handle;
        entry.handles.reserve(count * 2 + 8);
        for (ChildNode* n = head; n != nullptr; n = n->next) {
            if (n->handle != 0) entry.handles.insert(n->handle);
        }
        auto res = g_index.emplace(extra, std::move(entry));
        if (!res.second) {
            res.first->second = std::move(entry);
        }
        it = res.first;
        InterlockedIncrement64(&g_epiRebuilds);
    } else {
        if (it->second.handles.find(childHandle) != it->second.handles.end()) {
            InterlockedIncrement64(&g_epiHits);
            ReleaseSRWLockExclusive(&g_lock);
            return;
        }
    }

    // Temporarily hide tail so vanilla checks only head (1 node) and inserts at head using its own allocator.
    ChildNode* savedNext = head->next;
    head->next = nullptr;
    g_origAdd(self, 0, childHandle);

    if (head->next != nullptr && head->handle == childHandle) {
        head->next->next = savedNext;
        it->second.handles.insert(childHandle);
        it->second.headHandle = childHandle;
        InterlockedIncrement64(&g_epiFastIns);
    } else {
        // Fallback if allocation failed (OOM) or unexpected state: restore original chain verbatim.
        head->next = savedNext;
    }

    ReleaseSRWLockExclusive(&g_lock);
}

}  // namespace

void InstallEnableParentIndex() {
    g_enableParentIdxOn = Ini("EnableParentIndex", 1) != 0;
    g_enableParentIdxInstalled = false;
    if (!g_enableParentIdxOn) {
        Line("[EnableParentIndex] Disabled via INI");
        return;
    }

    const uintptr_t target = g_exe + kRvaAddEnableStateChild;
    g_getByType = reinterpret_cast<FnGetByType>(g_exe + kRvaExtraDataGetByType);

    uint8_t cur[sizeof(kExpectedPrologue)] = {};
    __try {
        std::memcpy(cur, reinterpret_cast<const void*>(target), sizeof(cur));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Line("[EnableParentIndex] Refused: unreadable prologue at %08X", static_cast<uint32_t>(target));
        return;
    }
    if (std::memcmp(cur, kExpectedPrologue, sizeof(kExpectedPrologue)) != 0) {
        Line("[EnableParentIndex] Refused: prologue mismatch at %08X", static_cast<uint32_t>(target));
        return;
    }

    // Build 11-byte trampoline: 6 position-independent prologue bytes + jmp target+6.
    auto* tramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 32, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!tramp) {
        Line("[EnableParentIndex] Refused: VirtualAlloc failed");
        return;
    }
    std::memcpy(tramp, kExpectedPrologue, sizeof(kExpectedPrologue));
    tramp[6] = 0xE9;
    const int32_t backRel = static_cast<int32_t>((target + 6) - (reinterpret_cast<uintptr_t>(tramp) + 11));
    std::memcpy(tramp + 7, &backRel, 4);
    FlushInstructionCache(GetCurrentProcess(), tramp, 11);
    g_origAdd = reinterpret_cast<FnAddEnableStateChild>(tramp);

    // Patch entry with 5-byte jmp + 1 NOP.
    uint8_t patch[6] = { 0xE9, 0, 0, 0, 0, 0x90 };
    const int32_t fwdRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&HookAddEnableStateChild) - (target + 5));
    std::memcpy(patch + 1, &fwdRel, 4);
    if (!Write(target, patch, sizeof(patch))) {
        Line("[EnableParentIndex] Refused: Write failed at %08X", static_cast<uint32_t>(target));
        return;
    }

    InterlockedExchange(&g_active, 1);
    g_enableParentIdxInstalled = true;
    Line("[EnableParentIndex] LIVE at RVA=0x%08X (startup O(1) index, minWalk=%u, maxLists=%zu)",
         static_cast<uint32_t>(kRvaAddEnableStateChild), kIndexMinWalk, kMaxIndexedLists);
}

void EnableParentIndexAtDataLoaded() {
    if (!g_enableParentIdxInstalled) return;
    if (InterlockedExchange(&g_active, 0) == 0) return;

    size_t freedLists = 0;
    AcquireSRWLockExclusive(&g_lock);
    freedLists = g_index.size();
    g_index.clear();
    ReleaseSRWLockExclusive(&g_lock);

    Line("[EnableParentIndex] Disabled at kDataLoaded (lists=%zu hits=%lld fastIns=%lld rebuilds=%lld)",
         freedLists, g_epiHits, g_epiFastIns, g_epiRebuilds);
}

}  // namespace ws
