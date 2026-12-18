// Game version table and runtime RVA/offset loader for Skyrim Legendary Edition (1.9.32.0).
// Every verified RVA/byte sequence below was extracted directly from TESV.exe 1.9.32.0.
#include "Common.h"
#include <cstdio>
#include <cstdlib>

namespace ws {
namespace {
constexpr const char* kAtNames[kAts] = {
    "aSpinLock", "aRollFloor", "aMsgSlice", "aOverstress", "aLogEnabled", "aErrFormat", "aReadLock", "aReadUnlock",
    "aScriptCallable", "aAnimRegistry", "aProcLists", "aHighLock", "aNativeCall", "aLookupForm", "aAvByName",
    "aAvInfo", "aAvIndexCur", "aAvIndexMax", "aUseTaskQueue", "aEventHolder", "aPerkEntry", "aAvDerived",
    "aRefraction", "aSky", "aSoulsTrapped", "aInventoryEvents", "aCamera", "aDataHandler", "aWordLearned",
    "aShoutHasWord", "aWordUnlockA", "aWordUnlockB", "aEmptyDoTrap", "aObjectiveEvents", "aQuestEvents",
    "aTaskInline", "aCheckCall", "aMarkCall", "aVmVtable", "aJobSlot", "aVmUpdate", "aVmJob", "aPush", "aPushFn"
};

// Verified RVAs relative to TESV.exe (0x00400000) for Skyrim LE 1.9.32.0:
constexpr uint32_t kAtSLE[kAts] = {
    0x00001710, //  0 aSpinLock (BSSpinLock::Lock)
    0,          //  1 aRollFloor (optional, defaults to 0.1f)
    0x00851FF0, //  2 aMsgSlice (SkyrimVM latent message slice)
    0x004D539B, //  3 aOverstress (StatsEvent overload stack dump check)
    0x00EB6628, //  4 aLogEnabled (bEnableLogging:Papyrus)
    0x008395D0, //  5 aErrFormat (VM error formatter)
    0,          //  6 aReadLock
    0,          //  7 aReadUnlock
    0x0086AEB0, //  8 aScriptCallable (ScriptFunction::CanBeCalledFromTasklets, B0 01 C3)
    0,          //  9 aAnimRegistry
    0x00EE32E8, // 10 aProcLists (ProcessLists singleton, Game.FindClosestActor)
    0,          // 11 aHighLock
    0x00846CB0, // 12 aNativeCall (NativeFunctionBase::Call, slot 15 of vtable 0x010EE3A4)
    0x00051A30, // 13 aLookupForm (TESForm::LookupForm, Game.GetForm)
    0x001AD5F0, // 14 aAvByName (ActorValueList::LookupActorValueByName)
    0x00EE2BDC, // 15 aAvInfo (ActorValueList singleton, verified in aAvByName 0x005AD608)
    0x01739530, // 16 aAvIndexCur (int32_t[0xA4], VA 0x01B39530, verified in 0x00730080)
    0x017392A0, // 17 aAvIndexMax (int32_t[0xA4], VA 0x01B392A0, verified in 0x00730100)
    0,          // 18 aUseTaskQueue
    0x00038740, // 19 aEventHolder (ScriptEventSourceHolder::GetInstance, 0x012E4C30)
    0,          // 20 aPerkEntry
    0,          // 21 aAvDerived
    0x0000DB20, // 22 aRefraction (ExtraDataList::GetRefractionProperty, VA 0x0040DB20, push 0x5E)
    0x0171160C, // 23 aSky (Sky singleton, Sky::GetSingleton)
    0x01739028, // 24 aSoulsTrapped (BSTEventSource global, VA 0x01B39028, SoulsTrapped::SendEvent 0x006EBF60)
    0x00EE5FB0, // 25 aInventoryEvents (BSTEventSource global, VA 0x012E5FB0, verified in 0x0047E700)
    0x00EE7288, // 26 aCamera (PlayerCamera singleton, Game.ForceFirstPerson)
    0x00EE2CB8, // 27 aDataHandler (TESDataHandler singleton, Game.GetFormFromFile)
    0x01739D2C, // 28 aWordLearned (BSTEventSource global, VA 0x01B39D2C; 0x00742980 is SendEvent)
    0,          // 29 aShoutHasWord
    0x01739D60, // 30 aWordUnlockA (BSTEventSource global, VA 0x01B39D60; 0x00742A50 is SendEvent)
    0x01739D94, // 31 aWordUnlockB (BSTEventSource global, VA 0x01B39D94; 0x00742B20 is SendEvent)
    0x00188F30, // 32 aEmptyDoTrap (TESObjectREFR::DoTrap stub, C2 04 00, vtable 0x01089424 +0x160)
    0x01710FE0, // 33 aObjectiveEvents (BSTEventSource global, VA 0x01B10FE0, ObjectiveState::SendEvent 0x00552190)
    0x017113A0, // 34 aQuestEvents (BSTEventSource global, VA 0x01B113A0, QuestStatus::SendEvent 0x0056E8A0)
    0,          // 35 aTaskInline
    0x00850D13, // 36 aCheckCall (8B 42 4C FF D0 — IFunction::CanBeCalledFromTasklets)
    0x0084A2C8, // 37 aMarkCall  (8B 52 50 50 FF D2 — IFunction::SetCallableFromTasklets)
    0x00D4C1B0, // 38 aVmVtable (SkyrimVM vtable)
    0,          // 39 aJobSlot (replaced by RolloverUpdate section hooks)
    0x00852840, // 40 aVmUpdate (SkyrimVM::Update)
    0,          // 41 aVmJob (replaced by RolloverUpdate section hooks)
    0x00CCDF84, // 42 aPush (BSTCommonScrapHeapMessageQueue<BSPackedTask>::Push slot 1)
    0x004C71A0  // 43 aPushFn (Push implementation)
};
static_assert(kAts == 44, "kAtSLE index count mismatch");

// Verified 36-byte overload check at TESV.exe+0x004D539B (VA 0x008D539B)
constexpr uint8_t kDumpsSLE[36] = {
    0x05, 0x88, 0x13, 0x00, 0x00, 0x3B, 0xC3, 0x73, 0x1B, 0x8B, 0x8E, 0xEC, 0x44, 0x00, 0x00, 0x81,
    0xC1, 0x60, 0xEA, 0x00, 0x00, 0x3B, 0xCB, 0x73, 0x0B, 0xC6, 0x44, 0x24, 0x14, 0x01, 0x89, 0x9E,
    0xEC, 0x44, 0x00, 0x00
};

constexpr Offsets kOffSLE = {
    0,       // teleport
    0x88,    // process (Actor::currentProcess, verified in IsHostileToActor)
    0,       // lifeState (ActorState flags at +0x68, needs bitmask check in Tests.cpp)
    0xD8,    // combat (Actor::combatController, verified in Character::IsInCombat)
    0,       // weight
    0,       // extraLock
    0,       // cellLoaded
    0x4154,  // vmMsgCount
    0x4A04,  // vmFreezeLock
    0x4A14,  // vmState
    0x0054,  // vmFreezeObj
    0x0044   // vmLogger
};

constexpr Version kVersions[] = {
    {0x09200000u, "1.9.32.0 (LE)", kAtSLE, kDumpsSLE, sizeof kDumpsSLE, kOffSLE, {}},
    {Runtime(1, 9, 32), "1.9.32.0 (LE)", kAtSLE, kDumpsSLE, sizeof kDumpsSLE, kOffSLE, {}},
};

uint32_t ReadHexIni(const char* ini, const char* section, const char* key) {
    char buf[64] = {};
    GetPrivateProfileStringA(section, key, "", buf, sizeof buf, ini);
    if (!buf[0]) return 0;
    char* end = nullptr;
    const unsigned long val = strtoul(buf, &end, 16);
    return (end != buf) ? static_cast<uint32_t>(val) : 0;
}
}  // namespace

const char* AtName(At a) {
    return a < kAts ? kAtNames[a] : "?";
}

const Version* FindVersion(uint32_t runtime) {
    for (const Version& v : kVersions)
        if (v.runtime == runtime || v.runtime == (runtime & ~0xFu)) return &v;
    return nullptr;
}

void InitAddresses() {
    if (!g_ver) return;
    memcpy(g_at, g_ver->at, sizeof g_at);
    g_off = g_ver->off;

    char ini[MAX_PATH];
    snprintf(ini, sizeof ini, "%sScriptLatencyFixLE_Addresses.ini", g_dir);

    int loadedFromIni = 0;
    for (int i = 0; i < kAts; ++i) {
        const uint32_t val = ReadHexIni(ini, "Addresses", kAtNames[i]);
        if (val != 0) {
            if (val != g_at[i]) ++loadedFromIni;
            g_at[i] = val;
        }
    }

    auto loadOff = [&](const char* key, uint16_t& field) {
        const uint32_t val = ReadHexIni(ini, "Offsets", key);
        if (val != 0) field = static_cast<uint16_t>(val);
    };
    loadOff("teleport", g_off.teleport);
    loadOff("process", g_off.process);
    loadOff("lifeState", g_off.lifeState);
    loadOff("combat", g_off.combat);
    loadOff("weight", g_off.weight);
    loadOff("extraLock", g_off.extraLock);
    loadOff("cellLoaded", g_off.cellLoaded);
    loadOff("vmMsgCount", g_off.vmMsgCount);
    loadOff("vmFreezeLock", g_off.vmFreezeLock);
    loadOff("vmState", g_off.vmState);
    loadOff("vmFreezeObj", g_off.vmFreezeObj);
    loadOff("vmLogger", g_off.vmLogger);

    RunSigScan();
    if (loadedFromIni) Line("Addresses: loaded %d override(s) from ScriptLatencyFixLE_Addresses.ini", loadedFromIni);
}

}  // namespace ws
