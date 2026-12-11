#pragma once

#include <cstdint>

#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

// Keeps data DERIVED from each actor's combat state (not the raw state, which stays CombatManager's
// job and is recomputed by Skyrim itself when a save loads). What lives here is history that makes
// sense to survive between sessions: how many times an actor entered combat, how long it spent
// fighting in total, etc.
namespace StatusManager {
    struct CombatStats {
        // Times this actor entered combat (CombatManager's EnteredCombat transition) since it has
        // a record.
        std::uint32_t timesEnteredCombat = 0;

        // Total accumulated combat time, in seconds. Counts only "closed" time (an entry followed
        // by an exit); an ongoing combat isn't included yet (see lastEnteredCombatTimestamp).
        std::uint64_t totalCombatSeconds = 0;

        // Timestamp (seconds since epoch, system_clock) of the last time this actor entered combat.
        // 0 = not in combat right now (or never entered). Used to compute totalCombatSeconds on exit.
        std::uint64_t lastEnteredCombatTimestamp = 0;

        // Timestamp of the last time it LEFT combat. 0 = never left (still in combat, or never entered).
        std::uint64_t lastExitedCombatTimestamp = 0;
    };

    // Registers the listener on CombatManager and starts accumulating stats. Call after
    // CombatManager::Install().
    void Install();

    // Known stats for the actor, or nullptr if it has no record (never entered combat since the
    // last ClearRuntimeState/load).
    const CombatStats* GetCombatStats(RE::FormID formID);

    // Clears runtime state. Called by the serialization Load() before reading the save (the real
    // data comes from the saved record right after) and by Revert() (new game / back to menu).
    void ClearRuntimeState();

    void Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version);
    void Load(SKSE::SerializationInterface* serialization, std::uint32_t version);
}
