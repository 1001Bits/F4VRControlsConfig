#pragma once

#include <cmath>
#include <cstdint>

/**
 * ViewCaster - VR wand casters, plus small game helpers.
 *
 * The game's activate code picks its target from these casters by wand:
 *   0x5AC72B0 = primary wand (weapon hand, right unless left-handed)
 *   0x5AC7F10 = secondary wand (Pip-Boy hand)
 *
 * NOTE: These offsets are POINTER HOLDERS that must be dereferenced!
 */

namespace F4VRControls
{
    // ========================================================================
    // ViewCaster Offsets
    // ========================================================================

    inline void* g_ViewCasterPrimary = nullptr;     // primary wand
    inline void* g_ViewCasterSecondary = nullptr;   // secondary wand
    inline bool  g_ViewCasterInitialized = false;

    static constexpr std::uintptr_t kViewCasterPrimaryOffset = 0x5AC72B0;
    static constexpr std::uintptr_t kViewCasterSecondaryOffset = 0x5AC7F10;

    // ========================================================================
    // ViewCaster Initialization
    // ========================================================================

    /**
     * Initialize VR Wand ViewCasters.
     * Must be called after game data is ready (kGameDataReady).
     * These offsets are POINTER HOLDERS that need dereferencing.
     */
    inline bool InitializeViewCasters()
    {
        if (g_ViewCasterInitialized) {
            return (g_ViewCasterPrimary != nullptr || g_ViewCasterSecondary != nullptr);
        }

        auto moduleBase = REL::Module::get().base();

        __try {
            void** secondaryHolder = reinterpret_cast<void**>(moduleBase + kViewCasterSecondaryOffset);
            g_ViewCasterSecondary = *secondaryHolder;

            void** primaryHolder = reinterpret_cast<void**>(moduleBase + kViewCasterPrimaryOffset);
            g_ViewCasterPrimary = *primaryHolder;

            g_ViewCasterInitialized = true;

            spdlog::info("[ViewCaster] Initialized: primary wand={:X}, secondary wand={:X}",
                reinterpret_cast<std::uintptr_t>(g_ViewCasterPrimary),
                reinterpret_cast<std::uintptr_t>(g_ViewCasterSecondary));

            return true;
        }
        __except(EXCEPTION_EXECUTE_HANDLER) {
            spdlog::error("[ViewCaster] Exception during initialization");
            g_ViewCasterInitialized = true;  // Don't retry
            return false;
        }
    }
    // ========================================================================
    // Water Detection
    // ========================================================================

    /**
     * Check if the player is near water (standing in or close to water surface).
     * Reads the water state the game keeps on the player's loaded reference data
     * instead of calling the native water functions.
     *
     * @param maxDistance Maximum vertical distance from water surface (in game units)
     * @return True if player is near water
     */
    inline bool IsPlayerNearWater(float maxDistance = 50.0f)
    {
        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player) return false;

        const auto* loaded = player->loadedData;
        if (!loaded) return false;

        // Quick check: is the player standing in water?
        // The game counts this up while the reference is under the surface.
        if (loaded->underwaterCount > 0) {
            return true;
        }
        // Near water if within maxDistance above the surface, or wading in it. Deeper than a
        // player is tall means this is a water plane high overhead, not usable water.
        constexpr float kMaxWadingDepth = 150.0f;
        const float waterHeight = loaded->relevantWaterHeight;
        const float playerZ = player->GetPositionZ();
        return loaded->currentWaterType &&
            std::isfinite(waterHeight) &&
            std::isfinite(playerZ) &&
            playerZ >= waterHeight - kMaxWadingDepth &&
            playerZ <= waterHeight + maxDistance;
    }

    // VR's Actor::GetWantSprinting
    inline bool PlayerWantsToSprint()
    {
        using GetWantSprinting_t = bool (*)(const RE::Actor*);
        static REL::Relocation<std::uintptr_t> getWantSprinting{ REL::Offset(0xE091C0) };

        const auto* player = RE::PlayerCharacter::GetSingleton();
        return player && reinterpret_cast<GetWantSprinting_t>(getWantSprinting.address())(player);
    }

    // ========================================================================
    // Weapon Draw / Sheathe Toggle
    // ========================================================================

    /**
     * Toggle weapon draw/sheathe state for the player.
     * Uses Actor::DrawWeaponMagicHands virtual function.
     */
    inline void ToggleWeaponDraw()
    {
        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player) return;

        bool isDrawn = player->GetWeaponMagicDrawn();
        player->DrawWeaponMagicHands(!isDrawn);

        spdlog::info("[GameAction] Toggled weapon draw: {} -> {}", 
            isDrawn ? "drawn" : "sheathed",
            isDrawn ? "sheathing" : "drawing");
    }

    // ========================================================================
    // Equip Unarmed (Unequip Current Weapon)
    // ========================================================================

    /**
     * UnEquipItem - Direct game function to unequip an item from an actor.
     * VR offset: 0xe707b0 (from Heisenberg/Interactive Activators)
     * Signature: bool(RE::Actor*, RE::TESForm*)
     */
    using _UnEquipItem = bool(*)(RE::Actor*, RE::TESForm*);

    /**
     * Unequip the player's current weapon(s), switching to unarmed (fists).
     * Iterates equipped items and unequips any weapons found.
     * Uses the game's native UnEquipItem function at offset 0xe707b0.
     */
    inline void UnequipCurrentWeapon()
    {
        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player) return;

        // Check if weapon is drawn - if not, nothing to unequip
        if (!player->GetWeaponMagicDrawn()) {
            spdlog::info("[GameAction] No weapon drawn - already effectively unarmed");
            return;
        }

        // Get the last bound weapon from the process manager
        // AIProcess stores lastBoundWeapon at a known offset
        if (player->currentProcess) {
            // Use direct function call to unequip
            static REL::Relocation<_UnEquipItem> UnEquipItem{ REL::Offset(0xe707b0) };
            
            // Try to find the equipped weapon through lastOneHandItems on PlayerCharacter
            bool unequipped = false;
            for (auto& item : player->lastOneHandItems) {
                if (item.item.object && item.item.object->GetFormType() == RE::ENUM_FORM_ID::kWEAP) {
                    UnEquipItem(player, item.item.object);
                    spdlog::info("[GameAction] Unequipped weapon FormID {:08X}",
                        item.item.object->GetFormID());
                    unequipped = true;
                    break;
                }
            }
            
            if (!unequipped) {
                // Fallback: just sheathe the weapon
                player->DrawWeaponMagicHands(false);
                spdlog::info("[GameAction] Could not find weapon to unequip, sheathing instead");
            }
        } else {
            // No process - just sheathe
            player->DrawWeaponMagicHands(false);
            spdlog::info("[GameAction] No process available, sheathing weapon");
        }
    }

    // ========================================================================
    // Power Armor Detection & Exit
    // ========================================================================

    /**
     * Check if the player is currently in Power Armor.
     * Uses CommonLibF4VR's PowerArmor::PlayerInPowerArmor().
     */
    inline bool IsPlayerInPowerArmor()
    {
        return RE::PowerArmor::PlayerInPowerArmor();
    }

    /**
     * Exit Power Armor.
     * Calls PlayerCharacter::RemoveLastUsedPowerArmor() to properly exit PA.
     */
    inline void ExitPowerArmor()
    {
        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player) return;

        if (!RE::PowerArmor::PlayerInPowerArmor()) {
            spdlog::info("[GameAction] Not in Power Armor - cannot exit");
            return;
        }

        player->RemoveLastUsedPowerArmor();
        spdlog::info("[GameAction] Exiting Power Armor");
    }

} // namespace F4VRControls
