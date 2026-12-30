#include "ControllerLayout.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <string_view>

namespace F4VRControls
{
    namespace
    {
        std::string ReadString(vr::IVRSystem* a_system, vr::TrackedDeviceIndex_t a_index, vr::ETrackedDeviceProperty a_property)
        {
            char buffer[512]{};
            vr::ETrackedPropertyError error = vr::TrackedProp_Success;
            a_system->GetStringTrackedDeviceProperty(a_index, a_property, buffer, sizeof(buffer), &error);
            return error == vr::TrackedProp_Success ? std::string(buffer) : std::string();
        }

        std::string Lower(std::string a_text)
        {
            std::ranges::transform(a_text, a_text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return a_text;
        }

        bool Contains(const std::string& a_text, std::string_view a_part)
        {
            return a_text.find(a_part) != std::string::npos;
        }

        ControllerFamily FamilyOf(const ControllerDescription& a_description)
        {
            const auto type = Lower(a_description.controllerType);
            const auto profile = Lower(a_description.inputProfile);

            if (Contains(type, "knuckles") || Contains(type, "index") || Contains(profile, "indexcontroller")) {
                return ControllerFamily::kIndex;
            }
            if (Contains(type, "holographic") || Contains(profile, "holographic")) {
                return ControllerFamily::kWindowsMR;
            }
            if (Contains(type, "vive_controller") || Contains(profile, "vive_controller")) {
                return ControllerFamily::kVive;
            }
            if (Contains(type, "oculus_touch") || Contains(type, "touch") || Contains(profile, "touch")) {
                return ControllerFamily::kTouch;
            }
            return ControllerFamily::kUnknown;
        }

        // Same rule as the game: exact names, anything else counts as lighthouse
        int DeviceModeOf(const std::string& a_trackingSystem)
        {
            const auto name = Lower(a_trackingSystem);
            if (name == "oculus") {
                return 1;
            }
            if (name == "holographic") {
                return 2;
            }
            return 0;
        }

        int FirstAxis(const std::array<AxisKind, kAxisCount>& a_axes, AxisKind a_kind, int a_skip = -1)
        {
            for (int i = 0; i < kAxisCount; ++i) {
                if (i != a_skip && a_axes[i] == a_kind) {
                    return i;
                }
            }
            return -1;
        }

        void ResolveAxes(ControllerLayout& a_layout)
        {
            const auto& axes = a_layout.axes;
            const int joystick = FirstAxis(axes, AxisKind::kJoystick);
            const int pad = FirstAxis(axes, AxisKind::kTrackPad);

            a_layout.padAxis = pad;
            a_layout.triggerAxis = axes[1] == AxisKind::kTrigger ? 1 : FirstAxis(axes, AxisKind::kTrigger);
            a_layout.gripAxis = -1;

            switch (a_layout.family) {
            case ControllerFamily::kIndex:
            case ControllerFamily::kVive:
                // The stock legacy bindings put the stick, the pad or both on axis 0
                a_layout.stickAxis = 0;
                break;
            case ControllerFamily::kWindowsMR:
                a_layout.stickAxis = joystick >= 0 ? joystick : 0;
                break;
            case ControllerFamily::kTouch:
                a_layout.stickAxis = joystick >= 0 ? joystick : 0;
                a_layout.gripAxis = axes[2] == AxisKind::kTrigger ? 2 : -1;
                break;
            default:
                a_layout.stickAxis = joystick >= 0 ? joystick : (pad >= 0 ? pad : 0);
                a_layout.gripAxis = FirstAxis(axes, AxisKind::kTrigger, a_layout.triggerAxis);
                break;
            }

            // Only a real analog trigger can tell a phantom trigger bit from a pull
            a_layout.faceButtonSetsTriggerBit =
                a_layout.triggerAxis >= 0 && axes[a_layout.triggerAxis] == AxisKind::kTrigger;
        }
    }

    ControllerLayouts& ControllerLayouts::GetSingleton()
    {
        static ControllerLayouts instance;
        return instance;
    }

    void ControllerLayouts::Refresh(vr::IVRSystem* a_system, vr::TrackedDeviceIndex_t a_left, vr::TrackedDeviceIndex_t a_right)
    {
        std::array<ControllerLayout, 2> layouts{};
        std::array<ControllerDescription, 2> descriptions{};
        const std::array<vr::TrackedDeviceIndex_t, 2> indices{ a_left, a_right };

        for (std::size_t side = 0; side < 2; ++side) {
            auto& layout = layouts[side];
            auto& description = descriptions[side];
            layout.index = indices[side];

            if (!a_system || layout.index == vr::k_unTrackedDeviceIndexInvalid) {
                continue;
            }

            description.trackingSystem = ReadString(a_system, layout.index, vr::Prop_TrackingSystemName_String);
            description.controllerType = ReadString(a_system, layout.index, vr::Prop_ControllerType_String);
            description.model = ReadString(a_system, layout.index, vr::Prop_ModelNumber_String);
            description.inputProfile = ReadString(a_system, layout.index, vr::Prop_InputProfilePath_String);

            vr::ETrackedPropertyError error = vr::TrackedProp_Success;
            layout.supportedButtons = a_system->GetUint64TrackedDeviceProperty(
                layout.index, vr::Prop_SupportedButtons_Uint64, &error);
            if (error != vr::TrackedProp_Success) {
                layout.supportedButtons = ~0ull;
            }

            for (int axis = 0; axis < kAxisCount; ++axis) {
                error = vr::TrackedProp_Success;
                const auto kind = a_system->GetInt32TrackedDeviceProperty(
                    layout.index,
                    static_cast<vr::ETrackedDeviceProperty>(vr::Prop_Axis0Type_Int32 + axis),
                    &error);
                layout.axes[axis] = error == vr::TrackedProp_Success ? static_cast<AxisKind>(kind) : AxisKind::kNone;
            }

            // Without properties, assume the common stick, trigger, grip layout
            if (std::ranges::all_of(layout.axes, [](AxisKind kind) { return kind == AxisKind::kNone; })) {
                layout.axes = { AxisKind::kJoystick, AxisKind::kTrigger, AxisKind::kTrigger, AxisKind::kNone, AxisKind::kNone };
            }

            layout.family = FamilyOf(description);
            layout.deviceMode = DeviceModeOf(description.trackingSystem);
            ResolveAxes(layout);
            layout.known = true;
        }

        // Read again on every game load; only a real change counts, since it resets the bindings
        std::scoped_lock lock(m_lock);
        if (layouts == m_layouts && descriptions == m_descriptions) {
            return;
        }
        m_layouts = layouts;
        m_descriptions = descriptions;
        m_axisSeen = {};
        m_generation.fetch_add(1, std::memory_order_acq_rel);
    }

    void ControllerLayouts::Observe(bool a_isLeft, const vr::VRControllerState_t& a_state)
    {
        const std::size_t side = a_isLeft ? 0 : 1;

        std::scoped_lock lock(m_lock);
        auto& layout = m_layouts[side];
        if (!layout.known || layout.family != ControllerFamily::kUnknown) {
            return;
        }

        auto& seen = m_axisSeen[side];
        for (int axis = 0; axis < kAxisCount; ++axis) {
            const auto& value = a_state.rAxis[axis];
            if (std::fabs(value.x) > 0.25f || std::fabs(value.y) > 0.25f ||
                (a_state.ulButtonTouched & ControllerLayout::AxisButton(axis)) != 0) {
                seen[axis] = true;
            }
        }

        // A joystick the properties promised that never moves, while axis 0 does: the binding put it there
        if (layout.stickAxis > 0 && !seen[layout.stickAxis] && seen[0] &&
            (layout.axes[0] == AxisKind::kTrackPad || layout.axes[0] == AxisKind::kJoystick)) {
            layout.stickAxis = 0;
            m_generation.fetch_add(1, std::memory_order_acq_rel);
        }
    }

    ControllerLayout ControllerLayouts::Get(bool a_isLeft) const
    {
        std::scoped_lock lock(m_lock);
        return m_layouts[a_isLeft ? 0 : 1];
    }

    ControllerDescription ControllerLayouts::Describe(bool a_isLeft) const
    {
        std::scoped_lock lock(m_lock);
        return m_descriptions[a_isLeft ? 0 : 1];
    }

    const char* GetControllerFamilyName(ControllerFamily a_family)
    {
        switch (a_family) {
        case ControllerFamily::kTouch:
            return "Touch";
        case ControllerFamily::kIndex:
            return "Index";
        case ControllerFamily::kVive:
            return "Vive";
        case ControllerFamily::kWindowsMR:
            return "Windows MR";
        default:
            return "unknown";
        }
    }

    const char* GetAxisKindName(AxisKind a_kind)
    {
        switch (a_kind) {
        case AxisKind::kTrackPad:
            return "pad";
        case AxisKind::kJoystick:
            return "stick";
        case AxisKind::kTrigger:
            return "trigger";
        default:
            return "-";
        }
    }
}
