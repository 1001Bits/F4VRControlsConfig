#include "MenuChecker.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <string_view>
#include "InputTrace.h"
#include "WandGripActionGate.h"
#include <spdlog/spdlog.h>

namespace F4VRControls
{
    bool MenuChecker::Initialize()
    {
        if (m_initialized) {
            return true;
        }

        auto* ui = RE::UI::GetSingleton();
        if (!ui) {
            spdlog::warn("[MenuChecker] UI singleton not available");
            return false;
        }

        // Register for menu open/close events
        ui->GetEventSource<RE::MenuOpenCloseEvent>()->RegisterSink(&m_eventSink);

        m_initialized = true;
        spdlog::info("[MenuChecker] Registered for menu open/close events");
        return true;
    }

    bool MenuChecker::IsGameStopped() const
    {
        return m_isGameStopped.load(std::memory_order_relaxed);
    }

    // Scaleform belongs to the game thread and this is asked from the controller hook, so the
    // page is read there a few times a second and the hook uses the latest answer.
    bool MenuChecker::IsPipboyInventoryPage() const
    {
        if (!IsPipboyOpen()) {
            return false;
        }

        const auto now = std::chrono::steady_clock::now();
        const auto queued = m_pipboyPageReadAt.load(std::memory_order_acquire);
        if (now - queued >= std::chrono::milliseconds(100) &&
            !m_pipboyPageReadQueued.exchange(true, std::memory_order_acq_rel)) {
            m_pipboyPageReadAt.store(now, std::memory_order_release);
            if (const auto* tasks = F4SE::GetTaskInterface()) {
                tasks->AddTask([this]() {
                    m_pipboyInventoryPage.store(ReadPipboyInventoryPage(), std::memory_order_release);
                    m_pipboyPageReadQueued.store(false, std::memory_order_release);
                });
            } else {
                m_pipboyPageReadQueued.store(false, std::memory_order_release);
            }
        }

        return m_pipboyInventoryPage.load(std::memory_order_acquire);
    }

    bool MenuChecker::ReadPipboyInventoryPage() const
    {
        if (!IsPipboyOpen()) {
            return false;
        }

        auto* ui = RE::UI::GetSingleton();
        if (!ui) {
            return false;
        }

        const auto menu = ui->GetMenu("PipboyMenu");
        auto* movie = menu ? menu->uiMovie.get() : nullptr;
        if (!movie) {
            return false;
        }

        RE::Scaleform::GFx::Value currentPage;

        // There is no event for page changes, so read the page back from the Pipboy's data model
        if (!movie->GetVariable(std::addressof(currentPage), "root.Menu_mc.DataObj.CurrentPage")) {
            return false;
        }

        // Pages are numbered from the left: 0 STAT, 1 INV, 2 DATA, 3 MAP, 4 RADIO
        if (currentPage.IsNumber()) {
            return currentPage.GetNumber() == 1.0;
        }
        if (currentPage.IsInt() || currentPage.IsUInt()) {
            return currentPage.GetUInt() == 1;
        }
        return false;
    }

    // WandGripActionGate captures the input handler that owns the quick container state,
    // which is what makes this readable without a menu event.
    bool MenuChecker::IsQuickContainerOpen() const
    {
        return WandGripActionGate::GetSingleton()
            .IsQuickContainerOpenFromCapturedHandler();
    }

    bool MenuChecker::IsMenuOpen(const char* menuName) const
    {
        // Check cached atomic flags first
        if (strcmp(menuName, "LoadingMenu") == 0) return m_isLoading.load(std::memory_order_relaxed);
        if (strcmp(menuName, "PauseMenu") == 0) return m_isPaused.load(std::memory_order_relaxed);
        if (strcmp(menuName, "PipboyMenu") == 0) return m_isPipboyOpen.load(std::memory_order_relaxed);
        if (strcmp(menuName, "MainMenu") == 0) return m_isMainMenu.load(std::memory_order_relaxed);
        if (strcmp(menuName, "InventoryMenu") == 0) return m_isInventoryOpen.load(std::memory_order_relaxed);
        if (strcmp(menuName, "FavoritesMenu") == 0) return m_isFavoritesOpen.load(std::memory_order_relaxed);
        if (strcmp(menuName, "ContainerMenu") == 0) return m_isContainerOpen.load(std::memory_order_relaxed);
        if (strcmp(menuName, "DialogueMenu") == 0) return m_isDialogueOpen.load(std::memory_order_relaxed);
        if (strcmp(menuName, "Console") == 0) return m_isConsoleOpen.load(std::memory_order_relaxed);
        if (strcmp(menuName, "MessageBoxMenu") == 0) return m_isMessageBoxOpen.load(std::memory_order_relaxed);
        if (strcmp(menuName, "TerminalMenu") == 0) return m_isTerminalOpen.load(std::memory_order_relaxed);
        if (strcmp(menuName, "WorkshopMenu") == 0) return m_isWorkshopOpen.load(std::memory_order_relaxed);
        if (strcmp(menuName, "BarterMenu") == 0) return m_isBarterOpen.load(std::memory_order_relaxed);
        if (strcmp(menuName, "CraftingMenu") == 0) return m_isCraftingOpen.load(std::memory_order_relaxed);
        if (strcmp(menuName, "LooksMenu") == 0) return m_isLooksMenuOpen.load(std::memory_order_relaxed);
        if (strcmp(menuName, "VATSMenu") == 0) return m_isVATSOpen.load(std::memory_order_relaxed);
        if (strcmp(menuName, "ScopeMenu") == 0) return m_isScopeOpen.load(std::memory_order_relaxed);

        // Fallback to direct UI check
        auto* ui = RE::UI::GetSingleton();
        if (ui) {
            return ui->GetMenuOpen(menuName);
        }
        return false;
    }

    void MenuChecker::ClearState()
    {
        m_isLoading.store(false, std::memory_order_relaxed);
        m_isPaused.store(false, std::memory_order_relaxed);
        m_isPipboyOpen.store(false, std::memory_order_relaxed);
        m_isMainMenu.store(false, std::memory_order_relaxed);
        m_isInventoryOpen.store(false, std::memory_order_relaxed);
        m_isFavoritesOpen.store(false, std::memory_order_relaxed);
        m_isContainerOpen.store(false, std::memory_order_relaxed);
        m_isDialogueOpen.store(false, std::memory_order_relaxed);
        m_isConsoleOpen.store(false, std::memory_order_relaxed);
        m_isMessageBoxOpen.store(false, std::memory_order_relaxed);
        m_isTerminalOpen.store(false, std::memory_order_relaxed);
        m_isWorkshopOpen.store(false, std::memory_order_relaxed);
        m_isBarterOpen.store(false, std::memory_order_relaxed);
        m_isCraftingOpen.store(false, std::memory_order_relaxed);
        m_isLooksMenuOpen.store(false, std::memory_order_relaxed);
        {
            std::scoped_lock lock(m_otherMenusLock);
            m_otherOpenMenus.clear();
        }
        m_otherBlockingMenus.store(0, std::memory_order_relaxed);
        m_isVATSOpen.store(false, std::memory_order_relaxed);
        m_isScopeOpen.store(false, std::memory_order_relaxed);
        m_isGameStopped.store(false, std::memory_order_relaxed);
        spdlog::info("[MenuChecker] Cleared all menu state");
    }

    namespace
    {
        // Played through, or overlays that never take the controls
        bool IsPassThroughMenu(std::string_view a_menuName)
        {
            static constexpr std::array<std::string_view, 9> kMenus{
                "VATSMenu",
                "ScopeMenu",
                "HUDMenu",
                "CursorMenu",
                "FaderMenu",
                "PowerArmorHUDMenu",
                "FavoritesMenu",
                "PipboyHolotapeMenu",
                "VRHUD"
            };
            return std::ranges::find(kMenus, a_menuName) != kMenus.end();
        }

        // Known to take the input, in case a menu's flags are not readable yet
        bool IsKnownBlockingMenu(std::string_view a_menuName)
        {
            static constexpr std::array<std::string_view, 15> kMenus{
                "BookMenu",
                "CookingMenu",
                "ExamineConfirmMenu",
                "ExamineMenu",
                "HolotapeMenu",
                "LevelUpMenu",
                "LockpickingMenu",
                "MultiActivateMenu",
                "PowerArmorModMenu",
                "RobotModMenu",
                "SitWaitMenu",
                "SleepWaitMenu",
                "SPECIALMenu",
                "VertibirdMenu",
                "Workshop_CaravanMenu"
            };
            return std::ranges::find(kMenus, a_menuName) != kMenus.end();
        }

        // Any menu, including other mods' ones, that pauses the game or switches to menu controls
        bool TakesInput(const RE::BSFixedString& a_menuName)
        {
            const std::string_view name(a_menuName.c_str());
            if (IsPassThroughMenu(name)) {
                return false;
            }
            if (IsKnownBlockingMenu(name)) {
                return true;
            }

            auto* ui = RE::UI::GetSingleton();
            const auto menu = ui ? ui->GetMenu(a_menuName) : nullptr;
            return menu &&
                menu->menuFlags.any(RE::UI_MENU_FLAGS::kPausesGame, RE::UI_MENU_FLAGS::kUsesMenuContext);
        }
    }

    void MenuChecker::Resync()
    {
        ClearState();

        auto* ui = RE::UI::GetSingleton();
        if (!ui) {
            return;
        }

        static constexpr std::array<const char*, 18> kTracked{
            "LoadingMenu", "PauseMenu", "PipboyMenu", "MainMenu", "InventoryMenu", "FavoritesMenu",
            "ContainerMenu", "DialogueMenu", "Console", "MessageBoxMenu", "TerminalMenu", "WorkshopMenu",
            "BarterMenu", "CraftingMenu", "LooksMenu", "VATSMenu", "ScopeMenu", "ExamineMenu"
        };
        for (const char* name : kTracked) {
            if (ui->GetMenuOpen(name)) {
                RE::MenuOpenCloseEvent event{ RE::BSFixedString(name), true };
                m_eventSink.ProcessEvent(event, nullptr);
            }
        }
        spdlog::info("[MenuChecker] Menu state rebuilt");
    }

    void MenuChecker::UpdateGameStopped()
    {
        bool stopped =
            m_isLoading.load(std::memory_order_relaxed) ||
            m_isPaused.load(std::memory_order_relaxed) ||
            m_isPipboyOpen.load(std::memory_order_relaxed) ||
            m_isMainMenu.load(std::memory_order_relaxed) ||
            m_isInventoryOpen.load(std::memory_order_relaxed) ||
            m_isContainerOpen.load(std::memory_order_relaxed) ||
            m_isDialogueOpen.load(std::memory_order_relaxed) ||
            m_isConsoleOpen.load(std::memory_order_relaxed) ||
            m_isMessageBoxOpen.load(std::memory_order_relaxed) ||
            m_isTerminalOpen.load(std::memory_order_relaxed) ||
            m_isWorkshopOpen.load(std::memory_order_relaxed) ||
            m_isBarterOpen.load(std::memory_order_relaxed) ||
            m_isCraftingOpen.load(std::memory_order_relaxed) ||
            m_isLooksMenuOpen.load(std::memory_order_relaxed) ||
            m_otherBlockingMenus.load(std::memory_order_relaxed) > 0;

        m_isGameStopped.store(stopped, std::memory_order_relaxed);
    }

    RE::BSEventNotifyControl MenuChecker::MenuEventSink::ProcessEvent(
        const RE::MenuOpenCloseEvent& a_event,
        RE::BSTEventSource<RE::MenuOpenCloseEvent>* /*a_source*/)
    {
        const char* menuName = a_event.menuName.c_str();
        bool opening = a_event.opening;

        // Update the appropriate atomic flag
        if (strcmp(menuName, "LoadingMenu") == 0) {
            m_owner.m_isLoading.store(opening, std::memory_order_relaxed);
        }
        else if (strcmp(menuName, "PauseMenu") == 0) {
            m_owner.m_isPaused.store(opening, std::memory_order_relaxed);
        }
        else if (strcmp(menuName, "PipboyMenu") == 0) {
            m_owner.m_isPipboyOpen.store(opening, std::memory_order_relaxed);
        }
        else if (strcmp(menuName, "MainMenu") == 0) {
            m_owner.m_isMainMenu.store(opening, std::memory_order_relaxed);
        }
        else if (strcmp(menuName, "InventoryMenu") == 0) {
            m_owner.m_isInventoryOpen.store(opening, std::memory_order_relaxed);
        }
        else if (strcmp(menuName, "FavoritesMenu") == 0) {
            m_owner.m_isFavoritesOpen.store(opening, std::memory_order_relaxed);
        }
        else if (strcmp(menuName, "ContainerMenu") == 0) {
            m_owner.m_isContainerOpen.store(opening, std::memory_order_relaxed);
        }
        else if (strcmp(menuName, "DialogueMenu") == 0) {
            m_owner.m_isDialogueOpen.store(opening, std::memory_order_relaxed);
        }
        else if (strcmp(menuName, "Console") == 0) {
            m_owner.m_isConsoleOpen.store(opening, std::memory_order_relaxed);
        }
        else if (strcmp(menuName, "MessageBoxMenu") == 0) {
            m_owner.m_isMessageBoxOpen.store(opening, std::memory_order_relaxed);
        }
        else if (strcmp(menuName, "TerminalMenu") == 0) {
            m_owner.m_isTerminalOpen.store(opening, std::memory_order_relaxed);
        }
        else if (strcmp(menuName, "WorkshopMenu") == 0) {
            m_owner.m_isWorkshopOpen.store(opening, std::memory_order_relaxed);
        }
        else if (strcmp(menuName, "BarterMenu") == 0) {
            m_owner.m_isBarterOpen.store(opening, std::memory_order_relaxed);
        }
        else if (strcmp(menuName, "CraftingMenu") == 0) {
            m_owner.m_isCraftingOpen.store(opening, std::memory_order_relaxed);
        }
        else if (strcmp(menuName, "LooksMenu") == 0) {
            m_owner.m_isLooksMenuOpen.store(opening, std::memory_order_relaxed);
        }
        else if (strcmp(menuName, "VATSMenu") == 0) {
            m_owner.m_isVATSOpen.store(opening, std::memory_order_relaxed);
        }
        else if (strcmp(menuName, "ScopeMenu") == 0) {
            m_owner.m_isScopeOpen.store(opening, std::memory_order_relaxed);
        }
        else {
            // A set by name, so a close the sink never saw an open for cannot drift a count
            std::scoped_lock lock(m_owner.m_otherMenusLock);
            if (opening && TakesInput(a_event.menuName)) {
                m_owner.m_otherOpenMenus.insert(std::string(menuName));
            } else if (!opening) {
                m_owner.m_otherOpenMenus.erase(std::string(menuName));
            }
            m_owner.m_otherBlockingMenus.store(static_cast<int>(m_owner.m_otherOpenMenus.size()), std::memory_order_relaxed);
        }

        // Update combined flag
        m_owner.UpdateGameStopped();

        if (InputTrace::Active()) {
            spdlog::info("[Trace] Menu {} {}{}", menuName, opening ? "opened" : "closed",
                m_owner.IsGameStopped() ? ", remapping paused" : "");
        } else {
            spdlog::debug("[MenuChecker] Menu {} {}", menuName, opening ? "opened" : "closed");
        }

        return RE::BSEventNotifyControl::kContinue;
    }

} // namespace F4VRControls
