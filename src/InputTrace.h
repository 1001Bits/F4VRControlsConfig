#pragma once

#include <openvr.h>

#include <chrono>

namespace F4VRControls::InputTrace
{
    // Logs raw input changes, what the game was handed, and fired bindings, for a while after
    // the game starts or a save loads. Changes only, so a log can be matched to a player's report.
    void StartFor(std::chrono::seconds a_duration);
    [[nodiscard]] bool Active();

    // The game's own poll, before and after the mod changed it
    void ObserveRaw(bool a_isLeft, const vr::VRControllerState_t& a_raw);
    void ObserveSent(bool a_isLeft, const vr::VRControllerState_t& a_raw, const vr::VRControllerState_t& a_sent);
}
