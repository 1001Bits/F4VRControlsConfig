#pragma once

namespace F4VRControls
{
    // ============================================================
    // ActionReceiverGate - answers ShouldHandleEvent for the Attack,
    // Activate and VATS receivers. A remapped physical button is
    // refused here, so the action does not fire, while its event
    // stays in the queue for every other consumer.
    // ============================================================
    class ActionReceiverGate final
    {
    public:
        struct State
        {
            bool installed = false;
            bool stopping = false;
            bool attackRemapped = false;
            bool activateRemapped = false;
            bool vatsRemapped = false;
            bool ownsAttackSlot = false;
            bool ownsActivateSlot = false;
            bool ownsVatsSlot = false;
        };

        static ActionReceiverGate& GetSingleton() noexcept;

        bool Install();
        bool Uninstall();

        void Configure(bool a_attackRemapped, bool a_activateRemapped, bool a_vatsRemapped);

        [[nodiscard]] State GetState() const;
        [[nodiscard]] bool IsInstalled() const;

        ActionReceiverGate(const ActionReceiverGate&) = delete;
        ActionReceiverGate(ActionReceiverGate&&) = delete;
        ActionReceiverGate& operator=(const ActionReceiverGate&) = delete;
        ActionReceiverGate& operator=(ActionReceiverGate&&) = delete;

    private:
        ActionReceiverGate() = default;
    };

} // namespace F4VRControls
