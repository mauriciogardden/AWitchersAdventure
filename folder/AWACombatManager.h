#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

namespace CombatManager {
    enum class AttackOrigin { Weapon, WeaponEnchantment, Spell, ConcentrationSpell };

    struct CombatHitEvent {
        RE::Actor* attacker = nullptr;
        RE::Actor* victim = nullptr;

        RE::TESForm* source = nullptr;

        RE::TESObjectWEAP* weapon = nullptr;
        RE::SpellItem* spell = nullptr;
        RE::Projectile* projectile = nullptr;
        RE::BGSProjectile* projectileBase = nullptr;

        bool projectileHit = false;
        bool arrowProjectile = false;
        bool missileProjectile = false;
        bool beamProjectile = false;
        bool flameProjectile = false;
        bool coneProjectile = false;

        RE::MagicSystem::Delivery delivery = RE::MagicSystem::Delivery::kSelf;

        RE::MagicSystem::CastingType castingType = RE::MagicSystem::CastingType::kFireAndForget;

        bool hostileSpell = false;

        // Damage element, derived from each effect's resistVariable (same technique as
        // MagicManager::MagicEffectApplyEvent::resistance). Covers both Spell and Enchantment
        // (enchanted weapon), since both go through FillMagicEffectTags().
        bool fireDamage = false;
        bool frostDamage = false;
        bool shockDamage = false;
        bool poisonDamage = false;

        bool touchSpell = false;
        bool aimedSpell = false;
        bool targetSpell = false;

        bool concentrationSpell = false;

        bool weaponHit = false;
        bool meleeWeapon = false;
        bool rangedWeapon = false;

        bool damageOverTime = false;
        bool healthDamage = false;  // a hostile effect touches Health (instant, DoT or absorb)
        bool debuff = false;
        bool crowdControl = false;
        bool buff = false;

        // True for a physical attack with no TESObjectWEAP behind it (claw, bite, kick...).
        // weaponHit/meleeWeapon stay true; only 'weapon' is null.
        bool unarmedHit = false;

        AttackOrigin origin = AttackOrigin::Weapon;

        bool powerAttack = false;
        bool sneakAttack = false;
        bool bash = false;
        bool blocked = false;

        bool isPlayerAttacker = false;
        bool isPlayerVictim = false;

        // True if the victim was already dead at the moment of the hit (ex: delayed projectile or
        // ragdoll hits landing on a corpse).
        bool victimDead = false;
    };

    // Transition between the actor's previously known state and the newState reported by
    // TESCombatEvent (the native event only sends the new state; CombatStateEventSink keeps the
    // last known state per actor).
    enum class CombatStateTransition {
        EnteredCombat,     // None/Searching -> Combat
        ExitedCombat,      // Combat -> None/Searching
        EnteredSearching,  // None/Combat -> Searching
        ExitedSearching,   // Searching -> None/Combat
        Unchanged          // newState == previousState (redundant event)
    };

    struct DeathEvent {
        RE::Actor* victim = nullptr;
        RE::Actor* killer = nullptr;  // may be null (fall, environment, etc.)

        // killer is the player or a player teammate (IsPlayerTeammate()).
        bool killedByPlayerSide = false;
    };

    using DeathListener = std::function<void(const DeathEvent&)>;
    void RegisterDeathListener(DeathListener listener);

    // Fired when an actor STARTS dying (TESDeathEvent with dead == false: its health just reached 0, like Papyrus'
    // OnDying), well before the death animation ends. Same event struct as RegisterDeathListener, which still fires
    // only once the actor is actually dead (OnDeath). Use this when the reaction should be instant.
    void RegisterDyingListener(DeathListener listener);

    struct CombatStateEvent {
        RE::Actor* actor = nullptr;   // who changed state
        RE::Actor* target = nullptr;  // associated combat target (may be null, ex: on exiting combat)

        RE::ACTOR_COMBAT_STATE previousState = RE::ACTOR_COMBAT_STATE::kNone;
        RE::ACTOR_COMBAT_STATE newState = RE::ACTOR_COMBAT_STATE::kNone;

        CombatStateTransition transition = CombatStateTransition::Unchanged;

        bool enteredCombat = false;
        bool exitedCombat = false;
        bool enteredSearching = false;
        bool exitedSearching = false;

        bool isPlayerActor = false;
        bool isPlayerTarget = false;

        // False on the first event seen for this actor in the session (ex: right after a load),
        // when no real transition was observed -- lets consumers skip "entered combat" logic.
        bool hadPreviousState = false;
    };

    using CombatListener = std::function<void(const CombatHitEvent&)>;
    using CombatStateListener = std::function<void(const CombatStateEvent&)>;

    void Install();

    void RegisterListener(CombatListener listener);
    void RegisterCombatStateListener(CombatStateListener listener);

    // Called for every PHYSICAL WEAPON hit that damages health (hook on Actor::HandleHealthDamage,
    // Character + Player, matched with the hit's TESHitEvent so poison, enchantments, spells and DoT
    // ticks never reach it). 'damage' is the POSITIVE health the hit took, already applied by the
    // engine; the returned value is what the hit SHOULD have dealt. The difference is applied
    // afterwards as extra damage (if larger) or a heal-back (if smaller, only while the victim is
    // alive). Modifiers run in registration order, each receiving the previous result. Meant for an
    // attacker multiplier (ex: ValueManager's AttackDamageMultiplier=). Never called without an
    // attacker (falling, environment, etc.).
    using DamageModifier = std::function<float(RE::Actor* attacker, RE::Actor* victim, float damage)>;

    void RegisterDamageModifier(DamageModifier modifier);

    // Clears runtime-only state (the per-actor combat state tracking). Call on serialization
    // Revert/Load so state doesn't leak between game sessions.
    void ClearRuntimeState();

    // CombatHitEvent flags packed for Papyrus (bitmask, see BuildHitFlags() in the .cpp).
    // Values are locked: never reorder once a .psc uses them.
    enum HitFlag : std::uint32_t {
        kFireDamage = 1u << 0,
        kFrostDamage = 1u << 1,
        kShockDamage = 1u << 2,
        kPoisonDamage = 1u << 3,
        kDamageOverTime = 1u << 4,
        kDebuff = 1u << 5,
        kCrowdControl = 1u << 6,
        kBuff = 1u << 7,
        kMeleeWeapon = 1u << 8,
        kRangedWeapon = 1u << 9,
        kConcentration = 1u << 10,
        kPowerAttack = 1u << 11,
        kSneakAttack = 1u << 12,
        kBash = 1u << 13,
        kBlocked = 1u << 14,
        kTouchSpell = 1u << 15,
        kAimedSpell = 1u << 16,
        kTargetSpell = 1u << 17,
        kHostile = 1u << 18,
        kSpell = 1u << 19,
        kDamage = 1u << 20,
    };

    // Papyrus registration (RegisterForCombatHit and variants). Same pattern as DialogueManager:
    // only the FormID of 'self' is stored; the handle is recomputed on every dispatch.
    bool RegisterGeneral(RE::TESForm* self);
    bool UnregisterGeneral(RE::TESForm* self);

    bool RegisterForAttacker(RE::TESForm* self, RE::Actor* whichActor);
    bool UnregisterForAttacker(RE::TESForm* self, RE::Actor* whichActor);

    bool RegisterForVictim(RE::TESForm* self, RE::Actor* whichActor);
    bool UnregisterForVictim(RE::TESForm* self, RE::Actor* whichActor);

    void Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version);
    void Load(SKSE::SerializationInterface* serialization, std::uint32_t version);
}
