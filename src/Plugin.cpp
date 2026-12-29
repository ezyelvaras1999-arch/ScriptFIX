#include "pch.h"
#include "Config.h"
#include "DodgeController.h"
#include "FrameTick.h"
#include "IFrameManager.h"
#include "InputHandler.h"
#include "inject/BehaviorInject.h"
#include "pose/PoseDriver32.h"

const _LookupREFRByHandle LookupREFRByHandle = (_LookupREFRByHandle)0x004A9180;

namespace {
    PluginHandle g_pluginHandle = kPluginHandle_Invalid;
    SKSEMessagingInterface* g_messaging = nullptr;
    char g_iniPath[MAX_PATH] = { 0 };

    typedef UInt32 (__thiscall *AnimGraphRecvFn)(void*, void*, void*);
    static AnimGraphRecvFn g_origPlayerAnimRecv = nullptr;

    static const char* ReadEventName(void* evn) {
        if (!evn) return nullptr;
        __try {
            const BSFixedString* s = reinterpret_cast<const BSFixedString*>(evn);
            return (s && s->data && s->data[0]) ? s->data : nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    UInt32 __fastcall HookPlayerAnimRecv(void* self, void*, void* evn, void* dispatcher) {
        const char* name = ReadEventName(evn);
        if (name && (*g_thePlayer)) {
            if (_stricmp(name, "TKDodgeStop") == 0 ||
                _stricmp(name, "DodgeStop") == 0 ||
                _stricmp(name, "DfA_DodgeStop") == 0 ||
                _stricmp(name, "TUDM_DodgeStop") == 0 ||
                _stricmp(name, "SD_DodgeStop") == 0) {
                SkyDodgeLE::DodgeController::Get().NotifyDodgeStop(*g_thePlayer);
            }
        }
        return g_origPlayerAnimRecv ? g_origPlayerAnimRecv(self, evn, dispatcher) : 0;
    }

    void InstallPlayerAnimGraphHook() {
        constexpr UInt32 kPlayerGraphRecvSlot = 0x010D2008;
        DWORD oldProt = 0;
        if (VirtualProtect(reinterpret_cast<void*>(kPlayerGraphRecvSlot), sizeof(void*), PAGE_READWRITE, &oldProt)) {
            g_origPlayerAnimRecv = *reinterpret_cast<AnimGraphRecvFn*>(kPlayerGraphRecvSlot);
            *reinterpret_cast<void**>(kPlayerGraphRecvSlot) = reinterpret_cast<void*>(&HookPlayerAnimRecv);
            VirtualProtect(reinterpret_cast<void*>(kPlayerGraphRecvSlot), sizeof(void*), oldProt, &oldProt);
            _MESSAGE("SkyDodgeLE: BSAnimationGraphEvent hook installed (orig=%08X slot=0x010D2008).",
                static_cast<unsigned>(reinterpret_cast<uintptr_t>(g_origPlayerAnimRecv)));
        }
    }

    typedef void (__thiscall *HealthDamageFn)(Actor*, Actor*, float);
    static HealthDamageFn g_origHD[3] = { nullptr, nullptr, nullptr };
    static bool g_hdInstalled = false;

    static void HandleHealthDamageHook(int slot, Actor* target, Actor* attacker, float amount) {
        if (target && amount < 0.0f && SkyDodgeLE::Config::Get().Data().iFrameMode == 0) {
            if (SkyDodgeLE::IFrameManager::Get().IsActorInIFrame(target->formID)) {
                _MESSAGE("SkyDodgeLE: iFrame blocked hit (target=%08X amount=%.2f).", target->formID, amount);
                return;
            }
        }
        if (g_origHD[slot]) {
            g_origHD[slot](target, attacker, amount);
        }
    }

    void __fastcall HookHD_Actor(Actor* self, void*, Actor* attacker, float amount)     { HandleHealthDamageHook(0, self, attacker, amount); }
    void __fastcall HookHD_Character(Actor* self, void*, Actor* attacker, float amount) { HandleHealthDamageHook(1, self, attacker, amount); }
    void __fastcall HookHD_Player(Actor* self, void*, Actor* attacker, float amount)    { HandleHealthDamageHook(2, self, attacker, amount); }

    bool InstallHDSlot(UInt32 addr, int idx, void* hookFn) {
        DWORD oldProt = 0;
        if (!VirtualProtect(reinterpret_cast<void*>(addr), sizeof(void*), PAGE_READWRITE, &oldProt)) return false;
        g_origHD[idx] = *reinterpret_cast<HealthDamageFn*>(addr);
        *reinterpret_cast<void**>(addr) = hookFn;
        VirtualProtect(reinterpret_cast<void*>(addr), sizeof(void*), oldProt, &oldProt);
        return g_origHD[idx] != nullptr;
    }

    void InstallHealthDamageHooks() {
        static const unsigned char kExpect[16] = {
            0x51,0x56,0x8B,0xF1,0x8B,0x06,0x8B,0x90,0x64,0x02,0x00,0x00,0x6A,0x00,0xFF,0xD2
        };
        unsigned char have[16] = { 0 };
        __try {
            memcpy(have, reinterpret_cast<void*>(0x006E4700), sizeof(have));
            if (memcmp(have, kExpect, sizeof(kExpect)) != 0) {
                _WARNING("SkyDodgeLE: HandleHealthDamage signature mismatch - hook NOT installed.");
                return;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            _WARNING("SkyDodgeLE: HandleHealthDamage read failed - hook NOT installed.");
            return;
        }
        const bool a = InstallHDSlot(0x010D00C8, 0, reinterpret_cast<void*>(&HookHD_Actor));
        const bool c = InstallHDSlot(0x010D1AE0, 1, reinterpret_cast<void*>(&HookHD_Character));
        const bool p = InstallHDSlot(0x010D2428, 2, reinterpret_cast<void*>(&HookHD_Player));
        g_hdInstalled = a && c && p;
        _MESSAGE("SkyDodgeLE: HandleHealthDamage vtable hooks %s (Actor=%d Char=%d Player=%d).",
            g_hdInstalled ? "INSTALLED" : "PARTIAL", a ? 1 : 0, c ? 1 : 0, p ? 1 : 0);
    }

    void OnMessage(SKSEMessagingInterface::Message* msg) {
        if (!msg) return;
        if (msg->type == SKSEMessagingInterface::kMessage_DataLoaded) {
            SkyDodgeLE::Config::Get().Load(g_iniPath);
            SkyDodgeLE::InputHandler::Get().Register();
            InstallPlayerAnimGraphHook();
            InstallHealthDamageHooks();
            SkyDodgeLE::Inject::ProbeInstalledBehaviors();
            const std::size_t poseClips = SkyDodgeLE::Pose::PoseDriver32::Get().LoadClips();
            SkyDodgeLE::Pose::PoseDriver32::Get().ProbeHookTargets();
            const bool ftOk = SkyDodgeLE::FrameTick::Install();
            _MESSAGE("SkyDodgeLE: DataLoaded (profile=%s, iFrameMode=%d, frameTick=%d, hdHook=%d, poseClips=%u).",
                SkyDodgeLE::Config::Get().Data().eventProfileName.c_str(),
                SkyDodgeLE::Config::Get().Data().iFrameMode,
                ftOk ? 1 : 0,
                g_hdInstalled ? 1 : 0,
                static_cast<unsigned>(poseClips));
        }
    }
}

extern "C" {
    bool SKSEPlugin_Query(const SKSEInterface* skse, PluginInfo* info) {
        gLog.OpenRelative(CSIDL_MYDOCUMENTS, "\\My Games\\Skyrim\\SKSE\\SkyDodgeLE.log");
        gLog.SetPrintLevel(IDebugLog::kLevel_Message);
        gLog.SetLogLevel(IDebugLog::kLevel_DebugMessage);

        info->infoVersion = PluginInfo::kInfoVersion;
        info->name = "SkyDodgeLE";
        info->version = 30;

        if (skse->isEditor) return false;
        if (skse->runtimeVersion != RUNTIME_VERSION_1_9_32_0) {
            _FATALERROR("SkyDodgeLE: unsupported runtime version %08X (expected 1.9.32.0).", skse->runtimeVersion);
            return false;
        }
        g_pluginHandle = skse->GetPluginHandle();
        return true;
    }

    bool SKSEPlugin_Load(const SKSEInterface* skse) {
        GetFullPathNameA("Data\\SKSE\\Plugins\\SkyDodgeLE.ini", MAX_PATH, g_iniPath, nullptr);
        SkyDodgeLE::Config::Get().SetIniPath(g_iniPath);

        g_messaging = static_cast<SKSEMessagingInterface*>(skse->QueryInterface(kInterface_Messaging));
        if (g_messaging) {
            g_messaging->RegisterListener(g_pluginHandle, "SKSE", OnMessage);
        }

        _MESSAGE("SkyDodgeLE v0.30 loaded (KHA-OS Nordic 6.1, CapturePopup, PoseDriver32/ClipBank32/HkxAnim32).");
        return true;
    }
}
