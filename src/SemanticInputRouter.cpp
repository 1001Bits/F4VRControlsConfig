#include "SemanticInputRouter.h"
#include "WandDevice.h"
#include "WandGripActionGate.h"
#include <spdlog/spdlog.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace F4VRControls
{
    namespace
    {
        constexpr std::size_t kMaxInputEvents = 1024;

        constexpr std::size_t kMaxSyntheticEventRanges = 16;

        // sizeof(RE::ButtonEvent)
        constexpr std::size_t kSyntheticEventSize = 0x40;

        struct SyntheticEventRange
        {
            std::uintptr_t begin = 0;
            std::uintptr_t end = 0;
        };

        thread_local std::size_t g_syntheticEventRangeDepth = 0;
        thread_local std::array<SyntheticEventRange, kMaxSyntheticEventRanges> g_syntheticEventRanges{};

        class SyntheticEventScope
        {
        public:
            SyntheticEventScope(const void* a_begin, std::size_t a_count, std::size_t a_eventSize)
            {
                // Nesting deeper than the stack is not tracked; those events read as physical input.
                if (!a_begin || a_count == 0 ||
                    g_syntheticEventRangeDepth >= g_syntheticEventRanges.size()) {
                    return;
                }

                const auto begin = reinterpret_cast<std::uintptr_t>(a_begin);
                g_syntheticEventRanges[g_syntheticEventRangeDepth++] = SyntheticEventRange{
                    begin,
                    begin + a_count * a_eventSize
                };

                m_active = true;
            }

            ~SyntheticEventScope()
            {
                if (m_active) {
                    --g_syntheticEventRangeDepth;
                    g_syntheticEventRanges[g_syntheticEventRangeDepth] = SyntheticEventRange{};
                }
            }

            SyntheticEventScope(const SyntheticEventScope&) = delete;
            SyntheticEventScope& operator=(const SyntheticEventScope&) = delete;

        private:
            bool m_active = false;
        };

        // Only exact element addresses inside a live range count.
        bool IsSyntheticEventPointer(const RE::InputEvent* a_event)
        {
            if (a_event) {
                const auto address = reinterpret_cast<std::uintptr_t>(a_event);

                for (std::size_t i = g_syntheticEventRangeDepth;
                     i > 0;
                     --i) {
                    const auto& range = g_syntheticEventRanges[i - 1];
                    if (address >= range.begin && address < range.end &&
                        (address - range.begin) % kSyntheticEventSize == 0) {
                        return true;
                    }
                }
            }
            return false;
        }

        constexpr std::size_t kTargetCount = 3;

        std::size_t TargetIndex(SemanticInputTarget a_target)
        {
            return static_cast<std::size_t>(a_target);
        }

        bool IsValidTarget(SemanticInputTarget a_target)
        {
            return TargetIndex(a_target) < kTargetCount;
        }

        struct SuppressionKey
        {
            SemanticInputTarget target = SemanticInputTarget::kPlayerControls;
            std::string eventName;

            friend bool operator==(const SuppressionKey&, const SuppressionKey&) = default;
        };

        struct SuppressionKeyHash
        {
            std::size_t operator()(const SuppressionKey& a_key) const noexcept
            {
                const std::size_t nameHash = std::hash<std::string>{}(a_key.eventName);
                const std::size_t targetHash = std::hash<std::uint8_t>{}(static_cast<std::uint8_t>(a_key.target));
                return nameHash ^ (targetHash + 0x9E3779B9 + (nameHash << 6) + (nameHash >> 2));
            }
        };

        // The device id is not part of the identity: it is fixed when the event first goes down,
        // so its release still finds it after a controller index or handedness change.
        struct EventKey
        {
            SemanticInputTarget target = SemanticInputTarget::kPlayerControls;
            std::string eventName;
            RE::INPUT_DEVICE device = RE::INPUT_DEVICE::kKeyboard;
            int deviceID = 0;
            int idCode = -1;

            friend bool operator==(const EventKey& a_lhs, const EventKey& a_rhs)
            {
                return a_lhs.target == a_rhs.target && a_lhs.eventName == a_rhs.eventName &&
                    a_lhs.device == a_rhs.device && a_lhs.idCode == a_rhs.idCode;
            }
        };

        struct EventKeyHash
        {
            std::size_t operator()(const EventKey& a_key) const noexcept
            {
                std::size_t seed = std::hash<std::string>{}(a_key.eventName);
                const auto combine = [&seed](std::size_t a_value) {
                    seed ^= a_value + 0x9E3779B9 + (seed << 6) + (seed >> 2);
                };
                combine(std::hash<std::uint8_t>{}(static_cast<std::uint8_t>(a_key.target)));
                combine(std::hash<int>{}(static_cast<int>(a_key.device)));
                combine(std::hash<int>{}(a_key.idCode));
                return seed;
            }
        };

        enum class CommandType : std::uint8_t
        {
            kPulse,
            kTimedHold,
            kSetHeld
        };

        enum class Transition : std::uint8_t
        {
            kDown,
            kUp
        };

        struct PendingCommand
        {
            CommandType type = CommandType::kPulse;
            EventKey key;
            bool held = false;
            std::chrono::milliseconds duration{ 0 };
            std::chrono::steady_clock::time_point queuedAt = std::chrono::steady_clock::now();
        };

        // A pulse that waited longer than this (a load screen, a menu) is stale and dropped
        constexpr std::chrono::milliseconds kPulseExpiry{ 250 };

        struct PendingEmission
        {
            EventKey key;
            float value = 0.0f;
            float heldDownSecs = 0.0f;
        };

        struct RuntimeState
        {
            std::deque<Transition> transitions;
            std::chrono::steady_clock::time_point downAt{};
            std::chrono::steady_clock::time_point releaseAt{};
            bool active = false;
            bool timedRelease = false;
        };

        // Same layout as RE::ButtonEvent, which CommonLibF4 declares novtable. Carries the
        // game's vtable so the engine treats it as a real ButtonEvent.
        struct SyntheticButtonEvent
        {
            std::uintptr_t* vtable;
            REX::EnumSet<RE::INPUT_DEVICE, std::int32_t> device;
            int deviceID;
            REX::EnumSet<RE::INPUT_EVENT_TYPE, std::int32_t> eventType{ RE::INPUT_EVENT_TYPE::kButton };
            std::uint32_t pad14 = 0;

            // Dispatch links these in front of the engine's queue.
            RE::InputEvent* next = nullptr;
            std::uint32_t timeCode = std::numeric_limits<std::uint32_t>::max();
            REX::EnumSet<RE::InputEvent::HANDLED_RESULT, std::int32_t> handled{ RE::InputEvent::HANDLED_RESULT::kUnhandled };

            // RE::IDEvent
            RE::BSFixedString eventName;
            int idCode;
            bool disabled = false;
            std::array<std::byte, 3> pad35{};
            float value;
            float heldDownSecs;

            explicit SyntheticButtonEvent(const PendingEmission& a_emission) :
                vtable(GetButtonEventVtable()),
                device(a_emission.key.device),
                deviceID(a_emission.key.deviceID),
                eventName(a_emission.key.eventName.c_str()),
                idCode(a_emission.key.idCode),
                value(a_emission.value),
                heldDownSecs(a_emission.heldDownSecs)
            {
            }

            RE::InputEvent* AsInputEvent()
            {
                return reinterpret_cast<RE::InputEvent*>(this);
            }

        private:
            static std::uintptr_t* GetButtonEventVtable()
            {
                static REL::Relocation<std::uintptr_t> vtableAddress{ RE::VTABLE::ButtonEvent[0] };
                return reinterpret_cast<std::uintptr_t*>(vtableAddress.address());
            }
        };

        static_assert(sizeof(SyntheticButtonEvent) == kSyntheticEventSize);
        static_assert(sizeof(RE::ButtonEvent) == kSyntheticEventSize);
        static_assert(offsetof(SyntheticButtonEvent, device) == 0x08);
        static_assert(offsetof(SyntheticButtonEvent, deviceID) == 0x0C);
        static_assert(offsetof(SyntheticButtonEvent, eventType) == 0x10);
        static_assert(offsetof(SyntheticButtonEvent, next) == 0x18);
        static_assert(offsetof(SyntheticButtonEvent, timeCode) == 0x20);
        static_assert(offsetof(SyntheticButtonEvent, handled) == 0x24);
        static_assert(offsetof(SyntheticButtonEvent, eventName) == 0x28);
        static_assert(offsetof(SyntheticButtonEvent, idCode) == 0x30);
        static_assert(offsetof(SyntheticButtonEvent, disabled) == 0x34);
        static_assert(offsetof(SyntheticButtonEvent, value) == 0x38);
        static_assert(offsetof(SyntheticButtonEvent, heldDownSecs) == 0x3C);

        // Unlinks suppressed events from the engine's queue for the lifetime of the object
        // and restores every original link afterwards.
        class FilteredEventChain
        {
        public:
            FilteredEventChain(
                const RE::InputEvent* a_head,
                const std::unordered_set<std::string>& a_suppressedNames) :
                m_head(a_head)
            {
                if (!a_head || a_suppressedNames.empty()) {
                    return;
                }

                auto* current = const_cast<RE::InputEvent*>(a_head);
                while (current && m_savedLinks.size() < kMaxInputEvents) {
                    m_savedLinks.push_back({ current, current->next });
                    current = current->next;
                }

                // A longer queue passes through unfiltered.
                if (current) {
                    m_savedLinks.clear();
                    spdlog::error("[SemanticInputRouter] Input queue exceeded {} entries; suppression skipped", kMaxInputEvents);
                    return;
                }

                // Relink the kept events in place.
                RE::InputEvent* firstKept = nullptr;
                RE::InputEvent* previousKept = nullptr;
                for (const auto& link : m_savedLinks) {
                    if (ShouldSuppress(link.event, a_suppressedNames)) {
                        continue;
                    }

                    if (!firstKept) {
                        firstKept = link.event;
                    }
                    if (previousKept) {
                        previousKept->next = link.event;
                    }
                    previousKept = link.event;
                }

                if (previousKept) {
                    previousKept->next = nullptr;
                }

                m_head = firstKept;
                m_rewired = true;
            }

            ~FilteredEventChain()
            {
                if (!m_rewired) {
                    return;
                }

                for (const auto& link : m_savedLinks) {
                    link.event->next = link.next;
                }
            }

            FilteredEventChain(const FilteredEventChain&) = delete;
            FilteredEventChain& operator=(const FilteredEventChain&) = delete;

            const RE::InputEvent* GetHead() const
            {
                return m_head;
            }

        private:
            struct SavedLink
            {
                RE::InputEvent* event;
                RE::InputEvent* next;
            };

            static bool ShouldSuppress(
                const RE::InputEvent* a_event,
                const std::unordered_set<std::string>& a_suppressedNames)
            {
                if (!a_event || !a_event->HasIDCode()) {
                    return false;
                }

                const auto& eventName = static_cast<const RE::IDEvent*>(a_event)->QRawUserEvent();

                return a_suppressedNames.contains(std::string(eventName.c_str(), eventName.length()));
            }

            std::vector<SavedLink> m_savedLinks;
            const RE::InputEvent* m_head = nullptr;
            bool m_rewired = false;
        };
    }

    struct SemanticInputRouter::Impl
    {
        using ReceiverFn = void (*)(void*, const RE::InputEvent*);

        struct HookRecord
        {
            std::uintptr_t* slot = nullptr;
            std::uintptr_t original = 0;
            std::uintptr_t replacement = 0;
            bool installed = false;
            bool ownershipLost = false;
        };

        static thread_local std::array<bool, kTargetCount> dispatching;

        bool Initialize()
        {
            std::scoped_lock hookLock(hookMutex);
            if (initialized.load(std::memory_order_acquire)) {
                return true;
            }

            if (std::ranges::any_of(hooks, [](const HookRecord& a_hook) {
                    return a_hook.ownershipLost;
                })) {
                spdlog::error("[SemanticInputRouter] Cannot reinstall: a newer hook still references this router");
                return false;
            }

            // Hooks pass events straight through until all three are in place.
            accepting.store(false, std::memory_order_release);

            REL::Relocation<std::uintptr_t> playerVtable{ RE::VTABLE::PlayerControls[0] };
            REL::Relocation<std::uintptr_t> menuVtable{ RE::VTABLE::MenuControls[0] };
            REL::Relocation<std::uintptr_t> uiVtable{ RE::VTABLE::UI[0] };

            const bool playerOK = InstallHook(
                SemanticInputTarget::kPlayerControls,
                playerVtable.address(),
                reinterpret_cast<std::uintptr_t>(&PlayerControlsHook),
                "PlayerControls");
            const bool menuOK = playerOK && InstallHook(
                SemanticInputTarget::kMenuControls,
                menuVtable.address(),
                reinterpret_cast<std::uintptr_t>(&MenuControlsHook),
                "MenuControls");
            const bool uiOK = menuOK && InstallHook(
                SemanticInputTarget::kUI,
                uiVtable.address(),
                reinterpret_cast<std::uintptr_t>(&UIHook),
                "UI");

            if (!uiOK) {
                RestoreOwnedHooks();
                return false;
            }

            accepting.store(true, std::memory_order_release);
            initialized.store(true, std::memory_order_release);
            spdlog::info(
                "[SemanticInputRouter] Installed named-event hooks for PlayerControls, MenuControls, and UI");

            return true;
        }

        void Shutdown()
        {
            std::scoped_lock hookLock(hookMutex);
            if (!initialized.load(std::memory_order_acquire) &&
                std::ranges::none_of(hooks, [](const HookRecord& a_hook) {
                    return a_hook.installed;
                })) {
                return;
            }

            accepting.store(false, std::memory_order_release);
            RestoreOwnedHooks();
            initialized.store(false, std::memory_order_release);

            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
            while (inFlight.load(std::memory_order_acquire) != 0 &&
                   std::chrono::steady_clock::now() < deadline) {
                std::this_thread::yield();
            }
            const auto remaining = inFlight.load(std::memory_order_acquire);
            if (remaining != 0) {
                spdlog::warn(
                    "[SemanticInputRouter] {} input dispatch(es) still active at shutdown",
                    remaining);
            }

            std::scoped_lock stateLock(stateMutex);
            suppressed.clear();
            commands.clear();
            requestedHeld.clear();
            runtime.clear();
            spdlog::info("[SemanticInputRouter] Shutdown complete");
        }

        void ConfigureSuppression(
            SemanticInputTarget a_target,
            std::string_view a_eventName,
            bool a_suppress)
        {
            if (!IsValidTarget(a_target) || a_eventName.empty()) {
                return;
            }

            SuppressionKey key{ a_target, std::string(a_eventName) };
            std::scoped_lock lock(stateMutex);
            if (a_suppress) {
                suppressed.insert(std::move(key));
            } else {
                suppressed.erase(key);
            }
        }

        void SetSuppressionPaused(bool a_paused)
        {
            suppressionPaused.store(a_paused, std::memory_order_release);
        }

        void QueuePulse(
            SemanticInputTarget a_target,
            std::string_view a_eventName,
            RE::INPUT_DEVICE a_device,
            int a_idCode,
            int a_deviceID)
        {
            if (!IsValidTarget(a_target) || a_eventName.empty()) {
                return;
            }

            PendingCommand command;
            command.type = CommandType::kPulse;
            command.key = MakeEventKey(
                a_target,
                a_eventName,
                a_device,
                a_idCode,
                a_deviceID);

            std::scoped_lock lock(stateMutex);
            const auto held = requestedHeld.find(command.key);
            if (held != requestedHeld.end() && held->second) {
                // A pulse would release an event that SetHeld is holding.
                return;
            }

            commands.push_back(std::move(command));
        }

        void SetHeld(
            SemanticInputTarget a_target,
            std::string_view a_eventName,
            bool a_held,
            RE::INPUT_DEVICE a_device,
            int a_idCode,
            int a_deviceID)
        {
            if (!IsValidTarget(a_target) || a_eventName.empty()) {
                return;
            }

            auto key = MakeEventKey(
                a_target,
                a_eventName,
                a_device,
                a_idCode,
                a_deviceID);

            std::scoped_lock lock(stateMutex);
            const auto found = requestedHeld.find(key);
            const bool previous = found != requestedHeld.end() && found->second;
            if (previous == a_held) {
                return;
            }

            requestedHeld.insert_or_assign(key, a_held);
            commands.push_back(PendingCommand{
                .type = CommandType::kSetHeld,
                .key = std::move(key),
                .held = a_held,
                .duration = std::chrono::milliseconds(0),
            });
        }

        void QueueTimedHold(
            SemanticInputTarget a_target,
            std::string_view a_eventName,
            std::chrono::milliseconds a_duration,
            RE::INPUT_DEVICE a_device,
            int a_idCode,
            int a_deviceID)
        {
            if (!IsValidTarget(a_target) || a_eventName.empty()) {
                return;
            }

            PendingCommand command;
            command.type = CommandType::kTimedHold;
            command.key = MakeEventKey(
                a_target,
                a_eventName,
                a_device,
                a_idCode,
                a_deviceID);
            command.duration = std::max(
                std::chrono::milliseconds(1),
                a_duration);

            std::scoped_lock lock(stateMutex);
            commands.push_back(std::move(command));
        }

        static void PlayerControlsHook(
            RE::PlayerControls* a_self,
            const RE::InputEvent* a_queueHead)
        {
            // PlayerControls runs on the input thread, where the wand-grip gate can drain its queue.
            WandGripActionGate::GetSingleton().PumpQueuedFromPlayerControlsInputThread();

            Get().Dispatch(
                SemanticInputTarget::kPlayerControls,
                a_self,
                a_queueHead);
        }

        static void MenuControlsHook(
            RE::MenuControls* a_self,
            const RE::InputEvent* a_queueHead)
        {
            Get().Dispatch(
                SemanticInputTarget::kMenuControls,
                a_self,
                a_queueHead);
        }

        static void UIHook(RE::UI* a_self, const RE::InputEvent* a_queueHead)
        {
            Get().Dispatch(SemanticInputTarget::kUI, a_self, a_queueHead);
        }

        void Dispatch(
            SemanticInputTarget a_target,
            void* a_receiver,
            const RE::InputEvent* a_queueHead)
        {
            const auto index = TargetIndex(a_target);
            const auto originalAddress = hooks[index].original;
            if (originalAddress == 0) {
                return;
            }

            // The original re-entered this hook; its nested events pass straight through.
            if (dispatching[index]) {
                reinterpret_cast<ReceiverFn>(originalAddress)(a_receiver, a_queueHead);
                return;
            }

            struct InFlightGuard
            {
                explicit InFlightGuard(Impl& a_owner) :
                    owner(a_owner)
                {
                    owner.inFlight.fetch_add(1, std::memory_order_acq_rel);
                }
                ~InFlightGuard()
                {
                    owner.inFlight.fetch_sub(1, std::memory_order_acq_rel);
                }
                Impl& owner;
            } inFlightGuard(*this);

            if (!accepting.load(std::memory_order_acquire)) {
                reinterpret_cast<ReceiverFn>(originalAddress)(a_receiver, a_queueHead);
                return;
            }

            struct DispatchGuard
            {
                explicit DispatchGuard(bool& a_flag) : flag(a_flag) { flag = true; }
                ~DispatchGuard() { flag = false; }
                bool& flag;
            } dispatchGuard(dispatching[index]);

            std::unordered_set<std::string> suppressedNames;
            std::vector<PendingEmission> emissions;
            CollectFrameWork(a_target, suppressedNames, emissions);

            FilteredEventChain filtered(a_queueHead, suppressedNames);
            const RE::InputEvent* dispatchHead = filtered.GetHead();

            std::vector<SyntheticButtonEvent> syntheticEvents;
            syntheticEvents.reserve(emissions.size());
            for (const auto& emission : emissions) {
                syntheticEvents.emplace_back(emission);
            }

            for (std::size_t i = syntheticEvents.size(); i > 0; --i) {
                auto& current = syntheticEvents[i - 1];
                current.next = const_cast<RE::InputEvent*>(dispatchHead);
                dispatchHead = current.AsInputEvent();
            }

            SyntheticEventScope syntheticScope(
                syntheticEvents.data(),
                syntheticEvents.size(),
                sizeof(SyntheticButtonEvent));

            reinterpret_cast<ReceiverFn>(originalAddress)(a_receiver, dispatchHead);
        }

        static Impl& Get()
        {
            return *SemanticInputRouter::GetSingleton().m_impl;
        }

        static EventKey MakeEventKey(
            SemanticInputTarget a_target,
            std::string_view a_eventName,
            RE::INPUT_DEVICE a_device,
            int a_idCode,
            int a_deviceID)
        {
            // MenuOpenHandler only takes Pause from the secondary wand. The other routed
            // handlers either ask for the primary wand or do not check named events.
            const int deviceID = a_deviceID != kAutoWandDevice
                ? a_deviceID
                : GetWandDeviceID(a_eventName == "Pause" ? Wand::kSecondary : Wand::kPrimary);

            // Device 0 is the headset, which hand-checking handlers refuse
            static std::atomic<bool> warnedHeadsetDevice{ false };
            if (deviceID == 0 && a_deviceID == kAutoWandDevice &&
                !warnedHeadsetDevice.exchange(true, std::memory_order_acq_rel)) {
                spdlog::warn("[SemanticInputRouter] No controller index known yet; '{}' goes out from the headset device", a_eventName);
            }

            return EventKey{
                a_target,
                std::string(a_eventName),
                a_device,
                deviceID,
                a_idCode
            };
        }

        void CollectFrameWork(
            SemanticInputTarget a_target,
            std::unordered_set<std::string>& a_suppressedNames,
            std::vector<PendingEmission>& a_emissions)
        {
            const auto now = std::chrono::steady_clock::now();
            std::scoped_lock lock(stateMutex);

            if (!suppressionPaused.load(std::memory_order_acquire)) {
                for (const auto& key : suppressed) {
                    if (key.target == a_target) {
                        a_suppressedNames.insert(key.eventName);
                    }
                }
            }

            std::deque<PendingCommand> commandsForOtherTargets;
            while (!commands.empty()) {
                PendingCommand command = std::move(commands.front());
                commands.pop_front();
                if (command.key.target != a_target) {
                    commandsForOtherTargets.push_back(std::move(command));
                    continue;
                }

                if (command.type == CommandType::kPulse && now - command.queuedAt > kPulseExpiry) {
                    continue;
                }

                auto& state = runtime[command.key];
                if (command.type == CommandType::kPulse) {
                    state.transitions.push_back(Transition::kDown);
                    state.transitions.push_back(Transition::kUp);
                } else {
                    if (command.type == CommandType::kTimedHold) {
                        if (!state.active) {
                            state.transitions.push_back(Transition::kDown);
                        }

                        state.releaseAt = now + command.duration;
                        state.timedRelease = true;
                    } else {
                        state.timedRelease = false;
                        state.transitions.push_back(command.held ? Transition::kDown : Transition::kUp);
                    }
                }
            }

            commands.swap(commandsForOtherTargets);

            for (auto it = runtime.begin(); it != runtime.end();) {
                auto& state = it->second;

                if (it->first.target != a_target) {
                    ++it;
                    continue;
                }

                // Timed holds release on the first frame past their deadline.
                if (state.active && state.timedRelease &&
                    now >= state.releaseAt) {
                    state.transitions.push_back(Transition::kUp);

                    state.timedRelease = false;
                }

                while (!state.transitions.empty()) {
                    const bool transitionWantsActive = state.transitions.front() == Transition::kDown;

                    if (transitionWantsActive != state.active) {
                        break;
                    }
                    state.transitions.pop_front();
                }

                if (!state.transitions.empty()) {
                    Transition transition = state.transitions.front();
                    state.transitions.pop_front();
                    if (transition == Transition::kDown) {
                        state.active = true;
                        state.downAt = now;
                        a_emissions.push_back(PendingEmission{ it->first, 1.0f, 0.0f });
                    } else {
                        const float heldDownSecs = std::max(
                            std::chrono::duration<float>(now - state.downAt).count(),
                            0.001f);
                        state.active = false;
                        a_emissions.push_back(PendingEmission{
                            it->first,
                            0.0f,
                            heldDownSecs });
                    }
                } else {
                    if (state.active) {
                        const float heldDownSecs = std::max(
                            std::chrono::duration<float>(now - state.downAt).count(),
                            0.001f);
                        a_emissions.push_back(PendingEmission{
                            it->first,
                            1.0f,
                            heldDownSecs });
                    }
                }

                if (!state.active && state.transitions.empty()) {
                    const auto requested = requestedHeld.find(it->first);
                    if (requested == requestedHeld.end() || !requested->second) {
                        requestedHeld.erase(it->first);
                        it = runtime.erase(it);
                        continue;
                    }
                }
                ++it;
            }
        }

        bool InstallHook(
            SemanticInputTarget a_target,
            std::uintptr_t a_vtableAddress,
            std::uintptr_t a_replacement,
            const char* a_name)
        {
            auto& record = hooks[TargetIndex(a_target)];
            record.slot = reinterpret_cast<std::uintptr_t*>(a_vtableAddress);
            record.replacement = a_replacement;
            record.original = *record.slot;
            if (record.original == 0 || record.original == a_replacement) {
                spdlog::error("[SemanticInputRouter] {} vtable slot is invalid/already hooked", a_name);
                return false;
            }

            // REL::safe_write takes care of the vtable page's protection.
            REL::safe_write(a_vtableAddress, record.replacement);

            // Confirm the write landed before claiming the slot.
            if (*record.slot != record.replacement) {
                spdlog::error(
                    "[SemanticInputRouter] Failed to install {} input hook",
                    a_name);
                return false;
            }

            record.installed = true;
            spdlog::debug(
                "[SemanticInputRouter] Hooked {}::PerformInputProcessing (original=0x{:X})",
                a_name,
                record.original);

            return true;
        }

        void RestoreOwnedHooks()
        {
            for (std::size_t index = hooks.size(); index > 0; --index) {
                auto& record = hooks[index - 1];
                if (!record.installed || !record.slot) {
                    continue;
                }

                // If another mod hooked the slot after us, restoring would cut it out of the chain.
                if (*record.slot == record.replacement) {
                    REL::safe_write(
                        reinterpret_cast<std::uintptr_t>(record.slot),
                        record.original);
                } else {
                    record.ownershipLost = true;
                    spdlog::warn(
                        "[SemanticInputRouter] Vtable ownership changed; leaving the newer hook intact");
                }

                record.installed = false;
            }
        }

        std::array<HookRecord, kTargetCount> hooks{};
        std::mutex hookMutex;
        std::mutex stateMutex;
        std::unordered_set<SuppressionKey, SuppressionKeyHash> suppressed;
        std::atomic<bool> suppressionPaused{ false };
        std::deque<PendingCommand> commands;
        std::unordered_map<EventKey, bool, EventKeyHash> requestedHeld;
        std::unordered_map<EventKey, RuntimeState, EventKeyHash> runtime;
        std::atomic<bool> accepting{ false };
        std::atomic<bool> initialized{ false };
        std::atomic<std::uint32_t> inFlight{ 0 };
    };

    thread_local std::array<bool, kTargetCount> SemanticInputRouter::Impl::dispatching{};

    SemanticInputRouter& SemanticInputRouter::GetSingleton()
    {
        // Never destroyed: a newer hook that took over one of our vtable slots
        // can keep calling into this router until the process exits.
        static auto* singleton = new SemanticInputRouter();
        return *singleton;
    }

    SemanticInputRouter::SemanticInputRouter() :
        m_impl(std::make_unique<Impl>())
    {
    }

    SemanticInputRouter::~SemanticInputRouter() = default;

    bool SemanticInputRouter::Initialize()
    {
        return m_impl->Initialize();
    }

    void SemanticInputRouter::Shutdown()
    {
        m_impl->Shutdown();
    }

    bool SemanticInputRouter::IsInitialized() const
    {
        return m_impl->initialized.load(std::memory_order_acquire);
    }

    bool SemanticInputRouter::IsSyntheticEvent(const RE::InputEvent* a_event)
    {
        return IsSyntheticEventPointer(a_event);
    }

    void SemanticInputRouter::ConfigureSuppression(
        SemanticInputTarget a_target,
        std::string_view a_eventName,
        bool a_suppress)
    {
        m_impl->ConfigureSuppression(a_target, a_eventName, a_suppress);
    }

    void SemanticInputRouter::SetSuppressionPaused(bool a_paused)
    {
        m_impl->SetSuppressionPaused(a_paused);
    }

    void SemanticInputRouter::QueuePulse(
        SemanticInputTarget a_target,
        std::string_view a_eventName,
        RE::INPUT_DEVICE a_device,
        int a_idCode,
        int a_deviceID)
    {
        m_impl->QueuePulse(
            a_target,
            a_eventName,
            a_device,
            a_idCode,
            a_deviceID);
    }

    void SemanticInputRouter::SetHeld(
        SemanticInputTarget a_target,
        std::string_view a_eventName,
        bool a_held,
        RE::INPUT_DEVICE a_device,
        int a_idCode,
        int a_deviceID)
    {
        m_impl->SetHeld(
            a_target,
            a_eventName,
            a_held,
            a_device,
            a_idCode,
            a_deviceID);
    }

    void SemanticInputRouter::QueueTimedHold(
        SemanticInputTarget a_target,
        std::string_view a_eventName,
        std::chrono::milliseconds a_duration,
        RE::INPUT_DEVICE a_device,
        int a_idCode,
        int a_deviceID)
    {
        m_impl->QueueTimedHold(
            a_target,
            a_eventName,
            a_duration,
            a_device,
            a_idCode,
            a_deviceID);
    }
}
