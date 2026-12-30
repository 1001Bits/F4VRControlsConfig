#pragma once

#include <cstdint>
#include <string_view>

namespace F4VRControls
{
    enum class ActionReceiverKind : std::uint8_t
    {
        kAttack,
        kActivate,
        kVats
    };

    // The events each receiver owns. Anything else keeps its native
    // ShouldHandleEvent answer, including the wand events of other receivers.
    [[nodiscard]] constexpr bool IsReceiverActionEvent(ActionReceiverKind a_kind, std::string_view a_eventName)
    {
        switch (a_kind) {
        case ActionReceiverKind::kAttack:
            return a_eventName == "PrimaryAttack" || a_eventName == "WandTrigger";

        case ActionReceiverKind::kActivate:
            return a_eventName == "Activate" || a_eventName == "WandAccept";

        // MenuOpenHandler takes WandGrip only while the Pip-Boy is open, which is not VATS
        case ActionReceiverKind::kVats:
            return a_eventName == "VATS";

        default:
            return false;
        }
    }

    [[nodiscard]] constexpr std::uint32_t ReceiverConfigurationBit(ActionReceiverKind a_kind)
    {
        switch (a_kind) {
        case ActionReceiverKind::kAttack:
            return 1u << 0;
        case ActionReceiverKind::kActivate:
            return 1u << 1;
        case ActionReceiverKind::kVats:
            return 1u << 2;
        default:
            return 0;
        }
    }

    // Synthetic events from SemanticInputRouter always reach the receiver,
    // that is how a remapped action still fires.
    [[nodiscard]] constexpr bool ShouldBlockReceiverAction(
        ActionReceiverKind a_kind,
        std::string_view a_eventName,
        bool a_isSynthetic,
        std::uint32_t a_configuration)
    {
        return !a_isSynthetic && (a_configuration & ReceiverConfigurationBit(a_kind)) != 0 && IsReceiverActionEvent(a_kind, a_eventName);
    }

} // namespace F4VRControls
