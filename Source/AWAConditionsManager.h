#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "AWAImmunityManager.h"
#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

namespace ConditionsManager {

    // Fired whenever an actor's stack count for a Condition changes.
    // oldStacks == 0: just applied. newStacks == 0: just ended (expired, removed, reset by a
    // StackEffect, or the actor died).
    struct ConditionChangeEvent {
        std::string conditionName;
        RE::Actor* actor = nullptr;
        std::uint32_t oldStacks = 0;
        std::uint32_t newStacks = 0;
    };

    using ConditionListener = std::function<void(const ConditionChangeEvent&)>;

    // Safe to call any time after LoadConditions().
    void RegisterListener(ConditionListener listener);

    // Resolves [Condition:...] sections (Effect=/StackEffect= references and NumericValue Globals).
    // Call at kDataLoaded, after ConfigManager::Load() and AbilityManager::InstallAbilities().
    void LoadConditions();

    // Registers the 1-second tick task and the actor-unload sink. Runs once (guarded internally).
    // Call at kDataLoaded, after LoadConditions() and SchedulerManager::Initialize().
    void Install();

    // Applies 'stacks' stack(s) of the named Condition. 1 stack = Duration= seconds: applying adds
    // stacks x Duration seconds to the remaining time (capped at MaxStacks x Duration), and the
    // stack count is always ceil(remaining / Duration). Effect= entries are added when the
    // Condition becomes active; StackEffect= entries follow the stack count.
    // Opposes=: before the Condition lands it is compared with every Condition that opposes it and is active on the
    // actor, by stacks (the incoming Condition's stacks AFTER this Apply vs the other's current stacks; OpposeMode=
    // Duel or Subtract, see ConditionConfig::opposes). A Condition that loses or ties a duel never lands, so none
    // of its effects are added.
    // Returns false if actor is null/dead, the Condition doesn't exist, its Duration is <= 0, or it lost an
    // Opposes= duel and didn't land.
    //
    // 'applier' (optional) is who put the Condition on 'actor' (a Trigger's ApplyFrom actor, the caster that spread
    // it...). It is remembered while the Condition lasts (a later Apply with another applier replaces it; one with
    // none keeps it) and is what GetEffectApplier() reports. Not saved: after a load it is unknown until re-applied.
    bool Apply(RE::Actor* actor, const std::string& conditionName, std::uint32_t stacks = 1,
               RE::Actor* applier = nullptr);

    // Ends the Condition immediately, removing every effect it added. No-op if not active.
    bool Remove(RE::Actor* actor, const std::string& conditionName);

    // Mirror of Apply(): takes stacks x Duration seconds off the clock and re-derives the stack
    // count; ends the Condition if the clock empties. Returns false if the Condition isn't active.
    bool RemoveStacks(RE::Actor* actor, const std::string& conditionName, std::uint32_t stacks);

    std::uint32_t GetStacks(RE::Actor* actor, const std::string& conditionName);

    bool HasCondition(RE::Actor* actor, const std::string& conditionName);

    // True while 'actor' has at least one active Condition with PreventsDetection=true: a BLIND actor detects
    // nobody (its detection level of every other actor is forced to "not detected" by a hook on the engine's
    // detection calculation) and can't enter combat or searching (see Install()). Cheap and lock-light: it is
    // called from that hook, which runs very often.
    bool IsBlind(RE::Actor* actor);

    // Seconds left on the Condition's clock, or 0 if not active.
    float GetRemaining(RE::Actor* actor, const std::string& conditionName);

    // The actor that applied the active Condition on 'target' whose Effect=/StackEffect= Spell carries 'baseEffect',
    // or null (no such Condition, applier unknown/unloaded, or applier == 'target'). A Condition's Spell is a
    // constant-effect ability the target "casts" on itself, so the engine credits its damage to the target and
    // neither the engine resistance nor ImmunityManager's from-another-actor rules see it as foreign: the AVManager
    // asks this to credit the damage to whoever really inflicted it. Cheap when 'target' has no Condition. Game
    // thread.
    RE::Actor* GetEffectApplier(RE::Actor* target, const RE::EffectSetting* baseEffect);

    // The multiplier the active Conditions of 'target' put on the damage it takes to 'av' from a source of 'type'
    // (Conditions' StackDamageTaken=): 1 = untouched, 1.5 = takes 50% more. For each Condition the tier of the
    // current stack count is used; Conditions multiply with each other. Called by the AVManager for every delta
    // that damages an actor and comes from another actor, so it returns at once when 'target' has no Condition.
    float GetDamageTakenFactor(RE::Actor* target, RE::ActorValue av, ImmunityManager::DamageType type);

    // Persists every actor with an active Condition. NPCs are cleared the moment they unload,
    // so only still-loaded actors are saved.
    void Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version);

    void Load(SKSE::SerializationInterface* serialization, std::uint32_t version);

    void ClearRuntimeState();

}