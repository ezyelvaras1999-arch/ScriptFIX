// IniSettingGetFastLE.cpp — O(1) case-insensitive cache for
//   1) SettingCollectionList<Setting>::GetSetting (RVA 0x001263E0, bool __thiscall(name, out))
//   2) INISettingCollection::AddSetting           (RVA 0x0002CEB0, void __thiscall(setting))
// Both share the +0x10C BSTSimpleList<Setting*> and Setting::name at +0x08 (TESV.exe 1.9.32.0).
// GetSetting self-verifies the first 64 hits against vanilla; AddSetting uses tail-hiding on
// unique keys so vanilla performs allocation & head-insert in O(1), and delegates real duplicates
// to vanilla to preserve warning logs. Disabled and freed automatically at kDataLoaded.
#include "Common.h"
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>

namespace ws {

bool g_iniGetFastOn = true;
bool g_iniGetFastInstalled = false;
volatile LONG64 g_igfCalls = 0;
volatile LONG64 g_igfHits = 0;
volatile LONG64 g_igfRebuilds = 0;
volatile LONG64 g_igfChecks = 0;
volatile LONG64 g_igfAddFast = 0;
volatile LONG64 g_igfAddDups = 0;

namespace {

constexpr uintptr_t kRvaIniGetSetting = 0x001263E0;  // bool __thiscall (const char* name, Setting** out)
constexpr uintptr_t kRvaIniAddSetting = 0x0002CEB0;  // void __thiscall (Setting* setting)
constexpr size_t    kListOffset = 0x10C;             // BSTSimpleList<Setting*> on SettingCollectionList
constexpr size_t    kSettingNameOffset = 0x08;       // const char* name on 32-bit LE Setting
constexpr size_t    kMaxWalkNodes = 100000;
constexpr LONG      kVerifyFirst = 64;

constexpr uint8_t kGetPrologue[5] = {
    0x53,                   // push ebx
    0x8B, 0x5C, 0x24, 0x08  // mov ebx, [esp+0x08]
};

constexpr uint8_t kAddPrologue[6] = {
    0x51,                         // push ecx
    0xA1, 0x54, 0xEB, 0xBB, 0x01  // mov eax, ds:[0x01BBEB54] (TLS index)
};

struct ListNode {
    uintptr_t item;
    ListNode* next;
};

struct CollCache {
    uintptr_t headItem = 0;
    ListNode* headNext = nullptr;
    std::unordered_map<std::string, uintptr_t> map;
};

using FnGetSetting = bool(__fastcall*)(uintptr_t self, uintptr_t edx, const char* name, uintptr_t* out);
using FnAddSetting = void(__fastcall*)(uintptr_t self, uintptr_t edx, uintptr_t setting);

FnGetSetting g_origGetSetting = nullptr;
FnAddSetting g_origAddSetting = nullptr;
volatile LONG g_active = 0;
volatile LONG g_verifyRemaining = kVerifyFirst;
bool g_getInstalled = false;
bool g_addInstalled = false;

SRWLOCK g_lock = SRWLOCK_INIT;
std::unordered_map<uintptr_t, CollCache> g_caches;

std::string LowerAscii(const char* s) {
    std::string out;
    if (!s) return out;
    const size_t n = std::strlen(s);
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c + ('a' - 'A'));
        out.push_back(static_cast<char>(c));
    }
    return out;
}

void BuildCacheLocked(uintptr_t self, CollCache& c) {
    c.map.clear();
    auto* node = reinterpret_cast<ListNode*>(self + kListOffset);
    c.headItem = node->item;
    c.headNext = node->next;

    size_t guard = 0;
    while (node && (node->item != 0 || node->next != nullptr) && guard < kMaxWalkNodes) {
        ++guard;
        const uintptr_t item = node->item;
        if (item != 0) {
            const char* sname = *reinterpret_cast<const char* const*>(item + kSettingNameOffset);
            if (sname) {
                c.map.try_emplace(LowerAscii(sname), item);
            }
        }
        node = node->next;
    }
    InterlockedIncrement64(&g_igfRebuilds);
}

bool __fastcall HookGetSetting(uintptr_t self, uintptr_t /*edx*/, const char* name, uintptr_t* out) {
    if (!g_active || !self || !name || !out) {
        return g_origGetSetting(self, 0, name, out);
    }

    InterlockedIncrement64(&g_igfCalls);
    const std::string key = LowerAscii(name);

    uintptr_t cachedItem = 0;
    bool found = false;

    AcquireSRWLockExclusive(&g_lock);
    if (!g_active) {
        ReleaseSRWLockExclusive(&g_lock);
        return g_origGetSetting(self, 0, name, out);
    }

    auto* head = reinterpret_cast<ListNode*>(self + kListOffset);
    auto& cache = g_caches[self];
    if (cache.map.empty() || cache.headItem != head->item || cache.headNext != head->next) {
        BuildCacheLocked(self, cache);
    }

    auto it = cache.map.find(key);
    if (it != cache.map.end()) {
        cachedItem = it->second;
        found = true;
    }
    ReleaseSRWLockExclusive(&g_lock);

    // Self-verify the first kVerifyFirst lookups against vanilla.
    if (g_verifyRemaining > 0 && InterlockedDecrement(&g_verifyRemaining) >= 0) {
        InterlockedIncrement64(&g_igfChecks);
        uintptr_t refItem = 0;
        const bool refFound = g_origGetSetting(self, 0, name, &refItem);
        if (refFound != found || (refFound && refItem != cachedItem)) {
            InterlockedExchange(&g_active, 0);
            Line("[IniGetFast] Self-verify MISMATCH for '%s' (cached=%d/%08X ref=%d/%08X) -> auto-disabled!",
                 name, found ? 1 : 0, static_cast<uint32_t>(cachedItem),
                 refFound ? 1 : 0, static_cast<uint32_t>(refItem));
            if (refFound) *out = refItem;
            return refFound;
        }
    }

    if (found) {
        *out = cachedItem;
        InterlockedIncrement64(&g_igfHits);
        return true;
    }
    return false;
}

void __fastcall HookAddSetting(uintptr_t self, uintptr_t /*edx*/, uintptr_t setting) {
    if (!g_active || !self || !setting) {
        g_origAddSetting(self, 0, setting);
        return;
    }

    const char* sname = *reinterpret_cast<const char* const*>(setting + kSettingNameOffset);
    if (!sname) {
        g_origAddSetting(self, 0, setting);
        return;
    }

    auto* head = reinterpret_cast<ListNode*>(self + kListOffset);
    if (head->item == 0 && head->next == nullptr) {
        g_origAddSetting(self, 0, setting);
        return;
    }

    const std::string key = LowerAscii(sname);

    AcquireSRWLockExclusive(&g_lock);
    if (!g_active) {
        ReleaseSRWLockExclusive(&g_lock);
        g_origAddSetting(self, 0, setting);
        return;
    }

    auto& cache = g_caches[self];
    if (cache.map.empty() || cache.headItem != head->item || cache.headNext != head->next) {
        BuildCacheLocked(self, cache);
    }

    if (cache.map.find(key) != cache.map.end()) {
        // Real duplicate: release lock and delegate to vanilla to preserve warning log & behavior.
        InterlockedIncrement64(&g_igfAddDups);
        ReleaseSRWLockExclusive(&g_lock);
        g_origAddSetting(self, 0, setting);
        return;
    }

    // Temporarily hide tail so vanilla checks only head (1 node) and allocates/inserts at head in O(1).
    ListNode* savedNext = head->next;
    head->next = nullptr;
    g_origAddSetting(self, 0, setting);

    if (head->next != nullptr && head->item == setting) {
        head->next->next = savedNext;
        cache.map.emplace(key, setting);
        cache.headItem = head->item;
        cache.headNext = head->next;
        InterlockedIncrement64(&g_igfAddFast);
    } else if (head->item == setting && savedNext == nullptr) {
        cache.map.emplace(key, setting);
        cache.headItem = head->item;
        cache.headNext = head->next;
        InterlockedIncrement64(&g_igfAddFast);
    } else {
        // Fallback if allocation failed (OOM) or unexpected state: restore chain verbatim.
        head->next = savedNext;
    }

    ReleaseSRWLockExclusive(&g_lock);
}

bool InstallHook(uintptr_t rva, const uint8_t* expected, size_t len, void* hookFn, uintptr_t* outOrig, const char* label) {
    const uintptr_t target = g_exe + rva;
    uint8_t cur[16] = {};
    if (len < 5 || len > sizeof(cur)) return false;

    __try {
        std::memcpy(cur, reinterpret_cast<const void*>(target), len);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Line("[IniGetFast] %s refused: unreadable prologue at %08X", label, static_cast<uint32_t>(target));
        return false;
    }
    if (std::memcmp(cur, expected, len) != 0) {
        Line("[IniGetFast] %s refused: prologue mismatch at %08X", label, static_cast<uint32_t>(target));
        return false;
    }

    auto* tramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 32, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!tramp) {
        Line("[IniGetFast] %s refused: VirtualAlloc failed", label);
        return false;
    }
    std::memcpy(tramp, expected, len);
    tramp[len] = 0xE9;
    const int32_t backRel = static_cast<int32_t>((target + len) - (reinterpret_cast<uintptr_t>(tramp) + len + 5));
    std::memcpy(tramp + len + 1, &backRel, 4);
    FlushInstructionCache(GetCurrentProcess(), tramp, len + 5);
    *outOrig = reinterpret_cast<uintptr_t>(tramp);

    uint8_t patch[16] = {};
    std::memset(patch, 0x90, len);
    patch[0] = 0xE9;
    const int32_t fwdRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(hookFn) - (target + 5));
    std::memcpy(patch + 1, &fwdRel, 4);
    if (!Write(target, patch, len)) {
        Line("[IniGetFast] %s refused: Write failed at %08X", label, static_cast<uint32_t>(target));
        return false;
    }
    return true;
}

}  // namespace

void InstallIniSettingGetFast() {
    g_iniGetFastOn = Ini("IniSettingGetFast", 1) != 0;
    g_iniGetFastInstalled = false;
    g_getInstalled = false;
    g_addInstalled = false;
    if (!g_iniGetFastOn) {
        Line("[IniGetFast] Disabled via INI");
        return;
    }

    uintptr_t origGet = 0;
    uintptr_t origAdd = 0;

    g_getInstalled = InstallHook(
        kRvaIniGetSetting, kGetPrologue, sizeof(kGetPrologue),
        reinterpret_cast<void*>(&HookGetSetting), &origGet, "GetSetting");
    if (g_getInstalled) {
        g_origGetSetting = reinterpret_cast<FnGetSetting>(origGet);
    }

    g_addInstalled = InstallHook(
        kRvaIniAddSetting, kAddPrologue, sizeof(kAddPrologue),
        reinterpret_cast<void*>(&HookAddSetting), &origAdd, "AddSetting");
    if (g_addInstalled) {
        g_origAddSetting = reinterpret_cast<FnAddSetting>(origAdd);
    }

    if (g_getInstalled || g_addInstalled) {
        InterlockedExchange(&g_active, 1);
        g_iniGetFastInstalled = true;
        Line("[IniGetFast] LIVE (Get=%d@0x%08X Add=%d@0x%08X list=+0x%X name=+0x%X self-verify=%ld)",
             g_getInstalled ? 1 : 0, static_cast<uint32_t>(kRvaIniGetSetting),
             g_addInstalled ? 1 : 0, static_cast<uint32_t>(kRvaIniAddSetting),
             static_cast<unsigned>(kListOffset),
             static_cast<unsigned>(kSettingNameOffset),
             kVerifyFirst);
    }
}

void IniSettingGetFastAtDataLoaded() {
    if (!g_iniGetFastInstalled) return;
    if (InterlockedExchange(&g_active, 0) == 0) return;

    size_t colls = 0;
    AcquireSRWLockExclusive(&g_lock);
    colls = g_caches.size();
    g_caches.clear();
    ReleaseSRWLockExclusive(&g_lock);

    Line("[IniGetFast] Disabled at kDataLoaded (colls=%zu calls=%lld hits=%lld addFast=%lld addDups=%lld rebuilds=%lld checks=%lld)",
         colls, g_igfCalls, g_igfHits, g_igfAddFast, g_igfAddDups, g_igfRebuilds, g_igfChecks);
}

}  // namespace ws
