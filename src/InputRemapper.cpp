#include "InputRemapper.h"
#include "ActionDescriptors.generated.h"
#include "ActionReceiverGate.h"
#include "HeisenbergControllerStateBridge.h"
#include "InputSignalPolicy.h"
#include "InputTrace.h"
#include "WandDevice.h"

#include <cmath>
#include <numbers>
#include "ReadyWeaponDispatchPolicy.h"
#include "SemanticInputRouter.h"
#include "WandGripActionGate.h"
#include <spdlog/spdlog.h>
#include <algorithm>

namespace F4VRControls
{
    namespace
    {
        constexpr std::chrono::milliseconds kGrenadeHeldUpdateInterval{ 25 };
        constexpr std::chrono::milliseconds kNativeReadyWeaponHoldTime{ 375 };
        constexpr std::chrono::milliseconds kNativeGrenadeHoldTime{ 300 };

        // Stands in for the argument function of the game's VM calls. The game reads the target
        // at +0x18 and only ever calls slot 2 on it. CommonLib aliases the type to std::function,
        // which keeps its target at +0x38 with this toolset, so passing one of those makes the
        // game jump through a wild pointer.
        class ScriptArgumentsFunction
        {
        public:
            using Arguments = RE::BSScrapArray<RE::BSScript::Variable>;
            using Pack = std::function<void(Arguments&)>;

            explicit ScriptArgumentsFunction(Pack a_pack) :
                m_target(std::move(a_pack))
            {}

            ScriptArgumentsFunction(const ScriptArgumentsFunction&) = delete;
            ScriptArgumentsFunction& operator=(const ScriptArgumentsFunction&) = delete;

            [[nodiscard]] const RE::BSTThreadScrapFunction<bool(Arguments&)>& AsGameFunction() const
            {
                return reinterpret_cast<const RE::BSTThreadScrapFunction<bool(Arguments&)>&>(*this);
            }

        private:
            struct Target
            {
                explicit Target(Pack a_pack) :
                    pack(std::move(a_pack))
                {}

                virtual void* Copy(void*) { return nullptr; }
                virtual void* Move(void*) { return nullptr; }

                virtual bool Call(Arguments& a_out)
                {
                    pack(a_out);
                    return true;
                }

                Pack pack;
            };

            void* m_inlineStorage[3]{};
            Target* m_targetPointer{ &m_target };
            Target m_target;
        };

        bool g_heisenbergBridgeRegistered = false;
        HMODULE g_heisenbergModule = nullptr;
        const heisenberg::controller_bridge::API* g_heisenbergBridgeAPI = nullptr;
        std::uint64_t g_heisenbergRegistrationHandle = 0;

        // Named event an action sends instead of a physical button
        struct SemanticRoute
        {
            std::string_view eventName;
            SemanticInputTarget target;
        };

        std::optional<SemanticRoute> GetSemanticRoute(DescriptorActionKind kind, std::uint8_t numericId)
        {
            const auto* descriptor = FindActionDescriptor(kind, numericId);
            if (!descriptor || descriptor->semanticTarget == DescriptorSemanticTarget::kNone) {
                return std::nullopt;
            }

            SemanticInputTarget target;
            switch (descriptor->semanticTarget) {
                case DescriptorSemanticTarget::kPlayerControls:
                    target = SemanticInputTarget::kPlayerControls;
                    break;
                case DescriptorSemanticTarget::kMenuControls:
                    target = SemanticInputTarget::kMenuControls;
                    break;
                case DescriptorSemanticTarget::kUi:
                    target = SemanticInputTarget::kUI;
                    break;
                default:
                    return std::nullopt;
            }

            return SemanticRoute{ descriptor->semanticEvent, target };
        }

        std::optional<SemanticRoute> GetSemanticRoute(GameAction action)
        {
            return GetSemanticRoute(
                DescriptorActionKind::kGame,
                static_cast<std::uint8_t>(action));
        }

        std::optional<SemanticRoute> GetSemanticRoute(MenuAction action)
        {
            return GetSemanticRoute(
                DescriptorActionKind::kMenu,
                static_cast<std::uint8_t>(action));
        }

        void DispatchReadyWeaponOrHolster(const SemanticRoute& a_route)
        {
            const auto* tasks = F4SE::GetTaskInterface();
            if (!tasks) {
                SemanticInputRouter::GetSingleton().QueueTimedHold(
                    a_route.target,
                    a_route.eventName,
                    kNativeReadyWeaponHoldTime);
                return;
            }

            tasks->AddTask([route = a_route]() {
                auto* player = RE::PlayerCharacter::GetSingleton();
                if (!player) {
                    return;
                }

                const auto dispatch = SelectReadyWeaponDispatch(player->GetWeaponMagicDrawn());
                if (dispatch == ReadyWeaponDispatch::kDirectHolster) {
                    player->DrawWeaponMagicHands(false);
                    spdlog::info("[GameAction] Holstered weapon from remapped ReadyWeapon action");
                    return;
                }

                SemanticInputRouter::GetSingleton().QueueTimedHold(
                    route.target,
                    route.eventName,
                    kNativeReadyWeaponHoldTime);
            });
        }

        std::uint64_t HeisenbergRemapperBridge(bool isLeft, vr::VRControllerState_t* state)
        {
            return InputRemapper::GetSingleton().ProcessControllerState(isLeft, state);
        }

        std::uint64_t HeisenbergRemapperBridgeV1(
            const heisenberg::controller_bridge::CallbackContext* context,
            vr::VRControllerState_t* state,
            void*)
        {
            if (!context || !state ||
                context->structSize < sizeof(heisenberg::controller_bridge::CallbackContext) ||
                context->controllerRole == heisenberg::controller_bridge::kRoleUnknown) {
                return 0xFFFFFFFFFFFFFFFF;
            }

            const bool isLeft = context->controllerRole == heisenberg::controller_bridge::kRoleLeft;

            auto& remapper = InputRemapper::GetSingleton();
            if (context->consumer == heisenberg::controller_bridge::kConsumerHeisenberg) {
                // Interaction poll: state is what Heisenberg read, heisenbergState what it will act on
                if (context->heisenbergState &&
                    remapper.ProcessHeisenbergInteractionState(
                        isLeft,
                        state,
                        context->heisenbergState)) {
                    // resultFlags is an additive ABI field, so check structSize before using it
                    if (context->structSize >= sizeof(heisenberg::controller_bridge::CallbackContext) &&
                        context->resultFlags) {
                        *context->resultFlags |= heisenberg::controller_bridge::kResultOwnsHeisenbergGrip;
                    }
                }

                return 0xFFFFFFFFFFFFFFFF;
            }

            const std::uint64_t mask = remapper.ProcessControllerState(isLeft, state);
            if (context->heisenbergState) {
                remapper.ProcessHeisenbergControllerState(isLeft, context->heisenbergState);
            }

            return mask;
        }

        bool RegisterWithHeisenberg()
        {
            HMODULE heisenberg = GetModuleHandleA("Heisenberg_F4VR.dll");
            if (!heisenberg) {
                return false;
            }

            // ABI bridge first
            auto getAPI = reinterpret_cast<heisenberg::controller_bridge::GetAPI>(
                GetProcAddress(heisenberg, "Heisenberg_GetControllerStateBridgeAPI"));

            const auto* api = getAPI
                ? getAPI(heisenberg::controller_bridge::kAbiVersion)
                : nullptr;

            if (api &&
                api->structSize >= sizeof(heisenberg::controller_bridge::API) &&
                api->abiVersion == heisenberg::controller_bridge::kAbiVersion &&
                api->registerCallback &&
                api->unregisterCallback &&
                api->getBackendStatus) {
                heisenberg::controller_bridge::BackendStatus status{};
                status.structSize = sizeof(status);
                status.abiVersion = heisenberg::controller_bridge::kAbiVersion;
                status.flags = 0;
                status.registeredCallbacks = 0;

                api->getBackendStatus(&status);

                if ((status.flags & heisenberg::controller_bridge::kBackendInteractionStateConsumed) == 0) {
                    spdlog::warn(
                        "[InputRemapper] Heisenberg bridge lacks the private Grab consumer; Grab remapping is disabled until Heisenberg is updated");
                    return false;
                }

                heisenberg::controller_bridge::Registration registration{};
                registration.structSize = sizeof(registration);
                registration.abiVersion = heisenberg::controller_bridge::kAbiVersion;
                registration.phase = heisenberg::controller_bridge::kPreHeisenberg;
                registration.consumerMask =
                    heisenberg::controller_bridge::kConsumerGame |
                    heisenberg::controller_bridge::kConsumerHeisenberg;
                registration.priority = -100;
                registration.reserved = 0;
                registration.callback = HeisenbergRemapperBridgeV1;
                registration.userData = nullptr;
                registration.ownerName = "F4VRControlsConfig";

                std::uint64_t handle = 0;
                if (api->registerCallback(&registration, &handle) && handle != 0) {
                    g_heisenbergModule = heisenberg;
                    g_heisenbergBridgeRegistered = true;
                    g_heisenbergBridgeAPI = api;
                    g_heisenbergRegistrationHandle = handle;
                    InputRemapper::GetSingleton().SetPrivateHeisenbergStateEnabled(true);

                    spdlog::info(
                        "[InputRemapper] Registered Heisenberg bridge ABI {} (handle={}, consumers=game+interaction, backendFlags=0x{:x})",
                        api->abiVersion,
                        handle,
                        status.flags);
                    return true;
                }

                spdlog::warn("[InputRemapper] Heisenberg ABI bridge registration failed; trying the legacy bridge");
            }

            // Older Heisenberg builds only have the plain game-state callback

            auto registerCallback = reinterpret_cast<bool (*)(std::uint64_t (*)(bool, vr::VRControllerState_t*))>(
                GetProcAddress(heisenberg, "Heisenberg_RegisterControllerStateCallback"));
            if (!registerCallback) {
                spdlog::warn("[InputRemapper] Heisenberg detected without controller-state bridge; using standalone OpenVR hook");
                return false;
            }

            if (!registerCallback(HeisenbergRemapperBridge)) {
                spdlog::warn("[InputRemapper] Heisenberg controller-state bridge registration failed; using standalone OpenVR hook");
                return false;
            }

            spdlog::info("[InputRemapper] Registered through Heisenberg controller-state bridge");
            g_heisenbergModule = heisenberg;
            g_heisenbergBridgeRegistered = true;
            InputRemapper::GetSingleton().SetPrivateHeisenbergStateEnabled(false);

            return true;
        }

        void UnregisterFromHeisenberg()
        {
            if (!g_heisenbergBridgeRegistered) {
                return;
            }

            if (g_heisenbergBridgeAPI && g_heisenbergRegistrationHandle != 0) {
                g_heisenbergBridgeAPI->unregisterCallback(g_heisenbergRegistrationHandle, true);
            } else if (g_heisenbergModule) {
                auto unregisterCallback = reinterpret_cast<bool (*)(std::uint64_t (*)(bool, vr::VRControllerState_t*))>(
                    GetProcAddress(g_heisenbergModule, "Heisenberg_UnregisterControllerStateCallback"));
                if (unregisterCallback) {
                    unregisterCallback(HeisenbergRemapperBridge);
                }
            }

            g_heisenbergRegistrationHandle = 0;
            g_heisenbergBridgeAPI = nullptr;
            g_heisenbergBridgeRegistered = false;
            g_heisenbergModule = nullptr;
            InputRemapper::GetSingleton().SetPrivateHeisenbergStateEnabled(false);
        }

        // Heisenberg may already be gone at process exit, so nothing here calls into it
        void AbandonHeisenbergRegistrationForProcessExit()
        {
            g_heisenbergRegistrationHandle = 0;
            g_heisenbergBridgeAPI = nullptr;
            g_heisenbergBridgeRegistered = false;
            g_heisenbergModule = nullptr;
            InputRemapper::GetSingleton().SetPrivateHeisenbergStateEnabled(false);
        }
    }

    // ============================================================
    // Static name tables
    // ============================================================

    const char* GetActionName(GameAction action)
    {
        const auto* descriptor = FindActionDescriptor(
            DescriptorActionKind::kGame, static_cast<std::uint8_t>(action));
        if (descriptor) {
            return descriptor->key.data();
        }
        return "Unknown";
    }

    const char* GetMenuActionName(MenuAction action)
    {
        const auto* descriptor = FindActionDescriptor(
            DescriptorActionKind::kMenu, static_cast<std::uint8_t>(action));
        if (descriptor) {
            return descriptor->key.data();
        }
        return "Unknown";
    }

    const char* GetInputSourceName(InputSource source)
    {
        switch (source) {
            case InputSource::kDefault:               return "Default";
            case InputSource::kDisabled:              return "Disabled";
            case InputSource::kA:                     return "A";
            case InputSource::kB:                     return "B";
            case InputSource::kX:                     return "X";
            case InputSource::kY:                     return "Y";
            case InputSource::kRightThumbstickClick:  return "RStick Click";
            case InputSource::kLeftThumbstickClick:   return "LStick Click";
            case InputSource::kLeftGrip:              return "Left Grip";
            case InputSource::kRightGrip:             return "Right Grip";
            case InputSource::kLeftTrigger:           return "Left Trigger";
            case InputSource::kRightTrigger:          return "Right Trigger";
            case InputSource::kRightThumbstickUp:     return "RStick Up";
            case InputSource::kRightThumbstickDown:   return "RStick Down";
            case InputSource::kRightThumbstickLeft:   return "RStick Left";
            case InputSource::kRightThumbstickRight:  return "RStick Right";
            case InputSource::kLeftThumbstickUp:      return "LStick Up";
            case InputSource::kLeftThumbstickDown:    return "LStick Down";
            case InputSource::kLeftThumbstickLeft:    return "LStick Left";
            case InputSource::kLeftThumbstickRight:   return "LStick Right";
            case InputSource::kRightPadClick:         return "R-Pad Click";
            case InputSource::kLeftPadClick:          return "L-Pad Click";
            case InputSource::kRightPadUp:            return "R-Pad Up";
            case InputSource::kRightPadDown:          return "R-Pad Down";
            case InputSource::kRightPadLeft:          return "R-Pad Left";
            case InputSource::kRightPadRight:         return "R-Pad Right";
            case InputSource::kLeftPadUp:             return "L-Pad Up";
            case InputSource::kLeftPadDown:           return "L-Pad Down";
            case InputSource::kLeftPadLeft:           return "L-Pad Left";
            case InputSource::kLeftPadRight:          return "L-Pad Right";
            default: return "Unknown";
        }
    }

    const char* GetOutputTypeName(OutputType output)
    {
        switch (output) {
            case OutputType::kNone:                 return "None";
            case OutputType::kButtonA:              return "Button A";
            case OutputType::kButtonB:              return "Button B";
            case OutputType::kButtonX:              return "Button X";
            case OutputType::kButtonY:              return "Button Y";
            case OutputType::kButtonRightGrip:      return "Right Grip";
            case OutputType::kButtonLeftGrip:       return "Left Grip";
            case OutputType::kButtonRightTrigger:   return "Right Trigger Btn";
            case OutputType::kButtonLeftTrigger:    return "Left Trigger Btn";
            case OutputType::kButtonRightStickClick: return "RStick Click";
            case OutputType::kButtonLeftStickClick: return "LStick Click";
            case OutputType::kRightTriggerAxis:     return "Right Trigger";
            case OutputType::kLeftTriggerAxis:      return "Left Trigger";
            case OutputType::kRightStickUp:         return "RStick Up";
            case OutputType::kRightStickDown:       return "RStick Down";
            case OutputType::kRightStickLeft:       return "RStick Left";
            case OutputType::kRightStickRight:      return "RStick Right";
            case OutputType::kLeftStickUp:          return "LStick Up";
            case OutputType::kLeftStickDown:        return "LStick Down";
            case OutputType::kLeftStickLeft:        return "LStick Left";
            case OutputType::kLeftStickRight:       return "LStick Right";
            case OutputType::kRightPadClick:        return "R-Pad Click";
            case OutputType::kLeftPadClick:         return "L-Pad Click";
            case OutputType::kRightPadTouchUp:      return "R-Pad Touch Up";
            case OutputType::kRightPadTouchDown:    return "R-Pad Touch Down";
            case OutputType::kRightPadTouchLeft:    return "R-Pad Touch Left";
            case OutputType::kRightPadTouchRight:   return "R-Pad Touch Right";
            case OutputType::kLeftPadTouchUp:       return "L-Pad Touch Up";
            case OutputType::kLeftPadTouchDown:     return "L-Pad Touch Down";
            case OutputType::kLeftPadTouchLeft:     return "L-Pad Touch Left";
            case OutputType::kLeftPadTouchRight:    return "L-Pad Touch Right";
            case OutputType::kRightPadPressLeft:    return "R-Pad Press Left";
            case OutputType::kRightPadPressRight:   return "R-Pad Press Right";
            case OutputType::kLeftPadPressLeft:     return "L-Pad Press Left";
            case OutputType::kLeftPadPressRight:    return "L-Pad Press Right";
            default: return "Unknown";
        }
    }

    // ============================================================
    // InputRemapper Implementation
    // ============================================================

    InputRemapper& InputRemapper::GetSingleton()
    {
        static InputRemapper instance;
        return instance;
    }

    bool InputRemapper::Initialize()
    {
        if (m_initialized) {
            return true;
        }

        // Clear all bindings
        for (auto& binding : m_bindings) {
            binding.source = InputSource::kDefault;
            binding.modifier = InputSource::kDefault;
            binding.output = OutputType::kNone;
            binding.mode = InputMode::kPress;
        }

        // Clear command mode bindings
        for (auto& binding : m_commandBindings) {
            binding.source = InputSource::kDefault;
            binding.modifier = InputSource::kDefault;
            binding.output = OutputType::kNone;
            binding.mode = InputMode::kPress;
        }

        // Clear menu bindings
        for (auto& binding : m_menuBindings) {
            binding.source = InputSource::kDefault;
            binding.modifier = InputSource::kDefault;
            binding.output = OutputType::kNone;
            binding.mode = InputMode::kPress;
        }

        spdlog::info("[InputRemapper] Initializing...");
        m_enabled = true;

        // Load settings from MCM INI (this will load user bindings, but NOT reset them)
        // The reset-to-defaults only happens on menu close, not on startup
        LoadSettings();

        // Heisenberg owns the controller-state pipeline when it is present.
        // Otherwise register our callback with the VR input hook
        if (!RegisterWithHeisenberg()) {
            auto& vrHook = VRInputHook::GetSingleton();
            vrHook.RegisterControllerStateCallback(
                [this](bool isLeft, vr::VRControllerState_t* state) -> uint64_t {
                    return this->ProcessControllerState(isLeft, state);
                }
            );
        }

        m_initialized = true;
        spdlog::info("[InputRemapper] Initialized, enabled={}", m_enabled);
        return true;
    }

    void InputRemapper::Shutdown(bool a_processExit)
    {
        {
            std::unique_lock settingsLock(m_settingsMutex);
            std::scoped_lock runtimeLock(m_runtimeMutex);
            m_enabled = false;
            EndGrenadeGateLifecycle(std::chrono::steady_clock::now());
            m_gestureEngine.Reset();
            m_grenadeGateDown = false;
            m_grenadeGateActivationConfirmed = false;
            m_initialized = false;
        }

        if (a_processExit) {
            AbandonHeisenbergRegistrationForProcessExit();
        } else {
            UnregisterFromHeisenberg();
        }

        VRInputHook::GetSingleton().Shutdown();

        auto& wandGripGate = WandGripActionGate::GetSingleton();
        wandGripGate.Configure(false, false);
        wandGripGate.ClearQueued();
        wandGripGate.Uninstall();

        auto& receiverGate = ActionReceiverGate::GetSingleton();
        receiverGate.Configure(false, false, false);
        receiverGate.Uninstall();

        SemanticInputRouter::GetSingleton().Shutdown();
    }

    void InputRemapper::LoadSettings()
    {
        std::unique_lock lock(m_settingsMutex);
        std::scoped_lock runtimeLock(m_runtimeMutex);

        WandGripActionGate::GetSingleton().ClearQueued();
        EndGrenadeGateLifecycle(std::chrono::steady_clock::now());
        spdlog::info("[InputRemapper] Loading settings from MCM...");

        // Runs at the end of every path, so defaults get the same reset and checks as a file
        const auto finish = [this]() {
            // A button still held from closing the menu must not count as a new press
            m_gestureEngine.SuppressAllUntilRelease();
            m_heisenbergGestureEngine.SuppressAllUntilRelease();
            m_heisenbergSourcePressed.fill(false);
            m_heisenbergSourceTouched.fill(false);
            m_grenadeGateDown = false;
            m_grenadeGateActivationConfirmed = false;
            m_sprintToggleActive = false;
            m_sourcePressed.fill(false);
            m_sourceTouched.fill(false);
            m_directionLatched.fill(false);
            m_triggerLatched.fill(false);
            m_gripLatched.fill(false);
            m_pulseUntil.fill({});
            m_replayUntil.fill({});
            m_heldStrip.fill({});
            m_favoritesSlot = kNoFavoritesSlot;
            m_takeAllPendingUntil = {};
            m_wasCommandMode = m_commandModeEnabled && IsCompanionCommandMode();

            // Rebuilds the effective bindings for the current controller mode, configures the
            // router and gates, and logs and checks them
            m_contextBuilt = false;
            RefreshControllerContext();

            spdlog::info("[InputRemapper] Settings loaded, enabled={}, holdTime={}ms",
                m_enabled, static_cast<int>(m_holdTime * 1000));
        };

        const auto applyDefaults = [this]() {
            m_holdTime = 0.3f;
            m_defaultConsumption = ConsumptionPolicy::kSmart;
            m_hapticConfirmation = true;
            VRInputHook::GetSingleton().SetHapticScale(1.0f);
            SetDefaultBindings();
        };

        // Always enabled
        m_enabled = true;

        const char* userSettingsPath = "Data/MCM/Settings/F4VRControlsConfig.ini";
        const char* defaultSettingsPath = "Data/MCM/Config/F4VRControlsConfig/settings.ini";

        // The user's file only holds what MCM changed, so it goes over the shipped defaults
        CSimpleIniA ini;
        ini.SetUnicode();
        const bool haveDefaults = ini.LoadFile(defaultSettingsPath) >= 0;
        const bool haveUser = ini.LoadFile(userSettingsPath) >= 0;
        if (!haveDefaults && !haveUser) {
            spdlog::warn("[InputRemapper] No settings found, using built-in defaults");
            applyDefaults();
            finish();
            return;
        }
        if (!haveUser) {
            spdlog::info("[InputRemapper] No user settings yet, using the shipped defaults");
        }

        // A reset clears its own flag at once, so MCM shows it off again. MCM wants 0, not false.
        if (haveUser && ini.GetBoolValue("InputRemapper", "bResetDefaults", false)) {
            spdlog::info("[InputRemapper] Reset to defaults requested");
            WriteDefaultSettings(userSettingsPath);
            SyncMCMWithFile(userSettingsPath);
            applyDefaults();
            finish();
            return;
        }

        // Hold time (milliseconds in INI, convert to seconds)
        const int holdTimeMs = std::clamp(static_cast<int>(ini.GetLongValue("InputRemapper", "iHoldTime", 300)), 50, 2000);
        m_holdTime = holdTimeMs / 1000.0f;

        // Vibration intensity (0-100 percentage -> 0.0-1.0 scale)
        int vibrationPct = static_cast<int>(ini.GetLongValue("InputRemapper", "iVibrationIntensity", 100));
        float vibrationScale = std::clamp(vibrationPct / 100.0f, 0.0f, 1.0f);
        VRInputHook::GetSingleton().SetHapticScale(vibrationScale);
        spdlog::info("[InputRemapper] Vibration intensity: {}%", vibrationPct);

        // Haptic confirmation for smart actions
        m_hapticConfirmation = ini.GetBoolValue("InputRemapper", "bHapticConfirmation", true);

        // Default consumption policy, inherited by bindings without a valid policy of their own
        int consumptionValue = static_cast<int>(ini.GetLongValue("InputRemapper", "iConsumptionPolicy", 0));
        m_defaultConsumption = consumptionValue >= 0 && consumptionValue <= static_cast<int>(ConsumptionPolicy::kOnActivation)
            ? static_cast<ConsumptionPolicy>(consumptionValue)
            : ConsumptionPolicy::kSmart;

        SetDefaultBindings();
        m_enabled = true;

        const auto modeName = [](int modeValue) {
            return modeValue == 2 ? "touch" : modeValue == 1 ? "hold" : "press";
        };

        // Format: iActionName = input_source_index
        // Format: iActionNameMode = 0 (press), 1 (hold), or 2 (touch)
        // Format: iActionNameOutput = output_type_index (optional, the action's own control if not set)
        // Format: iActionNameModifier = input_source_index (optional, 0 = no modifier)
        // Format: iActionNameConsumption = 0-3, anything else (MCM writes 4) uses iConsumptionPolicy
        auto loadBinding = [&](const char* section, const char* actionKey, GameAction action, GameBindings& bindings) {
            std::string sourceKey = std::string("i") + actionKey;
            std::string modeKey = std::string("i") + actionKey + "Mode";
            std::string outputKey = std::string("i") + actionKey + "Output";
            std::string modifierKey = std::string("i") + actionKey + "Modifier";
            std::string consumptionKey = std::string("i") + actionKey + "Consumption";

            int sourceValue = static_cast<int>(ini.GetLongValue(section, sourceKey.c_str(), 0));
            // MCM only writes what the user changed, so a missing mode means the default it shows
            const auto* actionDescriptor = FindActionDescriptor(DescriptorActionKind::kGame, static_cast<std::uint8_t>(action));
            int modeValue = static_cast<int>(ini.GetLongValue(section, modeKey.c_str(), actionDescriptor ? actionDescriptor->defaultMode : 0));
            int outputValue = static_cast<int>(ini.GetLongValue(section, outputKey.c_str(), 0));
            int modifierValue = static_cast<int>(ini.GetLongValue(section, modifierKey.c_str(), 0));
            int bindingConsumption = static_cast<int>(ini.GetLongValue(section, consumptionKey.c_str(), static_cast<long>(m_defaultConsumption)));

            if (sourceValue < 0 || sourceValue >= static_cast<int>(InputSource::kCount)) {
                return;
            }

            auto& b = bindings[static_cast<size_t>(action)];
            b = ActionBinding{};
            b.source = static_cast<InputSource>(sourceValue);
            b.consumption = bindingConsumption >= 0 && bindingConsumption <= static_cast<int>(ConsumptionPolicy::kOnActivation)
                ? static_cast<ConsumptionPolicy>(bindingConsumption)
                : m_defaultConsumption;
            b.mode = modeValue == 2 ? InputMode::kTouch : modeValue == 1 ? InputMode::kHold : InputMode::kPress;

            // No output means the action's own control, resolved for the controller mode in use
            if (outputValue > 0 && outputValue < static_cast<int>(OutputType::kCount)) {
                b.output = static_cast<OutputType>(outputValue);
            }

            if (modifierValue > 0 && modifierValue < static_cast<int>(InputSource::kCount)) {
                b.modifier = static_cast<InputSource>(modifierValue);
            }

            if (b.IsRemapped()) {
                if (b.HasModifier()) {
                    spdlog::info("[InputRemapper] [{}] {} bound: {}+{} ({})",
                        section, GetActionName(action),
                        GetInputSourceName(b.modifier), GetInputSourceName(b.source), modeName(modeValue));
                } else {
                    spdlog::info("[InputRemapper] [{}] {} bound: {} ({})",
                        section, GetActionName(action), GetInputSourceName(b.source), modeName(modeValue));
                }
            }
        };

        auto loadAllBindings = [&](const char* section, GameBindings& bindings) {
            for (const auto& descriptor : kActionDescriptors) {
                if (descriptor.kind == DescriptorActionKind::kGame &&
                    descriptor.numericId < bindings.size()) {
                    loadBinding(section, descriptor.key.data(), static_cast<GameAction>(descriptor.numericId), bindings);
                }
            }
        };

        loadAllBindings("Bindings", m_bindings);

        m_commandModeEnabled = ini.GetBoolValue("CommandMode", "bEnabled", false);
        if (m_commandModeEnabled) {
            loadAllBindings("CommandBindings", m_commandBindings);
            spdlog::info("[InputRemapper] Command mode bindings loaded");
        }

        // Menu bindings (Pipboy, Container, Favorites)
        auto loadMenuBinding = [&](const char* actionKey, MenuAction action) {
            std::string sourceKey = std::string("i") + actionKey;
            std::string modeKey = std::string("i") + actionKey + "Mode";
            std::string modifierKey = std::string("i") + actionKey + "Modifier";
            std::string consumptionKey = std::string("i") + actionKey + "Consumption";

            int sourceValue = static_cast<int>(ini.GetLongValue("MenuBindings", sourceKey.c_str(), 0));
            const auto* actionDescriptor = FindActionDescriptor(DescriptorActionKind::kMenu, static_cast<std::uint8_t>(action));
            int modeValue = static_cast<int>(ini.GetLongValue("MenuBindings", modeKey.c_str(), actionDescriptor ? actionDescriptor->defaultMode : 0));
            int modifierValue = static_cast<int>(ini.GetLongValue("MenuBindings", modifierKey.c_str(), 0));
            int consumptionValue = static_cast<int>(ini.GetLongValue("MenuBindings", consumptionKey.c_str(), static_cast<long>(m_defaultConsumption)));

            if (sourceValue < 0 || sourceValue >= static_cast<int>(InputSource::kCount)) {
                return;
            }

            auto& b = m_menuBindings[static_cast<size_t>(action)];
            b = ActionBinding{};
            b.source = static_cast<InputSource>(sourceValue);
            b.mode = modeValue == 2 ? InputMode::kTouch : modeValue == 1 ? InputMode::kHold : InputMode::kPress;
            if (modifierValue > 0 && modifierValue < static_cast<int>(InputSource::kCount)) {
                b.modifier = static_cast<InputSource>(modifierValue);
            }
            b.consumption = consumptionValue >= 0 && consumptionValue <= static_cast<int>(ConsumptionPolicy::kOnActivation)
                ? static_cast<ConsumptionPolicy>(consumptionValue)
                : m_defaultConsumption;

            if (b.IsRemapped()) {
                spdlog::info("[InputRemapper] [MenuBindings] {} bound: {} ({})",
                    GetMenuActionName(action), GetInputSourceName(b.source), modeName(modeValue));
            }
        };

        for (const auto& descriptor : kActionDescriptors) {
            if (descriptor.kind == DescriptorActionKind::kMenu &&
                descriptor.numericId < m_menuBindings.size()) {
                loadMenuBinding(descriptor.key.data(), static_cast<MenuAction>(descriptor.numericId));
            }
        }

        finish();
    }

    void InputRemapper::SetDefaultBindings()
    {
        for (size_t i = 0; i < kGameCount; ++i) {
            m_bindings[i] = ActionBinding{};
            m_bindings[i].consumption = m_defaultConsumption;
            m_commandBindings[i] = ActionBinding{};
            m_commandBindings[i].consumption = m_defaultConsumption;
        }

        for (size_t i = 0; i < kMenuCount; ++i) {
            m_menuBindings[i] = ActionBinding{};
            m_menuBindings[i].consumption = m_defaultConsumption;
        }

        m_commandModeEnabled = false;
    }

    // MCM serves its dropdowns from values it read at startup, so a changed file alone leaves
    // them stale until a restart. Its own Papyrus functions update them.
    void InputRemapper::SyncMCMWithFile(const char* path)
    {
        if (!m_papyrusVM) {
            return;
        }

        CSimpleIniA ini;
        ini.SetUnicode();
        if (ini.LoadFile(path) < 0) {
            return;
        }

        const RE::BSFixedString mcm("MCM");
        const RE::BSFixedString modName("F4VRControlsConfig");
        const RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> noCallback;

        const auto call = [&](const RE::BSFixedString& a_function, ScriptArgumentsFunction::Pack a_pack) {
            const ScriptArgumentsFunction arguments(std::move(a_pack));
            m_papyrusVM->DispatchStaticCall(mcm, a_function, arguments.AsGameFunction(), noCallback);
        };

        CSimpleIniA::TNamesDepend sections;
        ini.GetAllSections(sections);
        for (const auto& section : sections) {
            CSimpleIniA::TNamesDepend keys;
            ini.GetAllKeys(section.pItem, keys);
            for (const auto& key : keys) {
                const RE::BSFixedString setting(std::string(key.pItem) + ":" + section.pItem);
                if (key.pItem[0] == 'b') {
                    const bool value = ini.GetBoolValue(section.pItem, key.pItem, false);
                    call("SetModSettingBool", [&](ScriptArgumentsFunction::Arguments& a_out) {
                        a_out = RE::BSScript::detail::PackVariables(modName, setting, value);
                    });
                } else if (key.pItem[0] == 'i') {
                    const auto value = static_cast<std::int32_t>(ini.GetLongValue(section.pItem, key.pItem, 0));
                    call("SetModSettingInt", [&](ScriptArgumentsFunction::Arguments& a_out) {
                        a_out = RE::BSScript::detail::PackVariables(modName, setting, value);
                    });
                }
            }
        }

        call("RefreshMenu", [](ScriptArgumentsFunction::Arguments&) {});
    }

    void InputRemapper::ResetUserSettings()
    {
        spdlog::info("[InputRemapper] Applying a reset left pending by the last session");
        WriteDefaultSettings("Data/MCM/Settings/F4VRControlsConfig.ini");
    }

    void InputRemapper::WriteDefaultSettings(const char* path)
    {
        CSimpleIniA ini;
        ini.SetUnicode();

        ini.SetLongValue("InputRemapper", "bEnabled", 1);
        ini.SetLongValue("InputRemapper", "bResetDefaults", 0);
        ini.SetLongValue("InputRemapper", "iHoldTime", 300);
        ini.SetLongValue("InputRemapper", "iVibrationIntensity", 100);
        ini.SetLongValue("InputRemapper", "bHapticConfirmation", 1);
        ini.SetLongValue("InputRemapper", "iConsumptionPolicy", 0);

        // MCM's "Use Global Default" entry. Out of range for ConsumptionPolicy, so the loader
        // falls back to iConsumptionPolicy.
        static constexpr long kUseGlobalConsumption = 4;

        // Helper to write defaults for all actions in a section
        auto writeBindingDefaults = [&](const char* section) {
            for (const auto& descriptor : kActionDescriptors) {
                if (descriptor.kind == DescriptorActionKind::kGame) {
                    std::string key(descriptor.iniKey);
                    ini.SetLongValue(section, key.c_str(), descriptor.defaultSource);
                    ini.SetLongValue(
                        section,
                        (key + "Mode").c_str(),
                        descriptor.defaultMode);
                    ini.SetLongValue(
                        section,
                        (key + "Modifier").c_str(),
                        descriptor.defaultModifier);
                    ini.SetLongValue(
                        section,
                        (key + "Consumption").c_str(),
                        kUseGlobalConsumption);
                }
            }
        };

        writeBindingDefaults("Bindings");

        // Command mode defaults
        ini.SetLongValue("CommandMode", "bEnabled", 0);
        writeBindingDefaults("CommandBindings");

        // Menu binding defaults
        for (const auto& descriptor : kActionDescriptors) {
            if (descriptor.kind == DescriptorActionKind::kMenu) {
                std::string key(descriptor.iniKey);
                ini.SetLongValue("MenuBindings", key.c_str(), descriptor.defaultSource);
                ini.SetLongValue(
                    "MenuBindings",
                    (key + "Mode").c_str(),
                    descriptor.defaultMode);
                ini.SetLongValue(
                    "MenuBindings",
                    (key + "Modifier").c_str(),
                    descriptor.defaultModifier);
                ini.SetLongValue(
                    "MenuBindings",
                    (key + "Consumption").c_str(),
                    kUseGlobalConsumption);
            }
        }

        SI_Error rc = ini.SaveFile(path);
        if (rc < 0) {
            spdlog::error("[InputRemapper] Failed to write default settings to {}", path);
        } else {
            spdlog::info("[InputRemapper] Default settings written to {}", path);
        }
    }

    bool InputRemapper::IsMenuOpen() const
    {
        auto& menuChecker = MenuChecker::GetSingleton();
        // Note: VATS is NOT included - it's an in-game mode that should use remapped controls
        return menuChecker.IsGameStopped() ||
               menuChecker.IsFavoritesOpen() ||
               menuChecker.IsPipboyOpen() ||
               menuChecker.IsInventoryOpen() ||
               menuChecker.IsContainerOpen() ||
               menuChecker.IsDialogueOpen() ||
               menuChecker.IsWorkshopOpen() ||
               menuChecker.IsBarterOpen() ||
               menuChecker.IsCraftingOpen() ||
               menuChecker.IsLooksMenuOpen();
    }

    // The game never saw these go down, so letting them through now that a menu is up would
    // read as a new press inside it. They stay hidden until released.
    void InputRemapper::StripHeldAcrossMenu(bool isLeft, vr::VRControllerState_t& state, const ControllerLayout& layout)
    {
        auto& held = m_heldStrip[isLeft ? 0 : 1];

        held.pressed &= state.ulButtonPressed;
        held.touched &= state.ulButtonTouched;
        state.ulButtonPressed &= ~held.pressed;
        state.ulButtonTouched &= ~held.touched;

        if (held.triggerAxis) {
            if (layout.triggerAxis < 0 || state.rAxis[layout.triggerAxis].x < kHeldStripAxisThreshold) {
                held.triggerAxis = false;
            } else {
                state.rAxis[layout.triggerAxis].x = 0.0f;
            }
        }

        if (held.gripAxis) {
            if (layout.gripAxis < 0 || state.rAxis[layout.gripAxis].x < kHeldStripAxisThreshold) {
                held.gripAxis = false;
            } else {
                state.rAxis[layout.gripAxis].x = 0.0f;
            }
        }
    }

    bool InputRemapper::IsCompanionCommandMode() const
    {
        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player) return false;
        return player->currentCommand != RE::COMMAND_TYPE::kNone;
    }

    namespace
    {
        // ROCK swallows the stick click before the game's Favorites handler sees it
        bool IsRockLoaded()
        {
            static const bool loaded = GetModuleHandleW(L"ROCK.dll") != nullptr;
            return loaded;
        }

        // What the game's Favorites handler does after its checks pass. VR addresses.
        void OpenFavoritesMenu()
        {
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) {
                return;
            }
            const auto& menus = MenuChecker::GetSingleton();
            if (menus.IsGameStopped() || menus.IsFavoritesOpen()) {
                return;
            }

            // The handler's own refusals: a global lock flag, and the player swimming
            static REL::Relocation<std::uintptr_t> favoritesLocked{ REL::Offset(0x6239343) };
            if (*reinterpret_cast<const std::uint8_t*>(favoritesLocked.address()) != 0) {
                return;
            }
            constexpr std::uint32_t kSwimmingMoveMode = 0x400;
            const auto moveMode =
                *reinterpret_cast<const std::uint32_t*>(reinterpret_cast<std::uintptr_t>(player) + 0x130) & 0x7FFF;
            if ((moveMode & kSwimmingMoveMode) != 0) {
                return;
            }

            using AddMessage_t = void (*)(void*, const RE::BSFixedString&, RE::UI_MESSAGE_TYPE);
            static REL::Relocation<std::uintptr_t> addMessage{ REL::Offset(0x20D69E0) };
            static REL::Relocation<std::uintptr_t> messageQueue{ REL::Offset(0x5932558) };
            if (void* queue = *reinterpret_cast<void**>(messageQueue.address())) {
                reinterpret_cast<AddMessage_t>(addMessage.address())(
                    queue,
                    RE::BSFixedString("FavoritesMenu"),
                    RE::UI_MESSAGE_TYPE::kShow);
            }
        }

        // A press on a control that is also a combo's modifier waits this long for the combo
        constexpr std::chrono::milliseconds kModifierTapWindow{ 800 };

        // The descriptor tables were written for a right-handed Oculus layout: right is the
        // primary wand, left the secondary one
        NativeBinding RoleControlFromOutput(OutputType a_output, Delivery a_delivery, bool a_verified)
        {
            const auto make = [&](WandRole a_role, NativeControl a_control) {
                return NativeBinding{ a_role, a_control, a_delivery, a_verified };
            };
            switch (a_output) {
            case OutputType::kButtonA: return make(WandRole::kPrimary, NativeControl::kButtonA);
            case OutputType::kButtonB: return make(WandRole::kPrimary, NativeControl::kButtonMenu);
            case OutputType::kButtonX: return make(WandRole::kSecondary, NativeControl::kButtonA);
            case OutputType::kButtonY: return make(WandRole::kSecondary, NativeControl::kButtonMenu);
            case OutputType::kButtonRightGrip: return make(WandRole::kPrimary, NativeControl::kGrip);
            case OutputType::kButtonLeftGrip: return make(WandRole::kSecondary, NativeControl::kGrip);
            case OutputType::kButtonRightTrigger:
            case OutputType::kRightTriggerAxis: return make(WandRole::kPrimary, NativeControl::kTrigger);
            case OutputType::kButtonLeftTrigger:
            case OutputType::kLeftTriggerAxis: return make(WandRole::kSecondary, NativeControl::kTrigger);
            case OutputType::kButtonRightStickClick: return make(WandRole::kPrimary, NativeControl::kStickClick);
            case OutputType::kButtonLeftStickClick: return make(WandRole::kSecondary, NativeControl::kStickClick);
            case OutputType::kRightStickUp: return make(WandRole::kPrimary, NativeControl::kStickUp);
            case OutputType::kRightStickDown: return make(WandRole::kPrimary, NativeControl::kStickDown);
            case OutputType::kRightStickLeft: return make(WandRole::kPrimary, NativeControl::kStickLeft);
            case OutputType::kRightStickRight: return make(WandRole::kPrimary, NativeControl::kStickRight);
            case OutputType::kLeftStickUp: return make(WandRole::kSecondary, NativeControl::kStickUp);
            case OutputType::kLeftStickDown: return make(WandRole::kSecondary, NativeControl::kStickDown);
            case OutputType::kLeftStickLeft: return make(WandRole::kSecondary, NativeControl::kStickLeft);
            case OutputType::kLeftStickRight: return make(WandRole::kSecondary, NativeControl::kStickRight);
            default: return make(WandRole::kPrimary, NativeControl::kNone);
            }
        }

        // The control a source reads, as an output, for giving a short tap back to the game
        OutputType OutputOfSource(InputSource a_source)
        {
            switch (a_source) {
            case InputSource::kA: return OutputType::kButtonA;
            case InputSource::kB: return OutputType::kButtonB;
            case InputSource::kX: return OutputType::kButtonX;
            case InputSource::kY: return OutputType::kButtonY;
            case InputSource::kRightThumbstickClick: return OutputType::kButtonRightStickClick;
            case InputSource::kLeftThumbstickClick: return OutputType::kButtonLeftStickClick;
            case InputSource::kRightGrip: return OutputType::kButtonRightGrip;
            case InputSource::kLeftGrip: return OutputType::kButtonLeftGrip;
            case InputSource::kRightTrigger: return OutputType::kRightTriggerAxis;
            case InputSource::kLeftTrigger: return OutputType::kLeftTriggerAxis;
            case InputSource::kRightThumbstickUp: return OutputType::kRightStickUp;
            case InputSource::kRightThumbstickDown: return OutputType::kRightStickDown;
            case InputSource::kRightThumbstickLeft: return OutputType::kRightStickLeft;
            case InputSource::kRightThumbstickRight: return OutputType::kRightStickRight;
            case InputSource::kLeftThumbstickUp: return OutputType::kLeftStickUp;
            case InputSource::kLeftThumbstickDown: return OutputType::kLeftStickDown;
            case InputSource::kLeftThumbstickLeft: return OutputType::kLeftStickLeft;
            case InputSource::kLeftThumbstickRight: return OutputType::kLeftStickRight;
            case InputSource::kRightPadClick: return OutputType::kRightPadClick;
            case InputSource::kLeftPadClick: return OutputType::kLeftPadClick;
            case InputSource::kRightPadLeft: return OutputType::kRightPadPressLeft;
            case InputSource::kRightPadRight: return OutputType::kRightPadPressRight;
            case InputSource::kLeftPadLeft: return OutputType::kLeftPadPressLeft;
            case InputSource::kLeftPadRight: return OutputType::kLeftPadPressRight;
            default: return OutputType::kNone;
            }
        }

        bool IsNarrowContext(const ActionDescriptor* a_descriptor)
        {
            return a_descriptor &&
                (a_descriptor->contextMask & (kContextVats | kContextPowerArmor)) != 0 &&
                (a_descriptor->contextMask & kContextGameplay) == 0;
        }

        bool IsPadTouchControl(NativeControl a_control)
        {
            return a_control == NativeControl::kPadTouchUp || a_control == NativeControl::kPadTouchDown ||
                a_control == NativeControl::kPadTouchLeft || a_control == NativeControl::kPadTouchRight;
        }

        const char* DeliveryName(Delivery a_delivery)
        {
            switch (a_delivery) {
            case Delivery::kPhysical: return "controller input";
            case Delivery::kRouter: return "named event";
            case Delivery::kGripGate: return "grip gate";
            case Delivery::kTask: return "game function";
            case Delivery::kHeisenberg: return "Heisenberg";
            case Delivery::kOpenFavorites: return "opens Favorites";
            default: return "not available";
            }
        }
    }

    // ============================================================
    // Native controls per controller mode
    // ============================================================

    NativeBinding InputRemapper::GetNativeBinding(GameAction action) const
    {
        const int mode = m_controllerMode;
        const auto primary = [](NativeControl a_control, Delivery a_delivery = Delivery::kPhysical, bool a_verified = true) {
            return NativeBinding{ WandRole::kPrimary, a_control, a_delivery, a_verified };
        };
        const auto secondary = [](NativeControl a_control, Delivery a_delivery = Delivery::kPhysical, bool a_verified = true) {
            return NativeBinding{ WandRole::kSecondary, a_control, a_delivery, a_verified };
        };
        const auto byMode = [mode](NativeBinding a_lighthouse, NativeBinding a_oculus, NativeBinding a_windowsMR) {
            return mode == 1 ? a_oculus : mode == 2 ? a_windowsMR : a_lighthouse;
        };

        switch (action) {
        // Mode 1 keeps the event route its tests ran on. The others press the trigger, which
        // each mode turns into its own trigger event.
        case GameAction::kAttack:
            return byMode(primary(NativeControl::kTrigger), primary(NativeControl::kTrigger, Delivery::kRouter), primary(NativeControl::kTrigger));
        // B on the primary wand: certain on Oculus, the same on the others as far as known. A
        // player log (Nov 21, mode 1) shows the named VATS event opening nothing, while B does.
        case GameAction::kVATS:
            return primary(NativeControl::kButtonMenu, Delivery::kPhysical, mode == 1);
        // ActivateHandler: WandAccept (A) in mode 1, touchpad events only in modes 0 and 2
        case GameAction::kActivate:
            return byMode(primary(NativeControl::kPadClick), primary(NativeControl::kButtonA), primary(NativeControl::kPadClick));
        // HUDRolloverModelSecondary reads SecondaryActivate, the secondary wand's grip in every mode
        case GameAction::kActivateSecondary:
            return secondary(NativeControl::kGrip);
        case GameAction::kGrabLeft:
        case GameAction::kGrabRight:
            return primary(NativeControl::kNone, Delivery::kHeisenberg);
        case GameAction::kGrenade:
        case GameAction::kReload:
            return primary(NativeControl::kGrip, Delivery::kGripGate);
        case GameAction::kPipboy:
            return secondary(NativeControl::kNone, Delivery::kRouter);
        case GameAction::kReadyWeaponNative:
            return primary(NativeControl::kNone, Delivery::kRouter);
        // JumpHandler: the secondary wand's trigger in mode 0, primary stick up otherwise
        case GameAction::kJump:
            return byMode(secondary(NativeControl::kTrigger), primary(NativeControl::kStickUp), primary(NativeControl::kStickUp));
        // SneakHandler: the secondary wand's grip in mode 0, primary stick down otherwise
        case GameAction::kCrouch:
            return byMode(secondary(NativeControl::kGrip), primary(NativeControl::kStickDown), primary(NativeControl::kStickDown));
        // SprintHandler, secondary wand: pad click, stick click, grip
        case GameAction::kSprint:
            return byMode(secondary(NativeControl::kPadClick), secondary(NativeControl::kStickClick), secondary(NativeControl::kGrip));
        // Pause, by name from the secondary wand's menu button
        case GameAction::kMenu:
            return secondary(NativeControl::kButtonMenu, Delivery::kRouter);
        case GameAction::kFavorites:
            if (IsRockLoaded()) {
                return primary(mode == 1 ? NativeControl::kStickClick : NativeControl::kNone, Delivery::kOpenFavorites, mode == 1);
            }
            return byMode(
                primary(NativeControl::kNone, Delivery::kOpenFavorites, false),
                primary(NativeControl::kStickClick),
                primary(NativeControl::kNone, Delivery::kOpenFavorites, false));
        // Mode 0 jumps on the secondary trigger, so the light has no known control there
        case GameAction::kFlashlight:
            return byMode(
                secondary(NativeControl::kNone, Delivery::kUnsupported, false),
                secondary(NativeControl::kTrigger),
                secondary(NativeControl::kTrigger, Delivery::kPhysical, false));
        // MovementHandler: touchpad in mode 0, the secondary stick otherwise
        case GameAction::kForward:
            return byMode(secondary(NativeControl::kPadTouchUp), secondary(NativeControl::kStickUp), secondary(NativeControl::kStickUp));
        case GameAction::kBack:
            return byMode(secondary(NativeControl::kPadTouchDown), secondary(NativeControl::kStickDown), secondary(NativeControl::kStickDown));
        case GameAction::kLeft:
            return byMode(secondary(NativeControl::kPadTouchLeft), secondary(NativeControl::kStickLeft), secondary(NativeControl::kStickLeft));
        case GameAction::kRight:
            return byMode(secondary(NativeControl::kPadTouchRight), secondary(NativeControl::kStickRight), secondary(NativeControl::kStickRight));
        // LookHandler: touchpad in mode 0, the primary stick otherwise
        case GameAction::kTurnLeft:
            return byMode(primary(NativeControl::kPadPressLeft, Delivery::kPhysical, false), primary(NativeControl::kStickLeft), primary(NativeControl::kStickLeft));
        case GameAction::kTurnRight:
            return byMode(primary(NativeControl::kPadPressRight, Delivery::kPhysical, false), primary(NativeControl::kStickRight), primary(NativeControl::kStickRight));
        // Pressed near water only, the grip is never taken from the game
        case GameAction::kFillBottle:
            return primary(NativeControl::kGrip, Delivery::kTask, false);
        case GameAction::kDrawWeapon:
        case GameAction::kEquipUnarmed:
        case GameAction::kPAExit:
            return primary(NativeControl::kNone, Delivery::kTask);
        case GameAction::kQuickStats:
        case GameAction::kQuickInventory:
        case GameAction::kQuickData:
        case GameAction::kQuickMap:
        case GameAction::kQuickRadio:
        case GameAction::kVATSCritical:
        case GameAction::kWait:
            return primary(NativeControl::kNone, Delivery::kRouter);
        default:
            return primary(NativeControl::kNone, Delivery::kUnsupported, false);
        }
    }

    // Menu controls were only ever mapped for mode 1. In the other modes the same controls are
    // used on that controller's stick or pad, which is not verified.
    NativeBinding InputRemapper::GetNativeMenuBinding(MenuAction action) const
    {
        const auto* descriptor = FindActionDescriptor(DescriptorActionKind::kMenu, static_cast<std::uint8_t>(action));
        const bool verified = m_controllerMode == 1;
        if (action == MenuAction::kFavoritesSelect) {
            return NativeBinding{ WandRole::kPrimary, NativeControl::kTrigger, Delivery::kPhysical, verified };
        }
        const auto output = descriptor && descriptor->defaultOutput < static_cast<std::uint8_t>(OutputType::kCount)
            ? static_cast<OutputType>(descriptor->defaultOutput)
            : OutputType::kNone;
        return RoleControlFromOutput(output, Delivery::kPhysical, verified);
    }

    OutputType InputRemapper::ResolveNativeOutput(const NativeBinding& native) const
    {
        const bool right = (native.role == WandRole::kPrimary) != m_primaryIsLeft;
        switch (native.control) {
        case NativeControl::kTrigger: return right ? OutputType::kRightTriggerAxis : OutputType::kLeftTriggerAxis;
        case NativeControl::kGrip: return right ? OutputType::kButtonRightGrip : OutputType::kButtonLeftGrip;
        case NativeControl::kButtonA: return right ? OutputType::kButtonA : OutputType::kButtonX;
        case NativeControl::kButtonMenu: return right ? OutputType::kButtonB : OutputType::kButtonY;
        case NativeControl::kStickClick: return right ? OutputType::kButtonRightStickClick : OutputType::kButtonLeftStickClick;
        case NativeControl::kStickUp: return right ? OutputType::kRightStickUp : OutputType::kLeftStickUp;
        case NativeControl::kStickDown: return right ? OutputType::kRightStickDown : OutputType::kLeftStickDown;
        case NativeControl::kStickLeft: return right ? OutputType::kRightStickLeft : OutputType::kLeftStickLeft;
        case NativeControl::kStickRight: return right ? OutputType::kRightStickRight : OutputType::kLeftStickRight;
        case NativeControl::kPadClick: return right ? OutputType::kRightPadClick : OutputType::kLeftPadClick;
        case NativeControl::kPadTouchUp: return right ? OutputType::kRightPadTouchUp : OutputType::kLeftPadTouchUp;
        case NativeControl::kPadTouchDown: return right ? OutputType::kRightPadTouchDown : OutputType::kLeftPadTouchDown;
        case NativeControl::kPadTouchLeft: return right ? OutputType::kRightPadTouchLeft : OutputType::kLeftPadTouchLeft;
        case NativeControl::kPadTouchRight: return right ? OutputType::kRightPadTouchRight : OutputType::kLeftPadTouchRight;
        case NativeControl::kPadPressLeft: return right ? OutputType::kRightPadPressLeft : OutputType::kLeftPadPressLeft;
        case NativeControl::kPadPressRight: return right ? OutputType::kRightPadPressRight : OutputType::kLeftPadPressRight;
        default: return OutputType::kNone;
        }
    }

    InputSource InputRemapper::ResolveNativeSource(const NativeBinding& native) const
    {
        const bool right = (native.role == WandRole::kPrimary) != m_primaryIsLeft;
        switch (native.control) {
        case NativeControl::kTrigger: return right ? InputSource::kRightTrigger : InputSource::kLeftTrigger;
        case NativeControl::kGrip: return right ? InputSource::kRightGrip : InputSource::kLeftGrip;
        case NativeControl::kButtonA: return right ? InputSource::kA : InputSource::kX;
        case NativeControl::kButtonMenu: return right ? InputSource::kB : InputSource::kY;
        case NativeControl::kStickClick: return right ? InputSource::kRightThumbstickClick : InputSource::kLeftThumbstickClick;
        case NativeControl::kStickUp: return right ? InputSource::kRightThumbstickUp : InputSource::kLeftThumbstickUp;
        case NativeControl::kStickDown: return right ? InputSource::kRightThumbstickDown : InputSource::kLeftThumbstickDown;
        case NativeControl::kStickLeft: return right ? InputSource::kRightThumbstickLeft : InputSource::kLeftThumbstickLeft;
        case NativeControl::kStickRight: return right ? InputSource::kRightThumbstickRight : InputSource::kLeftThumbstickRight;
        case NativeControl::kPadClick: return right ? InputSource::kRightPadClick : InputSource::kLeftPadClick;
        case NativeControl::kPadTouchUp: return right ? InputSource::kRightPadUp : InputSource::kLeftPadUp;
        case NativeControl::kPadTouchDown: return right ? InputSource::kRightPadDown : InputSource::kLeftPadDown;
        case NativeControl::kPadTouchLeft:
        case NativeControl::kPadPressLeft: return right ? InputSource::kRightPadLeft : InputSource::kLeftPadLeft;
        case NativeControl::kPadTouchRight:
        case NativeControl::kPadPressRight: return right ? InputSource::kRightPadRight : InputSource::kLeftPadRight;
        default: return InputSource::kDefault;
        }
    }

    // A binding to the action's own control in this mode is the game's default, not a remap
    bool InputRemapper::EqualsNativeControl(GameAction action, const ActionBinding& binding) const
    {
        if (!binding.IsRemapped() || binding.source == InputSource::kDisabled || binding.HasModifier()) {
            return false;
        }

        // With ROCK the game never sees the stick click, so Favorites always needs the mod
        const auto native = GetNativeBinding(action);
        if (!native.verified || native.control == NativeControl::kNone ||
            native.delivery == Delivery::kUnsupported || native.delivery == Delivery::kHeisenberg ||
            native.delivery == Delivery::kOpenFavorites) {
            return false;
        }

        const auto source = ResolveNativeSource(native);
        if (source == InputSource::kDefault || binding.source != source) {
            return false;
        }

        const auto* descriptor = FindActionDescriptor(DescriptorActionKind::kGame, static_cast<std::uint8_t>(action));
        const InputMode nativeMode = IsPadTouchControl(native.control)
            ? InputMode::kTouch
            : descriptor && descriptor->defaultMode == 1 ? InputMode::kHold : InputMode::kPress;
        return binding.mode == nativeMode;
    }

    InputRemapper::GameBindings InputRemapper::ActiveBindings(bool commandMode) const
    {
        GameBindings active = m_effectiveBindings;
        if (commandMode) {
            for (size_t i = 0; i < active.size(); ++i) {
                // The command binding decides as set, even when it names the native control
                if (m_commandBindings[i].IsRemapped()) {
                    active[i] = m_effectiveCommandBindings[i];
                }
            }
        }
        return active;
    }

    void InputRemapper::RebuildEffectiveBindings()
    {
        for (size_t i = 0; i < kGameCount; ++i) {
            const auto action = static_cast<GameAction>(i);
            for (auto* pair : { &m_effectiveBindings, &m_effectiveCommandBindings }) {
                const auto& source = pair == &m_effectiveBindings ? m_bindings[i] : m_commandBindings[i];
                auto& effective = (*pair)[i];
                effective = source;
                if (EqualsNativeControl(action, source)) {
                    effective.source = InputSource::kDefault;
                    effective.modifier = InputSource::kDefault;
                }
            }
        }

        // A Hold binding on an unremapped action's own control gives a short tap back to the game
        const GameBindings active = ActiveBindings(m_wasCommandMode);
        m_replaySource.fill(InputSource::kDefault);
        for (size_t i = 0; i < kGameCount; ++i) {
            const ActionBinding& binding = active[i];
            if (!binding.IsRemapped() || binding.source == InputSource::kDisabled || binding.HasModifier() ||
                binding.mode != InputMode::kHold || binding.consumption != ConsumptionPolicy::kSmart ||
                OutputOfSource(binding.source) == OutputType::kNone) {
                continue;
            }

            bool nativeOfUnremapped = false;
            bool pressSibling = false;
            for (size_t j = 0; j < kGameCount; ++j) {
                if (j == i) {
                    continue;
                }
                const ActionBinding& other = active[j];
                if (other.IsRemapped() && other.source == binding.source && other.mode != InputMode::kHold) {
                    pressSibling = true;
                }
                if (!other.IsRemapped()) {
                    const auto native = GetNativeBinding(static_cast<GameAction>(j));
                    if (native.delivery != Delivery::kHeisenberg && ResolveNativeSource(native) == binding.source) {
                        nativeOfUnremapped = true;
                    }
                }
            }

            if (nativeOfUnremapped && !pressSibling) {
                m_replaySource[i] = binding.source;
            }
        }
    }

    void InputRemapper::RefreshControllerContext()
    {
        const auto mode = TryGetControllerMode();
        // The mode the tables were built and tested for until the game has set its own
        const int modeValue = std::clamp(mode.value_or(1), 0, kControllerModeCount - 1);
        const bool primaryIsLeft = IsPrimaryWandLeft();
        const auto generation = ControllerLayouts::GetSingleton().Generation();

        if (m_contextBuilt && modeValue == m_controllerMode && mode.has_value() == m_controllerModeKnown &&
            primaryIsLeft == m_primaryIsLeft && generation == m_layoutGeneration) {
            return;
        }

        const bool report = !m_contextBuilt || modeValue != m_controllerMode ||
            mode.has_value() != m_controllerModeKnown || primaryIsLeft != m_primaryIsLeft;

        m_controllerMode = modeValue;
        m_controllerModeKnown = mode.has_value();
        m_primaryIsLeft = primaryIsLeft;
        m_layoutGeneration = generation;
        m_contextBuilt = true;

        RebuildEffectiveBindings();
        ConfigureSemanticSuppression(m_wasCommandMode);
        // Per slot, so toggles such as a running sprint survive
        for (size_t i = 0; i < kGameCount + kMenuCount; ++i) {
            m_gestureEngine.SuppressUntilRelease(i);
        }
        m_sourcePressed.fill(false);
        m_sourceTouched.fill(false);
        m_directionLatched.fill(false);

        if (report) {
            spdlog::info("[InputRemapper] Controller mode {}{} ({}), primary wand {}",
                m_controllerMode,
                m_controllerModeKnown ? "" : " assumed",
                GetControllerModeName(m_controllerMode),
                m_primaryIsLeft ? "left" : "right");
            LogDeliveryPaths();
            ValidateBindings();
        }
    }

    std::array<bool, InputRemapper::kGameCount> InputRemapper::ComputeShadowedBindings(const GameBindings& bindings) const
    {
        std::array<bool, kGameCount> shadowed{};
        for (size_t i = 0; i < kGameCount; ++i) {
            const ActionBinding& a = bindings[i];
            if (!a.IsRemapped() || a.source == InputSource::kDisabled || !IsActionContextActive(static_cast<GameAction>(i))) {
                continue;
            }
            const auto* aDescriptor = FindActionDescriptor(DescriptorActionKind::kGame, static_cast<std::uint8_t>(i));

            for (size_t j = i + 1; j < kGameCount; ++j) {
                const ActionBinding& b = bindings[j];
                if (!b.IsRemapped() || b.source == InputSource::kDisabled || b.source != a.source ||
                    b.modifier != a.modifier || b.mode != a.mode ||
                    !IsActionContextActive(static_cast<GameAction>(j))) {
                    continue;
                }

                // A V.A.T.S. or Power Armor binding wins while its context is up, otherwise the
                // first one in the table does
                const auto* bDescriptor = FindActionDescriptor(DescriptorActionKind::kGame, static_cast<std::uint8_t>(j));
                if (IsNarrowContext(bDescriptor) && !IsNarrowContext(aDescriptor)) {
                    shadowed[i] = true;
                } else {
                    shadowed[j] = true;
                }
            }
        }
        return shadowed;
    }

    uint64_t InputRemapper::ProcessControllerState(bool isLeft, vr::VRControllerState_t* state)
    {
        if (!state) {
            return 0xFFFFFFFFFFFFFFFF;
        }

        std::shared_lock settingsLock(m_settingsMutex);
        std::scoped_lock runtimeLock(m_runtimeMutex);

        if (!m_enabled) {
            return 0xFFFFFFFFFFFFFFFF;
        }

        const auto now = std::chrono::steady_clock::now();
        const std::size_t side = isLeft ? 0 : 1;

        RefreshControllerContext();
        const ControllerLayout layout = ControllerLayouts::GetSingleton().Get(isLeft);

        // Companion command mode: use command bindings if enabled and active
        const bool inCommandMode = m_commandModeEnabled && IsCompanionCommandMode();

        if (inCommandMode != m_wasCommandMode) {
            EndGrenadeGateLifecycle(now);
            // A button held across the switch must not fire again in the other profile
            m_gestureEngine.SuppressAllUntilRelease();
            m_sourcePressed.fill(false);
            m_sourceTouched.fill(false);
            m_wasCommandMode = inCommandMode;
            RebuildEffectiveBindings();
            ConfigureSemanticSuppression(inCommandMode);
        }

        auto& menuChecker = MenuChecker::GetSingleton();
        const bool regularMenuOpen = IsMenuOpen();
        const bool quickContainerOpen = menuChecker.IsQuickContainerOpen();

        // Inside menus the game's own controls apply, so nothing is filtered there either
        if (regularMenuOpen != m_menuSuppressionPaused) {
            m_menuSuppressionPaused = regularMenuOpen;
            SemanticInputRouter::GetSingleton().SetSuppressionPaused(regularMenuOpen);
        }

        // Take All, second step: the transfer screen it opened is up
        if (m_takeAllPendingUntil != std::chrono::steady_clock::time_point{} && menuChecker.IsContainerOpen()) {
            if (now <= m_takeAllPendingUntil) {
                SemanticInputRouter::GetSingleton().QueuePulse(SemanticInputTarget::kUI, "XButton");
            }
            m_takeAllPendingUntil = {};
        }

        const GameBindings activeBindings = ActiveBindings(inCommandMode);
        const ActionBinding& pipboyActionBinding = activeBindings[static_cast<size_t>(GameAction::kPipboy)];

        const bool hasPipboyBindings =
            menuChecker.IsPipboyOpen() &&
            (pipboyActionBinding.IsRemapped() || HasMenuBindings(kContextPipboy | kContextPipboyInventory));

        const bool hasQuickContainerBindings =
            quickContainerOpen && HasMenuBindings(kContextQuickContainer);

        const bool favoritesOpen = menuChecker.IsFavoritesOpen();
        const bool hasFavoritesBindings =
            favoritesOpen && HasMenuBindings(kContextFavorites);
        if (!favoritesOpen) {
            m_favoritesSlot = kNoFavoritesSlot;
        }

        if (regularMenuOpen) {
            EndGrenadeGateLifecycle(now);

            // A remapped Pipboy binding stays live while the Pipboy is open
            const bool keepPipboyGesture =
                menuChecker.IsPipboyOpen() &&
                pipboyActionBinding.IsRemapped() &&
                pipboyActionBinding.source != InputSource::kDisabled;

            for (size_t i = 0; i < kGameCount; ++i) {
                if (!keepPipboyGesture || i != static_cast<size_t>(GameAction::kPipboy)) {
                    m_gestureEngine.SuppressUntilRelease(i);
                }
            }

            auto& semanticRouter = SemanticInputRouter::GetSingleton();
            semanticRouter.SetHeld(
                SemanticInputTarget::kPlayerControls, "PrimaryAttack", false);

            StripHeldAcrossMenu(isLeft, *state, layout);

            const uint64_t result = hasPipboyBindings || hasQuickContainerBindings || hasFavoritesBindings
                ? ProcessMenuState(isLeft, state)
                : 0xFFFFFFFFFFFFFFFF;
            m_menuHeldPressed[side] = state->ulButtonPressed;
            return result;
        }

        // The quick container sits over live gameplay. Its bindings take their inputs first,
        // and the gameplay bindings below see what is left.
        if (hasQuickContainerBindings) {
            ProcessMenuState(isLeft, state);
        } else {
            // Menu gesture slots only run while their menu is open
            for (size_t i = 0; i < kMenuCount; ++i) {
                m_gestureEngine.SuppressUntilRelease(kGameCount + i);
            }
        }

        // Store original state for reading input
        const vr::VRControllerState_t originalState = *state;
        const bool wandGripInstalled = WandGripActionGate::GetSingleton().IsInstalled();

        // Each hand's poll updates only that hand's inputs, so bindings can read across hands.
        // After the quick container's pass this reads what it left, and the latches stay as
        // that pass set them from the raw state.
        for (size_t sourceIndex = static_cast<size_t>(InputSource::kA); sourceIndex < kSourceCount; ++sourceIndex) {
            const auto source = static_cast<InputSource>(sourceIndex);
            const int hand = GetInputHand(source);
            if ((isLeft && hand == -1) || (!isLeft && hand == 1)) {
                m_sourcePressed[sourceIndex] = IsInputActive(source, isLeft, &originalState, InputMode::kPress, layout, !hasQuickContainerBindings);
                m_sourceTouched[sourceIndex] = IsInputActive(source, isLeft, &originalState, InputMode::kTouch, layout, !hasQuickContainerBindings);
            }
        }

        const auto shadowed = ComputeShadowedBindings(activeBindings);
        const InputSource primaryGrip = ResolveNativeSource(GetNativeBinding(GameAction::kReload));
        const bool grenadeNative = activeBindings[static_cast<size_t>(GameAction::kGrenade)].source == InputSource::kDefault;
        const bool reloadNative = activeBindings[static_cast<size_t>(GameAction::kReload)].source == InputSource::kDefault;

        StateEdit edit;

        // Process each action
        for (size_t i = 0; i < kGameCount; ++i) {
            const auto action = static_cast<GameAction>(i);
            const ActionBinding& binding = activeBindings[i];

            if (!binding.IsRemapped() || !IsActionContextActive(action)) {
                m_gestureEngine.Reset(i);
                continue;
            }

            const auto* actionDescriptor = FindActionDescriptor(DescriptorActionKind::kGame, static_cast<std::uint8_t>(i));
            const NativeBinding native = GetNativeBinding(action);
            const OutputType nativeOutput = ResolveNativeOutput(native);
            const bool privateHeisenbergAction = m_privateHeisenbergStateEnabled && native.delivery == Delivery::kHeisenberg;
            const bool actionLevelWandGrip = wandGripInstalled && native.delivery == Delivery::kGripGate;
            const auto semanticRoute = native.delivery == Delivery::kRouter ? GetSemanticRoute(action) : std::nullopt;

            // The Grab bindings name a hand, not a wand
            const OutputType grabOutput = native.delivery == Delivery::kHeisenberg && actionDescriptor
                ? static_cast<OutputType>(actionDescriptor->defaultOutput)
                : OutputType::kNone;

            // Strip the game's own control for this action
            OutputType strippedNative = OutputType::kNone;
            if (native.delivery == Delivery::kPhysical) {
                strippedNative = nativeOutput;
            } else if (native.delivery == Delivery::kGripGate && !wandGripInstalled) {
                strippedNative = nativeOutput;
            } else if (native.delivery == Delivery::kHeisenberg && !privateHeisenbergAction) {
                strippedNative = grabOutput;
            } else if (native.delivery == Delivery::kOpenFavorites && native.control != NativeControl::kNone) {
                strippedNative = nativeOutput;
            }

            // The quick container navigates and takes with these same controls, as it always did
            if (strippedNative != OutputType::kNone && !quickContainerOpen &&
                GetOutputHand(strippedNative) == (isLeft ? -1 : 1)) {
                StripNativeOutput(strippedNative, layout, edit);
            }

            // A binding another one wins over still moved its action off the native control
            if (shadowed[i]) {
                m_gestureEngine.SuppressUntilRelease(i);
                continue;
            }

            if (binding.source == InputSource::kDisabled) {
                continue;
            }

            const OutputType output = binding.output != OutputType::kNone
                ? binding.output
                : native.delivery == Delivery::kHeisenberg ? grabOutput : nativeOutput;

            // Determine which hands the input and output belong to
            const int inputHand = GetInputHand(binding.source);
            const int outputHand = GetOutputHand(output);
            const bool inputOnThisHand = (isLeft && inputHand == -1) || (!isLeft && inputHand == 1);
            const bool outputOnThisHand = (isLeft && outputHand == -1) || (!isLeft && outputHand == 1);

            // Touch mode reads ulButtonTouched, everything else ulButtonPressed
            bool physicalDown = binding.mode == InputMode::kTouch
                ? m_sourceTouched[static_cast<size_t>(binding.source)]
                : m_sourcePressed[static_cast<size_t>(binding.source)];

            const bool modifierDown = !binding.HasModifier() || m_sourcePressed[static_cast<size_t>(binding.modifier)];

            // A combo on the same control owns it while its modifier is held, and a control that
            // is a combo's modifier keeps its own binding until it is released unused
            bool modifierOfCombo = false;
            for (size_t j = 0; j < kGameCount; ++j) {
                const ActionBinding& other = activeBindings[j];
                if (j == i || !other.IsRemapped() || other.source == InputSource::kDisabled || !other.HasModifier() ||
                    shadowed[j] || !IsActionContextActive(static_cast<GameAction>(j))) {
                    continue;
                }
                if (!binding.HasModifier() && other.source == binding.source &&
                    m_sourcePressed[static_cast<size_t>(other.modifier)]) {
                    physicalDown = false;
                }
                if (other.modifier == binding.source) {
                    modifierOfCombo = true;
                }
            }

            const bool keepsNativeGrenadeSibling =
                action == GameAction::kReload &&
                binding.mode == InputMode::kPress &&
                !binding.HasModifier() &&
                binding.source == primaryGrip &&
                grenadeNative;

            auto deferPressThreshold = GetHoldSiblingThreshold(action, binding, activeBindings);

            if (keepsNativeGrenadeSibling &&
                (!deferPressThreshold || kNativeGrenadeHoldTime < *deferPressThreshold)) {
                deferPressThreshold = kNativeGrenadeHoldTime;
            }
            // Only a one-shot action can wait for the release; a held one would lose its hold
            if (modifierOfCombo && binding.mode == InputMode::kPress && !deferPressThreshold &&
                MakeGestureConfig(action, binding, std::nullopt).behavior == GestureBehavior::kPulse) {
                deferPressThreshold = kModifierTapWindow;
            }

            GestureConfig gestureConfig = MakeGestureConfig(action, binding, deferPressThreshold);

            GestureSnapshot gesture;
            if (inputOnThisHand) {
                gesture = m_gestureEngine.Observe(i, physicalDown, modifierDown, gestureConfig, now);
            } else {
                gesture = m_gestureEngine.Snapshot(i, gestureConfig);
            }

            const bool activatedNow = inputOnThisHand && m_gestureEngine.TakeActivation(i);

            if (activatedNow && InputTrace::Active()) {
                spdlog::info("[Trace] {} fired from {}{}{} -> {} ({})",
                    GetActionName(action),
                    binding.HasModifier() ? GetInputSourceName(binding.modifier) : "",
                    binding.HasModifier() ? "+" : "",
                    GetInputSourceName(binding.source),
                    output != OutputType::kNone ? GetOutputTypeName(output) : "-",
                    DeliveryName(native.delivery));
            }

            // A combo that fired used up its modifier, whose own press must not follow on release
            if (activatedNow && binding.HasModifier()) {
                for (size_t j = 0; j < kGameCount; ++j) {
                    const ActionBinding& other = activeBindings[j];
                    if (j != i && other.IsRemapped() && !other.HasModifier() && other.source == binding.modifier) {
                        m_gestureEngine.CancelPending(j);
                    }
                }
            }

            // A Hold let go early gives its control back to the game for a moment
            if (inputOnThisHand && m_gestureEngine.TakeShortRelease(i) && m_replaySource[i] != InputSource::kDefault) {
                m_replayUntil[static_cast<size_t>(m_replaySource[i])] = now + kNativeTapReplay;
            }

            // The sibling still uses the native wand grip, so the game has to keep seeing it
            const bool preserveNativeWandGripSibling =
                wandGripInstalled &&
                !binding.HasModifier() &&
                binding.source == primaryGrip &&
                ((action == GameAction::kReload && grenadeNative) || (action == GameAction::kGrenade && reloadNative));

            if (inputOnThisHand && gesture.consumeSource && !preserveNativeWandGripSibling) {
                StripInputSource(binding.source, isLeft, originalState, binding.mode, layout, edit);
            }

            if (binding.HasModifier() && gesture.consumeModifier) {
                const int modifierHand = GetInputHand(binding.modifier);
                if ((isLeft && modifierHand == -1) || (!isLeft && modifierHand == 1)) {
                    StripInputSource(binding.modifier, isLeft, originalState, InputMode::kPress, layout, edit);
                }
            }

            bool shouldInject = false;
            const bool sharedGripPair =
                !wandGripInstalled && IsSharedReloadGrenadePair(action, binding, activeBindings);

            if (actionLevelWandGrip) {
                if (action == GameAction::kReload) {
                    if (inputOnThisHand && m_gestureEngine.TakePulse(i)) {
                        if (WandGripActionGate::GetSingleton().QueueReloadPress(0.05f) &&
                            activatedNow && m_hapticConfirmation) {
                            VRInputHook::GetSingleton().FireHapticPulse(isLeft, 1500);
                        }
                    }
                } else if (action == GameAction::kGrenade && inputOnThisHand) {
                    // The grenade follows the held gesture, not the pulse
                    m_gestureEngine.TakePulse(i);

                    const bool nativeHoldActivated = UpdateGrenadeGateLifecycle(gesture.gestureDown, now);
                    if ((activatedNow || nativeHoldActivated) && m_hapticConfirmation) {
                        VRInputHook::GetSingleton().FireHapticPulse(isLeft, 1500);
                    }
                }
                continue;
            }

            // Heisenberg reads this binding from its private state
            if (privateHeisenbergAction) {
                continue;
            }

            // Released on the frame a hold or deferred press fired: one pulse instead of a held output
            bool oneFrameContinuousPulse = false;
            if (semanticRoute) {
                if (gestureConfig.behavior == GestureBehavior::kPulse) {
                    shouldInject = inputOnThisHand && m_gestureEngine.TakePulse(i);
                } else if (gestureConfig.behavior == GestureBehavior::kContinuous) {
                    oneFrameContinuousPulse = inputOnThisHand && m_gestureEngine.TakePulse(i);
                    shouldInject = inputOnThisHand && (gesture.active || oneFrameContinuousPulse);
                } else {
                    shouldInject = inputOnThisHand && gesture.active;
                }
            } else if (action == GameAction::kFlashlight) {
                // The game times the hold itself, so it sees the gesture for as long as it is down
                shouldInject = outputOnThisHand && gesture.gestureDown;
                if (outputOnThisHand) {
                    m_gestureEngine.TakePulse(i);
                }
            } else if (sharedGripPair) {
                // One grip output for both, so only reload forwards the physical gesture
                shouldInject = action == GameAction::kReload && outputOnThisHand && gesture.gestureDown;
            } else if (gestureConfig.behavior == GestureBehavior::kPulse) {
                if (output == OutputType::kNone || native.delivery != Delivery::kPhysical ? inputOnThisHand : outputOnThisHand) {
                    shouldInject = m_gestureEngine.TakePulse(i);
                }
            } else if (gestureConfig.behavior == GestureBehavior::kContinuous) {
                oneFrameContinuousPulse = outputOnThisHand && m_gestureEngine.TakePulse(i);
                shouldInject = outputOnThisHand && (gesture.active || oneFrameContinuousPulse);
            } else {
                shouldInject = outputOnThisHand && gesture.active;
                if (outputOnThisHand) {
                    m_gestureEngine.TakePulse(i);
                }
            }

            // Sprint is a toggle on each click of its control in VR, so send one click when what
            // the binding wants changes, and only if the game is not already there. Comparing on
            // changes alone lets the game cancel a sprint without the binding fighting it.
            if (action == GameAction::kSprint) {
                shouldInject = false;
                if (outputOnThisHand) {
                    m_gestureEngine.TakePulse(i);
                    const bool wanted = gesture.active;
                    if (wanted != m_sprintToggleActive) {
                        m_sprintToggleActive = wanted;
                        shouldInject = wanted != PlayerWantsToSprint();
                    }
                }
            }

            if (semanticRoute) {
                auto& router = SemanticInputRouter::GetSingleton();
                if (gestureConfig.behavior == GestureBehavior::kPulse) {
                    if (shouldInject) {
                        if (action == GameAction::kReadyWeaponNative) {
                            DispatchReadyWeaponOrHolster(*semanticRoute);
                        } else {
                            router.QueuePulse(
                                semanticRoute->target,
                                semanticRoute->eventName);
                        }
                    }
                } else if (inputOnThisHand) {
                    router.SetHeld(
                        semanticRoute->target,
                        semanticRoute->eventName,
                        gesture.active);

                    if (gestureConfig.behavior == GestureBehavior::kContinuous && oneFrameContinuousPulse) {
                        router.QueuePulse(
                            semanticRoute->target,
                            semanticRoute->eventName);
                    }
                }

                if (gestureConfig.behavior == GestureBehavior::kToggle && inputOnThisHand) {
                    m_gestureEngine.TakePulse(i);
                }

                if (activatedNow && m_hapticConfirmation) {
                    VRInputHook::GetSingleton().FireHapticPulse(isLeft, 1500);
                }
                continue;
            }

            // Actions done through game functions
            if (action == GameAction::kFillBottle && shouldInject && !IsPlayerNearWater()) {
                shouldInject = false;
            }
            if (action == GameAction::kDrawWeapon && shouldInject) {
                if (const auto* tasks = F4SE::GetTaskInterface()) {
                    tasks->AddTask([]() { ToggleWeaponDraw(); });
                }
                shouldInject = false;
            } else if (action == GameAction::kEquipUnarmed && shouldInject) {
                if (const auto* tasks = F4SE::GetTaskInterface()) {
                    tasks->AddTask([]() { UnequipCurrentWeapon(); });
                }
                shouldInject = false;
            } else if (action == GameAction::kPAExit && shouldInject) {
                if (const auto* tasks = F4SE::GetTaskInterface()) {
                    tasks->AddTask([]() { ExitPowerArmor(); });
                }
                shouldInject = false;
            } else if (native.delivery == Delivery::kOpenFavorites && shouldInject) {
                if (const auto* tasks = F4SE::GetTaskInterface()) {
                    tasks->AddTask([]() { OpenFavoritesMenu(); });
                }
                shouldInject = false;
            } else if (native.delivery == Delivery::kUnsupported) {
                shouldInject = false;
            }

            // A physical pulse stays down for a few polls, so every game read of the state sees it
            const bool pulseLike = gestureConfig.behavior == GestureBehavior::kPulse || action == GameAction::kSprint;
            if (shouldInject && pulseLike) {
                m_pulseUntil[i] = now + kMinimumPulse;
            }
            const bool pulseHeld = pulseLike && outputOnThisHand && now < m_pulseUntil[i];

            if ((shouldInject || pulseHeld) && output != OutputType::kNone && outputOnThisHand) {
                ApplyOutput(output, layout, edit);
            }

            if (activatedNow && m_hapticConfirmation) {
                VRInputHook::GetSingleton().FireHapticPulse(isLeft, 1500);
            }
        }

        // Short taps given back to the game's own control
        for (size_t sourceIndex = static_cast<size_t>(InputSource::kA); sourceIndex < kSourceCount; ++sourceIndex) {
            const auto source = static_cast<InputSource>(sourceIndex);
            const int hand = GetInputHand(source);
            if (((isLeft && hand == -1) || (!isLeft && hand == 1)) && now < m_replayUntil[sourceIndex]) {
                ApplyOutput(OutputOfSource(source), layout, edit);
            }
        }

        // Held since a menu: left as the game saw it until let go
        auto& menuHeld = m_menuHeldPressed[side];
        menuHeld &= originalState.ulButtonPressed;
        if (menuHeld != 0) {
            edit.stripPressed &= ~menuHeld;
            edit.stripTouched &= ~menuHeld;
            if ((menuHeld & VRButtonMask::kTrigger) != 0) {
                edit.stripTriggerAxis = false;
            }
            if ((menuHeld & (VRButtonMask::kGrip | layout.GripAxisButton())) != 0) {
                edit.stripGripAxis = false;
            }
        }

        auto& heldStrip = m_heldStrip[side];
        heldStrip.pressed = edit.stripPressed & originalState.ulButtonPressed;
        heldStrip.touched = edit.stripTouched & originalState.ulButtonTouched;
        heldStrip.triggerAxis = edit.stripTriggerAxis && layout.triggerAxis >= 0 &&
            originalState.rAxis[layout.triggerAxis].x >= kHeldStripAxisThreshold;
        heldStrip.gripAxis = edit.stripGripAxis && layout.gripAxis >= 0 &&
            originalState.rAxis[layout.gripAxis].x >= kHeldStripAxisThreshold;

        CommitStateEdit(edit, layout, state);
        return 0xFFFFFFFFFFFFFFFF;
    }

    // Grab bindings, for the state Heisenberg reads through the private bridge consumer.
    // The gestures themselves are observed on the game poll.
    uint64_t InputRemapper::ProcessHeisenbergControllerState(bool isLeft, vr::VRControllerState_t* state)
    {
        if (!state) {
            return 0xFFFFFFFFFFFFFFFF;
        }

        std::shared_lock settingsLock(m_settingsMutex);
        std::scoped_lock runtimeLock(m_runtimeMutex);
        if (!m_enabled || !m_privateHeisenbergStateEnabled) {
            return 0xFFFFFFFFFFFFFFFF;
        }

        const GameBindings activeBindings = ActiveBindings(m_commandModeEnabled && IsCompanionCommandMode());
        const ControllerLayout layout = ControllerLayouts::GetSingleton().Get(isLeft);
        const uint64_t gripBits = VRButtonMask::kGrip | layout.GripAxisButton();

        const bool menuOpen = IsMenuOpen();
        const auto processGrab = [&](GameAction action, bool actionIsLeft) {
            const auto index = static_cast<size_t>(action);
            const ActionBinding& binding = activeBindings[index];
            if (!binding.IsRemapped()) {
                return;
            }

            // A Grab binding only acts on the hand it grabs with
            if (isLeft != actionIsLeft) {
                return;
            }

            // Heisenberg only ever sees the grip this binding produces
            state->ulButtonPressed &= ~gripBits;
            state->ulButtonTouched &= ~gripBits;
            if (layout.gripAxis >= 0) {
                state->rAxis[layout.gripAxis].x = 0.0f;
            }
            if (binding.source == InputSource::kDisabled || menuOpen) {
                return;
            }

            const auto deferPressThreshold = GetHoldSiblingThreshold(action, binding, activeBindings);
            const GestureConfig config = MakeGestureConfig(action, binding, deferPressThreshold);

            const GestureSnapshot gesture = m_gestureEngine.Snapshot(index, config);
            if (gesture.active || m_gestureEngine.TakePulse(index)) {
                state->ulButtonPressed |= gripBits;
                state->ulButtonTouched |= gripBits;
                if (layout.gripAxis >= 0) {
                    state->rAxis[layout.gripAxis].x = 1.0f;
                }
            }
        };

        processGrab(GameAction::kGrabLeft, true);
        processGrab(GameAction::kGrabRight, false);
        return 0xFFFFFFFFFFFFFFFF;
    }

    // Heisenberg's own poll: rawState is what it read, interactionState what it will act on
    bool InputRemapper::ProcessHeisenbergInteractionState(bool isLeft, const vr::VRControllerState_t* rawState,
                                                          vr::VRControllerState_t* interactionState)
    {
        if (!rawState || !interactionState) {
            return false;
        }

        std::shared_lock settingsLock(m_settingsMutex);
        std::scoped_lock runtimeLock(m_runtimeMutex);
        if (!m_enabled || !m_privateHeisenbergStateEnabled) {
            return false;
        }

        const ControllerLayout layout = ControllerLayouts::GetSingleton().Get(isLeft);
        const uint64_t gripBits = VRButtonMask::kGrip | layout.GripAxisButton();

        // Read without moving the latches of the game's own poll
        for (size_t sourceIndex = static_cast<size_t>(InputSource::kA); sourceIndex < kSourceCount; ++sourceIndex) {
            const auto source = static_cast<InputSource>(sourceIndex);
            const int hand = GetInputHand(source);
            if ((isLeft && hand == -1) || (!isLeft && hand == 1)) {
                m_heisenbergSourcePressed[sourceIndex] = IsInputActive(source, isLeft, rawState, InputMode::kPress, layout, false);
                m_heisenbergSourceTouched[sourceIndex] = IsInputActive(source, isLeft, rawState, InputMode::kTouch, layout, false);
            }
        }

        const GameBindings activeBindings = ActiveBindings(m_commandModeEnabled && IsCompanionCommandMode());
        const auto now = std::chrono::steady_clock::now();

        // Both grabs advance on either hand's poll, each from the hand its input is on
        for (GameAction observedAction : { GameAction::kGrabLeft, GameAction::kGrabRight }) {
            const auto observedIndex = static_cast<size_t>(observedAction);
            const ActionBinding& observedBinding = activeBindings[observedIndex];

            if (!observedBinding.IsRemapped() || observedBinding.source == InputSource::kDisabled) {
                m_heisenbergGestureEngine.Reset(observedIndex);
                continue;
            }

            const int sourceHand = GetInputHand(observedBinding.source);
            if (!((isLeft && sourceHand == -1) || (!isLeft && sourceHand == 1))) {
                continue;
            }

            const bool physicalDown = observedBinding.mode == InputMode::kTouch
                ? m_heisenbergSourceTouched[static_cast<size_t>(observedBinding.source)]
                : m_heisenbergSourcePressed[static_cast<size_t>(observedBinding.source)];
            const bool modifierDown =
                !observedBinding.HasModifier() ||
                m_heisenbergSourcePressed[static_cast<size_t>(observedBinding.modifier)];

            const auto deferPressThreshold = GetHoldSiblingThreshold(observedAction, observedBinding, activeBindings);
            const GestureConfig config = MakeGestureConfig(observedAction, observedBinding, deferPressThreshold);
            m_heisenbergGestureEngine.Observe(observedIndex, physicalDown, modifierDown, config, now);
        }

        const GameAction targetAction = isLeft ? GameAction::kGrabLeft : GameAction::kGrabRight;
        const auto targetIndex = static_cast<size_t>(targetAction);
        const ActionBinding& targetBinding = activeBindings[targetIndex];
        if (!targetBinding.IsRemapped()) {
            return false;
        }

        // Heisenberg only ever sees the grip this binding produces
        interactionState->ulButtonPressed &= ~gripBits;
        interactionState->ulButtonTouched &= ~gripBits;
        if (layout.gripAxis >= 0) {
            interactionState->rAxis[layout.gripAxis].x = 0.0f;
        }
        if (targetBinding.source == InputSource::kDisabled) {
            return true;
        }

        const auto deferPressThreshold = GetHoldSiblingThreshold(targetAction, targetBinding, activeBindings);
        const GestureConfig config = MakeGestureConfig(targetAction, targetBinding, deferPressThreshold);

        const GestureSnapshot gesture = m_heisenbergGestureEngine.Snapshot(targetIndex, config);
        if (gesture.active || m_heisenbergGestureEngine.TakePulse(targetIndex)) {
            interactionState->ulButtonPressed |= gripBits;
            interactionState->ulButtonTouched |= gripBits;
            if (layout.gripAxis >= 0) {
                interactionState->rAxis[layout.gripAxis].x = 1.0f;
            }
        }

        return true;
    }

    void InputRemapper::SetPrivateHeisenbergStateEnabled(bool enabled)
    {
        std::unique_lock settingsLock(m_settingsMutex);
        std::scoped_lock runtimeLock(m_runtimeMutex);
        m_privateHeisenbergStateEnabled = enabled;
        m_gestureEngine.Reset(static_cast<size_t>(GameAction::kGrabLeft));
        m_gestureEngine.Reset(static_cast<size_t>(GameAction::kGrabRight));
        m_heisenbergGestureEngine.Reset();
        m_heisenbergSourcePressed.fill(false);
        m_heisenbergSourceTouched.fill(false);
    }

    bool InputRemapper::IsInputActive(InputSource source, bool isLeft,
                                      const vr::VRControllerState_t* state,
                                      InputMode mode,
                                      const ControllerLayout& layout,
                                      bool updateLatches)
    {
        if (source == InputSource::kDefault || source == InputSource::kDisabled || !state) {
            return false;
        }

        // Each source belongs to one hand
        const int inputHand = GetInputHand(source);
        if ((inputHand == -1) != isLeft) {
            return false;
        }

        const bool useTouch = mode == InputMode::kTouch;
        const std::size_t side = isLeft ? 0 : 1;
        const uint64_t pressed = state->ulButtonPressed;
        const uint64_t touched = state->ulButtonTouched;
        const auto axisOf = [state](int axis) {
            return axis >= 0 && axis < kAxisCount ? state->rAxis[axis] : vr::VRControllerAxis_t{};
        };

        switch (source) {
            case InputSource::kA:
            case InputSource::kX: {
                if (useTouch) {
                    return (touched & VRButtonMask::kA) != 0;
                }
                // Some bindings report a face button as the trigger bit with the trigger at rest
                const bool direct = (pressed & VRButtonMask::kA) != 0;
                const bool phantom = layout.faceButtonSetsTriggerBit &&
                    (pressed & VRButtonMask::kTrigger) != 0 &&
                    axisOf(layout.triggerAxis).x < 0.1f;
                return direct || phantom;
            }

            case InputSource::kB:
            case InputSource::kY:
                return ((useTouch ? touched : pressed) & VRButtonMask::kMenu) != 0;

            case InputSource::kRightThumbstickClick:
            case InputSource::kLeftThumbstickClick:
                return ((useTouch ? touched : pressed) & layout.StickButton()) != 0;

            // Grips report a bit, and on controllers with a grip axis a squeeze as well
            case InputSource::kLeftGrip:
            case InputSource::kRightGrip: {
                const uint64_t bits = VRButtonMask::kGrip | layout.GripAxisButton();
                const float axis = layout.gripAxis >= 0 ? axisOf(layout.gripAxis).x : 0.0f;
                if (useTouch) {
                    return (touched & bits) != 0 || axis > 0.2f;
                }
                const bool analog = layout.gripAxis >= 0 && IsGripPressLatched(m_gripLatched[side], axis);
                if (updateLatches) {
                    m_gripLatched[side] = analog;
                }
                return (pressed & bits) != 0 || analog;
            }

            case InputSource::kLeftTrigger:
            case InputSource::kRightTrigger: {
                const float axis = axisOf(layout.triggerAxis).x;
                if (useTouch) {
                    return (touched & VRButtonMask::kTrigger) != 0 || axis > 0.1f;
                }
                const bool down = IsTriggerPressLatched(m_triggerLatched[side], (pressed & VRButtonMask::kTrigger) != 0, axis);
                if (updateLatches) {
                    m_triggerLatched[side] = down;
                }
                return down;
            }

            // Stick directions read the controller's stick, which is the pad on Vive and Index
            case InputSource::kRightThumbstickUp:
            case InputSource::kRightThumbstickDown:
            case InputSource::kRightThumbstickLeft:
            case InputSource::kRightThumbstickRight:
            case InputSource::kLeftThumbstickUp:
            case InputSource::kLeftThumbstickDown:
            case InputSource::kLeftThumbstickLeft:
            case InputSource::kLeftThumbstickRight: {
                const auto value = axisOf(layout.stickAxis);
                // A pad reports a position only while touched. For Touch mode the thumb has to be
                // on the stick and pushing that way, a touch alone would fire all four.
                if ((useTouch || layout.StickIsTrackPad()) && (touched & layout.StickButton()) == 0) {
                    if (updateLatches && !useTouch) {
                        m_directionLatched[static_cast<size_t>(source)] = false;
                    }
                    return false;
                }
                return IsDirectionActive(source, value.x, value.y, updateLatches && !useTouch);
            }

            case InputSource::kRightPadClick:
            case InputSource::kLeftPadClick:
                return layout.padAxis >= 0 && ((useTouch ? touched : pressed) & layout.PadButton()) != 0;

            // A press in that part of the pad, or with Touch a finger resting there
            case InputSource::kRightPadUp:
            case InputSource::kRightPadDown:
            case InputSource::kRightPadLeft:
            case InputSource::kRightPadRight:
            case InputSource::kLeftPadUp:
            case InputSource::kLeftPadDown:
            case InputSource::kLeftPadLeft:
            case InputSource::kLeftPadRight: {
                if (layout.padAxis < 0) {
                    return false;
                }
                const bool engaged = ((useTouch ? touched : pressed) & layout.PadButton()) != 0;
                if (!engaged) {
                    if (updateLatches && !useTouch) {
                        m_directionLatched[static_cast<size_t>(source)] = false;
                    }
                    return false;
                }
                const auto value = axisOf(layout.padAxis);
                return IsDirectionActive(source, value.x, value.y, updateLatches && !useTouch);
            }

            default:
                return false;
        }
    }

    bool InputRemapper::IsDirectionActive(InputSource source, float x, float y, bool updateLatch)
    {
        using DirectionPolicy::Direction;

        Direction direction;
        switch (source) {
            case InputSource::kRightThumbstickUp:
            case InputSource::kLeftThumbstickUp:
            case InputSource::kRightPadUp:
            case InputSource::kLeftPadUp:
                direction = Direction::kUp;
                break;
            case InputSource::kRightThumbstickDown:
            case InputSource::kLeftThumbstickDown:
            case InputSource::kRightPadDown:
            case InputSource::kLeftPadDown:
                direction = Direction::kDown;
                break;
            case InputSource::kRightThumbstickLeft:
            case InputSource::kLeftThumbstickLeft:
            case InputSource::kRightPadLeft:
            case InputSource::kLeftPadLeft:
                direction = Direction::kLeft;
                break;
            case InputSource::kRightThumbstickRight:
            case InputSource::kLeftThumbstickRight:
            case InputSource::kRightPadRight:
            case InputSource::kLeftPadRight:
                direction = Direction::kRight;
                break;
            default:
                return false;
        }

        auto& latched = m_directionLatched[static_cast<size_t>(source)];
        const bool active = DirectionPolicy::IsActive(latched, direction, x, y);
        if (updateLatch) {
            latched = active;
        }
        return active;
    }

    std::optional<std::chrono::milliseconds> InputRemapper::GetHoldSiblingThreshold(
        GameAction action,
        const ActionBinding& binding,
        const std::array<ActionBinding, static_cast<size_t>(GameAction::kCount)>& bindings) const
    {
        if (binding.mode != InputMode::kPress) {
            return std::nullopt;
        }

        std::optional<std::chrono::milliseconds> threshold;
        for (size_t i = 0; i < bindings.size(); ++i) {
            if (i == static_cast<size_t>(action)) {
                continue;
            }

            if (!IsActionContextActive(static_cast<GameAction>(i))) {
                continue;
            }

            if (!bindings[i].IsRemapped() || bindings[i].source == InputSource::kDisabled) {
                continue;
            }

            if (bindings[i].source != binding.source ||
                bindings[i].modifier != binding.modifier ||
                bindings[i].mode != InputMode::kHold) {
                continue;
            }

            const std::chrono::milliseconds siblingHoldTime = static_cast<GameAction>(i) == GameAction::kGrenade
                ? kNativeGrenadeHoldTime
                : std::chrono::milliseconds(std::max(1, static_cast<int>(m_holdTime * 1000.0f)));

            if (!threshold || siblingHoldTime < *threshold) {
                threshold = siblingHoldTime;
            }
        }

        return threshold;
    }

    bool InputRemapper::IsSharedReloadGrenadePair(
        GameAction action,
        const ActionBinding& binding,
        const std::array<ActionBinding, static_cast<size_t>(GameAction::kCount)>& bindings) const
    {
        if (action != GameAction::kReload && action != GameAction::kGrenade) {
            return false;
        }

        const GameAction siblingAction = action == GameAction::kReload ? GameAction::kGrenade : GameAction::kReload;
        const ActionBinding& sibling = bindings[static_cast<size_t>(siblingAction)];
        if (!binding.IsRemapped() || !sibling.IsRemapped() ||
            binding.source == InputSource::kDisabled || sibling.source == InputSource::kDisabled) {
            return false;
        }

        const bool reloadPressGrenadeHold =
            (action == GameAction::kReload && binding.mode == InputMode::kPress && sibling.mode == InputMode::kHold) ||
            (action == GameAction::kGrenade && binding.mode == InputMode::kHold && sibling.mode == InputMode::kPress);

        // Both on the primary grip, their own control, unless one was given another output
        return reloadPressGrenadeHold &&
            binding.source == sibling.source &&
            binding.modifier == sibling.modifier &&
            binding.output == sibling.output;
    }

    GestureConfig InputRemapper::MakeGestureConfig(
        GameAction action,
        const ActionBinding& binding,
        std::optional<std::chrono::milliseconds> holdSiblingThreshold) const
    {
        GestureConfig config;

        switch (binding.mode) {
            case InputMode::kHold:
                config.mode = GestureMode::kHold;
                break;
            case InputMode::kTouch:
                config.mode = GestureMode::kTouch;
                break;
            case InputMode::kPress:
            default:
                config.mode = GestureMode::kPress;
                break;
        }

        switch (binding.consumption) {
            case ConsumptionPolicy::kExclusive:
                config.consumption = GestureConsumption::kExclusive;
                break;
            case ConsumptionPolicy::kPassthrough:
                config.consumption = GestureConsumption::kPassthrough;
                break;
            case ConsumptionPolicy::kOnActivation:
                config.consumption = GestureConsumption::kOnActivation;
                break;
            case ConsumptionPolicy::kSmart:
            default:
                config.consumption = GestureConsumption::kSmart;
                break;
        }

        config.holdTime = std::chrono::milliseconds(std::max(1, static_cast<int>(m_holdTime * 1000.0f)));
        if (action == GameAction::kGrenade) {
            config.holdTime = kNativeGrenadeHoldTime;
        }

        if (binding.mode == InputMode::kPress && holdSiblingThreshold) {
            config.holdTime = *holdSiblingThreshold;
            config.deferPressForHoldSibling = true;
        }

        const auto* descriptor = FindActionDescriptor(DescriptorActionKind::kGame, static_cast<std::uint8_t>(action));
        if (descriptor && descriptor->behavior == DescriptorBehavior::kToggle) {
            config.behavior = binding.mode == InputMode::kPress
                ? GestureBehavior::kToggle
                : GestureBehavior::kContinuous;
        } else if (descriptor && (descriptor->behavior == DescriptorBehavior::kContinuous ||
                                  descriptor->behavior == DescriptorBehavior::kPhysicalGrab)) {
            config.behavior = GestureBehavior::kContinuous;
        } else {
            config.behavior = GestureBehavior::kPulse;
        }

        return config;
    }

    bool InputRemapper::IsActionContextActive(GameAction action) const
    {
        const auto* descriptor = FindActionDescriptor(DescriptorActionKind::kGame, static_cast<std::uint8_t>(action));
        if (!descriptor) {
            return false;
        }

        auto& menuChecker = MenuChecker::GetSingleton();

        if ((descriptor->contextMask & kContextVats) != 0 && (descriptor->contextMask & kContextGameplay) == 0) {
            return menuChecker.IsVATSOpen();
        }

        if ((descriptor->contextMask & kContextPowerArmor) != 0 && (descriptor->contextMask & kContextGameplay) == 0) {
            return IsPlayerInPowerArmor();
        }

        return true;
    }

    void InputRemapper::ConfigureSemanticSuppression(bool commandMode)
    {
        auto& router = SemanticInputRouter::GetSingleton();
        const GameBindings bindings = ActiveBindings(commandMode);

        const auto routedAndRemapped = [&](GameAction action) {
            return GetNativeBinding(action).delivery == Delivery::kRouter &&
                bindings[static_cast<size_t>(action)].IsRemapped();
        };

        for (size_t i = 0; i < bindings.size(); ++i) {
            const auto action = static_cast<GameAction>(i);
            const auto route = GetSemanticRoute(action);
            if (!route) {
                continue;
            }

            // Only an action that goes out as a named event needs its own named event blocked.
            // Attack, VATS and Activate stay in the event stream, ActionReceiverGate blocks them.
            const bool gated = action == GameAction::kAttack || action == GameAction::kVATS || action == GameAction::kActivate;
            router.ConfigureSuppression(route->target, route->eventName, !gated && routedAndRemapped(action));

            if (action == GameAction::kAttack) {
                router.SetHeld(route->target, route->eventName, false);
            }
        }

        for (size_t i = 0; i < m_menuBindings.size(); ++i) {
            const auto route = GetSemanticRoute(static_cast<MenuAction>(i));
            if (route) {
                router.ConfigureSuppression(route->target, route->eventName, m_menuBindings[i].IsRemapped());
            }
        }

        WandGripActionGate::GetSingleton().Configure(
            bindings[static_cast<size_t>(GameAction::kReload)].IsRemapped(),
            bindings[static_cast<size_t>(GameAction::kGrenade)].IsRemapped());
        ActionReceiverGate::GetSingleton().Configure(
            routedAndRemapped(GameAction::kAttack),
            routedAndRemapped(GameAction::kActivate),
            routedAndRemapped(GameAction::kVATS));

        // A remapped Draw/Holster or Unarmed takes the grip draw away, in the profile in use only
        WandGripActionGate::GetSingleton().SetBlockGripWeaponDraw(
            bindings[static_cast<size_t>(GameAction::kDrawWeapon)].IsRemapped() ||
            bindings[static_cast<size_t>(GameAction::kEquipUnarmed)].IsRemapped());
    }

    void InputRemapper::SetActionBinding(GameAction action, InputSource source, OutputType output, InputMode mode)
    {
        size_t idx = static_cast<size_t>(action);
        if (idx < m_bindings.size()) {
            m_bindings[idx].source = source;
            m_bindings[idx].output = output;
            m_bindings[idx].mode = mode;
        }
    }

    ActionBinding InputRemapper::GetActionBinding(GameAction action) const
    {
        size_t idx = static_cast<size_t>(action);
        if (idx < m_bindings.size()) {
            return m_bindings[idx];
        }
        return ActionBinding{};
    }

    bool InputRemapper::UpdateGrenadeGateLifecycle(bool held, std::chrono::steady_clock::time_point now)
    {
        if (!WandGripActionGate::GetSingleton().IsInstalled()) {
            m_grenadeGateDown = false;
            m_grenadeGateActivationConfirmed = false;
            return false;
        }

        if (held && !m_grenadeGateDown) {
            const bool queued = WandGripActionGate::GetSingleton().QueueGrenade(
                WandGripActionGate::GrenadePhase::kPressed, 0.0f);
            if (queued) {
                m_grenadeGateDown = true;
                m_grenadeGateActivationConfirmed = false;
                m_grenadeGateStartedAt = now;
                m_grenadeGateLastHeldAt = now;
            }
            return false;
        }

        if (held) {
            const auto elapsed = now - m_grenadeGateStartedAt;
            if (now - m_grenadeGateLastHeldAt >= kGrenadeHeldUpdateInterval) {
                const float heldSeconds = std::chrono::duration<float>(elapsed).count();
                WandGripActionGate::GetSingleton().QueueGrenade(WandGripActionGate::GrenadePhase::kHeld, heldSeconds);
                m_grenadeGateLastHeldAt = now;
            }

            // True once, on the frame the native grenade hold time is reached
            if (!m_grenadeGateActivationConfirmed && elapsed >= kNativeGrenadeHoldTime) {
                m_grenadeGateActivationConfirmed = true;
                return true;
            }
            return false;
        }

        if (m_grenadeGateDown) {
            EndGrenadeGateLifecycle(now);
        }
        return false;
    }

    void InputRemapper::EndGrenadeGateLifecycle(std::chrono::steady_clock::time_point now)
    {
        if (!m_grenadeGateDown) {
            return;
        }

        const float heldSeconds = std::chrono::duration<float>(now - m_grenadeGateStartedAt).count();
        WandGripActionGate::GetSingleton().QueueGrenade(WandGripActionGate::GrenadePhase::kReleased, std::max(0.0f, heldSeconds));

        m_grenadeGateDown = false;
        m_grenadeGateActivationConfirmed = false;
    }

    void InputRemapper::StripInputSource(InputSource source, bool isLeft, const vr::VRControllerState_t& state, InputMode signalMode,
                                         const ControllerLayout& layout, StateEdit& edit) const
    {
        (void)isLeft;
        uint64_t& signalMask = signalMode == InputMode::kTouch ? edit.stripTouched : edit.stripPressed;

        signalMask |= GetInputMask(source, layout);

        // The phantom trigger bit some bindings set for face buttons
        if ((source == InputSource::kA || source == InputSource::kX ||
             source == InputSource::kB || source == InputSource::kY) &&
            layout.faceButtonSetsTriggerBit && layout.triggerAxis >= 0 &&
            state.rAxis[layout.triggerAxis].x < 0.1f) {
            signalMask |= VRButtonMask::kTrigger;
        }

        // A touch only reserves the touched bit
        if (signalMode == InputMode::kTouch) {
            return;
        }

        switch (source) {
            case InputSource::kLeftTrigger:
            case InputSource::kRightTrigger:
                edit.stripTriggerAxis = true;
                break;
            case InputSource::kLeftGrip:
            case InputSource::kRightGrip:
                edit.stripGripAxis = true;
                break;
            case InputSource::kRightThumbstickUp:
            case InputSource::kLeftThumbstickUp:
                edit.stripStickUp = true;
                break;
            case InputSource::kRightThumbstickDown:
            case InputSource::kLeftThumbstickDown:
                edit.stripStickDown = true;
                break;
            case InputSource::kRightThumbstickLeft:
            case InputSource::kLeftThumbstickLeft:
                edit.stripStickLeft = true;
                break;
            case InputSource::kRightThumbstickRight:
            case InputSource::kLeftThumbstickRight:
                edit.stripStickRight = true;
                break;
            default:
                break;
        }
    }

    // The game's own control of an action that was remapped away, on the hand it belongs to
    void InputRemapper::StripNativeOutput(OutputType output, const ControllerLayout& layout, StateEdit& edit) const
    {
        const uint64_t mask = GetOutputButtonMask(output, layout);
        const bool padIsStick = layout.padAxis >= 0 && layout.padAxis == layout.stickAxis;

        switch (output) {
            case OutputType::kRightTriggerAxis:
            case OutputType::kLeftTriggerAxis:
            case OutputType::kButtonRightTrigger:
            case OutputType::kButtonLeftTrigger:
                edit.stripPressed |= VRButtonMask::kTrigger;
                edit.stripTouched |= VRButtonMask::kTrigger;
                edit.stripTriggerAxis = true;
                break;
            case OutputType::kButtonRightGrip:
            case OutputType::kButtonLeftGrip:
                edit.stripPressed |= mask;
                edit.stripTouched |= mask;
                edit.stripGripAxis = true;
                break;
            case OutputType::kRightStickUp:
            case OutputType::kLeftStickUp:
                edit.stripStickUp = true;
                break;
            case OutputType::kRightStickDown:
            case OutputType::kLeftStickDown:
                edit.stripStickDown = true;
                break;
            case OutputType::kRightStickLeft:
            case OutputType::kLeftStickLeft:
                edit.stripStickLeft = true;
                break;
            case OutputType::kRightStickRight:
            case OutputType::kLeftStickRight:
                edit.stripStickRight = true;
                break;

            // A click is the control. Touch stays: the stick's touch is the thumb resting, and
            // a pad moves on it.
            case OutputType::kButtonRightStickClick:
            case OutputType::kButtonLeftStickClick:
            case OutputType::kRightPadClick:
            case OutputType::kLeftPadClick:
            case OutputType::kRightPadPressLeft:
            case OutputType::kRightPadPressRight:
            case OutputType::kLeftPadPressLeft:
            case OutputType::kLeftPadPressRight:
                edit.stripPressed |= mask;
                break;

            // Movement on a pad: the position that way goes, where the pad is the stick axis
            case OutputType::kRightPadTouchUp:
            case OutputType::kLeftPadTouchUp:
                edit.stripStickUp |= padIsStick;
                break;
            case OutputType::kRightPadTouchDown:
            case OutputType::kLeftPadTouchDown:
                edit.stripStickDown |= padIsStick;
                break;
            case OutputType::kRightPadTouchLeft:
            case OutputType::kLeftPadTouchLeft:
                edit.stripStickLeft |= padIsStick;
                break;
            case OutputType::kRightPadTouchRight:
            case OutputType::kLeftPadTouchRight:
                edit.stripStickRight |= padIsStick;
                break;

            default:
                edit.stripPressed |= mask;
                edit.stripTouched |= mask;
                break;
        }
    }

    uint64_t InputRemapper::GetInputMask(InputSource source, const ControllerLayout& layout) const
    {
        // A/X only strip their own bit here. The phantom trigger bit is handled separately in
        // StripInputSource so a real trigger pull is not touched.
        switch (source) {
            case InputSource::kA:
            case InputSource::kX:
                return VRButtonMask::kA;
            case InputSource::kB:
            case InputSource::kY:
                return VRButtonMask::kMenu;
            case InputSource::kLeftGrip:
            case InputSource::kRightGrip:
                return VRButtonMask::kGrip | layout.GripAxisButton();
            case InputSource::kLeftTrigger:
            case InputSource::kRightTrigger:
                return VRButtonMask::kTrigger;
            case InputSource::kLeftThumbstickClick:
            case InputSource::kRightThumbstickClick:
                return layout.StickButton();
            case InputSource::kRightPadClick:
            case InputSource::kLeftPadClick:
            case InputSource::kRightPadUp:
            case InputSource::kRightPadDown:
            case InputSource::kRightPadLeft:
            case InputSource::kRightPadRight:
            case InputSource::kLeftPadUp:
            case InputSource::kLeftPadDown:
            case InputSource::kLeftPadLeft:
            case InputSource::kLeftPadRight:
                return layout.PadButton();
            // Stick directions have no bit, they use the axis
            default:
                return 0;
        }
    }

    int InputRemapper::GetInputHand(InputSource source) const
    {
        // Returns: -1 = left hand only, 1 = right hand only
        switch (source) {
            case InputSource::kX:
            case InputSource::kY:
            case InputSource::kLeftGrip:
            case InputSource::kLeftTrigger:
            case InputSource::kLeftThumbstickClick:
            case InputSource::kLeftThumbstickUp:
            case InputSource::kLeftThumbstickDown:
            case InputSource::kLeftThumbstickLeft:
            case InputSource::kLeftThumbstickRight:
            case InputSource::kLeftPadClick:
            case InputSource::kLeftPadUp:
            case InputSource::kLeftPadDown:
            case InputSource::kLeftPadLeft:
            case InputSource::kLeftPadRight:
                return -1;

            default:
                return 1;
        }
    }

    int InputRemapper::GetOutputHand(OutputType output) const
    {
        // Returns: -1 = left hand only, 1 = right hand only
        switch (output) {
            case OutputType::kButtonX:
            case OutputType::kButtonY:
            case OutputType::kButtonLeftGrip:
            case OutputType::kButtonLeftTrigger:
            case OutputType::kButtonLeftStickClick:
            case OutputType::kLeftTriggerAxis:
            case OutputType::kLeftStickUp:
            case OutputType::kLeftStickDown:
            case OutputType::kLeftStickLeft:
            case OutputType::kLeftStickRight:
            case OutputType::kLeftPadClick:
            case OutputType::kLeftPadTouchUp:
            case OutputType::kLeftPadTouchDown:
            case OutputType::kLeftPadTouchLeft:
            case OutputType::kLeftPadTouchRight:
            case OutputType::kLeftPadPressLeft:
            case OutputType::kLeftPadPressRight:
                return -1;

            default:
                return 1;
        }
    }

    uint64_t InputRemapper::GetOutputButtonMask(OutputType output, const ControllerLayout& layout) const
    {
        switch (output) {
            case OutputType::kButtonA:
            case OutputType::kButtonX:
                return VRButtonMask::kA;
            case OutputType::kButtonB:
            case OutputType::kButtonY:
                return VRButtonMask::kMenu;
            case OutputType::kButtonRightGrip:
            case OutputType::kButtonLeftGrip:
                return VRButtonMask::kGrip | layout.GripAxisButton();
            case OutputType::kButtonRightTrigger:
            case OutputType::kButtonLeftTrigger:
                return VRButtonMask::kTrigger;
            case OutputType::kButtonRightStickClick:
            case OutputType::kButtonLeftStickClick:
                return layout.StickButton();
            case OutputType::kRightPadClick:
            case OutputType::kLeftPadClick:
            case OutputType::kRightPadTouchUp:
            case OutputType::kRightPadTouchDown:
            case OutputType::kRightPadTouchLeft:
            case OutputType::kRightPadTouchRight:
            case OutputType::kLeftPadTouchUp:
            case OutputType::kLeftPadTouchDown:
            case OutputType::kLeftPadTouchLeft:
            case OutputType::kLeftPadTouchRight:
            case OutputType::kRightPadPressLeft:
            case OutputType::kRightPadPressRight:
            case OutputType::kLeftPadPressLeft:
            case OutputType::kLeftPadPressRight:
                return layout.padAxis >= 0 ? layout.PadButton() : layout.StickButton();
            default:
                return 0;
        }
    }

    void InputRemapper::ApplyOutput(OutputType output, const ControllerLayout& layout, StateEdit& edit) const
    {
        constexpr float kPadEdge = 0.85f;
        const uint64_t mask = GetOutputButtonMask(output, layout);
        const bool hasPad = layout.padAxis >= 0;

        // On a controller without a pad the stick stands in for it
        const auto padPosition = [&](float x, float y) {
            if (hasPad) {
                edit.setPad = true;
                edit.padX = x;
                edit.padY = y;
            } else {
                if (x != 0.0f) {
                    edit.setStickX = true;
                    edit.stickX = x;
                }
                if (y != 0.0f) {
                    edit.setStickY = true;
                    edit.stickY = y;
                }
            }
        };

        switch (output) {
            case OutputType::kButtonA:
            case OutputType::kButtonB:
            case OutputType::kButtonX:
            case OutputType::kButtonY:
            case OutputType::kButtonRightTrigger:
            case OutputType::kButtonLeftTrigger:
            case OutputType::kButtonRightStickClick:
            case OutputType::kButtonLeftStickClick:
                edit.addPressed |= mask;
                edit.addTouched |= mask;
                break;

            // Grips set the bit and, where the controller has one, the grip axis
            case OutputType::kButtonRightGrip:
            case OutputType::kButtonLeftGrip:
                edit.addPressed |= mask;
                edit.addTouched |= mask;
                edit.setGripAxis = layout.gripAxis >= 0;
                break;

            case OutputType::kRightTriggerAxis:
            case OutputType::kLeftTriggerAxis:
                edit.setTriggerAxis = true;
                edit.addPressed |= VRButtonMask::kTrigger;
                edit.addTouched |= VRButtonMask::kTrigger;
                break;

            // Stick outputs move one component and leave the other to the player
            case OutputType::kRightStickUp:
            case OutputType::kLeftStickUp:
                edit.setStickY = true;
                edit.stickY = 1.0f;
                edit.addTouched |= layout.StickButton();
                break;
            case OutputType::kRightStickDown:
            case OutputType::kLeftStickDown:
                edit.setStickY = true;
                edit.stickY = -1.0f;
                edit.addTouched |= layout.StickButton();
                break;
            case OutputType::kRightStickLeft:
            case OutputType::kLeftStickLeft:
                edit.setStickX = true;
                edit.stickX = -1.0f;
                edit.addTouched |= layout.StickButton();
                break;
            case OutputType::kRightStickRight:
            case OutputType::kLeftStickRight:
                edit.setStickX = true;
                edit.stickX = 1.0f;
                edit.addTouched |= layout.StickButton();
                break;

            case OutputType::kRightPadClick:
            case OutputType::kLeftPadClick:
                edit.addPressed |= mask;
                edit.addTouched |= mask;
                if (hasPad) {
                    padPosition(0.0f, 0.0f);
                }
                break;

            case OutputType::kRightPadTouchUp:
            case OutputType::kLeftPadTouchUp:
                edit.addTouched |= mask;
                padPosition(0.0f, kPadEdge);
                break;
            case OutputType::kRightPadTouchDown:
            case OutputType::kLeftPadTouchDown:
                edit.addTouched |= mask;
                padPosition(0.0f, -kPadEdge);
                break;
            case OutputType::kRightPadTouchLeft:
            case OutputType::kLeftPadTouchLeft:
                edit.addTouched |= mask;
                padPosition(-kPadEdge, 0.0f);
                break;
            case OutputType::kRightPadTouchRight:
            case OutputType::kLeftPadTouchRight:
                edit.addTouched |= mask;
                padPosition(kPadEdge, 0.0f);
                break;

            case OutputType::kRightPadPressLeft:
            case OutputType::kLeftPadPressLeft:
                edit.addPressed |= mask;
                edit.addTouched |= mask;
                padPosition(-kPadEdge, 0.0f);
                break;
            case OutputType::kRightPadPressRight:
            case OutputType::kLeftPadPressRight:
                edit.addPressed |= mask;
                edit.addTouched |= mask;
                padPosition(kPadEdge, 0.0f);
                break;

            default:
                break;
        }
    }

    void InputRemapper::CommitStateEdit(const StateEdit& edit, const ControllerLayout& layout, vr::VRControllerState_t* state)
    {
        state->ulButtonPressed = (state->ulButtonPressed & ~edit.stripPressed) | edit.addPressed;
        state->ulButtonTouched = (state->ulButtonTouched & ~edit.stripTouched) | edit.addTouched;

        if (layout.triggerAxis >= 0) {
            if (edit.setTriggerAxis) {
                state->rAxis[layout.triggerAxis].x = 1.0f;
            } else if (edit.stripTriggerAxis) {
                state->rAxis[layout.triggerAxis].x = 0.0f;
            }
        }

        if (layout.gripAxis >= 0) {
            if (edit.setGripAxis) {
                state->rAxis[layout.gripAxis].x = 1.0f;
            } else if (edit.stripGripAxis) {
                state->rAxis[layout.gripAxis].x = 0.0f;
            }
        }

        if (layout.stickAxis >= 0) {
            auto& stick = state->rAxis[layout.stickAxis];
            if (edit.setStickX) {
                stick.x = edit.stickX;
            } else {
                if (edit.stripStickLeft && stick.x < 0.0f) stick.x = 0.0f;
                if (edit.stripStickRight && stick.x > 0.0f) stick.x = 0.0f;
            }
            if (edit.setStickY) {
                stick.y = edit.stickY;
            } else {
                if (edit.stripStickUp && stick.y > 0.0f) stick.y = 0.0f;
                if (edit.stripStickDown && stick.y < 0.0f) stick.y = 0.0f;
            }
        }

        if (edit.setPad && layout.padAxis >= 0) {
            state->rAxis[layout.padAxis].x = edit.padX;
            state->rAxis[layout.padAxis].y = edit.padY;
        }
    }

    // ============================================================
    // Menu-specific remapping (Pipboy, Container)
    // ============================================================

    bool InputRemapper::HasMenuBindings(uint32_t contextMask) const
    {
        for (const auto& descriptor : kActionDescriptors) {
            if (descriptor.kind != DescriptorActionKind::kMenu ||
                descriptor.numericId >= static_cast<std::uint8_t>(MenuAction::kCount) ||
                (descriptor.contextMask & contextMask) == 0) {
                continue;
            }

            if (m_menuBindings[descriptor.numericId].IsRemapped()) {
                return true;
            }
        }

        return false;
    }

    namespace
    {
        // The call FavoritesMenu makes for itself when it closes. VR addresses.
        void HideFavoritesMenu()
        {
            using AddMessage_t = void (*)(void*, const RE::BSFixedString&, RE::UI_MESSAGE_TYPE);
            static REL::Relocation<std::uintptr_t> addMessage{ REL::Offset(0x20D69E0) };
            static REL::Relocation<std::uintptr_t> messageQueue{ REL::Offset(0x5932558) };

            if (void* queue = *reinterpret_cast<void**>(messageQueue.address())) {
                reinterpret_cast<AddMessage_t>(addMessage.address())(
                    queue,
                    RE::BSFixedString("FavoritesMenu"),
                    RE::UI_MESSAGE_TYPE::kHide);
            }
        }
    }

    uint64_t InputRemapper::ProcessMenuState(bool isLeft, vr::VRControllerState_t* state)
    {
        if (!state) {
            return 0xFFFFFFFFFFFFFFFF;
        }

        auto& menuChecker = MenuChecker::GetSingleton();
        const bool inPipboy = menuChecker.IsPipboyOpen();
        const bool inPipboyInventory = inPipboy && menuChecker.IsPipboyInventoryPage();
        const bool inQuickContainer = menuChecker.IsQuickContainerOpen();
        const bool inFavorites = menuChecker.IsFavoritesOpen();
        const ControllerLayout layout = ControllerLayouts::GetSingleton().Get(isLeft);

        const vr::VRControllerState_t originalState = *state;
        const auto now = std::chrono::steady_clock::now();

        for (size_t sourceIndex = static_cast<size_t>(InputSource::kA); sourceIndex < kSourceCount; ++sourceIndex) {
            const auto source = static_cast<InputSource>(sourceIndex);
            const int hand = GetInputHand(source);
            if ((isLeft && hand == -1) || (!isLeft && hand == 1)) {
                m_sourcePressed[sourceIndex] = IsInputActive(source, isLeft, &originalState, InputMode::kPress, layout);
                m_sourceTouched[sourceIndex] = IsInputActive(source, isLeft, &originalState, InputMode::kTouch, layout);
            }
        }

        StateEdit edit;

        // The Pipboy action also closes the Pipboy, through the active profile's binding
        const GameBindings activeBindings = ActiveBindings(m_commandModeEnabled && IsCompanionCommandMode());
        const ActionBinding& pipboyBinding = activeBindings[static_cast<size_t>(GameAction::kPipboy)];

        const auto contextActive = [&](const ActionDescriptor* descriptor) {
            return descriptor &&
                ((descriptor->contextMask & kContextQuickContainer) == 0 || inQuickContainer) &&
                ((descriptor->contextMask & kContextFavorites) == 0 || inFavorites) &&
                ((descriptor->contextMask & kContextPipboyInventory) == 0 || inPipboyInventory) &&
                ((descriptor->contextMask & kContextPipboy) == 0 || inPipboy);
        };

        if (inPipboy) {
            const auto semanticRoute = GetSemanticRoute(GameAction::kPipboy);

            if (pipboyBinding.IsRemapped() &&
                pipboyBinding.source != InputSource::kDisabled && semanticRoute) {
                const int inputHand = GetInputHand(pipboyBinding.source);
                const bool inputOnThisHand =
                    (isLeft && inputHand == -1) || (!isLeft && inputHand == 1);

                const bool physicalDown = pipboyBinding.mode == InputMode::kTouch
                    ? m_sourceTouched[static_cast<size_t>(pipboyBinding.source)]
                    : m_sourcePressed[static_cast<size_t>(pipboyBinding.source)];
                const bool modifierDown = !pipboyBinding.HasModifier() ||
                    m_sourcePressed[static_cast<size_t>(pipboyBinding.modifier)];

                // A menu action holding the same input makes this press wait for release
                std::optional<std::chrono::milliseconds> menuHoldSiblingThreshold;
                if (pipboyBinding.mode == InputMode::kPress) {
                    for (size_t i = 0; i < m_menuBindings.size(); ++i) {
                        const auto* siblingDescriptor = FindActionDescriptor(
                            DescriptorActionKind::kMenu,
                            static_cast<std::uint8_t>(i));
                        const ActionBinding& sibling = m_menuBindings[i];
                        if (sibling.IsRemapped() &&
                            sibling.source != InputSource::kDisabled &&
                            contextActive(siblingDescriptor) &&
                            sibling.source == pipboyBinding.source &&
                            sibling.modifier == pipboyBinding.modifier &&
                            sibling.mode == InputMode::kHold) {
                            menuHoldSiblingThreshold = std::chrono::milliseconds(
                                std::max(1, static_cast<int>(m_holdTime * 1000.0f)));
                            break;
                        }
                    }
                }

                const GestureConfig config = MakeGestureConfig(
                    GameAction::kPipboy,
                    pipboyBinding,
                    menuHoldSiblingThreshold);

                GestureSnapshot gesture;
                if (inputOnThisHand) {
                    gesture = m_gestureEngine.Observe(
                        static_cast<size_t>(GameAction::kPipboy),
                        physicalDown,
                        modifierDown,
                        config,
                        now);
                } else {
                    gesture = m_gestureEngine.Snapshot(static_cast<size_t>(GameAction::kPipboy), config);
                }

                const bool activatedNow = inputOnThisHand &&
                    m_gestureEngine.TakeActivation(static_cast<size_t>(GameAction::kPipboy));

                if (inputOnThisHand && gesture.consumeSource) {
                    StripInputSource(pipboyBinding.source, isLeft, originalState, pipboyBinding.mode, layout, edit);
                }

                if (pipboyBinding.HasModifier() && gesture.consumeModifier) {
                    const int modifierHand = GetInputHand(pipboyBinding.modifier);
                    if ((isLeft && modifierHand == -1) || (!isLeft && modifierHand == 1)) {
                        StripInputSource(pipboyBinding.modifier, isLeft, originalState, InputMode::kPress, layout, edit);
                    }
                }

                if (inputOnThisHand && m_gestureEngine.TakePulse(static_cast<size_t>(GameAction::kPipboy))) {
                    SemanticInputRouter::GetSingleton().QueuePulse(semanticRoute->target, semanticRoute->eventName);
                    if (activatedNow && m_hapticConfirmation) {
                        VRInputHook::GetSingleton().FireHapticPulse(isLeft, 1500);
                    }
                }
            }
        }

        for (size_t i = 0; i < m_menuBindings.size(); ++i) {
            const ActionBinding& binding = m_menuBindings[i];
            const auto semanticRoute = GetSemanticRoute(static_cast<MenuAction>(i));
            const auto* descriptor = FindActionDescriptor(
                DescriptorActionKind::kMenu,
                static_cast<std::uint8_t>(i));
            const size_t gestureIndex = kGameCount + i;
            if (!binding.IsRemapped()) {
                m_gestureEngine.Reset(gestureIndex);
                continue;
            }

            if (!contextActive(descriptor)) {
                m_gestureEngine.SuppressUntilRelease(gestureIndex);
                continue;
            }

            // The default control of a remapped action never reaches the menu. It belongs to a
            // wand, so a left-handed player's menu controls are on the other hands.
            const auto menuAction = static_cast<MenuAction>(i);
            const OutputType nativeOutput = ResolveNativeOutput(GetNativeMenuBinding(menuAction));
            if (nativeOutput != OutputType::kNone &&
                GetOutputHand(nativeOutput) == (isLeft ? -1 : 1)) {
                StripNativeOutput(nativeOutput, layout, edit);
            }

            if (binding.source == InputSource::kDisabled) {
                continue;
            }

            const int inputHand = GetInputHand(binding.source);
            const OutputType output = binding.output == OutputType::kNone || menuAction == MenuAction::kFavoritesSelect
                ? nativeOutput
                : binding.output;
            const int outputHand = GetOutputHand(output);
            const bool inputOnThisHand = (isLeft && inputHand == -1) || (!isLeft && inputHand == 1);
            const bool outputOnThisHand = (isLeft && outputHand == -1) || (!isLeft && outputHand == 1);

            bool hasHoldSibling = false;
            if (binding.mode == InputMode::kPress) {
                for (size_t j = 0; j < m_menuBindings.size(); ++j) {
                    if (j == i) continue;

                    const auto* siblingDescriptor = FindActionDescriptor(
                        DescriptorActionKind::kMenu,
                        static_cast<std::uint8_t>(j));
                    const ActionBinding& sibling = m_menuBindings[j];
                    if (sibling.IsRemapped() &&
                        contextActive(siblingDescriptor) &&
                        sibling.source == binding.source &&
                        sibling.modifier == binding.modifier &&
                        sibling.mode == InputMode::kHold) {
                        hasHoldSibling = true;
                        break;
                    }
                }

                // Holding the same input may also mean closing the Pipboy
                if (!hasHoldSibling && inPipboy &&
                    pipboyBinding.IsRemapped() &&
                    pipboyBinding.source != InputSource::kDisabled &&
                    pipboyBinding.source == binding.source &&
                    pipboyBinding.modifier == binding.modifier &&
                    pipboyBinding.mode == InputMode::kHold) {
                    hasHoldSibling = true;
                }
            }

            GestureConfig config;
            config.mode = binding.mode == InputMode::kHold
                ? GestureMode::kHold
                : binding.mode == InputMode::kTouch ? GestureMode::kTouch : GestureMode::kPress;
            config.behavior = descriptor->behavior == DescriptorBehavior::kContinuous ||
                    descriptor->behavior == DescriptorBehavior::kPhysicalGrab
                ? GestureBehavior::kContinuous
                : GestureBehavior::kPulse;
            config.holdTime = std::chrono::milliseconds(
                std::max(1, static_cast<int>(m_holdTime * 1000.0f)));
            config.deferPressForHoldSibling = hasHoldSibling;
            switch (binding.consumption) {
                case ConsumptionPolicy::kExclusive:
                    config.consumption = GestureConsumption::kExclusive;
                    break;
                case ConsumptionPolicy::kPassthrough:
                    config.consumption = GestureConsumption::kPassthrough;
                    break;
                case ConsumptionPolicy::kOnActivation:
                    config.consumption = GestureConsumption::kOnActivation;
                    break;
                default:
                    config.consumption = GestureConsumption::kSmart;
                    break;
            }

            const size_t sourceIndex = static_cast<size_t>(binding.source);
            const bool physicalDown = binding.mode == InputMode::kTouch
                ? m_sourceTouched[sourceIndex]
                : m_sourcePressed[sourceIndex];
            const bool modifierDown = !binding.HasModifier() ||
                m_sourcePressed[static_cast<size_t>(binding.modifier)];

            GestureSnapshot gesture;
            if (inputOnThisHand) {
                gesture = m_gestureEngine.Observe(gestureIndex, physicalDown, modifierDown, config, now);
            } else {
                gesture = m_gestureEngine.Snapshot(gestureIndex, config);
            }

            const bool gestureActivatedNow = inputOnThisHand && m_gestureEngine.TakeActivation(gestureIndex);

            if (gestureActivatedNow && InputTrace::Active()) {
                spdlog::info("[Trace] Menu {} fired from {} -> {}",
                    GetMenuActionName(menuAction),
                    GetInputSourceName(binding.source),
                    semanticRoute ? semanticRoute->eventName.data() : output != OutputType::kNone ? GetOutputTypeName(output) : "-");
            }

            if (inputOnThisHand && gesture.consumeSource) {
                StripInputSource(binding.source, isLeft, originalState, binding.mode, layout, edit);
            }

            if (binding.HasModifier() && gesture.consumeModifier) {
                const int modifierHand = GetInputHand(binding.modifier);
                if ((isLeft && modifierHand == -1) || (!isLeft && modifierHand == 1)) {
                    StripInputSource(binding.modifier, isLeft, originalState, InputMode::kPress, layout, edit);
                }
            }

            if (config.behavior == GestureBehavior::kContinuous) {
                const bool pulseConsumerHere = semanticRoute ? inputOnThisHand : outputOnThisHand;
                const bool oneFramePulse = pulseConsumerHere && m_gestureEngine.TakePulse(gestureIndex);

                if (semanticRoute) {
                    if (inputOnThisHand) {
                        SemanticInputRouter::GetSingleton().SetHeld(
                            semanticRoute->target,
                            semanticRoute->eventName,
                            gesture.active);
                        if (oneFramePulse) {
                            SemanticInputRouter::GetSingleton().QueuePulse(
                                semanticRoute->target,
                                semanticRoute->eventName);
                        }
                    }
                } else if (outputOnThisHand && (gesture.active || oneFramePulse) && output != OutputType::kNone) {
                    ApplyOutput(output, layout, edit);
                }
            } else {
                const bool handledWithoutOutput =
                    menuAction == MenuAction::kContainerTakeAll ||
                    menuAction == MenuAction::kFavoritesPrevious ||
                    menuAction == MenuAction::kFavoritesNext ||
                    menuAction == MenuAction::kFavoritesClose;
                const bool pulseConsumerHere = (handledWithoutOutput || semanticRoute)
                    ? inputOnThisHand
                    : outputOnThisHand;

                bool fired = pulseConsumerHere && m_gestureEngine.TakePulse(gestureIndex);
                if (fired && !semanticRoute && !handledWithoutOutput) {
                    m_pulseUntil[gestureIndex] = now + kMinimumPulse;
                }

                if (fired && semanticRoute) {
                    SemanticInputRouter::GetSingleton().QueuePulse(
                        semanticRoute->target,
                        semanticRoute->eventName);
                } else if (fired && menuAction == MenuAction::kContainerTakeAll) {
                    // The quick container has no Take All of its own: open the transfer screen,
                    // and once it is up, send it its Take All
                    SemanticInputRouter::GetSingleton().QueuePulse(SemanticInputTarget::kPlayerControls, "QCOpenTransferMenu");
                    m_takeAllPendingUntil = now + std::chrono::milliseconds(1500);
                } else if (fired && menuAction == MenuAction::kFavoritesNext) {
                    m_favoritesSlot = m_favoritesSlot == kNoFavoritesSlot
                        ? 0
                        : (m_favoritesSlot + 1) % kFavoritesSlotCount;
                } else if (fired && menuAction == MenuAction::kFavoritesPrevious) {
                    m_favoritesSlot = m_favoritesSlot == kNoFavoritesSlot
                        ? kFavoritesSlotCount - 1
                        : (m_favoritesSlot + kFavoritesSlotCount - 1) % kFavoritesSlotCount;
                } else if (fired && menuAction == MenuAction::kFavoritesClose) {
                    if (const auto* tasks = F4SE::GetTaskInterface()) {
                        tasks->AddTask([]() { HideFavoritesMenu(); });
                    }
                } else if (!semanticRoute && !handledWithoutOutput && output != OutputType::kNone &&
                           outputOnThisHand && (fired || now < m_pulseUntil[gestureIndex])) {
                    ApplyOutput(output, layout, edit);
                }
            }

            if (gestureActivatedNow && m_hapticConfirmation && inputOnThisHand) {
                VRInputHook::GetSingleton().FireHapticPulse(isLeft, 1500);
            }
        }

        // The wheel follows the primary wand's stick: slots run clockwise from the top, 30 degrees
        // apart. Holding the stick at a slot's angle highlights it, unless the real stick moves.
        if (inFavorites && m_favoritesSlot != kNoFavoritesSlot && isLeft == m_primaryIsLeft && layout.stickAxis >= 0) {
            const auto& stick = originalState.rAxis[layout.stickAxis];
            if (stick.x * stick.x + stick.y * stick.y > 0.25f) {
                m_favoritesSlot = kNoFavoritesSlot;
            } else {
                const float angle = static_cast<float>(m_favoritesSlot) * 2.0f * std::numbers::pi_v<float> / kFavoritesSlotCount;
                edit.setStickX = true;
                edit.stickX = std::sin(angle);
                edit.setStickY = true;
                edit.stickY = std::cos(angle);
                edit.addTouched |= layout.StickButton();
            }
        }

        CommitStateEdit(edit, layout, state);
        return 0xFFFFFFFFFFFFFFFF;
    }

    ActionBinding InputRemapper::GetMenuBinding(MenuAction action) const
    {
        size_t idx = static_cast<size_t>(action);
        if (idx < m_menuBindings.size()) {
            return m_menuBindings[idx];
        }
        return ActionBinding{};
    }

    void InputRemapper::SetMenuBinding(MenuAction action, InputSource source, OutputType output, InputMode mode)
    {
        size_t idx = static_cast<size_t>(action);
        if (idx < m_menuBindings.size()) {
            m_menuBindings[idx].source = source;
            m_menuBindings[idx].output = output;
            m_menuBindings[idx].mode = mode;
        }
    }

    // One line per remapped action, saying how it reaches the game in this controller mode
    void InputRemapper::LogDeliveryPaths() const
    {
        for (const bool command : { false, true }) {
            if (command && !m_commandModeEnabled) {
                continue;
            }

            const auto& raw = command ? m_commandBindings : m_bindings;
            const auto& effective = command ? m_effectiveCommandBindings : m_effectiveBindings;
            const char* section = command ? "CommandBindings" : "Bindings";

            for (size_t i = 0; i < kGameCount; ++i) {
                if (!raw[i].IsRemapped()) {
                    continue;
                }

                const auto action = static_cast<GameAction>(i);
                if (!effective[i].IsRemapped()) {
                    spdlog::info("[Delivery] [{}] {} is bound to its own control in this mode, so the game handles it",
                        section, GetActionName(action));
                    continue;
                }
                if (raw[i].source == InputSource::kDisabled) {
                    spdlog::info("[Delivery] [{}] {} is disabled", section, GetActionName(action));
                    continue;
                }

                const auto native = GetNativeBinding(action);
                const OutputType output = raw[i].output != OutputType::kNone ? raw[i].output : ResolveNativeOutput(native);
                spdlog::info("[Delivery] [{}] {}: {} -> {} ({}{})",
                    section,
                    GetActionName(action),
                    GetInputSourceName(raw[i].source),
                    output != OutputType::kNone ? GetOutputTypeName(output) : "-",
                    DeliveryName(native.delivery),
                    native.verified ? "" : ", not verified in this mode");
            }
        }
    }

    void InputRemapper::ValidateBindings() const
    {
        // Mode dependent: actions without a working control here, and controls not read from the game
        const auto validateMode = [this](const GameBindings& bindings, const char* section) {
            for (size_t i = 0; i < bindings.size(); ++i) {
                if (!bindings[i].IsRemapped()) {
                    continue;
                }

                const auto action = static_cast<GameAction>(i);
                const auto native = GetNativeBinding(action);
                if (native.delivery == Delivery::kUnsupported) {
                    spdlog::warn("[BindingValidator] [{}] {} has no known control in controller mode {} ({}), so this binding does nothing here",
                        section, GetActionName(action), m_controllerMode, GetControllerModeName(m_controllerMode));
                } else if (!native.verified) {
                    spdlog::info("[BindingValidator] [{}] {} uses a control not verified for controller mode {}",
                        section, GetActionName(action), m_controllerMode);
                }
            }

            // Modes 0 and 2 activate from the primary controller's touchpad
            if (m_controllerMode != 1 && bindings[static_cast<size_t>(GameAction::kActivate)].IsRemapped() &&
                bindings[static_cast<size_t>(GameAction::kActivate)].source != InputSource::kDisabled) {
                const auto layout = ControllerLayouts::GetSingleton().Get(m_primaryIsLeft);
                if (layout.known && !layout.HasTrackPad()) {
                    spdlog::warn("[BindingValidator] [{}] Activate: controller mode {} activates from a touchpad, which the primary controller does not report; the game takes its stick click instead",
                        section, m_controllerMode);
                }
            }
        };

        validateMode(m_effectiveBindings, "Bindings");
        if (m_commandModeEnabled) {
            validateMode(m_effectiveCommandBindings, "CommandBindings");
        }

        if (m_controllerMode != 1) {
            for (size_t i = 0; i < m_menuBindings.size(); ++i) {
                if (m_menuBindings[i].IsRemapped()) {
                    spdlog::info("[BindingValidator] [MenuBindings] Menu controls were mapped for Oculus Touch; in controller mode {} they are not verified",
                        m_controllerMode);
                    break;
                }
            }
        }

        const auto normalizedContextMask = [](std::uint32_t mask) {
            // The inventory page is part of the Pipboy
            if (mask & kContextPipboyInventory) {
                mask |= kContextPipboy;
            }
            // VATS and Power Armor are gameplay too
            if (mask & (kContextVats | kContextPowerArmor)) {
                mask |= kContextGameplay;
            }
            return mask;
        };

        const auto contextsOverlap = [&normalizedContextMask](DescriptorActionKind kind, size_t aIndex, size_t bIndex) {
            const auto* a = FindActionDescriptor(kind, static_cast<std::uint8_t>(aIndex));
            const auto* b = FindActionDescriptor(kind, static_cast<std::uint8_t>(bIndex));
            if (!a || !b) {
                return true;
            }
            return (normalizedContextMask(a->contextMask) & normalizedContextMask(b->contextMask)) != 0;
        };

        const auto isAnalogSource = [](InputSource source) {
            switch (source) {
                case InputSource::kLeftGrip:
                case InputSource::kRightGrip:
                case InputSource::kLeftTrigger:
                case InputSource::kRightTrigger:
                case InputSource::kRightThumbstickUp:
                case InputSource::kRightThumbstickDown:
                case InputSource::kRightThumbstickLeft:
                case InputSource::kRightThumbstickRight:
                case InputSource::kLeftThumbstickUp:
                case InputSource::kLeftThumbstickDown:
                case InputSource::kLeftThumbstickLeft:
                case InputSource::kLeftThumbstickRight:
                    return true;
                default:
                    return false;
            }
        };

        const auto warnUnsafeTouch = [&isAnalogSource](
                                         const ActionBinding& binding,
                                         const char* section,
                                         const char* actionName) {
            if (binding.mode == InputMode::kTouch && binding.consumption != ConsumptionPolicy::kPassthrough &&
                isAnalogSource(binding.source)) {
                spdlog::warn(
                    "[BindingValidator] [{}] {} uses Touch consumption on analog source {}; at most the capacitive touched bit can be reserved, so the press/axis remains available. Use Passthrough or Press/Hold",
                    section, actionName, GetInputSourceName(binding.source));
            }
        };

        const auto warnReplacementOnlyDisabled = [](
                                                     DescriptorActionKind kind,
                                                     size_t index,
                                                     const ActionBinding& binding,
                                                     const char* section,
                                                     const char* actionName) {
            if (!binding.IsRemapped() || binding.source != InputSource::kDisabled) {
                return;
            }

            const auto* descriptor = FindActionDescriptor(kind, static_cast<std::uint8_t>(index));
            if (descriptor && !descriptor->supportsDisable) {
                spdlog::warn(
                    "[BindingValidator] [{}] {} is Disabled (Replacement Only): this disables the mod's replacement, but Fallout's separate native gesture cannot be blocked by the available action hooks",
                    section, actionName);
            }
        };

        const auto validateProfile = [&contextsOverlap, &warnUnsafeTouch, &warnReplacementOnlyDisabled](
                                         const auto& bindings,
                                         const char* section) {
            for (size_t i = 0; i < bindings.size(); ++i) {
                const ActionBinding& a = bindings[i];
                warnReplacementOnlyDisabled(
                    DescriptorActionKind::kGame,
                    i,
                    a,
                    section,
                    GetActionName(static_cast<GameAction>(i)));
                if (!a.IsRemapped() || a.source == InputSource::kDisabled) {
                    continue;
                }

                if (a.source == a.modifier) {
                    spdlog::error("[BindingValidator] [{}] {} is impossible: source and modifier are both {}",
                        section, GetActionName(static_cast<GameAction>(i)), GetInputSourceName(a.source));
                }

                warnUnsafeTouch(a, section, GetActionName(static_cast<GameAction>(i)));
                if (static_cast<GameAction>(i) == GameAction::kGrenade && a.mode != InputMode::kHold) {
                    spdlog::warn(
                        "[BindingValidator] [{}] Grenade is configured as {}; Fallout distinguishes Reload from Grenade by the 300 ms hold, so Grenade should use Hold",
                        section, a.mode == InputMode::kTouch ? "Touch" : "Press");
                }

                if (a.mode == InputMode::kHold && a.consumption == ConsumptionPolicy::kOnActivation) {
                    spdlog::warn(
                        "[BindingValidator] [{}] {} uses Hold + On Activation; the original action can leak before the hold resolves. Use Smart",
                        section, GetActionName(static_cast<GameAction>(i)));
                }

                for (size_t j = i + 1; j < bindings.size(); ++j) {
                    const ActionBinding& b = bindings[j];

                    if (a.source != b.source || b.source == InputSource::kDefault || b.source == InputSource::kDisabled ||
                        !contextsOverlap(DescriptorActionKind::kGame, i, j)) {
                        continue;
                    }

                    if (a.modifier != b.modifier) {
                        continue;
                    }

                    const auto* aDescriptor = FindActionDescriptor(DescriptorActionKind::kGame, static_cast<std::uint8_t>(i));
                    const auto* bDescriptor = FindActionDescriptor(DescriptorActionKind::kGame, static_cast<std::uint8_t>(j));
                    if ((a.mode == InputMode::kPress && b.mode == InputMode::kHold) ||
                        (a.mode == InputMode::kHold && b.mode == InputMode::kPress)) {
                        spdlog::info("[BindingValidator] [{}] shared {} is a tap/hold pair: {} + {}",
                            section, GetInputSourceName(a.source),
                            GetActionName(static_cast<GameAction>(i)), GetActionName(static_cast<GameAction>(j)));
                    } else if (a.mode != b.mode) {
                        continue;
                    } else if (IsNarrowContext(aDescriptor) != IsNarrowContext(bDescriptor)) {
                        // The narrow one wins while its context is up, the other one the rest of the time
                        const auto narrow = IsNarrowContext(aDescriptor) ? i : j;
                        const auto wide = narrow == i ? j : i;
                        spdlog::info("[BindingValidator] [{}] {} takes {} in its own context, {} the rest of the time",
                            section, GetActionName(static_cast<GameAction>(narrow)),
                            GetInputSourceName(a.source), GetActionName(static_cast<GameAction>(wide)));
                    } else {
                        spdlog::warn("[BindingValidator] [{}] {} and {} share {} with the same gesture; only {} fires",
                            section,
                            GetActionName(static_cast<GameAction>(i)), GetActionName(static_cast<GameAction>(j)),
                            GetInputSourceName(a.source), GetActionName(static_cast<GameAction>(i)));
                    }
                }
            }
        };

        validateProfile(m_effectiveBindings, "Bindings");
        if (m_commandModeEnabled) {
            validateProfile(m_effectiveCommandBindings, "CommandBindings");
        }

        for (size_t i = 0; i < m_menuBindings.size(); ++i) {
            const ActionBinding& a = m_menuBindings[i];
            warnReplacementOnlyDisabled(
                DescriptorActionKind::kMenu,
                i,
                a,
                "MenuBindings",
                GetMenuActionName(static_cast<MenuAction>(i)));
            if (a.source == InputSource::kDefault || a.source == InputSource::kDisabled) {
                continue;
            }

            if (a.source == a.modifier) {
                spdlog::error("[BindingValidator] [MenuBindings] {} is impossible: source and modifier are both {}",
                    GetMenuActionName(static_cast<MenuAction>(i)), GetInputSourceName(a.source));
            }

            warnUnsafeTouch(a, "MenuBindings", GetMenuActionName(static_cast<MenuAction>(i)));

            if (a.mode == InputMode::kHold && a.consumption == ConsumptionPolicy::kOnActivation) {
                spdlog::warn("[BindingValidator] [MenuBindings] {} uses unsafe Hold + On Activation; use Smart",
                    GetMenuActionName(static_cast<MenuAction>(i)));
            }

            for (size_t j = i + 1; j < m_menuBindings.size(); ++j) {
                const ActionBinding& b = m_menuBindings[j];

                if (b.source == InputSource::kDefault || b.source == InputSource::kDisabled ||
                    a.source != b.source || a.modifier != b.modifier ||
                    !contextsOverlap(DescriptorActionKind::kMenu, i, j)) {
                    continue;
                }

                if ((a.mode == InputMode::kPress && b.mode == InputMode::kHold) ||
                    (a.mode == InputMode::kHold && b.mode == InputMode::kPress)) {
                    continue;
                }

                spdlog::warn("[BindingValidator] [MenuBindings] {} and {} compete for {} with the same gesture",
                    GetMenuActionName(static_cast<MenuAction>(i)), GetMenuActionName(static_cast<MenuAction>(j)),
                    GetInputSourceName(a.source));
            }
        }

        const auto validatePipboyAgainstMenu = [this, &normalizedContextMask](
                                                   const ActionBinding& pipboy,
                                                   const char* profile) {
            if (!pipboy.IsRemapped() || pipboy.source == InputSource::kDisabled) {
                return;
            }

            for (size_t i = 0; i < m_menuBindings.size(); ++i) {
                const ActionBinding& menu = m_menuBindings[i];
                const auto* descriptor = FindActionDescriptor(
                    DescriptorActionKind::kMenu,
                    static_cast<std::uint8_t>(i));

                if (!descriptor || (normalizedContextMask(descriptor->contextMask) & kContextPipboy) == 0 ||
                    !menu.IsRemapped() || menu.source == InputSource::kDisabled ||
                    menu.source != pipboy.source || menu.modifier != pipboy.modifier) {
                    continue;
                }

                if ((pipboy.mode == InputMode::kPress && menu.mode == InputMode::kHold) ||
                    (pipboy.mode == InputMode::kHold && menu.mode == InputMode::kPress)) {
                    spdlog::info(
                        "[BindingValidator] [{} + MenuBindings] Open / Close Pip-Boy and {} share {} as an intentional tap/hold pair",
                        profile, GetMenuActionName(static_cast<MenuAction>(i)), GetInputSourceName(pipboy.source));
                    continue;
                }

                spdlog::warn(
                    "[BindingValidator] [{} + MenuBindings] Open / Close Pip-Boy and {} compete for {} while the Pip-Boy is open; use an exact Press/Hold pair or distinct controls",
                    profile, GetMenuActionName(static_cast<MenuAction>(i)), GetInputSourceName(pipboy.source));
            }
        };

        validatePipboyAgainstMenu(m_bindings[static_cast<size_t>(GameAction::kPipboy)], "Bindings");

        if (m_commandModeEnabled &&
            m_commandBindings[static_cast<size_t>(GameAction::kPipboy)].source != InputSource::kDefault) {
            validatePipboyAgainstMenu(m_commandBindings[static_cast<size_t>(GameAction::kPipboy)], "CommandBindings");
        }
    }
} // namespace F4VRControls
