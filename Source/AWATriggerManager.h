#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "SKSE/SKSE.h"

struct TriggerActorConditions;

namespace RE {
    class Actor;
}

namespace TriggerManager {

    // The Trigger condition engine (HasForm/HasNotForm/HasLevel/HasAWASkillLevel/..., incl.
    // Keyword/Race/MagicEffect/Armor/Mesh/ Global terms), exposed so other managers can reuse the exact same grammar
    // (ex: ObjectManager's [Model:] options). Opaque and cheap to copy. A null filter matches everything.
    using ActorFilter = std::shared_ptr<const void>;

    // Resolves 'config' (names -> forms). Returns null on failure (already logged under 'ownerName'). Runs at
    // kDataLoaded / ReloadConfig, like ResolveTriggers().
    ActorFilter BuildActorFilter(TriggerActorConditions& config, const std::string& ownerName,
                                 const char* roleLabel = "Model");

    // Evaluates the filter against 'actor' right now.
    bool ActorMatchesFilter(RE::Actor* actor, const ActorFilter& filter);

    // Resolves and registers the [Trigger:...] sections as listeners on CombatManager/
    // MagicManager. Call at kDataLoaded, after ConfigManager::Load(), AbilityManager::
    // InstallAbilities() (needs AbilityInputConfig::type already detected) and CombatManager::
    // Install()/MagicManager::Install(). Runs only once, ever: calls ResolveTriggers() then
    // InstallTriggerListeners(), in that order.
    void InstallTriggers();

    // The rebuildable half of InstallTriggers(): clears and repopulates the resolved trigger data
    // from ConfigManager::GetMutableTriggers(). Safe to call again any time after the first
    // InstallTriggers() (ex: a .ini hot-reload); touches no engine-level registration.
    void ResolveTriggers();

    // The one-time half of InstallTriggers(): registers every possible listener type on
    // CombatManager/MagicManager/AlchemyManager, unconditionally. Must never run more than once per
    // process (those managers have no "unregister", so a second call would double-fire every
    // trigger). InstallTriggers() already guards this; it's exposed separately only so a reload
    // path can call ResolveTriggers() alone.
    void InstallTriggerListeners();

    // Stops the Function:ModActorValueOverTime streams still running and forgets the runtime state (Counter=
    // tallies, Function:SetCounterLimit limits, pending CooldownAfterEffect firings, followed effects). Call on
    // serialization Revert/Load.
    void ClearRuntimeState();

    // Persists the Counter= tallies and the Function:SetCounterLimit limits (the cooldown clocks and the pending
    // CooldownAfterEffect firings are not saved: they are tied to real time). Writes nothing if there is nothing to
    // save.
    void Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version);

    void Load(SKSE::SerializationInterface* serialization, std::uint32_t version);

    // Function:ApplyEssential / RemoveEssential state (which ActorBases are held essential and what they were before).
    // Saved in its own record; ClearRuntimeState() puts every base back as it was.
    void SaveEssential(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version);

    void LoadEssential(SKSE::SerializationInterface* serialization, std::uint32_t version);

    // Ramping Chance= state (ChanceIncrease=): the accumulated bonus of each actor (per ChanceScope=). Saved in its
    // own record; ClearRuntimeState() zeroes it. Writes nothing if there is nothing to save.
    void SaveChance(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version);

    void LoadChance(SKSE::SerializationInterface* serialization, std::uint32_t version);

    // MagicEffectEnd / CounterResetOnEffect only follow effects that STARTED while the plugin was watching, and the
    // engine reports no start for an effect restored from a save. Call right after a game load (kPostLoadGame): it
    // re-registers the watched effects already active on the player and on the loaded actors (actors that load later
    // are picked up by an internal listener), so their end is reported.
    void RebuildTrackedEffects();

}