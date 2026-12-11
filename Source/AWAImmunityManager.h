#pragma once

#include <cstdint>
#include <string>

#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

// Reduces or blocks ActorValue deltas (damage, heals, drains...) per actor, driven by [Immunity:Name] rules from the
// _AWA.ini files. A rule is applied to an actor by name (Papyrus SetImmune, Function:ApplyImmunity). The AVManager's
// ModActorValue hook asks GetPassFraction() for every delta.
// ... A rule is applied to an actor by name (Papyrus SetImmune, Function:ApplyImmunity), or to every actor when it
// has Auto=true. A negative PercentBlocked amplifies the delta instead (a vulnerability).
namespace ImmunityManager {

    // What produced a delta. Physical = no active effect and no script behind it (weapon hits, but also costs and
    // regen: pair it with BlockAll=false). Unknown = applied by our own scripts/functions; never matches DamageType=.
    // Fall = health lost by landing from a fall (see AVManager::IsFallDamage); pair it with BlockAll=true, since a fall has no attacker.
    enum class DamageType : std::uint8_t { Unknown, Physical, Fire, Frost, Shock, Poison, Magic, Fall };

    // Kind of damage an effect deals, from its resist variable (Fire/Frost/Shock/Poison, any other = Magic).
    DamageType DamageTypeOf(const RE::EffectSetting* effect);

    // Used internally for AV=All.
    constexpr RE::ActorValue kAllActorValues = static_cast<RE::ActorValue>(-2);

    // Rebuilds the resolved rules from ConfigManager. Call at kDataLoaded and from ReloadConfig(), after
    // ConfigManager::Load(). Active (applied) immunities are kept across calls.
    void Resolve();

    // Adds one reference of immunity 'name' (and of everything it Includes=) to 'actor'. Remove() drops one reference
    // of each.
    void Apply(RE::Actor* actor, const std::string& name);
    void Remove(RE::Actor* actor, const std::string& name);
    void RemoveAll(RE::Actor* actor);

    // Fraction of a delta that still goes through: 1 = untouched, 0 = fully blocked. 'source' is who the engine credits
    // the delta to (may be null). 'effect' (optional) is the magic effect that produced the delta: when a Trigger's
    // IgnoreResistance= says it ignores resistance for 'source', every rule that acts as a resistance (BlockAll=false,
    // whatever its DamageType=) is skipped; BlockAll=true rules (real immunities) still apply.
    float GetPassFraction(RE::Actor* target, RE::Actor* source, RE::ActorValue av, bool deltaIsNegative,
                          DamageType type, const RE::EffectSetting* effect = nullptr);

    // True only when a delta from another actor of this type is blocked entirely. 'source' and 'effect' (optional)
    // are who inflicted it and the magic effect, exactly as in GetPassFraction(): when IgnoreResistance= lifts the
    // effect for that source, the resistance-like rules don't count, so a resistance of 100 no longer reads as
    // "blocked entirely" (ex: for the hit shader).
    bool IsImmune(RE::Actor* target, RE::ActorValue av, bool deltaIsNegative, DamageType type,
                  RE::Actor* source = nullptr, const RE::EffectSetting* effect = nullptr);

    void Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version);
    void Load(SKSE::SerializationInterface* serialization, std::uint32_t version);
    void ClearRuntimeState();

}