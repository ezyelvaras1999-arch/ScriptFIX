// BSSpinLockFastLE.cpp — x86 LE fast-path for BSSpinLock::Lock (RVA 0x00001710).
// Replaces GetCurrentThreadId() IAT call with fs:[0x24], InterlockedCompareExchange() IAT call
// with inline lock cmpxchg, and adds _mm_pause() backoff before Sleep(0)/Sleep(1).
#include "Common.h"
#include <intrin.h>
#include <immintrin.h>
#include <cstring>

namespace ws {

bool g_spinLockFastOn = true;
bool g_spinLockFastInstalled = false;
volatile LONG64 g_spinFastCalls = 0;

namespace {

constexpr uintptr_t kRvaSpinLock = 0x00001710;  // verified aSpinLock in TESV.exe 1.9.32.0
constexpr uint8_t kExpectedBytes[10] = {
    0x56, 0x57, 0x8B, 0xF1, 0xFF, 0x15, 0x0C, 0xB2, 0x06, 0x01
};

struct RawSpinLock {
    volatile LONG owningThread;
    volatile LONG lockCount;
};

void __fastcall HookBSSpinLock(RawSpinLock* self, uintptr_t /*edx*/, const char* /*name*/) {
    if (!self) return;
    // Fast single-instruction TEB read for current thread ID (zero kernel32 IAT call).
    const LONG tid = static_cast<LONG>(__readfsdword(0x24));

    if (self->owningThread == tid) {
        _InterlockedIncrement(&self->lockCount);
        return;
    }

    if (_InterlockedCompareExchange(&self->owningThread, tid, 0) == 0) {
        self->lockCount = 1;
        return;
    }

    // Contended path: _mm_pause() first before yielding to kernel scheduler.
    uint32_t spin = 0;
    for (;;) {
        if (spin < 16u) {
            ++spin;
            _mm_pause();
        } else if (spin < 10016u) {
            ++spin;
            Sleep(0);
        } else {
            Sleep(1);
        }
        if (_InterlockedCompareExchange(&self->owningThread, tid, 0) == 0) {
            self->lockCount = 1;
            return;
        }
    }
}

}  // namespace

void InstallBSSpinLockFast() {
    g_spinLockFastOn = Ini("SpinLockFast", 1) != 0;
    g_spinLockFastInstalled = false;
    if (!g_spinLockFastOn) {
        Line("[SpinLockFast] Disabled via INI");
        return;
    }

    const uintptr_t target = g_exe + kRvaSpinLock;
    uint8_t cur[sizeof(kExpectedBytes)] = {};
    __try {
        std::memcpy(cur, reinterpret_cast<const void*>(target), sizeof(cur));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Line("[SpinLockFast] Refused: could not read prologue at %08X", static_cast<uint32_t>(target));
        return;
    }
    if (std::memcmp(cur, kExpectedBytes, sizeof(kExpectedBytes)) != 0) {
        Line("[SpinLockFast] Refused: prologue mismatch at %08X (another mod hooked it?)", static_cast<uint32_t>(target));
        return;
    }

    uint8_t patch[5];
    patch[0] = 0xE9;  // jmp rel32
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&HookBSSpinLock) - (target + 5));
    std::memcpy(patch + 1, &rel, 4);
    if (!Write(target, patch, sizeof(patch))) {
        Line("[SpinLockFast] Refused: Write failed at %08X", static_cast<uint32_t>(target));
        return;
    }

    g_spinLockFastInstalled = true;
    Line("[SpinLockFast] LIVE at RVA=0x%08X (fs:[0x24] + lock cmpxchg + _mm_pause backoff)",
         static_cast<uint32_t>(kRvaSpinLock));
}

}  // namespace ws
