// RegionListFastLE.cpp — O(1) FormID cache for TESRegionList::LookupByID (RVA 0x0008E420)
// via its single call-site at RVA 0x0001FC6D in TESV.exe 1.9.32.0.
// Vanilla walks BSTSimpleList<TESRegion*> (+0x04) comparing TESForm::formID (+0x0C).
// Self-verifies the first 64 hits against vanilla and frees automatically at kDataLoaded.
#include "Common.h"
#include <cstdint>
#include <cstring>
#include <unordered_map>

namespace ws {

bool g_regionListFastOn = true;
bool g_regionListFastInstalled = false;
volatile LONG64 g_rlCalls = 0;
volatile LONG64 g_rlHits = 0;
volatile LONG64 g_rlMisses = 0;
volatile LONG64 g_rlRebuilds = 0;
volatile LONG64 g_rlChecks = 0;

namespace {

constexpr uintptr_t kRvaLookupByID = 0x0008E420;
constexpr uintptr_t kRvaCallSite   = 0x0001FC6D;  // E8 AE E7 06 00 -> 0x0008E420
constexpr size_t    kListOffset    = 0x04;        // BSTSimpleList<TESRegion*> on 32-bit LE TESRegionList
constexpr size_t    kFormIdOffset  = 0x0C;        // uint32_t formID on 32-bit LE TESForm
constexpr size_t    kMaxWalkNodes  = 100000;
constexpr LONG      kVerifyFirst   = 64;

struct ListNode {
    uintptr_t item;
    ListNode* next;
};

using FnLookupByID = uintptr_t(__fastcall*)(uintptr_t self, uintptr_t edx, uint32_t formID);

FnLookupByID g_origLookup = nullptr;
volatile LONG g_active = 0;
volatile LONG g_verifyRemaining = kVerifyFirst;

SRWLOCK g_lock = SRWLOCK_INIT;
uintptr_t g_cachedList = 0;
uintptr_t g_headItem = 0;
ListNode* g_headNext = nullptr;
std::unordered_map<uint32_t, uintptr_t> g_map;

void RebuildLocked(uintptr_t regionList) {
    g_map.clear();
    g_cachedList = regionList;
    auto* node = reinterpret_cast<ListNode*>(regionList + kListOffset);
    g_headItem = node->item;
    g_headNext = node->next;

    size_t guard = 0;
    while (node && guard < kMaxWalkNodes) {
        ++guard;
        if (node->item != 0) {
            const uint32_t id = *reinterpret_cast<const uint32_t*>(node->item + kFormIdOffset);
            g_map.try_emplace(id, node->item);
        }
        node = node->next;
    }
    InterlockedIncrement64(&g_rlRebuilds);
}

uintptr_t __fastcall HookLookupByID(uintptr_t regionList, uintptr_t /*edx*/, uint32_t formID) {
    if (!g_active || !regionList) {
        return g_origLookup(regionList, 0, formID);
    }

    InterlockedIncrement64(&g_rlCalls);

    uintptr_t result = 0;
    bool found = false;

    AcquireSRWLockExclusive(&g_lock);
    if (!g_active) {
        ReleaseSRWLockExclusive(&g_lock);
        return g_origLookup(regionList, 0, formID);
    }

    auto* head = reinterpret_cast<ListNode*>(regionList + kListOffset);
    if (g_cachedList != regionList || g_headItem != head->item || g_headNext != head->next) {
        RebuildLocked(regionList);
    }

    auto it = g_map.find(formID);
    if (it != g_map.end()) {
        result = it->second;
        found = true;
    }
    ReleaseSRWLockExclusive(&g_lock);

    if (g_verifyRemaining > 0 && InterlockedDecrement(&g_verifyRemaining) >= 0) {
        InterlockedIncrement64(&g_rlChecks);
        const uintptr_t ref = g_origLookup(regionList, 0, formID);
        if (ref != result) {
            InterlockedExchange(&g_active, 0);
            Line("[RegionListFast] Self-verify MISMATCH (formID=%08X cached=%08X ref=%08X) -> auto-disabled!",
                 formID, static_cast<uint32_t>(result), static_cast<uint32_t>(ref));
            return ref;
        }
    }

    if (found) InterlockedIncrement64(&g_rlHits);
    else       InterlockedIncrement64(&g_rlMisses);
    return result;
}

}  // namespace

void InstallRegionListFast() {
    g_regionListFastOn = Ini("RegionListFast", 1) != 0;
    g_regionListFastInstalled = false;
    if (!g_regionListFastOn) {
        Line("[RegionListFast] Disabled via INI");
        return;
    }

    const uintptr_t callSite = g_exe + kRvaCallSite;
    const uint8_t expected[5] = { 0xE8, 0xAE, 0xE7, 0x06, 0x00 };
    uint8_t cur[5] = {};
    __try {
        std::memcpy(cur, reinterpret_cast<const void*>(callSite), sizeof(cur));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Line("[RegionListFast] Refused: unreadable call-site at %08X", static_cast<uint32_t>(callSite));
        return;
    }
    if (std::memcmp(cur, expected, sizeof(expected)) != 0) {
        Line("[RegionListFast] Refused: call-site mismatch at %08X", static_cast<uint32_t>(callSite));
        return;
    }

    g_origLookup = reinterpret_cast<FnLookupByID>(g_exe + kRvaLookupByID);

    uint8_t patch[5] = { 0xE8, 0, 0, 0, 0 };
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&HookLookupByID) - (callSite + 5));
    std::memcpy(patch + 1, &rel, 4);
    if (!Write(callSite, patch, sizeof(patch))) {
        Line("[RegionListFast] Refused: Write failed at %08X", static_cast<uint32_t>(callSite));
        return;
    }

    InterlockedExchange(&g_active, 1);
    g_regionListFastInstalled = true;
    Line("[RegionListFast] LIVE (callSite=0x%08X -> 0x%08X, self-verify=%ld)",
         static_cast<uint32_t>(kRvaCallSite), static_cast<uint32_t>(kRvaLookupByID), kVerifyFirst);
}

void RegionListFastAtDataLoaded() {
    if (!g_regionListFastInstalled) return;
    if (InterlockedExchange(&g_active, 0) == 0) return;

    AcquireSRWLockExclusive(&g_lock);
    g_map.clear();
    g_cachedList = 0;
    g_headItem = 0;
    g_headNext = nullptr;
    ReleaseSRWLockExclusive(&g_lock);

    Line("[RegionListFast] Disabled at kDataLoaded (calls=%lld hits=%lld miss=%lld rebuilds=%lld checks=%lld)",
         g_rlCalls, g_rlHits, g_rlMisses, g_rlRebuilds, g_rlChecks);
}

}  // namespace ws
