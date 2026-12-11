#pragma once

#include <functional>

#include "AWAImmunityManager.h"
#include "RE/Skyrim.h"

// Hooks Actor::ModActorValue, the convergence point of practically every AV delta (damage, healing, drains, costs,
// regen), and hands each delta to ImmunityManager. Does NOT cover SetActorValue/SetBaseActorValue (direct writes).
namespace AVManager {

    void Install();

    // A Health-damaging delta from ANOTHER actor that an [Immunity:] blocked, fully or in part (ex: the Quen shield).
    // Fired by the ModActorValue hook after the (reduced) delta went to the engine, once per delta.
    struct BlockedDamageEvent {
        RE::Actor* attacker = nullptr;  // who the delta is credited to
        RE::Actor* victim = nullptr;
        float originalDamage = 0.0f;  // positive: the Health the delta would have taken
        float blockedDamage = 0.0f;   // positive: the part the immunity took off
        ImmunityManager::DamageType type = ImmunityManager::DamageType::Unknown;
        const RE::EffectSetting* effect = nullptr;  // the magic effect behind it (null for physical hits / scripts)
    };

    using BlockedDamageListener = std::function<void(const BlockedDamageEvent&)>;

    // Listeners must not rely on being re-notified for damage they cause themselves: while a listener runs, further
    // blocked deltas on this thread are not reported (so a reflect that hits an attacker who is immune too can't
    // ping-pong).
    void RegisterBlockedDamageListener(BlockedDamageListener listener);

    // Applies 'delta' (negative = damage) to 'av' through the same engine function normal damage
    // uses, crediting 'source' (kill credit, XP, bounty, TESDeathEvent killer) -- which
    // RestoreActorValue can't do. Respects immunities. Falls back to ModActorValue (no source)
    // if the hook isn't installed.
    void DamageActorValue(RE::Actor* target, RE::ActorValue av, float delta, RE::Actor* source);

}