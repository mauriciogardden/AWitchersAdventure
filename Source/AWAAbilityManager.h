#pragma once

#include <string>

#include "AWAConfigManager.h"
#include "RE/Skyrim.h"

namespace AbilityManager {

    void Activate(const AbilityInputConfig& ability);

    void EnsureAvailable(const AbilityInputConfig& ability, bool requiresOwnership);

    void Equip(const AbilityInputConfig& ability, EquipSlot hand, bool requiresOwnership);

    void Consume(const AbilityInputConfig& ability, bool requiresOwnership);

    // Silent variant of Consume() for TriggerManager's Potion entries: player only, no
    // PotionNotOwned notification, never grants the potion. Returns false (and does nothing)
    // if actor isn't the player, 'ability' isn't a Potion, or the player has none in inventory.
    bool TryConsumeSilently(const AbilityInputConfig& ability, RE::Actor* actor);

    // Picks the rank to use from the ability's rank chain:
    // - no chain: the ability itself
    // - requiresOwnership=false: the strongest in the chain
    // - requiresOwnership=true: the strongest the player already knows/owns, else the base ability
    const AbilityInputConfig& ResolveRank(const AbilityInputConfig& ability, bool requiresOwnership);

    // True if the player already knows the spell or owns the item/weapon.
    bool PlayerKnowsAbility(const AbilityInputConfig& ability);

    // Resolves every ability's form, detects AbilityInputConfig::type, and builds rank chains
    // and anonymous abilities for direct references. Call at kDataLoaded, after
    // ConfigManager::Load() and before anything that depends on the type
    // (TriggerManager::InstallTriggers, IconManager::Initialize, ...).
    void InstallAbilities();

    // Registers the MagicManager/AlchemyManager/CombatManager listeners that TrackUse= needs.
    // Runs once (guarded internally). Call at kDataLoaded, after those three managers' Install().
    void Install();

    // Increments the TrackUse= Global of the ability that resolved to formID. No-op if untracked.
    // Public because a poison's "apply" happens inside AlchemyManager, not in these listeners.
    void IncrementTrackUse(RE::FormID formID);

}
