#pragma once

#include <openvr.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

namespace F4VRControls
{
    // vr::EVRControllerAxisType, as the game reads it per axis to pick the events it builds
    enum class AxisKind : std::int32_t
    {
        kNone = 0,
        kTrackPad = 1,
        kJoystick = 2,
        kTrigger = 3
    };

    enum class ControllerFamily : std::uint8_t
    {
        kUnknown,
        kTouch,
        kIndex,
        kVive,
        kWindowsMR
    };

    inline constexpr int kAxisCount = 5;

    // What one controller sends through legacy input, as far as the game and the mod can tell
    struct ControllerLayout
    {
        bool known = false;
        vr::TrackedDeviceIndex_t index = vr::k_unTrackedDeviceIndexInvalid;
        ControllerFamily family = ControllerFamily::kUnknown;
        std::array<AxisKind, kAxisCount> axes{};
        std::uint64_t supportedButtons = 0;

        // The game's mode for this device: 0 lighthouse and anything unknown, 1 oculus, 2 holographic
        int deviceMode = 0;

        // -1 when the controller has none
        int stickAxis = 0;
        int padAxis = -1;
        int triggerAxis = 1;
        int gripAxis = -1;

        // The trigger bit doubles as a face button under the Steam Frame's alternate binding
        bool faceButtonSetsTriggerBit = false;

        [[nodiscard]] static constexpr std::uint64_t AxisButton(int a_axis)
        {
            return a_axis < 0 || a_axis >= kAxisCount ? 0 : 1ull << (vr::k_EButton_Axis0 + a_axis);
        }

        friend bool operator==(const ControllerLayout&, const ControllerLayout&) = default;

        [[nodiscard]] bool HasTrackPad() const { return padAxis >= 0; }
        [[nodiscard]] bool StickIsTrackPad() const { return stickAxis >= 0 && axes[stickAxis] == AxisKind::kTrackPad; }
        [[nodiscard]] std::uint64_t StickButton() const { return AxisButton(stickAxis); }
        [[nodiscard]] std::uint64_t PadButton() const { return AxisButton(padAxis); }
        [[nodiscard]] std::uint64_t GripAxisButton() const { return AxisButton(gripAxis); }
    };

    struct ControllerDescription
    {
        std::string trackingSystem;
        std::string controllerType;
        std::string model;
        std::string inputProfile;

        friend bool operator==(const ControllerDescription&, const ControllerDescription&) = default;
    };

    class ControllerLayouts
    {
    public:
        static ControllerLayouts& GetSingleton();

        // Reads both controllers again. Cheap enough for each index change.
        void Refresh(vr::IVRSystem* a_system, vr::TrackedDeviceIndex_t a_left, vr::TrackedDeviceIndex_t a_right);

        // A stick or pad that reports data where the properties did not expect it moves the layout there
        void Observe(bool a_isLeft, const vr::VRControllerState_t& a_state);

        [[nodiscard]] ControllerLayout Get(bool a_isLeft) const;
        [[nodiscard]] ControllerDescription Describe(bool a_isLeft) const;

        // Bumped whenever a layout changes
        [[nodiscard]] std::uint32_t Generation() const { return m_generation.load(std::memory_order_acquire); }

    private:
        ControllerLayouts() = default;

        mutable std::mutex m_lock;
        std::array<ControllerLayout, 2> m_layouts{};
        std::array<ControllerDescription, 2> m_descriptions{};
        std::array<std::array<bool, kAxisCount>, 2> m_axisSeen{};
        std::atomic<std::uint32_t> m_generation{ 0 };
    };

    const char* GetControllerFamilyName(ControllerFamily a_family);
    const char* GetAxisKindName(AxisKind a_kind);
}
