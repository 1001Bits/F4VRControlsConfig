#pragma once

namespace F4VRControls
{
    // The trigger button bit also fires for the face buttons with the axis at rest,
    // so it only counts as a trigger press once the axis has moved.
    [[nodiscard]] constexpr bool IsTriggerPressActive(bool buttonPressed, float axis) noexcept
    {
        return axis > 0.5f || (buttonPressed && axis >= 0.1f);
    }

    // The same with hysteresis, so a pull resting near the threshold does not flicker
    [[nodiscard]] constexpr bool IsTriggerPressLatched(bool latched, bool buttonPressed, float axis) noexcept
    {
        if (buttonPressed && axis >= 0.1f) {
            return true;
        }
        return latched ? axis > 0.45f : axis > 0.55f;
    }

    // A grip squeeze on its analog axis, released lower than it engages
    [[nodiscard]] constexpr bool IsGripPressLatched(bool latched, float axis) noexcept
    {
        return latched ? axis > 0.4f : axis > 0.6f;
    }

} // namespace F4VRControls

namespace F4VRControls::DirectionPolicy
{
    // A direction engages past this deflection, inside its 90 degree sector, and lets go below
    // the release deflection or once the push has turned well into a neighbouring sector
    inline constexpr float kEngage = 0.5f;
    inline constexpr float kRelease = 0.4f;
    inline constexpr float kSectorSlack = 1.25f;

    enum class Direction
    {
        kUp,
        kDown,
        kLeft,
        kRight
    };

    // The push along this direction against the strongest push across it
    [[nodiscard]] constexpr bool IsActive(bool latched, Direction direction, float x, float y) noexcept
    {
        const float along = direction == Direction::kUp ? y : direction == Direction::kDown ? -y : direction == Direction::kRight ? x : -x;
        const float across = (direction == Direction::kUp || direction == Direction::kDown) ? (x < 0 ? -x : x) : (y < 0 ? -y : y);
        if (latched) {
            return along > kRelease && along * kSectorSlack >= across;
        }
        return along > kEngage && along >= across;
    }

} // namespace F4VRControls::DirectionPolicy
