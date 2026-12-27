#pragma once
#ifndef KHAOS_API_VERSION
#include "KhaosAPI.h"
#endif

// KHA-OS headers: Deno46 and Mhacks79, co-authors of KHA-OS.
// Skyrim LE, MSVC x86, /Gd. All data belongs to the plugin for its lifetime.
namespace KhaosUI {
    enum Kind : unsigned { Check, Slider, Choice, Action };
    struct Setting {
        unsigned id; // Stable and unique within a tab.
        const char* label;
        Kind kind;
        float minimum = 0, maximum = 1;
        const char* const* choices = nullptr;
        unsigned count = 0;
    };
    struct Group {
        const char* title;
        const Setting* settings;
        unsigned count;
        unsigned column; // 0 left, 1 right
    };
    struct Tab {
        const char* title;
        const Group* groups;
        unsigned count;
    };
    struct Page {
        unsigned version, size;
        const char* subtitle;
        const char* release;
        const Tab* tabs;
        unsigned count;
        // Check = 0/1, Choice = zero-based index, Slider = finite in range.
        // Action calls write(id,1) only. Never do I/O in read.
        float (__cdecl *read)(unsigned id);
        void (__cdecl *write)(unsigned id, float value);
    };
    using Query = const Page* (__cdecl *)(unsigned version);
    template<class T, unsigned N> constexpr unsigned Count(const T (&)[N]) { return N; }
    static_assert(sizeof(void*) == 4 && sizeof(Page)==32 && sizeof(Setting)==28 &&
                  sizeof(Tab)==12 && sizeof(Group)==16, "KHA-OS LE requires Win32");
}

// Use once. Existing KHAOS_Query stays in the plugin.
#define KHAOS_REGISTER_SETTINGS(page) \
    KHAOS_ABI const KhaosUI::Page* __cdecl KHAOS_QuerySettingsV1(unsigned version) { \
        return version == 1 ? &(page) : nullptr; \
    }
