// BSSpinLockFastLE.cpp — x86 LE fast-path for BSSpinLock::Lock (RVA 0x00001710).
// Replaces GetCurrentThreadId() IAT call with fs:[0x24], InterlockedCompareExchange() IAT call
// with inline lock cmpxchg, uses TTAS (read-before-cmpxchg) to avoid cache-line bouncing,
// and uses _mm_pause() -> SwitchToThread() -> Sleep(0) -> Sleep(1) backoff to prevent
// worker-thread priority-inversion deadlocks.
#include "Common.h"
#include <intrin.h>
#include <immintrin.h>
#include <cstring>

namespace ws {

bool g_spinLockFastOn = true;
bool g_spinLockFastInstalled = false;
volatile LONG64 g_spinFastCalls = 0;

namespace {

constexpr uintptr_t kRvaSpinLock = 0x00001710;  // verified BSSpinLock::Lock in TESV.exe 1.9.32.0
constexpr uint8_t kExpectedBytes[10] = {
    0x56, 0x57, 0x8B, 0xF1, 0xFF, 0x15, 0x0C, 0xB2, 0x06, 0x01
};

struct RawSpinLock {
    volatile LONG owningThread;
    volatile LONG lockCount;
};

void __fastcall HookBSSpinLock(RawSpinLock* self, uintptr_t /*edx*/, const char* /*name*/) {
    if (!self) return;

    // Fast single-instruction TEB read for current thread ID (exact equivalent of GetCurrentThreadId()).
    const LONG tid = static_cast<LONG>(__readfsdword(0x24));

    // Re-entrant acquisition: owning thread already holds the lock.
    if (self->owningThread == tid) {
        ++self->lockCount;
        return;
    }

    // Uncontended fast-path.
    if (_InterlockedCompareExchange(&self->owningThread, tid, 0) == 0) {
        self->lockCount = 1;
        return;
    }

    // Contended path: TTAS (read-only spin before lock cmpxchg) + progressive yield
    // so lower-priority worker threads never starve under Sleep(0) storms.
    uint32_t spin = 0;
    for (;;) {
        if (spin < 64u) {
            ++spin;
            _mm_pause();
        } else if (spin < 256u) {
            ++spin;
            _mm_pause();
            _mm_pause();
            SwitchToThread();
        } else if (spin < 2048u) {
            ++spin;
            Sleep(0);
        } else {
            Sleep(1);
        }

        // Plain read first avoids exclusive cache-line invalidation while the lock is held.
        if (self->owningThread == 0 &&
            _InterlockedCompareExchange(&self->owningThread, tid, 0) == 0) {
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
    Line("[SpinLockFast] LIVE at RVA=0x%08X (fs:[0x24] + TTAS lock cmpxchg + SwitchToThread backoff)",
         static_cast<uint32_t>(kRvaSpinLock));
}

}  // namespace ws
