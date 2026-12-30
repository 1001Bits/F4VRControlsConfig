#include "GestureEngine.h"

#include <algorithm>
#include <utility>

namespace F4VRControls
{
    GestureEngine::GestureEngine(std::size_t bindingCount)
        : m_states(bindingCount)
    {}

    void GestureEngine::Resize(std::size_t bindingCount)
    {
        m_states.resize(bindingCount);
    }

    void GestureEngine::Reset()
    {
        std::ranges::fill(m_states, State{});
    }

    void GestureEngine::Reset(std::size_t binding)
    {
        if (binding < m_states.size()) {
            m_states[binding] = State{};
        }
    }

    void GestureEngine::SuppressAllUntilRelease()
    {
        for (auto& state : m_states) {
            state = State{};
            state.waitForRelease = true;
        }
    }

    void GestureEngine::SuppressUntilRelease(std::size_t binding)
    {
        if (binding < m_states.size()) {
            const bool toggle = m_states[binding].toggleActive;
            m_states[binding] = State{};
            m_states[binding].toggleActive = toggle;
            m_states[binding].outputActive = toggle;
            m_states[binding].waitForRelease = true;
        }
    }

    void GestureEngine::CancelPending(std::size_t binding)
    {
        if (binding < m_states.size() && m_states[binding].gestureDown) {
            m_states[binding].activatedThisGesture = true;
        }
    }

    GestureSnapshot GestureEngine::Observe(
        std::size_t binding,
        bool physicalDown,
        bool modifierDown,
        const GestureConfig& config,
        TimePoint now)
    {
        if (binding >= m_states.size()) {
            return {};
        }

        State& state = m_states[binding];

        if (state.waitForRelease) {
            if (physicalDown) {
                return {};
            }
            state.waitForRelease = false;
        }

        const bool gestureDown = physicalDown && modifierDown;
        const bool pressed = gestureDown && !state.gestureDown;
        const bool released = !gestureDown && state.gestureDown;

        state.physicalDown = physicalDown;

        // Letting go of one half of a combo must not hand the other half to the game as a new press
        state.sourceReserved = physicalDown && (state.sourceReserved || gestureDown);
        state.modifierReserved = modifierDown && (state.modifierReserved || gestureDown);

        if (pressed) {
            state.startedAt = now;
            state.activatedThisGesture = false;
            state.releasePending = false;

            if (config.mode != GestureMode::kHold &&
                !(config.mode == GestureMode::kPress && config.deferPressForHoldSibling)) {
                state.activatedThisGesture = true;
                state.activationPending = true;
                switch (config.behavior) {
                case GestureBehavior::kPulse:
                    state.pulsePending = true;
                    break;
                case GestureBehavior::kContinuous:
                    state.outputActive = true;
                    break;
                case GestureBehavior::kToggle:
                    state.toggleActive = !state.toggleActive;
                    state.outputActive = state.toggleActive;
                    state.pulsePending = true;
                    break;
                }
            }
        }

        // A hold activates as soon as it has been down long enough
        if (gestureDown && config.mode == GestureMode::kHold && !state.activatedThisGesture &&
            now - state.startedAt >= config.holdTime) {
            state.activatedThisGesture = true;
            state.activationPending = true;
            switch (config.behavior) {
            case GestureBehavior::kPulse:
                state.pulsePending = true;
                break;
            case GestureBehavior::kContinuous:
                state.outputActive = true;
                break;
            case GestureBehavior::kToggle:
                state.toggleActive = !state.toggleActive;
                state.outputActive = state.toggleActive;
                state.pulsePending = true;
                break;
            }
        }

        if (released) {
            const auto elapsed = now - state.startedAt;

            if (config.mode == GestureMode::kHold && !state.activatedThisGesture && elapsed < config.holdTime) {
                state.shortReleasePending = true;
            }

            if (config.mode == GestureMode::kHold && !state.activatedThisGesture && elapsed >= config.holdTime) {
                // Released on the frame the hold time was reached, so continuous output only gets one pulse
                state.activatedThisGesture = true;
                state.activationPending = true;
                switch (config.behavior) {
                case GestureBehavior::kPulse:
                    state.pulsePending = true;
                    break;
                case GestureBehavior::kContinuous:
                    state.pulsePending = true;
                    break;
                case GestureBehavior::kToggle:
                    state.toggleActive = !state.toggleActive;
                    state.outputActive = state.toggleActive;
                    state.pulsePending = true;
                    break;
                }
            }

            // A press deferred for its hold sibling fires here, on release, and only if it
            // stayed under the hold time. A longer gesture belongs to the sibling and
            // activates nothing. There is no later frame to keep continuous output up on,
            // so it gets one pulse instead.
            if (config.mode == GestureMode::kPress &&
                config.deferPressForHoldSibling &&
                !state.activatedThisGesture &&
                elapsed < config.holdTime) {
                state.activatedThisGesture = true;
                state.activationPending = true;
                switch (config.behavior) {
                case GestureBehavior::kPulse:
                    state.pulsePending = true;
                    break;
                case GestureBehavior::kContinuous:
                    state.pulsePending = true;
                    break;
                case GestureBehavior::kToggle:
                    state.toggleActive = !state.toggleActive;
                    state.outputActive = state.toggleActive;
                    state.pulsePending = true;
                    break;
                }
            }

            if (state.outputActive && config.behavior != GestureBehavior::kToggle) {
                state.outputActive = false;
                state.releasePending = state.activatedThisGesture;
            }
            state.activatedThisGesture = false;
        }

        state.gestureDown = gestureDown;
        return Snapshot(binding, config);
    }

    // Read-only view of a binding. The flags that matter to consumers stay set until the matching
    // Take call, so a pending pulse still reports as activated here.
    GestureSnapshot GestureEngine::Snapshot(std::size_t binding, const GestureConfig& config) const
    {
        if (binding >= m_states.size()) {
            return {};
        }

        const State& state = m_states[binding];
        return {
            state.physicalDown,
            state.gestureDown,
            state.outputActive,
            state.activatedThisGesture || state.pulsePending,
            ShouldConsume(state, false, config),
            ShouldConsume(state, true, config),
            state.toggleActive
        };
    }

    bool GestureEngine::TakePulse(std::size_t binding)
    {
        if (binding >= m_states.size()) {
            return false;
        }
        return std::exchange(m_states[binding].pulsePending, false);
    }

    bool GestureEngine::TakeActivation(std::size_t binding)
    {
        if (binding >= m_states.size()) {
            return false;
        }
        return std::exchange(m_states[binding].activationPending, false);
    }

    bool GestureEngine::TakeRelease(std::size_t binding)
    {
        if (binding >= m_states.size()) {
            return false;
        }
        return std::exchange(m_states[binding].releasePending, false);
    }

    bool GestureEngine::TakeShortRelease(std::size_t binding)
    {
        if (binding >= m_states.size()) {
            return false;
        }
        return std::exchange(m_states[binding].shortReleasePending, false);
    }

    // kExclusive always reserves the input and kPassthrough never does. kOnActivation reserves it
    // once the gesture has fired, until the gesture ends and every pending output has been taken.
    bool GestureEngine::ShouldConsume(
        const State& state,
        bool isModifier,
        const GestureConfig& config)
    {
        switch (config.consumption) {
        case GestureConsumption::kExclusive:
            return true;
        case GestureConsumption::kPassthrough:
            return false;
        case GestureConsumption::kOnActivation:
            return (state.gestureDown && (state.activatedThisGesture || state.outputActive || state.toggleActive)) ||
                state.pulsePending || state.activationPending;
        case GestureConsumption::kSmart:
        default:
            // Reserved from the moment the gesture is down, whether or not it has fired yet,
            // until the input itself is released
            return isModifier ? state.modifierReserved : state.sourceReserved;
        }
    }

} // namespace F4VRControls
