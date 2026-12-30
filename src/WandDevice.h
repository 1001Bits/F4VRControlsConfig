#pragma once

#include "VRInputHook.h"

#include <cstddef>
#include <cstdint>
#include <optional>

namespace F4VRControls
{
    enum class Wand
    {
        kPrimary,
        kSecondary
    };

    // VR's PlayerCharacter holds the hand of each wand: 0 left, 1 right. -1 before there is a player.
    inline int GetWandHand(Wand a_wand)
    {
        constexpr std::size_t kPrimaryWandHand = 0x8CC;
        constexpr std::size_t kSecondaryWandHand = 0x8D0;

        const auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) {
            return -1;
        }

        return *reinterpret_cast<const std::int32_t*>(
            reinterpret_cast<const std::uint8_t*>(player) +
            (a_wand == Wand::kPrimary ? kPrimaryWandHand : kSecondaryWandHand));
    }

    inline bool IsPrimaryWandLeft()
    {
        return GetWandHand(Wand::kPrimary) == 0;
    }

    // The game picks this once from the headset's tracking system: 0 for lighthouse headsets such
    // as Vive and Index, 1 for Oculus, 2 for Windows Mixed Reality. Many of its handlers read
    // different controls depending on it. Empty until the game has set up its VR data.
    inline std::optional<int> TryGetControllerMode()
    {
        constexpr std::uintptr_t kVrDataPointer = 0x59429C0;
        constexpr std::size_t kControllerMode = 0x260;

        static REL::Relocation<std::uintptr_t> pointer{ REL::Offset(kVrDataPointer) };
        const auto vrData = *reinterpret_cast<const std::uintptr_t*>(pointer.address());
        if (!vrData) {
            return std::nullopt;
        }
        return *reinterpret_cast<const std::int32_t*>(vrData + kControllerMode);
    }

    inline int GetControllerMode()
    {
        return TryGetControllerMode().value_or(0);
    }

    inline const char* GetControllerModeName(int a_mode)
    {
        switch (a_mode) {
        case 0:
            return "Vive/Index family";
        case 1:
            return "Oculus";
        case 2:
            return "Windows Mixed Reality";
        default:
            return "unknown";
        }
    }

    // The game turns an event's device id into a hand with
    // IVRSystem::GetControllerRoleForTrackedDeviceIndex, and many of its handlers compare that
    // hand with the wand they expect. Device 0 is the headset, so it matches neither wand.
    // Returns 0 until the player and both controllers are known.
    inline int GetWandDeviceID(Wand a_wand)
    {
        int hand = GetWandHand(a_wand);
        auto& hook = VRInputHook::GetSingleton();

        // Before there is a player, the default layout: primary right, secondary left
        if (hand != 0 && hand != 1) {
            hand = a_wand == Wand::kPrimary ? 1 : 0;
        }

        vr::TrackedDeviceIndex_t index = hand == 0 ? hook.GetLeftControllerIndex() : hook.GetRightControllerIndex();

        // The cache fills on the first hooked poll. Until then the system itself knows.
        if (index == vr::k_unTrackedDeviceIndexInvalid) {
            if (auto* system = hook.GetRealVRSystem()) {
                index = system->GetTrackedDeviceIndexForControllerRole(
                    hand == 0 ? vr::TrackedControllerRole_LeftHand : vr::TrackedControllerRole_RightHand);
            }
        }

        return index == vr::k_unTrackedDeviceIndexInvalid ? 0 : static_cast<int>(index);
    }
}
