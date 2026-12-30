#pragma once

#include <openvr.h>
#include <algorithm>
#include <functional>
#include <memory>
#include <utility>
#include <vector>
#include <mutex>
#include <atomic>
#include <condition_variable>

namespace F4VRControls
{
    // ============================================================
    // VR Button Codes (OpenVR k_EButton_* values)
    // Button masks are 1 << buttonId
    // ============================================================
    namespace VRButtonMask
    {
        constexpr uint64_t kSystem      = 1ull << vr::k_EButton_System;           // Button 0
        constexpr uint64_t kMenu        = 1ull << vr::k_EButton_ApplicationMenu;  // Button 1 (B/Y)
        constexpr uint64_t kGrip        = 1ull << vr::k_EButton_Grip;             // Button 2
        constexpr uint64_t kTouchpad    = 1ull << vr::k_EButton_SteamVR_Touchpad; // Button 32 (Touchpad click)
        constexpr uint64_t kTrigger     = 1ull << vr::k_EButton_SteamVR_Trigger;  // Button 33 (Trigger)
        constexpr uint64_t kA           = 1ull << vr::k_EButton_A;                // Button 7 (A/X button)
        constexpr uint64_t kThumbstick  = 1ull << vr::k_EButton_Axis0;            // Button 32 (Thumbstick click, same as touchpad)
    }

    // ============================================================
    // Callback signature for controller state modification
    // The callback can modify the state directly.
    // Return a bitmask to AND with ulButtonPressed/ulButtonTouched.
    // Return 0xFFFFFFFFFFFFFFFF to allow all buttons (default).
    // ============================================================
    using ControllerStateCallback = std::function<uint64_t(bool isLeft, vr::VRControllerState_t* state)>;

    enum class ControllerRole : std::uint8_t
    {
        kUnknown,
        kLeft,
        kRight
    };

    // ============================================================
    // Game module address detection
    // Used to determine if GetControllerState is being called by
    // the game executable vs a mod DLL. Only game calls get our
    // remapping applied - mod calls see raw OpenVR input.
    // ============================================================
    inline bool IsGameModuleAddress(void* addr)
    {
        // Runs on every controller poll, so the game's own range is checked without a lookup
        static const std::pair<std::uintptr_t, std::uintptr_t> gameRange = [] {
            const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandle(nullptr));
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
            return std::pair{ base, base + nt->OptionalHeader.SizeOfImage };
        }();

        const auto address = reinterpret_cast<std::uintptr_t>(addr);
        if (address >= gameRange.first && address < gameRange.second) {
            return true;
        }

        // FO4VRTools can be the immediate caller while proxying the game's cached
        // IVRSystem. Mods using its exposed system still enter from their own DLL.
        // No module at all is a mod's trampoline, never the game
        static std::atomic<HMODULE> tools{ nullptr };
        HMODULE toolsModule = tools.load(std::memory_order_acquire);
        if (!toolsModule) {
            toolsModule = GetModuleHandleA("FO4VRTools.dll");
            if (!toolsModule) {
                return false;
            }
            tools.store(toolsModule, std::memory_order_release);
        }

        HMODULE callerModule = nullptr;
        GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCSTR>(addr),
            &callerModule);
        return callerModule == toolsModule;
    }

    // ============================================================
    // VRInputHook - Main hook manager singleton
    //
    // Architecture: We hook IVRSystem's vtable to intercept all
    // GetControllerState calls. Using _ReturnAddress(), we detect
    // whether the caller is the game executable or a mod DLL.
    // - Game calls: our InputRemapper modifications are applied
    // - Mod calls: raw unmodified OpenVR state is returned
    // This ensures mods like FRIK always see true hardware input.
    // ============================================================

    // Vtable indices for IVRSystem_019
    constexpr int kVtableIndex_GetControllerState = 34;
    constexpr int kVtableIndex_GetControllerStateWithPose = 35;
    constexpr int kVtableIndex_TriggerHapticPulse = 36;

    using GetControllerState_t = bool(__thiscall*)(vr::IVRSystem* thisPtr,
        vr::TrackedDeviceIndex_t unControllerDeviceIndex,
        vr::VRControllerState_t* pControllerState,
        uint32_t unControllerStateSize);

    using GetControllerStateWithPose_t = bool(__thiscall*)(vr::IVRSystem* thisPtr,
        vr::ETrackingUniverseOrigin eOrigin,
        vr::TrackedDeviceIndex_t unControllerDeviceIndex,
        vr::VRControllerState_t* pControllerState,
        uint32_t unControllerStateSize,
        vr::TrackedDevicePose_t* pTrackedDevicePose);

    using TriggerHapticPulse_t = void(__thiscall*)(vr::IVRSystem* thisPtr,
        vr::TrackedDeviceIndex_t unControllerDeviceIndex,
        uint32_t unAxisId,
        unsigned short usDurationMicroSec);

    class VRInputHook
    {
        friend bool __fastcall Hooked_GetControllerState(vr::IVRSystem*, vr::TrackedDeviceIndex_t,
                                                         vr::VRControllerState_t*, uint32_t);
        friend bool __fastcall Hooked_GetControllerStateWithPose(vr::IVRSystem*, vr::ETrackingUniverseOrigin,
                                                                 vr::TrackedDeviceIndex_t, vr::VRControllerState_t*,
                                                                 uint32_t, vr::TrackedDevicePose_t*);
        friend void __fastcall Hooked_TriggerHapticPulse(vr::IVRSystem*, vr::TrackedDeviceIndex_t,
                                                          uint32_t, unsigned short);
        friend bool __fastcall TopHooked_GetControllerState(vr::IVRSystem*, vr::TrackedDeviceIndex_t,
                                                            vr::VRControllerState_t*, uint32_t);
        friend bool __fastcall TopHooked_GetControllerStateWithPose(vr::IVRSystem*, vr::ETrackingUniverseOrigin,
                                                                    vr::TrackedDeviceIndex_t, vr::VRControllerState_t*,
                                                                    uint32_t, vr::TrackedDevicePose_t*);
    public:
        static VRInputHook& GetSingleton();

        bool Initialize();
        void Shutdown();

        vr::IVRSystem* GetRealVRSystem() const { return m_realVRSystem; }

        void RegisterControllerStateCallback(ControllerStateCallback callback);

        bool IsHooked() const { return m_isHooked.load(std::memory_order_acquire); }
        bool IsVtableHooked() const { return m_vtableHooked.load(std::memory_order_acquire); }
        void ApplyCallbacksToState(bool isLeft, vr::VRControllerState_t* state);
        ControllerRole GetControllerRole(vr::TrackedDeviceIndex_t deviceIndex) const;
        void UpdateControllerIndices(vr::IVRSystem* vrSystem);

        // Haptic vibration scaling (0.0 = off, 1.0 = full)
        void SetHapticScale(float scale)
        {
            m_hapticScale.store(std::clamp(scale, 0.0f, 1.0f), std::memory_order_release);
        }
        float GetHapticScale() const
        {
            return m_hapticScale.load(std::memory_order_acquire);
        }

        // Fire a haptic pulse on a specific controller, scaled by the vibration setting
        void FireHapticPulse(bool isLeft, unsigned short durationMicroSec);

        // A failed poll of a known controller: the callbacks see it as released
        void FeedIdleState(bool isLeft);

        // Cached by UpdateControllerIndices
        vr::TrackedDeviceIndex_t GetLeftControllerIndex() const { return m_leftControllerIndex.load(std::memory_order_acquire); }
        vr::TrackedDeviceIndex_t GetRightControllerIndex() const { return m_rightControllerIndex.load(std::memory_order_acquire); }

    private:
        VRInputHook() = default;
        ~VRInputHook() = default;
        VRInputHook(const VRInputHook&) = delete;
        VRInputHook& operator=(const VRInputHook&) = delete;

        std::atomic<bool> m_isHooked{ false };
        std::atomic<bool> m_usingFO4VRTools{ false };
        std::atomic<bool> m_vtableHooked{ false };
        std::atomic<bool> m_iatHooked{ false };
        std::atomic<bool> m_fo4vrToolsCallbackRegistered{ false };
        std::atomic<bool> m_shuttingDown{ false };
        std::mutex m_installMutex;

        // Replaced as a whole on registration, so a poll only copies the pointer
        std::shared_ptr<const std::vector<ControllerStateCallback>> m_callbacks =
            std::make_shared<const std::vector<ControllerStateCallback>>();
        std::mutex m_callbackMutex;

        std::atomic<vr::TrackedDeviceIndex_t> m_leftControllerIndex{ vr::k_unTrackedDeviceIndexInvalid };
        std::atomic<vr::TrackedDeviceIndex_t> m_rightControllerIndex{ vr::k_unTrackedDeviceIndexInvalid };

        GetControllerState_t m_originalGetControllerState = nullptr;
        GetControllerStateWithPose_t m_originalGetControllerStateWithPose = nullptr;
        TriggerHapticPulse_t m_originalTriggerHapticPulse = nullptr;
        vr::IVRSystem* m_realVRSystem = nullptr;

        std::atomic<float> m_hapticScale{ 1.0f };  // 0.0 = off, 1.0 = full intensity

        static void* s_originalGetGenericInterface;
        static void* HookedVR_GetGenericInterface(const char* pchInterfaceVersion, vr::EVRInitError* peError);

        bool PatchIAT();
        bool RestoreIAT();
        bool TryActivateFO4VRToolsBackend();
        void* m_originalIATEntry = nullptr;
        void** m_iatSlot = nullptr;
        void BeginHookCall();
        void EndHookCall();
        void WaitForHookCallsToDrain();
        std::atomic<std::uint32_t> m_activeHookCalls{ 0 };
        std::mutex m_drainMutex;
        std::condition_variable m_drainCondition;

        // ROCK hooks the same slots after us, so the game reaches our hook through ROCK and
        // our remapping would be skipped. A second hook goes on top of ROCK's once ROCK owns
        // both slots, so our remapping runs last. The first hook stays where it is, below ROCK.
        void MaybeInstallTopHooksOverRock(const void* caller);
        void RestoreTopHooks();
        std::atomic<GetControllerState_t> m_topOriginalGetControllerState{ nullptr };
        std::atomic<GetControllerStateWithPose_t> m_topOriginalGetControllerStateWithPose{ nullptr };
        std::atomic<bool> m_topStateHooked{ false };
        std::atomic<bool> m_topPoseHooked{ false };
        std::atomic<bool> m_rockSeenInChain{ false };
        std::atomic<bool> m_foreignCallerLogged{ false };
        std::atomic<std::uint64_t> m_nextTopHookAttemptMs{ 0 };
        std::uint64_t m_topHookReadySinceMs = 0;  // these three are guarded by m_topHookMutex
        void* m_topObservedState = nullptr;
        void* m_topObservedPose = nullptr;
        std::mutex m_topHookMutex;

    public:
        bool HookRealVRSystemVtable(vr::IVRSystem* realSystem);
    private:
        void UnhookRealVRSystemVtable();
    };

} // namespace F4VRControls
