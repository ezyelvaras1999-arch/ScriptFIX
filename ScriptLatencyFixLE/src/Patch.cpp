// 32-bit x86 code patching: executable stubs, atomic writes, vtable slot swaps, call-site hooks, and entry detours.
#include "Common.h"

namespace ws {
namespace {
uint8_t* NextStub() {
    static uint8_t* stubs = nullptr;
    static size_t used = 0;
    if (!stubs || used + 48 > 0x1000) {
        stubs = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
        used = 0;
    }
    if (!stubs) return nullptr;
    uint8_t* const stub = stubs + used;
    used += 48;
    return stub;
}

// Writes 5-byte x86 relative jump: E9 rel32.
void RelJump(uint8_t* at, uintptr_t to) {
    at[0] = 0xE9;
    const int32_t rel = static_cast<int32_t>(to - (reinterpret_cast<uintptr_t>(at) + 5));
    memcpy(at + 1, &rel, 4);
}

// Overwrites n bytes at code with op (E8 call or E9 jmp) to stub, padded with NOPs.
bool Redirect(uint8_t* code, uint8_t op, const uint8_t* stub, size_t n) {
    if (n < 5 || n > 16) return false;
    uint8_t patch[16];
    memset(patch, 0x90, n);
    patch[0] = op;
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(stub) - (reinterpret_cast<uintptr_t>(code) + 5));
    memcpy(patch + 1, &rel, 4);
    return Write(reinterpret_cast<uintptr_t>(code), patch, n);
}

struct WatchedSite { const uint8_t* at; size_t n; uint8_t bytes[16]; } g_watched[2];
int g_watchedCount = 0;
}  // namespace

bool Write(uintptr_t at, const void* bytes, size_t n) {
    if (!at || !n) return false;
    void* p = reinterpret_cast<void*>(at);
    DWORD old;
    if (!VirtualProtect(p, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    if (n == 4 && !(at & 3)) InterlockedExchange(static_cast<volatile LONG*>(p), *static_cast<const LONG*>(bytes));
    else memcpy(p, bytes, n);
    VirtualProtect(p, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, n);
    return true;
}

bool Swap(uintptr_t slot, At game, void* fn) {
    if (!slot || !HasAddr(game)) return false;
    void* p = reinterpret_cast<void*>(slot);
    void* gameFn = reinterpret_cast<void*>(Addr(game));
    DWORD old;
    if (!VirtualProtect(p, kPtrSize, PAGE_READWRITE, &old)) return false;
    const bool swapped = InterlockedCompareExchangePointer(static_cast<void* volatile*>(p), fn, gameFn) == gameFn;
    VirtualProtect(p, kPtrSize, old, &old);
    return swapped;
}

void CheckWatchedSites() {
    for (int i = 0; i < g_watchedCount; ++i)
        if (memcmp(g_watched[i].at, g_watched[i].bytes, g_watched[i].n)) {
            g_watchedCount = 0;
            Stop(i ? "the callable test's call was changed by another plugin" : "the native call was changed by another plugin");
        }
}

bool CallSite(At site, const char* game, size_t n, const char* pre, size_t preN, void* fn, bool watch) {
    if (!HasAddr(site) || n < 5 || n > 16) return false;
    uint8_t* code = reinterpret_cast<uint8_t*>(Addr(site));
    if (memcmp(code, game, n)) return false;
    uint8_t* const stub = NextStub();
    if (!stub) return false;
    if (preN) memcpy(stub, pre, preN);
    RelJump(stub + preN, reinterpret_cast<uintptr_t>(fn));
    if (!Redirect(code, 0xE8, stub, n)) return false;
    if (watch && g_watchedCount < 2) {
        WatchedSite& watched = g_watched[g_watchedCount++];
        watched.at = code;
        watched.n = n;
        memcpy(watched.bytes, code, n);
    }
    return true;
}

bool Detour(At entry, const char* game, size_t n, void* fn, uintptr_t* orig) {
    if (!HasAddr(entry) || n < 5 || n > 16) return false;
    uint8_t* code = reinterpret_cast<uint8_t*>(Addr(entry));
    if (memcmp(code, game, n)) return false;
    uint8_t* const stub = NextStub();
    if (!stub) return false;
    RelJump(stub, reinterpret_cast<uintptr_t>(fn));
    memcpy(stub + 16, code, n);
    RelJump(stub + 16 + n, reinterpret_cast<uintptr_t>(code) + n);
    *orig = reinterpret_cast<uintptr_t>(stub + 16);
    return Redirect(code, 0xE9, stub, n);
}

}  // namespace ws
