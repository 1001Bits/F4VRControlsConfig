#pragma once

#include "VRInputHook.h"
#include "MenuChecker.h"
#include "ViewCaster.h"
#include "GestureEngine.h"
#include "ControllerLayout.h"
#include "NativeControls.h"
#include <SimpleIni.h>
#include <array>
#include <chrono>
#include <optional>
#include <shared_mutex>

namespace F4VRControls
{
    // ============================================================
    // Game Actions that can be remapped
    // ============================================================

    enum class GameAction
    {
        kAttack,
        kVATS,
        kActivate,
        kActivateSecondary,

        // Heisenberg private item grab
        kGrabLeft,
        kGrabRight,

        kGrenade,
        kReload,

        // Native input events
        kPipboy,
        kReadyWeaponNative,

        kJump,
        kCrouch,
        kSprint,
        kMenu,
        kFavorites,
        kFlashlight,
        kForward,
        kBack,
        kLeft,
        kRight,
        kTurnLeft,
        kTurnRight,

        // Special actions (require game function calls, not just button injection)
        kFillBottle,        // Activate only when near water
        kDrawWeapon,        // Toggle weapon draw/sheathe (blocks grip weapon draw)
        kEquipUnarmed,      // Switch to fists (unequip current weapon)
        kPAExit,            // Exit Power Armor (only works when in PA)

        // Quick Pipboy tab opens
        kQuickStats,        // Open Pipboy to Stats tab
        kQuickInventory,    // Open Pipboy to Inventory tab
        kQuickData,         // Open Pipboy to Data tab
        kQuickMap,          // Open Pipboy to Map tab
        kQuickRadio,        // Open Pipboy to Radio tab

        kVATSCritical,      // Use a V.A.T.S. critical
        kWait,              // Open the Wait menu

        kCount
    };

    // ============================================================
    // Input Sources (physical buttons/directions the player can press)
    // ============================================================

    enum class InputSource
    {
        kDefault = 0,       // Use game's default binding (no remapping)
        kDisabled,          // Disable this action (strip original, no injection)

        // Face buttons (can have press/hold variants)
        kA,
        kB,
        kX,
        kY,

        // Thumbstick clicks (can have press/hold variants)
        kRightThumbstickClick,
        kLeftThumbstickClick,

        // Grips (can have press/hold variants)
        kLeftGrip,
        kRightGrip,

        // Triggers
        kLeftTrigger,
        kRightTrigger,

        // Thumbstick directions (no hold variants)
        kRightThumbstickUp,
        kRightThumbstickDown,
        kRightThumbstickLeft,
        kRightThumbstickRight,
        kLeftThumbstickUp,
        kLeftThumbstickDown,
        kLeftThumbstickLeft,
        kLeftThumbstickRight,

        // Touchpads (Vive, Index, Windows MR). Appended so saved settings keep their meaning.
        // Press is a click in that part of the pad, Touch a finger resting there.
        kRightPadClick,
        kLeftPadClick,
        kRightPadUp,
        kRightPadDown,
        kRightPadLeft,
        kRightPadRight,
        kLeftPadUp,
        kLeftPadDown,
        kLeftPadLeft,
        kLeftPadRight,

        kCount
    };

    // ============================================================
    // Input Mode (for buttons that support hold)
    // ============================================================

    enum class InputMode
    {
        kPress = 0,     // Normal press (ulButtonPressed)
        kHold,          // Hold (configurable duration)
        kTouch,         // Touch (finger on button, ulButtonTouched)
    };

    // ============================================================
    // Output Type - what we inject to the game
    // Can be buttons, trigger axis, or thumbstick directions
    // ============================================================

    enum class OutputType
    {
        kNone = 0,

        // Buttons (inject into ulButtonPressed)
        kButtonA,               // Right hand A button (0x07)
        kButtonB,               // Right hand B button (0x01)
        kButtonX,               // Left hand X button (0x07 on left)
        kButtonY,               // Left hand Y button (0x01 on left)
        kButtonRightGrip,       // Right grip (0x02)
        kButtonLeftGrip,        // Left grip (0x02 on left)
        kButtonRightTrigger,    // Right trigger button (0x21)
        kButtonLeftTrigger,     // Left trigger button (0x21 on left)
        kButtonRightStickClick, // Right thumbstick click (0x20)
        kButtonLeftStickClick,  // Left thumbstick click (0x20 on left)

        // Trigger axis (inject into rAxis[1].x)
        kRightTriggerAxis,      // Set right trigger axis to 1.0
        kLeftTriggerAxis,       // Set left trigger axis to 1.0

        // Thumbstick directions (inject into rAxis[0].x/y)
        kRightStickUp,          // Right stick Y = 1.0
        kRightStickDown,        // Right stick Y = -1.0
        kRightStickLeft,        // Right stick X = -1.0
        kRightStickRight,       // Right stick X = 1.0
        kLeftStickUp,           // Left stick Y = 1.0
        kLeftStickDown,         // Left stick Y = -1.0
        kLeftStickLeft,         // Left stick X = -1.0
        kLeftStickRight,        // Left stick X = 1.0

        // Touchpad outputs, on whichever axis the controller's pad is
        kRightPadClick,         // click in the middle
        kLeftPadClick,
        kRightPadTouchUp,       // finger resting at the edge, no click
        kRightPadTouchDown,
        kRightPadTouchLeft,
        kRightPadTouchRight,
        kLeftPadTouchUp,
        kLeftPadTouchDown,
        kLeftPadTouchLeft,
        kLeftPadTouchRight,
        kRightPadPressLeft,     // click at the edge
        kRightPadPressRight,
        kLeftPadPressLeft,
        kLeftPadPressRight,

        kCount
    };

    // ============================================================
    // Menu Actions - controls remappable inside specific menus
    // ============================================================

    enum class MenuAction
    {
        kPipboyUp,              // Previous item in Pipboy
        kPipboyDown,            // Next item in Pipboy
        kPipboyTabLeft,         // Switch to previous Pipboy tab
        kPipboyTabRight,        // Switch to next Pipboy tab
        kPipboySelect,          // Select/activate in Pipboy
        kPipboyBack,            // Back/close in Pipboy
        kPipboyContextMenu,     // Open context menu in Pipboy
        kContainerTakeAll,      // Take all items from container
        kContainerTakeItem,     // Take the highlighted item from container
        kContainerOpenTransfer, // Open the transfer menu from container
        kFavoritesPrevious,     // Previous slot on the Favorites wheel
        kFavoritesNext,         // Next slot on the Favorites wheel
        kFavoritesSelect,       // Use the highlighted Favorites slot
        kFavoritesClose,        // Close the Favorites menu

        kCount
    };

    // How a binding shares its physical input with the game
    enum class ConsumptionPolicy
    {
        kSmart = 0,
        kExclusive,
        kPassthrough,
        kOnActivation,
    };

    // ============================================================
    // Action Binding - maps an input to an output
    // ============================================================

    struct ActionBinding
    {
        InputSource source = InputSource::kDefault;     // What the user presses
        InputSource modifier = InputSource::kDefault;   // Optional second button (combo)
        OutputType output = OutputType::kNone;          // What we inject to game
        InputMode mode = InputMode::kPress;
        ConsumptionPolicy consumption = ConsumptionPolicy::kSmart;

        // Returns true if action is remapped (not default)
        bool IsRemapped() const { return source != InputSource::kDefault; }
        // Returns true if action should inject output (remapped to a button, not disabled)
        bool ShouldInject() const { return source != InputSource::kDefault && source != InputSource::kDisabled && output != OutputType::kNone; }
        // Returns true if action requires a modifier button held simultaneously
        bool HasModifier() const { return modifier != InputSource::kDefault && modifier != InputSource::kDisabled; }
    };

    // ============================================================
    // InputRemapper - The main remapping engine
    //
    // Design:
    // 1. Strip ALL button input from controllers
    // 2. Check each configured action's input source
    // 3. If that input is active, send the appropriate output button
    // 4. When ANY menu is open, passthrough default controls unchanged
    // ============================================================

    class InputRemapper
    {
    public:
        static InputRemapper& GetSingleton();

        // Initialize the remapper
        bool Initialize();

        // Shutdown
        // a_processExit: the Heisenberg registration is abandoned, not unregistered
        void Shutdown(bool a_processExit = false);

        // Load settings from MCM INI
        void LoadSettings();

        // Overwrite the user's settings file with the defaults, flag included
        void ResetUserSettings();

        void SetPapyrusVM(RE::BSScript::IVirtualMachine* a_vm) { m_papyrusVM = a_vm; }

        // The callback that processes controller state
        // Returns bitmask (always 0xFFFFFFFFFFFFFFFF - we modify state directly)
        uint64_t ProcessControllerState(bool isLeft, vr::VRControllerState_t* state);

        // Heisenberg's private controller state (Grab bindings)
        uint64_t ProcessHeisenbergControllerState(bool isLeft, vr::VRControllerState_t* state);
        // Returns true if a Grab binding owns the private interaction state
        bool ProcessHeisenbergInteractionState(bool isLeft, const vr::VRControllerState_t* rawState,
                                               vr::VRControllerState_t* interactionState);
        void SetPrivateHeisenbergStateEnabled(bool enabled);

        // Configuration
        void SetEnabled(bool enabled) { m_enabled = enabled; }
        bool IsEnabled() const { return m_enabled; }

        void SetActionBinding(GameAction action, InputSource source, OutputType output, InputMode mode = InputMode::kPress);
        ActionBinding GetActionBinding(GameAction action) const;

        void SetLongHoldTime(float seconds) { m_holdTime = seconds; }
        float GetLongHoldTime() const { return m_holdTime; }

        void SetHapticConfirmation(bool enabled) { m_hapticConfirmation = enabled; }
        bool GetHapticConfirmation() const { return m_hapticConfirmation; }

        ActionBinding GetMenuBinding(MenuAction action) const;
        void SetMenuBinding(MenuAction action, InputSource source, OutputType output, InputMode mode = InputMode::kPress);

    private:
        InputRemapper() = default;
        ~InputRemapper() = default;
        InputRemapper(const InputRemapper&) = delete;
        InputRemapper& operator=(const InputRemapper&) = delete;

        using GameBindings = std::array<ActionBinding, static_cast<size_t>(GameAction::kCount)>;
        static constexpr size_t kGameCount = static_cast<size_t>(GameAction::kCount);
        static constexpr size_t kMenuCount = static_cast<size_t>(MenuAction::kCount);
        static constexpr size_t kSourceCount = static_cast<size_t>(InputSource::kCount);

        bool m_initialized = false;
        bool m_enabled = false;
        bool m_privateHeisenbergStateEnabled = false;

        // Settings are read on every poll and replaced as a whole by LoadSettings.
        // Lock order: m_settingsMutex, then m_runtimeMutex.
        mutable std::shared_mutex m_settingsMutex;
        mutable std::mutex m_runtimeMutex;

        // Grenade held through the wand grip gate
        bool m_grenadeGateDown = false;
        bool m_grenadeGateActivationConfirmed = false;
        std::chrono::steady_clock::time_point m_grenadeGateStartedAt{};
        std::chrono::steady_clock::time_point m_grenadeGateLastHeldAt{};

        // Bindings as the user set them, per profile
        GameBindings m_bindings;
        GameBindings m_commandBindings;
        std::array<ActionBinding, kMenuCount> m_menuBindings;
        bool m_commandModeEnabled = false;
        bool m_wasCommandMode = false;

        // The same with every binding that equals the action's own control in the current
        // controller mode and hand turned back into Default. Runtime state.
        GameBindings m_effectiveBindings;
        GameBindings m_effectiveCommandBindings;

        // What the effective bindings were built for
        int m_controllerMode = 1;
        bool m_controllerModeKnown = false;
        bool m_primaryIsLeft = false;
        std::uint32_t m_layoutGeneration = ~0u;
        bool m_contextBuilt = false;

        float m_holdTime = 0.3f;  // Default 300ms
        bool m_hapticConfirmation = true;
        ConsumptionPolicy m_defaultConsumption = ConsumptionPolicy::kSmart;

        bool m_sprintToggleActive = false;

        // One gesture slot per descriptor: game actions first, then menu actions
        GestureEngine m_gestureEngine{ kGameCount + kMenuCount };
        std::array<bool, kSourceCount> m_sourcePressed = {};
        std::array<bool, kSourceCount> m_sourceTouched = {};

        // The same for the private state Heisenberg reads
        GestureEngine m_heisenbergGestureEngine{ kGameCount };
        std::array<bool, kSourceCount> m_heisenbergSourcePressed = {};
        std::array<bool, kSourceCount> m_heisenbergSourceTouched = {};

        // Direction sources latch with hysteresis, per source
        std::array<bool, kSourceCount> m_directionLatched = {};
        // Analog presses latch the same way: trigger and grip, per hand
        std::array<bool, 2> m_triggerLatched = {};
        std::array<bool, 2> m_gripLatched = {};

        // Physical pulses stay down for a few polls, since more than one game call can read a state
        static constexpr std::chrono::milliseconds kMinimumPulse{ 30 };
        std::array<std::chrono::steady_clock::time_point, kGameCount + kMenuCount> m_pulseUntil{};

        // A short tap on a Hold binding gives the native control back, for this long
        static constexpr std::chrono::milliseconds kNativeTapReplay{ 40 };
        std::array<std::chrono::steady_clock::time_point, kSourceCount> m_replayUntil{};
        std::array<InputSource, kGameCount> m_replaySource{};

        // Take All: the transfer screen is opened first, then told to take everything
        std::chrono::steady_clock::time_point m_takeAllPendingUntil{};

        RE::BSScript::IVirtualMachine* m_papyrusVM = nullptr;
        void SyncMCMWithFile(const char* path);

        // What the last gameplay frame hid from the game, per hand (0 left, 1 right)
        struct HeldStrip
        {
            uint64_t pressed = 0;
            uint64_t touched = 0;
            bool triggerAxis = false;
            bool gripAxis = false;
        };
        static constexpr float kHeldStripAxisThreshold = 0.1f;
        std::array<HeldStrip, 2> m_heldStrip{};

        // The reverse: what the game saw held inside a menu stays visible after it closes, until
        // released, so a strip cannot hand the game a release nobody made
        std::array<uint64_t, 2> m_menuHeldPressed{};

        // Slot the Favorites wheel is being steered to with Previous and Next
        static constexpr int kNoFavoritesSlot = -1;
        static constexpr int kFavoritesSlotCount = 12;
        int m_favoritesSlot = kNoFavoritesSlot;

        bool m_menuSuppressionPaused = false;

        // Everything one poll strips from and adds to the state the game sees
        struct StateEdit
        {
            uint64_t stripPressed = 0;
            uint64_t stripTouched = 0;
            uint64_t addPressed = 0;
            uint64_t addTouched = 0;
            bool stripTriggerAxis = false;
            bool setTriggerAxis = false;
            bool stripGripAxis = false;
            bool setGripAxis = false;
            bool stripStickUp = false;
            bool stripStickDown = false;
            bool stripStickLeft = false;
            bool stripStickRight = false;
            bool setStickX = false;
            bool setStickY = false;
            float stickX = 0.0f;
            float stickY = 0.0f;
            bool setPad = false;
            float padX = 0.0f;
            float padY = 0.0f;
        };

        // Check if any menu is open (passthrough mode)
        bool IsMenuOpen() const;

        // Check if player is in companion command mode
        bool IsCompanionCommandMode() const;

        // Rebuilds the effective bindings when the controller mode, handedness or layout changed
        void RefreshControllerContext();
        void RebuildEffectiveBindings();
        GameBindings ActiveBindings(bool commandMode) const;

        // The native control of an action in the current controller mode, and how to deliver it
        NativeBinding GetNativeBinding(GameAction action) const;
        NativeBinding GetNativeMenuBinding(MenuAction action) const;
        OutputType ResolveNativeOutput(const NativeBinding& native) const;
        InputSource ResolveNativeSource(const NativeBinding& native) const;
        bool EqualsNativeControl(GameAction action, const ActionBinding& binding) const;

        // Process controller state during menu-specific contexts (Pipboy, Container)
        uint64_t ProcessMenuState(bool isLeft, vr::VRControllerState_t* state);

        // Check if any menu bindings are configured for the given DescriptorContext mask
        bool HasMenuBindings(uint32_t contextMask) const;

        // Check if an input source is currently active on this hand's controller
        // updateLatches false reads without moving the hysteresis state, for Heisenberg's own poll
        bool IsInputActive(InputSource source, bool isLeft, const vr::VRControllerState_t* state,
                           InputMode mode, const ControllerLayout& layout, bool updateLatches = true);

        // A direction of the stick or pad, with hysteresis and one sector per direction
        bool IsDirectionActive(InputSource source, float x, float y, bool updateLatch);

        // Convert input source to OpenVR button mask (for stripping)
        uint64_t GetInputMask(InputSource source, const ControllerLayout& layout) const;

        // Hold threshold of a binding sharing this binding's input, if there is one
        std::optional<std::chrono::milliseconds> GetHoldSiblingThreshold(
            GameAction action, const ActionBinding& binding, const GameBindings& bindings) const;

        // Reload and Grenade sharing one physical input
        bool IsSharedReloadGrenadePair(GameAction action, const ActionBinding& binding, const GameBindings& bindings) const;

        GestureConfig MakeGestureConfig(
            GameAction action, const ActionBinding& binding, std::optional<std::chrono::milliseconds> holdSiblingThreshold) const;

        // Check the descriptor's context mask against the current game state
        bool IsActionContextActive(GameAction action) const;

        // Bindings an earlier or more specific binding on the same control wins over this poll
        std::array<bool, kGameCount> ComputeShadowedBindings(const GameBindings& bindings) const;

        // Suppress the native events of remapped actions and configure the action gates
        void ConfigureSemanticSuppression(bool commandMode);

        bool UpdateGrenadeGateLifecycle(bool held, std::chrono::steady_clock::time_point now);
        void EndGrenadeGateLifecycle(std::chrono::steady_clock::time_point now);
        void StripHeldAcrossMenu(bool isLeft, vr::VRControllerState_t& state, const ControllerLayout& layout);

        // Strip an input source from the state the game sees
        void StripInputSource(InputSource source, bool isLeft, const vr::VRControllerState_t& state, InputMode signalMode,
                              const ControllerLayout& layout, StateEdit& edit) const;

        // Strip the native control of an action that was remapped away
        void StripNativeOutput(OutputType output, const ControllerLayout& layout, StateEdit& edit) const;

        // Apply an output to the controller state
        void ApplyOutput(OutputType output, const ControllerLayout& layout, StateEdit& edit) const;

        // Write a poll's edits into the state
        static void CommitStateEdit(const StateEdit& edit, const ControllerLayout& layout, vr::VRControllerState_t* state);

        // Log bindings that cannot work as configured
        void ValidateBindings() const;
        void LogDeliveryPaths() const;

        // Set hardcoded default bindings
        void SetDefaultBindings();

        // Write default settings to file (for reset to defaults)
        void WriteDefaultSettings(const char* path);

        // Determine if an InputSource is for the left hand, right hand, or either
        // Returns: -1 = left hand only, 1 = right hand only
        int GetInputHand(InputSource source) const;

        // Determine which hand an OutputType belongs to
        int GetOutputHand(OutputType output) const;

        // Get the button mask for an output type (0 if it's not a button output)
        uint64_t GetOutputButtonMask(OutputType output, const ControllerLayout& layout) const;
    };

    // ============================================================
    // Helper: Get action name for logging/MCM
    // ============================================================

    const char* GetActionName(GameAction action);
    const char* GetMenuActionName(MenuAction action);
    const char* GetInputSourceName(InputSource source);
    const char* GetOutputTypeName(OutputType output);

} // namespace F4VRControls
