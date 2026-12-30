#include "InputTrace.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <string>

namespace F4VRControls::InputTrace
{
    namespace
    {
        using Clock = std::chrono::steady_clock;

        std::atomic<std::int64_t> g_until{ 0 };
        std::atomic<bool> g_endLogged{ true };

        std::int64_t Now()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
        }

        // Per hand, written only from the input thread
        struct HandTrace
        {
            bool seen = false;
            std::uint64_t pressed = 0;
            std::uint64_t touched = 0;
            std::array<int, 5> stickZone{};
            std::array<int, 5> pullZone{};
            std::uint64_t hiddenPressed = 0;
            std::uint64_t hiddenTouched = 0;
            std::uint64_t addedPressed = 0;
            std::uint64_t addedTouched = 0;
            std::array<bool, 5> axisOverridden{};
        };
        std::array<HandTrace, 2> g_hands{};

        const char* BitName(int a_bit)
        {
            switch (a_bit) {
            case 0: return "system";
            case 1: return "menu(B/Y)";
            case 2: return "grip";
            case 7: return "A/X";
            case 32: return "axis0";
            case 33: return "axis1(trigger)";
            case 34: return "axis2";
            case 35: return "axis3";
            case 36: return "axis4";
            default: return nullptr;
            }
        }

        std::string DescribeBits(std::uint64_t a_bits)
        {
            std::string text;
            for (int bit = 0; bit < 64; ++bit) {
                if ((a_bits & (1ull << bit)) == 0) {
                    continue;
                }
                if (!text.empty()) {
                    text += ' ';
                }
                const char* name = BitName(bit);
                text += name ? fmt::format("{}:{}", bit, name) : fmt::format("{}", bit);
            }
            return text.empty() ? "-" : text;
        }

        // 0 rest, 1 up, 2 down, 3 left, 4 right
        int StickZone(const vr::VRControllerAxis_t& a_axis)
        {
            const float x = a_axis.x;
            const float y = a_axis.y;
            if (std::fabs(x) < 0.5f && std::fabs(y) < 0.5f) {
                return 0;
            }
            if (std::fabs(y) >= std::fabs(x)) {
                return y > 0 ? 1 : 2;
            }
            return x < 0 ? 3 : 4;
        }

        // 0 released, 1 partly, 2 fully
        int PullZone(float a_value)
        {
            return a_value < 0.2f ? 0 : a_value < 0.8f ? 1 : 2;
        }

        const char* StickZoneName(int a_zone)
        {
            static constexpr std::array<const char*, 5> kNames{ "rest", "up", "down", "left", "right" };
            return kNames[static_cast<std::size_t>(a_zone)];
        }

        const char* PullZoneName(int a_zone)
        {
            static constexpr std::array<const char*, 3> kNames{ "released", "half", "full" };
            return kNames[static_cast<std::size_t>(a_zone)];
        }
    }

    void StartFor(std::chrono::seconds a_duration)
    {
        g_until.store(Now() + std::chrono::duration_cast<std::chrono::milliseconds>(a_duration).count(), std::memory_order_release);
        g_endLogged.store(false, std::memory_order_release);
        spdlog::info("[Trace] Input trace on for {} minutes: raw input, what the game gets, and fired bindings",
            a_duration.count() / 60);
    }

    bool Active()
    {
        if (Now() < g_until.load(std::memory_order_acquire)) {
            return true;
        }
        if (!g_endLogged.exchange(true, std::memory_order_acq_rel)) {
            spdlog::info("[Trace] Input trace ended");
        }
        return false;
    }

    void ObserveRaw(bool a_isLeft, const vr::VRControllerState_t& a_raw)
    {
        auto& hand = g_hands[a_isLeft ? 0 : 1];
        const char* side = a_isLeft ? "Left" : "Right";

        const std::uint64_t pressedOn = a_raw.ulButtonPressed & ~hand.pressed;
        const std::uint64_t pressedOff = hand.pressed & ~a_raw.ulButtonPressed;
        const std::uint64_t touchedOn = a_raw.ulButtonTouched & ~hand.touched;
        const std::uint64_t touchedOff = hand.touched & ~a_raw.ulButtonTouched;

        if (!hand.seen || pressedOn || pressedOff) {
            spdlog::info("[Trace] {} raw pressed +[{}] -[{}]", side, DescribeBits(pressedOn), DescribeBits(pressedOff));
        }
        if (touchedOn || touchedOff) {
            spdlog::info("[Trace] {} raw touched +[{}] -[{}]", side, DescribeBits(touchedOn), DescribeBits(touchedOff));
        }

        for (std::size_t axis = 0; axis < hand.stickZone.size(); ++axis) {
            const int stick = StickZone(a_raw.rAxis[axis]);
            const int pull = PullZone(a_raw.rAxis[axis].x);
            if (stick != hand.stickZone[axis]) {
                spdlog::info("[Trace] {} raw axis{} {} ({:.2f}, {:.2f})",
                    side, axis, StickZoneName(stick), a_raw.rAxis[axis].x, a_raw.rAxis[axis].y);
            } else if (pull != hand.pullZone[axis] && std::fabs(a_raw.rAxis[axis].y) < 0.2f) {
                spdlog::info("[Trace] {} raw axis{} {} ({:.2f})", side, axis, PullZoneName(pull), a_raw.rAxis[axis].x);
            }
            hand.stickZone[axis] = stick;
            hand.pullZone[axis] = pull;
        }

        hand.pressed = a_raw.ulButtonPressed;
        hand.touched = a_raw.ulButtonTouched;
        hand.seen = true;
    }

    void ObserveSent(bool a_isLeft, const vr::VRControllerState_t& a_raw, const vr::VRControllerState_t& a_sent)
    {
        auto& hand = g_hands[a_isLeft ? 0 : 1];
        const char* side = a_isLeft ? "Left" : "Right";

        const std::uint64_t hiddenPressed = a_raw.ulButtonPressed & ~a_sent.ulButtonPressed;
        const std::uint64_t hiddenTouched = a_raw.ulButtonTouched & ~a_sent.ulButtonTouched;
        const std::uint64_t addedPressed = a_sent.ulButtonPressed & ~a_raw.ulButtonPressed;
        const std::uint64_t addedTouched = a_sent.ulButtonTouched & ~a_raw.ulButtonTouched;

        if (hiddenPressed != hand.hiddenPressed || addedPressed != hand.addedPressed ||
            hiddenTouched != hand.hiddenTouched || addedTouched != hand.addedTouched) {
            spdlog::info("[Trace] {} to game: hidden pressed [{}] touched [{}], added pressed [{}] touched [{}]",
                side, DescribeBits(hiddenPressed), DescribeBits(hiddenTouched),
                DescribeBits(addedPressed), DescribeBits(addedTouched));
            hand.hiddenPressed = hiddenPressed;
            hand.hiddenTouched = hiddenTouched;
            hand.addedPressed = addedPressed;
            hand.addedTouched = addedTouched;
        }

        for (std::size_t axis = 0; axis < hand.axisOverridden.size(); ++axis) {
            const bool overridden = std::fabs(a_raw.rAxis[axis].x - a_sent.rAxis[axis].x) > 0.05f ||
                std::fabs(a_raw.rAxis[axis].y - a_sent.rAxis[axis].y) > 0.05f;
            if (overridden != hand.axisOverridden[axis]) {
                if (overridden) {
                    spdlog::info("[Trace] {} to game: axis{} ({:.2f}, {:.2f}) instead of ({:.2f}, {:.2f})",
                        side, axis, a_sent.rAxis[axis].x, a_sent.rAxis[axis].y, a_raw.rAxis[axis].x, a_raw.rAxis[axis].y);
                } else {
                    spdlog::info("[Trace] {} to game: axis{} as read", side, axis);
                }
                hand.axisOverridden[axis] = overridden;
            }
        }
    }
}
