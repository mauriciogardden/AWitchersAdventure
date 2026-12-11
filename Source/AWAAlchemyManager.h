#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include "AWAConfigManager.h"
#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

namespace AlchemyManager {

    // Fired when the DrinkPotion hook confirms an actor drank a potion.
    // magnitude/duration are the AVERAGE over the effects whose value is > 0 (0 if none).
    struct DrinkPotionEvent {
        RE::Actor* actor = nullptr;
        RE::AlchemyItem* potion = nullptr;
        float magnitude = 0.0f;
        float duration = 0.0f;
        std::int32_t goldValue = 0;
    };

    using DrinkPotionListener = std::function<void(const DrinkPotionEvent&)>;

    // Fired once per poison application reaching an actor (weapon hit, trap, etc.),
    // even if the poison has several effects. magnitude/duration are computed like DrinkPotionEvent's (average over
    // effects > 0).
    struct PoisonedEvent {
        RE::Actor* victim = nullptr;
        RE::Actor* attacker = nullptr;
        RE::AlchemyItem* poison = nullptr;
        float magnitude = 0.0f;
        float duration = 0.0f;
        std::int32_t goldValue = 0;
    };

    using PoisonedListener = std::function<void(const PoisonedEvent&)>;

    // One Health-damaging PoisonResist effect of a poison, with its BASE values (resistance not applied).
    struct PoisonEffectInfo {
        float magnitude = 0.0f;
        float duration = 0.0f;
    };

    // Fired once per (victim, source) when a poison is delivered to an actor (a poisoned weapon hit, a spell hit, or
    // its effect reaching the actor), whether the source is a Poison potion or a Spell and even if the actor's
    // resistance then cancels it. Only sources with at least one Health-damaging effect resisted by PoisonResist
    // qualify. healthDamage = sum over those effects of magnitude * max(duration, 1).
    struct PoisonDamageEvent {
        RE::Actor* victim = nullptr;
        RE::Actor* attacker = nullptr;
        RE::MagicItem* source = nullptr;
        float healthDamage = 0.0f;
        std::vector<PoisonEffectInfo> effects;
    };

    using PoisonDamageListener = std::function<void(const PoisonDamageEvent&)>;

    // Safe to call any time after Install().
    void RegisterListener(DrinkPotionListener listener);

    // Like RegisterListener, but these run BEFORE every normal listener (ValueManager's DrinkPotion Rules
    // included), so what they read (ex: a Value) still holds what it had before this potion's own Toxicity.
    void RegisterEarlyListener(DrinkPotionListener listener);

    void RegisterPoisonedListener(PoisonedListener listener);

    void RegisterPoisonDamageListener(PoisonDamageListener listener);

    // Installs the DrinkPotion vtable hook and the CombatManager hit listener behind
    // poison ApplyOn=Last tracking and Auto Apply. Needs SKSE::AllocTrampoline() first;
    // doesn't depend on game data being loaded.
    void Install();

    // Applies a Poison ability to the weapon(s) picked by ability.applyOn (PoisonObject, not a drink).
    // Shows PotionNotOwned if the player lacks it and requiresOwnership is set.
    void ApplyPoison(const AbilityInputConfig& ability, bool requiresOwnership);

    // Persistence for the remembered per-ability AskOnce Auto Apply decision.
    void Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version);
    void Load(SKSE::SerializationInterface* serialization, std::uint32_t version);
    void ClearRuntimeState();

}