#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <string_view>

namespace F4VRControls
{
    // Engine receiver that consumes a named button event.
    enum class SemanticInputTarget : std::uint8_t
    {
        kPlayerControls,
        kMenuControls,
        kUI
    };

    // ============================================================
    // SemanticInputRouter - queues named button events
    //
    // Hooks PerformInputProcessing on PlayerControls, MenuControls
    // and UI. Each hook filters suppressed event names out of the
    // engine's input queue, prepends the synthetic ButtonEvents that
    // were requested since the last frame and calls the original.
    // ============================================================
    class SemanticInputRouter
    {
    public:
        static SemanticInputRouter& GetSingleton();

        SemanticInputRouter(const SemanticInputRouter&) = delete;
        SemanticInputRouter(SemanticInputRouter&&) = delete;
        SemanticInputRouter& operator=(const SemanticInputRouter&) = delete;
        SemanticInputRouter& operator=(SemanticInputRouter&&) = delete;

        bool Initialize();
        void Shutdown();
        bool IsInitialized() const;

        // True if a_event is one of the router's events being dispatched on this thread.
        static bool IsSyntheticEvent(const RE::InputEvent* a_event);

        // Asks for the wand the event's handler expects
        static constexpr int kAutoWandDevice = -1;

        void ConfigureSuppression(SemanticInputTarget a_target, std::string_view a_eventName, bool a_suppress);

        // While a menu is open the game's own controls apply, so nothing is filtered
        void SetSuppressionPaused(bool a_paused);

        void QueuePulse(SemanticInputTarget a_target, std::string_view a_eventName,
                        RE::INPUT_DEVICE a_device = RE::INPUT_DEVICE::kKeyboard, int a_idCode = -1, int a_deviceID = kAutoWandDevice);
        void QueueTimedHold(SemanticInputTarget a_target, std::string_view a_eventName, std::chrono::milliseconds a_duration,
                            RE::INPUT_DEVICE a_device = RE::INPUT_DEVICE::kKeyboard, int a_idCode = -1, int a_deviceID = kAutoWandDevice);
        void SetHeld(SemanticInputTarget a_target, std::string_view a_eventName, bool a_held,
                     RE::INPUT_DEVICE a_device = RE::INPUT_DEVICE::kKeyboard, int a_idCode = -1, int a_deviceID = kAutoWandDevice);

    private:
        struct Impl;

        SemanticInputRouter();
        ~SemanticInputRouter();

        std::unique_ptr<Impl> m_impl;
    };
}
