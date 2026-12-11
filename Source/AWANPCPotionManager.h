#pragma once

#include <cstdint>

#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

// Makes NPCs drink potions during combat (vanilla NPCs never do).
//
// Config lives in two places:
//   - *_SetAWA.ini -> [NPCPotions]: main switches and limits (read from every file in alphabetical
//     order; the last definition of a key wins).
//   - *_AWA.ini    -> [NPCPotionSet:Name]: one rule (which NPCs, which potions, at what Actor Value
//     level, how many/how likely they carry them). ConfigManager skips these sections; this
//     manager reads them itself.
//
// How it works: CombatManager's combat-state listener tracks the NPCs currently in combat (and rolls
// their Sets' potions the first time they ever enter combat); a SchedulerManager tick walks ONLY
// that set and, for each matching Set with an ActorValue threshold, makes the NPC drink the best
// matching potion it already has via Actor::DrinkPotion() -- the same call the player uses, so the
// AlchemyManager hook (and every Value Rule=DrinkPotion) sees it too. Food and poisons are never used.
namespace NPCPotionManager {

    // Parses [NPCPotions] / [NPCPotionSet:] and resolves every form they reference. Safe to call
    // again on a config reload. Call at kDataLoaded (needs TESDataHandler/EditorIDs).
    void LoadConfig();

    // Registers the CombatManager state listener and the Scheduler tick, once (guarded
    // internally). Call at kDataLoaded after CombatManager::Install()/SchedulerManager::Initialize().
    // Registered even while the system is disabled, so a config reload that enables it later just
    // works: the listener and tick bail out early while disabled.
    void Install();

    // Persists which NPCs already had their Sets rolled (so re-entering combat can't be farmed for
    // free potions).
    void Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version);
    void Load(SKSE::SerializationInterface* serialization, std::uint32_t version);

    void ClearRuntimeState();
}
