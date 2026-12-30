#pragma once

#include <chrono>
#include <cstddef>
#include <vector>

namespace F4VRControls
{
    enum class GestureMode
    {
        kPress,
        kHold,
        kTouch
    };

    enum class GestureBehavior
    {
        kPulse,
        kContinuous,
        kToggle
    };

    enum class GestureConsumption
    {
        kSmart,
        kExclusive,
        kPassthrough,
        kOnActivation
    };

    struct GestureConfig
    {
        GestureMode mode = GestureMode::kPress;
        GestureBehavior behavior = GestureBehavior::kPulse;
        GestureConsumption consumption = GestureConsumption::kSmart;
        std::chrono::milliseconds holdTime{ 0 };
        bool deferPressForHoldSibling = false;
    };

    struct GestureSnapshot
    {
        bool physicalDown = false;
        bool gestureDown = false;
        bool active = false;
        bool activated = false;
        bool consumeSource = false;
        bool consumeModifier = false;
        bool toggled = false;
    };

    /**
     * Per-binding gesture state machine.
     * Turns the raw down state of a binding into press, hold and touch gestures with pulse,
     * continuous or toggle output, and decides whether the source and modifier inputs are
     * consumed while that happens. State is kept per binding index, and an index outside the
     * table reads as an empty snapshot.
     */
    class GestureEngine
    {
    public:
        using Clock = std::chrono::steady_clock;
        using TimePoint = Clock::time_point;

        explicit GestureEngine(std::size_t bindingCount);

        void Resize(std::size_t bindingCount);

        // Forget one binding, or all of them
        void Reset(std::size_t binding);
        void Reset();

        // Forget one binding, and ignore its source until the next time it is seen released.
        // For menu changes, where a button can stay down the whole way through. A toggle keeps
        // its state, so a toggled sprint survives opening a menu.
        void SuppressUntilRelease(std::size_t binding);
        void SuppressAllUntilRelease();

        // Drop a press that is still deferred, so its release fires nothing
        void CancelPending(std::size_t binding);

        // Advance one binding by one input frame
        GestureSnapshot Observe(
            std::size_t binding,
            bool physicalDown,
            bool modifierDown,
            const GestureConfig& config,
            TimePoint now);

        // Read one binding without advancing it
        GestureSnapshot Snapshot(std::size_t binding, const GestureConfig& config) const;

        // One-shot outputs, each cleared by reading it
        bool TakePulse(std::size_t binding);
        bool TakeActivation(std::size_t binding);
        bool TakeRelease(std::size_t binding);

        // A Hold released before its hold time, which activated nothing
        bool TakeShortRelease(std::size_t binding);

    private:
        struct State
        {
            bool physicalDown = false;
            bool gestureDown = false;
            bool activatedThisGesture = false;
            bool outputActive = false;
            bool toggleActive = false;
            bool pulsePending = false;
            bool activationPending = false;
            bool releasePending = false;
            bool shortReleasePending = false;
            bool waitForRelease = false;
            bool sourceReserved = false;
            bool modifierReserved = false;
            TimePoint startedAt{};
        };

        std::vector<State> m_states;

        static bool ShouldConsume(const State& state, bool isModifier, const GestureConfig& config);
    };

} // namespace F4VRControls
