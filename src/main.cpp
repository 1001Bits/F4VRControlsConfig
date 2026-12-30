#include "VRInputHook.h"
#include "ActionReceiverGate.h"
#include "ControllerLayout.h"
#include "InputTrace.h"
#include "InputRemapper.h"
#include "MenuChecker.h"
#include "SemanticInputRouter.h"
#include "ViewCaster.h"
#include "WandDevice.h"
#include "WandGripActionGate.h"

#include <spdlog/sinks/basic_file_sink.h>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

namespace
{
    void InitializeLogging()
    {
        // Use the standard F4SE log directory: Documents/My Games/Fallout4VR/F4SE/
        auto path = F4SE::log::log_directory();
        if (!path) {
            // Fallback to game directory if Documents path not available
            path = std::filesystem::current_path() / "Data" / "F4SE" / "Plugins";
        }
        *path /= "VR Controls Config.log";
        
        auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
        auto logger = std::make_shared<spdlog::logger>("VR Controls Config", sink);
        logger->set_level(spdlog::level::info);
        logger->flush_on(spdlog::level::info);
        spdlog::set_default_logger(std::move(logger));
        // The version string stays the same across test builds, the build time tells them apart
        spdlog::info("VR Controls Config v2.1.0 (built {} {}) - Logging initialized", __DATE__, __TIME__);
    }

    std::string ReadDeviceString(vr::IVRSystem* a_system, vr::TrackedDeviceIndex_t a_index, vr::ETrackedDeviceProperty a_property)
    {
        if (!a_system || a_index == vr::k_unTrackedDeviceIndexInvalid) {
            return "none";
        }

        char buffer[512]{};
        vr::ETrackedPropertyError error = vr::TrackedProp_Success;
        a_system->GetStringTrackedDeviceProperty(a_index, a_property, buffer, sizeof(buffer), &error);
        return error == vr::TrackedProp_Success && buffer[0] != '\0' ? std::string(buffer) : "unknown";
    }

    const char* HandName(int a_hand)
    {
        switch (a_hand) {
        case 0:
            return "left";
        case 1:
            return "right";
        default:
            return "unknown";
        }
    }

    // Which controls the game reads depends on the controller mode, so every log needs it
    void LogHeadsetInfo()
    {
        if (const auto mode = F4VRControls::TryGetControllerMode()) {
            spdlog::info("[VR Controls Config] Game controller mode {} ({})", *mode, F4VRControls::GetControllerModeName(*mode));
        } else {
            spdlog::warn("[VR Controls Config] Game controller mode not set yet");
        }

        auto* system = F4VRControls::VRInputHook::GetSingleton().GetRealVRSystem();
        if (!system) {
            spdlog::warn("[VR Controls Config] Headset details unavailable, no IVRSystem yet");
            return;
        }

        const auto hmd = vr::k_unTrackedDeviceIndex_Hmd;
        spdlog::info("[VR Controls Config] Headset: tracking system '{}', model '{}', manufacturer '{}'",
            ReadDeviceString(system, hmd, vr::Prop_TrackingSystemName_String),
            ReadDeviceString(system, hmd, vr::Prop_ModelNumber_String),
            ReadDeviceString(system, hmd, vr::Prop_ManufacturerName_String));

        auto& layouts = F4VRControls::ControllerLayouts::GetSingleton();
        layouts.Refresh(
            system,
            system->GetTrackedDeviceIndexForControllerRole(vr::TrackedControllerRole_LeftHand),
            system->GetTrackedDeviceIndexForControllerRole(vr::TrackedControllerRole_RightHand));

        for (const bool isLeft : { true, false }) {
            const auto layout = layouts.Get(isLeft);
            const auto description = layouts.Describe(isLeft);
            if (!layout.known) {
                spdlog::info("[VR Controls Config] {} controller: not connected", isLeft ? "Left" : "Right");
                continue;
            }

            // Some controllers report another family's type to older games, the profile path names the real one
            spdlog::info(
                "[VR Controls Config] {} controller: type '{}', model '{}', input profile '{}', tracking system '{}' (mode {}), family {}",
                isLeft ? "Left" : "Right",
                description.controllerType,
                description.model,
                description.inputProfile,
                description.trackingSystem,
                layout.deviceMode,
                F4VRControls::GetControllerFamilyName(layout.family));
            spdlog::info(
                "[VR Controls Config] {} controller: axes {}/{}/{}/{}/{}, buttons 0x{:X}, stick axis {}, pad axis {}, grip axis {}",
                isLeft ? "Left" : "Right",
                F4VRControls::GetAxisKindName(layout.axes[0]),
                F4VRControls::GetAxisKindName(layout.axes[1]),
                F4VRControls::GetAxisKindName(layout.axes[2]),
                F4VRControls::GetAxisKindName(layout.axes[3]),
                F4VRControls::GetAxisKindName(layout.axes[4]),
                layout.supportedButtons,
                layout.stickAxis,
                layout.padAxis,
                layout.gripAxis);
        }
    }

    void LogWandHands()
    {
        spdlog::info("[VR Controls Config] Primary wand: {} hand, secondary wand: {} hand",
            HandName(F4VRControls::GetWandHand(F4VRControls::Wand::kPrimary)),
            HandName(F4VRControls::GetWandHand(F4VRControls::Wand::kSecondary)));
    }

    // A flag still set here means the game closed before the reset ran. Applying it before
    // MCM reads the file also makes the dropdowns and the switch show the reset values.
    void ApplyPendingReset()
    {
        const char* userIniPath = ".\\Data\\MCM\\Settings\\F4VRControlsConfig.ini";

        if (GetPrivateProfileIntA("InputRemapper", "bResetDefaults", 0, userIniPath) != 0) {
            F4VRControls::InputRemapper::GetSingleton().ResetUserSettings();
        }
    }

    // Menu event handler for pause menu close (MCM saves on close)
    class MenuWatcher : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
    {
    public:
        static MenuWatcher* GetSingleton()
        {
            static MenuWatcher instance;
            return &instance;
        }

        RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent& a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
        {
            if (!a_event.opening && a_event.menuName == "PauseMenu")
            {
                spdlog::info("[VR Controls Config] Pause menu closed, checking for MCM changes...");

                // MCM may still be writing its INI as the menu closes. The reload itself belongs
                // on the game thread. Only the latest close in a burst goes through.
                static std::atomic<unsigned> latestClose{ 0 };
                const unsigned thisClose = ++latestClose;
                std::thread([thisClose]() {
                    std::this_thread::sleep_for(std::chrono::milliseconds(500));
                    if (thisClose != latestClose.load()) {
                        return;
                    }
                    if (const auto* tasks = F4SE::GetTaskInterface()) {
                        tasks->AddTask([]() {
                            F4VRControls::InputRemapper::GetSingleton().LoadSettings();
                            spdlog::info("[VR Controls Config] InputRemapper settings reloaded");
                        });
                    }
                }).detach();
            }

            return RE::BSEventNotifyControl::kContinue;
        }
    };

    void MessageHandler(F4SE::MessagingInterface::Message* msg)
    {
        switch (msg->type)
        {
        case F4SE::MessagingInterface::kGameDataReady: {
            spdlog::info("[VR Controls Config] Game data ready");
            F4VRControls::InputTrace::StartFor(std::chrono::minutes(10));
            LogHeadsetInfo();

            // Initialize MenuChecker for game state tracking
            F4VRControls::MenuChecker::GetSingleton().Initialize();

            // Initialize VR ViewCasters for target detection (FillBottle, etc.)
            F4VRControls::InitializeViewCasters();

            if (!F4VRControls::SemanticInputRouter::GetSingleton().Initialize()) {
                // Everything below depends on the router, so startup stops here. Taking the input
                // hook down as well leaves the game's own controls untouched for the rest of
                // the session.
                spdlog::critical(
                    "[VR Controls Config] Semantic input router failed; controls remapping remains disabled for this session");

                F4VRControls::SemanticInputRouter::GetSingleton().Shutdown();
                F4VRControls::VRInputHook::GetSingleton().Shutdown();
                break;
            }

            // Refuses remapped Attack, Activate and VATS actions at their receivers
            if (!F4VRControls::ActionReceiverGate::GetSingleton().Install()) {
                // Same outcome as the router failing above: startup stops here and the game
                // keeps its own controls for the rest of the session. What did start is taken
                // down in reverse order.
                spdlog::critical(
                    "[VR Controls Config] Action receiver gate failed; controls remapping remains disabled for this session");

                F4VRControls::ActionReceiverGate::GetSingleton().Uninstall();

                // The rest goes down the same way as above
                F4VRControls::SemanticInputRouter::GetSingleton().Shutdown();
                F4VRControls::VRInputHook::GetSingleton().Shutdown();
                break;
            }

            if (!F4VRControls::WandGripActionGate::GetSingleton().Install()) {
                spdlog::error(
                    "[VR Controls Config] Reload/Grenade action gate failed; raw-input compatibility fallback will be used");
            }

            // Initialize input remapper
            // Comes after the router and gates because its settings configure them
            {
                auto& remapper = F4VRControls::InputRemapper::GetSingleton();
                remapper.Initialize();
                spdlog::info("[VR Controls Config] Input remapper initialized, enabled={}", remapper.IsEnabled());
            }

            // Register for menu events
            if (auto ui = RE::UI::GetSingleton())
            {
                ui->GetEventSource<RE::MenuOpenCloseEvent>()->RegisterSink(MenuWatcher::GetSingleton());
                spdlog::info("[VR Controls Config] Registered for MenuOpenCloseEvent");
            }
            break;
        }

        case F4SE::MessagingInterface::kPostLoadGame:
        case F4SE::MessagingInterface::kNewGame:
            spdlog::info("[VR Controls Config] Game loaded");
            F4VRControls::InputTrace::StartFor(std::chrono::minutes(10));
            F4VRControls::MenuChecker::GetSingleton().Resync();
            LogHeadsetInfo();
            LogWandHands();
            break;
            
        default:
            break;
        }
    }
}

// F4SE Query
extern "C" DLLEXPORT bool F4SEAPI F4SEPlugin_Query(const F4SE::QueryInterface* a_f4se, F4SE::PluginInfo* a_info)
{
    a_info->infoVersion = F4SE::PluginInfo::kVersion;
    a_info->name = "F4VRControlsConfig";
    a_info->version = 0x02010000;  // 2.1.0

    if (a_f4se->IsEditor())
    {
        return false;
    }

    const auto rtv = a_f4se->RuntimeVersion();
    if (rtv < F4SE::RUNTIME_LATEST_VR)
    {
        return false;
    }

    return true;
}

// F4SE Load
extern "C" DLLEXPORT bool F4SEAPI F4SEPlugin_Load(const F4SE::LoadInterface* a_f4se)
{
    F4SE::Init(a_f4se);

    InitializeLogging();
    spdlog::info("[F4VRControlsConfig] Plugin loading...");

    // EARLY, before MCM loads and caches settings
    ApplyPendingReset();

    if (const auto* papyrus = F4SE::GetPapyrusInterface()) {
        papyrus->Register([](RE::BSScript::IVirtualMachine* a_vm) {
            F4VRControls::InputRemapper::GetSingleton().SetPapyrusVM(a_vm);
            return true;
        });
    }

    // Initialize VR hook EARLY - before game calls VR_GetGenericInterface
    auto& vrHook = F4VRControls::VRInputHook::GetSingleton();
    if (vrHook.Initialize())
    {
        spdlog::info("[F4VRControlsConfig] VR input hook initialized successfully");
    }
    else
    {
        spdlog::warn("[F4VRControlsConfig] VR input hook failed to initialize (may already be hooked by another mod)");
    }

    auto messaging = F4SE::GetMessagingInterface();
    if (messaging)
    {
        messaging->RegisterListener(MessageHandler);
        spdlog::info("[VR Controls Config] Registered message listener");
    }

    spdlog::info("[VR Controls Config] Plugin loaded successfully");
    return true;
}
