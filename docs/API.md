# F4VRControlsConfig - Plugin API Documentation

## Overview

F4VRControlsConfig exposes an API that provides access to the **original, unmodified** VR controller state before any button remapping is applied. This allows other mods (such as your mod for its functionality) to read accurate trigger/grip axis values even when the user has remapped those inputs.

## The Problem

F4VRControlsConfig hooks `IVRSystem::GetControllerState` to remap buttons. When a user remaps an action (e.g., Jump to Left Trigger), we strip the trigger axis to prevent the original action from firing. This causes other mods that read controller state to see zeroed axis values.

## The Solution

We store the original controller state **before** modification and expose it via F4SE inter-plugin messaging.

## Integration Steps

### 1. Copy the Header File

Copy `src/ControllerStateAPI.h` to your project, or include just the relevant definitions:

```cpp
#pragma once
#include <openvr.h>
#include <cstdint>

namespace F4VRControls
{
    // Message types
    constexpr uint32_t kMessage_RequestOriginalControllerState = 'ORCS';
    constexpr uint32_t kMessage_OriginalControllerStateAPI = 'OCSA';

    // API struct
    struct OriginalControllerStateAPI
    {
        uint32_t version = 1;
        const vr::VRControllerState_t* (*GetOriginalState)(bool isLeft) = nullptr;
    };
}
```

### 2. Add a Global API Pointer

```cpp
// Global pointer to the API (nullptr if F4VRControlsConfig not installed)
static F4VRControls::OriginalControllerStateAPI* g_originalStateAPI = nullptr;
```

### 3. Request the API in Your Message Handler

```cpp
void MessageHandler(F4SE::MessagingInterface::Message* msg)
{
    switch (msg->type)
    {
    case F4SE::MessagingInterface::kPostLoad:
        // Request the API from F4VRControlsConfig
        if (auto messaging = F4SE::GetMessagingInterface())
        {
            messaging->Dispatch(
                F4VRControls::kMessage_RequestOriginalControllerState,
                nullptr, 
                0,
                "F4VRControlsConfig"  // Target plugin name
            );
        }
        break;
    }
}

// Separate handler for inter-plugin messages
void InterPluginHandler(F4SE::MessagingInterface::Message* msg)
{
    if (msg->type == F4VRControls::kMessage_OriginalControllerStateAPI)
    {
        g_originalStateAPI = static_cast<F4VRControls::OriginalControllerStateAPI*>(msg->data);
        // API is now available!
    }
}
```

### 4. Register Both Handlers in F4SEPlugin_Load

```cpp
auto messaging = F4SE::GetMessagingInterface();
if (messaging)
{
    messaging->RegisterListener(MessageHandler);
    // Register to receive responses from F4VRControlsConfig
    messaging->RegisterListener("your mod", InterPluginHandler);  // Use your plugin name
}
```

### 5. Use the API to Get Original Controller State

```cpp
vr::VRControllerState_t GetControllerState(bool isLeft)
{
    vr::VRControllerState_t state{};
    
    // Get state from OpenVR (may be modified by F4VRControlsConfig)
    vr::VRSystem()->GetControllerState(deviceIndex, &state, sizeof(state));
    
    // If F4VRControlsConfig is installed, use original values for its functionality
    if (g_originalStateAPI && g_originalStateAPI->GetOriginalState)
    {
        const auto* original = g_originalStateAPI->GetOriginalState(isLeft);
        if (original)
        {
            // Use original axis values for its functionality
            // Axis 1 = Trigger, Axis 2 = Grip
            state.rAxis[1] = original->rAxis[1];  // Trigger
            state.rAxis[2] = original->rAxis[2];  // Grip
            
            // Optionally also restore thumbstick for thumb animation
            // state.rAxis[0] = original->rAxis[0];  // Thumbstick
        }
    }
    
    return state;
}
```

## API Reference

### OriginalControllerStateAPI

| Field | Type | Description |
|-------|------|-------------|
| `version` | `uint32_t` | API version (currently 1) |
| `GetOriginalState` | function pointer | Returns original unmodified controller state |

### GetOriginalState(bool isLeft)

**Parameters:**
- `isLeft`: `true` for left controller, `false` for right controller

**Returns:**
- Pointer to `vr::VRControllerState_t` with original values
- `nullptr` if state not yet captured (rare, first frame edge case)

**Important:** The returned pointer is valid until the next `GetControllerState` call. Copy any values you need immediately.

## Compatibility Notes

1. **Graceful Degradation**: If F4VRControlsConfig is not installed, `g_originalStateAPI` will be `nullptr`. Always check before using.

2. **Load Order**: The API request should be sent during `kPostLoad` to ensure F4VRControlsConfig is loaded.

3. **Thread Safety**: The original state is updated on the same thread as `GetControllerState` calls. No locking is needed if you read from the same thread.

## Axis Values Reference

| Axis Index | Usage |
|------------|-------|
| `rAxis[0].x` | Thumbstick X (-1 to 1) |
| `rAxis[0].y` | Thumbstick Y (-1 to 1) |
| `rAxis[1].x` | Trigger (0 to 1) |
| `rAxis[2].x` | Grip (0 to 1, Index controllers) |

## Questions?

Open an issue on the F4VRControlsConfig GitHub repository if you need help with integration.
