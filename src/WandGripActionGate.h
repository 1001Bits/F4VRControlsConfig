#pragma once

#include <cstddef>
#include <cstdint>

namespace F4VRControls
{
    // ============================================================
    // WandGripActionGate - keeps the physical WandGrip event away
    // from the ReadyWeaponHandler and MeleeThrowHandler when reload
    // or grenade are remapped, and feeds those handlers synthetic
    // WandGrip events through their current OnButtonEvent virtual.
    //
    // Queue* may be called from any thread. The queues drain on the
    // game's input thread, the only place the handlers may be
    // re-entered.
    // ============================================================
    class WandGripActionGate final
    {
    public:
        enum class GrenadePhase : std::uint8_t
        {
            kPressed,
            kHeld,
            kReleased
        };

        enum class DispatchResult : std::uint8_t
        {
            kDispatched,
            kQueued,
            kNotInstalled,
            kStopping,
            kQueueFull
        };

        struct State
        {
            bool installed = false;
            bool stopping = false;
            bool reloadRemapped = false;
            bool grenadeRemapped = false;
            bool ownsReadyWeaponSlot = false;
            bool ownsMeleeThrowSlot = false;
            std::uint32_t inputThreadID = 0;
            std::size_t queuedReloadEvents = 0;
            std::size_t queuedGrenadeEvents = 0;
        };

        static WandGripActionGate& GetSingleton();

        bool Install();
        bool Uninstall();

        void Configure(bool a_reloadRemapped, bool a_grenadeRemapped);

        DispatchResult FeedReloadPress(float a_heldSeconds);
        DispatchResult FeedGrenade(GrenadePhase a_phase, float a_heldSeconds);

        bool QueueReloadPress(float a_heldSeconds);
        bool QueueGrenade(GrenadePhase a_phase, float a_heldSeconds);
        bool PumpQueuedOnInputThread();
        bool PumpQueuedFromPlayerControlsInputThread();
        void ClearQueued() noexcept;

        // Stop the grip from drawing a holstered weapon, for when Draw Weapon has its own control.
        // Reload lives in the same handler and keeps working on a drawn weapon.
        void SetBlockGripWeaponDraw(bool a_block) noexcept;

        [[nodiscard]] State GetState() const;
        [[nodiscard]] bool IsInstalled() const;
        [[nodiscard]] bool IsQuickContainerOpenFromCapturedHandler() const;

        WandGripActionGate(const WandGripActionGate&) = delete;
        WandGripActionGate(WandGripActionGate&&) = delete;
        WandGripActionGate& operator=(const WandGripActionGate&) = delete;
        WandGripActionGate& operator=(WandGripActionGate&&) = delete;

    private:
        WandGripActionGate() = default;
    };

} // namespace F4VRControls
