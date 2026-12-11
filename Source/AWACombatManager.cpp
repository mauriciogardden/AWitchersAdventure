#include "AWACombatManager.h"
#include "AWAReloadGate.h"

#include <chrono>
#include <cmath>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include "AWAAVManager.h"
#include "AWACombatUtils.h"
#include "AWASchedulerManager.h"
#include "AWASerializationUtils.h"

namespace logger = SKSE::log;

static void WriteFilterMap(SKSE::SerializationInterface* serialization,
                           const std::unordered_map<RE::FormID, std::unordered_set<RE::FormID>>& map) {
    std::uint32_t filterCount = static_cast<std::uint32_t>(map.size());
    SerializationUtils::Write(serialization, filterCount);
    for (auto& [filterID, selfIDs] : map) {
        SerializationUtils::Write(serialization, filterID);

        std::uint32_t selfCount = static_cast<std::uint32_t>(selfIDs.size());
        SerializationUtils::Write(serialization, selfCount);
        for (auto selfID : selfIDs) {
            SerializationUtils::Write(serialization, selfID);
        }
    }
}

static void ReadFilterMapInto(SKSE::SerializationInterface* serialization,
                              std::unordered_map<RE::FormID, std::unordered_set<RE::FormID>>& map) {
    std::uint32_t filterCount = 0;

    if (!SerializationUtils::Read(serialization, filterCount)) {
        return;
    }

    for (std::uint32_t i = 0; i < filterCount; i++) {
        RE::FormID oldFilterID = 0;

        if (!SerializationUtils::Read(serialization, oldFilterID)) {
            return;
        }

        RE::FormID newFilterID = 0;
        bool filterOk = serialization->ResolveFormID(oldFilterID, newFilterID);

        std::uint32_t selfCount = 0;

        if (!SerializationUtils::Read(serialization, selfCount)) {
            return;
        }

        for (std::uint32_t j = 0; j < selfCount; j++) {
            RE::FormID oldSelfID = 0;

            if (!SerializationUtils::Read(serialization, oldSelfID)) {
                return;
            }

            RE::FormID newSelfID = 0;
            if (filterOk && serialization->ResolveFormID(oldSelfID, newSelfID)) {
                map[newFilterID].insert(newSelfID);
            }
        }
    }
}

namespace {

    // Listener lists are filled during startup and read-only afterwards, so they need no lock.
    std::vector<CombatManager::CombatListener> listeners;
    std::vector<CombatManager::CombatStateListener> combatStateListeners;
    std::vector<CombatManager::DeathListener> deathListeners;
    std::vector<CombatManager::DeathListener> dyingListeners;

    // Guards hitThrottle, concentrationThrottle, lastCombatState and weaponHitMarkers: the game's event
    // sinks, the HandleHealthDamage hooks, the Scheduler cleanup task and Serialization can touch them from
    // different threads. Never held while calling listeners, Papyrus or engine code.
    std::mutex stateMutex;

    // Last known ACTOR_COMBAT_STATE per actor, used by CombatStateEventSink to compute the transition
    // (TESCombatEvent only sends the new state). Cleared by ClearRuntimeState() (Serialization Load/Revert)
    // so it never carries state over from a previous session/save.
    std::unordered_map<RE::FormID, RE::ACTOR_COMBAT_STATE> lastCombatState;

    void DispatchCombatState(const CombatManager::CombatStateEvent& event) {
        ReloadGate::Dispatch gate;

        if (!gate) {
            return;
        }

        for (auto& listener : combatStateListeners) {
            listener(event);
        }
    }

    struct HitKey {
        RE::FormID attacker;
        RE::FormID victim;
        RE::FormID source;
        uint32_t flags;

        bool operator==(const HitKey& rhs) const {
            return attacker == rhs.attacker && victim == rhs.victim && source == rhs.source && flags == rhs.flags;
        }
    };

    struct HitKeyHash {
        std::size_t operator()(const HitKey& key) const {
            return std::hash<RE::FormID>()(key.attacker) ^ (std::hash<RE::FormID>()(key.victim) << 1) ^
                   (std::hash<RE::FormID>()(key.source) << 2) ^ (std::hash<uint32_t>()(key.flags) << 3);
        }
    };

    constexpr auto HIT_INTERVAL = std::chrono::milliseconds(50);

    AWA::CombatUtils::EventThrottle<HitKey, HitKeyHash> hitThrottle(HIT_INTERVAL);

    bool ShouldDispatchHit(const RE::TESHitEvent* event, RE::Actor* attacker, RE::Actor* victim) {
        auto source = RE::TESForm::LookupByID(event->source);

        bool isSpell = source && source->As<RE::SpellItem>();

        uint32_t flags = 0;

        if (!isSpell) {
            flags = event->flags.underlying();
        }

        HitKey key{attacker ? attacker->GetFormID() : 0, victim->GetFormID(), event->source, flags};

        std::lock_guard lock(stateMutex);

        return hitThrottle.ShouldDispatch(key);
    }

    void Dispatch(const CombatManager::CombatHitEvent& event) {
        ReloadGate::Dispatch gate;

        if (!gate) {
            return;
        }

        for (auto& listener : listeners) {
            listener(event);
        }
    }

    struct ConcentrationKey {
        RE::FormID attacker;
        RE::FormID victim;
        RE::FormID spell;

        bool operator==(const ConcentrationKey& rhs) const {
            return attacker == rhs.attacker && victim == rhs.victim && spell == rhs.spell;
        }
    };

    struct ConcentrationKeyHash {
        std::size_t operator()(const ConcentrationKey& key) const {
            return std::hash<RE::FormID>()(key.attacker) ^ (std::hash<RE::FormID>()(key.victim) << 1) ^
                   (std::hash<RE::FormID>()(key.spell) << 2);
        }
    };

    constexpr auto CONCENTRATION_INTERVAL = std::chrono::seconds(1);

    AWA::CombatUtils::EventThrottle<ConcentrationKey, ConcentrationKeyHash> concentrationThrottle(
        CONCENTRATION_INTERVAL);

    // The two throttles only exist for debounce (50ms/1s windows): any entry older than that is useless.
    // Periodic cleanup keeps them from growing unbounded over a long session. Keys are just FormIDs (valid
    // across saves), so this doesn't need to run on Revert: it's memory hygiene, not state correction.
    constexpr auto CACHE_STALE_THRESHOLD = std::chrono::seconds(5);

    constexpr auto CACHE_CLEANUP_INTERVAL = std::chrono::minutes(2);

    void CleanupStaleCaches() {
        std::lock_guard lock(stateMutex);

        auto hitsRemoved = hitThrottle.Cleanup(CACHE_STALE_THRESHOLD);

        auto concentrationRemoved = concentrationThrottle.Cleanup(CACHE_STALE_THRESHOLD);

        if (hitsRemoved > 0 || concentrationRemoved > 0) {
            logger::info("CombatManager cache cleanup: removed {} hit entr{}, {} concentration entr{}", hitsRemoved,
                         hitsRemoved == 1 ? "y" : "ies", concentrationRemoved, concentrationRemoved == 1 ? "y" : "ies");
        }
    }

    bool ShouldDispatchConcentration(RE::Actor* attacker, RE::Actor* victim, RE::SpellItem* spell) {
        if (!attacker || !victim || !spell) {
            return true;
        }

        ConcentrationKey key{attacker->GetFormID(), victim->GetFormID(), spell->GetFormID()};

        std::lock_guard lock(stateMutex);

        return concentrationThrottle.ShouldDispatch(key);
    }

    void FillHitFlags(CombatManager::CombatHitEvent& combatEvent, const RE::TESHitEvent* event) {
        combatEvent.powerAttack = (event->flags & RE::TESHitEvent::Flag::kPowerAttack) != RE::TESHitEvent::Flag::kNone;

        combatEvent.sneakAttack = (event->flags & RE::TESHitEvent::Flag::kSneakAttack) != RE::TESHitEvent::Flag::kNone;

        combatEvent.bash = (event->flags & RE::TESHitEvent::Flag::kBashAttack) != RE::TESHitEvent::Flag::kNone;

        combatEvent.blocked = (event->flags & RE::TESHitEvent::Flag::kHitBlocked) != RE::TESHitEvent::Flag::kNone;
    }

    void FillPlayerFlags(CombatManager::CombatHitEvent& combatEvent) {
        auto player = RE::PlayerCharacter::GetSingleton();

        combatEvent.isPlayerAttacker = combatEvent.attacker == player;

        combatEvent.isPlayerVictim = combatEvent.victim == player;
    }

    void FillMagicEffectTags(CombatManager::CombatHitEvent& combatEvent, RE::MagicItem* magicItem) {
        if (!magicItem) return;

        for (auto& effect : magicItem->effects) {
            if (!effect || !effect->baseEffect) continue;

            auto* baseEffect = effect->baseEffect;

            bool detrimental = baseEffect->data.flags.all(RE::EffectSetting::EffectSettingData::Flag::kDetrimental);

            if (detrimental) {
                combatEvent.hostileSpell = true;
            }

            if (detrimental) {
                auto archetype = baseEffect->GetArchetype();
                bool valueMod = archetype == RE::EffectArchetype::kValueModifier ||
                                archetype == RE::EffectArchetype::kDualValueModifier ||
                                archetype == RE::EffectArchetype::kAbsorb;

                if (valueMod && (baseEffect->data.primaryAV == RE::ActorValue::kHealth ||
                                 (archetype == RE::EffectArchetype::kDualValueModifier &&
                                  baseEffect->data.secondaryAV == RE::ActorValue::kHealth))) {
                    combatEvent.healthDamage = true;
                }
            }

            switch (baseEffect->data.resistVariable) {
                case RE::ActorValue::kResistFire:
                    combatEvent.fireDamage = true;
                    break;
                case RE::ActorValue::kResistFrost:
                    combatEvent.frostDamage = true;
                    break;
                case RE::ActorValue::kResistShock:
                    combatEvent.shockDamage = true;
                    break;
                case RE::ActorValue::kPoisonResist:
                    combatEvent.poisonDamage = true;
                    break;
                default:
                    break;
            }

            switch (baseEffect->GetArchetype()) {
                // Value modifiers (one or two AVs): hostile with duration > 0 = DoT; non-hostile = Buff
                // (instant damage, duration 0, gets no flag here: already covered by the normal
                // ModActorValue path).
                case RE::EffectArchetype::kValueModifier:
                case RE::EffectArchetype::kDualValueModifier:
                    if (detrimental) {
                        if (effect->effectItem.duration > 0) {
                            combatEvent.damageOverTime = true;
                        }
                    } else {
                        combatEvent.buff = true;
                    }
                    break;

                case RE::EffectArchetype::kAbsorb:
                    combatEvent.debuff = true;
                    break;

                // Controls/incapacitates/removes the target from normal combat.
                case RE::EffectArchetype::kCalm:
                case RE::EffectArchetype::kDemoralize:
                case RE::EffectArchetype::kFrenzy:
                case RE::EffectArchetype::kDisarm:
                case RE::EffectArchetype::kCommandSummoned:
                case RE::EffectArchetype::kParalysis:
                case RE::EffectArchetype::kStagger:
                case RE::EffectArchetype::kSlowTime:
                case RE::EffectArchetype::kGrabActor:
                case RE::EffectArchetype::kBanish:
                case RE::EffectArchetype::kEtherealize:
                case RE::EffectArchetype::kInvisibility:
                case RE::EffectArchetype::kTurnUndead:
                case RE::EffectArchetype::kReanimate:
                    combatEvent.crowdControl = true;
                    break;

                case RE::EffectArchetype::kRally:
                case RE::EffectArchetype::kEnhanceWeapon:
                case RE::EffectArchetype::kDispel:
                case RE::EffectArchetype::kCureDisease:
                case RE::EffectArchetype::kCurePoison:
                case RE::EffectArchetype::kCureParalysis:
                    combatEvent.buff = true;
                    break;

                default:
                    break;
            }
        }
    }

    void FillSpellInformation(CombatManager::CombatHitEvent& combatEvent, RE::SpellItem* spell) {
        if (!spell) return;

        combatEvent.spell = spell;
        combatEvent.delivery = spell->GetDelivery();
        combatEvent.castingType = spell->GetCastingType();

        combatEvent.touchSpell = combatEvent.delivery == RE::MagicSystem::Delivery::kTouch;
        combatEvent.aimedSpell = combatEvent.delivery == RE::MagicSystem::Delivery::kAimed;
        combatEvent.targetSpell = combatEvent.delivery == RE::MagicSystem::Delivery::kTargetActor ||
                                  combatEvent.delivery == RE::MagicSystem::Delivery::kTargetLocation;
        combatEvent.concentrationSpell = combatEvent.castingType == RE::MagicSystem::CastingType::kConcentration;

        FillMagicEffectTags(combatEvent, spell);
    }

    void FillWeaponInformation(CombatManager::CombatHitEvent& combatEvent, RE::TESObjectWEAP* weapon) {
        if (!weapon) return;

        combatEvent.weapon = weapon;

        combatEvent.weaponHit = true;

        combatEvent.rangedWeapon = weapon->IsRanged();

        combatEvent.meleeWeapon = !combatEvent.rangedWeapon;
    }

    void FillEnchantmentInformation(CombatManager::CombatHitEvent& combatEvent, RE::Actor* attacker,
                                    RE::EnchantmentItem* enchantment) {
        if (!enchantment) return;

        // TESHitEvent sends the EnchantmentItem's FormID as the source, not the weapon's: recover the real
        // weapon from what's equipped, same fallback as the unarmed case (known limitation: only looks at the
        // right hand, as the rest of this file already did).
        if (attacker) {
            if (auto equipped = attacker->GetEquippedObject(false)) {
                if (auto weapon = equipped->As<RE::TESObjectWEAP>()) {
                    FillWeaponInformation(combatEvent, weapon);
                }
            }
        }

        FillMagicEffectTags(combatEvent, enchantment);
    }

    void FillProjectileInformation(CombatManager::CombatHitEvent& combatEvent, RE::BGSProjectile* projectileBase) {
        if (!projectileBase) {
            return;
        }

        combatEvent.projectileBase = projectileBase;
        combatEvent.projectileHit = true;

        using Type = RE::BGSProjectileData::Type;

        if (projectileBase->IsArrow()) {
            combatEvent.arrowProjectile = true;
        }

        if (projectileBase->IsMissile()) {
            combatEvent.missileProjectile = true;
        }

        if (projectileBase->IsBeam()) {
            combatEvent.beamProjectile = true;
        }

        if (projectileBase->IsFlamethrower()) {
            combatEvent.flameProjectile = true;
        }

        if (projectileBase->IsCone()) {
            combatEvent.coneProjectile = true;
        }
    }

    void FillSourceInformation(CombatManager::CombatHitEvent& combatEvent, RE::Actor* attacker, RE::Actor* victim,
                               const RE::TESHitEvent* event) {
        RE::FormID sourceID = event->source;

        // TESHitEvent usually sends source == 0 for physical attacks.
        if (sourceID == 0 && attacker) {
            if (auto equipped = attacker->GetEquippedObject(false)) {
                sourceID = equipped->GetFormID();
            }
        }

        combatEvent.source = RE::TESForm::LookupByID(sourceID);

        if (!combatEvent.source) {
            // sourceID is still 0 even after the fallback above: a physical attack with no weapon record
            // behind it at all (common on creatures with an unarmed attack, ex: claw/bite). Still counts as
            // melee, just with no specific weapon.
            if (sourceID == 0 && attacker) {
                combatEvent.weaponHit = true;
                combatEvent.meleeWeapon = true;
                combatEvent.rangedWeapon = false;
                combatEvent.unarmedHit = true;

                combatEvent.origin = CombatManager::AttackOrigin::Weapon;
            }

            return;
        }

        if (auto weapon = combatEvent.source->As<RE::TESObjectWEAP>()) {
            FillWeaponInformation(combatEvent, weapon);

            combatEvent.origin = CombatManager::AttackOrigin::Weapon;

            return;
        }

        if (auto spell = combatEvent.source->As<RE::SpellItem>()) {
            FillSpellInformation(combatEvent, spell);

            if (combatEvent.concentrationSpell) {
                combatEvent.origin = CombatManager::AttackOrigin::ConcentrationSpell;

                if (!ShouldDispatchConcentration(attacker, victim, spell)) {
                    combatEvent.source = nullptr;
                    return;
                }

            } else {
                combatEvent.origin = CombatManager::AttackOrigin::Spell;
            }

            return;
        }

        if (auto enchantment = combatEvent.source->As<RE::EnchantmentItem>()) {
            FillEnchantmentInformation(combatEvent, attacker, enchantment);
            combatEvent.origin = CombatManager::AttackOrigin::WeaponEnchantment;
            return;
        }

        if (auto projectileBase = combatEvent.source->As<RE::BGSProjectile>()) {
            FillProjectileInformation(combatEvent, projectileBase);
            return;
        }
    }

    // Papyrus registrations (RegisterForCombatHit and variants). Registered from the Papyrus VM thread and
    // read by the hit event thread, so every access goes through registrationMutex.
    std::mutex registrationMutex;
    std::unordered_set<RE::FormID> g_general;
    std::unordered_map<RE::FormID, std::unordered_set<RE::FormID>> g_byAttacker;
    std::unordered_map<RE::FormID, std::unordered_set<RE::FormID>> g_byVictim;

    bool AddTo(std::unordered_set<RE::FormID>& set, RE::TESForm* self) {
        if (!self) return false;

        std::lock_guard lock(registrationMutex);

        set.insert(self->GetFormID());
        return true;
    }

    bool RemoveFrom(std::unordered_set<RE::FormID>& set, RE::TESForm* self) {
        if (!self) return false;

        std::lock_guard lock(registrationMutex);

        return set.erase(self->GetFormID()) > 0;
    }

    bool AddToMap(std::unordered_map<RE::FormID, std::unordered_set<RE::FormID>>& map, RE::TESForm* self,
                  RE::TESForm* filter) {
        if (!self || !filter) return false;

        std::lock_guard lock(registrationMutex);

        map[filter->GetFormID()].insert(self->GetFormID());
        return true;
    }

    bool RemoveFromMap(std::unordered_map<RE::FormID, std::unordered_set<RE::FormID>>& map, RE::TESForm* self,
                       RE::TESForm* filter) {
        if (!self || !filter) return false;

        std::lock_guard lock(registrationMutex);

        auto it = map.find(filter->GetFormID());
        if (it == map.end()) return false;
        bool removed = it->second.erase(self->GetFormID()) > 0;
        if (it->second.empty()) map.erase(it);
        return removed;
    }

    std::uint32_t BuildHitFlags(const CombatManager::CombatHitEvent& e) {
        std::uint32_t flags = 0;

        if (e.fireDamage) flags |= CombatManager::kFireDamage;
        if (e.frostDamage) flags |= CombatManager::kFrostDamage;
        if (e.shockDamage) flags |= CombatManager::kShockDamage;
        if (e.poisonDamage) flags |= CombatManager::kPoisonDamage;
        if (e.damageOverTime) flags |= CombatManager::kDamageOverTime;
        if (e.debuff) flags |= CombatManager::kDebuff;
        if (e.crowdControl) flags |= CombatManager::kCrowdControl;
        if (e.buff) flags |= CombatManager::kBuff;
        if (e.meleeWeapon) flags |= CombatManager::kMeleeWeapon;
        if (e.rangedWeapon) flags |= CombatManager::kRangedWeapon;
        if (e.concentrationSpell) flags |= CombatManager::kConcentration;
        if (e.powerAttack) flags |= CombatManager::kPowerAttack;
        if (e.sneakAttack) flags |= CombatManager::kSneakAttack;
        if (e.bash) flags |= CombatManager::kBash;
        if (e.blocked) flags |= CombatManager::kBlocked;
        if (e.touchSpell) flags |= CombatManager::kTouchSpell;
        if (e.aimedSpell) flags |= CombatManager::kAimedSpell;
        if (e.targetSpell) flags |= CombatManager::kTargetSpell;
        if (e.hostileSpell) flags |= CombatManager::kHostile;

        bool isSpellOrigin = e.origin == CombatManager::AttackOrigin::Spell ||
                             e.origin == CombatManager::AttackOrigin::ConcentrationSpell;

        if (isSpellOrigin) flags |= CombatManager::kSpell;

        bool weaponDamage = e.weaponHit && e.origin == CombatManager::AttackOrigin::Weapon;
        bool spellDamage = isSpellOrigin && e.healthDamage;

        if (weaponDamage || spellDamage) flags |= CombatManager::kDamage;

        return flags;
    }

    // Fires OnCombatHit(Actor akAttacker, Actor akVictim, Form akSource, Int aiFlags) to both involved sides
    // (SendAndRelayEvent also covers Actor/Alias/ActiveMagicEffect for free, like TopicInfoSink) AND to whoever
    // registered via RegisterForCombatHit/RegisterForActorCombatHit.
    void DispatchToPapyrus(const CombatManager::CombatHitEvent& event) {
        auto vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
        if (!vm) return;

        auto policy = vm->GetObjectHandlePolicy();
        if (!policy) return;

        static RE::BSFixedString kEventName("OnCombatHit");

        std::uint32_t flags = BuildHitFlags(event);

        // ---- Automatic relay to attacker and victim ----

        auto RelayTo = [&](RE::Actor* actor) {
            if (!actor) return;

            auto handle = policy->GetHandleForObject(actor->GetFormType(), actor);
            if (!handle) return;

            auto args = RE::MakeFunctionArguments((RE::Actor*)event.attacker, (RE::Actor*)event.victim,
                                                  (RE::TESForm*)event.source, (std::int32_t)flags);

            RE::SkyrimVM::GetSingleton()->SendAndRelayEvent(handle, &kEventName, args, nullptr);
        };

        RelayTo(event.attacker);

        if (event.victim != event.attacker) {
            RelayTo(event.victim);
        }

        // ---- Explicit registrants (general + per actor) ----

        std::unordered_set<RE::FormID> targets;

        {
            std::lock_guard lock(registrationMutex);

            if (g_general.empty() && g_byAttacker.empty() && g_byVictim.empty()) return;

            targets = g_general;

            if (event.attacker) {
                if (auto it = g_byAttacker.find(event.attacker->GetFormID()); it != g_byAttacker.end()) {
                    targets.insert(it->second.begin(), it->second.end());
                }
            }

            if (event.victim) {
                if (auto it = g_byVictim.find(event.victim->GetFormID()); it != g_byVictim.end()) {
                    targets.insert(it->second.begin(), it->second.end());
                }
            }
        }

        for (auto formID : targets) {
            auto* form = RE::TESForm::LookupByID(formID);
            if (!form) continue;

            auto handle = policy->GetHandleForObject(form->GetFormType(), form);
            if (!handle) continue;

            auto args = RE::MakeFunctionArguments((RE::Actor*)event.attacker, (RE::Actor*)event.victim,
                                                  (RE::TESForm*)event.source, (std::int32_t)flags);

            vm->SendEvent(handle, kEventName, args);
        }
    }

}  // namespace

namespace {

    void FillCombatStatePlayerFlags(CombatManager::CombatStateEvent& combatEvent) {
        auto player = RE::PlayerCharacter::GetSingleton();

        combatEvent.isPlayerActor = combatEvent.actor == player;

        combatEvent.isPlayerTarget = combatEvent.target == player;
    }

    void FillCombatStateTransition(CombatManager::CombatStateEvent& combatEvent) {
        using State = RE::ACTOR_COMBAT_STATE;
        using Transition = CombatManager::CombatStateTransition;

        auto prev = combatEvent.previousState;
        auto next = combatEvent.newState;

        if (!combatEvent.hadPreviousState) {
            // No history for this actor yet (first event seen this session). Not treated as actually
            // "entering combat": it just records the initial state; consumers can check hadPreviousState.
            combatEvent.transition = Transition::Unchanged;
            return;
        }

        if (prev == next) {
            combatEvent.transition = Transition::Unchanged;
            return;
        }

        if (next == State::kCombat) {
            combatEvent.transition = Transition::EnteredCombat;
            combatEvent.enteredCombat = true;
        } else if (prev == State::kCombat) {
            combatEvent.transition = Transition::ExitedCombat;
            combatEvent.exitedCombat = true;
        } else if (next == State::kSearching) {
            combatEvent.transition = Transition::EnteredSearching;
            combatEvent.enteredSearching = true;
        } else if (prev == State::kSearching) {
            combatEvent.transition = Transition::ExitedSearching;
            combatEvent.exitedSearching = true;
        }
    }

}  // namespace

class CombatStateEventSink : public RE::BSTEventSink<RE::TESCombatEvent> {
public:
    RE::BSEventNotifyControl ProcessEvent(const RE::TESCombatEvent* event, RE::BSTEventSource<RE::TESCombatEvent>*) {
        if (!event) {
            return RE::BSEventNotifyControl::kContinue;
        }

        auto actor = event->actor ? event->actor->As<RE::Actor>() : nullptr;

        if (!actor) {
            return RE::BSEventNotifyControl::kContinue;
        }

        CombatManager::CombatStateEvent combatEvent;

        combatEvent.actor = actor;
        combatEvent.target = event->targetActor ? event->targetActor->As<RE::Actor>() : nullptr;
        combatEvent.newState = event->newState.get();

        auto formID = actor->GetFormID();

        {
            std::lock_guard lock(stateMutex);

            auto it = lastCombatState.find(formID);

            if (it != lastCombatState.end()) {
                combatEvent.hadPreviousState = true;
                combatEvent.previousState = it->second;
            }

            FillCombatStateTransition(combatEvent);
            FillCombatStatePlayerFlags(combatEvent);

            lastCombatState[formID] = combatEvent.newState;
        }

        DispatchCombatState(combatEvent);

        return RE::BSEventNotifyControl::kContinue;
    }
};

static CombatStateEventSink g_combatStateSink;

class DeathEventSink : public RE::BSTEventSink<RE::TESDeathEvent> {
public:
    RE::BSEventNotifyControl ProcessEvent(const RE::TESDeathEvent* event, RE::BSTEventSource<RE::TESDeathEvent>*) {
        // TESDeathEvent fires twice per death: dead == false when the actor starts dying (Papyrus' OnDying, goes to
        // the dying listeners) and dead == true once it is actually dead (OnDeath, goes to the death listeners).
        if (!event) {
            return RE::BSEventNotifyControl::kContinue;
        }

        CombatManager::DeathEvent deathEvent;
        deathEvent.victim = event->actorDying ? event->actorDying->As<RE::Actor>() : nullptr;
        deathEvent.killer = event->actorKiller ? event->actorKiller->As<RE::Actor>() : nullptr;

        if (!deathEvent.victim) {
            return RE::BSEventNotifyControl::kContinue;
        }

        auto* player = RE::PlayerCharacter::GetSingleton();

        deathEvent.killedByPlayerSide =
            deathEvent.killer && (deathEvent.killer == player || deathEvent.killer->IsPlayerTeammate());

        if (ReloadGate::Dispatch gate; gate) {
            for (auto& listener : event->dead ? deathListeners : dyingListeners) {
                listener(deathEvent);
            }
        }

        return RE::BSEventNotifyControl::kContinue;
    }
};

static DeathEventSink g_deathSink;


// Marks a physical weapon hit as "the next HandleHealthDamage on this victim from this attacker is the
// weapon's own damage" (see the HandleHealthDamage hook below). Defined after that hook's state.
static void MarkWeaponHitForDamage(const CombatManager::CombatHitEvent& event);

class HitEventSink : public RE::BSTEventSink<RE::TESHitEvent> {
public:
    RE::BSEventNotifyControl ProcessEvent(const RE::TESHitEvent* event, RE::BSTEventSource<RE::TESHitEvent>*) {
        if (!event) {
            return RE::BSEventNotifyControl::kContinue;
        }

        auto victim = event->target ? event->target->As<RE::Actor>() : nullptr;
        auto attacker = event->cause ? event->cause->As<RE::Actor>() : nullptr;

        if (!victim) {
            return RE::BSEventNotifyControl::kContinue;
        }

        CombatManager::CombatHitEvent combatEvent;

        combatEvent.attacker = attacker;
        combatEvent.victim = victim;
        combatEvent.victimDead = victim->IsDead();

        FillSourceInformation(combatEvent, attacker, victim, event);

        if (!combatEvent.source && !combatEvent.unarmedHit) {
            return RE::BSEventNotifyControl::kContinue;
        }

        MarkWeaponHitForDamage(combatEvent);

        if (!ShouldDispatchHit(event, attacker, victim)) {
            return RE::BSEventNotifyControl::kContinue;
        }

        FillHitFlags(combatEvent, event);
        FillPlayerFlags(combatEvent);

        Dispatch(combatEvent);

        DispatchToPapyrus(combatEvent);

        return RE::BSEventNotifyControl::kContinue;
    }
};

static HitEventSink g_hitSink;

// Actor::HandleHealthDamage hook (vfunc 0x104): the final health damage of a hit, with the attacker.
// Hooked on BOTH Character (every NPC) and PlayerCharacter, since the player can have its own entry.
// Does nothing when no DamageModifier is registered.
namespace {
    // Filled during startup, read-only afterwards (no lock needed).
    std::vector<CombatManager::DamageModifier> damageModifiers;

    // HandleHealthDamage also runs for poison on the weapon, enchantments, spells, DoT ticks... but
    // DamageModifiers must only touch the WEAPON's own damage. A physical weapon hit (TESHitEvent with
    // origin == Weapon) leaves a short-lived marker per victim; the hook only applies the modifiers when it
    // can consume a fresh marker from that same attacker. Everything else (poison ticks, spell damage,
    // falling...) finds no marker and is left alone.
    struct WeaponHitMarker {
        RE::FormID attacker = 0;
        std::chrono::steady_clock::time_point time;
    };

    constexpr auto WEAPON_HIT_MARKER_WINDOW = std::chrono::milliseconds(200);

    // Guarded by stateMutex.
    std::unordered_map<RE::FormID, WeaponHitMarker> weaponHitMarkers;

    using HandleHealthDamage_t = void (*)(RE::Actor*, RE::Actor*, float);
    REL::Relocation<HandleHealthDamage_t> _CharacterHandleHealthDamage;
    REL::Relocation<HandleHealthDamage_t> _PlayerHandleHealthDamage;

    // Actor::HandleHealthDamage turned out NOT to drive the damage itself (changing its a_damage argument had
    // no effect in game: health was already reduced by the time it runs). So the original runs untouched
    // first, and any difference the modifiers ask for is applied afterwards as an extra health delta.
    // Guarded against re-entry in case that extra delta ends up calling this again (per thread).
    thread_local bool applyingExtraDamage = false;

    void ApplyExtraDamage(RE::Actor* victim, RE::Actor* attacker, float damage) {
        if (applyingExtraDamage || !attacker || !victim || damage == 0.0f || damageModifiers.empty()) {
            return;
        }

        // Only the weapon's own damage: needs (and consumes) a fresh marker from this attacker on this victim.
        bool fresh = false;

        {
            std::lock_guard lock(stateMutex);

            auto markerIt = weaponHitMarkers.find(victim->GetFormID());

            if (markerIt == weaponHitMarkers.end()) {
                return;
            }

            fresh = markerIt->second.attacker == attacker->GetFormID() &&
                    std::chrono::steady_clock::now() - markerIt->second.time <= WEAPON_HIT_MARKER_WINDOW;

            weaponHitMarkers.erase(markerIt);
        }

        if (!fresh) {
            return;
        }

        float amount = std::abs(damage);
        float modified = amount;

        // Skipped while ReloadConfig() is rebuilding the config the modifiers read (the hit then simply isn't modified).
        if (ReloadGate::Dispatch gate; gate) {
            for (const auto& modifier : damageModifiers) {
                modified = modifier(attacker, victim, modified);
            }
        }

        float extra = modified - amount;  // > 0 = more damage, < 0 = give some back

        if (extra == 0.0f || (extra < 0.0f && victim->IsDead())) {
            return;
        }

        logger::debug("HandleHealthDamage: attacker={:08X} victim={:08X} damage {:.2f} -> {:.2f} (extra {:.2f})",
                      attacker->GetFormID(), victim->GetFormID(), amount, modified, extra);

        // Through AVManager::DamageActorValue (not RestoreActorValue) so the attacker goes along as the
        // damage's source: otherwise a death caused by this extra damage is registered with NO killer.
        applyingExtraDamage = true;
        AVManager::DamageActorValue(victim, RE::ActorValue::kHealth, -extra, attacker);
        applyingExtraDamage = false;
    }

    void Character_HandleHealthDamage_Hook(RE::Actor* a_this, RE::Actor* a_attacker, float a_damage) {

        _CharacterHandleHealthDamage(a_this, a_attacker, a_damage);
        ApplyExtraDamage(a_this, a_attacker, a_damage);
    }

    void Player_HandleHealthDamage_Hook(RE::Actor* a_this, RE::Actor* a_attacker, float a_damage) {

        _PlayerHandleHealthDamage(a_this, a_attacker, a_damage);
        ApplyExtraDamage(a_this, a_attacker, a_damage);
    }

    void InstallHealthDamageHooks() {
        REL::Relocation<std::uintptr_t> characterVtbl{RE::Character::VTABLE[0]};
        REL::Relocation<std::uintptr_t> playerVtbl{RE::PlayerCharacter::VTABLE[0]};

        _CharacterHandleHealthDamage = characterVtbl.write_vfunc(0x104, &Character_HandleHealthDamage_Hook);
        _PlayerHandleHealthDamage = playerVtbl.write_vfunc(0x104, &Player_HandleHealthDamage_Hook);

        logger::info("Combat Manager: HandleHealthDamage hooks installed (Character + PlayerCharacter)");
    }
}

static void MarkWeaponHitForDamage(const CombatManager::CombatHitEvent& event) {
    if (!event.attacker || !event.victim || event.victimDead || !event.weaponHit ||
        event.origin != CombatManager::AttackOrigin::Weapon) {
        return;
    }

    auto now = std::chrono::steady_clock::now();

    // Keep the map from growing: drop stale markers (hits that never reached HandleHealthDamage, ex: fully
    // blocked) once it gets big.
    std::lock_guard lock(stateMutex);

    if (weaponHitMarkers.size() > 64) {
        for (auto it = weaponHitMarkers.begin(); it != weaponHitMarkers.end();) {
            it = now - it->second.time > WEAPON_HIT_MARKER_WINDOW ? weaponHitMarkers.erase(it) : std::next(it);
        }
    }

    weaponHitMarkers[event.victim->GetFormID()] = WeaponHitMarker{event.attacker->GetFormID(), now};
}

void CombatManager::RegisterDamageModifier(DamageModifier modifier) { damageModifiers.push_back(std::move(modifier)); }

void CombatManager::RegisterListener(CombatListener listener) { listeners.push_back(std::move(listener)); }

void CombatManager::RegisterCombatStateListener(CombatStateListener listener) {
    combatStateListeners.push_back(std::move(listener));
}

void CombatManager::RegisterDeathListener(DeathListener listener) { deathListeners.push_back(std::move(listener)); }
void CombatManager::RegisterDyingListener(DeathListener listener) { dyingListeners.push_back(std::move(listener)); }

void CombatManager::ClearRuntimeState() {
    {
        std::scoped_lock lock(stateMutex, registrationMutex);

        weaponHitMarkers.clear();
        lastCombatState.clear();
        g_general.clear();
        g_byAttacker.clear();
        g_byVictim.clear();
    }

    logger::info("CombatManager runtime state cleared");
}

void CombatManager::Install() {
    static bool installed = false;

    if (installed) {
        logger::warn("Combat Manager already installed!");
        return;
    }

    installed = true;

    auto source = RE::ScriptEventSourceHolder::GetSingleton();

    if (!source) {
        return;
    }

    source->AddEventSink<RE::TESHitEvent>(&g_hitSink);
    source->AddEventSink<RE::TESCombatEvent>(&g_combatStateSink);
    source->AddEventSink<RE::TESDeathEvent>(&g_deathSink);

    InstallHealthDamageHooks();

    logger::info("Combat Manager installed");

    SchedulerManager::RegisterTask("CombatManagerCacheCleanup", CleanupStaleCaches, CACHE_CLEANUP_INTERVAL, false);

    RegisterListener([](const CombatHitEvent& event) {
        logger::debug("========== Combat Hit ==========");

        logger::debug("Attacker: {:08X} | Victim: {:08X}", event.attacker ? event.attacker->GetFormID() : 0,
                      event.victim ? event.victim->GetFormID() : 0);

        if (event.source) {
            logger::debug("Source: {:08X} ({})", event.source->GetFormID(), event.source->GetName());
        } else {
            logger::debug("Source: NONE");
        }

        // ============================
        // Origin
        // ============================

        switch (event.origin) {
            case CombatManager::AttackOrigin::Weapon:
                logger::debug("Origin: Weapon");
                break;

            case CombatManager::AttackOrigin::Spell:
                logger::debug("Origin: Spell");
                break;

            case CombatManager::AttackOrigin::ConcentrationSpell:
                logger::debug("Origin: Concentration Spell");
                break;

            case CombatManager::AttackOrigin::WeaponEnchantment:
                logger::debug("Origin: Weapon Enchantment");
                break;
        }

        // ============================
        // Weapon
        // ============================

        if (event.weapon) {
            logger::debug("Weapon: {:08X} | Ranged={} | Melee={}", event.weapon->GetFormID(), event.rangedWeapon,
                          event.meleeWeapon);
        }

        // ============================
        // Spell
        // ============================

        if (event.spell) {
            logger::debug("Spell: {:08X} ({})", event.spell->GetFormID(), event.spell->GetName());

            logger::debug("Spell Delivery={} | CastingType={} | Hostile={}", static_cast<int>(event.delivery),
                          static_cast<int>(event.castingType), event.hostileSpell);

            logger::debug("Touch={} | Aimed={} | Target={} | Concentration={}", event.touchSpell, event.aimedSpell,
                          event.targetSpell, event.concentrationSpell);
        }

        // ============================
        // Projectile
        // ============================

        if (event.projectileBase) {
            logger::debug("Projectile: {:08X}", event.projectileBase->GetFormID());

            logger::debug("Projectile Types | Arrow={} Missile={} Beam={} Flame={} Cone={}", event.arrowProjectile,
                          event.missileProjectile, event.beamProjectile, event.flameProjectile, event.coneProjectile);
        }

        // ============================
        // Combat Flags
        // ============================

        logger::debug("Flags | Power={} Sneak={} Bash={} Blocked={}", event.powerAttack, event.sneakAttack, event.bash,
                      event.blocked);

        logger::debug("Tags | Fire={} Frost={} Shock={} Poison={} DoT={} Debuff={} CC={} Buff={} HealthDmg={}", event.fireDamage,
                      event.frostDamage, event.shockDamage, event.poisonDamage, event.damageOverTime, event.debuff, event.crowdControl, event.buff, event.healthDamage);

        logger::debug("Player | Attacker={} Victim={}", event.isPlayerAttacker, event.isPlayerVictim);

        logger::debug("===============================");
    });

    RegisterCombatStateListener([](const CombatStateEvent& event) {
        logger::debug("========== Combat State ==========");

        logger::debug("Actor: {:08X} | Target: {:08X}", event.actor ? event.actor->GetFormID() : 0,
                      event.target ? event.target->GetFormID() : 0);

        logger::debug("State: {} -> {} | HadPrevious={}", static_cast<int>(event.previousState),
                      static_cast<int>(event.newState), event.hadPreviousState);

        switch (event.transition) {
            case CombatStateTransition::EnteredCombat:
                logger::debug("Transition: Entered Combat");
                break;
            case CombatStateTransition::ExitedCombat:
                logger::debug("Transition: Exited Combat");
                break;
            case CombatStateTransition::EnteredSearching:
                logger::debug("Transition: Entered Searching");
                break;
            case CombatStateTransition::ExitedSearching:
                logger::debug("Transition: Exited Searching");
                break;
            case CombatStateTransition::Unchanged:
                logger::debug("Transition: Unchanged");
                break;
        }

        logger::debug("Player | Actor={} Target={}", event.isPlayerActor, event.isPlayerTarget);

        logger::debug("===================================");
    });
}

bool CombatManager::RegisterGeneral(RE::TESForm* self) { return AddTo(g_general, self); }
bool CombatManager::UnregisterGeneral(RE::TESForm* self) { return RemoveFrom(g_general, self); }

bool CombatManager::RegisterForAttacker(RE::TESForm* self, RE::Actor* whichActor) {
    return AddToMap(g_byAttacker, self, whichActor);
}
bool CombatManager::UnregisterForAttacker(RE::TESForm* self, RE::Actor* whichActor) {
    return RemoveFromMap(g_byAttacker, self, whichActor);
}

bool CombatManager::RegisterForVictim(RE::TESForm* self, RE::Actor* whichActor) {
    return AddToMap(g_byVictim, self, whichActor);
}
bool CombatManager::UnregisterForVictim(RE::TESForm* self, RE::Actor* whichActor) {
    return RemoveFromMap(g_byVictim, self, whichActor);
}

void CombatManager::Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version) {
    if (!serialization->OpenRecord(recordType, version)) {
        logger::error("Failed to open combat-hit listeners record");
        return;
    }

    std::lock_guard lock(registrationMutex);

    std::uint32_t generalCount = static_cast<std::uint32_t>(g_general.size());
    SerializationUtils::Write(serialization, generalCount);
    for (auto formID : g_general) {
        SerializationUtils::Write(serialization, formID);
    }

    WriteFilterMap(serialization, g_byAttacker);
    WriteFilterMap(serialization, g_byVictim);
}

void CombatManager::Load(SKSE::SerializationInterface* serialization, std::uint32_t) {
    std::lock_guard lock(registrationMutex);

    std::uint32_t generalCount = 0;

    if (!SerializationUtils::Read(serialization, generalCount)) {
        return;
    }

    for (std::uint32_t i = 0; i < generalCount; i++) {
        RE::FormID oldID = 0;
        if (!SerializationUtils::Read(serialization, oldID)) {
            return;
        }

        RE::FormID newID = 0;
        if (serialization->ResolveFormID(oldID, newID)) {
            g_general.insert(newID);
        }
    }

    ReadFilterMapInto(serialization, g_byAttacker);
    ReadFilterMapInto(serialization, g_byVictim);
}