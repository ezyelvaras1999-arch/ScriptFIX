// FastLoadLE.cpp — Faster Loadscreens backport (GameSettingTweaks) for Skyrim LE (1.9.32.0).
// Trims artificial load/door/fast-travel fade delays and expands background load budgets.
// All 10 TESV.exe 1.9.32.0 .data Setting RVAs are verified and name-checked before writing.
#include "Common.h"
#include <cstring>

namespace ws {

bool g_fastLoadOn = true;
uint32_t g_fastLoadApplied = 0;

namespace {

struct TesvSetting {
    void* vtbl;
    union {
        int32_t i;
        float f;
    } data;
    const char* name;
};

struct LoadTweak {
    uintptr_t rva;
    const char* name;
    bool isFloat;
    float fastF;
    int32_t fastI;
    TesvSetting* ptr;
    float baseF;
    int32_t baseI;
    bool captured;
};

// Verified TESV.exe 1.9.32.0 .data Setting RVAs (defaults confirmed in TESV.exe).
LoadTweak g_tweaks[] = {
    {0x00E3E3E4, "fMinSecondsForLoadFadeIn:Interface",                           true,  0.25f,   0,  nullptr, 0, 0, false}, // default 1.50
    {0x00EB6230, "fLoadGameFadeSecs:General",                                    true,  0.25f,   0,  nullptr, 0, 0, false}, // default 1.00
    {0x00E3E3D8, "fFadeToBlackFadeSeconds:Interface",                            true,  0.25f,   0,  nullptr, 0, 0, false}, // default 1.00
    {0x00EB5D3C, "fFastTravelFadeSecs:General",                                  true,  0.15f,   0,  nullptr, 0, 0, false}, // default 0.50
    {0x00E43238, "fAutoDoorFadeSecs:General",                                    true,  0.15f,   0,  nullptr, 0, 0, false}, // default 0.50
    {0x00E43250, "fNormalDoorFadeSecs:General",                                  true,  0.15f,   0,  nullptr, 0, 0, false}, // default 0.40
    {0x00E43244, "fNormalDoorFadeWait:General",                                  true,  0.00f,   0,  nullptr, 0, 0, false}, // default 0.01
    {0x00EC8068, "iPostProcessMillisecondsLoadingQueuedPriority:BackgroundLoad", false, 0.00f,  50,  nullptr, 0, 0, false}, // default 20
    {0x00EC805C, "iPostProcessMilliseconds:BackgroundLoad",                      false, 0.00f,   3,  nullptr, 0, 0, false}, // default 5; lowered to 3ms to smooth open-world cell transitions
    {0x00EB96E0, "fPostLoadUpdateTimeMS:Papyrus",                                true,  500.0f,  0,  nullptr, 0, 0, false}, // default 2000.0
};

TesvSetting* VerifyLoadSetting(uintptr_t rva, const char* expectedName) {
    __try {
        auto* s = reinterpret_cast<TesvSetting*>(g_exe + rva);
        if (!s || !s->name) return nullptr;
        if (std::strcmp(s->name, expectedName) != 0) return nullptr;
        return s;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

bool ApplyOne(LoadTweak& t, bool fast) {
    if (!t.ptr) return false;
    __try {
        if (!t.captured) {
            if (t.isFloat) t.baseF = t.ptr->data.f;
            else t.baseI = t.ptr->data.i;
            t.captured = true;
        }
        if (t.isFloat) t.ptr->data.f = fast ? t.fastF : t.baseF;
        else t.ptr->data.i = fast ? t.fastI : t.baseI;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace

void ApplyFastLoad(bool on) {
    g_fastLoadOn = on;
    uint32_t count = 0;
    for (auto& t : g_tweaks) {
        if (ApplyOne(t, on)) ++count;
    }
    g_fastLoadApplied = on ? count : 0;
    Line("[FastLoad] %s (%u/%u settings verified)", on ? "Applied" : "Restored vanilla",
         count, static_cast<unsigned>(sizeof(g_tweaks) / sizeof(g_tweaks[0])));
}

void InstallFastLoad() {
    g_fastLoadOn = Ini("FastLoad", 1) != 0;
    for (auto& t : g_tweaks) {
        t.ptr = VerifyLoadSetting(t.rva, t.name);
    }
    ApplyFastLoad(g_fastLoadOn);
}

}  // namespace ws
