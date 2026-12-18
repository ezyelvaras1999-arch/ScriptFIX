// OpenPapyrus Phase 1 surgical fixes for Skyrim Legendary Edition (1.9.32.0, 32-bit x86):
//   1. GCBugFix        fixes RoundRobinCleanup stopping after 1 erase at the start cursor (arrays & detached objects).
//   2. ArrayCreateCap  raises dynamic ARRAY_CREATE (`new T[n]`) limit from 128 to 65,536 elements.
//   3. SafeIntDiv      prevents CTD on INT_MIN / -1 and INT_MIN % -1 (wraps to INT_MIN / returns 0).
//   4. HostileNullFix  guards Actor.IsHostileToActor(target) against null self/target CTD.
#include "Common.h"
#include <cstring>

namespace ws {
namespace {
constexpr uint32_t kRvaArrayCmpImm = 0x00864420;      // cmp edi, 0x80 at 0x00C6441E
constexpr uint32_t kRvaArrayPushImm = 0x00864427;     // push 0x80 at 0x00C64426
constexpr uint32_t kRvaArrayCheck = 0x0086441E;       // 81 FF 80 00 00 00 76 51 68 80 00 00 00
constexpr uint32_t kDefaultArrayCap = 0x80;
constexpr uint32_t kMaxArrayCap = 0x10000;            // 65,536

constexpr uint32_t kRvaIdiv = 0x00862A88;             // 8B 44 24 3C 99 F7 F9 (7 bytes)
constexpr uint32_t kRvaImod = 0x00862EC8;             // 8B 44 24 3C 99 F7 F9 (7 bytes)

constexpr uint32_t kRvaGcArrCall = 0x0084BE85;        // call 0x00C59DD0 inside ProcessArrayCleanup
constexpr uint32_t kRvaGcArrLoop = 0x00859EBD;        // 3B 7D 00 74 32
constexpr uint32_t kRvaGcArrCont = 0x00859EC2;
constexpr uint32_t kRvaGcArrExit = 0x00859EF4;
constexpr uint32_t kRvaGcArrFn = 0x00859DD0;

constexpr uint32_t kRvaGcObjCall = 0x0084A621;        // call 0x00C58150 inside ProcessObjectCleanup
constexpr uint32_t kRvaGcObjLoop = 0x00858237;        // 3B 7D 00 74 47
constexpr uint32_t kRvaGcObjCont = 0x0085823C;
constexpr uint32_t kRvaGcObjExit = 0x00858283;
constexpr uint32_t kRvaGcObjFn = 0x00858150;

using RoundRobinFn = void(__cdecl*)(float, uint32_t*, uintptr_t, void*, void*, void*);

RoundRobinFn g_origGcArr = nullptr;
RoundRobinFn g_origGcObj = nullptr;
uintptr_t g_gcArrCont = 0, g_gcArrExit = 0;
uintptr_t g_gcObjCont = 0, g_gcObjExit = 0;
volatile int32_t g_gcArrRem = 0;
volatile int32_t g_gcObjRem = 0;
uint8_t g_gcFixFlag = 0;

uintptr_t g_idivBack = 0;
uintptr_t g_imodBack = 0;
uint8_t g_safeDivFlag = 0;

void __cdecl WrappedGcArr(float budget, uint32_t* cursor, uintptr_t list, void* pred, void* elapsedFn, void* vm) {
    g_gcArrRem = list ? static_cast<int32_t>(Read<uint32_t>(list + 8)) : 0;
    g_origGcArr(budget, cursor, list, pred, elapsedFn, vm);
}

void __cdecl WrappedGcObj(float budget, uint32_t* cursor, uintptr_t list, void* pred, void* elapsedFn, void* vm) {
    g_gcObjRem = list ? static_cast<int32_t>(Read<uint32_t>(list + 8)) : 0;
    g_origGcObj(budget, cursor, list, pred, elapsedFn, vm);
}

__declspec(naked) void GcArrLoopStub() {
    __asm {
        cmp g_gcFixFlag, 0
        je vanilla_path
        test bl, bl
        jne do_exit
        dec g_gcArrRem
        jle do_exit
        jmp g_gcArrCont
    vanilla_path:
        cmp edi, dword ptr [ebp]
        je do_exit
        jmp g_gcArrCont
    do_exit:
        jmp g_gcArrExit
    }
}

__declspec(naked) void GcObjLoopStub() {
    __asm {
        cmp g_gcFixFlag, 0
        je vanilla_path
        test bl, bl
        jne do_exit
        dec g_gcObjRem
        jle do_exit
        jmp g_gcObjCont
    vanilla_path:
        cmp edi, dword ptr [ebp]
        je do_exit
        jmp g_gcObjCont
    do_exit:
        jmp g_gcObjExit
    }
}

__declspec(naked) void IdivStub() {
    __asm {
        mov eax, dword ptr [esp + 0x3C]
        cmp ecx, -1
        jne do_idiv
        cmp g_safeDivFlag, 0
        je do_idiv
        neg eax
        jmp g_idivBack
    do_idiv:
        cdq
        idiv ecx
        jmp g_idivBack
    }
}

__declspec(naked) void ImodStub() {
    __asm {
        mov eax, dword ptr [esp + 0x3C]
        cmp ecx, -1
        jne do_imod
        cmp g_safeDivFlag, 0
        je do_imod
        xor edx, edx
        jmp g_imodBack
    do_imod:
        cdq
        idiv ecx
        jmp g_imodBack
    }
}

bool WriteRel32(uintptr_t site, uint8_t opcode, uintptr_t target, size_t n) {
    if (n < 5 || n > 16) return false;
    uint8_t patch[16];
    memset(patch, 0x90, n);
    patch[0] = opcode;
    const int32_t rel = static_cast<int32_t>(target - (site + 5));
    memcpy(patch + 1, &rel, 4);
    return Write(site, patch, n);
}

bool PatchArrayCreate() {
    static const uint8_t expected[13] = {
        0x81, 0xFF, 0x80, 0x00, 0x00, 0x00,  // cmp edi, 0x80
        0x76, 0x51,                          // jbe +0x51
        0x68, 0x80, 0x00, 0x00, 0x00         // push 0x80
    };
    const uint8_t* at = reinterpret_cast<const uint8_t*>(g_exe + kRvaArrayCheck);
    if (memcmp(at, expected, sizeof expected) != 0) {
        // Check if already patched to 0x10000
        uint32_t curCmp = Read<uint32_t>(g_exe + kRvaArrayCmpImm);
        uint32_t curPush = Read<uint32_t>(g_exe + kRvaArrayPushImm);
        if (curCmp == kMaxArrayCap && curPush == kMaxArrayCap) {
            g_arrayCapAvailable = true;
            g_arrayCapOn = true;
            Line("ArrayCreateCap: already set to 65536");
            return true;
        }
        Line("ArrayCreateCap: bytes do not match TESV.exe 1.9.32.0: off");
        return false;
    }
    g_arrayCapAvailable = true;
    const bool enable = Ini("ArrayCreateCap", 1) != 0;
    SetArrayCreateCap(enable);
    Line("ArrayCreateCap: ready (active=%d, cap=%u)", g_arrayCapOn ? 1 : 0, g_arrayCapOn ? kMaxArrayCap : kDefaultArrayCap);
    return true;
}

bool PatchSafeIntDiv() {
    static const uint8_t expected[7] = {0x8B, 0x44, 0x24, 0x3C, 0x99, 0xF7, 0xF9};
    const uintptr_t idivSite = g_exe + kRvaIdiv;
    const uintptr_t imodSite = g_exe + kRvaImod;
    if (memcmp(reinterpret_cast<const void*>(idivSite), expected, 7) != 0 ||
        memcmp(reinterpret_cast<const void*>(imodSite), expected, 7) != 0) {
        Line("SafeIntDiv: IDIV/IMOD bytes do not match TESV.exe 1.9.32.0: off");
        return false;
    }
    g_idivBack = idivSite + 7;
    g_imodBack = imodSite + 7;
    const bool enable = Ini("SafeIntDiv", 1) != 0;
    g_safeDivFlag = enable ? 1 : 0;
    g_safeIntDivOn = enable;
    if (!WriteRel32(idivSite, 0xE9, reinterpret_cast<uintptr_t>(&IdivStub), 7) ||
        !WriteRel32(imodSite, 0xE9, reinterpret_cast<uintptr_t>(&ImodStub), 7)) {
        g_safeDivFlag = 0;
        g_safeIntDivOn = false;
        Line("SafeIntDiv: VirtualProtect failed: off");
        return false;
    }
    g_safeIntDivInstalled = true;
    Line("SafeIntDiv: IDIV & IMOD hooked (active=%d)", g_safeIntDivOn ? 1 : 0);
    return true;
}

bool PatchGcBugFix() {
    static const uint8_t arrCallExp[5] = {0xE8, 0x46, 0xDF, 0x00, 0x00};
    static const uint8_t arrLoopExp[5] = {0x3B, 0x7D, 0x00, 0x74, 0x32};
    static const uint8_t objCallExp[5] = {0xE8, 0x2A, 0xDB, 0x00, 0x00};
    static const uint8_t objLoopExp[5] = {0x3B, 0x7D, 0x00, 0x74, 0x47};

    const uintptr_t arrCallSite = g_exe + kRvaGcArrCall;
    const uintptr_t arrLoopSite = g_exe + kRvaGcArrLoop;
    const uintptr_t objCallSite = g_exe + kRvaGcObjCall;
    const uintptr_t objLoopSite = g_exe + kRvaGcObjLoop;

    if (memcmp(reinterpret_cast<const void*>(arrCallSite), arrCallExp, 5) != 0 ||
        memcmp(reinterpret_cast<const void*>(arrLoopSite), arrLoopExp, 5) != 0 ||
        memcmp(reinterpret_cast<const void*>(objCallSite), objCallExp, 5) != 0 ||
        memcmp(reinterpret_cast<const void*>(objLoopSite), objLoopExp, 5) != 0) {
        Line("GCBugFix: round-robin cleanup bytes do not match TESV.exe 1.9.32.0 (another mod?): off");
        return false;
    }

    g_origGcArr = reinterpret_cast<RoundRobinFn>(g_exe + kRvaGcArrFn);
    g_origGcObj = reinterpret_cast<RoundRobinFn>(g_exe + kRvaGcObjFn);
    g_gcArrCont = g_exe + kRvaGcArrCont;
    g_gcArrExit = g_exe + kRvaGcArrExit;
    g_gcObjCont = g_exe + kRvaGcObjCont;
    g_gcObjExit = g_exe + kRvaGcObjExit;

    const bool enable = Ini("GCBugFix", 1) != 0;
    g_gcFixFlag = enable ? 1 : 0;
    g_gcFixOn = enable;

    const bool ok1 = WriteRel32(arrCallSite, 0xE8, reinterpret_cast<uintptr_t>(&WrappedGcArr), 5);
    const bool ok2 = WriteRel32(arrLoopSite, 0xE9, reinterpret_cast<uintptr_t>(&GcArrLoopStub), 5);
    const bool ok3 = WriteRel32(objCallSite, 0xE8, reinterpret_cast<uintptr_t>(&WrappedGcObj), 5);
    const bool ok4 = WriteRel32(objLoopSite, 0xE9, reinterpret_cast<uintptr_t>(&GcObjLoopStub), 5);
    if (!ok1 || !ok2 || !ok3 || !ok4) {
        g_gcFixFlag = 0;
        g_gcFixOn = false;
        Line("GCBugFix: VirtualProtect failed: off");
        return false;
    }
    g_gcFixInstalled = true;
    Line("GCBugFix: array & object round-robin sweeps hooked (active=%d)", g_gcFixOn ? 1 : 0);
    return true;
}
// --- IsHostileToActor null-target guard (adapted from IsHostileToActor Crash Fix) ---------------------------------
// Papyrus native thunk at TESV.exe+0x004DB010 (VA 0x008DB010):
//   8B 44 24 10  mov eax, [esp+0x10]   ; target (Actor*)
//   8B 4C 24 0C  mov ecx, [esp+0x0C]   ; self   (Actor*)
//   50           push eax
//   E8 42 93 DF FF  call 0x006D4360    ; Actor::IsHostileToActor(self, target)
//   C3           ret
constexpr uint32_t kRvaIsHostileThunk = 0x004DB010;
constexpr uint32_t kRvaIsHostileImpl  = 0x002D4360;

using IsHostileImplFn = bool(__thiscall*)(void* self, void* target);
IsHostileImplFn g_origIsHostile = nullptr;
volatile uint8_t g_hostileNullFlag = 0;

bool __cdecl IsHostileToActor_Safe(void* /*registry*/, uint32_t /*stackId*/, void* self, void* target) {
    if (g_hostileNullFlag && (!self || !target)) {
        InterlockedIncrement(&g_hostileNullPrevented);
        return false;
    }
    return g_origIsHostile(self, target);
}

bool PatchIsHostileToActor() {
    static const uint8_t expected[14] = {
        0x8B, 0x44, 0x24, 0x10,
        0x8B, 0x4C, 0x24, 0x0C,
        0x50,
        0xE8, 0x42, 0x93, 0xDF, 0xFF
    };
    const uintptr_t site = g_exe + kRvaIsHostileThunk;
    if (memcmp(reinterpret_cast<const void*>(site), expected, sizeof(expected)) != 0) {
        Line("HostileNullFix: Actor.IsHostileToActor thunk bytes do not match TESV.exe 1.9.32.0: off");
        return false;
    }
    g_origIsHostile = reinterpret_cast<IsHostileImplFn>(g_exe + kRvaIsHostileImpl);
    const bool enable = Ini("HostileNullFix", 1) != 0;
    g_hostileNullFlag = enable ? 1 : 0;
    g_hostileNullFixOn = enable;

    if (!WriteRel32(site, 0xE9, reinterpret_cast<uintptr_t>(&IsHostileToActor_Safe), 8)) {
        g_hostileNullFlag = 0;
        g_hostileNullFixOn = false;
        Line("HostileNullFix: VirtualProtect failed: off");
        return false;
    }
    g_hostileNullFixInstalled = true;
    Line("HostileNullFix: Actor.IsHostileToActor null guard hooked (active=%d)", g_hostileNullFixOn ? 1 : 0);
    return true;
}

}  // namespace

void SetHostileNullFix(bool on) {
    if (!g_hostileNullFixInstalled) return;
    g_hostileNullFlag = on ? 1 : 0;
    g_hostileNullFixOn = on;
}

void SetArrayCreateCap(bool on) {
    if (!g_arrayCapAvailable) return;
    const uint32_t val = on ? kMaxArrayCap : kDefaultArrayCap;
    if (Write(g_exe + kRvaArrayCmpImm, &val, 4) && Write(g_exe + kRvaArrayPushImm, &val, 4))
        g_arrayCapOn = on;
}

void SetGcBugFix(bool on) {
    if (!g_gcFixInstalled) return;
    g_gcFixFlag = on ? 1 : 0;
    g_gcFixOn = on;
}

void SetSafeIntDiv(bool on) {
    if (!g_safeIntDivInstalled) return;
    g_safeDivFlag = on ? 1 : 0;
    g_safeIntDivOn = on;
}

void InstallPhase1Fixes() {
    PatchGcBugFix();
    PatchArrayCreate();
    PatchSafeIntDiv();
    PatchIsHostileToActor();
}

}  // namespace ws
