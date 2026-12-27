// NoWaitLE.cpp — Verified NoWait promotion for 33 safe read-only Papyrus getters (Skyrim LE 1.9.32.0).
// Uses verified SkyrimVM/VMClassRegistry::SetFunctionFlags at vtable slot 25 (offset 0x64).
// Disassembled in TESV.exe 1.9.32.0 (0x00C47120): forwards directly to SetFunctionFlagsEx(cls, 0, fn, flags).
#include "Common.h"
#include <cctype>
#include <cstdio>
#include <cstring>

namespace ws {

bool g_noWaitOn = true;
uint32_t g_noWaitPromoted = 0;
uint32_t g_noWaitSkipped = 0;

namespace {

constexpr uint32_t kSetFunctionFlagsOffset = 0x64;  // vtable slot 25
constexpr uint32_t kFunctionFlag_NoWait = 0x01;

struct NoWaitEntry {
    const char* cls;
    const char* fn;
};

// 33 safe, read-only Papyrus getters (adapted from PapyrusNativeSpeedupsLE allowlist).
// Note: SKSE 1.7.3 already flags its own Math bitwise/Log and StringUtil helpers as NoWait.
constexpr NoWaitEntry kAllowlist[] = {
    // Form (7)
    {"Form", "GetFormID"},
    {"Form", "GetType"},
    {"Form", "GetName"},
    {"Form", "GetGoldValue"},
    {"Form", "GetWeight"},
    {"Form", "HasKeyword"},
    {"Form", "HasKeywordString"},

    // FormList (4)
    {"FormList", "Find"},
    {"FormList", "HasForm"},
    {"FormList", "GetSize"},
    {"FormList", "GetAt"},

    // Actor (7)
    {"Actor", "GetActorValue"},
    {"Actor", "GetBaseActorValue"},
    {"Actor", "GetActorValuePercentage"},
    {"Actor", "IsDead"},
    {"Actor", "IsInCombat"},
    {"Actor", "IsSneaking"},
    {"Actor", "IsWeaponDrawn"},

    // ObjectReference (5)
    {"ObjectReference", "GetBaseObject"},
    {"ObjectReference", "GetParentCell"},
    {"ObjectReference", "GetWorldSpace"},
    {"ObjectReference", "IsDisabled"},
    {"ObjectReference", "Is3DLoaded"},

    // Math (10)
    {"Math", "abs"},
    {"Math", "sin"},
    {"Math", "cos"},
    {"Math", "tan"},
    {"Math", "asin"},
    {"Math", "acos"},
    {"Math", "atan"},
    {"Math", "sqrt"},
    {"Math", "floor"},
    {"Math", "ceiling"},
};

char g_blocklist[1024] = {};

bool TrimEqNoCase(const char* start, size_t len, const char* target) {
    while (len > 0 && std::isspace(static_cast<unsigned char>(*start))) { ++start; --len; }
    while (len > 0 && std::isspace(static_cast<unsigned char>(start[len - 1]))) { --len; }
    if (len == 0) return false;
    return _strnicmp(start, target, len) == 0 && target[len] == '\0';
}

bool IsBlocked(const char* cls, const char* fn) {
    if (!g_blocklist[0]) return false;
    char full[128] = {};
    snprintf(full, sizeof full, "%s.%s", cls, fn);

    const char* p = g_blocklist;
    while (*p) {
        const char* comma = std::strchr(p, ',');
        const size_t len = comma ? static_cast<size_t>(comma - p) : std::strlen(p);
        if (TrimEqNoCase(p, len, cls) || TrimEqNoCase(p, len, full)) return true;
        if (!comma) break;
        p = comma + 1;
    }
    return false;
}

bool SetNoWaitSafe(uintptr_t vm, uintptr_t setFlagsFn, const char* cls, const char* fn) {
    __try {
        ThisCall<void>(setFlagsFn, vm, cls, fn, kFunctionFlag_NoWait);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace

void InstallNoWait() {
    g_noWaitOn = Ini("NoWaitPromotion", 1) != 0;
    g_noWaitPromoted = 0;
    g_noWaitSkipped = 0;

    if (!g_noWaitOn) {
        Line("[NoWait] Disabled via INI (vanilla method flags unchanged)");
        return;
    }
    if (!g_vm) {
        Line("[NoWait] Skipped: VMClassRegistry pointer unavailable");
        return;
    }

    char ini[MAX_PATH] = {};
    snprintf(ini, sizeof ini, "%sScriptLatencyFixLE.ini", g_dir);
    GetPrivateProfileStringA("NoWait", "sBlocklist", "", g_blocklist, sizeof g_blocklist, ini);

    uintptr_t setFlagsFn = 0;
    __try {
        setFlagsFn = Virtual(g_vm, kSetFunctionFlagsOffset);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        setFlagsFn = 0;
    }
    if (setFlagsFn < g_exe || setFlagsFn >= g_imageEnd) {
        Line("[NoWait] Skipped: SetFunctionFlags vtable slot invalid (%08X)", static_cast<uint32_t>(setFlagsFn));
        return;
    }

    uint32_t promoted = 0;
    uint32_t skipped = 0;
    for (const auto& entry : kAllowlist) {
        if (IsBlocked(entry.cls, entry.fn)) {
            ++skipped;
            continue;
        }
        if (SetNoWaitSafe(g_vm, setFlagsFn, entry.cls, entry.fn)) ++promoted;
        else ++skipped;
    }

    g_noWaitPromoted = promoted;
    g_noWaitSkipped = skipped;
    Line("[NoWait] Promoted %u read-only Papyrus getters (skipped=%u)", promoted, skipped);
}

}  // namespace ws
