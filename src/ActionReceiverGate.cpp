#include "ActionReceiverGate.h"

#include "ActionReceiverGatePolicy.h"
#include "SemanticInputRouter.h"
#include "WandDevice.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>

namespace F4VRControls
{
    namespace
    {
        // BSInputEventUser vtable index of ShouldHandleEvent
        constexpr std::size_t kShouldHandleEventSlot = 1;

        // AttackBlockHandler, ActivateHandler and MenuControls::MenuOpenHandler
        constexpr std::uintptr_t kAttackShouldHandleOffset = 0xFCD770;
        constexpr std::uintptr_t kActivateShouldHandleOffset = 0xFCD4D0;
        constexpr std::uintptr_t kVatsShouldHandleOffset = 0x1328670;

        using ShouldHandleEvent_t = bool (*)(void*, const RE::InputEvent*);

        struct HookRecord
        {
            std::uint64_t* slot = nullptr;
            std::uint64_t expectedNative = 0;
            std::uint64_t next = 0;
            std::uint64_t replacement = 0;
            const char* name = nullptr;
        };

        // Never destroyed: the thunks can outlive static destruction at process exit.
        std::mutex& g_lifecycleLock = *new std::mutex();
        std::array<HookRecord, 3>& g_hooks =
            *new std::array<HookRecord, 3>();

        std::atomic<std::uint32_t> g_configuration{ 0 };

        // Per receiver and per device, so a press on one hand cannot latch the other's events
        constexpr std::size_t kLatchDevices = 16;
        std::array<std::array<std::atomic<bool>, kLatchDevices>, 3> g_pressBlocked{};
        std::atomic<std::uint32_t> g_inFlight{ 0 };
        std::atomic<bool> g_installed{ false };
        std::atomic<bool> g_stopping{ false };
        std::atomic<bool> g_slotProtectionRestoreFailed{ false };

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

        bool TryReadPointer(const void* a_address, std::uint64_t& a_value)
        {
            __try {
                a_value = *static_cast<const std::uint64_t*>(a_address);
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                a_value = 0;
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

        bool PrepareHook(HookRecord& a_hook, std::uint64_t a_vtable, std::uint64_t a_expectedNative, std::uint64_t a_replacement, const char* a_name)
        {
            if (a_vtable == 0 || !IsExecutableAddress(a_expectedNative)) {
                spdlog::error("[ActionReceiverGate] {} relocation is invalid", a_name);
                return false;
            }

            auto* const slot = reinterpret_cast<std::uint64_t*>(a_vtable) + kShouldHandleEventSlot;
            std::uint64_t current = 0;
            if (!TryReadPointer(slot, current) || !IsExecutableAddress(current) || current == a_replacement) {
                spdlog::error("[ActionReceiverGate] {} ShouldHandleEvent slot is invalid or already points to this thunk", a_name);
                return false;
            }

            // Another plugin got here first. Its hook becomes our next link.
            if (current != a_expectedNative) {
                spdlog::info("[ActionReceiverGate] {} slot already hooked (current=0x{:X}, native=0x{:X}); chaining predecessor",
                    a_name, current, a_expectedNative);
            }

            a_hook = {
                .slot = slot,
                .expectedNative = a_expectedNative,
                .next = current,
                .replacement = a_replacement,
                .name = a_name
            };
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
            FlushInstructionCache(GetCurrentProcess(), a_hook.slot, sizeof(std::uint64_t));

            DWORD ignored = 0;
            if (!VirtualProtect(a_hook.slot, sizeof(std::uint64_t), oldProtection, std::addressof(ignored))) {
                g_slotProtectionRestoreFailed.store(true, std::memory_order_release);
            }

            return observed == reinterpret_cast<void*>(a_expectedCurrent);
        }

        bool OwnsSlot(const HookRecord& a_hook)
        {
            std::uint64_t current = 0;
            return a_hook.slot && TryReadPointer(a_hook.slot, current) && current == a_hook.replacement;
        }

        std::string_view EventName(const RE::InputEvent* a_event)
        {
            if (!a_event || !a_event->HasIDCode()) {
                return {};
            }

            const auto* idEvent = static_cast<const RE::IDEvent*>(a_event);
            if (idEvent->QDisabled()) {
                return {};
            }

            return idEvent->QRawUserEvent();
        }

        bool CallNext(const HookRecord& a_hook, void* a_self, const RE::InputEvent* a_event)
        {
            return a_hook.next && reinterpret_cast<ShouldHandleEvent_t>(a_hook.next)(a_self, a_event);
        }

        bool DispatchGate(const HookRecord& a_hook, ActionReceiverKind a_kind, void* a_self, const RE::InputEvent* a_event)
        {
            InFlightCall inFlight;

            // The chain always runs, so later hooks see the event even when it is refused.
            const bool allowed = CallNext(a_hook, a_self, a_event);

            if (g_stopping.load(std::memory_order_acquire)) {
                return allowed;
            }

            const auto configuration = g_configuration.load(std::memory_order_acquire);
            const auto eventName = EventName(a_event);
            const bool isSynthetic = SemanticInputRouter::IsSyntheticEvent(a_event);

            if (isSynthetic || !IsReceiverActionEvent(a_kind, eventName)) {
                return allowed;
            }

            bool blocked = ShouldBlockReceiverAction(a_kind, eventName, isSynthetic, configuration);

            // The off hand's trigger is not the attack, in mode 0 it is Jump
            if (blocked && a_kind == ActionReceiverKind::kAttack && eventName == "WandTrigger") {
                const auto role = VRInputHook::GetSingleton().GetControllerRole(
                    static_cast<vr::TrackedDeviceIndex_t>(a_event->deviceID));
                const int hand = role == ControllerRole::kLeft ? 0 : role == ControllerRole::kRight ? 1 : -1;
                const int primaryHand = GetWandHand(Wand::kPrimary);
                if (hand >= 0 && primaryHand >= 0 && hand != primaryHand) {
                    blocked = false;
                }
            }

            // Decided at the press and kept until its release, so a Configure during a hold
            // cannot leave the handler with a press and no release.
            if (a_event->eventType == RE::INPUT_EVENT_TYPE::kButton) {
                const auto* button = static_cast<const RE::ButtonEvent*>(a_event);
                auto& pressBlocked = g_pressBlocked[static_cast<std::size_t>(a_kind)]
                                                   [static_cast<std::size_t>(a_event->deviceID) % kLatchDevices];

                if (button->value != 0.0f && button->heldDownSecs == 0.0f) {
                    pressBlocked.store(blocked, std::memory_order_release);
                } else {
                    blocked = pressBlocked.load(std::memory_order_acquire);
                }

                if (button->value == 0.0f) {
                    pressBlocked.store(false, std::memory_order_release);
                }
            }

            return blocked ? false : allowed;
        }

        bool AttackShouldHandleThunk(void* a_self, const RE::InputEvent* a_event)
        {
            return DispatchGate(g_hooks[0], ActionReceiverKind::kAttack, a_self, a_event);
        }

        bool ActivateShouldHandleThunk(void* a_self, const RE::InputEvent* a_event)
        {
            return DispatchGate(g_hooks[1], ActionReceiverKind::kActivate, a_self, a_event);
        }

        bool VatsShouldHandleThunk(void* a_self, const RE::InputEvent* a_event)
        {
            return DispatchGate(g_hooks[2], ActionReceiverKind::kVats, a_self, a_event);
        }

        void ClearHookRecords()
        {
            g_hooks = std::array<HookRecord, 3>{};
        }
    }

    ActionReceiverGate& ActionReceiverGate::GetSingleton() noexcept
    {
        static auto* singleton = new ActionReceiverGate();
        return *singleton;
    }

    bool ActionReceiverGate::Install()
    {
        std::scoped_lock lifecycle(g_lifecycleLock);
        if (g_installed.load(std::memory_order_acquire)) {
            return !g_stopping.load(std::memory_order_acquire);
        }

        REL::Relocation<std::uintptr_t> attackVtable{ RE::VTABLE::AttackBlockHandler[0] };
        REL::Relocation<std::uintptr_t> activateVtable{ RE::VTABLE::ActivateHandler[0] };
        REL::Relocation<std::uintptr_t> vatsVtable{ RE::VTABLE::MenuOpenHandler[0] };

        REL::Relocation<std::uintptr_t> attackNative{ REL::Offset(kAttackShouldHandleOffset) };
        REL::Relocation<std::uintptr_t> activateNative{ REL::Offset(kActivateShouldHandleOffset) };
        REL::Relocation<std::uintptr_t> vatsNative{ REL::Offset(kVatsShouldHandleOffset) };

        std::array<HookRecord, 3> prepared{};

        if (!PrepareHook(prepared[0], attackVtable.address(), attackNative.address(),
                reinterpret_cast<std::uint64_t>(&AttackShouldHandleThunk), "AttackBlockHandler") ||
            !PrepareHook(prepared[1], activateVtable.address(), activateNative.address(),
                reinterpret_cast<std::uint64_t>(&ActivateShouldHandleThunk), "ActivateHandler") ||
            !PrepareHook(prepared[2], vatsVtable.address(), vatsNative.address(),
                reinterpret_cast<std::uint64_t>(&VatsShouldHandleThunk), "MenuControls::MenuOpenHandler")) {
            return false;
        }

        g_hooks = prepared;
        g_stopping.store(true, std::memory_order_release);
        std::size_t installedCount = 0;
        for (; installedCount < g_hooks.size(); ++installedCount) {
            const auto& hook = g_hooks[installedCount];
            if (!WriteOwnedSlot(hook, hook.next, hook.replacement)) {
                break;
            }
        }

        if (installedCount != g_hooks.size()) {
            bool rollbackComplete = true;
            while (installedCount > 0) {
                --installedCount;
                const auto& hook = g_hooks[installedCount];
                rollbackComplete = WriteOwnedSlot(hook, hook.replacement, hook.next) && rollbackComplete;
            }

            // A later hook now chains through one of ours, so the thunk has to stay callable.
            // g_stopping stays set and the thunks only pass through.
            if (!rollbackComplete) {
                g_installed.store(true, std::memory_order_release);
                spdlog::critical("[ActionReceiverGate] Installation rollback lost vtable ownership; retaining passthrough chain");
                return false;
            }

            ClearHookRecords();
            g_stopping.store(false, std::memory_order_release);
            spdlog::error("[ActionReceiverGate] Transactional hook installation failed");
            return false;
        }

        g_installed.store(true, std::memory_order_release);
        g_stopping.store(false, std::memory_order_release);
        if (g_slotProtectionRestoreFailed.exchange(false, std::memory_order_acq_rel)) {
            spdlog::critical("[ActionReceiverGate] A vtable page-protection restore failed; the gate is installed but a page may remain writable");
        }

        spdlog::info("[ActionReceiverGate] Installed action-only ShouldHandleEvent gates (Attack, Activate, VATS)");
        return true;
    }

    bool ActionReceiverGate::Uninstall()
    {
        std::scoped_lock lifecycle(g_lifecycleLock);
        g_configuration.store(0, std::memory_order_release);
        if (!g_installed.load(std::memory_order_acquire)) {
            return true;
        }

        g_stopping.store(true, std::memory_order_release);
        for (const auto& hook : g_hooks) {
            if (!OwnsSlot(hook)) {
                spdlog::warn("[ActionReceiverGate] Newer vtable owner detected; preserving process-lifetime passthrough chain");
                return false;
            }
        }

        std::size_t restoredFrom = g_hooks.size();
        while (restoredFrom > 0) {
            --restoredFrom;
            const auto& hook = g_hooks[restoredFrom];
            if (!WriteOwnedSlot(hook, hook.replacement, hook.next)) {
                // Put back what was already restored, the chain stays whole in passthrough.
                for (std::size_t index = restoredFrom + 1;
                     index < g_hooks.size();
                     ++index) {
                    const auto& restored = g_hooks[index];
                    WriteOwnedSlot(restored, restored.next, restored.replacement);
                }

                spdlog::error("[ActionReceiverGate] Failed to restore {} slot; retaining passthrough state", hook.name);
                return false;
            }
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
        while (g_inFlight.load(std::memory_order_acquire) != 0 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }

        if (g_inFlight.load(std::memory_order_acquire) != 0) {
            spdlog::warn("[ActionReceiverGate] Timed out waiting for callbacks; captured chain retained");
            return false;
        }

        ClearHookRecords();
        g_installed.store(false, std::memory_order_release);
        g_stopping.store(false, std::memory_order_release);
        if (g_slotProtectionRestoreFailed.exchange(false, std::memory_order_acq_rel)) {
            spdlog::critical("[ActionReceiverGate] A vtable page-protection restore failed during uninstall");
        }

        spdlog::info("[ActionReceiverGate] Uninstalled cleanly");
        return true;
    }

    void ActionReceiverGate::Configure(bool a_attackRemapped, bool a_activateRemapped, bool a_vatsRemapped)
    {
        std::uint32_t configuration = 0;
        if (a_attackRemapped) {
            configuration |= ReceiverConfigurationBit(ActionReceiverKind::kAttack);
        }
        if (a_activateRemapped) {
            configuration |= ReceiverConfigurationBit(ActionReceiverKind::kActivate);
        }
        if (a_vatsRemapped) {
            configuration |= ReceiverConfigurationBit(ActionReceiverKind::kVats);
        }
        g_configuration.store(configuration, std::memory_order_release);
    }

    ActionReceiverGate::State ActionReceiverGate::GetState() const
    {
        std::scoped_lock lifecycle(g_lifecycleLock);

        const auto configuration = g_configuration.load(std::memory_order_acquire);

        State state;
        state.installed = g_installed.load(std::memory_order_acquire);
        state.stopping = g_stopping.load(std::memory_order_acquire);
        state.attackRemapped = (configuration & ReceiverConfigurationBit(ActionReceiverKind::kAttack)) != 0;
        state.activateRemapped = (configuration & ReceiverConfigurationBit(ActionReceiverKind::kActivate)) != 0;
        state.vatsRemapped = (configuration & ReceiverConfigurationBit(ActionReceiverKind::kVats)) != 0;
        state.ownsAttackSlot = OwnsSlot(g_hooks[0]);
        state.ownsActivateSlot = OwnsSlot(g_hooks[1]);
        state.ownsVatsSlot = OwnsSlot(g_hooks[2]);
        return state;
    }

    bool ActionReceiverGate::IsInstalled() const
    {
        return g_installed.load(std::memory_order_acquire);
    }

} // namespace F4VRControls
