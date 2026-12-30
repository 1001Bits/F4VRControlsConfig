#pragma once

#include <cstdint>

namespace F4VRControls
{
    enum class ReadyWeaponDispatch : std::uint8_t
    {
        kNativeDraw,
        kDirectHolster
    };

    // A drawn weapon is holstered directly; a holstered one goes through the native ReadyWeapon event.
    [[nodiscard]] constexpr ReadyWeaponDispatch SelectReadyWeaponDispatch(bool weaponDrawn) noexcept
    {
        return weaponDrawn ? ReadyWeaponDispatch::kDirectHolster : ReadyWeaponDispatch::kNativeDraw;
    }

} // namespace F4VRControls
