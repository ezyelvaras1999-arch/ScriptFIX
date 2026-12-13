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
    0x00001710, // aSpinLock (BSSpinLock::Lock)
    0,          // aRollFloor (optional, defaults to 0.1f)
    0x00851FF0, // aMsgSlice (SkyrimVM latent message slice)
    0x004D539B, // aOverstress (StatsEvent overload stack dump check)
    0x00EB6628, // aLogEnabled (bEnableLogging:Papyrus)
    0x008395D0, // aErrFormat (VM error formatter)
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0x00D4C1B0, // aVmVtable (SkyrimVM vtable)
    0,          // aJobSlot
    0x00852840, // aVmUpdate (SkyrimVM::Update)
    0, 0, 0     // aVmJob, aPush, aPushFn
};

// Verified 36-byte overload check at TESV.exe+0x004D539B (VA 0x008D539B)
constexpr uint8_t kDumpsSLE[36] = {
    0x05, 0x88, 0x13, 0x00, 0x00, 0x3B, 0xC3, 0x73, 0x1B, 0x8B, 0x8E, 0xEC, 0x44, 0x00, 0x00, 0x81,
    0xC1, 0x60, 0xEA, 0x00, 0x00, 0x3B, 0xCB, 0x73, 0x0B, 0xC6, 0x44, 0x24, 0x14, 0x01, 0x89, 0x9E,
    0xEC, 0x44, 0x00, 0x00
};

constexpr Offsets kOffSLE = {
    0,       // teleport
    0,       // process
    0,       // lifeState
    0,       // combat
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
