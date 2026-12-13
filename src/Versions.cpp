// Game version table and runtime RVA/offset loader for Skyrim Legendary Edition (1.9.32.0).
// Every address is checked against expected machine code bytes before patching; 0 = unset (safely skipped).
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

// Base RVAs relative to TESV.exe (0x00400000). Unverified entries stay 0 until supplied via
// ScriptLatencyFixLE_Addresses.ini or resolved at runtime by SigScan.cpp.
constexpr uint32_t kAtSLE[kAts] = {};

constexpr Offsets kOffSLE = {
    0,  // teleport
    0,  // process
    0,  // lifeState
    0,  // combat
    0,  // weight
    0,  // extraLock
    0,  // cellLoaded
    0,  // vmMsgCount
    0,  // vmFreezeLock
    0,  // vmState
    0,  // vmFreezeObj
    0   // vmLogger
};

// SKSE 1.7.3 reports TESV.exe 1.9.32.0 runtimeVersion as 0x09200000 (seen in skse.log).
// Keep 0x01090200 as an alias just in case a custom loader uses the newer packing format.
constexpr Version kVersions[] = {
    {0x09200000u, "1.9.32.0 (LE)", kAtSLE, nullptr, 0, kOffSLE, {}},
    {Runtime(1, 9, 32), "1.9.32.0 (LE)", kAtSLE, nullptr, 0, kOffSLE, {}},
};

uint32_t ReadHexIni(const char* ini, const char* section, const char* key, uint32_t def) {
    char buf[64] = {};
    GetPrivateProfileStringA(section, key, "", buf, sizeof buf, ini);
    if (!buf[0]) return def;
    char* end = nullptr;
    const unsigned long val = strtoul(buf, &end, 16);
    return (end != buf) ? static_cast<uint32_t>(val) : def;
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
        const uint32_t val = ReadHexIni(ini, "Addresses", kAtNames[i], g_at[i]);
        if (val != g_at[i] && val != 0) ++loadedFromIni;
        g_at[i] = val;
    }

    auto loadOff = [&](const char* key, uint16_t& field) {
        const uint32_t val = ReadHexIni(ini, "Offsets", key, field);
        if (val) field = static_cast<uint16_t>(val);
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
