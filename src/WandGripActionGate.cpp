#include "WandGripActionGate.h"

#include "MenuChecker.h"
#include "WandDevice.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <iterator>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

namespace F4VRControls
{
    namespace
    {
        // Vtable index of OnButtonEvent on the VR handlers
        constexpr std::size_t kOnButtonEventSlot = 11;

        constexpr float kMaximumReloadTapSeconds = 0.25f;
        constexpr float kDefaultReloadTapSeconds = 0.05f;

        constexpr std::size_t kMaximumQueuedCommands = 128;

        constexpr std::uint32_t kReloadRemappedBit = 1u << 0;
        constexpr std::uint32_t kGrenadeRemappedBit = 1u << 1;

        using ReadyWeaponOnButtonEvent_t = void (*)(void*, const RE::ButtonEvent*);
        using MeleeThrowOnButtonEvent_t = void (*)(void*, RE::ButtonEvent*, void*, void*);
        using SetExternalGrenadeDispatch_t = void (*)(bool);

        struct GrenadeCommand
        {
            WandGripActionGate::GrenadePhase phase;
            float heldSeconds;
        };

        struct HookRecord
        {
            std::uint64_t* slot = nullptr;
            std::uint64_t expectedVtable = 0;
            std::uint64_t next = 0;
            std::size_t controlsHandlerOffset = 0;
        };

        // VR's PlayerControls, from PlayerControls::RegisterHandlers. CommonLibF4's fields
        // hold the flat game's offsets and do not apply here.
        constexpr std::uintptr_t kPlayerControlsPointer = 0x5A3B8A0;
        constexpr std::size_t kPlayerControlsReadyWeaponHandler = 0x2B8;
        constexpr std::size_t kPlayerControlsMeleeThrowHandler = 0x300;

        // The device fields of the last physical WandGrip, reused on synthetic events.
        // Until one is seen: gamepad, k_EButton_Grip.
        struct EventEnvelope
        {
            std::atomic<int> device{ static_cast<int>(RE::INPUT_DEVICE::kGamepad) };
            std::atomic<int> deviceID{ 0 };
            std::atomic<int> idCode{ static_cast<int>(vr::k_EButton_Grip) };
        };

        // Same layout as RE::ButtonEvent, filled in by hand.
        struct SyntheticWandGripEvent
        {
            std::uint64_t* vtable;
            REX::EnumSet<RE::INPUT_DEVICE, std::int32_t> device;
            std::int32_t deviceID;
            REX::EnumSet<RE::INPUT_EVENT_TYPE, std::int32_t> eventType{ RE::INPUT_EVENT_TYPE::kButton };
            std::uint32_t pad14{ 0 };
            RE::InputEvent* next{ nullptr };
            std::uint32_t timeCode;
            REX::EnumSet<RE::InputEvent::HANDLED_RESULT, std::int32_t> handled{ RE::InputEvent::HANDLED_RESULT::kUnhandled };
            RE::BSFixedString eventName;
            std::int32_t idCode;
            bool disabled{ false };
            std::array<std::byte, 3> pad35{};
            float value;
            float heldDownSecs;

            SyntheticWandGripEvent(const EventEnvelope& a_envelope, bool a_pressed, float a_heldSeconds) :
                vtable(GetButtonEventVtable()),
                device(static_cast<RE::INPUT_DEVICE>(
                    a_envelope.device.load(std::memory_order_relaxed))),
                deviceID(a_envelope.deviceID.load(std::memory_order_relaxed)),
                timeCode(GetTickCount()),
                eventName("WandGrip"),
                idCode(a_envelope.idCode.load(std::memory_order_relaxed)),
                value(a_pressed ? 1.0f : 0.0f),
                heldDownSecs(std::max(0.0f, a_heldSeconds))
            {
            }

            SyntheticWandGripEvent(const SyntheticWandGripEvent&) = delete;
            SyntheticWandGripEvent(SyntheticWandGripEvent&&) = delete;
            SyntheticWandGripEvent& operator=(const SyntheticWandGripEvent&) = delete;
            SyntheticWandGripEvent& operator=(SyntheticWandGripEvent&&) = delete;

            [[nodiscard]] const RE::ButtonEvent* AsButtonEvent() const
            {
                return reinterpret_cast<const RE::ButtonEvent*>(this);
            }

            [[nodiscard]] RE::ButtonEvent* AsMutableButtonEvent()
            {
                return reinterpret_cast<RE::ButtonEvent*>(this);
            }

        private:
            static std::uint64_t* GetButtonEventVtable()
            {
                static REL::Relocation<std::uint64_t> vtableAddress{ RE::VTABLE::ButtonEvent[0] };
                return reinterpret_cast<std::uint64_t*>(vtableAddress.address());
            }
        };
        static_assert(sizeof(SyntheticWandGripEvent) == sizeof(RE::ButtonEvent));

        // Never destroyed: the thunks can outlive static destruction at process exit.
        std::mutex& g_lifecycleLock = *new std::mutex();
        std::mutex& g_queueLock = *new std::mutex();

        HookRecord g_readyWeaponHook;
        HookRecord g_meleeThrowHook;

        std::deque<float>& g_reloadQueue =
            *new std::deque<float>();
        std::deque<GrenadeCommand>& g_grenadeQueue =
            *new std::deque<GrenadeCommand>();

        EventEnvelope g_eventEnvelope;

        std::atomic<std::uint32_t> g_configuration{ 0 };
        std::atomic<std::uint32_t> g_inputThreadID{ 0 };
        std::atomic<std::uint32_t> g_inFlight{ 0 };
        std::atomic<bool> g_installed{ false };
        std::atomic<bool> g_stopping{ false };
        std::atomic<bool> g_blockGripWeaponDraw{ false };
        std::atomic<bool> g_readyPressGated{ false };
        std::atomic<bool> g_readySecondaryPressGated{ false };
        std::atomic<bool> g_meleePressGated{ false };
        std::atomic<bool> g_slotProtectionRestoreFailed{ false };

        // The last context pointers the melee handler was called with. Its OnButtonEvent
        // takes two more arguments than the other handlers.
        std::atomic<std::uint64_t> g_meleeContext3{ 0 };
        std::atomic<std::uint64_t> g_meleeContext4{ 0 };

        std::atomic<std::uint64_t> g_readyWeaponInstance{ 0 };
        std::atomic<std::uint64_t> g_meleeThrowInstance{ 0 };

        // Non-zero while this thread is inside a synthetic handler call
        thread_local std::uint32_t g_syntheticDispatchDepth = 0;

        class InFlightCall
        {
        public:
            InFlightCall()
            {
                g_inFlight.fetch_add(1, std::memory_order_acq_rel);
            }

            ~InFlightCall()
            {
                g_inFlight.fetch_sub(1, std::memory_order_acq_rel);
            }

            InFlightCall(const InFlightCall&) = delete;
            InFlightCall& operator=(const InFlightCall&) = delete;
        };

        class SyntheticDispatch
        {
        public:
            SyntheticDispatch()
            {
                ++g_syntheticDispatchDepth;
            }

            ~SyntheticDispatch()
            {
                --g_syntheticDispatchDepth;
            }

            SyntheticDispatch(const SyntheticDispatch&) = delete;
            SyntheticDispatch& operator=(const SyntheticDispatch&) = delete;
        };

        // Tells Heisenberg that this melee handler call is a remapped grenade, not physical grip input.
        SetExternalGrenadeDispatch_t GetExternalGrenadeDispatchSetter()
        {
            static const auto setter = []() -> SetExternalGrenadeDispatch_t {
                const HMODULE module = GetModuleHandleA("Heisenberg_F4VR.dll");

                return module ? reinterpret_cast<SetExternalGrenadeDispatch_t>(GetProcAddress(module, "Heisenberg_SetExternalGrenadeDispatch")) : nullptr;
            }();
            return setter;
        }

        class ExternalGrenadeDispatch
        {
        public:
            ExternalGrenadeDispatch() :
                m_setter(GetExternalGrenadeDispatchSetter())
            {
                if (m_setter) {
                    m_setter(true);
                }
            }

            ~ExternalGrenadeDispatch()
            {
                if (m_setter) {
                    m_setter(false);
                }
            }

        private:
            SetExternalGrenadeDispatch_t m_setter;
        };

        bool TryReadPointer(const void* a_address, std::uint64_t& a_value)
        {
            __try
            {
                a_value = *static_cast<const std::uint64_t*>(a_address);
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                a_value = 0;
                return false;
            }
        }

        // PlayerInputHandler: 0x18 is inQuickContainer, 0x19 is the flag beside it
        bool TryReadQuickContainerState(const void* a_handler, bool& a_open)
        {
            if (!a_handler) {
                a_open = false;
                return false;
            }

            __try
            {
                const auto* handler = static_cast<const std::uint8_t*>(a_handler);
                a_open = handler[0x18] != 0 || handler[0x19] != 0;
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                a_open = false;
                return false;
            }
        }

        bool IsExecutableAddress(std::uint64_t a_address)
        {
            if (a_address == 0) {
                return false;
            }

            MEMORY_BASIC_INFORMATION info{};
            if (VirtualQuery(reinterpret_cast<const void*>(a_address), std::addressof(info), sizeof(info)) != sizeof(info)) {
                return false;
            }

            if (info.State != MEM_COMMIT || (info.Protect & PAGE_GUARD) != 0 || (info.Protect & PAGE_NOACCESS) != 0) {
                return false;
            }

            const DWORD protection = info.Protect & 0xFF;
            return protection == PAGE_EXECUTE || protection == PAGE_EXECUTE_READ ||
                   protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY;
        }

        bool IsWandGrip(const RE::ButtonEvent* a_event)
        {
            if (!a_event || a_event->QDisabled()) {
                return false;
            }

            return std::string_view(a_event->QRawUserEvent()) == "WandGrip";
        }

        void RememberEventEnvelope(const RE::ButtonEvent* a_event)
        {
            if (!IsWandGrip(a_event)) {
                return;
            }

            g_eventEnvelope.device.store(
                static_cast<int>(a_event->device.get()),
                std::memory_order_relaxed);
            g_eventEnvelope.deviceID.store(a_event->deviceID, std::memory_order_relaxed);
            g_eventEnvelope.idCode.store(a_event->idCode, std::memory_order_relaxed);
        }

        bool IsPrimaryWandEvent(const RE::ButtonEvent* a_event)
        {
            const auto role = VRInputHook::GetSingleton().GetControllerRole(
                static_cast<vr::TrackedDeviceIndex_t>(a_event->deviceID));
            const int hand = role == ControllerRole::kLeft ? 0 : role == ControllerRole::kRight ? 1 : -1;
            const int primaryHand = GetWandHand(Wand::kPrimary);
            // Unknown either way: treat it as the primary wand, as before
            return hand < 0 || primaryHand < 0 || hand == primaryHand;
        }

        void RememberInputThread()
        {
            const std::uint32_t current = GetCurrentThreadId();
            std::uint32_t expected = 0;
            g_inputThreadID.compare_exchange_strong(expected, current, std::memory_order_acq_rel, std::memory_order_acquire);
        }

        bool IsFalloutInputThread()
        {
            const auto inputThreadID = g_inputThreadID.load(std::memory_order_acquire);
            return inputThreadID != 0 && inputThreadID == GetCurrentThreadId();
        }

        void CaptureHandlerInstance(const HookRecord& a_hook, std::atomic<std::uint64_t>& a_instance, void* a_self)
        {
            if (!a_self || a_hook.expectedVtable == 0) {
                return;
            }

            std::uint64_t actualVtable = 0;
            if (TryReadPointer(a_self, actualVtable) &&
                actualVtable == a_hook.expectedVtable) {
                a_instance.store(reinterpret_cast<std::uint64_t>(a_self), std::memory_order_release);
            }
        }

        // The thunks only see a handler once a physical grip reaches it, and a player who moved
        // Reload off the grip may never press it. PlayerControls has held both since startup.
        void CaptureHandlerFromPlayerControls(const HookRecord& a_hook, std::atomic<std::uint64_t>& a_instance)
        {
            static REL::Relocation<std::uintptr_t> playerControls{ REL::Offset(kPlayerControlsPointer) };

            std::uint64_t controls = 0;
            std::uint64_t handler = 0;
            if (a_hook.controlsHandlerOffset != 0 &&
                TryReadPointer(reinterpret_cast<const void*>(playerControls.address()), controls) && controls != 0 &&
                TryReadPointer(reinterpret_cast<const void*>(controls + a_hook.controlsHandlerOffset), handler) && handler != 0) {
                CaptureHandlerInstance(a_hook, a_instance, reinterpret_cast<void*>(handler));
            }
        }

        void* LoadCapturedHandlerInstance(const HookRecord& a_hook, std::atomic<std::uint64_t>& a_instance)
        {
            auto instance = a_instance.load(std::memory_order_acquire);
            if (instance == 0) {
                CaptureHandlerFromPlayerControls(a_hook, a_instance);
                instance = a_instance.load(std::memory_order_acquire);
            }

            if (instance == 0 || a_hook.expectedVtable == 0) {
                return nullptr;
            }

            std::uint64_t actualVtable = 0;
            if (!TryReadPointer(reinterpret_cast<const void*>(instance), actualVtable) ||
                actualVtable != a_hook.expectedVtable) {
                // The handler is gone. Forget it unless a thunk already captured a new one.
                a_instance.compare_exchange_strong(instance, 0, std::memory_order_acq_rel, std::memory_order_acquire);
                return nullptr;
            }

            return reinterpret_cast<void*>(instance);
        }

        bool ReadCurrentTarget(const HookRecord& a_hook, std::atomic<std::uint64_t>& a_capturedInstance, std::uint64_t& a_current, void*& a_instance)
        {
            a_instance = LoadCapturedHandlerInstance(a_hook, a_capturedInstance);

            return a_instance && a_hook.slot && TryReadPointer(a_hook.slot, a_current) && IsExecutableAddress(a_current);
        }

        // Goes through the slot's current value and not our captured next link, so hooks
        // installed after ours also see the synthetic event.
        bool DispatchReadyThroughCurrentVirtual(const HookRecord& a_hook, const RE::ButtonEvent* a_event)
        {
            InFlightCall inFlight;

            if (!g_installed.load(std::memory_order_acquire) || g_stopping.load(std::memory_order_acquire)) {
                return false;
            }

            std::uint64_t current = 0;
            void* instance = nullptr;
            if (!a_event || !ReadCurrentTarget(a_hook, g_readyWeaponInstance, current, instance)) {
                return false;
            }

            SyntheticDispatch synthetic;
            reinterpret_cast<ReadyWeaponOnButtonEvent_t>(current)(instance, a_event);

            return true;
        }

        bool DispatchMeleeThroughCurrentVirtual(const HookRecord& a_hook, RE::ButtonEvent* a_event, void* a_context3, void* a_context4)
        {
            InFlightCall inFlight;
            if (!g_installed.load(std::memory_order_acquire) || g_stopping.load(std::memory_order_acquire)) {
                return false;
            }

            std::uint64_t current = 0;
            void* instance = nullptr;
            if (!a_event || !ReadCurrentTarget(a_hook, g_meleeThrowInstance, current, instance)) {
                return false;
            }

            SyntheticDispatch synthetic;
            ExternalGrenadeDispatch externalSemanticDispatch;
            reinterpret_cast<MeleeThrowOnButtonEvent_t>(current)(instance, a_event, a_context3, a_context4);

            return true;
        }

        // The primary wand is looked up on every dispatch. The last physical grip may have come
        // from the other hand, or from before a handedness change.
        void EnsureEnvelopeNamesWand()
        {
            if (const int primary = GetWandDeviceID(Wand::kPrimary); primary != 0) {
                g_eventEnvelope.deviceID.store(primary, std::memory_order_relaxed);
            }
        }

        bool DispatchReload(float a_heldSeconds)
        {
            EnsureEnvelopeNamesWand();

            const float held = std::clamp(a_heldSeconds, 0.0f, kMaximumReloadTapSeconds);

            // A press followed by a short release is what ReadyWeaponHandler reads as a reload tap
            SyntheticWandGripEvent pressed(g_eventEnvelope, true, 0.0f);
            SyntheticWandGripEvent released(g_eventEnvelope, false, held > 0.0f ? held : kDefaultReloadTapSeconds);

            if (!DispatchReadyThroughCurrentVirtual(g_readyWeaponHook, pressed.AsButtonEvent())) {
                return false;
            }

            return DispatchReadyThroughCurrentVirtual(g_readyWeaponHook, released.AsButtonEvent());
        }

        bool DispatchGrenade(const GrenadeCommand& a_command, void* a_context3, void* a_context4)
        {
            EnsureEnvelopeNamesWand();

            const bool pressed = a_command.phase != WandGripActionGate::GrenadePhase::kReleased;
            const float heldSeconds = a_command.phase == WandGripActionGate::GrenadePhase::kPressed ? 0.0f : std::max(0.0f, a_command.heldSeconds);

            SyntheticWandGripEvent event(g_eventEnvelope, pressed, heldSeconds);

            return DispatchMeleeThroughCurrentVirtual(g_meleeThrowHook, event.AsMutableButtonEvent(), a_context3, a_context4);
        }

        std::vector<float> TakeReloadQueue()
        {
            std::vector<float> commands;
            std::scoped_lock lock(g_queueLock);
            commands.assign(g_reloadQueue.begin(), g_reloadQueue.end());
            g_reloadQueue.clear();
            return commands;
        }

        std::vector<GrenadeCommand> TakeGrenadeQueue()
        {
            std::vector<GrenadeCommand> commands;
            std::scoped_lock lock(g_queueLock);
            commands.assign(g_grenadeQueue.begin(), g_grenadeQueue.end());
            g_grenadeQueue.clear();
            return commands;
        }

        void RestoreReloadQueue(std::vector<float>::const_iterator a_begin, std::vector<float>::const_iterator a_end)
        {
            std::scoped_lock lock(g_queueLock);
            for (auto it = a_end; it != a_begin;) {
                --it;
                g_reloadQueue.push_front(*it);
            }
        }

        void RestoreGrenadeQueue(std::vector<GrenadeCommand>::const_iterator a_begin, std::vector<GrenadeCommand>::const_iterator a_end)
        {
            std::scoped_lock lock(g_queueLock);
            for (auto it = a_end; it != a_begin;) {
                --it;
                g_grenadeQueue.push_front(*it);
            }
        }

        bool PumpReloadQueue()
        {
            if (!IsFalloutInputThread() || g_stopping.load(std::memory_order_acquire)) {
                return false;
            }

            const auto commands = TakeReloadQueue();
            for (auto it = commands.cbegin(); it != commands.cend(); ++it) {
                if (!DispatchReload(*it)) {
                    RestoreReloadQueue(it, commands.cend());
                    return false;
                }
            }
            return true;
        }

        bool PumpGrenadeQueue(void* a_context3, void* a_context4)
        {
            if (!IsFalloutInputThread() || g_stopping.load(std::memory_order_acquire)) {
                return false;
            }

            const auto commands = TakeGrenadeQueue();
            for (auto it = commands.cbegin(); it != commands.cend(); ++it) {
                if (!DispatchGrenade(*it, a_context3, a_context4)) {
                    RestoreGrenadeQueue(it, commands.cend());
                    return false;
                }
            }
            return true;
        }

        // While a menu or the quick container has the input, the grip belongs to the game
        bool GameplayGateSuspended()
        {
            const auto& menus = MenuChecker::GetSingleton();
            return menus.IsGameStopped() || menus.IsFavoritesOpen() || menus.IsQuickContainerOpen();
        }

        // Decided at the press and kept until its release. Deciding per event could hand the
        // game a press without its release, or the reverse, if a menu changes during a hold.
        template <class Decide>
        bool ShouldGateGripEvent(const RE::ButtonEvent* a_event, std::atomic<bool>& a_gated, Decide a_decide)
        {
            if (!IsWandGrip(a_event)) {
                return false;
            }

            if (a_event->value != 0.0f && a_event->heldDownSecs == 0.0f) {
                a_gated.store(a_decide(), std::memory_order_release);
            }

            const bool gated = a_gated.load(std::memory_order_acquire);
            if (a_event->value == 0.0f) {
                a_gated.store(false, std::memory_order_release);
            }
            return gated;
        }

        void CallNextReady(void* a_self, const RE::ButtonEvent* a_event)
        {
            if (g_readyWeaponHook.next) {
                reinterpret_cast<ReadyWeaponOnButtonEvent_t>(g_readyWeaponHook.next)(a_self, a_event);
            }
        }

        void CallNextMelee(void* a_self, RE::ButtonEvent* a_event, void* a_context3, void* a_context4)
        {
            if (g_meleeThrowHook.next) {
                reinterpret_cast<MeleeThrowOnButtonEvent_t>(g_meleeThrowHook.next)(a_self, a_event, a_context3, a_context4);
            }
        }

        void ReadyWeaponThunk(void* a_self, const RE::ButtonEvent* a_event)
        {
            InFlightCall inFlight;
            CaptureHandlerInstance(g_readyWeaponHook, g_readyWeaponInstance, a_self);

            RememberInputThread();

            if (g_syntheticDispatchDepth != 0) {
                CallNextReady(a_self, a_event);
                return;
            }

            RememberEventEnvelope(a_event);

            if (!g_stopping.load(std::memory_order_acquire)) {
                PumpReloadQueue();

                // ReadyWeaponHandler also takes the secondary wand's grip. That one never was the
                // reload, but it can draw, so a remapped Draw/Holster blocks it as well. Each hand
                // keeps its own press, so one cannot release the other's.
                const bool primary = IsPrimaryWandEvent(a_event);
                const bool gated = ShouldGateGripEvent(a_event, primary ? g_readyPressGated : g_readySecondaryPressGated, [primary] {
                    if (GameplayGateSuspended()) {
                        return false;
                    }
                    const auto* player = RE::PlayerCharacter::GetSingleton();
                    const bool holstered = player && !player->GetWeaponMagicDrawn();
                    if (holstered) {
                        // Holding the grip still draws the weapon after Reload moved elsewhere,
                        // unless a remapped Draw/Holster asked for the grip draw to go
                        return g_blockGripWeaponDraw.load(std::memory_order_acquire);
                    }
                    return primary && (g_configuration.load(std::memory_order_acquire) & kReloadRemappedBit) != 0;
                });
                if (gated) {
                    return;
                }
            }

            CallNextReady(a_self, a_event);
        }

        void MeleeThrowThunk(void* a_self, RE::ButtonEvent* a_event, void* a_context3, void* a_context4)
        {
            InFlightCall inFlight;
            CaptureHandlerInstance(g_meleeThrowHook, g_meleeThrowInstance, a_self);

            RememberInputThread();
            g_meleeContext3.store(reinterpret_cast<std::uint64_t>(a_context3), std::memory_order_release);
            g_meleeContext4.store(reinterpret_cast<std::uint64_t>(a_context4), std::memory_order_release);

            if (g_syntheticDispatchDepth != 0) {
                CallNextMelee(a_self, a_event, a_context3, a_context4);
                return;
            }

            RememberEventEnvelope(a_event);

            if (!g_stopping.load(std::memory_order_acquire)) {
                PumpGrenadeQueue(a_context3, a_context4);

                const bool gated = ShouldGateGripEvent(a_event, g_meleePressGated, [] {
                    return !GameplayGateSuspended() &&
                        (g_configuration.load(std::memory_order_acquire) & kGrenadeRemappedBit) != 0;
                });
                if (gated) {
                    return;
                }
            }

            CallNextMelee(a_self, a_event, a_context3, a_context4);
        }

        bool PrepareHook(HookRecord& a_hook, std::uint64_t a_expectedVtable, std::uint64_t a_thunk, std::string_view a_name)
        {
            if (a_expectedVtable == 0) {
                spdlog::error("[WandGripActionGate] {} vtable is null", a_name);
                return false;
            }

            auto* const slot = reinterpret_cast<std::uint64_t*>(a_expectedVtable) + kOnButtonEventSlot;
            std::uint64_t current = 0;
            if (!TryReadPointer(slot, current) || !IsExecutableAddress(current)) {
                spdlog::error("[WandGripActionGate] {} OnButtonEvent target is invalid", a_name);
                return false;
            }

            if (current == a_thunk) {
                spdlog::error("[WandGripActionGate] {} hook already points to this thunk without matching lifecycle state", a_name);
                return false;
            }

            a_hook.slot = slot;
            a_hook.expectedVtable = a_expectedVtable;
            a_hook.next = current;

            return true;
        }

        bool WriteOwnedSlot(const HookRecord& a_hook, std::uint64_t a_expectedCurrent, std::uint64_t a_replacement)
        {
            if (!a_hook.slot) {
                return false;
            }

            DWORD oldProtection = 0;
            if (!VirtualProtect(a_hook.slot, sizeof(std::uint64_t), PAGE_READWRITE, std::addressof(oldProtection))) {
                return false;
            }

            void* const observed = InterlockedCompareExchangePointer(
                reinterpret_cast<void* volatile*>(a_hook.slot),
                reinterpret_cast<void*>(a_replacement),
                reinterpret_cast<void*>(a_expectedCurrent));

            DWORD ignored = 0;
            if (!VirtualProtect(a_hook.slot, sizeof(std::uint64_t), oldProtection, std::addressof(ignored))) {
                g_slotProtectionRestoreFailed.store(true, std::memory_order_release);
            }

            return observed == reinterpret_cast<void*>(a_expectedCurrent);
        }

        bool OwnsSlot(const HookRecord& a_hook, std::uint64_t a_thunk)
        {
            std::uint64_t current = 0;
            return a_hook.slot && TryReadPointer(a_hook.slot, current) && current == a_thunk;
        }

        void ClearHookRecords()
        {
            g_readyWeaponHook = {};
            g_meleeThrowHook = {};
        }
    }

    WandGripActionGate& WandGripActionGate::GetSingleton()
    {
        static WandGripActionGate singleton;
        return singleton;
    }

    bool WandGripActionGate::Install()
    {
        std::scoped_lock lifecycle(g_lifecycleLock);

        if (g_installed.load(std::memory_order_acquire)) {
            return !g_stopping.load(std::memory_order_acquire);
        }

        REL::Relocation<std::uintptr_t> readyVtable{ RE::VTABLE::ReadyWeaponHandler[0] };
        REL::Relocation<std::uintptr_t> meleeVtable{ RE::VTABLE::MeleeThrowHandler[0] };

        HookRecord ready{};
        HookRecord melee{};
        if (!PrepareHook(ready, readyVtable.address(), reinterpret_cast<std::uint64_t>(&ReadyWeaponThunk), "ReadyWeaponHandler") ||
            !PrepareHook(melee, meleeVtable.address(), reinterpret_cast<std::uint64_t>(&MeleeThrowThunk), "MeleeThrowHandler")) {
            return false;
        }

        ready.controlsHandlerOffset = kPlayerControlsReadyWeaponHandler;
        melee.controlsHandlerOffset = kPlayerControlsMeleeThrowHandler;
        g_readyWeaponHook = ready;
        g_meleeThrowHook = melee;
        g_readyWeaponInstance.store(0, std::memory_order_release);
        g_meleeThrowInstance.store(0, std::memory_order_release);
        g_stopping.store(true, std::memory_order_release);

        if (!WriteOwnedSlot(g_readyWeaponHook, g_readyWeaponHook.next, reinterpret_cast<std::uint64_t>(&ReadyWeaponThunk))) {
            ClearHookRecords();
            spdlog::error("[WandGripActionGate] Failed to install ReadyWeaponHandler hook");
            return false;
        }

        if (!WriteOwnedSlot(g_meleeThrowHook, g_meleeThrowHook.next, reinterpret_cast<std::uint64_t>(&MeleeThrowThunk))) {
            const bool readyRolledBack = WriteOwnedSlot(g_readyWeaponHook, reinterpret_cast<std::uint64_t>(&ReadyWeaponThunk), g_readyWeaponHook.next);

            // A later hook now chains through ReadyWeaponThunk, so it has to stay callable.
            // g_stopping stays set and the thunk only passes through.
            if (!readyRolledBack) {
                g_stopping.store(true, std::memory_order_release);
                g_installed.store(true, std::memory_order_release);
                spdlog::critical("[WandGripActionGate] Melee hook failed and ReadyWeapon rollback lost ownership; retaining passthrough chain");
                return false;
            }

            ClearHookRecords();
            spdlog::error("[WandGripActionGate] Failed to install MeleeThrowHandler hook; ReadyWeapon hook rolled back");
            return false;
        }

        g_inputThreadID.store(0, std::memory_order_release);
        g_meleeContext3.store(0, std::memory_order_release);
        g_meleeContext4.store(0, std::memory_order_release);
        g_readyWeaponInstance.store(0, std::memory_order_release);
        g_meleeThrowInstance.store(0, std::memory_order_release);
        g_installed.store(true, std::memory_order_release);
        g_stopping.store(false, std::memory_order_release);
        if (g_slotProtectionRestoreFailed.exchange(false, std::memory_order_acq_rel)) {
            spdlog::critical("[WandGripActionGate] A vtable page-protection restore failed; the action gate is installed but the page may remain writable");
        }

        spdlog::info("[WandGripActionGate] Installed action-level WandGrip gate (ReadyWeaponHandler/MeleeThrowHandler slot {}; instances captured lazily)", kOnButtonEventSlot);
        return true;
    }

    bool WandGripActionGate::Uninstall()
    {
        std::scoped_lock lifecycle(g_lifecycleLock);

        if (!g_installed.load(std::memory_order_acquire)) {
            return true;
        }

        g_stopping.store(true, std::memory_order_release);

        const auto readyThunk = reinterpret_cast<std::uint64_t>(&ReadyWeaponThunk);
        const auto meleeThunk = reinterpret_cast<std::uint64_t>(&MeleeThrowThunk);

        if (!OwnsSlot(g_readyWeaponHook, readyThunk) || !OwnsSlot(g_meleeThrowHook, meleeThunk)) {
            spdlog::warn("[WandGripActionGate] Newer vtable owner detected; preserving process-lifetime passthrough chain");
            return false;
        }

        if (!WriteOwnedSlot(g_readyWeaponHook, readyThunk, g_readyWeaponHook.next)) {
            spdlog::error("[WandGripActionGate] Failed to restore ReadyWeaponHandler slot");
            return false;
        }

        if (!WriteOwnedSlot(g_meleeThrowHook, meleeThunk, g_meleeThrowHook.next)) {
            // Put ReadyWeapon back, the chain stays whole in passthrough.
            WriteOwnedSlot(g_readyWeaponHook, g_readyWeaponHook.next, readyThunk);
            spdlog::error("[WandGripActionGate] Failed to restore MeleeThrowHandler slot; retaining passthrough state");
            return false;
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
        while (g_inFlight.load(std::memory_order_acquire) != 0 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }

        if (g_inFlight.load(std::memory_order_acquire) != 0) {
            spdlog::warn("[WandGripActionGate] Timed out waiting for in-flight callbacks; captured chain retained");
            return false;
        }

        ClearQueued();
        ClearHookRecords();
        g_configuration.store(0, std::memory_order_release);
        g_inputThreadID.store(0, std::memory_order_release);
        g_meleeContext3.store(0, std::memory_order_release);
        g_meleeContext4.store(0, std::memory_order_release);
        g_readyWeaponInstance.store(0, std::memory_order_release);
        g_meleeThrowInstance.store(0, std::memory_order_release);
        g_installed.store(false, std::memory_order_release);
        g_stopping.store(false, std::memory_order_release);
        if (g_slotProtectionRestoreFailed.exchange(false, std::memory_order_acq_rel)) {
            spdlog::critical("[WandGripActionGate] A vtable page-protection restore failed during uninstall");
        }

        spdlog::info("[WandGripActionGate] Uninstalled cleanly");
        return true;
    }

    void WandGripActionGate::Configure(bool a_reloadRemapped, bool a_grenadeRemapped)
    {
        std::uint32_t configuration = 0;
        if (a_reloadRemapped) {
            configuration |= kReloadRemappedBit;
        }
        if (a_grenadeRemapped) {
            configuration |= kGrenadeRemappedBit;
        }
        g_configuration.store(configuration, std::memory_order_release);
    }

    WandGripActionGate::DispatchResult WandGripActionGate::FeedReloadPress(float a_heldSeconds)
    {
        if (!g_installed.load(std::memory_order_acquire)) {
            return DispatchResult::kNotInstalled;
        }

        if (g_stopping.load(std::memory_order_acquire)) {
            return DispatchResult::kStopping;
        }

        if (IsFalloutInputThread() && PumpReloadQueue() && DispatchReload(a_heldSeconds)) {
            return DispatchResult::kDispatched;
        }

        return QueueReloadPress(a_heldSeconds) ? DispatchResult::kQueued : DispatchResult::kQueueFull;
    }

    WandGripActionGate::DispatchResult WandGripActionGate::FeedGrenade(GrenadePhase a_phase, float a_heldSeconds)
    {
        if (!g_installed.load(std::memory_order_acquire)) {
            return DispatchResult::kNotInstalled;
        }

        if (g_stopping.load(std::memory_order_acquire)) {
            return DispatchResult::kStopping;
        }

        if (IsFalloutInputThread()) {
            auto* const context3 = reinterpret_cast<void*>(g_meleeContext3.load(std::memory_order_acquire));
            auto* const context4 = reinterpret_cast<void*>(g_meleeContext4.load(std::memory_order_acquire));
            if (PumpGrenadeQueue(context3, context4) && DispatchGrenade(GrenadeCommand{ a_phase, a_heldSeconds }, context3, context4)) {
                return DispatchResult::kDispatched;
            }
        }

        return QueueGrenade(a_phase, a_heldSeconds) ? DispatchResult::kQueued : DispatchResult::kQueueFull;
    }

    bool WandGripActionGate::QueueReloadPress(float a_heldSeconds)
    {
        InFlightCall inFlight;
        if (!g_installed.load(std::memory_order_acquire) || g_stopping.load(std::memory_order_acquire)) {
            return false;
        }

        // With no handler to dispatch to, a queued press would only fire late in a burst
        if (!LoadCapturedHandlerInstance(g_readyWeaponHook, g_readyWeaponInstance)) {
            return false;
        }

        std::scoped_lock lock(g_queueLock);
        if (g_reloadQueue.size() >= kMaximumQueuedCommands) {
            return false;
        }

        g_reloadQueue.push_back(std::clamp(a_heldSeconds, 0.0f, kMaximumReloadTapSeconds));
        return true;
    }

    bool WandGripActionGate::QueueGrenade(GrenadePhase a_phase, float a_heldSeconds)
    {
        InFlightCall inFlight;
        if (!g_installed.load(std::memory_order_acquire) || g_stopping.load(std::memory_order_acquire)) {
            return false;
        }

        if (!LoadCapturedHandlerInstance(g_meleeThrowHook, g_meleeThrowInstance)) {
            return false;
        }

        std::scoped_lock lock(g_queueLock);
        if (g_grenadeQueue.size() >= kMaximumQueuedCommands) {
            if (a_phase != GrenadePhase::kReleased) {
                return false;
            }

            // A release must not be lost or the throw never finishes, so it replaces
            // the newest held update.
            const auto held = std::find_if(
                g_grenadeQueue.rbegin(),
                g_grenadeQueue.rend(),
                [](const GrenadeCommand& a_command) {
                    return a_command.phase == GrenadePhase::kHeld;
                });
            if (held == g_grenadeQueue.rend()) {
                return false;
            }
            g_grenadeQueue.erase(std::next(held).base());
        }

        g_grenadeQueue.push_back(GrenadeCommand{ a_phase, std::max(0.0f, a_heldSeconds) });
        return true;
    }

    bool WandGripActionGate::PumpQueuedOnInputThread()
    {
        if (!g_installed.load(std::memory_order_acquire) || !IsFalloutInputThread() || g_stopping.load(std::memory_order_acquire)) {
            return false;
        }

        // The melee handler never reads its context arguments, so null is fine until a real call supplies them
        const bool reloadPumped = PumpReloadQueue();
        const bool grenadePumped = PumpGrenadeQueue(
            reinterpret_cast<void*>(g_meleeContext3.load(std::memory_order_acquire)),
            reinterpret_cast<void*>(g_meleeContext4.load(std::memory_order_acquire)));
        return reloadPumped && grenadePumped;
    }

    bool WandGripActionGate::PumpQueuedFromPlayerControlsInputThread()
    {
        if (!g_installed.load(std::memory_order_acquire) || g_stopping.load(std::memory_order_acquire)) {
            return false;
        }

        // The caller is the PlayerControls hook, so this is the input thread.
        g_inputThreadID.store(GetCurrentThreadId(), std::memory_order_release);

        return PumpQueuedOnInputThread();
    }

    void WandGripActionGate::SetBlockGripWeaponDraw(bool a_block) noexcept
    {
        g_blockGripWeaponDraw.store(a_block, std::memory_order_release);
    }

    void WandGripActionGate::ClearQueued() noexcept
    {
        std::scoped_lock lock(g_queueLock);
        g_reloadQueue.clear();
        g_grenadeQueue.clear();
    }

    WandGripActionGate::State WandGripActionGate::GetState() const
    {
        std::scoped_lock lifecycle(g_lifecycleLock);

        const auto configuration = g_configuration.load(std::memory_order_acquire);

        State state;
        state.installed = g_installed.load(std::memory_order_acquire);
        state.stopping = g_stopping.load(std::memory_order_acquire);
        state.reloadRemapped = (configuration & kReloadRemappedBit) != 0;
        state.grenadeRemapped = (configuration & kGrenadeRemappedBit) != 0;
        state.ownsReadyWeaponSlot = OwnsSlot(g_readyWeaponHook, reinterpret_cast<std::uint64_t>(&ReadyWeaponThunk));
        state.ownsMeleeThrowSlot = OwnsSlot(g_meleeThrowHook, reinterpret_cast<std::uint64_t>(&MeleeThrowThunk));
        state.inputThreadID = g_inputThreadID.load(std::memory_order_acquire);

        std::scoped_lock lock(g_queueLock);
        state.queuedReloadEvents = g_reloadQueue.size();
        state.queuedGrenadeEvents = g_grenadeQueue.size();
        return state;
    }

    bool WandGripActionGate::IsInstalled() const
    {
        return g_installed.load(std::memory_order_acquire);
    }

    bool WandGripActionGate::IsQuickContainerOpenFromCapturedHandler() const
    {
        InFlightCall inFlight;
        if (!g_installed.load(std::memory_order_acquire) || g_stopping.load(std::memory_order_acquire)) {
            return false;
        }

        // Either captured handler carries the state
        void* handler = LoadCapturedHandlerInstance(g_readyWeaponHook, g_readyWeaponInstance);
        if (!handler) {
            handler = LoadCapturedHandlerInstance(g_meleeThrowHook, g_meleeThrowInstance);
        }

        bool open = false;
        return handler && TryReadQuickContainerState(handler, open) && open;
    }

} // namespace F4VRControls
