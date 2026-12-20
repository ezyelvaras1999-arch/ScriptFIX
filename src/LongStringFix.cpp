// LongStringFix.cpp — Backport of Papyrus Long String Fix for Skyrim LE (TESV.exe 1.9.32.0, x86).
// Fixes CTD when loading a save containing a Papyrus string of 4096+ characters (ReadableStringTable::Load).
// Verified directly on TESV.exe 1.9.32.0:
//   Site:      VA 0x00C40068 (RVA 0x00840068), resumes at VA 0x00C400B5 (RVA 0x008400B5)
//   Allocator: VA 0x00A49530 (RVA 0x00649530), tag global VA 0x0110D124 (RVA 0x00D0D124)
#include "Common.h"
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

namespace ws {

bool g_longStringFixOn = true;
bool g_longStringFixInstalled = false;
volatile LONG64 g_longStringsFixed = 0;

namespace {

constexpr uintptr_t kRvaSite = 0x00840068;       // VA 0x00C40068
constexpr uintptr_t kRvaBack = 0x008400B5;       // VA 0x00C400B5
constexpr uintptr_t kRvaAllocFn = 0x00649530;    // VA 0x00A49530
constexpr uintptr_t kRvaAllocTag = 0x00D0D124;   // VA 0x0110D124

constexpr size_t kChunkData = 0x1000;
constexpr size_t kCurOff = 0x1000;
constexpr size_t kEndOff = 0x1004;
constexpr size_t kNextOff = 0x1008;
constexpr size_t kChunkSize = 0x100C;

// Exact expected bytes at VA 0x00C40068 (28 bytes)
const uint8_t kExpected[] = {
    0x8B, 0x44, 0x24, 0x1C,                         // mov eax, [esp+0x1C]
    0x8B, 0x8F, 0x00, 0x10, 0x00, 0x00,             // mov ecx, [edi+0x1000]
    0x40,                                           // inc eax
    0x0F, 0xB7, 0xC0,                               // movzx eax, ax
    0x03, 0xC8,                                     // add ecx, eax
    0x89, 0x44, 0x24, 0x1C,                         // mov [esp+0x1C], eax
    0x3B, 0x8F, 0x04, 0x10, 0x00, 0x00,             // cmp ecx, [edi+0x1004]
    0x76, 0x31                                      // jbe 0x00C400B5
};

struct ShadowEntry {
    std::unique_ptr<uint8_t[]> shadow;
    std::unique_ptr<uint8_t[]> text;
};

CRITICAL_SECTION g_poolLock;
bool g_lockInit = false;
std::vector<ShadowEntry> g_pool;
uintptr_t g_longStrBack = 0;

inline uintptr_t Exe(uintptr_t rva) { return g_exe + rva; }

bool IsShadow(uintptr_t chunk) {
    if (!g_lockInit || !chunk) return false;
    EnterCriticalSection(&g_poolLock);
    bool found = false;
    for (const auto& e : g_pool) {
        if (reinterpret_cast<uintptr_t>(e.shadow.get()) == chunk) {
            found = true;
            break;
        }
    }
    LeaveCriticalSection(&g_poolLock);
    return found;
}

uintptr_t MakeShadow(uint32_t size) {
    ShadowEntry e;
    e.shadow.reset(new (std::nothrow) uint8_t[kChunkSize]());
    e.text.reset(new (std::nothrow) uint8_t[size]());
    if (!e.shadow || !e.text) return 0;

    const uintptr_t shadowPtr = reinterpret_cast<uintptr_t>(e.shadow.get());
    const uintptr_t cur = reinterpret_cast<uintptr_t>(e.text.get());
    const uintptr_t end = cur + size;
    memcpy(e.shadow.get() + kCurOff, &cur, sizeof(cur));
    memcpy(e.shadow.get() + kEndOff, &end, sizeof(end));

    EnterCriticalSection(&g_poolLock);
    g_pool.push_back(std::move(e));
    LeaveCriticalSection(&g_poolLock);
    return shadowPtr;
}

using AllocChunkFn = uintptr_t(__thiscall*)(uintptr_t self, uint32_t size, uint32_t tag);

uintptr_t AllocVanillaChunk(uintptr_t listTable, uintptr_t allocatorThis) {
    auto alloc = reinterpret_cast<AllocChunkFn>(Exe(kRvaAllocFn));
    const uint32_t tag = *reinterpret_cast<const uint32_t*>(Exe(kRvaAllocTag));
    const uintptr_t chunk = alloc(allocatorThis, static_cast<uint32_t>(kChunkSize), tag);
    if (!chunk) return 0;

    // Exact vanilla linked-list & header initialization (from 0x00C40099..0x00C400B3)
    auto* head = reinterpret_cast<uintptr_t*>(listTable + 0x04);
    *reinterpret_cast<uintptr_t*>(chunk + kNextOff) = *head;
    *head = chunk;
    *reinterpret_cast<uintptr_t*>(chunk + kCurOff) = chunk;
    *reinterpret_cast<uintptr_t*>(chunk + kEndOff) = chunk + kChunkData;
    return chunk;
}

extern "C" uintptr_t __cdecl ReserveLongStringLE(uintptr_t listTable, uintptr_t curChunk, uint32_t len, uintptr_t allocatorThis) {
    const uint32_t size = len + 1;
    const bool shadow = IsShadow(curChunk);

    // Normal string (< 4096 chars): keep exact vanilla behavior.
    if (size <= kChunkData) {
        if (!shadow && curChunk) {
            const uint32_t cur = *reinterpret_cast<const uint32_t*>(curChunk + kCurOff);
            const uint32_t end = *reinterpret_cast<const uint32_t*>(curChunk + kEndOff);
            if (cur <= end && size <= (end - cur)) {
                return curChunk;
            }
        }
        return AllocVanillaChunk(listTable, allocatorThis);
    }

    // Long string (>= 4096 chars): allocate a dedicated heap buffer framed by a shadow chunk.
    const uintptr_t s = MakeShadow(size);
    if (s) {
        const LONG64 n = InterlockedIncrement64(&g_longStringsFixed);
        if (n <= 20) {
            Line("[LongStringFix] long string loaded (len=%u, total=%lld)", len, n);
        }
        return s;
    }
    return AllocVanillaChunk(listTable, allocatorThis);
}

__declspec(naked) void LongStringStub() {
    __asm {
        mov eax, [esp + 0x1C]       // uint32_t len
        lea ecx, [eax + 1]          // size = len + 1 (no 16-bit wrap)
        mov [esp + 0x1C], ecx       // store size back for 0x00C400DD
        mov edx, [esp + 0x20]       // allocatorThis
        push edx                    // arg4: allocatorThis
        push eax                    // arg3: len
        push edi                    // arg2: curChunk
        push esi                    // arg1: ReadableStringTable*
        call ReserveLongStringLE    // __cdecl
        add esp, 16
        mov edi, eax                // edi = chunk (vanilla or shadow)
        jmp g_longStrBack           // resume at 0x00C400B5
    }
}

}  // namespace

void ClearLongStringPool() {
    if (!g_lockInit) return;
    EnterCriticalSection(&g_poolLock);
    const size_t n = g_pool.size();
    g_pool.clear();
    g_pool.shrink_to_fit();
    LeaveCriticalSection(&g_poolLock);
    if (n > 0) {
        Line("[LongStringFix] freed %zu shadow buffer(s) from previous load", n);
    }
}

void InstallLongStringFix() {
    g_longStringFixOn = Ini("LongStringFix", 1) != 0;
    if (!g_longStringFixOn) {
        Line("[LongStringFix] disabled in INI");
        return;
    }

    const uintptr_t site = Exe(kRvaSite);
    if (memcmp(reinterpret_cast<const void*>(site), kExpected, sizeof(kExpected)) != 0) {
        Line("[LongStringFix] skipped (unexpected bytes at %08X)", static_cast<uint32_t>(site));
        return;
    }

    if (!g_lockInit) {
        InitializeCriticalSection(&g_poolLock);
        g_lockInit = true;
    }
    g_longStrBack = Exe(kRvaBack);

    DWORD oldProt = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(site), 5, PAGE_EXECUTE_READWRITE, &oldProt)) {
        Line("[LongStringFix] skipped (VirtualProtect failed at %08X)", static_cast<uint32_t>(site));
        return;
    }
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&LongStringStub) - (site + 5));
    *reinterpret_cast<uint8_t*>(site) = 0xE9;
    *reinterpret_cast<int32_t*>(site + 1) = rel;
    VirtualProtect(reinterpret_cast<void*>(site), 5, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site), 5);

    g_longStringFixInstalled = true;
    Line("[LongStringFix] installed at %08X (fixes Papyrus save strings >= 4096 chars)", static_cast<uint32_t>(site));
}

}  // namespace ws
