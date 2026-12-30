#pragma once

#include "RE/Fallout.h"
#include <atomic>
#include <mutex>
#include <set>
#include <string>

namespace F4VRControls
{
    /**
     * Event-based menu state tracking.
     * Tracks menu open/close events to avoid race conditions with UI thread.
     */
    class MenuChecker
    {
    public:
        static MenuChecker& GetSingleton()
        {
            static MenuChecker instance;
            return instance;
        }

        bool Initialize();

        // Check if any game-stopping menu is open
        bool IsGameStopped() const;

        // Check specific menu states
        bool IsMenuOpen(const char* menuName) const;
        bool IsLoading() const { return m_isLoading.load(std::memory_order_relaxed); }
        bool IsPaused() const { return m_isPaused.load(std::memory_order_relaxed); }
        bool IsPipboyOpen() const { return m_isPipboyOpen.load(std::memory_order_relaxed); }

        // True while the Pipboy is on its inventory page
        bool IsPipboyInventoryPage() const;
        bool ReadPipboyInventoryPage() const;

        // The quick container has no menu event, so this reads the captured input handler
        bool IsQuickContainerOpen() const;

        bool IsInventoryOpen() const { return m_isInventoryOpen.load(std::memory_order_relaxed); }
        bool IsFavoritesOpen() const { return m_isFavoritesOpen.load(std::memory_order_relaxed); }
        bool IsContainerOpen() const { return m_isContainerOpen.load(std::memory_order_relaxed); }
        bool IsDialogueOpen() const { return m_isDialogueOpen.load(std::memory_order_relaxed); }
        bool IsWorkshopOpen() const { return m_isWorkshopOpen.load(std::memory_order_relaxed); }
        bool IsBarterOpen() const { return m_isBarterOpen.load(std::memory_order_relaxed); }
        bool IsCraftingOpen() const { return m_isCraftingOpen.load(std::memory_order_relaxed); }
        bool IsLooksMenuOpen() const { return m_isLooksMenuOpen.load(std::memory_order_relaxed); }
        bool IsVATSOpen() const { return m_isVATSOpen.load(std::memory_order_relaxed); }
        bool IsScopeOpen() const { return m_isScopeOpen.load(std::memory_order_relaxed); }

        // Clear all cached menu states
        void ClearState();

        // Forget everything and read the open menus back from the UI, after a load
        void Resync();

    private:
        MenuChecker() = default;
        ~MenuChecker() = default;
        MenuChecker(const MenuChecker&) = delete;
        MenuChecker& operator=(const MenuChecker&) = delete;

        // Event sink for menu open/close events
        class MenuEventSink : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
        {
        public:
            MenuEventSink(MenuChecker& owner) : m_owner(owner) {}

            RE::BSEventNotifyControl ProcessEvent(
                const RE::MenuOpenCloseEvent& a_event,
                RE::BSTEventSource<RE::MenuOpenCloseEvent>* a_source) override;

        private:
            MenuChecker& m_owner;
        };

        MenuEventSink m_eventSink{ *this };
        bool m_initialized = false;

        // Atomic flags for menu states
        std::atomic<bool> m_isLoading{ false };
        std::atomic<bool> m_isPaused{ false };
        std::atomic<bool> m_isPipboyOpen{ false };
        std::atomic<bool> m_isMainMenu{ false };
        std::atomic<bool> m_isInventoryOpen{ false };
        std::atomic<bool> m_isFavoritesOpen{ false };
        std::atomic<bool> m_isContainerOpen{ false };
        std::atomic<bool> m_isDialogueOpen{ false };
        std::atomic<bool> m_isConsoleOpen{ false };
        std::atomic<bool> m_isMessageBoxOpen{ false };
        std::atomic<bool> m_isTerminalOpen{ false };
        std::atomic<bool> m_isWorkshopOpen{ false };
        std::atomic<bool> m_isBarterOpen{ false };
        std::atomic<bool> m_isCraftingOpen{ false };
        std::atomic<bool> m_isLooksMenuOpen{ false };
        std::atomic<int> m_otherBlockingMenus{ 0 };
        std::mutex m_otherMenusLock;
        std::set<std::string> m_otherOpenMenus;
        mutable std::atomic<bool> m_pipboyInventoryPage{ false };
        mutable std::atomic<bool> m_pipboyPageReadQueued{ false };
        mutable std::atomic<std::chrono::steady_clock::time_point> m_pipboyPageReadAt{ std::chrono::steady_clock::time_point{} };
        std::atomic<bool> m_isVATSOpen{ false };
        std::atomic<bool> m_isScopeOpen{ false };

        // Combined flag for any blocking menu
        std::atomic<bool> m_isGameStopped{ false };

        void UpdateGameStopped();
    };

} // namespace F4VRControls
