#include "VRInputHook.h"
#include "ControllerLayout.h"
#include "InputTrace.h"
#include <spdlog/spdlog.h>
#include <Windows.h>
#include <intrin.h>
#include <chrono>
#include <cstring>
#include <iterator>

namespace F4VRControls
{
    // Static member initialization
    void* VRInputHook::s_originalGetGenericInterface = nullptr;

    // ============================================================
    // FO4VRTools API compatibility
    // ============================================================

    typedef bool (*FO4VRTools_GetControllerState_CB)(vr::TrackedDeviceIndex_t unControllerDeviceIndex,
                                                     const vr::VRControllerState_t *pControllerState,
                                                     uint32_t unControllerStateSize,
                                                     vr::VRControllerState_t* pOutputControllerState);

    class OpenVRHookManagerAPI
    {
    public:
        virtual unsigned int GetVersion() = 0;
        virtual bool IsInitialized() = 0;
        virtual void RegisterControllerStateCB(FO4VRTools_GetControllerState_CB cbfunc) = 0;
        virtual void RegisterGetPosesCB(void* cbfunc) = 0;
        virtual void UnregisterControllerStateCB(FO4VRTools_GetControllerState_CB cbfunc) = 0;
        virtual void UnregisterGetPosesCB(void* cbfunc) = 0;
        virtual vr::IVRSystem* GetVRSystem() const = 0;
        virtual vr::IVRCompositor* GetVRCompositor() const = 0;
        virtual void StartHaptics(unsigned int trackedControllerId, float hapticTime, float hapticIntensity) = 0;
    };

    static OpenVRHookManagerAPI* g_fo4vrToolsAPI = nullptr;
    static std::mutex g_fo4vrToolsApiMutex;

    // FO4VRTools callback - a fallback for when the vtable hook could not be installed.
    // While our vtable hook (installed on top of FO4VRTools') is active it handles caller
    // detection via _ReturnAddress() and applies remapping only for game executable calls,
    // so this stays a pure passthrough to avoid applying the callbacks twice.
    static bool FO4VRToolsControllerStateCallback(vr::TrackedDeviceIndex_t unControllerDeviceIndex,
                                                  const vr::VRControllerState_t *pControllerState,
                                                  uint32_t unControllerStateSize,
                                                  vr::VRControllerState_t* pOutputControllerState)
    {
        if (!pControllerState || !pOutputControllerState) {
            return true;
        }

        *pOutputControllerState = *pControllerState;
        auto& hook = VRInputHook::GetSingleton();
        if (!hook.IsVtableHooked()) {
            if (g_fo4vrToolsAPI) {
                auto* system = g_fo4vrToolsAPI->GetVRSystem();
                hook.UpdateControllerIndices(system);
            }

            const auto role = hook.GetControllerRole(unControllerDeviceIndex);
            if (role != ControllerRole::kUnknown) {
                hook.ApplyCallbacksToState(role == ControllerRole::kLeft, pOutputControllerState);
            }
        }

        return true;
    }

    static OpenVRHookManagerAPI* RequestFO4VRToolsAPI()
    {
        typedef OpenVRHookManagerAPI* (*GetVRHookMgrFuncPtr_t)();

        HMODULE fo4vrToolsModule = GetModuleHandleA("FO4VRTools.dll");
        if (fo4vrToolsModule != nullptr) {
            GetVRHookMgrFuncPtr_t vrHookGetFunc = (GetVRHookMgrFuncPtr_t)GetProcAddress(fo4vrToolsModule, "GetVRHookManager");
            if (vrHookGetFunc) {
                OpenVRHookManagerAPI* api = vrHookGetFunc();
                if (api && api->IsInitialized()) {
                    spdlog::info("[VRInputHook] FO4VRTools detected and initialized");
                    return api;
                }
            }
        }

        return nullptr;
    }

    // ============================================================
    // VRInputHook Implementation
    // ============================================================

    VRInputHook& VRInputHook::GetSingleton()
    {
        // Never destroyed. A thread can still be inside a hook, or enter one through a
        // pointer it fetched before the restore, while static destructors run at exit, so
        // the predecessor pointers have to stay readable for the life of the process.
        static VRInputHook* instance = new VRInputHook();
        return *instance;
    }

    void* VRInputHook::HookedVR_GetGenericInterface(const char* pchInterfaceVersion, vr::EVRInitError* peError)
    {
        using VR_GetGenericInterface_t = void* (*)(const char*, vr::EVRInitError*);
        auto originalFunc = reinterpret_cast<VR_GetGenericInterface_t>(s_originalGetGenericInterface);
        if (!originalFunc) {
            if (peError) {
                *peError = vr::VRInitError_Init_InterfaceNotFound;
            }
            return nullptr;
        }
        void* result = originalFunc(pchInterfaceVersion, peError);

        if (result && pchInterfaceVersion) {
            if (strcmp(pchInterfaceVersion, "IVRSystem_019") == 0) {
                spdlog::info("[VRInputHook] Intercepted IVRSystem request: {}", pchInterfaceVersion);

                auto& hook = GetSingleton();
                vr::IVRSystem* realSystem = static_cast<vr::IVRSystem*>(result);

                // Hook the vtable - our hook uses _ReturnAddress() to only apply
                // remapping for game executable calls, so mods see raw input
                hook.HookRealVRSystemVtable(realSystem);

                // Return the REAL IVRSystem - no wrapper needed.
                // Our vtable hook intercepts all calls and selectively applies
                // remapping based on caller module detection.
                return result;
            }
        }

        return result;
    }

    bool VRInputHook::PatchIAT()
    {
        HMODULE gameModule = GetModuleHandle(nullptr);
        if (!gameModule) {
            spdlog::error("[VRInputHook] Failed to get game module handle");
            return false;
        }

        HMODULE openvrModule = GetModuleHandleA("openvr_api.dll");
        if (!openvrModule) {
            spdlog::error("[VRInputHook] openvr_api.dll not loaded yet");
            return false;
        }

        if (!GetProcAddress(openvrModule, "VR_GetGenericInterface")) {
            spdlog::error("[VRInputHook] Failed to find VR_GetGenericInterface");
            return false;
        }

        // The original comes from the IAT entry below so another hook already there stays chained
        PIMAGE_DOS_HEADER dosHeader = reinterpret_cast<PIMAGE_DOS_HEADER>(gameModule);
        PIMAGE_NT_HEADERS ntHeaders = reinterpret_cast<PIMAGE_NT_HEADERS>(
            reinterpret_cast<BYTE*>(gameModule) + dosHeader->e_lfanew);
        PIMAGE_IMPORT_DESCRIPTOR importDesc = reinterpret_cast<PIMAGE_IMPORT_DESCRIPTOR>(
            reinterpret_cast<BYTE*>(gameModule) +
            ntHeaders->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);

        while (importDesc->Name) {
            const char* dllName = reinterpret_cast<const char*>(
                reinterpret_cast<BYTE*>(gameModule) + importDesc->Name);

            if (_stricmp(dllName, "openvr_api.dll") == 0) {
                spdlog::info("[VRInputHook] Found openvr_api.dll in imports");

                PIMAGE_THUNK_DATA origThunk = reinterpret_cast<PIMAGE_THUNK_DATA>(
                    reinterpret_cast<BYTE*>(gameModule) + importDesc->OriginalFirstThunk);
                PIMAGE_THUNK_DATA thunk = reinterpret_cast<PIMAGE_THUNK_DATA>(
                    reinterpret_cast<BYTE*>(gameModule) + importDesc->FirstThunk);

                while (origThunk->u1.AddressOfData) {
                    if (!(origThunk->u1.Ordinal & IMAGE_ORDINAL_FLAG)) {
                        PIMAGE_IMPORT_BY_NAME importByName = reinterpret_cast<PIMAGE_IMPORT_BY_NAME>(
                            reinterpret_cast<BYTE*>(gameModule) + origThunk->u1.AddressOfData);

                        if (strcmp(importByName->Name, "VR_GetGenericInterface") == 0) {
                            spdlog::info("[VRInputHook] Found VR_GetGenericInterface in IAT");

                            m_originalIATEntry = reinterpret_cast<void*>(thunk->u1.Function);
                            m_iatSlot = reinterpret_cast<void**>(&thunk->u1.Function);
                            if (m_originalIATEntry == reinterpret_cast<void*>(&HookedVR_GetGenericInterface)) {
                                m_iatHooked.store(true, std::memory_order_release);
                                m_isHooked.store(true, std::memory_order_release);
                                return true;
                            }

                            s_originalGetGenericInterface = m_originalIATEntry;
                            DWORD oldProtect;
                            if (!VirtualProtect(&thunk->u1.Function, sizeof(void*), PAGE_READWRITE, &oldProtect)) {
                                spdlog::error("[VRInputHook] VirtualProtect failed: {}", GetLastError());
                                return false;
                            }

                            thunk->u1.Function = reinterpret_cast<ULONGLONG>(HookedVR_GetGenericInterface);

                            VirtualProtect(&thunk->u1.Function, sizeof(void*), oldProtect, &oldProtect);

                            spdlog::info("[VRInputHook] IAT patch successful!");
                            m_iatHooked.store(true, std::memory_order_release);
                            m_isHooked.store(true, std::memory_order_release);
                            return true;
                        }
                    }

                    origThunk++;
                    thunk++;
                }
            }

            importDesc++;
        }

        spdlog::error("[VRInputHook] VR_GetGenericInterface not found in game's IAT");
        return false;
    }

    bool VRInputHook::RestoreIAT()
    {
        if (!m_iatHooked.load(std::memory_order_acquire) || !m_originalIATEntry) {
            return true;
        }
        if (!m_iatSlot) return false;
        DWORD oldProtect;
        if (!VirtualProtect(m_iatSlot, sizeof(void*), PAGE_READWRITE, &oldProtect)) {
            spdlog::error("[VRInputHook] Failed to make IAT writable during shutdown");
            return false;
        }

        const bool restored =
            InterlockedCompareExchangePointer(
                reinterpret_cast<void* volatile*>(m_iatSlot),
                m_originalIATEntry,
                reinterpret_cast<void*>(&HookedVR_GetGenericInterface)) ==
            reinterpret_cast<void*>(&HookedVR_GetGenericInterface);

        // The protection goes back whether or not the slot was still ours
        DWORD ignoredProtect = 0;
        const bool protectionRestored = VirtualProtect(
            m_iatSlot,
            sizeof(void*),
            oldProtect,
            &ignoredProtect) != FALSE;

        if (!protectionRestored) {
            spdlog::critical(
                "[VRInputHook] Failed to restore IAT page protection during shutdown");
        }

        if (!restored) {
            // A newer hook owns the slot and may have captured our thunk as its predecessor,
            // so the thunk and the pointers it calls through have to keep working for the
            // life of the process.
            spdlog::warn(
                "[VRInputHook] IAT ownership changed; preserving process-lifetime passthrough chain");
            return false;
        }

        m_iatSlot = nullptr;
        m_originalIATEntry = nullptr;

        // s_originalGetGenericInterface stays for a thread that fetched the old entry
        m_iatHooked.store(false, std::memory_order_release);
        return protectionRestored;
    }

    bool VRInputHook::TryActivateFO4VRToolsBackend()
    {
        if (m_shuttingDown.load(std::memory_order_acquire)) {
            return false;
        }
        std::lock_guard<std::mutex> apiLock(g_fo4vrToolsApiMutex);
        if (!g_fo4vrToolsAPI || !g_fo4vrToolsAPI->IsInitialized()) {
            g_fo4vrToolsAPI = RequestFO4VRToolsAPI();
        }
        if (!g_fo4vrToolsAPI || !g_fo4vrToolsAPI->IsInitialized()) {
            return false;
        }

        m_usingFO4VRTools.store(true, std::memory_order_release);
        if (!m_fo4vrToolsCallbackRegistered.exchange(true, std::memory_order_acq_rel)) {
            g_fo4vrToolsAPI->RegisterControllerStateCB(FO4VRToolsControllerStateCallback);
            spdlog::info("[VRInputHook] Registered FO4VRTools fallback callback");
        }

        if (auto* realSystem = g_fo4vrToolsAPI->GetVRSystem()) {
            HookRealVRSystemVtable(realSystem);
        }
        const bool operational =
            m_vtableHooked.load(std::memory_order_acquire) ||
            m_fo4vrToolsCallbackRegistered.load(std::memory_order_acquire);
        if (operational) {
            m_isHooked.store(true, std::memory_order_release);
        }
        return operational;
    }

    bool VRInputHook::Initialize()
    {
        spdlog::info("[VRInputHook] Initializing VR input hook...");

        if (m_isHooked.load(std::memory_order_acquire)) {
            spdlog::warn("[VRInputHook] Already hooked");
            return true;
        }
        m_shuttingDown.store(false, std::memory_order_release);

        HMODULE fo4vrToolsModule = GetModuleHandleA("FO4VRTools.dll");
        if (fo4vrToolsModule != nullptr) {
            m_usingFO4VRTools.store(true, std::memory_order_release);
            spdlog::info("[VRInputHook] FO4VRTools.dll detected; probing backend health");
            if (TryActivateFO4VRToolsBackend()) {
                return true;
            }
            spdlog::warn(
                "[VRInputHook] FO4VRTools is present but not operational yet; installing chained IAT fallback");
        }

        spdlog::info("[VRInputHook] Using chained IAT interception backend");

        if (!PatchIAT()) {
            spdlog::error("[VRInputHook] Failed to patch IAT");
            return false;
        }

        spdlog::info("[VRInputHook] VR input hook initialized successfully");
        return true;
    }

    void VRInputHook::Shutdown()
    {
        spdlog::info("[VRInputHook] Shutting down VR input hook");
        m_shuttingDown.store(true, std::memory_order_release);

        if (m_fo4vrToolsCallbackRegistered.exchange(false, std::memory_order_acq_rel) &&
            g_fo4vrToolsAPI) {
            g_fo4vrToolsAPI->UnregisterControllerStateCB(FO4VRToolsControllerStateCallback);
        }
        RestoreIAT();

        UnhookRealVRSystemVtable();
        WaitForHookCallsToDrain();

        {
            std::lock_guard<std::mutex> lock(m_callbackMutex);
            m_callbacks = std::make_shared<const std::vector<ControllerStateCallback>>();
        }
        m_isHooked.store(false, std::memory_order_release);
    }

    void VRInputHook::RegisterControllerStateCallback(ControllerStateCallback callback)
    {
        spdlog::info("[VRInputHook] RegisterControllerStateCallback called");
        
        {
            std::lock_guard<std::mutex> lock(m_callbackMutex);
            auto callbacks = std::make_shared<std::vector<ControllerStateCallback>>(*m_callbacks);
            callbacks->push_back(std::move(callback));
            m_callbacks = std::move(callbacks);
            spdlog::info("[VRInputHook] Added callback, total: {}", m_callbacks->size());
        }

        // If using FO4VRTools, ensure the API is acquired and vtable is hooked
        if (m_usingFO4VRTools.load(std::memory_order_acquire) ||
            GetModuleHandleA("FO4VRTools.dll")) {
            m_usingFO4VRTools.store(true, std::memory_order_release);
            TryActivateFO4VRToolsBackend();
        }
    }

    void VRInputHook::ApplyCallbacksToState(bool isLeft, vr::VRControllerState_t* state)
    {
        if (!state) return;

        ControllerLayouts::GetSingleton().Observe(isLeft, *state);

        const bool tracing = InputTrace::Active();
        const vr::VRControllerState_t raw = *state;
        if (tracing) {
            InputTrace::ObserveRaw(isLeft, raw);
        }

        std::shared_ptr<const std::vector<ControllerStateCallback>> callbacks;
        {
            std::lock_guard<std::mutex> lock(m_callbackMutex);
            callbacks = m_callbacks;
        }

        for (const auto& callback : *callbacks) {
            uint64_t mask = callback(isLeft, state);
            state->ulButtonPressed &= mask;
            state->ulButtonTouched &= mask;
        }

        if (tracing) {
            InputTrace::ObserveSent(isLeft, raw, *state);
        }
    }

    void VRInputHook::FeedIdleState(bool isLeft)
    {
        vr::VRControllerState_t idle{};
        ApplyCallbacksToState(isLeft, &idle);
    }

    void VRInputHook::UpdateControllerIndices(vr::IVRSystem* vrSystem)
    {
        if (!vrSystem) return;
        const auto left = vrSystem->GetTrackedDeviceIndexForControllerRole(vr::TrackedControllerRole_LeftHand);
        const auto right = vrSystem->GetTrackedDeviceIndexForControllerRole(vr::TrackedControllerRole_RightHand);
        const auto previousLeft = m_leftControllerIndex.exchange(left, std::memory_order_acq_rel);
        const auto previousRight = m_rightControllerIndex.exchange(right, std::memory_order_acq_rel);
        if (previousLeft == left && previousRight == right) {
            return;
        }

        ControllerLayouts::GetSingleton().Refresh(vrSystem, left, right);

        // The game stops polling a controller that went away, so whatever it held is released here
        if (previousLeft != vr::k_unTrackedDeviceIndexInvalid && left == vr::k_unTrackedDeviceIndexInvalid) {
            FeedIdleState(true);
        }
        if (previousRight != vr::k_unTrackedDeviceIndexInvalid && right == vr::k_unTrackedDeviceIndexInvalid) {
            FeedIdleState(false);
        }
    }

    ControllerRole VRInputHook::GetControllerRole(vr::TrackedDeviceIndex_t deviceIndex) const
    {
        const auto left = m_leftControllerIndex.load(std::memory_order_acquire);
        const auto right = m_rightControllerIndex.load(std::memory_order_acquire);
        if (deviceIndex == left) {
            return ControllerRole::kLeft;
        }
        if (deviceIndex == right) {
            return ControllerRole::kRight;
        }
        return ControllerRole::kUnknown;
    }

    // ============================================================
    // Vtable Hooking
    //
    // These hooks intercept ALL GetControllerState calls (from both
    // the game and mods). We use _ReturnAddress() to check if the
    // caller is the game executable. Only game calls get our
    // InputRemapper modifications applied. Mod calls (FRIK, etc.)
    // receive raw unmodified OpenVR input automatically.
    // ============================================================

    static std::atomic<VRInputHook*> g_vrInputHookInstance{ nullptr };

    bool __fastcall Hooked_GetControllerState(vr::IVRSystem* thisPtr,
                                              vr::TrackedDeviceIndex_t unControllerDeviceIndex,
                                              vr::VRControllerState_t* pControllerState,
                                              uint32_t unControllerStateSize)
    {
        auto* hook = g_vrInputHookInstance.load(std::memory_order_acquire);
        if (!hook) {
            return false;
        }
        hook->BeginHookCall();
        const auto original = hook->m_originalGetControllerState;
        if (!original) {
            hook->EndHookCall();
            return false;
        }

        // Get the raw controller state from OpenVR (or FO4VRTools chain)
        bool result = original(
            thisPtr, unControllerDeviceIndex, pControllerState, unControllerStateSize);

        if (!result && IsGameModuleAddress(_ReturnAddress()) && !hook->m_topStateHooked.load(std::memory_order_acquire)) {
            const auto role = hook->GetControllerRole(unControllerDeviceIndex);
            if (role != ControllerRole::kUnknown) {
                hook->FeedIdleState(role == ControllerRole::kLeft);
            }
        }

        if (result && pControllerState) {
            const auto currentLeft = thisPtr->GetTrackedDeviceIndexForControllerRole(vr::TrackedControllerRole_LeftHand);
            const auto currentRight = thisPtr->GetTrackedDeviceIndexForControllerRole(vr::TrackedControllerRole_RightHand);
            if (currentLeft != hook->m_leftControllerIndex.load(std::memory_order_acquire) ||
                currentRight != hook->m_rightControllerIndex.load(std::memory_order_acquire)) {
                hook->UpdateControllerIndices(thisPtr);
            }

            // Only apply our remapping if the caller is the game executable.
            // Mod DLLs (FRIK, etc.) automatically get raw unmodified input.
            // Once the hook above ROCK owns this slot it does the remapping instead.
            const void* caller = _ReturnAddress();
            if (IsGameModuleAddress(const_cast<void*>(caller))) {
                const auto role = hook->GetControllerRole(unControllerDeviceIndex);
                if (role != ControllerRole::kUnknown &&
                    !hook->m_topStateHooked.load(std::memory_order_acquire)) {
                    hook->ApplyCallbacksToState(
                        role == ControllerRole::kLeft, pControllerState);
                }
            } else {
                // Reached through another hook (ROCK's) instead of from the game
                hook->MaybeInstallTopHooksOverRock(caller);
            }
        }

        hook->EndHookCall();
        return result;
    }

    bool __fastcall Hooked_GetControllerStateWithPose(vr::IVRSystem* thisPtr,
                                                      vr::ETrackingUniverseOrigin eOrigin,
                                                      vr::TrackedDeviceIndex_t unControllerDeviceIndex,
                                                      vr::VRControllerState_t* pControllerState,
                                                      uint32_t unControllerStateSize,
                                                      vr::TrackedDevicePose_t* pTrackedDevicePose)
    {
        auto* hook = g_vrInputHookInstance.load(std::memory_order_acquire);
        if (!hook) {
            return false;
        }
        hook->BeginHookCall();
        const auto original = hook->m_originalGetControllerStateWithPose;
        if (!original) {
            hook->EndHookCall();
            return false;
        }

        // Get the raw controller state from OpenVR (or FO4VRTools chain)
        bool result = original(
            thisPtr, eOrigin, unControllerDeviceIndex, pControllerState, unControllerStateSize, pTrackedDevicePose);

        if (!result && IsGameModuleAddress(_ReturnAddress()) && !hook->m_topPoseHooked.load(std::memory_order_acquire)) {
            const auto role = hook->GetControllerRole(unControllerDeviceIndex);
            if (role != ControllerRole::kUnknown) {
                hook->FeedIdleState(role == ControllerRole::kLeft);
            }
        }

        if (result && pControllerState) {
            const auto currentLeft = thisPtr->GetTrackedDeviceIndexForControllerRole(vr::TrackedControllerRole_LeftHand);
            const auto currentRight = thisPtr->GetTrackedDeviceIndexForControllerRole(vr::TrackedControllerRole_RightHand);
            if (currentLeft != hook->m_leftControllerIndex.load(std::memory_order_acquire) ||
                currentRight != hook->m_rightControllerIndex.load(std::memory_order_acquire)) {
                hook->UpdateControllerIndices(thisPtr);
            }

            // Only apply our remapping if the caller is the game executable.
            // Mod DLLs (FRIK, etc.) automatically get raw unmodified input.
            // Once the hook above ROCK owns this slot it does the remapping instead.
            const void* caller = _ReturnAddress();
            if (IsGameModuleAddress(const_cast<void*>(caller))) {
                const auto role = hook->GetControllerRole(unControllerDeviceIndex);
                if (role != ControllerRole::kUnknown &&
                    !hook->m_topPoseHooked.load(std::memory_order_acquire)) {
                    hook->ApplyCallbacksToState(
                        role == ControllerRole::kLeft, pControllerState);
                }
            } else {
                // Reached through another hook (ROCK's) instead of from the game
                hook->MaybeInstallTopHooksOverRock(caller);
            }
        }

        hook->EndHookCall();
        return result;
    }

    void __fastcall Hooked_TriggerHapticPulse(vr::IVRSystem* thisPtr,
                                              vr::TrackedDeviceIndex_t unControllerDeviceIndex,
                                              uint32_t unAxisId,
                                              unsigned short usDurationMicroSec)
    {
        auto* hook = g_vrInputHookInstance.load(std::memory_order_acquire);
        if (!hook) {
            return;
        }
        hook->BeginHookCall();
        const auto original = hook->m_originalTriggerHapticPulse;
        if (!original) {
            hook->EndHookCall();
            return;
        }

        // Only the game's own pulses follow the vibration setting, other mods keep theirs
        if (!IsGameModuleAddress(_ReturnAddress())) {
            original(thisPtr, unControllerDeviceIndex, unAxisId, usDurationMicroSec);
            hook->EndHookCall();
            return;
        }

        const float scale = hook->m_hapticScale.load(std::memory_order_acquire);
        unsigned short scaledDuration = static_cast<unsigned short>(usDurationMicroSec * scale);

        // If scale is 0, skip the call entirely
        if (scaledDuration == 0 && scale == 0.0f) {
            hook->EndHookCall();
            return;
        }

        original(
            thisPtr, unControllerDeviceIndex, unAxisId, scaledDuration);
        hook->EndHookCall();
    }

    // ============================================================
    // Hooks above ROCK
    //
    // ROCK installs its own GetControllerState hooks after ours, so the game calls ROCK, ROCK
    // calls our first hook, and that hook sees ROCK as the caller and leaves the state alone.
    // These run above ROCK instead: ROCK's button layout and blanking are applied first and
    // our remapping last, so our bindings are what the game sees.
    // ============================================================

    namespace
    {
        // A loop in the chain would recurse forever; normal nesting is one or two calls deep
        thread_local int t_topHookDepth = 0;
        constexpr int kTopHookMaxDepth = 4;

        struct TopHookDepthScope
        {
            TopHookDepthScope() { ++t_topHookDepth; }
            ~TopHookDepthScope() { --t_topHookDepth; }
            TopHookDepthScope(const TopHookDepthScope&) = delete;
            TopHookDepthScope& operator=(const TopHookDepthScope&) = delete;
        };

        HMODULE ModuleOfAddress(const void* address)
        {
            HMODULE module = nullptr;
            if (!address ||
                !GetModuleHandleExA(
                    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    static_cast<LPCSTR>(address),
                    &module)) {
                return nullptr;
            }
            return module;
        }
    }

    bool __fastcall TopHooked_GetControllerState(vr::IVRSystem* thisPtr,
                                                 vr::TrackedDeviceIndex_t unControllerDeviceIndex,
                                                 vr::VRControllerState_t* pControllerState,
                                                 uint32_t unControllerStateSize)
    {
        auto* hook = g_vrInputHookInstance.load(std::memory_order_acquire);
        if (!hook) {
            return false;
        }
        hook->BeginHookCall();
        const void* caller = _ReturnAddress();
        TopHookDepthScope depth;

        auto original = hook->m_topOriginalGetControllerState.load(std::memory_order_acquire);
        if (t_topHookDepth > kTopHookMaxDepth) {
            original = hook->m_originalGetControllerState;
        }
        if (!original) {
            hook->EndHookCall();
            return false;
        }

        const bool result = original(
            thisPtr, unControllerDeviceIndex, pControllerState, unControllerStateSize);

        if (!result && IsGameModuleAddress(const_cast<void*>(caller))) {
            const auto role = hook->GetControllerRole(unControllerDeviceIndex);
            if (role != ControllerRole::kUnknown) {
                hook->FeedIdleState(role == ControllerRole::kLeft);
            }
        }

        if (result && pControllerState && IsGameModuleAddress(const_cast<void*>(caller))) {
            const auto role = hook->GetControllerRole(unControllerDeviceIndex);
            if (role != ControllerRole::kUnknown) {
                hook->ApplyCallbacksToState(
                    role == ControllerRole::kLeft, pControllerState);
            }
        }

        hook->EndHookCall();
        return result;
    }

    bool __fastcall TopHooked_GetControllerStateWithPose(vr::IVRSystem* thisPtr,
                                                         vr::ETrackingUniverseOrigin eOrigin,
                                                         vr::TrackedDeviceIndex_t unControllerDeviceIndex,
                                                         vr::VRControllerState_t* pControllerState,
                                                         uint32_t unControllerStateSize,
                                                         vr::TrackedDevicePose_t* pTrackedDevicePose)
    {
        auto* hook = g_vrInputHookInstance.load(std::memory_order_acquire);
        if (!hook) {
            return false;
        }
        hook->BeginHookCall();
        const void* caller = _ReturnAddress();
        TopHookDepthScope depth;

        auto original = hook->m_topOriginalGetControllerStateWithPose.load(std::memory_order_acquire);
        if (t_topHookDepth > kTopHookMaxDepth) {
            original = hook->m_originalGetControllerStateWithPose;
        }
        if (!original) {
            hook->EndHookCall();
            return false;
        }

        const bool result = original(
            thisPtr, eOrigin, unControllerDeviceIndex, pControllerState, unControllerStateSize, pTrackedDevicePose);

        if (!result && IsGameModuleAddress(const_cast<void*>(caller))) {
            const auto role = hook->GetControllerRole(unControllerDeviceIndex);
            if (role != ControllerRole::kUnknown) {
                hook->FeedIdleState(role == ControllerRole::kLeft);
            }
        }

        if (result && pControllerState && IsGameModuleAddress(const_cast<void*>(caller))) {
            const auto role = hook->GetControllerRole(unControllerDeviceIndex);
            if (role != ControllerRole::kUnknown) {
                hook->ApplyCallbacksToState(
                    role == ControllerRole::kLeft, pControllerState);
            }
        }

        hook->EndHookCall();
        return result;
    }

    // Slots are swapped with a compare-exchange, so a hook that got installed on top of ours
    // since we last looked is left alone. The caller gets told about that and about a failed
    // protection restore separately, because the second one does not undo the first.
    struct PointerSlotExchangeResult
    {
        bool exchanged = false;
        bool protectionRestored = false;
    };

    static PointerSlotExchangeResult ReplacePointerSlot(void** slot, void* expected, void* replacement)
    {
        if (!slot || !expected || !replacement) {
            return {};
        }
        DWORD oldProtect = 0;
        if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect)) {
            return {};
        }
        void* const observed = InterlockedCompareExchangePointer(
            reinterpret_cast<void* volatile*>(slot), replacement, expected);
        DWORD ignored = 0;
        const bool protectionRestored =
            VirtualProtect(slot, sizeof(void*), oldProtect, &ignored) != FALSE;
        if (!protectionRestored) {
            spdlog::critical(
                "[VRInputHook] Failed to restore vtable page protection after pointer exchange: {}",
                GetLastError());
        }
        return PointerSlotExchangeResult{
            observed == expected,
            protectionRestored
        };
    }

    bool VRInputHook::HookRealVRSystemVtable(vr::IVRSystem* realSystem)
    {
        if (!realSystem || m_shuttingDown.load(std::memory_order_acquire)) {
            return false;
        }
        std::lock_guard<std::mutex> installLock(m_installMutex);
        if (m_vtableHooked.load(std::memory_order_acquire)) {
            return m_realVRSystem == realSystem;
        }

        void** vtable = *reinterpret_cast<void***>(realSystem);
        if (!vtable) {
            return false;
        }

        const auto originalState =
            reinterpret_cast<GetControllerState_t>(vtable[kVtableIndex_GetControllerState]);
        const auto originalPose =
            reinterpret_cast<GetControllerStateWithPose_t>(
                vtable[kVtableIndex_GetControllerStateWithPose]);
        const auto originalHaptics =
            reinterpret_cast<TriggerHapticPulse_t>(
                vtable[kVtableIndex_TriggerHapticPulse]);

        if (!originalState || !originalPose || !originalHaptics ||
            originalState == &Hooked_GetControllerState || originalPose == &Hooked_GetControllerStateWithPose || originalHaptics == &Hooked_TriggerHapticPulse) {
            spdlog::error("[VRInputHook] Refusing invalid or recursive IVRSystem vtable chain");
            return false;
        }

        m_realVRSystem = realSystem;
        m_originalGetControllerState = originalState;
        m_originalGetControllerStateWithPose = originalPose;
        m_originalTriggerHapticPulse = originalHaptics;
        g_vrInputHookInstance.store(this, std::memory_order_release);

        struct Patch
        {
            void** slot;
            void* original;
            void* replacement;
            const char* name;
            bool installed = false;
        };
        Patch patches[] = {
            { &vtable[kVtableIndex_GetControllerState],
              reinterpret_cast<void*>(originalState),
              reinterpret_cast<void*>(&Hooked_GetControllerState),
              "GetControllerState" },
            { &vtable[kVtableIndex_GetControllerStateWithPose],
              reinterpret_cast<void*>(originalPose),
              reinterpret_cast<void*>(&Hooked_GetControllerStateWithPose),
              "GetControllerStateWithPose" },
            { &vtable[kVtableIndex_TriggerHapticPulse],
              reinterpret_cast<void*>(originalHaptics),
              reinterpret_cast<void*>(&Hooked_TriggerHapticPulse),
              "TriggerHapticPulse" }
        };

        bool protectionDegraded = false;
        for (auto& patch : patches) {
            const auto result = ReplacePointerSlot(
                patch.slot,
                patch.original,
                patch.replacement);
            if (result.exchanged) {
                patch.installed = true;
                protectionDegraded |= !result.protectionRestored;
                continue;
            }
            spdlog::error(
                "[VRInputHook] Transaction failed while patching {}; rolling back",
                patch.name);
            bool rollbackOwned = true;
            for (auto it = std::rbegin(patches); it != std::rend(patches); ++it) {
                if (it->installed &&
                    !ReplacePointerSlot(
                        it->slot,
                        it->replacement,
                        it->original).exchanged) {
                    rollbackOwned = false;
                }
            }

            // Without ownership a newer hook may call through us, so the chain state has to stay
            if (rollbackOwned) {
                g_vrInputHookInstance.store(nullptr, std::memory_order_release);
                m_realVRSystem = nullptr;
                m_originalGetControllerState = nullptr;
                m_originalGetControllerStateWithPose = nullptr;
                m_originalTriggerHapticPulse = nullptr;
            } else {
                spdlog::critical(
                    "[VRInputHook] Vtable rollback lost ownership; preserving process-lifetime predecessor state");
            }
            return false;
        }

        m_vtableHooked.store(true, std::memory_order_release);
        m_isHooked.store(true, std::memory_order_release);
        if (protectionDegraded) {
            spdlog::critical(
                "[VRInputHook] IVRSystem hooks are active, but at least one vtable page-protection restore failed");
        }

        spdlog::info("[VRInputHook] Hooked IVRSystem vtable (game-only remapping + haptic scaling)");

        UpdateControllerIndices(realSystem);

        return true;
    }

    void VRInputHook::FireHapticPulse(bool isLeft, unsigned short durationMicroSec)
    {
        if (!m_originalTriggerHapticPulse || !m_realVRSystem) {
            return;
        }

        vr::TrackedDeviceIndex_t idx = isLeft
            ? m_leftControllerIndex.load(std::memory_order_acquire)
            : m_rightControllerIndex.load(std::memory_order_acquire);
        if (idx == vr::k_unTrackedDeviceIndexInvalid) {
            return;
        }

        const auto scaled = static_cast<unsigned short>(durationMicroSec * m_hapticScale.load(std::memory_order_acquire));
        if (scaled == 0) {
            return;
        }
        m_originalTriggerHapticPulse(m_realVRSystem, idx, 0, scaled);
    }

    void VRInputHook::MaybeInstallTopHooksOverRock(const void* caller)
    {
        if (m_topStateHooked.load(std::memory_order_acquire) &&
            m_topPoseHooked.load(std::memory_order_acquire)) {
            return;
        }
        const std::uint64_t now = GetTickCount64();
        if (now < m_nextTopHookAttemptMs.load(std::memory_order_relaxed)) {
            return;
        }
        std::unique_lock<std::mutex> lock(m_topHookMutex, std::try_to_lock);
        if (!lock.owns_lock()) {
            return;
        }
        m_nextTopHookAttemptMs.store(now + 250, std::memory_order_relaxed);

        if (m_shuttingDown.load(std::memory_order_acquire) ||
            !m_vtableHooked.load(std::memory_order_acquire) ||
            !m_realVRSystem) {
            return;
        }

        // With Heisenberg our bindings go through its bridge, which already runs after ROCK
        {
            std::lock_guard<std::mutex> callbackLock(m_callbackMutex);
            if (m_callbacks->empty()) {
                m_topHookReadySinceMs = 0;
                return;
            }
        }

        void** vtable = *reinterpret_cast<void***>(m_realVRSystem);
        if (!vtable) {
            return;
        }

        void* const currentState = vtable[kVtableIndex_GetControllerState];
        void* const currentPose = vtable[kVtableIndex_GetControllerStateWithPose];

        // A module that calls us and also holds one of the slots has hooked above us. ROCK is the
        // usual one. A module that only calls the system for its own reads holds neither slot.
        const HMODULE above = ModuleOfAddress(caller);
        const HMODULE self = ModuleOfAddress(reinterpret_cast<const void*>(&Hooked_GetControllerState));
        const bool callerHoldsSlot =
            above && above != self &&
            (ModuleOfAddress(currentState) == above || ModuleOfAddress(currentPose) == above);

        if (!m_rockSeenInChain.load(std::memory_order_acquire) && callerHoldsSlot) {
            m_rockSeenInChain.store(true, std::memory_order_release);
            char name[MAX_PATH]{};
            GetModuleFileNameA(above, name, MAX_PATH);
            const char* base = std::strrchr(name, '\\');
            spdlog::info("[VRInputHook] {}'s controller hooks are above ours; moving our remapping above it",
                base ? base + 1 : name);
        }

        if (!m_rockSeenInChain.load(std::memory_order_acquire) &&
            !m_foreignCallerLogged.exchange(true, std::memory_order_acq_rel)) {
            char name[MAX_PATH]{};
            if (above) {
                GetModuleFileNameA(above, name, MAX_PATH);
            }
            spdlog::info("[VRInputHook] Controller polls also arrive from {}; only the game's own polls are remapped",
                name[0] ? name : "an unknown module");
        }

        // Both slots must be held above us. ROCK keeps retrying its install every frame until it
        // owns both, and going on top of a slot before that would make ROCK hook over ours and
        // call itself, so the chain also has to hold still for a moment first.
        const bool stateReady = m_topStateHooked.load(std::memory_order_acquire) ||
            (currentState && currentState != reinterpret_cast<void*>(&Hooked_GetControllerState));
        const bool poseReady = m_topPoseHooked.load(std::memory_order_acquire) ||
            (currentPose && currentPose != reinterpret_cast<void*>(&Hooked_GetControllerStateWithPose));
        if (!m_rockSeenInChain.load(std::memory_order_acquire) || !stateReady || !poseReady) {
            m_topHookReadySinceMs = 0;
            return;
        }
        if (m_topHookReadySinceMs == 0 || currentState != m_topObservedState || currentPose != m_topObservedPose) {
            m_topHookReadySinceMs = now;
            m_topObservedState = currentState;
            m_topObservedPose = currentPose;
            return;
        }
        if (now - m_topHookReadySinceMs < 1000) {
            return;
        }

        if (!m_topStateHooked.load(std::memory_order_acquire)) {
            // The original is published before the slot, so the hook never sees it empty
            m_topOriginalGetControllerState.store(
                reinterpret_cast<GetControllerState_t>(currentState), std::memory_order_release);
            const auto result = ReplacePointerSlot(
                &vtable[kVtableIndex_GetControllerState],
                currentState,
                reinterpret_cast<void*>(&TopHooked_GetControllerState));
            if (result.exchanged) {
                m_topStateHooked.store(true, std::memory_order_release);
                spdlog::info("[VRInputHook] GetControllerState hook installed above the other hook (remapping applies last)");
            } else {
                m_topOriginalGetControllerState.store(nullptr, std::memory_order_release);
            }
        }

        if (!m_topPoseHooked.load(std::memory_order_acquire)) {
            m_topOriginalGetControllerStateWithPose.store(
                reinterpret_cast<GetControllerStateWithPose_t>(currentPose), std::memory_order_release);
            const auto result = ReplacePointerSlot(
                &vtable[kVtableIndex_GetControllerStateWithPose],
                currentPose,
                reinterpret_cast<void*>(&TopHooked_GetControllerStateWithPose));
            if (result.exchanged) {
                m_topPoseHooked.store(true, std::memory_order_release);
                spdlog::info("[VRInputHook] GetControllerStateWithPose hook installed above the other hook (remapping applies last)");
            } else {
                m_topOriginalGetControllerStateWithPose.store(nullptr, std::memory_order_release);
            }
        }
    }

    void VRInputHook::RestoreTopHooks()
    {
        std::lock_guard<std::mutex> lock(m_topHookMutex);
        if (!m_realVRSystem) {
            return;
        }
        void** vtable = *reinterpret_cast<void***>(m_realVRSystem);
        if (!vtable) {
            return;
        }

        // Only a slot that is still ours goes back. The saved originals stay for a late call.
        if (m_topStateHooked.load(std::memory_order_acquire) &&
            ReplacePointerSlot(
                &vtable[kVtableIndex_GetControllerState],
                reinterpret_cast<void*>(&TopHooked_GetControllerState),
                reinterpret_cast<void*>(m_topOriginalGetControllerState.load(std::memory_order_acquire)))
                .exchanged) {
            m_topStateHooked.store(false, std::memory_order_release);
        }
        if (m_topPoseHooked.load(std::memory_order_acquire) &&
            ReplacePointerSlot(
                &vtable[kVtableIndex_GetControllerStateWithPose],
                reinterpret_cast<void*>(&TopHooked_GetControllerStateWithPose),
                reinterpret_cast<void*>(m_topOriginalGetControllerStateWithPose.load(std::memory_order_acquire)))
                .exchanged) {
            m_topPoseHooked.store(false, std::memory_order_release);
        }
    }

    void VRInputHook::UnhookRealVRSystemVtable()
    {
        std::lock_guard<std::mutex> installLock(m_installMutex);
        if (!m_vtableHooked.load(std::memory_order_acquire) || !m_realVRSystem) {
            return;
        }

        spdlog::info("[VRInputHook] Unhooking IVRSystem vtable");
        RestoreTopHooks();

        void** vtable = *reinterpret_cast<void***>(m_realVRSystem);
        struct Restore
        {
            void** slot;
            void* replacement;
            void* original;
        };
        const Restore restores[] = {
            { &vtable[kVtableIndex_GetControllerState],
              reinterpret_cast<void*>(&Hooked_GetControllerState),
              reinterpret_cast<void*>(m_originalGetControllerState) },
            { &vtable[kVtableIndex_GetControllerStateWithPose],
              reinterpret_cast<void*>(&Hooked_GetControllerStateWithPose),
              reinterpret_cast<void*>(m_originalGetControllerStateWithPose) },
            { &vtable[kVtableIndex_TriggerHapticPulse],
              reinterpret_cast<void*>(&Hooked_TriggerHapticPulse),
              reinterpret_cast<void*>(m_originalTriggerHapticPulse) }
        };

        bool newerOwner = false;
        bool restoreFailed = false;
        for (const auto& restore : restores) {
            if (*restore.slot != restore.replacement) {
                newerOwner = true;
                continue;
            }
            if (!ReplacePointerSlot(
                    restore.slot,
                    restore.replacement,
                    restore.original).exchanged) {
                restoreFailed = true;
            }
        }

        // A newer hook may have captured our function as its predecessor, so nothing is cleared
        if (newerOwner) {
            spdlog::warn(
                "[VRInputHook] Newer vtable owner detected; preserving process-lifetime passthrough chain");
            return;
        }
        if (restoreFailed) {
            spdlog::error("[VRInputHook] Could not safely restore every owned vtable slot");
            return;
        }

        m_vtableHooked.store(false, std::memory_order_release);
        WaitForHookCallsToDrain();
        // Keep predecessor pointers and the singleton address for the remainder of the process.
        // A call that fetched our vtable entry immediately before the restore can still arrive
        // after the drain observation, and this lets that late call safely pass through.
        spdlog::info("[VRInputHook] Vtable restored");
    }

    void VRInputHook::BeginHookCall()
    {
        m_activeHookCalls.fetch_add(1, std::memory_order_acq_rel);
    }

    void VRInputHook::EndHookCall()
    {
        if (m_activeHookCalls.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            m_drainCondition.notify_all();
        }
    }

    void VRInputHook::WaitForHookCallsToDrain()
    {
        std::unique_lock<std::mutex> lock(m_drainMutex);
        if (!m_drainCondition.wait_for(lock, std::chrono::milliseconds(500), [this] {
                return m_activeHookCalls.load(std::memory_order_acquire) == 0;
            })) {
            spdlog::warn(
                "[VRInputHook] Timed out waiting for {} in-flight OpenVR call(s); preserving process-lifetime state",
                m_activeHookCalls.load(std::memory_order_acquire));
        }
    }

} // namespace F4VRControls
