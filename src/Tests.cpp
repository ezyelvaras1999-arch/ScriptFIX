// FastMode argument tests (TestOk) for 32-bit SLE (1.9.32.0).
// Any unverified address or missing check returns false (fails safe: queues the native call as in vanilla).
#include "Common.h"

namespace ws {
namespace {
uintptr_t Field(uintptr_t object, uint32_t at) { return object ? Read<uintptr_t>(object + at) : 0; }
// TESForm on 32-bit x86 LE 1.9.32.0: formType is 1 byte at +0x12 (verified in Cell.GetActorOwner 0x00900FF0).
uint8_t FormType(uintptr_t form) { return form ? Read<uint8_t>(form + 0x12) : 0; }
bool IsOtherType(uintptr_t form, uint8_t type) { return form && FormType(form) != type; }
bool IsReference(uintptr_t form) { return FormType(form) == 0x3D || FormType(form) == 0x3E; }
bool Has3D(uintptr_t ref) { return ref && ThisCall<uintptr_t>(Virtual(ref, 0x1C0), ref) != 0; }
bool IsReferenceWith3D(uintptr_t ref) { return IsReference(ref) && Has3D(ref); }

int AvArg(uintptr_t args, uintptr_t self) {
    if (!HasAddr(aAvByName)) return -1;
    const char* name = Read<uintptr_t>(args) == 2 ? Read<const char*>(args + 4) : nullptr;
    if (!name || FormType(self) != 0x3E) return -1;
    const int av = Call<int>(Addr(aAvByName), name);
    return av < 0 || av >= 0xA4 || av == 0x1F || av == 0x27 ? -1 : av;
}

uint32_t AvFlags(int av) {
    if (!HasAddr(aAvInfo)) return 0xFFFFFFFFu;
    return Read<uint32_t>(Read<uintptr_t>(Read<uintptr_t>(Addr(aAvInfo)) + 4 + av * 4) + 0x38);
}

bool AvCacheClean(uintptr_t self, int av, uint8_t test) {
    if (!g_off.process || !HasAddr(aAvIndexCur) || !HasAddr(aAvIndexMax)) return false;
    const uintptr_t caches = Field(Read<uintptr_t>(self + g_off.process), 0x30);
    if (!caches) return true;
    const uint32_t flags = AvFlags(av);
    const auto stale = [&](int bit, At index, uintptr_t at) {
        if (!(flags >> bit & 1)) return false;
        const int32_t i = Read<int32_t>(Addr(index) + av * 4);
        const uintptr_t entries = Read<uintptr_t>(caches + at);
        return i < 0 || !entries || Read<uint8_t>(entries + static_cast<uintptr_t>(i) * 8) != 0;
    };
    return !(test != tAvMax && stale(18, aAvIndexCur, 0x30)) && !(test != tAvCur && stale(19, aAvIndexMax, 0x3C));
}

bool HasForeignSink(uintptr_t source) {
    if (!source || !HasAddr(aSpinLock)) return true;
    Lock(source + 0x28);
    bool foreign = false;
    for (uintptr_t list = 0; list <= 0x0C && !foreign; list += 0x0C) {
        const uintptr_t data = Read<uintptr_t>(source + list);
        for (uint32_t i = 0, count = data ? Read<uint32_t>(source + list + 0x08) : 0; i < count && !foreign; ++i) {
            const uintptr_t sink = Read<uintptr_t>(data + i * 4);
            const uintptr_t vtable = sink ? Read<uintptr_t>(sink) : 0;
            foreign = vtable < g_exe || vtable >= g_imageEnd;
        }
    }
    Unlock(source + 0x28);
    return foreign;
}

// In LE 1.9.32.0, BSTEventSource instances are static globals (no 0-arg GetEventSource() getter).
bool ForeignSinkAt(At source) { return !HasAddr(source) || HasForeignSink(Addr(source)); }
bool ForeignHolderSink(uint32_t offset) { return !HasAddr(aEventHolder) || HasForeignSink(Call<uintptr_t>(Addr(aEventHolder)) + offset); }

bool CellZoneSet(uintptr_t cell) {
    if (!g_off.cellLoaded) return false;
    const uintptr_t loaded = Read<uintptr_t>(cell + g_off.cellLoaded);
    return !loaded || Read<uintptr_t>(loaded + 0xB0) != 0;
}
}  // namespace

// 32-bit BSScript::Variable: 8 bytes (type at +0, value at +4)
uintptr_t VarObject(uintptr_t var) {
    const uintptr_t type = Read<uintptr_t>(var);
    return type >= 16 && !(type & 1) ? Read<uintptr_t>(var + 4) : 0;
}

// 32-bit BSScript::Object: handle (uint64_t) at +0x10
uintptr_t ObjectForm(uintptr_t object) {
    if (!object || !HasAddr(aLookupForm)) return 0;
    const uint64_t handle = Read<uint64_t>(object + 0x10);
    return (handle >> 48) ? 0 : Call<uintptr_t>(Addr(aLookupForm), static_cast<uint32_t>(handle));
}

bool TestOk(uint8_t test, uintptr_t ebp) {
    if (!ebp) return false;
    const auto usesTaskQueue = [] { return HasAddr(aUseTaskQueue) && Call<bool>(Addr(aUseTaskQueue)); };
    if (test == tQueue) return usesTaskQueue();

    const uintptr_t args = Read<uintptr_t>(ebp - 0x30), player = g_player;
    const uint32_t argCount = args ? Read<uint32_t>(ebp - 0x28) : 0;
    const uintptr_t self = ObjectForm(Read<uintptr_t>(ebp - 0x60));
    const uintptr_t arg0Type = argCount ? Read<uintptr_t>(args) : 1;
    const bool arg0None = arg0Type == 0 || (arg0Type >= 16 && !(arg0Type & 1) && !Read<uintptr_t>(args + 4));
    const auto arg0 = [&] { return argCount ? ObjectForm(VarObject(args)) : 0; };
    const auto avArg = [&](uint32_t count) { return argCount == count ? AvArg(args, self) : -1; };
    const auto hasPerkEntry = [](uintptr_t who, uint8_t entry) {
        return HasAddr(aPerkEntry) && Call<bool>(Addr(aPerkEntry), who, entry);
    };
    const bool actor = FormType(self) == 0x3E;
    const bool nonPlayer = actor && Read<uint32_t>(self + 0x08) != 0x14;

    switch (test) {
    case tQueueSelf: return IsReference(self) && usesTaskQueue();
    case tSelf: return IsReference(self);
    case tArg0: return IsReference(arg0());
    case tArg0OrNone: return arg0None || IsReference(arg0());
    case tNotPlayer: return nonPlayer;
    case tCombat: return nonPlayer && g_off.combat && Read<uintptr_t>(self + g_off.combat);
    case t3D: return actor && Has3D(self);
    case tSelf3D: return IsReferenceWith3D(self);
    case tArg03D: return IsReferenceWith3D(arg0());
    case tTrue0: return arg0Type == 5 && Read<uint32_t>(args + 4) != 0;
    case tFalse0: return arg0Type == 5 && Read<uint32_t>(args + 4) == 0;
    case tWaitPos: return arg0Type == 4 && Read<float>(args + 4) > 0.0f;
    case tNpc0: return FormType(arg0()) == 0x2B;
    case tFaction0: return FormType(arg0()) == 0x0B;
    case tFactionSelf: return FormType(self) == 0x0B;
    case tDistance: return argCount == 1 && IsReference(self) && IsReference(arg0());
    case tDependent: return IsReference(self) && FormType(arg0()) == 0x3D;
    case tNotProj0: return IsOtherType(arg0(), 0x33);
    case tAvSet: {
        const int av = avArg(2);
        if (av < 0 || !HasAddr(aAvInfo)) return false;
        const uintptr_t info = Read<uintptr_t>(Read<uintptr_t>(Addr(aAvInfo)) + 4 + av * 4);
        return info && !(Read<uint32_t>(info + 0x38) >> 18 & 3) && !Read<uintptr_t>(info + 0x40);
    }
    case tAvCur:
    case tAvMax:
    case tAvPct: {
        const int av = avArg(1);
        return av >= 0 && AvCacheClean(self, av, test);
    }
    case tAvBase: return avArg(1) >= 0;
    case tAvHealth: return actor && AvCacheClean(self, 0x18, tAvCur);
    case tAlpha:
        return nonPlayer && HasAddr(aRefraction) && !ThisCall<uintptr_t>(Addr(aRefraction), self + 0x44) &&
               AvCacheClean(self, 0x36, tAvCur);
    case tOutfit: return FormType(self) == 0x2B && (Read<uint32_t>(self + 0x08) >> 24) != 0xFF;
    case tSky: return HasAddr(aSky) && Field(Read<uintptr_t>(Addr(aSky)), 0x24) != 0;
    case tFavor: return player && AvCacheClean(player, 0x11, tAvCur);
    case tBribe:
        return actor && player && !hasPerkEntry(player, 0x2E) && AvCacheClean(self, 3, tAvCur) &&
               AvCacheClean(self, 0x11, tAvCur) && AvCacheClean(player, 0x11, tAvCur);
    case tRunning: return nonPlayer && g_off.weight && !(Read<float>(self + g_off.weight) < 0.0f);
    case tLockBroken: return player && !hasPerkEntry(player, 0x10);
    case tUnlockWord: return arg0() && !ForeignSinkAt(aWordUnlockA) && !ForeignSinkAt(aWordUnlockB);
    case tQuestSinks: return !ForeignSinkAt(aObjectiveEvents) && !ForeignSinkAt(aQuestEvents);
    case tAshPile: return actor && argCount == 1 && (arg0None || IsOtherType(arg0(), 0x35));
    case tTrapHit: return self && HasAddr(aEmptyDoTrap) && Virtual(self, 0x160) == Addr(aEmptyDoTrap);
    default: return false;  // Remaining complex struct-offset tests queue safely until 1.9.32.0 offsets are verified
    }
}

}  // namespace ws
