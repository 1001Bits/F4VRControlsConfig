#pragma once

#include <cstdint>

namespace F4VRControls
{
    enum class WandRole : std::uint8_t
    {
        kPrimary,
        kSecondary
    };

    // The physical control the game reads for an action, independent of the hand
    enum class NativeControl : std::uint8_t
    {
        kNone,
        kTrigger,
        kGrip,
        kButtonA,
        kButtonMenu,
        kStickClick,
        kStickUp,
        kStickDown,
        kStickLeft,
        kStickRight,
        kPadClick,
        kPadTouchUp,
        kPadTouchDown,
        kPadTouchLeft,
        kPadTouchRight,
        kPadPressLeft,
        kPadPressRight
    };

    enum class Delivery : std::uint8_t
    {
        kPhysical,       // the native control goes into the controller state, the game builds its own event
        kRouter,         // a named event through SemanticInputRouter
        kGripGate,       // WandGripActionGate (Reload, Grenade)
        kTask,           // a game function on the task queue
        kHeisenberg,     // Heisenberg's private grab state
        kOpenFavorites,  // the Favorites menu opened directly
        kUnsupported     // nothing known that works in this controller mode
    };

    struct NativeBinding
    {
        WandRole role = WandRole::kPrimary;
        NativeControl control = NativeControl::kNone;
        Delivery delivery = Delivery::kPhysical;
        // Read from the handlers in Fallout4VR 1.2.72. False means carried over from mode 1.
        bool verified = true;
    };

    // Per controller mode (vrData+0x260: 0 lighthouse and unknown, 1 oculus, 2 holographic), from the
    // ShouldHandleEvent functions of the game's handlers:
    // - ActivateHandler 0xFCD4D0: mode 1 takes WandAccept (A), modes 0/2 only touchpad events.
    // - JumpHandler 0xFCDC70: mode 0 WandTrigger from the secondary wand, modes 1/2 primary stick up.
    // - SneakHandler 0xFCE880: mode 0 WandGrip from the secondary wand, modes 1/2 primary stick down.
    // - SprintHandler 0xFCEA90: secondary wand, mode 0 touchpad, mode 1 WandThumbClick, mode 2 WandGrip.
    // - MovementHandler 0xFCE2B0 and LookHandler 0xFCDEE0: mode 0 touchpad, modes 1/2 sticks.
    // - HUDRolloverModelSecondary 0xAC4100: SecondaryActivate from the secondary wand's grip, all modes.
    // - MenuOpenHandler 0x1328670: Pause, VATS and the Quick menus by name, any mode.
    inline constexpr int kControllerModeCount = 3;
}
